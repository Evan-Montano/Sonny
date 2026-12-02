// predictionanalytics.hpp
// Scores forecasts against the live one-second records that follow them.

#pragma once

#include "onesecondaggregator.hpp"

#include <algorithm>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace Runtime {

    /**
     * @brief A forecast as submitted for scoring.
     */
    struct PredictionForecast {
        // MEMBERS

        /**
         * @brief Timestamp of the newest record the forecast saw. Second 1 of the future is the next second.
         */
        std::int64_t AsOfTimestampMs{};

        /**
         * @brief Number of historical matches the forecast averaged.
         */
        std::size_t HistoricalMatches{};

        /**
         * @brief Predicted cumulative midpoint change at each configured horizon.
         */
        std::vector<double> CumulativeChanges{};
    };

    /**
     * @brief Predicted versus actual change at one horizon.
     */
    struct PredictionHorizonEvaluation {
        // MEMBERS

        std::size_t HorizonSeconds{};
        double PredictedChange{};

        /**
         * @brief Set only when every second up to the horizon was actually observed.
         */
        std::optional<double> ActualChange;

        /**
         * @brief Observed seconds up to the horizon.
         */
        std::size_t ObservedSeconds{};
    };

    /**
     * @brief Result of scoring one forecast.
     */
    struct PredictionEvaluationReport {
        // MEMBERS

        PredictionForecast Forecast;

        /**
         * @brief Observed seconds across the whole evaluation window.
         */
        std::size_t ObservedSeconds{};

        std::vector<PredictionHorizonEvaluation> Horizons{};
    };

    /**
     * @brief Scores a forecast immediately against the held-out future from the same snapshot.
     *
     * No pending forecasts or stream-thread history are retained. Carried-forward seconds make
     * horizons that include them incomplete. Independent evaluations share no mutable state.
     */
    class PredictionAnalytics {
    public:
        // METHODS

        /**
         * @brief Compare a forecast with exactly the following maximum-horizon seconds.
         * @throws std::invalid_argument If the future has the wrong length or timestamps.
         */
        static PredictionEvaluationReport Evaluate(
            const PredictionForecast& forecast,
            std::span<const LiveRecord> future, std::span<const std::size_t> horizons, double flatEpsilon
        );

        /** @brief Format a held-out evaluation as a log-friendly table. */
        static const char* DirectionResult(double predicted, double actual, double flatEpsilon);
        static std::string FormatReport(const PredictionEvaluationReport& report, double flatEpsilon);
    };
}
