#include "stdafx.h"
#include "MtaPerfAccumulator.h"
#include <algorithm>
#include <cstddef>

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

        if ( sampleCount_ < samples_.size() )
        {
            samples_[sampleCount_++] = elapsed.count();
            return;
        }

        // Reservoir sampling bounds the percentile cost without favoring early calls.
        sampleState_ ^= sampleState_ >> 12;
        sampleState_ ^= sampleState_ << 25;
        sampleState_ ^= sampleState_ >> 27;
        const std::uint64_t index = ( sampleState_ * 0x2545F4914F6CDD1DULL ) % calls_;
        if ( index < samples_.size() )
            samples_[static_cast<std::size_t>( index )] = elapsed.count();
    }

    void TimerAccumulator::Reset() noexcept
    {
        calls_ = 0;
        total_ = std::chrono::nanoseconds::zero();
        max_ = std::chrono::nanoseconds::zero();
        samples_.fill( 0 );
        sampleCount_ = 0;
        sampleState_ = 0x9E3779B97F4A7C15ULL;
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

    TimerPercentiles TimerAccumulator::Percentiles() const noexcept
    {
        TimerPercentiles result;
        if ( sampleCount_ == 0 )
            return result;

        std::array<std::int64_t, kReservoirSamples> sorted{};
        std::copy( samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>( sampleCount_ ), sorted.begin() );
        std::sort( sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>( sampleCount_ ) );

        const auto select = [&sorted, this]( std::size_t percentile ) -> std::chrono::microseconds
        {
            const std::size_t rank = ( sampleCount_ * percentile + 99 ) / 100;
            const std::size_t index = rank == 0 ? 0 : (std::min)( rank - 1, sampleCount_ - 1 );
            const std::int64_t value = sorted[index];
            return std::chrono::duration_cast<std::chrono::microseconds>( std::chrono::nanoseconds{ value } );
        };

        result.p50 = select( 50 );
        result.p95 = select( 95 );
        return result;
    }
}
