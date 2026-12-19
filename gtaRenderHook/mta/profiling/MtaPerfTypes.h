#pragma once

#include <cstddef>
#include <cstdint>

namespace MtaPerf
{
    inline constexpr std::size_t kDeferredStageBuckets = 6;
    inline constexpr std::uint64_t kReportIntervalFrames = 600;

    enum class TimerMetric : std::uint8_t
    {
        RunPassesTotal = 0,
        RunPassesUploadTo9,
        RunPassesSceneBlit,
        RunPassesPreFx,
        RunPassesPostCf,
        RunPassesPreHud,
        RunPassesReadback,
        UploadStagingCopy,
        UploadStagingMap,
        UploadD3D9Lock,
        UploadRowCopy,
        UploadD3D9Unlock,
        ReadbackGetData,
        ReadbackLock,
        ReadbackUpload,
        ReadbackConvert,
        ReadbackCpuRows,
        CompositeStateRead,
        CompositeClear,
        CompositeQuad,
        CompositePresent,
        RunPassesCleanState,
        RunPassesStateSave,
        RunPassesCleanup,
        CompositeTotal,
        CompositeUpload,
        CompositeDrawAndPresent,
        CompositePresentRestore,
        ReplayTotal,
        ReplaySetup,
        ReplayLoop,
        ReplayCleanup,
        ReplayConstantUpload,
        ReplayGeometryUpload,
        ReplayBind,
        ReplayDraw,
        DepthConvertTotal,
        DepthStdZUploadTotal,
        DepthUploadSurfaceTotal,
        CaptureTotal,
        CaptureFoundRead,
        CaptureBaseline,
        CaptureRestore,
        CaptureSceneOverride,
        CaptureVsConstants,
        CapturePsConstants,
        MirrorTotal,
        MirrorFastHit,
        MirrorDynamicShared,
        MirrorManaged,
        MirrorManagedHash,
        MirrorManagedUpload,
        MirrorCreate,
        MirrorDynamicReadback,
        MirrorUpload,
        ShaderCompile,
        RuntimeResolve,
        FrameInterval,
        Count
    };
    inline constexpr std::size_t kTimerMetricCount = static_cast<std::size_t>(TimerMetric::Count);

    enum class CounterMetric : std::uint8_t
    {
        UploadSharedCalls = 0,
        UploadReadbackCalls,
        UploadSharedFlushes,
        DepthSharedFlushes,
        DepthUploadCalls,
        Captures,
        FullSnapshots,
        RefreshSnapshots,
        FoundRenderGetCalls,
        FoundTextureGetCalls,
        FoundStageGetCalls,
        FoundSamplerGetCalls,
        BaselineSetCalls,
        BaselineSkippedSlots,
        RestoreSetCalls,
        RestoreSkippedSlots,
        MirrorFastHits,
        MirrorDynamicSharedCalls,
        MirrorManagedHashHits,
        MirrorManagedHashMisses,
        MirrorDynamicReadbackCalls,
        MirrorCreateCalls,
        ReadabilityChecks,
        ItemChainInsertions,
        ItemChainMaxEntries,
        Im3dGeometryAllocs,
        Im3dGeometryBytes,
        ReplayMapCalls,
        ReplayMapBytes,
        ShaderCompileMisses,
        RuntimeResolveCalls,
        CapturePasses,
        CaptureLayers,
        CaptureConstantBytes,
        CaptureConstantPeakBytes,
        PassRenderGetCalls,
        PassStageGetCalls,
        PassSamplerGetCalls,
        PassTextureGetCalls,
        PassTransformGetCalls,
        ReplayDraws,
        BaselineShaderSetCalls,
        BaselineRenderSetCalls,
        BaselineStageSetCalls,
        BaselineSamplerSetCalls,
        BaselineTextureSetCalls,
        RestoreRenderSetCalls,
        RestoreStageSetCalls,
        RestoreSamplerSetCalls,
        RestoreTextureSetCalls,
        Count
    };
    inline constexpr std::size_t kCounterMetricCount = static_cast<std::size_t>(CounterMetric::Count);

    enum class RouteCounter : std::uint8_t
    {
        CreateDeviceExAttempts = 0,
        CreateDeviceAttempts,
        FrameSharedTargetsOpened,
        DepthSharedTargetsOpened,
        SharedMirrorOpened,
        SharedMirrorRefused,
        Count
    };
    inline constexpr std::size_t kRouteCounterCount = static_cast<std::size_t>(RouteCounter::Count);

    enum class RouteFlag : std::uint8_t
    {
        DeviceExtended = 0,
        FactoryExtended,
        FrameShared,
        DepthShared,
        FallbackCreate,
        DepthFormatR32F,
        DepthUploadDynamic,
        FrameTextureDynamic,
        FrameTextureOpaque,
        FrameSwizzle,
        FrameSwapOnSample,
        FrameReadbackLock,
        FrameReadbackStaging,
        FrameReadbackThreaded,
        FrameUploadThreaded,
        Count
    };
    inline constexpr std::size_t kRouteFlagCount = static_cast<std::size_t>(RouteFlag::Count);

    enum class DeviceResultField : std::uint8_t
    {
        Extended = 0,
        Plain,
        Count
    };
    inline constexpr std::size_t kDeviceResultFieldCount = static_cast<std::size_t>(DeviceResultField::Count);

    enum class QueueKind : std::uint8_t
    {
        IndexedMesh = 0,
        Immediate3D,
        Count
    };
    inline constexpr std::size_t kQueueKindCount = static_cast<std::size_t>(QueueKind::Count);

    enum class CapturePipeline : std::uint8_t
    {
        Unknown = 0,
        Default,
        Building,
        BuildingDN,
        CarFX,
        Skin,
        Im3D,
        Count
    };
    inline constexpr std::size_t kCapturePipelineCount = static_cast<std::size_t>(CapturePipeline::Count);

    enum class InvalidationSite : std::uint8_t
    {
        BeginFrame = 0,
        GuardPassSequence,
        GuardComposite,
        GuardPreDrawWorld,
        GuardEntityPre,
        GuardEntityPost,
        Other,
        ExplicitDepthUpload,
        ExplicitCleanPass,
        RefusedCapture,
        Release,
        Count
    };
    inline constexpr std::size_t kInvalidationSiteCount = static_cast<std::size_t>(InvalidationSite::Count);

    enum class ReadabilitySite : std::uint8_t
    {
        Mirror = 0,
        CaptureItem,
        EntityContext,
        ResolveRuntime,
        Other,
        Count
    };
    inline constexpr std::size_t kReadabilitySiteCount = static_cast<std::size_t>(ReadabilitySite::Count);

    template <typename Enum>
    constexpr std::size_t ToIndex( Enum value ) noexcept
    {
        return static_cast<std::size_t>( value );
    }

    inline constexpr std::size_t StageBucket( std::uint32_t stage ) noexcept
    {
        return static_cast<std::size_t>( stage ) < kDeferredStageBuckets
                   ? static_cast<std::size_t>( stage )
                   : kDeferredStageBuckets - 1;
    }
}
