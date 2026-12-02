// halfhourindex.hpp
// One persisted FAISS index (magnitude or direction) for one half-hour of the session, plus its
// window-location metadata and sidecar files.

#pragma once

#include "structures.hpp"
#include "inputconfig.hpp"
#include "windowfeatures.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <faiss/IndexFlat.h>
#include <faiss/index_io.h>

#include <filesystem>
#include <optional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

class HalfHourIndex_Test;

namespace Core {
    class TrainingCorpus;

    /**
     * @brief Owns one exact FAISS IndexFlatL2 for one half-hour and one feature, with its metadata files.
     *
     * On disk a sub-index is four files under storage/indexes and storage/metadata: the FAISS vectors,
     * one 12-byte WindowLocation per vector (FAISS ID = position), a JSON sidecar that records how the
     * vectors were built (normalization statistics for magnitude, temporal weighting for direction),
     * and, for training-pinned builds, a SHA-256 seal tying all of them together.
     *
     * Constructing an index whose files exist loads it (read-only callers must check FilesExist first,
     * because a missing index is created empty and saved again on destruction).
     */
    class HalfHourIndex {
    protected:
        // MEMBERS

        /**
         * @brief Boolean to track if this index has normalization params.
         * 
         */
        bool _hasNormalizationParameters{false};

        /**
         * @brief Window layout, temporal weighting, and horizon this index was built for.
         */
        IndexShape Shape;

        /**
         * @brief Length of each FAISS vector: one coordinate per window bucket.
         */
        int _dimension{static_cast<int>(Shape.Dimension())};

        /**
         * @brief Struct to represent the binary-encoded metadata.
         * 
         */
        struct WindowLocation {
            // MEMBERS

            uint32_t RecordIndex;
            std::array<char, 8> TradingDay; // "yyyymmdd" and will have to translate -> yyyy-mm-dd.rec
        };

        static_assert(sizeof(WindowLocation) == 12);

        /**
         * @brief Vector of window metadata. The index represents the faiss ID.
         * 
         */
        std::shared_ptr<std::vector<WindowLocation>> _windowLocations = std::make_shared<std::vector<WindowLocation>>();

        /**
         * @brief Underlying FAISS index, sized for this input window.
         */
        faiss::IndexFlatL2 _index;

        /**
         * @brief Boolean to track if the caller made any changes to the structure during the object's lifetime.
         * 
         */
        bool Updated = false;

        /**
         * @brief Magnitude statistics per bucket resolution; empty for direction indexes.
         * The same statistics normalize stored vectors and every later query.
         */
        MagnitudeNormalization _magnitudeNormalization{};

        bool LocationsInterned = false;

        // METHODS

        /**
         * @brief Gives this index a private copy of its locations before they are modified.
         * Loaded location tables are shared between indexes with identical contents (see LoadMetadata).
         */
        void DetachLocations();

        /**
         * @brief Adds windowCount vectors (windowCount × dimension floats) and their consecutive locations.
         */
        void AddConsecutiveWindows(
            std::span<const float> vectors,
            std::size_t windowCount,
            const std::filesystem::path& recordFilePath,
            std::size_t firstRecordIndex
        );

    private:
        // MEMBERS

        /**
         * @brief Static variable to easily identify num of seconds per half-hour.
         * 
         */
        static constexpr std::size_t SECONDS_PER_HALF_HOUR = 1800;

        /**
         * @brief Describes the total number of minutes in a full trading day.
         * 
         */
        static constexpr std::size_t MARKET_OPEN_MINUTES = 9 * 60 + 30;

        /**
         * @brief Total number of half-hours in a full trading day.
         * 
         */
        static constexpr std::size_t TOTAL_HALF_HOURS = 13;

        /**
         * @brief Stored path of the index file.
         * 
         */
        std::filesystem::path _indexPath;

        /**
         * @brief Stored path of the metadata file.
         * 
         */
        std::filesystem::path _metadataPath;

        /**
         * @brief Path for normalization json metadata.
         * 
         */
        std::filesystem::path _normalizationPath;

        /**
         * @brief Optional index type for index sub-types.
         * 
         */
        std::optional<std::string_view> _indexType{std::nullopt};
        bool VerifyPayload{};

        // METHODS

        /**
         * @brief Returns the appropriate index file name based on the number of minutes passed since market start.
         * 
         * @param numOfSeconds Number of seconds that have elapsed since the market opened.
         * @return std::string 
         */
        static std::string GetHalfHourName(std::size_t numOfSeconds);

        /**
         * @brief Digest of the vectors, locations, and normalization statistics, stored in the .sha256 seal.
         */
        std::string PayloadIdentity() const;

        /**
         * @brief Gets the file path of the appropraite index file based on the number of minutes passed since market start.
         * 
         * @param numOfSeconds Number of seconds that have elapsed since the market opened.
         * @return std::filesystem::path 
         */
        static std::filesystem::path GetIndexPath(
            std::size_t numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType = std::nullopt,
            const TrainingCorpus* training = nullptr
        );

        /**
         * @brief Gets the file path of the appropraite metadata file based on the number of minutes passed since market start.
         * 
         * @param numOfSeconds Number of seconds that have elapsed since the market opened.
         * @return std::filesystem::path 
         */
        static std::filesystem::path GetMetadataPath(
            std::size_t numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType = std::nullopt,
            const TrainingCorpus* training = nullptr
        );

        /**
         * @brief Gets the file path of the "yyyy-mm-dd.rec" file based on the shortened "yyyymmdd" array.
         * 
         * @param yyyymmdd 
         * @return std::filesystem::path 
         */
        static std::filesystem::path GetRecordFilePathFromWindowLocation(const std::array<char,8> &yyyymmdd);

        /**
         * @brief Loads the .meta file from disk into the WindowLocation vector.
         * 
         */
        void LoadMetadata();
        
        /**
         * @brief Saves metadata vector to .meta file on disk, deletes existing.
         * 
         */
        void SaveMetadataToDisk();

        /**
         * @brief Initializes the HalfHourIndex object.
         * 
         */
        void Initialize();

        /**
         * @brief Get the Normalization metadata path.
         * 
         * @param numOfSeconds 
         * @return std::filesystem::path 
         */
        static std::filesystem::path GetNormalizationPath(
            std::size_t numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType = std::nullopt,
            const TrainingCorpus* training = nullptr
        );

        /**
         * @brief Loads normalization json into struct.
         * 
         */
        void LoadNormalizationParameters();

        /**
         * @throws std::invalid_argument Unless the map has valid parameters for exactly the layout's resolutions.
         */
        void ValidateMagnitudeNormalization(const MagnitudeNormalization& normalization) const;

        /**
         * @brief Saves normalization struct data to json on disk.
         * 
         */
        void SaveNormalizationParametersToDisk() const;

        /** @brief Reject direction indexes whose stored transform or window layout differs from this build. */
        void LoadDirectionConfiguration() const;

        /** @brief Persist the direction transform used to construct this index. */
        void SaveDirectionConfigurationToDisk() const;

        // FRIENDS AND TEST OVERLOADS
        friend class ::HalfHourIndex_Test;

    public:
        // CONSTRUCTOR

        /**
         * @brief Loads a half-hour index for a specific input-window configuration.
         * 
         * @param numOfSeconds Number of seconds since the start of the market day.
         * @param shape The index dimension size. This also represents the query vector size.
         * @param indexType Type of index this is referring to. See HalfHourMultiIndex for more context.
         */
        HalfHourIndex(
            const std::size_t &numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType = std::nullopt,
            const TrainingCorpus* training = nullptr
        );

        // DESTRUCTOR
        virtual ~HalfHourIndex();

        // MEMBERS
        /**
         * @brief Identifies a historical window and its distance from the query.
         */
        struct QueryResult {
            // MEMBERS

            float Distance;
            std::array<char, 8> TradingDayId;
            uint32_t RecordIndex;

            /**
             * @brief FAISS ID of the matched vector inside the half-hour index that returned it.
             */
            std::int64_t VectorId{-1};
        };

        /**
         * @brief Constants representing index sub-types. To be used internally for pathing
         * to the appropriate index.
         */
        static constexpr std::string_view INX_TYPE_MAGNITUDE = "m";
        static constexpr std::string_view INX_TYPE_DIRECTION = "d";

        // METHODS

        /**
         * @brief Converts every window in a span of historical records into this index's feature and adds it.
         *
         * Window i starts at record firstRecordIndex + i of the day in recordFilePath; that location is
         * stored as the vector's metadata so a match can later be traced to its historical future.
         *
         * @param windows Bucket displacements of every window that starts in the span.
         * @param recordFilePath The day's storage/records/yyyy-mm-dd.rec path (only the date is stored).
         * @param firstRecordIndex Session second at which the first window starts.
         */
        virtual void AddWindows(
            const HistoricalWindowDisplacements& windows,
            const std::filesystem::path& recordFilePath,
            std::size_t firstRecordIndex
        ) = 0;

        /**
         * @brief Takes in a normalized query vector and return the specified number of approximate nearest neighbors.
         * Returned in the form of a QueryResult, which describes the particular (.)rec record and the segment's offset.
         * 
         * @param normalizedQuery 
         * @param maxResults 
         * @return std::vector<QueryResult> 
         */
        std::vector<QueryResult> Query(
            const std::vector<float> &normalizedQuery,
            std::size_t maxResults
        ) const;

        /** @brief Files sealed together for both features of a generated segment. */
        static std::vector<std::filesystem::path> GeneratedFiles(std::size_t offset, IndexShape shape, const TrainingCorpus& training);

        /**
         * @brief Checks that the index, metadata, and normalization files for a segment all exist.
         * Constructing a HalfHourIndex without them creates a new, empty index, so read-only
         * callers (like the live runtime) should check first.
         *
         * @param numOfSeconds Any second inside the segment, measured from the market open.
         * @param shape Input window configuration the index was built for.
         * @return true if all three files are present.
         */
        static bool FilesExist(
            std::size_t numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType = std::nullopt,
            const TrainingCorpus* training = nullptr
        );

        /**
         * @brief Deletes every file of one segment's index (index, metadata, normalization),
         * so it can be rebuilt from scratch. Missing files are ignored.
         * @throws std::filesystem::filesystem_error If a file cannot be removed; rebuilding must stop.
         */
        static void DeleteFiles(
            std::size_t numOfSeconds,
            IndexShape shape,
            std::optional<std::string_view> indexType,
            const TrainingCorpus* training = nullptr
        );

        /**
         * @brief Sets the magnitude normalization used for this index. Used during historical index construction.
         *
         * @param normalization One entry for each resolution of the window layout, and no others.
         * @throws std::logic_error If vectors were already added.
         * @throws std::invalid_argument If the resolutions do not match the layout or a parameter set is invalid.
         */
        void SetNormalizationParameters(const MagnitudeNormalization& normalization);

        /**
         * @brief The stored vector with the given FAISS ID (a view into the index; valid while it lives).
         *
         * @throws std::out_of_range If no vector has that ID.
         */
        std::span<const float> StoredVector(std::int64_t vectorId) const;

        /**
         * @brief Translates the "storage/records/yyyy-mm-dd.rec" path to yyyymmdd array for storing
         * 
         * @param recFile 
         * @return std::array<char,8> 
         */
        static std::array<char,8> ToShortLocationArray(const std::filesystem::path &recordFilePath);

    };
}
