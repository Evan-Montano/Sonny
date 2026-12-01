#pragma once

#include "inputconfig.hpp"
#include "structures.hpp"
#include "common/datetime.hpp"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <map>
#include <functional>
#include <string>

namespace Core {
    /** @brief User-selected experiment parameters shared by setup and both observation providers. */
    struct ExperimentSettings {
        // MEMBERS
        std::vector<std::size_t> Windows = ActiveInputWindows();
        std::size_t Segments = DEFAULT_ACTIVE_MAX_LOADED_SEGMENTS;
        std::size_t MaxConfigurations = INPUT_WINDOW_CONFIGURATIONS.size();
        std::vector<std::string> Dates;
        std::string Cutoff;

        // METHODS
        static ExperimentSettings Read(bool loadingConcurrently = true);
        void Validate(bool offline, bool loadingConcurrently = true) const;
    };

    std::string Sha256(std::span<const unsigned char> bytes);
    Common::DateTime SessionOpen(const std::string& date);

    /** @brief Pins one immutable, content-addressed training corpus for an index operation. */
    class TrainingCorpus {
    public:
        // CONSTRUCTOR
        explicit TrainingCorpus(const std::string& cutoff);
        TrainingCorpus(const TrainingCorpus&) = delete;
        TrainingCorpus& operator=(const TrainingCorpus&) = delete;

        // MEMBERS
        const std::string Cutoff;
        const std::map<std::string, std::vector<MLRecord>> Days;
        const std::string Identity;

        // METHODS
        /** @brief Hold a shared reader or exclusive builder lock while opening or replacing index files. */
        std::unique_ptr<std::FILE, decltype(&std::fclose)> LockIndexes(bool writing) const;
        void BuildSegment(std::size_t window, std::size_t segment,
                          const std::function<void(const std::string&, bool)>& progress = {}) const;
        void CheckMemory(const ExperimentSettings& settings) const;
    };
}
