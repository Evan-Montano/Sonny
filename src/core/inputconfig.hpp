#pragma once

#include "runtime/marketclock.hpp"
#include <cstddef>
#include <compare>
#include <span>
#include <string>
#include <vector>
#include <stdexcept>

namespace Core {
    /** @brief Identifies the transform and eligible historical anchors of a persisted index pair. */
    struct IndexShape {
        // MEMBERS
        std::size_t WindowSeconds;
        std::size_t BucketSeconds;
        double HalfLifeSeconds; // Zero denotes uniform temporal weights.
        double AverageWeight;
        std::size_t FutureSeconds;

        // METHODS
        constexpr std::size_t Dimension() const { return WindowSeconds / BucketSeconds; }
        constexpr std::size_t SegmentCount() const {
            return 1 + (Runtime::SESSION_SECONDS - WindowSeconds - FutureSeconds) / Runtime::SECONDS_PER_SEGMENT;
        }
        std::string Identity() const;

        // OPERATORS
        auto operator<=>(const IndexShape&) const = default;
    };

    /** @brief Describes one independent prediction experiment over an index pair. */
    struct IndexDefinition {
        // MEMBERS
        std::string Name;
        IndexShape Shape;
        std::size_t Segments;
        std::vector<std::size_t> Horizons;
        std::vector<std::size_t> MatchCaps;
        std::size_t QueryResults;
        double MagnitudeDistanceEpsilon;
        double MagnitudeDistancePower;
    };

    constexpr std::size_t HistoricalFutureStart(std::size_t recordIndex, std::size_t inputWindowSeconds) {
        return recordIndex + inputWindowSeconds;
    }

    template <typename T> std::span<const T> LatestInputWindow(std::span<const T> records, std::size_t seconds) {
        if (!seconds || records.size() < seconds)
            throw std::invalid_argument("The requested input window is unavailable.");
        return records.last(seconds);
    }
}
