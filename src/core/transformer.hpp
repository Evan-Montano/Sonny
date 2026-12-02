// transformer.hpp
// Normalization statistics and conversion of live Webull quotes into one-second records.
// Window vector construction lives in windowfeatures.hpp.

#pragma once

#include "client/webullstream.hpp"
#include "structures.hpp"

#include <cstdint>
#include <optional>

namespace Core {

    /**
     * @brief Accumulates population statistics for one feature without retaining the samples.
     *
     * Uses Welford's online algorithm, so statistics can be gathered across millions of historical
     * buckets in a single pass. Values must be added in a fixed order for reproducible results.
     */
    class NormalizationAccumulator {
    public:
        // METHODS

        /**
         * @throws std::invalid_argument If the value is not finite.
         */
        void Add(double value);

        /**
         * @throws std::runtime_error If no values were added.
         */
        NormalizationParameters GetParameters() const;

    private:
        // MEMBERS

        std::uint64_t _count{};
        double _mean{};

        /**
         * @brief Sum of squared differences from the running mean (Welford's M2).
         */
        double _sumSquaredDifferences{};
    };

    /**
     * @brief Validates a set of normalization parameters.
     *
     * @throws std::invalid_argument If the sample count is zero, a value is not finite, or the standard deviation is negative.
     */
    void ValidateNormalizationParameters(const NormalizationParameters& parameters);

    /**
     * @brief Converts two consecutive Webull quotes into the midpoint change between them.
     *
     * @return nullopt when either quote lacks a best bid or ask, or the change is not finite.
     */
    std::optional<MLRecord> WebullQuoteToMLRecord(const Client::WebullQuote& previousQuote, const Client::WebullQuote& currentQuote);

}
