// storage.cpp
// Filesystem helper and Settings implementations.

#include "storage.hpp"
#include "logger.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Common {
    namespace Storage {

        bool FileExists(const std::filesystem::path& path) {
            return std::filesystem::exists(path);
        }

        bool IsFileEmpty(const std::filesystem::path &path) {
            return std::filesystem::is_empty(path);
        }

        void DeleteFile(const std::filesystem::path &path) {
            try {
                if (FileExists(path))
                    std::filesystem::remove(path);
            }
            catch (const std::filesystem::filesystem_error &error) {
                Logger::Error(std::format("Error while deleting file at path {}: {}", path.string(), error.what()), true);
            }
        }

        void CreateFile(const std::filesystem::path &path) {
            // std::ofstream reports failure through its state rather than by throwing.
            std::ofstream file(path);
        }

        void DeleteDirectory(const std::filesystem::path &path) {
            try {
                std::filesystem::remove_all(path);
            }
            catch (const std::filesystem::filesystem_error &error) {
                Logger::Error(std::format("Error while deleting directory at path {}: {}", path.string(), error.what()), true);
            }
        }

        bool CreateDirectory(const std::filesystem::path &path) {
            return std::filesystem::create_directories(path);
        }

        bool FileExists(const std::filesystem::path &path, std::error_code &error) noexcept {
            return std::filesystem::exists(path, error);
        }

        bool DeleteFile(const std::filesystem::path &path, std::error_code &error) noexcept {
            return std::filesystem::remove(path, error);
        }

        bool CreateDirectory(const std::filesystem::path &path, std::error_code &error) {
            return std::filesystem::create_directories(path, error);
        }

        void RenameFile(const std::filesystem::path &from, const std::filesystem::path &to) {
            std::filesystem::rename(from, to);
        }

        void RenameFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &error) noexcept {
            std::filesystem::rename(from, to, error);
        }

        std::uintmax_t FileSize(const std::filesystem::path &path, std::error_code &error) noexcept {
            return std::filesystem::file_size(path, error);
        }

        std::ifstream OpenInputFile(const std::filesystem::path &path, const std::ios::openmode mode) {
            return std::ifstream(path, mode);
        }

        std::ofstream OpenOutputFile(const std::filesystem::path &path, const std::ios::openmode mode) {
            return std::ofstream(path, mode);
        }

        std::string ReadFile(const std::filesystem::path &path) {
            auto file = OpenInputFile(path, std::ios::binary | std::ios::ate);
            if (!file.is_open()) {
                throw std::runtime_error("Unable to open file for reading: " + path.string());
            }
            // Opened at the end (ios::ate), so tellg() is the file size in bytes.
            const std::streamoff sizeBytes = file.tellg();
            if (sizeBytes < 0 || static_cast<std::uintmax_t>(sizeBytes) > std::string{}.max_size() ||
                sizeBytes > std::numeric_limits<std::streamsize>::max()) {
                throw std::runtime_error("Invalid file size: " + path.string());
            }
            std::string contents(static_cast<std::size_t>(sizeBytes), '\0');
            file.seekg(0);
            if (sizeBytes > 0) file.read(contents.data(), static_cast<std::streamsize>(sizeBytes));
            if (!file || file.gcount() != sizeBytes) {
                throw std::runtime_error("Failed reading complete file: " + path.string());
            }
            return contents;
        }

        void WriteFile(const std::filesystem::path &path, const std::string_view contents) {
            if (contents.size() > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
                throw std::out_of_range("File contents exceed the supported stream size.");
            }
            auto file = OpenOutputFile(path, std::ios::binary | std::ios::trunc);
            if (!file.is_open()) {
                throw std::runtime_error("Unable to open file for writing: " + path.string());
            }
            if (!contents.empty()) file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
            file.flush();
            if (!file) {
                throw std::runtime_error("Failed writing file: " + path.string());
            }
            // close() can surface a deferred write error, so check it separately.
            file.close();
            if (file.fail()) {
                throw std::runtime_error("Failed closing file: " + path.string());
            }
        }

        void WriteFileAtomically(const std::filesystem::path &path, const std::string_view contents) {
            if (!path.parent_path().empty()) CreateDirectory(path.parent_path());

            // Capture the destination's mode now so the replacement can keep it.
            struct stat destinationStatus{};
            const bool destinationExists = ::stat(path.c_str(), &destinationStatus) == 0;
            if (!destinationExists && errno != ENOENT) {
                throw std::system_error(errno, std::generic_category(), "Unable to inspect destination: " + path.string());
            }

            // The temporary file must be in the destination's directory so rename() stays on one
            // filesystem and is atomic. A short, independent name also works when the destination
            // name is near NAME_MAX. mkostemp replaces the XXXXXX in place, so it needs a mutable buffer.
            const std::string pattern = (path.parent_path() / ".sonny-XXXXXX").string();
            std::vector<char> temporaryName(pattern.begin(), pattern.end());
            temporaryName.push_back('\0');
            // Set close-on-exec at creation so a concurrent fork/exec cannot inherit the descriptor.
            int descriptor = ::mkostemp(temporaryName.data(), O_CLOEXEC);
            if (descriptor < 0) {
                throw std::system_error(errno, std::generic_category(), "Unable to stage file: " + path.string());
            }

            try {
                // write() may accept fewer bytes than requested, so loop until everything is staged.
                std::size_t offsetBytes = 0;
                while (offsetBytes < contents.size()) {
                    // write() reports its result as ssize_t, so never request more than it can return.
                    const std::size_t chunkBytes = std::min(contents.size() - offsetBytes,
                        static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
                    const ssize_t writtenBytes = ::write(descriptor, contents.data() + offsetBytes, chunkBytes);
                    if (writtenBytes < 0 && errno == EINTR) continue;
                    if (writtenBytes <= 0) {
                        // A zero-byte write sets no errno; report it as an I/O error.
                        const int errorCode = writtenBytes == 0 ? EIO : errno;
                        throw std::system_error(errorCode, std::generic_category(), "Failed staging file: " + path.string());
                    }
                    offsetBytes += static_cast<std::size_t>(writtenBytes);
                }
                // New files remain private (0600); replacements retain the existing permission bits.
                if (destinationExists && ::fchmod(descriptor, destinationStatus.st_mode & 07777) != 0) {
                    throw std::system_error(errno, std::generic_category(), "Unable to preserve file permissions: " + path.string());
                }
                const int closeResult = ::close(descriptor);
                descriptor = -1;
                if (closeResult != 0) {
                    throw std::system_error(errno, std::generic_category(), "Failed closing staged file: " + path.string());
                }
                // Never remove the destination as a fallback: a failed rename must preserve it.
                RenameFile(temporaryName.data(), path);
            }
            catch (...) {
                if (descriptor >= 0) ::close(descriptor);
                ::unlink(temporaryName.data());
                throw;
            }
        }

        namespace {
            /**
             * @brief Load one persisted date, preferring the millisecond key over its legacy seconds key.
             *
             * Leaves target unchanged when neither key holds an integer.
             */
            void ReadPersistedDate(const Common::JsonUtility &json, const std::string &millisecondsKey,
                                   const std::string &legacySecondsKey, Common::DateTime &target) {
                std::int64_t timestampMs = 0;
                Common::UnixTimestamp timestampSeconds = 0;
                if (json.TryGet(millisecondsKey, timestampMs)) {
                    target = Common::DateTime::FromTimestampMilliseconds(timestampMs, Common::TimeZone::NewYork);
                }
                else if (json.TryGet(legacySecondsKey, timestampSeconds)) {
                    target = Common::DateTime(timestampSeconds, Common::TimeZone::NewYork);
                }
            }
        }

        // Settings

        void Settings::Save() {
            // create_directories returns false when the directory already exists; that is success.
            CreateDirectory(SETTINGS_BASE_PATH);

            Json.Set("START_DATE_MS", StartDate.GetTimestampMilliseconds());
            Json.Set("END_DATE_MS", EndDate.GetTimestampMilliseconds());
            // Drop legacy seconds keys so a later reload cannot fall back to stale values.
            Json.Erase("START_DATE");
            Json.Erase("END_DATE");

            WriteFileAtomically(SettingsFilePath(), Json.ToString());
        }

        void Settings::Reload() {
            const std::filesystem::path filePath = SettingsFilePath();

            if (FileExists(filePath) == false) {
                Reset();
                Save();
                return;
            }

            Json = Common::JsonUtility::FromFile(filePath);

            ReadPersistedDate(Json, "START_DATE_MS", "START_DATE", StartDate);
            ReadPersistedDate(Json, "END_DATE_MS", "END_DATE", EndDate);
        }

        void Settings::Reset() {
            Json = Common::JsonUtility{};
            StartDate = Common::DateTime::GetCurrentDateTime();
            EndDate = Common::DateTime::GetCurrentDateTime();
        }

        bool Settings::Has(const std::string &key) const {
            return Json.Contains(key);
        }

        bool Settings::Remove(const std::string &key) {
            return Json.Erase(key);
        }

    }
}
