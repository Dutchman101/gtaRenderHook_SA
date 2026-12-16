#pragma once

#include "MtaPerfAccumulator.h"
#include "MtaPerfTypes.h"
#include <array>
#include <chrono>

namespace MtaPerf
{
    class IntervalMetrics final
    {
    public:
        IntervalMetrics() noexcept = default;

        void Reset() noexcept;

        void Increment( CounterMetric counter ) noexcept;
        void Add( CounterMetric counter, std::uint64_t amount ) noexcept;
        void RecordMaximum( CounterMetric counter, std::uint64_t value ) noexcept;
        std::uint64_t Counter( CounterMetric counter ) const noexcept;

        void AddTimer( TimerMetric metric, std::chrono::nanoseconds elapsed ) noexcept;
        const TimerAccumulator& Timer( TimerMetric metric ) const noexcept;

        void SetCaptureStage( std::uint32_t stage ) noexcept;
        void SetCapturePipeline( CapturePipeline pipeline ) noexcept;
        void NoteCaptureStage() noexcept;
        void NoteQueueStage( QueueKind kind, std::uint32_t stage ) noexcept;

        void NoteInvalidation( InvalidationSite site ) noexcept;
        void NoteFullSnapshot() noexcept;
        void NoteRefreshSnapshot() noexcept;
        void NoteReadabilitySite( ReadabilitySite site ) noexcept;

        std::uint64_t FullSnapshots() const noexcept;
        std::uint64_t RefreshSnapshots() const noexcept;
        const std::array<std::uint64_t, kDeferredStageBuckets>& CapturesByStage() const noexcept;
        const std::array<std::uint64_t, kCapturePipelineCount>& CapturesByPipeline() const noexcept;
        const std::array<std::uint64_t, kDeferredStageBuckets>& QueueStages( QueueKind kind ) const noexcept;
        const std::array<std::uint64_t, kInvalidationSiteCount>& FullSnapshotsBySite() const noexcept;
        const std::array<std::uint64_t, kInvalidationSiteCount>& InvalidationCounts() const noexcept;
        const std::array<std::uint64_t, kReadabilitySiteCount>& ReadabilityCounts() const noexcept;

    private:
        std::array<TimerAccumulator, kTimerMetricCount> timers_{};
        std::array<std::uint64_t, kCounterMetricCount> counters_{};
        std::array<std::uint64_t, kDeferredStageBuckets> capturesByStage_{};
        std::array<std::uint64_t, kCapturePipelineCount> capturesByPipeline_{};
        std::array<std::array<std::uint64_t, kDeferredStageBuckets>, kQueueKindCount> queueStages_{};
        std::uint32_t currentCaptureStage_ = 0;
        CapturePipeline currentCapturePipeline_ = CapturePipeline::Unknown;
        std::uint64_t fullSnapshots_ = 0;
        std::uint64_t refreshSnapshots_ = 0;
        std::array<std::uint64_t, kInvalidationSiteCount> fullSnapshotsBySite_{};
        std::array<std::uint64_t, kInvalidationSiteCount> invalidationCounts_{};
        InvalidationSite lastInvalidationSite_ = InvalidationSite::Other;
        std::array<std::uint64_t, kReadabilitySiteCount> readabilitySites_{};
    };
}
