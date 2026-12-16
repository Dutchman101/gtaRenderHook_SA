#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace MtaPerf
{
    struct TimerPercentiles
    {
        std::chrono::microseconds p50{ 0 };
        std::chrono::microseconds p95{ 0 };
    };

    class TimerAccumulator final
    {
    public:
        void Add( std::chrono::nanoseconds elapsed ) noexcept;
        void Reset() noexcept;

        std::uint64_t Calls() const noexcept;
        std::chrono::microseconds Total() const noexcept;
        std::chrono::microseconds Max() const noexcept;
        TimerPercentiles Percentiles() const noexcept;

    private:
        static constexpr std::size_t kReservoirSamples = 256;

        std::uint64_t calls_ = 0;
        std::chrono::nanoseconds total_{ 0 };
        std::chrono::nanoseconds max_{ 0 };
        std::array<std::int64_t, kReservoirSamples> samples_{};
        std::size_t sampleCount_ = 0;
        std::uint64_t sampleState_ = 0x9E3779B97F4A7C15ULL;
    };
}
