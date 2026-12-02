// replay.hpp
// Replays a stored one-second session as if it were arriving live.

#pragma once

#include "onesecondaggregator.hpp"
#include <istream>

namespace Runtime {
    /**
     * @brief Deliver one completed market second at a time, stopping when the consumer cancels.
     *
     * The input is one session's .rec file: exactly SESSION_SECONDS records. Record zero is the
     * exporter's opening baseline and is skipped; record i is delivered as the observed second ending
     * openMs + i seconds, exactly as the live aggregator would emit it.
     *
     * @throws std::runtime_error If the session is short, oversized, or holds a non-finite record.
     */
    void ReplaySession(std::istream& input, std::int64_t openMs,
                       const std::function<bool(const LiveRecord&)>& consume);
}
