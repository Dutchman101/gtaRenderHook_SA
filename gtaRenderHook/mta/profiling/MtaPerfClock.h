#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace MtaPerf
{
    class HighResolutionClock final
    {
    public:
        struct TimePoint
        {
            std::int64_t ticks = 0;
        };

        static std::optional<TimePoint> Now() noexcept;
        static std::chrono::nanoseconds Elapsed( TimePoint start, TimePoint end ) noexcept;

    private:
        HighResolutionClock() = delete;
    };
}
