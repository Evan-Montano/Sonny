#pragma once

#include "core/sessionmultiindex.hpp"
#include "core/training.hpp"
#include "forecast.hpp"
#include "historicalrecordstore.hpp"
#include "liveinputwindow.hpp"

namespace Runtime {
    /** @brief Runs independent index experiments on one chronological stream of market seconds. */
    class PredictionExperiment {
    public:
        // TYPES
        using EvaluationRow = std::vector<std::optional<PredictionEvaluationReport>>;

        // CONSTRUCTOR
        explicit PredictionExperiment(Core::ExperimentSettings settings,
                                      const Core::TrainingCorpus* training = nullptr);

        // METHODS
        void Preload(std::int64_t timestampMs);
        std::vector<EvaluationRow> RunSnapshot(const LiveInputWindow::Snapshot& snapshot);
        std::size_t Observe(LiveRecord record);
        void ResetSession();
        std::vector<std::string> Status() const;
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
        LiveInputWindow History;
        std::size_t MaxFutureSeconds{};
        std::deque<LiveRecord> RecentOutcomes;
        std::optional<std::int64_t> PreviousSecond;
        std::ostream* Output{};
        std::string Mode;
        std::string Date;
    };
}
