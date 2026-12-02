// setup.cpp
// Implementation for namespace holding references to setup processes.

#include "setup.hpp"
#include "../common/storage.hpp"
#include "../dukascopy/dukascopy.hpp"
#include "../common/logger.hpp"
#include "training.hpp"
#include <set>
#include "../ui/ui.hpp"

#include <cstddef>
#include <format>
#include <ftxui/dom/elements.hpp>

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
        }

        static void RebuildIndexes(const ExperimentSettings& settings);

        void ExecuteTotalSetupProcess() {
            const auto settings = ExperimentSettings::Read();
            DeleteAllStorageDirectories();
            ExecuteDownloadAllRecordFiles();
            RebuildIndexes(settings);
        }

        void ExecuteDownloadAllRecordFiles() {
            Dukascopy::BeginCorpusExport(true);
        }

        void ExecuteDownloadAllMissingRecordFiles() {
            Dukascopy::BeginCorpusExport();
        }
        
        void ExecuteUpdateIndexes() {
            RebuildIndexes(ExperimentSettings::Read());
        }

        static void RebuildIndexes(const ExperimentSettings& settings) {
            std::set<IndexShape> shapes;
            for (const auto& index : settings.Active()) shapes.insert(index.Shape);
            std::size_t totalUnits = 0;


            std::string status = "Reading training sessions";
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
                    ftxui::text(settings.Multi ? "Updating FAISS Indexes (multi)" : "Updating FAISS Indexes (single)") | ftxui::bold,
                    ftxui::vbox({
                        ftxui::text(status),
                        ftxui::separator(),

                        ftxui::hbox({
                            ftxui::text("Input window: "),
                            ftxui::text(currentWindow) | ftxui::bold,
                        }),

                        ftxui::hbox({
                            ftxui::text("Current half-hour: "),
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

            const TrainingCorpus training(settings.TrainingFrom, settings.TrainingBefore);
            UI::Get().Update([&] {
                // Each half-hour reads every training day twice: once for statistics, once for vectors.
                for (const auto& shape : shapes) totalUnits += training.Days.size() * shape.EligibleHalfHourCount() * 2;
            });
            training.Rebuild(settings, [&](const IndexDefinition& index, std::size_t segment, const std::string& date, bool indexing) {
                UI::Get().Update([&] {
                    currentWindow = std::format("{} ({}, {} dimensions)", index.Name, index.Shape.Window.Description(),
                                                index.Shape.Dimension());
                    currentSegment = std::format("{} / {}", segment + 1, index.Shape.EligibleHalfHourCount());
                    currentDate = date;
                    status = indexing ? "Indexing one-second anchors" : "Calculating magnitude statistics";
                    ++completedUnits;
                });
            });
            Logger::Info("Finished updating FAISS indexes", true);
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
