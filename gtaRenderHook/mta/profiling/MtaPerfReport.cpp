#include "stdafx.h"
#include "MtaPerfReport.h"
#include <array>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

namespace
{
    struct TimerDescriptor
    {
        MtaPerf::TimerMetric metric;
        std::string_view name;
    };

    constexpr std::array<TimerDescriptor, MtaPerf::kTimerMetricCount> kTimerDescriptors{ {
        { MtaPerf::TimerMetric::RunPassesTotal, "runPasses" },
        { MtaPerf::TimerMetric::RunPassesUploadTo9, "passUpload9" },
        { MtaPerf::TimerMetric::RunPassesSceneBlit, "sceneBlit" },
        { MtaPerf::TimerMetric::RunPassesPreFx, "preFx" },
        { MtaPerf::TimerMetric::RunPassesPostCf, "postCF" },
        { MtaPerf::TimerMetric::RunPassesPreHud, "preHud" },
        { MtaPerf::TimerMetric::RunPassesReadback, "readback" },
        { MtaPerf::TimerMetric::UploadStagingCopy, "upCopy" },
        { MtaPerf::TimerMetric::UploadStagingMap, "upMap" },
        { MtaPerf::TimerMetric::UploadD3D9Lock, "upLock" },
        { MtaPerf::TimerMetric::UploadRowCopy, "upRows" },
        { MtaPerf::TimerMetric::UploadD3D9Unlock, "upUnlock" },
        { MtaPerf::TimerMetric::ReadbackGetData, "rbGet" },
        { MtaPerf::TimerMetric::ReadbackLock, "rbLock" },
        { MtaPerf::TimerMetric::ReadbackUpload, "rbUpload" },
        { MtaPerf::TimerMetric::ReadbackConvert, "rbConvert" },
        { MtaPerf::TimerMetric::ReadbackCpuRows, "rbCpuRows" },
        { MtaPerf::TimerMetric::CompositeStateRead, "presentRead" },
        { MtaPerf::TimerMetric::CompositeClear, "presentClear" },
        { MtaPerf::TimerMetric::CompositeQuad, "presentQuad" },
        { MtaPerf::TimerMetric::CompositePresent, "presentCall" },
        { MtaPerf::TimerMetric::RunPassesCleanState, "cleanState" },
        { MtaPerf::TimerMetric::RunPassesStateSave, "stateSave" },
        { MtaPerf::TimerMetric::RunPassesCleanup, "cleanup" },
        { MtaPerf::TimerMetric::CompositeTotal, "composite" },
        { MtaPerf::TimerMetric::CompositeUpload, "compUpload" },
        { MtaPerf::TimerMetric::CompositeDrawAndPresent, "drawPresent" },
        { MtaPerf::TimerMetric::CompositePresentRestore, "presentRestore" },
        { MtaPerf::TimerMetric::ReplayTotal, "replay" },
        { MtaPerf::TimerMetric::ReplaySetup, "replaySetup" },
        { MtaPerf::TimerMetric::ReplayLoop, "replayLoop" },
        { MtaPerf::TimerMetric::ReplayCleanup, "replayCleanup" },
        { MtaPerf::TimerMetric::ReplayConstantUpload, "replayConstUp" },
        { MtaPerf::TimerMetric::ReplayGeometryUpload, "replayGeoUp" },
        { MtaPerf::TimerMetric::ReplayBind, "replayBind" },
        { MtaPerf::TimerMetric::ReplayDraw, "replayDraw" },
        { MtaPerf::TimerMetric::DepthConvertTotal, "depthConvert" },
        { MtaPerf::TimerMetric::DepthStdZUploadTotal, "depthStdZ" },
        { MtaPerf::TimerMetric::DepthUploadSurfaceTotal, "depthUpload" },
        { MtaPerf::TimerMetric::CaptureTotal, "capture" },
        { MtaPerf::TimerMetric::CaptureFoundRead, "capFound" },
        { MtaPerf::TimerMetric::CaptureBaseline, "capBase" },
        { MtaPerf::TimerMetric::CaptureRestore, "capRestore" },
        { MtaPerf::TimerMetric::CaptureSceneOverride, "capScene" },
        { MtaPerf::TimerMetric::CaptureVsConstants, "capVsConst" },
        { MtaPerf::TimerMetric::CapturePsConstants, "capPsConst" },
        { MtaPerf::TimerMetric::MirrorTotal, "mirror" },
        { MtaPerf::TimerMetric::MirrorFastHit, "mirrorHit" },
        { MtaPerf::TimerMetric::MirrorDynamicShared, "mirrorDyn" },
        { MtaPerf::TimerMetric::MirrorManaged, "mirrorMgd" },
        { MtaPerf::TimerMetric::MirrorManagedHash, "mirrorMgdHash" },
        { MtaPerf::TimerMetric::MirrorManagedUpload, "mirrorMgdUp" },
        { MtaPerf::TimerMetric::MirrorCreate, "mirrorCreate" },
        { MtaPerf::TimerMetric::MirrorDynamicReadback, "mirrorDynRb" },
        { MtaPerf::TimerMetric::MirrorUpload, "mirrorUp" },
        { MtaPerf::TimerMetric::ShaderCompile, "compile" },
        { MtaPerf::TimerMetric::RuntimeResolve, "resolve" },
        { MtaPerf::TimerMetric::FrameInterval, "frameInterval" },
    } };

    template <typename T>
    void AppendInteger( std::string& out, T value )
    {
        std::array<char, 32> buffer{};
        const auto converted = std::to_chars( buffer.data(), buffer.data() + buffer.size(), value );
        if ( converted.ec == std::errc{} )
            out.append( buffer.data(), static_cast<std::size_t>( converted.ptr - buffer.data() ) );
    }

    void AppendHex32( std::string& out, std::uint32_t value )
    {
        std::array<char, 8> buffer{};
        const auto converted = std::to_chars( buffer.data(), buffer.data() + buffer.size(), value, 16 );
        out += "0x";
        if ( converted.ec == std::errc{} )
            out.append( buffer.data(), static_cast<std::size_t>( converted.ptr - buffer.data() ) );
    }

    void AppendText( std::string& out, std::string_view text )
    {
        out.append( text.data(), text.size() );
    }

    void AppendKey( std::string& out, std::string_view key )
    {
        out.push_back( ' ' );
        AppendText( out, key );
        out.push_back( '=' );
    }

    void AppendNumberField( std::string& out, std::string_view key, std::uint64_t value )
    {
        AppendKey( out, key );
        AppendInteger( out, value );
    }

    void AppendBoolField( std::string& out, std::string_view key, bool value )
    {
        AppendKey( out, key );
        out.push_back( value ? '1' : '0' );
    }

    void AppendStageFields( std::string& out, std::string_view prefix,
                            const std::array<std::uint64_t, MtaPerf::kDeferredStageBuckets>& stages )
    {
        for ( std::size_t i = 0; i < stages.size(); ++i )
        {
            out.push_back( ' ' );
            AppendText( out, prefix );
            AppendInteger( out, i );
            out.push_back( '=' );
            AppendInteger( out, stages[i] );
        }
    }

    void AppendCommaSeparated( std::string& out,
                               const std::array<std::uint64_t, MtaPerf::kInvalidationSiteCount>& values )
    {
        for ( std::size_t i = 0; i < values.size(); ++i )
        {
            if ( i != 0 )
                out.push_back( ',' );
            AppendInteger( out, values[i] );
        }
    }

    std::string BuildRouteLine( const MtaPerf::ProfileSnapshot& snapshot )
    {
        const MtaPerf::RouteMetrics& route = snapshot.route;
        std::string line;
        line.reserve( 512 );
        line += "MTA perf route: frames=";
        AppendInteger( line, route.Frames() );
        line += " device=";
        line += route.Flag( MtaPerf::RouteFlag::DeviceExtended ) ? "ex" : "plain";
        AppendBoolField( line, "factoryEx", route.Flag( MtaPerf::RouteFlag::FactoryExtended ) );
        AppendNumberField( line, "createExAttempts", route.Counter( MtaPerf::RouteCounter::CreateDeviceExAttempts ) );
        line += " createExHr=";
        AppendHex32( line, static_cast<std::uint32_t>( route.DeviceResult( MtaPerf::DeviceResultField::Extended ) ) );
        AppendNumberField( line, "createAttempts", route.Counter( MtaPerf::RouteCounter::CreateDeviceAttempts ) );
        line += " createHr=";
        AppendHex32( line, static_cast<std::uint32_t>( route.DeviceResult( MtaPerf::DeviceResultField::Plain ) ) );
        AppendBoolField( line, "fallbackCreate", route.Flag( MtaPerf::RouteFlag::FallbackCreate ) );
        AppendBoolField( line, "frameShared", route.Flag( MtaPerf::RouteFlag::FrameShared ) );
        AppendNumberField( line, "frameSharedOpened", route.Counter( MtaPerf::RouteCounter::FrameSharedTargetsOpened ) );
        AppendBoolField( line, "depthShared", route.Flag( MtaPerf::RouteFlag::DepthShared ) );
        AppendBoolField( line, "depthR32F", route.Flag( MtaPerf::RouteFlag::DepthFormatR32F ) );
        AppendBoolField( line, "depthDyn", route.Flag( MtaPerf::RouteFlag::DepthUploadDynamic ) );
        AppendNumberField( line, "depthSharedOpened", route.Counter( MtaPerf::RouteCounter::DepthSharedTargetsOpened ) );
        AppendBoolField( line, "frameTexDyn", route.Flag( MtaPerf::RouteFlag::FrameTextureDynamic ) );
        AppendBoolField( line, "frameTexOpaque", route.Flag( MtaPerf::RouteFlag::FrameTextureOpaque ) );
        AppendBoolField( line, "frameSwizzle", route.Flag( MtaPerf::RouteFlag::FrameSwizzle ) );
        AppendBoolField( line, "frameSwapShader", route.Flag( MtaPerf::RouteFlag::FrameSwapOnSample ) );
        AppendBoolField( line, "frameReadbackLock", route.Flag( MtaPerf::RouteFlag::FrameReadbackLock ) );
        AppendBoolField( line, "frameReadbackStaging", route.Flag( MtaPerf::RouteFlag::FrameReadbackStaging ) );
        AppendBoolField( line, "frameReadbackThreaded", route.Flag( MtaPerf::RouteFlag::FrameReadbackThreaded ) );
        AppendBoolField( line, "frameUploadThreaded", route.Flag( MtaPerf::RouteFlag::FrameUploadThreaded ) );
        line += " sharedMirror=";
        AppendInteger( line, route.Counter( MtaPerf::RouteCounter::SharedMirrorOpened ) );
        line.push_back( '/' );
        AppendInteger( line, route.Counter( MtaPerf::RouteCounter::SharedMirrorRefused ) );
        AppendNumberField( line, "uploadsShared", snapshot.interval.Counter( MtaPerf::CounterMetric::UploadSharedCalls ) );
        AppendNumberField( line, "uploadsReadback", snapshot.interval.Counter( MtaPerf::CounterMetric::UploadReadbackCalls ) );
        AppendNumberField( line, "uploadSharedFlushes", snapshot.interval.Counter( MtaPerf::CounterMetric::UploadSharedFlushes ) );
        AppendNumberField( line, "depthSharedFlushes", snapshot.interval.Counter( MtaPerf::CounterMetric::DepthSharedFlushes ) );
        AppendNumberField( line, "depthUploads", snapshot.interval.Counter( MtaPerf::CounterMetric::DepthUploadCalls ) );
        return line;
    }

    std::string BuildTimersLine( const MtaPerf::ProfileSnapshot& snapshot )
    {
        std::string line;
        line.reserve( 1536 );
        line += "MTA perf timers (calls:totalUs/maxUs/p50Us/p95Us):";
        for ( const TimerDescriptor& descriptor : kTimerDescriptors )
        {
            const MtaPerf::TimerAccumulator& timer = snapshot.interval.Timer( descriptor.metric );
            const MtaPerf::TimerPercentiles percentiles = timer.Percentiles();
            line.push_back( ' ' );
            AppendText( line, descriptor.name );
            line.push_back( '=' );
            AppendInteger( line, timer.Calls() );
            line.push_back( ':' );
            AppendInteger( line, timer.Total().count() );
            line.push_back( '/' );
            AppendInteger( line, timer.Max().count() );
            line.push_back( '/' );
            AppendInteger( line, percentiles.p50.count() );
            line.push_back( '/' );
            AppendInteger( line, percentiles.p95.count() );
        }
        return line;
    }

    std::string BuildCaptureLine( const MtaPerf::ProfileSnapshot& snapshot )
    {
        const MtaPerf::IntervalMetrics& interval = snapshot.interval;
        std::string line;
        line.reserve( 1024 );
        line += "MTA perf capture: captures=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::Captures ) );
        AppendNumberField( line, "passes", interval.Counter( MtaPerf::CounterMetric::CapturePasses ) );
        AppendNumberField( line, "layers", interval.Counter( MtaPerf::CounterMetric::CaptureLayers ) );
        AppendNumberField( line, "constBytes", interval.Counter( MtaPerf::CounterMetric::CaptureConstantBytes ) );
        AppendNumberField( line, "constAvg",
                           interval.Counter( MtaPerf::CounterMetric::CapturePasses ) != 0
                               ? interval.Counter( MtaPerf::CounterMetric::CaptureConstantBytes ) /
                                     interval.Counter( MtaPerf::CounterMetric::CapturePasses )
                               : 0 );
        AppendNumberField( line, "constPeak", interval.Counter( MtaPerf::CounterMetric::CaptureConstantPeakBytes ) );
        AppendStageFields( line, "capStage", interval.CapturesByStage() );
        line += " capPipe=";
        const auto& capturePipelines = interval.CapturesByPipeline();
        for ( std::size_t i = 0; i < capturePipelines.size(); ++i )
        {
            if ( i != 0 )
                line.push_back( ',' );
            AppendInteger( line, capturePipelines[i] );
        }
        AppendStageFields( line, "qIdx", interval.QueueStages( MtaPerf::QueueKind::IndexedMesh ) );
        AppendStageFields( line, "qIm3d", interval.QueueStages( MtaPerf::QueueKind::Immediate3D ) );
        line += " fullSnap=";
        AppendInteger( line, interval.FullSnapshots() );
        line += " refreshSnap=";
        AppendInteger( line, interval.RefreshSnapshots() );
        line += " fullBySite=";
        AppendCommaSeparated( line, interval.FullSnapshotsBySite() );
        line += " inv=";
        AppendCommaSeparated( line, interval.InvalidationCounts() );
        line += " foundGet=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::FoundRenderGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::FoundTextureGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::FoundStageGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::FoundSamplerGetCalls ) );
        line += " passGet=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::PassRenderGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::PassStageGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::PassSamplerGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::PassTextureGetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::PassTransformGetCalls ) );
        AppendNumberField( line, "baseSet", interval.Counter( MtaPerf::CounterMetric::BaselineSetCalls ) );
        line += " baseSetFamily=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::BaselineShaderSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::BaselineRenderSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::BaselineStageSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::BaselineSamplerSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::BaselineTextureSetCalls ) );
        AppendNumberField( line, "baseSkip", interval.Counter( MtaPerf::CounterMetric::BaselineSkippedSlots ) );
        AppendNumberField( line, "restoreSet", interval.Counter( MtaPerf::CounterMetric::RestoreSetCalls ) );
        line += " restoreSetFamily=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::RestoreRenderSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::RestoreStageSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::RestoreSamplerSetCalls ) );
        line.push_back( '+' );
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::RestoreTextureSetCalls ) );
        AppendNumberField( line, "restoreSkip", interval.Counter( MtaPerf::CounterMetric::RestoreSkippedSlots ) );
        AppendNumberField( line, "mirrorHit", interval.Counter( MtaPerf::CounterMetric::MirrorFastHits ) );
        AppendNumberField( line, "mirrorDyn", interval.Counter( MtaPerf::CounterMetric::MirrorDynamicSharedCalls ) );
        AppendNumberField( line, "mirrorMgdHit", interval.Counter( MtaPerf::CounterMetric::MirrorManagedHashHits ) );
        AppendNumberField( line, "mirrorMgdMiss", interval.Counter( MtaPerf::CounterMetric::MirrorManagedHashMisses ) );
        AppendNumberField( line, "mirrorDynRb", interval.Counter( MtaPerf::CounterMetric::MirrorDynamicReadbackCalls ) );
        AppendNumberField( line, "mirrorCreate", interval.Counter( MtaPerf::CounterMetric::MirrorCreateCalls ) );
        AppendNumberField( line, "readChecks", interval.Counter( MtaPerf::CounterMetric::ReadabilityChecks ) );
        const auto readability = interval.ReadabilityCounts();
        AppendNumberField( line, "readMirror",
                           readability[MtaPerf::ToIndex( MtaPerf::ReadabilitySite::Mirror )] );
        AppendNumberField( line, "readItem",
                           readability[MtaPerf::ToIndex( MtaPerf::ReadabilitySite::CaptureItem )] );
        AppendNumberField( line, "readEntity",
                           readability[MtaPerf::ToIndex( MtaPerf::ReadabilitySite::EntityContext )] );
        AppendNumberField( line, "readResolve",
                           readability[MtaPerf::ToIndex( MtaPerf::ReadabilitySite::ResolveRuntime )] );
        AppendNumberField( line, "readOther",
                           readability[MtaPerf::ToIndex( MtaPerf::ReadabilitySite::Other )] );
        AppendNumberField( line, "itemChainMax", interval.Counter( MtaPerf::CounterMetric::ItemChainMaxEntries ) );
        AppendNumberField( line, "itemChainIns", interval.Counter( MtaPerf::CounterMetric::ItemChainInsertions ) );
        AppendNumberField( line, "im3dAlloc", interval.Counter( MtaPerf::CounterMetric::Im3dGeometryAllocs ) );
        AppendNumberField( line, "im3dBytes", interval.Counter( MtaPerf::CounterMetric::Im3dGeometryBytes ) );
        return line;
    }

    std::string BuildReplayLine( const MtaPerf::ProfileSnapshot& snapshot )
    {
        const MtaPerf::IntervalMetrics& interval = snapshot.interval;
        std::string line;
        line.reserve( 256 );
        line += "MTA perf replay: replayDraws=";
        AppendInteger( line, interval.Counter( MtaPerf::CounterMetric::ReplayDraws ) );
        AppendNumberField( line, "replayMaps", interval.Counter( MtaPerf::CounterMetric::ReplayMapCalls ) );
        const std::uint64_t replayDraws = interval.Counter( MtaPerf::CounterMetric::ReplayDraws );
        const std::uint64_t replayMapBytes = interval.Counter( MtaPerf::CounterMetric::ReplayMapBytes );
        AppendNumberField( line, "replayMapBytes", replayMapBytes );
        AppendNumberField( line, "replayMapBytesPerDraw", replayDraws != 0 ? replayMapBytes / replayDraws : 0 );
        AppendNumberField( line, "compileMisses", interval.Counter( MtaPerf::CounterMetric::ShaderCompileMisses ) );
        AppendNumberField( line, "resolveCalls", interval.Counter( MtaPerf::CounterMetric::RuntimeResolveCalls ) );
        return line;
    }
}

namespace MtaPerf
{
    void ReportAndReset( RecordSink& sink ) noexcept
    {
        if ( !IsEnabled() || !sink.CanRecord() )
            return;

        bool recorded = false;
        try
        {
            const ProfileSnapshot snapshot = Profiler::Instance().Snapshot();
            const std::string routeLine = BuildRouteLine( snapshot );
            const std::string timersLine = BuildTimersLine( snapshot );
            const std::string captureLine = BuildCaptureLine( snapshot );
            const std::string replayLine = BuildReplayLine( snapshot );
            const bool routeWritten = sink.Write( routeLine );
            const bool timersWritten = sink.Write( timersLine );
            const bool captureWritten = sink.Write( captureLine );
            const bool replayWritten = sink.Write( replayLine );
            recorded = routeWritten || timersWritten || captureWritten || replayWritten;
        }
        catch ( ... )
        {
            recorded = false;
        }

        if ( recorded )
            Profiler::Instance().ResetInterval();
    }
}
