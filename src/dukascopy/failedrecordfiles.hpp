// failedrecordfiles.hpp
// Tracks unsuccessful daily exports so missing-only downloads do not repeat them.

#pragma once

#include "common/jsonutil.hpp"
#include "common/storage.hpp"

#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Dukascopy {

    /**
     * @brief Persists failed daily record filenames so missing-only downloads can skip them.
     * The file is JSON: {"failed_record_files": ["yyyy-mm-dd.rec", ...]}.
     */
    class FailedRecordFiles {
    public:
        // CONSTRUCTOR

        /**
         * @brief Load the persisted failures, starting empty when the tracking file is absent.
         * @throws std::invalid_argument If the tracking file exists but is not valid JSON.
         */
        explicit FailedRecordFiles(std::filesystem::path path) : Path(std::move(path)) {
            if (Common::Storage::FileExists(Path)) {
                const auto files = Common::JsonUtility::FromFile(Path).Get<std::vector<std::string>>(JSON_KEY);
                Files.insert(files.begin(), files.end());
            }
        }

        // METHODS

        /** @brief Skip known failures only when keeping existing records; full downloads retry them. */
        bool ShouldSkip(const std::string& recordFile, const bool replaceExisting) const {
            return !replaceExisting && Files.contains(recordFile);
        }

        /** @brief Persist a failed daily record creation immediately. */
        void MarkFailed(const std::string& recordFile) { SetFailed(recordFile, true); }

        /** @brief Remove a recovered day from the persisted failure set. */
        void ClearFailure(const std::string& recordFile) { SetFailed(recordFile, false); }

    private:
        // MEMBERS

        /** @brief JSON key holding the failed filenames. Changing it orphans existing tracking files. */
        static constexpr const char* JSON_KEY = "failed_record_files";

        /** @brief Location of the failure tracking JSON file. */
        std::filesystem::path Path;

        /** @brief Failed record filenames, deduplicated and sorted for persistence. */
        std::set<std::string> Files;

        // METHODS

        /**
         * @brief Adds or removes one failure and saves the whole set, skipping the write when nothing changes.
         * @throws std::filesystem::filesystem_error If saving fails; the in-memory set is then left unchanged.
         */
        void SetFailed(const std::string& recordFile, const bool failed) {
            if (Files.contains(recordFile) == failed) return;

            // Commit to disk before updating memory, so a failed save cannot silently lose a failure.
            auto updated = Files;
            if (failed) updated.insert(recordFile);
            else updated.erase(recordFile);

            Common::JsonUtility json;
            json.Set(JSON_KEY, std::vector<std::string>(updated.begin(), updated.end()));
            Common::Storage::WriteFileAtomically(Path, json.ToString());
            Files = std::move(updated);
        }
    };

}
