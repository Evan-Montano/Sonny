// training.hpp
// The pinned training corpus and the Update Indexes build, verification, and memory checks.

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
    /**
     * @brief Lowercase hexadecimal SHA-256 of a byte span.
     */
    std::string Sha256(std::span<const unsigned char> bytes);

    /**
     * @brief Pins one immutable, content-addressed training corpus for an index operation.
     *
     * Every generated index and sidecar lives under a directory named by Identity, so indexes built
     * from different records, or before a different cutoff, can never be mixed up. The runtime
     * opens indexes only through a corpus whose Verify() has passed.
     */
    class TrainingCorpus {
    public:
        // CONSTRUCTOR

        /**
         * @brief Loads and validates every session in [firstDate, cutoff) and hashes them into Identity.
         */
        TrainingCorpus(const std::string& firstDate, const std::string& cutoff);
        TrainingCorpus(const TrainingCorpus&) = delete;

        // OPERATORS

        TrainingCorpus& operator=(const TrainingCorpus&) = delete;

        // MEMBERS

        /**
         * @brief First date excluded from training; evaluation dates must not precede it.
         */
        const std::string Cutoff;

        /**
         * @brief One full session of one-second records per training date, oldest first.
         */
        const std::map<std::string, std::vector<MLRecord>> Days;

        /**
         * @brief Content address of the corpus ("v5-<cutoff>-<sha256>").
         */
        const std::string Identity;

        // METHODS

        /**
         * @brief Hold a shared reader or exclusive builder lock while opening or replacing index files.
         */
        std::unique_ptr<std::FILE, decltype(&std::fclose)> LockIndexes(bool writing) const;

        /**
         * @brief Builds one half-hour's magnitude and direction indexes for a shape.
         *
         * Pass 1 accumulates magnitude statistics per bucket resolution; pass 2 adds every window
         * that starts in the half-hour, newest day first. The progress callback receives the date
         * and whether the pass is indexing (true) or computing statistics (false).
         */
        void BuildSegment(IndexShape shape, std::size_t segment,
                          const std::function<void(const std::string&, bool)>& progress = {}) const;

        /**
         * @brief Update Indexes: deletes every generated index and sidecar, rebuilds each distinct
         * active shape from scratch, then writes the checksum manifest last.
         *
         * Settings must already be validated (ExperimentSettings::Read does this), so an invalid
         * configuration never reaches the deletion step.
         */
        void Rebuild(const ExperimentSettings& settings,
                     const std::function<void(const IndexDefinition&, std::size_t, const std::string&, bool)>&
                         progress = {}) const;

        /**
         * @brief Checks that every active shape was built from this corpus and that each generated
         * file still matches its manifest checksum.
         * @throws std::runtime_error Naming the problem and telling the user to run Update Indexes.
         */
        void Verify(const ExperimentSettings& settings) const;

        /**
         * @brief Estimates the peak index working set of the active definitions and refuses to run
         * when it exceeds available memory (including any cgroup limit).
         */
        void CheckMemory(const ExperimentSettings& settings) const;
    };
}
