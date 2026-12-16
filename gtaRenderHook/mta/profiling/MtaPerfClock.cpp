#include "stdafx.h"
#include "MtaPerfClock.h"
#include <limits>

namespace
{
    constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000;

    struct ClockSource
    {
        bool usesQueryPerformanceCounter = false;
        std::int64_t frequency = kNanosecondsPerSecond;

        ClockSource() noexcept
        {
            LARGE_INTEGER value{};
            if ( QueryPerformanceFrequency( &value ) != 0 && value.QuadPart > 0 )
            {
                usesQueryPerformanceCounter = true;
                frequency = static_cast<std::int64_t>( value.QuadPart );
            }
        }

        std::optional<MtaPerf::HighResolutionClock::TimePoint> Now() const noexcept
        {
            if ( !usesQueryPerformanceCounter )
            {
                const auto steadyTicks = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch() ).count();
                return MtaPerf::HighResolutionClock::TimePoint{ static_cast<std::int64_t>( steadyTicks ) };
            }

            LARGE_INTEGER counter{};
            if ( QueryPerformanceCounter( &counter ) == 0 || counter.QuadPart < 0 )
                return std::nullopt;
            return MtaPerf::HighResolutionClock::TimePoint{ static_cast<std::int64_t>( counter.QuadPart ) };
        }
    };

    const ClockSource& Source() noexcept
    {
        static const ClockSource source;
        return source;
    }
}

namespace MtaPerf
{
    std::optional<HighResolutionClock::TimePoint> HighResolutionClock::Now() noexcept
    {
        return Source().Now();
    }

    std::chrono::nanoseconds HighResolutionClock::Elapsed( TimePoint start, TimePoint end ) noexcept
    {
        if ( end.ticks <= start.ticks )
            return std::chrono::nanoseconds::zero();

        const ClockSource& source = Source();
        const auto frequency = static_cast<std::uint64_t>( source.frequency );
        const std::uint64_t difference = static_cast<std::uint64_t>( end.ticks ) -
                                         static_cast<std::uint64_t>( start.ticks );
        const std::uint64_t wholeSeconds = difference / frequency;
        const std::uint64_t remainder = difference % frequency;
        constexpr auto maxNanoseconds =
            (std::numeric_limits<std::chrono::nanoseconds::rep>::max)();
        constexpr auto maxWholeSeconds =
            static_cast<std::uint64_t>( maxNanoseconds / kNanosecondsPerSecond );

        if ( wholeSeconds > maxWholeSeconds )
            return std::chrono::nanoseconds{ maxNanoseconds };

        const auto wholeNanoseconds = static_cast<std::int64_t>( wholeSeconds ) * kNanosecondsPerSecond;
        const auto remainderNanoseconds = static_cast<std::int64_t>(
            static_cast<long double>( remainder ) * static_cast<long double>( kNanosecondsPerSecond ) /
            static_cast<long double>( frequency ) );
        if ( wholeSeconds == maxWholeSeconds && remainderNanoseconds > maxNanoseconds - wholeNanoseconds )
            return std::chrono::nanoseconds{ maxNanoseconds };

        return std::chrono::nanoseconds{ wholeNanoseconds + remainderNanoseconds };
    }
}
