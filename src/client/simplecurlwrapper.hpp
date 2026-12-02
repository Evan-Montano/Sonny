// simplecurlwrapper.hpp
// A simple wrapper around libcurl for making requests.

#pragma once

#include "curlrequest.hpp"

#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <string_view>

namespace Client {

    /**
     * @brief Executes HTTP requests through curl or the owned browser worker.
     * One instance may be shared between threads; requests are executed one at a time.
     */
    class SimpleCurlWrapper {
    public:
        // CONSTRUCTOR

        /**
         * @brief Create the curl handle and, when executeInBrowser is set, start the browser worker
         * and block until it reports ready.
         *
         * @throws std::runtime_error or std::system_error if curl or the browser worker cannot be started.
         */
        SimpleCurlWrapper(bool executeInBrowser = false);

        // DESTRUCTOR
        ~SimpleCurlWrapper();

        // METHODS

        /**
         * @brief Execute the request and deliver the response body to its callback.
         * Requests with a body are sent as POST on the curl path; the browser path always issues a GET.
         *
         * @return SUCCESS when the transfer completed. A non-2xx HTTP status is still SUCCESS on the curl path;
         * check request.GetResponseCode(). The browser path records a response code of 0.
         */
        CurlRequestEnum ExecuteHttpRequest(CurlRequest &request);

        /**
         * @brief Percent-encode every byte of value except unreserved characters (RFC 3986).
         *
         * @return The encoded string, or an empty string if curl could not allocate a handle.
         */
        static std::string EncodeUrl(std::string_view value);

        // MEMBERS

        /**
         * @brief Boolean to control whether the incoming requests need to be executed in a live browser instance.
         * When true, a live browser running via a javascript process is active for the lifecycle of this object.
         */
        const bool ExecuteInBrowser;

    private:
        // MEMBERS

        /**
         * @brief Child node process that runs browserclient.js; defined in the .cpp.
         */
        class BrowserProcess;

        /**
         * @brief Reusable easy handle. Reset before every request so options never leak between requests.
         */
        CURL *CurlHandle;

        /**
         * @brief Only created when ExecuteInBrowser is true.
         */
        std::unique_ptr<BrowserProcess> BrowserWorker;

        /**
         * @brief Serializes ExecuteHttpRequest. Neither the curl easy handle nor the browser pipe
         * protocol supports concurrent requests.
         */
        std::mutex ExecutionMutex;
    };

}
