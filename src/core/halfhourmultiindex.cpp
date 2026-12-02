// halfhourmultiindex.cpp
// Builds and queries the magnitude and direction indexes of one half-hour.

#include "halfhourmultiindex.hpp"
#include "common/logger.hpp"
#include "core/windowfeatures.hpp"

#include <format>
#include <stdexcept>

namespace Core {

    // =================================== //
    // HalfHourIndex_Magnitude Implementation
    // =================================== //

    HalfHourMultiIndex::HalfHourIndex_Magnitude::HalfHourIndex_Magnitude(
        const std::size_t &numOfSeconds,
        IndexShape shape, const TrainingCorpus* training
    ) : HalfHourIndex(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training) {
    }

    const MagnitudeNormalization& HalfHourMultiIndex::HalfHourIndex_Magnitude::GetNormalizationParameters() const {
        return _magnitudeNormalization;
    }

    void HalfHourMultiIndex::HalfHourIndex_Magnitude::AddWindows(
        const HistoricalWindowDisplacements& windows,
        const std::filesystem::path& recordFilePath,
        const std::size_t firstRecordIndex
    ) {
        if (_hasNormalizationParameters == false) {
            throw std::logic_error("Cannot add vectors before normalization parameters are set.");
        }

        const std::vector<WindowBucket> buckets = Shape.Window.Buckets();
        const std::vector<NormalizationParameters> coordinateParameters =
            CoordinateNormalization(buckets, _magnitudeNormalization);

        const std::size_t dimension = buckets.size();
        std::vector<float> windowDisplacements(dimension);

        std::vector<float> vectors;
        vectors.reserve(windows.WindowCount() * dimension);

        for (std::size_t window = 0; window < windows.WindowCount(); ++window) {
            windows.CopyWindowDisplacements(window, windowDisplacements);
            AppendMagnitudeCoordinates(windowDisplacements, coordinateParameters, vectors);
        }

        AddConsecutiveWindows(vectors, windows.WindowCount(), recordFilePath, firstRecordIndex);

        Logger::Info(std::format(
            "Added {} vectors. Magnitude index now contains {} vectors",
            windows.WindowCount(),
            _index.ntotal
        ), true);
    }

    std::vector<float> HalfHourMultiIndex::HalfHourIndex_Magnitude::QueryVector(const std::span<const float> displacements) const {
        if (_hasNormalizationParameters == false) {
            throw std::logic_error("Cannot normalize a query without loaded normalization parameters.");
        }

        const std::vector<WindowBucket> buckets = Shape.Window.Buckets();
        const std::vector<NormalizationParameters> coordinateParameters =
            CoordinateNormalization(buckets, _magnitudeNormalization);

        std::vector<float> queryVector;
        queryVector.reserve(buckets.size());
        AppendMagnitudeCoordinates(displacements, coordinateParameters, queryVector);

        return queryVector;
    }

    void HalfHourMultiIndex::HalfHourIndex_Magnitude::RescaleDistances(
        std::vector<QueryResult>& results,
        const std::span<const float> queryVector,
        const MagnitudeDistanceScales& scales
    ) const {
        if (scales.empty()) {
            return;
        }

        if (Shape.Window.HasSingleResolution()) {
            const double scale = scales.at(Shape.Window.Resolutions().front());

            for (QueryResult& result : results) {
                result.Distance = static_cast<float>(static_cast<double>(result.Distance) * scale);
            }

            return;
        }

        const std::vector<WindowBucket> buckets = Shape.Window.Buckets();

        std::vector<double> coordinateScales;
        coordinateScales.reserve(buckets.size());
        for (const WindowBucket& bucket : buckets) {
            coordinateScales.push_back(scales.at(bucket.ResolutionSeconds));
        }

        for (QueryResult& result : results) {
            const std::span<const float> storedVector = StoredVector(result.VectorId);

            double rescaledSquaredDistance = 0.0;
            for (std::size_t coordinate = 0; coordinate < storedVector.size(); ++coordinate) {
                const double difference =
                    static_cast<double>(queryVector[coordinate]) - static_cast<double>(storedVector[coordinate]);
                rescaledSquaredDistance += coordinateScales[coordinate] * difference * difference;
            }

            result.Distance = static_cast<float>(rescaledSquaredDistance);
        }
    }

    // =================================== //
    // HalfHourIndex_Direction Implementation
    // =================================== //

    HalfHourMultiIndex::HalfHourIndex_Direction::HalfHourIndex_Direction(
        const std::size_t &numOfSeconds,
        IndexShape shape, const TrainingCorpus* training
    ) : HalfHourIndex(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training),
        _coordinateScales(DirectionCoordinateScales(shape.Window, shape.HalfLifeSeconds, shape.AverageWeight)) {
    }

    void HalfHourMultiIndex::HalfHourIndex_Direction::AddWindows(
        const HistoricalWindowDisplacements& windows,
        const std::filesystem::path& recordFilePath,
        const std::size_t firstRecordIndex
    ) {
        const std::size_t dimension = _coordinateScales.size();
        std::vector<float> windowDisplacements(dimension);

        std::vector<float> vectors;
        vectors.reserve(windows.WindowCount() * dimension);

        for (std::size_t window = 0; window < windows.WindowCount(); ++window) {
            windows.CopyWindowDisplacements(window, windowDisplacements);
            AppendDirectionCoordinates(windowDisplacements, _coordinateScales, vectors);
        }

        AddConsecutiveWindows(vectors, windows.WindowCount(), recordFilePath, firstRecordIndex);

        Logger::Info(std::format(
            "Added {} vectors. Direction index now contains {} vectors",
            windows.WindowCount(),
            _index.ntotal
        ), true);
    }

    std::vector<float> HalfHourMultiIndex::HalfHourIndex_Direction::QueryVector(const std::span<const float> displacements) const {
        std::vector<float> queryVector;
        queryVector.reserve(displacements.size());
        AppendDirectionCoordinates(displacements, _coordinateScales, queryVector);

        return queryVector;
    }

    // =================================== //
    // HalfHourMultiIndex Implementation
    // =================================== //

    HalfHourMultiIndex::HalfHourMultiIndex(
        const std::size_t &numOfSeconds,
        const IndexShape shape, const TrainingCorpus* training)
        : _index_magnitude(numOfSeconds, shape, training),
          _index_direction(numOfSeconds, shape, training),
          Shape(shape) {
    }

    void HalfHourMultiIndex::SetNormalizationParameters(const MagnitudeNormalization& normalization) {
        // Direction coordinates are signs, so only the magnitude sub-index is normalized.
        _index_magnitude.SetNormalizationParameters(normalization);
    }

    const MagnitudeNormalization& HalfHourMultiIndex::GetNormalizationParameters() const {
        return _index_magnitude.GetNormalizationParameters();
    }

    void HalfHourMultiIndex::AddVectorsToIndex(
        const std::span<const Core::MLRecord> records,
        const std::filesystem::path &recFilePath,
        const std::size_t recordOffset
    ) {
        if (records.size() < Shape.WindowSeconds()) {
            Logger::Warning(
                std::format("Not enough records to create a vector: {} records provided", records.size()),
                true
            );
            return;
        }

        // Computed once and shared: both features come from the same bucket displacements.
        const HistoricalWindowDisplacements windows(Shape.Window, records);

        _index_magnitude.AddWindows(windows, recFilePath, recordOffset);
        _index_direction.AddWindows(windows, recFilePath, recordOffset);
    }

    bool HalfHourMultiIndex::FilesExist(const std::size_t numOfSeconds, const IndexShape shape, const TrainingCorpus* training) {
        return HalfHourIndex::FilesExist(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training) &&
            HalfHourIndex::FilesExist(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training);
    }

    void HalfHourMultiIndex::DeleteFiles(const std::size_t numOfSeconds, const IndexShape shape, const TrainingCorpus* training) {
        HalfHourIndex::DeleteFiles(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training);
        HalfHourIndex::DeleteFiles(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training);
    }

    HalfHourMultiIndex::MultiQueryResult HalfHourMultiIndex::Query(
        const std::span<const MLRecord> query,
        const std::size_t maxResults,
        const MagnitudeDistanceScales& magnitudeScales
    ) const {
        if (query.size() != Shape.WindowSeconds()) {
            throw std::invalid_argument("Wrong query duration");
        }

        const std::vector<float> displacements = WindowDisplacements(Shape.Window, query);

        const std::vector<float> magnitudeQuery = _index_magnitude.QueryVector(displacements);
        const std::vector<float> directionQuery = _index_direction.QueryVector(displacements);

        MultiQueryResult results{
            .MagnitudeResults = _index_magnitude.Query(magnitudeQuery, maxResults),
            .DirectionResults = _index_direction.Query(directionQuery, maxResults)
        };

        _index_magnitude.RescaleDistances(results.MagnitudeResults, magnitudeQuery, magnitudeScales);

        return results;
    }

}
