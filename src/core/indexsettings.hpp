#pragma once

#include "inputconfig.hpp"
#include "common/datetime.hpp"
#include <algorithm>
#include <filesystem>
#include <nlohmann/json.hpp>

namespace Core {
    /** @brief User-selected experiment parameters shared by setup and both observation providers. */
    struct ExperimentSettings {
        // MEMBERS
        std::vector<IndexDefinition> Indexes;
        std::vector<std::string> Dates;
        std::string Cutoff;
        std::string TrainingFrom;
        bool Multi;
        std::size_t Interval;
        std::int64_t MaxCarriedSeconds;
        double FlatEpsilon;
        nlohmann::json Snapshot;

        // METHODS
        static ExperimentSettings Read(const std::filesystem::path& path = "index_settings.json");
        std::span<const IndexDefinition> Active() const { return std::span(Indexes).first(Multi ? Indexes.size() : 1); }
        std::size_t LongestWindow() const {
            const auto active = Active();
            return std::ranges::max_element(active, {}, [](const auto& index) { return index.Shape.WindowSeconds; })
                ->Shape.WindowSeconds;
        }
    };

    Common::DateTime SessionOpen(const std::string& date);
}
