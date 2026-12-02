#include "core/training.hpp"
#include "core/sessionmultiindex.hpp"
#include "common/storage.hpp"
#include <gtest/gtest.h>
#include <fstream>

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
    Core::TrainingCorpus corpus(settings.TrainingFrom, settings.Cutoff);
    unsigned steps = 0;
    corpus.Rebuild(settings, [&](const auto&, auto, const auto&, bool) { ++steps; });
    EXPECT_EQ(steps, 2 * Core::SessionMultiIndex::SEGMENT_COUNT);
    EXPECT_NO_THROW(corpus.Verify(settings));
    EXPECT_FALSE(std::filesystem::exists("storage/indexes/old"));
    EXPECT_FALSE(std::filesystem::exists("storage/metadata/old"));
    settings.Indexes[0].Shape.BucketSeconds = 1;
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
