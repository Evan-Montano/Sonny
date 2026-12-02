// transformer_tests.cpp
// Tests for normalization statistics, magnitude normalization, and Webull quote conversion.

#include <gtest/gtest.h>

#include "core/inputconfig.hpp"
#include "core/transformer.hpp"
#include "core/windowfeatures.hpp"

#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <vector>

// Record files are raw arrays of MLRecord: one float MidDelta per second.
static_assert(sizeof(Core::MLRecord) == 4);
static_assert(offsetof(Core::MLRecord, MidDelta) == 0);

namespace {

    Client::WebullQuote MakeQuote(const double bid, const double ask) {
        Client::WebullQuote quote{};
        quote.Bids.push_back({.Price = bid, .Size = 100});
        quote.Asks.push_back({.Price = ask, .Size = 100});
        return quote;
    }

}

// ========== NORMALIZATION ACCUMULATOR ========== //

TEST(NormalizationTests, CalculatesPooledPopulationStatistics) {
    Core::NormalizationAccumulator accumulator{};

    for (const double value : {1.0, 3.0, 5.0}) {
        accumulator.Add(value);
    }

    const auto parameters = accumulator.GetParameters();

    EXPECT_EQ(parameters.SampleCount, 3u);
    EXPECT_DOUBLE_EQ(parameters.Mean, 3.0);
    EXPECT_NEAR(parameters.StandardDeviation, std::sqrt(8.0 / 3.0), 1e-10);
}

TEST(NormalizationTests, RejectsEmptyAndNonFiniteInput) {
    Core::NormalizationAccumulator accumulator{};

    EXPECT_THROW(accumulator.GetParameters(), std::runtime_error);
    EXPECT_THROW(accumulator.Add(std::numeric_limits<double>::quiet_NaN()), std::invalid_argument);
    EXPECT_THROW(accumulator.Add(std::numeric_limits<double>::infinity()), std::invalid_argument);
}

// ========== VALIDATION ========== //

TEST(NormalizationTests, ValidatesParameters) {
    EXPECT_NO_THROW(Core::ValidateNormalizationParameters({.SampleCount = 1, .Mean = 0.0, .StandardDeviation = 0.0}));

    EXPECT_THROW(
        Core::ValidateNormalizationParameters({.SampleCount = 0, .Mean = 0.0, .StandardDeviation = 1.0}),
        std::invalid_argument
    );
    EXPECT_THROW(
        Core::ValidateNormalizationParameters({.SampleCount = 1, .Mean = 0.0, .StandardDeviation = -1.0}),
        std::invalid_argument
    );
    EXPECT_THROW(
        Core::ValidateNormalizationParameters({
            .SampleCount = 1,
            .Mean = std::numeric_limits<double>::quiet_NaN(),
            .StandardDeviation = 1.0
        }),
        std::invalid_argument
    );
}

// ========== NORMALIZATION ========== //

TEST(NormalizationTests, NormalizesAbsoluteDisplacementsIntoMagnitudeCoordinates) {
    const Core::NormalizationParameters parameters{.SampleCount = 100, .Mean = 0.5, .StandardDeviation = 0.25};
    const std::vector<Core::NormalizationParameters> coordinateParameters(3, parameters);
    const std::vector<float> displacements{0.0f, -0.5f, 1.0f};

    std::vector<float> coordinates;
    Core::AppendMagnitudeCoordinates(displacements, coordinateParameters, coordinates);

    // (|x| - 0.5) / 0.25: the sign of a displacement never reaches the magnitude feature.
    ASSERT_EQ(coordinates.size(), 3u);
    EXPECT_FLOAT_EQ(coordinates[0], -2.0f);
    EXPECT_FLOAT_EQ(coordinates[1], 0.0f);
    EXPECT_FLOAT_EQ(coordinates[2], 2.0f);
}

TEST(NormalizationTests, HandlesZeroStandardDeviation) {
    const Core::NormalizationParameters parameters{.SampleCount = 100, .Mean = 5.0, .StandardDeviation = 0.0};

    EXPECT_FLOAT_EQ(Core::NormalizeFeature(10.0, parameters), 0.0f);
}

TEST(NormalizationTests, RejectsNonFiniteValues) {
    const Core::NormalizationParameters parameters{.SampleCount = 100, .Mean = 0.0, .StandardDeviation = 1.0};

    EXPECT_THROW(Core::NormalizeFeature(std::numeric_limits<double>::quiet_NaN(), parameters), std::invalid_argument);
}

// ========== WEBULL QUOTE CONVERSION ========== //

TEST(WebullQuoteConversionTests, ComputesTheMidpointDelta) {
    const auto record = Core::WebullQuoteToMLRecord(MakeQuote(99.98, 100.02), MakeQuote(100.03, 100.05));

    ASSERT_TRUE(record.has_value());
    EXPECT_NEAR(record->MidDelta, 0.04f, 1e-5f);
}

TEST(WebullQuoteConversionTests, RejectsQuotesWithAnEmptySide) {
    Client::WebullQuote oneSided = MakeQuote(100.0, 100.02);
    oneSided.Asks.clear();

    EXPECT_FALSE(Core::WebullQuoteToMLRecord(oneSided, MakeQuote(100.0, 100.02)).has_value());
    EXPECT_FALSE(Core::WebullQuoteToMLRecord(MakeQuote(100.0, 100.02), oneSided).has_value());
}

TEST(TemporalBuckets, DisplacementsCancelBeforeMagnitudeAndSignAtEveryAnchor) {
    const std::vector<Core::MLRecord> records{{3},{-2},{4},{-1},{1},{-2}};
    const auto sums = Core::RollingBucketDisplacements(records, 5);
    ASSERT_EQ(sums.size(), 2u);
    EXPECT_FLOAT_EQ(sums[0], 5);
    EXPECT_FLOAT_EQ(sums[1], 0);
    const auto control = Core::RollingBucketDisplacements(records, 1);
    ASSERT_EQ(control.size(), records.size());
    for (std::size_t i = 0; i < records.size(); ++i) EXPECT_FLOAT_EQ(control[i], records[i].MidDelta);
}
