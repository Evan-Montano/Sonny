// predictionexperiment.cpp
// Implementation of the side-by-side forecast experiment.

#include "predictionexperiment.hpp"
#include "common/datetime.hpp"
#include "common/logger.hpp"
#include "core/halfhourindex.hpp"
#include "marketclock.hpp"
#include "core/training.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <format>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>

namespace Runtime {

    namespace {

        std::string FormatTime(const std::int64_t timestampMs) {
            return Common::DateTime::FromTimestampMilliseconds(timestampMs).ToString_Time();
        }

        std::string ConfigurationLabel(const std::size_t inputWindowSeconds, const std::size_t matchCount) {
            return std::format("{}s input / {}-match cap", inputWindowSeconds, matchCount);
        }

        /**
         * @brief Start time of a half-hour segment as "HHMM", e.g. segment 5 is "1200".
         */
        std::string SegmentStartLabel(const std::size_t segment) {
            constexpr std::size_t MARKET_OPEN_MINUTES = 9 * 60 + 30;
            const std::size_t startMinutes = MARKET_OPEN_MINUTES + segment * (SECONDS_PER_SEGMENT / 60);

            return std::format("{:02}{:02}", startMinutes / 60, startMinutes % 60);
        }

    }

    // ========== PREDICTION EXPERIMENT ========== //

    PredictionExperiment::PredictionExperiment(
        std::vector<std::size_t> inputWindows,
        const std::size_t maxLoadedSegments, const Core::TrainingCorpus* training
    )
        : ConfiguredInputWindows(std::move(inputWindows)),
          MaxLoadedSegments(maxLoadedSegments),
          Slots(ConfiguredInputWindows.size()),
          Training(training),
          HistoricalRecords(training),
          History(ConfiguredInputWindows.empty() ? 1 : std::ranges::max(ConfiguredInputWindows)) {
        if (MaxLoadedSegments == 0) {
            throw std::invalid_argument("At least one half-hour segment must be allowed to load.");
        }

        for (std::size_t i = 0; i < Slots.size(); ++i) {
            if (Core::IsSupportedInputWindow(ConfiguredInputWindows[i]) == false) {
                throw std::invalid_argument(
                    std::format("Unsupported input window length: {}", ConfiguredInputWindows[i]));
            }

            Slots[i].InputWindowSeconds = ConfiguredInputWindows[i];
        }
    }

    const std::vector<std::size_t>& PredictionExperiment::InputWindows() const { return ConfiguredInputWindows; }

    // === PREDICTION (prediction thread) === //

    void PredictionExperiment::Preload(const std::int64_t timestampMs) {
        // Before the open (and on weekends) the next thing needed is the start of a session.
        const std::size_t currentSegment = GetSecondsSinceMarketOpen(timestampMs).value_or(0) / SECONDS_PER_SEGMENT;
        for (WindowSlot& slot : Slots) {
            EnsureIndexLoaded(slot, currentSegment);
        }
    }

    std::vector<PredictionExperiment::EvaluationRow>
    PredictionExperiment::RunSnapshot(const LiveInputWindow::Snapshot& snapshot) {
        const auto forecasts = Predict(snapshot.Records, snapshot.LastTimestampMs);
        std::vector<EvaluationRow> rows(forecasts.size());
        for (std::size_t w = 0; w < rows.size(); ++w) {
            for (std::size_t i = 0; i < forecasts[w].size(); ++i) {
                if (forecasts[w][i])
                    rows[w][i] = PredictionAnalytics::Evaluate(forecasts[w][i]->Forecast, snapshot.Future);
            }
        }
        LogComparison(snapshot, rows);
        return rows;
    }

    std::vector<PredictionExperiment::ForecastRow>
    PredictionExperiment::Predict(std::span<const Core::MLRecord> inputs, std::int64_t anchor) {
        const auto lastSecond = GetSecondsSinceMarketOpen(anchor);
        // Keep the input anchor and its entire future inside the regular session.
        if (lastSecond.has_value() == false || *lastSecond + FORECAST_HORIZON_SECONDS >= SESSION_SECONDS) {
            return {};
        }

        std::vector<ForecastRow> rows(Slots.size());
        ForecastStatus.clear();

        for (std::size_t i = 0; i < Slots.size(); ++i) {
            WindowSlot& slot = Slots[i];

            // Skipped until the window no longer reaches back into pre-market seconds.
            const std::optional<std::size_t> windowStart =
                GetWindowStartSecond(*lastSecond, slot.InputWindowSeconds);
            if (!windowStart || inputs.size() < slot.InputWindowSeconds) {
                continue;
            }

            // The loaded segments follow the time of day; the window's start says which segment it is in,
            // the same way the indexes file each window under the segment it starts in.
            EnsureIndexLoaded(slot, *windowStart / SECONDS_PER_SEGMENT);
            if (slot.Index == nullptr || slot.Index->LoadedSegmentCount() == 0) {
                continue;
            }

            // One configuration failing (bad file, unexpected data) should not stop the others.
            try {
                const auto start = std::chrono::steady_clock::now();
                rows[i] = RunWindow(slot, inputs, anchor);
                if (Output) {
                    const auto ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
                    WriteEvent({{"event","performance"},{"forecast_ms",ms}},slot.InputWindowSeconds,anchor);
                }
                if (const auto& summary = rows[i].back()) {
                    if (!ForecastStatus.empty()) ForecastStatus += "  |  ";
                    ForecastStatus += std::format("{}s: {:+.4f}",slot.InputWindowSeconds,summary->Forecast.CumulativeChanges.front());
                }
            } catch (const std::exception& error) {
                if (Output) throw;
                Logger::Error(std::format("{}s input prediction failed: {}", slot.InputWindowSeconds, error.what()), true);
            }
        }

        return rows;
    }

    void PredictionExperiment::EnsureIndexLoaded(WindowSlot& slot, const std::size_t currentSegment) {
        // Nothing changes within a segment, which also keeps unavailable segments from being retried every cycle.
        if (slot.CenteredSegment == currentSegment) {
            return;
        }

        slot.CenteredSegment = currentSegment;

        if (slot.Index == nullptr) {
            slot.Index = std::make_unique<Core::SessionMultiIndex>(slot.InputWindowSeconds, Training);
        }

        const std::vector<std::size_t> previouslyLoaded = slot.Index->LoadedSegments();

        // Missing or unreadable segments are logged and skipped by the index itself.
        slot.Index->LoadSegments(Core::SessionMultiIndex::SelectSegments(currentSegment, MaxLoadedSegments));

        const std::vector<std::size_t> loaded = slot.Index->LoadedSegments();

        if (Training && loaded.size() != Core::SessionMultiIndex::SelectSegments(currentSegment,MaxLoadedSegments).size())
            throw std::runtime_error(std::format("Missing or incompatible {}s segment around {}. Generate indexes for {}.",
                slot.InputWindowSeconds, SegmentStartLabel(currentSegment), Training->Identity));
        if (loaded.empty()) {
            Logger::Warning(std::format(
                "No index segments are available for the {}s input window around {}; that configuration is skipped.",
                slot.InputWindowSeconds,
                SegmentStartLabel(std::min(currentSegment, Core::SessionMultiIndex::SEGMENT_COUNT - 1))
            ));
            return;
        }

        if (loaded != previouslyLoaded) {
            Logger::Info(
                std::format(
                    "{}s input: searching {} of {} half-hour segments, {} to {} (limit {}).",
                    slot.InputWindowSeconds,
                    loaded.size(),
                    Core::SessionMultiIndex::SEGMENT_COUNT,
                    SegmentStartLabel(loaded.front()),
                    SegmentStartLabel(loaded.back() + 1),
                    MaxLoadedSegments
                ),
                true
            );
        }
    }

    PredictionExperiment::ForecastRow PredictionExperiment::RunWindow(WindowSlot& slot, std::span<const Core::MLRecord> inputs, std::int64_t anchor) {
        const std::size_t inputWindowSeconds = slot.InputWindowSeconds;
        ForecastRow row{};

        const std::span<const Core::MLRecord> queryWindow = Core::LatestInputWindow(
            inputs,
            inputWindowSeconds
        );

        // Each segment splits the raw window into |MidDelta| (normalized) and sign(MidDelta) queries.
        // The results are already the nearest across every segment, ranked separately per sub-index.
        const Core::HalfHourMultiIndex::MultiQueryResult results =
            slot.Index->Query(queryWindow, MAX_QUERY_RESULTS);

        const std::vector<HistoricalMatch> magnitudeMatches = CollectHistoricalMatches(
            results.MagnitudeResults, inputWindowSeconds, MatchWeight, "magnitude", anchor);

        const std::vector<HistoricalMatch> directionMatches = CollectHistoricalMatches(
            results.DirectionResults, inputWindowSeconds, DirectionMatchWeight, "direction", anchor);

        if (magnitudeMatches.empty() || directionMatches.empty()) {
            Logger::Warning(std::format(
                "{}s input: not enough historical matches with a full future ({} magnitude, {} direction).",
                inputWindowSeconds, magnitudeMatches.size(), directionMatches.size()));
            return row;
        }

        // Matches are sorted nearest first, so each match count uses a prefix of the same lists.
        for (std::size_t i = 0; i < PREDICTION_MATCH_COUNTS.size(); ++i) {
            const std::size_t matchCount = PREDICTION_MATCH_COUNTS[i];

            const ForecastSummary summary = BuildForecast(std::span<const HistoricalMatch>(magnitudeMatches)
                                                              .first(std::min(matchCount, magnitudeMatches.size())),
                                                          std::span<const HistoricalMatch>(directionMatches)
                                                              .first(std::min(matchCount, directionMatches.size())),
                                                          anchor);

            if (!Output)
                LogForecast(summary, inputWindowSeconds, matchCount);
            row[i] = summary;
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
                           inputWindowSeconds, anchor);
        }

        return row;
    }

    std::vector<HistoricalMatch> PredictionExperiment::CollectHistoricalMatches(
        const std::vector<Core::HalfHourIndex::QueryResult>& results, const std::size_t inputWindowSeconds,
        double (*weightFunction)(float), const std::string_view label, const std::int64_t anchor) {
        std::vector<HistoricalMatch> matches{};
        matches.reserve(MAX_PREDICTION_MATCHES);

        std::string distances{};
        nlohmann::json originsJson = nlohmann::json::array();

        // Diagnostics: where the selected matches came from.
        std::array<std::size_t, Core::SessionMultiIndex::SEGMENT_COUNT> segmentOrigins{};
        std::set<std::array<char, 8>> tradingDays{};

        for (const Core::HalfHourIndex::QueryResult& result : results) {
            if (matches.size() >= MAX_PREDICTION_MATCHES) {
                break;
            }

            if (std::isfinite(result.Distance) == false || result.Distance < 0.0f) {
                continue;
            }

            const std::vector<Core::MLRecord>* day = HistoricalRecords.Find(result.TradingDayId);
            if (day == nullptr || day->size() != SESSION_SECONDS) {
                continue;
            }

            // Matches near the session close do not have FORECAST_HORIZON_SECONDS of future left.
            const std::size_t futureStart = Core::HistoricalFutureStart(result.RecordIndex, inputWindowSeconds);
            if (futureStart > day->size() || FORECAST_HORIZON_SECONDS > day->size() - futureStart) {
                continue;
            }

            // The future is the raw signed deltas for both sub-indexes; BuildForecast decides
            // whether to read its magnitude or its direction.
            HistoricalMatch match{.Weight = weightFunction(result.Distance)};
            for (std::size_t second = 0; second < FORECAST_HORIZON_SECONDS; ++second) {
                match.MidDeltas[second] = (*day)[futureStart + second].MidDelta;
            }

            matches.push_back(match);
            if (Output) {
                originsJson.push_back(
                    {{"day", std::string(result.TradingDayId.begin(), result.TradingDayId.end())},
                     {"record", result.RecordIndex},
                     {"distance", result.Distance},
                     {"rms", std::sqrt(result.Distance / Core::InputVectorDimension(inputWindowSeconds))}});
                continue;
            }
            distances += std::format("{}{:.4f}", distances.empty() ? "" : ", ", result.Distance);

            // Each segment's index holds the windows that start inside it, so the start names the segment.
            ++segmentOrigins[std::min(static_cast<std::size_t>(result.RecordIndex) / SECONDS_PER_SEGMENT,
                                      Core::SessionMultiIndex::SEGMENT_COUNT - 1)];
            tradingDays.insert(result.TradingDayId);
        }

        if (Output) {
            WriteEvent({{"event", "matches"}, {"feature", label}, {"neighbors", originsJson}}, inputWindowSeconds,
                       anchor);
            return matches;
        }
        Logger::Info(std::format("{}s input ({}): {} usable match distances [{}]", inputWindowSeconds, label,
                                 matches.size(), distances));

        std::string origins{};
        for (std::size_t segment = 0; segment < segmentOrigins.size(); ++segment) {
            if (segmentOrigins[segment] > 0) {
                origins += std::format("{}{}:{}", origins.empty() ? "" : " ", SegmentStartLabel(segment),
                                       segmentOrigins[segment]);
            }
        }

        Logger::Info(std::format("{}s input ({}): match origins by segment [{}] across {} trading days",
                                 inputWindowSeconds, label, origins, tradingDays.size()));

        return matches;
    }

    void PredictionExperiment::SetOutput(std::ostream& output, std::string mode, std::string date) {
        Output = &output;
        Mode = std::move(mode);
        Date = std::move(date);
    }

    void PredictionExperiment::WriteEvent(nlohmann::json event, std::size_t window, std::int64_t anchor) {
        event.update({{"anchor_ms", anchor},
                      {"date", Date},
                      {"mode", Mode},
                      {"source", Mode == "offline" ? "dukascopy" : "webull"},
                      {"input_seconds", window},
                      {"bucket_seconds", Core::BucketDuration(window)},
                      {"dimension", Core::InputVectorDimension(window)},
                      {"half_life_seconds", Core::DirectionHalfLife(window)},
                      {"average_weight", Core::AVERAGE_DIRECTION_WEIGHT},
                      {"segments", MaxLoadedSegments},
                      {"horizons", PredictionEvaluationHorizons}});
        if (const auto* corpus = Training) {
            event["training_before"] = corpus->Cutoff;
            event["dataset"] = corpus->Identity;
        }
        *Output << event.dump() << '\n';
        if (!*Output)
            throw std::runtime_error("Failed to write runtime log");
    }

    void PredictionExperiment::Score(PendingForecast& pending) {
        // Fill only absent timestamps as unobserved when a feed gap or stop cuts the future short.
        while (pending.Future.size() < PredictionEvaluationWindow) {
            const auto time = pending.Anchor + static_cast<std::int64_t>(pending.Future.size() + 1) * 1000;
            pending.Future.push_back({{}, time, false});
        }
        for (std::size_t w = 0; w < pending.Rows.size(); ++w) {
            for (std::size_t i = 0; i < pending.Rows[w].size(); ++i) {
                if (!pending.Rows[w][i])
                    continue;
                const auto report = PredictionAnalytics::Evaluate(pending.Rows[w][i]->Forecast, pending.Future);
                if (!Output)
                    continue;
                nlohmann::json outcomes = nlohmann::json::array();
                for (const auto& h : report.Horizons) {
                    nlohmann::json item{{"seconds", h.HorizonSeconds},
                                        {"observed", h.ObservedSeconds},
                                        {"predicted", h.PredictedChange},
                                        {"forecast_zero", h.PredictedChange == 0},
                                        {"actual", nullptr},
                                        {"classification", "INCOMPLETE"}};
                    if (h.ActualChange) {
                        item.update({{"actual", *h.ActualChange},
                                     {"actual_stationary", *h.ActualChange == 0},
                                     {"abs_error", std::abs(*h.ActualChange - h.PredictedChange)},
                                     {"zero_baseline", std::abs(*h.ActualChange)},
                                     {"classification",
                                      PredictionAnalytics::DirectionResult(h.PredictedChange, *h.ActualChange)}});
                    }
                    outcomes.push_back(std::move(item));
                }
                WriteEvent(
                    {{"event", "evaluation"}, {"match_cap", PREDICTION_MATCH_COUNTS[i]}, {"outcomes", outcomes}},
                    ConfiguredInputWindows[w], pending.Anchor);
            }
        }
    }

    void PredictionExperiment::ResetSession() {
        for (auto& pending : Pending)
            Score(pending);
        Pending.clear();
        History.Clear();
        PreviousSecond.reset();
        ForecastStatus.clear();
    }

    std::size_t PredictionExperiment::Observe(LiveRecord record) {
        const auto second = record.TimestampMs / 1000;
        record.TimestampMs = second * 1000;
        if (PreviousSecond && second != *PreviousSecond + 1)
            ResetSession();
        PreviousSecond = second;
        for (auto& pending : Pending)
            pending.Future.push_back(record);
        if (!Pending.empty() && Pending.front().Future.size() == PredictionEvaluationWindow) {
            Score(Pending.front());
            Pending.pop_front();
        }
        const auto size = History.Push(record);
        if (second % 5 == 0) {
            auto rows = Predict(History.LatestInputs(), record.TimestampMs);
            if (!rows.empty())
                Pending.push_back({record.TimestampMs, std::move(rows), {}});
        }
        return size;
    }

    // === LOGGING === //

    void PredictionExperiment::LogForecast(const ForecastSummary& summary, const std::size_t inputWindowSeconds,
                                           const std::size_t matchCount) {
        std::string message = std::format(
            "{}: magnitude {} matches ({:.2f} effective), direction {} matches ({:.2f} effective)\n  {:<8}{:>14}{:>14}{:>12}",
            ConfigurationLabel(inputWindowSeconds, matchCount),
            summary.MagnitudeMatches,
            summary.MagnitudeEffectiveMatches,
            summary.DirectionMatches,
            summary.DirectionEffectiveMatches,
            "Horizon",
            "Forecast",
            "Magnitude",
            "Agreement"
        );

        for (std::size_t i = 0; i < PredictionEvaluationHorizons.size(); ++i) {
            // Agreement is the direction matches' weighted net vote: +1 all up, -1 all down, 0 split.
            message += std::format(
                "\n  {:<8}{:>14}{:>14}{:>+12.3f}",
                std::format("{}s", PredictionEvaluationHorizons[i]),
                std::format("${:+.5f}", summary.Forecast.CumulativeChanges[i]),
                std::format("${:.5f}", summary.ExpectedMagnitudes[i]),
                summary.DirectionAgreement[i]
            );
        }

        Logger::Info(message);
    }

    void PredictionExperiment::LogComparison(const LiveInputWindow::Snapshot& snapshot, const std::vector<EvaluationRow>& rows) const {
        std::string comparison = std::format(
            "Held-out forecasts @{} (input ends here; observed future through {}; {} seconds)",
            FormatTime(snapshot.LastTimestampMs),
            FormatTime(snapshot.Future.back().TimestampMs),
            FORECAST_HORIZON_SECONDS
        );

        for (std::size_t window = 0; window < rows.size(); ++window) {
            for (std::size_t i = 0; i < PREDICTION_MATCH_COUNTS.size(); ++i) {
                const auto& evaluation = rows[window][i];

                comparison += "\n" + ConfigurationLabel(ConfiguredInputWindows[window], PREDICTION_MATCH_COUNTS[i]);

                if (evaluation.has_value() == false) {
                    comparison += " | unavailable";
                    continue;
                }

                comparison += std::format(" | {} matches", evaluation->Forecast.HistoricalMatches);

                for (std::size_t h = 0; h < PredictionEvaluationHorizons.size(); ++h) {
                    comparison += std::format(" | {:>2}s ${:+.5f}", PredictionEvaluationHorizons[h], evaluation->Forecast.CumulativeChanges[h]);
                }
            }
        }

        Logger::Info(comparison, true);
    }

    // ========== END PREDICTION EXPERIMENT ========== //

}
