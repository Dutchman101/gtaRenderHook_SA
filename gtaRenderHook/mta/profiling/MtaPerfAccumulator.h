#pragma once

#include <chrono>
#include <cstdint>

namespace MtaPerf
{
    class TimerAccumulator final
    {
    public:
        void Add( std::chrono::nanoseconds elapsed ) noexcept;
        void Reset() noexcept;

        std::uint64_t Calls() const noexcept;
        std::chrono::microseconds Total() const noexcept;
        std::chrono::microseconds Max() const noexcept;

    private:
        std::uint64_t calls_ = 0;
        std::chrono::nanoseconds total_{ 0 };
        std::chrono::nanoseconds max_{ 0 };
    };
}
