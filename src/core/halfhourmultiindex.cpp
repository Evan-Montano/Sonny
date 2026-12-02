// halfhourmultiindex.cpp
// Holds the class implementation for HalfHourMultiIndex and other definitions.

#include "halfhourmultiindex.hpp"
#include "common/logger.hpp"
#include "core/halfhourindex.hpp"
#include "core/structures.hpp"
#include "core/transformer.hpp"
#include <cstdlib>
#include <cmath>
#include <format>
#include <span>
#include <stdexcept>

namespace Core {

    namespace {

        void ApplyDirectionTemporalWeights(
            const std::span<float> vectors,
            const IndexShape shape
        ) {
            const auto vectorSize = shape.Dimension();
            if (!vectorSize || vectors.size() % vectorSize)
                throw std::invalid_argument("Invalid direction vector dimension");
            if (shape.HalfLifeSeconds == 0) return;

            std::vector<double> weights(vectorSize);
            double total = 0;
            for (std::size_t i = 0; i < vectorSize; ++i) {
                const double age = (vectorSize - 1 - i) * shape.BucketSeconds;
                total += weights[i] = std::exp2(-age / shape.HalfLifeSeconds);
            }
            std::vector<float> positionScales;
            positionScales.reserve(vectorSize);
            for (double weight : weights)
                positionScales.push_back(std::sqrt(weight / total * vectorSize * shape.AverageWeight));

            for (std::size_t position = 0; position < vectors.size(); ++position) {
                vectors[position] *= positionScales[position % vectorSize];
            }
        }

    }

    // =================================== //
    // HalfHourIndex_Magnitude Implementation
    // =================================== //

    HalfHourMultiIndex::HalfHourIndex_Magnitude::HalfHourIndex_Magnitude(
        const std::size_t &numOfSeconds,
        IndexShape shape, const TrainingCorpus* training
    ) : HalfHourIndex(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training) {
    }

    bool HalfHourMultiIndex::HalfHourIndex_Magnitude::HasNormalizationParameters() {
        return this->_hasNormalizationParameters;
    }

    const NormalizationParameters &HalfHourMultiIndex::HalfHourIndex_Magnitude::GetNormalizationParameters() const {
        return this->_normalizationParameters;
    }

    void HalfHourMultiIndex::HalfHourIndex_Magnitude::AddVectorsToIndex(
        const std::span<const Core::MLRecord> &segment,
        const std::filesystem::path &recFilePath,
        const std::size_t recordOffset
    ) {
        if (this->_hasNormalizationParameters == false) {
            throw std::logic_error(
                "Cannot add vectors before normalization parameters are set."
            );
        }

        // IMPORTANT: Before we can add the vector(s) to this index, the data has to be
        // the absolute magnitude AND normalized.
        const auto width = Shape.BucketSeconds;
        auto normalizedSegment = BucketDisplacements(segment, width);

        for (Core::MLRecord &rec : normalizedSegment) {
            rec.MidDelta = std::abs(rec.MidDelta);
        }

        NormalizeRecordsVector(normalizedSegment, this->_normalizationParameters);

        // Num vectors should typically resolve to 1800, except for the final half-hour.
        const std::size_t numVectors = segment.size() - Shape.WindowSeconds + 1;

        // Each vector we're passing in contains _dimension * numVectors floats.
        // Basically it's a contiguous vector containing many vectors of _dimension size.
        std::vector<float> vectors{};
        vectors.reserve(numVectors * static_cast<std::size_t>(this->_dimension));

        DetachLocations();
        const std::array<char, 8> tradingDay = ToShortLocationArray(recFilePath);

        for (std::size_t offset = 0; offset < numVectors; ++offset) {
            for (std::size_t windowIndex = 0; windowIndex < Shape.WindowSeconds; windowIndex += width) {
                const MLRecord &record = normalizedSegment[offset + windowIndex];

                // MAGNITUDE SPECIFIC CODE
                // As we parse the incoming historical span, we only care about the absolute
                // magnitude of the quote delta between records. So this index is just tracking
                // absolute magnitudes in changes throughout an order book stream.
                vectors.push_back(record.MidDelta);
            }

            WindowLocation location{};
            location.RecordIndex = static_cast<uint32_t>(recordOffset + offset);
            location.TradingDay = tradingDay;

            this->_windowLocations->push_back(location);
        }

        // Add all generated vectors to FAISS in one operation.
        this->_index.add(
            static_cast<faiss::idx_t>(numVectors),
            vectors.data()
        );

        this->Updated = true;

        Logger::Info(
            std::format(
                "Added {} vectors. Magnitude index now contains {} vectors",
                numVectors,
                this->_index.ntotal
            ),
            true
        );
    }

    // =================================== //
    // HalfHourIndex_Direction Implementation
    // =================================== //

    HalfHourMultiIndex::HalfHourIndex_Direction::HalfHourIndex_Direction(
        const std::size_t &numOfSeconds,
        IndexShape shape, const TrainingCorpus* training
    ) : HalfHourIndex(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training) {
    }

    void HalfHourMultiIndex::HalfHourIndex_Direction::AddVectorsToIndex(
        const std::span<const Core::MLRecord> &segment,
        const std::filesystem::path &recFilePath,
        const std::size_t recordOffset
    ) {
        DetachLocations();
        const std::array<char, 8> tradingDay = ToShortLocationArray(recFilePath);

        const std::size_t numVectors = segment.size() - Shape.WindowSeconds + 1;

        // Each vector contains _dimension floats.
        std::vector<float> vectors{};
        vectors.reserve(numVectors * static_cast<std::size_t>(this->_dimension));

        const auto width = Shape.BucketSeconds;
        const auto buckets = BucketDisplacements(segment, width);
        for (std::size_t offset = 0; offset < numVectors; ++offset) {
            for (std::size_t windowIndex = 0; windowIndex < Shape.WindowSeconds; windowIndex += width) {
                const MLRecord &record = buckets[offset + windowIndex];

                // DIRECTION SPECIFIC
                // As we parse the incoming historical span, we only care about the actual direction that the
                // quote delta moved, either positive, negative, or zero(no change)
                float direction = 0.0F;

                if (record.MidDelta > 0.0F) {
                    direction = 1.0F;
                }
                else if (record.MidDelta < 0.0F) {
                    direction = -1.0F;
                }

                vectors.push_back(direction);
            }

            WindowLocation location{};
            location.RecordIndex = static_cast<uint32_t>(recordOffset + offset);
            location.TradingDay = tradingDay;

            this->_windowLocations->push_back(location);
        }

        ApplyDirectionTemporalWeights(vectors, Shape);

        // Add all generated vectors to FAISS in one operation.
        this->_index.add(
            static_cast<faiss::idx_t>(numVectors),
            vectors.data()
        );

        this->Updated = true;

        Logger::Info(
            std::format(
                "Added {} vectors. Direction index now contains {} vectors",
                numVectors,
                this->_index.ntotal
            ),
            true
        );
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

    void HalfHourMultiIndex::SetNormalizationParameters(const NormalizationParameters &parameters) {
        this->_index_magnitude.SetNormalizationParameters(parameters);
        // The direction index does not contain normalization parameters due to the nature of the data.
    }

    const NormalizationParameters &HalfHourMultiIndex::GetNormalizationParameters() const {
        return this->_index_magnitude.GetNormalizationParameters();
    }

    void HalfHourMultiIndex::AddVectorsToIndex(
        const std::span<const Core::MLRecord> &segment,
        const std::filesystem::path &recFilePath,
        const std::size_t recordOffset
    ) {
        if (segment.size() >= Shape.WindowSeconds) {
            this->_index_magnitude.AddVectorsToIndex(segment, recFilePath, recordOffset);
            this->_index_direction.AddVectorsToIndex(segment, recFilePath, recordOffset);
        }
        else {
            Logger::Warning(
                std::format(
                    "Not enough records to create a vector: {} records provided",
                    segment.size()
                ),
                true
            );
        }
    }



    bool HalfHourMultiIndex::FilesExist(const std::size_t numOfSeconds, const IndexShape shape, const TrainingCorpus* training) {
        return HalfHourIndex::FilesExist(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training) &&
            HalfHourIndex::FilesExist(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training);
    }

    void HalfHourMultiIndex::DeleteFiles(const std::size_t numOfSeconds, const IndexShape shape, const TrainingCorpus* training) {
        HalfHourIndex::DeleteFiles(numOfSeconds, shape, HalfHourIndex::INX_TYPE_MAGNITUDE, training);
        HalfHourIndex::DeleteFiles(numOfSeconds, shape, HalfHourIndex::INX_TYPE_DIRECTION, training);
    }

    HalfHourMultiIndex::MultiQueryResult HalfHourMultiIndex::Query(std::span<const MLRecord> query, std::size_t maxResults) const {
        MultiQueryResult res{};
        MultiQuery multiQuery = this->CreateMultiQuery(query);

        res.MagnitudeResults = this->_index_magnitude.Query(multiQuery.MagnitudeQuery, maxResults);

        ApplyDirectionTemporalWeights(multiQuery.DirectionQuery, Shape);
        res.DirectionResults = this->_index_direction.Query(multiQuery.DirectionQuery, maxResults);

        return res;
    }

    HalfHourMultiIndex::MultiQuery HalfHourMultiIndex::CreateMultiQuery(std::span<const MLRecord> records) const {
        MultiQuery res{};
        std::vector<MLRecord> magnitudeQuery{};
        magnitudeQuery.reserve(records.size());

        if (records.size() != Shape.WindowSeconds) throw std::invalid_argument("Wrong query duration");
        const auto width = Shape.BucketSeconds;
        const auto buckets = BucketDisplacements(records, width);
        for (std::size_t i = 0; i < buckets.size(); i += width) {
            const auto rec = buckets[i];
            float direction = 0.0F;
            if (rec.MidDelta > 0.0F) {
                direction = 1.0F;
            }
            else if (rec.MidDelta < 0.0F) {
                direction = -1.0F;
            }

            res.DirectionQuery.push_back(direction);
            magnitudeQuery.push_back({std::abs(rec.MidDelta)});
        }

        res.MagnitudeQuery = this->_index_magnitude.NormalizeQuery(magnitudeQuery);

        return res;
    }


}
