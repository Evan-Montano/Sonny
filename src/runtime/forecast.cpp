// forecast.cpp
// Implementation of the combined magnitude × direction historical-match forecast.

#include "forecast.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace Runtime {

    namespace {

        /**
         * @brief Running weight totals for one index's matches.
         */
        struct WeightTotals {
            // MEMBERS

            double Total{};
            double Squared{};

            // METHODS

            double EffectiveMatches() const {
                return (Total * Total) / Squared;
            }
        };

        void ValidateMatches(const std::span<const HistoricalMatch> matches, const WeightTotals& weights, const char* label) {
            if (matches.empty()) {
                throw std::invalid_argument(std::string("Cannot build a forecast without ") + label + " matches.");
            }

            if (weights.Total > 0.0 == false || std::isfinite(weights.Total) == false) {
                throw std::invalid_argument(std::string("The ") + label + " match weights must sum to a finite positive value.");
            }
        }

        int MoveDirection(const double cumulative, double flatEpsilon) {
            if (cumulative > flatEpsilon) return 1;
            if (cumulative < -flatEpsilon) return -1;
            return 0;
        }

    }

    double MatchWeight(const float squaredDistance, double epsilon, double power) {

        return 1.0 / std::pow(static_cast<double>(squaredDistance) + epsilon, power);
    }

    double DirectionMatchWeight(const float squaredDistance) {
        return 1.0 / (1.0 + static_cast<double>(std::max(squaredDistance, 0.0f)));
    }

    ForecastSummary BuildForecast(
        const std::span<const HistoricalMatch> magnitudeMatches,
        const std::span<const HistoricalMatch> directionMatches,
        const std::int64_t asOfTimestampMs, std::span<const std::size_t> horizons, double flatEpsilon
    ) {
        // === MAGNITUDE: weighted mean of |cumulative move| per future second === //

        if (horizons.empty() || std::ranges::min(horizons) == 0) throw std::invalid_argument("Empty or zero forecast horizon");
        const auto futureSeconds = std::ranges::max(horizons);
        std::vector<double> weightedAbsoluteCumulative(futureSeconds);
        WeightTotals magnitudeWeights{};

        for (const HistoricalMatch& match : magnitudeMatches) {
            magnitudeWeights.Total += match.Weight;
            magnitudeWeights.Squared += match.Weight * match.Weight;

            if (match.MidDeltas.size() < futureSeconds) throw std::invalid_argument("Short historical future");
            double cumulative = 0.0;
            for (std::size_t second = 0; second < futureSeconds; ++second) {
                cumulative += match.MidDeltas[second];
                weightedAbsoluteCumulative[second] += match.Weight * std::abs(cumulative);
            }
        }

        ValidateMatches(magnitudeMatches, magnitudeWeights, "magnitude");

        // === DIRECTION: weighted vote on the sign of the cumulative move per future second === //

        std::vector<double> weightedDirectionVotes(futureSeconds);
        WeightTotals directionWeights{};

        for (const HistoricalMatch& match : directionMatches) {
            directionWeights.Total += match.Weight;
            directionWeights.Squared += match.Weight * match.Weight;

            if (match.MidDeltas.size() < futureSeconds) throw std::invalid_argument("Short historical future");
            double cumulative = 0.0;
            for (std::size_t second = 0; second < futureSeconds; ++second) {
                cumulative += match.MidDeltas[second];
                weightedDirectionVotes[second] += match.Weight * MoveDirection(cumulative, flatEpsilon);
            }
        }

        ValidateMatches(directionMatches, directionWeights, "direction");

        // === COMBINE === //

        ForecastSummary summary{
            .Forecast = PredictionForecast{
                .AsOfTimestampMs = asOfTimestampMs,
                .HistoricalMatches = std::min(magnitudeMatches.size(), directionMatches.size())
            },
            .MagnitudeMatches = magnitudeMatches.size(),
            .DirectionMatches = directionMatches.size(),
            .MagnitudeEffectiveMatches = magnitudeWeights.EffectiveMatches(),
            .DirectionEffectiveMatches = directionWeights.EffectiveMatches()
        };

        summary.ExpectedMagnitudes.resize(horizons.size());
        summary.DirectionAgreement.resize(horizons.size());
        summary.Forecast.CumulativeChanges.resize(horizons.size());
        // Horizons are 1-based seconds; the arrays above are 0-based.
        for (std::size_t i = 0; i < horizons.size(); ++i) {
            const std::size_t second = horizons[i] - 1;

            const double magnitude = weightedAbsoluteCumulative[second] / magnitudeWeights.Total;
            const double agreement = weightedDirectionVotes[second] / directionWeights.Total;

            summary.ExpectedMagnitudes[i] = magnitude;
            summary.DirectionAgreement[i] = agreement;

            // Full magnitude in the winning direction; the agreement is kept as a confidence diagnostic
            // instead of scaling the magnitude, which would reintroduce the shrink-toward-zero problem.
            const double direction = agreement > 0.0 ? 1.0 : (agreement < 0.0 ? -1.0 : 0.0);
            summary.Forecast.CumulativeChanges[i] = direction * magnitude;
        }

        return summary;
    }

}
