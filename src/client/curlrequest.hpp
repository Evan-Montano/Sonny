// curlrequest.hpp
// Class to be used while making requests using the simple curl wrapper.

#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Client {

    /**
     * @brief Outcome of SimpleCurlWrapper::ExecuteHttpRequest. Any transport failure maps to UNKNOWN;
     * the HTTP status and error text are available on the request through GetResponseCode() and GetErrorMessage().
     */
    enum class CurlRequestEnum {
        SUCCESS,
        UNKNOWN
    };

    using ParamMap = std::unordered_map<std::string, std::string>;
    using HeaderMap = std::unordered_map<std::string, std::string>;

    /**
     * @brief Owns an HTTP request, its response, and callbacks used by the curl clients.
     * A request is not thread-safe; it must only be executed by one wrapper call at a time.
     */
    class CurlRequest {
    public:
        // CONSTRUCTOR
        CurlRequest(std::string uri);

        // DESTRUCTOR
        ~CurlRequest();

        // METHODS
        void AddHeader(const std::string &key, const std::string &value);
        void AddHeader(const HeaderMap &kvp);
        void RemoveHeader(const std::string &key);
        void ClearHeaders();
        void AddParam(const std::string &key, const std::string &value);
        void AddParam(const ParamMap &kvp);
        void RemoveParam(const std::string &key);
        void ClearParams();

        /**
         * @brief Clear headers, query parameters, callback, body, and timeouts. The base URI is kept.
         */
        void Reset();

        /**
         * @brief Set the function that receives the complete response body after a successful request.
         * Without a callback the curl path falls back to libcurl's default writer (stdout) and the
         * browser path discards the body.
         */
        void SetCallback(const std::function<void(std::string)> &cb);
        void RemoveCallback();
        void InvokeCallback(const std::string &data);
        void ReassignUri(const std::string &uri);

        /**
         * @brief Build the base URI followed by "?key=value&..." for every query parameter.
         * Parameters are appended as given, without URL encoding, in unspecified (hash map) order.
         *
         * @return Reference to the rebuilt URI, valid until the next call or the next change to the URI or parameters.
         */
        std::string& GetFormattedUri();
        const HeaderMap& GetHeaders() const;

        /**
         * @brief Set a request body. A request with a body is sent as a POST.
         * Not supported when the wrapper executes requests in a browser.
         */
        void SetBody(std::string body);
        const std::string& GetBody() const;
        bool HasBody() const;

        /**
         * @brief Limit how long the request may take. Zero leaves the libcurl default (no limit).
         *
         * @param total Limit for the entire transfer.
         * @param connect Limit for the connection phase only.
         */
        void SetTimeouts(std::chrono::seconds total, std::chrono::seconds connect);
        std::chrono::seconds GetTimeout() const;
        std::chrono::seconds GetConnectTimeout() const;

        /**
         * @brief Store the outcome of the last execution. Called by the wrapper after each request.
         *
         * @param responseCode HTTP status returned by the server, or 0 if none was received.
         * @param errorMessage Transport error description, or empty on success.
         */
        void RecordResult(long responseCode, std::string errorMessage);
        long GetResponseCode() const;
        const std::string& GetErrorMessage() const;

        /**
         * @brief Buffer one chunk of the response body. Called by the wrapper as data arrives.
         */
        void AppendResponse(std::string_view chunk) {
            this->_response += chunk;
        }

        /**
         * @brief Hand the buffered response to the callback, then discard (and wipe, if sensitive) the buffer.
         */
        void FinishResponse() {
            if (this->CallbackSet && this->Callback) {
                this->InvokeCallback(this->_response);
            }
            if (this->SensitiveData) {
                WipeString(this->_response);
            }
            this->_response.clear();
        }

        /**
         * @brief Overwrite a string's bytes so they do not linger in freed memory.
         */
        static void WipeString(std::string &value);

        // MEMBERS

        /**
         * @brief When true, the wrapper calls Reset() after executing the request, success or failure.
         */
        bool ClearSettingsAfterUse = false;

        /**
         * @brief True while a callback is registered. The wrapper only buffers the response body when set.
         */
        bool CallbackSet = false;

        /**
         * @brief When true, header values, the body, and buffered responses are wiped from memory
         * once they are no longer needed. Use for requests that carry credentials.
         */
        bool SensitiveData = false;

    private:
        // METHODS
        void WipeSensitiveData();

        // MEMBERS
        std::string Uri;

        /**
         * @brief Storage for the last GetFormattedUri() result so it can be returned by reference.
         * Cleared whenever the URI or parameters change so a stale value is never left behind.
         */
        std::string FormattedUri;

        /**
         * @brief Response bytes received so far for the request in flight.
         */
        std::string _response;
        std::string Body;
        HeaderMap HeaderDictionary;
        ParamMap ParameterDictionary;
        std::function<void(std::string)> Callback = nullptr;
        std::chrono::seconds Timeout{0};
        std::chrono::seconds ConnectTimeout{0};
        long ResponseCode = 0;
        std::string ErrorMessage;
    };

}
