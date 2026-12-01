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
#include <future>
#include <sstream>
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
            StreamStopGuard& operator=(const StreamStopGuard&) = delete;

            // DESTRUCTOR

            ~StreamStopGuard() { StreamClient.Stop(); }

        private:
            // MEMBERS

            Client::WebullStreamingClient& StreamClient;
        };

        bool SelectReplay(Core::ExperimentSettings& settings) {
            using namespace ftxui;
            std::string dates, windows;
            for (auto& date : settings.Dates)
                dates += (dates.empty() ? "" : " ") + date;
            for (auto w : settings.Windows)
                windows += (windows.empty() ? "" : " ") + std::to_string(w);
            auto cutoff = settings.Cutoff;
            std::string error;
            std::promise<bool> finished;
            bool submitted = false;
            auto finish = [&](bool proceed) {
                if (!submitted) {
                    submitted = true;
                    finished.set_value(proceed);
                }
            };
            auto controls = Container::Vertical(
                {Input(&dates, "YYYY-MM-DD YYYY-MM-DD"), Input(&windows, "60 120 180 300 600"),
                 Input(&cutoff, "Exclusive training cutoff"),
                 Button("Start replay",
                        [&] {
                            try {
                                auto selected = settings;
                                selected.Dates.clear();
                                selected.Windows.clear();
                                std::istringstream dateInput(dates), windowInput(windows);
                                for (std::string date; dateInput >> date;) {
                                    if (!std::filesystem::is_regular_file(Common::Storage::RECORDS_BASE_PATH /
                                                                          (date + ".rec")))
                                        throw std::invalid_argument("No record file for " + date);
                                    selected.Dates.push_back(date);
                                }
                                for (std::size_t w; windowInput >> w;)
                                    selected.Windows.push_back(w);
                                if (!windowInput.eof())
                                    throw std::invalid_argument("Enter space-separated window lengths");
                                std::ranges::sort(selected.Dates);
                                selected.Cutoff = cutoff;
                                selected.Validate(true);
                                settings = std::move(selected);
                                finish(true);
                            } catch (const std::exception& e) {
                                error = e.what();
                            }
                        }),
                 Button("Back", [&] { finish(false); })});
            auto form = Renderer(controls, [&] {
                return window(text("Offline Runtime"),
                              vbox({text("Trading dates (space-separated)"), controls->ChildAt(0)->Render(),
                                    text("Input windows in seconds"), controls->ChildAt(1)->Render(),
                                    text("Train on dates before"), controls->ChildAt(2)->Render(),
                                    controls->ChildAt(3)->Render(), controls->ChildAt(4)->Render(), text(error)}));
            });
            auto view = UI::Get().PushView(CatchEvent(form, [&](const Event& event) {
                if (event != Event::Escape)
                    return false;
                finish(false);
                return true;
            }));
            return finished.get_future().get();
        }

    }

    // ========== ORCHESTRATOR IMPLEMENTATION ========== //

    // === CONSTRUCTOR === //
    Orchestrator::Orchestrator(const Client::WebullEnvironment environment) : EnvironmentType(environment) {}

    Orchestrator::~Orchestrator() { this->QuoteClient.RequestStop(); }
    // === END CONSTRUCTOR === //

    // === METHODS === //
    void Orchestrator::Run(bool offline) {
        auto settings = Core::ExperimentSettings::Read(!offline);
        if (offline && !SelectReplay(settings))
            return;
        this->Running.store(true);

        // --- View --- //
        // Declared first so it is torn down last, after the stream has stopped writing to it.
        QuoteViewState viewState{.Environment = offline ? "DUKASCOPY REPLAY"
                                                : this->EnvironmentType == Client::WebullEnvironment::Sandbox
                                                    ? "SANDBOX"
                                                    : "LIVE"};

        viewState.InputCapacity = std::ranges::max(settings.Windows);
        auto view = UI::Get().PushView(
            ftxui::CatchEvent(ftxui::Renderer([&viewState] { return RenderQuoteView(viewState); }),
                              [this](const ftxui::Event& event) {
                                  if (event == ftxui::Event::Escape) {
                                      this->RequestStop();
                                      return true;
                                  }
                                  return false;
                              }));

        const Core::TrainingCorpus training(settings.Cutoff);
        if (!Running)
            return;
        const auto indexLock = training.LockIndexes(false);
        training.CheckMemory(settings);
        PredictionExperiment experiment(settings.Windows, settings.Segments, &training);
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
            if (date < settings.Cutoff)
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
                sessionState.InputCapacity = viewState.InputCapacity;
                const auto open = Core::SessionOpen(date).GetTimestampMilliseconds();
                experiment.Preload(open);
                const auto path = Common::Storage::RECORDS_BASE_PATH / (date + ".rec");
                if (std::filesystem::file_size(path) != SESSION_SECONDS * sizeof(Core::MLRecord))
                    throw std::runtime_error("Invalid replay file length: " + date);
                std::ifstream input(path, std::ios::binary);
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
                        sessionState.ForecastStatus = experiment.LatestForecast();
                        UI::Get().Update([&] { viewState = sessionState; });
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
                                           [&] { enqueue(std::nullopt); });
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
            QuoteClient.Start(EnvironmentType);
            experiment.Preload(Common::DateTime::GetCurrentTimestampMilliseconds());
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
                        viewState.ForecastStatus = experiment.LatestForecast();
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
