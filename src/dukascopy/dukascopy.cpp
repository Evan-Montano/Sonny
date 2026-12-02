// dukascopy.cpp
// Exports historical SPY ticks from Dukascopy into Sonny's daily files:
//   storage/corpus/yyyy-mm-dd.corpus  Text one-second bid/ask OHLC candles for the regular session.
//   storage/records/yyyy-mm-dd.rec    Binary Core::MLRecord values, one per session second.
//
// Each trading day is downloaded hour by hour, decoded, validated, aggregated into one candle
// per second, staged to temporary files, checked again, and then installed through a
// recoverable two-file commit (see CommitDayFiles and RecoverInterruptedDayCommit).

#include "dukascopy.hpp"
#include "failedrecordfiles.hpp"
#include "../common/jsonutil.hpp"
#include "../common/logger.hpp"
#include "../common/storage.hpp"
#include "../client/simplecurlwrapper.hpp"
#include "../core/setup.hpp"
#include "../core/structures.hpp"
#include "../ui/ui.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <ftxui/dom/elements.hpp>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Dukascopy {

namespace {

    // ENDPOINTS

    const std::string INSTRUMENT_INFO_URL =
        "https://jetta.dukascopy.com/v1/instruments/SPY.US-USD";

    const std::string TICKS_URL_BASE =
        "https://jetta.dukascopy.com/v1/ticks/SPY.US-USD/";

    // Headers copied from the Dukascopy web widget's browser requests.
    const std::unordered_map<std::string, std::string> BROWSER_HEADERS = {
        { "Accept", "*/*" },
        { "Accept-Language", "en-US,en;q=0.6" },
        { "Cache-Control", "no-cache" },
        { "Origin", "https://widgets.dukascopy.com" },
        { "Pragma", "no-cache" },
        { "Priority", "u=1, i" },
        { "Referer", "https://widgets.dukascopy.com/" },
        { "sec-ch-ua", "\"Not:A-Brand\";v=\"8\", \"Chromium\";v=\"156\", \"Brave\";v=\"156\"" },
        { "sec-ch-ua-mobile", "?0" },
        { "sec-ch-ua-platform", "\"Windows\"" },
        { "sec-fetch-dest", "empty" },
        { "sec-fetch-mode", "cors" },
        { "sec-fetch-site", "same-site" },
        { "sec-gpc", "1" },
        { "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/156.0.0.0 Safari/537.36" }
    };

    constexpr long HTTP_SUCCESS_STATUS_MIN = 200;
    constexpr long HTTP_SUCCESS_STATUS_MAX_EXCLUSIVE = 300;

    // TIME UNITS

    constexpr std::int64_t MILLISECONDS_PER_SECOND = 1000;
    constexpr std::int64_t SECONDS_PER_MINUTE = 60;
    constexpr std::int64_t MINUTES_PER_HOUR = 60;
    constexpr std::int64_t HOURS_PER_DAY = 24;
    constexpr std::int64_t SECONDS_PER_HOUR = SECONDS_PER_MINUTE * MINUTES_PER_HOUR;
    constexpr std::int64_t MILLISECONDS_PER_MINUTE = SECONDS_PER_MINUTE * MILLISECONDS_PER_SECOND;
    constexpr std::int64_t MILLISECONDS_PER_HOUR = SECONDS_PER_HOUR * MILLISECONDS_PER_SECOND;

    // REGULAR SESSION

    // Session open in New York local time; DateTime converts it to UTC per date, following DST.
    constexpr int SESSION_OPEN_HOUR = 9;
    constexpr int SESSION_OPEN_MINUTE = 30;

    // Regular US session length: 9:30 to 16:00 New York time (6.5 hours).
    // Early closes require an exchange calendar and are not inferred from tick silence.
    // Every exported day has exactly this many candles and records.
    constexpr Common::UnixTimestamp SESSION_LENGTH_SECONDS = 23400;

    // SPY is highly liquid during regular hours. A longer gap may indicate a
    // truncated hourly response or an incomplete session rather than inactivity.
    // This is an integrity heuristic, not proof that every source tick was delivered.
    constexpr std::int64_t MAX_IN_SESSION_TICK_GAP_MINUTES = 5;
    constexpr std::int64_t MAX_IN_SESSION_TICK_GAP_MS =
        MAX_IN_SESSION_TICK_GAP_MINUTES * MILLISECONDS_PER_MINUTE;

    // FILE FORMATS

    // First line of every .corpus file; the rest are CorpusOhlcColumn-ordered CSV rows.
    constexpr std::string_view CORPUS_MULTIPLIER_PREFIX = "multiplier=";

    // First line of a .validated marker. Changing it invalidates every existing marker,
    // which makes missing-only exports download every day again.
    constexpr std::string_view VALIDATION_MARKER_HEADER = "sonny-dukascopy-full-session-v1";

    // A .rec file is raw MLRecord bytes, so its expected size depends on this layout.
    constexpr std::size_t ML_RECORD_EXPECTED_SIZE_BYTES = 4;
    static_assert(sizeof(Core::MLRecord) == ML_RECORD_EXPECTED_SIZE_BYTES);

    constexpr float MIDPOINT_AVERAGE_FACTOR = 0.5f;
    constexpr std::size_t FINGERPRINT_BUFFER_SIZE_BYTES = 64 * 1024;

    // PROGRESS VIEW

    constexpr int MIN_PROGRESS_WINDOW_WIDTH = 55;

    /**
     * @brief Column order of each candle row in a .corpus file.
     */
    enum CorpusOhlcColumn : std::size_t {
        OPEN_BID_COLUMN,
        HIGH_BID_COLUMN,
        LOW_BID_COLUMN,
        CLOSE_BID_COLUMN,
        OPEN_ASK_COLUMN,
        HIGH_ASK_COLUMN,
        LOW_ASK_COLUMN,
        CLOSE_ASK_COLUMN,
        CORPUS_OHLC_COLUMN_COUNT
    };

    using CorpusCandleValues = std::array<std::int64_t, CORPUS_OHLC_COLUMN_COUNT>;

    /**
     * @brief One hourly Dukascopy tick response. Prices after the first tick are deltas
     * in multiplier units; volumes are absolute.
     */
    struct ApiTickResponse {
        // MEMBERS

        /** @brief Unix time of the hour's first tick, in milliseconds (JSON "timestamp"). */
        Common::UnixTimestamp TimestampMs;

        /** @brief Dollar value of one integer price unit (JSON "multiplier"). */
        float Multiplier;

        /** @brief Dollar ask price of the first tick (JSON "ask"). */
        float AskPrice;

        /** @brief Dollar bid price of the first tick (JSON "bid"). */
        float BidPrice;

        /** @brief Milliseconds since the previous tick; the first is relative to TimestampMs (JSON "times"). */
        std::vector<std::int32_t> TimeDeltasMs;

        /** @brief Ask change from the previous tick, in multiplier units (JSON "asks"). */
        std::vector<std::int16_t> AskDeltas;

        /** @brief Bid change from the previous tick, in multiplier units (JSON "bids"). */
        std::vector<std::int16_t> BidDeltas;

        std::vector<std::int32_t> AskVolumes;
        std::vector<std::int32_t> BidVolumes;
    };

    /**
     * @brief Associates a parsed API response with the UTC hour it was requested for.
     */
    struct HourlyTickResponse {
        // MEMBERS

        /** @brief Hours since the Unix epoch (not the hour of day). */
        std::int64_t EpochHour;

        ApiTickResponse Data;
    };

    /**
     * @brief One decoded tick with an absolute time and absolute prices in multiplier units.
     */
    struct Tick {
        // MEMBERS

        std::int64_t TimeMs;
        std::int64_t Bid;
        std::int64_t Ask;
        std::uint32_t BidVolume;
        std::uint32_t AskVolume;
        float Multiplier;
    };

    /**
     * @brief One second of bid and ask OHLC prices (in multiplier units) and summed volumes.
     */
    struct BidAskCandle {
        // MEMBERS

        Common::UnixTimestamp TimestampSeconds;
        std::int64_t OpenBid;
        std::int64_t HighBid;
        std::int64_t LowBid;
        std::int64_t CloseBid;

        std::int64_t OpenAsk;
        std::int64_t HighAsk;
        std::int64_t LowAsk;
        std::int64_t CloseAsk;

        std::uint32_t BidVolume;
        std::uint32_t AskVolume;

        float Multiplier;
    };

    /**
     * @brief Size and content hash that identify one validated file.
     */
    struct FileFingerprint {
        // MEMBERS

        std::uintmax_t SizeBytes;

        /** @brief FNV-1a hash of the file contents. */
        std::uint64_t Hash;
    };

    std::int64_t ToMilliseconds(const Common::UnixTimestamp seconds) {
        return static_cast<std::int64_t>(seconds) * MILLISECONDS_PER_SECOND;
    }

    /**
     * @brief Builds the Dukascopy tick URL prefix for a trading date; the UTC hour of day is appended per request.
     */
    std::string BuildTicksUrl(const Common::DateTime& dt) {
        return TICKS_URL_BASE +
            std::to_string(dt.GetYear()) + "/" +
            std::to_string(dt.GetMonth()) + "/" +
            std::to_string(dt.GetDay()) + "/";
    }

    /**
     * @brief Decodes the delta-encoded hourly responses into absolute ticks ordered by time.
     *
     * @param tickResponses Responses for every UTC hour that intersects the session.
     * @param sessionOpenMs Session open as Unix milliseconds.
     * @param sessionCloseMs Session close as Unix milliseconds (exclusive).
     * @return The ticks, or nothing if any hour is malformed, out of range, lacks an
     *         in-session tick, or uses a different multiplier than the others.
     */
    std::optional<std::vector<Tick>> DecodeTicks(
        const std::vector<HourlyTickResponse>& tickResponses,
        const std::int64_t sessionOpenMs,
        const std::int64_t sessionCloseMs)
    {
        std::vector<Tick> ticks;
        std::optional<float> expectedMultiplier;

        for (const HourlyTickResponse& hourlyResponse : tickResponses) {
            const ApiTickResponse& response = hourlyResponse.Data;
            const float multiplier = response.Multiplier;
            const std::size_t tickCount = response.TimeDeltasMs.size();

            if (tickCount == 0 ||
                tickCount != response.BidDeltas.size() ||
                tickCount != response.AskDeltas.size() ||
                tickCount != response.BidVolumes.size() ||
                tickCount != response.AskVolumes.size()) {
                return std::nullopt;
            }

            if (expectedMultiplier.has_value() == false) {
                expectedMultiplier = multiplier;
            }
            else if (multiplier != *expectedMultiplier) {
                // The corpus stores one multiplier for the entire trading day.
                // A multiplier change cannot be represented safely by this format.
                return std::nullopt;
            }

            const std::int64_t hourStartMs = hourlyResponse.EpochHour * MILLISECONDS_PER_HOUR;
            const std::int64_t hourEndMs = hourStartMs + MILLISECONDS_PER_HOUR;

            auto runningBid = static_cast<std::int64_t>(std::round(response.BidPrice / multiplier));
            auto runningAsk = static_cast<std::int64_t>(std::round(response.AskPrice / multiplier));
            auto runningTimeMs = static_cast<std::int64_t>(response.TimestampMs);

            if (runningBid <= 0 || runningAsk < runningBid) {
                return std::nullopt;
            }

            bool hasSessionTick = false;

            for (std::size_t i = 0; i < tickCount; ++i) {
                const std::int64_t timeDeltaMs = response.TimeDeltasMs[i];

                if (timeDeltaMs < 0 ||
                    runningTimeMs > std::numeric_limits<std::int64_t>::max() - timeDeltaMs) {
                    return std::nullopt;
                }

                runningTimeMs += timeDeltaMs;

                // The base bid/ask already is the first tick's price, so price deltas apply from the second tick.
                if (i > 0) {
                    runningBid += response.BidDeltas[i];
                    runningAsk += response.AskDeltas[i];
                }

                if (runningBid <= 0 || runningAsk < runningBid ||
                    runningTimeMs < hourStartMs || runningTimeMs >= hourEndMs ||
                    response.BidVolumes[i] < 0 || response.AskVolumes[i] < 0) {
                    return std::nullopt;
                }

                if (runningTimeMs >= sessionOpenMs && runningTimeMs < sessionCloseMs) {
                    hasSessionTick = true;
                }

                ticks.push_back(Tick{
                    .TimeMs = runningTimeMs,
                    .Bid = runningBid,
                    .Ask = runningAsk,
                    .BidVolume = static_cast<std::uint32_t>(response.BidVolumes[i]),
                    .AskVolume = static_cast<std::uint32_t>(response.AskVolumes[i]),
                    .Multiplier = multiplier
                });
            }

            // Every UTC hour that intersects the regular session must contain
            // at least one actual in-session tick. An empty/irrelevant response
            // must not be mistaken for a successfully downloaded hour.
            if (hasSessionTick == false) {
                return std::nullopt;
            }
        }

        if (ticks.empty()) {
            return std::nullopt;
        }

        std::ranges::stable_sort(ticks, {}, &Tick::TimeMs);
        return ticks;
    }

    /**
     * @brief Creates a zero-volume candle using one tick for all OHLC values.
     */
    BidAskCandle FlatCandle(const Common::UnixTimestamp secondTimestamp, const Tick& tick) {
        return BidAskCandle{
            .TimestampSeconds = secondTimestamp,
            .OpenBid = tick.Bid,
            .HighBid = tick.Bid,
            .LowBid = tick.Bid,
            .CloseBid = tick.Bid,

            .OpenAsk = tick.Ask,
            .HighAsk = tick.Ask,
            .LowAsk = tick.Ask,
            .CloseAsk = tick.Ask,

            .BidVolume = 0,
            .AskVolume = 0,

            .Multiplier = tick.Multiplier
        };
    }

    /**
     * @brief Folds a tick into a candle from the same second.
     * @return false if a summed volume would overflow.
     */
    bool AddTickToCandle(BidAskCandle& candle, const Tick& tick) {
        if (std::numeric_limits<std::uint32_t>::max() - candle.BidVolume < tick.BidVolume ||
            std::numeric_limits<std::uint32_t>::max() - candle.AskVolume < tick.AskVolume) {
            return false;
        }

        candle.HighBid = std::max(candle.HighBid, tick.Bid);
        candle.LowBid = std::min(candle.LowBid, tick.Bid);
        candle.CloseBid = tick.Bid;

        candle.HighAsk = std::max(candle.HighAsk, tick.Ask);
        candle.LowAsk = std::min(candle.LowAsk, tick.Ask);
        candle.CloseAsk = tick.Ask;

        candle.BidVolume += tick.BidVolume;
        candle.AskVolume += tick.AskVolume;

        candle.Multiplier = tick.Multiplier;
        return true;
    }

    /**
     * @brief Builds exactly one candle per second of the regular session, so record N is always
     * N seconds after the open. Seconds without ticks repeat the previous close with zero volume.
     *
     * @param ticks Decoded and validated ticks for the day, ordered by time.
     * @param sessionOpenSeconds Session open as a Unix timestamp in seconds.
     * @param sessionCloseSeconds Session close as a Unix timestamp in seconds (exclusive).
     * @return One candle per session second, or nothing if the session has no ticks, has a tick gap
     *         longer than MAX_IN_SESSION_TICK_GAP_MS, cannot be anchored at the open, or overflows a volume.
     */
    std::optional<std::vector<BidAskCandle>>
    ExtractOneSecondCandlesticks(
        const std::vector<Tick>& ticks,
        const Common::UnixTimestamp sessionOpenSeconds,
        const Common::UnixTimestamp sessionCloseSeconds) {
        const std::int64_t sessionOpenMs = ToMilliseconds(sessionOpenSeconds);
        const std::int64_t sessionCloseMs = ToMilliseconds(sessionCloseSeconds);

        auto nextTick = std::ranges::lower_bound(ticks, sessionOpenMs, {}, &Tick::TimeMs);
        const auto sessionEndTick = std::ranges::lower_bound(ticks, sessionCloseMs, {}, &Tick::TimeMs);

        if (nextTick == sessionEndTick) {
            return std::nullopt;
        }

        // Reject long gaps in actual session activity, including from the open to the
        // first tick and from the last tick to the close. Shorter quiet periods are
        // still represented by zero-volume candles carrying forward the last quote.
        std::int64_t previousTickMs = sessionOpenMs;
        for (auto tick = nextTick; tick != sessionEndTick; ++tick) {
            if (tick->TimeMs - previousTickMs > MAX_IN_SESSION_TICK_GAP_MS) {
                return std::nullopt;
            }

            previousTickMs = tick->TimeMs;
        }

        if (sessionCloseMs - previousTickMs > MAX_IN_SESSION_TICK_GAP_MS) {
            return std::nullopt;
        }

        // Use the last quote before the open whenever one is available.
        // If there is no pre-open quote, an in-session quote must arrive during
        // the first second. Never backfill earlier seconds from a later quote.
        const Tick* lastKnownTick = nullptr;

        if (nextTick != ticks.begin()) {
            lastKnownTick = &*std::prev(nextTick);
        }
        else if (nextTick->TimeMs < sessionOpenMs + MILLISECONDS_PER_SECOND) {
            lastKnownTick = &*nextTick;
        }
        else {
            return std::nullopt;
        }

        std::vector<BidAskCandle> result;
        result.reserve(static_cast<std::size_t>(sessionCloseSeconds - sessionOpenSeconds));

        for (Common::UnixTimestamp second = sessionOpenSeconds; second < sessionCloseSeconds; ++second) {
            // Without ticks this second, carry the last known quote forward with zero volume.
            BidAskCandle candle = FlatCandle(second, *lastKnownTick);

            const std::int64_t secondEndMs = ToMilliseconds(second + 1);
            bool isFirstTickInSecond = true;

            for (; nextTick != sessionEndTick && nextTick->TimeMs < secondEndMs; ++nextTick) {
                // The first tick sets the open; AddTickToCandle then counts its volume once.
                if (isFirstTickInSecond) {
                    candle = FlatCandle(second, *nextTick);
                    isFirstTickInSecond = false;
                }

                if (AddTickToCandle(candle, *nextTick) == false) {
                    return std::nullopt;
                }

                lastKnownTick = &*nextTick;
            }

            result.push_back(candle);
        }

        if (result.size() != static_cast<std::size_t>(SESSION_LENGTH_SECONDS)) {
            return std::nullopt;
        }

        return result;
    }

    // Daily commit artifacts, all derived from the final file paths:
    //   <file>.tmp                   Staged new file, written and checked before the commit.
    //   <file>.bak                   Previous file, moved aside during the commit.
    //   <corpus>.txn                 Commit in progress; records which final files existed before.
    //   <corpus>.commit              Both new files are installed; only cleanup remains.
    //   <corpus>.validated           Fingerprints of the installed pair (written after the commit).

    /**
     * @brief Returns the staging path used while writing a file.
     */
    std::filesystem::path BuildTemporaryPath(const std::filesystem::path& path) {
        std::filesystem::path temporaryPath = path;
        temporaryPath += ".tmp";
        return temporaryPath;
    }

    /**
     * @brief Returns the backup path used during file replacement.
     */
    std::filesystem::path BuildBackupPath(const std::filesystem::path& path) {
        std::filesystem::path backupPath = path;
        backupPath += ".bak";
        return backupPath;
    }

    /**
     * @brief Returns the validation marker path for a corpus file.
     */
    std::filesystem::path BuildValidationPath(const std::filesystem::path& corpusPath) {
        std::filesystem::path validationPath = corpusPath;
        validationPath += ".validated";
        return validationPath;
    }

    /**
     * @brief Returns the transaction marker path for a corpus file.
     */
    std::filesystem::path BuildTransactionPath(const std::filesystem::path& corpusPath) {
        std::filesystem::path transactionPath = corpusPath;
        transactionPath += ".txn";
        return transactionPath;
    }

    /**
     * @brief Returns the commit marker path for a corpus file.
     */
    std::filesystem::path BuildCommitPath(const std::filesystem::path& corpusPath) {
        std::filesystem::path commitPath = corpusPath;
        commitPath += ".commit";
        return commitPath;
    }

    /**
     * @brief Calculates a file's size and FNV-1a hash.
     * @return The fingerprint, or nothing if the file cannot be opened or fully read.
     */
    std::optional<FileFingerprint> CalculateFileFingerprint(const std::filesystem::path& path) {
        auto file = Common::Storage::OpenInputFile(path, std::ios::binary);
        if (file.is_open() == false) {
            return std::nullopt;
        }

        // FNV-1a detects accidental file corruption; it is not cryptographic.
        constexpr std::uint64_t FNV_OFFSET_BASIS = 14695981039346656037ull;
        constexpr std::uint64_t FNV_PRIME = 1099511628211ull;

        std::uint64_t hash = FNV_OFFSET_BASIS;
        std::uintmax_t fileSizeBytes = 0;
        char buffer[FINGERPRINT_BUFFER_SIZE_BYTES];

        while (file.read(buffer, sizeof(buffer)) || file.gcount() > 0) {
            const std::streamsize bytesRead = file.gcount();
            fileSizeBytes += static_cast<std::uintmax_t>(bytesRead);

            for (std::streamsize i = 0; i < bytesRead; ++i) {
                hash ^= static_cast<unsigned char>(buffer[i]);
                hash *= FNV_PRIME;
            }
        }

        if (file.eof() == false || file.bad()) {
            return std::nullopt;
        }

        return FileFingerprint{ .SizeBytes = fileSizeBytes, .Hash = hash };
    }

    /**
     * @brief Removes a file if present and reports whether removal succeeded.
     */
    bool RemoveFileIfExists(const std::filesystem::path& path) {
        std::error_code error;
        Common::Storage::DeleteFile(path, error);

        if (error) {
            Logger::Error(std::format("Could not remove file {}: {}", path.string(), error.message()), true);
            return false;
        }

        return true;
    }

    /**
     * @brief Brings a day's files back to a consistent state after an interrupted CommitDayFiles.
     *
     * - Commit marker present: both new files were installed, so keep them and finish cleanup.
     * - Transaction marker present (no commit marker): roll back by restoring backups, and
     *   delete final files that did not exist before the commit started.
     * - Backups without a transaction marker: the state is ambiguous, so refuse to touch anything.
     * Stale staged files are removed in every recoverable case.
     *
     * Safe to call when nothing was interrupted; it then only removes stale staged files.
     * @return false if the files could not be inspected or restored; the day must not be modified.
     */
    bool RecoverInterruptedDayCommit(const std::filesystem::path& corpusPath, const std::filesystem::path& recordsPath) {
        const std::filesystem::path corpusBackup = BuildBackupPath(corpusPath);
        const std::filesystem::path recordsBackup = BuildBackupPath(recordsPath);
        const std::filesystem::path corpusTemporary = BuildTemporaryPath(corpusPath);
        const std::filesystem::path recordsTemporary = BuildTemporaryPath(recordsPath);
        const std::filesystem::path validationTemporary =
            BuildTemporaryPath(BuildValidationPath(corpusPath));
        const std::filesystem::path transactionPath = BuildTransactionPath(corpusPath);
        const std::filesystem::path commitPath = BuildCommitPath(corpusPath);

        std::error_code error;
        const bool hasTransaction = Common::Storage::FileExists(transactionPath, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", transactionPath.string(), error.message()), true);
            return false;
        }

        const bool hasCommit = Common::Storage::FileExists(commitPath, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", commitPath.string(), error.message()), true);
            return false;
        }

        const bool hasCorpusBackup = Common::Storage::FileExists(corpusBackup, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", corpusBackup.string(), error.message()), true);
            return false;
        }

        const bool hasRecordsBackup = Common::Storage::FileExists(recordsBackup, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", recordsBackup.string(), error.message()), true);
            return false;
        }

        if (hasCommit) {
            // Both new files were installed before the commit marker was written.
            // Keep them and finish best-effort cleanup after an interrupted cleanup.
            // The commit marker is removed last so this branch is taken again if cleanup stops early.
            if (RemoveFileIfExists(corpusBackup) == false ||
                RemoveFileIfExists(recordsBackup) == false ||
                RemoveFileIfExists(corpusTemporary) == false ||
                RemoveFileIfExists(recordsTemporary) == false ||
                RemoveFileIfExists(validationTemporary) == false ||
                RemoveFileIfExists(transactionPath) == false) {
                return false;
            }

            return RemoveFileIfExists(commitPath);
        }

        if (hasTransaction) {
            bool corpusOriginallyExisted = false;
            bool recordsOriginallyExisted = false;

            auto transactionFile = Common::Storage::OpenInputFile(transactionPath);
            if (transactionFile.is_open() == false ||
                !(transactionFile >> corpusOriginallyExisted >> recordsOriginallyExisted)) {
                Logger::Error("Daily export transaction marker is unreadable; refusing to modify the files.", true);
                return false;
            }

            // A backup means the original was moved aside; put it back over any partial install.
            // Without a backup, a final file is only removed if it is new (installed by this commit).
            if (hasCorpusBackup) {
                if (RemoveFileIfExists(corpusPath) == false) {
                    return false;
                }

                Common::Storage::RenameFile(corpusBackup, corpusPath, error);
                if (error) {
                    Logger::Error(std::format("Could not restore {}: {}", corpusPath.string(), error.message()), true);
                    return false;
                }
            }
            else if (corpusOriginallyExisted == false && RemoveFileIfExists(corpusPath) == false) {
                return false;
            }

            if (hasRecordsBackup) {
                if (RemoveFileIfExists(recordsPath) == false) {
                    return false;
                }

                Common::Storage::RenameFile(recordsBackup, recordsPath, error);
                if (error) {
                    Logger::Error(std::format("Could not restore {}: {}", recordsPath.string(), error.message()), true);
                    return false;
                }
            }
            else if (recordsOriginallyExisted == false && RemoveFileIfExists(recordsPath) == false) {
                return false;
            }

            if (RemoveFileIfExists(corpusTemporary) == false ||
                RemoveFileIfExists(recordsTemporary) == false ||
                RemoveFileIfExists(validationTemporary) == false ||
                RemoveFileIfExists(transactionPath) == false) {
                return false;
            }

            Logger::Warning(
                "Recovered an interrupted daily corpus replacement; the previous files were restored where available.",
                true
            );
        }
        else if (hasCorpusBackup || hasRecordsBackup) {
            Logger::Error(
                "Found a daily backup without its transaction marker; refusing to guess which files should be retained.",
                true
            );
            return false;
        }

        return RemoveFileIfExists(corpusTemporary) &&
            RemoveFileIfExists(recordsTemporary) &&
            RemoveFileIfExists(validationTemporary);
    }

    /**
     * @brief Parses one CorpusOhlcColumn-ordered candle row of a .corpus file.
     * @return The values, or nothing unless the row has exactly eight comma-separated positive integers.
     */
    std::optional<CorpusCandleValues> ParseCorpusCandleLine(const std::string& line) {
        CorpusCandleValues values{};
        std::size_t valueStart = 0;

        for (std::size_t i = 0; i < values.size(); ++i) {
            const bool isLastColumn = i == values.size() - 1;
            const std::size_t comma = line.find(',', valueStart);
            const std::size_t valueEnd = isLastColumn ? line.size() : comma;

            const bool hasExtraColumn = isLastColumn && comma != std::string::npos;
            const bool isMissingColumn = isLastColumn == false && comma == std::string::npos;
            if (hasExtraColumn || isMissingColumn || valueEnd <= valueStart) {
                return std::nullopt;
            }

            const auto [parsedEnd, parseError] = std::from_chars(
                line.data() + valueStart,
                line.data() + valueEnd,
                values[i]
            );

            if (parseError != std::errc{} || parsedEnd != line.data() + valueEnd || values[i] <= 0) {
                return std::nullopt;
            }

            valueStart = valueEnd + 1;
        }

        return values;
    }

    /**
     * @brief Checks that open and close lie within [low, high].
     */
    bool IsConsistentOhlc(
        const std::int64_t open,
        const std::int64_t high,
        const std::int64_t low,
        const std::int64_t close)
    {
        return high >= open && high >= close &&
            low <= open && low <= close && high >= low;
    }

    /**
     * @brief Checks a parsed candle row: each side is consistent OHLC, and the ask is never below
     * the bid, matching the uncrossed quotes that DecodeTicks admits.
     */
    bool IsValidCorpusCandle(const CorpusCandleValues& values) {
        return IsConsistentOhlc(values[OPEN_BID_COLUMN], values[HIGH_BID_COLUMN], values[LOW_BID_COLUMN], values[CLOSE_BID_COLUMN]) &&
            IsConsistentOhlc(values[OPEN_ASK_COLUMN], values[HIGH_ASK_COLUMN], values[LOW_ASK_COLUMN], values[CLOSE_ASK_COLUMN]) &&
            values[OPEN_ASK_COLUMN] >= values[OPEN_BID_COLUMN] && values[HIGH_ASK_COLUMN] >= values[HIGH_BID_COLUMN] &&
            values[LOW_ASK_COLUMN] >= values[LOW_BID_COLUMN] && values[CLOSE_ASK_COLUMN] >= values[CLOSE_BID_COLUMN];
    }

    /**
     * @brief Checks that the corpus and record files hold one complete, well-formed regular session.
     * This reads both files fully but does not compare them with the validation marker.
     */
    bool HasCompleteDayStructure(
        const std::filesystem::path& corpusPath,
        const std::filesystem::path& recordsPath)
    {
        std::error_code error;

        if (Common::Storage::FileExists(corpusPath, error) == false || error) {
            return false;
        }

        if (Common::Storage::FileExists(recordsPath, error) == false || error) {
            return false;
        }

        const std::uintmax_t expectedRecordBytes =
            static_cast<std::uintmax_t>(SESSION_LENGTH_SECONDS) * sizeof(Core::MLRecord);

        const std::uintmax_t actualRecordBytes = Common::Storage::FileSize(recordsPath, error);
        if (error || actualRecordBytes != expectedRecordBytes) {
            return false;
        }

        auto corpusFileStream = Common::Storage::OpenInputFile(corpusPath);
        if (corpusFileStream.is_open() == false) {
            return false;
        }

        std::string line;
        if (!std::getline(corpusFileStream, line) ||
            line.starts_with(CORPUS_MULTIPLIER_PREFIX) == false) {
            return false;
        }

        const std::string multiplierText = line.substr(CORPUS_MULTIPLIER_PREFIX.size());
        float multiplier = 0.0f;
        const auto [multiplierEnd, multiplierError] = std::from_chars(
            multiplierText.data(),
            multiplierText.data() + multiplierText.size(),
            multiplier
        );

        if (multiplierError != std::errc{} ||
            multiplierEnd != multiplierText.data() + multiplierText.size() ||
            std::isfinite(multiplier) == false || multiplier <= 0.0f) {
            return false;
        }

        std::size_t candleCount = 0;
        while (std::getline(corpusFileStream, line)) {
            const std::optional<CorpusCandleValues> values = ParseCorpusCandleLine(line);
            if (values.has_value() == false || IsValidCorpusCandle(*values) == false) {
                return false;
            }

            ++candleCount;
        }

        if (corpusFileStream.eof() == false ||
            candleCount != static_cast<std::size_t>(SESSION_LENGTH_SECONDS)) {
            return false;
        }

        auto recordsFileStream = Common::Storage::OpenInputFile(recordsPath, std::ios::binary);
        if (recordsFileStream.is_open() == false) {
            return false;
        }

        Core::MLRecord record{};
        std::size_t recordCount = 0;

        while (recordsFileStream.read(reinterpret_cast<char*>(&record), sizeof(record))) {
            if (std::isfinite(record.MidDelta) == false) {
                return false;
            }

            ++recordCount;
        }

        return recordsFileStream.eof() &&
            recordCount == static_cast<std::size_t>(SESSION_LENGTH_SECONDS);
    }

    /**
     * @brief Checks that the daily files are structurally complete and still match the
     * fingerprints in their validation marker. A missing or stale marker means "not complete".
     */
    bool IsCompleteDayOnDisk(
        const std::filesystem::path& corpusPath,
        const std::filesystem::path& recordsPath)
    {
        if (HasCompleteDayStructure(corpusPath, recordsPath) == false) {
            return false;
        }

        const auto corpusFingerprint = CalculateFileFingerprint(corpusPath);
        const auto recordsFingerprint = CalculateFileFingerprint(recordsPath);

        if (corpusFingerprint.has_value() == false || recordsFingerprint.has_value() == false) {
            return false;
        }

        auto validationFile = Common::Storage::OpenInputFile(BuildValidationPath(corpusPath));
        std::string validationHeader;
        FileFingerprint expectedCorpus{};
        FileFingerprint expectedRecords{};

        if (validationFile.is_open() == false ||
            !std::getline(validationFile, validationHeader) ||
            validationHeader != VALIDATION_MARKER_HEADER ||
            !(validationFile >> expectedCorpus.SizeBytes >> expectedCorpus.Hash) ||
            !(validationFile >> expectedRecords.SizeBytes >> expectedRecords.Hash)) {
            return false;
        }

        return corpusFingerprint->SizeBytes == expectedCorpus.SizeBytes &&
            corpusFingerprint->Hash == expectedCorpus.Hash &&
            recordsFingerprint->SizeBytes == expectedRecords.SizeBytes &&
            recordsFingerprint->Hash == expectedRecords.Hash;
    }

    /**
     * @brief Writes the validation marker that lets missing-only exports skip this day.
     * Runs after CommitDayFiles; if it fails or is interrupted, the day is only re-downloaded later.
     */
    bool WriteDayValidationMarker(
        const std::filesystem::path& corpusPath,
        const std::filesystem::path& recordsPath)
    {
        const auto corpusFingerprint = CalculateFileFingerprint(corpusPath);
        const auto recordsFingerprint = CalculateFileFingerprint(recordsPath);

        if (corpusFingerprint.has_value() == false || recordsFingerprint.has_value() == false) {
            Logger::Error("Could not fingerprint committed daily files.", true);
            return false;
        }

        const std::filesystem::path validationPath = BuildValidationPath(corpusPath);
        const std::filesystem::path temporaryPath = BuildTemporaryPath(validationPath);

        if (RemoveFileIfExists(temporaryPath) == false) {
            return false;
        }

        {
            auto validationFile = Common::Storage::OpenOutputFile(temporaryPath, std::ios::out | std::ios::trunc);
            if (validationFile.is_open() == false) {
                Logger::Error("Could not create the daily validation marker.", true);
                return false;
            }

            validationFile
                << VALIDATION_MARKER_HEADER << '\n'
                << corpusFingerprint->SizeBytes << ' ' << corpusFingerprint->Hash << '\n'
                << recordsFingerprint->SizeBytes << ' ' << recordsFingerprint->Hash << '\n';
            validationFile.flush();
            if (validationFile.fail()) {
                Logger::Error("Could not write the daily validation marker.", true);
                return false;
            }

            validationFile.close();
            if (validationFile.fail()) {
                Logger::Error("Could not close the daily validation marker.", true);
                return false;
            }
        }

        std::error_code error;
        Common::Storage::DeleteFile(validationPath, error);
        if (error) {
            Logger::Error(std::format("Could not replace validation marker: {}", error.message()), true);
            return false;
        }

        Common::Storage::RenameFile(temporaryPath, validationPath, error);
        if (error) {
            Logger::Error(std::format("Could not install validation marker: {}", error.message()), true);
            return false;
        }

        return true;
    }

    /**
     * @brief Replaces the daily corpus and record files with the staged files as one recoverable unit.
     *
     * Steps: write the transaction marker (which originals existed), move originals to backups,
     * install both staged files, write the commit marker, then remove backups and markers.
     * Any failure before the commit marker rolls back through RecoverInterruptedDayCommit, as does
     * the next run after a crash. Refuses to start while artifacts of an earlier commit remain.
     */
    bool CommitDayFiles(
        const std::filesystem::path& corpusTemporary,
        const std::filesystem::path& recordsTemporary,
        const std::filesystem::path& corpusPath,
        const std::filesystem::path& recordsPath)
    {
        const std::filesystem::path corpusBackup = BuildBackupPath(corpusPath);
        const std::filesystem::path recordsBackup = BuildBackupPath(recordsPath);
        const std::filesystem::path transactionPath = BuildTransactionPath(corpusPath);
        const std::filesystem::path commitPath = BuildCommitPath(corpusPath);

        std::error_code error;
        const bool corpusOriginallyExisted = Common::Storage::FileExists(corpusPath, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", corpusPath.string(), error.message()), true);
            return false;
        }

        const bool recordsOriginallyExisted = Common::Storage::FileExists(recordsPath, error);
        if (error) {
            Logger::Error(std::format("Could not inspect {}: {}", recordsPath.string(), error.message()), true);
            return false;
        }

        if (Common::Storage::FileExists(corpusBackup, error) ||
            Common::Storage::FileExists(recordsBackup, error) ||
            Common::Storage::FileExists(transactionPath, error) ||
            Common::Storage::FileExists(commitPath, error) || error) {
            Logger::Error("A daily export transaction artifact already exists; refusing to overwrite it.", true);
            return false;
        }

        {
            auto transactionFile = Common::Storage::OpenOutputFile(transactionPath, std::ios::out | std::ios::trunc);
            if (transactionFile.is_open() == false) {
                Logger::Error("Could not create daily export transaction marker.", true);
                return false;
            }

            transactionFile << corpusOriginallyExisted << ' ' << recordsOriginallyExisted << '\n';
            transactionFile.flush();
            if (transactionFile.fail()) {
                Logger::Error("Could not write daily export transaction marker.", true);
                return false;
            }
        }

        if (corpusOriginallyExisted) {
            Common::Storage::RenameFile(corpusPath, corpusBackup, error);
            if (error) {
                Logger::Error(std::format("Could not back up {}: {}", corpusPath.string(), error.message()), true);
                RecoverInterruptedDayCommit(corpusPath, recordsPath);
                return false;
            }
        }

        if (recordsOriginallyExisted) {
            Common::Storage::RenameFile(recordsPath, recordsBackup, error);
            if (error) {
                Logger::Error(std::format("Could not back up {}: {}", recordsPath.string(), error.message()), true);
                RecoverInterruptedDayCommit(corpusPath, recordsPath);
                return false;
            }
        }

        Common::Storage::RenameFile(corpusTemporary, corpusPath, error);
        if (!error) {
            Common::Storage::RenameFile(recordsTemporary, recordsPath, error);
        }

        if (error) {
            Logger::Error(std::format("Could not install validated daily files: {}", error.message()), true);
            RecoverInterruptedDayCommit(corpusPath, recordsPath);
            return false;
        }

        {
            auto commitFile = Common::Storage::OpenOutputFile(commitPath, std::ios::out | std::ios::trunc);
            if (commitFile.is_open() == false) {
                Logger::Error("Could not create daily export commit marker.", true);
                RecoverInterruptedDayCommit(corpusPath, recordsPath);
                return false;
            }

            commitFile << "committed\n";
            commitFile.flush();
            if (commitFile.fail()) {
                Logger::Error("Could not write daily export commit marker.", true);
                RecoverInterruptedDayCommit(corpusPath, recordsPath);
                return false;
            }
        }

        // The commit marker tells recovery that both new files are installed.
        // Remove backups first and the marker last so cleanup can resume safely.
        if (RemoveFileIfExists(corpusBackup) == false ||
            RemoveFileIfExists(recordsBackup) == false ||
            RemoveFileIfExists(transactionPath) == false) {
            return false;
        }

        return RemoveFileIfExists(commitPath);
    }

    /**
     * @brief Writes the daily candles as a .corpus file: a multiplier line, then one
     * CorpusOhlcColumn-ordered row of integer prices per second.
     */
    bool SaveDayCorpusToDisk(
        const std::vector<BidAskCandle>& candleSticks,
        const std::filesystem::path& outputPath)
    {
        if (candleSticks.size() != static_cast<std::size_t>(SESSION_LENGTH_SECONDS)) {
            Logger::Error("Refusing to write a corpus that does not contain a complete regular session.", true);
            return false;
        }

        std::error_code error;
        Common::Storage::CreateDirectory(outputPath.parent_path(), error);
        if (error) {
            Logger::Error(std::format("Could not create corpus directory: {}", error.message()), true);
            return false;
        }

        auto corpusFileStream = Common::Storage::OpenOutputFile(outputPath, std::ios::out | std::ios::trunc);

        if (corpusFileStream.is_open() == false) {
            Logger::Error(std::format("Could not open corpus file: {}", outputPath.string()), true);
            return false;
        }

        // DecodeTicks guarantees one multiplier per day, so it is written once as file metadata.
        corpusFileStream
            << CORPUS_MULTIPLIER_PREFIX
            << candleSticks.front().Multiplier
            << '\n';

        for (const BidAskCandle& candle : candleSticks) {
            corpusFileStream
                << candle.OpenBid << ','
                << candle.HighBid << ','
                << candle.LowBid << ','
                << candle.CloseBid << ','
                << candle.OpenAsk << ','
                << candle.HighAsk << ','
                << candle.LowAsk << ','
                << candle.CloseAsk
                << '\n';
        }

        corpusFileStream.flush();
        if (corpusFileStream.fail()) {
            Logger::Error(std::format("Failed writing corpus file: {}", outputPath.string()), true);
            return false;
        }

        corpusFileStream.close();
        if (corpusFileStream.fail()) {
            Logger::Error(std::format("Failed closing corpus file: {}", outputPath.string()), true);
            return false;
        }

        return true;
    }

    /**
     * @brief Writes the daily candles as a .rec file of raw Core::MLRecord values, one per second.
     * Each MidDelta is the change in close mid price (dollars) from the previous second; the first is 0.
     */
    bool SaveDayRecordsToDisk(
        const std::vector<BidAskCandle>& candleSticks,
        const std::filesystem::path& outputPath)
    {
        if (candleSticks.size() != static_cast<std::size_t>(SESSION_LENGTH_SECONDS)) {
            Logger::Error("Refusing to write records that do not contain a complete regular session.", true);
            return false;
        }

        std::error_code error;
        Common::Storage::CreateDirectory(outputPath.parent_path(), error);
        if (error) {
            Logger::Error(std::format("Could not create records directory: {}", error.message()), true);
            return false;
        }

        auto recFileStream = Common::Storage::OpenOutputFile(
            outputPath,
            std::ios::binary | std::ios::out | std::ios::trunc
        );

        if (recFileStream.is_open() == false) {
            Logger::Error(std::format("Could not open record file: {}", outputPath.string()), true);
            return false;
        }

        const float multiplier = candleSticks.front().Multiplier;

        const auto closeMidPrice =
            [multiplier](const BidAskCandle& candle) -> float {
                const float bidPrice = static_cast<float>(candle.CloseBid) * multiplier;
                const float askPrice = static_cast<float>(candle.CloseAsk) * multiplier;
                return (bidPrice + askPrice) * MIDPOINT_AVERAGE_FACTOR;
            };

        // The open has no previous second to compare against.
        constexpr float FIRST_RECORD_MID_DELTA = 0.0f;
        float previousMidPrice = closeMidPrice(candleSticks.front());

        for (std::size_t i = 0; i < candleSticks.size(); ++i) {
            const float midPrice = closeMidPrice(candleSticks[i]);

            const Core::MLRecord record{
                .MidDelta = i == 0 ? FIRST_RECORD_MID_DELTA : midPrice - previousMidPrice
            };

            recFileStream.write(
                reinterpret_cast<const char*>(&record),
                sizeof(record)
            );

            if (!recFileStream) {
                Logger::Error(std::format("Failed writing ML record to {}", outputPath.string()), true);
                return false;
            }

            previousMidPrice = midPrice;
        }

        recFileStream.flush();
        if (recFileStream.fail()) {
            Logger::Error(std::format("Failed flushing record file: {}", outputPath.string()), true);
            return false;
        }

        recFileStream.close();
        if (recFileStream.fail()) {
            Logger::Error(std::format("Failed closing record file: {}", outputPath.string()), true);
            return false;
        }

        return true;
    }

    /**
     * @brief Executes a request and parses a successful response as JSON.
     * @return The parsed body, or nothing (with a logged warning, except for an empty body) on failure.
     */
    std::optional<Common::JsonUtility> FetchJson(
        Client::SimpleCurlWrapper& curlWrapper,
        Client::CurlRequest& request)
    {
        std::string body;
        request.SetCallback([&body](std::string response) {
            body = std::move(response);
        });
        const Client::CurlRequestEnum result = curlWrapper.ExecuteHttpRequest(request);
        const std::string& uri = request.GetFormattedUri();
        if (result != Client::CurlRequestEnum::SUCCESS) {
            Logger::Warning(std::format("Request failed: {} ({})", uri, request.GetErrorMessage()), true);
            return std::nullopt;
        }
        // The browser path does not report a status, so 0 is accepted.
        const long status = request.GetResponseCode();
        if (status != 0 && (status < HTTP_SUCCESS_STATUS_MIN || status >= HTTP_SUCCESS_STATUS_MAX_EXCLUSIVE)) {
            Logger::Warning(std::format("Request returned HTTP {}: {}", status, uri), true);
            return std::nullopt;
        }
        if (body.empty()) {
            return std::nullopt;
        }
        try {
            return Common::JsonUtility(body);
        }
        catch (const std::exception& exception) {
            Logger::Warning(
                std::format("Response could not be parsed as JSON: {} ({})", uri, exception.what()),
                true
            );
            return std::nullopt;
        }
    }

    /**
     * @brief Reads one hour of tick data from its JSON response.
     *
     * Missing or mistyped fields keep their zero defaults and are then rejected by the range checks.
     * @return The tick data, or nothing if any required field is missing or invalid.
     */
    std::optional<ApiTickResponse> ParseTickResponse(const Common::JsonUtility& hourJson) {
        ApiTickResponse response{};

        try {
            hourJson.TryGet<Common::UnixTimestamp>("timestamp", response.TimestampMs);
            hourJson.TryGet<float>("multiplier", response.Multiplier);
            hourJson.TryGet<float>("bid", response.BidPrice);
            hourJson.TryGet<float>("ask", response.AskPrice);
            hourJson.TryGet<std::vector<std::int32_t>>("times", response.TimeDeltasMs);
            hourJson.TryGet<std::vector<std::int16_t>>("asks", response.AskDeltas);
            hourJson.TryGet<std::vector<std::int16_t>>("bids", response.BidDeltas);
            hourJson.TryGet<std::vector<std::int32_t>>("askVolumes", response.AskVolumes);
            hourJson.TryGet<std::vector<std::int32_t>>("bidVolumes", response.BidVolumes);
        }
        catch (const std::exception& exception) {
            Logger::Warning(
                std::format("Hourly response could not be decoded: {}", exception.what()),
                true
            );
            return std::nullopt;
        }

        if (response.TimestampMs <= 0 ||
            std::isfinite(response.Multiplier) == false || response.Multiplier <= 0.0f ||
            std::isfinite(response.BidPrice) == false || response.BidPrice <= 0.0f ||
            std::isfinite(response.AskPrice) == false || response.AskPrice < response.BidPrice) {
            Logger::Warning("Hourly response contains invalid timestamp, multiplier, bid, or ask values.", true);
            return std::nullopt;
        }

        const std::size_t tickCount = response.TimeDeltasMs.size();
        if (tickCount == 0 ||
            response.AskDeltas.size() != tickCount ||
            response.BidDeltas.size() != tickCount ||
            response.AskVolumes.size() != tickCount ||
            response.BidVolumes.size() != tickCount) {
            Logger::Warning("Hourly response arrays are empty or have different lengths; rejecting the response.", true);
            return std::nullopt;
        }

        const auto isNegative = [](const std::int32_t value) { return value < 0; };
        if (std::ranges::any_of(response.TimeDeltasMs, isNegative) ||
            std::ranges::any_of(response.AskVolumes, isNegative) ||
            std::ranges::any_of(response.BidVolumes, isNegative)) {
            Logger::Warning("Hourly response contains negative time deltas or volumes.", true);
            return std::nullopt;
        }

        return response;
    }

    /**
     * @brief Downloads and parses every UTC hour that intersects the regular session.
     * @return The responses in hour order, or nothing (after logging why the day was rejected).
     */
    std::optional<std::vector<HourlyTickResponse>> FetchSessionHours(
        const Common::DateTime& dt,
        const Common::UnixTimestamp sessionOpenSeconds,
        const Common::UnixTimestamp sessionCloseSeconds,
        Client::SimpleCurlWrapper& curlWrapper)
    {
        // Dukascopy's endpoint is addressed by UTC hour. Derive the exact hours
        // intersecting this New York session instead of assuming a fixed DST offset.
        const std::int64_t firstEpochHour = sessionOpenSeconds / SECONDS_PER_HOUR;
        const std::int64_t lastEpochHour = (sessionCloseSeconds - 1) / SECONDS_PER_HOUR;

        // Pairing the trading date with a UTC hour of day is safe because the regular
        // session (13:30-21:00 UTC across DST) never crosses UTC midnight.
        const std::string ticksUrl = BuildTicksUrl(dt);
        std::vector<HourlyTickResponse> tickResponses;
        tickResponses.reserve(static_cast<std::size_t>(lastEpochHour - firstEpochHour + 1));

        Client::CurlRequest hourRequest("");
        hourRequest.AddHeader(BROWSER_HEADERS);

        for (std::int64_t epochHour = firstEpochHour; epochHour <= lastEpochHour; ++epochHour) {
            const int utcHourOfDay = static_cast<int>(epochHour % HOURS_PER_DAY);

            hourRequest.ReassignUri(ticksUrl + std::to_string(utcHourOfDay));

            const std::optional<Common::JsonUtility> hourJson = FetchJson(curlWrapper, hourRequest);
            if (hourJson.has_value() == false) {
                Logger::Warning(
                    std::format(
                        "Day rejected: {} (no usable response for UTC hour {}).",
                        dt.ToString_Date(),
                        utcHourOfDay
                    ),
                    true
                );
                return std::nullopt;
            }

            std::optional<ApiTickResponse> response = ParseTickResponse(*hourJson);
            if (response.has_value() == false) {
                Logger::Warning(
                    std::format(
                        "Day rejected: {} (invalid data for UTC hour {}).",
                        dt.ToString_Date(),
                        utcHourOfDay
                    ),
                    true
                );
                return std::nullopt;
            }

            tickResponses.push_back(HourlyTickResponse{
                .EpochHour = epochHour,
                .Data = std::move(*response)
            });
        }

        return tickResponses;
    }

    /**
     * @brief Fetches, validates, and writes one complete trading day, replacing any existing files.
     * @return true only if both files were committed and their validation marker was written.
     */
    bool ExportFullDay(const Common::DateTime& dt, Client::SimpleCurlWrapper& curlWrapper) {
        const std::filesystem::path corpusPath = Common::Storage::CORPUS_BASE_PATH / (dt.ToString_Date() + ".corpus");
        const std::filesystem::path recordsPath = Common::Storage::RECORDS_BASE_PATH / (dt.ToString_Date() + ".rec");

        const std::filesystem::path corpusTemporary = BuildTemporaryPath(corpusPath);
        const std::filesystem::path recordsTemporary = BuildTemporaryPath(recordsPath);
        const std::filesystem::path validationTemporary = BuildTemporaryPath(BuildValidationPath(corpusPath));

        if (RecoverInterruptedDayCommit(corpusPath, recordsPath) == false) {
            Logger::Error(std::format("Could not recover existing files for {}. Day was not modified.", dt.ToString_Date()), true);
            return false;
        }

        // New York time is used here so the session follows US daylight-saving changes.
        const Common::UnixTimestamp sessionOpenSeconds = Common::DateTime(
            dt.GetYear(), dt.GetMonth(), dt.GetDay(), SESSION_OPEN_HOUR, SESSION_OPEN_MINUTE, 0, true
        ).GetTimestamp();
        const Common::UnixTimestamp sessionCloseSeconds = sessionOpenSeconds + SESSION_LENGTH_SECONDS;

        const std::optional<std::vector<HourlyTickResponse>> tickResponses =
            FetchSessionHours(dt, sessionOpenSeconds, sessionCloseSeconds, curlWrapper);
        if (tickResponses.has_value() == false) {
            return false;
        }

        const std::optional<std::vector<Tick>> ticks = DecodeTicks(
            *tickResponses, ToMilliseconds(sessionOpenSeconds), ToMilliseconds(sessionCloseSeconds)
        );

        if (ticks.has_value() == false) {
            Logger::Warning(
                std::format(
                    "Day rejected: {} (tick data failed hourly coverage, timestamp, price, volume, or multiplier validation).",
                    dt.ToString_Date()
                ),
                true
            );
            return false;
        }

        const std::optional<std::vector<BidAskCandle>> candleSticks =
            ExtractOneSecondCandlesticks(*ticks, sessionOpenSeconds, sessionCloseSeconds);

        if (candleSticks.has_value() == false ||
            candleSticks->size() != static_cast<std::size_t>(SESSION_LENGTH_SECONDS)) {
            Logger::Warning(
                std::format(
                    "Day rejected: {} (could not construct a complete, correctly anchored session).",
                    dt.ToString_Date()
                ),
                true
            );
            return false;
        }

        if (RemoveFileIfExists(corpusTemporary) == false ||
            RemoveFileIfExists(recordsTemporary) == false ||
            RemoveFileIfExists(validationTemporary) == false) {
            return false;
        }

        if (SaveDayCorpusToDisk(*candleSticks, corpusTemporary) == false ||
            SaveDayRecordsToDisk(*candleSticks, recordsTemporary) == false) {
            RemoveFileIfExists(corpusTemporary);
            RemoveFileIfExists(recordsTemporary);
            Logger::Warning(
                std::format("Day rejected: {} (could not write both staged output files).", dt.ToString_Date()),
                true
            );
            return false;
        }

        // Re-read what was actually written, so a short or corrupt write never reaches the commit.
        if (HasCompleteDayStructure(corpusTemporary, recordsTemporary) == false) {
            RemoveFileIfExists(corpusTemporary);
            RemoveFileIfExists(recordsTemporary);
            Logger::Warning(
                std::format("Day rejected: {} (staged files failed post-write integrity checks).", dt.ToString_Date()),
                true
            );
            return false;
        }

        if (CommitDayFiles(corpusTemporary, recordsTemporary, corpusPath, recordsPath) == false) {
            RemoveFileIfExists(corpusTemporary);
            RemoveFileIfExists(recordsTemporary);
            Logger::Error(
                std::format("Day export failed: {} (validated files could not be committed).", dt.ToString_Date()),
                true
            );
            return false;
        }

        if (WriteDayValidationMarker(corpusPath, recordsPath) == false) {
            Logger::Warning(
                std::format("Day files were installed, but their validation marker could not be written: {}", dt.ToString_Date()),
                true
            );
            return false;
        }

        Logger::Info(
            std::format(
                "Day processed: {} ({} candles; all required UTC hours validated)",
                dt.ToString_Date(),
                candleSticks->size()
            ),
            true
        );

        return true;
    }

    /**
     * @brief Recovers one weekday's files, then downloads it unless a validated copy may be kept.
     * Exceptions are logged here so one bad day does not stop the whole export.
     * @return true if the day is complete on disk afterwards.
     */
    bool ExportWeekday(
        const Common::DateTime& exportDate,
        const std::filesystem::path& corpusPath,
        const std::filesystem::path& recordsPath,
        const bool replaceExisting,
        Client::SimpleCurlWrapper& curlWrapper)
    {
        const std::string recordFile = recordsPath.filename().string();

        try {
            const bool filesRecovered = RecoverInterruptedDayCommit(corpusPath, recordsPath);
            if (filesRecovered == false) {
                Logger::Error(
                    std::format("Existing files could not be safely recovered: {}. Day skipped.", exportDate.ToString_Date()),
                    true
                );
                return false;
            }

            const bool existingFilesAreComplete = IsCompleteDayOnDisk(corpusPath, recordsPath);
            if (replaceExisting || existingFilesAreComplete == false) {
                return ExportFullDay(exportDate, curlWrapper);
            }

            Logger::Info(
                std::format("Existing complete day skipped: {}", exportDate.ToString_Date()),
                true
            );
            return true;
        }
        catch (const std::exception& error) {
            Logger::Error(std::format("Day export failed for {}: {}", recordFile, error.what()), true);
        }
        catch (...) {
            Logger::Error(std::format("Day export failed for {}: unknown error", recordFile), true);
        }

        return false;
    }

} // namespace

    void BeginCorpusExport(bool replaceExisting) {
        const std::string headerMessage = replaceExisting ?
            "   Beginning full corpus export" : "   Beginning missing records export";
        Logger::Info("========================================", true);
        Logger::Info(headerMessage, true);
        Logger::Info("========================================", true);

        FailedRecordFiles failedRecords(Common::Storage::RECORDS_BASE_PATH / "failed_downloads.json");

        // Progress view state; the renderer reads it on the UI thread, so change it only through UI::Update.
        std::string status{};
        std::string currentDate{};
        std::size_t daysElapsed = 0;
        auto view = UI::Get().PushView([&] {
            const float progress =
                Core::Setup::TOTAL_DAYS == 0
                ? 0.0f
                : static_cast<float>(daysElapsed) /
                static_cast<float>(Core::Setup::TOTAL_DAYS);
            return ftxui::window(
                ftxui::text("Downloading Historical Records") | ftxui::bold,
                ftxui::vbox({
                    ftxui::text(status),
                    ftxui::separator(),
                    ftxui::hbox({
                        ftxui::text("Current date: "),
                        ftxui::text(currentDate) | ftxui::bold,
                    }),
                    ftxui::gauge(progress),
                    ftxui::text(
                        std::format(
                            "{} / {} days",
                            daysElapsed,
                            Core::Setup::TOTAL_DAYS
                        )
                    )
                }) |
                ftxui::size(ftxui::WIDTH, ftxui::GREATER_THAN, MIN_PROGRESS_WINDOW_WIDTH)
            );
        });
        UI::Get().Refresh();

        // One curl session (not the browser worker) shared by every request in this run.
        Client::SimpleCurlWrapper curlWrapper;

        // The instrument description doubles as a connectivity check before any day is touched.
        std::string description{};
        {
            Client::CurlRequest infoRequest(INSTRUMENT_INFO_URL);
            infoRequest.AddHeader(BROWSER_HEADERS);
            const std::optional<Common::JsonUtility> spyData = FetchJson(curlWrapper, infoRequest);
            if (spyData) {
                spyData->TryGet<std::string>("description", description);
            }
            else {
                Logger::Error(
                    "Unable to access info URI. Terminating process.",
                    true
                );
            }
        }

        if (description.empty()) {
            Logger::Error("Description empty. Terminating process.", true);
            return;
        }

        Logger::Info(
            std::format(
                "Description: {}",
                description
            ), true
        );

        for (Common::DateTime exportDate = Core::Setup::BEGIN_DATE; exportDate <= Core::Setup::END_DATE; exportDate.NextDay()) {
            UI::Get().Update([&] {
                currentDate = exportDate.ToString_Date();
                status = std::format("Processing {}", currentDate);
            });

            const std::filesystem::path corpusPath = Common::Storage::CORPUS_BASE_PATH / (exportDate.ToString_Date() + ".corpus");
            const std::filesystem::path recordsPath = Common::Storage::RECORDS_BASE_PATH / (exportDate.ToString_Date() + ".rec");
            const std::string recordFile = recordsPath.filename().string();

            if (exportDate.IsWeekday() == false) {
                Logger::Warning(
                    std::format("Weekend skipped: {}", exportDate.ToString_Date()),
                    true
                );
            }
            else if (failedRecords.ShouldSkip(recordFile, replaceExisting)) {
                UI::Get().Update([&] { status = std::format("Skipping previously failed {}", recordFile); });
                Logger::Info(std::format("Previously failed record file skipped: {}", recordFile), true);
            }
            else {
                const bool completed = ExportWeekday(exportDate, corpusPath, recordsPath, replaceExisting, curlWrapper);

                // Persist each result immediately. A tracking-file write error stops the run
                // instead of continuing with failures that would not survive a restart.
                if (completed) failedRecords.ClearFailure(recordFile);
                else failedRecords.MarkFailed(recordFile);
            }
            UI::Get().Update([&] { ++daysElapsed; });
        }
    }
}
