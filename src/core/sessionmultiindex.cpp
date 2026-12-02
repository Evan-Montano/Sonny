// sessionmultiindex.cpp
// Holds the class implementation for SessionMultiIndex.

#include "sessionmultiindex.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <format>
#include <set>
#include <stdexcept>
#include <utility>

namespace Core {

    SessionMultiIndex::SessionMultiIndex(const IndexShape shape, const TrainingCorpus* training, SegmentCache* cache)
        : Shape(shape), Cache(cache), Training(training) {
    }

    std::vector<std::size_t> SessionMultiIndex::SelectSegments(const std::size_t currentSegment, const std::size_t maxSegments, const std::size_t available) {
        const std::size_t count = std::min(maxSegments, available);
        std::vector<std::size_t> segments{};

        if (count > 0) {
            const std::size_t current = std::min(currentSegment, available - 1);

            // Centre the run on the current segment, then slide it back inside the session.
            const std::size_t segmentsBefore = (count - 1) / 2;
            const std::size_t first = std::min(
                current > segmentsBefore ? current - segmentsBefore : std::size_t{0},
                available - count
            );

            for (std::size_t segment = first; segment < first + count; ++segment) {
                segments.push_back(segment);
            }
        }

        return segments;
    }

    void SessionMultiIndex::LoadSegments(const std::span<const std::size_t> segments) {
        std::array<bool, SEGMENT_COUNT> wanted{};

        for (const std::size_t segment : segments) {
            if (segment >= SEGMENT_COUNT) {
                throw std::out_of_range(std::format("Invalid half-hour segment: {}", segment));
            }

            wanted[segment] = true;
        }

        // Release first: holding the outgoing and incoming segments together could exceed the memory
        // the caller budgeted for.
        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            if (wanted[segment] == false) {
                _segments[segment].reset();
            }
        }

        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            if (wanted[segment] == false || _segments[segment] != nullptr || _unavailable[segment]) {
                continue;
            }

            const std::size_t segmentStartSecond = segment * SECONDS_PER_SEGMENT;

            // Must check before constructing: a missing sub-index would otherwise be created empty and saved on destruction.
            if (HalfHourMultiIndex::FilesExist(segmentStartSecond, Shape, Training) == false) {
                Logger::Warning(std::format(
                    "No complete index files for the {} input window in segment {}; that segment is skipped.",
                    Shape.Window.Description(),
                    segment
                ));
                _unavailable[segment] = true;
                continue;
            }

            try {
                if (Cache) _segments[segment] = (*Cache)[{Shape, segment}].lock();
                if (!_segments[segment]) {
                    _segments[segment] = std::make_shared<HalfHourMultiIndex>(segmentStartSecond, Shape, Training);
                    if (Cache) (*Cache)[{Shape, segment}] = _segments[segment];
                }
            }
            catch (const std::bad_alloc&) {
                throw std::runtime_error("Insufficient memory to load indexes. Select fewer configurations or segments.");
            }
            catch (const std::exception &error) {
                Logger::Error(
                    std::format("Failed to load the {} input index for segment {}: {}", Shape.Window.Description(), segment, error.what()),
                    true
                );
                _unavailable[segment] = true;
            }
        }

        UpdateMagnitudeDistanceScales();
    }

    void SessionMultiIndex::UpdateMagnitudeDistanceScales() {
        for (MagnitudeDistanceScales& scales : _magnitudeDistanceScales) {
            scales.clear();
        }

        for (const std::size_t resolutionSeconds : Shape.Window.Resolutions()) {
            std::vector<NormalizationParameters> loadedParameters{};

            for (const std::shared_ptr<HalfHourMultiIndex>& segment : _segments) {
                if (segment != nullptr) {
                    loadedParameters.push_back(segment->GetNormalizationParameters().at(resolutionSeconds));
                }
            }

            const double referenceStdDev = PooledStandardDeviation(loadedParameters);

            for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
                if (_segments[segment] == nullptr) {
                    continue;
                }

                const double segmentStdDev =
                    _segments[segment]->GetNormalizationParameters().at(resolutionSeconds).StandardDeviation;

                _magnitudeDistanceScales[segment][resolutionSeconds] = MagnitudeDistanceScale(segmentStdDev, referenceStdDev);
            }
        }

        // A segment with any unusable resolution cannot be put on the common scale at all.
        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            MagnitudeDistanceScales& scales = _magnitudeDistanceScales[segment];

            const bool allUsable = std::ranges::all_of(scales, [](const auto& entry) { return entry.second > 0.0; });

            if (_segments[segment] != nullptr && allUsable == false) {
                Logger::Warning(std::format(
                    "The {} input magnitude index for segment {} has no usable standard deviation; "
                    "its magnitude matches are left out.",
                    Shape.Window.Description(),
                    segment
                ));
                scales.clear();
            }
        }
    }

    std::size_t SessionMultiIndex::LoadedSegmentCount() const {
        return static_cast<std::size_t>(
            std::count_if(_segments.begin(), _segments.end(), [](const auto &segment) { return segment != nullptr; })
        );
    }

    std::vector<std::size_t> SessionMultiIndex::LoadedSegments() const {
        std::vector<std::size_t> loaded{};

        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            if (_segments[segment] != nullptr) {
                loaded.push_back(segment);
            }
        }

        return loaded;
    }

    HalfHourMultiIndex::MultiQueryResult SessionMultiIndex::Query(
        const std::span<const MLRecord> query,
        const std::size_t maxResults
    ) const {
        // Magnitude and direction candidates never share a collection.
        std::vector<HalfHourIndex::QueryResult> magnitudeCandidates{};
        std::vector<HalfHourIndex::QueryResult> directionCandidates{};

        for (std::size_t segment = 0; segment < SEGMENT_COUNT; ++segment) {
            if (_segments[segment] == nullptr) {
                continue;
            }

            const MagnitudeDistanceScales& magnitudeScales = _magnitudeDistanceScales[segment];

            // Magnitude distances come back already converted to the common scale.
            HalfHourMultiIndex::MultiQueryResult segmentResults = _segments[segment]->Query(query, maxResults, magnitudeScales);

            if (magnitudeScales.empty() == false) {
                magnitudeCandidates.insert(
                    magnitudeCandidates.end(),
                    segmentResults.MagnitudeResults.begin(),
                    segmentResults.MagnitudeResults.end()
                );
            }

            // Every segment uses the same direction-coordinate weights for a given input window,
            // so direction distances are directly comparable across segments.
            directionCandidates.insert(
                directionCandidates.end(),
                segmentResults.DirectionResults.begin(),
                segmentResults.DirectionResults.end()
            );
        }

        return HalfHourMultiIndex::MultiQueryResult{
            .MagnitudeResults = SelectNearest(std::move(magnitudeCandidates), maxResults),
            .DirectionResults = SelectNearest(std::move(directionCandidates), maxResults)
        };
    }

    std::vector<HalfHourIndex::QueryResult> SessionMultiIndex::SelectNearest(
        std::vector<HalfHourIndex::QueryResult> candidates,
        const std::size_t maxResults
    ) {
        // A NaN distance has no place in an ordering and could never become a match anyway.
        std::erase_if(candidates, [](const HalfHourIndex::QueryResult &candidate) {
            return std::isfinite(candidate.Distance) == false;
        });

        // "yyyymmdd" compares in date order, so the larger trading day is the newer one.
        std::sort(
            candidates.begin(),
            candidates.end(),
            [](const HalfHourIndex::QueryResult &left, const HalfHourIndex::QueryResult &right) {
                if (left.Distance != right.Distance) return left.Distance < right.Distance;
                if (left.TradingDayId != right.TradingDayId) return left.TradingDayId > right.TradingDayId;
                return left.RecordIndex < right.RecordIndex;
            }
        );

        std::vector<HalfHourIndex::QueryResult> selected{};
        selected.reserve(std::min(maxResults, candidates.size()));

        // Candidates are nearest first, so the first sighting of a window carries its smallest distance.
        std::set<std::pair<std::array<char, 8>, uint32_t>> seenWindows{};

        for (const HalfHourIndex::QueryResult &candidate : candidates) {
            if (selected.size() >= maxResults) {
                break;
            }

            if (seenWindows.emplace(candidate.TradingDayId, candidate.RecordIndex).second) {
                selected.push_back(candidate);
            }
        }

        return selected;
    }

    double SessionMultiIndex::PooledStandardDeviation(const std::span<const NormalizationParameters> parameters) {
        double sampleCount = 0.0;
        double sum = 0.0;
        double sumOfSquares = 0.0;

        for (const NormalizationParameters &segment : parameters) {
            const double count = static_cast<double>(segment.SampleCount);

            sampleCount += count;
            sum += count * segment.Mean;
            sumOfSquares += count * (
                segment.StandardDeviation * segment.StandardDeviation +
                segment.Mean * segment.Mean
            );
        }

        double result = 0.0;

        if (sampleCount > 0.0) {
            const double mean = sum / sampleCount;

            // Rounding can leave a tiny negative variance when every segment is identical.
            result = std::sqrt(std::max(sumOfSquares / sampleCount - mean * mean, 0.0));
        }

        return result;
    }

    double SessionMultiIndex::MagnitudeDistanceScale(const double segmentStdDev, const double referenceStdDev) {
        double scale = 0.0;

        if (segmentStdDev > 0.0 && referenceStdDev > 0.0) {
            const double ratio = segmentStdDev / referenceStdDev;
            scale = ratio * ratio;
        }

        return scale;
    }

}
