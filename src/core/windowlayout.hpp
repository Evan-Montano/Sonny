// windowlayout.hpp
// Describes how the one-second records of an input window are grouped into vector coordinates.

#pragma once

#include <compare>
#include <cstddef>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace Core {

    /**
     * @brief One contiguous run of equal-width buckets inside an input window.
     *
     * A segment with DurationSeconds = 240 and ResolutionSeconds = 12 contributes 20 vector
     * coordinates, each summarizing 12 consecutive one-second records.
     */
    struct WindowSegment {
        // MEMBERS

        std::size_t DurationSeconds{};
        std::size_t ResolutionSeconds{};

        // METHODS

        std::size_t BucketCount() const { return DurationSeconds / ResolutionSeconds; }

        // OPERATORS

        auto operator<=>(const WindowSegment&) const = default;
    };

    /**
     * @brief One vector coordinate: which records of the window it summarizes and how old they are.
     *
     * Time convention: a window of W seconds anchored at time T holds W one-second records, oldest
     * first. Record k is the midpoint change over the half-open interval (T - (W - k), T - (W - k - 1)].
     * A bucket covering records [FirstRecordOffset, FirstRecordOffset + ResolutionSeconds) therefore
     * covers (T - (W - FirstRecordOffset), T - (W - FirstRecordOffset - ResolutionSeconds)].
     * Consecutive buckets share only their boundary instant, so every record lands in exactly one
     * bucket and nothing after T is ever included.
     */
    struct WindowBucket {
        // MEMBERS

        /**
         * @brief Offset of the bucket's first record from the window's oldest record.
         */
        std::size_t FirstRecordOffset{};

        /**
         * @brief Number of one-second records summed into this bucket.
         */
        std::size_t ResolutionSeconds{};

        /**
         * @brief Seconds between the bucket's temporal midpoint and the prediction anchor T.
         * The newest one-second bucket has a midpoint age of 0.5 seconds.
         */
        double MidpointAgeSeconds{};
    };

    /**
     * @brief Ordered, validated list of window segments, oldest segment first.
     *
     * A uniform-resolution window ("window_seconds": 300, "resolution_seconds": 5) is a layout with
     * one segment, so uniform and mixed-resolution windows share every piece of vector construction.
     * The layout is a value type: two layouts are interchangeable only when their segment lists are
     * identical, and the persisted index identity is derived from that list (see Identity).
     */
    class WindowLayout {
    public:
        // CONSTRUCTOR

        /**
         * @brief An empty layout with no coordinates. Only useful as a placeholder before assignment.
         */
        WindowLayout() = default;

        /**
         * @brief Validates and stores the segments.
         *
         * @param segments Oldest segment first. Each needs positive values and a resolution that divides its duration.
         * @throws std::invalid_argument If the list is empty, a segment is invalid, or the total duration overflows.
         */
        explicit WindowLayout(std::vector<WindowSegment> segments);

        // METHODS

        /**
         * @brief Layout of a uniform-resolution window: one segment covering the whole duration.
         */
        static WindowLayout Uniform(std::size_t durationSeconds, std::size_t resolutionSeconds);

        const std::vector<WindowSegment>& Segments() const { return _segments; }

        /**
         * @brief Sum of the segment durations: the number of one-second records a query needs.
         */
        std::size_t DurationSeconds() const;

        /**
         * @brief Sum of the segment bucket counts: the length of each FAISS vector.
         */
        std::size_t Dimension() const;

        /**
         * @brief Every coordinate in vector order (oldest bucket first).
         */
        std::vector<WindowBucket> Buckets() const;

        /**
         * @brief Distinct bucket resolutions used by the layout, ascending.
         */
        std::vector<std::size_t> Resolutions() const;

        /**
         * @brief True when every bucket has the same resolution, as in every pre-existing uniform window.
         */
        bool HasSingleResolution() const;

        /**
         * @brief Stable text form of the ordered segments for file paths and manifests, e.g. "240x12_40x2_20x1".
         */
        std::string Identity() const;

        /**
         * @brief Human-readable form for the UI and logs, e.g. "300s @ 5s" or "300s = 240s@12s + 40s@2s + 20s@1s".
         */
        std::string Description() const;

        /**
         * @brief The segments as written in index_settings.json: [{"duration_seconds": ..., "resolution_seconds": ...}].
         * Used in experiment logs and index sidecar files so the full layout is always recorded.
         */
        nlohmann::json ToJson() const;

        // OPERATORS

        auto operator<=>(const WindowLayout&) const = default;

    private:
        // MEMBERS

        std::vector<WindowSegment> _segments;
    };

}
