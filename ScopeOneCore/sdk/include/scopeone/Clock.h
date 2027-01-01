#pragma once

#include <QtGlobal>

#include <chrono>

namespace scopeone::core
{
    // The clock of every timestamp in ScopeOne: nanoseconds since the Unix epoch from the system
    // clock, as ROS stamps its messages. The system clock is one clock for every process of the
    // machine, so the frames a DriverHost stamps, the moves Core sends and the action log line up.
    // Stamps taken in milliseconds and from the clock since boot did not.
    inline quint64 timestampNs()
    {
        return static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }
}
