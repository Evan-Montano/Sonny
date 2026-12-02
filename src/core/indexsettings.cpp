// indexsettings.cpp
// Parsing and validation of index_settings.json.

#include "indexsettings.hpp"

#include <cmath>
#include <format>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <set>
#include <string_view>

namespace Core {

    namespace {

        using Json = nlohmann::json;

        /**
         * @brief Half-hours in the regular session; half_hour_segments can never exceed it.
         */
        constexpr std::size_t HALF_HOURS_PER_SESSION = Runtime::SESSION_SECONDS / Runtime::SECONDS_PER_SEGMENT;

        /**
         * @brief Prefixes a nested field name, e.g. "temporal_weighting" + "type" -> "temporal_weighting.type".
         */
        std::string FieldPath(const std::string_view context, const std::string_view key) {
            if (context.empty()) {
                return std::string(key);
            }

            return std::format("{}.{}", context, key);
        }

        /**
         * @brief Rejects objects that lack a required key or contain a key that is neither required nor optional.
         *
         * Unknown keys are errors rather than being ignored so a typo can never silently fall back to a default.
         */
        void RequireFields(
            const Json& object,
            const std::string_view context,
            const std::initializer_list<std::string_view> required,
            const std::initializer_list<std::string_view> optional = {}
        ) {
            if (object.is_object() == false) {
                throw std::invalid_argument(context.empty() ? "expected an object" : std::format("{} must be an object", context));
            }

            for (const std::string_view key : required) {
                if (object.contains(key) == false) {
                    throw std::invalid_argument("missing " + FieldPath(context, key));
                }
            }

            for (const auto& [key, value] : object.items()) {
                const bool isRequired = std::ranges::find(required, key) != required.end();
                const bool isOptional = std::ranges::find(optional, key) != optional.end();

                if (isRequired == false && isOptional == false) {
                    throw std::invalid_argument("unknown field " + FieldPath(context, key));
                }
            }
        }

        std::string ReadString(const Json& object, const std::string_view key) {
            const Json& value = object.at(key);

            if (value.is_string() == false) {
                throw std::invalid_argument(std::string(key) + " must be a string");
            }

            return value.get<std::string>();
        }

        std::string ReadDate(const Json& value, const std::string_view field) {
            try {
                const std::string date = value.get<std::string>();
                SessionOpen(date);
                return date;
            }
            catch (const std::exception&) {
                throw std::invalid_argument(std::string(field) + " requires a calendar date YYYY-MM-DD");
            }
        }

        /**
         * @brief A positive JSON integer no larger than INT_MAX (FAISS and the session clock use int ranges).
         */
        std::size_t ReadPositiveInteger(const Json& value, const std::string_view field) {
            const bool valid =
                value.is_number_unsigned() &&
                value != 0 &&
                value <= std::numeric_limits<int>::max();

            if (valid == false) {
                throw std::invalid_argument(std::string(field) + " requires a positive integer within index range");
            }

            return value.get<std::size_t>();
        }

        std::vector<std::size_t> ReadDistinctPositiveIntegers(const Json& object, const std::string_view key) {
            const Json& values = object.at(key);

            if (values.is_array() == false || values.empty()) {
                throw std::invalid_argument(std::string(key) + " requires a nonempty array");
            }

            std::vector<std::size_t> result;
            std::set<std::size_t> seen;

            for (const Json& item : values) {
                const std::size_t value = ReadPositiveInteger(item, key);

                if (seen.insert(value).second == false) {
                    throw std::invalid_argument(std::string(key) + " contains a duplicate");
                }

                result.push_back(value);
            }

            return result;
        }

        double ReadPositiveNumber(const Json& object, const std::string_view key, const std::string_view context = {}) {
            const Json& value = object.at(key);
            const bool valid = value.is_number() && std::isfinite(value.get<double>()) && value > 0;

            if (valid == false) {
                throw std::invalid_argument(FieldPath(context, key) + " requires a finite positive number");
            }

            return value.get<double>();
        }

        /**
         * @brief Reads the legacy uniform form: "window_seconds" and "resolution_seconds".
         */
        WindowLayout ParseUniformWindow(const Json& item) {
            for (const std::string_view key : {"window_seconds", "resolution_seconds"}) {
                if (item.contains(key) == false) {
                    throw std::invalid_argument("missing " + std::string(key));
                }
            }

            const std::size_t windowSeconds = ReadPositiveInteger(item.at("window_seconds"), "window_seconds");
            const std::size_t resolutionSeconds = ReadPositiveInteger(item.at("resolution_seconds"), "resolution_seconds");

            if (windowSeconds % resolutionSeconds != 0) {
                throw std::invalid_argument("resolution_seconds must divide window_seconds");
            }

            return WindowLayout::Uniform(windowSeconds, resolutionSeconds);
        }

        /**
         * @brief Reads "window_segments": an ordered array of {duration_seconds, resolution_seconds}, oldest first.
         */
        WindowLayout ParseWindowSegments(const Json& item) {
            const Json& segmentsJson = item.at("window_segments");

            if (segmentsJson.is_array() == false || segmentsJson.empty()) {
                throw std::invalid_argument("window_segments requires a nonempty array");
            }

            std::vector<WindowSegment> segments;
            std::size_t totalDurationSeconds = 0;

            for (std::size_t position = 0; position < segmentsJson.size(); ++position) {
                const Json& segmentJson = segmentsJson[position];
                const std::string field = std::format("window_segments[{}]", position);

                RequireFields(segmentJson, field, {"duration_seconds", "resolution_seconds"});

                const std::size_t durationSeconds =
                    ReadPositiveInteger(segmentJson.at("duration_seconds"), field + ".duration_seconds");
                const std::size_t resolutionSeconds =
                    ReadPositiveInteger(segmentJson.at("resolution_seconds"), field + ".resolution_seconds");

                if (durationSeconds % resolutionSeconds != 0) {
                    throw std::invalid_argument(
                        std::format("{0}.resolution_seconds must divide {0}.duration_seconds", field)
                    );
                }

                // Checking against the session length before adding also rules out integer overflow.
                const std::size_t remainingSessionSeconds = Runtime::SESSION_SECONDS - totalDurationSeconds;
                if (durationSeconds > remainingSessionSeconds) {
                    throw std::invalid_argument("window_segments total duration exceeds a market session");
                }

                totalDurationSeconds += durationSeconds;
                segments.push_back({.DurationSeconds = durationSeconds, .ResolutionSeconds = resolutionSeconds});
            }

            return WindowLayout(std::move(segments));
        }

        /**
         * @brief Exactly one of the two window forms must be present; supplying both would be ambiguous.
         */
        WindowLayout ParseWindowLayout(const Json& item) {
            const bool hasUniformFields = item.contains("window_seconds") || item.contains("resolution_seconds");
            const bool hasWindowSegments = item.contains("window_segments");

            if (hasUniformFields && hasWindowSegments) {
                throw std::invalid_argument(
                    "specify either window_seconds and resolution_seconds or window_segments, not both"
                );
            }

            if (hasWindowSegments) {
                return ParseWindowSegments(item);
            }

            if (hasUniformFields) {
                return ParseUniformWindow(item);
            }

            throw std::invalid_argument("missing window_segments (or window_seconds and resolution_seconds)");
        }

        void ParseTemporalWeighting(const Json& weighting, IndexShape& shape) {
            if (weighting.is_object() == false || weighting.contains("type") == false) {
                throw std::invalid_argument("missing temporal_weighting.type");
            }

            const std::string type = ReadString(weighting, "type");

            if (type == "none") {
                RequireFields(weighting, "temporal_weighting", {"type"});
                shape.HalfLifeSeconds = 0;
                shape.AverageWeight = 1;
                return;
            }

            if (type != "exponential") {
                throw std::invalid_argument("unsupported temporal_weighting.type");
            }

            RequireFields(weighting, "temporal_weighting", {"type", "half_life_seconds"}, {"average_weight"});
            shape.HalfLifeSeconds = ReadPositiveNumber(weighting, "half_life_seconds", "temporal_weighting");
            shape.AverageWeight = weighting.contains("average_weight")
                ? ReadPositiveNumber(weighting, "average_weight", "temporal_weighting")
                : 1.0;

            // A direction coordinate contributes up to (2 * sqrt(weight))^2 = 4 * weight to a squared
            // distance; the whole vector must stay finite in float.
            const double largestSquaredDistance = shape.AverageWeight * static_cast<double>(shape.Dimension()) * 4.0;
            const bool withinFloatRange =
                largestSquaredDistance <= std::numeric_limits<float>::max() &&
                shape.AverageWeight >= std::numeric_limits<float>::min();

            if (withinFloatRange == false) {
                throw std::invalid_argument("average_weight outside FAISS distance range");
            }
        }

        IndexDefinition ParseIndex(const Json& item) {
            RequireFields(
                item,
                "",
                {"name", "half_hour_segments", "horizons", "match_caps",
                 "magnitude_distance_epsilon", "magnitude_distance_power", "temporal_weighting"},
                {"query_results", "window_seconds", "resolution_seconds", "window_segments"}
            );

            IndexDefinition index{};

            index.Name = ReadString(item, "name");
            if (index.Name.find_first_not_of(" \t\r\n") == std::string::npos) {
                throw std::invalid_argument("name is blank");
            }

            index.Horizons = ReadDistinctPositiveIntegers(item, "horizons");
            index.MatchCaps = ReadDistinctPositiveIntegers(item, "match_caps");

            const std::size_t largestMatchCap = std::ranges::max(index.MatchCaps);
            index.QueryResults = item.contains("query_results")
                ? ReadPositiveInteger(item.at("query_results"), "query_results")
                : largestMatchCap;

            if (index.QueryResults < largestMatchCap) {
                throw std::invalid_argument("query_results must cover all match_caps");
            }

            index.MagnitudeDistanceEpsilon = ReadPositiveNumber(item, "magnitude_distance_epsilon");
            index.MagnitudeDistancePower = ReadPositiveNumber(item, "magnitude_distance_power");

            // Bound both the squared weights and the squared sum used by the Kish effective sample size.
            const double largestWeightSum =
                std::pow(index.MagnitudeDistanceEpsilon, -index.MagnitudeDistancePower) * static_cast<double>(largestMatchCap);
            const double smallestWeight = std::pow(
                index.MagnitudeDistanceEpsilon + std::numeric_limits<float>::max(),
                -index.MagnitudeDistancePower
            );

            if (std::isfinite(largestWeightSum * largestWeightSum) == false || smallestWeight * smallestWeight == 0) {
                throw std::invalid_argument(
                    "magnitude_distance_epsilon and magnitude_distance_power exceed the numeric range for weights"
                );
            }

            index.HalfHourSegments = ReadPositiveInteger(item.at("half_hour_segments"), "half_hour_segments");
            if (index.HalfHourSegments > HALF_HOURS_PER_SESSION) {
                throw std::invalid_argument("half_hour_segments exceeds session length");
            }

            IndexShape& shape = index.Shape;
            shape.Window = ParseWindowLayout(item);
            shape.FutureSeconds = std::ranges::max(index.Horizons);

            if (shape.WindowSeconds() + shape.FutureSeconds > Runtime::SESSION_SECONDS) {
                throw std::invalid_argument("input window duration plus longest horizon must fit in a market session");
            }

            if (index.HalfHourSegments > shape.EligibleHalfHourCount()) {
                throw std::invalid_argument("half_hour_segments exceeds segments with eligible historical anchors");
            }

            ParseTemporalWeighting(item.at("temporal_weighting"), shape);

            return index;
        }

        /**
         * @brief Parses JSON, rejecting an object that repeats a key (nlohmann would silently keep the last one).
         */
        Json ParseWithoutDuplicateKeys(std::istream& input) {
            std::vector<std::set<std::string>> keysPerOpenObject;

            const auto rejectDuplicateKeys = [&keysPerOpenObject](int, Json::parse_event_t event, Json& value) {
                if (event == Json::parse_event_t::object_start) {
                    keysPerOpenObject.emplace_back();
                }
                else if (event == Json::parse_event_t::object_end) {
                    keysPerOpenObject.pop_back();
                }
                else if (event == Json::parse_event_t::key) {
                    const bool isNewKey = keysPerOpenObject.back().insert(value.get<std::string>()).second;
                    if (isNewKey == false) {
                        throw std::invalid_argument("duplicate field " + value.dump());
                    }
                }

                return true;
            };

            return Json::parse(input, rejectDuplicateKeys);
        }

        void ReadReplayDates(const Json& json, ExperimentSettings& settings) {
            if (json.at("dates").is_array() == false) {
                throw std::invalid_argument("dates must be an array");
            }

            for (const Json& date : json.at("dates")) {
                settings.Dates.push_back(ReadDate(date, "dates"));
            }

            std::ranges::sort(settings.Dates);

            for (const std::string& date : settings.Dates) {
                // Replaying a training date would let the experiment match its own future.
                if (SessionOpen(date).IsWeekday() == false || date < settings.TrainingBefore) {
                    throw std::invalid_argument("invalid or overlapping dates entry " + date);
                }
            }

            if (std::ranges::adjacent_find(settings.Dates) != settings.Dates.end()) {
                throw std::invalid_argument("duplicate dates entry");
            }
        }

        void ReadIndexDefinitions(const Json& json, ExperimentSettings& settings) {
            const Json& indexes = json.at("indexes");

            if (indexes.is_array() == false || indexes.empty()) {
                throw std::invalid_argument("indexes requires a nonempty array");
            }

            std::set<std::string> names;

            for (const Json& item : indexes) {
                try {
                    IndexDefinition index = ParseIndex(item);

                    if (names.insert(index.Name).second == false) {
                        throw std::invalid_argument("duplicate name " + index.Name);
                    }

                    settings.Indexes.push_back(std::move(index));
                }
                catch (const std::exception& error) {
                    const bool hasName = item.is_object() && item.contains("name");
                    const std::string name = hasName ? item.at("name").dump() : "";

                    throw std::invalid_argument(
                        std::format("indexes[{}] {}: {}", settings.Indexes.size(), name, error.what())
                    );
                }
            }
        }

    }

    Common::DateTime SessionOpen(const std::string& date) {
        if (date.size() != 10) {
            throw std::invalid_argument("Expected date YYYY-MM-DD");
        }

        const int year = std::stoi(date.substr(0, 4));
        const int month = std::stoi(date.substr(5, 2));
        const int day = std::stoi(date.substr(8, 2));

        const Common::DateTime open(year, month, day, 9, 30, 0, Common::TimeZone::NewYork);

        // Round-tripping rejects impossible dates such as 2026-02-30, which DateTime would normalize.
        if (open.ToString_Date() != date) {
            throw std::invalid_argument("Invalid date: " + date);
        }

        return open;
    }

    std::string IndexShape::Identity() const {
        return std::format(
            "w{}-{}-hl{}-avg{}-future{}",
            WindowSeconds(), Window.Identity(), HalfLifeSeconds, AverageWeight, FutureSeconds
        );
    }

    ExperimentSettings ExperimentSettings::Read(const std::filesystem::path& path) {
        std::ifstream file(path);
        if (!file) {
            throw std::runtime_error("Cannot read " + path.string());
        }

        try {
            ExperimentSettings settings{};
            settings.Snapshot = ParseWithoutDuplicateKeys(file);
            const Json& json = settings.Snapshot;

            RequireFields(json, "", {"mode", "indexes", "training_from", "training_before", "dates",
                                     "prediction_interval_seconds", "flat_move_epsilon", "max_carried_forward_seconds"});

            if (json.at("mode") != "single" && json.at("mode") != "multi") {
                throw std::invalid_argument("mode must be single or multi");
            }
            settings.Multi = json.at("mode") == "multi";

            settings.PredictionIntervalSeconds =
                ReadPositiveInteger(json.at("prediction_interval_seconds"), "prediction_interval_seconds");

            const Json& maxCarriedForward = json.at("max_carried_forward_seconds");
            if (maxCarriedForward.is_number_unsigned() == false || maxCarriedForward > std::numeric_limits<int>::max()) {
                throw std::invalid_argument(
                    "max_carried_forward_seconds requires a nonnegative integer within session clock range"
                );
            }
            settings.MaxCarriedForwardSeconds = maxCarriedForward.get<std::int64_t>();

            settings.FlatMoveEpsilon = ReadPositiveNumber(json, "flat_move_epsilon");

            settings.TrainingBefore = ReadDate(json.at("training_before"), "training_before");
            settings.TrainingFrom = ReadDate(json.at("training_from"), "training_from");
            if (settings.TrainingFrom >= settings.TrainingBefore) {
                throw std::invalid_argument("training_from must precede training_before");
            }

            ReadReplayDates(json, settings);
            ReadIndexDefinitions(json, settings);

            return settings;
        }
        catch (const std::exception& error) {
            throw std::invalid_argument(path.string() + ": " + error.what());
        }
    }

}
