// predictionexperiment.hpp
// The forecast engine shared by the live and offline runtimes.

#pragma once

#include "core/sessionmultiindex.hpp"
#include "core/training.hpp"
#include "forecast.hpp"
#include "historicalrecordstore.hpp"
#include "liveinputwindow.hpp"

#include <deque>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace Runtime {

    /**
     * @brief Runs every active index definition on one chronological stream of market seconds.
     *
     * Both runtimes feed it through Observe(), one completed second at a time: the live runtime
     * from the Webull aggregator, the offline runtime from a replayed .rec file. Everything after
     * that point (rolling history, segment selection, search, forecasting, scoring, and logging) is
     * this class, so the offline runtime is the live runtime with a faster clock.
     *
     * Ownership and threading: owned and used by a single operation thread. Definitions with the
     * same IndexShape and half-hour count share one SessionMultiIndex, and identical half-hour
     * indexes are shared through Cache, so concurrent uniform and mixed-resolution definitions
     * never load the same files twice. All definitions share one rolling history sized to the
     * longest active window.
     */
    class PredictionExperiment {
    public:
        // TYPES
        using EvaluationRow = std::vector<std::optional<PredictionEvaluationReport>>;

        // CONSTRUCTOR
        explicit PredictionExperiment(Core::ExperimentSettings settings,
                                      const Core::TrainingCorpus* training = nullptr);

        // METHODS

        /**
         * @brief Loads the half-hour indexes around the given time before the first observation arrives.
         */
        void Preload(std::int64_t timestampMs);

        /**
         * @brief Forecasts from a snapshot and scores it immediately against the snapshot's held-out future.
         * Used by tests to check the forecast path without the pending-outcome machinery.
         */
        std::vector<EvaluationRow> RunSnapshot(const LiveInputWindow::Snapshot& snapshot);

        /**
         * @brief Processes one completed market second: scores matured forecasts, then forecasts if the
         * second is a prediction anchor. A non-consecutive second first resets the session.
         *
         * @return Records now held in the rolling input history.
         */
        std::size_t Observe(LiveRecord record);

        /**
         * @brief Scores every pending forecast with the seconds observed so far, then clears all history.
         * Horizons whose seconds never arrived are logged as incomplete.
         */
        void ResetSession();

        /**
         * @brief One status line per definition for the runtime view.
         */
        std::vector<std::string> Status() const;

        /**
         * @brief Directs JSON Lines events to output and writes the configuration event first.
         */
        void SetOutput(std::ostream& output, std::string mode, std::string date);

    private:
        // TYPES
        using ForecastRow = std::vector<std::optional<ForecastSummary>>;

        /** @brief Retains a forecast until its one-second outcomes have arrived. */
        struct PendingForecast {
            // MEMBERS
            std::int64_t Anchor;
            ForecastRow Row;
        };

        /** @brief Owns the segment selection, pending outcomes and scores for one definition. */
        struct WindowSlot {
            // MEMBERS
            const Core::IndexDefinition& Definition;
            std::shared_ptr<Core::SessionMultiIndex> Index;
            std::optional<std::size_t> CenteredSegment;
            std::deque<PendingForecast> Pending;
            std::size_t Hits{};
            std::size_t Scored{};
            double ForecastMs{};
            std::optional<double> LatestChange;
        };

        // METHODS
        ForecastRow Predict(WindowSlot& slot, std::span<const Core::MLRecord> inputs, std::int64_t anchor);
        void Score(WindowSlot& slot, PendingForecast& pending);
        void EnsureIndexLoaded(WindowSlot& slot, std::size_t segment);
        void WriteEvent(nlohmann::json event, const Core::IndexDefinition& index, std::int64_t anchor);
        std::vector<HistoricalMatch>
        CollectHistoricalMatches(const std::vector<Core::HalfHourIndex::QueryResult>& results,
                                 const Core::IndexDefinition& index, bool magnitude, std::int64_t anchor);

        // MEMBERS
        const Core::ExperimentSettings Settings;
        Core::SessionMultiIndex::SegmentCache Cache;
        std::vector<WindowSlot> Slots;
        const Core::TrainingCorpus* Training;
        HistoricalRecordStore HistoricalRecords;

        /**
         * @brief The newest LongestWindowSeconds() records; each definition queries its own suffix.
         */
        LiveInputWindow History;

        std::size_t MaxFutureSeconds{};

        /**
         * @brief The newest MaxFutureSeconds observed seconds, from which pending forecasts are scored.
         */
        std::deque<LiveRecord> RecentOutcomes;

        std::optional<std::int64_t> PreviousSecond;
        std::ostream* Output{};
        std::string Mode;
        std::string Date;
    };
}
