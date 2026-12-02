// webullstream.hpp
// Keeps Webull environment and stream lifecycle decisions out of the UI.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Client {

    /**
     * @brief Represents a quoted price and the available size at that level.
     */
    struct WebullPriceLevel {
        // MEMBERS

        double Price{};
        double Size{};
    };

    /**
     * @brief Contains a decoded Webull quote and its timestamped order-book levels.
     */
    struct WebullQuote {
        // MEMBERS

        std::string Symbol;
        std::string InstrumentId;

        /**
         * @brief Quote time in Unix epoch milliseconds, as reported by Webull.
         */
        std::int64_t TimestampMs{};

        /**
         * @brief Trading session label reported by Webull (for example "RTH"). Passed through unvalidated.
         */
        std::string Session;

        /**
         * @brief Order-book levels in the order Webull sent them. Either side may be empty.
         */
        std::vector<WebullPriceLevel> Asks;
        std::vector<WebullPriceLevel> Bids;
    };


    /**
     * @brief Enum class to identify if we are running within a sandbox, or the user's real webull trading account.
     */
    enum class WebullEnvironment { Live, Sandbox };

    /**
     * @brief Endpoints and credential scope for one Webull environment.
     */
    struct WebullEnvironmentConfig {
        // MEMBERS

        WebullEnvironment Environment;

        /**
         * @brief Label used in log messages.
         */
        const char* Name;

        /**
         * @brief Host for the signed HTTP subscribe and unsubscribe requests.
         */
        const char* ApiHost;

        /**
         * @brief Host of the MQTT broker that delivers quotes.
         */
        const char* MqttHost;

        /**
         * @brief Secret Service scope the credentials for this environment are stored under.
         */
        const char* SecretEnvironment;
    };

    /**
     * @brief Return the fixed endpoints for an environment. The result refers to static storage.
     */
    const WebullEnvironmentConfig& GetWebullEnvironmentConfig(WebullEnvironment environment);

    /**
     * @brief Build the compact JSON body that subscribes (or unsubscribes) the given MQTT session to SPY quotes.
     *
     * @param session_id MQTT client ID of the connection that should receive the quotes.
     */
    std::string BuildWebullSubscriptionBody(const std::string& session_id);

    /**
     * @brief Compute the x-signature header value for a Webull OpenAPI request (HMAC-SHA1, signature version 1.0).
     *
     * @param path Request path, without host or query string.
     * @param body Exact request body bytes that will be sent.
     * @param timestamp Value sent in x-timestamp.
     * @param nonce Value sent in x-signature-nonce.
     * @param query_parameters Query string parameters, which are also signed.
     * @return Base64 signature, or an empty string if hashing failed.
     */
    std::string GenerateWebullSignature(const std::string& path, const std::string& body,
                                        const std::string& app_key, const std::string& app_secret,
                                        const std::string& host, const std::string& timestamp,
                                        const std::string& nonce,
                                        const std::map<std::string, std::string>& query_parameters = {});

    /**
     * @brief Subscription HTTP Request status types.
     */
    enum class SubscriptionResultKind { Success, AuthenticationFailure, PermissionFailure, InvalidRequest, TransportFailure, ServerFailure };

    /**
     * @brief Reports the outcome and diagnostic of a Webull subscription request.
     */
    struct SubscriptionResult {
        // MEMBERS

        SubscriptionResultKind Kind = SubscriptionResultKind::TransportFailure;

        /**
         * @brief HTTP status, or 0 if no response was received.
         */
        long HttpStatus = 0;

        /**
         * @brief Log-safe description of the failure; empty on success. Never contains raw response bodies or secrets.
         */
        std::string Diagnostic;

        // OPERATORS

        explicit operator bool() const noexcept { return Kind == SubscriptionResultKind::Success; }
    };

    // Defined in webullstream.cpp so credential handling stays private to the streaming implementation.
    struct WebullCredentials;

    /**
     * @brief Manages one Webull market-data stream and its worker lifetime.
     *
     * Public methods are called from the owner's (UI) thread. Run() executes on Worker, and the quote callback
     * executes on the MQTT library's callback thread.
     */
    class WebullStreamingClient {
    public:
        // CONSTRUCTOR

        /**
         * @brief Construct a stopped streaming client.
         */
        WebullStreamingClient() = default;

        /**
         * @brief Prevent copying the worker and its connection ownership.
         */
        WebullStreamingClient(const WebullStreamingClient&) = delete;

        /**
         * @brief Prevent assigning another client's worker and connection ownership.
         */
        WebullStreamingClient& operator=(const WebullStreamingClient&) = delete;

        // DESTRUCTOR

        /**
         * @brief Stop the stream and wait for its worker to release resources.
         */
        ~WebullStreamingClient();

        // METHODS

        /**
         * @brief Start a stream for the selected environment.
         *
         * @param environment Live or sandbox.
         * @return true if a worker was started; false if one is already active.
         */
        bool Start(WebullEnvironment environment);

        /**
         * @brief Request shutdown without waiting on network cleanup.
         */
        void RequestStop();

        /**
         * @brief Request shutdown and wait for the worker to finish cleanup.
         */
        void Stop();

        /**
         * @brief Check whether the streaming worker is active.
         *
         * @return true while the worker is active.
         */
        bool IsRunning() const;

        /**
         * @brief Set the function that receives every successfully decoded quote.
         * Must be called before Start(): the callback is read on the MQTT callback thread without locking.
         *
         * @param callback Receives each quote by value; invoked on the MQTT callback thread, so it should return quickly.
         */
        void SetQuoteStreamCallback(const std::function<void(WebullQuote)> &callback);

    private:
        // MEMBERS

        /**
         * @brief What the reconnect loop should do after a stream session ends.
         */
        enum class SessionOutcome { Reconnect, GiveUp };

        // METHODS

        /**
         * @brief Run connection, subscription, and reconnect work on the owned worker.
         *
         * @param environment Environment selected by the caller.
         */
        void Run(WebullEnvironment environment);

        /**
         * @brief Connect once, subscribe, and stream until the connection drops or shutdown is requested.
         *
         * @param config Endpoints for the selected environment.
         * @param credentials Signing credentials for the selected environment.
         * @param backoff Reconnect delay; reset once a subscription is accepted.
         * @return Whether another connection attempt can succeed.
         */
        SessionOutcome RunSession(const WebullEnvironmentConfig& config, const WebullCredentials& credentials,
                                  std::chrono::seconds& backoff);

        /**
         * @brief Block until shutdown is requested or the timeout elapses.
         *
         * @return true if shutdown was requested.
         */
        bool WaitForStop(std::chrono::seconds timeout);

        /**
         * @brief Check whether shutdown was requested without waiting.
         */
        bool StopRequested() const;

        // MEMBERS

        /**
         * @brief Protects StopRequestedFlag and Running, which the UI thread and the worker both access.
         * Start() and RequestStop() also inspect Worker under it; Stop() joins Worker without it.
         */
        mutable std::mutex Mutex;

        /**
         * @brief Notified when StopRequestedFlag is set, interrupting reconnect and connection-poll waits.
         */
        std::condition_variable StopCondition;

        /**
         * @brief Owns the connection and callback lifecycle.
         */
        std::thread Worker;

        /**
         * @brief Signals the worker to leave its loop and clean up.
         */
        bool StopRequestedFlag = false;

        /**
         * @brief Prevents duplicate stream workers from running concurrently.
         */
        bool Running = false;

        /**
         * @brief Receives each decoded quote. Set before Start(); read on the MQTT callback thread.
         */
        std::function<void(WebullQuote)> QuoteStreamCallback = nullptr;
    };
}
