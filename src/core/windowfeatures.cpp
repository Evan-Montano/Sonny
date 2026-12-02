// windowfeatures.cpp
// Implementation of the shared window vector construction.

#include "windowfeatures.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>

namespace Core {

    // ========== BUCKET DISPLACEMENTS ========== //

    float BucketDisplacement(const std::span<const MLRecord> records) {
        double netDisplacement = 0.0;

        for (const MLRecord& record : records) {
            netDisplacement += record.MidDelta;
        }

        const bool representable =
            std::isfinite(netDisplacement) && std::abs(netDisplacement) <= std::numeric_limits<float>::max();

        if (representable == false) {
            throw std::invalid_argument("Invalid bucket displacement");
        }

        return static_cast<float>(netDisplacement);
    }

    std::vector<float> RollingBucketDisplacements(const std::span<const MLRecord> records, const std::size_t resolutionSeconds) {
        if (resolutionSeconds == 0) {
            throw std::invalid_argument("Bucket duration must be positive");
        }

        std::vector<float> displacements;

        if (records.size() < resolutionSeconds) {
            return displacements;
        }

        const std::size_t bucketStartCount = records.size() - resolutionSeconds + 1;
        displacements.reserve(bucketStartCount);

        for (std::size_t firstRecord = 0; firstRecord < bucketStartCount; ++firstRecord) {
            displacements.push_back(BucketDisplacement(records.subspan(firstRecord, resolutionSeconds)));
        }

        return displacements;
    }

    std::vector<float> WindowDisplacements(const WindowLayout& layout, const std::span<const MLRecord> windowRecords) {
        if (windowRecords.size() != layout.DurationSeconds()) {
            throw std::invalid_argument(std::format(
                "Query window holds {} records; the layout needs {}.",
                windowRecords.size(),
                layout.DurationSeconds()
            ));
        }

        const std::vector<WindowBucket> buckets = layout.Buckets();

        std::vector<float> displacements;
        displacements.reserve(buckets.size());

        for (const WindowBucket& bucket : buckets) {
            const auto bucketRecords = windowRecords.subspan(bucket.FirstRecordOffset, bucket.ResolutionSeconds);
            displacements.push_back(BucketDisplacement(bucketRecords));
        }

        return displacements;
    }

    HistoricalWindowDisplacements::HistoricalWindowDisplacements(
        const WindowLayout& layout,
        const std::span<const MLRecord> records
    )
        : _buckets(layout.Buckets()),
          _resolutions(layout.Resolutions()) {

        const std::size_t windowDurationSeconds = layout.DurationSeconds();
        if (records.size() >= windowDurationSeconds) {
            _windowCount = records.size() - windowDurationSeconds + 1;
        }

        for (const std::size_t resolutionSeconds : _resolutions) {
            _displacementsByResolution.push_back(RollingBucketDisplacements(records, resolutionSeconds));
        }

        for (const WindowBucket& bucket : _buckets) {
            const auto position = std::ranges::find(_resolutions, bucket.ResolutionSeconds);
            _bucketResolutionIndexes.push_back(static_cast<std::size_t>(position - _resolutions.begin()));
        }
    }

    void HistoricalWindowDisplacements::CopyWindowDisplacements(
        const std::size_t windowStart,
        const std::span<float> destination
    ) const {
        if (windowStart >= _windowCount || destination.size() != _buckets.size()) {
            throw std::out_of_range("Historical window or destination size is out of range");
        }

        for (std::size_t coordinate = 0; coordinate < _buckets.size(); ++coordinate) {
            const std::vector<float>& displacements = _displacementsByResolution[_bucketResolutionIndexes[coordinate]];
            const std::size_t bucketFirstRecord = windowStart + _buckets[coordinate].FirstRecordOffset;

            destination[coordinate] = displacements[bucketFirstRecord];
        }
    }

    std::span<const float> HistoricalWindowDisplacements::AllDisplacements(const std::size_t resolutionSeconds) const {
        const auto position = std::ranges::find(_resolutions, resolutionSeconds);

        if (position == _resolutions.end()) {
            throw std::invalid_argument(std::format("The window layout has no {}s buckets", resolutionSeconds));
        }

        return _displacementsByResolution[static_cast<std::size_t>(position - _resolutions.begin())];
    }

    // ========== DIRECTION FEATURES ========== //

    float DirectionSign(const float displacement) {
        if (displacement > 0.0F) {
            return 1.0F;
        }

        if (displacement < 0.0F) {
            return -1.0F;
        }

        return 0.0F;
    }

    std::vector<double> TemporalWeights(const WindowLayout& layout, const double halfLifeSeconds, const double averageWeight) {
        const std::vector<WindowBucket> buckets = layout.Buckets();
        const std::size_t dimension = buckets.size();

        if (halfLifeSeconds == 0.0) {
            return std::vector<double>(dimension, averageWeight);
        }

        // The newest bucket is last in vector order and has the smallest midpoint age.
        const double newestMidpointAgeSeconds = buckets.back().MidpointAgeSeconds;

        std::vector<double> weights(dimension);
        double totalWeight = 0.0;

        for (std::size_t coordinate = 0; coordinate < dimension; ++coordinate) {
            const double relativeAgeSeconds = buckets[coordinate].MidpointAgeSeconds - newestMidpointAgeSeconds;
            weights[coordinate] = std::exp2(-relativeAgeSeconds / halfLifeSeconds);
            totalWeight += weights[coordinate];
        }

        // Rescale so the mean weight is averageWeight; "average_weight" keeps its pre-existing meaning.
        for (double& weight : weights) {
            weight = weight / totalWeight * static_cast<double>(dimension) * averageWeight;
        }

        return weights;
    }

    std::vector<float> DirectionCoordinateScales(
        const WindowLayout& layout,
        const double halfLifeSeconds,
        const double averageWeight
    ) {
        // "none" historically left direction signs unscaled; keep exactly 1.0 rather than sqrt(averageWeight).
        if (halfLifeSeconds == 0.0) {
            return std::vector<float>(layout.Dimension(), 1.0F);
        }

        const std::vector<double> weights = TemporalWeights(layout, halfLifeSeconds, averageWeight);

        std::vector<float> scales;
        scales.reserve(weights.size());

        for (const double weight : weights) {
            scales.push_back(static_cast<float>(std::sqrt(weight)));
        }

        return scales;
    }

    void AppendDirectionCoordinates(
        const std::span<const float> displacements,
        const std::span<const float> coordinateScales,
        std::vector<float>& output
    ) {
        if (displacements.size() != coordinateScales.size()) {
            throw std::invalid_argument("Invalid direction vector dimension");
        }

        for (std::size_t coordinate = 0; coordinate < displacements.size(); ++coordinate) {
            output.push_back(DirectionSign(displacements[coordinate]) * coordinateScales[coordinate]);
        }
    }

    // ========== MAGNITUDE FEATURES ========== //

    float NormalizeFeature(const double value, const NormalizationParameters& parameters) {
        if (std::isfinite(value) == false) {
            throw std::invalid_argument("Cannot normalize a non-finite feature value.");
        }

        // A constant feature carries no information; mapping it to 0 keeps it out of the distance.
        double normalized = 0.0;
        if (parameters.StandardDeviation > 0.0) {
            normalized = (value - parameters.Mean) / parameters.StandardDeviation;
        }

        if (std::isfinite(normalized) == false || std::abs(normalized) > std::numeric_limits<float>::max()) {
            throw std::overflow_error("Normalized feature exceeds the float range.");
        }

        return static_cast<float>(normalized);
    }

    std::vector<NormalizationParameters> CoordinateNormalization(
        const std::span<const WindowBucket> buckets,
        const MagnitudeNormalization& normalization
    ) {
        std::vector<NormalizationParameters> coordinateParameters;
        coordinateParameters.reserve(buckets.size());

        for (const WindowBucket& bucket : buckets) {
            const auto parameters = normalization.find(bucket.ResolutionSeconds);

            if (parameters == normalization.end()) {
                throw std::invalid_argument(
                    std::format("No magnitude normalization parameters for {}s buckets", bucket.ResolutionSeconds)
                );
            }

            coordinateParameters.push_back(parameters->second);
        }

        return coordinateParameters;
    }

    void AppendMagnitudeCoordinates(
        const std::span<const float> displacements,
        const std::span<const NormalizationParameters> coordinateParameters,
        std::vector<float>& output
    ) {
        if (displacements.size() != coordinateParameters.size()) {
            throw std::invalid_argument("Invalid magnitude vector dimension");
        }

        for (std::size_t coordinate = 0; coordinate < displacements.size(); ++coordinate) {
            const float absoluteDisplacement = std::abs(displacements[coordinate]);
            output.push_back(NormalizeFeature(absoluteDisplacement, coordinateParameters[coordinate]));
        }
    }

}
