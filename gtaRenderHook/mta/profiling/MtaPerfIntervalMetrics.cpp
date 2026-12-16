#include "stdafx.h"
#include "MtaPerfIntervalMetrics.h"
#include <limits>

namespace
{
    void SaturatingIncrement( std::uint64_t& value ) noexcept
    {
        if ( value != (std::numeric_limits<std::uint64_t>::max)() )
            ++value;
    }
}

namespace MtaPerf
{
    void IntervalMetrics::Reset() noexcept
    {
        timers_.fill( TimerAccumulator{} );
        counters_.fill( 0 );
        capturesByStage_.fill( 0 );
        capturesByPipeline_.fill( 0 );
        for ( auto& stages : queueStages_ )
            stages.fill( 0 );
        currentCaptureStage_ = 0;
        currentCapturePipeline_ = CapturePipeline::Unknown;
        fullSnapshots_ = 0;
        refreshSnapshots_ = 0;
        fullSnapshotsBySite_.fill( 0 );
        invalidationCounts_.fill( 0 );
        lastInvalidationSite_ = InvalidationSite::Other;
        readabilitySites_.fill( 0 );
    }

    void IntervalMetrics::Increment( CounterMetric counter ) noexcept
    {
        Add( counter, 1 );
    }

    void IntervalMetrics::Add( CounterMetric counter, std::uint64_t amount ) noexcept
    {
        const auto index = ToIndex( counter );
        if ( index >= counters_.size() )
            return;
        constexpr auto maxCounter = (std::numeric_limits<std::uint64_t>::max)();
        const std::uint64_t current = counters_[index];
        counters_[index] = amount > maxCounter - current ? maxCounter : current + amount;
    }

    void IntervalMetrics::RecordMaximum( CounterMetric counter, std::uint64_t value ) noexcept
    {
        const auto index = ToIndex( counter );
        if ( index < counters_.size() && value > counters_[index] )
            counters_[index] = value;
    }

    std::uint64_t IntervalMetrics::Counter( CounterMetric counter ) const noexcept
    {
        const auto index = ToIndex( counter );
        return index < counters_.size() ? counters_[index] : 0;
    }

    void IntervalMetrics::AddTimer( TimerMetric metric, std::chrono::nanoseconds elapsed ) noexcept
    {
        const auto index = ToIndex( metric );
        if ( index < timers_.size() )
            timers_[index].Add( elapsed );
    }

    const TimerAccumulator& IntervalMetrics::Timer( TimerMetric metric ) const noexcept
    {
        static const TimerAccumulator empty{};
        const auto index = ToIndex( metric );
        return index < timers_.size() ? timers_[index] : empty;
    }

    void IntervalMetrics::SetCaptureStage( std::uint32_t stage ) noexcept
    {
        currentCaptureStage_ = stage;
    }

    void IntervalMetrics::SetCapturePipeline( CapturePipeline pipeline ) noexcept
    {
        currentCapturePipeline_ = pipeline;
    }

    void IntervalMetrics::NoteCaptureStage() noexcept
    {
        SaturatingIncrement( capturesByStage_[StageBucket( currentCaptureStage_ )] );
        const auto pipelineIndex = ToIndex( currentCapturePipeline_ );
        if ( pipelineIndex < capturesByPipeline_.size() )
            SaturatingIncrement( capturesByPipeline_[pipelineIndex] );
    }

    void IntervalMetrics::NoteQueueStage( QueueKind kind, std::uint32_t stage ) noexcept
    {
        const auto kindIndex = ToIndex( kind );
        if ( kindIndex < queueStages_.size() )
            SaturatingIncrement( queueStages_[kindIndex][StageBucket( stage )] );
    }

    void IntervalMetrics::NoteInvalidation( InvalidationSite site ) noexcept
    {
        const auto index = ToIndex( site );
        if ( index < invalidationCounts_.size() )
        {
            SaturatingIncrement( invalidationCounts_[index] );
            lastInvalidationSite_ = site;
        }
    }

    void IntervalMetrics::NoteFullSnapshot() noexcept
    {
        SaturatingIncrement( fullSnapshots_ );
        const auto index = ToIndex( lastInvalidationSite_ );
        if ( index < fullSnapshotsBySite_.size() )
            SaturatingIncrement( fullSnapshotsBySite_[index] );
    }

    void IntervalMetrics::NoteRefreshSnapshot() noexcept
    {
        SaturatingIncrement( refreshSnapshots_ );
    }

    void IntervalMetrics::NoteReadabilitySite( ReadabilitySite site ) noexcept
    {
        const auto index = ToIndex( site );
        if ( index < readabilitySites_.size() )
            SaturatingIncrement( readabilitySites_[index] );
    }

    std::uint64_t IntervalMetrics::FullSnapshots() const noexcept
    {
        return fullSnapshots_;
    }

    std::uint64_t IntervalMetrics::RefreshSnapshots() const noexcept
    {
        return refreshSnapshots_;
    }

    const std::array<std::uint64_t, kDeferredStageBuckets>& IntervalMetrics::CapturesByStage() const noexcept
    {
        return capturesByStage_;
    }

    const std::array<std::uint64_t, kDeferredStageBuckets>& IntervalMetrics::QueueStages( QueueKind kind ) const noexcept
    {
        static const std::array<std::uint64_t, kDeferredStageBuckets> empty{};
        const auto index = ToIndex( kind );
        return index < queueStages_.size() ? queueStages_[index] : empty;
    }

    const std::array<std::uint64_t, kCapturePipelineCount>& IntervalMetrics::CapturesByPipeline() const noexcept
    {
        return capturesByPipeline_;
    }

    const std::array<std::uint64_t, kInvalidationSiteCount>& IntervalMetrics::FullSnapshotsBySite() const noexcept
    {
        return fullSnapshotsBySite_;
    }

    const std::array<std::uint64_t, kInvalidationSiteCount>& IntervalMetrics::InvalidationCounts() const noexcept
    {
        return invalidationCounts_;
    }

    const std::array<std::uint64_t, kReadabilitySiteCount>& IntervalMetrics::ReadabilityCounts() const noexcept
    {
        return readabilitySites_;
    }
}
