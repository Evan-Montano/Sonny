// indexsettings.hpp
// Reads and validates index_settings.json: the experiment configuration shared by Update Indexes,
// the live runtime, and the offline runtime.

#pragma once

#include "inputconfig.hpp"
#include "common/datetime.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <vector>

namespace Core {

    /**
     * @brief User-selected experiment parameters shared by setup and both observation providers.
     *
     * Each menu operation reads one snapshot and keeps it for its whole run, so editing the file
     * never changes an operation already in progress. Every index definition is validated, including
     * inactive ones, before anything on disk is touched.
     */
    struct ExperimentSettings {
        // MEMBERS

        /**
         * @brief Every definition in file order. Only Active() ones are built and run.
         */
        std::vector<IndexDefinition> Indexes;

        /**
         * @brief Replay dates (YYYY-MM-DD) for the offline runtime, sorted, all on or after TrainingBefore.
         */
        std::vector<std::string> Dates;

        /**
         * @brief Exclusive cutoff date: only records strictly before it are used for training.
         */
        std::string TrainingBefore;

        /**
         * @brief Inclusive first training date.
         */
        std::string TrainingFrom;

        /**
         * @brief "multi" mode: run every definition. Otherwise only the first one runs.
         */
        bool Multi{};

        /**
         * @brief Market-time cadence: a second is a prediction anchor when its Unix second is divisible by this.
         */
        std::size_t PredictionIntervalSeconds{};

        /**
         * @brief Longest live quote gap filled with unobserved seconds before the rolling window is reset.
         */
        std::int64_t MaxCarriedForwardSeconds{};

        /**
         * @brief Midpoint change (in dollars) below which a move counts as flat for votes and scoring.
         */
        double FlatMoveEpsilon{};

        /**
         * @brief The parsed file exactly as written, logged at the start of every experiment log.
         */
        nlohmann::json Snapshot;

        // METHODS

        /**
         * @brief Reads and fully validates a settings file.
         *
         * @throws std::invalid_argument Naming the file, the affected index, and the field when anything is invalid.
         * @throws std::runtime_error If the file cannot be opened.
         */
        static ExperimentSettings Read(const std::filesystem::path& path = "index_settings.json");

        /**
         * @brief The definitions that run: all of them in multi mode, otherwise just the first.
         */
        std::span<const IndexDefinition> Active() const {
            const std::size_t activeCount = Multi ? Indexes.size() : 1;
            return std::span(Indexes).first(activeCount);
        }

        /**
         * @brief Longest active input window; the runtime keeps exactly this many recent seconds.
         */
        std::size_t LongestWindowSeconds() const {
            std::size_t longestSeconds = 0;

            for (const IndexDefinition& index : Active()) {
                longestSeconds = std::max(longestSeconds, index.Shape.WindowSeconds());
            }

            return longestSeconds;
        }
    };

    /**
     * @brief The 09:30 New York open of a YYYY-MM-DD date.
     *
     * @throws std::invalid_argument If the text is not a real calendar date.
     */
    Common::DateTime SessionOpen(const std::string& date);

}
