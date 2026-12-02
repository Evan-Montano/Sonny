// halfhourindex.cpp
// Loading, saving, validating, and searching one half-hour FAISS index and its sidecar files.

#include "halfhourindex.hpp"
#include "../common/storage.hpp"
#include "../common/logger.hpp"
#include "transformer.hpp"
#include "training.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <map>


namespace Core {

    std::string HalfHourIndex::GetHalfHourName(const std::size_t numOfSeconds) {
        const std::size_t bucket = numOfSeconds / SECONDS_PER_HALF_HOUR;

        if (bucket >= TOTAL_HALF_HOURS) {
            throw std::out_of_range(
                std::format("Invalid half-hour offset: {}", numOfSeconds)
            );
        }

        const std::size_t startMinutes = MARKET_OPEN_MINUTES + (bucket * 30);
        const std::size_t endMinutes = startMinutes + 30;

        const std::size_t startHour = startMinutes / 60;
        const std::size_t startMinute = startMinutes % 60;

        const std::size_t endHour = endMinutes / 60;
        const std::size_t endMinute = endMinutes % 60;

        return std::format(
            "{:02}{:02}-{:02}{:02}",
            startHour,
            startMinute,
            endHour,
            endMinute
        );
    }

    namespace {

        /**
         * @brief Sidecar schema versions. Bump when the meaning or layout of a sidecar changes so that
         * indexes built by older code are rejected instead of being misread.
         * Version 5 / 3 introduced window_segments (mixed-resolution windows).
         */
        constexpr int NORMALIZATION_SCHEMA_VERSION = 5;
        constexpr int DIRECTION_SCHEMA_VERSION = 3;

        std::filesystem::path DirectionConfigurationPath(const std::filesystem::path& metadataPath) {
            return metadataPath.parent_path() / (metadataPath.stem().string() + ".direction.json");
        }

        std::string DirectionTransformName(const IndexShape& shape) {
            return shape.HalfLifeSeconds != 0.0 ? "sign_sqrt_normalized_exponential" : "sign";
        }

        bool DirectionConfigurationMatches(const std::filesystem::path& metadataPath, const IndexShape& shape) {
            try {
                std::ifstream input(DirectionConfigurationPath(metadataPath));
                const nlohmann::json json = nlohmann::json::parse(input);

                return json.at("schema_version") == DIRECTION_SCHEMA_VERSION &&
                    json.at("transform") == DirectionTransformName(shape) &&
                    json.at("input_window_seconds") == shape.WindowSeconds() &&
                    json.at("window_segments") == shape.Window.ToJson() &&
                    json.at("dimension") == shape.Dimension() &&
                    json.at("half_life_seconds") == shape.HalfLifeSeconds &&
                    json.at("average_weight") == shape.AverageWeight;
            }
            catch (const std::exception&) {
                return false;
            }
        }

        /**
         * @brief Text form of the normalization statistics for the payload seal; empty for direction indexes.
         */
        std::string NormalizationDescriptor(const MagnitudeNormalization& normalization) {
            std::string descriptor;

            for (const auto& [resolutionSeconds, parameters] : normalization) {
                descriptor += std::format(
                    "{}:{}:{}:{};",
                    resolutionSeconds, parameters.SampleCount, parameters.Mean, parameters.StandardDeviation
                );
            }

            return descriptor;
        }

        /**
         * @brief Appends the window length and optional sub-index type to a base path: <base>/<N>s[/<type>].
         */
        std::filesystem::path SubIndexDirectory(
            const std::filesystem::path &basePath,
            const IndexShape shape,
            const std::optional<std::string_view> indexType, const TrainingCorpus* training
        ) {
            std::filesystem::path directory = basePath;
            if (training) {
                directory /= training->Identity;
                directory /= shape.Identity();
            }
            directory /= std::format("{}s", shape.WindowSeconds());

            if (indexType.has_value()) {
                directory /= *indexType;
            }

            return directory;
        }

    }

    std::filesystem::path HalfHourIndex::GetIndexPath(
        const std::size_t numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    ) {
        return SubIndexDirectory(Common::Storage::INDEXES_BASE_PATH, shape, indexType, training) /
            std::format(
                "{}.index",
                GetHalfHourName(numOfSeconds)
            );
    }

    std::filesystem::path HalfHourIndex::GetMetadataPath(
        const std::size_t numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    ) {
        return SubIndexDirectory(Common::Storage::METADATA_BASE_PATH, shape, indexType, training) /
            std::format(
                "{}.meta",
                GetHalfHourName(numOfSeconds)
            );
    }

    std::filesystem::path HalfHourIndex::GetNormalizationPath(
        const std::size_t numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    ) {
        const std::filesystem::path metadataPath = GetMetadataPath(numOfSeconds, shape, indexType, training);
        return metadataPath.parent_path() / (metadataPath.stem().string() + ".normalization.json");
    }

    std::vector<std::filesystem::path> HalfHourIndex::GeneratedFiles(std::size_t offset, IndexShape shape, const TrainingCorpus& training) {
        std::vector<std::filesystem::path> files;
        for (auto type : {INX_TYPE_MAGNITUDE, INX_TYPE_DIRECTION}) {
            const auto metadata = GetMetadataPath(offset, shape, type, &training);
            files.push_back(GetIndexPath(offset, shape, type, &training));
            files.push_back(metadata);
            files.emplace_back(metadata.string() + ".sha256");
            files.push_back(type == INX_TYPE_MAGNITUDE ? GetNormalizationPath(offset, shape, type, &training) : DirectionConfigurationPath(metadata));
        }
        return files;
    }

    bool HalfHourIndex::FilesExist(
        const std::size_t numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    ) {
        const bool requiresNormalization = (indexType.has_value() && *indexType == INX_TYPE_DIRECTION) == false;

        if (training && !std::filesystem::is_regular_file(
            GetMetadataPath(numOfSeconds,shape,indexType,training).string() + ".sha256")) return false;
        return Common::Storage::FileExists(GetIndexPath(numOfSeconds, shape, indexType, training)) &&
            Common::Storage::FileExists(GetMetadataPath(numOfSeconds, shape, indexType, training)) &&
            (requiresNormalization
                ? Common::Storage::FileExists(GetNormalizationPath(numOfSeconds, shape, indexType, training))
                : DirectionConfigurationMatches(GetMetadataPath(numOfSeconds, shape, indexType, training), shape));
    }

    void HalfHourIndex::DeleteFiles(
        const std::size_t numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    ) {
        for (const auto& path : {
            std::filesystem::path(GetMetadataPath(numOfSeconds,shape,indexType,training).string() + ".sha256"),
            GetIndexPath(numOfSeconds, shape, indexType, training),
            GetMetadataPath(numOfSeconds, shape, indexType, training),
            GetNormalizationPath(numOfSeconds, shape, indexType, training),
            DirectionConfigurationPath(GetMetadataPath(numOfSeconds, shape, indexType, training))
        }) {
            std::error_code error;
            Common::Storage::DeleteFile(path, error);
            if (error) {
                throw std::filesystem::filesystem_error("Cannot clear index files before rebuilding", path, error);
            }
        }
    }

    std::filesystem::path HalfHourIndex::GetRecordFilePathFromWindowLocation(const std::array<char,8> &yyyymmdd) {
        const std::string date(yyyymmdd.data(), yyyymmdd.size());
        const std::string formattedDate =
            date.substr(0, 4) + "-" +
            date.substr(4, 2) + "-" +
            date.substr(6, 2);

        return Common::Storage::RECORDS_BASE_PATH / (formattedDate + ".rec");
    }

    std::array<char,8> HalfHourIndex::ToShortLocationArray(const std::filesystem::path &recordFilePath) {
        const std::string date = recordFilePath.stem().string();
        SessionOpen(date);
        std::array<char, 8> shortDate{};
        std::size_t outputIndex = 0;

        for (const char c : date) {
            if (c != '-') {
                shortDate[outputIndex++] = c;
            }
        }

        return shortDate;
    }

    HalfHourIndex::HalfHourIndex(
        const std::size_t& numOfSeconds,
        const IndexShape shape,
        std::optional<std::string_view> indexType, const TrainingCorpus* training
    )
        : Shape(shape),
        _indexType(indexType),
        VerifyPayload(training != nullptr),
        _dimension(static_cast<int>(shape.Dimension())),
        _index(_dimension),
        _indexPath(GetIndexPath(numOfSeconds, shape, indexType, training)),
        _metadataPath(GetMetadataPath(numOfSeconds, shape, indexType, training)),
        _normalizationPath(GetNormalizationPath(numOfSeconds, shape, indexType, training))
    {
        Initialize();
    }

    void HalfHourIndex::Initialize() {
        if (Common::Storage::FileExists(this->_indexPath)) {
            // Check before reading the large FAISS payload.
            if (_indexType == INX_TYPE_DIRECTION) {
                LoadDirectionConfiguration();
            }
            Logger::Info(
                std::format(
                    "Loading FAISS index: {}",
                    this->_indexPath.string()
                ),
                true
            );

            // Using faiss api to load the (.)index file from path
            faiss::Index *loadedIndex = faiss::read_index(this->_indexPath.string().c_str());

            if (loadedIndex == nullptr) {
                throw std::runtime_error(
                    std::format(
                        "FAISS returned a null index for: {}",
                        this->_indexPath.string()
                    )
                );
            }

            faiss::IndexFlatL2 *flatIndex = dynamic_cast<faiss::IndexFlatL2 *>(loadedIndex);
            if (flatIndex == nullptr) {
                delete loadedIndex;

                throw std::runtime_error(
                    std::format(
                        "Index at {} is not an IndexFlatL2",
                        this->_indexPath.string()
                    )
                );
            }

            if (flatIndex->d != _dimension) {
                const int actualDimension = flatIndex->d;

                delete loadedIndex;

                throw std::runtime_error(
                    std::format(
                        "Index at {} has dimension {}, expected {}",
                        this->_indexPath.string(),
                        actualDimension,
                        _dimension
                    )
                );
            }

            // Take the loaded vectors rather than copying them: a copy briefly holds the whole index
            // twice, which is about a gigabyte for a 60s segment. The dimension was checked above and
            // both are IndexFlatL2, so the vectors and their count are all that differ.
            this->_index.codes = std::move(flatIndex->codes);
            this->_index.ntotal = flatIndex->ntotal;
            delete loadedIndex;
            this->Updated = false;

            Logger::Info(
                std::format(
                    "Loaded {} vectors from {}",
                    this->_index.ntotal,
                    this->_indexPath.string()
                ),
                true
            );

            // Load metadata from file
            if (Common::Storage::FileExists(this->_metadataPath)) {
                LoadMetadata();
            }
            else {
                throw std::runtime_error("Index metadata is missing. Rebuild the indexes.");
            }

            // Laod the normalization parameters associated with this index.
            if (this->_indexType.has_value() && *this->_indexType == INX_TYPE_MAGNITUDE) {
                LoadNormalizationParameters();
            }
            if (VerifyPayload) {
                std::ifstream seal(_metadataPath.string() + ".sha256");
                std::string expected;
                if (!(seal >> expected) || expected != PayloadIdentity())
                    throw std::runtime_error("Index, training identity, locations or normalization digest mismatch");
            }
        }
        else {
            Logger::Info(
                std::format(
                    "Creating new FAISS index: {}",
                    this->_indexPath.string()
                ),
                true
            );

            this->Updated = true;
        }
    }

    HalfHourIndex::~HalfHourIndex() {
        if (this->Updated && std::uncaught_exceptions() == 0) {
            try {
                if (_hasNormalizationParameters == false && this->_indexType.has_value() && *this->_indexType == INX_TYPE_MAGNITUDE) {
                    throw std::runtime_error(
                        "Cannot persist HalfHourIndex without normalization parameters."
                    );
                }

                Logger::Info(
                    std::format(
                        "Saving FAISS index: {}",
                        this->_indexPath.string()
                    ),
                    true
                );

                if (Common::Storage::FileExists(
                        this->_indexPath.parent_path()) == false) {
                    Common::Storage::CreateDirectory(
                        this->_indexPath.parent_path()
                    );
                }

                faiss::write_index(
                    &this->_index,
                    this->_indexPath.string().c_str()
                );

                SaveMetadataToDisk();

                if (this->_indexType.has_value() && *this->_indexType == INX_TYPE_MAGNITUDE) {
                    SaveNormalizationParametersToDisk();
                }
                if (_indexType == INX_TYPE_DIRECTION) {
                    SaveDirectionConfigurationToDisk();
                }
                if (VerifyPayload) Common::Storage::WriteFileAtomically(
                    _metadataPath.string() + ".sha256", PayloadIdentity());
            }
            catch (const std::exception& e) {
                Logger::Error(
                    std::format(
                        "Failed to save HalfHourIndex: {}",
                        e.what()
                    ),
                    true
                );
            }
        }
    }

    void HalfHourIndex::DetachLocations() {
        if (LocationsInterned) {
            _windowLocations = std::make_shared<std::vector<WindowLocation>>(*_windowLocations);
            LocationsInterned = false;
        }
    }

    void HalfHourIndex::AddConsecutiveWindows(
        const std::span<const float> vectors,
        const std::size_t windowCount,
        const std::filesystem::path& recordFilePath,
        const std::size_t firstRecordIndex
    ) {
        if (vectors.size() != windowCount * static_cast<std::size_t>(_dimension)) {
            throw std::invalid_argument("Vector buffer does not hold windowCount vectors of this index's dimension");
        }

        DetachLocations();
        const std::array<char, 8> tradingDay = ToShortLocationArray(recordFilePath);

        for (std::size_t window = 0; window < windowCount; ++window) {
            _windowLocations->push_back(WindowLocation{
                .RecordIndex = static_cast<uint32_t>(firstRecordIndex + window),
                .TradingDay = tradingDay
            });
        }

        _index.add(static_cast<faiss::idx_t>(windowCount), vectors.data());
        Updated = true;
    }

    std::string HalfHourIndex::PayloadIdentity() const {
        const std::span<const unsigned char> vectorBytes(_index.codes.data(), _index.codes.size());
        const std::span<const unsigned char> locationBytes(
            reinterpret_cast<const unsigned char*>(_windowLocations->data()),
            _windowLocations->size() * sizeof(WindowLocation)
        );

        const std::string descriptor = std::format(
            "{}|{}|{}|{}|{}",
            _metadataPath.string(),
            Sha256(vectorBytes),
            Sha256(locationBytes),
            NormalizationDescriptor(_magnitudeNormalization),
            _index.ntotal
        );

        return Sha256({reinterpret_cast<const unsigned char*>(descriptor.data()), descriptor.size()});
    }

    void HalfHourIndex::LoadMetadata() {
        Logger::Info(std::format("Loading metadata: {}", _metadataPath.string()), true);
        auto locations = Common::Storage::ReadBinaryRecords<WindowLocation>(_metadataPath);
        const auto key = Sha256({reinterpret_cast<const unsigned char*>(locations.data()), locations.size()*sizeof(WindowLocation)});
        // Most configurations and both features share identical origins in the first twelve segments.
        static thread_local std::map<std::string,std::weak_ptr<std::vector<WindowLocation>>> pool;
        std::erase_if(pool, [](const auto& entry){ return entry.second.expired(); });
        LocationsInterned = true;
        _windowLocations = pool[key].lock();
        if (!_windowLocations) {
            _windowLocations = std::make_shared<std::vector<WindowLocation>>(std::move(locations));
            pool[key] = _windowLocations;
        }
        if (_windowLocations->size() != static_cast<std::size_t>(_index.ntotal)) {
            throw std::runtime_error("Index metadata count does not match its vectors. Rebuild the indexes.");
        }
        Logger::Info("Successfully loaded metadata", true);
    }

    void HalfHourIndex::SaveMetadataToDisk() {
        Common::Storage::CreateDirectory(_metadataPath.parent_path());
        Common::Storage::WriteBinaryRecords<WindowLocation>(_metadataPath, *_windowLocations);
        Logger::Info(std::format("Successfully saved {} metadata entries", _windowLocations->size()), true);
    }

    void HalfHourIndex::LoadNormalizationParameters() {
        if (Common::Storage::FileExists(_normalizationPath) == false) {
            throw std::runtime_error(std::format(
                "Normalization parameters missing: {}. The historical indexes must be rebuilt.",
                _normalizationPath.string()
            ));
        }

        std::ifstream input(_normalizationPath);
        const nlohmann::json json = nlohmann::json::parse(input);

        const int schemaVersion = json.at("schema_version").get<int>();
        if (schemaVersion != NORMALIZATION_SCHEMA_VERSION) {
            throw std::runtime_error(std::format(
                "Unsupported normalization schema version: {}. Run Update Indexes to rebuild.",
                schemaVersion
            ));
        }

        const std::vector<std::string> expectedFeatureOrder{"absolute_bucket_displacement"};
        if (json.at("feature_order").get<std::vector<std::string>>() != expectedFeatureOrder) {
            throw std::runtime_error("Normalization feature order does not match Sonny's MLRecord layout.");
        }

        const std::size_t storedWindowSeconds = json.at("input_window_seconds").get<std::size_t>();
        const bool sameLayout =
            storedWindowSeconds == Shape.WindowSeconds() &&
            json.at("window_segments") == Shape.Window.ToJson() &&
            json.at("dimension").get<int>() == _dimension;

        if (sameLayout == false) {
            throw std::runtime_error(std::format(
                "Normalization parameters were built for a different window layout ({} seconds); "
                "the configured layout is {}.",
                storedWindowSeconds,
                Shape.Window.Description()
            ));
        }

        if (json.at("standard_deviation") != "population") {
            throw std::runtime_error("Unsupported normalization standard deviation convention.");
        }

        MagnitudeNormalization normalization;
        for (const nlohmann::json& entry : json.at("resolutions")) {
            const NormalizationParameters parameters{
                .SampleCount = entry.at("sample_count").get<std::uint64_t>(),
                .Mean = entry.at("mean").get<double>(),
                .StandardDeviation = entry.at("standard_deviation").get<double>()
            };

            normalization[entry.at("resolution_seconds").get<std::size_t>()] = parameters;
        }

        ValidateMagnitudeNormalization(normalization);
        _magnitudeNormalization = std::move(normalization);
        _hasNormalizationParameters = true;

        Logger::Info(std::format("Loaded normalization parameters: {}", _normalizationPath.string()), true);
    }

    void HalfHourIndex::SaveNormalizationParametersToDisk() const {
        if (_hasNormalizationParameters == false) {
            throw std::runtime_error("Cannot save an index without normalization parameters.");
        }

        nlohmann::json resolutions = nlohmann::json::array();
        for (const auto& [resolutionSeconds, parameters] : _magnitudeNormalization) {
            resolutions.push_back({
                {"resolution_seconds", resolutionSeconds},
                {"sample_count", parameters.SampleCount},
                {"mean", parameters.Mean},
                {"standard_deviation", parameters.StandardDeviation}
            });
        }

        const nlohmann::json json{
            {"schema_version", NORMALIZATION_SCHEMA_VERSION},
            {"input_window_seconds", Shape.WindowSeconds()},
            {"window_segments", Shape.Window.ToJson()},
            {"dimension", _dimension},
            {"feature_order", {"absolute_bucket_displacement"}},
            {"standard_deviation", "population"},
            {"resolutions", std::move(resolutions)}
        };

        Common::Storage::WriteFileAtomically(_normalizationPath, json.dump());

        Logger::Info(std::format("Saved normalization parameters: {}", _normalizationPath.string()), true);
    }

    void HalfHourIndex::LoadDirectionConfiguration() const {
        if (DirectionConfigurationMatches(_metadataPath, Shape) == false) {
            throw std::runtime_error("Direction configuration is missing or incompatible. Rebuild the indexes.");
        }
        Logger::Info(std::format("Direction transform verified for {}.", Shape.Identity()), true);
    }

    void HalfHourIndex::SaveDirectionConfigurationToDisk() const {
        const nlohmann::json json{
            {"schema_version", DIRECTION_SCHEMA_VERSION},
            {"transform", DirectionTransformName(Shape)},
            {"input_window_seconds", Shape.WindowSeconds()},
            {"window_segments", Shape.Window.ToJson()},
            {"dimension", _dimension},
            {"half_life_seconds", Shape.HalfLifeSeconds},
            {"average_weight", Shape.AverageWeight}
        };

        Common::Storage::WriteFileAtomically(DirectionConfigurationPath(_metadataPath), json.dump());
    }

    void HalfHourIndex::SetNormalizationParameters(const MagnitudeNormalization& normalization) {
        if (_index.ntotal > 0) {
            throw std::logic_error("Cannot change normalization parameters after vectors have been indexed.");
        }

        ValidateMagnitudeNormalization(normalization);

        _magnitudeNormalization = normalization;
        _hasNormalizationParameters = true;
        Updated = true;
    }

    void HalfHourIndex::ValidateMagnitudeNormalization(const MagnitudeNormalization& normalization) const {
        std::vector<std::size_t> suppliedResolutions;

        for (const auto& [resolutionSeconds, parameters] : normalization) {
            ValidateNormalizationParameters(parameters);
            suppliedResolutions.push_back(resolutionSeconds);
        }

        // std::map iterates in ascending key order, matching WindowLayout::Resolutions.
        if (suppliedResolutions != Shape.Window.Resolutions()) {
            throw std::invalid_argument("Normalization parameters must cover exactly the window layout's resolutions.");
        }
    }

    std::span<const float> HalfHourIndex::StoredVector(const std::int64_t vectorId) const {
        if (vectorId < 0 || vectorId >= _index.ntotal) {
            throw std::out_of_range(std::format("No stored vector with FAISS ID {}", vectorId));
        }

        const std::size_t dimension = static_cast<std::size_t>(_dimension);
        const float* firstValue = _index.get_xb() + static_cast<std::size_t>(vectorId) * dimension;

        return {firstValue, dimension};
    }

    std::vector<HalfHourIndex::QueryResult> HalfHourIndex::Query(const std::vector<float> &normalizedQuery, const std::size_t maxResults) const {
        if (_hasNormalizationParameters == false && this->_indexType.has_value() && *this->_indexType == INX_TYPE_MAGNITUDE) {
            throw std::logic_error(
                "Cannot query an index without normalization parameters."
            );
        }

        std::vector<QueryResult> res{};

        if (normalizedQuery.size() == static_cast<std::size_t>(_dimension)) {
            if (maxResults > 0 && this->_index.ntotal > 0) {
                const faiss::idx_t resultCount = static_cast<faiss::idx_t>(
                    std::min(maxResults, static_cast<std::size_t>(this->_index.ntotal))
                );

                std::vector<float> distances(static_cast<std::size_t>(resultCount));
                std::vector<faiss::idx_t> ids(static_cast<std::size_t>(resultCount));

                this->_index.search(
                    1,
                    normalizedQuery.data(),
                    resultCount,
                    distances.data(),
                    ids.data()
                );

                res.reserve(static_cast<std::size_t>(resultCount));

                for (std::size_t i = 0; i < static_cast<std::size_t>(resultCount); ++i) {
                    const faiss::idx_t id = ids[i];

                    if (id < 0 || static_cast<std::size_t>(id) >= this->_windowLocations->size()) {
                        Logger::Error(
                            std::format("Missing metadata for FAISS vector ID {}", id)
                        );
                        throw std::runtime_error(
                            std::format("Missing metadata for FAISS vector ID {}", id)
                        );
                    }

                    const WindowLocation &location = (*this->_windowLocations)[static_cast<std::size_t>(id)];
                    res.push_back(QueryResult{
                        .Distance = distances[i],
                        .TradingDayId = location.TradingDay,
                        .RecordIndex = location.RecordIndex,
                        .VectorId = id
                    });
                }
            }
        }
        else {
            Logger::Error(
                std::format(
                    "Query dimension is {}, expected {}",
                    normalizedQuery.size(),
                    _dimension
                )
            );
            throw std::invalid_argument(
                std::format(
                    "Query dimension is {}, expected {}",
                    normalizedQuery.size(),
                    _dimension
                )
            );
        }

        return res;
    }

}
