#pragma once

#include "onesecondaggregator.hpp"
#include <istream>

namespace Runtime {
    /** @brief Deliver one completed market second at a time, stopping when the consumer cancels. */
    void ReplaySession(std::istream& input, std::int64_t openMs,
                       const std::function<bool(const LiveRecord&)>& consume);
}
