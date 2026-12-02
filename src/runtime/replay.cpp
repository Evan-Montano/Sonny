// replay.cpp
// Implementation of offline session replay.

#include "replay.hpp"
#include "marketclock.hpp"
#include <cmath>
#include <stdexcept>

namespace Runtime {
    namespace {
        constexpr std::int64_t MILLISECONDS_PER_SECOND = 1000;
    }

    void ReplaySession(std::istream& input, std::int64_t openMs,
                       const std::function<bool(const LiveRecord&)>& consume) {
        for (std::size_t i = 0; i < SESSION_SECONDS; ++i) {
            Core::MLRecord record;
            if (!input.read(reinterpret_cast<char*>(&record), sizeof(record)) || !std::isfinite(record.MidDelta))
                throw std::runtime_error("Incomplete or invalid replay session");
            // Record zero is the exporter's opening baseline, with no preceding midpoint.
            if (i && !consume({record, openMs + static_cast<std::int64_t>(i) * MILLISECONDS_PER_SECOND, true}))
                return;
        }
        if (input.peek() != std::istream::traits_type::eof())
            throw std::runtime_error("Oversized replay session");
    }
}
