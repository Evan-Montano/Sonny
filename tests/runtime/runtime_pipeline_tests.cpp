// runtime_pipeline_tests.cpp
// Tests for the live pipeline stages: session clock, one-second aggregation, rolling window, historical futures,
// forecasting, and the prediction experiment that ties them to the indexes.

#include "../indexfixtures.hpp"
#include "common/datetime.hpp"
#include "common/jsonutil.hpp"
#include "core/halfhourmultiindex.hpp"
#include "core/inputconfig.hpp"
#include "core/training.hpp"
#include "runtime/replay.hpp"
#include "core/sessionmultiindex.hpp"
#include "core/transformer.hpp"
#include "runtime/forecast.hpp"
#include "runtime/historicalrecordstore.hpp"
#include "runtime/liveinputwindow.hpp"
#include "runtime/marketclock.hpp"
#include "runtime/onesecondaggregator.hpp"
#include "runtime/predictionexperiment.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <stdexcept>
#include <vector>

namespace {

    // 2026-11-05 09:30:00 ET (EST, UTC-5), a Thursday.
    constexpr std::int64_t THURSDAY_OPEN_MS = 1793889000LL * 1000;

    // 2026-07-06 09:30:00 ET (EDT, UTC-4), a Monday.
    constexpr std::int64_t SUMMER_MONDAY_OPEN_MS = 1783344600LL * 1000;

    Client::WebullQuote MakeQuote(const std::int64_t timestampMs, const double bid, const double ask) {
        Client::WebullQuote quote{};
        quote.Symbol = "SPY";
        quote.TimestampMs = timestampMs;
        quote.Bids.push_back({.Price = bid, .Size = 100});
        quote.Asks.push_back({.Price = ask, .Size = 100});
        return quote;
    }

    /**
     * @brief Collects everything an aggregator emits.
     */
    struct AggregatorHarness {
        // MEMBERS

        std::vector<Runtime::LiveRecord> Records;
        int Resets = 0;

        Runtime::OneSecondAggregator Aggregator{
            [this](const Runtime::LiveRecord& record) { Records.push_back(record); },
            [this] { ++Resets; }, 5
        };

        // METHODS

        // Sends one quote at the start of each listed second (relative to the open) with the given midpoint.
        void Send(const std::int64_t second, const double mid, const std::int64_t offsetMs = 0) {
            Aggregator.AddQuote(MakeQuote(THURSDAY_OPEN_MS + second * 1000 + offsetMs, mid - 0.01, mid + 0.01));
        }
    };

    Runtime::LiveRecord MakeLiveRecord(const std::int64_t second, const float midDelta = 0.0f) {
        return Runtime::LiveRecord{
            .Record = Core::MLRecord{.MidDelta = midDelta},
            .TimestampMs = second * 1000,
            .Observed = true
        };
    }

}

// ========== MARKET CLOCK ========== //

TEST(MarketClockTests, CountsSecondsFromTheEasternOpenInWinterAndSummer) {
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(THURSDAY_OPEN_MS), 0u);
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(THURSDAY_OPEN_MS + 90'500), 90u);
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(SUMMER_MONDAY_OPEN_MS + 1'000), 1u);
}

TEST(MarketClockTests, RejectsPreMarketAndWeekends) {
    EXPECT_FALSE(Runtime::GetSecondsSinceMarketOpen(THURSDAY_OPEN_MS - 1).has_value());

    constexpr std::int64_t SATURDAY_OPEN_MS = THURSDAY_OPEN_MS + 2LL * 24 * 60 * 60 * 1000;
    EXPECT_FALSE(Runtime::GetSecondsSinceMarketOpen(SATURDAY_OPEN_MS).has_value());
}

TEST(MarketClockTests, ClampsAfterHoursToTheLastSessionSecond) {
    const std::int64_t closeMs = THURSDAY_OPEN_MS + static_cast<std::int64_t>(Runtime::SESSION_SECONDS) * 1000;
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(closeMs), Runtime::SESSION_SECONDS - 1);
}

TEST(MarketClockTests, SignedMillisecondsKeepTheSessionBoundaryBeforeTheEpoch) {
    const Common::DateTime open(1969, Common::DEC, 29, 9, 30, 0, Common::TimeZone::NewYork);
    const auto timestamp = open.GetTimestampMilliseconds();
    EXPECT_FALSE(Runtime::GetSecondsSinceMarketOpen(timestamp - 1).has_value());
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(timestamp), 0u);
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(timestamp + 999), 0u);
    EXPECT_EQ(Runtime::GetSecondsSinceMarketOpen(timestamp + 1000), 1u);
}

TEST(MarketClockTests, WindowStartRejectsWindowsThatReachIntoPreMarket) {
    EXPECT_FALSE(Runtime::GetWindowStartSecond(8, 10).has_value());
    EXPECT_EQ(Runtime::GetWindowStartSecond(9, 10), 0u);
    EXPECT_EQ(Runtime::GetWindowStartSecond(1829, 30), 1800u);
}

// ========== ONE SECOND AGGREGATOR ========== //

TEST(OneSecondAggregatorTests, EmitsOneRecordPerSecondFromEachClosingQuote) {
    AggregatorHarness harness;

    harness.Send(0, 100.00);          // Baseline second.
    harness.Send(1, 100.50);
    harness.Send(1, 100.10, 900);     // Closing quote of second 1.
    harness.Send(2, 100.20);          // Completes second 1.

    ASSERT_EQ(harness.Records.size(), 1u);
    EXPECT_NEAR(harness.Records[0].Record.MidDelta, 0.10, 1e-4);
    EXPECT_EQ(harness.Records[0].TimestampMs / 1000, THURSDAY_OPEN_MS / 1000 + 1);
    EXPECT_TRUE(harness.Records[0].Observed);
}

TEST(OneSecondAggregatorTests, QuietSecondsCarryThePriceForwardWithZeroDeltas) {
    AggregatorHarness harness;

    harness.Send(0, 100.00);
    harness.Send(1, 100.10);
    harness.Send(4, 100.40);          // Seconds 2 and 3 are quiet.
    harness.Send(5, 100.40);          // Completes second 4.

    ASSERT_EQ(harness.Records.size(), 4u);

    double cumulative = 0.0;
    for (std::size_t i = 0; i < harness.Records.size(); ++i) {
        EXPECT_EQ(harness.Records[i].TimestampMs / 1000, THURSDAY_OPEN_MS / 1000 + 1 + static_cast<std::int64_t>(i));
        cumulative += harness.Records[i].Record.MidDelta;
    }

    EXPECT_FALSE(harness.Records[1].Observed);
    EXPECT_FALSE(harness.Records[2].Observed);
    EXPECT_FLOAT_EQ(harness.Records[1].Record.MidDelta, 0.0f);
    EXPECT_FLOAT_EQ(harness.Records[2].Record.MidDelta, 0.0f);

    // The full move is attributed to second 4, so the cumulative path matches the real price.
    EXPECT_NEAR(harness.Records[3].Record.MidDelta, 0.30, 1e-4);
    EXPECT_NEAR(cumulative, 0.40, 1e-4);
    EXPECT_EQ(harness.Resets, 0);
}

TEST(OneSecondAggregatorTests, LongInterruptionsResetInsteadOfFillingTheGap) {
    AggregatorHarness harness;

    harness.Send(0, 100.00);
    harness.Send(1, 100.10);
    harness.Send(2, 100.20);
    const std::size_t recordsBeforeGap = harness.Records.size();

    harness.Send(2 + 5 + 2, 101.00);

    EXPECT_EQ(harness.Resets, 1);
    EXPECT_EQ(harness.Records.size(), recordsBeforeGap);
}

TEST(OneSecondAggregatorTests, OneSidedBookResetsContinuity) {
    AggregatorHarness harness;

    harness.Send(0, 100.00);
    harness.Send(1, 100.10);

    Client::WebullQuote oneSided = MakeQuote(THURSDAY_OPEN_MS + 2000, 100.0, 100.2);
    oneSided.Asks.clear();
    harness.Aggregator.AddQuote(oneSided);

    harness.Send(3, 100.30);          // Completes the one-sided second 2.
    EXPECT_EQ(harness.Resets, 1);

    // Second 3 becomes the new baseline, so the next record is second 4's move from it.
    harness.Send(4, 100.35);
    harness.Send(5, 100.35);
    ASSERT_FALSE(harness.Records.empty());
    EXPECT_NEAR(harness.Records.back().Record.MidDelta, 0.05, 1e-4);
}

TEST(OneSecondAggregatorTests, IgnoresQuotesFromAnEarlierSecond) {
    AggregatorHarness harness;

    harness.Send(0, 100.00);
    harness.Send(1, 100.10);
    harness.Send(0, 99.00, 500);      // Late, already finalized.
    harness.Send(2, 100.10);

    ASSERT_EQ(harness.Records.size(), 1u);
    EXPECT_NEAR(harness.Records[0].Record.MidDelta, 0.10, 1e-4);
}

// ========== LIVE INPUT WINDOW ========== //

TEST(LiveInputWindowTests, WaitsForInputAndFutureBeforeTakingOneSnapshot) {
    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());

    for (std::size_t second = 0; second < (Fixtures::Windows.front() + Fixtures::Horizons.back()) - 1; ++second) {
        EXPECT_EQ(window.Push(MakeLiveRecord(second, static_cast<float>(second))), second + 1);
        EXPECT_FALSE(window.TakeSnapshotIfUpdated().has_value());
    }
    window.Push(MakeLiveRecord((Fixtures::Windows.front() + Fixtures::Horizons.back()) - 1, 99.0f));

    const auto snapshot = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(snapshot.has_value());
    ASSERT_EQ(snapshot->Records.size(), Fixtures::Windows.front());
    EXPECT_FLOAT_EQ(snapshot->Records.front().MidDelta, 0.0f);
    EXPECT_FLOAT_EQ(snapshot->Records.back().MidDelta, Fixtures::Windows.front() - 1);
    EXPECT_EQ(snapshot->LastTimestampMs, (Fixtures::Windows.front() - 1) * 1000);
    EXPECT_EQ(snapshot->Future.front().TimestampMs, Fixtures::Windows.front() * 1000);
    EXPECT_FLOAT_EQ(snapshot->Future.front().Record.MidDelta, Fixtures::Windows.front());
    EXPECT_FLOAT_EQ(snapshot->Future.back().Record.MidDelta, 99.0f);
    EXPECT_EQ(snapshot->Future.back().TimestampMs, ((Fixtures::Windows.front() + Fixtures::Horizons.back()) - 1) * 1000);
    EXPECT_FALSE(window.TakeSnapshotIfUpdated().has_value());
}

TEST(LiveInputWindowTests, RollsTheInputFutureBoundaryAndKeepsEarlierSnapshotsImmutable) {
    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());
    for (std::size_t second = 0; second < (Fixtures::Windows.front() + Fixtures::Horizons.back()); ++second) {
        window.Push(MakeLiveRecord(second, static_cast<float>(second)));
    }
    const auto first = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(first.has_value());

    auto unobserved = MakeLiveRecord((Fixtures::Windows.front() + Fixtures::Horizons.back()), -1.0f);
    unobserved.Observed = false;
    EXPECT_EQ(window.Push(unobserved), (Fixtures::Windows.front() + Fixtures::Horizons.back()));
    const auto next = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(next.has_value());
    EXPECT_FLOAT_EQ(next->Records.front().MidDelta, 1.0f);
    EXPECT_FLOAT_EQ(next->Records.back().MidDelta, Fixtures::Windows.front());
    EXPECT_EQ(next->LastTimestampMs, Fixtures::Windows.front() * 1000);
    EXPECT_EQ(next->Future.front().TimestampMs, (Fixtures::Windows.front() + 1) * 1000);
    EXPECT_FALSE(next->Future.back().Observed);
    EXPECT_FLOAT_EQ(first->Records.front().MidDelta, 0.0f);
    EXPECT_TRUE(first->Future.back().Observed);
    EXPECT_EQ(first->Future.back().TimestampMs, ((Fixtures::Windows.front() + Fixtures::Horizons.back()) - 1) * 1000);

    window.Clear();
    EXPECT_FALSE(window.TakeSnapshotIfUpdated().has_value());
    EXPECT_EQ(window.Push(MakeLiveRecord(200)), 1u);
}

TEST(LiveInputWindowTests, NonConsecutiveRecordClearsTheWindow) {
    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());

    window.Push(MakeLiveRecord(10));
    window.Push(MakeLiveRecord(11));

    EXPECT_EQ(window.Push(MakeLiveRecord(13)), 1u);
}

TEST(LiveInputWindowTests, GapDiscardsBothInputAndFutureUntilTheEntireWindowRefills) {
    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());
    for (std::size_t second = 0; second < (Fixtures::Windows.front() + Fixtures::Horizons.back()); ++second) {
        window.Push(MakeLiveRecord(second, -1.0f));
    }
    ASSERT_TRUE(window.TakeSnapshotIfUpdated().has_value());

    const auto firstNewSecond = static_cast<std::int64_t>((Fixtures::Windows.front() + Fixtures::Horizons.back()) + 10);
    EXPECT_EQ(window.Push(MakeLiveRecord(firstNewSecond, 1.0f)), 1u);
    EXPECT_FALSE(window.TakeSnapshotIfUpdated().has_value());
    for (std::size_t i = 1; i < (Fixtures::Windows.front() + Fixtures::Horizons.back()); ++i) {
        window.Push(MakeLiveRecord(firstNewSecond + i, 1.0f));
        if (i + 1 < (Fixtures::Windows.front() + Fixtures::Horizons.back())) {
            EXPECT_FALSE(window.TakeSnapshotIfUpdated().has_value());
        }
    }

    const auto snapshot = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(snapshot.has_value());
    for (const auto& record : snapshot->Records) EXPECT_FLOAT_EQ(record.MidDelta, 1.0f);
    for (const auto& record : snapshot->Future) EXPECT_FLOAT_EQ(record.Record.MidDelta, 1.0f);
    EXPECT_EQ(snapshot->LastTimestampMs, (firstNewSecond + Fixtures::Windows.front() - 1) * 1000);
    EXPECT_EQ(snapshot->Future.front().TimestampMs, snapshot->LastTimestampMs + 1000);
}

// ========== CAPTURED FUTURE EVALUATION ========== //

TEST(PredictionAnalyticsTests, ImmediatelyScoresTheCapturedSecondsAfterTheInputAnchor) {
    Runtime::PredictionForecast forecast{.AsOfTimestampMs = 100'990, .HistoricalMatches = 8};
    forecast.CumulativeChanges.assign(Fixtures::Horizons.size(), 0.02);
    std::array<Runtime::LiveRecord, Fixtures::Horizons.back()> future{};
    for (std::size_t i = 0; i < future.size(); ++i) {
        // Binary-exact deltas keep the longer cumulative sums free of float rounding noise.
        future[i] = MakeLiveRecord(101 + i, 0.015625f * static_cast<float>(i + 1));
        future[i].TimestampMs += static_cast<std::int64_t>((i * 100) % 1000);
    }

    const auto report = Runtime::PredictionAnalytics::Evaluate(forecast, future, Fixtures::Horizons, 0.0005);
    EXPECT_EQ(report.Forecast.AsOfTimestampMs, forecast.AsOfTimestampMs);
    EXPECT_EQ(report.Forecast.CumulativeChanges, forecast.CumulativeChanges);
    EXPECT_EQ(report.ObservedSeconds, Fixtures::Horizons.back());
    for (const auto& evaluation : report.Horizons) {
        const double horizon = static_cast<double>(evaluation.HorizonSeconds);
        ASSERT_TRUE(evaluation.ActualChange.has_value());
        EXPECT_DOUBLE_EQ(*evaluation.ActualChange, 0.015625 * horizon * (horizon + 1) / 2);
        EXPECT_EQ(evaluation.ObservedSeconds, evaluation.HorizonSeconds);
    }
    const auto text = Runtime::PredictionAnalytics::FormatReport(report, 0.0005);
    EXPECT_NE(text.find("Held-out evaluation @"), std::string::npos);
    EXPECT_EQ(text.find("INCOMPLETE"), std::string::npos);
}

TEST(PredictionAnalyticsTests, CarriedForwardSecondsMakeOnlyTheirAffectedHorizonsIncomplete) {
    Runtime::PredictionForecast forecast{.AsOfTimestampMs = 100'000, .CumulativeChanges = std::vector<double>(Fixtures::Horizons.size())};
    std::array<Runtime::LiveRecord, Fixtures::Horizons.back()> future{};
    for (std::size_t i = 0; i < future.size(); ++i) {
        future[i] = MakeLiveRecord(101 + i, 0.01f);
    }
    future[2].Observed = false;
    future[2].Record.MidDelta = 0.0f;

    const auto report = Runtime::PredictionAnalytics::Evaluate(forecast, future, Fixtures::Horizons, 0.0005);
    EXPECT_EQ(report.ObservedSeconds, future.size() - 1);
    for (const auto& evaluation : report.Horizons) {
        if (evaluation.HorizonSeconds < 3) {
            ASSERT_TRUE(evaluation.ActualChange.has_value());
            EXPECT_NEAR(*evaluation.ActualChange, 0.01 * evaluation.HorizonSeconds, 1e-7);
        } else {
            EXPECT_FALSE(evaluation.ActualChange.has_value());
            EXPECT_EQ(evaluation.ObservedSeconds, evaluation.HorizonSeconds - 1);
        }
    }
    EXPECT_NE(Runtime::PredictionAnalytics::FormatReport(report, 0.0005).find("INCOMPLETE"), std::string::npos);
}

TEST(PredictionAnalyticsTests, FiveSecondSnapshotsEvaluateOverlappingFuturesIndependently) {
    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());
    for (std::size_t second = 0; second < (Fixtures::Windows.front() + Fixtures::Horizons.back()); ++second) {
        window.Push(MakeLiveRecord(second, static_cast<float>(second)));
    }
    const auto first = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(first.has_value());
    for (std::size_t second = (Fixtures::Windows.front() + Fixtures::Horizons.back());
         second < (Fixtures::Windows.front() + Fixtures::Horizons.back()) + 5; ++second) {
        window.Push(MakeLiveRecord(second, static_cast<float>(second)));
    }
    const auto second = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->LastTimestampMs, first->LastTimestampMs + 5000);
    EXPECT_EQ(first->Future[5].TimestampMs, second->Future.front().TimestampMs);

    for (const auto* snapshot : {&*first, &*second}) {
        const auto report = Runtime::PredictionAnalytics::Evaluate(
            Runtime::PredictionForecast{.AsOfTimestampMs = snapshot->LastTimestampMs, .CumulativeChanges = std::vector<double>(Fixtures::Horizons.size())}, snapshot->Future, Fixtures::Horizons, 0.0005);
        for (const auto& horizon : report.Horizons) {
            const double start = snapshot->LastTimestampMs / 1000 + 1;
            const double count = static_cast<double>(horizon.HorizonSeconds);
            ASSERT_TRUE(horizon.ActualChange.has_value());
            EXPECT_DOUBLE_EQ(*horizon.ActualChange, count * (2 * start + count - 1) / 2);
        }
    }
}

TEST(PredictionAnalyticsTests, RejectsFutureThatIsShortOverlongOrMisaligned) {
    Runtime::PredictionForecast forecast{.AsOfTimestampMs = 100'000, .CumulativeChanges = std::vector<double>(Fixtures::Horizons.size())};
    std::vector<Runtime::LiveRecord> future;
    for (std::size_t i = 0; i <= Fixtures::Horizons.back(); ++i) {
        future.push_back(MakeLiveRecord(101 + i));
    }
    const std::span<const Runtime::LiveRecord> records(future);
    EXPECT_THROW(Runtime::PredictionAnalytics::Evaluate(forecast, records.first(Fixtures::Horizons.back() - 1), Fixtures::Horizons, 0.0005), std::invalid_argument);
    EXPECT_THROW(Runtime::PredictionAnalytics::Evaluate(forecast, records, Fixtures::Horizons, 0.0005), std::invalid_argument);
    future.resize(Fixtures::Horizons.back());
    future.front().TimestampMs = forecast.AsOfTimestampMs;
    EXPECT_THROW(Runtime::PredictionAnalytics::Evaluate(forecast, future, Fixtures::Horizons, 0.0005), std::invalid_argument);
    future.front().TimestampMs += 1000;
    future[2].TimestampMs += 1000;
    EXPECT_THROW(Runtime::PredictionAnalytics::Evaluate(forecast, future, Fixtures::Horizons, 0.0005), std::invalid_argument);
}

// ========== HISTORICAL RECORD STORE ========== //

/**
 * @brief Runs inside a temporary working directory, since the store reads relative storage/records/ paths.
 */
class HistoricalRecordStoreTests : public ::testing::Test {
protected:
    // MEMBERS

    std::filesystem::path PreviousWorkingDirectory;
    std::filesystem::path TempDirectory;

    // METHODS

    void SetUp() override {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        TempDirectory = std::filesystem::temp_directory_path() / ("sonny_record_store_tests_" + std::to_string(timestamp));
        std::filesystem::create_directories(TempDirectory / "storage/records");

        PreviousWorkingDirectory = std::filesystem::current_path();
        std::filesystem::current_path(TempDirectory);
    }

    void TearDown() override {
        std::filesystem::current_path(PreviousWorkingDirectory);
        std::filesystem::remove_all(TempDirectory);
    }

    static void WriteBytes(const std::string& fileName, const char* data, const std::size_t size) {
        std::ofstream file(std::filesystem::path("storage/records") / fileName, std::ios::binary);
        file.write(data, static_cast<std::streamsize>(size));
    }
};

TEST_F(HistoricalRecordStoreTests, LoadsADayByItsMetadataId) {
    const std::vector<Core::MLRecord> records{{0.0f}, {0.01f}, {-0.02f}};
    WriteBytes("2026-09-01.rec", reinterpret_cast<const char*>(records.data()), records.size() * sizeof(Core::MLRecord));

    Runtime::HistoricalRecordStore store;
    const std::vector<Core::MLRecord>* day = store.Find({'2', '0', '2', '6', '0', '9', '0', '1'});

    ASSERT_NE(day, nullptr);
    ASSERT_EQ(day->size(), 3u);
    EXPECT_FLOAT_EQ((*day)[1].MidDelta, 0.01f);
    EXPECT_FLOAT_EQ((*day)[2].MidDelta, -0.02f);

    // A second lookup is served from the cache.
    EXPECT_EQ(store.Find({'2', '0', '2', '6', '0', '9', '0', '1'}), day);
}

TEST_F(HistoricalRecordStoreTests, RejectsMissingAndTruncatedDays) {
    // 6 bytes is not a whole number of 4-byte records.
    const char bytes[6]{};
    WriteBytes("2026-09-02.rec", bytes, sizeof(bytes));

    Runtime::HistoricalRecordStore store;

    EXPECT_EQ(store.Find({'2', '0', '2', '6', '0', '9', '0', '3'}), nullptr);
    EXPECT_EQ(store.Find({'2', '0', '2', '6', '0', '9', '0', '2'}), nullptr);
}

// ========== FORECAST ========== //

TEST(ForecastTests, MagnitudeDoesNotCancelWhenMatchesDisagree) {
    // Two magnitude matches moving equally far in opposite directions: the old signed average was 0.
    Runtime::HistoricalMatch up{.Weight = 3.0};
    Runtime::HistoricalMatch down{.Weight = 1.0};
    up.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);
    down.MidDeltas.assign(Fixtures::Horizons.back(), -0.01);

    // Direction comes only from the direction matches, which all move up.
    Runtime::HistoricalMatch directionUp{.Weight = 1.0};
    directionUp.MidDeltas.assign(Fixtures::Horizons.back(), 0.02);

    const std::vector<Runtime::HistoricalMatch> magnitudeMatches{up, down};
    const std::vector<Runtime::HistoricalMatch> directionMatches{directionUp, directionUp};
    const Runtime::ForecastSummary summary = Runtime::BuildForecast(magnitudeMatches, directionMatches, 1234, Fixtures::Horizons, 0.0005);

    EXPECT_EQ(summary.Forecast.AsOfTimestampMs, 1234);
    EXPECT_EQ(summary.Forecast.HistoricalMatches, 2u);
    EXPECT_EQ(summary.MagnitudeMatches, 2u);
    EXPECT_EQ(summary.DirectionMatches, 2u);
    EXPECT_NEAR(summary.MagnitudeEffectiveMatches, 16.0 / 10.0, 1e-9);
    EXPECT_NEAR(summary.DirectionEffectiveMatches, 2.0, 1e-9);

    for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
        const double horizon = static_cast<double>(Fixtures::Horizons[i]);

        // Both magnitude paths move 0.01h in absolute terms, so the expected magnitude is 0.01h,
        // and the direction matches unanimously vote up.
        EXPECT_NEAR(summary.ExpectedMagnitudes[i], 0.01 * horizon, 1e-9);
        EXPECT_NEAR(summary.DirectionAgreement[i], 1.0, 1e-9);
        EXPECT_NEAR(summary.Forecast.CumulativeChanges[i], 0.01 * horizon, 1e-9);
    }
}

TEST(ForecastTests, DirectionFollowsTheWeightedVote) {
    Runtime::HistoricalMatch magnitude{.Weight = 1.0};
    magnitude.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);

    Runtime::HistoricalMatch down{.Weight = 3.0};
    Runtime::HistoricalMatch up{.Weight = 1.0};
    down.MidDeltas.assign(Fixtures::Horizons.back(), -0.01);
    up.MidDeltas.assign(Fixtures::Horizons.back(), 0.05);

    const std::vector<Runtime::HistoricalMatch> magnitudeMatches{magnitude};
    const std::vector<Runtime::HistoricalMatch> directionMatches{down, up};
    const Runtime::ForecastSummary summary = Runtime::BuildForecast(magnitudeMatches, directionMatches, 0, Fixtures::Horizons, 0.0005);

    for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
        const double horizon = static_cast<double>(Fixtures::Horizons[i]);

        // Votes are signs, not sizes: (3 × −1 + 1 × +1) / 4 = −0.5, despite "up" moving further.
        EXPECT_NEAR(summary.DirectionAgreement[i], -0.5, 1e-9);
        EXPECT_NEAR(summary.Forecast.CumulativeChanges[i], -0.01 * horizon, 1e-9);
    }
}

TEST(ForecastTests, SplitDirectionVoteForecastsNoChange) {
    Runtime::HistoricalMatch magnitude{.Weight = 1.0};
    magnitude.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);

    Runtime::HistoricalMatch up{.Weight = 1.0};
    Runtime::HistoricalMatch down{.Weight = 1.0};
    up.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);
    down.MidDeltas.assign(Fixtures::Horizons.back(), -0.01);

    const std::vector<Runtime::HistoricalMatch> magnitudeMatches{magnitude};
    const std::vector<Runtime::HistoricalMatch> directionMatches{up, down};
    const Runtime::ForecastSummary summary = Runtime::BuildForecast(magnitudeMatches, directionMatches, 0, Fixtures::Horizons, 0.0005);

    for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
        EXPECT_DOUBLE_EQ(summary.DirectionAgreement[i], 0.0);
        EXPECT_DOUBLE_EQ(summary.Forecast.CumulativeChanges[i], 0.0);
        EXPECT_GT(summary.ExpectedMagnitudes[i], 0.0);
    }
}

TEST(ForecastTests, FlatDirectionMatchesDoNotVote) {
    Runtime::HistoricalMatch magnitude{.Weight = 1.0};
    magnitude.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);

    // Cumulative moves below FLAT_MOVE_EPSILON count as flat for every horizon.
    Runtime::HistoricalMatch flat{.Weight = 10.0};
    flat.MidDeltas.assign(Fixtures::Horizons.back(), 0.0005 / (2 * Fixtures::Horizons.back()));
    Runtime::HistoricalMatch up{.Weight = 1.0};
    up.MidDeltas.assign(Fixtures::Horizons.back(), 0.01);

    const std::vector<Runtime::HistoricalMatch> magnitudeMatches{magnitude};
    const std::vector<Runtime::HistoricalMatch> directionMatches{flat, up};
    const Runtime::ForecastSummary summary = Runtime::BuildForecast(magnitudeMatches, directionMatches, 0, Fixtures::Horizons, 0.0005);

    for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
        EXPECT_NEAR(summary.DirectionAgreement[i], 1.0 / 11.0, 1e-9);
        EXPECT_GT(summary.Forecast.CumulativeChanges[i], 0.0);
    }
}

TEST(ForecastTests, CloserMatchesWeighMore) {
    EXPECT_GT(Runtime::MatchWeight(0.5f, 1e-6, 2), Runtime::MatchWeight(1.0f, 1e-6, 2));
    EXPECT_TRUE(std::isfinite(Runtime::MatchWeight(0.0f, 1e-6, 2)));

    EXPECT_GT(Runtime::DirectionMatchWeight(0.0f), Runtime::DirectionMatchWeight(1.0f));
    EXPECT_DOUBLE_EQ(Runtime::DirectionMatchWeight(0.0f), 1.0);
}

TEST(ForecastTests, RejectsEmptyMatches) {
    Runtime::HistoricalMatch match{.Weight = 1.0};
    const std::vector<Runtime::HistoricalMatch> matches{match};

    EXPECT_THROW(Runtime::BuildForecast({}, matches, 0, Fixtures::Horizons, 0.0005), std::invalid_argument);
    EXPECT_THROW(Runtime::BuildForecast(matches, {}, 0, Fixtures::Horizons, 0.0005), std::invalid_argument);
}

// ========== PREDICTION EXPERIMENT ========== //

/**
 * @brief Builds a small but complete storage layout (record files plus all 13 half-hour segments of
 * the chosen input windows) inside a temporary working directory, then drives the experiment with
 * snapshots cut from the historical days.
 */
class PredictionExperimentTests : public ::testing::Test {
protected:
    // MEMBERS

    static constexpr std::size_t WINDOW = Fixtures::Windows.front();
    static constexpr std::size_t OTHER_WINDOW = Fixtures::Windows[1];
    static constexpr std::size_t SEGMENT_COUNT = Core::SessionMultiIndex::SEGMENT_COUNT;
    static constexpr std::size_t SECONDS_PER_SEGMENT = Core::SessionMultiIndex::SECONDS_PER_SEGMENT;

    std::filesystem::path PreviousWorkingDirectory;
    std::filesystem::path TempDirectory;

    /**
     * @brief Trading days in the corpus, oldest first, with their records.
     */
    std::vector<std::pair<std::string, std::vector<Core::MLRecord>>> Days;

    // METHODS

    void SetUp() override {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        TempDirectory = std::filesystem::temp_directory_path() / ("sonny_prediction_experiment_tests_" + std::to_string(timestamp));
        std::filesystem::create_directories(TempDirectory / "storage/records");

        PreviousWorkingDirectory = std::filesystem::current_path();
        std::filesystem::current_path(TempDirectory);

        Days = {{"2026-09-01", MakeDay(1)}, {"2026-09-02", MakeDay(2)}};

        for (const auto& [date, records] : Days) {
            std::ofstream file(std::filesystem::path("storage/records") / (date + ".rec"), std::ios::binary);
            file.write(
                reinterpret_cast<const char*>(records.data()),
                static_cast<std::streamsize>(records.size() * sizeof(Core::MLRecord))
            );
        }
    }

    void TearDown() override {
        std::filesystem::current_path(PreviousWorkingDirectory);
        std::filesystem::remove_all(TempDirectory);
    }

    /**
     * @brief A full session of deterministic signed half-cent moves, including flat seconds.
     */
    static std::vector<Core::MLRecord> MakeDay(std::uint32_t seed) {
        std::vector<Core::MLRecord> records;
        records.reserve(Runtime::SESSION_SECONDS);

        for (std::size_t i = 0; i < Runtime::SESSION_SECONDS; ++i) {
            seed = seed * 1103515245u + 12345u;
            const int direction = static_cast<int>((seed >> 16) % 3) - 1;
            const float size = 0.005f * static_cast<float>(1 + ((seed >> 8) % 40));

            records.push_back(Core::MLRecord{.MidDelta = static_cast<float>(direction) * size});
        }

        return records;
    }

    /**
     * @brief Mirrors Setup::ExecuteUpdateIndexes for one input window: every segment gets its own
     * normalization parameters and the windows that start inside it, newest day first.
     */
    void BuildIndexes(const std::size_t inputWindowSeconds) const {
        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            const std::size_t segmentOffset = segment * SECONDS_PER_SEGMENT;

            const auto segmentOf = [&](const std::vector<Core::MLRecord>& day) {
                const std::size_t end = std::min(segmentOffset + SECONDS_PER_SEGMENT + inputWindowSeconds - 1, day.size());
                return std::vector<Core::MLRecord>(
                    day.begin() + static_cast<std::ptrdiff_t>(segmentOffset),
                    day.begin() + static_cast<std::ptrdiff_t>(end)
                );
            };

            Core::HalfHourMultiIndex index(segmentOffset, Fixtures::Shape(inputWindowSeconds));

            Core::NormalizationAccumulator accumulator{};
            for (const auto& [date, records] : Days) {
                for (const Core::MLRecord record : segmentOf(records)) {
                    accumulator.Add(std::abs(record.MidDelta));
                }
            }

            const Core::IndexShape shape = Fixtures::Shape(inputWindowSeconds);
            index.SetNormalizationParameters(Fixtures::SameForEveryResolution(shape, accumulator.GetParameters()));

            for (auto day = Days.rbegin(); day != Days.rend(); ++day) {
                std::vector<Core::MLRecord> records = segmentOf(day->second);
                index.AddVectorsToIndex(
                    std::span<Core::MLRecord>(records),
                    std::filesystem::path("storage/records") / (day->first + ".rec"),
                    segmentOffset
                );
            }
        }
    }

    /**
     * @brief A live snapshot whose newest records are the historical seconds ending at historicalLastSecond,
     * stamped as if its newest record were liveLastSecond seconds after Thursday's open.
     */
    static Runtime::LiveInputWindow::Snapshot MakeSnapshot(
        const std::vector<Core::MLRecord>& day,
        const std::size_t historicalLastSecond,
        const std::size_t liveLastSecond
    ) {
        const std::size_t first = historicalLastSecond + 1 - Fixtures::Windows.back();

        Runtime::LiveInputWindow::Snapshot snapshot{
            .Records = std::vector<Core::MLRecord>(
                day.begin() + static_cast<std::ptrdiff_t>(first),
                day.begin() + static_cast<std::ptrdiff_t>(historicalLastSecond + 1)
            ),
            .LastTimestampMs = THURSDAY_OPEN_MS + static_cast<std::int64_t>(liveLastSecond) * 1000
        };
        snapshot.Future.resize(Fixtures::Horizons.back());
        for (std::size_t i = 0; i < snapshot.Future.size(); ++i) {
            snapshot.Future[i] = Runtime::LiveRecord{
                .Record = day[historicalLastSecond + 1 + i],
                .TimestampMs = snapshot.LastTimestampMs + static_cast<std::int64_t>(i + 1) * 1000
            };
        }
        return snapshot;
    }

    static bool HasEveryForecast(const Runtime::PredictionExperiment::EvaluationRow& row) {
        return std::all_of(row.begin(), row.end(), [](const auto& forecast) { return forecast.has_value(); });
    }

    static bool HasNoForecast(const Runtime::PredictionExperiment::EvaluationRow& row) {
        return std::none_of(row.begin(), row.end(), [](const auto& forecast) { return forecast.has_value(); });
    }

    /**
     * @brief True when the forecast's sizes are those of what followed the given historical window.
     * An exact magnitude match outweighs every other match by many orders of magnitude, so this
     * holds only if the segment containing that window was searched.
     */
    static bool FoundExactMatch(
        const Runtime::PredictionExperiment::EvaluationRow& row,
        const std::vector<Core::MLRecord>& day,
        const std::size_t historicalLastSecond
    ) {
        std::size_t comparedHorizons = 0;

        for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
            double cumulative = 0.0;
            for (std::size_t second = 1; second <= Fixtures::Horizons[i]; ++second) {
                cumulative += day[historicalLastSecond + second].MidDelta;
            }

            // A split direction vote zeroes the forecast; its size cannot be read back then.
            const double forecast = row.back()->Forecast.CumulativeChanges[i];
            if (forecast != 0.0) {
                if (std::abs(std::abs(forecast) - std::abs(cumulative)) > 1e-6) return false;
                ++comparedHorizons;
            }
        }

        return comparedHorizons > 0;
    }
};

TEST_F(PredictionExperimentTests, SingleWindowModeForecastsOnlyTheSelectedWindow) {
    BuildIndexes(WINDOW);
    BuildIndexes(OTHER_WINDOW);

    Runtime::PredictionExperiment experiment(Fixtures::Settings({OTHER_WINDOW}, SEGMENT_COUNT));


    const auto rows = experiment.RunSnapshot(MakeSnapshot(Days[0].second, 5000, 5000));

    // One consolidated row for the window, not one per half-hour segment.
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_TRUE(HasEveryForecast(rows[0]));

    // The cap is applied to the pooled matches: each forecast uses exactly its match count.
    for (std::size_t i = 0; i < Fixtures::Caps.size(); ++i) {
        EXPECT_EQ(rows[0][i]->Forecast.HistoricalMatches, Fixtures::Caps[i]);
    }
}

TEST_F(PredictionExperimentTests, AllWindowsModeForecastsEachConfiguredWindowIndependently) {
    // Only two of the configured windows have indexes.
    BuildIndexes(WINDOW);
    BuildIndexes(OTHER_WINDOW);

    const Runtime::LiveInputWindow::Snapshot snapshot = MakeSnapshot(Days[0].second, 5000, 5000);

    Runtime::PredictionExperiment allWindows(Fixtures::Settings({Fixtures::Windows.begin(), Fixtures::Windows.end()}, SEGMENT_COUNT));
    const auto rows = allWindows.RunSnapshot(snapshot);

    ASSERT_EQ(rows.size(), Fixtures::Windows.size());

    // Windows without indexes are unavailable; they do not stop or alter the others.
    EXPECT_TRUE(HasEveryForecast(rows[0]));
    EXPECT_TRUE(HasEveryForecast(rows[1]));
    for (std::size_t window = 2; window < rows.size(); ++window) {
        EXPECT_TRUE(HasNoForecast(rows[window])) << Fixtures::Windows[window] << "s";
    }

    // Each window's forecast is exactly what it produces when run alone.
    for (const std::size_t slot : {std::size_t{0}, std::size_t{1}}) {
        Runtime::PredictionExperiment alone(Fixtures::Settings({Fixtures::Windows[slot]}, SEGMENT_COUNT));
        const auto aloneRows = alone.RunSnapshot(snapshot);

        ASSERT_EQ(aloneRows.size(), 1u);
        for (std::size_t i = 0; i < Fixtures::Caps.size(); ++i) {
            ASSERT_TRUE(aloneRows[0][i].has_value());
            EXPECT_EQ(aloneRows[0][i]->Forecast.CumulativeChanges, rows[slot][i]->Forecast.CumulativeChanges);
        }
    }

    // The two windows are different searches, not copies of one result.
    EXPECT_NE(rows[0].back()->Forecast.CumulativeChanges, rows[1].back()->Forecast.CumulativeChanges);
}

TEST_F(PredictionExperimentTests, MatchesComeFromAnySegmentWhateverTheTimeOfDay) {
    BuildIndexes(WINDOW);

    // The live window repeats a historical window from the 14:30-15:00 segment (segment 10),
    // but arrives a few minutes after the open (segment 0).
    const std::vector<Core::MLRecord>& day = Days[1].second;
    const std::size_t historicalLastSecond = 10 * SECONDS_PER_SEGMENT + 700;

    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, SEGMENT_COUNT));
    const auto rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, 300));

    ASSERT_EQ(rows.size(), 1u);
    ASSERT_TRUE(HasEveryForecast(rows[0]));

    // An exact magnitude match outweighs every other match by many orders of magnitude, so the
    // forecast's size is the size of what followed that window. It is only found if segment 10 was searched.
    std::size_t comparedHorizons = 0;

    for (std::size_t i = 0; i < Fixtures::Horizons.size(); ++i) {
        double cumulative = 0.0;
        for (std::size_t second = 1; second <= Fixtures::Horizons[i]; ++second) {
            cumulative += day[historicalLastSecond + second].MidDelta;
        }

        // A split direction vote zeroes the forecast; its size cannot be read back then.
        const double forecast = rows[0].back()->Forecast.CumulativeChanges[i];
        if (forecast != 0.0) {
            EXPECT_NEAR(std::abs(forecast), std::abs(cumulative), 1e-6) << Fixtures::Horizons[i] << "s";
            ++comparedHorizons;
        }
    }

    EXPECT_GT(comparedHorizons, 0u);
}

TEST_F(PredictionExperimentTests, MissingSegmentsDoNotStopTheForecast) {
    BuildIndexes(WINDOW);

    // Segment 3 loses a file, and segment 8 loses everything.
    std::filesystem::remove(std::format("storage/indexes/{}s/d/1100-1130.index", WINDOW));
    for (const char* type : {"m", "d"}) {
        std::filesystem::remove(std::format("storage/indexes/{}s/{}/1330-1400.index", WINDOW, type));
        std::filesystem::remove(std::format("storage/metadata/{}s/{}/1330-1400.meta", WINDOW, type));
    }

    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, SEGMENT_COUNT));
    const auto rows = experiment.RunSnapshot(MakeSnapshot(Days[0].second, 5000, 5000));

    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(HasEveryForecast(rows[0]));

    // The missing segments were skipped, not recreated empty.
    EXPECT_FALSE(std::filesystem::exists(std::format("storage/indexes/{}s/d/1100-1130.index", WINDOW)));
    EXPECT_FALSE(std::filesystem::exists(std::format("storage/indexes/{}s/m/1330-1400.index", WINDOW)));
}

TEST_F(PredictionExperimentTests, WindowWithoutAnyIndexIsUnavailable) {
    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, SEGMENT_COUNT));

    const Runtime::LiveInputWindow::Snapshot snapshot = MakeSnapshot(Days[0].second, 5000, 5000);
    const auto rows = experiment.RunSnapshot(snapshot);

    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(HasNoForecast(rows[0]));
    EXPECT_FALSE(std::filesystem::exists("storage/indexes"));

    // Later cycles stay unavailable without failing.
    EXPECT_TRUE(HasNoForecast(experiment.RunSnapshot(snapshot)[0]));
}

TEST_F(PredictionExperimentTests, SkipsSnapshotsOutsideTheSession) {
    BuildIndexes(WINDOW);

    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, SEGMENT_COUNT));

    // Pre-market: no historical session to compare against.
    Runtime::LiveInputWindow::Snapshot preMarket = MakeSnapshot(Days[0].second, 5000, 5000);
    preMarket.LastTimestampMs = THURSDAY_OPEN_MS - 1000;
    EXPECT_TRUE(experiment.RunSnapshot(preMarket).empty());

    // A window that still reaches back before the open has no row filled in.
    const auto earlyRows = experiment.RunSnapshot(MakeSnapshot(Days[0].second, 5000, 5));
    ASSERT_EQ(earlyRows.size(), 1u);
    EXPECT_TRUE(HasNoForecast(earlyRows[0]));
}



TEST_F(PredictionExperimentTests, SkipsFuturesThatReachTheCloseAndAfterHoursSnapshots) {
    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 2));
    auto snapshot = MakeSnapshot(Days[0].second, 5000, Runtime::SESSION_SECONDS - Fixtures::Horizons.back());
    EXPECT_TRUE(experiment.RunSnapshot(snapshot).empty());
    snapshot.LastTimestampMs = THURSDAY_OPEN_MS + Runtime::SESSION_SECONDS * 1000;
    EXPECT_TRUE(experiment.RunSnapshot(snapshot).empty());
}

TEST_F(PredictionExperimentTests, LastEligibleHistoricalWindowHasAFullFutureInsideTheSession) {
    constexpr std::size_t window = Fixtures::Windows.front();
    constexpr std::size_t lastInputSecond = Runtime::SESSION_SECONDS - Fixtures::Horizons.back() - 1;
    BuildIndexes(window);
    Runtime::PredictionExperiment experiment(Fixtures::Settings({window}, 2));
    const auto snapshot = MakeSnapshot(Days[0].second, lastInputSecond, lastInputSecond);
    const auto rows = experiment.RunSnapshot(snapshot);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_TRUE(HasEveryForecast(rows[0]));
    EXPECT_TRUE(FoundExactMatch(rows[0], Days[0].second, lastInputSecond));
    EXPECT_EQ(snapshot.Future.back().TimestampMs, THURSDAY_OPEN_MS + (Runtime::SESSION_SECONDS - 1) * 1000);
    for (const auto& report : rows[0]) {
        EXPECT_EQ(report->ObservedSeconds, Fixtures::Horizons.back());
        for (const auto& horizon : report->Horizons) EXPECT_TRUE(horizon.ActualChange.has_value());
    }
}



// === SEGMENT LIMIT AND PRELOAD === //

TEST_F(PredictionExperimentTests, LimitedSegmentsAreTheOnesNearestTheTimeOfDay) {
    BuildIndexes(WINDOW);

    // The live window repeats a historical window from the 14:30-15:00 segment (segment 10).
    const std::vector<Core::MLRecord>& day = Days[1].second;
    const std::size_t historicalLastSecond = 10 * SECONDS_PER_SEGMENT + 700;

    const std::size_t afterTheOpen = 300;
    const std::size_t lastHalfHour = 12 * SECONDS_PER_SEGMENT + 100;

    // Eight segments in the last half hour are 12:00 to the close, which includes segment 10.
    {
        Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 8));
        const auto rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, lastHalfHour));
        ASSERT_TRUE(HasEveryForecast(rows[0]));
        EXPECT_TRUE(FoundExactMatch(rows[0], day, historicalLastSecond));
    }

    // Eight segments after the open are 09:30 to 13:30, which does not.
    {
        Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 8));
        const auto rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, afterTheOpen));
        ASSERT_TRUE(HasEveryForecast(rows[0]));
        EXPECT_FALSE(FoundExactMatch(rows[0], day, historicalLastSecond));
    }

    // A tighter limit late in the day still reaches one segment back.
    {
        Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 4));
        const auto rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, 11 * SECONDS_PER_SEGMENT + 100));
        ASSERT_TRUE(HasEveryForecast(rows[0]));
        EXPECT_TRUE(FoundExactMatch(rows[0], day, historicalLastSecond));
    }
}

TEST_F(PredictionExperimentTests, LoadedSegmentsMoveWithTheSession) {
    BuildIndexes(WINDOW);

    const std::vector<Core::MLRecord>& day = Days[1].second;
    const std::size_t historicalLastSecond = 10 * SECONDS_PER_SEGMENT + 700;

    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 2));

    // Early on, segment 10 is far outside the two loaded segments.
    auto rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, 300));
    ASSERT_TRUE(HasEveryForecast(rows[0]));
    EXPECT_FALSE(FoundExactMatch(rows[0], day, historicalLastSecond));

    // Once the session reaches segment 10, the loaded pair has moved there.
    rows = experiment.RunSnapshot(MakeSnapshot(day, historicalLastSecond, 10 * SECONDS_PER_SEGMENT + 900));
    ASSERT_TRUE(HasEveryForecast(rows[0]));
    EXPECT_TRUE(FoundExactMatch(rows[0], day, historicalLastSecond));
}

TEST_F(PredictionExperimentTests, PreloadReadsTheIndexesBeforeTheFirstSnapshot) {
    BuildIndexes(WINDOW);

    const Runtime::LiveInputWindow::Snapshot snapshot = MakeSnapshot(Days[0].second, 5000, 5000);

    Runtime::PredictionExperiment preloaded(Fixtures::Settings({WINDOW}, 3));
    preloaded.Preload(snapshot.LastTimestampMs);

    // With the index files gone, only an experiment that already holds them can forecast.
    std::filesystem::remove_all("storage/indexes");
    std::filesystem::remove_all("storage/metadata");

    const auto rows = preloaded.RunSnapshot(snapshot);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(HasEveryForecast(rows[0]));

    Runtime::PredictionExperiment notPreloaded(Fixtures::Settings({WINDOW}, 3));
    EXPECT_TRUE(HasNoForecast(notPreloaded.RunSnapshot(snapshot)[0]));
}

TEST_F(PredictionExperimentTests, PreloadBeforeTheOpenReadsTheOpeningSegments) {
    BuildIndexes(WINDOW);

    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 2));
    experiment.Preload(THURSDAY_OPEN_MS - 60LL * 60 * 1000);

    std::filesystem::remove_all("storage/indexes");
    std::filesystem::remove_all("storage/metadata");

    // The first forecast of the session is served from what was preloaded.
    const auto rows = experiment.RunSnapshot(MakeSnapshot(Days[0].second, 5000, 300));
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(HasEveryForecast(rows[0]));
}

TEST_F(PredictionExperimentTests, LoadedIndexesAndForecastsAreReusedAcrossTradingDays) {
    constexpr std::size_t window = Fixtures::Windows.front();
    constexpr std::size_t lastSecond = 5000;
    BuildIndexes(window);

    auto snapshot = MakeSnapshot(Days[0].second, lastSecond, lastSecond);
    Runtime::PredictionExperiment experiment(Fixtures::Settings({window}, 3));
    experiment.Preload(snapshot.LastTimestampMs);

    // A later trading day must use the same loaded indexes, even when the files are gone.
    std::filesystem::remove_all("storage/indexes");
    std::filesystem::remove_all("storage/metadata");
    const auto thursday = experiment.RunSnapshot(snapshot);
    ASSERT_EQ(thursday.size(), 1u);
    ASSERT_TRUE(HasEveryForecast(thursday[0]));

    const Common::DateTime mondayOpen(2026, Common::SEP, 7, 9, 30, 0, true);
    snapshot.LastTimestampMs = (static_cast<std::int64_t>(mondayOpen.GetTimestamp()) + lastSecond) * 1000;
    for (std::size_t i = 0; i < snapshot.Future.size(); ++i) {
        snapshot.Future[i].TimestampMs = snapshot.LastTimestampMs + static_cast<std::int64_t>(i + 1) * 1000;
    }
    const auto monday = experiment.RunSnapshot(snapshot);
    ASSERT_EQ(monday.size(), 1u);
    ASSERT_TRUE(HasEveryForecast(monday[0]));
    for (std::size_t i = 0; i < Fixtures::Caps.size(); ++i) {
        EXPECT_EQ(monday[0][i]->Forecast.AsOfTimestampMs, snapshot.LastTimestampMs);
        EXPECT_EQ(monday[0][i]->Forecast.CumulativeChanges, thursday[0][i]->Forecast.CumulativeChanges);
    }
}

TEST_F(PredictionExperimentTests, ActiveWindowModeReturnsEvaluatedForecastsWithoutMoreQuotes) {
    constexpr std::size_t windowSeconds = Fixtures::Windows.front();
    constexpr std::size_t lastInputSecond = 5000;
    const auto activeWindows = std::vector<std::size_t>{WINDOW};
    for (const auto seconds : activeWindows) BuildIndexes(seconds);

    Runtime::LiveInputWindow window(Fixtures::Windows.front(), Fixtures::Horizons.back());
    const auto& day = Days[0].second;
    for (std::size_t second = lastInputSecond + 1 - windowSeconds;
         second <= lastInputSecond + Fixtures::Horizons.back(); ++second) {
        window.Push(Runtime::LiveRecord{
            .Record = day[second],
            .TimestampMs = THURSDAY_OPEN_MS + static_cast<std::int64_t>(second) * 1000
        });
    }
    const auto snapshot = window.TakeSnapshotIfUpdated();
    ASSERT_TRUE(snapshot.has_value());
    EXPECT_EQ(snapshot->LastTimestampMs, THURSDAY_OPEN_MS + lastInputSecond * 1000);
    Runtime::PredictionExperiment experiment(Fixtures::Settings({WINDOW}, 1));
    const auto rows = experiment.RunSnapshot(*snapshot);
    ASSERT_EQ(rows.size(), activeWindows.size());
    for (const auto& row : rows) {
        ASSERT_TRUE(HasEveryForecast(row));
        for (const auto& result : row) {
            EXPECT_EQ(result->Forecast.AsOfTimestampMs, snapshot->LastTimestampMs);
            EXPECT_EQ(result->ObservedSeconds, Fixtures::Horizons.back());
            for (const auto& evaluation : result->Horizons) {
                double actual = 0.0;
                for (std::size_t i = 0; i < evaluation.HorizonSeconds; ++i) {
                    actual += day[lastInputSecond + 1 + i].MidDelta;
                }
                ASSERT_TRUE(evaluation.ActualChange.has_value());
                EXPECT_NEAR(*evaluation.ActualChange, actual, 1e-7);
            }
        }
    }
}

TEST_F(PredictionExperimentTests, ChangingHeldOutFutureNeverChangesAnyConfiguredInputQuery) {
    for (const auto seconds : Fixtures::Windows) BuildIndexes(seconds);
    Runtime::PredictionExperiment experiment(Fixtures::Settings({Fixtures::Windows.begin(), Fixtures::Windows.end()}, SEGMENT_COUNT));
    auto snapshot = MakeSnapshot(Days[0].second, 5000, 5000);
    const auto first = experiment.RunSnapshot(snapshot);
    for (auto& record : snapshot.Future) record.Record.MidDelta = 1000.0f;
    const auto second = experiment.RunSnapshot(snapshot);

    ASSERT_EQ(first.size(), Fixtures::Windows.size());
    ASSERT_EQ(second.size(), first.size());
    for (std::size_t window = 0; window < first.size(); ++window) {
        ASSERT_TRUE(HasEveryForecast(first[window]));
        ASSERT_TRUE(HasEveryForecast(second[window]));
        for (std::size_t i = 0; i < Fixtures::Caps.size(); ++i) {
            EXPECT_EQ(first[window][i]->Forecast.CumulativeChanges, second[window][i]->Forecast.CumulativeChanges);
            EXPECT_EQ(second[window][i]->Forecast.AsOfTimestampMs, snapshot.LastTimestampMs);
            for (const auto& evaluation : second[window][i]->Horizons) {
                ASSERT_TRUE(evaluation.ActualChange.has_value());
                EXPECT_DOUBLE_EQ(*evaluation.ActualChange, 1000.0 * evaluation.HorizonSeconds);
            }
            EXPECT_NE(first[window][i]->Horizons.back().ActualChange, second[window][i]->Horizons.back().ActualChange);
        }
    }
}

TEST_F(PredictionExperimentTests, CutoffPinsStatisticsVectorsAndFutureRecords) {
    const std::string cutoff = Days[1].first;
    std::string identity;
    {
        Core::TrainingCorpus training("2017-02-17", cutoff);
        ASSERT_EQ(training.Days.size(), 1u);
        identity = training.Identity;
        training.BuildSegment(Fixtures::Shape(300), 0);
        Core::HalfHourMultiIndex index(0, Fixtures::Shape(300), &training);
        const auto& records = Days.front().second;
        const auto results = index.Query(std::span(records).subspan(17, 300), 1);
        ASSERT_EQ(results.MagnitudeResults.size(), 1u);
        EXPECT_EQ(results.MagnitudeResults.front().RecordIndex, 17u);
        EXPECT_FLOAT_EQ(results.MagnitudeResults.front().Distance, 0);
        Core::NormalizationAccumulator expected;
        for (const float displacement : Core::RollingBucketDisplacements(std::span(records).first(1800 + 299), 5))
            expected.Add(std::abs(displacement));
        EXPECT_DOUBLE_EQ(index.GetNormalizationParameters().at(5).Mean, expected.GetParameters().Mean);
        Runtime::HistoricalRecordStore store(&training);
        EXPECT_THROW(store.Find(Core::HalfHourIndex::ToShortLocationArray(cutoff + ".rec")), std::runtime_error);
    }
    // Altering an evaluation file cannot change any derived training artifact.
    std::ofstream("storage/records/" + cutoff + ".rec", std::ios::trunc) << "unreadable evaluation data";
    {
        Core::TrainingCorpus training("2017-02-17", cutoff);
        EXPECT_EQ(training.Identity, identity);
        EXPECT_TRUE(Core::HalfHourMultiIndex::FilesExist(0, Fixtures::Shape(300), &training));
        // A syntactically valid normalization sidecar from another build must fail closed.
        for (const auto& file : std::filesystem::recursive_directory_iterator("storage/metadata")) {
            if (!file.path().string().ends_with(".normalization.json"))
                continue;
            nlohmann::json json;
            std::ifstream(file.path()) >> json;
            json["resolutions"][0]["mean"] = 1.0;
            std::ofstream(file.path()) << json.dump();
        }
        EXPECT_THROW(Core::HalfHourMultiIndex(0, Fixtures::Shape(300), &training), std::runtime_error);
    }

}

TEST_F(PredictionExperimentTests, ReplayAndWebullProduceIdenticalChronologicalEvents) {
    const auto date = Days[1].first;
    Core::TrainingCorpus training("2017-02-17", date);
    auto settings = Fixtures::Settings({60,60}, 1);
    // A mixed-resolution definition runs beside the uniform ones and lengthens the shared history.
    Core::IndexDefinition mixed = settings.Indexes[0];
    mixed.Name = "mixed 90s";
    mixed.Shape.Window = Core::WindowLayout({{60, 6}, {20, 2}, {10, 1}});
    mixed.Shape.HalfLifeSeconds = 30;
    mixed.Shape.FutureSeconds = 4;
    mixed.Horizons = {1, 4};
    mixed.MatchCaps = {1, 3};
    settings.Indexes.push_back(mixed);
    auto& variant = settings.Indexes[1];
    variant.Name = "uniform 2s";
    variant.Shape.Window = Core::WindowLayout::Uniform(60, 2);
    variant.Shape.HalfLifeSeconds = 0;
    variant.Shape.AverageWeight = 1;
    variant.Shape.FutureSeconds = 9;
    variant.Horizons = {3,9};
    variant.MatchCaps = {1,7};
    variant.HalfHourSegments = 2;
    for (const auto& index : settings.Active())
        for (std::size_t segment = 0; segment < index.HalfHourSegments; ++segment)
            training.BuildSegment(index.Shape, segment);
    const auto open = Core::SessionOpen(date).GetTimestampMilliseconds();
    constexpr int seconds = 245;
    std::vector<Core::MLRecord> records(seconds + 2);
    for (int i = 1; i <= seconds + 1; ++i)
        records[i].MidDelta = ((i % 7) - 3) / 64.0f;

    auto run = [&](bool replay) {
        Runtime::PredictionExperiment experiment(settings, &training);
        std::ostringstream log;
        experiment.SetOutput(log, replay ? "offline" : "live", date);
        if (replay) {
            std::istringstream input(std::string(reinterpret_cast<const char*>(records.data()),
                                                 records.size() * sizeof(Core::MLRecord)));
            Runtime::ReplaySession(input, open, [&](const Runtime::LiveRecord& r) {
                if (r.TimestampMs > open + seconds * 1000)
                    return false;
                experiment.Observe(r);
                return true;
            });
        } else {
            Runtime::OneSecondAggregator aggregator([&](const Runtime::LiveRecord& r) { experiment.Observe(r); },
                                                    [&] { experiment.ResetSession(); }, 5);
            double mid = 100.0;
            for (int i = 0; i <= seconds + 1; ++i) {
                mid += records[i].MidDelta;
                aggregator.AddQuote(MakeQuote(open + i * 1000, mid - 0.125, mid + 0.125));
            }
        }
        experiment.ResetSession();
        std::istringstream lines(log.str());
        std::vector<nlohmann::json> events;
        for (std::string line; std::getline(lines, line);) {
            auto event = nlohmann::json::parse(line);
            if (event["event"] == "performance")
                continue;
            event.erase("mode");
            event.erase("source");
            events.push_back(std::move(event));
        }
        return events;
    };
    const auto live = run(false);
    ASSERT_FALSE(live.empty());
    EXPECT_EQ(live, run(true));
    EXPECT_EQ(live, run(true));
    bool scored = false, earlierControl = false, unfinished = false, scoredVariant = false, scoredMixed = false;
    for (const auto& event : live) {
        if (event["event"] == "configuration") {
            ASSERT_EQ(event["active_indexes"].size(), 3u);
            EXPECT_EQ(event["active_indexes"][2]["window_segments"], mixed.Shape.Window.ToJson());
            EXPECT_EQ(event["active_indexes"][2]["dimension"], 10 + 10 + 10);
            continue;
        }
        auto anchor = event["anchor_ms"].get<std::int64_t>();
        EXPECT_EQ((anchor - open) % 5000, 0);
        if (event["index"] == mixed.Name) {
            // The mixed window needs 90 seconds of history before its first forecast.
            EXPECT_GE(anchor, open + 90000);
            EXPECT_EQ(event["input_seconds"], 90);
            EXPECT_EQ(event["window_segments"], mixed.Shape.Window.ToJson());
            EXPECT_TRUE(event["bucket_seconds"].is_null());
            if (event["event"] == "evaluation" && anchor == open + 95000) {
                // Outcomes stay one-second and start at the anchor, not at a 6-second bucket boundary.
                EXPECT_EQ(event["outcomes"].front()["actual"], records[96].MidDelta);
                double expected = 0;
                for (int i = 96; i <= 99; ++i) expected += records[i].MidDelta;
                EXPECT_EQ(event["outcomes"].back()["actual"], expected);
                scoredMixed = true;
            }
            continue;
        }
        if (event["event"] == "forecast" && anchor == open + 60000 && event["input_seconds"] == 60)
            earlierControl = true;
        if (event["event"] != "evaluation")
            continue;
        if (event["index"] == variant.Name) {
            EXPECT_EQ(event["horizons"], variant.Horizons);
            EXPECT_EQ(event["segments"], 2);
            if (anchor == open + 60000) {
                double expected = 0;
                for (int i = 61; i <= 69; ++i) expected += records[i].MidDelta;
                EXPECT_EQ(event["outcomes"].back()["actual"], expected);
                scoredVariant = true;
            }
            continue;
        }
        if (anchor == open + 60000) {
            scored = true;
            double expected = 0;
            for (int i = 61; i <= 240; ++i)
                expected += records[i].MidDelta;
            EXPECT_EQ(event["outcomes"].back()["actual"], expected);
        }
        if (event["outcomes"].back()["actual"].is_null())
            unfinished = true;
    }
    EXPECT_TRUE(scored);
    EXPECT_TRUE(scoredVariant);
    EXPECT_TRUE(scoredMixed);
    EXPECT_TRUE(earlierControl);
    EXPECT_TRUE(unfinished);
}
