// logger.hpp
// Asynchronous application logger. Messages are appended to a daily file
// storage/logs/YYYY-MM-DD.log (relative to the working directory) and can
// optionally be mirrored to the UI console.

#pragma once

#include <filesystem>
#include <mutex>
#include <condition_variable>
#include <string>
#include <thread>
#include <queue>
#include <fstream>
#include <deque>
#include <vector>
#include <functional>
#include <cstdint>

/**
 * @brief Queues log messages for daily files and the UI console on a background worker.
 *
 * All state is static. Call Start() once before logging and Stop() before exit; Stop()
 * drains the queue so no accepted message is lost. Messages logged before Start() are
 * queued and written once the worker runs.
 */
class Logger{
public:
    // MEMBERS

    /**
     * @brief Severity written as DEBUG, INFO, WARN or ERROR in each log line.
     */
    enum class Level {
        Debug,
        Info,
        Warning,
        Error
    };

    /**
     * @brief Carries one queued log message and its console generation.
     */
    struct LogStruct {
        // MEMBERS

        Level Level;
        std::string Message;

        /** @brief Also show the message in the UI console. */
        bool LogToConsole = false;

        /** @brief LogGeneration when queued; stale generations are dropped after a clear. */
        std::uint64_t Generation = 0;
    };

    // CONSTRUCTOR
    Logger() = delete;

    // METHODS

    /**
     * @brief Open today's log file and start the worker thread.
     *
     * Also routes console refreshes to the UI singleton. Calls while already running
     * only reinstall that callback.
     *
     * @throws std::runtime_error If the log directory or file cannot be created or opened.
     */
    static void Start();

    /** @brief Drain queued messages, stop the worker thread and close the log file. */
    static void Stop();

    /**
     * @brief Truncate today's log file and discard messages that have not been written yet.
     *
     * @return false if the file could not be truncated or reopened.
     */
    static bool ClearCurrentLogFile();

    static void Debug(const std::string& message, const bool &logToConsole = false);
    static void Info(const std::string& message, const bool& logToConsole = false);
    static void Warning(const std::string& message, const bool& logToConsole = false);
    static void Error(const std::string& message, const bool& logToConsole = false);

    /** @brief The most recent console messages, oldest first. */
    static std::vector<std::string> GetConsoleMessages();

private:
    // MEMBERS

    /** @brief Number of formatted lines retained for the UI console. */
    static inline constexpr std::size_t MAX_CONSOLE_MESSAGES = 9;

    /** @brief Log directory, relative to the working directory. */
    static inline std::filesystem::path LogDir = "storage/logs";

    /** @brief Guards MessageQueue, ConsoleMessages, Running and LogGeneration. */
    static inline std::mutex Mutex;

    /** @brief Guards LogFile. Lock after Mutex (or with it via std::scoped_lock). */
    static inline std::mutex FileMutex;

    /** @brief Wakes the worker when a message is queued or Running is cleared. */
    static inline std::condition_variable Cv;

    static inline std::queue<LogStruct> MessageQueue;

    /** @brief Bounded to MAX_CONSOLE_MESSAGES formatted lines. */
    static inline std::deque<std::string> ConsoleMessages;

    static inline std::thread WorkerThread;
    static inline std::ofstream LogFile;
    static inline bool Running = false;

    /**
     * @brief Incremented by ClearCurrentLogFile so messages queued before the clear,
     * including one the worker has already dequeued, are not written afterward.
     */
    static inline std::uint64_t LogGeneration = 0;

    /** @brief Invoked after a console message is added, while Mutex is held. */
    static inline std::function<void()> ConsoleRefreshCallback;

    // METHODS
    static void SetConsoleRefreshCallback(std::function<void()> callback);

    static void Log(Level level, const std::string& message, const bool& logToConsole = false);

    /** @brief Path of today's log file. */
    static std::filesystem::path CurrentLogFilePath();

    /** @brief Worker thread body: formats and writes queued messages until stopped and drained. */
    static void ProcessQueue();
};
