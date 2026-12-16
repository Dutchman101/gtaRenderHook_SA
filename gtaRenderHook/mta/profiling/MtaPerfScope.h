#pragma once

#include "MtaPerfClock.h"
#include "MtaPerfProfiler.h"
#include <optional>

namespace MtaPerf
{
    class ScopedTimer final
    {
    public:
        explicit ScopedTimer( TimerMetric metric, bool shouldMeasure = true ) noexcept : metric_( metric )
        {
            if ( shouldMeasure && IsEnabled() )
                start_ = Profiler::Instance().BeginTimer();
        }

        ~ScopedTimer() noexcept
        {
            End();
        }

        ScopedTimer( const ScopedTimer& ) = delete;
        ScopedTimer& operator=( const ScopedTimer& ) = delete;
        ScopedTimer( ScopedTimer&& ) = delete;
        ScopedTimer& operator=( ScopedTimer&& ) = delete;

        void End() noexcept
        {
            if ( !start_ )
                return;
            Profiler::Instance().EndTimer( metric_, *start_ );
            start_.reset();
        }

        void Cancel() noexcept
        {
            start_.reset();
        }

    private:
        TimerMetric metric_;
        std::optional<HighResolutionClock::TimePoint> start_;
    };
}
