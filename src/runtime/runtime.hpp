// runtime.hpp
// Orchestrates the long-running live services (the Webull quote stream and the prediction loop)
// for as long as their UI view is open.

#pragma once

#include "../client/webullstream.hpp"
#include "predictionanalytics.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace Runtime {

    /**
     * @brief Connects a live or replay observation provider to the forecast engine and runtime view.
     */
    class Orchestrator {
    public:
        // CONSTRUCTOR

        Orchestrator(const Client::WebullEnvironment environment);
        Orchestrator(const Orchestrator&) = delete;
        Orchestrator& operator=(const Orchestrator&) = delete;

        // DESTRUCTOR

        ~Orchestrator();

        // METHODS

        /**
         * @brief Show the quote view, start the stream, and run the prediction loop until Escape is pressed.
         * Blocks the calling (operation) thread for the lifetime of the view.
         */
        void Run(bool offline = false);

        /**
         * @brief Ask Run to finish. Safe to call from any thread.
         */
        void RequestStop();

    private:
        // MEMBERS

        /**
         * @brief Minimum time between quote-panel redraws; quotes arrive far faster than the UI needs.
         */
        static constexpr std::chrono::milliseconds QUOTE_VIEW_REFRESH_INTERVAL{200};

        /**
         * @brief Member to track the environment type.
         *
         */
        Client::WebullEnvironment EnvironmentType;

        /**
         * @brief Webull tcp client to deliver raw quote data streams.
         * Only one instance can be running per obj.
         */
        Client::WebullStreamingClient QuoteClient;

        /**
         * @brief Atomic wrapper to control the lifetime of the orchestrator in unison with the UI.
         *
         */
        std::atomic<bool> Running = false;

        /**
         * @brief Paired with StopSignal so RequestStop can wake the prediction loop immediately.
         */
        std::mutex StopMutex;

        /**
         * @brief Wakes the prediction loop's wait when a stop is requested.
         */
        std::condition_variable StopSignal;

    };

    /**
     * @brief Initializes the sandbox-version orchestrator which will live in the scope of this method.
     *
     */
    void BeginSandboxRuntime();
    void BeginOfflineRuntime();
}
