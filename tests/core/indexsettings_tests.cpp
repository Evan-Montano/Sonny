// indexsettings_tests.cpp
// Tests for index_settings.json parsing and validation, and the Update Indexes rebuild and verification it drives.

#include "core/training.hpp"
#include "core/sessionmultiindex.hpp"
#include "common/storage.hpp"
#include <gtest/gtest.h>
#include <fstream>
#include <format>

namespace {
    using Json = nlohmann::json;

    /** @brief Exercises the actual settings and generated storage in an isolated project directory. */
    class IndexSettingsTests : public ::testing::Test {
    protected:
        // MEMBERS
        std::filesystem::path Original;
        std::filesystem::path Temporary;
        Json Config = {{"mode", "single"},
                       {"training_from", "2026-08-01"},
                       {"training_before", "2026-09-02"},
                       {"dates", {"2026-09-02"}},
                       {"prediction_interval_seconds", 5},
                       {"flat_move_epsilon", 0.0005},
                       {"max_carried_forward_seconds", 5},
                       {"indexes", Json::array({{{"name", "Control"},
                                                 {"window_seconds", 12},
                                                 {"resolution_seconds", 3},
                                                 {"magnitude_distance_epsilon", 1e-6},
                                                 {"magnitude_distance_power", 2},
                                                 {"half_hour_segments", 2},
                                                 {"horizons", {1, 7}},
                                                 {"match_caps", {3}},
                                                 {"temporal_weighting", {{"type", "none"}}}}})}};

        // METHODS
        void SetUp() override {
            Original = std::filesystem::current_path();
            Temporary = std::filesystem::temp_directory_path() /
                        std::format("sonny-settings-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directory(Temporary);
            std::filesystem::current_path(Temporary);
        }
        void TearDown() override {
            std::filesystem::current_path(Original);
            std::filesystem::remove_all(Temporary);
        }
        Core::ExperimentSettings Read() {
            std::ofstream("index_settings.json") << Config.dump();
            return Core::ExperimentSettings::Read();
        }
    };
}

TEST_F(IndexSettingsTests, ReloadsEveryDefinitionAndSeparatesStoredAndRuntimeIdentity) {
    auto& indexes = Config["indexes"];
    for (int i = 1; i <= 8; ++i) {
        auto index = indexes.front();
        index["name"] = std::to_string(i);
        index["match_caps"] = {i};
        indexes.push_back(std::move(index));
    }
    auto single = Read();
    ASSERT_EQ(single.Active().size(), 1);
    Config["mode"] = "multi";
    indexes[2]["resolution_seconds"] = 2;
    indexes[3]["temporal_weighting"] = {{"type", "exponential"}, {"half_life_seconds", 3.5}};
    indexes[4]["horizons"] = {4, 6};
    const auto multi = Read();
    ASSERT_EQ(multi.Active().size(), 9);
    EXPECT_EQ(single.Active().size(), 1);
    EXPECT_EQ(single.Indexes.front().Shape.Identity(), multi.Indexes[1].Shape.Identity());
    for (int i : {2, 3, 4})
        EXPECT_NE(single.Indexes.front().Shape.Identity(), multi.Indexes[i].Shape.Identity());
    EXPECT_EQ(multi.Snapshot, Config);
}

TEST_F(IndexSettingsTests, RejectsInvalidAndInactiveDefinitionsBeforeARebuild) {
    const auto original = Config;
    const Json invalidFields{{"window_seconds", 0},
                             {"resolution_seconds", 5},
                             {"half_hour_segments", 14},
                             {"horizons", {0, 3}},
                             {"match_caps", {2, 2}},
                             {"query_results", 1},
                             {"name", "Control"},
                             {"unknown", 42},
                             {"temporal_weighting", {{"type", "exponential"}, {"half_life_seconds", -1}}}};
    for (const auto& [key, value] : invalidFields.items()) {
        Config = original;
        Json other = Config["indexes"].front();
        other["name"] = "Other";
        other[key] = value;
        Config["indexes"].push_back(other);
        EXPECT_THROW(Read(), std::invalid_argument) << key;
    }
    Config = original;
    Config["training_before"] = "2026-09-03";
    EXPECT_THROW(Read(), std::invalid_argument);
    Config = original;
    Config["indexes"][0].erase("horizons");
    EXPECT_THROW(Read(), std::invalid_argument);
    Config = original;
    Config["mode"] = "parallel";
    EXPECT_THROW(Read(), std::invalid_argument);
    Config = original;
    Config["indexes"] = Json::array();
    EXPECT_THROW(Read(), std::invalid_argument);
    std::ofstream("index_settings.json") << original.dump() << " trailing data";
    EXPECT_THROW(Core::ExperimentSettings::Read(), std::invalid_argument);
}

TEST_F(IndexSettingsTests, RebuildCleansBothGeneratedTreesAndPublishesOnlyCompleteCollections) {
    std::filesystem::create_directories("storage/records");
    const auto source = std::filesystem::path(SONNY_PROJECT_ROOT) / "tests/test_storage/records/2026-09-01.rec";
    const std::filesystem::path day = "storage/records/2026-09-01.rec";
    std::filesystem::copy_file(source, day);
    Common::Storage::WriteFileAtomically("storage/logs/keep", "prior run");
    Common::Storage::WriteFileAtomically("storage/corpus/keep", "history");
    Common::Storage::WriteFileAtomically("storage/indexes/old", "old");
    Common::Storage::WriteFileAtomically("storage/metadata/old", "old");
    auto second = Config["indexes"][0];
    second["name"] = "Same vectors";
    second["match_caps"] = {1, 2};
    Config["indexes"].push_back(second);
    Config["mode"] = "multi";
    auto settings = Read();
    Core::TrainingCorpus corpus(settings.TrainingFrom, settings.TrainingBefore);
    unsigned steps = 0;
    corpus.Rebuild(settings, [&](const auto&, auto, const auto&, bool) { ++steps; });
    EXPECT_EQ(steps, 2 * Core::SessionMultiIndex::SEGMENT_COUNT);
    EXPECT_NO_THROW(corpus.Verify(settings));
    EXPECT_FALSE(std::filesystem::exists("storage/indexes/old"));
    EXPECT_FALSE(std::filesystem::exists("storage/metadata/old"));
    settings.Indexes[0].Shape.Window = Core::WindowLayout::Uniform(12, 1);
    EXPECT_THROW(corpus.Verify(settings), std::runtime_error);
    settings = Read();
    Config["indexes"][0]["window_seconds"] = -1;
    EXPECT_THROW(corpus.Rebuild(Read()), std::invalid_argument);
    EXPECT_NO_THROW(corpus.Verify(settings));
    const auto payload = Core::HalfHourIndex::GeneratedFiles(0, settings.Indexes.front().Shape, corpus).front();
    std::filesystem::resize_file(payload, 8);
    EXPECT_THROW(corpus.Verify(settings), std::runtime_error);
    EXPECT_THROW(
        corpus.Rebuild(settings, [](const auto&, auto, const auto&, bool) { throw std::runtime_error("interrupted"); }),
        std::runtime_error);
    EXPECT_THROW(corpus.Verify(settings), std::runtime_error);
    EXPECT_EQ(std::filesystem::file_size("storage/logs/keep"), 9);
    EXPECT_EQ(std::filesystem::file_size("storage/corpus/keep"), 7);
    EXPECT_EQ(Common::Storage::ReadBinaryRecords<float>(day), Common::Storage::ReadBinaryRecords<float>(source));
}

TEST_F(IndexSettingsTests, ParsesMixedResolutionSegmentsAlongsideUniformDefinitions) {
    Json mixed = Config["indexes"].front();
    mixed.erase("window_seconds");
    mixed.erase("resolution_seconds");
    mixed["name"] = "Mixed";
    mixed["window_segments"] = Json::parse(
        R"([{"duration_seconds": 6, "resolution_seconds": 3}, {"duration_seconds": 4, "resolution_seconds": 2},
            {"duration_seconds": 2, "resolution_seconds": 1}])");
    Config["indexes"].push_back(mixed);
    Config["mode"] = "multi";

    const auto settings = Read();
    ASSERT_EQ(settings.Active().size(), 2u);
    const auto& uniform = settings.Indexes[0].Shape;
    const auto& segments = settings.Indexes[1].Shape;

    EXPECT_EQ(uniform.Window, Core::WindowLayout::Uniform(12, 3));
    EXPECT_EQ(segments.Window, Core::WindowLayout({{6, 3}, {4, 2}, {2, 1}}));
    EXPECT_EQ(segments.WindowSeconds(), 12u);
    EXPECT_EQ(segments.Dimension(), 2u + 2u + 2u);
    EXPECT_NE(uniform.Identity(), segments.Identity());
    EXPECT_EQ(settings.LongestWindowSeconds(), 12u);

    // A single segment is the uniform window under another spelling: same vectors, same identity.
    Config["indexes"][1]["window_segments"] = Json::parse(R"([{"duration_seconds": 12, "resolution_seconds": 3}])");
    EXPECT_EQ(Read().Indexes[1].Shape.Identity(), uniform.Identity());
}

TEST_F(IndexSettingsTests, RejectsInvalidWindowSegmentsAndNamesTheField) {
    const auto original = Config;
    const auto expectRejected = [&](const Json& segments, const std::string& fragment, bool keepUniform = false) {
        Config = original;
        Json& index = Config["indexes"][0];
        if (keepUniform == false) {
            index.erase("window_seconds");
            index.erase("resolution_seconds");
        }
        index["window_segments"] = segments;
        try {
            Read();
            ADD_FAILURE() << "accepted " << segments.dump();
        } catch (const std::invalid_argument& error) {
            const std::string message = error.what();
            EXPECT_NE(message.find("Control"), std::string::npos) << message;
            EXPECT_NE(message.find(fragment), std::string::npos) << message;
        }
    };

    expectRejected(Json::array(), "window_segments requires a nonempty array");
    expectRejected(Json::object(), "window_segments requires a nonempty array");
    expectRejected(Json::parse(R"([{"duration_seconds": 12, "resolution_seconds": 3}])"), "not both", true);
    expectRejected(Json::parse(R"([{"duration_seconds": 6, "resolution_seconds": 3}, {"duration_seconds": 0, "resolution_seconds": 1}])"),
                   "window_segments[1].duration_seconds");
    expectRejected(Json::parse(R"([{"duration_seconds": 6, "resolution_seconds": -3}])"), "window_segments[0].resolution_seconds");
    expectRejected(Json::parse(R"([{"duration_seconds": 6, "resolution_seconds": 1.5}])"), "window_segments[0].resolution_seconds");
    expectRejected(Json::parse(R"([{"duration_seconds": 6, "resolution_seconds": 3}, {"duration_seconds": 5, "resolution_seconds": 2}])"),
                   "window_segments[1].resolution_seconds must divide window_segments[1].duration_seconds");
    expectRejected(Json::parse(R"([{"duration_seconds": 6}])"), "missing window_segments[0].resolution_seconds");
    expectRejected(Json::parse(R"([{"duration_seconds": 6, "resolution_seconds": 3, "weight": 2}])"),
                   "unknown field window_segments[0].weight");
    expectRejected(Json::parse(R"([6])"), "window_segments[0] must be an object");
    expectRejected(Json::parse(R"([{"duration_seconds": 23400, "resolution_seconds": 1}, {"duration_seconds": 2147483647, "resolution_seconds": 1}])"),
                   "exceeds a market session");
    expectRejected(Json::parse(R"([{"duration_seconds": 23398, "resolution_seconds": 2}])"), "fit in a market session");

    Config = original;
    Config["indexes"][0].erase("window_seconds");
    Config["indexes"][0].erase("resolution_seconds");
    EXPECT_THROW(Read(), std::invalid_argument);
    Config = original;
    Config["indexes"][0].erase("resolution_seconds");
    EXPECT_THROW(Read(), std::invalid_argument);
}

TEST_F(IndexSettingsTests, InvalidMixedDefinitionIsRejectedBeforeExistingIndexesAreTouched) {
    std::filesystem::create_directories("storage/records");
    std::filesystem::copy_file(std::filesystem::path(SONNY_PROJECT_ROOT) / "tests/test_storage/records/2026-09-01.rec",
                               "storage/records/2026-09-01.rec");
    auto settings = Read();
    Core::TrainingCorpus corpus(settings.TrainingFrom, settings.TrainingBefore);
    corpus.Rebuild(settings);
    ASSERT_NO_THROW(corpus.Verify(settings));

    Json mixed = Config["indexes"].front();
    mixed.erase("window_seconds");
    mixed.erase("resolution_seconds");
    mixed["name"] = "Broken";
    mixed["window_segments"] = Json::parse(R"([{"duration_seconds": 7, "resolution_seconds": 2}])");
    Config["indexes"].push_back(mixed);
    EXPECT_THROW(corpus.Rebuild(Read()), std::invalid_argument);
    EXPECT_NO_THROW(corpus.Verify(settings));
}

TEST_F(IndexSettingsTests, ProjectSettingsFileParsesWithItsMixedDefinitions) {
    std::filesystem::copy_file(std::filesystem::path(SONNY_PROJECT_ROOT) / "index_settings.json", "index_settings.json");
    const auto settings = Core::ExperimentSettings::Read();

    std::size_t mixedCount = 0;
    for (const auto& index : settings.Indexes) {
        if (index.Shape.Window.Segments().size() > 1) {
            ++mixedCount;
            EXPECT_EQ(index.Shape.Dimension(), 60u) << index.Name;
            EXPECT_EQ(index.HalfHourSegments, 5u) << index.Name;
            EXPECT_EQ(index.Horizons, (std::vector<std::size_t>{1, 2, 4, 8, 15, 30, 60, 120, 180})) << index.Name;
            EXPECT_DOUBLE_EQ(index.Shape.AverageWeight, 1.3) << index.Name;
        }
    }
    EXPECT_EQ(mixedCount, 3u);
}
