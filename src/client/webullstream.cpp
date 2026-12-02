// webullstream.cpp
// Binds signed HTTP subscriptions to the lifetime of a verified MQTT session.

#include "webullstream.hpp"

#include "mqttwrapper.hpp"
#include "simplecurlwrapper.hpp"
#include "../common/jsonutil.hpp"
#include "../common/datetime.hpp"
#include "../common/logger.hpp"
#include "../common/secretstore.hpp"
#include "webull/marketdata.pb.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace Client {
    namespace {
        // Keep endpoint hosts beside the matching Secret Service scope to prevent mixed-environment requests.
        constexpr WebullEnvironmentConfig LiveConfig{
            WebullEnvironment::Live, "live", "api.webull.com", "data-api.webull.com", "live"
        };
        constexpr WebullEnvironmentConfig SandboxConfig{
            WebullEnvironment::Sandbox, "sandbox", "api.sandbox.webull.com", "data-api.sandbox.webull.com", "sandbox"
        };

        constexpr const char* SubscribePath = "/market-data/streaming/subscribe";
        constexpr const char* UnsubscribePath = "/market-data/streaming/unsubscribe";

        // Connected with the ssl:// scheme: Webull's broker speaks TLS on this port, which is normally plaintext MQTT.
        constexpr int MqttPort = 1883;

        // Webull authenticates the MQTT connection by App Key; the password is not checked.
        constexpr const char* MqttPassword = "sonny";

        // Sent as headers and also part of the signed string, so both uses must read these constants.
        constexpr const char* SignatureAlgorithm = "HMAC-SHA1";
        constexpr const char* SignatureVersion = "1.0";

        constexpr std::chrono::seconds MqttKeepAlive{30};
        constexpr std::chrono::seconds ConnectionPollInterval{1};
        constexpr std::chrono::seconds InitialBackoff{1};
        constexpr std::chrono::seconds MaxBackoff{30};
        constexpr std::chrono::seconds HttpTimeout{15};
        constexpr std::chrono::seconds HttpConnectTimeout{8};

        constexpr std::size_t MaxDiagnosticChars = 240;

        /* ========================================================================================================== */

        /**
         * @brief Overwrite and release a string that held credential or signature bytes.
         */
        void Cleanse(std::string& value) {
            OPENSSL_cleanse(value.data(), value.size());
            value.clear();
        }

        /**
         * @brief Cleanses the referenced strings when the enclosing scope exits, on every return path.
         */
        class CleanseOnExit {
        public:
            // CONSTRUCTOR

            CleanseOnExit(std::initializer_list<std::string*> values) : Values(values) {}
            CleanseOnExit(const CleanseOnExit&) = delete;
            CleanseOnExit& operator=(const CleanseOnExit&) = delete;

            // DESTRUCTOR

            ~CleanseOnExit() {
                for (std::string* value : Values) {
                    Cleanse(*value);
                }
            }

        private:
            // MEMBERS

            std::vector<std::string*> Values;
        };

        /**
         * @brief Parse the whole of input as a number. Returns nullopt for empty input or trailing characters.
         * For floating-point types "inf" and "nan" are accepted, so callers must check std::isfinite.
         */
        template <typename T>
        std::optional<T> ParseNumber(std::string_view input) {
            if (input.empty()) {
                return std::nullopt;
            }

            T value{};
            const char* const end = input.data() + input.size();
            const auto [ptr, ec] = std::from_chars(input.data(), end, value);

            const bool consumedAll = ec == std::errc{} && ptr == end;
            if (consumedAll == false) {
                return std::nullopt;
            }
            return value;
        }

        /**
         * @brief Convert one protobuf order-book level. Webull sends price and size as decimal strings.
         *
         * @return nullopt unless price is finite and positive and size is finite and non-negative.
         */
        std::optional<WebullPriceLevel> ParsePriceLevel(const webull::marketdata::AskBid& level) {
            const std::optional<double> price = ParseNumber<double>(level.price());
            const std::optional<double> size = ParseNumber<double>(level.size());
            if (price.has_value() == false || size.has_value() == false) {
                return std::nullopt;
            }

            const bool priceValid = std::isfinite(*price) && *price > 0.0;
            const bool sizeValid = std::isfinite(*size) && *size >= 0.0;
            if (priceValid == false || sizeValid == false) {
                return std::nullopt;
            }

            return WebullPriceLevel{
                .Price = *price,
                .Size = *size
            };
        }

        /**
         * @brief Decode a binary protobuf Quote message from the MQTT "quote" topic.
         *
         * @return nullopt if the payload does not parse, lacks symbol, instrument ID, or a positive timestamp,
         * or contains any invalid price level. One bad level rejects the whole quote rather than yielding a partial book.
         */
        std::optional<WebullQuote> ParseWebullQuote(const std::string& payload) {
            webull::marketdata::Quote message;
            if (payload.empty() || message.ParseFromString(payload) == false || message.has_basic() == false) {
                return std::nullopt;
            }

            const webull::marketdata::Basic& basic = message.basic();
            const std::optional<std::int64_t> timestampMs = ParseNumber<std::int64_t>(basic.timestamp());

            const bool hasIdentity = basic.symbol().empty() == false && basic.instrument_id().empty() == false;
            const bool hasValidTimestamp = timestampMs.has_value() && *timestampMs > 0;
            if (hasIdentity == false || hasValidTimestamp == false) {
                return std::nullopt;
            }

            WebullQuote quote{};
            quote.Symbol = basic.symbol();
            quote.InstrumentId = basic.instrument_id();
            quote.TimestampMs = *timestampMs;
            quote.Session = basic.session();

            for (const webull::marketdata::AskBid& ask : message.asks()) {
                const std::optional<WebullPriceLevel> level = ParsePriceLevel(ask);
                if (level.has_value() == false) {
                    return std::nullopt;
                }
                quote.Asks.push_back(*level);
            }

            for (const webull::marketdata::AskBid& bid : message.bids()) {
                const std::optional<WebullPriceLevel> level = ParsePriceLevel(bid);
                if (level.has_value() == false) {
                    return std::nullopt;
                }
                quote.Bids.push_back(*level);
            }

            return quote;
        }

    }

    /* ============================================================================================================== */

    /**
     * @brief Owns Webull signing credentials and wipes their bytes on destruction.
     */
    struct WebullCredentials {
        // MEMBERS

        std::string AppKey;
        std::string AppSecret;

        /**
         * @brief Optional; empty when no token has been provisioned.
         */
        std::string AccessToken;

        // DESTRUCTOR

        // Minimize the time credential bytes remain in process memory.
        ~WebullCredentials() {
            Cleanse(AppKey);
            Cleanse(AppSecret);
            Cleanse(AccessToken);
        }
    };

    /* ============================================================================================================== */

    namespace {
        enum class SubscriptionAction { Subscribe, Unsubscribe };

        /* ========================================================================================================== */

        /**
         * @brief Current time as "YYYY-MM-DDTHH:MM:SSZ", the format Webull expects in x-timestamp.
         */
        std::string UtcTimestamp() {
            return Common::DateTime::GetCurrentDateTime(Common::TimeZone::UTC).ToString_UTC();
        }

        /* ========================================================================================================== */

        /**
         * @brief 32 random lowercase hex characters (128 bits). Used for MQTT client IDs, signature nonces, and request IDs.
         */
        std::string NewRandomHexId() {
            static constexpr char hexDigits[] = "0123456789abcdef";
            std::random_device randomDevice;
            std::string id(32, '0');
            for (char& c : id) {
                c = hexDigits[randomDevice() & 0xf];
            }
            return id;
        }

        /* ========================================================================================================== */

        std::string HexUpper(const unsigned char* bytes, unsigned length) {
            std::string hex;
            for (unsigned i = 0; i < length; ++i) {
                hex += std::format("{:02X}", bytes[i]);
            }
            return hex;
        }

        /* ========================================================================================================== */

        std::string ToLower(std::string value) {
            std::ranges::transform(value, value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return value;
        }

        bool ContainsAny(std::string_view text, std::initializer_list<std::string_view> needles) {
            return std::ranges::any_of(needles, [text](std::string_view needle) { return text.find(needle) != std::string_view::npos; });
        }

        /**
         * @brief Replace every occurrence of secret in text with a placeholder.
         */
        void Redact(std::string& text, const std::string& secret) {
            if (secret.empty()) return;
            static constexpr std::string_view Placeholder = "[redacted]";
            // Resume the search after the inserted placeholder so it is never searched again.
            for (std::size_t position = text.find(secret); position != std::string::npos;
                 position = text.find(secret, position + Placeholder.size())) {
                text.replace(position, secret.size(), Placeholder);
            }
        }

        /* ========================================================================================================== */

        /**
         * @brief Reduce an error response to fields that are safe to log.
         * Error bodies can echo request credentials, so only selected fields are exposed, after redaction.
         *
         * @param response Raw HTTP response body.
         * @param secrets Values that must never appear in the returned text.
         */
        std::string SafeDiagnostic(const std::string& response, std::initializer_list<const std::string*> secrets) {
            try {
                const Common::JsonUtility json(response);

                // Only numeric or boolean codes are kept; a string code could carry arbitrary text.
                // When both keys are present, "error_code" wins.
                std::string code;
                for (const char* key : {"code", "error_code"}) {
                    if (json.Contains(key)) {
                        const Common::JsonUtility value = json.At(key);
                        if (value.IsNumber() || value.IsBoolean()) code = value.ToString();
                    }
                }

                // The first string field found, in this order, is used as the message.
                std::string message;
                for (const char* key : {"message", "msg", "error"}) {
                    if (json.TryGet(key, message)) break;
                }

                if (ContainsAny(ToLower(message), {"token", "secret", "signature", "authorization"})) {
                    message = "Sensitive authentication detail omitted.";
                }
                for (const std::string* secret : secrets) {
                    Redact(message, *secret);
                }
                if (message.size() > MaxDiagnosticChars) {
                    message.resize(MaxDiagnosticChars);
                }

                if (code.empty() && message.empty()) {
                    return "Response body omitted (no safe diagnostic fields).";
                }
                if (code.empty()) {
                    return message;
                }
                return "code=" + code + "; " + message;
            } catch (...) {
                return "Response body omitted (not recognized as a safe JSON error).";
            }
        }

        /* ========================================================================================================== */

        /**
         * @brief Map a non-2xx response to a failure kind using the status and, when the status is ambiguous, the diagnostic text.
         */
        SubscriptionResultKind ClassifyFailure(long status, const std::string& diagnostic) {
            const std::string lower = ToLower(diagnostic);
            if (status == 401 || ContainsAny(lower, {"authentication", "invalid app key"})) {
                return SubscriptionResultKind::AuthenticationFailure;
            }
            // A bare 403 cannot identify the cause; treat it as an entitlement issue unless auth detail is present.
            if (status == 403 || ContainsAny(lower, {"permission", "entitlement"})) {
                return SubscriptionResultKind::PermissionFailure;
            }
            if (status == 400 || status == 422) {
                return SubscriptionResultKind::InvalidRequest;
            }
            return SubscriptionResultKind::ServerFailure;
        }

        /**
         * @brief Failures that need a configuration or entitlement change rather than another attempt.
         */
        bool IsPermanentFailure(SubscriptionResultKind kind) {
            return kind == SubscriptionResultKind::AuthenticationFailure ||
                   kind == SubscriptionResultKind::PermissionFailure ||
                   kind == SubscriptionResultKind::InvalidRequest;
        }

        /**
         * @brief These CONNACK failures need configuration changes, not another retry.
         *
         * 1-5 are MQTT 3.1.1 CONNACK return codes: 1 unacceptable protocol version, 2 identifier rejected,
         * 3 server unavailable, 5 not authorized (4, bad user name or password, is retried). 103 and 104 are not
         * MQTT 3.1.1 or Paho codes; they were carried over from the original implementation without a recorded source.
         *
         * Caution: MqttException::ReasonCode comes from mqtt::exception::get_reason_code(). For MQTT 3.1.1 the
         * Paho C++ sources (token::on_failure, exception::reason_code) leave it at 0 unless the return code is
         * >= 128, so the 1-5 entries do not appear to match in practice. Not yet confirmed against a live refusal.
         */
        bool IsPermanentMqttFailure(int reason_code) {
            static constexpr std::array<int, 6> PermanentReasons{1, 2, 3, 5, 103, 104};
            return std::ranges::find(PermanentReasons, reason_code) != PermanentReasons.end();
        }

        /* ========================================================================================================== */

        /**
         * @brief Send a signed subscribe or unsubscribe request for the given MQTT session.
         *
         * @param config Endpoints for the selected environment.
         * @param credentials Signing credentials for the selected environment.
         * @param sessionId MQTT client ID the subscription is bound to.
         * @param action Subscribe or unsubscribe.
         * @return The classified HTTP outcome with a log-safe diagnostic.
         */
        SubscriptionResult PostSubscription(const WebullEnvironmentConfig& config, const WebullCredentials& credentials,
                                            const std::string& sessionId, SubscriptionAction action) {
            const std::string path = action == SubscriptionAction::Subscribe ? SubscribePath : UnsubscribePath;
            // Compact serialization keeps the signed bytes identical to the transmitted JSON body.
            const std::string body = BuildWebullSubscriptionBody(sessionId);
            const std::string timestamp = UtcTimestamp();
            const std::string nonce = NewRandomHexId();

            std::string signature = GenerateWebullSignature(path, body, credentials.AppKey, credentials.AppSecret,
                                                            config.ApiHost, timestamp, nonce);
            std::string response;
            const CleanseOnExit cleanse{&signature, &response};

            if (signature.empty()) return {SubscriptionResultKind::TransportFailure, 0, "Request signing failed"};

            std::unique_ptr<SimpleCurlWrapper> http;
            try {
                http = std::make_unique<SimpleCurlWrapper>();
            } catch (const std::exception&) {
                return {SubscriptionResultKind::TransportFailure, 0, "libcurl initialization failed"};
            }

            CurlRequest request("https://" + std::string(config.ApiHost) + path);
            request.SensitiveData = true;
            request.SetBody(body);
            request.SetTimeouts(HttpTimeout, HttpConnectTimeout);
            request.AddHeader("Content-Type", "application/json");
            request.AddHeader("x-app-key", credentials.AppKey);
            request.AddHeader("x-timestamp", timestamp);
            request.AddHeader("x-signature", signature);
            request.AddHeader("x-signature-algorithm", SignatureAlgorithm);
            request.AddHeader("x-signature-version", SignatureVersion);
            request.AddHeader("x-signature-nonce", nonce);
            request.AddHeader("x-version", "v3");
            request.AddHeader("reqid", NewRandomHexId());

            if (credentials.AccessToken.empty() == false) request.AddHeader("x-access-token", credentials.AccessToken);
            request.SetCallback([&response](std::string data) { response = std::move(data); });

            const bool sent = http->ExecuteHttpRequest(request) == CurlRequestEnum::SUCCESS;
            const long status = request.GetResponseCode();

            if (sent == false) {
                return {SubscriptionResultKind::TransportFailure, status, "HTTP transport failure: " + request.GetErrorMessage()};
            }
            if (status >= 200 && status < 300) {
                return {SubscriptionResultKind::Success, status, ""};
            }

            const std::string diagnostic = SafeDiagnostic(response, {&credentials.AppKey, &credentials.AppSecret,
                                                                     &credentials.AccessToken, &signature, &nonce, &sessionId});
            return {ClassifyFailure(status, diagnostic), status, diagnostic};
        }

        /* ========================================================================================================== */

        const char* DescribeFailure(SubscriptionResultKind kind) {
            switch (kind) {
                case SubscriptionResultKind::AuthenticationFailure: return "authentication failure";
                case SubscriptionResultKind::PermissionFailure: return "market-data permission failure";
                case SubscriptionResultKind::InvalidRequest: return "invalid request";
                case SubscriptionResultKind::TransportFailure: return "transport failure";
                case SubscriptionResultKind::ServerFailure: break;
                case SubscriptionResultKind::Success: break;
            }
            return "server failure";
        }

        void LogSubscription(const char* verb, const SubscriptionResult& result) {
            const std::string prefix = std::format("Webull HTTP {} status={}", verb, result.HttpStatus);
            if (result) {
                Logger::Info(prefix + " succeeded", true);
            } else {
                Logger::Error(std::format("{} failed ({}): {}", prefix, DescribeFailure(result.Kind), result.Diagnostic), true);
            }
        }

        /* ========================================================================================================== */

        /**
         * @brief Read one secret from Secret Service, logging why it is unavailable.
         *
         * @param required When false, a missing secret is not logged; lookup errors are always logged.
         * @return The secret, or an empty string if it is missing or the lookup failed.
         */
        std::string GetCredential(Common::SecretEnvironment environment, const std::string& name, bool required = true) {
            Common::SecretResult result = Common::SecretStore::GetWebullSecret(environment, name);

            if (!result) {
                if (result.Error == Common::SecretError::Missing && required) {
                    Logger::Error("Webull credential missing: " + name + ". Provision it with secret-tool; see docs/webull-streaming.md.", true);
                } else if (result.Error != Common::SecretError::Missing) {
                    Logger::Error("Webull credential lookup failed for " + name + ": " + result.Detail, true);
                }
                return {};
            }

            return std::move(result.Value);
        }

        /* ========================================================================================================== */

        /**
         * @brief Read the selected environment's credentials, stopping at the first missing required one.
         *
         * @return true if the App Key and App Secret were both found.
         */
        bool LoadCredentials(const WebullEnvironmentConfig& config, WebullCredentials& credentials) {
            const Common::SecretEnvironment secret_environment = config.Environment == WebullEnvironment::Live
                ? Common::SecretEnvironment::Live : Common::SecretEnvironment::Sandbox;

            credentials.AppKey = GetCredential(secret_environment, "app_key");
            if (credentials.AppKey.empty()) return false;

            credentials.AppSecret = GetCredential(secret_environment, "app_secret");
            if (credentials.AppSecret.empty()) return false;

            // Token creation needs Webull's interactive verification, so only read a provisioned token.
            credentials.AccessToken = GetCredential(secret_environment, "access_token", false);
            return true;
        }
    }

    /* ============================================================================================================== */

    const WebullEnvironmentConfig& GetWebullEnvironmentConfig(WebullEnvironment environment) {
        return environment == WebullEnvironment::Live ? LiveConfig : SandboxConfig;
    }

    /* ============================================================================================================== */

    std::string BuildWebullSubscriptionBody(const std::string& session_id) {
        Common::JsonUtility body;
        body.Set("session_id", session_id);
        body.Set("symbols", std::vector<std::string>{"SPY"});
        body.Set("category", "US_ETF");
        body.Set("sub_types", std::vector<std::string>{"QUOTE"});
        body.Set("grab", "true");
        body.Set("overnight_required", false);
        return body.ToString();
    }

    /* ============================================================================================================== */

    std::string GenerateWebullSignature(const std::string& path, const std::string& body,
                                        const std::string& app_key, const std::string& app_secret,
                                        const std::string& host, const std::string& timestamp,
                                        const std::string& nonce,
                                        const std::map<std::string, std::string>& query_parameters) {
        // Webull signs: URL-encode(path & sorted "key=value" pairs joined by '&' & uppercase-hex MD5(body)),
        // using HMAC-SHA1 keyed with app_secret + "&", then base64. The signed pairs are the query parameters
        // plus the signing headers below.
        std::array<unsigned char, EVP_MAX_MD_SIZE> bodyMd5{};
        unsigned bodyMd5Length = 0;
        if (EVP_Digest(body.data(), body.size(), bodyMd5.data(), &bodyMd5Length, EVP_md5(), nullptr) != 1) return {};

        // std::map keeps the pairs sorted by key, as the signature requires.
        std::map<std::string, std::string> signedValues = query_parameters;
        signedValues["host"] = host;
        signedValues["x-app-key"] = app_key;
        signedValues["x-signature-algorithm"] = SignatureAlgorithm;
        signedValues["x-signature-nonce"] = nonce;
        signedValues["x-signature-version"] = SignatureVersion;
        signedValues["x-timestamp"] = timestamp;

        std::string joinedPairs;
        for (const auto& [key, value] : signedValues) {
            if (joinedPairs.empty() == false) joinedPairs += '&';
            joinedPairs += key + "=" + value;
        }
        const std::string stringToSign = path + "&" + joinedPairs + "&" + HexUpper(bodyMd5.data(), bodyMd5Length);
        const std::string encoded = SimpleCurlWrapper::EncodeUrl(stringToSign);

        std::string hmacKey = app_secret + "&";
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned digestLength = 0;
        const unsigned char* hmacResult = HMAC(EVP_sha1(), hmacKey.data(), static_cast<int>(hmacKey.size()),
                                               reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(),
                                               digest.data(), &digestLength);
        Cleanse(hmacKey);
        if (hmacResult == nullptr) return {};

        // Large enough for base64 of EVP_MAX_MD_SIZE (64) bytes: 88 characters plus the terminator.
        std::array<unsigned char, 128> base64{};
        const int base64Length = EVP_EncodeBlock(base64.data(), digest.data(), static_cast<int>(digestLength));
        if (base64Length <= 0) return {};
        return std::string(reinterpret_cast<char*>(base64.data()), static_cast<std::size_t>(base64Length));
    }

    /* ============================================================================================================== */

    WebullStreamingClient::~WebullStreamingClient() { Stop(); }

    /* ============================================================================================================== */

    bool WebullStreamingClient::Start(WebullEnvironment environment) {
        std::lock_guard lock(Mutex);

        if (Running) {
            Logger::Warning("A Webull streaming session is already active", true);
            return false;
        }

        // Reap a worker that has already finished. Joining while holding Mutex cannot deadlock: once Running is
        // false the worker has released Mutex for the last time.
        if (Worker.joinable()) Worker.join();

        StopRequestedFlag = false;
        Running = true;

        Logger::Info(std::string("Webull streaming operation requested; environment=") + GetWebullEnvironmentConfig(environment).Name, true);
        Worker = std::thread(&WebullStreamingClient::Run, this, environment);
        return true;
    }

    /* ============================================================================================================== */

    void WebullStreamingClient::Stop() {
        RequestStop();
        if (Worker.joinable()) Worker.join();
    }

    /* ============================================================================================================== */

    void WebullStreamingClient::RequestStop() {
        {
            std::lock_guard lock(Mutex);
            if (Running == false && Worker.joinable() == false) return;
            StopRequestedFlag = true;
        }
        StopCondition.notify_all();
    }

    /* ============================================================================================================== */

    bool WebullStreamingClient::IsRunning() const {
        std::lock_guard lock(Mutex);
        return Running;
    }

    /* ============================================================================================================== */

    bool WebullStreamingClient::WaitForStop(std::chrono::seconds timeout) {
        std::unique_lock lock(Mutex);
        return StopCondition.wait_for(lock, timeout, [this] { return StopRequestedFlag; });
    }

    /* ============================================================================================================== */

    bool WebullStreamingClient::StopRequested() const {
        std::lock_guard lock(Mutex);
        return StopRequestedFlag;
    }

    /* ============================================================================================================== */

    void WebullStreamingClient::Run(WebullEnvironment environment) {
        const WebullEnvironmentConfig& config = GetWebullEnvironmentConfig(environment);
        Logger::Info(std::string("Webull environment selected: ") + config.Name, true);

        WebullCredentials credentials;
        if (LoadCredentials(config, credentials)) {
            std::chrono::seconds backoff = InitialBackoff;

            while (StopRequested() == false) {
                if (RunSession(config, credentials, backoff) == SessionOutcome::GiveUp || StopRequested()) break;

                // Webull does not restore subscriptions after reconnect; the next session uses a fresh session ID.
                Logger::Warning(std::format("Webull reconnect attempt scheduled in {} seconds", backoff.count()), true);
                if (WaitForStop(backoff)) break;

                backoff = std::min(backoff * 2, MaxBackoff);
            }
        }

        // Reset both flags so the client can be started again; this is the worker's last use of Mutex.
        {
            std::lock_guard lock(Mutex);
            Running = false;
            StopRequestedFlag = false;
        }

        Logger::Info("Webull stream stopped; resources cleaned up", true);
    }

    /* ============================================================================================================== */

    WebullStreamingClient::SessionOutcome WebullStreamingClient::RunSession(const WebullEnvironmentConfig& config,
                                                                            const WebullCredentials& credentials,
                                                                            std::chrono::seconds& backoff) {
        // The MQTT client ID doubles as the session ID the HTTP subscription is bound to.
        const std::string sessionId = NewRandomHexId();
        const std::string uri = std::format("ssl://{}:{}", config.MqttHost, MqttPort);
        Logger::Info("Webull MQTT connection attempt to " + uri, true);

        try {
            MqttWrapper mqtt(uri, sessionId);

            // Runs on the Paho callback thread.
            mqtt.SetMessageHandler(
                [this](const std::string &topic, const std::string &payload) {
                    if (topic == "quote" && this->QuoteStreamCallback) {
                        std::optional<WebullQuote> quote = ParseWebullQuote(payload);
                        if (quote) {
                            this->QuoteStreamCallback(std::move(*quote));
                        }
                        else {
                            Logger::Info("Failed to parse Webull quote payload.", true);
                        }
                    }
                }
            );
            mqtt.SetConnectionLostHandler([] { Logger::Warning("Webull MQTT connection lost", true); });
            mqtt.Connect({.UserName = credentials.AppKey, .Password = MqttPassword, .KeepAlive = MqttKeepAlive});

            // Webull binds the HTTP subscription to this already-connected MQTT client ID.
            Logger::Info("Webull MQTT connected; awaiting HTTP subscription", true);

            const SubscriptionResult subscribed = PostSubscription(config, credentials, sessionId, SubscriptionAction::Subscribe);
            LogSubscription("subscribe", subscribed);

            if (!subscribed) {
                mqtt.Disconnect();
                return IsPermanentFailure(subscribed.Kind) ? SessionOutcome::GiveUp : SessionOutcome::Reconnect;
            }

            Logger::Info("Webull subscription accepted; waiting for market-data messages", true);
            backoff = InitialBackoff;

            // Poll the connection so a dropped broker link ends the session even without a stop request.
            while (WaitForStop(ConnectionPollInterval) == false && mqtt.IsConnected()) {}

            // Normally reached after a stop request. If the link dropped, skip the unsubscribe; the next session
            // subscribes again under a new session ID.
            if (mqtt.IsConnected()) {
                LogSubscription("unsubscribe", PostSubscription(config, credentials, sessionId, SubscriptionAction::Unsubscribe));
                mqtt.Disconnect();
            }
        } catch (const MqttException& error) {
            Logger::Error("Webull MQTT connection/stream failure; broker reason=" + std::to_string(error.ReasonCode), true);
            if (IsPermanentMqttFailure(error.ReasonCode)) {
                Logger::Error("Webull MQTT rejected the protocol or application credentials; stopping retries", true);
                return SessionOutcome::GiveUp;
            }
        } catch (const std::exception&) {
            Logger::Error("Webull streaming operation failed", true);
        }

        return SessionOutcome::Reconnect;
    }

    /* ============================================================================================================== */

    void WebullStreamingClient::SetQuoteStreamCallback(const std::function<void(WebullQuote)> &callback) {
        this->QuoteStreamCallback = callback;
    }

    /* ============================================================================================================== */
}
