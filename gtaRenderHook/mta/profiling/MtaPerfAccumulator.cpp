#include "stdafx.h"
#include "MtaPerfAccumulator.h"
#include <algorithm>

namespace MtaPerf
{
    void TimerAccumulator::Add( std::chrono::nanoseconds elapsed ) noexcept
    {
        if ( elapsed < std::chrono::nanoseconds::zero() )
            elapsed = std::chrono::nanoseconds::zero();

        constexpr auto maxDuration = (std::chrono::nanoseconds::max)();
        ++calls_;
        if ( total_ > maxDuration - elapsed )
            total_ = maxDuration;
        else
            total_ += elapsed;
        max_ = (std::max)( max_, elapsed );
    }

    void TimerAccumulator::Reset() noexcept
    {
        calls_ = 0;
        total_ = std::chrono::nanoseconds::zero();
        max_ = std::chrono::nanoseconds::zero();
    }

    std::uint64_t TimerAccumulator::Calls() const noexcept
    {
        return calls_;
    }

    std::chrono::microseconds TimerAccumulator::Total() const noexcept
    {
        return std::chrono::duration_cast<std::chrono::microseconds>( total_ );
    }

    std::chrono::microseconds TimerAccumulator::Max() const noexcept
    {
        return std::chrono::duration_cast<std::chrono::microseconds>( max_ );
    }
}
