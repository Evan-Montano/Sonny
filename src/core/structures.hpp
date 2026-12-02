// structures.hpp
// Small data types shared by index construction, querying, and the runtime.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>

namespace Core {

    /**
     * @brief One second of market data, exactly as stored in a binary .rec file.
     *
     * Record files are headerless arrays of this struct (four bytes per second). Record 0 of a
     * session is the exporter's opening baseline (always 0); record N is the change in the bid/ask
     * midpoint from the close of second N - 1 to the close of second N. The layout is part of the
     * on-disk format, so fields must not be added or reordered.
     */
    struct MLRecord {
        // MEMBERS

        float MidDelta;
    };

    /**
     * @brief Population statistics (N, not N - 1) of one magnitude feature, used for z-score normalization.
     */
    struct NormalizationParameters {
        // MEMBERS

        std::uint64_t SampleCount{};
        double Mean{};
        double StandardDeviation{};
    };

    /**
     * @brief Magnitude normalization for one half-hour index, keyed by bucket resolution in seconds.
     *
     * Each resolution has its own statistics because a 12-second displacement is naturally larger
     * than a 1-second one; normalizing them separately keeps wide buckets from dominating the
     * distance merely because they span more time. A uniform window has exactly one entry.
     */
    using MagnitudeNormalization = std::map<std::size_t, NormalizationParameters>;

}
