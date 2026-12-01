// setup.cpp
// Implementation for namespace holding references to setup processes.

#include "setup.hpp"
#include "../common/storage.hpp"
#include "../dukascopy/dukascopy.hpp"
#include "../common/logger.hpp"
#include "core/structures.hpp"
#include "halfhourmultiindex.hpp"
#include "transformer.hpp"
#include "inputconfig.hpp"
#include "training.hpp"
#include "runtime/forecast.hpp"
#include "../ui/ui.hpp"

#include <cstddef>
#include <format>
#include <ftxui/dom/elements.hpp>
#include <span>
#include <ranges>

namespace Core {
    namespace Setup {

        /**
         * @brief Helper to delete the corpus and records directories.
         * 
         */
        void DeleteAllStorageDirectories() {
            Logger::Info("Deleting all records..", true);
            Common::Storage::DeleteDirectory("storage/corpus");
            Common::Storage::DeleteDirectory("storage/records");
            Common::Storage::DeleteDirectory("storage/indexes");
        }

        void ExecuteTotalSetupProcess() {
            DeleteAllStorageDirectories();
            ExecuteDownloadAllRecordFiles();
            ExecuteUpdateIndexes();
        }

        void ExecuteDownloadAllRecordFiles() {
            Dukascopy::BeginCorpusExport(true);
        }

        void ExecuteDownloadAllMissingRecordFiles() {
            Dukascopy::BeginCorpusExport();
        }
        
        void ExecuteUpdateIndexes() {
            using namespace Common::Storage;

            constexpr std::size_t RECORDS_PER_HALF_HOUR = 1800;
            constexpr std::size_t TOTAL_SEGMENTS = 13;

            const auto settings = ExperimentSettings::Read(false);
            const TrainingCorpus training(settings.Cutoff);
            const auto totalDays = training.Days.size();

            // The runtime's active windows are the only ones built, so every index the runtime
            // looks for is one this build was asked to create.
            const std::vector<std::size_t> inputWindows = settings.Windows;

            // Two passes for every segment-day:
            // 1. Calculate normalization statistics.
            // 2. Normalize records and build the index.
            // Passes that are not needed (reused indexes) count as done straight away.
            const std::size_t totalUnits = totalDays * TOTAL_SEGMENTS * 2 * inputWindows.size();

            std::string status{};
            std::string currentDate{};
            std::string currentSegment{};
            std::string currentWindow{};

            std::size_t completedUnits = 0;

            auto view = UI::Get().PushView([&] {
                const float progress =
                    totalUnits == 0
                        ? 0.0f
                        : static_cast<float>(completedUnits) /
                            static_cast<float>(totalUnits);

                return ftxui::window(
                    ftxui::text("Updating FAISS Indexes") | ftxui::bold,
                    ftxui::vbox({
                        ftxui::text(status),
                        ftxui::separator(),

                        ftxui::hbox({
                            ftxui::text("Input window: "),
                            ftxui::text(currentWindow) | ftxui::bold,
                        }),

                        ftxui::hbox({
                            ftxui::text("Current segment: "),
                            ftxui::text(currentSegment) | ftxui::bold,
                        }),

                        ftxui::hbox({
                            ftxui::text("Current date: "),
                            ftxui::text(currentDate) | ftxui::bold,
                        }),

                        ftxui::gauge(progress),

                        ftxui::text(
                            std::format(
                                "{} / {} processing units",
                                completedUnits,
                                totalUnits
                            )
                        )
                    }) |
                    ftxui::size(ftxui::WIDTH, ftxui::GREATER_THAN, 55)
                );
            });

            UI::Get().Refresh();

            for (const auto window : inputWindows) {
                for (std::size_t segment = 0; segment < TOTAL_SEGMENTS; ++segment) {
                    if (REUSE_EXISTING_INDEXES && HalfHourMultiIndex::FilesExist(segment * RECORDS_PER_HALF_HOUR,window,&training)) {
                        UI::Get().Update([&]{ completedUnits += totalDays * 2; });
                        continue;
                    }
                    training.BuildSegment(window,segment,[&](const std::string& date, bool indexing) {
                        UI::Get().Update([&] {
                            currentWindow = std::format("{}s",window);
                            currentSegment = std::format("{} / {}",segment+1,TOTAL_SEGMENTS);
                            currentDate = date;
                            status = indexing ? "Indexing one-second anchors" : "Calculating magnitude statistics";
                            ++completedUnits;
                        });
                    });
                }
            }
            UI::Get().Update([&] {
                status = "Finished updating FAISS indexes";
                currentDate.clear();
                currentSegment.clear();
                currentWindow.clear();
            });

            UI::Get().Refresh();
        }

    }
}
