#include "stdafx.h"
#include "MtaPerfProfiler.h"

namespace MtaPerf
{
    Profiler& Profiler::Instance() noexcept
    {
        static Profiler instance;
        return instance;
    }

    void Profiler::Increment( CounterMetric counter ) noexcept
    {
        interval_.Increment( counter );
    }

    void Profiler::Add( CounterMetric counter, std::uint64_t amount ) noexcept
    {
        interval_.Add( counter, amount );
    }

    void Profiler::RecordMaximum( CounterMetric counter, std::uint64_t value ) noexcept
    {
        interval_.RecordMaximum( counter, value );
    }

    void Profiler::IncrementRoute( RouteCounter counter ) noexcept
    {
        route_.Increment( counter );
    }

    void Profiler::SetFlag( RouteFlag flag, bool value ) noexcept
    {
        route_.SetFlag( flag, value );
    }

    void Profiler::SetDeviceResult( DeviceResultField field, std::int32_t result ) noexcept
    {
        route_.SetDeviceResult( field, result );
    }

    std::optional<HighResolutionClock::TimePoint> Profiler::BeginTimer() noexcept
    {
        return HighResolutionClock::Now();
    }

    void Profiler::EndTimer( TimerMetric metric, HighResolutionClock::TimePoint start ) noexcept
    {
        const auto end = HighResolutionClock::Now();
        if ( end )
            interval_.AddTimer( metric, HighResolutionClock::Elapsed( start, *end ) );
    }

    void Profiler::SetCaptureStage( std::uint32_t stage ) noexcept
    {
        interval_.SetCaptureStage( stage );
    }

    void Profiler::SetCapturePipeline( CapturePipeline pipeline ) noexcept
    {
        interval_.SetCapturePipeline( pipeline );
    }

    void Profiler::NoteCaptureStage() noexcept
    {
        interval_.NoteCaptureStage();
    }

    void Profiler::NoteQueueStage( QueueKind kind, std::uint32_t stage ) noexcept
    {
        interval_.NoteQueueStage( kind, stage );
    }

    void Profiler::NoteInvalidation( InvalidationSite site ) noexcept
    {
        interval_.NoteInvalidation( site );
    }

    void Profiler::NoteFullSnapshot() noexcept
    {
        interval_.NoteFullSnapshot();
    }

    void Profiler::NoteRefreshSnapshot() noexcept
    {
        interval_.NoteRefreshSnapshot();
    }

    void Profiler::NoteReadabilitySite( ReadabilitySite site ) noexcept
    {
        interval_.NoteReadabilitySite( site );
    }

    void Profiler::NoteFrameInterval() noexcept
    {
        const auto now = HighResolutionClock::Now();
        if ( !now )
        {
            lastFrameStart_.reset();
            return;
        }
        // Measured between frame starts, so the sample spans the whole frame including its present.
        if ( lastFrameStart_ )
            interval_.AddTimer( TimerMetric::FrameInterval, HighResolutionClock::Elapsed( *lastFrameStart_, *now ) );
        lastFrameStart_ = *now;
    }

    void Profiler::ResetFrameInterval() noexcept
    {
        lastFrameStart_.reset();
    }

    bool Profiler::RecordFrame() noexcept
    {
        route_.IncrementFrame();
        const auto frames = route_.Frames();
        return frames == 1 || ( frames % kReportIntervalFrames ) == 0;
    }

    ProfileSnapshot Profiler::Snapshot() const noexcept
    {
        return ProfileSnapshot{ route_, interval_ };
    }

    void Profiler::ResetInterval() noexcept
    {
        interval_.Reset();
    }
}
