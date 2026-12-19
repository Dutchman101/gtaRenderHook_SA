// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

CMtaBridge::~CMtaBridge()
{
    Shutdown();
}

CMtaBridge* CMtaBridge::GetActiveBridge()
{
    return g_pActiveMtaBridge;
}

bool CMtaBridge::IsMtaRuntimePresent()
{
    return GetMtaModule( "multiplayer_sa.dll", "multiplayer_sa_d.dll" ) != nullptr &&
           GetMtaModule( "core.dll", "core_d.dll" ) != nullptr;
}

bool CMtaBridge::Init( ID3D11Device* pDevice, ID3D11DeviceContext* pContext, IDXGISwapChain* pSwapChain, HWND hWnd )
{
    Shutdown();

    if ( pDevice == nullptr || pContext == nullptr || pSwapChain == nullptr || hWnd == nullptr )
    {
        MtaDebugError( "MTA bridge: device, context, swap chain or window was missing" );
        return false;
    }

    m_pDevice = pDevice;
    m_pDevice->AddRef();
    m_pContext = pContext;
    m_pContext->AddRef();
    m_pSwapChain = pSwapChain;
    m_pSwapChain->AddRef();
    m_hWnd = hWnd;

    // Frame size comes from the swap chain buffer, and everything below is built to it.
    if ( !AcquireBackBuffer() )
    {
        Shutdown();
        return false;
    }

    if ( !CreateD3D9Device() )
    {
        Shutdown();
        return false;
    }

    if ( !CreateTargets() )
    {
        // Nothing below can run, and Init is retried from a clean state, so every interface taken above is returned here.
        MtaDebugError( "MTA bridge: the frame surfaces could not be created, presenting through the swap chain instead" );
        Shutdown();
        return false;
    }

    m_bActive = true;
    g_pActiveMtaBridge = this;
    CMtaShaderBridge::Instance().Initialize( m_pDevice, m_pContext );
    // client.dll only loads once a server is joined, so a miss here is the menu state and not a fault. The resolution
    // runs again every frame and reports its own outcome from that point on.
    ResolveMtaRuntime();
    // Closed again, since holding a chain buffer stops the engine resizing the chain.
    ReleaseInterface( m_pBackBuffer );
    MtaDebugMsg( m_bShared ? "MTA bridge: presenting through Direct3D 9, shared surface"
                                  : "MTA bridge: presenting through Direct3D 9, frame copy",
                        1 );

    // What the window and the device look like at the moment the frame is handed over. Everything that decides whether a
    // presented frame reaches the screen is only true here: the handle the bridge holds, whether that window is still the
    // one the engine created, whether it is visible, the size the device was built for, and the interval its present waits
    // for. None of it is logged anywhere else, and a frame that composes and presents without appearing leaves no other
    // record of what it was presented into.
    {
        RECT client{};
        RECT window{};
        const BOOL bClient = GetClientRect( m_hWnd, &client );
        const BOOL bWindow = GetWindowRect( m_hWnd, &window );
        char line[400];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the frame goes to window 0x%p, visible %d, minimised %d, style 0x%08lX, a %ldx%ld client "
                  "area inside a %ldx%ld window at %ld,%ld; the device presents a %ux%u back buffer from a %ux%u source "
                  "with interval %lu",
                  static_cast<void*>( m_hWnd ), IsWindowVisible( m_hWnd ) ? 1 : 0, IsIconic( m_hWnd ) ? 1 : 0,
                  static_cast<unsigned long>( static_cast<unsigned int>( GetWindowLongPtrA( m_hWnd, GWL_STYLE ) ) ),
                  bClient ? static_cast<long>( client.right - client.left ) : -1L,
                  bClient ? static_cast<long>( client.bottom - client.top ) : -1L,
                  bWindow ? static_cast<long>( window.right - window.left ) : -1L,
                  bWindow ? static_cast<long>( window.bottom - window.top ) : -1L,
                  bWindow ? static_cast<long>( window.left ) : 0L, bWindow ? static_cast<long>( window.top ) : 0L,
                  m_uiSurfaceWidth, m_uiSurfaceHeight, m_uiSourceWidth, m_uiSourceHeight,
                  static_cast<unsigned long>( m_bVSync ? D3DPRESENT_INTERVAL_DEFAULT : D3DPRESENT_INTERVAL_IMMEDIATE ) );
        MtaDebugRecord( line );
    }
    return true;
}

void CMtaBridge::Shutdown()
{
    if ( g_pActiveMtaBridge == this )
        g_pActiveMtaBridge = nullptr;

    ClearResolvedRuntime();
    CMtaShaderBridge::Instance().Shutdown();
    ReleaseTargets();
    ReleaseDepthTargets();

    ReleaseInterface( m_pDepthUploadPS9 );
    ReleaseInterface( m_pFrameSwapPS9 );
    ReleaseInterface( m_pSharedOpaquePS11 );
    ReleaseInterface( m_pSharedRTV11 );
    ReleaseInterface( m_pSharedOpaque );
    ReleaseInterface( m_pSharedUploadSRV11 );
    ReleaseInterface( m_pSharedUploadSource );
    ReleaseInterface( m_pFrameStagingSys9 );
    ReleaseInterface( m_pDepthUploadSys9 );
    ReleaseInterface( m_pPointSampler11 );
    ReleaseInterface( m_pOpaqueBlend11 );
    ReleaseInterface( m_pNoDepthState11 );
    ReleaseInterface( m_pNoCullState11 );
    ReleaseInterface( m_pFullscreenVS11 );
    ReleaseInterface( m_pDepthConvertPS11 );
    ReleaseInterface( m_pDepthRgbaEncodePS11 );
    ReleaseInterface( m_pReadbackConvertPS11 );
    ReleaseMtaRowCopyPool( m_pRowCopyPool );

    ReleaseInterface( m_pDevice9 );
    ReleaseInterface( m_pD3D9 );
    ReleaseInterface( m_pSwapChain );
    ReleaseInterface( m_pContext );
    ReleaseInterface( m_pDevice );

    m_hWnd = nullptr;
    m_uiSourceWidth = 0;
    m_uiSourceHeight = 0;
    m_uiSurfaceWidth = 0;
    m_uiSurfaceHeight = 0;
    m_TextureFormat = D3DFMT_UNKNOWN;
    m_DepthUploadFormat9 = D3DFMT_UNKNOWN;
    m_bActive = false;
    m_bDeviceLost = false;
    m_bSwizzle = false;
    m_bSwapOnSample = false;
    m_bFrameTextureOpaqueFormat = false;
    m_bFrameTextureUploaded = false;
    m_bFrameSwapCompileFailed = false;
    m_bSharedOpaqueFallbackReported = false;
    m_bExtendedDevice = false;
    // Reset to the value the next create needs rather than to the one the last session ended on, so neither an interval
    // this session ran with nor a request that arrived during it carries into the next one.
    m_bVSync = false;
    m_bRequestedVSync = false;
    m_bHasMainTransforms = false;
    m_bDepthConvertedThisFrame = false;
    m_bSceneRanThisFrame = false;
    m_bIntervalMismatchReported = false;
    m_bSizeMismatchReported = false;
    m_bResetFailureReported = false;
    m_bBackBufferFailureReported = false;
    m_bBackBufferSizeReported = false;
    m_bDepthUploadFailedReported = false;
    m_bDepthConversionFailedReported = false;
    // The rest of the report-once family, because a flag that survives a complete shutdown suppresses the first report
    // of the session that follows, which is the report a new session most needs.
    m_bDepthUploadSkippedReported = false;
    m_bResolveOutcomeReported = false;
    m_bSceneDrawFailedReported = false;
    m_bTargetRebuildReported = false;
    m_bWindowGateSkippedReported = false;
    m_bStateRestoreFailedReported = false;
    m_bSequenceBracketFailedReported = false;
    m_bSequenceCriticalStateReported = false;
    m_bDepthUploadStateReported = false;
    m_bDepthUploadStateReadReported = false;
    m_bPresentStateRestoreFailedReported = false;
    m_bPresentStateReadFailedReported = false;
    m_bSequenceStateReadFailedReported = false;
    m_bSequenceReadbackFailedReported = false;
    m_bCleanPassStateReported = false;
    m_bPassDepthSurfaceReported = false;
    m_bEntityCallbackOrderRecorded = false;
    m_bEntityCallbacksUndecidedReported = false;
    m_bEffectWrapperShapeReported = false;
    m_bWindowRefusalReported = false;
    m_bDeviceBackBufferReported = false;
    m_bTargetBindReported = false;
    m_bDepthAttachRefusedReported = false;
    m_bPreDrawDepthAttachRefusedReported = false;
    m_bFrameClearReported = false;
    m_bPresentRefusedReported = false;
    m_iFrameRouteReported = -1;
}

// Resolved once and kept for the life of the process, so the verdict and its record come from the same probe. The answer
// therefore describes the moment it was first asked: nothing in this workspace establishes that every host module is
// loaded by then, so a host that loads one afterwards is not seen by this probe.
bool CMtaBridge::IsManagedHost()
{
    static const bool bManaged = []()
    {
        // Only game_sa and multiplayer_sa ship a Debug spelling with the _d suffix; mtasa.dll and netc.dll are named
        // once, and reading them through GetMtaModule keeps every probe on the same pair of names. d3d9.dll is left
        // out: this plugin loads that runtime, so an overlay would fake a host.
        static const char *const hostModules[][2] = { { "mtasa.dll", "mtasa.dll" },
                                                      { "game_sa.dll", "game_sa_d.dll" },
                                                      { "multiplayer_sa.dll", "multiplayer_sa_d.dll" },
                                                      { "netc.dll", "netc.dll" } };
        const char *pHostModule = nullptr;
        for ( const auto& module : hostModules )
        {
            if ( GetMtaModule( module[0], module[1] ) != nullptr )
            {
                // The spelling that is actually loaded, so the record can be matched against a module list.
                pHostModule = GetModuleHandleA( module[0] ) != nullptr ? module[0] : module[1];
                break;
            }
        }
        if ( pHostModule != nullptr )
        {
            char message[224]{};
            snprintf( message, sizeof( message ),
                      "Host check: %s is loaded, so the stored mode, the desktop entry at index 0 and the boot mode "
                      "refusal all apply.", pHostModule );
            MtaDebugRecord( message );
        }
        else
            MtaDebugRecord( "Host check: no managing host is loaded, so the game owns the video mode and the "
                            "stored mode, the desktop entry and the boot mode refusal are all left out." );
        return pHostModule != nullptr;
    }();
    return bManaged;
}

void CMtaBridge::ResetReportFlags()
{
    m_bIntervalMismatchReported             = false;
    m_bSizeMismatchReported                 = false;
    m_bResetFailureReported                 = false;
    m_bPassSequenceDeviceLostReported       = false;
    m_bBackBufferFailureReported            = false;
    m_bBackBufferSizeReported               = false;
    m_bWindowRefusalReported                = false;
    m_bDepthUploadFailedReported            = false;
    m_bDepthUploadSkippedReported           = false;
    m_bDepthConversionFailedReported        = false;
    m_bResolveOutcomeReported               = false;
    m_uiFrameCopyFailuresReported           = 0;
    // The run is a session-scoped statement, so it restarts wherever the reasons above do: the printed line counts
    // consecutive frames, and a count carried across a target rebuild or a shutdown describes a run that ended.
    m_ulConsecutiveFrameCopyFailures        = 0;
    m_bSceneDrawFailedReported              = false;
    m_bDeviceBackBufferReported             = false;
    m_bTargetBindReported                   = false;
    m_bDepthAttachRefusedReported           = false;
    m_bPreDrawDepthAttachRefusedReported    = false;
    m_bFrameClearReported                   = false;
    m_bPresentRefusedReported               = false;
    m_bTargetRebuildReported                = false;
    m_bWindowGateSkippedReported            = false;
    m_bStateRestoreFailedReported           = false;
    m_bSequenceBracketFailedReported        = false;
    m_bSequenceCriticalStateReported        = false;
    m_bDepthUploadStateReported             = false;
    m_bDepthUploadStateReadReported         = false;
    m_bTransformRestoreFailedReported       = false;
    m_bPresentStateRestoreFailedReported    = false;
    m_bPresentStateReadFailedReported       = false;
    m_bSequenceStateReadFailedReported      = false;
    m_bSequenceReadbackFailedReported       = false;
    m_bReadbackGpuFallbackReported          = false;
    m_bRowCopyPoolAllocationReported        = false;
    m_bRowCopyPoolWorkReported              = false;
    m_bCleanPassStateReported               = false;
    m_bPassDepthSurfaceReported             = false;
    m_bEntityCallbacksUndecidedReported     = false;
    m_bEffectWrapperShapeReported           = false;
    m_bSharedOpaqueFallbackReported         = false;
}

void CMtaBridge::ReleaseTargets()
{
    CMtaShaderBridge::Instance().OnD3D9Reset();
    ReleaseInterface( m_pSavedSceneDepthTex9 );
    ReleaseInterface( m_pDefaultDSV9 );
    ReleaseInterface( m_pReadbackSurf9 );
    ReleaseInterface( m_pTexture9 );
    ReleaseInterface( m_pFrameStagingSys9 );
    m_bFrameTextureDynamic = false;
    m_bFrameTextureOpaqueFormat = false;
    m_bFrameTextureUploaded = false;
    // After the 9 side: the share is what that texture was opened on, so the opener goes first.
    ReleaseInterface( m_pShared );
    ReleaseInterface( m_pSharedRTV11 );
    ReleaseInterface( m_pSharedOpaque );
    ReleaseInterface( m_pSharedUploadSRV11 );
    ReleaseInterface( m_pSharedUploadSource );
    ReleaseInterface( m_pStaging );
    ReleaseInterface( m_pReadbackRawSRV11 );
    ReleaseInterface( m_pReadbackStaging11 );
    ReleaseInterface( m_pReadbackRaw11 );
    ReleaseInterface( m_pBackBuffer );
    // Released here too: recovery skips the depth group's release. The depth format record stays to gate its rebuild.
    ReleaseInterface( m_pDepthUploadTex9 );
    ReleaseInterface( m_pDepthUploadSys9 );
    m_bDepthUploadDynamic = false;
    m_bDepthShared11 = false;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
    m_TextureFormat = D3DFMT_UNKNOWN;
    m_bSwizzle = false;
    m_bSwapOnSample = false;
    // Cleared with the share, so the frame branch never answers for a texture that no longer exists.
    m_bShared = false;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameShared, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureDynamic, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureOpaque, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwizzle, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwapOnSample, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackLock, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackStaging, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameReadbackThreaded, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameUploadThreaded, false );
    // No live surface remains, so the record must not agree with the next frame's size and suppress its rebuild.
    m_uiSurfaceWidth = 0;
    m_uiSurfaceHeight = 0;
    m_bTextureHasFrame = false;
    ResetReportFlags();
}

void CMtaBridge::ReleaseDepthTargets()
{
    ReleaseInterface( m_pDepthConvertSRV11 );
    ReleaseInterface( m_pDepthConvertRTV11 );
    ReleaseInterface( m_pDepthConvertRT11 );
    ReleaseInterface( m_pDepthRgbaRTV11 );
    ReleaseInterface( m_pDepthRgbaRT11 );
    ReleaseInterface( m_pDepthStaging11 );
    ReleaseInterface( m_pDepthUploadTex9 );
    ReleaseInterface( m_pDepthUploadSys9 );
    m_bDepthUploadDynamic = false;
    m_bDepthShared11 = false;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
    m_DepthUploadFormat9 = D3DFMT_UNKNOWN;
}
