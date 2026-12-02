// transformer.cpp
// Implementation of normalization statistics and Webull quote conversion.

#include "transformer.hpp"

#include <cmath>
#include <stdexcept>

namespace Core {

    // ========== NORMALIZATION ACCUMULATOR ========== //

    void NormalizationAccumulator::Add(const double value) {
        if (std::isfinite(value) == false) {
            throw std::invalid_argument("Cannot accumulate normalization statistics from a non-finite value.");
        }

        ++_count;

        const double differenceBeforeUpdate = value - _mean;
        _mean += differenceBeforeUpdate / static_cast<double>(_count);
        const double differenceAfterUpdate = value - _mean;

        _sumSquaredDifferences += differenceBeforeUpdate * differenceAfterUpdate;
    }

    NormalizationParameters NormalizationAccumulator::GetParameters() const {
        if (_count == 0) {
            throw std::runtime_error("Cannot calculate normalization parameters without records.");
        }

        const double populationVariance = _sumSquaredDifferences / static_cast<double>(_count);

        return NormalizationParameters{
            .SampleCount = _count,
            .Mean = _mean,
            .StandardDeviation = std::sqrt(populationVariance)
        };
    }

    // ========== NORMALIZATION VALIDATION ========== //

    void ValidateNormalizationParameters(const NormalizationParameters& parameters) {
        const bool valid =
            parameters.SampleCount > 0 &&
            std::isfinite(parameters.Mean) &&
            std::isfinite(parameters.StandardDeviation) &&
            parameters.StandardDeviation >= 0.0;

        if (valid == false) {
            throw std::invalid_argument("Invalid normalization parameters.");
        }
    }

    // ========== WEBULL QUOTE CONVERSION ========== //

    std::optional<MLRecord> WebullQuoteToMLRecord(const Client::WebullQuote& previousQuote, const Client::WebullQuote& currentQuote) {
        const bool bothQuotesHaveTopOfBook =
            previousQuote.Asks.empty() == false &&
            previousQuote.Bids.empty() == false &&
            currentQuote.Asks.empty() == false &&
            currentQuote.Bids.empty() == false;

        if (bothQuotesHaveTopOfBook == false) {
            return std::nullopt;
        }

        const double previousMidPrice = (previousQuote.Asks.front().Price + previousQuote.Bids.front().Price) / 2.0;
        const double currentMidPrice = (currentQuote.Asks.front().Price + currentQuote.Bids.front().Price) / 2.0;
        const double midDelta = currentMidPrice - previousMidPrice;

        if (std::isfinite(midDelta) == false) {
            return std::nullopt;
        }

        return MLRecord{.MidDelta = static_cast<float>(midDelta)};
    }

}
