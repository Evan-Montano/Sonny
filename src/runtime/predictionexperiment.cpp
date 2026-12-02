// predictionexperiment.cpp
// Implementation of the forecast engine shared by the live and offline runtimes.

#include "predictionexperiment.hpp"
#include "common/logger.hpp"
#include "core/halfhourindex.hpp"
#include "marketclock.hpp"
#include "core/training.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <format>
#include <span>
#include <stdexcept>
#include <utility>

namespace Runtime {

    namespace {

        std::string DescribeTemporalWeighting(const Core::IndexShape& shape) {
            if (shape.HalfLifeSeconds == 0.0) {
                return "no temporal weighting";
            }

            return std::format("exp half-life {}s, mean weight {}", shape.HalfLifeSeconds, shape.AverageWeight);
        }

        /**
         * @brief The single bucket width of a uniform window, or null for a mixed-resolution window.
         * Kept in every event so analyses written before mixed-resolution windows keep working.
         */
        nlohmann::json UniformBucketSeconds(const Core::WindowLayout& window) {
            if (window.HasSingleResolution()) {
                return window.Resolutions().front();
            }

            return nullptr;
        }

    }

    PredictionExperiment::PredictionExperiment(Core::ExperimentSettings settings, const Core::TrainingCorpus* training)
        : Settings(std::move(settings)), Training(training), HistoricalRecords(training),
          History(Settings.LongestWindowSeconds()) {
        // Definitions that differ only in horizons, caps, or vote parameters search the same indexes.
        std::map<std::pair<Core::IndexShape, std::size_t>, std::shared_ptr<Core::SessionMultiIndex>> selections;
        for (const auto& index : Settings.Active()) {
            auto& selection = selections[{index.Shape, index.HalfHourSegments}];
            if (!selection) selection = std::make_shared<Core::SessionMultiIndex>(index.Shape, training, &Cache);
            Slots.push_back({index, selection});
            MaxFutureSeconds = std::max(MaxFutureSeconds, index.Shape.FutureSeconds);
        }
    }

    std::vector<std::string> PredictionExperiment::Status() const {
        std::vector<std::string> lines;

        for (const auto& slot : Slots) {
            const Core::IndexDefinition& index = slot.Definition;
            const Core::IndexShape& shape = index.Shape;
            const double hitPercent = slot.Scored ? 100.0 * slot.Hits / slot.Scored : 0.0;

            std::string line = std::format(
                "{}  window {}  {} dims  {}  half-hours {}/{}  horizons {}  caps {}  hits {}/{} ({:.1f}%)  {:.1f}ms",
                index.Name,
                shape.Window.Description(),
                shape.Dimension(),
                DescribeTemporalWeighting(shape),
                nlohmann::json(slot.Index->LoadedSegments()).dump(),
                index.HalfHourSegments,
                nlohmann::json(index.Horizons).dump(),
                nlohmann::json(index.MatchCaps).dump(),
                slot.Hits,
                slot.Scored,
                hitPercent,
                slot.ForecastMs
            );

            if (slot.LatestChange) {
                line += std::format(
                    "  {}s forecast {:+.4f} (cap {})",
                    index.Horizons.front(),
                    *slot.LatestChange,
                    index.MatchCaps.back()
                );
            }

            lines.push_back(std::move(line));
        }

        return lines;
    }

    void PredictionExperiment::Preload(const std::int64_t timestampMs) {
        // Before the open (and on weekends) the next thing needed is the start of a session.
        const std::size_t currentSegment = GetSecondsSinceMarketOpen(timestampMs).value_or(0) / SECONDS_PER_SEGMENT;
        for (WindowSlot& slot : Slots) {
            Logger::Info(std::format("Loading initial half-hour segments for {}...", slot.Definition.Name), true);
            EnsureIndexLoaded(slot, currentSegment);
            Logger::Info(std::format("{} ready with {} loaded segments.", slot.Definition.Name,
                                     slot.Index->LoadedSegmentCount()), true);
        }
    }

    std::vector<PredictionExperiment::EvaluationRow>
    PredictionExperiment::RunSnapshot(const LiveInputWindow::Snapshot& snapshot) {
        std::vector<EvaluationRow> rows;
        auto second = GetSecondsSinceMarketOpen(snapshot.LastTimestampMs);
        if (!second || std::ranges::none_of(Slots, [&](const auto& slot) {
                return *second + slot.Definition.Shape.FutureSeconds < SESSION_SECONDS;
            }))
            return rows;
        for (auto& slot : Slots) {
            const auto forecasts = Predict(slot, snapshot.Records, snapshot.LastTimestampMs);
            auto& row = rows.emplace_back(forecasts.size());
            for (std::size_t i = 0; i < forecasts.size(); ++i) {
                if (!forecasts[i])
                    continue;
                const auto seconds = slot.Definition.Shape.FutureSeconds;
                if (snapshot.Future.size() < seconds)
                    throw std::invalid_argument("Short snapshot evaluation future");
                row[i] =
                    PredictionAnalytics::Evaluate(forecasts[i]->Forecast, std::span(snapshot.Future).first(seconds),
                                                  slot.Definition.Horizons, Settings.FlatMoveEpsilon);
            }
        }
        return rows;
    }

    void PredictionExperiment::EnsureIndexLoaded(WindowSlot& slot, std::size_t segment) {
        if (slot.CenteredSegment == segment)
            return;
        auto wanted = Core::SessionMultiIndex::SelectSegments(segment, slot.Definition.HalfHourSegments,
                                                              slot.Definition.Shape.EligibleHalfHourCount());
        slot.Index->LoadSegments(wanted);
        if (Training && slot.Index->LoadedSegments() != wanted)
            throw std::runtime_error(slot.Definition.Name + ": incomplete segment. Run Update Indexes.");
        slot.CenteredSegment = segment;
    }

    PredictionExperiment::ForecastRow
    PredictionExperiment::Predict(WindowSlot& slot, std::span<const Core::MLRecord> inputs, std::int64_t anchor) {
        const auto& index = slot.Definition;
        const auto inputWindowSeconds = index.Shape.WindowSeconds();
        ForecastRow row(index.MatchCaps.size());
        const auto second = GetSecondsSinceMarketOpen(anchor);
        if (!second || *second + index.Shape.FutureSeconds >= SESSION_SECONDS || inputs.size() < inputWindowSeconds)
            return row;
        const auto start = GetWindowStartSecond(*second, inputWindowSeconds);
        if (!start)
            return row;
        EnsureIndexLoaded(slot, *start / SECONDS_PER_SEGMENT);
        if (!slot.Index->LoadedSegmentCount())
            return row;
        const auto before = std::chrono::steady_clock::now();
        // The newest WindowSeconds records end exactly at the anchor; nothing after it is visible here.
        const std::span<const Core::MLRecord> queryWindow = Core::LatestInputWindow(inputs, inputWindowSeconds);

        // Each half-hour turns the raw window into normalized |displacement| and weighted sign(displacement)
        // queries. The results are already the nearest across every half-hour, ranked separately per feature.
        const Core::HalfHourMultiIndex::MultiQueryResult results = slot.Index->Query(queryWindow, index.QueryResults);

        const std::vector<HistoricalMatch> magnitudeMatches =
            CollectHistoricalMatches(results.MagnitudeResults, index, true, anchor);

        const std::vector<HistoricalMatch> directionMatches =
            CollectHistoricalMatches(results.DirectionResults, index, false, anchor);

        if (magnitudeMatches.empty() || directionMatches.empty()) {
            Logger::Warning(
                std::format("{}: not enough historical matches with a full future ({} magnitude, {} direction).",
                            index.Name, magnitudeMatches.size(), directionMatches.size()));
            return row;
        }

        // Matches are sorted nearest first, so each match count uses a prefix of the same lists.
        for (std::size_t i = 0; i < index.MatchCaps.size(); ++i) {
            const std::size_t matchCount = index.MatchCaps[i];

            const ForecastSummary& summary = row[i].emplace(BuildForecast(
                std::span<const HistoricalMatch>(magnitudeMatches).first(std::min(matchCount, magnitudeMatches.size())),
                std::span<const HistoricalMatch>(directionMatches).first(std::min(matchCount, directionMatches.size())),
                anchor, index.Horizons, Settings.FlatMoveEpsilon));
            if (Output)
                WriteEvent({{"event", "forecast"},
                            {"match_cap", matchCount},
                            {"signed", summary.Forecast.CumulativeChanges},
                            {"magnitude", summary.ExpectedMagnitudes},
                            {"agreement", summary.DirectionAgreement},
                            {"magnitude_matches", summary.MagnitudeMatches},
                            {"direction_matches", summary.DirectionMatches},
                            {"effective_magnitude", summary.MagnitudeEffectiveMatches},
                            {"effective_direction", summary.DirectionEffectiveMatches}},
                           index, anchor);
        }

        slot.LatestChange = row.back()->Forecast.CumulativeChanges.front();
        slot.ForecastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
        if (Output)
            WriteEvent({{"event", "performance"}, {"forecast_ms", slot.ForecastMs}}, index, anchor);
        return row;
    }

    std::vector<HistoricalMatch>
    PredictionExperiment::CollectHistoricalMatches(const std::vector<Core::HalfHourIndex::QueryResult>& results,
                                                   const Core::IndexDefinition& index, bool magnitude,
                                                   const std::int64_t anchor) {
        std::vector<HistoricalMatch> matches{};
        const auto maxMatches = std::ranges::max(index.MatchCaps);
        const auto inputWindowSeconds = index.Shape.WindowSeconds();
        matches.reserve(std::min(maxMatches, results.size()));

        nlohmann::json originsJson = nlohmann::json::array();
        for (const Core::HalfHourIndex::QueryResult& result : results) {
            if (matches.size() >= maxMatches) {
                break;
            }

            if (std::isfinite(result.Distance) == false || result.Distance < 0.0f) {
                continue;
            }

            const std::vector<Core::MLRecord>* day = HistoricalRecords.Find(result.TradingDayId);
            if (day == nullptr || day->size() != SESSION_SECONDS) {
                continue;
            }

            // Require a complete one-second future inside the historical session. The future starts at
            // the historical anchor itself, never at a bucket boundary, whatever the window's resolutions.
            const std::size_t futureStart = Core::HistoricalFutureStart(result.RecordIndex, inputWindowSeconds);
            if (futureStart > day->size() || index.Shape.FutureSeconds > day->size() - futureStart) {
                continue;
            }

            // The future is the raw signed deltas for both sub-indexes; BuildForecast decides
            // whether to read its magnitude or its direction.
            HistoricalMatch match{.Weight = magnitude ? MatchWeight(result.Distance, index.MagnitudeDistanceEpsilon,
                                                                    index.MagnitudeDistancePower)
                                                      : DirectionMatchWeight(result.Distance)};
            match.MidDeltas.resize(index.Shape.FutureSeconds);
            for (std::size_t second = 0; second < index.Shape.FutureSeconds; ++second) {
                match.MidDeltas[second] = (*day)[futureStart + second].MidDelta;
            }

            matches.push_back(std::move(match));
            if (Output) {
                originsJson.push_back({{"day", std::string(result.TradingDayId.begin(), result.TradingDayId.end())},
                                       {"record", result.RecordIndex},
                                       {"distance", result.Distance},
                                       {"rms", std::sqrt(result.Distance / index.Shape.Dimension())}});
            }
        }
        if (Output)
            WriteEvent(
                {{"event", "matches"}, {"feature", magnitude ? "magnitude" : "direction"}, {"neighbors", originsJson}},
                index, anchor);
        return matches;
    }

    void PredictionExperiment::SetOutput(std::ostream& output, std::string mode, std::string date) {
        Output = &output;
        Mode = std::move(mode);
        Date = std::move(date);
        // The raw snapshot is exactly what the user wrote; the derived summary records how each active
        // definition was interpreted (uniform definitions become one-segment layouts).
        nlohmann::json activeIndexes = nlohmann::json::array();
        for (const Core::IndexDefinition& index : Settings.Active()) {
            activeIndexes.push_back({{"index", index.Name},
                                     {"shape", index.Shape.Identity()},
                                     {"input_seconds", index.Shape.WindowSeconds()},
                                     {"window_segments", index.Shape.Window.ToJson()},
                                     {"dimension", index.Shape.Dimension()}});
        }

        output << nlohmann::json{{"event", "configuration"},
                                 {"settings", Settings.Snapshot},
                                 {"active_indexes", std::move(activeIndexes)},
                                 {"dataset", Training ? Training->Identity : ""}}
                      .dump()
               << '\n';
    }

    void PredictionExperiment::WriteEvent(nlohmann::json event, const Core::IndexDefinition& index,
                                          std::int64_t anchor) {
        event.update({{"anchor_ms", anchor},
                      {"date", Date},
                      {"mode", Mode},
                      {"source", Mode == "offline" ? "dukascopy" : "webull"},
                      {"index", index.Name},
                      {"input_seconds", index.Shape.WindowSeconds()},
                      {"shape", index.Shape.Identity()},
                      {"bucket_seconds", UniformBucketSeconds(index.Shape.Window)},
                      {"window_segments", index.Shape.Window.ToJson()},
                      {"dimension", index.Shape.Dimension()},
                      {"half_life_seconds", index.Shape.HalfLifeSeconds},
                      {"average_weight", index.Shape.AverageWeight},
                      {"segments", index.HalfHourSegments},
                      {"horizons", index.Horizons}});
        if (const auto* corpus = Training) {
            event["training_before"] = corpus->Cutoff;
            event["dataset"] = corpus->Identity;
        }
        *Output << event.dump() << '\n';
        if (!*Output)
            throw std::runtime_error("Failed to write runtime log");
    }

    void PredictionExperiment::Score(WindowSlot& slot, PendingForecast& pending) {
        const auto& index = slot.Definition;
        // All outstanding anchors share one bounded history of the newest seconds. When a reset scores a
        // forecast early, the seconds that never arrived are padded as unobserved so those horizons
        // are reported as incomplete rather than scored.
        const auto secondsSinceAnchor =
            static_cast<std::size_t>((RecentOutcomes.back().TimestampMs - pending.Anchor) / 1000);
        std::vector<LiveRecord> future(RecentOutcomes.end() - secondsSinceAnchor, RecentOutcomes.end());
        while (future.size() < index.Shape.FutureSeconds) {
            const auto missingSecondMs = pending.Anchor + static_cast<std::int64_t>(future.size() + 1) * 1000;
            future.push_back({.Record = {}, .TimestampMs = missingSecondMs, .Observed = false});
        }
        for (std::size_t i = 0; i < pending.Row.size(); ++i) {
            if (!pending.Row[i])
                continue;
            const auto report =
                PredictionAnalytics::Evaluate(pending.Row[i]->Forecast, future, index.Horizons, Settings.FlatMoveEpsilon);
            nlohmann::json outcomes = nlohmann::json::array();
            for (const auto& h : report.Horizons) {
                nlohmann::json item{{"seconds", h.HorizonSeconds},
                                    {"observed", h.ObservedSeconds},
                                    {"predicted", h.PredictedChange},
                                    {"forecast_zero", h.PredictedChange == 0},
                                    {"actual", nullptr},
                                    {"classification", "INCOMPLETE"}};
                if (h.ActualChange) {
                    const auto classification =
                        PredictionAnalytics::DirectionResult(h.PredictedChange, *h.ActualChange, Settings.FlatMoveEpsilon);
                    ++slot.Scored;
                    if (std::string_view(classification) == "HIT")
                        ++slot.Hits;
                    item.update({{"actual", *h.ActualChange},
                                 {"actual_stationary", *h.ActualChange == 0},
                                 {"abs_error", std::abs(*h.ActualChange - h.PredictedChange)},
                                 {"zero_baseline", std::abs(*h.ActualChange)},
                                 {"classification", classification}});
                }
                outcomes.push_back(std::move(item));
            }
            if (Output)
                WriteEvent({{"event", "evaluation"}, {"match_cap", index.MatchCaps[i]}, {"outcomes", outcomes}}, index,
                           pending.Anchor);
        }
    }

    void PredictionExperiment::ResetSession() {
        for (auto& slot : Slots) {
            for (auto& pending : slot.Pending)
                Score(slot, pending);
            slot.Pending.clear();
            slot.LatestChange.reset();
        }
        RecentOutcomes.clear();
        History.Clear();
        PreviousSecond.reset();
    }

    std::size_t PredictionExperiment::Observe(LiveRecord record) {
        const auto second = record.TimestampMs / 1000;
        record.TimestampMs = second * 1000;
        if (PreviousSecond && second != *PreviousSecond + 1)
            ResetSession();
        PreviousSecond = second;
        RecentOutcomes.push_back(record);
        if (RecentOutcomes.size() > MaxFutureSeconds)
            RecentOutcomes.pop_front();
        const auto size = History.Push(record);
        const bool predict = second % Settings.PredictionIntervalSeconds == 0;
        const auto inputs = predict ? History.LatestInputs() : std::vector<Core::MLRecord>{};
        for (auto& slot : Slots) {
            if (!slot.Pending.empty() && second - slot.Pending.front().Anchor / 1000 ==
                                             static_cast<std::int64_t>(slot.Definition.Shape.FutureSeconds)) {
                Score(slot, slot.Pending.front());
                slot.Pending.pop_front();
            }
            if (predict) {
                auto row = Predict(slot, inputs, record.TimestampMs);
                if (std::ranges::any_of(row, [](const auto& entry) { return entry.has_value(); }))
                    slot.Pending.push_back({record.TimestampMs, std::move(row)});
            }
        }
        return size;
    }
}
