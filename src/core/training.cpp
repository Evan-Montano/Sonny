#include "training.hpp"
#include "setup.hpp"
#include "halfhourmultiindex.hpp"
#include "transformer.hpp"
#include "sessionmultiindex.hpp"
#include "runtime/forecast.hpp"
#include <ranges>
#include "common/storage.hpp"
#include "common/logger.hpp"
#include "runtime/marketclock.hpp"
#include <algorithm>
#include <cmath>
#include <format>
#include <openssl/sha.h>
#include <set>
#include <sys/file.h>

namespace Core {
    Common::DateTime SessionOpen(const std::string& date) {
        if (date.size() != 10)
            throw std::invalid_argument("Expected date YYYY-MM-DD");
        Common::DateTime open(std::stoi(date.substr(0, 4)), std::stoi(date.substr(5, 2)),
                              std::stoi(date.substr(8, 2)), 9, 30, 0, Common::TimeZone::NewYork);
        if (open.ToString_Date() != date)
            throw std::invalid_argument("Invalid date: " + date);
        return open;
    }

    ExperimentSettings ExperimentSettings::Read(bool loadingConcurrently) {
        ExperimentSettings result;
        std::ifstream file("experiment.json");
        if (!file && std::filesystem::exists("experiment.json"))
            throw std::runtime_error("Cannot open experiment.json");
        if (file) {
            const auto json = nlohmann::json::parse(file);
            for (const auto& key : {"segments", "max_configurations"}) {
                if (json.contains(key) && (!json[key].is_number_unsigned() || json[key] == 0))
                    throw std::invalid_argument(std::string(key) + " must be a positive integer");
            }
            if (json.contains("input_seconds")) {
                if (!json["input_seconds"].is_array())
                    throw std::invalid_argument("input_seconds must be an array");
                for (const auto& value : json["input_seconds"]) {
                    if (!value.is_number_unsigned())
                        throw std::invalid_argument("input_seconds entries must be integers");
                }
            }
            result.Windows = json.value("input_seconds", result.Windows);
            result.Segments = json.value("segments", result.Segments);
            result.MaxConfigurations = json.value("max_configurations", result.MaxConfigurations);
            result.Dates = json.value("dates", result.Dates);
            result.Cutoff = json.value("training_before", result.Cutoff);
        }
        std::ranges::sort(result.Dates);
        if (result.Cutoff.empty())
            result.Cutoff = result.Dates.empty()
                                ? Common::DateTime::GetCurrentDateTime(Common::TimeZone::NewYork).ToString_Date()
                                : result.Dates.front();
        result.Validate(false, loadingConcurrently);
        return result;
    }

    void ExperimentSettings::Validate(bool offline, bool loadingConcurrently) const {
        SessionOpen(Cutoff);
        if (Windows.empty() || (loadingConcurrently && Windows.size() > MaxConfigurations) || Segments < 1 ||
            Segments > 13 || std::set<std::size_t>(Windows.begin(), Windows.end()).size() != Windows.size())
            throw std::invalid_argument(
                "Select distinct input windows within max_configurations and 1–13 segments");
        for (auto window : Windows)
            ResolutionIndex(window);
        if (offline && Dates.empty())
            throw std::invalid_argument("Select replay dates in experiment.json");
        std::set<std::string> uniqueDates;
        for (const auto& date : Dates) {
            if (!SessionOpen(date).IsWeekday() || date < Cutoff || !uniqueDates.insert(date).second)
                throw std::invalid_argument("Invalid replay date, duplicate, or training overlap: " + date);
        }
    }

    std::string Sha256(std::span<const unsigned char> bytes) {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256(bytes.data(), bytes.size(), digest);
        std::string result;
        for (auto byte : digest)
            result += std::format("{:02x}", byte);
        return result;
    }

    static std::map<std::string, std::vector<MLRecord>> ReadTrainingDays(const std::string& cutoff) {
        std::map<std::string, std::vector<MLRecord>> days;
        SessionOpen(cutoff);
        const auto firstDate = Setup::BEGIN_DATE.ToString_Date();
        for (const auto& entry : std::filesystem::directory_iterator(Common::Storage::RECORDS_BASE_PATH)) {
            const auto date = entry.path().stem().string();
            if (entry.path().extension() != ".rec" || date < firstDate || date >= cutoff)
                continue;
            SessionOpen(date);
            auto records = Common::Storage::ReadBinaryRecords<MLRecord>(entry.path());
            if (records.size() != Runtime::SESSION_SECONDS ||
                !std::ranges::all_of(records, [](MLRecord r) { return std::isfinite(r.MidDelta); }))
                throw std::runtime_error("Invalid training session: " + date);
            days.emplace(date, std::move(records));
        }
        if (days.empty())
            throw std::runtime_error("No training sessions preceding " + cutoff);
        return days;
    }

    static std::string TrainingIdentity(const std::string& cutoff,
                                        const std::map<std::string, std::vector<MLRecord>>& days) {
        std::string manifest;
        for (const auto& [date, records] : days) {
            manifest += date + Sha256({reinterpret_cast<const unsigned char*>(records.data()),
                                       records.size() * sizeof(MLRecord)});
        }
        return std::format("v4-future{}-", Runtime::FORECAST_HORIZON_SECONDS) + cutoff + "-" +
               Sha256({reinterpret_cast<const unsigned char*>(manifest.data()), manifest.size()});
    }

    TrainingCorpus::TrainingCorpus(const std::string& cutoff)
        : Cutoff(cutoff), Days(ReadTrainingDays(cutoff)), Identity(TrainingIdentity(cutoff, Days)) {}

    std::unique_ptr<std::FILE, decltype(&std::fclose)> TrainingCorpus::LockIndexes(bool writing) const {
        const auto directory = Common::Storage::INDEXES_BASE_PATH / Identity;
        if (writing)
            std::filesystem::create_directories(directory);
        const auto path = directory / ".index.lock";
        std::unique_ptr<std::FILE, decltype(&std::fclose)> lock(std::fopen(path.c_str(), writing ? "a" : "r"),
                                                                &std::fclose);
        if (!lock)
            throw std::runtime_error("Cannot open training index lock. Check index generation and permissions: " +
                                     path.string());
        if (flock(fileno(lock.get()), (writing ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0)
            throw std::runtime_error("Another operation is accessing the index collection: " + Identity);
        return lock;
    }

    void TrainingCorpus::BuildSegment(std::size_t window, std::size_t segment,
                                      const std::function<void(const std::string&, bool)>& progress) const {
        if (segment >= SessionMultiIndex::SEGMENT_COUNT)
            throw std::out_of_range("Invalid training segment");
        const auto width = BucketDuration(window);
        const auto offset = segment * Runtime::SECONDS_PER_SEGMENT;
        const auto lastExclusive = Runtime::SESSION_SECONDS - Runtime::FORECAST_HORIZON_SECONDS;
        const auto count = std::min(lastExclusive - offset, Runtime::SECONDS_PER_SEGMENT + window - 1);
        const auto lock = LockIndexes(true);
        HalfHourMultiIndex::DeleteFiles(offset, window, this);
        {
            HalfHourMultiIndex index(offset, window, this);
            NormalizationAccumulator accumulator;
            for (const auto& [date, day] : Days) {
                const auto records = std::span(day).subspan(offset, count);
                for (const auto bucket : BucketDisplacements(records, width))
                    accumulator.AddRecord({std::abs(bucket.MidDelta)});
                if (progress)
                    progress(date, false);
            }
            index.SetNormalizationParameters(accumulator.GetParameters());
            // FAISS breaks ties by insertion ID. Retain the original newest-day-first order.
            for (const auto& [date, day] : std::views::reverse(Days)) {
                index.AddVectorsToIndex(std::span(day).subspan(offset, count), date + ".rec", offset);
                if (progress)
                    progress(date, true);
            }
        }
        if (!HalfHourMultiIndex::FilesExist(offset, window, this))
            throw std::runtime_error("Failed to persist complete segment");
    }

    void TrainingCorpus::CheckMemory(const ExperimentSettings& settings) const {
        std::uint64_t bytes = 0;
        for (auto window : settings.Windows) {
            const auto perSegment = Days.size() * Runtime::SECONDS_PER_SEGMENT *
                                    (2 * InputVectorDimension(window) * sizeof(float) + 24);
            Logger::Info(std::format("input_seconds={} estimated_bytes_per_segment={}", window, perSegment), true);
            bytes += perSegment * settings.Segments;
        }
        Logger::Info(
            std::format("Estimated combined index working set: {} bytes for {} configurations x {} segments", bytes,
                        settings.Windows.size(), settings.Segments),
            true);
        std::uint64_t available = std::numeric_limits<std::uint64_t>::max();
        std::ifstream memory("/proc/meminfo");
        std::string line;
        while (std::getline(memory, line)) {
            if (line.starts_with("MemAvailable:"))
                available = std::stoull(line.substr(13)) * 1024;
        }
        std::ifstream limitFile("/sys/fs/cgroup/memory.max"), usageFile("/sys/fs/cgroup/memory.current");
        std::uint64_t limit, usage;
        if (limitFile >> limit && usageFile >> usage)
            available = std::min(available, limit - std::min(limit, usage));
        if (bytes > available) {
            throw std::runtime_error(std::format(
                "Indexes require up to {} bytes, available {}. Select fewer configurations or segments.", bytes,
                available));
        }
    }
}
