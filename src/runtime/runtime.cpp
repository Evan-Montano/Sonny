// runtime.cpp
// The live and offline runtime operations: verify indexes, then stream market seconds into one PredictionExperiment.

#include "runtime.hpp"
#include "../ui/ui.hpp"
#include "core/inputconfig.hpp"
#include "common/datetime.hpp"
#include "liveinputwindow.hpp"
#include "onesecondaggregator.hpp"
#include "predictionexperiment.hpp"
#include "quoteview.hpp"

#include <ftxui/component/component.hpp>

#include "core/training.hpp"
#include "common/storage.hpp"
#include "replay.hpp"
#include "marketclock.hpp"
#include <utility>

namespace Runtime {

    namespace {

        /**
         * @brief Joins the stream worker when Run's scope ends, including during exception unwinding.
         * The quote callback captures Run's locals, so the worker must stop before they are destroyed.
         */
        class StreamStopGuard {
        public:
            // CONSTRUCTOR

            explicit StreamStopGuard(Client::WebullStreamingClient& client) : StreamClient(client) {}
            StreamStopGuard(const StreamStopGuard&) = delete;
            // OPERATORS
            StreamStopGuard& operator=(const StreamStopGuard&) = delete;

            // DESTRUCTOR

            ~StreamStopGuard() { StreamClient.Stop(); }

        private:
            // MEMBERS

            Client::WebullStreamingClient& StreamClient;
        };

    }

    // ========== ORCHESTRATOR IMPLEMENTATION ========== //

    // === CONSTRUCTOR === //
    Orchestrator::Orchestrator(const Client::WebullEnvironment environment) : EnvironmentType(environment) {}

    Orchestrator::~Orchestrator() { this->QuoteClient.RequestStop(); }
    // === END CONSTRUCTOR === //

    // === METHODS === //
    void Orchestrator::Run(bool offline) {
        Logger::Info(std::format("Starting {} runtime. Reading index_settings.json...", offline ? "offline" : "live"), true);
        const auto settings = Core::ExperimentSettings::Read();
        Logger::Info(std::format("Configuration validated. {} mode with {} active index definitions.",
                                settings.Multi ? "Multi" : "Single", settings.Active().size()), true);
        if (offline && settings.Dates.empty()) throw std::invalid_argument("Select replay dates in index_settings.json");
        this->Running.store(true);

        // --- View --- //
        // Declared first so it is torn down last, after the stream has stopped writing to it.
        QuoteViewState viewState{.Environment = offline ? "DUKASCOPY REPLAY"
                                                : this->EnvironmentType == Client::WebullEnvironment::Sandbox
                                                    ? "SANDBOX"
                                                    : "LIVE"};

        viewState.InputCapacity = settings.LongestWindowSeconds();
        viewState.FlatEpsilon = settings.FlatMoveEpsilon;
        viewState.ExecutionMode = settings.Multi ? "multi" : "single";
        auto view = UI::Get().PushView(
            ftxui::CatchEvent(ftxui::Renderer([&viewState] { return RenderQuoteView(viewState); }),
                              [this, &viewState](const ftxui::Event& event) {
                                  if (event == ftxui::Event::ArrowDown && viewState.SelectedIndex + 1 < viewState.ForecastStatus.size()) {
                                      ++viewState.SelectedIndex;
                                      return true;
                                  }
                                  if (event == ftxui::Event::ArrowUp && viewState.SelectedIndex) {
                                      --viewState.SelectedIndex;
                                      return true;
                                  }
                                  if (event == ftxui::Event::Escape) {
                                      this->RequestStop();
                                      return true;
                                  }
                                  return false;
                              }));

        const Core::TrainingCorpus training(settings.TrainingFrom, settings.TrainingBefore);
        if (!Running)
            return;
        Logger::Info("Acquiring index read lock and checking available memory...", true);
        const auto indexLock = training.LockIndexes(false);
        training.CheckMemory(settings);
        training.Verify(settings);
        PredictionExperiment experiment(settings, &training);
        UI::Get().Update([&] { viewState.ForecastStatus = experiment.Status(); });
        const auto mode = offline ? "offline" : "live";
        const auto logDir = std::filesystem::path("storage/logs") / mode /
                            std::to_string(Common::DateTime::GetCurrentTimestampMilliseconds());
        std::filesystem::create_directories(logDir.parent_path());
        if (!std::filesystem::create_directory(logDir))
            throw std::runtime_error("Run log directory already exists: " + logDir.string());
        std::ofstream output;
        std::string currentDate;
        auto beginDate = [&](const std::string& date) {
            if (date == currentDate)
                return;
            if (date < settings.TrainingBefore)
                throw std::runtime_error("Runtime precedes training cutoff");
            experiment.ResetSession();
            if (output.is_open())
                output.close();
            output = std::ofstream(logDir / (date + ".jsonl"));
            output.exceptions(std::ios::badbit | std::ios::failbit);
            experiment.SetOutput(output, mode, date);
            currentDate = date;
        };

        if (offline) {
            const auto start = std::chrono::steady_clock::now();
            auto nextRefresh = start;
            std::size_t processed = 0;
            const auto total = settings.Dates.size() * (SESSION_SECONDS - 1);
            for (const auto& date : settings.Dates) {
                if (!Running)
                    break;
                beginDate(date);
                QuoteViewState sessionState{.Environment = "DUKASCOPY REPLAY"};
                sessionState.ExecutionMode = settings.Multi ? "multi" : "single";
                sessionState.FlatEpsilon = settings.FlatMoveEpsilon;
                sessionState.InputCapacity = viewState.InputCapacity;
                const auto open = Core::SessionOpen(date).GetTimestampMilliseconds();
                experiment.Preload(open);
                const auto path = Common::Storage::RECORDS_BASE_PATH / (date + ".rec");
                if (std::filesystem::file_size(path) != SESSION_SECONDS * sizeof(Core::MLRecord))
                    throw std::runtime_error("Invalid replay file length: " + date);
                std::ifstream input(path, std::ios::binary);
                Logger::Info(std::format("Starting replay for {}.", date), true);
                ReplaySession(input, open, [&](const LiveRecord& record) {
                    if (!Running)
                        return false;
                    sessionState.OnRecord(record, experiment.Observe(record));
                    ++processed;
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= nextRefresh || processed == total) {
                        const double speed = processed / std::chrono::duration<double>(now - start).count();
                        const auto clock = Common::DateTime::FromTimestampMilliseconds(record.TimestampMs,
                                                                                       Common::TimeZone::NewYork);
                        sessionState.Status =
                            std::format("{} {} ET   {:.1f}x   {:.1f}%   ETA {:.0f}s", date, clock.ToString_Time(),
                                        speed, 100.0 * processed / total, (total - processed) / speed);
                        sessionState.ForecastStatus = experiment.Status();
                        UI::Get().Update([&] { sessionState.SelectedIndex = viewState.SelectedIndex; viewState = sessionState; });
                        nextRefresh = now + QUOTE_VIEW_REFRESH_INTERVAL;
                    }
                    return true;
                });
            }
        } else {
            // The stream worker only enqueues finalized observations. Exact searches can take
            // longer than the clock interval without dropping or coalescing market seconds.
            std::deque<std::optional<LiveRecord>> queue;
            auto enqueue = [&](std::optional<LiveRecord> record) {
                {
                    std::lock_guard lock(StopMutex);
                    queue.push_back(record);
                }
                StopSignal.notify_one();
            };
            OneSecondAggregator aggregator([&](const LiveRecord& r) { enqueue(r); },
                                           [&] { enqueue(std::nullopt); }, settings.MaxCarriedForwardSeconds);
            std::uint64_t quoteCount = 0;
            auto nextRefresh = std::chrono::steady_clock::time_point{};
            QuoteClient.SetQuoteStreamCallback([&](Client::WebullQuote quote) {
                ++quoteCount;
                const auto now = std::chrono::steady_clock::now();
                if (now >= nextRefresh) {
                    UI::Get().Update([&] { viewState.OnQuote(quote, quoteCount); });
                    nextRefresh = now + QUOTE_VIEW_REFRESH_INTERVAL;
                }
                aggregator.AddQuote(std::move(quote));
            });
            const StreamStopGuard guard(QuoteClient);
            Logger::Info("Starting Webull quote stream...", true);
            QuoteClient.Start(EnvironmentType);
            experiment.Preload(Common::DateTime::GetCurrentTimestampMilliseconds());
            Logger::Info("Live runtime ready to process market observations.", true);
            while (Running) {
                std::unique_lock lock(StopMutex);
                StopSignal.wait(lock, [&] { return !Running || !queue.empty(); });
                if (!Running)
                    break;
                auto record = queue.front();
                queue.pop_front();
                lock.unlock();
                if (record) {
                    beginDate(
                        Common::DateTime::FromTimestampMilliseconds(record->TimestampMs, Common::TimeZone::NewYork)
                            .ToString_Date());
                    const auto size = experiment.Observe(*record);
                    UI::Get().Update([&] {
                        viewState.OnRecord(*record, size);
                        viewState.ForecastStatus = experiment.Status();
                    });
                } else {
                    experiment.ResetSession();
                    UI::Get().Update([&] { viewState.OnWindowReset(); });
                }
            }
        }
        experiment.ResetSession();
        if (output.is_open())
            output.close();
        Logger::Info(
            std::format("{} runtime {}. Results: {}", mode, Running ? "finished" : "cancelled", logDir.string()),
            true);
    }

    void Orchestrator::RequestStop() {
        {
            std::lock_guard lock(this->StopMutex);
            this->Running.store(false);
        }
        this->StopSignal.notify_all();
    }

    void BeginOfflineRuntime() {
        Orchestrator orchestrator(Client::WebullEnvironment::Sandbox);
        orchestrator.Run(true);
    }

    void BeginSandboxRuntime() {
        Orchestrator orchestrator(Client::WebullEnvironment::Sandbox);
        orchestrator.Run();
    }

}
