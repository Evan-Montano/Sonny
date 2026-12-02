#pragma once

#include "core/training.hpp"
#include <array>

namespace Fixtures {
    inline constexpr std::array<std::size_t, 5> Windows{60, 120, 180, 300, 600};
    inline constexpr std::array<std::size_t, 8> Horizons{5, 10, 15, 30, 60, 90, 120, 180};
    inline constexpr std::array<std::size_t, 5> Caps{2, 4, 8, 16, 32};
    constexpr Core::IndexShape Shape(std::size_t seconds) {
        return {seconds, std::max<std::size_t>(1, seconds / 60), seconds / 4.0, 1.3, Horizons.back()};
    }
    inline Core::ExperimentSettings Settings(std::vector<std::size_t> windows, std::size_t segments) {
        Core::ExperimentSettings settings{};
        settings.Multi = windows.size() > 1;
        settings.Interval = 5;
        settings.FlatEpsilon = 0.0005;
        for (auto seconds : windows)
            settings.Indexes.push_back({std::to_string(seconds),
                                        Shape(seconds),
                                        segments,
                                        {Horizons.begin(), Horizons.end()},
                                        {Caps.begin(), Caps.end()},
                                        128,
                                        1e-6,
                                        2});
        return settings;
    }
}
