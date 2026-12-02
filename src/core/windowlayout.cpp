// windowlayout.cpp
// Implementation of the input-window segment layout.

#include "windowlayout.hpp"

#include <algorithm>
#include <format>
#include <limits>
#include <stdexcept>

namespace Core {

    WindowLayout::WindowLayout(std::vector<WindowSegment> segments) : _segments(std::move(segments)) {
        if (_segments.empty()) {
            throw std::invalid_argument("A window layout requires at least one segment.");
        }

        std::size_t totalDurationSeconds = 0;

        for (std::size_t position = 0; position < _segments.size(); ++position) {
            const WindowSegment& segment = _segments[position];

            if (segment.DurationSeconds == 0 || segment.ResolutionSeconds == 0) {
                throw std::invalid_argument(
                    std::format("Window segment {} needs a positive duration and resolution.", position)
                );
            }

            if (segment.DurationSeconds % segment.ResolutionSeconds != 0) {
                throw std::invalid_argument(std::format(
                    "Window segment {}: resolution {}s does not divide duration {}s.",
                    position, segment.ResolutionSeconds, segment.DurationSeconds
                ));
            }

            const std::size_t remainingCapacity = std::numeric_limits<std::size_t>::max() - totalDurationSeconds;
            if (segment.DurationSeconds > remainingCapacity) {
                throw std::invalid_argument("Window segment durations overflow when added together.");
            }

            totalDurationSeconds += segment.DurationSeconds;
        }
    }

    WindowLayout WindowLayout::Uniform(const std::size_t durationSeconds, const std::size_t resolutionSeconds) {
        return WindowLayout({WindowSegment{.DurationSeconds = durationSeconds, .ResolutionSeconds = resolutionSeconds}});
    }

    std::size_t WindowLayout::DurationSeconds() const {
        std::size_t totalSeconds = 0;

        for (const WindowSegment& segment : _segments) {
            totalSeconds += segment.DurationSeconds;
        }

        return totalSeconds;
    }

    std::size_t WindowLayout::Dimension() const {
        std::size_t totalBuckets = 0;

        for (const WindowSegment& segment : _segments) {
            totalBuckets += segment.BucketCount();
        }

        return totalBuckets;
    }

    std::vector<WindowBucket> WindowLayout::Buckets() const {
        const double windowDurationSeconds = static_cast<double>(DurationSeconds());

        std::vector<WindowBucket> buckets;
        buckets.reserve(Dimension());

        std::size_t segmentFirstRecordOffset = 0;

        for (const WindowSegment& segment : _segments) {
            for (std::size_t bucketInSegment = 0; bucketInSegment < segment.BucketCount(); ++bucketInSegment) {
                const std::size_t firstRecordOffset = segmentFirstRecordOffset + bucketInSegment * segment.ResolutionSeconds;

                // The bucket spans ages (W - offset) down to (W - offset - resolution); its midpoint is halfway.
                const double oldestAgeSeconds = windowDurationSeconds - static_cast<double>(firstRecordOffset);
                const double halfResolutionSeconds = static_cast<double>(segment.ResolutionSeconds) / 2.0;

                buckets.push_back(WindowBucket{
                    .FirstRecordOffset = firstRecordOffset,
                    .ResolutionSeconds = segment.ResolutionSeconds,
                    .MidpointAgeSeconds = oldestAgeSeconds - halfResolutionSeconds
                });
            }

            segmentFirstRecordOffset += segment.DurationSeconds;
        }

        return buckets;
    }

    std::vector<std::size_t> WindowLayout::Resolutions() const {
        std::vector<std::size_t> resolutions;

        for (const WindowSegment& segment : _segments) {
            resolutions.push_back(segment.ResolutionSeconds);
        }

        std::ranges::sort(resolutions);
        const auto duplicates = std::ranges::unique(resolutions);
        resolutions.erase(duplicates.begin(), duplicates.end());

        return resolutions;
    }

    bool WindowLayout::HasSingleResolution() const {
        return Resolutions().size() == 1;
    }

    std::string WindowLayout::Identity() const {
        std::string identity;

        for (const WindowSegment& segment : _segments) {
            if (identity.empty() == false) {
                identity += "_";
            }

            identity += std::format("{}x{}", segment.DurationSeconds, segment.ResolutionSeconds);
        }

        return identity;
    }

    std::string WindowLayout::Description() const {
        if (_segments.size() == 1) {
            return std::format("{}s @ {}s", _segments.front().DurationSeconds, _segments.front().ResolutionSeconds);
        }

        std::string parts;

        for (const WindowSegment& segment : _segments) {
            if (parts.empty() == false) {
                parts += " + ";
            }

            parts += std::format("{}s@{}s", segment.DurationSeconds, segment.ResolutionSeconds);
        }

        return std::format("{}s = {}", DurationSeconds(), parts);
    }

    nlohmann::json WindowLayout::ToJson() const {
        nlohmann::json segments = nlohmann::json::array();

        for (const WindowSegment& segment : _segments) {
            segments.push_back({
                {"duration_seconds", segment.DurationSeconds},
                {"resolution_seconds", segment.ResolutionSeconds}
            });
        }

        return segments;
    }

}
