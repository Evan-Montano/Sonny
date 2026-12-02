#pragma once

#include "indexsettings.hpp"
#include "structures.hpp"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <map>
#include <functional>
#include <string>

namespace Core {
    std::string Sha256(std::span<const unsigned char> bytes);

    /** @brief Pins one immutable, content-addressed training corpus for an index operation. */
    class TrainingCorpus {
    public:
        // CONSTRUCTOR
        TrainingCorpus(const std::string& firstDate, const std::string& cutoff);
        TrainingCorpus(const TrainingCorpus&) = delete;
        // OPERATORS
        TrainingCorpus& operator=(const TrainingCorpus&) = delete;

        // MEMBERS
        const std::string Cutoff;
        const std::map<std::string, std::vector<MLRecord>> Days;
        const std::string Identity;

        // METHODS
        /** @brief Hold a shared reader or exclusive builder lock while opening or replacing index files. */
        std::unique_ptr<std::FILE, decltype(&std::fclose)> LockIndexes(bool writing) const;
        void BuildSegment(IndexShape shape, std::size_t segment,
                          const std::function<void(const std::string&, bool)>& progress = {}) const;
        void Rebuild(const ExperimentSettings& settings,
                     const std::function<void(const IndexDefinition&, std::size_t, const std::string&, bool)>&
                         progress = {}) const;
        void Verify(const ExperimentSettings& settings) const;
        void CheckMemory(const ExperimentSettings& settings) const;
    };
}
