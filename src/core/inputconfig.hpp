// inputconfig.hpp
// Index definitions parsed from index_settings.json and the input-window helpers shared by setup and the runtime.

#pragma once

#include "runtime/marketclock.hpp"
#include "windowlayout.hpp"

#include <compare>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace Core {

    /**
     * @brief Everything that determines the contents of a persisted magnitude/direction index pair.
     *
     * Two definitions with equal shapes share the same files on disk. Every field therefore takes
     * part in Identity(), which names the index directory and is recorded in the build manifest.
     */
    struct IndexShape {
        // MEMBERS

        /**
         * @brief Ordered window segments; a uniform window has exactly one.
         */
        WindowLayout Window;

        /**
         * @brief Exponential half-life of the direction weights; zero denotes uniform temporal weights.
         */
        double HalfLifeSeconds{};

        /**
         * @brief Mean of the direction temporal weights across all coordinates.
         */
        double AverageWeight{};

        /**
         * @brief Longest prediction horizon. Indexed historical windows must leave this many seconds
         * of complete one-second future before the close.
         */
        std::size_t FutureSeconds{};

        // METHODS

        /**
         * @brief Number of one-second records in each window.
         */
        std::size_t WindowSeconds() const { return Window.DurationSeconds(); }

        /**
         * @brief Number of coordinates in each magnitude and direction vector.
         */
        std::size_t Dimension() const { return Window.Dimension(); }

        /**
         * @brief Number of half-hours (counted from the open) that contain at least one eligible window start.
         *
         * A window that starts at second s needs records up to s + WindowSeconds + FutureSeconds - 1,
         * so late half-hours can have no eligible starts at all for long windows or horizons.
         */
        std::size_t EligibleHalfHourCount() const {
            const std::size_t lastEligibleStart = Runtime::SESSION_SECONDS - WindowSeconds() - FutureSeconds;
            return 1 + lastEligibleStart / Runtime::SECONDS_PER_SEGMENT;
        }

        /**
         * @brief Stable text identity used for index directories and build manifests.
         */
        std::string Identity() const;

        // OPERATORS

        auto operator<=>(const IndexShape&) const = default;
    };

    /**
     * @brief Describes one independent prediction experiment over an index pair.
     */
    struct IndexDefinition {
        // MEMBERS

        /**
         * @brief Unique display and log identifier.
         */
        std::string Name;

        IndexShape Shape;

        /**
         * @brief Number of adjacent half-hour indexes searched around the time of day ("half_hour_segments").
         */
        std::size_t HalfHourSegments{};

        /**
         * @brief Forecast offsets in seconds after the anchor; outcomes always use one-second records.
         */
        std::vector<std::size_t> Horizons;

        /**
         * @brief Numbers of nearest matches each forecast is built from.
         */
        std::vector<std::size_t> MatchCaps;

        /**
         * @brief Candidates requested from each half-hour index; at least the largest match cap.
         */
        std::size_t QueryResults{};

        double MagnitudeDistanceEpsilon{};
        double MagnitudeDistancePower{};
    };

    /**
     * @brief Index of the first future record after a historical window that starts at recordIndex.
     *
     * The window covers records [recordIndex, recordIndex + inputWindowSeconds), so its prediction
     * anchor is the end of record recordIndex + inputWindowSeconds - 1 and the future begins on the
     * next record. This is independent of the window's bucket resolutions: outcomes are always read
     * one second at a time from the anchor itself.
     */
    constexpr std::size_t HistoricalFutureStart(const std::size_t recordIndex, const std::size_t inputWindowSeconds) {
        return recordIndex + inputWindowSeconds;
    }

    /**
     * @brief The newest `seconds` records, which form the query window for a prediction at the newest record.
     *
     * @throws std::invalid_argument If seconds is zero or more records are requested than are available.
     */
    template <typename Record>
    std::span<const Record> LatestInputWindow(const std::span<const Record> records, const std::size_t seconds) {
        if (seconds == 0 || records.size() < seconds) {
            throw std::invalid_argument("The requested input window is unavailable.");
        }

        return records.last(seconds);
    }

}
