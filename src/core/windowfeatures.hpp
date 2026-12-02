// windowfeatures.hpp
// Turns the one-second records of an input window into the magnitude and direction vectors stored in
// and searched against the FAISS indexes. Historical index construction and live/offline queries
// both go through these functions, so a historical window and an identical live window always
// produce bit-identical vectors.

#pragma once

#include "structures.hpp"
#include "windowlayout.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace Core {

    // ========== BUCKET DISPLACEMENTS ========== //

    /**
     * @brief Net signed midpoint displacement across consecutive one-second records.
     *
     * The records are summed in order in double precision and the total is rounded to float once.
     * Every caller must use this function so stored and query buckets round identically.
     *
     * Magnitude and direction are both derived from this one net value: the magnitude feature is
     * |net| and the direction feature is sign(net). Moves inside a bucket that cancel out therefore
     * contribute nothing, which is deliberate: the sum of |per-second moves| and the sign of each
     * second would describe a different (and noisier) feature.
     *
     * @throws std::invalid_argument If the sum is not finite or exceeds the float range.
     */
    float BucketDisplacement(std::span<const MLRecord> records);

    /**
     * @brief BucketDisplacement of every run of resolutionSeconds records that fits in the span.
     *
     * Entry i covers records [i, i + resolutionSeconds). Returns an empty vector for a short span.
     * @throws std::invalid_argument If resolutionSeconds is zero.
     */
    std::vector<float> RollingBucketDisplacements(std::span<const MLRecord> records, std::size_t resolutionSeconds);

    /**
     * @brief Bucket displacements of one query window, oldest bucket first.
     *
     * @param windowRecords Exactly layout.DurationSeconds() records ending at the prediction anchor.
     * @throws std::invalid_argument If the record count does not match the layout.
     */
    std::vector<float> WindowDisplacements(const WindowLayout& layout, std::span<const MLRecord> windowRecords);

    /**
     * @brief Bucket displacements for every window that starts inside a span of historical records.
     *
     * Overlapping historical windows share most of their buckets, so the displacement of every
     * possible bucket start is computed once per resolution and each window's coordinates are then
     * looked up. The arithmetic per bucket is exactly BucketDisplacement, as on the query path.
     */
    class HistoricalWindowDisplacements {
    public:
        // CONSTRUCTOR

        /**
         * @param layout Window layout whose buckets are looked up.
         * @param records Consecutive one-second records; window w starts at records[w].
         */
        HistoricalWindowDisplacements(const WindowLayout& layout, std::span<const MLRecord> records);

        // METHODS

        /**
         * @brief Number of complete windows that start inside the span.
         */
        std::size_t WindowCount() const { return _windowCount; }

        /**
         * @brief Writes the bucket displacements of the window starting at windowStart, oldest bucket first.
         *
         * @param destination Exactly layout.Dimension() floats.
         */
        void CopyWindowDisplacements(std::size_t windowStart, std::span<float> destination) const;

        /**
         * @brief Displacement of every bucket start in the span for one of the layout's resolutions.
         * Used for normalization statistics, which describe every possible bucket of that width.
         */
        std::span<const float> AllDisplacements(std::size_t resolutionSeconds) const;

    private:
        // MEMBERS

        std::vector<WindowBucket> _buckets;
        std::vector<std::size_t> _resolutions;

        /**
         * @brief Rolling displacements for _resolutions[i], indexed by first record.
         */
        std::vector<std::vector<float>> _displacementsByResolution;

        /**
         * @brief For each bucket, the index into _resolutions of its width.
         */
        std::vector<std::size_t> _bucketResolutionIndexes;

        std::size_t _windowCount{};
    };

    // ========== DIRECTION FEATURES ========== //

    /**
     * @brief -1, 0, or +1 according to the sign of a bucket displacement.
     */
    float DirectionSign(float displacement);

    /**
     * @brief Relative temporal weight of each coordinate, normalized so the mean equals averageWeight.
     *
     * Weights decay with each bucket's midpoint age: w = 2^(-age / halfLifeSeconds). Ages are taken
     * relative to the newest bucket's midpoint so the newest weight starts at exactly 1 before
     * normalization; the shared offset cancels in the normalization, so ratios between any two
     * buckets are 2^(-(ageA - ageB) / halfLife). For a uniform window this reproduces the earlier
     * end-of-bucket ages bit for bit.
     *
     * Weights are per coordinate, not per second of history. A segment with finer resolution has
     * more coordinates and therefore more total influence even before temporal decay; this is part
     * of what a mixed-resolution layout expresses and is not compensated for.
     *
     * @param halfLifeSeconds Zero means no temporal weighting: every weight equals averageWeight.
     */
    std::vector<double> TemporalWeights(const WindowLayout& layout, double halfLifeSeconds, double averageWeight);

    /**
     * @brief Multiplier for each direction coordinate: sqrt(TemporalWeights), or exactly 1 without weighting.
     *
     * FAISS IndexFlatL2 reports squared distances. Scaling both stored and query coordinates by
     * sqrt(w) makes each coordinate contribute w * (difference)^2 to the reported distance.
     */
    std::vector<float> DirectionCoordinateScales(const WindowLayout& layout, double halfLifeSeconds, double averageWeight);

    /**
     * @brief Appends sign(displacement) * scale for every coordinate of one window.
     */
    void AppendDirectionCoordinates(
        std::span<const float> displacements,
        std::span<const float> coordinateScales,
        std::vector<float>& output
    );

    // ========== MAGNITUDE FEATURES ========== //

    /**
     * @brief (value - mean) / standardDeviation, or 0 when the standard deviation is 0.
     *
     * @throws std::invalid_argument If the value is not finite.
     * @throws std::overflow_error If the result does not fit in a float.
     */
    float NormalizeFeature(double value, const NormalizationParameters& parameters);

    /**
     * @brief The normalization parameters that apply to each coordinate, chosen by bucket resolution.
     *
     * @throws std::invalid_argument If a resolution used by the buckets has no parameters.
     */
    std::vector<NormalizationParameters> CoordinateNormalization(
        std::span<const WindowBucket> buckets,
        const MagnitudeNormalization& normalization
    );

    /**
     * @brief Appends NormalizeFeature(|displacement|) for every coordinate of one window.
     */
    void AppendMagnitudeCoordinates(
        std::span<const float> displacements,
        std::span<const NormalizationParameters> coordinateParameters,
        std::vector<float>& output
    );

}
