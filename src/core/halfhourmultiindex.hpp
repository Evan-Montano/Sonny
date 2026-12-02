// halfhourmultiindex.hpp
// The magnitude and direction indexes of one half-hour, built and queried together.

#pragma once

#include "core/structures.hpp"
#include "halfhourindex.hpp"

#include <cstddef>
#include <filesystem>
#include <map>
#include <span>
#include <vector>

namespace Core {

    /**
     * @brief Factor applied to each bucket resolution's share of a magnitude distance, keyed by resolution seconds.
     * See SessionMultiIndex::MagnitudeDistanceScale for why half-hour distances need rescaling.
     */
    using MagnitudeDistanceScales = std::map<std::size_t, double>;

    /**
     * @brief Pairs the magnitude and direction indexes of one half-hour for a single window shape.
     *
     * Both features are derived from the same bucket displacements (see windowfeatures.hpp):
     * magnitude coordinates are |net displacement| z-scored per bucket resolution with this
     * half-hour's statistics; direction coordinates are sign(net displacement) scaled by sqrt of the
     * bucket's temporal weight. Historical windows and live queries pass through identical code.
     */
    class HalfHourMultiIndex {
    private:
        // SUB-INDEX CLASSES

        /**
         * @brief Stores normalized absolute bucket displacements: how far the price moved in each bucket.
         */
        class HalfHourIndex_Magnitude : public HalfHourIndex {
        public:
            // CONSTRUCTORS

            HalfHourIndex_Magnitude(const std::size_t &numOfSeconds, IndexShape shape, const TrainingCorpus* training = nullptr);

            // METHODS

            void AddWindows(
                const HistoricalWindowDisplacements& windows,
                const std::filesystem::path& recordFilePath,
                std::size_t firstRecordIndex
            ) override;

            /**
             * @brief The normalized query vector for one window's bucket displacements.
             */
            std::vector<float> QueryVector(std::span<const float> displacements) const;

            /**
             * @brief Converts each result's distance from this half-hour's units to the common scale.
             *
             * A single-resolution window needs one factor for the whole distance, applied to the FAISS
             * distance exactly as before mixed-resolution support. A mixed window needs a different
             * factor per resolution, so the distance is recomputed coordinate by coordinate from the
             * stored vector.
             */
            void RescaleDistances(
                std::vector<QueryResult>& results,
                std::span<const float> queryVector,
                const MagnitudeDistanceScales& scales
            ) const;

            /**
             * @brief Public read access to the parameters this index's vectors were normalized with.
             */
            const MagnitudeNormalization& GetNormalizationParameters() const;
        };

        /**
         * @brief Stores temporally weighted bucket directions: which way the price moved in each bucket.
         */
        class HalfHourIndex_Direction : public HalfHourIndex {
        public:
            // CONSTRUCTORS

            HalfHourIndex_Direction(const std::size_t &numOfSeconds, IndexShape shape, const TrainingCorpus* training = nullptr);

            // METHODS

            void AddWindows(
                const HistoricalWindowDisplacements& windows,
                const std::filesystem::path& recordFilePath,
                std::size_t firstRecordIndex
            ) override;

            /**
             * @brief The weighted direction query vector for one window's bucket displacements.
             */
            std::vector<float> QueryVector(std::span<const float> displacements) const;

        private:
            // MEMBERS

            /**
             * @brief sqrt(temporal weight) of each coordinate, shared by stored and query vectors.
             */
            std::vector<float> _coordinateScales;
        };

        // MEMBERS

        /**
         * @brief Sub-index containing data for only MidDelta magnitude.
         */
        HalfHourIndex_Magnitude _index_magnitude;

        /**
         * @brief Sub-index containing data for only MidDelta direction.
         */
        HalfHourIndex_Direction _index_direction;

        /**
         * @brief Window layout and weighting both sub-indexes were built for.
         */
        IndexShape Shape;

    public:
        // CONSTRUCTORS

        /**
         * @brief Loads a half-hour index for a specific input-window configuration: the magnitude and
         * direction sub-indexes.
         */
        HalfHourMultiIndex(const std::size_t &numOfSeconds, IndexShape shape, const TrainingCorpus* training = nullptr);

        // MEMBERS

        /**
         * @brief Multi-vector result struct containing the query results of both
         * the magnitude index and directional index.
         */
        struct MultiQueryResult {
            // MEMBERS

            std::vector<HalfHourIndex::QueryResult> MagnitudeResults;
            std::vector<HalfHourIndex::QueryResult> DirectionResults;
        };

        // METHODS

        /**
         * @brief Sets the magnitude normalization (one entry per window resolution). Used during index construction.
         */
        void SetNormalizationParameters(const MagnitudeNormalization& normalization);

        /**
         * @brief Returns the normalization parameters of the magnitude sub-index.
         *
         * Each half-hour is normalized on its own, so its magnitude distances are in units of its own
         * standard deviations. SessionMultiIndex uses these to put every half-hour on one scale.
         */
        const MagnitudeNormalization& GetNormalizationParameters() const;

        /**
         * @brief Adds every window that starts in a span of one day's historical records to both sub-indexes.
         *
         * The span must hold the windows' records only (no future): window i covers records
         * [i, i + WindowSeconds) and is stored as starting at session second recordOffset + i.
         * Spans shorter than one window are skipped with a warning.
         */
        void AddVectorsToIndex(
            std::span<const Core::MLRecord> records,
            const std::filesystem::path &recFilePath,
            std::size_t recordOffset
        );

        /**
         * @brief Finds the nearest historical windows to a raw (unnormalized) query window in both sub-indexes.
         *
         * Results are ordered by distance; ties go to the vector added first. Setup adds days newest
         * first, so tied matches (common in the direction index) prefer the most recent days.
         *
         * @param query Exactly WindowSeconds one-second records, oldest first, ending at the anchor.
         * @param maxResults Most results per sub-index.
         * @param magnitudeScales Per-resolution factors converting magnitude distances to a common scale;
         *        empty leaves them in this half-hour's own units.
         */
        MultiQueryResult Query(
            std::span<const MLRecord> query,
            std::size_t maxResults,
            const MagnitudeDistanceScales& magnitudeScales = {}
        ) const;

        /**
         * @brief Checks that both sub-indexes for a segment exist on disk. The magnitude index needs its
         * index, metadata, and normalization files; the direction index has no normalization file.
         * Constructing a HalfHourMultiIndex without them creates new, empty indexes that are written
         * back to disk on destruction, so read-only callers (like the live runtime) must check first.
         *
         * @param numOfSeconds Any second inside the segment, measured from the market open.
         * @param shape Input window configuration the indexes were built for.
         * @return true if every required file is present.
         */
        static bool FilesExist(std::size_t numOfSeconds, IndexShape shape, const TrainingCorpus* training = nullptr);

        /**
         * @brief Deletes both sub-indexes of a segment so they can be rebuilt from scratch.
         * @throws std::filesystem::filesystem_error If cleanup fails; do not construct a replacement.
         */
        static void DeleteFiles(std::size_t numOfSeconds, IndexShape shape, const TrainingCorpus* training = nullptr);

    };

}
