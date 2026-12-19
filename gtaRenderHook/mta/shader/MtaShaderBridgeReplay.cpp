// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"
#include <limits>

namespace
{
    inline unsigned LowestSetBit( uint32_t mask )
    {
        unsigned bit = 0u;
        while ( ( mask & ( 1u << bit ) ) == 0u )
            ++bit;
        return bit;
    }
}

bool CMtaShaderBridge::Impl::PrepareReplayArenas( bool perfEnabled )
{
    replayVsSlices.clear();
    replayPsSlices.clear();
    replaySkinSlices.clear();
    replayGeometryArenaActive = false;
    bool constantArenaActive = false;
    auto prepareConstants = [&]() -> bool
    {
    if ( context1 == nullptr )
    {
        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                           "constant-buffer offset binding is unavailable on this device, so replay keeps the per-draw ring buffers" );
        return false;
    }
    const size_t drawCount = queuedDraws.size();
    try
    {
        replayVsSlices.resize( drawCount );
        replayPsSlices.resize( drawCount );
        replaySkinSlices.resize( drawCount );
    }
    catch ( ... )
    {
        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                           "the frame replay constant slices could not be allocated, so replay keeps the per-draw ring buffers" );
        return false;
    }

    size_t chunkIndex = 0u;
    UINT usedBytes = 0u;
    size_t chunksUsed = 0u;
    auto allocateSlice = [this, &chunkIndex, &usedBytes, &chunksUsed]( UINT sizeBytes,
                                                                       ReplayConstantArenaSlice& out ) -> bool
    {
        out = ReplayConstantArenaSlice{};
        if ( sizeBytes == 0u )
        {
            out.available = true;
            return true;
        }
        if ( sizeBytes > kReplayConstantChunkBytes )
            return false;
        const UINT rounded = ( sizeBytes + kReplayConstantSliceAlign - 1u ) & ~( kReplayConstantSliceAlign - 1u );
        if ( rounded == 0u || rounded > kReplayConstantChunkBytes )
            return false;
        if ( chunksUsed == 0u )
        {
            chunkIndex = 0u;
            usedBytes = 0u;
            chunksUsed = 1u;
        }
        if ( usedBytes + rounded > kReplayConstantChunkBytes )
        {
            ++chunkIndex;
            usedBytes = 0u;
            chunksUsed = chunkIndex + 1u;
        }
        if ( !EnsureReplayConstantChunk( chunkIndex ) )
            return false;
        out.chunkIndex = chunkIndex;
        out.firstConstant = usedBytes / 16u;
        out.numConstants = rounded / 16u;
        out.available = true;
        usedBytes += rounded;
        return true;
    };

    for ( size_t i = 0u; i < drawCount; ++i )
    {
        const CapturedPassDraw& draw = queuedDraws[i];
        if ( !draw.replayAdmitted )
            continue;
        const size_t vsBase = draw.vsConstOffset;
        const size_t psBase = draw.psConstOffset;
        const bool vsInRange = vsBase <= vsConstArena.size() && draw.vsConstSize <= vsConstArena.size() - vsBase;
        const bool psInRange = psBase <= psConstArena.size() && draw.psConstSize <= psConstArena.size() - psBase;
        if ( vsInRange && !allocateSlice( draw.vsConstSize, replayVsSlices[i] ) )
        {
            replayVsSlices.clear();
            replayPsSlices.clear();
            replaySkinSlices.clear();
            ReportReplayIssue( ReplayIssueReplayArenaFallback,
                               "the frame replay vertex constant arena could not be prepared, so replay keeps the per-draw ring buffers" );
            return false;
        }
        if ( psInRange && !allocateSlice( draw.psConstSize, replayPsSlices[i] ) )
        {
            replayVsSlices.clear();
            replayPsSlices.clear();
            replaySkinSlices.clear();
            ReportReplayIssue( ReplayIssueReplayArenaFallback,
                               "the frame replay pixel constant arena could not be prepared, so replay keeps the per-draw ring buffers" );
            return false;
        }
        if ( draw.hasSkinBones )
        {
            const size_t boneBase = static_cast<size_t>( draw.boneOffset );
            const bool bonesInRange = boneBase <= skinBoneArena.size() &&
                                      skinBoneArena.size() - boneBase >= kSkinBoneCount;
            if ( bonesInRange && !allocateSlice( static_cast<UINT>( kSkinBoneCount * sizeof( RwMatrix4x3 ) ), replaySkinSlices[i] ) )
            {
                replayVsSlices.clear();
                replayPsSlices.clear();
                replaySkinSlices.clear();
                ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                   "the frame replay skin constant arena could not be prepared, so replay keeps the per-draw ring buffers" );
                return false;
            }
        }
    }

    try
    {
        if ( chunksUsed != 0u )
        {
            replayMapScratch.resize( chunksUsed );
            auto& mapped = replayMapScratch;
            {
                const MtaPerf::ScopedTimer perfConst( MtaPerf::TimerMetric::ReplayConstantUpload, perfEnabled );
                for ( size_t c = 0u; c < chunksUsed; ++c )
                {
                    MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                    const HRESULT hrMap = context->Map( replayConstChunkPool[c], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped[c] );
                    if ( FAILED( hrMap ) || mapped[c].pData == nullptr )
                    {
                        if ( SUCCEEDED( hrMap ) )
                            context->Unmap( replayConstChunkPool[c], 0 );
                        for ( size_t u = 0u; u < c; ++u )
                            context->Unmap( replayConstChunkPool[u], 0 );
                        replayVsSlices.clear();
                        replayPsSlices.clear();
                        replaySkinSlices.clear();
                        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                           "the frame replay constant arena could not be mapped, so replay keeps the per-draw ring buffers" );
                        return false;
                    }
                }
                for ( size_t i = 0u; i < drawCount; ++i )
                {
                    const CapturedPassDraw& draw = queuedDraws[i];
                    if ( !draw.replayAdmitted )
                        continue;
                    const ReplayConstantArenaSlice& vsSlice = replayVsSlices[i];
                    if ( vsSlice.available && vsSlice.numConstants != 0u )
                    {
                        auto* dst = static_cast<unsigned char*>( mapped[vsSlice.chunkIndex].pData ) +
                                    static_cast<size_t>( vsSlice.firstConstant ) * 16u;
                        std::memcpy( dst, vsConstArena.data() + draw.vsConstOffset, draw.vsConstSize );
                        MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                                      static_cast<std::uint64_t>( draw.vsConstSize ) );
                    }
                    const ReplayConstantArenaSlice& psSlice = replayPsSlices[i];
                    if ( psSlice.available && psSlice.numConstants != 0u )
                    {
                        auto* dst = static_cast<unsigned char*>( mapped[psSlice.chunkIndex].pData ) +
                                    static_cast<size_t>( psSlice.firstConstant ) * 16u;
                        std::memcpy( dst, psConstArena.data() + draw.psConstOffset, draw.psConstSize );
                        MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                                      static_cast<std::uint64_t>( draw.psConstSize ) );
                    }
                    const ReplayConstantArenaSlice& skinSlice = replaySkinSlices[i];
                    if ( draw.hasSkinBones && skinSlice.available )
                    {
                        auto* dst = static_cast<unsigned char*>( mapped[skinSlice.chunkIndex].pData ) +
                                    static_cast<size_t>( skinSlice.firstConstant ) * 16u;
                        const RwMatrix4x3* bones = skinBoneArena.data() + static_cast<size_t>( draw.boneOffset );
                        const size_t currentBoneBytes = static_cast<size_t>( kSkinBoneCount ) * sizeof( RwMatrix4x3 );
                        std::memcpy( dst, bones, currentBoneBytes );
                        MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                                      static_cast<std::uint64_t>( currentBoneBytes ) );
                    }
                }
                for ( size_t c = 0u; c < chunksUsed; ++c )
                    context->Unmap( replayConstChunkPool[c], 0 );
            }
        }
        return true;
    }
    catch ( ... )
    {
        replayVsSlices.clear();
        replayPsSlices.clear();
        replaySkinSlices.clear();
        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                           "the frame replay constant arena threw while preparing, so replay keeps the per-draw ring buffers" );
        return false;
    }
    };
    constantArenaActive = prepareConstants();
    bool anyAdmittedInlineGeometry = false;
    for ( const CapturedPassDraw& draw : queuedDraws )
    {
        if ( draw.replayAdmitted && draw.hasInlineGeometry )
        {
            anyAdmittedInlineGeometry = true;
            break;
        }
    }
    if ( anyAdmittedInlineGeometry )
        (void)PrepareReplayGeometryArena( perfEnabled );
    else
        replayGeometryArenaActive = false;
    return constantArenaActive;
}

bool CMtaShaderBridge::Impl::PrepareReplayGeometryArena( bool perfEnabled )
{
    replayGeometryArenaActive = false;
    try
    {
        {
            const MtaPerf::ScopedTimer perfGeo( MtaPerf::TimerMetric::ReplayGeometryUpload, perfEnabled );
            constexpr std::uint64_t kMaxUint = 0xFFFFFFFFull;
            if ( !inlineVertexArena.empty() )
            {
                const size_t vertexCount = inlineVertexArena.size();
                if ( static_cast<std::uint64_t>( vertexCount ) > kMaxUint / sizeof( RwIm3DVertex ) )
                {
                    ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                       "the frame replay vertex arena exceeds the buffer limit, so inline geometry falls back to the per-draw ring buffers" );
                    return false;
                }
                if ( replayGeomVBCap < static_cast<UINT>( vertexCount ) )
                {
                    ReleaseCom( replayGeomVB );
                    replayGeomVBCap = 0;
                    const UINT newCap = (std::max)( static_cast<UINT>( vertexCount ), 256u );
                    const std::uint64_t bytes = static_cast<std::uint64_t>( newCap ) * sizeof( RwIm3DVertex );
                    if ( bytes == 0u || bytes > kMaxUint || bytes > kReplayArenaMaxVBBytes )
                    {
                        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                           "the frame replay vertex arena exceeds the bounded buffer limit, so inline geometry falls back to the per-draw ring buffers" );
                        return false;
                    }
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = static_cast<UINT>( bytes );
                    bd.Usage = D3D11_USAGE_DYNAMIC;
                    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    if ( FAILED( device->CreateBuffer( &bd, nullptr, &replayGeomVB ) ) || replayGeomVB == nullptr )
                    {
                        ReleaseCom( replayGeomVB );
                        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                           "the frame replay vertex buffer could not be created, so inline geometry falls back to the per-draw ring buffers" );
                        return false;
                    }
                    replayGeomVBCap = newCap;
                }
                D3D11_MAPPED_SUBRESOURCE mapRes{};
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrVbMap = context->Map( replayGeomVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrVbMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrVbMap ) )
                        context->Unmap( replayGeomVB, 0 );
                    ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                       "the frame replay vertex buffer could not be mapped, so inline geometry falls back to the per-draw ring buffers" );
                    return false;
                }
                const size_t vertexBytes = vertexCount * sizeof( RwIm3DVertex );
                std::memcpy( mapRes.pData, inlineVertexArena.data(), vertexBytes );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( vertexBytes ) );
                context->Unmap( replayGeomVB, 0 );
            }
            if ( !inlineIndexArena.empty() )
            {
                const size_t indexCount = inlineIndexArena.size();
                if ( static_cast<std::uint64_t>( indexCount ) > kMaxUint / sizeof( uint16_t ) )
                {
                    ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                       "the frame replay index arena exceeds the buffer limit, so inline geometry falls back to the per-draw ring buffers" );
                    return false;
                }
                if ( replayGeomIBCap < static_cast<UINT>( indexCount ) )
                {
                    ReleaseCom( replayGeomIB );
                    replayGeomIBCap = 0;
                    const UINT newCap = (std::max)( static_cast<UINT>( indexCount ), 512u );
                    const std::uint64_t bytes = static_cast<std::uint64_t>( newCap ) * sizeof( uint16_t );
                    if ( bytes == 0u || bytes > kMaxUint || bytes > kReplayArenaMaxIBBytes )
                    {
                        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                           "the frame replay index arena exceeds the bounded buffer limit, so inline geometry falls back to the per-draw ring buffers" );
                        return false;
                    }
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = static_cast<UINT>( bytes );
                    bd.Usage = D3D11_USAGE_DYNAMIC;
                    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    if ( FAILED( device->CreateBuffer( &bd, nullptr, &replayGeomIB ) ) || replayGeomIB == nullptr )
                    {
                        ReleaseCom( replayGeomIB );
                        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                           "the frame replay index buffer could not be created, so inline geometry falls back to the per-draw ring buffers" );
                        return false;
                    }
                    replayGeomIBCap = newCap;
                }
                D3D11_MAPPED_SUBRESOURCE mapRes{};
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrIbMap = context->Map( replayGeomIB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrIbMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrIbMap ) )
                        context->Unmap( replayGeomIB, 0 );
                    ReportReplayIssue( ReplayIssueReplayArenaFallback,
                                       "the frame replay index buffer could not be mapped, so inline geometry falls back to the per-draw ring buffers" );
                    return false;
                }
                const size_t indexBytes = indexCount * sizeof( uint16_t );
                std::memcpy( mapRes.pData, inlineIndexArena.data(), indexBytes );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( indexBytes ) );
                context->Unmap( replayGeomIB, 0 );
            }
        }
    }
    catch ( ... )
    {
        replayGeometryArenaActive = false;
        ReportReplayIssue( ReplayIssueReplayArenaFallback,
                           "the frame replay geometry arena threw while preparing, so inline geometry falls back to the per-draw ring buffers" );
        return false;
    }
    replayGeometryArenaActive = true;
    return true;
}

void CMtaShaderBridge::RenderPostTonemapDraws()
{
    if ( m_pImpl != nullptr && !m_pImpl->replayQueueRecorded && g_pDebug != nullptr )
    {
        // The queue is emptied every frame and an empty one returns before anything below runs, so a frame that
        // captured nothing and a frame that replayed nothing leave the same trace. One record separates them, and it
        // is written before the return so a permanently empty queue is visible rather than silent.
        try
        {
            std::ostringstream text;
            text << "MTA replay queue on first pass: " << static_cast<unsigned int>( m_pImpl->queuedDraws.size() ) << " draws";
            if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                m_pImpl->replayQueueRecorded = true;
        }
        catch ( ... )
        {
        }
    }
    if ( m_pImpl == nullptr || m_pImpl->queuedDraws.empty() )
        return;
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfReplayTotal( MtaPerf::TimerMetric::ReplayTotal, perfEnabled );

    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    ID3D11Device* dev = m_pImpl->device;
    ID3D11DeviceContext* ctx = m_pImpl->context;
    // The whole queue is dropped here and not one draw, so the refusal is reported rather than passed over: a frame
    // that captured draws and replayed none leaves no other trace. The two causes are kept apart because they are
    // different questions about the same outcome.
    if ( bridge == nullptr || !bridge->IsActive() )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayBridgeGone,
                                    "the replay queue was dropped because the bridge is no longer active" );
        m_pImpl->ClearQueuedDraws();
        return;
    }
    if ( dev == nullptr || ctx == nullptr || !m_pImpl->EnsureSharedBuffers() )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayDeviceGone,
                                    "the replay queue was dropped because the device or the shared buffers were not available" );
        m_pImpl->ClearQueuedDraws();
        return;
    }

    // Everything below binds and writes the camera framebuffer, and the bind reads it without a test of its own, so
    // the destination is established once here rather than re-tested at each use.
    if ( Scene.m_pRwCamera == nullptr || Scene.m_pRwCamera->frameBuffer == nullptr )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayNoCamera,
                                    "the replay queue was dropped because there is no camera framebuffer to replay onto" );
        m_pImpl->ClearQueuedDraws();
        return;
    }

    // Cheap admission pre-pass: a refused record must not trigger depth conversion, target binding, or arena
    // preparation for the frame, and the replay loop only visits admitted records.
    size_t admittedCount = 0u;
    const size_t maxVertexBase = static_cast<size_t>( (std::numeric_limits<UINT>::max)() ) / sizeof( RwIm3DVertex );
    const size_t maxIndexBase = static_cast<size_t>( (std::numeric_limits<UINT>::max)() ) / sizeof( uint16_t );
    for ( CapturedPassDraw& draw : m_pImpl->queuedDraws )
    {
        draw.replayAdmitted = false;
        bool admitted = true;
        if ( draw.dx11VS == nullptr || draw.dx11IL == nullptr || draw.dx11PS == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueNoShaders,
                                        "a queued draw has no translated shader or input layout" );
            admitted = false;
        }
        else if ( draw.writesColorMask == 0xFFFFFFFFu )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueColorMaskUnclassified,
                                        "a queued draw uses a shader whose colour outputs were never classified" );
            admitted = false;
        }
        else if ( draw.writesColorMask != 1u )
        {
            char message[192];
            if ( draw.writesColorMask == 0u )
                snprintf( message, sizeof( message ),
                          "a queued draw's colour-output mask 0x%08X declares no colour output, so it cannot be replayed on the single target this replay supplies",
                          draw.writesColorMask );
            else
                snprintf( message, sizeof( message ),
                          "a queued draw's colour-output mask 0x%08X has targets above bit 0, so it cannot be replayed on the single target this replay supplies",
                          draw.writesColorMask );
            m_pImpl->ReportReplayIssue( ReplayIssueMultiTarget, message );
            admitted = false;
        }
        else
        {
            const size_t vsBase = draw.vsConstOffset;
            const size_t psBase = draw.psConstOffset;
            const bool vsRange = vsBase <= m_pImpl->vsConstArena.size() &&
                                 draw.vsConstSize <= m_pImpl->vsConstArena.size() - vsBase &&
                                 draw.vsConstSize <= sizeof( MtaVSConstantsCB );
            const bool psRange = psBase <= m_pImpl->psConstArena.size() &&
                                 draw.psConstSize <= m_pImpl->psConstArena.size() - psBase &&
                                 draw.psConstSize <= sizeof( MtaPSConstantsCB );
            if ( !vsRange || !psRange )
            {
                char message[224];
                snprintf( message, sizeof( message ),
                          "a queued draw's constant block is out of range or exceeds its buffer (vs offset=%zu size=%u arena=%zu, ps offset=%zu size=%u arena=%zu)",
                          vsBase, draw.vsConstSize, m_pImpl->vsConstArena.size(),
                          psBase, draw.psConstSize, m_pImpl->psConstArena.size() );
                m_pImpl->ReportReplayIssue( ReplayIssueConstantData, message );
                admitted = false;
            }
        }
        if ( admitted && draw.hasSkinBones )
        {
            const size_t boneBase = static_cast<size_t>( draw.boneOffset );
            if ( boneBase > m_pImpl->skinBoneArena.size() ||
                 m_pImpl->skinBoneArena.size() - boneBase < kSkinBoneCount )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueSkinBones,
                                            "a skinned draw names a bone set that is no longer in the frame arena" );
                admitted = false;
            }
        }
        if ( admitted && draw.hasInlineGeometry )
        {
            const size_t vertexBase = static_cast<size_t>( draw.inlineVertexOffset );
            if ( draw.vertexCount == 0 || vertexBase > m_pImpl->inlineVertexArena.size() ||
                 m_pImpl->inlineVertexArena.size() - vertexBase < draw.vertexCount || vertexBase > maxVertexBase )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueVertexData,
                                            "a queued draw's inline vertices are not in the frame arena" );
                admitted = false;
            }
            else if ( draw.indexed )
            {
                const size_t indexBase = static_cast<size_t>( draw.inlineIndexOffset );
                if ( draw.indexCount == 0 || indexBase > m_pImpl->inlineIndexArena.size() ||
                     m_pImpl->inlineIndexArena.size() - indexBase < draw.indexCount || indexBase > maxIndexBase )
                {
                    m_pImpl->ReportReplayIssue( ReplayIssueIndexData,
                                                "a queued draw's inline indices are not in the frame arena" );
                    admitted = false;
                }
            }
        }
        if ( admitted && !draw.hasInlineGeometry && ( draw.vb == nullptr || ( draw.indexed && draw.ib == nullptr ) ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueVertexData,
                                        "a queued draw has no vertex or index buffer for the non-inline path" );
            admitted = false;
        }
        if ( admitted )
        {
            draw.replayAdmitted = true;
            ++admittedCount;
        }
    }
    if ( admittedCount == 0u )
    {
        m_pImpl->ClearQueuedDraws();
        return;
    }

    MtaPerf::ScopedTimer perfReplaySetup( MtaPerf::TimerMetric::ReplaySetup, perfEnabled );
    // Ensure readable standard-Z depth SRV is ready once if any admitted shader uses DEPTHBUFFER.
    bool needsStdDepthSRV = false;
    for ( const auto& draw : m_pImpl->queuedDraws )
    {
        if ( !draw.replayAdmitted )
            continue;
        for ( bool b : draw.usesDepthBuffer )
        {
            if ( b ) { needsStdDepthSRV = true; break; }
        }
        if ( needsStdDepthSRV ) break;
    }
    bool stdDepthRefreshed = false;
    if ( needsStdDepthSRV )
    {
        if ( Scene.m_pRwCamera != nullptr && Scene.m_pRwCamera->zBuffer != nullptr )
            stdDepthRefreshed = bridge->UpdateStdZDepthSRV( Scene.m_pRwCamera->zBuffer );
        if ( !stdDepthRefreshed )
        {
            // The persistent conversion view can be non-null from an earlier frame; it is never bound as if current
            // when this frame has no camera depth buffer or the refresh refused.
            m_pImpl->ReportReplayIssue( ReplayIssueDepthRefresh,
                                        Scene.m_pRwCamera != nullptr && Scene.m_pRwCamera->zBuffer != nullptr
                                            ? "the standard-Z depth view could not be refreshed, so draws that sample depth bind no depth view instead of the previous frame"
                                            : "the camera has no z-buffer, so depth-sampling draws bind no depth view instead of a stale previous-frame view" );
        }
    }
    ID3D11ShaderResourceView* stdDepthSRV = stdDepthRefreshed ? bridge->GetStdZDepthSRV() : nullptr;
    if ( needsStdDepthSRV && stdDepthSRV == nullptr )
        m_pImpl->ReportReplayIssue( ReplayIssueDepthView,
                                    "the standard-Z depth view is unavailable, so draws that sample depth read zero" );

    // Capture the caller's render targets and depth view before the camera targets replace them, so cleanup can put
    // the exact prior bindings back alongside the rest of the pipeline hand-back.
    ID3D11RenderTargetView* prevReplayRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevReplayDSV = nullptr;
    ctx->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevReplayRTVs, &prevReplayDSV );

    // Ensure the main scene color + Reversed-Z depth are bound for replay. The frame is finished at this point, so the
    // bind must not clear the target it is replaying onto.
    if ( g_pRwCustomEngine != nullptr && g_pStateMgr != nullptr )
    {
        RenderHookEngine()->BindRenderTargetsNoClear( &Scene.m_pRwCamera->frameBuffer, Scene.m_pRwCamera->zBuffer, 1 );
        g_pStateMgr->FlushRenderTargets();
    }

    // A stencil test needs a stencil plane, and the view the engine just bound is not required to have one. Asked once
    // per pass rather than per draw: the view cannot change mid-replay, so a per-draw query would add a device call to
    // every draw for an answer that is fixed for all of them.
    bool replayStencilPlaneAvailable = false;
    {
        ID3D11RenderTargetView* probeRtv = nullptr;
        ID3D11DepthStencilView* probeDsv = nullptr;
        ctx->OMGetRenderTargets( 1, &probeRtv, &probeDsv );
        if ( probeDsv != nullptr )
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
            probeDsv->GetDesc( &dsvDesc );
            switch ( dsvDesc.Format )
            {
            // Only the formats a depth-stencil view can be created with are listed: the stencil plane exists for the
            // combined depth-stencil formats and for the typeless forms of the same resources. The view-only
            // encodings of those planes cannot appear in a view description, so naming them here would describe
            // coverage the view can never exercise.
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_R32G8X24_TYPELESS:
                replayStencilPlaneAvailable = true;
                break;
            default:
                break;
            }
        }
        ReleaseCom( probeRtv );
        ReleaseCom( probeDsv );
    }

    // The replay sets a scissor rectangle for every scissor-enabled draw, so the rectangles in force before it runs are
    // captured and handed back afterwards. The passes that follow must not inherit a clip region from a replayed one.
    // Sixteen is the fixed count the pipeline exposes for both viewports and scissor rectangles.
    D3D11_RECT prevScissorRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevScissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetScissorRects( &prevScissorCount, prevScissorRects );
    // The replay binds a blend, depth-stencil and rasterizer state per draw and would otherwise leave the last draw's
    // set in force. Carried through the same save and restore the scissor rectangles use, so the passes that follow
    // start from the state they had rather than from whatever the last replayed draw happened to ask for. The targeted
    // restore at the end is the whole mechanism: no whole-cache invalidation runs, because every slot this replay
    // touches is written back to the value read before it.
    ID3D11BlendState* prevBlendState = nullptr;
    ID3D11DepthStencilState* prevDepthState = nullptr;
    ID3D11RasterizerState* prevRasterState = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFF;
    UINT prevStencilRef = 0;
    ctx->OMGetBlendState( &prevBlendState, prevBlendFactor, &prevSampleMask );
    ctx->OMGetDepthStencilState( &prevDepthState, &prevStencilRef );
    ctx->RSGetState( &prevRasterState );
    // Slot 3 belongs to the native skinning pipeline, which binds it per skinned draw; slot 13 is used by both
    // replay constant paths. Captured here so the replay hands every slot back exactly as it found it.
    ID3D11Buffer* prevVsCB3 = nullptr;
    ctx->VSGetConstantBuffers( 3, 1, &prevVsCB3 );
    ID3D11Buffer* prevVsCB13 = nullptr;
    ctx->VSGetConstantBuffers( 13, 1, &prevVsCB13 );
    ID3D11Buffer* prevPsCB13 = nullptr;
    ctx->PSGetConstantBuffers( 13, 1, &prevPsCB13 );
    ID3D11VertexShader* prevVertexShader = nullptr;
    ID3D11PixelShader* prevPixelShader = nullptr;
    ctx->VSGetShader( &prevVertexShader, nullptr, nullptr );
    ctx->PSGetShader( &prevPixelShader, nullptr, nullptr );
    ID3D11InputLayout* prevInputLayout = nullptr;
    ctx->IAGetInputLayout( &prevInputLayout );
    D3D11_PRIMITIVE_TOPOLOGY prevTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology( &prevTopology );
    ID3D11Buffer* prevVertexBuffer = nullptr;
    UINT prevVertexStride = 0;
    UINT prevVertexOffset = 0;
    ctx->IAGetVertexBuffers( 0, 1, &prevVertexBuffer, &prevVertexStride, &prevVertexOffset );
    ID3D11Buffer* prevIndexBuffer = nullptr;
    DXGI_FORMAT prevIndexFormat = DXGI_FORMAT_UNKNOWN;
    UINT prevIndexOffset = 0;
    ctx->IAGetIndexBuffer( &prevIndexBuffer, &prevIndexFormat, &prevIndexOffset );
    ID3D11ShaderResourceView* prevPsSrvs[kCapturePsSamplerSlotCount]{};
    ctx->PSGetShaderResources( 0, static_cast<UINT>( kCapturePsSamplerSlotCount ), prevPsSrvs );
    ID3D11ShaderResourceView* prevVsSrvs[kCaptureVsSamplerSlotCount]{};
    ctx->VSGetShaderResources( 0, static_cast<UINT>( kCaptureVsSamplerSlotCount ), prevVsSrvs );
    ID3D11SamplerState* prevPsSamplers[kCapturePsSamplerSlotCount]{};
    ctx->PSGetSamplers( 0, static_cast<UINT>( kCapturePsSamplerSlotCount ), prevPsSamplers );
    ID3D11SamplerState* prevVsSamplers[kCaptureVsSamplerSlotCount]{};
    ctx->VSGetSamplers( 0, static_cast<UINT>( kCaptureVsSamplerSlotCount ), prevVsSamplers );
    // Only a vertex and pixel shader are bound below, so the other 3 stages are cleared once here and restored at the end.
    ID3D11HullShader* prevHullShader = nullptr;
    ID3D11DomainShader* prevDomainShader = nullptr;
    ID3D11GeometryShader* prevGeometryShader = nullptr;
    ctx->HSGetShader( &prevHullShader, nullptr, nullptr );
    ctx->DSGetShader( &prevDomainShader, nullptr, nullptr );
    ctx->GSGetShader( &prevGeometryShader, nullptr, nullptr );
    ctx->HSSetShader( nullptr, nullptr, 0 );
    ctx->DSSetShader( nullptr, nullptr, 0 );
    ctx->GSSetShader( nullptr, nullptr, 0 );
    // The 4 pipeline bindings are tracked, not re-issued, because consecutive draws in 1 pass usually share them.
    ID3D11InputLayout* boundLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY boundTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader* boundVS = nullptr;
    ID3D11PixelShader* boundPS = nullptr;
    // Resource, sampler and fixed-function state bindings are tracked per slot as well; consecutive draws usually share them.
    // PS and VS bindings are separate because each stage only sees the sampler masks its own shader declared/used.
    ID3D11ShaderResourceView* boundPsSrvs[kCapturePsSamplerSlotCount]{};
    bool psSrvSlotBound[kCapturePsSamplerSlotCount]{};
    ID3D11ShaderResourceView* boundVsSrvs[kCaptureVsSamplerSlotCount]{};
    bool vsSrvSlotBound[kCaptureVsSamplerSlotCount]{};
    ID3D11SamplerState* boundPsSams[kCapturePsSamplerSlotCount]{};
    bool psSamSlotBound[kCapturePsSamplerSlotCount]{};
    ID3D11SamplerState* boundVsSams[kCaptureVsSamplerSlotCount]{};
    bool vsSamSlotBound[kCaptureVsSamplerSlotCount]{};
    ID3D11BlendState* boundBlend = nullptr;
    FLOAT boundBlendFactor[4]{};
    UINT boundSampleMask = 0;
    ID3D11DepthStencilState* boundDepth = nullptr;
    UINT boundStencilRef = 0;
    ID3D11RasterizerState* boundRaster = nullptr;
    D3D11_RECT boundScissor{};
    bool boundScissorValid = false;
    const bool replayArenaActive = m_pImpl->PrepareReplayArenas( perfEnabled );
    perfReplaySetup.End();
    const auto arenaSliceReady = [this]( const CMtaShaderBridge::Impl::ReplayConstantArenaSlice& slice ) -> bool
    {
        return slice.available && ( slice.numConstants == 0u ||
                                    ( slice.chunkIndex < m_pImpl->replayConstChunkPool.size() &&
                                      m_pImpl->replayConstChunkPool[slice.chunkIndex] != nullptr ) );
    };
    const decltype( m_pImpl->replayVsSlices )::value_type emptyArenaSlice{};
    MtaPerf::ScopedTimer perfReplayLoop( MtaPerf::TimerMetric::ReplayLoop, perfEnabled );
    for ( size_t drawIndex = 0u; drawIndex < m_pImpl->queuedDraws.size(); ++drawIndex )
    {
        const CapturedPassDraw& draw = m_pImpl->queuedDraws[drawIndex];
        if ( !draw.replayAdmitted )
            continue;
        ++g_bridgeCost.replayedDraws;
        if ( draw.dx11VS == nullptr || draw.dx11IL == nullptr || draw.dx11PS == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueNoShaders, "a queued draw has no translated shader or input layout" );
            continue;
        }
        const uint32_t psMask = static_cast<uint32_t>( ( draw.psSamplerMask & 0xFFFFu ) | 1u );
        const uint32_t vsMask = static_cast<uint32_t>( draw.vsSamplerMask & 0xFu );

        // Only target 0 is bound for this replay, so a shader built for a multi-target pass has nowhere to put its
        // auxiliary outputs and would overwrite the tonemapped scene with its own fallback colour instead.
        //
        // The mask travels on the draw record from the compile-time classification; 0xFFFFFFFF means unclassified.
        const uint32_t colorMask = draw.writesColorMask;
        if ( colorMask == 0xFFFFFFFFu )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueColorMaskUnclassified,
                                        "a queued draw uses a shader whose colour outputs were never classified" );
            continue;
        }
        // Membership in the admitted set, which holds exactly 1 value; a mask of 0 means the shader declares no colour output.
        if ( colorMask != 1u )
        {
            // One message for both reasons the mask fails: a bit above bit 0 is multi-target, a mask of 0 declares no colour output.
            m_pImpl->ReportReplayIssue( ReplayIssueMultiTarget,
                                        "a queued draw's colour-output mask is not the single render target this "
                                        "replay supplies, so it cannot be replayed here" );
            continue;
        }

        // Slot 13 takes both constant buffers: this draw's arena slice when offset binding is active, or this
        // draw's ring fallback slot rather than 1 buffer every draw renames.
        const size_t ringSlot = m_pImpl->replayRingCursor;
        m_pImpl->replayRingCursor = ( m_pImpl->replayRingCursor + 1u ) % kReplayRingDepth;

        // Read from the compact frame arena by the recorded byte range; a range outside it means the record outlived
        // the queue, so refuse before touching either the arena slices or the ring buffers.
        const size_t vsBase = draw.vsConstOffset;
        const size_t psBase = draw.psConstOffset;
        if ( vsBase > m_pImpl->vsConstArena.size() ||
             draw.vsConstSize > m_pImpl->vsConstArena.size() - vsBase ||
             draw.vsConstSize > sizeof( MtaVSConstantsCB ) ||
             psBase > m_pImpl->psConstArena.size() ||
             draw.psConstSize > m_pImpl->psConstArena.size() - psBase ||
             draw.psConstSize > sizeof( MtaPSConstantsCB ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData,
                                        "a queued draw's constant block is not in the frame arena or exceeds its constant buffer" );
            continue;
        }
        const CMtaShaderBridge::Impl::ReplayConstantArenaSlice& vsSlice =
            ( replayArenaActive && drawIndex < m_pImpl->replayVsSlices.size() ) ? m_pImpl->replayVsSlices[drawIndex] : emptyArenaSlice;
        const CMtaShaderBridge::Impl::ReplayConstantArenaSlice& psSlice =
            ( replayArenaActive && drawIndex < m_pImpl->replayPsSlices.size() ) ? m_pImpl->replayPsSlices[drawIndex] : emptyArenaSlice;
        const CMtaShaderBridge::Impl::ReplayConstantArenaSlice& skinSlice =
            ( replayArenaActive && drawIndex < m_pImpl->replaySkinSlices.size() ) ? m_pImpl->replaySkinSlices[drawIndex] : emptyArenaSlice;
        const bool useArenaConstants = replayArenaActive && arenaSliceReady( vsSlice ) && arenaSliceReady( psSlice ) &&
                                       ( !draw.hasSkinBones || arenaSliceReady( skinSlice ) );

        MtaPerf::ScopedTimer perfConstantUpload( MtaPerf::TimerMetric::ReplayConstantUpload, perfEnabled );
        D3D11_MAPPED_SUBRESOURCE mapRes{};
        if ( useArenaConstants )
        {
            if ( vsSlice.numConstants != 0u )
            {
                ID3D11Buffer* vsBuf = m_pImpl->replayConstChunkPool[vsSlice.chunkIndex];
                UINT first = vsSlice.firstConstant;
                UINT num = vsSlice.numConstants;
                m_pImpl->context1->VSSetConstantBuffers1( 13, 1, &vsBuf, &first, &num );
            }
            if ( psSlice.numConstants != 0u )
            {
                ID3D11Buffer* psBuf = m_pImpl->replayConstChunkPool[psSlice.chunkIndex];
                UINT first = psSlice.firstConstant;
                UINT num = psSlice.numConstants;
                m_pImpl->context1->PSSetConstantBuffers1( 13, 1, &psBuf, &first, &num );
            }
        }
        else
        {
            if ( draw.vsConstSize != 0u )
            {
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrVsMap = ctx->Map( m_pImpl->vsCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrVsMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrVsMap ) )
                        ctx->Unmap( m_pImpl->vsCB11[ringSlot], 0 );
                    m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the vertex constant buffer could not be written" );
                    continue;
                }
                std::memcpy( mapRes.pData, m_pImpl->vsConstArena.data() + vsBase, draw.vsConstSize );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( draw.vsConstSize ) );
                ctx->Unmap( m_pImpl->vsCB11[ringSlot], 0 );
            }

            if ( draw.psConstSize != 0u )
            {
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrPsMap = ctx->Map( m_pImpl->psCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrPsMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrPsMap ) )
                        ctx->Unmap( m_pImpl->psCB11[ringSlot], 0 );
                    m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the pixel constant buffer could not be written" );
                    continue;
                }
                std::memcpy( mapRes.pData, m_pImpl->psConstArena.data() + psBase, draw.psConstSize );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( draw.psConstSize ) );
                ctx->Unmap( m_pImpl->psCB11[ringSlot], 0 );
            }

            ctx->VSSetConstantBuffers( 13, 1, &m_pImpl->vsCB11[ringSlot] );
            ctx->PSSetConstantBuffers( 13, 1, &m_pImpl->psCB11[ringSlot] );
        }

        if ( draw.hasSkinBones )
        {
            // Containment by subtraction: boneOffset is 32-bit, so offset + count would wrap and pass the test.
            const size_t boneBase = static_cast<size_t>( draw.boneOffset );
            if ( boneBase > m_pImpl->skinBoneArena.size() ||
                 m_pImpl->skinBoneArena.size() - boneBase < kSkinBoneCount )
            {
                // The record outlived the arena it names, so refuse instead of skinning from another draw's bones.
                m_pImpl->ReportReplayIssue( ReplayIssueSkinBones,
                                            "a skinned draw names a bone set that is no longer in the frame arena" );
                continue;
            }
            if ( useArenaConstants )
            {
                ID3D11Buffer* skinBuf = m_pImpl->replayConstChunkPool[skinSlice.chunkIndex];
                UINT first = skinSlice.firstConstant;
                UINT num = skinSlice.numConstants;
                m_pImpl->context1->VSSetConstantBuffers1( 3, 1, &skinBuf, &first, &num );
            }
            else
            {
                const RwMatrix4x3* bones = m_pImpl->skinBoneArena.data() + boneBase;
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrSkinMap = ctx->Map( m_pImpl->skinCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrSkinMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrSkinMap ) )
                        ctx->Unmap( m_pImpl->skinCB11[ringSlot], 0 );
                    m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the skin matrix buffer could not be written" );
                    continue;
                }
                // The generated replay shader reads only the current 64-bone array; the previous array is native
                // motion-vector state, so no duplicate copy is written.
                std::memcpy( mapRes.pData, bones, kSkinBoneCount * sizeof( RwMatrix4x3 ) );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                              static_cast<std::uint64_t>( kSkinBoneCount * sizeof( RwMatrix4x3 ) ) );
                ctx->Unmap( m_pImpl->skinCB11[ringSlot], 0 );
                ctx->VSSetConstantBuffers( 3, 1, &m_pImpl->skinCB11[ringSlot] );
            }
        }
        perfConstantUpload.End();

        // Bind geometry buffers.
        MtaPerf::ScopedTimer perfGeometryUpload( MtaPerf::TimerMetric::ReplayGeometryUpload, perfEnabled );
        if ( draw.hasInlineGeometry )
        {
            const size_t vertexBase = static_cast<size_t>( draw.inlineVertexOffset );
            if ( draw.vertexCount == 0 || vertexBase > m_pImpl->inlineVertexArena.size() ||
                 m_pImpl->inlineVertexArena.size() - vertexBase < draw.vertexCount )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueVertexData,
                                            "a queued draw's inline vertices are not in the frame arena" );
                continue;
            }
            const size_t vertexBytes = static_cast<size_t>( draw.vertexCount ) * sizeof( RwIm3DVertex );
            size_t indexBase = 0;
            size_t indexBytes = 0;
            if ( draw.indexed )
            {
                indexBase = static_cast<size_t>( draw.inlineIndexOffset );
                if ( draw.indexCount == 0 || indexBase > m_pImpl->inlineIndexArena.size() ||
                     m_pImpl->inlineIndexArena.size() - indexBase < draw.indexCount )
                {
                    m_pImpl->ReportReplayIssue( ReplayIssueIndexData,
                                                "a queued draw's inline indices are not in the frame arena" );
                    continue;
                }
                indexBytes = static_cast<size_t>( draw.indexCount ) * sizeof( uint16_t );
            }
            const size_t maxVertexBase = static_cast<size_t>( (std::numeric_limits<UINT>::max)() ) / sizeof( RwIm3DVertex );
            const size_t maxIndexBase = static_cast<size_t>( (std::numeric_limits<UINT>::max)() ) / sizeof( uint16_t );
            const bool useArenaGeometry = m_pImpl->replayGeometryArenaActive && m_pImpl->replayGeomVB != nullptr &&
                                          ( !draw.indexed || m_pImpl->replayGeomIB != nullptr ) &&
                                          vertexBase <= maxVertexBase && ( !draw.indexed || indexBase <= maxIndexBase );
            if ( useArenaGeometry )
            {
                UINT stride = sizeof( RwIm3DVertex );
                UINT vertexOffset = static_cast<UINT>( vertexBase * sizeof( RwIm3DVertex ) );
                ctx->IASetVertexBuffers( 0, 1, &m_pImpl->replayGeomVB, &stride, &vertexOffset );
                if ( draw.indexed )
                {
                    const UINT indexOffset = static_cast<UINT>( indexBase * sizeof( uint16_t ) );
                    ctx->IASetIndexBuffer( m_pImpl->replayGeomIB, DXGI_FORMAT_R16_UINT, indexOffset );
                }
            }
            else
            {
                if ( m_pImpl->im3dDynVBCap[ringSlot] < draw.vertexCount )
                {
                    ReleaseCom( m_pImpl->im3dDynVB[ringSlot] );
                    m_pImpl->im3dDynVBCap[ringSlot] = (std::max)( draw.vertexCount, 256u );
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = m_pImpl->im3dDynVBCap[ringSlot] * sizeof( RwIm3DVertex );
                    bd.Usage = D3D11_USAGE_DYNAMIC;
                    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    if ( FAILED( dev->CreateBuffer( &bd, nullptr, &m_pImpl->im3dDynVB[ringSlot] ) ) )
                    {
                        m_pImpl->im3dDynVBCap[ringSlot] = 0;
                        m_pImpl->ReportReplayIssue( ReplayIssueVertexData, "the replay vertex buffer could not be created" );
                        continue;
                    }
                }
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                const HRESULT hrIm3dVbMap = ctx->Map( m_pImpl->im3dDynVB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                if ( FAILED( hrIm3dVbMap ) || mapRes.pData == nullptr )
                {
                    if ( SUCCEEDED( hrIm3dVbMap ) )
                        ctx->Unmap( m_pImpl->im3dDynVB[ringSlot], 0 );
                    m_pImpl->ReportReplayIssue( ReplayIssueVertexData, "the replay vertex buffer could not be written" );
                    continue;
                }
                std::memcpy( mapRes.pData, m_pImpl->inlineVertexArena.data() + vertexBase, vertexBytes );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( vertexBytes ) );
                ctx->Unmap( m_pImpl->im3dDynVB[ringSlot], 0 );
                UINT stride = sizeof( RwIm3DVertex );
                UINT offset = 0;
                ctx->IASetVertexBuffers( 0, 1, &m_pImpl->im3dDynVB[ringSlot], &stride, &offset );

                if ( draw.indexed )
                {
                    if ( m_pImpl->im3dDynIBCap[ringSlot] < draw.indexCount )
                    {
                        ReleaseCom( m_pImpl->im3dDynIB[ringSlot] );
                        m_pImpl->im3dDynIBCap[ringSlot] = (std::max)( draw.indexCount, 512u );
                        D3D11_BUFFER_DESC bd{};
                        bd.ByteWidth = m_pImpl->im3dDynIBCap[ringSlot] * sizeof( uint16_t );
                        bd.Usage = D3D11_USAGE_DYNAMIC;
                        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
                        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                        if ( FAILED( dev->CreateBuffer( &bd, nullptr, &m_pImpl->im3dDynIB[ringSlot] ) ) )
                        {
                            m_pImpl->im3dDynIBCap[ringSlot] = 0;
                            m_pImpl->ReportReplayIssue( ReplayIssueIndexData, "the replay index buffer could not be created" );
                            continue;
                        }
                    }
                    MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
                    const HRESULT hrIm3dIbMap = ctx->Map( m_pImpl->im3dDynIB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes );
                    if ( FAILED( hrIm3dIbMap ) || mapRes.pData == nullptr )
                    {
                        if ( SUCCEEDED( hrIm3dIbMap ) )
                            ctx->Unmap( m_pImpl->im3dDynIB[ringSlot], 0 );
                        m_pImpl->ReportReplayIssue( ReplayIssueIndexData, "the replay index buffer could not be written" );
                        continue;
                    }
                    std::memcpy( mapRes.pData, m_pImpl->inlineIndexArena.data() + indexBase, indexBytes );
                    MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( indexBytes ) );
                    ctx->Unmap( m_pImpl->im3dDynIB[ringSlot], 0 );
                    ctx->IASetIndexBuffer( m_pImpl->im3dDynIB[ringSlot], DXGI_FORMAT_R16_UINT, 0 );
                }
            }
        }
        else
        {
            ctx->IASetVertexBuffers( 0, 1, &draw.vb, &draw.vbStride, &draw.vbOffset );
            // Indices come from the caller's buffer, and these pipelines build only 16-bit ones, so a wider buffer misreads.
            ctx->IASetIndexBuffer( draw.ib, DXGI_FORMAT_R16_UINT, 0 );
        }
        perfGeometryUpload.End();

        MtaPerf::ScopedTimer perfBind( MtaPerf::TimerMetric::ReplayBind, perfEnabled );
        // Resolved before anything is bound so a state that failed to create costs one draw instead of leaving the
        // pipeline half-bound with a default state that does not match reversed-Z.
        // A draw that tests the geometry-pass depth without writing it lands exactly on its own surface here, so it is
        // nudged one reversed-Z unit closer rather than flickering. Both bias terms must be zero to land on the surface.
        RasterStateKey replayRasterKey = draw.rasterKey;
        if ( draw.depthKey.depthEnable && !draw.depthKey.zWrite && replayRasterKey.depthBias == 0 &&
             replayRasterKey.slopeBias == 0.0f )
        {
            replayRasterKey.depthBias = 1;
            if ( !m_pImpl->depthNudgeRecorded && g_pDebug != nullptr )
            {
                // Built inside a guard because this runs between the capture and the restore: an escaping failure would skip the restore.
                try
                {
                    std::ostringstream text;
                    text << "MTA replay depth nudge applied: captured bias=" << draw.rasterKey.depthBias
                         << " slope=" << draw.rasterKey.slopeBias;
                    if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                        m_pImpl->depthNudgeRecorded = true;
                }
                catch ( ... )
                {
                }
            }
        }
        // A draw that asks for a stencil test against a view with no stencil plane compares against a plane that does
        // not exist, which decodes to nothing at all. The depth test is kept and the stencil test is dropped, so the
        // geometry the content drew still reaches the target without the mask it drew through. Held in a local copy
        // rather than written back into the queued draw, because the key is the record of what was captured and the
        // adaptation belongs to this pass.
        DepthStateKey replayDepthKey = draw.depthKey;
        if ( draw.depthKey.stencilEnable && !replayStencilPlaneAvailable )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueStencilTarget,
                                        "a queued draw tests stencil against a depth view with no stencil plane, so the stencil test is skipped" );
            replayDepthKey.stencilEnable = 0;
        }
        ID3D11BlendState* blendState = m_pImpl->GetBlendState( draw.blendKey );
        ID3D11DepthStencilState* depthState = m_pImpl->GetDepthState( replayDepthKey );
        ID3D11RasterizerState* rasterState = m_pImpl->GetRasterState( replayRasterKey );
        if ( blendState == nullptr || depthState == nullptr || rasterState == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueStateObject, "a pipeline state object could not be created" );
            continue;
        }

        // Samplers are resolved here with the rest of the state rather than at the bind below, so a sampler that
        // failed to create costs this draw before anything is bound rather than after. A null sampler is not fatal to
        // the device but it is fatal to the draw: the slot keeps whatever the previous draw left in it. A sampler that
        // could not be created is therefore replaced by the default one, which samples in the only way that cannot
        // read outside the texture, rather than dropping the draw and its geometry with it.
        ID3D11SamplerState* samsPs[kCapturePsSamplerSlotCount]{};
        ID3D11SamplerState* samsVs[kCaptureVsSamplerSlotCount]{};
        bool samplersReady = true;
        for ( uint32_t remaining = psMask; remaining != 0u && samplersReady; remaining &= remaining - 1u )
        {
            const unsigned s = LowestSetBit( remaining );
            samsPs[s] = m_pImpl->GetSamplerState( draw.samplers[s] );
            if ( samsPs[s] == nullptr )
            {
                samsPs[s] = m_pImpl->GetDefaultSamplerState();
                if ( samsPs[s] == nullptr )
                    samplersReady = false;
            }
        }
        for ( uint32_t remaining = vsMask; remaining != 0u && samplersReady; remaining &= remaining - 1u )
        {
            const unsigned s = LowestSetBit( remaining );
            const size_t slot = kCaptureVsSamplerSlotBase + s;
            samsVs[s] = m_pImpl->GetSamplerState( draw.samplers[slot] );
            if ( samsVs[s] == nullptr )
            {
                samsVs[s] = m_pImpl->GetDefaultSamplerState();
                if ( samsVs[s] == nullptr )
                    samplersReady = false;
            }
        }
        if ( !samplersReady )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueSamplerState, "a sampler state object could not be created" );
            continue;
        }

        if ( boundLayout != draw.dx11IL )
        {
            ctx->IASetInputLayout( draw.dx11IL );
            boundLayout = draw.dx11IL;
        }
        if ( boundTopology != draw.topology )
        {
            ctx->IASetPrimitiveTopology( draw.topology );
            boundTopology = draw.topology;
        }
        if ( boundVS != draw.dx11VS )
        {
            ctx->VSSetShader( draw.dx11VS, nullptr, 0 );
            boundVS = draw.dx11VS;
        }
        if ( boundPS != draw.dx11PS )
        {
            ctx->PSSetShader( draw.dx11PS, nullptr, 0 );
            boundPS = draw.dx11PS;
        }

        ID3D11ShaderResourceView* psSrvs[kCapturePsSamplerSlotCount]{};
        for ( uint32_t remaining = psMask; remaining != 0u; remaining &= remaining - 1u )
        {
            const unsigned s = LowestSetBit( remaining );
            psSrvs[s] = draw.usesDepthBuffer[s] ? stdDepthSRV : draw.srvs[s];
        }
        ID3D11ShaderResourceView* vsSrvs[kCaptureVsSamplerSlotCount]{};
        for ( uint32_t remaining = vsMask; remaining != 0u; remaining &= remaining - 1u )
        {
            const unsigned s = LowestSetBit( remaining );
            const size_t slot = kCaptureVsSamplerSlotBase + s;
            vsSrvs[s] = draw.usesDepthBuffer[slot] ? stdDepthSRV : draw.srvs[slot];
        }
        // Bind each changed contiguous run of set stages the stage's own shader uses. Gap stages are skipped by the
        // bind: a slot left bound by an earlier wider-mask draw stays as it is, while their captured sampler reads
        // still cover the slot in the rest of the found-state hand-back.
        const auto bindSrvMask = [&]( uint32_t mask, bool pixelStage, ID3D11ShaderResourceView* const* srvs )
        {
            ID3D11ShaderResourceView** bound = pixelStage ? boundPsSrvs : boundVsSrvs;
            bool* slotBound = pixelStage ? psSrvSlotBound : vsSrvSlotBound;
            const UINT maxSlots = pixelStage ? static_cast<UINT>( kCapturePsSamplerSlotCount )
                                             : static_cast<UINT>( kCaptureVsSamplerSlotCount );
            uint32_t remaining = mask & ( ( 1u << maxSlots ) - 1u );
            while ( remaining != 0u )
            {
                const UINT start = LowestSetBit( remaining );
                remaining &= ~( 1u << start );
                UINT end = start + 1u;
                while ( end < maxSlots && ( remaining & ( 1u << end ) ) != 0u )
                {
                    remaining &= ~( 1u << end );
                    ++end;
                }
                bool changed = false;
                for ( UINT s = start; s < end; ++s )
                {
                    if ( !slotBound[s] || bound[s] != srvs[s] )
                    {
                        changed = true;
                        break;
                    }
                }
                if ( !changed )
                    continue;
                const UINT count = end - start;
                if ( pixelStage )
                    ctx->PSSetShaderResources( start, count, &srvs[start] );
                else
                    ctx->VSSetShaderResources( start, count, &srvs[start] );
                for ( UINT s = start; s < end; ++s )
                {
                    bound[s] = srvs[s];
                    slotBound[s] = true;
                }
            }
        };
        const auto bindSamplerMask = [&]( uint32_t mask, bool pixelStage, ID3D11SamplerState* const* sams )
        {
            ID3D11SamplerState** bound = pixelStage ? boundPsSams : boundVsSams;
            bool* slotBound = pixelStage ? psSamSlotBound : vsSamSlotBound;
            const UINT maxSlots = pixelStage ? static_cast<UINT>( kCapturePsSamplerSlotCount )
                                             : static_cast<UINT>( kCaptureVsSamplerSlotCount );
            uint32_t remaining = mask & ( ( 1u << maxSlots ) - 1u );
            while ( remaining != 0u )
            {
                const UINT start = LowestSetBit( remaining );
                remaining &= ~( 1u << start );
                UINT end = start + 1u;
                while ( end < maxSlots && ( remaining & ( 1u << end ) ) != 0u )
                {
                    remaining &= ~( 1u << end );
                    ++end;
                }
                bool changed = false;
                for ( UINT s = start; s < end; ++s )
                {
                    if ( !slotBound[s] || bound[s] != sams[s] )
                    {
                        changed = true;
                        break;
                    }
                }
                if ( !changed )
                    continue;
                const UINT count = end - start;
                if ( pixelStage )
                    ctx->PSSetSamplers( start, count, &sams[start] );
                else
                    ctx->VSSetSamplers( start, count, &sams[start] );
                for ( UINT s = start; s < end; ++s )
                {
                    bound[s] = sams[s];
                    slotBound[s] = true;
                }
            }
        };
        bindSrvMask( psMask, true, psSrvs );
        bindSrvMask( vsMask, false, vsSrvs );
        bindSamplerMask( psMask, true, samsPs );
        bindSamplerMask( vsMask, false, samsVs );

        // Per-draw bind argument in Direct3D 11, derived from the captured colour in the order the constants use.
        const float drawBlendFactor[4] =
        {
            ( ( draw.blendFactor >> 16 ) & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 8 ) & 0xFF ) / 255.0f,
            ( draw.blendFactor & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 24 ) & 0xFF ) / 255.0f
        };

        // Both interfaces accept the full 32-bit sample coverage word; D3D9 16x masks use bits above the low byte.
        const UINT drawSampleMask = static_cast<UINT>( draw.sampleMask );
        if ( boundBlend != blendState || boundSampleMask != drawSampleMask ||
             boundBlendFactor[0] != drawBlendFactor[0] || boundBlendFactor[1] != drawBlendFactor[1] ||
             boundBlendFactor[2] != drawBlendFactor[2] || boundBlendFactor[3] != drawBlendFactor[3] )
        {
            ctx->OMSetBlendState( blendState, drawBlendFactor, drawSampleMask );
            boundBlend = blendState;
            std::memcpy( boundBlendFactor, drawBlendFactor, sizeof( boundBlendFactor ) );
            boundSampleMask = drawSampleMask;
        }
        if ( boundDepth != depthState || boundStencilRef != draw.stencilRef )
        {
            ctx->OMSetDepthStencilState( depthState, draw.stencilRef );
            boundDepth = depthState;
            boundStencilRef = draw.stencilRef;
        }
        if ( boundRaster != rasterState )
        {
            ctx->RSSetState( rasterState );
            boundRaster = rasterState;
        }
        // A scissor rectangle is also a bind argument rather than part of the rasterizer state, and the rectangle the
        // content set is carried over unchanged. No shift is needed because the rectangle is read from the same proxy
        // device and target 0 that the replay writes, and the capture additionally clears the test when that target
        // does not agree in extent with the camera framebuffer, so a draw reaching this bind was measured against the
        // surface it is about to be replayed onto. A rectangle whose extent could not be established never reaches
        // this bind at all.
        if ( draw.rasterKey.scissorEnable )
        {
            const D3D11_RECT& rect = draw.scissorRect;
            if ( !boundScissorValid || boundScissor.left != rect.left || boundScissor.top != rect.top ||
                 boundScissor.right != rect.right || boundScissor.bottom != rect.bottom )
            {
                ctx->RSSetScissorRects( 1, &draw.scissorRect );
                boundScissor = rect;
                boundScissorValid = true;
            }
        }

        perfBind.End();
        {
            const MtaPerf::ScopedTimer perfDraw( MtaPerf::TimerMetric::ReplayDraw, perfEnabled );
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::ReplayDraws );
            if ( draw.indexed )
                ctx->DrawIndexed( draw.indexCount, draw.startIndex, draw.baseVertex );
            else
                ctx->Draw( draw.vertexCount, 0 );
        }
    }
    perfReplayLoop.End();
    const MtaPerf::ScopedTimer perfReplayCleanup( MtaPerf::TimerMetric::ReplayCleanup, perfEnabled );

    ctx->PSSetShaderResources( 0, static_cast<UINT>( kCapturePsSamplerSlotCount ), prevPsSrvs );
    ctx->VSSetShaderResources( 0, static_cast<UINT>( kCaptureVsSamplerSlotCount ), prevVsSrvs );
    ctx->PSSetSamplers( 0, static_cast<UINT>( kCapturePsSamplerSlotCount ), prevPsSamplers );
    ctx->VSSetSamplers( 0, static_cast<UINT>( kCaptureVsSamplerSlotCount ), prevVsSamplers );
    ctx->VSSetConstantBuffers( 3, 1, &prevVsCB3 );
    ctx->VSSetConstantBuffers( 13, 1, &prevVsCB13 );
    ctx->PSSetConstantBuffers( 13, 1, &prevPsCB13 );
    ReleaseCom( prevVsCB3 );
    ReleaseCom( prevVsCB13 );
    ReleaseCom( prevPsCB13 );
    for ( ID3D11ShaderResourceView* view : prevPsSrvs )
        ReleaseCom( view );
    for ( ID3D11ShaderResourceView* view : prevVsSrvs )
        ReleaseCom( view );
    for ( ID3D11SamplerState* sampler : prevPsSamplers )
        ReleaseCom( sampler );
    for ( ID3D11SamplerState* sampler : prevVsSamplers )
        ReleaseCom( sampler );
    // A count of zero is a meaningful restore for a pipeline that had no rectangle, but the argument is an array
    // pointer that cannot describe one, so the replay leaves a full-target rectangle instead of leaving the last
    // replayed draw's clip in force. The extent comes from the proxy target the scissor test was captured against,
    // which is the surface the replay writes and the one the frame measures. The camera framebuffer is the fallback
    // where the frame recorded no proxy extent, where the recorded extent belongs to an earlier frame, or where it
    // measured zero, so it can be a different surface from the one the rectangles were measured on. A rectangle left
    // behind could not clip anything on its own account, because RSSetState below hands the rasterizer state back and
    // that state carries the scissor test enable, but a full rectangle states the intent instead of relying on that
    // interaction.
    if ( prevScissorCount == 0u )
    {
        LONG restoreWidth = 0;
        LONG restoreHeight = 0;
        if ( m_pImpl->scissorTargetValid && m_pImpl->scissorTargetFrame == m_pImpl->frameCounter &&
             m_pImpl->scissorTargetWidth != 0u && m_pImpl->scissorTargetHeight != 0u )
        {
            restoreWidth = static_cast<LONG>( m_pImpl->scissorTargetWidth );
            restoreHeight = static_cast<LONG>( m_pImpl->scissorTargetHeight );
        }
        else
        {
            const RwRaster* pRestoreRaster = ( Scene.m_pRwCamera != nullptr ) ? Scene.m_pRwCamera->frameBuffer : nullptr;
            if ( pRestoreRaster != nullptr && pRestoreRaster->width > 0 && pRestoreRaster->height > 0 )
            {
                restoreWidth = static_cast<LONG>( pRestoreRaster->width );
                restoreHeight = static_cast<LONG>( pRestoreRaster->height );
            }
        }

        if ( restoreWidth > 0 && restoreHeight > 0 )
        {
            prevScissorRects[0].left = 0;
            prevScissorRects[0].top = 0;
            prevScissorRects[0].right = restoreWidth;
            prevScissorRects[0].bottom = restoreHeight;
            prevScissorCount = 1u;
        }
        else
        {
            m_pImpl->ReportReplayIssue( ReplayIssueScissorRestore,
                                        "the pipeline held no scissor rectangle and the target extent could not be read, so the restore is skipped" );
        }
    }
    if ( prevScissorCount > 0u )
        ctx->RSSetScissorRects( prevScissorCount, prevScissorRects );
    ctx->OMSetBlendState( prevBlendState, prevBlendFactor, prevSampleMask );
    ctx->OMSetDepthStencilState( prevDepthState, prevStencilRef );
    ctx->RSSetState( prevRasterState );
    ReleaseCom( prevBlendState );
    ReleaseCom( prevDepthState );
    ReleaseCom( prevRasterState );
    // Restore every pipeline slot this replay touched to the exact values read before the replay; the targeted
    // restore replaces whole-cache invalidation because the engine's state records still describe the device.
    ctx->HSSetShader( prevHullShader, nullptr, 0 );
    ctx->DSSetShader( prevDomainShader, nullptr, 0 );
    ctx->GSSetShader( prevGeometryShader, nullptr, 0 );
    ctx->VSSetShader( prevVertexShader, nullptr, 0 );
    ctx->PSSetShader( prevPixelShader, nullptr, 0 );
    ctx->IASetInputLayout( prevInputLayout );
    ctx->IASetPrimitiveTopology( prevTopology );
    ctx->IASetVertexBuffers( 0, 1, &prevVertexBuffer, &prevVertexStride, &prevVertexOffset );
    ctx->IASetIndexBuffer( prevIndexBuffer, prevIndexFormat, prevIndexOffset );
    ReleaseCom( prevHullShader );
    ReleaseCom( prevDomainShader );
    ReleaseCom( prevGeometryShader );
    ReleaseCom( prevVertexShader );
    ReleaseCom( prevPixelShader );
    ReleaseCom( prevInputLayout );
    ReleaseCom( prevVertexBuffer );
    ReleaseCom( prevIndexBuffer );
    // Restore the render targets and depth view bound before the replay, and keep the state-manager target cache in
    // step so a later flush does not skip re-issuing them.
    ctx->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevReplayRTVs, prevReplayDSV );
    if ( g_pStateMgr != nullptr )
    {
        g_pStateMgr->SetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevReplayRTVs, prevReplayDSV );
        g_pStateMgr->FlushRenderTargets();
    }
    for ( ID3D11RenderTargetView* view : prevReplayRTVs )
        ReleaseCom( view );
    ReleaseCom( prevReplayDSV );
    m_pImpl->ClearQueuedDraws();
}
