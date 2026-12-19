#pragma once

#include "MtaPerfClock.h"
#include "MtaPerfIntervalMetrics.h"
#include "MtaPerfRouteMetrics.h"
#include "MtaPerfSettings.h"
#include "MtaPerfTypes.h"
#include <chrono>
#include <cstdint>
#include <optional>

namespace MtaPerf
{
    struct ProfileSnapshot
    {
        RouteMetrics route;
        IntervalMetrics interval;
    };

    class Profiler final
    {
    public:
        static Profiler& Instance() noexcept;

        void Increment( CounterMetric counter ) noexcept;
        void Add( CounterMetric counter, std::uint64_t amount ) noexcept;
        void RecordMaximum( CounterMetric counter, std::uint64_t value ) noexcept;
        void IncrementRoute( RouteCounter counter ) noexcept;
        void SetFlag( RouteFlag flag, bool value ) noexcept;
        void SetDeviceResult( DeviceResultField field, std::int32_t result ) noexcept;

        std::optional<HighResolutionClock::TimePoint> BeginTimer() noexcept;
        void EndTimer( TimerMetric metric, HighResolutionClock::TimePoint start ) noexcept;

        void SetCaptureStage( std::uint32_t stage ) noexcept;
        void SetCapturePipeline( CapturePipeline pipeline ) noexcept;
        void NoteCaptureStage() noexcept;
        void NoteQueueStage( QueueKind kind, std::uint32_t stage ) noexcept;
        void NoteInvalidation( InvalidationSite site ) noexcept;
        void NoteFullSnapshot() noexcept;
        void NoteRefreshSnapshot() noexcept;
        void NoteReadabilitySite( ReadabilitySite site ) noexcept;
        void NoteFrameInterval() noexcept;
        void ResetFrameInterval() noexcept;

        bool RecordFrame() noexcept;
        ProfileSnapshot Snapshot() const noexcept;
        void ResetInterval() noexcept;

    private:
        Profiler() noexcept = default;

        RouteMetrics route_{};
        IntervalMetrics interval_{};
        std::optional<HighResolutionClock::TimePoint> lastFrameStart_{};
    };

    inline void Increment( CounterMetric counter ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().Increment( counter );
    }

    inline void Add( CounterMetric counter, std::uint64_t amount ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().Add( counter, amount );
    }

    inline void RecordMaximum( CounterMetric counter, std::uint64_t value ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().RecordMaximum( counter, value );
    }

    inline void IncrementRoute( RouteCounter counter ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().IncrementRoute( counter );
    }

    inline void SetFlag( RouteFlag flag, bool value ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().SetFlag( flag, value );
    }

    inline void SetDeviceResult( DeviceResultField field, std::int32_t result ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().SetDeviceResult( field, result );
    }

    inline void SetCaptureStage( std::uint32_t stage ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().SetCaptureStage( stage );
    }

    inline void SetCapturePipeline( CapturePipeline pipeline ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().SetCapturePipeline( pipeline );
    }

    inline void NoteCaptureStage() noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteCaptureStage();
    }

    inline void NoteQueueStage( QueueKind kind, std::uint32_t stage ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteQueueStage( kind, stage );
    }

    inline void NoteInvalidation( InvalidationSite site ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteInvalidation( site );
    }

    inline void NoteFullSnapshot() noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteFullSnapshot();
    }

    inline void NoteRefreshSnapshot() noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteRefreshSnapshot();
    }

    inline void NoteReadabilitySite( ReadabilitySite site ) noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteReadabilitySite( site );
    }

    inline void NoteReadability( ReadabilitySite site ) noexcept
    {
        if ( IsEnabled() )
        {
            Profiler::Instance().Increment( CounterMetric::ReadabilityChecks );
            Profiler::Instance().NoteReadabilitySite( site );
        }
    }

    inline void NoteFrameInterval() noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().NoteFrameInterval();
    }

    inline void ResetFrameInterval() noexcept
    {
        if ( IsEnabled() )
            Profiler::Instance().ResetFrameInterval();
    }
}
