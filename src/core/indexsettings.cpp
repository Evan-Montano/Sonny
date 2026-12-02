#include "indexsettings.hpp"
#include "sessionmultiindex.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <set>

namespace Core {
    namespace {
        using Json = nlohmann::json;
        void Fields(const Json& object, std::initializer_list<std::string_view> required,
                    std::initializer_list<std::string_view> optional = {}) {
            if (!object.is_object())
                throw std::invalid_argument("expected an object");
            for (auto key : required)
                if (!object.contains(key))
                    throw std::invalid_argument("missing " + std::string(key));
            for (const auto& [key, value] : object.items())
                if (std::ranges::find(required, key) == required.end() &&
                    std::ranges::find(optional, key) == optional.end())
                    throw std::invalid_argument("unknown field " + key);
        }

        std::string String(const Json& object, std::string_view key) {
            const auto& value = object.at(key);
            if (!value.is_string())
                throw std::invalid_argument(std::string(key) + " must be a string");
            return value.get<std::string>();
        }

        std::string Date(const Json& value, std::string_view field) {
            try {
                const auto date = value.get<std::string>();
                SessionOpen(date);
                return date;
            } catch (const std::exception&) {
                throw std::invalid_argument(std::string(field) + " requires a calendar date YYYY-MM-DD");
            }
        }

        std::size_t Positive(const Json& value, std::string_view key) {
            if (!value.is_number_unsigned() || value == 0 || value > std::numeric_limits<int>::max())
                throw std::invalid_argument(std::string(key) + " requires a positive integer within index range");
            return value.get<std::size_t>();
        }

        std::vector<std::size_t> List(const Json& object, std::string_view key) {
            const auto& values = object.at(key);
            if (!values.is_array() || values.empty())
                throw std::invalid_argument(std::string(key) + " requires a nonempty array");
            std::vector<std::size_t> result;
            std::set<std::size_t> seen;
            for (const auto& item : values) {
                auto value = Positive(item, key);
                if (!seen.insert(value).second)
                    throw std::invalid_argument(std::string(key) + " contains a duplicate");
                result.push_back(value);
            }
            return result;
        }

        double Number(const Json& object, std::string_view key) {
            const auto& value = object.at(key);
            if (!value.is_number() || !std::isfinite(value.get<double>()) || value <= 0)
                throw std::invalid_argument(std::string(key) + " requires a finite positive number");
            return value.get<double>();
        }

        IndexDefinition ParseIndex(const Json& item) {
            Fields(item,
                   {"name", "window_seconds", "resolution_seconds", "half_hour_segments", "horizons", "match_caps",
                    "magnitude_distance_epsilon", "magnitude_distance_power", "temporal_weighting"},
                   {"query_results"});
            IndexDefinition index{};
            index.Name = String(item, "name");
            if (index.Name.find_first_not_of(" \t\r\n") == std::string::npos)
                throw std::invalid_argument("name is blank");
            index.Horizons = List(item, "horizons");
            index.MatchCaps = List(item, "match_caps");
            auto cap = std::ranges::max(index.MatchCaps);
            index.QueryResults =
                item.contains("query_results") ? Positive(item.at("query_results"), "query_results") : cap;
            if (index.QueryResults < cap)
                throw std::invalid_argument("query_results must cover all match_caps");
            index.MagnitudeDistanceEpsilon = Number(item, "magnitude_distance_epsilon");
            index.MagnitudeDistancePower = Number(item, "magnitude_distance_power");
            // Bound both squared weights and the squared sum used by Kish effective sample size.
            const double largest = std::pow(index.MagnitudeDistanceEpsilon, -index.MagnitudeDistancePower) * cap;
            const double smallest = std::pow(index.MagnitudeDistanceEpsilon + std::numeric_limits<float>::max(),
                                             -index.MagnitudeDistancePower);
            if (!std::isfinite(largest * largest) || smallest * smallest == 0)
                throw std::invalid_argument(
                    "magnitude_distance_epsilon and magnitude_distance_power exceed the numeric range for weights");
            index.Segments = Positive(item.at("half_hour_segments"), "half_hour_segments");
            if (index.Segments > SessionMultiIndex::SEGMENT_COUNT)
                throw std::invalid_argument("half_hour_segments exceeds session length");
            auto& shape = index.Shape;
            shape.WindowSeconds = Positive(item.at("window_seconds"), "window_seconds");
            shape.BucketSeconds = Positive(item.at("resolution_seconds"), "resolution_seconds");
            shape.FutureSeconds = std::ranges::max(index.Horizons);
            if (shape.WindowSeconds % shape.BucketSeconds)
                throw std::invalid_argument("resolution_seconds must divide window_seconds");
            if (shape.WindowSeconds + shape.FutureSeconds > Runtime::SESSION_SECONDS)
                throw std::invalid_argument("window_seconds plus longest horizon must fit in a market session");
            if (index.Segments > shape.SegmentCount())
                throw std::invalid_argument("half_hour_segments exceeds segments with eligible historical anchors");
            const auto& weights = item.at("temporal_weighting");
            if (!weights.is_object() || !weights.contains("type"))
                throw std::invalid_argument("missing temporal_weighting.type");
            auto type = String(weights, "type");
            if (type == "none") {
                Fields(weights, {"type"});
                shape.AverageWeight = 1;
            } else if (type == "exponential") {
                Fields(weights, {"type", "half_life_seconds"}, {"average_weight"});
                shape.HalfLifeSeconds = Number(weights, "half_life_seconds");
                shape.AverageWeight = weights.contains("average_weight") ? Number(weights, "average_weight") : 1;
                if (shape.AverageWeight * shape.Dimension() * 4 > std::numeric_limits<float>::max() ||
                    shape.AverageWeight < std::numeric_limits<float>::min())
                    throw std::invalid_argument("average_weight outside FAISS distance range");
            } else
                throw std::invalid_argument("unsupported temporal_weighting.type");
            return index;
        }
    }

    Common::DateTime SessionOpen(const std::string& date) {
        if (date.size() != 10)
            throw std::invalid_argument("Expected date YYYY-MM-DD");
        Common::DateTime open(std::stoi(date.substr(0, 4)), std::stoi(date.substr(5, 2)), std::stoi(date.substr(8, 2)),
                              9, 30, 0, Common::TimeZone::NewYork);
        if (open.ToString_Date() != date)
            throw std::invalid_argument("Invalid date: " + date);
        return open;
    }

    std::string IndexShape::Identity() const {
        return std::format("w{}-r{}-hl{}-avg{}-future{}", WindowSeconds, BucketSeconds, HalfLifeSeconds, AverageWeight,
                           FutureSeconds);
    }

    ExperimentSettings ExperimentSettings::Read(const std::filesystem::path& path) {
        std::ifstream file(path);
        if (!file)
            throw std::runtime_error("Cannot read " + path.string());
        try {
            ExperimentSettings result{};
            auto& json = result.Snapshot;
            std::vector<std::set<std::string>> keys;
            json = Json::parse(file, [&](int, Json::parse_event_t event, Json& value) {
                if (event == Json::parse_event_t::object_start)
                    keys.emplace_back();
                if (event == Json::parse_event_t::object_end)
                    keys.pop_back();
                if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                    throw std::invalid_argument("duplicate field " + value.dump());
                return true;
            });
            Fields(json, {"mode", "indexes", "training_from", "training_before", "dates", "prediction_interval_seconds",
                          "flat_move_epsilon", "max_carried_forward_seconds"});
            if (json.at("mode") != "single" && json.at("mode") != "multi")
                throw std::invalid_argument("mode must be single or multi");
            result.Multi = json.at("mode") == "multi";
            result.Interval = Positive(json.at("prediction_interval_seconds"), "prediction_interval_seconds");
            const auto& gap = json.at("max_carried_forward_seconds");
            if (!gap.is_number_unsigned() || gap > std::numeric_limits<int>::max())
                throw std::invalid_argument(
                    "max_carried_forward_seconds requires a nonnegative integer within session clock range");
            result.MaxCarriedSeconds = gap.get<std::int64_t>();
            result.FlatEpsilon = Number(json, "flat_move_epsilon");
            result.Cutoff = Date(json.at("training_before"), "training_before");
            result.TrainingFrom = Date(json.at("training_from"), "training_from");
            if (result.TrainingFrom >= result.Cutoff)
                throw std::invalid_argument("training_from must precede training_before");
            if (!json.at("dates").is_array())
                throw std::invalid_argument("dates must be an array");
            for (const auto& date : json.at("dates"))
                result.Dates.push_back(Date(date, "dates"));
            std::ranges::sort(result.Dates);
            for (const auto& date : result.Dates)
                if (!SessionOpen(date).IsWeekday() || date < result.Cutoff)
                    throw std::invalid_argument("invalid or overlapping dates entry " + date);
            if (std::ranges::adjacent_find(result.Dates) != result.Dates.end())
                throw std::invalid_argument("duplicate dates entry");
            if (!json.at("indexes").is_array() || json.at("indexes").empty())
                throw std::invalid_argument("indexes requires a nonempty array");
            std::set<std::string> names;
            for (const auto& item : json.at("indexes")) {
                try {
                    auto index = ParseIndex(item);
                    if (!names.insert(index.Name).second)
                        throw std::invalid_argument("duplicate name " + index.Name);
                    result.Indexes.push_back(std::move(index));
                } catch (const std::exception& error) {
                    throw std::invalid_argument(std::format(
                        "indexes[{}] {}: {}", result.Indexes.size(),
                        item.is_object() && item.contains("name") ? item.at("name").dump() : "", error.what()));
                }
            }
            return result;
        } catch (const std::exception& error) {
            throw std::invalid_argument(path.string() + ": " + error.what());
        }
    }
}
