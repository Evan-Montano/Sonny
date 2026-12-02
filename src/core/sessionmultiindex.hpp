// sessionmultiindex.hpp
// Holds the class definition for SessionMultiIndex: the loaded half-hour indexes of one window shape, searched as one.

#pragma once

#include "halfhourindex.hpp"
#include "halfhourmultiindex.hpp"
#include "structures.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <map>
#include <span>
#include <vector>

namespace Core {

    /**
     * @brief Holds the HalfHourMultiIndex of several half-hour segments for one input window and
     * answers a query with the nearest matches across all of them.
     *
     * Each segment is only a source of candidates. They are pooled, ranked together, and capped once,
     * so the result is the nearest matches overall rather than the nearest per segment.
     * Magnitude and direction candidates are pooled, ranked, and capped separately throughout.
     *
     * Which segments are held is chosen by the caller (see SelectSegments and LoadSegments), because
     * a full session of indexes can be far larger than the machine's memory.
     */
    class SessionMultiIndex {
    public:
        // MEMBERS

        /**
         * @brief Number of half-hour segments in the regular session (09:30-16:00 ET).
         */
        static constexpr std::size_t SEGMENT_COUNT = Runtime::SESSION_SECONDS / Runtime::SECONDS_PER_SEGMENT;

        /**
         * @brief Number of session seconds covered by one segment.
         */
        static constexpr std::size_t SECONDS_PER_SEGMENT = Runtime::SECONDS_PER_SEGMENT;

        /**
         * @brief Shares loaded half-hour indexes between definitions with the same shape, keyed by (shape, half-hour).
         * Weak pointers, so a half-hour is freed as soon as no definition holds it.
         */
        using SegmentCache = std::map<std::pair<IndexShape, std::size_t>, std::weak_ptr<HalfHourMultiIndex>>;

        // CONSTRUCTOR

        /**
         * @brief Creates an index for the given input window with no segments loaded yet.
         *
         * @param shape Input window the indexes were built for.
         */
        explicit SessionMultiIndex(IndexShape shape, const TrainingCorpus* training = nullptr, SegmentCache* cache = nullptr);

        // METHODS

        /**
         * @brief Chooses which segments to hold when only maxSegments fit in memory: the run of
         * consecutive segments nearest the current time of day.
         *
         * The run is centred on currentSegment (taking the extra later segment when it cannot be
         * centred exactly) and slides back inside the session at either end. With 8 segments allowed
         * in the last half hour, that is the 8 segments up to the close.
         *
         * @param currentSegment Segment the live window falls in; past the close counts as the last one.
         * @param maxSegments Most segments to return; values above SEGMENT_COUNT behave as SEGMENT_COUNT.
         * @return The chosen segments in session order; empty when maxSegments is 0.
         */
        static std::vector<std::size_t> SelectSegments(std::size_t currentSegment, std::size_t maxSegments, std::size_t available = SEGMENT_COUNT);

        /**
         * @brief Makes the held segments match the given list: releases the ones no longer listed,
         * then loads the newly listed ones. Segments already held are left alone.
         *
         * Releasing comes first so the outgoing and incoming segments are never in memory together.
         * A segment whose files are missing is skipped with a warning, and one that fails to load is
         * skipped with an error; neither is tried again, and the remaining segments are still
         * searched. Nothing is written to disk.
         *
         * @param segments Segments to hold, each below SEGMENT_COUNT.
         * @throws std::out_of_range If a segment is not below SEGMENT_COUNT.
         */
        void LoadSegments(std::span<const std::size_t> segments);

        /**
         * @brief Number of segments that are loaded and take part in queries.
         */
        std::size_t LoadedSegmentCount() const;

        /**
         * @brief The segments that are loaded and take part in queries, in session order.
         */
        std::vector<std::size_t> LoadedSegments() const;

        /**
         * @brief Queries every loaded segment and returns the nearest matches across all of them.
         * Returns no results while no segment is loaded.
         *
         * Up to maxResults candidates are taken from each segment, pooled per sub-index, reduced with
         * SelectNearest, and capped at maxResults overall. Magnitude distances are first converted
         * to one common scale (see MagnitudeDistanceScale); direction distances need no conversion.
         *
         * Each half-hour preselects its candidates by its own normalized distance. For a single-
         * resolution window the conversion is one positive factor, so that preselection is exactly
         * the common-scale order. For a mixed-resolution window each resolution has its own factor,
         * so the half-hour's top candidates are a close (not exact) approximation of its top
         * candidates on the common scale; the returned distances themselves are exact.
         *
         * @param query Raw, unnormalized window of exactly the configured input-window length.
         * @param maxResults Cap applied to each segment's candidates and again to the pooled result.
         * @return Magnitude and direction results, each nearest first.
         */
        HalfHourMultiIndex::MultiQueryResult Query(
            std::span<const MLRecord> query,
            std::size_t maxResults
        ) const;

        /**
         * @brief Reduces pooled candidates to the nearest maxResults distinct historical windows.
         *
         * Order is by distance, then newest trading day, then earliest record, so the result does not
         * depend on the order the segments were searched in and tied matches prefer the most recent
         * days. This is the same order a single index returns ties in, because Setup adds days newest
         * first and FAISS breaks ties by the lowest vector ID; the two must stay in step, or a segment
         * could cut off tied candidates that the pooled ranking would have preferred.
         * A window that appears more than once (same trading day and record index) is kept once,
         * with its smallest distance. Candidates without a finite distance are dropped.
         *
         * @param candidates Candidates from any number of segments, in any order.
         * @param maxResults Most results to return.
         * @return The selected candidates, nearest first.
         */
        static std::vector<HalfHourIndex::QueryResult> SelectNearest(
            std::vector<HalfHourIndex::QueryResult> candidates,
            std::size_t maxResults
        );

        /**
         * @brief Standard deviation the segments would share if they had been normalized together.
         * Used as the common unit for magnitude distances, separately for each bucket resolution.
         *
         * @param parameters Normalization parameters of each loaded segment.
         * @return The pooled population standard deviation, or 0 if there are no samples.
         */
        static double PooledStandardDeviation(std::span<const NormalizationParameters> parameters);

        /**
         * @brief Factor that converts a segment's magnitude distance to the common scale.
         *
         * A segment stores (|displacement| - mean) / stddev using its own statistics for that bucket
         * resolution. The mean cancels out of a distance, so each coordinate's squared difference is
         * the raw squared difference divided by its stddev^2. Segments with larger price moves (the open and close) therefore report
         * smaller distances for the same raw difference, and their distances cannot be compared with
         * another segment's as they are. Multiplying by (segmentStdDev / referenceStdDev)^2 puts
         * every segment in units of the reference instead.
         *
         * @return The factor, or 0 when either standard deviation is not positive (not comparable).
         */
        static double MagnitudeDistanceScale(double segmentStdDev, double referenceStdDev);

    private:
        // MEMBERS

        /**
         * @brief Window layout and weighting of every half-hour index held.
         */
        IndexShape Shape;

        /**
         * @brief Optional cache shared with other definitions; not owned.
         */
        SegmentCache* Cache;

        /**
         * @brief Pinned training corpus the indexes were built from; null in tests that build unpinned indexes.
         */
        const TrainingCorpus* Training;

        /**
         * @brief One entry per segment in session order; nullptr where the segment is unavailable.
         */
        std::array<std::shared_ptr<HalfHourMultiIndex>, SEGMENT_COUNT> _segments{};

        /**
         * @brief Segments that were missing or failed to load, so they are not tried on every change.
         */
        std::array<bool, SEGMENT_COUNT> _unavailable{};

        /**
         * @brief MagnitudeDistanceScale of each segment per bucket resolution; empty where the
         * segment is not loaded or its magnitude distances cannot be compared.
         */
        std::array<MagnitudeDistanceScales, SEGMENT_COUNT> _magnitudeDistanceScales{};

        // METHODS

        /**
         * @brief Recalculates _magnitudeDistanceScales for the segments that are loaded now.
         * The common scale is pooled from the loaded segments, so it changes whenever they do.
         */
        void UpdateMagnitudeDistanceScales();
    };

}
