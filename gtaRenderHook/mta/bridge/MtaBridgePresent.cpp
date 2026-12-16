// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

bool CMtaBridge::CanPresentToWindow()
{
    // A windowed Direct3D 9 present hands the frame to the window and waits for it. With no window to hand it to, or
    // with the window minimised, there is nothing to consume the frame and the call does not return; a client area
    // collapsed to nothing is the same case by a different route. Each check is cheap enough to run per frame.
    const char* pRefusal = nullptr;
    if ( m_hWnd == nullptr )
        pRefusal = "the bridge holds no window";
    else if ( !IsWindow( m_hWnd ) )
        pRefusal = "the window the bridge holds is no longer a live window";
    else if ( IsIconic( m_hWnd ) )
        pRefusal = "the window is minimised";

    RECT client{};
    if ( pRefusal == nullptr )
    {
        if ( GetClientRect( m_hWnd, &client ) == 0 )
            pRefusal = "the window client area could not be read";
        else if ( client.right <= client.left || client.bottom <= client.top )
            pRefusal = "the window client area is empty";
    }

    if ( pRefusal == nullptr )
    {
        // Re-armed on the frame that presents again, so a later refusal from a different cause is not silenced by this
        // one. This is the same standard the neighbouring size report holds.
        m_bWindowRefusalReported = false;
        return true;
    }

    // A refusal here leaves the frame unpresented on both routes, which is the same picture a stall produces and the one
    // state that otherwise says nothing at all. Reported once per run of refusals, with the facts that explain it: the
    // handle alone does not say whether that window is the one the engine draws into, still alive, or visible.
    if ( !m_bWindowRefusalReported )
    {
        RECT window{};
        const BOOL bWindow = IsWindow( m_hWnd ) ? GetWindowRect( m_hWnd, &window ) : FALSE;
        char line[384];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the frame was not presented because %s; window 0x%p, alive %d, visible %d, minimised %d, "
                  "client %ldx%ld, window %ldx%ld at %ld,%ld, style 0x%08lX, and the frame is %ux%u",
                  pRefusal, static_cast<void*>( m_hWnd ), IsWindow( m_hWnd ) ? 1 : 0,
                  IsWindowVisible( m_hWnd ) ? 1 : 0, IsIconic( m_hWnd ) ? 1 : 0,
                  ( client.right > client.left ) ? static_cast<long>( client.right - client.left ) : 0L,
                  ( client.bottom > client.top ) ? static_cast<long>( client.bottom - client.top ) : 0L,
                  bWindow ? static_cast<long>( window.right - window.left ) : -1L,
                  bWindow ? static_cast<long>( window.bottom - window.top ) : -1L,
                  bWindow ? static_cast<long>( window.left ) : 0L, bWindow ? static_cast<long>( window.top ) : 0L,
                  static_cast<unsigned long>( static_cast<unsigned int>( GetWindowLongPtrA( m_hWnd, GWL_STYLE ) ) ),
                  m_uiSourceWidth, m_uiSourceHeight );
        m_bWindowRefusalReported = MtaDebugError( line );
    }
    return false;
}

CMtaBridge::EMtaCompositeOutcome CMtaBridge::Composite( bool bVSync )
{
    NoteFlightStage( EFlightStage::BridgeEntry );

    // No chain buffer reference is left behind on any path out, since holding one blocks the engine resize.
    if ( !m_bActive || m_pDevice9 == nullptr || m_pContext == nullptr )
    {
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    // The present below is a windowed Direct3D 9 present, and it waits for the window to take the frame. Returning here
    // keeps that call off a window that cannot take one, and leaves the frame to the caller, which asks this same
    // question before it presents through the swap chain.
    NoteFlightStage( EFlightStage::BridgeWindowGate );
    if ( !CanPresentToWindow() )
    {
        // Stamped before the return, because this is a decision and not a place the frame is stuck in. A trace that reads
        // a refusal as work in progress sends its reader after a call that already finished.
        NoteFlightStage( EFlightStage::BridgeWindowRefused );
        return EMtaCompositeOutcome::Failed;
    }

    // Recovered before the frame opens: a lost device has no usable frame to compare sizes with.
    NoteFlightStage( EFlightStage::BridgeDeviceRecovery );
    if ( m_bDeviceLost && !RecoverDevice() )
    {
        // Still lost is worth another try. Anything else leaves no route through this device.
        if ( !m_bDeviceLost )
        {
            m_bActive = false;
            // The camera matrices describe a frame path that has just ended, and the shader slot reads them whenever it
            // is non-null. Cleared here so the slot falls back to the device transforms instead of replaying a camera
            // from before the abandonment.
            m_bHasMainTransforms = false;
            MtaDebugError( "MTA bridge: presentation through Direct3D 9 was abandoned after the device could not be recovered" );
        }
        // The repair opened the chain buffer on its way through, so it is closed here.
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    // Opened for this frame and closed before returning, else the engine's chain resize fails.
    NoteFlightStage( EFlightStage::BridgeBackBuffer );
    if ( !AcquireBackBuffer() )
        return EMtaCompositeOutcome::Failed;

    if ( m_uiSourceWidth != m_uiSurfaceWidth || m_uiSourceHeight != m_uiSurfaceHeight )
    {
        // These surfaces are default-pool textures made against a healthy device, so a new frame size only needs them
        // recreated. Resetting this device from inside the frame being presented would discard its own default-pool
        // surfaces, which is what the rebuild below avoids.
        NoteFlightStage( EFlightStage::BridgeTargetRebuild );
        ReleaseTargets();
        if ( !CreateTargets() )
        {
            // The old surfaces are gone and the replacements were refused, so this frame has nothing to present while
            // the next one retries. A refused size is not a reason to stop presenting altogether.
            ReleaseInterface( m_pBackBuffer );
            return EMtaCompositeOutcome::Failed;
        }

        if ( !m_bSizeMismatchReported )
        {
            m_bSizeMismatchReported =
                MtaDebugMsg( "MTA bridge: the present surfaces were rebuilt at the new frame size", 1 );
        }

        // Rebuilt surfaces hold no frame yet, so this frame goes to the chain.
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    // Re-armed on the ordinary frame where the sizes agree, which is the standard the neighbouring reports already hold:
    // once per resize rather than once per process, so a later rebuild and one that got as far as a refused creation are
    // still told apart in the log.
    m_bSizeMismatchReported = false;

    if ( m_pTexture9 == nullptr )
    {
        // Reachable: a target released outside the size path leaves the record agreeing with the live buffer, so the
        // rebuild above does not fire. Refused rather than dereferenced, and the in-game path opens the chain buffer on
        // its way through, which repairs this state from the other caller.
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    NoteRequestedVSync( bVSync );

    // Force opaque alpha so ScreenSource and scene copies never carry zero alpha from unused backbuffer bits.
    NoteFlightStage( EFlightStage::BridgeFrameUpload );
    // The flag tracks what the texture holds: cleared on a discard grant, set only once a whole frame is written, so the
    // gate below falls through only while an old frame is genuinely still there.
    if ( !UploadBackBufferToTexture9( true ) && !m_bTextureHasFrame )
    {
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    const EMtaCompositeOutcome outcome = DrawAndPresent();

    ReleaseInterface( m_pBackBuffer );
    return outcome;
}

void CMtaBridge::ReportFrameCopyFailure( unsigned int uiReason, const char* pReason )
{
    // Counted on every failure, not only the reported ones, so the % 300 line below can say how long copies have been failing.
    ++m_ulConsecutiveFrameCopyFailures;
    if ( ( m_ulConsecutiveFrameCopyFailures % 300 ) == 0 )
    {
        char line[256];
        snprintf( line, sizeof( line ),
                  "MTA bridge: %lu consecutive frames could not be copied, so the interface texture has not been "
                  "updated since the last one that could",
                  m_ulConsecutiveFrameCopyFailures );
        MtaDebugError( line );
        return;
    }

    // A stale frame looks like a frozen one, so each reason is reported once, not every frame.
    if ( ( m_uiFrameCopyFailuresReported & uiReason ) != 0 )
        return;

    // The flag picks the sentence, not the reason: a whole old frame is still there to show.
    const bool bReported = MtaDebugError( string( "MTA bridge: " ) + pReason +
                          ( m_bTextureHasFrame ? ", so the whole frame the texture already holds is not replaced"
                                               : ", and no whole frame is left in the texture, so this frame goes to "
                                                 "the chain instead" ) );
    if ( bReported )
        m_uiFrameCopyFailuresReported |= uiReason;
}

bool CMtaBridge::UploadReadback( bool forceOpaqueAlpha )
{
    // Unconditional: callers sample this as soon as the call returns, so a skipped copy shows them the previous frame.
    // The lock flags follow the pool, not a lock requirement: managed locks plain, dynamic default-pool must discard.
    m_pContext->CopyResource( m_pStaging, m_pBackBuffer );

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = m_pContext->Map( m_pStaging, 0, D3D11_MAP_READ, 0, &mapped );
    // A map that succeeded stays held until it is released, so a map that returned no data pointer is released before
    // leaving rather than holding the staging texture against every later map on it.
    if ( FAILED( hrMap ) || mapped.pData == nullptr )
    {
        if ( SUCCEEDED( hrMap ) )
            m_pContext->Unmap( m_pStaging, 0 );
        ReportFrameCopyFailure( FRAME_COPY_MAP_FAILED, "the frame copy target could not be read back" );
        return false;
    }

    // Both sides were made at the frame size, so the walk is bounded by that, not the window.
    const size_t rowBytes = static_cast<size_t>( m_uiSourceWidth ) * 4u;

    // Checked before the lock, so an unfit row never pays for a lock it cannot use. Nothing here has touched the texture
    // yet, so a refusal leaves it holding whatever the flag already describes.
    if ( rowBytes > static_cast<size_t>( mapped.RowPitch ) )
    {
        m_pContext->Unmap( m_pStaging, 0 );
        ReportFrameCopyFailure( FRAME_COPY_SOURCE_PITCH_TOO_NARROW,
                                "the frame row is wider than the row pitch the copy target was mapped with" );
        return false;
    }

    bool bCopied = false;
    D3DLOCKED_RECT locked{};
    // Locked and unlocked exactly once, else a lock that succeeds with no bits would stay held and block every later lock.
    // Every branch writes the whole row and the tail a wider pitch leaves is never sampled, so a discard lock is safe.
    const HRESULT hrLock = m_pTexture9->LockRect( 0, &locked, nullptr, m_bFrameTextureDynamic ? D3DLOCK_DISCARD : 0 );
    const bool bLocked = SUCCEEDED( hrLock );
    if ( bLocked && m_bFrameTextureDynamic )
        m_bTextureHasFrame = false;
    if ( bLocked && locked.pBits != nullptr )
    {
        const unsigned char* pSource = static_cast<const unsigned char*>( mapped.pData );
        unsigned char* pDestination = static_cast<unsigned char*>( locked.pBits );

        // The locked pitch is signed and checked before widening, else it would read as a huge limit with a backwards offset.
        if ( locked.Pitch > 0 && rowBytes <= static_cast<size_t>( locked.Pitch ) )
        {
            for ( unsigned int y = 0; y < m_uiSourceHeight; ++y )
            {
                const unsigned char* pSourceRow = pSource + static_cast<size_t>( y ) * mapped.RowPitch;
                unsigned char* pDestinationRow = pDestination + static_cast<size_t>( y ) * locked.Pitch;

                if ( m_bSwizzle )
                {
                    for ( unsigned int x = 0; x < m_uiSourceWidth; ++x )
                    {
                        const size_t offset = static_cast<size_t>( x ) * 4u;
                        unsigned int source = 0;
                        std::memcpy( &source, pSourceRow + offset, sizeof( source ) );
                        const unsigned int alphaBits = forceOpaqueAlpha ? 0xFF000000u : ( source & 0xFF000000u );
                        const unsigned int packed = ( source & 0x0000FF00u ) | ( ( source << 16 ) & 0x00FF0000u ) |
                                                    ( ( source >> 16 ) & 0x000000FFu ) | alphaBits;
                        std::memcpy( pDestinationRow + offset, &packed, sizeof( packed ) );
                    }
                }
                else if ( forceOpaqueAlpha )
                {
                    // One 32-bit load, mask and store per pixel: a copy plus a stride of byte stores writes the row twice.
                    for ( unsigned int x = 0; x < m_uiSourceWidth; ++x )
                    {
                        const size_t offset = static_cast<size_t>( x ) * 4u;
                        unsigned int source = 0;
                        std::memcpy( &source, pSourceRow + offset, sizeof( source ) );
                        const unsigned int packed = source | 0xFF000000u;
                        std::memcpy( pDestinationRow + offset, &packed, sizeof( packed ) );
                    }
                }
                else
                {
                    std::memcpy( pDestinationRow, pSourceRow, rowBytes );
                }
            }

            bCopied = true;
            m_bTextureHasFrame = true;
            // Re-armed on success, else one transient failure silences that reason for good.
            m_uiFrameCopyFailuresReported = 0;
            m_ulConsecutiveFrameCopyFailures = 0;
        }
        else
        {
            // Two shapes reach here: a pitch too narrow for the row, or a non-positive one the widen above refuses.
            ReportFrameCopyFailure( FRAME_COPY_PITCH_TOO_NARROW,
                                    "the interface texture locked with a pitch too narrow to hold a frame row" );
        }
    }
    else
    {
        ReportFrameCopyFailure( FRAME_COPY_LOCK_FAILED, "the interface texture returned no usable bits for the frame copy" );
    }

    if ( bLocked )
        m_pTexture9->UnlockRect( 0 );

    m_pContext->Unmap( m_pStaging, 0 );

    // Reported above. False says this frame did not replace the texture: a failed lock leaves it as it was, a discard grant empties it.
    return bCopied;
}

CMtaBridge::EMtaCompositeOutcome CMtaBridge::DrawAndPresent()
{
    NoteFlightStage( EFlightStage::BridgeSceneBind );
    // Bound here rather than assumed, since the interface code inside present can leave another target behind.
    IDirect3DSurface9* pBackBuffer = nullptr;
    const HRESULT hrBackBuffer = m_pDevice9->GetBackBuffer( 0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer );
    if ( FAILED( hrBackBuffer ) || pBackBuffer == nullptr )
    {
        // Cleared here too, and the release costs nothing if the call already cleared it.
        ReleaseInterface( pBackBuffer );

        // Lost device or a chain being rebuilt, told apart by the cooperative level. The lost case is recorded, and a
        // refusal that is not loss is named once, because a frame that stops here leaves the chain to present a buffer
        // nothing drew into, and that reads exactly like a bridge that drew nothing at all.
        const HRESULT hrCooperativeBuffer = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeBuffer ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bDeviceBackBufferReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device back buffer returned 0x%08lX and the cooperative level returned 0x%08lX, "
                      "so the frame is left to the chain",
                      static_cast<unsigned long>( hrBackBuffer ), static_cast<unsigned long>( hrCooperativeBuffer ) );
            m_bDeviceBackBufferReported = MtaDebugError( line );
        }
        return EMtaCompositeOutcome::Failed;
    }

    HRESULT hrBind = m_pDevice9->SetRenderTarget( 0, pBackBuffer );

    // The base depth surface goes on before the clear below runs. A clear that names the depth or stencil buffer fails
    // when the device has no depth buffer attached, and the buffer the interface passes test against has to hold the
    // clear depth rather than the depths of the frame before, so the clear cannot be asked for with the surface taken
    // off the device. A missing or refused surface isnt fatal: the frame still draws and the reason logs once.
    bool bDepthAttached = false;
    if ( SUCCEEDED( hrBind ) )
    {
        bDepthAttached = m_pDefaultDSV9 != nullptr && SUCCEEDED( m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 ) );
        if ( !bDepthAttached && !m_bDepthAttachRefusedReported )
        {
            m_bDepthAttachRefusedReported = MtaDebugError( m_pDefaultDSV9 == nullptr
                                  ? "MTA bridge: the device held no base depth surface to attach, so no depth clear is "
                                    "issued and a draw that tests depth runs against whatever the device still holds"
                                  : "MTA bridge: the device refused the base depth surface, so no depth clear is "
                                    "issued and a draw that tests depth runs against whatever the device still holds" );
        }
    }

    // Avoid firing CCore::DoPreFramePulse / SaveReadableDepthBuffer twice when RunInGameMtaPasses already ran this frame.
    IDirect3DDevice9* pRawDevice9 = nullptr;
    if ( m_bSceneRanThisFrame )
    {
        if ( SUCCEEDED( hrBind ) )
            pBackBuffer->GetDevice( &pRawDevice9 );
        m_bSceneRanThisFrame = false;
    }

    // Read before the surface is released: a device keeps its creation size until reset, so the target is
    // the only authority, and the record can agree with the chain while the target doesnt.
    D3DSURFACE_DESC liveTargetDesc{};
    const bool bLiveTargetRead = SUCCEEDED( pBackBuffer->GetDesc( &liveTargetDesc ) );
    const unsigned int liveTargetWidth = ( bLiveTargetRead && liveTargetDesc.Width != 0 ) ? liveTargetDesc.Width : m_uiSurfaceWidth;
    const unsigned int liveTargetHeight = ( bLiveTargetRead && liveTargetDesc.Height != 0 ) ? liveTargetDesc.Height : m_uiSurfaceHeight;
    pBackBuffer->Release();
    if ( FAILED( hrBind ) )
    {
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperativeBind = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeBind ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bTargetBindReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device back buffer returned 0x%08lX as a render target and the cooperative level "
                      "returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrBind ), static_cast<unsigned long>( hrCooperativeBind ) );
            m_bTargetBindReported = MtaDebugError( line );
        }
        return EMtaCompositeOutcome::Failed;
    }

    IDirect3DDevice9* pSceneDev9 = ( pRawDevice9 != nullptr && pRawDevice9 != m_pDevice9 ) ? pRawDevice9 : m_pDevice9;

    // Read caller state before the resize; hand-back restores these slots plus clean render/stage/sampler state.
    D3DVIEWPORT9 prevViewport{};
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    DWORD prevFvf = 0;
    DWORD prevTextureFactor = 0;
    DWORD prevMinFilter = 0;
    DWORD prevMagFilter = 0;
    DWORD prevMipFilter = 0;
    DWORD prevSrgbTexture = 0;
    DWORD prevSrgbWrite = FALSE;
    // Read on entry before any write resets these slots; keep each HRESULT so a refused read skips restore for that slot.
    const HRESULT hrViewport = m_pDevice9->GetViewport( &prevViewport );
    const HRESULT hrVertexShader = m_pDevice9->GetVertexShader( &pPrevVertexShader9 );
    const HRESULT hrPixelShader = m_pDevice9->GetPixelShader( &pPrevPixelShader9 );
    const HRESULT hrTexture = m_pDevice9->GetTexture( 0, &pPrevTexture9 );
    const HRESULT hrFvf = m_pDevice9->GetFVF( &prevFvf );
    const HRESULT hrTextureFactor = m_pDevice9->GetRenderState( D3DRS_TEXTUREFACTOR, &prevTextureFactor );
    const HRESULT hrMinFilter = m_pDevice9->GetSamplerState( 0, D3DSAMP_MINFILTER, &prevMinFilter );
    const HRESULT hrMagFilter = m_pDevice9->GetSamplerState( 0, D3DSAMP_MAGFILTER, &prevMagFilter );
    const HRESULT hrMipFilter = m_pDevice9->GetSamplerState( 0, D3DSAMP_MIPFILTER, &prevMipFilter );
    const HRESULT hrSrgbTexture = m_pDevice9->GetSamplerState( 0, D3DSAMP_SRGBTEXTURE, &prevSrgbTexture );
    const HRESULT hrSrgbWrite = m_pDevice9->GetRenderState( D3DRS_SRGBWRITEENABLE, &prevSrgbWrite );
    const bool bPrevViewport = SUCCEEDED( hrViewport );
    const bool bPrevVertexShader = SUCCEEDED( hrVertexShader );
    const bool bPrevPixelShader = SUCCEEDED( hrPixelShader );
    const bool bPrevTexture = SUCCEEDED( hrTexture );
    const bool bPrevFvf = SUCCEEDED( hrFvf );
    const bool bPrevTextureFactor = SUCCEEDED( hrTextureFactor );
    const bool bPrevFilters = SUCCEEDED( hrMinFilter ) && SUCCEEDED( hrMagFilter ) && SUCCEEDED( hrMipFilter );
    // Read the sRGB pair here; the hand-back restores them last since the clean write clears them.
    const bool bPrevSrgbTexture = SUCCEEDED( hrSrgbTexture );
    const bool bPrevSrgbWrite = SUCCEEDED( hrSrgbWrite );
    const char* failedReadNames[11]{};
    unsigned int failedReadCount = 0;
    HRESULT hrReadRefused = S_OK;
    auto noteRead = [&hrReadRefused, &failedReadNames, &failedReadCount]( HRESULT hr, const char* pName )
    {
        if ( FAILED( hr ) )
        {
            if ( SUCCEEDED( hrReadRefused ) )
                hrReadRefused = hr;
            if ( failedReadCount < _countof( failedReadNames ) )
                failedReadNames[failedReadCount++] = pName;
        }
    };
    noteRead( hrViewport, "viewport" );
    noteRead( hrVertexShader, "vertex shader" );
    noteRead( hrPixelShader, "pixel shader" );
    noteRead( hrTexture, "texture 0" );
    noteRead( hrFvf, "FVF" );
    noteRead( hrTextureFactor, "texture factor" );
    noteRead( hrMinFilter, "min filter" );
    noteRead( hrMagFilter, "mag filter" );
    noteRead( hrMipFilter, "mip filter" );
    noteRead( hrSrgbTexture, "sRGB texture" );
    noteRead( hrSrgbWrite, "sRGB write" );
    if ( FAILED( hrReadRefused ) )
    {
        if ( !m_bPresentStateReadFailedReported )
        {
            char names[160]{};
            size_t nameOffset = 0;
            for ( unsigned int i = 0; i < failedReadCount && nameOffset < sizeof( names ); ++i )
            {
                const int written = snprintf( names + nameOffset, sizeof( names ) - nameOffset, "%s%s",
                                              i == 0 ? "" : ", ", failedReadNames[i] );
                if ( written <= 0 || static_cast<size_t>( written ) >= sizeof( names ) - nameOffset )
                    break;
                nameOffset += static_cast<size_t>( written );
            }
            char line[384];
            snprintf( line, sizeof( line ),
                      "MTA bridge: reading the frame pass state back met a refused read (0x%08lX) on %s, so those "
                      "slots are left as this frame sets them",
                      static_cast<unsigned long>( hrReadRefused ), names );
            m_bPresentStateReadFailedReported = MtaDebugError( line );
        }
    }
    else
    {
        m_bPresentStateReadFailedReported = false;
    }
    auto restorePresentState = [this, &prevViewport, bPrevViewport, &pPrevVertexShader9, bPrevVertexShader,
                                &pPrevPixelShader9, bPrevPixelShader, &pPrevTexture9, bPrevTexture, prevFvf, bPrevFvf,
                                prevTextureFactor, bPrevTextureFactor, prevMinFilter, prevMagFilter, prevMipFilter,
                                bPrevFilters, prevSrgbTexture, bPrevSrgbTexture, prevSrgbWrite, bPrevSrgbWrite]()
    {
        // Restore slots in the required order; track the 1st refused HRESULT so a failed hand-back is reported.
        HRESULT hrFirstRefused = S_OK;
        auto record = [&hrFirstRefused]( HRESULT hr )
        {
            if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
                hrFirstRefused = hr;
        };
        if ( bPrevViewport )
            record( m_pDevice9->SetViewport( &prevViewport ) );
        record( ApplyCleanD3D9RenderState9() );
        record( RestoreMainD3D9Transforms() );
        if ( bPrevVertexShader )
            record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
        if ( bPrevPixelShader )
            record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
        if ( bPrevFvf )
            record( m_pDevice9->SetFVF( prevFvf ) );
        if ( bPrevTexture )
            record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
        if ( bPrevTextureFactor )
            record( m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, prevTextureFactor ) );
        if ( bPrevFilters )
        {
            record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, prevMinFilter ) );
            record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, prevMagFilter ) );
            record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, prevMipFilter ) );
        }
        if ( bPrevSrgbTexture )
            record( m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, prevSrgbTexture ) );
        if ( bPrevSrgbWrite )
            record( m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, prevSrgbWrite ) );
        // Release and null here; repeated failure paths would otherwise double Release.
        ReleaseInterface( pPrevVertexShader9 );
        ReleaseInterface( pPrevPixelShader9 );
        ReleaseInterface( pPrevTexture9 );
        if ( FAILED( hrFirstRefused ) )
        {
            if ( !m_bPresentStateRestoreFailedReported )
            {
                char line[224];
                snprintf( line, sizeof( line ),
                          "MTA bridge: handing the frame pass state back met a refused write (0x%08lX), so later draws "
                          "inherit whatever this frame left set",
                          static_cast<unsigned long>( hrFirstRefused ) );
                m_bPresentStateRestoreFailedReported = MtaDebugError( line );
            }
        }
        else
        {
            m_bPresentStateRestoreFailedReported = false;
        }
    };

    // Whole back buffer in screen space, or a leftover viewport clips the quad. Sized from the live target, not the record.
    D3DVIEWPORT9 viewport{};
    viewport.Width = liveTargetWidth;
    viewport.Height = liveTargetHeight;
    viewport.MinZ = 0.0f;
    viewport.MaxZ = 1.0f;
    m_pDevice9->SetViewport( &viewport );

    // Only a lost device when the cooperative level says so. Any other refusal means a scene is already
    // open, which MTA reports as expected. Nothing is erased yet, so the buffer still holds a frame.
    NoteFlightStage( EFlightStage::BridgeSceneBegin );
    const HRESULT hrBeginScene = pSceneDev9->BeginScene();
    if ( FAILED( hrBeginScene ) )
    {
        // Nothing below runs on this path, so the depth buffer the interface code works against is set again here. A
        // device left with no depth surface makes the engine's next draw fail depth testing rather than draw, and that
        // failure shows up in the scene rather than here.
        if ( m_pDefaultDSV9 != nullptr )
            m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperative = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperative ) )
        {
            m_bDeviceLost = true;
            restorePresentState();
            return EMtaCompositeOutcome::Failed;
        }

        NoteFlightStage( EFlightStage::BridgeRefusedScenePresent );
        const HRESULT hrNoScenePresent = m_pDevice9->Present( nullptr, nullptr, nullptr, nullptr );
        NoteFlightStage( EFlightStage::BridgeRefusedScenePresentReturned );
        // Asked here for the same reason the other present asks: this one can fail because the device was lost between
        // the cooperative test above and the present, and a lost device that is not recorded leaves the next frame
        // trying to draw through it. A present that failed for any other reason still leaves a frame the caller did not
        // draw, so it counts as presented and the caller does not present a second time through the chain.
        if ( IsDeviceUnavailable( hrNoScenePresent ) )
        {
            m_bDeviceLost = true;
            restorePresentState();
            return EMtaCompositeOutcome::Failed;
        }
        // A present that failed for any other reason leaves the frame to the caller, which is what the bool this replaced
        // said with false: the caller then presents through the chain rather than leaving the window without a frame.
        restorePresentState();
        return SUCCEEDED( hrNoScenePresent ) ? EMtaCompositeOutcome::PresentedWithoutScene
                                             : EMtaCompositeOutcome::Failed;
    }

    // The device is shared with MTA's interface code, so nothing here is assumed about state.
    m_pDevice9->SetVertexShader( nullptr );
    m_pDevice9->SetPixelShader( nullptr );
    m_pDevice9->SetFVF( SCREEN_VERTEX_FVF );
    m_pDevice9->SetRenderState( D3DRS_LIGHTING, FALSE );
    m_pDevice9->SetRenderState( D3DRS_ZENABLE, FALSE );
    m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE );
    m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE );
    m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
    // What the interface draws inside present leaves behind is inherited here, so the states that would move the quad are set.
    m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA );
    m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE );
    m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE );
    // The material drawing turns fog on and its restore doesnt put it back, so it is off here.
    m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE );
    m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, 0xFFFFFFFF );
    m_pDevice9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1 );
    m_pDevice9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE );
    m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 );
    m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR );
    m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR );
    m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR );
    m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE );

    // Only once depth is attached, since a clear naming depth fails without it. Depth only: the quad writes every colour
    // pixel and the failed-draw path clears colour instead, so later draws test an empty buffer, not last frame.
    NoteFlightStage( EFlightStage::BridgeClear );
    const DWORD clearFlags = bDepthAttached ? ( D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL ) : 0;
    // Carried rather than restated, because the failure line reports this beside the result it belongs to: the retry
    // below changes the flags, and a line naming the original pair would pair one call's result with another's flags.
    DWORD dwClearFlagsUsed = clearFlags;
    HRESULT hrClear = S_OK;
    if ( clearFlags != 0 )
    {
        hrClear = m_pDevice9->Clear( 0, nullptr, clearFlags, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        // A depth surface with no stencil bits refuses the pair, and depth alone still draws this frame.
        if ( FAILED( hrClear ) )
        {
            dwClearFlagsUsed = D3DCLEAR_ZBUFFER;
            hrClear = m_pDevice9->Clear( 0, nullptr, dwClearFlagsUsed, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        }
    }
    if ( FAILED( hrClear ) )
    {
        // The scene opened above is closed here too, so no arm leaves one open, and the depth buffer the interface code
        // works against is set again the same way it is on the success path.
        pSceneDev9->EndScene();
        if ( m_pDefaultDSV9 != nullptr )
            m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperativeClear = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeClear ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bFrameClearReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: clearing the frame depth returned 0x%08lX with flags 0x%08lX and the cooperative level "
                      "returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrClear ), static_cast<unsigned long>( dwClearFlagsUsed ),
                      static_cast<unsigned long>( hrCooperativeClear ) );
            m_bFrameClearReported = MtaDebugError( line );
        }
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }

    // Clear matched sRGB read/write while the bridge draws, then restore before EndScene; unreadable slots stay untouched.
    if ( bPrevSrgbTexture )
        m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE );
    if ( bPrevSrgbWrite )
        m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE );

    m_pDevice9->SetTexture( 0, m_pTexture9 );

    // Half pixel offset lands on pixel centres, and the quad covers the live target so an older one is filled, not cornered.
    const float width = static_cast<float>( liveTargetWidth );
    const float height = static_cast<float>( liveTargetHeight );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { width - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, height - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { width - 0.5f, height - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    NoteFlightStage( EFlightStage::BridgeQuadDraw );
    const HRESULT hrDrawQuad = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );

    m_pDevice9->SetTexture( 0, nullptr );
    if ( bPrevSrgbTexture )
        m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, prevSrgbTexture );
    if ( bPrevSrgbWrite )
        m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, prevSrgbWrite );
    NoteFlightStage( EFlightStage::BridgeSceneEnd );
    const HRESULT hrEndScene = pSceneDev9->EndScene();
    ReleaseInterface( pRawDevice9 );

    // Both results are read: a draw or EndScene that failed leaves the target undefined, since the swap effect discards it.
    const bool bSceneDrawn = SUCCEEDED( hrDrawQuad ) && SUCCEEDED( hrEndScene );
    if ( bSceneDrawn )
    {
        m_bSceneDrawFailedReported = false;
    }
    else
    {
        // The quad is the only colour writer here, so a failed draw leaves the target undefined; filled on this path only.
        const HRESULT hrBlackClear = m_pDevice9->Clear( 0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        if ( !m_bSceneDrawFailedReported )
        {
            char line[256];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the scene quad returned 0x%08lX and EndScene returned 0x%08lX, and filling the frame "
                      "returned 0x%08lX, so the frame carries %s",
                      static_cast<unsigned long>( hrDrawQuad ), static_cast<unsigned long>( hrEndScene ),
                      static_cast<unsigned long>( hrBlackClear ),
                      SUCCEEDED( hrBlackClear ) ? "no scene" : "whatever the run left" );
            m_bSceneDrawFailedReported = MtaDebugError( line );
        }
    }

    // Present runs the interface code over the image, and that code works against the device's own depth buffer rather
    // than the one this function clears, so it is set again here. It is already on when the attach above succeeded, and
    // this is the only attempt left when the device refused that attach.
    if ( m_pDefaultDSV9 != nullptr )
        m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );

    // Present runs MTA's handler, which raises the post frame pulse and draws the interface over the image.
    NoteFlightStage( EFlightStage::BridgePresent );
    const HRESULT hrPresent = m_pDevice9->Present( nullptr, nullptr, nullptr, nullptr );
    NoteFlightStage( EFlightStage::BridgePresentReturned );
    if ( IsDeviceUnavailable( hrPresent ) )
    {
        m_bDeviceLost = true;
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }

    // A present that failed for any other reason leaves the frame to the caller, which presents it through the chain
    // the same way it does when the bridge declines. A present that succeeded is classified by what the frame actually
    // carried, so a frame whose scene draw failed does not leave here recorded as a composited one.
    if ( FAILED( hrPresent ) )
    {
        // Told apart from loss above and named once: the image reached the device and the interface draw over it did
        // not, which no other line in the file can say.
        if ( !m_bPresentRefusedReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device present returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrPresent ) );
            m_bPresentRefusedReported = MtaDebugError( line );
        }
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }
    restorePresentState();
    return bSceneDrawn ? EMtaCompositeOutcome::Presented : EMtaCompositeOutcome::PresentedWithoutScene;
}

bool CMtaBridge::UploadBackBufferToTexture9( bool forceOpaqueAlpha )
{
    if ( m_pBackBuffer == nullptr || m_pTexture9 == nullptr || m_pContext == nullptr )
    {
        // Named rather than silent: the return carries no reason, so neither caller can tell a missing target from a
        // refused lock.
        ReportFrameCopyFailure( FRAME_COPY_TARGET_MISSING,
                                m_pBackBuffer == nullptr
                                    ? "the swap chain buffer is not held, so the frame had nothing to copy from"
                                    : ( m_pTexture9 == nullptr
                                            ? "the interface texture does not exist, so the frame had nowhere to copy to"
                                            : "the frame copy context is not held, so the copy could not be issued" ) );
        return false;
    }

    if ( m_bShared )
    {
        // The whole point of the share: the frame moves on the card, so no staging copy, no map and no lock to stall on.
        // Forced alpha belongs to the readback, which rewrites the pixels anyway; this route carries the bytes untouched.
        m_pContext->CopyResource( m_pShared, m_pBackBuffer );
        m_pContext->Flush();
        m_bTextureHasFrame = true;
        return true;
    }

    return UploadReadback( forceOpaqueAlpha );
}
