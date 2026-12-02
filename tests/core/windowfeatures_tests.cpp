// windowfeatures_tests.cpp
// Tests for window layouts (uniform and mixed-resolution) and the shared vector construction in
// windowfeatures.hpp: bucket boundaries, historical/query equivalence, temporal weights, and
// bit-for-bit equivalence with the pre-mixed-resolution uniform vector code.

#include <gtest/gtest.h>

#include "core/halfhourmultiindex.hpp"
#include "core/inputconfig.hpp"
#include "core/windowfeatures.hpp"
#include "core/windowlayout.hpp"

#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

    using Core::MLRecord;
    using Core::WindowLayout;
    using Core::WindowSegment;

    /** @brief The three mixed-resolution layouts shipped in index_settings.json. */
    WindowLayout Mixed120() { return WindowLayout({{60, 6}, {20, 2}, {40, 1}}); }
    WindowLayout Mixed300() { return WindowLayout({{240, 12}, {40, 2}, {20, 1}}); }
    WindowLayout Mixed1800() { return WindowLayout({{1500, 60}, {240, 12}, {60, 4}}); }

    /**
     * @brief Deterministic pseudo-random one-second records with exact zeros mixed in, so direction
     * vectors contain -1, 0 and +1 and bucket sums exercise float rounding.
     */
    std::vector<MLRecord> RandomRecords(const std::size_t count, const std::uint32_t seed = 7) {
        std::mt19937 generator(seed);
        std::normal_distribution<float> move(0.0F, 0.013F);
        std::bernoulli_distribution unchanged(0.3);

        std::vector<MLRecord> records(count);
        for (MLRecord& record : records) {
            record.MidDelta = unchanged(generator) ? 0.0F : move(generator);
        }
        return records;
    }

    bool BitIdentical(const std::span<const float> left, const std::span<const float> right) {
        if (left.size() != right.size()) return false;
        for (std::size_t i = 0; i < left.size(); ++i) {
            if (std::bit_cast<std::uint32_t>(left[i]) != std::bit_cast<std::uint32_t>(right[i])) return false;
        }
        return true;
    }

    // ========== LEGACY REFERENCE (uniform windows before mixed-resolution support) ========== //
    // Copied from the previous BucketDisplacements, NormalizeRecordsVector and
    // ApplyDirectionTemporalWeights so uniform vectors can be compared bit for bit.

    std::vector<float> LegacyBucketDisplacements(const std::span<const MLRecord> records, const std::size_t width) {
        std::vector<float> result;
        for (std::size_t start = 0; start + width <= records.size(); ++start) {
            double net = 0;
            for (const MLRecord record : records.subspan(start, width)) net += record.MidDelta;
            result.push_back(static_cast<float>(net));
        }
        return result;
    }

    std::vector<float> LegacyMagnitudeVectors(const std::span<const MLRecord> records, const std::size_t window,
                                              const std::size_t width, const double mean, const double stddev) {
        std::vector<float> normalized = LegacyBucketDisplacements(records, width);
        for (float& value : normalized) {
            const double magnitude = std::abs(value);
            value = static_cast<float>(stddev > 0.0 ? (magnitude - mean) / stddev : 0.0);
        }
        std::vector<float> vectors;
        for (std::size_t offset = 0; offset + window <= records.size(); ++offset) {
            for (std::size_t index = 0; index < window; index += width) vectors.push_back(normalized[offset + index]);
        }
        return vectors;
    }

    std::vector<float> LegacyDirectionVectors(const std::span<const MLRecord> records, const std::size_t window,
                                              const std::size_t width, const double halfLife, const double average) {
        const std::vector<float> buckets = LegacyBucketDisplacements(records, width);
        std::vector<float> vectors;
        for (std::size_t offset = 0; offset + window <= records.size(); ++offset) {
            for (std::size_t index = 0; index < window; index += width) {
                const float value = buckets[offset + index];
                vectors.push_back(value > 0.0F ? 1.0F : value < 0.0F ? -1.0F : 0.0F);
            }
        }
        if (halfLife == 0) return vectors;

        const std::size_t size = window / width;
        std::vector<double> weights(size);
        double total = 0;
        for (std::size_t i = 0; i < size; ++i) {
            const double age = static_cast<double>((size - 1 - i) * width);
            total += weights[i] = std::exp2(-age / halfLife);
        }
        std::vector<float> scales;
        for (const double weight : weights) {
            scales.push_back(std::sqrt(weight / total * static_cast<double>(size) * average));
        }
        for (std::size_t position = 0; position < vectors.size(); ++position) vectors[position] *= scales[position % size];
        return vectors;
    }

    /** @brief Builds every window of a span through the current (shared) code path. */
    std::vector<float> CurrentMagnitudeVectors(const WindowLayout& layout, const std::span<const MLRecord> records,
                                               const Core::NormalizationParameters& parameters) {
        Core::MagnitudeNormalization normalization;
        for (const std::size_t resolution : layout.Resolutions()) normalization[resolution] = parameters;
        const auto buckets = layout.Buckets();
        const auto coordinateParameters = Core::CoordinateNormalization(buckets, normalization);

        const Core::HistoricalWindowDisplacements windows(layout, records);
        std::vector<float> displacements(layout.Dimension());
        std::vector<float> vectors;
        for (std::size_t window = 0; window < windows.WindowCount(); ++window) {
            windows.CopyWindowDisplacements(window, displacements);
            Core::AppendMagnitudeCoordinates(displacements, coordinateParameters, vectors);
        }
        return vectors;
    }

    std::vector<float> CurrentDirectionVectors(const WindowLayout& layout, const std::span<const MLRecord> records,
                                               const double halfLife, const double average) {
        const auto scales = Core::DirectionCoordinateScales(layout, halfLife, average);
        const Core::HistoricalWindowDisplacements windows(layout, records);
        std::vector<float> displacements(layout.Dimension());
        std::vector<float> vectors;
        for (std::size_t window = 0; window < windows.WindowCount(); ++window) {
            windows.CopyWindowDisplacements(window, displacements);
            Core::AppendDirectionCoordinates(displacements, scales, vectors);
        }
        return vectors;
    }

}

// ========== LAYOUT GEOMETRY ========== //

TEST(WindowLayoutTests, MixedLayoutHasSummedDurationAndDimension) {
    const WindowLayout layout = Mixed300();

    EXPECT_EQ(layout.DurationSeconds(), 300u);
    EXPECT_EQ(layout.Dimension(), 20u + 20u + 20u);
    EXPECT_EQ(layout.Resolutions(), (std::vector<std::size_t>{1, 2, 12}));
    EXPECT_FALSE(layout.HasSingleResolution());

    EXPECT_EQ(Mixed120().DurationSeconds(), 120u);
    EXPECT_EQ(Mixed120().Dimension(), 10u + 10u + 40u);
    EXPECT_EQ(Mixed1800().DurationSeconds(), 1800u);
    EXPECT_EQ(Mixed1800().Dimension(), 25u + 20u + 15u);
}

TEST(WindowLayoutTests, BucketBoundariesAndMidpointAgesFollowTheTimeConvention) {
    const auto buckets = Mixed300().Buckets();
    ASSERT_EQ(buckets.size(), 60u);

    // Oldest 12-second bucket: records [0, 12) cover (T-300, T-288], midpoint 294 s before the anchor.
    EXPECT_EQ(buckets[0].FirstRecordOffset, 0u);
    EXPECT_EQ(buckets[0].ResolutionSeconds, 12u);
    EXPECT_DOUBLE_EQ(buckets[0].MidpointAgeSeconds, 294.0);

    // Newest 12-second bucket ends exactly where the 2-second segment begins.
    EXPECT_EQ(buckets[19].FirstRecordOffset, 228u);
    EXPECT_DOUBLE_EQ(buckets[19].MidpointAgeSeconds, 66.0);
    EXPECT_EQ(buckets[20].FirstRecordOffset, 240u);
    EXPECT_EQ(buckets[20].ResolutionSeconds, 2u);
    EXPECT_DOUBLE_EQ(buckets[20].MidpointAgeSeconds, 59.0);

    EXPECT_EQ(buckets[39].FirstRecordOffset, 278u);
    EXPECT_EQ(buckets[40].FirstRecordOffset, 280u);
    EXPECT_EQ(buckets[40].ResolutionSeconds, 1u);
    EXPECT_DOUBLE_EQ(buckets[40].MidpointAgeSeconds, 19.5);

    // Newest bucket is the anchor's own second: (T-1, T].
    EXPECT_EQ(buckets[59].FirstRecordOffset, 299u);
    EXPECT_DOUBLE_EQ(buckets[59].MidpointAgeSeconds, 0.5);
}

TEST(WindowLayoutTests, BucketsAreContiguousWithoutGapsOverlapsOrLookAhead) {
    for (const WindowLayout& layout : {Mixed120(), Mixed300(), Mixed1800(), WindowLayout::Uniform(300, 5)}) {
        const auto buckets = layout.Buckets();
        std::vector<int> coverage(layout.DurationSeconds(), 0);
        std::size_t nextOffset = 0;

        for (std::size_t i = 0; i < buckets.size(); ++i) {
            EXPECT_EQ(buckets[i].FirstRecordOffset, nextOffset) << layout.Identity() << " bucket " << i;
            nextOffset += buckets[i].ResolutionSeconds;
            for (std::size_t r = 0; r < buckets[i].ResolutionSeconds; ++r) ++coverage.at(buckets[i].FirstRecordOffset + r);
            if (i > 0) EXPECT_LT(buckets[i].MidpointAgeSeconds, buckets[i - 1].MidpointAgeSeconds);
        }

        EXPECT_EQ(nextOffset, layout.DurationSeconds()) << layout.Identity();
        for (const int count : coverage) EXPECT_EQ(count, 1) << layout.Identity();
    }
}

TEST(WindowLayoutTests, RejectsInvalidSegments) {
    EXPECT_THROW(WindowLayout(std::vector<WindowSegment>{}), std::invalid_argument);
    EXPECT_THROW(WindowLayout({{0, 1}}), std::invalid_argument);
    EXPECT_THROW(WindowLayout({{10, 0}}), std::invalid_argument);
    EXPECT_THROW(WindowLayout({{60, 6}, {25, 2}}), std::invalid_argument);
    EXPECT_THROW(WindowLayout({{std::numeric_limits<std::size_t>::max(), 1}, {1, 1}}), std::invalid_argument);
    EXPECT_THROW(WindowLayout::Uniform(10, 3), std::invalid_argument);
}

TEST(WindowLayoutTests, IdentityAndDescriptionCaptureTheOrderedSegments) {
    EXPECT_EQ(Mixed300().Identity(), "240x12_40x2_20x1");
    EXPECT_EQ(Mixed300().Description(), "300s = 240s@12s + 40s@2s + 20s@1s");
    EXPECT_EQ(WindowLayout::Uniform(300, 5).Identity(), "300x5");
    EXPECT_EQ(WindowLayout::Uniform(300, 5).Description(), "300s @ 5s");

    // Same segments in a different order are a different layout.
    const WindowLayout reordered({{20, 1}, {40, 2}, {240, 12}});
    EXPECT_NE(reordered.Identity(), Mixed300().Identity());
    EXPECT_NE(reordered, Mixed300());

    // The uniform form is exactly a one-segment layout.
    EXPECT_EQ(WindowLayout::Uniform(300, 5), WindowLayout({{300, 5}}));

    const nlohmann::json expected = nlohmann::json::parse(
        R"([{"duration_seconds":240,"resolution_seconds":12},{"duration_seconds":40,"resolution_seconds":2},)"
        R"({"duration_seconds":20,"resolution_seconds":1}])");
    EXPECT_EQ(Mixed300().ToJson(), expected);
}

TEST(WindowLayoutTests, ShapeIdentityIncludesSegmentsAndWeighting) {
    const Core::IndexShape mixed{Mixed300(), 75, 1.3, 180};
    Core::IndexShape uniform = mixed;
    uniform.Window = WindowLayout::Uniform(300, 5);

    EXPECT_EQ(mixed.WindowSeconds(), uniform.WindowSeconds());
    EXPECT_NE(mixed.Identity(), uniform.Identity());
    EXPECT_NE(mixed.Identity(), (Core::IndexShape{WindowLayout({{240, 12}, {40, 2}, {20, 2}}), 75, 1.3, 180}).Identity());
    EXPECT_NE(mixed.Identity(), (Core::IndexShape{Mixed300(), 60, 1.3, 180}).Identity());
    EXPECT_NE(mixed.Identity(), (Core::IndexShape{Mixed300(), 75, 1.2, 180}).Identity());
    EXPECT_NE(mixed.Identity(), (Core::IndexShape{Mixed300(), 75, 1.3, 120}).Identity());
}

// ========== DISPLACEMENTS ========== //

TEST(WindowFeatureTests, HistoricalAndQueryDisplacementsAreBitIdentical) {
    for (const WindowLayout& layout : {Mixed120(), Mixed300(), Mixed1800(), WindowLayout::Uniform(300, 5)}) {
        const auto records = RandomRecords(layout.DurationSeconds() + 400, 11);
        const Core::HistoricalWindowDisplacements windows(layout, records);
        ASSERT_EQ(windows.WindowCount(), 401u);

        std::vector<float> historical(layout.Dimension());
        for (std::size_t start = 0; start < windows.WindowCount(); start += 37) {
            windows.CopyWindowDisplacements(start, historical);
            const auto query = Core::WindowDisplacements(
                layout, std::span<const MLRecord>(records).subspan(start, layout.DurationSeconds()));
            EXPECT_TRUE(BitIdentical(historical, query)) << layout.Identity() << " window " << start;
        }
    }
}

TEST(WindowFeatureTests, EachRecordAffectsExactlyOneBucketAndNothingAfterTheAnchorIsUsed) {
    const WindowLayout layout = Mixed120();
    const auto buckets = layout.Buckets();
    auto records = RandomRecords(layout.DurationSeconds() + 1, 3);
    for (MLRecord& record : records) record.MidDelta = 0.0F;

    const auto window = [&] {
        return Core::WindowDisplacements(layout, std::span<const MLRecord>(records).first(layout.DurationSeconds()));
    };

    // The record right after the anchor is never part of the window.
    records.back().MidDelta = 1.0F;
    for (const float value : window()) EXPECT_EQ(value, 0.0F);

    for (std::size_t second = 0; second < layout.DurationSeconds(); ++second) {
        records[second].MidDelta = 1.0F;
        const auto displacements = window();
        records[second].MidDelta = 0.0F;

        std::size_t touched = 0;
        for (std::size_t coordinate = 0; coordinate < buckets.size(); ++coordinate) {
            const bool inside = second >= buckets[coordinate].FirstRecordOffset &&
                                second < buckets[coordinate].FirstRecordOffset + buckets[coordinate].ResolutionSeconds;
            EXPECT_EQ(displacements[coordinate], inside ? 1.0F : 0.0F) << "second " << second;
            touched += displacements[coordinate] != 0.0F;
        }
        EXPECT_EQ(touched, 1u) << "second " << second;
    }
}

TEST(WindowFeatureTests, BucketDisplacementIsNetSignedMovementAndDeterministic) {
    const std::vector<MLRecord> cancelling{{0.25F}, {-0.25F}, {0.5F}, {-0.125F}};
    EXPECT_EQ(Core::BucketDisplacement(cancelling), 0.375F);
    EXPECT_EQ(Core::BucketDisplacement(std::span(cancelling).first(2)), 0.0F);

    const auto records = RandomRecords(500, 5);
    const auto first = Core::RollingBucketDisplacements(records, 12);
    const auto second = Core::RollingBucketDisplacements(records, 12);
    EXPECT_TRUE(BitIdentical(first, second));
    EXPECT_EQ(first.size(), 500u - 12u + 1u);

    const std::vector<MLRecord> invalid{{std::numeric_limits<float>::infinity()}};
    EXPECT_THROW(Core::BucketDisplacement(invalid), std::invalid_argument);
    EXPECT_THROW(Core::WindowDisplacements(Mixed120(), std::span(records).first(119)), std::invalid_argument);
}

// ========== UNIFORM BACKWARD COMPATIBILITY ========== //

TEST(WindowFeatureTests, UniformVectorsMatchThePreviousImplementationBitForBit) {
    /** @brief One uniform window and weighting configuration compared against the legacy code. */
    struct Case {
        std::size_t Window;
        std::size_t Width;
        double HalfLife;
        double Average;
    };
    const std::vector<Case> cases{{60, 1, 15, 1.3}, {120, 2, 30, 1.3}, {300, 5, 75, 1.3}, {1800, 30, 450, 1.3},
                                  {12, 3, 0, 1.0},  {600, 10, 150, 0.7}, {8, 1, 2, 1.3}};

    for (const Case& c : cases) {
        const auto records = RandomRecords(c.Window + 250, static_cast<std::uint32_t>(c.Window));
        const WindowLayout layout = WindowLayout::Uniform(c.Window, c.Width);
        const Core::NormalizationParameters parameters{.SampleCount = 9, .Mean = 0.004, .StandardDeviation = 0.011};

        EXPECT_TRUE(BitIdentical(CurrentMagnitudeVectors(layout, records, parameters),
                                 LegacyMagnitudeVectors(records, c.Window, c.Width, 0.004, 0.011)))
            << c.Window << "@" << c.Width;
        EXPECT_TRUE(BitIdentical(CurrentDirectionVectors(layout, records, c.HalfLife, c.Average),
                                 LegacyDirectionVectors(records, c.Window, c.Width, c.HalfLife, c.Average)))
            << c.Window << "@" << c.Width;
    }
}

TEST(WindowFeatureTests, UniformFormAndSingleSegmentFormBuildIdenticalVectors) {
    const auto records = RandomRecords(700, 21);
    const WindowLayout uniform = WindowLayout::Uniform(300, 5);
    const WindowLayout segments({{300, 5}});
    const Core::NormalizationParameters parameters{.SampleCount = 3, .Mean = 0.01, .StandardDeviation = 0.02};

    EXPECT_TRUE(BitIdentical(CurrentMagnitudeVectors(uniform, records, parameters),
                             CurrentMagnitudeVectors(segments, records, parameters)));
    EXPECT_TRUE(BitIdentical(CurrentDirectionVectors(uniform, records, 75, 1.3),
                             CurrentDirectionVectors(segments, records, 75, 1.3)));
}

// ========== TEMPORAL WEIGHTING ========== //

TEST(TemporalWeightTests, MixedWeightsUseMidpointAgesAndKeepTheAverage) {
    const WindowLayout layout = Mixed300();
    const auto buckets = layout.Buckets();
    const auto weights = Core::TemporalWeights(layout, 75, 1.3);
    ASSERT_EQ(weights.size(), 60u);

    double total = 0;
    for (const double weight : weights) total += weight;
    EXPECT_NEAR(total / static_cast<double>(weights.size()), 1.3, 1e-12);

    // Ratios depend only on elapsed time between midpoints, across segment boundaries too.
    EXPECT_NEAR(weights[19] / weights[20], std::exp2(-(66.0 - 59.0) / 75.0), 1e-12);
    EXPECT_NEAR(weights[0] / weights[59], std::exp2(-(294.0 - 0.5) / 75.0), 1e-12);
    EXPECT_NEAR(weights[40] / weights[39], std::exp2((21.0 - 19.5) / 75.0), 1e-12);
    for (std::size_t i = 1; i < buckets.size(); ++i) EXPECT_GT(weights[i], weights[i - 1]);

    const auto scales = Core::DirectionCoordinateScales(layout, 75, 1.3);
    for (std::size_t i = 0; i < weights.size(); ++i) {
        EXPECT_EQ(scales[i], static_cast<float>(std::sqrt(weights[i])));
    }
}

TEST(TemporalWeightTests, FinerRecentSegmentsCarryMoreDirectionInfluenceThanTheirDuration) {
    // Weights are per coordinate, so a finer segment gains influence from both its coordinate count
    // and its recency. This documents the double-weighting rather than compensating for it.
    const WindowLayout layout = Mixed300();
    const auto weights = Core::TemporalWeights(layout, 75, 1.3);

    std::vector<double> shares(3, 0.0);
    double total = 0;
    for (std::size_t i = 0; i < weights.size(); ++i) {
        shares[i / 20] += weights[i];
        total += weights[i];
    }
    for (double& share : shares) share /= total;

    EXPECT_NEAR(shares[0], 0.1254, 5e-4);
    EXPECT_NEAR(shares[1], 0.3780, 5e-4);
    EXPECT_NEAR(shares[2], 0.4966, 5e-4);
    EXPECT_GT(shares[2], 20.0 / 300.0);
}

TEST(TemporalWeightTests, NoWeightingLeavesDirectionSignsUnscaled) {
    for (const float scale : Core::DirectionCoordinateScales(Mixed120(), 0, 1.3)) EXPECT_EQ(scale, 1.0F);
    for (const double weight : Core::TemporalWeights(Mixed120(), 0, 1.3)) EXPECT_EQ(weight, 1.3);
}

// ========== NORMALIZATION ========== //

TEST(MixedNormalizationTests, EachCoordinateUsesItsResolutionsStatistics) {
    const WindowLayout layout({{4, 2}, {2, 1}});
    const Core::MagnitudeNormalization normalization{
        {1, {.SampleCount = 1, .Mean = 0.5, .StandardDeviation = 0.25}},
        {2, {.SampleCount = 1, .Mean = 1.0, .StandardDeviation = 2.0}},
    };
    const auto parameters = Core::CoordinateNormalization(layout.Buckets(), normalization);
    ASSERT_EQ(parameters.size(), 4u);

    const std::vector<float> displacements{-3.0F, 1.0F, 0.75F, -0.25F};
    std::vector<float> coordinates;
    Core::AppendMagnitudeCoordinates(displacements, parameters, coordinates);

    EXPECT_FLOAT_EQ(coordinates[0], (3.0F - 1.0F) / 2.0F);
    EXPECT_FLOAT_EQ(coordinates[1], (1.0F - 1.0F) / 2.0F);
    EXPECT_FLOAT_EQ(coordinates[2], (0.75F - 0.5F) / 0.25F);
    EXPECT_FLOAT_EQ(coordinates[3], (0.25F - 0.5F) / 0.25F);

    EXPECT_THROW(Core::CoordinateNormalization(layout.Buckets(), {{1, normalization.at(1)}}), std::invalid_argument);
}

/**
 * @brief Builds one mixed-resolution half-hour index in a temporary working directory and checks
 * that its magnitude distances are rescaled exactly, coordinate by coordinate.
 */
class MixedDistanceTests : public ::testing::Test {
protected:
    // MEMBERS
    std::filesystem::path PreviousWorkingDirectory;
    std::filesystem::path TempDirectory;

    // METHODS
    void SetUp() override {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        TempDirectory = std::filesystem::temp_directory_path() / ("sonny_mixed_distance_tests_" + std::to_string(timestamp));
        std::filesystem::create_directories(TempDirectory);
        PreviousWorkingDirectory = std::filesystem::current_path();
        std::filesystem::current_path(TempDirectory);
    }

    void TearDown() override {
        std::filesystem::current_path(PreviousWorkingDirectory);
        std::filesystem::remove_all(TempDirectory);
    }
};

TEST_F(MixedDistanceTests, MagnitudeDistancesAreRescaledPerResolutionExactly) {
    const Core::IndexShape shape{WindowLayout({{12, 3}, {6, 1}}), 6, 1.3, 30};
    const Core::MagnitudeNormalization normalization{
        {1, {.SampleCount = 10, .Mean = 0.002, .StandardDeviation = 0.01}},
        {3, {.SampleCount = 10, .Mean = 0.005, .StandardDeviation = 0.02}},
    };
    const auto records = RandomRecords(shape.WindowSeconds() + 40, 99);
    const auto query = RandomRecords(shape.WindowSeconds(), 100);

    Core::HalfHourMultiIndex index(0, shape);
    index.SetNormalizationParameters(normalization);
    index.AddVectorsToIndex(records, "storage/records/2026-09-01.rec", 0);

    const Core::MagnitudeDistanceScales scales{{1, 0.5}, {3, 4.0}};
    const auto unscaled = index.Query(query, 8).MagnitudeResults;
    const auto scaled = index.Query(query, 8, scales).MagnitudeResults;
    ASSERT_EQ(unscaled.size(), 8u);
    ASSERT_EQ(scaled.size(), 8u);

    const auto parameters = Core::CoordinateNormalization(shape.Window.Buckets(), normalization);
    std::vector<float> queryVector;
    Core::AppendMagnitudeCoordinates(Core::WindowDisplacements(shape.Window, query), parameters, queryVector);

    for (std::size_t i = 0; i < scaled.size(); ++i) {
        // Same candidates in the same order: rescaling never changes which vectors FAISS preselected.
        EXPECT_EQ(scaled[i].VectorId, unscaled[i].VectorId);

        std::vector<float> stored;
        const auto start = static_cast<std::size_t>(scaled[i].RecordIndex);
        Core::AppendMagnitudeCoordinates(
            Core::WindowDisplacements(shape.Window, std::span(records).subspan(start, shape.WindowSeconds())),
            parameters, stored);

        double expected = 0;
        double plain = 0;
        for (std::size_t c = 0; c < stored.size(); ++c) {
            const double difference = static_cast<double>(queryVector[c]) - stored[c];
            expected += (c < 4 ? 4.0 : 0.5) * difference * difference;
            plain += difference * difference;
        }
        EXPECT_NEAR(scaled[i].Distance, expected, 1e-4 * expected + 1e-6);
        EXPECT_NEAR(unscaled[i].Distance, plain, 1e-4 * plain + 1e-6);
    }
}
