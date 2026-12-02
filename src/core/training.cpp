#include "training.hpp"

#include "halfhourmultiindex.hpp"
#include "transformer.hpp"
#include "sessionmultiindex.hpp"

#include <ranges>
#include "common/storage.hpp"
#include "common/logger.hpp"
#include "runtime/marketclock.hpp"
#include <algorithm>
#include <cmath>
#include <format>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <set>
#include <sys/file.h>

namespace Core {
    std::string Sha256(std::span<const unsigned char> bytes) {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256(bytes.data(), bytes.size(), digest);
        std::string result;
        for (auto byte : digest)
            result += std::format("{:02x}", byte);
        return result;
    }

    // Stream from disk so verification never has to deserialize an entire FAISS index.
    static std::string FileDigest(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            throw std::runtime_error("Cannot open generated file " + path.string());
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("Cannot initialize SHA-256");
        std::array<char, 65536> buffer;
        while (file) {
            file.read(buffer.data(), buffer.size());
            if (EVP_DigestUpdate(context.get(), buffer.data(), file.gcount()) != 1)
                throw std::runtime_error("Cannot hash " + path.string());
        }
        std::array<unsigned char, SHA256_DIGEST_LENGTH> digest;
        if (file.bad() || !file.eof() || EVP_DigestFinal_ex(context.get(), digest.data(), nullptr) != 1)
            throw std::runtime_error("Cannot finish hashing " + path.string());
        std::string result;
        for (auto byte : digest)
            result += std::format("{:02x}", byte);
        return result;
    }

    static std::map<std::string, std::vector<MLRecord>> ReadTrainingDays(const std::string& firstDate,
                                                                         const std::string& cutoff) {
        std::map<std::string, std::vector<MLRecord>> days;
        SessionOpen(cutoff);
        Logger::Info(std::format("Loading training records from {} through dates before {}...", firstDate, cutoff), true);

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
            if (days.size() % 100 == 0)
                Logger::Info(std::format("Loaded and validated {} training sessions...", days.size()), true);
        }
        if (days.empty())
            throw std::runtime_error("No training sessions preceding " + cutoff);
        Logger::Info(std::format("Loaded and validated {} training sessions.", days.size()), true);
        return days;
    }

    static std::string TrainingIdentity(const std::string& cutoff,
                                        const std::map<std::string, std::vector<MLRecord>>& days) {
        Logger::Info(std::format("Hashing {} training sessions to identify the dataset...", days.size()), true);
        std::size_t completed = 0;
        std::string manifest;
        for (const auto& [date, records] : days) {
            manifest += date + Sha256({reinterpret_cast<const unsigned char*>(records.data()),
                                       records.size() * sizeof(MLRecord)});
            if (++completed % 100 == 0)
                Logger::Info(std::format("Hashed {} / {} training sessions...", completed, days.size()), true);
        }
        Logger::Info("Training dataset identification complete.", true);
        return std::string("v5-") + cutoff + "-" +
               Sha256({reinterpret_cast<const unsigned char*>(manifest.data()), manifest.size()});
    }

    TrainingCorpus::TrainingCorpus(const std::string& firstDate, const std::string& cutoff)
        : Cutoff(cutoff), Days(ReadTrainingDays(firstDate, cutoff)), Identity(TrainingIdentity(cutoff, Days)) {}

    std::unique_ptr<std::FILE, decltype(&std::fclose)> TrainingCorpus::LockIndexes(bool writing) const {
        const auto directory = std::filesystem::path("storage");
        if (writing)
            std::filesystem::create_directories(directory);
        const auto path = directory / ".index.lock";
        std::unique_ptr<std::FILE, decltype(&std::fclose)> lock(std::fopen(path.c_str(), writing ? "a" : "r"),
                                                                &std::fclose);
        if (!lock)
            throw std::runtime_error("Cannot open index lock. Run Update Indexes and check permissions: " +
                                     path.string());
        if (flock(fileno(lock.get()), (writing ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0)
            throw std::runtime_error("Another operation is accessing the index collection: " + Identity);
        return lock;
    }

    void TrainingCorpus::BuildSegment(IndexShape shape, std::size_t segment,
                                      const std::function<void(const std::string&, bool)>& progress) const {
        if (segment >= shape.SegmentCount())
            throw std::out_of_range("Invalid training segment");
        const auto width = shape.BucketSeconds;
        const auto offset = segment * Runtime::SECONDS_PER_SEGMENT;
        const auto lastExclusive = Runtime::SESSION_SECONDS - shape.FutureSeconds;
        const auto count = std::min(lastExclusive - offset, Runtime::SECONDS_PER_SEGMENT + shape.WindowSeconds - 1);

        {
            HalfHourMultiIndex index(offset, shape, this);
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
        if (!HalfHourMultiIndex::FilesExist(offset, shape, this))
            throw std::runtime_error("Failed to persist complete segment");
    }

    void TrainingCorpus::Rebuild(
        const ExperimentSettings& settings,
        const std::function<void(const IndexDefinition&, std::size_t, const std::string&, bool)>& progress) const {
        using namespace Common::Storage;
        const auto manifest = INDEXES_BASE_PATH / "complete.json";
        for (const auto& path :
             {std::filesystem::path("storage"), INDEXES_BASE_PATH.parent_path(), METADATA_BASE_PATH.parent_path()})
            if (std::filesystem::is_symlink(path))
                throw std::runtime_error("Refusing to rebuild through symlink " + path.string());
        const auto lock = LockIndexes(true);
        std::filesystem::remove(manifest);
        std::filesystem::remove_all(INDEXES_BASE_PATH);
        std::filesystem::remove_all(METADATA_BASE_PATH);
        nlohmann::json files = nlohmann::json::object();
        std::set<std::string> shapes;
        for (const auto& index : settings.Active()) {
            if (!shapes.insert(index.Shape.Identity()).second)
                continue;
            for (std::size_t segment = 0; segment < index.Shape.SegmentCount(); ++segment) {
                BuildSegment(index.Shape, segment, [&](const std::string& date, bool indexing) {
                    if (progress)
                        progress(index, segment, date, indexing);
                });
                for (const auto& path :
                     HalfHourIndex::GeneratedFiles(segment * Runtime::SECONDS_PER_SEGMENT, index.Shape, *this))
                    files[path.string()] = FileDigest(path);
            }
        }
        nlohmann::json completed{
            {"dataset", Identity}, {"shapes", shapes}, {"settings", settings.Snapshot}, {"files", std::move(files)}};
        WriteFileAtomically(manifest, completed.dump());
    }

    void TrainingCorpus::Verify(const ExperimentSettings& settings) const {
        try {
            Logger::Info("Verifying generated index files against the completed build...", true);
            std::ifstream input(Common::Storage::INDEXES_BASE_PATH / "complete.json");
            if (!input)
                throw std::runtime_error("missing completed build manifest");
            const auto manifest = nlohmann::json::parse(input);
            if (manifest.at("dataset") != Identity)
                throw std::runtime_error("training corpus has changed");
            const auto built = manifest.at("shapes").get<std::set<std::string>>();
            std::set<IndexShape> verified;
            for (const auto& index : settings.Active()) {
                if (!verified.insert(index.Shape).second)
                    continue;
                if (!built.contains(index.Shape.Identity()))
                    throw std::runtime_error(index.Name + " has no compatible build");
                for (std::size_t segment = 0; segment < index.Shape.SegmentCount(); ++segment) {
                    Logger::Info(std::format("Verifying {} segment {} / {}...", index.Name, segment + 1,
                                             index.Shape.SegmentCount()), true);
                    const auto offset = segment * SessionMultiIndex::SECONDS_PER_SEGMENT;
                    for (const auto& path : HalfHourIndex::GeneratedFiles(offset, index.Shape, *this)) {
                        if (manifest.at("files").at(path.string()) != FileDigest(path))
                            throw std::runtime_error(std::format("{} segment {}: checksum mismatch for {}", index.Name,
                                                                 segment, path.string()));
                    }
                }
                Logger::Info(std::format("Verified all {} segments for {}.", index.Shape.SegmentCount(), index.Name), true);
            }
            Logger::Info("Index verification complete.", true);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::format("{}; run Setup > Update Indexes", error.what()));
        }
    }

    void TrainingCorpus::CheckMemory(const ExperimentSettings& settings) const {
        std::uint64_t bytes = 0;
        std::map<IndexShape, std::set<std::size_t>> selections;
        for (const auto& index : settings.Active())
            selections[index.Shape].insert(index.Segments);
        for (const auto& [shape, counts] : selections) {
            // Identical selections share one session object. Differing selections can briefly
            // hold both the old and new segment as the start of the window crosses a boundary.
            const auto peak = std::min(shape.SegmentCount(), *counts.rbegin() + (counts.size() > 1 ? 1 : 0));
            bytes += Days.size() * Runtime::SECONDS_PER_SEGMENT * (2 * shape.Dimension() * sizeof(float) + 24) * peak;
        }
        Logger::Info(std::format("Estimated index working set: {} bytes", bytes), true);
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
            throw std::runtime_error(
                std::format("Indexes require up to {} bytes, available {}. Select fewer configurations or segments.",
                            bytes, available));
        }
    }
}
