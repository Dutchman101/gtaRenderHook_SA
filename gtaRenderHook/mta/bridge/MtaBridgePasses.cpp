// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"
#include "../MtaPixelPack.h"

bool CMtaBridge::ReadbackD3D9BackBufferToDX11( IDirect3DSurface9* pBackBuffer9 )
{
    const MtaPerf::ScopedTimer perfReadback( MtaPerf::TimerMetric::RunPassesReadback );
    if ( pBackBuffer9 == nullptr || m_pBackBuffer == nullptr || m_pDevice9 == nullptr || m_pContext == nullptr )
        return false;

    D3DSURFACE_DESC bbDesc{};
    if ( FAILED( pBackBuffer9->GetDesc( &bbDesc ) ) )
        return false;

    D3D11_TEXTURE2D_DESC dxDesc{};
    m_pBackBuffer->GetDesc( &dxDesc );
    if ( bbDesc.Width != dxDesc.Width || bbDesc.Height != dxDesc.Height )
        return false;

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

    if ( FAILED( m_pDevice9->GetRenderTargetData( pBackBuffer9, m_pReadbackSurf9 ) ) )
        return false;

    D3DLOCKED_RECT locked{};
    // Not a read-only lock: the bytes are transformed in place below, before the upload reads them.
    const bool bLocked = SUCCEEDED( m_pReadbackSurf9->LockRect( &locked, nullptr, 0 ) );
    if ( !bLocked || locked.pBits == nullptr )
    {
        // A lock that succeeded stays held until it is released, so the surface is unlocked before leaving. It is kept
        // between frames, so a lock left on it fails every later lock until the surface is rebuilt.
        if ( bLocked )
            m_pReadbackSurf9->UnlockRect();
        return false;
    }

    // The bytes under the lock come from the Direct3D 9 surface, so their channel order is the back buffer's, not the
    // DX11 texture's. Deciding the swap from dxDesc read it from the wrong side of the copy and agreed only while the
    // back buffer kept the one format it was written against.
    const bool bSrcIsBGRA = bbDesc.Format == D3DFMT_A8R8G8B8 || bbDesc.Format == D3DFMT_X8R8G8B8;
    const bool bSrcIsRGBA = bbDesc.Format == D3DFMT_A8B8G8R8 || bbDesc.Format == D3DFMT_X8B8G8R8;
    const bool bDstIsRGBA = dxDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || dxDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool bDstIsBGRA = dxDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || dxDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if ( ( !bSrcIsBGRA && !bSrcIsRGBA ) || ( !bDstIsRGBA && !bDstIsBGRA ) )
    {
        m_pReadbackSurf9->UnlockRect();
        return false;
    }
    // Both ends are now known 32-bit orders, so a row is four bytes per pixel on either side.
    const bool bSwapNeeded = bSrcIsBGRA != bDstIsBGRA;

    const size_t rowBytes = static_cast<size_t>( dxDesc.Width ) * 4u;
    if ( locked.Pitch <= 0 || rowBytes > static_cast<size_t>( locked.Pitch ) )
    {
        m_pReadbackSurf9->UnlockRect();
        return false;
    }

    // Transformed in place in the surface the readback landed in, then uploaded from there, so the frame crosses one
    // buffer instead of two. Both ends are 32-bit orders, so every write is a whole pixel at the address just read.
    unsigned char* src = static_cast<unsigned char*>( locked.pBits );
    for ( unsigned int y = 0; y < dxDesc.Height; ++y )
    {
        unsigned char* dRow = src + static_cast<size_t>( y ) * locked.Pitch;
        if ( bSwapNeeded )
            MtaPixelPack::SwapRedBlueForceOpaqueRow( dRow, dRow, dxDesc.Width );
        else
            MtaPixelPack::ForceOpaqueAlphaRow( dRow, dRow, dxDesc.Width );
    }
    // Uploaded under the lock. Direct3D 11 refuses a write to a bound resource, so the binding is lifted and restored:
    // the state manager caches bindings, so an unbound device stays unbound past the callers re-bind and draws nothing.
    ID3D11RenderTargetView* pPrevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* pPrevDSV = nullptr;
    m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pPrevRTVs, &pPrevDSV );
    m_pContext->OMSetRenderTargets( 0, nullptr, nullptr );
    m_pContext->UpdateSubresource( m_pBackBuffer, 0, nullptr, locked.pBits, static_cast<UINT>( locked.Pitch ), 0 );
    m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pPrevRTVs, pPrevDSV );
    for ( auto*& pRTV : pPrevRTVs ) ReleaseInterface( pRTV );
    ReleaseInterface( pPrevDSV );
    m_pReadbackSurf9->UnlockRect();
    return true;
}

void CMtaBridge::RunInGameMtaPasses( RwRaster* /*pColorFramebuffer*/, RwRaster* pDepthBuffer )
{
    m_bSceneRanThisFrame = false;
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
        return ( fn != nullptr && IsAddressInSpan( reinterpret_cast<uintptr_t>( fn ), clientBase, clientSize ) ) ? fn : nullptr;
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

    // No whole-device block: clean write and depth upload restore their slots; only the 7 blit slots below need save/restore.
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
    }

    // Save the 7 blit slots not in clean state; read before writing, hand-back releases getter refs.
    D3DVIEWPORT9 prevViewport{};
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    DWORD prevFvf = 0;
    DWORD prevFillMode = 0;
    DWORD prevTextureFactor = 0;
    // Track each failed read by name; the hand-back skips any slot whose read failed.
    const bool bPrevViewport = noteSequenceRead( m_pDevice9->GetViewport( &prevViewport ), "viewport" );
    const bool bPrevVertexShader = noteSequenceRead( m_pDevice9->GetVertexShader( &pPrevVertexShader9 ), "vertex shader" );
    const bool bPrevPixelShader = noteSequenceRead( m_pDevice9->GetPixelShader( &pPrevPixelShader9 ), "pixel shader" );
    const bool bPrevTexture = noteSequenceRead( m_pDevice9->GetTexture( 0, &pPrevTexture9 ), "stage 0 texture" );
    const bool bPrevFvf = noteSequenceRead( m_pDevice9->GetFVF( &prevFvf ), "FVF" );
    const bool bPrevFillMode = noteSequenceRead( m_pDevice9->GetRenderState( D3DRS_FILLMODE, &prevFillMode ), "fill mode" );
    const bool bPrevTextureFactor =
        noteSequenceRead( m_pDevice9->GetRenderState( D3DRS_TEXTUREFACTOR, &prevTextureFactor ), "texture factor" );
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
    auto restoreSequenceState = [&]( HRESULT& hrOut )
    {
        const MtaPerf::ScopedTimer perfCleanState( MtaPerf::TimerMetric::RunPassesCleanState, perfEnabled );
        auto record = [&hrOut]( HRESULT hr )
        {
            if ( FAILED( hr ) && SUCCEEDED( hrOut ) )
                hrOut = hr;
        };
        // Clean write runs before restored slots; keep the 1st refused HRESULT so a partial hand-back is reported.
        record( ApplyCleanD3D9RenderState9() );
        record( RestoreMainD3D9Transforms() );
        if ( bPrevViewport )
            record( m_pDevice9->SetViewport( &prevViewport ) );
        if ( bPrevVertexShader )
            record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
        if ( bPrevPixelShader )
            record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
        if ( bPrevFvf )
            record( m_pDevice9->SetFVF( prevFvf ) );
        if ( bPrevTexture )
            record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
        if ( bPrevFillMode )
            record( m_pDevice9->SetRenderState( D3DRS_FILLMODE, prevFillMode ) );
        if ( bPrevTextureFactor )
            record( m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, prevTextureFactor ) );
        ReleaseInterface( pPrevVertexShader9 );
        ReleaseInterface( pPrevPixelShader9 );
        ReleaseInterface( pPrevTexture9 );
    };

    // Populate D3D9 backbuffer with the tonemapped sRGB DX11 scene.
    const HRESULT hrBindRT = m_pDevice9->SetRenderTarget( 0, pBackBuffer9 );
    recordSequence( hrBindRT );
    recordSequence( m_pDevice9->SetDepthStencilSurface( nullptr ) );
    D3DVIEWPORT9 fullVp{};
    fullVp.Width = m_uiSourceWidth;
    fullVp.Height = m_uiSourceHeight;
    fullVp.MinZ = 0.0f;
    fullVp.MaxZ = 1.0f;
    recordSequence( m_pDevice9->SetViewport( &fullVp ) );

    HRESULT hrBeginScene = S_OK;
    if ( SUCCEEDED( hrBindRT ) )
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
    if ( FAILED( hrBindRT ) || FAILED( hrBeginScene ) )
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
        reportSequenceWriteFailure( hrSequenceRefused );
        ReleaseInterface( pActiveDSV9 );
        ReleaseInterface( pBackBuffer9 );
        ReleaseInterface( m_pBackBuffer );
        return;
    }
    m_bSceneRanThisFrame = true;

    // Wrap scene blit, depth upload, and PreFX/PostCF/PreHUD in one BeginScene/EndScene frame
    // so early EndScene does not trigger SaveReadableDepthBuffer or DoPreFramePulse between passes.
    recordSequence( m_pDevice9->SetVertexShader( nullptr ) );
    recordSequence( m_pDevice9->SetPixelShader( nullptr ) );
    recordSequence( m_pDevice9->SetFVF( SCREEN_VERTEX_FVF ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_FILLMODE, D3DFILL_SOLID ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_LIGHTING, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_ZENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE,
                                                D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE ) );
    recordSequence( m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
    recordSequence( m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, 0xFFFFFFFF ) );
    recordSequence( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1 ) );
    recordSequence( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE ) );
    recordSequence( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 ) );
    recordSequence( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR ) );
    recordSequence( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_POINT ) );
    recordSequence( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT ) );
    recordSequence( m_pDevice9->SetTexture( 0, m_pTexture9 ) );

    const float w = static_cast<float>( m_uiSourceWidth );
    const float h = static_cast<float>( m_uiSourceHeight );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { w - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, h - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { w - 0.5f, h - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    HRESULT hrBlit = E_FAIL;
    {
        const MtaPerf::ScopedTimer perfSceneBlit( MtaPerf::TimerMetric::RunPassesSceneBlit, perfEnabled );
        hrBlit = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
    }
    recordSequence( m_pDevice9->SetTexture( 0, nullptr ) );

    // Optional depth upload: non-fatal if skipped so color PreFX and PreHUD passes still run.
    // m_pSavedSceneDepthTex9 is the real depth-upload test; the surface check beside it just states a receiver exists.
    const bool bD3D9DepthWanted = m_pSavedSceneDepthTex9 != nullptr && ( pActiveDSV9 != nullptr || m_pDefaultDSV9 != nullptr );
    const bool bStdZConverted = bD3D9DepthWanted && pDepthBuffer != nullptr && UpdateStdZDepthSRV( pDepthBuffer );
    if ( !bD3D9DepthWanted )
    {
        // No depth surface wanted; reset the conversion failure flag for the next frame that wants depth.
        m_bDepthConversionFailedReported = false;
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
                const bool bActiveUploaded = UploadDepthToD3D9Surface( pActiveDSV9 );
                depthUploaded = bActiveUploaded || depthUploaded;
                depthUploadFailed = !bActiveUploaded || depthUploadFailed;
            }
            if ( bTwoTargets )
            {
                const bool bDefaultUploaded = UploadDepthToD3D9Surface( m_pDefaultDSV9 );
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
            pCurDsv->Release();
            return;
        }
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

    // Always restore after passes; the clean write leaves viewport and other slots to this hand-back.
    MtaPerf::ScopedTimer perfCleanup( MtaPerf::TimerMetric::RunPassesCleanup, perfEnabled );
    restoreBetweenPasses( true );

    // Best-effort: the callers' surface goes back before EndScene, so no depth change of ours reaches the readback.
    recordSequence( m_pDevice9->SetRenderTarget( 0, pBackBuffer9 ) );
    recordSequence( m_pDevice9->SetDepthStencilSurface( pActiveDSV9 ) );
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

    const bool readbackOk = ( SUCCEEDED( hrBlit ) && SUCCEEDED( hrEndScene ) ) ? ReadbackD3D9BackBufferToDX11( pBackBuffer9 ) : false;
    if ( readbackOk )
    {
        m_bSequenceReadbackFailedReported = false;
    }
    else if ( !m_bSequenceReadbackFailedReported )
    {
        char line[224];
        if ( FAILED( hrBlit ) || FAILED( hrEndScene ) )
        {
            snprintf( line, sizeof( line ),
                      "MTA bridge: the in-game pass frame did not finish cleanly (blit 0x%08lX, EndScene 0x%08lX), so the "
                      "frame readback was skipped and the presented frame keeps the pre-pass image",
                      static_cast<unsigned long>( hrBlit ), static_cast<unsigned long>( hrEndScene ) );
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
