// logger.cpp
// Implementation of the Logger class.

#include "logger.hpp"
#include "datetime.hpp"
#include "storage.hpp"
#include "../ui/ui.hpp"

#include <stdexcept>

namespace fs = std::filesystem;

namespace {
    // Severity labels as they appear in log lines.
    std::string LevelLabel(const Logger::Level level) {
        switch (level) {
            case Logger::Level::Debug: return "DEBUG";
            case Logger::Level::Info: return "INFO";
            case Logger::Level::Warning: return "WARN";
            case Logger::Level::Error: return "ERROR";
        }
        return "";
    }
}

fs::path Logger::CurrentLogFilePath() {
    return LogDir / (Common::DateTime::GetCurrentDateTime().ToString_Date() + ".log");
}

void Logger::Start() {
    Logger::SetConsoleRefreshCallback([] {
        UI::Get().Refresh();
    });

    if (Running == false) {
        Running = true;
        if (Common::Storage::FileExists(LogDir) == false && Common::Storage::CreateDirectory(LogDir) == false) {
            throw std::runtime_error(
                "Failed to create log directory: " + LogDir.string()
            );
        }

        const fs::path logFilePath = CurrentLogFilePath();
        LogFile.open(logFilePath, std::ios::app);

        if (LogFile.is_open() == false) {
            throw std::runtime_error(
                "Failed to open log file: " + logFilePath.string()
            );
        }

        WorkerThread = std::thread(&Logger::ProcessQueue);
    }
}

void Logger::Stop() {
    {
        std::lock_guard lock(Mutex);
        Running = false;
    }

    Cv.notify_one();

    if (WorkerThread.joinable()) {
        WorkerThread.join();
    }

    {
        std::lock_guard lock(FileMutex);
        LogFile.flush();
        LogFile.close();
    }
}

bool Logger::ClearCurrentLogFile() {
    const fs::path logFilePath = CurrentLogFilePath();
    std::scoped_lock lock(Mutex, FileMutex);

    // Discard messages queued before the user's clear action so they cannot
    // be written back into the newly emptied file afterward.
    while (MessageQueue.empty() == false) MessageQueue.pop();
    ++LogGeneration;

    if (LogFile.is_open()) {
        LogFile.flush();
        LogFile.close();
    }

    std::ofstream cleared(logFilePath, std::ios::out | std::ios::trunc);
    if (cleared.is_open() == false) return false;
    cleared.close();

    if (Running) {
        LogFile.open(logFilePath, std::ios::out | std::ios::app);
        if (LogFile.is_open() == false) return false;
    }

    return true;
}

void Logger::ProcessQueue() {
    while (true) {
        std::unique_lock queueLock(Mutex);

        Cv.wait(queueLock, [] {
            return MessageQueue.empty() == false || Running == false;
        });

        // Keep draining after Stop() so every message accepted before it is written.
        if (Running == false && MessageQueue.empty()) {
            break;
        }

        LogStruct log = std::move(MessageQueue.front());
        MessageQueue.pop();

        // Format without holding the lock so producers are not blocked.
        queueLock.unlock();

        const std::string time = Common::DateTime::GetCurrentDateTime().ToString_Time();
        const std::string formatted = "[" + time + "] [" + LevelLabel(log.Level) + "] " + log.Message;

        {
            std::scoped_lock fileLock(Mutex, FileMutex);
            // A clear happened after this message was queued; drop it from file and console.
            if (log.Generation != LogGeneration) continue;
            if (LogFile.is_open()) LogFile << formatted << '\n';
        }

        if (log.LogToConsole) {
            std::lock_guard consoleLock(Mutex);

            ConsoleMessages.push_back(formatted);

            if (ConsoleMessages.size() > MAX_CONSOLE_MESSAGES) {
                ConsoleMessages.pop_front();
            }

            if (ConsoleRefreshCallback) {
                ConsoleRefreshCallback();
            }
        }
    }
}

void Logger::Debug(const std::string& message, const bool& logToConsole) {
    Log(Level::Debug, message, logToConsole);
}

void Logger::Info(const std::string& message, const bool& logToConsole) {
    Log(Level::Info, message, logToConsole);
}

void Logger::Warning(const std::string& message, const bool& logToConsole) {
    Log(Level::Warning, message, logToConsole);
}

void Logger::Error(const std::string& message, const bool& logToConsole) {
    Log(Level::Error, message, logToConsole);
}

void Logger::Log(const Level level, const std::string& message, const bool& logToConsole) {
    {
        std::lock_guard lock(Mutex);
        const LogStruct log {
            .Level = level,
            .Message = message,
            .LogToConsole = logToConsole,
            .Generation = LogGeneration
        };
        MessageQueue.push(log);
    }

    Cv.notify_one();
}

std::vector<std::string> Logger::GetConsoleMessages() {
    std::lock_guard lock(Mutex);
    return {
        ConsoleMessages.begin(),
        ConsoleMessages.end()
    };
}

void Logger::SetConsoleRefreshCallback(std::function<void()> callback) {
    ConsoleRefreshCallback = std::move(callback);
}
