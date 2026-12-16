// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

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

    MtaPerf::ScopedTimer perfReplaySetup( MtaPerf::TimerMetric::ReplaySetup, perfEnabled );
    // Ensure readable standard-Z depth SRV is ready once if any queued shader uses DEPTHBUFFER.
    bool needsStdDepthSRV = false;
    for ( const auto& draw : m_pImpl->queuedDraws )
    {
        for ( bool b : draw.usesDepthBuffer )
        {
            if ( b ) { needsStdDepthSRV = true; break; }
        }
        if ( needsStdDepthSRV ) break;
    }
    bool stdDepthRefreshed = true;
    if ( needsStdDepthSRV && Scene.m_pRwCamera != nullptr && Scene.m_pRwCamera->zBuffer != nullptr )
        stdDepthRefreshed = bridge->UpdateStdZDepthSRV( Scene.m_pRwCamera->zBuffer );
    ID3D11ShaderResourceView* stdDepthSRV = bridge->GetStdZDepthSRV();
    if ( needsStdDepthSRV && stdDepthSRV == nullptr )
        m_pImpl->ReportReplayIssue( ReplayIssueDepthView,
                                    "the standard-Z depth view is unavailable, so draws that sample depth read zero" );
    else if ( needsStdDepthSRV && !stdDepthRefreshed )
        // The update leaves the previous frame's view in place when it fails, so a non-null view here says nothing
        // about whether this frame's depth reached it. Reporting only the null case hides every stale-frame read.
        m_pImpl->ReportReplayIssue( ReplayIssueDepthRefresh,
                                    "the standard-Z depth view could not be refreshed, so draws that sample depth read the previous frame" );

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
    // start from the state they had rather than from whatever the last replayed draw happened to ask for. The restore
    // is the whole of the mechanism when no state manager is present. Where one is present the restore still runs and
    // the invalidation at the end of this function then drops those three bindings and re-issues them from the
    // manager's own records, so the device is handed back a defined state on both paths and the later issue is the
    // manager's authoritative one rather than a correction of the restore.
    ID3D11BlendState* prevBlendState = nullptr;
    ID3D11DepthStencilState* prevDepthState = nullptr;
    ID3D11RasterizerState* prevRasterState = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFF;
    UINT prevStencilRef = 0;
    ctx->OMGetBlendState( &prevBlendState, prevBlendFactor, &prevSampleMask );
    ctx->OMGetDepthStencilState( &prevDepthState, &prevStencilRef );
    ctx->RSGetState( &prevRasterState );
    // Slot 3 belongs to the native skinning pipeline, which binds it per skinned draw; captured here so the replay
    // hands the slot back as it found it rather than as the replay left it.
    ID3D11Buffer* prevVsCB3 = nullptr;
    ctx->VSGetConstantBuffers( 3, 1, &prevVsCB3 );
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
    ID3D11ShaderResourceView* boundSrvs[8]{};
    bool srvSlotBound[8]{};
    ID3D11SamplerState* boundSams[8]{};
    bool samSlotBound[8]{};
    ID3D11BlendState* boundBlend = nullptr;
    FLOAT boundBlendFactor[4]{};
    UINT boundSampleMask = 0;
    ID3D11DepthStencilState* boundDepth = nullptr;
    UINT boundStencilRef = 0;
    ID3D11RasterizerState* boundRaster = nullptr;
    D3D11_RECT boundScissor{};
    bool boundScissorValid = false;
    perfReplaySetup.End();
    MtaPerf::ScopedTimer perfReplayLoop( MtaPerf::TimerMetric::ReplayLoop, perfEnabled );
    for ( const auto& draw : m_pImpl->queuedDraws )
    {
        ++g_bridgeCost.replayedDraws;
        if ( draw.dx11VS == nullptr || draw.dx11IL == nullptr || draw.dx11PS == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueNoShaders, "a queued draw has no translated shader or input layout" );
            continue;
        }
        const int stageCount = ( draw.stageCount <= 8 ) ? static_cast<int>( draw.stageCount ) : 8;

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

        // Slot 13 takes both constant buffers, from this draw's ring slot rather than 1 buffer every draw renames.
        const size_t ringSlot = m_pImpl->replayRingCursor;
        m_pImpl->replayRingCursor = ( m_pImpl->replayRingCursor + 1u ) % kReplayRingDepth;

        // Read from the frame arena by the recorded slot; a slot outside it means the record outlived the queue, so refuse.
        if ( draw.vsConstOffset >= m_pImpl->vsConstArena.size() ||
             draw.psConstOffset >= m_pImpl->psConstArena.size() )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData,
                                        "a queued draw's constant block is not in the frame arena" );
            continue;
        }
        const MtaVSConstantsCB& vsConsts = m_pImpl->vsConstArena[draw.vsConstOffset];
        const MtaPSConstantsCB& psConsts = m_pImpl->psConstArena[draw.psConstOffset];

        MtaPerf::ScopedTimer perfConstantUpload( MtaPerf::TimerMetric::ReplayConstantUpload, perfEnabled );
        D3D11_MAPPED_SUBRESOURCE mapRes{};
        MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
        if ( FAILED( ctx->Map( m_pImpl->vsCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the vertex constant buffer could not be written" );
            continue;
        }
        std::memcpy( mapRes.pData, &vsConsts, sizeof( vsConsts ) );
        MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( sizeof( vsConsts ) ) );
        ctx->Unmap( m_pImpl->vsCB11[ringSlot], 0 );

        MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
        if ( FAILED( ctx->Map( m_pImpl->psCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the pixel constant buffer could not be written" );
            continue;
        }
        std::memcpy( mapRes.pData, &psConsts, sizeof( psConsts ) );
        MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes, static_cast<std::uint64_t>( sizeof( psConsts ) ) );
        ctx->Unmap( m_pImpl->psCB11[ringSlot], 0 );

        ctx->VSSetConstantBuffers( 13, 1, &m_pImpl->vsCB11[ringSlot] );
        ctx->PSSetConstantBuffers( 13, 1, &m_pImpl->psCB11[ringSlot] );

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
            const RwMatrix4x3* bones = m_pImpl->skinBoneArena.data() + boneBase;
            MtaPerf::Increment( MtaPerf::CounterMetric::ReplayMapCalls );
            if ( FAILED( ctx->Map( m_pImpl->skinCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the skin matrix buffer could not be written" );
                continue;
            }
            auto* dstSkin = static_cast<PerSkinMatrixBuffer*>( mapRes.pData );
            std::memcpy( dstSkin->mSkinToWorldMatrices, bones, kSkinBoneCount * sizeof( RwMatrix4x3 ) );
            // Bones for a frame only, no history: a difference reads zero motion, which beats a guessed previous frame.
            std::memcpy( dstSkin->mSkinToWorldMatricesPrev, bones, kSkinBoneCount * sizeof( RwMatrix4x3 ) );
            MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                          static_cast<std::uint64_t>( 2u * kSkinBoneCount * sizeof( RwMatrix4x3 ) ) );
            ctx->Unmap( m_pImpl->skinCB11[ringSlot], 0 );
            ctx->VSSetConstantBuffers( 3, 1, &m_pImpl->skinCB11[ringSlot] );
        }
        perfConstantUpload.End();

        // Bind geometry buffers.
        MtaPerf::ScopedTimer perfGeometryUpload( MtaPerf::TimerMetric::ReplayGeometryUpload, perfEnabled );
        if ( draw.inlineGeometry != nullptr && !draw.inlineGeometry->vertices.empty() )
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
            if ( FAILED( ctx->Map( m_pImpl->im3dDynVB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueVertexData, "the replay vertex buffer could not be written" );
                continue;
            }
            std::memcpy( mapRes.pData, draw.inlineGeometry->vertices.data(), draw.inlineGeometry->vertices.size() );
            MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                          static_cast<std::uint64_t>( draw.inlineGeometry->vertices.size() ) );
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
                if ( FAILED( ctx->Map( m_pImpl->im3dDynIB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
                {
                    m_pImpl->ReportReplayIssue( ReplayIssueIndexData, "the replay index buffer could not be written" );
                    continue;
                }
                std::memcpy( mapRes.pData, draw.inlineGeometry->indices.data(), draw.inlineGeometry->indices.size() * sizeof( uint16_t ) );
                MtaPerf::Add( MtaPerf::CounterMetric::ReplayMapBytes,
                              static_cast<std::uint64_t>( draw.inlineGeometry->indices.size() * sizeof( uint16_t ) ) );
                ctx->Unmap( m_pImpl->im3dDynIB[ringSlot], 0 );
                ctx->IASetIndexBuffer( m_pImpl->im3dDynIB[ringSlot], DXGI_FORMAT_R16_UINT, 0 );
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
        ID3D11SamplerState* sams[8]{};
        bool samplersReady = true;
        for ( int s = 0; s < stageCount; ++s )
        {
            sams[s] = m_pImpl->GetSamplerState( draw.samplers[s] );
            if ( sams[s] == nullptr )
            {
                sams[s] = m_pImpl->GetDefaultSamplerState();
                if ( sams[s] == nullptr )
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

        ID3D11ShaderResourceView* srvs[8]{};
        for ( int s = 0; s < stageCount; ++s )
            srvs[s] = draw.usesDepthBuffer[s] ? stdDepthSRV : draw.srvs[s];
        // Stages 0..stageCount-1 (at most kCaptureStageCount) are considered; a changed range is re-bound as 1 call per stage type.
        int firstSrv = -1, lastSrv = -1;
        for ( int s = 0; s < stageCount; ++s )
        {
            if ( !srvSlotBound[s] || boundSrvs[s] != srvs[s] )
            {
                if ( firstSrv < 0 ) firstSrv = s;
                lastSrv = s;
            }
        }
        if ( firstSrv >= 0 )
        {
            const UINT count = static_cast<UINT>( lastSrv - firstSrv + 1 );
            ctx->PSSetShaderResources( static_cast<UINT>( firstSrv ), count, &srvs[firstSrv] );
            ctx->VSSetShaderResources( static_cast<UINT>( firstSrv ), count, &srvs[firstSrv] );
            for ( int s = firstSrv; s <= lastSrv; ++s )
            {
                boundSrvs[s] = srvs[s];
                srvSlotBound[s] = true;
            }
        }
        // The same slots go to the vertex stage too: an empty slot would blacken a translated vertex shader that samples t0.
        int firstSam = -1, lastSam = -1;
        for ( int s = 0; s < stageCount; ++s )
        {
            if ( !samSlotBound[s] || boundSams[s] != sams[s] )
            {
                if ( firstSam < 0 ) firstSam = s;
                lastSam = s;
            }
        }
        if ( firstSam >= 0 )
        {
            const UINT count = static_cast<UINT>( lastSam - firstSam + 1 );
            ctx->PSSetSamplers( static_cast<UINT>( firstSam ), count, &sams[firstSam] );
            ctx->VSSetSamplers( static_cast<UINT>( firstSam ), count, &sams[firstSam] );
            for ( int s = firstSam; s <= lastSam; ++s )
            {
                boundSams[s] = sams[s];
                samSlotBound[s] = true;
            }
        }

        // Per-draw bind argument in Direct3D 11, derived from the captured colour in the order the constants use.
        const float drawBlendFactor[4] =
        {
            ( ( draw.blendFactor >> 16 ) & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 8 ) & 0xFF ) / 255.0f,
            ( draw.blendFactor & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 24 ) & 0xFF ) / 255.0f
        };

        // Both interfaces index 1 bit per sample, so the low byte passes through: a zero mask must stay zero.
        const UINT drawSampleMask = static_cast<UINT>( draw.sampleMask & 0xFF );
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

    ID3D11ShaderResourceView* nullSrvs[8]{};
    ctx->PSSetShaderResources( 0, 8, nullSrvs );
    ctx->VSSetShaderResources( 0, 8, nullSrvs );
    ID3D11SamplerState* nullSams[8]{};
    ctx->PSSetSamplers( 0, 8, nullSams );
    ctx->VSSetSamplers( 0, 8, nullSams );
    ctx->VSSetConstantBuffers( 3, 1, &prevVsCB3 );
    ReleaseCom( prevVsCB3 );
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
    // The stages go back as this function found them. The invalidation at the end empties every shader record, these 3 included.
    ctx->HSSetShader( prevHullShader, nullptr, 0 );
    ctx->DSSetShader( prevDomainShader, nullptr, 0 );
    ctx->GSSetShader( prevGeometryShader, nullptr, 0 );
    ReleaseCom( prevHullShader );
    ReleaseCom( prevDomainShader );
    ReleaseCom( prevGeometryShader );
    ctx->VSSetShader( nullptr, nullptr, 0 );
    ctx->PSSetShader( nullptr, nullptr, 0 );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_UNDEFINED );
    {
        ID3D11Buffer* nullVertexBuffer = nullptr;
        const UINT nullStride = 0;
        const UINT nullOffset = 0;
        ctx->IASetVertexBuffers( 0, 1, &nullVertexBuffer, &nullStride, &nullOffset );
    }
    ctx->IASetIndexBuffer( nullptr, DXGI_FORMAT_UNKNOWN, 0 );

    // Every slot this replay binds is accounted for here. The pixel and vertex resources, the samplers, the shaders,
    // the input layout, the primitive topology and the vertex and index buffers are nulled rather than restored,
    // because they all belong to the pass that runs next and a stale binding from a replayed draw is a wrong read
    // rather than a missing one. The slot 3 constant buffer is handed back the value it held before the replay, above.
    // The slot 13 vertex and pixel block is not handed back: only the generated shaders here use b13, and no pass
    // outside this replay reads that slot without binding its own first. The blend, depth and rasterizer states are
    // the exception above because a state cannot be null without the pipeline losing its definition, so those three
    // are captured and returned instead. The hull, domain and geometry stages go back because those 3 were taken from a pass.

    // Synchronize RenderHook state manager & constant buffer caches after custom replay.
    {
        const MtaPerf::ScopedTimer perfInvalidate( MtaPerf::TimerMetric::ReplayStateInvalidation, perfEnabled );
        if ( g_pStateMgr != nullptr )
            g_pStateMgr->InvalidateStateCache();
        CD3D1XShader::InvalidateStateCache();
    }
    m_pImpl->ClearQueuedDraws();
}
