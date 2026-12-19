// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"
#include "../MtaPixelPack.h"

namespace
{
    const char* const g_szReadbackConvertPS = R"(
Texture2D<float4> txFrame : register(t0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 PS(VSOut i) : SV_Target
{
    float4 c = txFrame.Load(int3(int2(i.pos.xy), 0));
    return float4(c.rgb, 1.0f);
}
)";
}

bool CMtaBridge::ReadbackD3D9BackBufferToDX11( IDirect3DSurface9* pBackBuffer9, RwRaster* pColorFramebuffer )
{
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfReadback( MtaPerf::TimerMetric::RunPassesReadback, perfEnabled );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackLock, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackStaging, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackThreaded, false );
    // The readback writes the finished pass frame back to the DX11 source, so a later present copy must not skip it.
    m_bFrameTextureUploaded = false;
    if ( pBackBuffer9 == nullptr || m_pBackBuffer == nullptr || m_pDevice9 == nullptr || m_pContext == nullptr )
        return false;

    D3DSURFACE_DESC bbDesc{};
    if ( FAILED( pBackBuffer9->GetDesc( &bbDesc ) ) )
        return false;

    D3D11_TEXTURE2D_DESC dxDesc{};
    m_pBackBuffer->GetDesc( &dxDesc );
    if ( bbDesc.Width != dxDesc.Width || bbDesc.Height != dxDesc.Height )
        return false;

    // The bytes under the lock come from the Direct3D 9 surface, so their channel order is the back buffer's.
    const bool bSrcIsBGRA = bbDesc.Format == D3DFMT_A8R8G8B8 || bbDesc.Format == D3DFMT_X8R8G8B8;
    const bool bSrcIsRGBA = bbDesc.Format == D3DFMT_A8B8G8R8 || bbDesc.Format == D3DFMT_X8B8G8R8;
    const bool bDstIsRGBA = dxDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || dxDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool bDstIsBGRA = dxDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || dxDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if ( ( !bSrcIsBGRA && !bSrcIsRGBA ) || ( !bDstIsRGBA && !bDstIsBGRA ) )
        return false;

    // Only the camera raster is backed by the swap chain buffer this readback replaces.
    const bool bCameraColorRaster = pColorFramebuffer != nullptr && pColorFramebuffer->cType == rwRASTERTYPECAMERA;
    ID3D11RenderTargetView* pTargetRTV = nullptr;
    if ( bCameraColorRaster )
    {
        RwD3D1XRaster* pRaster = GetD3D1XRaster( pColorFramebuffer );
        auto* pTargetViewable = ( pRaster != nullptr && pRaster->resourse != nullptr )
                                    ? dynamic_cast<ID3D1XRenderTargetViewable*>( pRaster->resourse )
                                    : nullptr;
        pTargetRTV = pTargetViewable ? pTargetViewable->GetRenderTargetView() : nullptr;
    }

    // An sRGB RTV would re-encode the linear float values a conversion shader writes, so those formats stay on the CPU path.
    const bool bNonSrgbTarget = dxDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || dxDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    const bool bGpuTargetEligible = bNonSrgbTarget && bCameraColorRaster;
    bool bGpuConvert = bGpuTargetEligible && pTargetRTV != nullptr;
    if ( bGpuConvert && !EnsureFullscreenPipeline11() )
        bGpuConvert = false;

    if ( bGpuConvert && m_pReadbackConvertPS11 == nullptr )
    {
        CComPtr<ID3DBlob> psBlob;
        if ( FAILED( D3DCompile( g_szReadbackConvertPS, std::strlen( g_szReadbackConvertPS ), "MtaReadbackPS",
                                 nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psBlob, nullptr ) ) || !psBlob ||
             FAILED( m_pDevice->CreatePixelShader( psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                                                   &m_pReadbackConvertPS11 ) ) )
        {
            ReleaseInterface( m_pReadbackConvertPS11 );
            bGpuConvert = false;
        }
    }

    const DXGI_FORMAT rawFormat = bSrcIsBGRA ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    if ( bGpuConvert )
    {
        bool bRawMatches = false;
        if ( m_pReadbackRaw11 != nullptr && m_pReadbackRawSRV11 != nullptr )
        {
            D3D11_TEXTURE2D_DESC rawDesc{};
            m_pReadbackRaw11->GetDesc( &rawDesc );
            bRawMatches = rawDesc.Width == bbDesc.Width && rawDesc.Height == bbDesc.Height && rawDesc.Format == rawFormat;
        }
        if ( !bRawMatches )
        {
            ReleaseInterface( m_pReadbackRawSRV11 );
            ReleaseInterface( m_pReadbackStaging11 );
            ReleaseInterface( m_pReadbackRaw11 );
        }
        if ( m_pReadbackRaw11 == nullptr )
        {
            D3D11_TEXTURE2D_DESC rawDesc{};
            rawDesc.Width = bbDesc.Width;
            rawDesc.Height = bbDesc.Height;
            rawDesc.MipLevels = 1;
            rawDesc.ArraySize = 1;
            rawDesc.Format = rawFormat;
            rawDesc.SampleDesc.Count = 1;
            rawDesc.Usage = D3D11_USAGE_DEFAULT;
            rawDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if ( FAILED( m_pDevice->CreateTexture2D( &rawDesc, nullptr, &m_pReadbackRaw11 ) ) || m_pReadbackRaw11 == nullptr ||
                 FAILED( m_pDevice->CreateShaderResourceView( m_pReadbackRaw11, nullptr, &m_pReadbackRawSRV11 ) ) ||
                 m_pReadbackRawSRV11 == nullptr )
            {
                ReleaseInterface( m_pReadbackRawSRV11 );
                ReleaseInterface( m_pReadbackRaw11 );
                bGpuConvert = false;
            }
        }
        if ( bGpuConvert )
        {
            bool bStagingMatches = false;
            if ( m_pReadbackStaging11 != nullptr )
            {
                D3D11_TEXTURE2D_DESC stagingDesc{};
                m_pReadbackStaging11->GetDesc( &stagingDesc );
                bStagingMatches = stagingDesc.Width == bbDesc.Width && stagingDesc.Height == bbDesc.Height &&
                                  stagingDesc.Format == rawFormat && stagingDesc.Usage == D3D11_USAGE_STAGING &&
                                  ( stagingDesc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE ) != 0;
            }
            if ( !bStagingMatches )
                ReleaseInterface( m_pReadbackStaging11 );
            if ( m_pReadbackStaging11 == nullptr )
            {
                D3D11_TEXTURE2D_DESC stagingDesc{};
                stagingDesc.Width = bbDesc.Width;
                stagingDesc.Height = bbDesc.Height;
                stagingDesc.MipLevels = 1;
                stagingDesc.ArraySize = 1;
                stagingDesc.Format = rawFormat;
                stagingDesc.SampleDesc.Count = 1;
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.BindFlags = 0;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if ( FAILED( m_pDevice->CreateTexture2D( &stagingDesc, nullptr, &m_pReadbackStaging11 ) ) ||
                     m_pReadbackStaging11 == nullptr )
                    ReleaseInterface( m_pReadbackStaging11 );
            }
        }
    }

    if ( bGpuTargetEligible && !bGpuConvert && !m_bReadbackGpuFallbackReported )
    {
        m_bReadbackGpuFallbackReported = MtaDebugRecord(
            "MTA bridge: the GPU frame conversion could not start, so the frame copy stays on the CPU path" );
    }

    D3DLOCKED_RECT locked{};
    IDirect3DSurface9* pLockedSurface = nullptr;
    bool bLocked = false;
    // The GPU path only reads the backbuffer. The CPU path transforms in place, so it must use the system copy to
    // leave the backbuffer untouched for the direct present path.
    if ( bGpuConvert )
    {
        const MtaPerf::ScopedTimer perfLock( MtaPerf::TimerMetric::ReadbackLock, perfEnabled );
        const HRESULT hrDirectLock = pBackBuffer9->LockRect( &locked, nullptr, D3DLOCK_READONLY );
        if ( SUCCEEDED( hrDirectLock ) )
        {
            if ( locked.pBits != nullptr )
            {
                bLocked = true;
                pLockedSurface = pBackBuffer9;
                MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackLock, true );
            }
            else
            {
                pBackBuffer9->UnlockRect();
            }
        }
    }

    if ( !bLocked )
    {
        if ( m_pReadbackSurf9 != nullptr )
        {
            D3DSURFACE_DESC sysDesc{};
            m_pReadbackSurf9->GetDesc( &sysDesc );
            if ( sysDesc.Width != bbDesc.Width || sysDesc.Height != bbDesc.Height || sysDesc.Format != bbDesc.Format )
                ReleaseInterface( m_pReadbackSurf9 );
        }

        if ( m_pReadbackSurf9 == nullptr )
        {
            if ( FAILED( m_pDevice9->CreateOffscreenPlainSurface( bbDesc.Width, bbDesc.Height, bbDesc.Format, D3DPOOL_SYSTEMMEM,
                                                                  &m_pReadbackSurf9, nullptr ) ) || m_pReadbackSurf9 == nullptr )
            {
                ReleaseInterface( m_pReadbackSurf9 );
                return false;
            }
        }

        HRESULT hrGetData = E_FAIL;
        {
            const MtaPerf::ScopedTimer perfGetData( MtaPerf::TimerMetric::ReadbackGetData, perfEnabled );
            hrGetData = m_pDevice9->GetRenderTargetData( pBackBuffer9, m_pReadbackSurf9 );
        }
        if ( FAILED( hrGetData ) )
            return false;

        {
            const MtaPerf::ScopedTimer perfLock( MtaPerf::TimerMetric::ReadbackLock, perfEnabled );
            bLocked = SUCCEEDED( m_pReadbackSurf9->LockRect( &locked, nullptr, bGpuConvert ? D3DLOCK_READONLY : 0 ) );
        }
        if ( !bLocked || locked.pBits == nullptr )
        {
            // A lock that succeeded stays held until it is released, so the surface is unlocked before leaving. It is kept
            // between frames, so a lock left on it fails every later lock until the surface is rebuilt.
            if ( bLocked )
                m_pReadbackSurf9->UnlockRect();
            return false;
        }
        pLockedSurface = m_pReadbackSurf9;
    }

    const size_t rowBytes = static_cast<size_t>( dxDesc.Width ) * 4u;
    if ( locked.Pitch <= 0 || rowBytes > static_cast<size_t>( locked.Pitch ) )
    {
        pLockedSurface->UnlockRect();
        return false;
    }

    if ( bGpuConvert )
    {
        const MtaPerf::ScopedTimer perfConvert( MtaPerf::TimerMetric::ReadbackConvert, perfEnabled );
        bool bStagingUpload = false;
        {
            const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::ReadbackUpload, perfEnabled );
            if ( m_pReadbackStaging11 != nullptr )
            {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const HRESULT hrMap = m_pContext->Map( m_pReadbackStaging11, 0, D3D11_MAP_WRITE, 0, &mapped );
                if ( SUCCEEDED( hrMap ) )
                {
                    bool bCopied = false;
                    if ( mapped.pData != nullptr && static_cast<size_t>( mapped.RowPitch ) >= rowBytes )
                    {
                        const unsigned char* pSource = static_cast<const unsigned char*>( locked.pBits );
                        unsigned char* pDestination = static_cast<unsigned char*>( mapped.pData );
                        const size_t srcPitch = static_cast<size_t>( locked.Pitch );
                        const size_t dstPitch = static_cast<size_t>( mapped.RowPitch );
                        const size_t rowCount = static_cast<size_t>( dxDesc.Height );
                        const size_t copyBytes = rowBytes * rowCount;
                        bool bThreadedCopy = false;
                        if ( ShouldTryMtaRowCopyThreaded( copyBytes ) )
                        {
                            EnsureMtaRowCopyPoolReady();
                            // Hold the lock through the wait so the workers read stable bytes.
                            bThreadedCopy = srcPitch == rowBytes && dstPitch == rowBytes
                                                ? CopyMtaRowsThreaded( m_pRowCopyPool, pSource, pDestination, copyBytes )
                                                : CopyMtaRowsThreaded2D( m_pRowCopyPool, pSource, srcPitch, pDestination,
                                                                         dstPitch, rowBytes, rowCount );
                            if ( bThreadedCopy )
                                MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackThreaded, true );
                        }
                        if ( !bThreadedCopy )
                        {
                            if ( srcPitch == rowBytes && dstPitch == rowBytes )
                                std::memcpy( pDestination, pSource, copyBytes );
                            else
                            {
                                for ( size_t y = 0; y < rowCount; ++y )
                                    std::memcpy( pDestination + y * dstPitch, pSource + y * srcPitch, rowBytes );
                            }
                        }
                        bCopied = true;
                    }
                    m_pContext->Unmap( m_pReadbackStaging11, 0 );
                    if ( bCopied )
                    {
                        pLockedSurface->UnlockRect();
                        bStagingUpload = true;
                        m_pContext->CopyResource( m_pReadbackRaw11, m_pReadbackStaging11 );
                        MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackStaging, true );
                    }
                }
            }
            if ( !bStagingUpload )
                m_pContext->UpdateSubresource( m_pReadbackRaw11, 0, nullptr, locked.pBits, static_cast<UINT>( locked.Pitch ), 0 );
        }
        if ( !bStagingUpload )
            pLockedSurface->UnlockRect();

        ID3D11RenderTargetView* prevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* prevDSV = nullptr;
        m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, &prevDSV );

        UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT prevVPs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        m_pContext->RSGetViewports( &numVP, prevVPs );

        ID3D11VertexShader* prevVS = nullptr;
        ID3D11PixelShader* prevPS = nullptr;
        ID3D11HullShader* prevHullShader = nullptr;
        ID3D11DomainShader* prevDomainShader = nullptr;
        ID3D11GeometryShader* prevGeometryShader = nullptr;
        ID3D11ShaderResourceView* prevPS0 = nullptr;
        ID3D11BlendState* prevBS = nullptr;
        FLOAT prevBlendFactor[4]{};
        UINT prevSampleMask = 0xFFFFFFFF;
        ID3D11DepthStencilState* prevDSS = nullptr;
        UINT prevStencilRef = 0;
        ID3D11RasterizerState* prevRS = nullptr;
        ID3D11InputLayout* prevIL = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

        m_pContext->VSGetShader( &prevVS, nullptr, nullptr );
        m_pContext->PSGetShader( &prevPS, nullptr, nullptr );
        m_pContext->HSGetShader( &prevHullShader, nullptr, nullptr );
        m_pContext->DSGetShader( &prevDomainShader, nullptr, nullptr );
        m_pContext->GSGetShader( &prevGeometryShader, nullptr, nullptr );
        m_pContext->PSGetShaderResources( 0, 1, &prevPS0 );
        m_pContext->OMGetBlendState( &prevBS, prevBlendFactor, &prevSampleMask );
        m_pContext->OMGetDepthStencilState( &prevDSS, &prevStencilRef );
        m_pContext->RSGetState( &prevRS );
        m_pContext->IAGetInputLayout( &prevIL );
        m_pContext->IAGetPrimitiveTopology( &prevTopo );

        ID3D11ShaderResourceView* nullSRV = nullptr;
        m_pContext->OMSetRenderTargets( 1, &pTargetRTV, nullptr );

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>( m_uiSourceWidth );
        vp.Height = static_cast<float>( m_uiSourceHeight );
        vp.MaxDepth = 1.0f;
        m_pContext->RSSetViewports( 1, &vp );
        m_pContext->IASetInputLayout( nullptr );
        m_pContext->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        m_pContext->HSSetShader( nullptr, nullptr, 0 );
        m_pContext->DSSetShader( nullptr, nullptr, 0 );
        m_pContext->GSSetShader( nullptr, nullptr, 0 );
        m_pContext->VSSetShader( m_pFullscreenVS11, nullptr, 0 );
        m_pContext->PSSetShader( m_pReadbackConvertPS11, nullptr, 0 );
        m_pContext->PSSetShaderResources( 0, 1, &m_pReadbackRawSRV11 );
        const float blendZero[4] = { 0, 0, 0, 0 };
        m_pContext->OMSetBlendState( m_pOpaqueBlend11, blendZero, 0xFFFFFFFF );
        m_pContext->OMSetDepthStencilState( m_pNoDepthState11, 0 );
        m_pContext->RSSetState( m_pNoCullState11 );
        m_pContext->Draw( 3, 0 );

        m_pContext->PSSetShaderResources( 0, 1, &nullSRV );
        m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, prevDSV );
        if ( numVP == 0u && g_pStateMgr != nullptr )
            g_pStateMgr->InvalidateStateCache();
        m_pContext->RSSetViewports( numVP, prevVPs );
        m_pContext->VSSetShader( prevVS, nullptr, 0 );
        m_pContext->PSSetShader( prevPS, nullptr, 0 );
        m_pContext->HSSetShader( prevHullShader, nullptr, 0 );
        m_pContext->DSSetShader( prevDomainShader, nullptr, 0 );
        m_pContext->GSSetShader( prevGeometryShader, nullptr, 0 );
        m_pContext->PSSetShaderResources( 0, 1, &prevPS0 );
        m_pContext->OMSetBlendState( prevBS, prevBlendFactor, prevSampleMask );
        m_pContext->OMSetDepthStencilState( prevDSS, prevStencilRef );
        m_pContext->RSSetState( prevRS );
        m_pContext->IASetInputLayout( prevIL );
        m_pContext->IASetPrimitiveTopology( prevTopo );

        for ( auto*& pRTV : prevRTVs ) ReleaseInterface( pRTV );
        ReleaseInterface( prevDSV );
        ReleaseInterface( prevVS );
        ReleaseInterface( prevPS );
        ReleaseInterface( prevHullShader );
        ReleaseInterface( prevDomainShader );
        ReleaseInterface( prevGeometryShader );
        ReleaseInterface( prevPS0 );
        ReleaseInterface( prevBS );
        ReleaseInterface( prevDSS );
        ReleaseInterface( prevRS );
        ReleaseInterface( prevIL );
        return true;
    }

    // CPU fallback: transform in place in the locked system surface, then upload it while the lock is held.
    const bool bSwapNeeded = bSrcIsBGRA != bDstIsBGRA;
    unsigned char* src = static_cast<unsigned char*>( locked.pBits );
    {
        const MtaPerf::ScopedTimer perfCpuRows( MtaPerf::TimerMetric::ReadbackCpuRows, perfEnabled );
        for ( unsigned int y = 0; y < dxDesc.Height; ++y )
        {
            unsigned char* dRow = src + static_cast<size_t>( y ) * locked.Pitch;
            if ( bSwapNeeded )
                MtaPixelPack::SwapRedBlueForceOpaqueRow( dRow, dRow, dxDesc.Width );
            else
                MtaPixelPack::ForceOpaqueAlphaRow( dRow, dRow, dxDesc.Width );
        }
    }
    // Uploaded under the lock. Direct3D 11 refuses a write to a bound resource, so the binding is lifted and restored:
    // the state manager caches bindings, so an unbound device stays unbound past the callers re-bind and draws nothing.
    ID3D11RenderTargetView* pPrevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* pPrevDSV = nullptr;
    m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pPrevRTVs, &pPrevDSV );
    m_pContext->OMSetRenderTargets( 0, nullptr, nullptr );
    {
        const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::ReadbackUpload, perfEnabled );
        m_pContext->UpdateSubresource( m_pBackBuffer, 0, nullptr, locked.pBits, static_cast<UINT>( locked.Pitch ), 0 );
    }
    m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pPrevRTVs, pPrevDSV );
    for ( auto*& pRTV : pPrevRTVs ) ReleaseInterface( pRTV );
    ReleaseInterface( pPrevDSV );
    pLockedSurface->UnlockRect();
    return true;
}

void CMtaBridge::RunInGameMtaPasses( RwRaster* pColorFramebuffer, RwRaster* pDepthBuffer )
{
    m_bSceneRanThisFrame = false;
    m_bFrameTextureUploaded = false;
    if ( !m_bActive || m_pDevice9 == nullptr || m_pContext == nullptr )
        return;
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfRunPassesTotal( MtaPerf::TimerMetric::RunPassesTotal, perfEnabled );
    const MtaCaptureStateGuard captureStateGuard( MtaPerf::InvalidationSite::GuardPassSequence );

    // Marked here because the bridge's existing markers all sat inside the present path, so a stall in this function
    // charged the frame path for work that had already finished.
    NoteFlightStage( EFlightStage::InGamePassEntry );

    // The three passes this function calls are client.dll handlers, and their bodies are not in this workspace, so this
    // project cannot decide from its own source whether one of them ends a frame. The gate stays as the conservative
    // reading of that unknown: the sequence is not entered while the window cannot consume a frame, and the skip is
    // recorded below rather than being silent. Everything the gate refuses is listed here because each is invisible
    // once refused: the PreFX colour pass, the post colour filter, the pre-HUD pass, the standard-Z conversion, its
    // upload, and the readback that carries what the passes drew back to the frame the plugin presents.
    if ( !CanPresentToWindow() )
    {
        // Once per streak rather than once per frame or once per process: the condition holds for as long as a window is
        // minimised, and the next sequence that runs clears the flag so a later refusal is still told.
        if ( !m_bWindowGateSkippedReported )
        {
            m_bWindowGateSkippedReported = MtaDebugRecord(
                "MTA bridge: the window cannot consume a frame, so the in-game pass sequence was "
                "skipped, which stops colour filtering and the pre-HUD draw for as long as it holds" );
        }
        return;
    }
    m_bWindowGateSkippedReported = false;
    if ( !ResolveMtaRuntime() )
        return;

    // Resolve already cached a valid client span; this guard only catches a later edit or bad resolve.
    const uintptr_t clientBase = m_clientBase;
    const size_t clientSize = m_clientSize;
    if ( clientBase == 0 )
        return;

    auto getValidHandler = [clientBase, clientSize]( TMtaVoidHandler* ppSlot ) -> TMtaVoidHandler
    {
        if ( ppSlot == nullptr || !IsReadableMemory( reinterpret_cast<uintptr_t>( ppSlot ), sizeof( void* ) ) )
            return nullptr;
        TMtaVoidHandler fn = *ppSlot;
        return ( fn != nullptr && IsAddressInSpan( reinterpret_cast<uintptr_t>( fn ), clientBase, clientSize ) &&
                 IsMtaExecutableAddress( reinterpret_cast<uintptr_t>( fn ) ) )
                   ? fn
                   : nullptr;
    };

    TMtaVoidHandler fnPreFx = getValidHandler( m_ppPreFxHandler );
    TMtaVoidHandler fnPostCF = getValidHandler( m_ppPostColorFilterHandler );
    TMtaVoidHandler fnPreHud = getValidHandler( m_ppPreHudHandler );
    if ( fnPreFx == nullptr && fnPostCF == nullptr && fnPreHud == nullptr )
        return;

    // Marked lost so the present path recovers it, recorded once per episode; recovery runs at the next composite.
    if ( m_pDevice9->TestCooperativeLevel() != D3D_OK )
    {
        if ( !m_bPassSequenceDeviceLostReported )
        {
            m_bPassSequenceDeviceLostReported = MtaDebugRecord(
                "MTA bridge: the Direct3D 9 device was not ready for the in-game passes, so they are "
                "skipped and the device is recovered before the next present" );
        }
        m_bDeviceLost = true;
        return;
    }
    m_bPassSequenceDeviceLostReported = false;

    if ( !AcquireBackBuffer() )
        return;

    if ( m_uiSourceWidth != m_uiSurfaceWidth || m_uiSourceHeight != m_uiSurfaceHeight || m_pTexture9 == nullptr )
    {
        // A missing target can agree with the size record, which leaves the size rebuild nothing to do; arm device
        // recovery so the next composite rebuilds it instead of skipping the passes for the rest of the session.
        if ( m_pTexture9 == nullptr )
        {
            m_bDeviceLost = true;
        }
        ReleaseInterface( m_pBackBuffer );
        return;
    }

    bool bUploadOk = false;
    {
        const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::RunPassesUploadTo9, perfEnabled );
        bUploadOk = UploadBackBufferToTexture9( true );
    }
    if ( !bUploadOk )
    {
        ReleaseInterface( m_pBackBuffer );
        return;
    }

    IDirect3DSurface9* pBackBuffer9 = nullptr;
    if ( FAILED( m_pDevice9->GetBackBuffer( 0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer9 ) ) || pBackBuffer9 == nullptr )
    {
        ReleaseInterface( pBackBuffer9 );
        ReleaseInterface( m_pBackBuffer );
        return;
    }

    // No whole-device block: the bracket snapshot covers render/stage/sampler state; only the 6 non-state blit slots
    // below need separate save/restore.
    MtaPerf::ScopedTimer perfStateSave( MtaPerf::TimerMetric::RunPassesStateSave, perfEnabled );
    IDirect3DSurface9* pPrevRT9 = nullptr;
    IDirect3DSurface9* pPrevDSV9 = nullptr;
    IDirect3DSurface9* pActiveDSV9 = nullptr;
    HRESULT hrSequenceReadRefused = S_OK;
    char sequenceFailedReadNames[128] = {};
    size_t sequenceFailedReadNamesLen = 0;
    const auto noteSequenceRead = [&]( HRESULT hr, const char* name ) -> bool
    {
        if ( SUCCEEDED( hr ) )
            return true;
        if ( SUCCEEDED( hrSequenceReadRefused ) )
            hrSequenceReadRefused = hr;
        const size_t remaining = sizeof( sequenceFailedReadNames ) - sequenceFailedReadNamesLen;
        if ( remaining > 1 )
        {
            const int written = snprintf( sequenceFailedReadNames + sequenceFailedReadNamesLen, remaining, "%s%s",
                                          sequenceFailedReadNamesLen > 0 ? ", " : "", name );
            if ( written > 0 && static_cast<size_t>( written ) < remaining )
                sequenceFailedReadNamesLen += static_cast<size_t>( written );
        }
        return false;
    };
    const bool bPrevRT9 = noteSequenceRead( m_pDevice9->GetRenderTarget( 0, &pPrevRT9 ), "render target 0" );
    const bool bPrevDSV9 = noteSequenceRead( m_pDevice9->GetDepthStencilSurface( &pPrevDSV9 ), "depth stencil surface" );
    if ( !bPrevRT9 )
        ReleaseInterface( pPrevRT9 );
    if ( !bPrevDSV9 )
        ReleaseInterface( pPrevDSV9 );
    pActiveDSV9 = ( bPrevDSV9 && pPrevDSV9 != nullptr ) ? pPrevDSV9 : m_pDefaultDSV9;
    if ( pActiveDSV9 != nullptr && pActiveDSV9 != pPrevDSV9 )
        pActiveDSV9->AddRef();

    // Track readable scene depth texture container (INTZ/DF24) if PreDrawWorld bound one.
    ReleaseInterface( m_pSavedSceneDepthTex9 );
    if ( pActiveDSV9 != nullptr && pActiveDSV9 != m_pDefaultDSV9 )
    {
        IDirect3DTexture9* pContainerTex = nullptr;
        if ( SUCCEEDED( pActiveDSV9->GetContainer( __uuidof( IDirect3DTexture9 ), reinterpret_cast<void**>( &pContainerTex ) ) ) &&
             pContainerTex != nullptr )
        {
            m_pSavedSceneDepthTex9 = pContainerTex;
        }
        else
        {
            ReleaseInterface( pContainerTex );
        }
    }

    // Save the 6 blit slots not covered by the bracket snapshot, which holds render/stage/sampler state.
    D3DVIEWPORT9 prevViewport{};
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    IDirect3DVertexDeclaration9* pPrevVertexDecl9 = nullptr;
    DWORD prevFvf = 0;
    MtaD3D9BracketState savedBracketState;
    CaptureMtaD3D9BracketState( m_pDevice9, savedBracketState );
    // Track each failed read by name; the hand-back skips any slot whose read failed.
    noteSequenceRead( savedBracketState.firstReadFailure,
                      savedBracketState.firstReadFailureName != nullptr ? savedBracketState.firstReadFailureName
                                                                       : "render/stage/sampler state" );
    const bool bPrevViewport = noteSequenceRead( m_pDevice9->GetViewport( &prevViewport ), "viewport" );
    const bool bPrevVertexShader = noteSequenceRead( m_pDevice9->GetVertexShader( &pPrevVertexShader9 ), "vertex shader" );
    const bool bPrevPixelShader = noteSequenceRead( m_pDevice9->GetPixelShader( &pPrevPixelShader9 ), "pixel shader" );
    const bool bPrevTexture = noteSequenceRead( m_pDevice9->GetTexture( 0, &pPrevTexture9 ), "stage 0 texture" );
    const bool bPrevFvf = noteSequenceRead( m_pDevice9->GetFVF( &prevFvf ), "FVF" );
    const bool bPrevVertexDecl = noteSequenceRead( m_pDevice9->GetVertexDeclaration( &pPrevVertexDecl9 ), "vertex declaration" );
    if ( FAILED( hrSequenceReadRefused ) )
    {
        if ( !m_bSequenceStateReadFailedReported )
        {
            char line[384];
            snprintf( line, sizeof( line ),
                      "MTA bridge: reading the pass sequence state back was refused for %s (first 0x%08lX), so those "
                      "slots are left as the sequence set them",
                      sequenceFailedReadNames, static_cast<unsigned long>( hrSequenceReadRefused ) );
            m_bSequenceStateReadFailedReported = MtaDebugError( line );
        }
    }
    else
    {
        m_bSequenceStateReadFailedReported = false;
    }
    perfStateSave.End();
    // Report 1 line per streak; clear the flag only when every sequence state write succeeds.
    auto reportSequenceWriteFailure = [this]( HRESULT hrFailed )
    {
        if ( SUCCEEDED( hrFailed ) )
        {
            m_bStateRestoreFailedReported = false;
            return;
        }
        if ( m_bStateRestoreFailedReported )
            return;
        char line[240];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the in-game pass sequence met a refused device-state write (0x%08lX), so a render target "
                  "or render state it set may stay bound for later draws until something else resets it",
                  static_cast<unsigned long>( hrFailed ) );
        m_bStateRestoreFailedReported = MtaDebugError( line );
    };
    HRESULT hrSequenceRefused = S_OK;
    auto recordSequence = [&hrSequenceRefused]( HRESULT hr )
    {
        if ( FAILED( hr ) && SUCCEEDED( hrSequenceRefused ) )
            hrSequenceRefused = hr;
    };
    // Required blit/pass-sequence writes are tracked separately so a refusal aborts before drawing or running host passes.
    HRESULT hrCriticalRefused = S_OK;
    auto recordCritical = [&hrCriticalRefused, &recordSequence]( HRESULT hr )
    {
        recordSequence( hr );
        if ( FAILED( hr ) && SUCCEEDED( hrCriticalRefused ) )
            hrCriticalRefused = hr;
    };
    auto restoreSequenceState = [&]( HRESULT& hrOut )
    {
        const MtaPerf::ScopedTimer perfCleanState( MtaPerf::TimerMetric::RunPassesCleanState, perfEnabled );
        auto record = [&hrOut]( HRESULT hr )
        {
            if ( FAILED( hr ) && SUCCEEDED( hrOut ) )
                hrOut = hr;
        };
        // Restore the exact snapshot plus the non-state slots; keep the 1st refused HRESULT for reporting.
        const HRESULT hrBracketRestore = RestoreMtaD3D9BracketState( m_pDevice9, savedBracketState );
        record( hrBracketRestore );
        record( RestoreMainD3D9Transforms() );
        if ( bPrevViewport )
            record( m_pDevice9->SetViewport( &prevViewport ) );
        if ( bPrevVertexShader )
            record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
        if ( bPrevPixelShader )
            record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
        if ( bPrevVertexDecl )
            record( m_pDevice9->SetVertexDeclaration( pPrevVertexDecl9 ) );
        else if ( bPrevFvf )
            record( m_pDevice9->SetFVF( prevFvf ) );
        if ( bPrevTexture )
            record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
        if ( FAILED( savedBracketState.firstReadFailure ) || FAILED( hrBracketRestore ) )
        {
            if ( g_pStateMgr != nullptr )
                g_pStateMgr->InvalidateStateCache();
        }
        ReleaseInterface( pPrevVertexShader9 );
        ReleaseInterface( pPrevPixelShader9 );
        ReleaseInterface( pPrevTexture9 );
        ReleaseInterface( pPrevVertexDecl9 );
    };

    // Populate D3D9 backbuffer with the tonemapped sRGB DX11 scene.
    const HRESULT hrBindRT = m_pDevice9->SetRenderTarget( 0, pBackBuffer9 );
    recordSequence( hrBindRT );
    recordCritical( m_pDevice9->SetDepthStencilSurface( nullptr ) );
    D3DVIEWPORT9 fullVp{};
    fullVp.Width = m_uiSourceWidth;
    fullVp.Height = m_uiSourceHeight;
    fullVp.MinZ = 0.0f;
    fullVp.MaxZ = 1.0f;
    recordCritical( m_pDevice9->SetViewport( &fullVp ) );

    HRESULT hrBeginScene = S_OK;
    if ( SUCCEEDED( hrBindRT ) && SUCCEEDED( hrCriticalRefused ) )
    {
        hrBeginScene = m_pDevice9->BeginScene();
        if ( SUCCEEDED( hrBeginScene ) )
        {
            m_bSequenceBracketFailedReported = false;
        }
        else if ( !m_bSequenceBracketFailedReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: BeginScene was refused (0x%08lX), so the in-game pass sequence did not run and the "
                      "presented frame keeps the pre-pass image",
                      static_cast<unsigned long>( hrBeginScene ) );
            m_bSequenceBracketFailedReported = MtaDebugError( line );
        }
    }
    if ( FAILED( hrBindRT ) || FAILED( hrCriticalRefused ) || FAILED( hrBeginScene ) )
    {
        restoreSequenceState( hrSequenceRefused );
        if ( bPrevRT9 )
        {
            recordSequence( m_pDevice9->SetRenderTarget( 0, pPrevRT9 ) );
        }
        ReleaseInterface( pPrevRT9 );
        if ( bPrevDSV9 )
        {
            recordSequence( m_pDevice9->SetDepthStencilSurface( pPrevDSV9 ) );
        }
        if ( FAILED( hrCriticalRefused ) && !m_bSequenceCriticalStateReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: a required in-game pass sequence state write was refused (0x%08lX), so the scene "
                      "blit and host passes did not run",
                      static_cast<unsigned long>( hrCriticalRefused ) );
            m_bSequenceCriticalStateReported = MtaDebugError( line );
        }
        else if ( SUCCEEDED( hrCriticalRefused ) )
        {
            m_bSequenceCriticalStateReported = false;
        }
        reportSequenceWriteFailure( hrSequenceRefused );
        ReleaseInterface( pActiveDSV9 );
        ReleaseInterface( pBackBuffer9 );
        ReleaseInterface( m_pBackBuffer );
        return;
    }
    m_bSceneRanThisFrame = true;

    // Wrap scene blit, depth upload, and PreFX/PostCF/PreHUD in one BeginScene/EndScene frame
    // so early EndScene does not trigger SaveReadableDepthBuffer or DoPreFramePulse between passes.
    recordCritical( m_pDevice9->SetVertexShader( nullptr ) );
    recordCritical( m_pDevice9->SetPixelShader( nullptr ) );
    recordCritical( m_pDevice9->SetFVF( SCREEN_VERTEX_FVF ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_FILLMODE, D3DFILL_SOLID ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_LIGHTING, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_ZENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_DEPTHBIAS, 0 ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, 0 ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_CLIPPLANEENABLE, 0 ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE,
                                                D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE ) );
    recordCritical( m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
    recordCritical( m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, 0xFFFFFFFF ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1 ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE ) );
    recordCritical( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXCOORDINDEX, 0 ) );
    for ( DWORD s = 1; s < 8; ++s )
    {
        recordCritical( m_pDevice9->SetTextureStageState( s, D3DTSS_COLOROP, D3DTOP_DISABLE ) );
        recordCritical( m_pDevice9->SetTextureStageState( s, D3DTSS_ALPHAOP, D3DTOP_DISABLE ) );
    }
    recordCritical( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_POINT ) );
    recordCritical( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT ) );
    recordCritical( m_pDevice9->SetTexture( 0, m_pTexture9 ) );

    const float w = static_cast<float>( m_uiSourceWidth );
    const float h = static_cast<float>( m_uiSourceHeight );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { w - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, h - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { w - 0.5f, h - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    HRESULT hrSwapBind = S_OK;
    HRESULT hrSwapClear = S_OK;
    if ( m_bSwapOnSample )
    {
        hrSwapBind = ( m_pFrameSwapPS9 != nullptr ) ? m_pDevice9->SetPixelShader( m_pFrameSwapPS9 ) : E_FAIL;
        recordSequence( hrSwapBind );
    }
    HRESULT hrBlit = E_FAIL;
    {
        const MtaPerf::ScopedTimer perfSceneBlit( MtaPerf::TimerMetric::RunPassesSceneBlit, perfEnabled );
        if ( SUCCEEDED( hrSwapBind ) && SUCCEEDED( hrCriticalRefused ) )
            hrBlit = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
    }
    if ( m_bSwapOnSample )
    {
        hrSwapClear = m_pDevice9->SetPixelShader( nullptr );
        recordSequence( hrSwapClear );
    }
    recordSequence( m_pDevice9->SetTexture( 0, nullptr ) );

    const bool sceneBlitOk = SUCCEEDED( hrSwapBind ) && SUCCEEDED( hrBlit ) && SUCCEEDED( hrSwapClear ) &&
                             SUCCEEDED( hrCriticalRefused );
    if ( FAILED( hrCriticalRefused ) )
    {
        if ( !m_bSequenceCriticalStateReported )
        {
            char line[240];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the in-game scene blit state was refused (0x%08lX), so depth upload and the host "
                      "passes were skipped for this frame",
                      static_cast<unsigned long>( hrCriticalRefused ) );
            m_bSequenceCriticalStateReported = MtaDebugError( line );
        }
    }
    else
    {
        m_bSequenceCriticalStateReported = false;
    }
    MtaPerf::ScopedTimer perfCleanup( MtaPerf::TimerMetric::RunPassesCleanup, perfEnabled );
    if ( sceneBlitOk )
    {
    // Optional depth upload: non-fatal if skipped so color PreFX and PreHUD passes still run.
    // m_pSavedSceneDepthTex9 is the real depth-upload test; the surface check beside it just states a receiver exists.
    const bool bD3D9DepthWanted = m_pSavedSceneDepthTex9 != nullptr && ( pActiveDSV9 != nullptr || m_pDefaultDSV9 != nullptr );
    const bool bStdZConverted = bD3D9DepthWanted && pDepthBuffer != nullptr && UpdateStdZDepthSRV( pDepthBuffer );
    if ( !bD3D9DepthWanted )
    {
        // No depth surface wanted; reset the failure flags for the next frame that wants depth.
        m_bDepthConversionFailedReported = false;
        m_bDepthUploadFailedReported = false;
        if ( !m_bDepthUploadSkippedReported )
        {
            m_bDepthUploadSkippedReported = MtaDebugRecord(
                "MTA bridge: no D3D9 depth surface is wanted this frame, so the standard-Z depth was "
                "not uploaded into one and only the shader-side depth is available" );
        }
    }
    else if ( !bStdZConverted )
    {
        // A frame that wants a depth copy and got no conversion is a fault, not a skip. Kept separate from the branch
        // above so the two reasons cannot silence each other, and separate from the upload failure below because the
        // upload never ran.
        m_bDepthUploadSkippedReported = false;
        m_bDepthUploadFailedReported = false;
        if ( !m_bDepthConversionFailedReported )
        {
            m_bDepthConversionFailedReported = MtaDebugError(
                "MTA bridge: the standard-Z conversion produced nothing on a frame that wanted a D3D9 "
                "depth copy, so the colour passes have only the shader-side depth available" );
        }
    }
    else
    {
        // The staging readback, the D3D9 texture lock and the surface copy are CPU work, so they are paid only when a
        // D3D9 depth surface is bound to receive the result and PreDrawWorld captured a readable depth.
        m_bDepthConversionFailedReported = false;
        m_bDepthUploadSkippedReported = false;
        bool depthUploaded = false;
        bool depthUploadFailed = false;
        // The group release drops this on a resize or reset, and nothing on this branch would build it back.
        if ( m_pDepthUploadTex9 == nullptr )
            CreateDepthUploadTargets();
        if ( UploadStdZDepthToD3D9Texture() )
        {
            // Uploads restore their own slots; restoreCleanPassDefaults resets target and viewport, so no device capture is needed.
            const bool bTwoTargets = m_pDefaultDSV9 != nullptr && m_pDefaultDSV9 != pActiveDSV9;
            if ( pActiveDSV9 != nullptr )
            {
                const bool bActiveUploaded =
                    UploadDepthToD3D9Surface( pActiveDSV9, bTwoTargets ? m_pDefaultDSV9 : nullptr );
                depthUploaded = bActiveUploaded || depthUploaded;
                depthUploadFailed = !bActiveUploaded || depthUploadFailed;
            }
            else if ( m_pDefaultDSV9 != nullptr )
            {
                const bool bDefaultUploaded = UploadDepthToD3D9Surface( m_pDefaultDSV9, nullptr );
                depthUploaded = bDefaultUploaded || depthUploaded;
                depthUploadFailed = !bDefaultUploaded || depthUploadFailed;
            }
        }
        if ( depthUploadFailed )
        {
            if ( !m_bDepthUploadFailedReported )
            {
                m_bDepthUploadFailedReported = MtaDebugError(
                    "MTA bridge: at least one standard-Z depth upload failed, so a pass drawing against that surface "
                    "has no scene depth" );
            }
        }
        else if ( depthUploaded )
        {
            m_bDepthUploadFailedReported = false;
        }
        else if ( !m_bDepthUploadFailedReported )
        {
            m_bDepthUploadFailedReported =
                MtaDebugError( "MTA bridge: standard-Z depth upload failed; color passes have no scene depth" );
        }
    }

    // The depth upload functions above rewrite D3D9 render, sampler and texture state directly; drop any cached caller
    // snapshot before a later capture can run inside this guarded pass sequence.
    MtaPerf::NoteInvalidation( MtaPerf::InvalidationSite::ExplicitDepthUpload );
    CMtaShaderBridge::Instance().InvalidateCaptureState();

    auto restoreCleanPassDefaults = [this, pBackBuffer9, &fullVp, perfEnabled]()
    {
        const MtaPerf::ScopedTimer perfCleanState( MtaPerf::TimerMetric::RunPassesCleanState, perfEnabled );
        // Record target, viewport and clean writes; report the 1st failure since each pass starts from this state.
        HRESULT hrFirstRefused = m_pDevice9->SetRenderTarget( 0, pBackBuffer9 );
        auto record = [&hrFirstRefused]( HRESULT hr )
        {
            if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
                hrFirstRefused = hr;
        };
        record( m_pDevice9->SetViewport( &fullVp ) );
        record( ApplyCleanD3D9RenderState9() );
        record( RestoreMainD3D9Transforms() );
        // The clean pass state rewrites D3D9 render/stage/sampler slots between guarded captures; drop the cached
        // caller snapshot so the next capture re-reads it instead of serving the pre-pass state.
        MtaPerf::NoteInvalidation( MtaPerf::InvalidationSite::ExplicitCleanPass );
        CMtaShaderBridge::Instance().InvalidateCaptureState();
        // Separate flag so a success here cant clear a depth-upload failure still in progress.
        if ( SUCCEEDED( hrFirstRefused ) )
        {
            m_bCleanPassStateReported = false;
        }
        else if ( !m_bCleanPassStateReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the clean pass state was refused with 0x%08lX, so the next pass inherits whatever the "
                      "last one left set", static_cast<unsigned long>( hrFirstRefused ) );
            m_bCleanPassStateReported = MtaDebugError( line );
        }
    };

    auto bindPassDepthSurface = [this, pActiveDSV9]( const char* stage )
    {
        const HRESULT hrDepthSurface = m_pDevice9->SetDepthStencilSurface( pActiveDSV9 );
        if ( SUCCEEDED( hrDepthSurface ) )
        {
            m_bPassDepthSurfaceReported = false;
            return;
        }
        if ( m_bPassDepthSurfaceReported )
            return;
        char line[256];
        snprintf( line, sizeof( line ),
                  "MTA bridge: binding the depth surface %s was refused with 0x%08lX, so the next pass may run with a "
                  "different depth surface bound",
                  stage, static_cast<unsigned long>( hrDepthSurface ) );
        m_bPassDepthSurfaceReported = MtaDebugError( line );
    };

    // Unconditional: restore the scene depth, backbuffer defaults and unjittered matrices before the MTA passes, ahead of PreFX.
    restoreCleanPassDefaults();
    bindPassDepthSurface( "before PreFX" );

    // Each host pass is bracketed by a marker, because a pass that never returns is the wedge this trace exists to name
    // and it is otherwise indistinguishable from a stall in the plugin's own code.
    NoteFlightStage( EFlightStage::InGamePassPreFx );
    if ( fnPreFx != nullptr )
    {
        const MtaPerf::ScopedTimer perfPreFx( MtaPerf::TimerMetric::RunPassesPreFx, perfEnabled );
        fnPreFx();
    }
    NoteFlightStage( EFlightStage::InGamePassPreFxReturned );

    // Preserve any DSV bound by PreFX (e.g. SaveReadableDepthBuffer) rather than re-forcing pActiveDSV9.
    auto restoreBetweenPasses = [this, &restoreCleanPassDefaults, &bindPassDepthSurface]( bool bRestoreCleanState )
    {
        if ( bRestoreCleanState )
            restoreCleanPassDefaults();
        IDirect3DSurface9* pCurDsv = nullptr;
        if ( SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pCurDsv ) ) && pCurDsv != nullptr )
        {
            ReleaseInterface( pCurDsv );
            return;
        }
        ReleaseInterface( pCurDsv );
        // Check here: a pass with no depth surface draws through whatever was bound last, hiding a missed bind.
        bindPassDepthSurface( "at a pass boundary" );
    };

    if ( fnPostCF != nullptr )
        restoreBetweenPasses( fnPreFx != nullptr );
    NoteFlightStage( EFlightStage::InGamePassPostColorFilter );
    if ( fnPostCF != nullptr )
    {
        const MtaPerf::ScopedTimer perfPostCF( MtaPerf::TimerMetric::RunPassesPostCf, perfEnabled );
        fnPostCF();
    }
    NoteFlightStage( EFlightStage::InGamePassPostColorFilterReturned );

    if ( fnPreHud != nullptr )
        restoreBetweenPasses( fnPreFx != nullptr || fnPostCF != nullptr );
    NoteFlightStage( EFlightStage::InGamePassPreHud );
    if ( fnPreHud != nullptr )
    {
        const MtaPerf::ScopedTimer perfPreHud( MtaPerf::TimerMetric::RunPassesPreHud, perfEnabled );
        fnPreHud();
    }
    NoteFlightStage( EFlightStage::InGamePassPreHudReturned );

    // Return to clean pass defaults before EndScene; the final restoreSequenceState below hands the caller's snapshot
    // back.
    restoreBetweenPasses( true );
    }

    // Best-effort: the callers' surface goes back before EndScene, so no depth change of ours reaches the readback.
    recordSequence( m_pDevice9->SetRenderTarget( 0, pBackBuffer9 ) );
    recordSequence( m_pDevice9->SetDepthStencilSurface( pActiveDSV9 ) );
    if ( !sceneBlitOk )
        recordSequence( m_pDevice9->SetPixelShader( nullptr ) );
    const HRESULT hrEndScene = m_pDevice9->EndScene();

    // The restores go back before the copy, so that CPU work overlaps the GPU drain instead of adding to the stall.
    restoreSequenceState( hrSequenceRefused );
    if ( bPrevRT9 )
    {
        recordSequence( m_pDevice9->SetRenderTarget( 0, pPrevRT9 ) );
    }
    ReleaseInterface( pPrevRT9 );
    if ( bPrevDSV9 )
    {
        recordSequence( m_pDevice9->SetDepthStencilSurface( pPrevDSV9 ) );
    }
    perfCleanup.End();

    const bool readbackOk = ( sceneBlitOk && SUCCEEDED( hrEndScene ) )
                                ? ReadbackD3D9BackBufferToDX11( pBackBuffer9, pColorFramebuffer )
                                : false;
    if ( readbackOk )
    {
        m_bSequenceReadbackFailedReported = false;
    }
    else if ( !m_bSequenceReadbackFailedReported )
    {
        char line[320];
        if ( FAILED( hrSwapBind ) )
        {
            snprintf( line, sizeof( line ),
                      "MTA bridge: binding the frame swap shader did not succeed (0x%08lX), so the scene blit did not "
                      "run and the frame readback was skipped (swap-shader clear 0x%08lX, EndScene 0x%08lX), so the "
                      "presented frame keeps the pre-pass image",
                      static_cast<unsigned long>( hrSwapBind ), static_cast<unsigned long>( hrSwapClear ),
                      static_cast<unsigned long>( hrEndScene ) );
        }
        else if ( FAILED( hrCriticalRefused ) )
        {
            if ( m_bSwapOnSample )
            {
                snprintf( line, sizeof( line ),
                          "MTA bridge: the in-game scene blit did not run because the scene state was refused "
                          "(0x%08lX); clearing the frame swap shader returned 0x%08lX and EndScene returned 0x%08lX, "
                          "so the frame readback was skipped and the presented frame keeps the pre-pass image",
                          static_cast<unsigned long>( hrCriticalRefused ),
                          static_cast<unsigned long>( hrSwapClear ), static_cast<unsigned long>( hrEndScene ) );
            }
            else
            {
                snprintf( line, sizeof( line ),
                          "MTA bridge: the in-game scene blit did not run because the scene state was refused "
                          "(0x%08lX) and EndScene returned 0x%08lX, so the frame readback was skipped and the "
                          "presented frame keeps the pre-pass image",
                          static_cast<unsigned long>( hrCriticalRefused ),
                          static_cast<unsigned long>( hrEndScene ) );
            }
        }
        else if ( FAILED( hrBlit ) || FAILED( hrSwapClear ) || FAILED( hrEndScene ) )
        {
            if ( m_bSwapOnSample )
            {
                snprintf( line, sizeof( line ),
                          "MTA bridge: the in-game pass frame did not finish cleanly (blit 0x%08lX, swap-shader clear "
                          "0x%08lX, EndScene 0x%08lX), so the frame readback was skipped and the presented frame keeps "
                          "the pre-pass image",
                          static_cast<unsigned long>( hrBlit ), static_cast<unsigned long>( hrSwapClear ),
                          static_cast<unsigned long>( hrEndScene ) );
            }
            else
            {
                snprintf( line, sizeof( line ),
                          "MTA bridge: the in-game pass frame did not finish cleanly (blit 0x%08lX, EndScene 0x%08lX), so "
                          "the frame readback was skipped and the presented frame keeps the pre-pass image",
                          static_cast<unsigned long>( hrBlit ), static_cast<unsigned long>( hrEndScene ) );
            }
        }
        else
        {
            snprintf( line, sizeof( line ),
                      "MTA bridge: reading the finished in-game pass frame back into the presentation texture was "
                      "refused, so the presented frame keeps the pre-pass image" );
        }
        m_bSequenceReadbackFailedReported = MtaDebugError( line );
    }
    reportSequenceWriteFailure( hrSequenceRefused );

    ReleaseInterface( pActiveDSV9 );
    ReleaseInterface( pBackBuffer9 );
    ReleaseInterface( m_pBackBuffer );
}
