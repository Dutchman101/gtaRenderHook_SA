// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

namespace
{
    template <typename TCleanup>
    struct CaptureUnwindGuard
    {
        TCleanup& cleanup;
        bool& done;
        CaptureUnwindGuard( TCleanup& c, bool& d ) : cleanup( c ), done( d ) {}
        ~CaptureUnwindGuard() noexcept
        {
            if ( done )
                return;
            try
            {
                cleanup();
            }
            catch ( ... )
            {
            }
            done = true;
        }
    };

    constexpr size_t kCaptureRenderStateTableSize = static_cast<size_t>( D3DRS_BLENDOPALPHA ) + 1;
    constexpr size_t kCaptureStageStateTableSize = static_cast<size_t>( D3DTSS_CONSTANT ) + 1;
    constexpr size_t kCaptureSamplerStateTableSize = static_cast<size_t>( D3DSAMP_DMAPOFFSET ) + 1;

    template <size_t N, size_t M>
    constexpr std::array<int, N> BuildCaptureStateIndexTable( const SStateValue ( &states )[M] )
    {
        std::array<int, N> table{};
        for ( size_t i = 0; i < N; ++i )
            table[i] = -1;
        for ( size_t i = 0; i < M; ++i )
        {
            const size_t state = static_cast<size_t>( states[i].dwState );
            if ( table[state] == -1 )
                table[state] = static_cast<int>( i );
        }
        return table;
    }

    template <size_t N, size_t M>
    constexpr bool CaptureStatesFitIndexTable( const SStateValue ( &states )[M] )
    {
        for ( size_t i = 0; i < M; ++i )
        {
            if ( static_cast<size_t>( states[i].dwState ) >= N )
                return false;
        }
        return true;
    }

    static_assert( CaptureStatesFitIndexTable<kCaptureRenderStateTableSize>( kCaptureRenderStates ),
                   "capture render state index table is too small" );
    static_assert( CaptureStatesFitIndexTable<kCaptureStageStateTableSize>( kCaptureStageStates ),
                   "capture stage state index table is too small" );
    static_assert( CaptureStatesFitIndexTable<kCaptureSamplerStateTableSize>( kCaptureSamplerStates ),
                   "capture sampler state index table is too small" );

    constexpr std::array<int, kCaptureRenderStateTableSize> kCaptureRenderStateIndex =
        BuildCaptureStateIndexTable<kCaptureRenderStateTableSize>( kCaptureRenderStates );
    constexpr std::array<int, kCaptureStageStateTableSize> kCaptureStageStateIndex =
        BuildCaptureStateIndexTable<kCaptureStageStateTableSize>( kCaptureStageStates );
    constexpr std::array<int, kCaptureSamplerStateTableSize> kCaptureSamplerStateIndex =
        BuildCaptureStateIndexTable<kCaptureSamplerStateTableSize>( kCaptureSamplerStates );

    int CaptureRenderStateIndex( D3DRENDERSTATETYPE state )
    {
        const size_t index = static_cast<size_t>( state );
        if ( index >= kCaptureRenderStateIndex.size() )
            return -1;
        return kCaptureRenderStateIndex[index];
    }

    int CaptureStageStateIndex( D3DTEXTURESTAGESTATETYPE state )
    {
        const size_t index = static_cast<size_t>( state );
        if ( index >= kCaptureStageStateIndex.size() )
            return -1;
        return kCaptureStageStateIndex[index];
    }

    int CaptureSamplerStateIndex( D3DSAMPLERSTATETYPE state )
    {
        const size_t index = static_cast<size_t>( state );
        if ( index >= kCaptureSamplerStateIndex.size() )
            return -1;
        return kCaptureSamplerStateIndex[index];
    }

    constexpr UINT kMaxUsedRunReads = 16u;
    constexpr UINT kUsedRunCoalesceGap = 2u;

    struct UsedConstantRun
    {
        UINT start = 0u;
        UINT count = 0u;
    };

    bool MtaFloatConstantUsed( const MtaShaderConstantUsage& usage, UINT index )
    {
        return index < 256u && ( usage.floatMask[index >> 6] & ( 1ull << ( index & 63u ) ) ) != 0;
    }

    template <typename TUsed>
    bool BuildUsedConstantRuns( TUsed isUsed, UINT limit, UINT maxRegisters, UINT gapThreshold,
                                UsedConstantRun ( &runs )[kMaxUsedRunReads], UINT& runCount, UINT& highestUsed )
    {
        runCount = 0u;
        highestUsed = 0u;
        bool tooManyRuns = false;
        UINT index = 0u;
        while ( index < limit )
        {
            if ( !isUsed( index ) )
            {
                ++index;
                continue;
            }
            const UINT runStart = index;
            UINT runEnd = index + 1u;
            while ( runEnd < limit )
            {
                if ( isUsed( runEnd ) )
                {
                    ++runEnd;
                    continue;
                }
                // Coalesce a short gap into this read so sparse alternating masks do not issue one API call per bit.
                const UINT gapStart = runEnd;
                UINT probe = gapStart;
                while ( probe < limit && probe - gapStart < gapThreshold && !isUsed( probe ) )
                    ++probe;
                if ( probe < limit && isUsed( probe ) )
                {
                    runEnd = probe;
                    continue;
                }
                break;
            }
            if ( runCount >= kMaxUsedRunReads )
            {
                tooManyRuns = true;
            }
            else
            {
                runs[runCount].start = runStart;
                runs[runCount].count = runEnd - runStart;
                ++runCount;
            }
            highestUsed = runEnd;
            index = runEnd;
        }
        (void)maxRegisters;
        return !tooManyRuns;
    }

    struct UsedFloatRunReadResult
    {
        UINT failedRuns = 0u;
        UINT firstFailedStart = 0u;
        UINT firstFailedCount = 0u;
        UINT budgetLimitedCount = 0u;
        UINT firstBudgetSkipped = 0u;
        bool getterFailed() const { return failedRuns != 0u; }
        bool budgetLimited() const { return budgetLimitedCount != 0u; }
        bool ok() const { return failedRuns == 0u && budgetLimitedCount == 0u; }
    };

    template <typename TGetFloat>
    UsedFloatRunReadResult ReadUsedFloatRuns( const MtaShaderConstantUsage& usage, UINT maxRegisters, UINT available,
                                              float* dst, TGetFloat getFloat )
    {
        UsedFloatRunReadResult result;
        if ( maxRegisters == 0u )
            return result;
        const auto noteFailedRun = [&result, dst]( UINT start, UINT count )
        {
            ++result.failedRuns;
            if ( result.failedRuns == 1u )
            {
                result.firstFailedStart = start;
                result.firstFailedCount = count;
            }
            if ( dst != nullptr && count != 0u )
                std::memset( dst + static_cast<size_t>( start ) * 4u, 0,
                             static_cast<size_t>( count ) * 4u * sizeof( float ) );
        };
        const bool allUsed = !usage.rangesProven || usage.fullFloat;
        for ( UINT usedAbove = available; usedAbove < maxRegisters; ++usedAbove )
        {
            if ( allUsed || MtaFloatConstantUsed( usage, usedAbove ) )
            {
                ++result.budgetLimitedCount;
                if ( result.budgetLimitedCount == 1u )
                    result.firstBudgetSkipped = usedAbove;
            }
        }
        const UINT limit = (std::min)( maxRegisters, available );
        if ( limit == 0u )
            return result;
        if ( !usage.rangesProven || usage.fullFloat )
        {
            if ( FAILED( getFloat( 0u, dst, limit ) ) )
                noteFailedRun( 0u, limit );
            return result;
        }
        UsedConstantRun runs[kMaxUsedRunReads]{};
        UINT runCount = 0u;
        UINT highestUsed = 0u;
        const bool runsFit = BuildUsedConstantRuns(
            [&usage]( UINT index ) { return MtaFloatConstantUsed( usage, index ); },
            limit, maxRegisters, kUsedRunCoalesceGap, runs, runCount, highestUsed );
        if ( !runsFit )
        {
            // Above the call cap, one prefix read up to the highest used register replaces the per-run calls.
            if ( highestUsed != 0u && FAILED( getFloat( 0u, dst, highestUsed ) ) )
                noteFailedRun( 0u, highestUsed );
        }
        else
        {
            for ( UINT r = 0u; r < runCount; ++r )
            {
                const UINT start = runs[r].start;
                const UINT count = runs[r].count;
                if ( FAILED( getFloat( start, dst + static_cast<size_t>( start ) * 4u, count ) ) )
                    noteFailedRun( start, count );
            }
        }
        return result;
    }

    template <typename TGetInt>
    bool ReadUsedIntRuns( const MtaShaderConstantUsage& usage, UINT maxRegisters, int* dst, TGetInt getInt )
    {
        if ( maxRegisters == 0u )
            return true;
        if ( !usage.rangesProven || usage.fullInt )
            return SUCCEEDED( getInt( 0u, dst, maxRegisters ) );
        UsedConstantRun runs[kMaxUsedRunReads]{};
        UINT runCount = 0u;
        UINT highestUsed = 0u;
        const bool runsFit = BuildUsedConstantRuns(
            [&usage]( UINT index ) { return ( usage.intMask & ( 1u << index ) ) != 0u; },
            maxRegisters, maxRegisters, kUsedRunCoalesceGap, runs, runCount, highestUsed );
        if ( !runsFit )
        {
            if ( highestUsed == 0u )
                return true;
            return SUCCEEDED( getInt( 0u, dst, highestUsed ) );
        }
        for ( UINT r = 0u; r < runCount; ++r )
        {
            const UINT start = runs[r].start;
            const UINT count = runs[r].count;
            if ( FAILED( getInt( start, dst + static_cast<size_t>( start ) * 4u, count ) ) )
                return false;
        }
        return true;
    }

    template <typename TGetBool>
    bool ReadUsedBoolMask( const MtaShaderConstantUsage& usage, TGetBool getBool, uint32_t& outMask )
    {
        outMask = 0u;
        BOOL values[16]{};
        if ( !usage.rangesProven || usage.fullBool )
        {
            if ( FAILED( getBool( 0u, values, 16u ) ) )
                return false;
            for ( UINT b = 0u; b < 16u; ++b )
                if ( values[b] )
                    outMask |= ( 1u << b );
            return true;
        }
        UsedConstantRun runs[kMaxUsedRunReads]{};
        UINT runCount = 0u;
        UINT highestUsed = 0u;
        const bool runsFit = BuildUsedConstantRuns(
            [&usage]( UINT index ) { return ( usage.boolMask & ( 1u << index ) ) != 0u; },
            16u, 16u, 1u, runs, runCount, highestUsed );
        if ( !runsFit )
        {
            if ( highestUsed == 0u )
                return true;
            if ( FAILED( getBool( 0u, values, highestUsed ) ) )
                return false;
        }
        else
        {
            for ( UINT r = 0u; r < runCount; ++r )
            {
                const UINT start = runs[r].start;
                const UINT count = runs[r].count;
                if ( FAILED( getBool( start, values + start, count ) ) )
                    return false;
            }
        }
        for ( UINT b = 0u; b < 16u; ++b )
            if ( values[b] )
                outMask |= ( 1u << b );
        return true;
    }

    UINT UsedFloatHighWaterBytes( const MtaShaderConstantUsage& usage, UINT maxCount )
    {
        if ( !usage.rangesProven || usage.fullFloat )
            return maxCount * 16u;
        UINT usedCount = 0u;
        for ( UINT i = 0u; i < maxCount; ++i )
            if ( MtaFloatConstantUsed( usage, i ) )
                usedCount = i + 1u;
        return usedCount * 16u;
    }

    UINT UsedIntHighWaterBytes( const MtaShaderConstantUsage& usage )
    {
        if ( !usage.rangesProven || usage.fullInt )
            return 16u * 16u;
        UINT usedCount = 0u;
        for ( UINT i = 0u; i < 16u; ++i )
            if ( ( usage.intMask & ( 1u << i ) ) != 0u )
                usedCount = i + 1u;
        return usedCount * 16u;
    }

    bool AnyBoolConstantUsed( const MtaShaderConstantUsage& usage )
    {
        return !usage.rangesProven || usage.fullBool || usage.boolMask != 0u;
    }

    UINT ComputeUsedVSConstantBytes( const MtaShaderConstantUsage& usage, bool fixedFunction )
    {
        if ( fixedFunction || !usage.rangesProven )
            return static_cast<UINT>( sizeof( MtaVSConstantsCB ) );
        UINT bytes = static_cast<UINT>( offsetof( MtaVSConstantsCB, vc ) ) +
                     UsedFloatHighWaterBytes( usage, 256u );
        const UINT intBytes = UsedIntHighWaterBytes( usage );
        if ( intBytes != 0u )
            bytes = (std::max)( bytes, static_cast<UINT>( offsetof( MtaVSConstantsCB, vi ) ) + intBytes );
        if ( AnyBoolConstantUsed( usage ) )
            bytes = (std::max)( bytes, static_cast<UINT>( offsetof( MtaVSConstantsCB, vbMask ) ) +
                                      static_cast<UINT>( sizeof( MtaVSConstantsCB::vbMask ) ) );
        return bytes;
    }

    UINT ComputeUsedPSConstantBytes( const MtaShaderConstantUsage& usage, bool fixedFunction )
    {
        // The synthetic PS reads only the four fixed-function metadata fields at the front of the block.
        if ( fixedFunction )
            return static_cast<UINT>( offsetof( MtaPSConstantsCB, pc ) );
        if ( !usage.rangesProven )
            return static_cast<UINT>( sizeof( MtaPSConstantsCB ) );
        // Every generated PS calls MtaApplyAlphaTest, which reads alphaMeta; pc/pi/pbMask are added only when used.
        UINT bytes = static_cast<UINT>( offsetof( MtaPSConstantsCB, alphaMeta ) ) +
                     static_cast<UINT>( sizeof( MtaPSConstantsCB::alphaMeta ) );
        const UINT floatBytes = UsedFloatHighWaterBytes( usage, 224u );
        if ( floatBytes != 0u )
            bytes = (std::max)( bytes, static_cast<UINT>( offsetof( MtaPSConstantsCB, pc ) ) + floatBytes );
        const UINT intBytes = UsedIntHighWaterBytes( usage );
        if ( intBytes != 0u )
            bytes = (std::max)( bytes, static_cast<UINT>( offsetof( MtaPSConstantsCB, pi ) ) + intBytes );
        if ( AnyBoolConstantUsed( usage ) )
            bytes = (std::max)( bytes, static_cast<UINT>( offsetof( MtaPSConstantsCB, pbMask ) ) +
                                      static_cast<UINT>( sizeof( MtaPSConstantsCB::pbMask ) ) );
        return bytes;
    }
}

bool CMtaShaderBridge::Impl::CaptureShaderItemPasses( void* pShaderItem, bool isLayer,
                              RwRaster* pOriginalRaster,
                              const RwMatrix* pWorldMatrix,
                              RwRGBA diffuseColor,
                              const CapturedPassDraw& baseGeometry,
                              const RwV3d* pSamplePos )
{
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() || pShaderItem == nullptr )
        return false;

    IDirect3DDevice9* pDev9 = bridge->GetD3D9Device();
    if ( pDev9 == nullptr )
        return false;
    if ( effectCallActive )
    {
        ReportReplayIssue( ReplayIssueEffectCallReentrant,
                           "an effect entry point re-entered shader capture while the thiscall thunk slot was active, so the nested capture is refused" );
        return false;
    }
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfCaptureTotal( MtaPerf::TimerMetric::CaptureTotal, perfEnabled );

    // A per-frame cache entry records the validated item chain, effect method table and frame, so later passes for
    // the same item reuse the proof instead of repeating four kernel-backed readability checks. BeginFrame clears
    // the map and increments the validation epoch; any refusal or device reset drops the entry as well.
    float fMaxDistanceSq = 0.0f;
    void* pShaderInst = nullptr;
    void* pEffectWrap = nullptr;
    void* pEffectObj = nullptr;
    const uintptr_t* effectVt = nullptr;
    auto chainIt = itemChainCache.find( pShaderItem );
    const bool bChainCached = chainIt != itemChainCache.end() &&
                              chainIt->second.frame == frameCounter && chainIt->second.pEffectVtbl != nullptr;
    if ( bChainCached )
    {
        fMaxDistanceSq = chainIt->second.fMaxDistanceSq;
        pShaderInst = chainIt->second.pShaderInst;
        pEffectWrap = chainIt->second.pEffectWrap;
        pEffectObj = chainIt->second.pEffectObj;
        effectVt = chainIt->second.pEffectVtbl;
    }
    else
    {
        if ( chainIt != itemChainCache.end() )
            itemChainCache.erase( chainIt );
        if ( !IsObjectSpanReadable( pShaderItem, kShaderItemOffInstance + sizeof( void* ), g_validationEpoch,
                                    MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;
        fMaxDistanceSq = *reinterpret_cast<const float*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffMaxDistSq );

        pShaderInst = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffInstance );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pShaderInst ), kShaderInstOffWrap + sizeof( void* ),
                             MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;
        pEffectWrap = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderInst ) + kShaderInstOffWrap );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pEffectWrap ), kEffectWrapOffEffect + sizeof( void* ),
                             MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;
        pEffectObj = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pEffectWrap ) + kEffectWrapOffEffect );
        if ( pEffectObj == nullptr )
            return false;
        effectVt = ReadMethodTable( pEffectObj, sizeof( void* ), kEffectSlotEndPass, g_validationEpoch,
                                    MtaPerf::ReadabilitySite::CaptureItem );
        if ( effectVt == nullptr )
            return false;

        Impl::SItemChain resolved;
        resolved.pShaderInst = pShaderInst;
        resolved.pEffectWrap = pEffectWrap;
        resolved.pEffectObj = pEffectObj;
        resolved.fMaxDistanceSq = fMaxDistanceSq;
        resolved.pEffectVtbl = effectVt;
        resolved.frame = frameCounter;
        itemChainCache.emplace( pShaderItem, resolved );
        MtaPerf::Increment( MtaPerf::CounterMetric::ItemChainInsertions );
        MtaPerf::RecordMaximum( MtaPerf::CounterMetric::ItemChainMaxEntries,
                                static_cast<std::uint64_t>( itemChainCache.size() ) );
    }

    void *pfnApplyParams = nullptr, *pfnApplyCommon = nullptr, *pfnApplyMapped = nullptr;
    void *pfnEffectBegin = nullptr, *pfnEffectEnd = nullptr;
    bridge->GetResolvedShaderCalls( &pfnApplyParams, &pfnApplyCommon, &pfnApplyMapped, &pfnEffectBegin, &pfnEffectEnd );
    if ( !pfnApplyParams || !pfnApplyCommon || !pfnApplyMapped || !pfnEffectBegin || !pfnEffectEnd )
        return false;
    if ( effectVt[kEffectSlotBeginPass] == 0u || effectVt[kEffectSlotEndPass] == 0u ||
         !IsMtaExecutableAddress( effectVt[kEffectSlotBeginPass] ) ||
         !IsMtaExecutableAddress( effectVt[kEffectSlotEndPass] ) )
    {
        ReportReplayIssue( ReplayIssueEffectWrapperUnverified,
                           "the effect wrapper's BeginPass/EndPass method-table slots are not executable code addresses, so pass capture is refused" );
        return false;
    }
    using TBeginPassFn = HRESULT ( __stdcall * )( void*, UINT );
    using TEndPassFn = HRESULT ( __stdcall * )( void* );
    auto pfnBeginPass = reinterpret_cast<TBeginPassFn>( effectVt[kEffectSlotBeginPass] );
    auto pfnEndPass = reinterpret_cast<TEndPassFn>( effectVt[kEffectSlotEndPass] );

    const float* mainView = bridge->GetMainViewMatrix();
    const float* mainRevProj = bridge->GetMainRevZProjMatrix();
    // Two depth conventions coexist by design: this slot carries the reversed-Z projection that matches
    // RenderHook's DSV and its GreaterEqual depth state, while DEPTHBUFFER carries a standard-Z copy produced
    // by the bridge's depth convert pass. A shader that mixes the two must convert, and gProjection must not
    // be changed to the standard form without also flipping the depth comparison.
    D3DMATRIX identityMatrix{};
    identityMatrix._11 = 1.0f;
    identityMatrix._22 = 1.0f;
    identityMatrix._33 = 1.0f;
    identityMatrix._44 = 1.0f;
    D3DMATRIX d3dWorld = identityMatrix;
    D3DMATRIX d3dView = identityMatrix;
    D3DMATRIX d3dProj = identityMatrix;
    RwMatrixToD3DMATRIX( pWorldMatrix, d3dWorld );
    // Read view/projection separately so 1 refusal doesnt drop the other; each failed slot falls back to identity.
    bool viewReadOk = true;
    if ( mainView != nullptr )
    {
        std::memcpy( &d3dView, mainView, sizeof( d3dView ) );
    }
    else
    {
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
        if ( FAILED( pDev9->GetTransform( D3DTS_VIEW, &d3dView ) ) )
        {
            d3dView = identityMatrix;
            viewReadOk = false;
        }
    }
    bool projReadOk = true;
    if ( mainRevProj != nullptr )
    {
        std::memcpy( &d3dProj, mainRevProj, sizeof( d3dProj ) );
    }
    else
    {
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
        if ( FAILED( pDev9->GetTransform( D3DTS_PROJECTION, &d3dProj ) ) )
        {
            d3dProj = identityMatrix;
            projReadOk = false;
        }
    }
    const bool transformReadOk = viewReadOk && projReadOk;
    if ( !transformReadOk )
    {
        const char* const message =
            !viewReadOk && !projReadOk
                ? "the camera view and projection transforms could not be read, so the replay uses the identity for both and this draw keeps its place"
                : !viewReadOk
                    ? "the camera view transform could not be read, so the replay uses the identity for it and this draw keeps its place"
                    : "the camera projection transform could not be read, so the replay uses the identity for it and this draw keeps its place";
        ReportReplayIssue( ReplayIssueSceneTransformRead, message );
    }

    if ( transformReadOk && std::isfinite( fMaxDistanceSq ) && fMaxDistanceSq > 0.0f )
    {
        const float camX = -( d3dView._41 * d3dView._11 + d3dView._42 * d3dView._12 + d3dView._43 * d3dView._13 );
        const float camY = -( d3dView._41 * d3dView._21 + d3dView._42 * d3dView._22 + d3dView._43 * d3dView._23 );
        const float camZ = -( d3dView._41 * d3dView._31 + d3dView._42 * d3dView._32 + d3dView._43 * d3dView._33 );

        bool hasSamplePos = false;
        float objX = 0.0f, objY = 0.0f, objZ = 0.0f;
        // Vertices describe the real world-space location, so they are preferred; the matrix translation is
        // the fallback and is a valid position even when it is the origin.
        const size_t inlineVertexBase = static_cast<size_t>( baseGeometry.inlineVertexOffset );
        if ( baseGeometry.hasInlineGeometry && baseGeometry.vertexCount > 0 &&
             inlineVertexBase <= inlineVertexArena.size() &&
             inlineVertexArena.size() - inlineVertexBase >= baseGeometry.vertexCount )
        {
            const RwIm3DVertex* verts = inlineVertexArena.data() + inlineVertexBase;
            const float lx = verts[0].objVertex.x;
            const float ly = verts[0].objVertex.y;
            const float lz = verts[0].objVertex.z;
            objX = lx * d3dWorld._11 + ly * d3dWorld._21 + lz * d3dWorld._31 + d3dWorld._41;
            objY = lx * d3dWorld._12 + ly * d3dWorld._22 + lz * d3dWorld._32 + d3dWorld._42;
            objZ = lx * d3dWorld._13 + ly * d3dWorld._23 + lz * d3dWorld._33 + d3dWorld._43;
            hasSamplePos = true;
        }
        else if ( pSamplePos != nullptr )
        {
            objX = pSamplePos->x;
            objY = pSamplePos->y;
            objZ = pSamplePos->z;
            hasSamplePos = true;
        }
        else if ( pWorldMatrix != nullptr &&
                  ( pWorldMatrix->pos.x != 0.0f || pWorldMatrix->pos.y != 0.0f || pWorldMatrix->pos.z != 0.0f ) )
        {
            objX = pWorldMatrix->pos.x;
            objY = pWorldMatrix->pos.y;
            objZ = pWorldMatrix->pos.z;
            hasSamplePos = true;
        }
        // An identity world matrix is how a pre-transformed static world mesh arrives here: its translation is the
        // map origin for every such mesh, so it says nothing about where the geometry is. Those meshes come with a
        // world-space bounding centre instead, and a draw that has neither keeps its place rather than being culled.

        if ( hasSamplePos )
        {
            const float dx = objX - camX;
            const float dy = objY - camY;
            const float dz = objZ - camZ;
            if ( ( dx * dx + dy * dy + dz * dz ) > fMaxDistanceSq )
                return false;
        }
    }

    // The helpers write the capture baseline straight onto the device and the restore below puts it back, so they are
    // reached only once this call is certain to reach that restore. Called where the capture begins instead, a cull
    // or an unreadable shader item would return with the baseline still applied, and the native draws that follow
    // would run with alpha blending off, depth write on and a compare the content never asked for.
    if ( !EnsureD3D9CaptureHelpers( pDev9 ) )
        return false;

    // Caller state is cached for the capture session; render states and bound textures change between draws so they are
    // re-read every capture, while stage and sampler state is refreshed when external code or the bridge's own D3D9
    // pass sequence can have written the device (InvalidateCaptureState). The restore below keeps the snapshot and its
    // texture references alive.
    bool foundRefreshRefused = false;
    {
        const MtaPerf::ScopedTimer perfFoundRead( MtaPerf::TimerMetric::CaptureFoundRead, perfEnabled );
        if ( !cachedFoundStateValid )
        {
            ReleaseFoundCaptureState9( cachedFoundState );
            const SFoundStateTransferResult foundReadResult = ReadFoundCaptureState9( pDev9, cachedFoundState );
            foundRefreshRefused = foundReadResult.AnyRefused();
            if ( foundReadResult.renderRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundRenderRead,
                                     "a found render state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.renderRefused, foundReadResult.renderFirst );
            }
            if ( foundReadResult.samplerRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundSamplerRead,
                                     "a found sampler state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.samplerRefused, foundReadResult.samplerFirst );
            }
            if ( foundReadResult.stageRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundStageRead,
                                     "a found texture-stage state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.stageRefused, foundReadResult.stageFirst );
            }
            if ( foundReadResult.textureRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundTextureRead,
                                     "a found stage texture could not be read, so the restore leaves the baseline binding in that stage",
                                     foundReadResult.textureRefused, foundReadResult.textureFirst );
            }
            cachedFoundStateValid = true;
        }
        else if ( foundStateAuthoritativeForItem )
        {
            // The Queue item brackets its captures and every completed bracket restored the found state and
            // invalidated this cache on any refusal, so the cached snapshot still names the device state.
            MtaPerf::NoteRefreshSnapshot();
        }
        else
        {
            MtaPerf::NoteRefreshSnapshot();
            const SFoundStateTransferResult renderRead = ReadFoundCaptureRenderStates9( pDev9, cachedFoundState );
            if ( renderRead.renderRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundRenderRead,
                                     "a found render state could not be read, so the restore leaves the baseline in that slot",
                                     renderRead.renderRefused, renderRead.renderFirst );
            }
            const SFoundStateTransferResult textureRead = ReadFoundCaptureTextures9( pDev9, cachedFoundState );
            if ( textureRead.textureRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundTextureRead,
                                     "a found stage texture could not be read, so the restore leaves the baseline binding in that stage",
                                     textureRead.textureRefused, textureRead.textureFirst );
            }
            foundRefreshRefused = renderRead.renderRefused != 0 || textureRead.textureRefused != 0;
        }
    }
    const SFoundCaptureState9& found = cachedFoundState;
    ++g_bridgeCost.captures;
    MtaPerf::Increment( MtaPerf::CounterMetric::Captures );
    if ( isLayer && perfEnabled )
        MtaPerf::Increment( MtaPerf::CounterMetric::CaptureLayers );
    MtaPerf::NoteCaptureStage();
    ++g_bridgeCost.baselineWrites;
    SBaselineWriteResult baselineWrites;
    {
        const MtaPerf::ScopedTimer perfBaseline( MtaPerf::TimerMetric::CaptureBaseline, perfEnabled );
        baselineWrites = ApplyCleanD3D9CaptureBaseline( pDev9, &found );
    }
    if ( baselineWrites.refused != 0 )
    {
        g_bridgeCost.baselineWriteRefusals += baselineWrites.refused;
        // Dont retry refused setters; report the refusal and capture with the slots that did take.
        ReportRefusalDetail( ReplayIssueCaptureBaselineWrite,
                             "a write establishing the capture baseline was refused, so this draw replays on a partly written baseline",
                             baselineWrites.refused, baselineWrites.firstRefused );
    }

    IDirect3DVertexDeclaration9* savedDecl9 = nullptr;
    const HRESULT hrDeclRead = pDev9->GetVertexDeclaration( &savedDecl9 );
    const bool declReadOk = SUCCEEDED( hrDeclRead );
    if ( !declReadOk )
        ReleaseCom( savedDecl9 );
    bool declApplied = false;
    // Im3D vertices carry no normal, so a declaration that exposes one hands the shader a zero vector and the
    // diffuse term collapses to the ambient value. The stock declaration stays in place for that format.
    if ( baseGeometry.vertexFormat != EMtaVertexFormat::Im3D )
    {
        if ( IDirect3DVertexDeclaration9* normalDecl9 = EnsureNormalDeclaration( pDev9 ) )
        {
            const HRESULT hrDeclWrite = pDev9->SetVertexDeclaration( normalDecl9 );
            if ( SUCCEEDED( hrDeclWrite ) )
                declApplied = true;
            else
                ReportRefusalDetail( ReplayIssueDeclarationWrite,
                                     "the normal vertex declaration install was refused, so this capture keeps the caller's declaration",
                                     1, hrDeclWrite );
        }
    }
    if ( declApplied && !declReadOk )
    {
        ReportRefusalDetail( ReplayIssueStateRead,
                             "the caller's vertex declaration could not be read, so the bridge declaration is cleared on hand-back instead of restoring the caller's",
                             1, hrDeclRead );
    }

    bool sunAdded = false;
    DWORD savedAmbient = 0;
    bool ambientChanged = false;
    D3DLIGHT9 savedLight{};
    bool lightChanged = false;
    MtaPerf::ScopedTimer perfSceneOverride( MtaPerf::TimerMetric::CaptureSceneOverride, perfEnabled );
    EnsureSceneSunLight( pDev9, sunAdded, savedAmbient, ambientChanged, savedLight, lightChanged );

    struct OverrideWriteResult
    {
        uint32_t refused = 0;
        HRESULT first = S_OK;
        void recordOverride( HRESULT hr )
        {
            if ( FAILED( hr ) )
            {
                ++refused;
                if ( first == S_OK )
                    first = hr;
            }
        }
    };
    OverrideWriteResult transformWrites;
    transformWrites.recordOverride( pDev9->SetTransform( D3DTS_WORLD, &d3dWorld ) );
    if ( viewReadOk )
        transformWrites.recordOverride( pDev9->SetTransform( D3DTS_VIEW, &d3dView ) );
    if ( projReadOk )
        transformWrites.recordOverride( pDev9->SetTransform( D3DTS_PROJECTION, &d3dProj ) );
    if ( transformWrites.refused != 0 )
    {
        char message[192];
        snprintf( message, sizeof( message ),
                  "%u scene transform writes were refused (first HRESULT 0x%08lX), so the capture scene differs from the requested transforms",
                  transformWrites.refused, static_cast<unsigned long>( transformWrites.first ) );
        ReportReplayIssue( ReplayIssueSceneOverrideWrite, message );
    }

    // Read before it is overwritten so the exit can hand it back. A failed read must not be written back as a guess at
    // the found material, and the override is skipped so the caller's material stays untouched.
    D3DMATERIAL9 savedMaterial9{};
    const HRESULT hrMaterialRead = pDev9->GetMaterial( &savedMaterial9 );
    const bool bMaterialCaptured = SUCCEEDED( hrMaterialRead );
    bool materialOverridden = false;
    if ( !bMaterialCaptured )
    {
        ReportRefusalDetail( ReplayIssueMaterialRead,
                             "the caller's material could not be read, so the capture leaves the caller's material in place instead of applying an unrestorable override",
                             1, hrMaterialRead );
    }
    else
    {
        D3DMATERIAL9 mat9{};
        mat9.Diffuse.r = diffuseColor.red / 255.0f;
        mat9.Diffuse.g = diffuseColor.green / 255.0f;
        mat9.Diffuse.b = diffuseColor.blue / 255.0f;
        mat9.Diffuse.a = diffuseColor.alpha / 255.0f;
        mat9.Ambient = mat9.Diffuse;
        const HRESULT hrMaterialOverride = pDev9->SetMaterial( &mat9 );
        if ( SUCCEEDED( hrMaterialOverride ) )
        {
            materialOverridden = true;
        }
        else
        {
            ReportRefusalDetail( ReplayIssueMaterialOverride,
                                 "the capture material override was refused, so the effect sees the caller's material while the replay constants carry the requested diffuse",
                                 1, hrMaterialOverride );
        }
    }

    // Bind a distinct placeholder token at stage 0 so passes keeping textureState="0,Texture" preserve the mesh SRV.
    OverrideWriteResult tokenBind;
    if ( originalStage0Token9 != nullptr )
        tokenBind.recordOverride( pDev9->SetTexture( 0, originalStage0Token9 ) );
    else
        tokenBind.recordOverride( E_FAIL );
    if ( tokenBind.refused != 0 )
    {
        ReportRefusalDetail( ReplayIssueStage0TokenBind,
                             "the stage-0 placeholder token could not be bound, so capture cannot distinguish a preserved mesh stage from a pass replacement",
                             tokenBind.refused, tokenBind.first );
    }

    OverrideWriteResult layerWrites;
    if ( isLayer )
    {
        const float fSlopeBias = -0.02f;
        const float fDepthBias = -0.00002f;
        DWORD dwSlope = 0, dwBias = 0;
        std::memcpy( &dwSlope, &fSlopeBias, sizeof( DWORD ) );
        std::memcpy( &dwBias, &fDepthBias, sizeof( DWORD ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, dwSlope ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_DEPTHBIAS, dwBias ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ALPHABLENDENABLE, TRUE ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ALPHATESTENABLE, TRUE ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ALPHAREF, 0x01 ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ALPHAFUNC, D3DCMP_GREATER ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ZWRITEENABLE, FALSE ) );
        layerWrites.recordOverride( pDev9->SetRenderState( D3DRS_ZFUNC, D3DCMP_LESSEQUAL ) );
    }
    if ( layerWrites.refused != 0 )
    {
        char message[192];
        snprintf( message, sizeof( message ),
                  "%u layer override render-state writes were refused (first HRESULT 0x%08lX), so this layer does not run with its requested baseline",
                  layerWrites.refused, static_cast<unsigned long>( layerWrites.first ) );
        ReportReplayIssue( ReplayIssueSceneOverrideWrite, message );
    }
    perfSceneOverride.End();

    // An essential override that the device refused makes the pass sequence observe state other than what the record
    // claims, so capture unwinds before applying parameters or beginning the effect.
    const bool essentialOverrideRefused = transformWrites.refused != 0 || !materialOverridden && bMaterialCaptured ||
                                          tokenBind.refused != 0;

    // Restore declaration, light and ambient before passes and from the bracket below; handed-back flag makes 2nd call a no-op.
    bool sceneOverridesHandedBack = false;
    bool sceneOverrideHandbackRefused = false;
    auto restoreSceneOverrides = [&]()
    {
        if ( sceneOverridesHandedBack )
            return;
        sceneOverridesHandedBack = true;
        HRESULT hrFailure = S_OK;
        uint32_t refused = 0;
        auto note = [&hrFailure, &refused]( HRESULT hr )
        {
            if ( FAILED( hr ) )
            {
                ++refused;
                if ( hrFailure == S_OK )
                    hrFailure = hr;
            }
        };
        if ( declApplied )
        {
            if ( declReadOk )
                note( pDev9->SetVertexDeclaration( savedDecl9 ) );
            else
            {
                // Caller declaration unreadable, so clear to null instead of claiming the original was restored.
                note( pDev9->SetVertexDeclaration( nullptr ) );
            }
        }
        ReleaseCom( savedDecl9 );
        if ( sunAdded )
            note( pDev9->LightEnable( 0, FALSE ) );
        if ( lightChanged )
            note( pDev9->SetLight( 0, &savedLight ) );
        if ( ambientChanged )
            note( pDev9->SetRenderState( D3DRS_AMBIENT, savedAmbient ) );
        if ( refused != 0 )
        {
            sceneOverrideHandbackRefused = true;
            g_bridgeCost.baselineRestoreRefusals += refused;
            ReportRefusalDetail( ReplayIssueSceneOverrideHandback,
                                 "a scene override could not be handed back, so the device keeps part of the capture scene state",
                                 refused, hrFailure );
        }
    };

    // Last captured raw values across the passes; restore writes back only entries whose final state can differ.
    DWORD capturedRawRender[_countof( kCaptureRenderStates )]{};
    DWORD capturedRawStage[_countof( kCaptureStageStates )]{};
    DWORD capturedRawSampler[kCaptureSamplerSlotCount][_countof( kCaptureSamplerStates )]{};
    uint64_t capturedRawRenderOk = 0;
    uint32_t capturedRawStageOk = 0;
    uint32_t capturedRawSamplerOk[kCaptureSamplerSlotCount]{};
    // The capture clears every stage texture to null before restoring, so only non-null found bindings differ; a
    // refused clear widens the restore to every known stage binding.
    uint32_t textureRestoreMask = 0;
    for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        if ( found.textureReadOk[s] && found.texture[s] != nullptr )
            textureRestoreMask |= ( 1u << s );
    }
    uint32_t capturedStageMask = 0;
    constexpr uint32_t kAllCaptureSamplerSlotsMask = ( 1u << kCaptureSamplerSlotCount ) - 1u;
    uint32_t textureCleanupRefusals = 0;
    HRESULT textureCleanupFirstRefused = S_OK;
    const auto clearStageTextures = [&]()
    {
        for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
        {
            const DWORD stage = CaptureSamplerSlotStage( s );
            const HRESULT hr = pDev9->SetTexture( stage, nullptr );
            if ( FAILED( hr ) )
            {
                ++textureCleanupRefusals;
                if ( SUCCEEDED( textureCleanupFirstRefused ) )
                    textureCleanupFirstRefused = hr;
            }
        }
    };

    // Restore found state, then transforms and material separately; refused writes counted apart from write/restore counts.
    auto restoreCaptureBracket = [&]()
    {
        const MtaPerf::ScopedTimer perfRestore( MtaPerf::TimerMetric::CaptureRestore, perfEnabled );
        ++g_bridgeCost.baselineRestores;
        restoreSceneOverrides();
        // Layer captures override these render states before the effect begins, and the effect's End hands the device
        // back at that overridden Begin state. A during-pass read equal to found cannot prove those slots end at found,
        // so their raw-ok bits are dropped and the restore writes found unconditionally.
        uint64_t restoreRawRenderOk = capturedRawRenderOk;
        if ( isLayer )
        {
            static const D3DRENDERSTATETYPE kLayerOverriddenStates[] = {
                D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_DEPTHBIAS, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
                D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC
            };
            for ( D3DRENDERSTATETYPE state : kLayerOverriddenStates )
            {
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                    restoreRawRenderOk &= ~( 1ull << idx );
            }
        }
        uint32_t restoreTextureMask = textureRestoreMask;
        if ( textureCleanupRefusals != 0 )
        {
            for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
            {
                if ( found.textureReadOk[s] )
                    restoreTextureMask |= ( 1u << s );
            }
        }
        const SFoundStateTransferResult restored = RestoreFoundCaptureStateDifferences(
            pDev9, found, capturedRawRender, restoreRawRenderOk, capturedRawStage, capturedRawStageOk,
            &capturedRawSampler[0][0], capturedRawSamplerOk, capturedStageMask, restoreTextureMask );
        if ( restored.renderRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.renderRefused;
            ReportRefusalDetail( ReplayIssueFoundRenderRestore,
                                 "a found render state could not be written back, so the device keeps the capture value in that slot",
                                 restored.renderRefused, restored.renderFirst );
        }
        if ( restored.samplerRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.samplerRefused;
            ReportRefusalDetail( ReplayIssueFoundSamplerRestore,
                                 "a found sampler state could not be written back, so the device keeps the capture value in that slot",
                                 restored.samplerRefused, restored.samplerFirst );
        }
        if ( restored.stageRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.stageRefused;
            ReportRefusalDetail( ReplayIssueFoundStageRestore,
                                 "a found texture-stage state could not be written back, so the device keeps the capture value in that slot",
                                 restored.stageRefused, restored.stageFirst );
        }
        if ( restored.textureRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.textureRefused;
            ReportRefusalDetail( ReplayIssueFoundTextureRestore,
                                 "a found stage texture could not be written back, so that stage keeps the capture binding",
                                 restored.textureRefused, restored.textureFirst );
        }
        if ( textureCleanupRefusals != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += textureCleanupRefusals;
            ReportRefusalDetail( ReplayIssueFoundTextureRestore,
                                 "a stage texture could not be cleared while handing the capture back, so the restore retries every known stage binding",
                                 textureCleanupRefusals, textureCleanupFirstRefused );
        }
        if ( bMaterialCaptured )
        {
            if ( materialOverridden )
            {
                const HRESULT hrMaterial = pDev9->SetMaterial( &savedMaterial9 );
                if ( FAILED( hrMaterial ) )
                {
                    ++g_bridgeCost.baselineRestoreRefusals;
                    ReportRefusalDetail( ReplayIssueMaterialRestore,
                                         "the found material could not be written back, so the device keeps the capture material",
                                         1, hrMaterial );
                }
            }
        }
        if ( FAILED( bridge->RestoreMainD3D9Transforms( pDev9 ) ) )
            ++g_bridgeCost.baselineRestoreRefusals;
        // A refused read or write leaves the cached snapshot no longer matching the device; drop it so the next
        // capture rebuilds the caller-state snapshot instead of filtering baseline and restore writes against stale data.
        if ( foundRefreshRefused || baselineWrites.refused != 0 || restored.AnyRefused() || textureCleanupRefusals != 0 ||
             sceneOverrideHandbackRefused || essentialOverrideRefused )
        {
            MtaPerf::NoteInvalidation( MtaPerf::InvalidationSite::RefusedCapture );
            InvalidateFoundState();
        }
        if ( cachedFoundStateValid )
            foundStateAuthoritativeForItem = true;
    };

    bool capturedAny = false;
    const size_t queuedDrawsBefore = queuedDraws.size();
    const size_t vsConstBefore = vsConstArena.size();
    const size_t psConstBefore = psConstArena.size();
    bool passOpen = false;
    bool effectOpen = false;
    IDirect3DVertexShader9* pVS9 = nullptr;
    IDirect3DPixelShader9* pPS9 = nullptr;
    const auto rollbackPartialPass = [&]()
    {
        while ( queuedDraws.size() > queuedDrawsBefore )
        {
            CapturedPassDraw& partial = queuedDraws.back();
            ReleaseCom( partial.vb );
            ReleaseCom( partial.ib );
            for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
                ReleaseCom( partial.srvs[s] );
            queuedDraws.pop_back();
        }
        if ( vsConstArena.size() > vsConstBefore )
            vsConstArena.resize( vsConstBefore );
        if ( psConstArena.size() > psConstBefore )
            psConstArena.resize( psConstBefore );
        capturedRawRenderOk = 0;
        capturedRawStageOk = 0;
        for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
            capturedRawSamplerOk[s] = 0;
        capturedStageMask = kAllCaptureSamplerSlotsMask;
    };
    bool captureFinished = false;
    bool cleanupFailed = false;
    auto finishCapture = [&]( bool rollback ) noexcept -> bool
    {
        if ( passOpen )
        {
            passOpen = false;
            try { pfnEndPass( pEffectObj ); } catch ( ... ) { cleanupFailed = true; }
        }
        if ( effectOpen )
        {
            effectOpen = false;
            try { MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap ); } catch ( ... ) { cleanupFailed = true; }
        }
        try { clearStageTextures(); } catch ( ... ) { cleanupFailed = true; }
        try { pDev9->SetVertexShader( nullptr ); } catch ( ... ) { cleanupFailed = true; }
        try { pDev9->SetPixelShader( nullptr ); } catch ( ... ) { cleanupFailed = true; }
        IDirect3DVertexShader9* pVs = pVS9;
        pVS9 = nullptr;
        try { ReleaseCom( pVs ); } catch ( ... ) { cleanupFailed = true; }
        IDirect3DPixelShader9* pPs = pPS9;
        pPS9 = nullptr;
        try { ReleaseCom( pPs ); } catch ( ... ) { cleanupFailed = true; }
        if ( rollback )
        {
            try { rollbackPartialPass(); } catch ( ... ) { cleanupFailed = true; }
        }
        if ( !captureFinished )
        {
            try { restoreCaptureBracket(); } catch ( ... ) { cleanupFailed = true; }
        }
        captureFinished = true;
        return !cleanupFailed;
    };
    auto unwindCapture = [&]() noexcept { finishCapture( true ); };
    CaptureUnwindGuard<decltype(unwindCapture)> captureUnwindGuard( unwindCapture, captureFinished );

    if ( essentialOverrideRefused )
    {
        capturedRawRenderOk = 0;
        capturedRawStageOk = 0;
        for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
            capturedRawSamplerOk[s] = 0;
        capturedStageMask = kAllCaptureSamplerSlotsMask;
        if ( !finishCapture( true ) )
        {
            try
            {
                ReportReplayIssue( ReplayIssueEffectCallException,
                                   "a capture cleanup call raised an exception while unwinding the essential-override refusal, so the found-state restore was attempted but may be incomplete" );
            }
            catch ( ... )
            {
            }
        }
        return false;
    }

    struct EffectCallScope
    {
        bool& active;
        explicit EffectCallScope( bool& flag ) : active( flag ) { active = true; }
        ~EffectCallScope() { active = false; }
    } effectCallScope( effectCallActive );

    try
    {
    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyParams ), pShaderInst );
    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyCommon ), pEffectWrap );
    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyMapped ), pEffectWrap );

    // The declaration, light and ambient above exist only so the parameters just applied see them. The draw fetches
    // through the game's own layout and lights, so each one is handed back before any pass runs.
    restoreSceneOverrides();

    unsigned int numPasses = 0;
    // The runtime validated the wrapper as forwarding to the documented ID3DXEffect Begin(UINT*, DWORD)/End()
    // signature before exposing these entry points.
    const HRESULT hrBegin = MtaCallBeginThisCall( reinterpret_cast<void*>( pfnEffectBegin ), pEffectWrap, &numPasses,
                                                  kMtaD3DXFXDoNotSaveShaderState );
    effectOpen = SUCCEEDED( hrBegin );
    if ( FAILED( hrBegin ) )
    {
        ReportRefusalDetail( ReplayIssueEffectBegin,
                             "the effect Begin call was refused, so the item's effect passes were not captured",
                             1, hrBegin );
    }
    if ( SUCCEEDED( hrBegin ) && numPasses == 0 )
    {
        // A Begin that succeeded has to be closed even when the active technique holds no passes, or the effect
        // stays inside its Begin block and refuses every later Begin.
        const HRESULT hrEnd = MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap );
        effectOpen = false;
        if ( FAILED( hrEnd ) )
            ReportRefusalDetail( ReplayIssuePassEnd,
                                 "the effect End call after a zero-pass Begin was refused, so the effect may remain inside its Begin block",
                                 1, hrEnd );
    }
    if ( FAILED( hrBegin ) || numPasses == 0 )
    {
        // ApplyParams/ApplyCommon/ApplyMapped already ran, so every found slot is written back on this error path.
        capturedStageMask = kAllCaptureSamplerSlotsMask;
        if ( !finishCapture( false ) )
        {
            try
            {
                ReportReplayIssue( ReplayIssueEffectCallException,
                                   "a capture cleanup call raised an exception while unwinding the early effect return, so the capture is refused and the found-state restore was attempted" );
            }
            catch ( ... )
            {
            }
        }
        return false;
    }

    ID3D11ShaderResourceView* origMeshSRV = nullptr;
    if ( pOriginalRaster != nullptr )
    {
        CD3D1XBaseTexture* baseTex = GetD3D1XRaster( pOriginalRaster )->resourse;
        auto* viewable = dynamic_cast<ID3D1XShaderViewable*>( baseTex );
        if ( viewable != nullptr )
            origMeshSRV = viewable->GetShaderResourceView();
    }
    IDirect3DTexture9* savedDepthTex9 = bridge->GetSavedSceneDepthTex9();

    for ( unsigned int pass = 0; pass < numPasses; ++pass )
    {
        pVS9 = nullptr;
        pPS9 = nullptr;
        bool passBegun = false;
        const HRESULT hrPassBegin = pfnBeginPass( pEffectObj, pass );
        if ( FAILED( hrPassBegin ) )
        {
            // Capture stops at the refused pass; log the pass index so a shorter replay is explained.
            std::ostringstream text;
            text << "the effect pass " << pass << " of " << numPasses
                 << " could not be begun, so the passes after it are not captured";
            ReportReplayIssue( ReplayIssuePassBegin, text.str().c_str() );
            // A partly applied pass leaves the final state unknown, so restore writes every found entry back.
            capturedRawRenderOk = 0;
            capturedRawStageOk = 0;
            for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
                capturedRawSamplerOk[s] = 0;
            capturedStageMask = kAllCaptureSamplerSlotsMask;
            break;
        }
        passBegun = true;
        passOpen = true;

        // Refused shader read leaves null like fixed-function, so drop the pass instead of synthesizing the wrong body.
        const bool shadersRead = SUCCEEDED( pDev9->GetVertexShader( &pVS9 ) ) &&
                                 SUCCEEDED( pDev9->GetPixelShader( &pPS9 ) );
        if ( !shadersRead )
            ReportReplayIssue( ReplayIssueShaderObjectRead,
                               "the pass's shader objects could not be read, so the pass is not captured" );

        ID3D11VertexShader* dx11VS = nullptr;
        ID3D11InputLayout* dx11IL = nullptr;
        ID3D11PixelShader* dx11PS = nullptr;
        uint32_t psColorMask = 0xFFFFFFFFu;
        uint32_t psSamplerMask = 0xFFFFu;
        uint32_t vsSamplerMask = 0xFu;
        MtaShaderConstantUsage vsUsage;
        MtaShaderConstantUsage psUsage;
        bool compiled = shadersRead &&
                        GetOrCompileVS( pVS9, baseGeometry.vertexFormat, dx11VS, dx11IL, &vsSamplerMask, &vsUsage ) &&
                        GetOrCompilePS( pPS9, dx11PS, &psColorMask, &psSamplerMask, &psUsage );
        if ( compiled && pPS9 == nullptr )
        {
            // The synthesized fixed-function PS reproduces stage 0 only; an enabled stage above 0 cannot be
            // represented, so report it and refuse the pass instead of silently dropping those stages.
            bool fixedFunctionMultiStage = false;
            for ( DWORD stage = 1; stage < kCaptureStageCount; ++stage )
            {
                DWORD colorOp = D3DTOP_DISABLE;
                DWORD alphaOp = D3DTOP_DISABLE;
                const bool colorRead = SUCCEEDED( pDev9->GetTextureStageState( stage, D3DTSS_COLOROP, &colorOp ) );
                const bool alphaRead = SUCCEEDED( pDev9->GetTextureStageState( stage, D3DTSS_ALPHAOP, &alphaOp ) );
                if ( !colorRead || !alphaRead )
                {
                    char message[192];
                    snprintf( message, sizeof( message ),
                              "fixed-function texture stage %lu state could not be read, so the synthesized replay shader cannot prove stages above 0 are disabled and the pass is refused",
                              static_cast<unsigned long>( stage ) );
                    ReportReplayIssue( ReplayIssueFixedFunctionMultiStage, message );
                    fixedFunctionMultiStage = true;
                    break;
                }
                if ( colorOp != D3DTOP_DISABLE || alphaOp != D3DTOP_DISABLE )
                {
                    char message[192];
                    snprintf( message, sizeof( message ),
                              "fixed-function texture stage %lu is enabled (colorOp=%lu alphaOp=%lu), but the synthesized replay shader supports only stage 0, so the pass is refused",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( colorOp ),
                              static_cast<unsigned long>( alphaOp ) );
                    ReportReplayIssue( ReplayIssueFixedFunctionMultiStage, message );
                    fixedFunctionMultiStage = true;
                    break;
                }
            }
            if ( fixedFunctionMultiStage )
                compiled = false;
        }

        if ( compiled )
        {
            // Build the record in place; copying a local would duplicate its 20 bindings/samplers and state keys.
            queuedDraws.push_back( baseGeometry );
            CapturedPassDraw& cap = queuedDraws.back();
            if ( cap.vb != nullptr ) cap.vb->AddRef();
            if ( cap.ib != nullptr ) cap.ib->AddRef();
            cap.vsConstOffset = 0xFFFFFFFFu;
            cap.vsConstSize = 0u;
            cap.psConstOffset = 0xFFFFFFFFu;
            cap.psConstSize = 0u;
            cap.dx11VS = dx11VS;
            cap.dx11IL = dx11IL;
            cap.dx11PS = dx11PS;
            cap.writesColorMask = psColorMask;
            // PS bits 0-15 name ordinary sampler stages s0-s15; VS bits 0-3 name the four vertex-texture special
            // stages 257-260 and are stored in unified slots 16-19. Stage 0 is always kept for the placeholder token
            // and fixed-function path.
            cap.psSamplerMask = static_cast<uint16_t>( ( psSamplerMask & 0xFFFFu ) | 1u );
            cap.vsSamplerMask = static_cast<uint16_t>( vsSamplerMask & 0xFu );
            const uint32_t usedSlotMask = static_cast<uint32_t>( cap.psSamplerMask ) |
                                          ( static_cast<uint32_t>( cap.vsSamplerMask ) << kCaptureVsSamplerSlotBase );

            // Reserve only the byte prefix the compiled shaders can read directly in the compact frame arena; the
            // D3D9 reads write into that reservation, avoiding a full-struct stack zero and a second insert copy.
            const UINT vsConstBytes = ComputeUsedVSConstantBytes( vsUsage, pVS9 == nullptr );
            const UINT psConstBytes = ComputeUsedPSConstantBytes( psUsage, pPS9 == nullptr );
            const size_t vsConstBase = vsConstArena.size();
            const size_t psConstBase = psConstArena.size();
            if ( vsConstBytes != 0u )
                vsConstArena.resize( vsConstBase + vsConstBytes, 0u );
            if ( psConstBytes != 0u )
                psConstArena.resize( psConstBase + psConstBytes, 0u );
            unsigned char* const vsArena = vsConstBytes != 0u ? vsConstArena.data() + vsConstBase : nullptr;
            unsigned char* const psArena = psConstBytes != 0u ? psConstArena.data() + psConstBase : nullptr;
            const auto vsField = [vsArena, vsConstBytes]( size_t offset, size_t length ) -> unsigned char*
            {
                return vsArena != nullptr && offset <= vsConstBytes && length <= vsConstBytes - offset
                           ? vsArena + offset
                           : nullptr;
            };
            const auto psField = [psArena, psConstBytes]( size_t offset, size_t length ) -> unsigned char*
            {
                return psArena != nullptr && offset <= psConstBytes && length <= psConstBytes - offset
                           ? psArena + offset
                           : nullptr;
            };
            const auto clearArenaBytes = []( unsigned char* base, size_t payload, size_t offset, size_t length )
            {
                if ( base == nullptr || offset >= payload )
                    return;
                const size_t available = payload - offset;
                std::memset( base + offset, 0, (std::min)( length, available ) );
            };
            const size_t vsVcOffset = offsetof( MtaVSConstantsCB, vc );
            const size_t vsViOffset = offsetof( MtaVSConstantsCB, vi );
            const size_t psPcOffset = offsetof( MtaPSConstantsCB, pc );
            const size_t psPiOffset = offsetof( MtaPSConstantsCB, pi );
            float* const vsVc = vsField( vsVcOffset, 16u ) != nullptr
                                    ? reinterpret_cast<float*>( vsArena + vsVcOffset ) : nullptr;
            int* const vsVi = vsField( vsViOffset, 16u ) != nullptr
                                  ? reinterpret_cast<int*>( vsArena + vsViOffset ) : nullptr;
            float* const psPc = psField( psPcOffset, 16u ) != nullptr
                                    ? reinterpret_cast<float*>( psArena + psPcOffset ) : nullptr;
            int* const psPi = psField( psPiOffset, 16u ) != nullptr
                                  ? reinterpret_cast<int*>( psArena + psPiOffset ) : nullptr;
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::CapturePasses );

            // Only the constant runs the compiled shaders read are fetched; an unproven range or fixed-function
            // shader keeps the full table read. A refused read clears that table, except the pixel float path still
            // retries the floor prefix and lowers its budget when that succeeds.
            {
                const MtaPerf::ScopedTimer perfVsConst( MtaPerf::TimerMetric::CaptureVsConstants, perfEnabled );
                const UsedFloatRunReadResult vsFloat = ReadUsedFloatRuns( vsUsage, 256u, 256u, vsVc,
                    [pDev9]( UINT start, float* data, UINT count ) { return pDev9->GetVertexShaderConstantF( start, data, count ); } );
                if ( !vsFloat.ok() )
                {
                    clearArenaBytes( vsArena, vsConstBytes, vsVcOffset, sizeof( MtaVSConstantsCB::vc ) );
                    ReportReplayIssue( ReplayIssueVSFloatConstantRead,
                                       "the vertex shader float constants could not be read, so the replay runs with them cleared" );
                }
                const bool vsIntOk = ReadUsedIntRuns( vsUsage, 16u, vsVi,
                    [pDev9]( UINT start, int* data, UINT count ) { return pDev9->GetVertexShaderConstantI( start, data, count ); } );
                if ( !vsIntOk )
                {
                    clearArenaBytes( vsArena, vsConstBytes, vsViOffset, sizeof( MtaVSConstantsCB::vi ) );
                    ReportReplayIssue( ReplayIssueVSIntConstantRead,
                                       "the vertex shader integer constants could not be read, so the replay runs with them cleared" );
                }
                uint32_t vbMask = 0;
                if ( !ReadUsedBoolMask( vsUsage,
                        [pDev9]( UINT start, BOOL* data, UINT count ) { return pDev9->GetVertexShaderConstantB( start, data, count ); },
                        vbMask ) )
                    ReportReplayIssue( ReplayIssueVSBoolConstantRead,
                                       "the vertex shader boolean constants could not be read, so the replay runs with them taken as false" );
                if ( unsigned char* vbDst = vsField( offsetof( MtaVSConstantsCB, vbMask ), sizeof( MtaVSConstantsCB::vbMask ) ) )
                {
                    std::memcpy( vbDst, &vbMask, sizeof( vbMask ) );
                    std::memset( vbDst + sizeof( vbMask ), 0, sizeof( MtaVSConstantsCB::vbMask ) - sizeof( vbMask ) );
                }
            }

            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, worldMat ), sizeof( MtaVSConstantsCB::worldMat ) ) )
                std::memcpy( dst, &d3dWorld, sizeof( d3dWorld ) );
            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, viewMat ), sizeof( MtaVSConstantsCB::viewMat ) ) )
                std::memcpy( dst, &d3dView, sizeof( d3dView ) );
            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, projMat ), sizeof( MtaVSConstantsCB::projMat ) ) )
                std::memcpy( dst, &d3dProj, sizeof( d3dProj ) );
            // Render, stage and sampler state are read live every capture: any of them can vary between draws that
            // share one effect/pass.
            DWORD rawRender[_countof( kCaptureRenderStates )]{};
            DWORD rawStage[_countof( kCaptureStageStates )]{};
            DWORD rawSampler[kCaptureSamplerSlotCount][_countof( kCaptureSamplerStates )]{};
            uint64_t rawRenderOk = 0;
            uint32_t rawStageOk = 0;
            uint32_t rawSamplerOk[kCaptureSamplerSlotCount]{};
            // A failed read keeps its default and is reported once.
            auto probeRS = [this, pDev9, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD* out ) -> bool
            {
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                const HRESULT hrRead = pDev9->GetRenderState( state, out );
                if ( FAILED( hrRead ) )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "render state %lu could not be read (HRESULT 0x%08lX), so its capture carries the default",
                              static_cast<unsigned long>( state ), static_cast<unsigned long>( hrRead ) );
                    ReportReplayIssue( ReplayIssueStateRead, message );
                    return false;
                }
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = *out;
                    rawRenderOk |= ( 1ull << idx );
                }
                return true;
            };
            auto probeTSS = [this, pDev9, &rawStage, &rawStageOk, perfEnabled]( DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* out ) -> bool
            {
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassStageGetCalls );
                const HRESULT hrRead = pDev9->GetTextureStageState( stage, type, out );
                if ( FAILED( hrRead ) )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "texture stage %lu state %lu could not be read (HRESULT 0x%08lX), so its capture carries the default",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( type ),
                              static_cast<unsigned long>( hrRead ) );
                    ReportReplayIssue( ReplayIssueStageStateRead, message );
                    return false;
                }
                if ( stage == 0 )
                {
                    const int idx = CaptureStageStateIndex( type );
                    if ( idx >= 0 )
                    {
                        rawStage[idx] = *out;
                        rawStageOk |= ( 1u << idx );
                    }
                }
                return true;
            };
            auto readEachDraw = [this, pDev9, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
            {
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                const HRESULT hrRead = pDev9->GetRenderState( state, &dwScratch );
                if ( FAILED( hrRead ) )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "per-draw render state %lu could not be read (HRESULT 0x%08lX), so its capture carries the default",
                              static_cast<unsigned long>( state ), static_cast<unsigned long>( hrRead ) );
                    ReportReplayIssue( ReplayIssueStateRead, message );
                    return false;
                }
                out = dwScratch;
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = dwScratch;
                    rawRenderOk |= ( 1ull << idx );
                }
                return true;
            };

            // World, view, projection and texture matrices are produced per draw and read every capture.
            D3DMATRIX texMat0 = identityMatrix;
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
            if ( FAILED( pDev9->GetTransform( D3DTS_TEXTURE0, &texMat0 ) ) )
            {
                texMat0 = identityMatrix;
                ReportReplayIssue( ReplayIssueTextureTransformRead,
                                   "the texture transform could not be read, so its capture carries the identity" );
            }
            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, texMat0 ), sizeof( MtaVSConstantsCB::texMat0 ) ) )
                std::memcpy( dst, &texMat0, sizeof( texMat0 ) );
            const float matDiffuse[4] = { diffuseColor.red / 255.0f, diffuseColor.green / 255.0f,
                                           diffuseColor.blue / 255.0f, diffuseColor.alpha / 255.0f };
            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, matDiffuse ), sizeof( MtaVSConstantsCB::matDiffuse ) ) )
                std::memcpy( dst, matDiffuse, sizeof( matDiffuse ) );
            DWORD ttff = D3DTTFF_DISABLE;
            probeTSS( 0, D3DTSS_TEXTURETRANSFORMFLAGS, &ttff );
            const float ffControl[4] = {
                ( cap.vertexFormat == EMtaVertexFormat::Skin ) ? 1.0f : 0.0f,
                ( ttff != D3DTTFF_DISABLE ) ? 1.0f : 0.0f,
                0.0f, 0.0f
            };
            if ( unsigned char* dst = vsField( offsetof( MtaVSConstantsCB, ffControl ), sizeof( MtaVSConstantsCB::ffControl ) ) )
                std::memcpy( dst, ffControl, sizeof( ffControl ) );

            // A failed run above the 32-constant floor does not prove the device's prefix capability is smaller; probe
            // the floor prefix first and lower the device-wide budget only when the prefix itself cannot be read.
            {
                const MtaPerf::ScopedTimer perfPsConst( MtaPerf::TimerMetric::CapturePsConstants, perfEnabled );
                const UINT psConstsToRead = (std::min)( psFloatConstCount9, kPsFloatConstBudgetMax );
                auto getPsFloat = [pDev9]( UINT start, float* data, UINT count ) { return pDev9->GetPixelShaderConstantF( start, data, count ); };
                if ( pPS9 != nullptr )
                {
                    const UsedFloatRunReadResult psFloat =
                        ReadUsedFloatRuns( psUsage, 224u, psConstsToRead, psPc, getPsFloat );
                    if ( psFloat.getterFailed() )
                    {
                        // Failed runs were cleared by the helper. Keep the F7 high-run floor probe for actual getter
                        // refusals, disclose every failed run, and keep budget-limited skips separate from getter errors.
                        const bool highRunOnly = psUsage.rangesProven && !psUsage.fullFloat &&
                                                 psFloat.firstFailedStart >= kPsFloatConstBudgetMin;
                        if ( highRunOnly )
                        {
                            float floorProbe[kPsFloatConstBudgetMin][4]{};
                            const UINT probeCount = (std::min)( psConstsToRead, kPsFloatConstBudgetMin );
                            const HRESULT hrFloor = pDev9->GetPixelShaderConstantF( 0, &floorProbe[0][0], probeCount );
                            if ( SUCCEEDED( hrFloor ) )
                            {
                                if ( psPc != nullptr )
                                {
                                    const size_t pcAvailable = psConstBytes > psPcOffset ? psConstBytes - psPcOffset : 0u;
                                    std::memcpy( psPc, &floorProbe[0][0],
                                                 (std::min)( static_cast<size_t>( probeCount ) * 16u, pcAvailable ) );
                                }
                                char message[256];
                                snprintf( message, sizeof( message ),
                                          "%u pixel shader float constant run(s) starting at c%u could not be read while the c0..c%u prefix succeeds, so those runs stay zero and the device budget is unchanged",
                                          psFloat.failedRuns, psFloat.firstFailedStart, probeCount - 1u );
                                ReportReplayIssue( ReplayIssuePSFloatRunRead, message );
                            }
                            else
                            {
                                clearArenaBytes( psArena, psConstBytes, psPcOffset, sizeof( MtaPSConstantsCB::pc ) );
                                psFloatConstCount9 = kPsFloatConstBudgetMin;
                                ReportReplayIssue( ReplayIssuePSFloatConstantRead,
                                                   "the pixel shader float prefix probe was refused, so the device budget is lowered to the floor and the replay runs with the floats cleared" );
                            }
                        }
                        else
                        {
                            clearArenaBytes( psArena, psConstBytes, psPcOffset, sizeof( MtaPSConstantsCB::pc ) );
                            bool floorOk = false;
                            if ( psConstsToRead > kPsFloatConstBudgetMin )
                            {
                                float floorProbe[kPsFloatConstBudgetMin][4]{};
                                const HRESULT hrFloor = pDev9->GetPixelShaderConstantF( 0, &floorProbe[0][0], kPsFloatConstBudgetMin );
                                floorOk = SUCCEEDED( hrFloor );
                                psFloatConstCount9 = kPsFloatConstBudgetMin;
                                if ( floorOk )
                                {
                                    if ( psPc != nullptr )
                                    {
                                        const size_t pcAvailable = psConstBytes > psPcOffset ? psConstBytes - psPcOffset : 0u;
                                        std::memcpy( psPc, &floorProbe[0][0],
                                                     (std::min)( static_cast<size_t>( kPsFloatConstBudgetMin ) * 16u, pcAvailable ) );
                                    }
                                    ReportReplayIssue( ReplayIssuePSFloatConstantRead,
                                                       "the pixel shader float read failed above the 32-constant floor, so the device budget is lowered to the floor and the prefix is kept" );
                                }
                            }
                            if ( !floorOk )
                            {
                                clearArenaBytes( psArena, psConstBytes, psPcOffset, sizeof( MtaPSConstantsCB::pc ) );
                                psFloatConstCount9 = kPsFloatConstBudgetMin;
                                ReportReplayIssue( ReplayIssuePSFloatConstantRead,
                                                   "the pixel shader float constants could not be read, so the replay runs with them cleared" );
                            }
                        }
                    }
                    if ( psFloat.budgetLimited() && psFloatConstCount9 >= psConstsToRead )
                    {
                        char message[240];
                        const bool usageKnown = psUsage.rangesProven && !psUsage.fullFloat;
                        if ( usageKnown )
                        {
                            snprintf( message, sizeof( message ),
                                      "pixel shader used %u float constant(s) above the active %u-register budget (first skipped c%u), so the covered prefix is kept and those constants run with cleared values",
                                      psFloat.budgetLimitedCount, psConstsToRead, psFloat.firstBudgetSkipped );
                        }
                        else
                        {
                            snprintf( message, sizeof( message ),
                                      "pixel shader float constant usage is unproven or not bounded to fewer registers, so %u register(s) above the active %u-register budget (first skipped c%u) are left cleared while the covered prefix is kept",
                                      psFloat.budgetLimitedCount, psConstsToRead, psFloat.firstBudgetSkipped );
                        }
                        ReportReplayIssue( ReplayIssuePSFloatRunRead, message );
                    }
                    const bool psIntOk = ReadUsedIntRuns( psUsage, 16u, psPi,
                        [pDev9]( UINT start, int* data, UINT count ) { return pDev9->GetPixelShaderConstantI( start, data, count ); } );
                    if ( !psIntOk )
                    {
                        clearArenaBytes( psArena, psConstBytes, psPiOffset, sizeof( MtaPSConstantsCB::pi ) );
                        ReportReplayIssue( ReplayIssuePSIntConstantRead,
                                           "the pixel shader integer constants could not be read, so the replay runs with them cleared" );
                    }
                    uint32_t pbMask = 0;
                    if ( !ReadUsedBoolMask( psUsage,
                            [pDev9]( UINT start, BOOL* data, UINT count ) { return pDev9->GetPixelShaderConstantB( start, data, count ); },
                            pbMask ) )
                        ReportReplayIssue( ReplayIssuePSBoolConstantRead,
                                           "the pixel shader boolean constants could not be read, so the replay runs with them taken as false" );
                    if ( unsigned char* pbDst = psField( offsetof( MtaPSConstantsCB, pbMask ), sizeof( MtaPSConstantsCB::pbMask ) ) )
                    {
                        std::memcpy( pbDst, &pbMask, sizeof( pbMask ) );
                        std::memset( pbDst + sizeof( pbMask ), 0, sizeof( MtaPSConstantsCB::pbMask ) - sizeof( pbMask ) );
                    }
                }
            }

            DWORD dwTFactor = 0xFFFFFFFF;
            readEachDraw( D3DRS_TEXTUREFACTOR, dwTFactor );
            const float tfactor[4] = {
                ( ( dwTFactor >> 16 ) & 0xFF ) / 255.0f,
                ( ( dwTFactor >> 8 ) & 0xFF ) / 255.0f,
                ( dwTFactor & 0xFF ) / 255.0f,
                ( ( dwTFactor >> 24 ) & 0xFF ) / 255.0f
            };

            DWORD dwAlphaTest = FALSE, dwAlphaFunc = D3DCMP_ALWAYS, dwAlphaRef = 0, dwColorWrite = 0xF;
            probeRS( D3DRS_ALPHATESTENABLE, &dwAlphaTest );
            probeRS( D3DRS_ALPHAFUNC, &dwAlphaFunc );
            probeRS( D3DRS_ALPHAREF, &dwAlphaRef );
            probeRS( D3DRS_COLORWRITEENABLE, &dwColorWrite );
            const float fAlphaRef = ( (std::min)( 255u, static_cast<unsigned int>( dwAlphaRef ) ) ) / 255.0f;
            uint32_t alphaRefBits = 0;
            std::memcpy( &alphaRefBits, &fAlphaRef, sizeof( uint32_t ) );
            uint32_t alphaMeta[4] = { dwAlphaTest ? 1u : 0u, dwAlphaFunc, alphaRefBits, 0u };
            // The colour write mask is not written into the constant block: the shaders here read x, y and z only,
            // and the mask travels to the blend state through blendKey.writeMask further down.

            DWORD cOp = 4, cA1 = 2, cA2 = 0, aOp = 4, aA1 = 2, aA2 = 0;
            probeTSS( 0, D3DTSS_COLOROP, &cOp );
            probeTSS( 0, D3DTSS_COLORARG1, &cA1 );
            probeTSS( 0, D3DTSS_COLORARG2, &cA2 );
            probeTSS( 0, D3DTSS_ALPHAOP, &aOp );
            probeTSS( 0, D3DTSS_ALPHAARG1, &aA1 );
            probeTSS( 0, D3DTSS_ALPHAARG2, &aA2 );
            uint32_t ffStage0[4] = { cOp, cA1, cA2, 0u };
            uint32_t ffStage1[4] = { aOp, aA1, aA2, 0u };

            // Read sampler state before mirroring so D3DSAMP_SRGBTEXTURE selects the mirror's sRGB SRV variant.
            // Same scratch rule as the render states below: a failed sampler read assigns nothing, so the field
            // keeps its own type's default instead of the value read for the field above it.
            auto readSampler = [this, pDev9, &rawSampler, &rawSamplerOk, perfEnabled]( DWORD slot, D3DSAMPLERSTATETYPE type, DWORD& out ) -> bool
            {
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassSamplerGetCalls );
                const DWORD stage = CaptureSamplerSlotStage( slot );
                const HRESULT hrRead = pDev9->GetSamplerState( stage, type, &dwScratch );
                if ( FAILED( hrRead ) )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "sampler stage %lu state %lu could not be read (HRESULT 0x%08lX), so its capture carries the default",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( type ),
                              static_cast<unsigned long>( hrRead ) );
                    ReportReplayIssue( ReplayIssueSamplerRead, message );
                    return false;
                }
                out = dwScratch;
                if ( slot < kCaptureSamplerSlotCount )
                {
                    const int idx = CaptureSamplerStateIndex( type );
                    if ( idx >= 0 )
                    {
                        rawSampler[slot][idx] = dwScratch;
                        rawSamplerOk[slot] |= ( 1u << idx );
                    }
                }
                return true;
            };
            capturedStageMask |= usedSlotMask;
            for ( DWORD slot = 0; slot < kCaptureSamplerSlotCount; ++slot )
            {
                if ( ( usedSlotMask & ( 1u << slot ) ) == 0 )
                    continue;
                const DWORD stage = CaptureSamplerSlotStage( slot );
                DWORD v = 0;
                if ( readSampler( slot, D3DSAMP_MINFILTER, v ) ) cap.samplers[slot].minFilter = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_MAGFILTER, v ) ) cap.samplers[slot].magFilter = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_MIPFILTER, v ) ) cap.samplers[slot].mipFilter = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_ADDRESSU, v ) )  cap.samplers[slot].addrU = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_ADDRESSV, v ) )  cap.samplers[slot].addrV = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_ADDRESSW, v ) )  cap.samplers[slot].addrW = static_cast<uint8_t>( v );
                if ( readSampler( slot, D3DSAMP_MAXANISOTROPY, v ) ) cap.samplers[slot].maxAniso = static_cast<uint8_t>( v );
                DWORD dwBorder = cap.samplers[slot].borderColor;
                if ( readSampler( slot, D3DSAMP_BORDERCOLOR, dwBorder ) ) cap.samplers[slot].borderColor = dwBorder;
                if ( readSampler( slot, D3DSAMP_MIPMAPLODBIAS, v ) ) cap.samplers[slot].mipMapLodBias = DwordToFloat( v );
                if ( readSampler( slot, D3DSAMP_MAXMIPLEVEL, v ) ) cap.samplers[slot].maxMipLevel = v;
                if ( readSampler( slot, D3DSAMP_SRGBTEXTURE, v ) ) cap.samplers[slot].srgbTexture = ( v != 0 ) ? 1u : 0u;
                DWORD elementIndex = 0;
                DWORD dmapOffset = 0;
                if ( SUCCEEDED( pDev9->GetSamplerState( stage, D3DSAMP_ELEMENTINDEX, &elementIndex ) ) && elementIndex != 0 )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "sampler stage %lu sets D3DSAMP_ELEMENTINDEX=%lu, which the D3D11 replay sampler cannot represent",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( elementIndex ) );
                    ReportReplayIssue( ReplayIssueSamplerRead, message );
                }
                if ( SUCCEEDED( pDev9->GetSamplerState( stage, D3DSAMP_DMAPOFFSET, &dmapOffset ) ) && dmapOffset != 0 )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "sampler stage %lu sets D3DSAMP_DMAPOFFSET=%lu, which the D3D11 replay sampler cannot represent",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( dmapOffset ) );
                    ReportReplayIssue( ReplayIssueSamplerRead, message );
                }

                IDirect3DBaseTexture9* pTex9 = nullptr;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassTextureGetCalls );
                const HRESULT hrTexture = pDev9->GetTexture( stage, &pTex9 );
                if ( FAILED( hrTexture ) )
                {
                    ReleaseCom( pTex9 );
                    pTex9 = nullptr;
                    char message[192];
                    snprintf( message, sizeof( message ),
                              "the bound texture for sampler stage %lu (slot %lu) could not be read (HRESULT 0x%08lX), so that slot replays unbound",
                              static_cast<unsigned long>( stage ), static_cast<unsigned long>( slot ),
                              static_cast<unsigned long>( hrTexture ) );
                    ReportReplayIssue( ReplayIssueStageTextureRead, message );
                }
                if ( pTex9 != nullptr )
                {
                    if ( slot == 0 && ( ( realStage0Token9 != nullptr && pTex9 == realStage0Token9 ) || pTex9 == originalStage0Token9 ) )
                    {
                        // The token stands where the saved mesh content was. A null raster has no mesh view, so bind
                        // an opaque white fallback instead of leaving t0 null and falsely marking the stage populated.
                        ID3D11ShaderResourceView* stage0View = origMeshSRV;
                        if ( stage0View == nullptr )
                            stage0View = GetWhiteSRV();
                        if ( stage0View != nullptr )
                        {
                            stage0View->AddRef();
                            cap.srvs[0] = stage0View;
                        }
                        else
                        {
                            ReportReplayIssue( ReplayIssueTextureMirror,
                                               "the stage-0 placeholder had neither a mesh view nor an opaque-white fallback, so slot 0 samples nothing" );
                        }
                    }
                    else if ( savedDepthTex9 != nullptr && pTex9 == savedDepthTex9 )
                    {
                        cap.usesDepthBuffer[slot] = true;
                        cap.depthBufferMask |= ( 1u << slot );
                    }
                    else
                    {
                        const bool srgbTexture = cap.samplers[slot].srgbTexture != 0;
                        cap.srvs[slot] = MirrorD3D9Texture( pTex9, pDev9, srgbTexture );
                        if ( cap.srvs[slot] == nullptr )
                        {
                            char message[192];
                            snprintf( message, sizeof( message ),
                                      "the bound texture for sampler stage %lu (slot %lu) could not be mirrored, so that slot samples no replay texture",
                                      static_cast<unsigned long>( stage ), static_cast<unsigned long>( slot ) );
                            ReportReplayIssue( ReplayIssueTextureMirror, message );
                            if ( slot == 0 )
                            {
                                if ( ID3D11ShaderResourceView* white = GetWhiteSRV() )
                                {
                                    white->AddRef();
                                    cap.srvs[0] = white;
                                }
                            }
                        }
                    }
                    pTex9->Release();
                }
                else if ( slot == 0 )
                {
                    // No texture is bound: an opaque white SRV keeps translated shaders sampling white, matching the
                    // fixed-function untextured texture argument, instead of leaving the sampler input null.
                    if ( ID3D11ShaderResourceView* white = GetWhiteSRV() )
                    {
                        white->AddRef();
                        cap.srvs[0] = white;
                    }
                }
            }
            // Derived from the SRV actually bound (or the depth substitution), so a failed mirror or a null raster
            // never claims the fixed-function template should sample a nonexistent stage-0 texture.
            ffStage0[3] = ( cap.srvs[0] != nullptr || cap.usesDepthBuffer[0] ) ? 1u : 0u;

            // Read blend, depth, and raster states (+ convert depth bias sign for Reversed-Z). A failed read leaves
            // its destination untouched, so a single shared scratch would hand the next field the value read for
            // the previous one. Every read below goes through this scratch and assigns only on success, so an
            // unreadable field keeps the default its own type initialises it to.
            auto readState = [this, pDev9, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
            {
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                const HRESULT hrRead = pDev9->GetRenderState( state, &dwScratch );
                if ( FAILED( hrRead ) )
                {
                    char message[176];
                    snprintf( message, sizeof( message ),
                              "render state %lu could not be read (HRESULT 0x%08lX), so its capture carries the default",
                              static_cast<unsigned long>( state ), static_cast<unsigned long>( hrRead ) );
                    ReportReplayIssue( ReplayIssueStateRead, message );
                    return false;
                }
                out = dwScratch;
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = dwScratch;
                    rawRenderOk |= ( 1ull << idx );
                }
                return true;
            };
            DWORD dwVal = 0;
            if ( readState( D3DRS_ALPHABLENDENABLE, dwVal ) ) cap.blendKey.enable = ( dwVal != 0 );
            if ( readState( D3DRS_SRCBLEND, dwVal ) )  cap.blendKey.srcBlend = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_DESTBLEND, dwVal ) ) cap.blendKey.dstBlend = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_BLENDOP, dwVal ) )   cap.blendKey.blendOp = static_cast<uint8_t>( dwVal );
            DWORD dwSepAlpha = FALSE;
            probeRS( D3DRS_SEPARATEALPHABLENDENABLE, &dwSepAlpha );
            if ( dwSepAlpha )
            {
                if ( readState( D3DRS_SRCBLENDALPHA, dwVal ) )  cap.blendKey.srcAlpha = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_DESTBLENDALPHA, dwVal ) ) cap.blendKey.dstAlpha = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_BLENDOPALPHA, dwVal ) )   cap.blendKey.alphaOp = static_cast<uint8_t>( dwVal );
            }
            else
            {
                cap.blendKey.srcAlpha = cap.blendKey.srcBlend;
                cap.blendKey.dstAlpha = cap.blendKey.dstBlend;
                cap.blendKey.alphaOp  = cap.blendKey.blendOp;
            }
            // Expanded before the key is hashed: the mapper takes 1 slot at a time and would collapse "both" to ONE/ONE.
            ExpandD3D9BothBlendFactors( cap.blendKey.srcBlend, cap.blendKey.dstBlend );
            ExpandD3D9BothBlendFactors( cap.blendKey.srcAlpha, cap.blendKey.dstAlpha );
            cap.blendKey.writeMask = static_cast<uint8_t>( dwColorWrite & 0xF );

            if ( readState( D3DRS_ZENABLE, dwVal ) )      cap.depthKey.depthEnable = ( dwVal != D3DZB_FALSE );
            if ( readState( D3DRS_ZWRITEENABLE, dwVal ) ) cap.depthKey.zWrite = ( dwVal != 0 );
            if ( readState( D3DRS_ZFUNC, dwVal ) )        cap.depthKey.depthFunc = static_cast<uint8_t>( dwVal );
            cap.depthKey.reversedZ = true;

            if ( readState( D3DRS_CULLMODE, dwVal ) ) cap.rasterKey.cullMode = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_FILLMODE, dwVal ) ) cap.rasterKey.fillMode = static_cast<uint8_t>( dwVal );
            DWORD dwBias = 0, dwSlopeBias = 0;
            probeRS( D3DRS_DEPTHBIAS, &dwBias );
            probeRS( D3DRS_SLOPESCALEDEPTHBIAS, &dwSlopeBias );
            CMtaShaderBridge::ConvertD3D9DepthBiasToReversedZDX11( DwordToFloat( dwBias ), DwordToFloat( dwSlopeBias ),
                                                                   cap.rasterKey.depthBias, cap.rasterKey.slopeBias );

            // Blend factor, sample mask and stencil reference are per draw; read every capture.
            readEachDraw( D3DRS_BLENDFACTOR, cap.blendFactor );
            // Left out, a draw that masked samples would be replayed writing every sample.
            readEachDraw( D3DRS_MULTISAMPLEMASK, cap.sampleMask );
            DWORD dwStencilRef = 0;
            const bool stencilRefRead = readEachDraw( D3DRS_STENCILREF, dwStencilRef );
            if ( stencilRefRead )
                cap.stencilRef = static_cast<uint8_t>( dwStencilRef & 0xFF );

            DWORD dwScissor = FALSE;
            // Scissor enable is per draw; read every capture for the extent check below.
            readEachDraw( D3DRS_SCISSORTESTENABLE, dwScissor );
            cap.rasterKey.scissorEnable = ( dwScissor != 0 ) ? 1 : 0;
            if ( dwScissor != 0 )
            {
                // Only read while the test is on: the device reports its own default rectangle otherwise, which
                // would make the key depend on a state the draw never asked the replay to reproduce.
                RECT scissorRect9{};
                if ( SUCCEEDED( pDev9->GetScissorRect( &scissorRect9 ) ) )
                {
                    cap.scissorRect.left = scissorRect9.left;
                    cap.scissorRect.top = scissorRect9.top;
                    cap.scissorRect.right = scissorRect9.right;
                    cap.scissorRect.bottom = scissorRect9.bottom;

                    // A rectangle is an extent on one surface. The capture reads it in the coordinates of the
                    // surface the draw was captured on and the replay applies it to a different one, so the two
                    // have to be the same extent for the rectangle to mean what the content meant. Measured, not
                    // assumed: the proxy target and the camera framebuffer are separate surfaces, and the camera's
                    // can be rebuilt while the proxy's is not.
                    unsigned int targetWidth = 0, targetHeight = 0;
                    bool targetMeasured = GetScissorTargetExtent( pDev9, targetWidth, targetHeight );

                    const RwRaster* pFrameRaster = ( Scene.m_pRwCamera != nullptr ) ? Scene.m_pRwCamera->frameBuffer : nullptr;
                    const unsigned int frameWidth = ( pFrameRaster != nullptr && pFrameRaster->width > 0 )
                                                    ? static_cast<unsigned int>( pFrameRaster->width ) : 0u;
                    const unsigned int frameHeight = ( pFrameRaster != nullptr && pFrameRaster->height > 0 )
                                                    ? static_cast<unsigned int>( pFrameRaster->height ) : 0u;

                    if ( !scissorProbeRecorded && g_pDebug != nullptr )
                    {
                        try
                        {
                            std::ostringstream text;
                            text << "MTA scissor extent: proxy=" << targetWidth << "x" << targetHeight
                                 << " camera=" << frameWidth << "x" << frameHeight;
                            if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                                scissorProbeRecorded = true;
                        }
                        catch ( ... )
                        {
                        }
                    }

                    if ( !targetMeasured || frameWidth == 0u || frameHeight == 0u ||
                         targetWidth != frameWidth || targetHeight != frameHeight )
                    {
                        // The rectangle was read against a surface of another size, so its edges land somewhere
                        // else on the replay target. Turning the test off reproduces the content without the clip
                        // rather than clipping it to an edge nobody asked for, which is the same direction the
                        // unread-rectangle branch below takes and for the same reason.
                        cap.rasterKey.scissorEnable = 0;
                        ReportReplayIssue( ReplayIssueScissorRect,
                                           "the scissor rectangle was read against a surface of another extent, so the draw is replayed unclipped" );
                    }
                }
                else
                {
                    // An unread rectangle stays zero, and a zero rectangle is empty, so replaying it would clip
                    // the draw away entirely. The test is turned off for this draw instead, which reproduces the
                    // content without the clip rather than reproducing a clip nobody asked for.
                    cap.rasterKey.scissorEnable = 0;
                    ReportReplayIssue( ReplayIssueScissorUnread,
                                       "the scissor rectangle could not be read, so the draw is replayed unclipped" );
                }
            }

            DWORD dwStencilEnable = FALSE;
            probeRS( D3DRS_STENCILENABLE, &dwStencilEnable );
            cap.depthKey.stencilEnable = ( dwStencilEnable != 0 ) ? 1 : 0;
            if ( dwStencilEnable != 0 )
            {
                DWORD dwTwoSided = FALSE;
                // Own scratch: dwVal still holds the last fill-mode or scissor word, so a failed read would key on it.
                DWORD dwStencilScratch = 0;
                probeRS( D3DRS_TWOSIDEDSTENCILMODE, &dwTwoSided );
                if ( probeRS( D3DRS_STENCILFAIL, &dwStencilScratch ) )
                    cap.depthKey.stencilFailOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILZFAIL, &dwStencilScratch ) )
                    cap.depthKey.stencilDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILPASS, &dwStencilScratch ) )
                    cap.depthKey.stencilPassOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILFUNC, &dwStencilScratch ) )
                    cap.depthKey.stencilFunc = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILMASK, &dwStencilScratch ) )
                    cap.depthKey.stencilReadMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                if ( probeRS( D3DRS_STENCILWRITEMASK, &dwStencilScratch ) )
                    cap.depthKey.stencilWriteMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                if ( dwTwoSided )
                {
                    if ( probeRS( D3DRS_CCW_STENCILFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilBackFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILZFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilBackDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILPASS, &dwStencilScratch ) )
                        cap.depthKey.stencilBackPassOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILFUNC, &dwStencilScratch ) )
                        cap.depthKey.stencilBackFunc = static_cast<uint8_t>( dwStencilScratch );
                }
                else
                {
                    // The device keeps the counter-clockwise states across a switch to one-sided mode, so the back
                    // face is mirrored from the front instead of being read from whatever the last two-sided
                    // draw left behind.
                    cap.depthKey.stencilBackFailOp = cap.depthKey.stencilFailOp;
                    cap.depthKey.stencilBackDepthFailOp = cap.depthKey.stencilDepthFailOp;
                    cap.depthKey.stencilBackPassOp = cap.depthKey.stencilPassOp;
                    cap.depthKey.stencilBackFunc = cap.depthKey.stencilFunc;
                }
            }

            // The copies stay byte-wise so they survive a field added either side.
            std::memcpy( capturedRawRender, rawRender, sizeof( capturedRawRender ) );
            std::memcpy( capturedRawStage, rawStage, sizeof( capturedRawStage ) );
            std::memcpy( capturedRawSampler, rawSampler, sizeof( capturedRawSampler ) );
            capturedRawRenderOk = rawRenderOk;
            capturedRawStageOk = rawStageOk;
            std::memcpy( capturedRawSamplerOk, rawSamplerOk, sizeof( capturedRawSamplerOk ) );

            if ( unsigned char* dst = psField( offsetof( MtaPSConstantsCB, alphaMeta ), sizeof( MtaPSConstantsCB::alphaMeta ) ) )
                std::memcpy( dst, alphaMeta, sizeof( alphaMeta ) );
            if ( unsigned char* dst = psField( offsetof( MtaPSConstantsCB, tfactor ), sizeof( MtaPSConstantsCB::tfactor ) ) )
                std::memcpy( dst, tfactor, sizeof( tfactor ) );
            if ( unsigned char* dst = psField( offsetof( MtaPSConstantsCB, ffStage0 ), sizeof( MtaPSConstantsCB::ffStage0 ) ) )
                std::memcpy( dst, ffStage0, sizeof( ffStage0 ) );
            if ( unsigned char* dst = psField( offsetof( MtaPSConstantsCB, ffStage1 ), sizeof( MtaPSConstantsCB::ffStage1 ) ) )
                std::memcpy( dst, ffStage1, sizeof( ffStage1 ) );
            cap.vsConstOffset = static_cast<uint32_t>( vsConstBase );
            cap.vsConstSize = vsConstBytes;
            cap.psConstOffset = static_cast<uint32_t>( psConstBase );
            cap.psConstSize = psConstBytes;
            if ( perfEnabled )
            {
                const std::uint64_t constantBytes = static_cast<std::uint64_t>( vsConstBytes ) + psConstBytes;
                MtaPerf::Add( MtaPerf::CounterMetric::CaptureConstantBytes, constantBytes );
                MtaPerf::RecordMaximum( MtaPerf::CounterMetric::CaptureConstantPeakBytes, constantBytes );
            }

            capturedAny = true;
        }
        else
        {
            // A begun pass whose states were not captured leaves the final state unknown; restore everything found.
            capturedRawRenderOk = 0;
            capturedRawStageOk = 0;
            for ( DWORD s = 0; s < kCaptureSamplerSlotCount; ++s )
                capturedRawSamplerOk[s] = 0;
            capturedStageMask = kAllCaptureSamplerSlotsMask;
        }

        if ( passBegun )
        {
            const HRESULT hrPassEnd = pfnEndPass( pEffectObj );
            passOpen = false;
            if ( FAILED( hrPassEnd ) )
            {
                char message[192];
                snprintf( message, sizeof( message ),
                          "the effect pass %u EndPass call was refused (HRESULT 0x%08lX), so the effect may remain inside the pass",
                          pass, static_cast<unsigned long>( hrPassEnd ) );
                ReportReplayIssue( ReplayIssuePassEndPass, message );
            }
        }
        ReleaseCom( pVS9 );
        ReleaseCom( pPS9 );
    }

    const HRESULT hrEnd = MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap );
    effectOpen = false;
    if ( FAILED( hrEnd ) )
        ReportRefusalDetail( ReplayIssuePassEnd,
                             "the effect End call was refused, so the effect may remain inside its Begin block",
                             1, hrEnd );
    if ( !finishCapture( false ) )
    {
        try { rollbackPartialPass(); } catch ( ... ) {}
        try
        {
            ReportReplayIssue( ReplayIssueEffectCallException,
                               "a capture cleanup call raised an exception after the effect passes finished, so the capture is refused and the found-state restore was attempted" );
        }
        catch ( ... )
        {
        }
        return false;
    }
    return capturedAny;
    }
    catch ( ... )
    {
        const bool cleanupOk = finishCapture( true );
        try
        {
            ReportReplayIssue( ReplayIssueEffectCallException,
                               "an exception escaped inside the capture bracket, so any open pass and effect had End calls issued and the capture's found-state restore was attempted" );
        }
        catch ( ... )
        {
        }
        if ( !cleanupOk )
        {
            try
            {
                ReportReplayIssue( ReplayIssueEffectCallException,
                                   "a capture cleanup call raised an exception while unwinding the escaping exception, so an open pass or effect may remain open and the found-state restore may be incomplete" );
            }
            catch ( ... )
            {
            }
        }
        return false;
    }
}
