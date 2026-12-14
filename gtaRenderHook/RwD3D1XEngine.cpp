// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "RwD3D1XEngine.h"
#include "D3D1XStateManager.h"
#include "D3D1X2DTexture.h"
#include "D3D1X3DTexture.h"
#include "D3D1X2DRenderTarget.h"
#include "D3D1XBackBufferTexture.h"
#include "D3D1XDepthStencilTexture.h"
#include "D3D1XDefaultPipeline.h"
#include "D3D1XSkinPipeline.h"
#include "D3D1XEnumParser.h"
#include "D3DRenderer.h"
#include "MtaBridge.h"
#include "CDebug.h"
#include "D3D1XIm2DPipeline.h"
#include "D3D1XIm3DPipeline.h"
#include "CustomBuildingPipeline.h"
#include "CustomBuildingDNPipeline.h"
#include "CustomCarFXPipeline.h"
#include "DeferredRenderer.h"
#include "D3D1XVertexDeclarationManager.h"
#include <game_sa\CScene.h>
#include "D3D1XRenderBuffersManager.h"
#include "D3D1XTextureMemoryManager.h"
#include "CustomSeabedPipeline.h"
#include "CustomWaterPipeline.h" 
#include "D3D1XVertexBufferManager.h"
#include "D3D1XIndexBuffer.h"
#include "D3D1XShaderDefines.h" 
#include "SettingsHolder.h"

#ifdef USE_ANTTWEAKBAR
#include <AntTweakBar.h>
#endif
extern CD3D1XStateManager* g_pStateMgr = nullptr;
extern CD3D1XRenderBuffersManager* g_pRenderBuffersMgr = nullptr;
extern CCustomBuildingPipeline* g_pCustomBuildingPipe = nullptr;
extern CCustomBuildingDNPipeline* g_pCustomBuildingDNPipe = nullptr;
extern CCustomCarFXPipeline* g_pCustomCarFXPipe = nullptr;
extern CDeferredRenderer* g_pDeferredRenderer = nullptr;
extern CCustomSeabedPipeline* g_pCustomSeabedPipe = nullptr;
extern CCustomWaterPipeline* g_pCustomWaterPipe = nullptr;
ShaderRenderStateBuffer g_shaderRenderStateBuffer;

CRwD3D1XEngine::CRwD3D1XEngine( CDebug *d ) : CIRwRenderEngine{ d }
{
}

// MAIN FUNCTIONS, handle initialization and deinitialization

// The game repeats its boot mode once a device exists, which the host record cant mark.
static bool s_bBootModeSeen = false;
static UINT s_uiBootModeIndex = 0;
static bool s_bBootModeConsumed = false;

bool CRwD3D1XEngine::Open( HWND window )
{
    // A renderer that was just created has no device and no pipelines, so no frame work is possible until Start has built
    // them. Cleared here as well as in Stop, because either entry point can be the one that runs after a previous lifetime.
    g_bRenderEngineFrameReady.store( false, std::memory_order_release );
    m_pRenderer = new CD3DRenderer( window );
    return true;
}

bool CRwD3D1XEngine::Close()
{
    // Dropped before the teardown, so a frame arriving during it is refused by the entry wrappers.
    g_bRenderEngineFrameReady.store( false, std::memory_order_release );
    // The pipelines and the three tables are released before the renderer is deleted, because its destructor releases the
    // device and a released device makes every object created from it invalid. Pipelines first, then the tables, because
    // they create and register entries in the vertex buffer and declaration tables. Either order of Close and Stop is safe,
    // since neither is called from this project: whichever runs first, the other finds every pointer null and table empty.
    delete m_pSkinPipe;
    m_pSkinPipe = nullptr;
    delete m_pDefaultPipe;
    m_pDefaultPipe = nullptr;
    delete m_pIm2DPipe;
    m_pIm2DPipe = nullptr;
    delete m_pIm3DPipe;
    m_pIm3DPipe = nullptr;
    CD3D1XVertexBufferManager::Shutdown();
    CD3D1XVertexDeclarationManager::Shutdown();
    CD3D1XTextureMemoryManager::Shutdown();
    // The state manager, the render buffers manager and the define list are deliberately not released here. The first two
    // do hold device objects, but the idle hook reads both without a null test every frame, so releasing them here would
    // trade a teardown in the wrong order for a null test the frame path doesnt perform. The cost is that a Close with no
    // Stop after it keeps all three alive. AntTweakBar is ended here, before the renderer, because it holds the device
    // being released; the settings holder's record makes it end once whichever of Close and Stop runs first.
#ifdef USE_ANTTWEAKBAR
    // While the bar is visible it holds the mouse capture and can have a drag outstanding, and both belong to a bar about to
    // be destroyed. They can only be released while the library is live, which is why this comes first. TerminateGUI ends the
    // library under the record it clears, so neither call needs this function to know whether an init ran.
    SettingsHolder::Instance()->DisableGUI();
    SettingsHolder::Instance()->TerminateGUI();
#endif
    // Open assigns this pointer and Close is its matching teardown, so it is cleared here: a second Close, or a Stop after it,
    // would otherwise reach an object that no longer exists.
    delete m_pRenderer;
    m_pRenderer = nullptr;
    // Cleared with the renderer so the next lifetime starts fresh.
    s_bBootModeSeen = false;
    s_bBootModeConsumed = false;
    s_uiBootModeIndex = 0;
    return true;
}

// Initializes device, all managers and rendering pipelines.
bool CRwD3D1XEngine::Start()
{
    // Every pipeline and manager below creates Direct3D 11 objects, so a device that failed to come up has to stop the
    // startup here. printError is written whatever DebugMessaging and DebugLevel are set to, so a startup that stops reports
    // through it. The renderer is opened by the game and closed before the next open, so it can be absent here.
    if ( m_pRenderer == nullptr )
    {
        g_pDebug->printError( "RenderHook startup aborted: no renderer is open, so the device was not initialized." );
        return false;
    }
    if ( !m_pRenderer->InitDevice() )
    {
        // InitDevice names the reason it returned false, and one of those is an adapter or display mode list that
        // enumerated nothing, where no device creation was attempted. This line reports only what it can establish here.
        g_pDebug->printError( "RenderHook startup aborted: the device was not initialized, so the render pipelines were not created." );
        return false;
    }
    // Rasters, viewports and screen passes size from these.
    {
        const DXGI_MODE_DESC appliedMode = m_pRenderer->getCurrentAdapterModeDesc();
        RsGlobal.maximumWidth  = appliedMode.Width;
        RsGlobal.maximumHeight = appliedMode.Height;
    }
    g_pGlobalShaderDefines = new CD3D1XShaderDefineList();
    const auto featureLevel = GET_D3D_FEATURE_LVL;
    auto featureLvl = to_string( featureLevel );
    g_pGlobalShaderDefines->AddDefine( "FEATURE_LEVEL", featureLvl );
    g_pGlobalShaderDefines->AddDefine( "USE_PBR", to_string( (int)gShaderDefineSettings.GetToggleField( "UsePBR" ) ) );
    g_pStateMgr = new CD3D1XStateManager();
    g_pRenderBuffersMgr = new CD3D1XRenderBuffersManager();
    m_pIm2DPipe = new CD3D1XIm2DPipeline();
    m_pIm3DPipe = new CD3D1XIm3DPipeline();
    m_pDefaultPipe = new CD3D1XDefaultPipeline();
    m_pSkinPipe = new CD3D1XSkinPipeline();
#ifdef USE_ANTTWEAKBAR
    // printError, not printMsg: this leaves the settings bar unavailable for the whole run and nothing later reports
    // it, because a teardown that finds the library record clear ends nothing and so has nothing to say. The line is
    // written once however many times Start runs.
    if ( !TwInit( TwGraphAPI::TW_DIRECT3D11, m_pRenderer->getDevice() ) )
        g_pDebug->printError( "Failed to initialize AntTweakBar, in-game settings will be disabled." );
    else
    {
        TwWindowSize( m_pRenderer->getCurrentAdapterModeDesc().Width, m_pRenderer->getCurrentAdapterModeDesc().Height );
        // Recorded only for the branch that succeeded, which is what lets a teardown end AntTweakBar without having
        // to know whether an init ran on this process at all, and what the settings holder tests before it lets any of
        // its own entry points call into the library.
        SettingsHolder::Instance()->SetGUILibraryAvailable( true );
    }
#endif
    g_pStateMgr->SetScreenSize( static_cast<float>( m_pRenderer->getCurrentAdapterModeDesc().Width ), static_cast<float>( m_pRenderer->getCurrentAdapterModeDesc().Height ) );
    // Published last, after every manager and pipeline this flag stands for exists. A frame that reads it as set
    // therefore finds everything Start builds, which is the whole reason it is one flag rather than a test per pointer.
    g_bRenderEngineFrameReady.store( true, std::memory_order_release );
    return true;
}

// Deallocates pipelines and managers.
bool CRwD3D1XEngine::Stop()
{
    // Withdrawn before the first release below, so no frame can begin between the teardown starting and this flag
    // changing. Everything this flag attests to is released in this function, so it has to be false for all of it.
    g_bRenderEngineFrameReady.store( false, std::memory_order_release );
#ifdef USE_ANTTWEAKBAR
    // The order Close uses, for the same reason: what the bar holds is released while the library is live, and the
    // record that refuses the settings holder's entry points is cleared before the library goes rather than after.
    // TerminateGUI owns both of those steps, so the pair exists once rather than at each teardown.
    SettingsHolder::Instance()->DisableGUI();
    SettingsHolder::Instance()->TerminateGUI();
#endif
    // Each pointer is cleared immediately after it is released. Start() can now return early without
    // reassigning them, so a released object left reachable here would be freed a second time by the
    // next Stop(), and a repeated Stop() has to stay safe.
    delete m_pSkinPipe;
    m_pSkinPipe = nullptr;
    delete m_pDefaultPipe;
    m_pDefaultPipe = nullptr;
    delete m_pIm2DPipe;
    m_pIm2DPipe = nullptr;
    delete m_pIm3DPipe;
    m_pIm3DPipe = nullptr;
    delete g_pRenderBuffersMgr;
    g_pRenderBuffersMgr = nullptr;
    delete g_pStateMgr;
    g_pStateMgr = nullptr;
    // The define list is created by Start(), so it is released here as well or every Start/Stop cycle
    // leaks it. It goes after the pipelines because shader compiles read it while they exist.
    delete g_pGlobalShaderDefines;
    g_pGlobalShaderDefines = nullptr;
    CD3D1XVertexBufferManager::Shutdown();
    CD3D1XVertexDeclarationManager::Shutdown();
    CD3D1XTextureMemoryManager::Shutdown();
    // Close can run before Stop, so the renderer may already be absent.
    if ( m_pRenderer )
        m_pRenderer->DeInitDevice();
    return true;
}

// VIDEOMODE FUNCTIONS, handle video adapter modes(screen size, refresh rate etc.)

// Returns video adapter mode count
// Zero is a failure: the game walks this list and would walk one a failed enumeration left empty.
bool CRwD3D1XEngine::GetNumModes( int& n )
{
    n = 0;
    if ( m_pRenderer == nullptr )
        return false;
    n = static_cast<int>( m_pRenderer->getAdapterModeCount() );
    return n > 0;
}

// Returns video mode information
// Whole hertz, from the same description the swap chain is built from, so the dialog shows what renders.
bool CRwD3D1XEngine::GetModeInfo( RwVideoMode& mode, int n )
{
    // Cleared first, so a refusal leaves no stale mode behind.
    mode = {};

    if ( m_pRenderer == nullptr || n < 0 || static_cast<UINT>( n ) >= m_pRenderer->getAdapterModeCount() )
        return false;

    DXGI_MODE_DESC desc = m_pRenderer->getAdapterModeDesc( static_cast<UINT>( n ) );
    // Under a host index 0 is the desktop entry, read as no selection, so no flag goes there.
    const RwVideoModeFlag flags = ( CMtaBridge::IsManagedHost() && n == 0 )
                                  ? static_cast<RwVideoModeFlag>( 0 ) : rwVIDEOMODEEXCLUSIVE;
    mode = { static_cast<RwInt32>( desc.Width ), static_cast<RwInt32>( desc.Height ), 32, flags, static_cast<RwInt32>( desc.RefreshRate.Numerator ), rwRASTERFORMATDEFAULT };
    return true;
}

// True while the index still repeats this lifetime's boot mode.
bool CRwD3D1XEngine::IsBootModeEcho( unsigned int modeIndex )
{
    return s_bBootModeSeen && s_uiBootModeIndex == modeIndex;
}

// Selects current adapter mode.
// False when the index is refused; the game hook ignores it, so a refused index leaves the old mode up. The boot-mode
// echo inside is the one path that leaves the mode unapplied and still reports success, because the latch that
// suppressed it is already spent and a caller seeing false would retry into the resize it exists to prevent.
bool CRwD3D1XEngine::UseMode( int n )
{
    if ( m_pRenderer == nullptr || n < 0 )
        return false;
    // Applying the echo would resize back to the boot size, which the restore produces.
    if ( !s_bBootModeConsumed &&
         IsBootModeEcho( static_cast<unsigned int>( n ) ) && CD3DRenderer::isModeDecided() )
    {
        // One shot: an echo matching the stored size is applied below and would leave this armed.
        s_bBootModeConsumed = true;
        const int storedWidth = gDebugSettings.GetInt( "ModeWidth" );
        const int storedHeight = gDebugSettings.GetInt( "ModeHeight" );
        if ( storedWidth > 0 && storedHeight > 0 && m_pRenderer->getAdapterModeCount() > 1 )
        {
            const DXGI_MODE_DESC requested = m_pRenderer->getAdapterModeDesc( static_cast<UINT>( n ) );
            if ( static_cast<int>( requested.Width ) != storedWidth ||
                 static_cast<int>( requested.Height ) != storedHeight )
            {
                char message[224]{};
                snprintf( message, sizeof( message ),
                          "Mode request %u left unapplied: it is the boot mode coming back while %dx%d is stored.",
                          static_cast<UINT>( n ), storedWidth, storedHeight );
                // The echo is the normal request of every launch, so it goes to the record channel and the error count
                // keeps meaning faults.
                g_pDebug->printRecord( message );
                return true;
            }
        }
    }
    if ( !m_pRenderer->setCurrentAdapterMode( static_cast<UINT>( n ) ) )
        return false;
    // After the mode is up: a refused index was never this lifetime's boot mode.
    if ( !s_bBootModeSeen )
    {
        s_bBootModeSeen = true;
        s_uiBootModeIndex = static_cast<UINT>( n );
    }
    // Flushes earlier writes. The mode isnt written here: the host records it from the presented frame.
    bool bUnreadable = false;
    const bool bSaved = SettingsHolder::Instance()->SaveSettings( &bUnreadable );
    if ( bUnreadable )
        g_pDebug->printError( "The settings file could not be read, so it was left unchanged and this video mode is in "
                              "effect for this session only." );
    else if ( !bSaved )
        g_pDebug->printError( "Failed to write the settings file; this video mode is in effect for this session only." );
    // Applied, never recorded: the superseded boot mode; the host choice is recorded instead.
    return true;
}

// Returns current adapter mode.
bool CRwD3D1XEngine::GetMode( int& n )
{
    n = 0;
    if ( m_pRenderer == nullptr )
        return false;
    n = static_cast<int>( m_pRenderer->getCurrentAdapterMode() );
    return true;
}


bool CRwD3D1XEngine::Focus( bool )
{
    g_pDebug->printError( "RW Focus is not implemented; the call is accepted." );
    return true;
}

bool CRwD3D1XEngine::Standards( int* fnPtrArray, int )
{
    bool( *pDefstd )( void *, void *, int ) = &mDefStd;
    bool( *pRasterCreate )( void *, void *, int ) = &mRasterCreate;
    bool( *pNativeTextureRead )( void *, void *, int ) = &mNativeTextureRead;
    bool( *pRasterLock )( void *, void *, int ) = &mRasterLock;
    bool( *pRasterUnlock )( void *, void *, int ) = &mRasterUnlock;
    bool( *pClear )( void *, void *, int ) = &mCamClear;
    bool( *pBeginUpdate )( void *, void *, int ) = &mCamBU;
    bool( *pEndUpdate )( void *, void *, int ) = &mCameraEndUpdate;
    bool( *pRasterShowRaster )( void *, void *, int ) = &mRasterShowRaster;
    bool( *pRasterDestroy )( void *, void *, int ) = &mRasterDestroy;

    fnPtrArray[0] = (int)(void*&)pDefstd;
    fnPtrArray[1] = (int)(void*&)pBeginUpdate;//0x7F8F20;//CameraBeginUpdate !!must do!!
    fnPtrArray[2] = 0x7FEE20;//RGBToPixel not used in menu
    fnPtrArray[3] = 0x7FF070;//PixelToRGB not used in menu
    fnPtrArray[4] = (int)(void*&)pRasterCreate;//0x4CCE60;//RasterCreate !!must do!!
    fnPtrArray[5] = (int)(void*&)pRasterDestroy;//0x4CBB00;//RasterDestroy !!must do!!
    fnPtrArray[6] = 0x7FF270;//ImageGetFromRaster not used in menu
    fnPtrArray[7] = (int)(void*&)pDefstd;//0x8001E0;//RasterSetFromImage not used in menu
    fnPtrArray[8] = 0x4CBD40;//TextureSetRaster not used in menu
    fnPtrArray[9] = (int)(void*&)pDefstd;//0x7FFF00;//ImageFindRasterFormat not used in menu
    fnPtrArray[10] = (int)(void*&)pEndUpdate;//0x7F98D0;//CameraEndUpdate !!must do!!
    fnPtrArray[11] = 0x4CB524;//SetRasterContext not used in menu
    fnPtrArray[12] = 0x4CBD50;//RasterSubRaster not used in menu
    fnPtrArray[13] = 0x4CB4C0;//RasterClearRect not used in menu
    fnPtrArray[14] = 0x4CB4E0;//RasterClear not used in menu
    fnPtrArray[15] = (int)(void*&)pRasterLock;//0x4C9F90;//RasterLock !!must do!!
    fnPtrArray[16] = (int)(void*&)pRasterUnlock;//0x4CA290;//RasterUnlock !!must do!!
    fnPtrArray[17] = 0x4CAE40;//RasterRender not used in menu
    fnPtrArray[18] = 0x4CAE80;//RasterRenderScaled not used in menu
    fnPtrArray[19] = 0x4CAE60;//RasterRenderFast not used in menu
    fnPtrArray[20] = (int)(void*&)pRasterShowRaster;//0x7F99B0;//RasterShowRaster !!must do!!
    fnPtrArray[21] = (int)(void*&)pClear;//0x4CB4E0;//CameraClear !!must do!!
    fnPtrArray[22] = (int)(void*&)pDefstd;
    fnPtrArray[23] = 0x4CA4E0;//RasterLockPalette not used in menu
    fnPtrArray[24] = 0x4CA540;//RasterUnlockPalette not used in menu
    fnPtrArray[25] = 0x4CD360;//NativeTextureGetSize not used in menu
    fnPtrArray[26] = (int)(void*&)pNativeTextureRead;//0x4CD820;//NativeTextureRead !!must do!!
    fnPtrArray[27] = 0x4CD4D0;//NativeTextureWrite not used in menu
    fnPtrArray[28] = 0x4CBCB0;//RasterGetMipLevels not used in menu
    return true;
}

// SUB-SYSTEM aka VIDEOCARD FUNCTIONS, handle currently used video adapter

bool CRwD3D1XEngine::GetNumSubSystems( int& n )
{
    n = 0;
    if ( m_pRenderer == nullptr )
        return false;
    n = static_cast<int>( m_pRenderer->getAdapterCount() );
    return n > 0;
}

bool CRwD3D1XEngine::GetSubSystemInfo( RwSubSystemInfo& info, int n )
{
    info.name[0] = '\0';
    if ( m_pRenderer == nullptr || n < 0 || static_cast<UINT>( n ) >= m_pRenderer->getAdapterCount() )
        return false;

    // Checked above, not in the call: getAdapterInfo answers an unknown index with the literal text null.
    strncpy_s( info.name, m_pRenderer->getAdapterInfo( static_cast<UINT>( n ) ), 80 );
    return true;
}

bool CRwD3D1XEngine::GetCurrentSubSystem( int& n )
{
    n = 0;
    if ( m_pRenderer == nullptr )
        return false;
    n = static_cast<int>( m_pRenderer->getCurrentAdapter() );
    return true;
}

bool CRwD3D1XEngine::SetSubSystem( int n )
{
    if ( m_pRenderer == nullptr || n < 0 || static_cast<UINT>( n ) >= m_pRenderer->getAdapterCount() )
        return false;
    m_pRenderer->setCurrentAdapter( static_cast<UINT>( n ) );
    return true;
}

// UNUSED FUNCTIONS, for multisampling and stuff(TODO: make them great again!)

bool CRwD3D1XEngine::GetTexMemSize( int& memSize )
{
    // Reached through the event switch before the device exists, so the renderer is tested. Zero means no size.
    memSize = 0;
    if ( m_pRenderer == nullptr )
        return false;

    memSize = m_pRenderer->getAvaliableTextureMemory();
    return true;
}

bool CRwD3D1XEngine::GetMaxTextureSize( int& texSize )
{
    texSize = 0;
    if ( m_pRenderer == nullptr )
        return false;

    auto featureLevel = m_pRenderer->getFeatureLevel();
    // DX11 has concrete maximum texture dimensions that depends on hardware feature level
    switch ( featureLevel )
    {
    case D3D_FEATURE_LEVEL_9_1:
    case D3D_FEATURE_LEVEL_9_2:
        texSize = 2048;
        break;
    case D3D_FEATURE_LEVEL_9_3:
        texSize = 4096;
        break;
    case D3D_FEATURE_LEVEL_10_0:
    case D3D_FEATURE_LEVEL_10_1:
        texSize = 8192;
        break;
    case D3D_FEATURE_LEVEL_11_0:
    case D3D_FEATURE_LEVEL_11_1:
    case D3D_FEATURE_LEVEL_12_0:
    case D3D_FEATURE_LEVEL_12_1:
        texSize = 16384;
        break;
    default:
        texSize = 0;
        break;
    }

    return true;
}

int  CRwD3D1XEngine::GetMaxMultiSamplingLevels()
{
    // currently no multisampling, will be added later 
    g_pDebug->printError( "RW GetMaxMultiSamplingLevels is not implemented; returning 0." );
    return 0;
}

void CRwD3D1XEngine::SetMultiSamplingLevels( int )
{
    // currently no multisampling, will be added later
    g_pDebug->printError( "RW SetMultiSamplingLevels is not implemented; the call is ignored." );
}

bool CRwD3D1XEngine::BaseEventHandler( int State, int* a2, void* a3, int a4 )
{
    return RwD3DSystem( State, a2, a3, a4 );
}

// RENDERSTATE FUNCTIONS

bool CRwD3D1XEngine::RenderStateSet( RwRenderState rs, UINT data )
{
    switch ( rs )
    {
    case rwRENDERSTATETEXTURERASTER:	// Sets texture raster renderstate, try to avoid using it 
        g_pStateMgr->SetRaster( reinterpret_cast<RwRaster*>( data ) );
        break;
    case rwRENDERSTATETEXTUREADDRESS:
        g_pStateMgr->SetTextureAdressUV( static_cast<RwTextureAddressMode>( (int)data ) );
        break;
    case rwRENDERSTATETEXTUREADDRESSU:
        g_pStateMgr->SetTextureAdressU( static_cast<RwTextureAddressMode>( (int)data ) );
        break;
    case rwRENDERSTATETEXTUREADDRESSV:
        g_pStateMgr->SetTextureAdressV( static_cast<RwTextureAddressMode>( (int)data ) );
        break;
    case rwRENDERSTATETEXTUREPERSPECTIVE:
        break;
    case rwRENDERSTATEZTESTENABLE:
        g_pStateMgr->SetDepthEnable( data != 0 );
        break;
    case rwRENDERSTATESHADEMODE:
        break;
    case rwRENDERSTATEZWRITEENABLE:
        g_pStateMgr->SetZWriteEnable( data != 0 );
        break;
    case rwRENDERSTATETEXTUREFILTER:
        g_pStateMgr->SetTextureFilterMode( static_cast<RwTextureFilterMode>( (int)data ) );
        break;
    case rwRENDERSTATESRCBLEND:
        g_pStateMgr->SetSrcAlphaBlend( static_cast<RwBlendFunction>( (int)data ) );
        break;
    case rwRENDERSTATEDESTBLEND:
        g_pStateMgr->SetDestAlphaBlend( static_cast<RwBlendFunction>( (int)data ) );
        break;
    case rwRENDERSTATEVERTEXALPHAENABLE:
        g_pStateMgr->SetAlphaBlendEnable( data != 0 );
        break;
    case rwRENDERSTATEBORDERCOLOR:
        g_pStateMgr->SetTextureBorderColor( ( *(RwRGBA*)&data ) );
        break;
    case rwRENDERSTATEFOGENABLE:
        break;
    case rwRENDERSTATEFOGCOLOR:
        break;
    case rwRENDERSTATEFOGTYPE:
        break;
    case rwRENDERSTATEFOGDENSITY:
        break;
    case rwRENDERSTATECULLMODE:
        g_pStateMgr->SetCullMode( static_cast<RwCullMode>( data ) );
        break;
    case rwRENDERSTATESTENCILENABLE:
        g_pStateMgr->SetStencilEnable( data != 0 );
        break;
    case rwRENDERSTATESTENCILFAIL:
        g_pStateMgr->SetStencilFail( static_cast<RwStencilOperation>( data ) );
        break;
    case rwRENDERSTATESTENCILZFAIL:
        g_pStateMgr->SetStencilZFail( static_cast<RwStencilOperation>( data ) );
        break;
    case rwRENDERSTATESTENCILPASS:
        g_pStateMgr->SetStencilPass( static_cast<RwStencilOperation>( data ) );
        break;
    case rwRENDERSTATESTENCILFUNCTION:
        g_pStateMgr->SetStencilFunc( static_cast<RwStencilFunction>( data ) );
        break;
    case rwRENDERSTATESTENCILFUNCTIONREF:
        g_pStateMgr->SetStencilFuncRef( (int)data );
        break;
    case rwRENDERSTATESTENCILFUNCTIONMASK:
        g_pStateMgr->SetStencilFuncMask( (int)data );
        break;
    case rwRENDERSTATESTENCILFUNCTIONWRITEMASK:
        g_pStateMgr->SetStencilFuncWriteMask( (int)data );
        break;
    case rwRENDERSTATEALPHATESTFUNCTION:
        g_pStateMgr->SetAlphaTestFunc( (RwAlphaTestFunction)data );
        break;
    case rwRENDERSTATEALPHATESTFUNCTIONREF:
        g_pStateMgr->SetAlphaTestRef( data / 255.0f );
        break;
    default:
        break;
    }
    return true;
}

bool CRwD3D1XEngine::RenderStateGet( RwRenderState rs, UINT& data )
{
    data = 0;
    switch ( rs )
    {
    case rwRENDERSTATETEXTURERASTER:
        data = (UINT)g_pStateMgr->GetRaster();
        break;
    case rwRENDERSTATETEXTUREADDRESS:
        data = (UINT)g_pStateMgr->GetTextureAdressUV();
        break;
    case rwRENDERSTATETEXTUREADDRESSU:
        data = (UINT)g_pStateMgr->GetTextureAdressU();
        break;
    case rwRENDERSTATETEXTUREADDRESSV:
        data = (UINT)g_pStateMgr->GetTextureAdressV();
        break;
    case rwRENDERSTATETEXTUREPERSPECTIVE:
        break;
    case rwRENDERSTATEZTESTENABLE:
        data = g_pStateMgr->GetDepthEnable();
        break;
    case rwRENDERSTATESHADEMODE:
        break;
    case rwRENDERSTATEZWRITEENABLE:
        data = g_pStateMgr->GetZWriteEnable();
        break;
    case rwRENDERSTATETEXTUREFILTER:
        data = (UINT)g_pStateMgr->GetTextureFilterMode();
        break;
    case rwRENDERSTATESRCBLEND:
        data = (UINT)g_pStateMgr->GetSrcAlphaBlend();
        break;
    case rwRENDERSTATEDESTBLEND:
        data = (UINT)g_pStateMgr->GetDestAlphaBlend();
        break;
    case rwRENDERSTATEVERTEXALPHAENABLE:
        data = (UINT)g_pStateMgr->GetAlphaBlendEnable();
        break;
    case rwRENDERSTATEBORDERCOLOR:
        break;
    case rwRENDERSTATEFOGENABLE:
        break;
    case rwRENDERSTATEFOGCOLOR:
        break;
    case rwRENDERSTATEFOGTYPE:
        break;
    case rwRENDERSTATEFOGDENSITY:
        break;
    case rwRENDERSTATECULLMODE:
        data = (UINT)g_pStateMgr->GetCullMode();
        break;
    case rwRENDERSTATESTENCILENABLE:
        break;
    case rwRENDERSTATESTENCILFAIL:
        break;
    case rwRENDERSTATESTENCILZFAIL:
        break;
    case rwRENDERSTATESTENCILPASS:
        break;
    case rwRENDERSTATESTENCILFUNCTION:
        break;
    case rwRENDERSTATESTENCILFUNCTIONREF:
        break;
    case rwRENDERSTATESTENCILFUNCTIONMASK:
        break;
    case rwRENDERSTATESTENCILFUNCTIONWRITEMASK:
        break;
    case rwRENDERSTATEALPHATESTFUNCTION:
        break;
    case rwRENDERSTATEALPHATESTFUNCTIONREF:
        data = g_pStateMgr->GetAlphaTestRef();
        break;
    default:
        break;
    }
    return true;
}

// IM2D PIPELINE FUNCTIONS

bool CRwD3D1XEngine::Im2DRenderPrimitive( RwPrimitiveType primType, RwIm2DVertex *vertices, RwUInt32 numVertices )
{
    m_pIm2DPipe->Draw( primType, vertices, numVertices );
    return true;
}

bool CRwD3D1XEngine::Im2DRenderIndexedPrimitive( RwPrimitiveType primType, RwIm2DVertex *vertices, RwUInt32 numVertices, RwImVertexIndex *indices, RwInt32 numIndices )
{
    // The count is signed here and unsigned in the pipeline, so a negative count would become a
    // buffer size request of several billion indices.
    if ( numIndices < 0 )
        return false;
    m_pIm2DPipe->DrawIndexed( primType, vertices, numVertices, indices, numIndices );
    return true;
}

// RASTER FUNCTIONS

// The size of the buffer a lock hands out for one level: that level's stride times its row count, with a floor of 64
// bytes so textures smaller than 8x8 still get a buffer. RasterLock's allocation and NativeTextureRead's stream reads
// both use this, so the size a read is checked against is the size that was allocated.
static size_t RasterLockBufferSize( const RwRaster *raster )
{
    return max( static_cast<size_t>( raster->stride ) * static_cast<size_t>( raster->height ), 64 );
}

// Whether the texture behind a raster really has the level a lock named. A lock level is used as the destination
// subresource index, and for these textures that index is the mip level itself. The textures created here carry a
// shortened mip chain, so a level a file supplies can name one the texture doesnt have. The ways it can be unusable stay
// apart because the caller treats them differently: a level past the last is the shortened chain doing its job.
enum class eRasterLevelVerdict
{
    Present,
    NoResource,
    NotTwoDimensional,
    PastLastLevel
};

static eRasterLevelVerdict RasterLevelVerdict( ID3D11Resource *resource, UINT level )
{
    if ( resource == nullptr )
        return eRasterLevelVerdict::NoResource;
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType( &dimension );
    // Only a 2D texture is accepted. A volume's subresource spans its depth slices while the update this gates
    // supplies one slice and no depth pitch, so a volume cannot be filled from the lock buffer, and every non-2D
    // resource is refused rather than a single-slice volume being special-cased.
    if ( dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D )
        return eRasterLevelVerdict::NotTwoDimensional;
    D3D11_TEXTURE2D_DESC desc{};
    static_cast<ID3D11Texture2D*>( resource )->GetDesc( &desc );
    // A level count of zero asks for the full chain rather than an empty one, so the count comes from the extent instead:
    // a width by height base holds one level per halving down to one. Reading the zero as an empty chain would drop every
    // upload for the small textures; reading it as unbounded would hand an index past the last level to the update below.
    UINT levelCount = desc.MipLevels;
    if ( levelCount == 0 )
    {
        levelCount = 1;
        for ( UINT extent = max( desc.Width, desc.Height ); extent > 1; extent >>= 1 )
            ++levelCount;
    }
    return level < levelCount ? eRasterLevelVerdict::Present : eRasterLevelVerdict::PastLastLevel;
}

bool CRwD3D1XEngine::RasterCreate( RwRaster *raster, UINT flags )
{
    RwD3D1XRaster* d3dRaster = GetD3D1XRaster( raster );
    // Init renderware raster data
    raster->cType = flags & rwRASTERTYPEMASK;
    raster->cFlags = flags & (RwUInt8)~rwRASTERTYPEMASK;
    raster->cpPixels = nullptr;
    raster->palette = nullptr;

    // Init directx raster data
    d3dRaster->resourse = nullptr;
    d3dRaster->palette = nullptr;
    d3dRaster->alpha = 0;
    d3dRaster->textureFlags = 0;
    d3dRaster->cubeTextureFlags = 0;
    d3dRaster->lockFlags = 0;
    d3dRaster->lockedSurface = 0;
    d3dRaster->format = DXGI_FORMAT_UNKNOWN;

    RwUInt32 rasterPixelFmt = flags & rwRASTERFORMATPIXELFORMATMASK;
    raster->cFormat = static_cast<RwUInt8>( rasterPixelFmt >> 8 );

    int maxTextureSize;
    GetMaxTextureSize( maxTextureSize );

    // If raster size exceeds maximum for current feature level we shouldn't create it.
    if ( raster->width > maxTextureSize || raster->height > maxTextureSize )
        return false;
    // Some rasters don't need to be allocated, skip these
    //if (flags & rwRASTERDONTALLOCATE)
    //	return true;
    CD3D1XEnumParser::ConvertRasterFormat( raster, flags );
    // If somehow after format conversion, raster format is still unknown, and it isn't camera raster we shouldn't create it.
    if ( d3dRaster->format == DXGI_FORMAT_UNKNOWN && raster->cType != rwRASTERTYPECAMERA )
        return false;
    std::string str = "2DTexture";
    constexpr auto tex3d_type = ( rwRASTERTYPECAMERATEXTURE + 1 );
    switch ( raster->cType )
    {
    case rwRASTERTYPENORMAL:
    case rwRASTERTYPETEXTURE:
        d3dRaster->resourse = new CD3D1X2DTexture( raster, (D3D11_BIND_FLAG)0, str, ( flags&rwRASTERFORMATMIPMAP ) != 0, true );
        break;
    case rwRASTERTYPEZBUFFER:
        d3dRaster->resourse = new CD3D1XDepthStencilTexture( raster );
        break;
    case rwRASTERTYPECAMERA:
        d3dRaster->resourse = new CD3D1XBackBufferTexture( raster );
        break;
    case rwRASTERTYPECAMERATEXTURE:
        d3dRaster->resourse = new CD3D1X2DRenderTarget( raster );
        break;
    case tex3d_type:
        d3dRaster->resourse = nullptr; // new CD3D1X3DTexture( raster );
        break;
    default:
        break;
    }
    // If we succes in allocating texture we should add it to texture memory manager to avoid some unresonable memory leaks.
    if ( d3dRaster->resourse )
        CD3D1XTextureMemoryManager::AddNew( d3dRaster->resourse );
    return true;
}

bool CRwD3D1XEngine::RasterDestroy( RwRaster *raster )
{
    auto d3dRaster = GetD3D1XRaster( raster );
    if ( raster&&d3dRaster->resourse )
    {
        CD3D1XTextureMemoryManager::Remove( d3dRaster->resourse );
        d3dRaster->resourse = nullptr;
    }
    return true;
}

// NATIVE TEXTURE FUNCTIONS 

bool CRwD3D1XEngine::NativeTextureRead( RwStream *stream, RwTexture** tex )
{
    _rwNativeTexture textureInfo; RasterFormat rasterInfo;
    unsigned int lengthOut, versionOut; unsigned char savedFormat;
    RwRaster *raster = nullptr;
    RwTexture *texture;

    if ( !RwStreamFindChunk( stream, rwID_STRUCT, &lengthOut, &versionOut ) )
        return false;
    // Currently we read textures differently depending on the renderware version
    // TODO: reduce repeated code, improve to support more formats
    if ( versionOut >= 0x34000 && versionOut <= rwLIBRARYVERSION36003 ) // GTA SA
    {
        if ( RwStreamRead( stream, &textureInfo, sizeof( _rwNativeTexture ) ) != sizeof( _rwNativeTexture ) || textureInfo.platformId != rwID_PCD3D9 ||
             RwStreamRead( stream, &rasterInfo, sizeof( RasterFormat ) ) != sizeof( RasterFormat ) )
        {
            g_pDebug->printError( "Error while reading native texture" );
            return false;
        }

        if ( rasterInfo.compressed )
        {
            if ( rasterInfo.d3dFormat == D3DFORMAT::D3DFMT_DXT5 )
            {
                rasterInfo.rasterFormat = rwRASTERFORMAT8888;
            }

            raster = RwRasterCreate( rasterInfo.width, rasterInfo.height, rasterInfo.depth, rasterInfo.rasterFormat | rasterInfo.rasterType | rwRASTERDONTALLOCATE | ( rasterInfo.numLevels > 1 ? rwRASTERFORMATMIPMAP : 0 ) );
            if ( raster == nullptr )
                return false;
        }
        else
        {
            if ( !rasterInfo.cubeTexture )
            {
                raster = RwRasterCreate( rasterInfo.width, rasterInfo.height, rasterInfo.depth, rasterInfo.rasterFormat | rasterInfo.rasterType | ( rasterInfo.numLevels > 1 ? rwRASTERFORMATMIPMAP : 0 ) );
                if ( raster == nullptr )
                    return false;
            }
            else
            {
                // Raster stays null on this branch, so the operation has to stop here: the format
                // save below reads it.
                g_pDebug->printError( "Cubemap textures is unsupported in this version of RenderHook; the texture read is refused." );
                return false;
            }
        }

        // TODO: Add support for palette formats in GTA SA
        /*
        if (rasterInfo.rasterFormat & rwRASTERFORMATPAL4)
        {
        if (RwStreamRead(stream, RwRasterLockPalette(raster, rwRASTERLOCKWRITE), 128) != 128)
        {
        RwRasterUnlockPalette(raster);
        RwRasterDestroy(raster);
        return false;
        }
        }
        else if (rasterInfo.rasterFormat & rwRASTERFORMATPAL8)
        {
        if (RwStreamRead(stream, RwRasterLockPalette(raster, rwRASTERLOCKWRITE), 1024) != 1024)
        {
        RwRasterUnlockPalette(raster);
        RwRasterDestroy(raster);
        return false;
        }
        }
        RwRasterUnlockPalette(raster);*/

        savedFormat = raster->cFormat;

        for ( int i = 0; i < 1; i++ )
        {
            for ( RwUInt8 j = 0; j < rasterInfo.numLevels; j++ )
            {
                if ( RwStreamRead( stream, &lengthOut, sizeof( RwUInt32 ) ) == sizeof( RwUInt32 ) )
                {
                    void *lockedPixels = RwRasterLock( raster, j, rwRASTERLOCKWRITE );
                    // A refused lock hands back no destination, and the read below would write through it. The length
                    // comes from the file, so it is also compared against the buffer the lock allocated: a longer read
                    // would write past the end of that buffer.
                    if ( lockedPixels != nullptr && lengthOut <= RasterLockBufferSize( raster ) &&
                         RwStreamRead( stream, lockedPixels, lengthOut ) == lengthOut )
                    {
                        RwRasterUnlock( raster );
                        continue;
                    }
                }
                RwRasterUnlock( raster );
                RwRasterDestroy( raster );
                return false;
            }
        }

        raster->cFormat = savedFormat;

        texture = RwTextureCreate( raster );
        if ( !texture )
        {
            RwRasterDestroy( raster );
            return false;
        }
        RwTextureSetFilterModeMacro( texture, textureInfo.filterMode );
        RwTextureSetAddressingUMacro( texture, textureInfo.uAddressing );
        RwTextureSetAddressingVMacro( texture, textureInfo.vAddressing );
        RwTextureSetName( texture, textureInfo.name );
        RwTextureSetMaskName( texture, textureInfo.mask );
        if ( texture->raster )
        {
            auto d3draster = GetD3D1XRaster( texture->raster );
            if ( d3draster&&d3draster->resourse )
            {
                char* texName = textureInfo.name;
                d3draster->resourse->SetDebugName( texName );
            }
        }
        *tex = texture;
    }
    else
    {
        if ( RwStreamRead( stream, &textureInfo, sizeof( _rwNativeTexture ) ) != sizeof( _rwNativeTexture ) || textureInfo.platformId != rwID_PCD3D8 ||
             RwStreamRead( stream, &rasterInfo, sizeof( RasterFormat ) ) != sizeof( RasterFormat ) )
            return false;
        if ( rasterInfo.compression )
        {
            raster = RwRasterCreate( rasterInfo.width, rasterInfo.height, rasterInfo.depth, rasterInfo.rasterFormat | rasterInfo.rasterType | rwRASTERDONTALLOCATE | ( rasterInfo.numLevels > 1 ? rwRASTERFORMATMIPMAP : 0 ) );
            if ( !raster )
                return false;
        }
        else
        {
            raster = RwRasterCreate( rasterInfo.width, rasterInfo.height, rasterInfo.depth, rasterInfo.rasterFormat | rasterInfo.rasterType | ( rasterInfo.numLevels > 1 ? rwRASTERFORMATMIPMAP : 0 ) );
            if ( !raster )
                return false;
        }
        //raster->cFlags ^= rwRASTERDONTALLOCATE;

        // 
        if ( rasterInfo.rasterFormat & rwRASTERFORMATPAL4 )
        {
            g_pDebug->printError( "RW PAL4 raster conversion is not implemented; the raster is left unconverted." );
        }
        else if ( rasterInfo.rasterFormat & rwRASTERFORMATPAL8 )
        {
            /*auto d3draster = GetD3D1XRaster(raster)->resourse;
            if (RwStreamRead(stream, &d3draster->GetPalettePtr()[0], 1024) != 1024)
            {
                RwRasterDestroy(raster);
                return false;
            }*/
        }

        savedFormat = raster->cFormat;

        for ( int i = 0; i < 1; i++ )
        {
            for ( RwUInt8 j = 0; j < rasterInfo.numLevels; j++ )
            {
                if ( RwStreamRead( stream, &lengthOut, sizeof( RwUInt32 ) ) == sizeof( RwUInt32 ) )
                {
                    void *lockedPixels = RwRasterLock( raster, j, rwRASTERLOCKWRITE );
                    // A refused lock hands back no destination, and the read below would write through it. The length
                    // comes from the file, so it is also compared against the buffer the lock allocated: a longer read
                    // would write past the end of that buffer.
                    if ( lockedPixels != nullptr && lengthOut <= RasterLockBufferSize( raster ) &&
                         RwStreamRead( stream, lockedPixels, lengthOut ) == lengthOut )
                    {

                        RwRasterUnlock( raster );
                        continue;
                    }
                }
                RwRasterUnlock( raster );
                RwRasterDestroy( raster );
                return false;
            }
        }

        raster->cFormat = savedFormat;

        texture = RwTextureCreate( raster );
        if ( !texture )
        {
            RwRasterDestroy( raster );
            return false;
        }
        RwTextureSetFilterModeMacro( texture, textureInfo.filterMode );
        RwTextureSetAddressingUMacro( texture, textureInfo.uAddressing );
        RwTextureSetAddressingVMacro( texture, textureInfo.vAddressing );
        RwTextureSetName( texture, textureInfo.name );
        RwTextureSetMaskName( texture, textureInfo.mask );
        *tex = texture;
    }

    return true;
}

bool CRwD3D1XEngine::RasterLock( RwRaster *raster, UINT flags, void** data )
{
    // Every refusal below leaves the caller with no buffer, so the slot is cleared before any of them can be taken
    // rather than only on the paths this function happens to write today.
    *data = nullptr;

    // The level arrives packed above the lock mode, and a shift by the operand width or more is undefined, so the value
    // is held below that width before it is used to scale the raster.
    UINT level = min( flags >> 8, 31u );
    RwD3D1XRaster* d3dRaster = GetD3D1XRaster( raster );

    // If we already had locked this raster we shouldn't continue.
    if ( raster->cpPixels != nullptr )
        return false;

    // A raster can reach here with no resource at all: RasterCreate reports success for the 3D texture type it leaves
    // empty, and for the raster types its switch does not handle. A read lock would hand back the GPU copy of nothing, a
    // write lock a buffer the matching unlock has nowhere to upload. Both are refused below, before the resize.
    if ( d3dRaster->resourse == nullptr )
        return false;

    d3dRaster->lockFlags = static_cast<RwUInt8>( level );

    // Keep original texture size and calculate new texture size by taking square root.
    raster->originalWidth = raster->width;
    raster->originalHeight = raster->height;
    raster->width = max( raster->width >> level, 1 );
    raster->height = max( raster->height >> level, 1 );

    // Calculate stride (bytes per line) for BC1 compression we have 8 byte blocks, for BC2+ 16 byte blocks.
    if ( d3dRaster->format == DXGI_FORMAT_BC1_UNORM )
        raster->stride = ( ( raster->width + 3 ) / 4 ) * 8;
    else if ( d3dRaster->format == DXGI_FORMAT_BC2_UNORM || d3dRaster->format == DXGI_FORMAT_BC3_UNORM )
        raster->stride = ( ( ( raster->width + 3 ) / 4 ) ) * 16;
    else
        raster->stride = ( raster->width * 32 + 7 ) / 8;

    // Lower bound is 64 to avoid textures smaller than 8x8.
    size_t pixelCount = RasterLockBufferSize( raster );
    raster->cpPixels = (RwUInt8*)malloc( pixelCount );
    // A failed allocation leaves the size and stride written above in place, and the matching unlock stops at the
    // null pixel buffer without putting them back. Restore them here so the refused lock leaves the raster as it was.
    if ( raster->cpPixels == nullptr )
    {
        raster->width = raster->originalWidth;
        raster->height = raster->originalHeight;
        raster->stride = 0;
        d3dRaster->lockFlags = 0;
        return false;
    }

    *data = (void*)raster->cpPixels;
    if ( flags&rwRASTERLOCKREAD /*|| d3dRaster->resourse->hasPalette()*/ )
    {
        *data = d3dRaster->resourse->LockToRead();
        // The read lock reports a staging failure by returning no buffer after it has already set its read flag. A lock
        // handing back nothing has to be refused and undone here, or the raster is left holding a buffer it was told not to
        // use and the next unlock takes the read path instead of uploading what the caller wrote.
        if ( *data == nullptr )
        {
            d3dRaster->resourse->ResetLockedToRead();
            *data = nullptr;
            free( raster->cpPixels );
            raster->cpPixels = nullptr;
            raster->stride = 0;
            raster->width = raster->originalWidth;
            raster->height = raster->originalHeight;
            d3dRaster->lockFlags = 0;
            return false;
        }
    }
    return true;
}

bool CRwD3D1XEngine::RasterUnlock( RwRaster *raster )
{
    RwD3D1XRaster* d3dRaster = GetD3D1XRaster( raster );
    if ( raster->cpPixels == nullptr )
        return false;
    // The lock refuses a raster that has no resource, so this slot is empty only when the resource was released while
    // the raster was locked. There is nothing left to upload to then, so the upload is skipped.
    auto d3dtexture = d3dRaster->resourse;
    if ( d3dtexture != nullptr )
    {
        // A read lock is completed whatever level it holds: the staging copy has to be unmapped and copied back, or the
        // next lock finds the texture still locked and fails against it.
        if ( d3dtexture->IsLockedToRead() )
            d3dtexture->UnlockFromRead();
        else
        {
            // A write lock is uploaded to the level it locked, and that level is only a subresource while the texture
            // has it. The textures created here carry a shortened mip chain, so a level past the last one the texture
            // has is left alone instead of being handed to an update that cannot apply to it.
            ID3D11Resource *resource = d3dtexture->GetResource();
            switch ( RasterLevelVerdict( resource, d3dRaster->lockFlags ) )
            {
            case eRasterLevelVerdict::Present:
                m_pRenderer->getContext()->UpdateSubresource( resource, d3dRaster->lockFlags, nullptr, raster->cpPixels, raster->stride, 0 );
                break;
            case eRasterLevelVerdict::NoResource:
                g_pDebug->printError( "Raster unlock upload skipped: the raster holds no texture resource to upload the locked pixels to." );
                break;
            case eRasterLevelVerdict::NotTwoDimensional:
                g_pDebug->printError( "Raster unlock upload skipped: the raster texture is not a 2D texture, so the single slice the lock buffer holds is not known to fill its subresource." );
                break;
            case eRasterLevelVerdict::PastLastLevel:
                // A file supplies the whole mip chain while these textures keep a shortened one, so a level past the
                // last is the engine's own choice rather than a fault. Reporting it would raise an error on every
                // mipmapped texture the game loads and bury the two reports above.
                break;
            }
        }
    }
    else
    {
        // A raster that reaches its unlock with a pixel buffer but without a texture lost that texture while it was
        // locked, which only a destroy or a release during the lock can do. The pixels the caller wrote are discarded
        // here, so the skip is reported rather than left looking like an upload that worked.
        g_pDebug->printError( "Raster unlock upload skipped: the raster no longer holds a texture, so the pixels the lock handed out are discarded." );
    }
    free( raster->cpPixels );
    raster->cpPixels = nullptr;
    raster->stride = 0;
    raster->width = raster->originalWidth;
    raster->height = raster->originalHeight;
    d3dRaster->lockFlags = 0;
    return true;
}

bool CRwD3D1XEngine::CameraClear( RwCamera *camera, RwRGBA *color, RwInt32 flags )
{
    m_pRenderer->Clear( camera, *color, flags );
    return true;
}


bool CRwD3D1XEngine::CameraBeginUpdate( RwCamera *camera )
{
    RwProcessorForceSinglePrecision();
    dgGGlobals = camera;
    // View and projection transform computing
    RwGraphicsMatrix *viewTransformRef = (RwGraphicsMatrix*)&RwD3D9D3D9ViewTransform;
    RwGraphicsMatrix *projTransformRef = (RwGraphicsMatrix*)&RwD3D9D3D9ProjTransform;
    RwMatrix* camMatrix = RwFrameGetLTM( static_cast<RwFrame*>( camera->object.object.parent ) );
    // rw used inverse of camera frame matrix with negative column-vector
    RwMatrixInvert( (RwMatrix*)viewTransformRef, camMatrix );
    viewTransformRef->m[0].x = -viewTransformRef->m[0].x;
    viewTransformRef->m[1].x = -viewTransformRef->m[1].x;
    viewTransformRef->m[2].x = -viewTransformRef->m[2].x;
    viewTransformRef->m[3].x = -viewTransformRef->m[3].x;
    RwV3d* up = RwMatrixGetUp( camMatrix );
    RwV3d* right = RwMatrixGetRight( camMatrix );

    viewTransformRef->m[0].w = 0.0f;
    viewTransformRef->m[1].w = 0.0f;
    viewTransformRef->m[2].w = 0.0f;
    viewTransformRef->m[3].w = 1.0f;

    // construct projection matrix, transforms into clip-space
    projTransformRef->m[0].x = camera->recipViewWindow.x;
    projTransformRef->m[1].y = camera->recipViewWindow.y;

    projTransformRef->m[2].x = ( camera->viewOffset.x ) * camera->recipViewWindow.x;
    projTransformRef->m[2].y = ( camera->viewOffset.y ) * camera->recipViewWindow.y;

    projTransformRef->m[3].x = -( ( camera->viewOffset.x ) * camera->recipViewWindow.x );
    projTransformRef->m[3].y = -( ( camera->viewOffset.y ) * camera->recipViewWindow.y );

    const bool reversedZ = IsReversedZCamera( camera );
    if ( camera->projectionType == rwPARALLEL )
    {
        projTransformRef->m[2].z = 1.0f / ( camera->farPlane - camera->nearPlane );
        projTransformRef->m[2].w = 0;
        projTransformRef->m[3].w = 1.0f;
    }
    else
    {
        projTransformRef->m[2].z = camera->farPlane / ( camera->farPlane - camera->nearPlane );
        projTransformRef->m[2].w = 1.0;
        projTransformRef->m[3].w = 0;
    }
    projTransformRef->m[3].z = -( projTransformRef->m[2].z * camera->nearPlane );
    const RwMatrix unjitteredStdZProj = *reinterpret_cast<const RwMatrix*>( projTransformRef );
    if ( reversedZ )
    {
        // Remap standard [0, 1] depth to [1, 0] (near = 1, far = 0) so float depth retains far-distance precision.
        projTransformRef->m[2].z = projTransformRef->m[2].w - projTransformRef->m[2].z;
        projTransformRef->m[3].z = projTransformRef->m[3].w - projTransformRef->m[3].z;
    }
    g_pStateMgr->SetReversedZ( reversedZ );
    if ( reversedZ && camera == Scene.m_pRwCamera && m_pRenderer != nullptr )
    {
        m_pRenderer->SyncMtaMainCameraTransforms( *reinterpret_cast<const RwMatrix*>( viewTransformRef ),
                                                  unjitteredStdZProj,
                                                  reinterpret_cast<const RwMatrix*>( projTransformRef ) );
    }
    // compute view-projection transform
    RwD3D9ActiveViewProjTransform = nullptr;
    g_pRenderBuffersMgr->UpdateViewProjMatricles( *(RwMatrix*)viewTransformRef, *(RwMatrix*)projTransformRef );

    // resize main framebuffer if adapter mode changed
    bool bResized = false;
    // compare adapter mode dimensions against renderer and camera raster dimensions
    DXGI_MODE_DESC currModeDesc = m_pRenderer->getCurrentAdapterModeDesc();
    if ( currModeDesc.Width == 0 || currModeDesc.Height == 0 )
    {
        // Nothing renders into a zero sized swap chain, and this size goes to the camera and post rasters.
        currModeDesc = m_pRenderer->getDesktopModeDesc();
    }
    // A failed rebuild leaves no raster for the gate below to compare, so the request is held and re-entered.
    const bool bPendingFrameRebuild =
        m_bFrameRasterRebuildPending && camera == Scene.m_pRwCamera && camera->frameBuffer == nullptr;
    // Separate kinds: a raster behind a chain that already presents at the mode shouldn't apply the mode again.
    const bool bChainDisagrees = m_pRenderer->getWidth() != currModeDesc.Width || m_pRenderer->getHeight() != currModeDesc.Height;
    const bool bRasterDisagrees = camera->frameBuffer != nullptr &&
                                  ( static_cast<UINT>( camera->frameBuffer->width ) != m_pRenderer->getWidth() ||
                                    static_cast<UINT>( camera->frameBuffer->height ) != m_pRenderer->getHeight() );
    // Zero size is refused here too: rebuilding at it would swap a working camera raster for one that can never present.
    const bool bRasterOnlyRebuild = !bChainDisagrees && m_pRenderer->getWidth() != 0 && m_pRenderer->getHeight() != 0 &&
                                    ( bPendingFrameRebuild || bRasterDisagrees );
    // The flag describes the game camera, so another camera must neither arm it nor clear what that camera still owns.
    const bool bOwnsRebuildRequest = camera == Scene.m_pRwCamera;
    if ( bPendingFrameRebuild || ( camera->frameBuffer && RwRasterGetType( camera->frameBuffer ) != rwRASTERTYPECAMERATEXTURE ) )
    {
        // The raster has to agree with the chain, not the mode: both are set from each other at device creation, so
        // they match while the raster still holds the size the game opened at. Retries are spaced.
        // The delay alone decides, since the flag can be clear while the chain still disagrees. Only its arming camera spends it.
        if ( m_nFrameRebuildRetryDelay > 0 )
        {
            if ( bOwnsRebuildRequest )
                --m_nFrameRebuildRetryDelay;
        }
        else if ( bRasterOnlyRebuild )
        {
            // Only the raster is behind here. Unbind before the release, or the state manager compares against a view thats gone.
            g_pStateMgr->SetRenderTargets( 0, nullptr, nullptr );
            g_pStateMgr->FlushRenderTargets();
            m_pRenderer->getContext()->Flush();
            if ( camera->frameBuffer )
                RwRasterDestroy( camera->frameBuffer );
            camera->frameBuffer          = nullptr;
            if ( bOwnsRebuildRequest )
                m_bFrameRasterRebuildPending = true;
            // The post chain builds its rasters from the published screen size, and only while the change flag is set,
            // so all of it goes out before the create even when that fails. Skip it and the world reaches this frame stretched.
            const UINT chainWidth  = m_pRenderer->getWidth();
            const UINT chainHeight = m_pRenderer->getHeight();
            g_pStateMgr->SetScreenSize( static_cast<float>( chainWidth ), static_cast<float>( chainHeight ) );
            RsGlobal.maximumWidth  = static_cast<RwInt32>( chainWidth );
            RsGlobal.maximumHeight = static_cast<RwInt32>( chainHeight );
            if ( camera->zBuffer )
            {
                camera->zBuffer->width  = static_cast<RwInt32>( chainWidth );
                camera->zBuffer->height = static_cast<RwInt32>( chainHeight );
                m_pRastersToReload.push_back( camera->zBuffer );
                // The depth surface is reallocated from that request, so its first use is cleared.
                bResized = true;
            }
            // Set with the queue push above rather than conditionally, because this flag is what drains that queue.
            m_bScreenSizeChanged = true;
            camera->frameBuffer = RwRasterCreate( static_cast<RwInt32>( chainWidth ), static_cast<RwInt32>( chainHeight ), 32,
                                                  rwRASTERDONTALLOCATE | rwRASTERTYPECAMERA );
            if ( camera->frameBuffer != nullptr )
            {
                if ( bOwnsRebuildRequest )
                    m_bFrameRasterRebuildPending = false;
            }
            else
            {
                g_pDebug->printError( "The camera raster could not be rebuilt at the size the swap chain already presents at." );
                m_nFrameRebuildRetryDelay = 60;
            }
        }
        else if ( currModeDesc.Width != 0 && currModeDesc.Height != 0 &&
             ( bPendingFrameRebuild || bChainDisagrees || bRasterDisagrees ) )
        {
            auto swapChain = m_pRenderer->getSwapChain();
            if ( swapChain == nullptr )
            {
                // No chain means the device was never completed: nothing below runs, so no freed view is left bound.
                static bool s_bChainMissingReported = false;
                if ( !s_bChainMissingReported )
                {
                    s_bChainMissingReported = true;
                    g_pDebug->printError( "The swap chain is missing at the resize gate, so the resize was skipped." );
                }
                return false;
            }
            // ResizeBuffers refuses while any view lives, and the merger still binds this one, so unbind and flush first.
            g_pStateMgr->SetRenderTargets( 0, nullptr, nullptr );
            g_pStateMgr->FlushRenderTargets();
            m_pRenderer->getContext()->Flush();
            if ( camera->frameBuffer )
                RwRasterDestroy( camera->frameBuffer );
            camera->frameBuffer          = nullptr;
            if ( bOwnsRebuildRequest )
                m_bFrameRasterRebuildPending = true;
            // ResizeTarget moves the window itself and can fail on its own account, so its result is folded into the resize.
            const HRESULT targetResult = swapChain->ResizeTarget( &currModeDesc );
            const bool bTargetStepFailed = FAILED( targetResult );
            const HRESULT resizeResult =
                bTargetStepFailed ? targetResult
                                  : swapChain->ResizeBuffers( 1, currModeDesc.Width, currModeDesc.Height, currModeDesc.Format, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH );
            if ( SUCCEEDED( resizeResult ) )
            {
                m_pRenderer->setSize( currModeDesc.Width, currModeDesc.Height );
                g_pStateMgr->SetScreenSize( static_cast<float>( currModeDesc.Width ), static_cast<float>( currModeDesc.Height ) );
                if ( camera->zBuffer )
                {
                    camera->zBuffer->width  = currModeDesc.Width;
                    camera->zBuffer->height = currModeDesc.Height;
                    m_pRastersToReload.push_back( camera->zBuffer );
                }
                RsGlobal.maximumWidth  = currModeDesc.Width;
                RsGlobal.maximumHeight = currModeDesc.Height;
#ifdef USE_ANTTWEAKBAR
                // The frame gate is published by a Start whether or not TwInit succeeded, so it doesnt answer whether the
                // library is up. A window size goes under the settings holder's record.
                if ( SettingsHolder::Instance()->IsGUILibraryAvailable() )
                    TwWindowSize( currModeDesc.Width, currModeDesc.Height );
#endif
                camera->frameBuffer = RwRasterCreate( currModeDesc.Width, currModeDesc.Height, 32, rwRASTERDONTALLOCATE | rwRASTERTYPECAMERA );
                // A null here is no frame at all, not a smaller one, so the request stays pending rather than being dropped.
                if ( camera->frameBuffer != nullptr )
                {
                    if ( bOwnsRebuildRequest )
                        m_bFrameRasterRebuildPending = false;
                }
                else
                    g_pDebug->printError( "The camera raster could not be created at the size the swap chain was resized to." );
                m_bScreenSizeChanged = true;
                bResized             = true;

                if ( gDebugSettings.GetToggleField( "Windowed" ) )
                {
                    SetWindowLongPtr( m_pRenderer->getHWND(), GWL_STYLE, WS_POPUP | WS_VISIBLE );
                    SetWindowLongPtr( m_pRenderer->getHWND(), GWL_EXSTYLE, 0 );
                }
                if ( !SetWindowPos( m_pRenderer->getHWND(), nullptr, 0, 0, currModeDesc.Width, currModeDesc.Height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED ) )
                {
                    // A stale window is the same stretching, and the gate wont re-enter once the sizes agree, so this is reported.
                    g_pDebug->printError( "The window could not be resized to the size the swap chain was resized to; the client area and the chain now disagree." );
                }
            }
            else
            {
                // The raster was released to attempt the resize, so it is rebuilt from the chain's own description, and
                // the target mode is put back because that step can succeed while this fails.
                DXGI_SWAP_CHAIN_DESC chainDesc{};
                const bool bDescribed = SUCCEEDED( swapChain->GetDesc( &chainDesc ) );
                UINT chainWidth  = m_pRenderer->getWidth();
                UINT chainHeight = m_pRenderer->getHeight();
                if ( bDescribed )
                {
                    chainWidth  = chainDesc.BufferDesc.Width;
                    chainHeight = chainDesc.BufferDesc.Height;
                    // Puts the display back even if the forward step failed, since thats the driver's to guarantee. No report then, once per episode.
                    const HRESULT hrRestoreTarget = swapChain->ResizeTarget( &chainDesc.BufferDesc );
                    static bool s_bTargetRestoreReported = false;
                    if ( SUCCEEDED( hrRestoreTarget ) )
                    {
                        s_bTargetRestoreReported = false;
                    }
                    else if ( !bTargetStepFailed && !s_bTargetRestoreReported )
                    {
                        s_bTargetRestoreReported = true;
                        g_pDebug->printError( "The window could not be returned to the mode the chain is still presenting at after a refused resize." );
                    }
                }
                if ( chainWidth != 0 && chainHeight != 0 )
                {
                    camera->frameBuffer = RwRasterCreate( static_cast<RwInt32>( chainWidth ), static_cast<RwInt32>( chainHeight ), 32, rwRASTERDONTALLOCATE | rwRASTERTYPECAMERA );
                    // Nothing is left to rebuild from if this fails, so the request stays pending for a spaced retry.
                    if ( camera->frameBuffer != nullptr )
                    {
                        if ( bOwnsRebuildRequest )
                            m_bFrameRasterRebuildPending = false;
                    }
                    else
                        g_pDebug->printError( "The camera raster could not be rebuilt at the size the chain still holds after a refused resize." );
                }
                // Counted per refusal, not per frame: the first sighting of each size and result is reported and a
                // recent repeat stays silent, so a budget of 8 exhausts distinct refusals rather than repeats.
                const long long refusalKey[3] = { static_cast<long long>( currModeDesc.Width ),
                                                  static_cast<long long>( currModeDesc.Height ),
                                                  static_cast<long long>( resizeResult ) };
                static long long s_recentRefusals[8][3] = {};
                static int s_nRefusalsSeen = 0;
                const int refusalsHeld = s_nRefusalsSeen < 8 ? s_nRefusalsSeen : 8;
                bool bRefusalReported = false;
                for ( int i = 0; i < refusalsHeld && !bRefusalReported; i++ )
                    bRefusalReported = s_recentRefusals[i][0] == refusalKey[0] && s_recentRefusals[i][1] == refusalKey[1] &&
                                       s_recentRefusals[i][2] == refusalKey[2];
                if ( !bRefusalReported )
                {
                    // Oldest entry is displaced, so a refusal returning after 7 others is reported again.
                    const int slot = s_nRefusalsSeen % 8;
                    ++s_nRefusalsSeen;
                    for ( int i = 0; i < 3; i++ )
                        s_recentRefusals[slot][i] = refusalKey[i];
                    // Stack buffer instead of concatenations, and the string printError builds is made inside its own guard.
                    char report[224]{};
                    snprintf( report, sizeof( report ),
                              "%s to %ux%u (HRESULT %lld); the frame stays at the chain's own size and the resize is retried after a short delay.",
                              bTargetStepFailed ? "ResizeTarget refused the window resize" : "Swap chain refused a resize",
                              currModeDesc.Width, currModeDesc.Height, static_cast<long long>( resizeResult ) );
                    g_pDebug->printError( report );
                }
            }
            // Whatever failed here repeats if retried at once, so the next attempt waits instead of running every frame.
            // Tests the state the attempt left behind: a refusal that rebuilt from the chain size clears the flag.
            if ( ( bOwnsRebuildRequest && m_bFrameRasterRebuildPending ) ||
                 m_pRenderer->getWidth() != currModeDesc.Width || m_pRenderer->getHeight() != currModeDesc.Height )
                m_nFrameRebuildRetryDelay = 60;
        }
        if ( m_bScreenSizeChanged )
            ReloadTextures();
    }
    if ( m_bFrameRasterRebuildPending && Scene.m_pRwCamera != nullptr && Scene.m_pRwCamera->frameBuffer == nullptr )
    {
        // The camera is not begun over a pointer that names nothing. The test is on the game camera, not the flag,
        // because the mirror pass renders through that camera with its own buffer, so a refusal there would answer
        // a call whose end still arrives. Skipping BeginUpdate doesnt stop the draw, and the freed view is unbound here.
        g_pStateMgr->SetRenderTargets( 0, nullptr, nullptr );
        g_pStateMgr->FlushRenderTargets();
        return false;
    }
    if ( camera->frameBuffer && camera->frameBuffer->cType == rwRASTERTYPECAMERATEXTURE )
    {
        //RwD3D1XRaster* d3dRaster = GetD3D1XRaster(camera->frameBuffer);
        //d3dRaster->resourse->BeginRendering();
    }

    m_pRenderer->BeginUpdate( camera );
    if ( bResized && camera->zBuffer )
    {
        RwRGBA clearCol = { 0, 0, 0, 255 };
        m_pRenderer->Clear( camera, clearCol, rwCAMERACLEARZ | rwCAMERACLEARSTENCIL );
    }
    return true;
}

bool CRwD3D1XEngine::CameraEndUpdate( RwCamera *camera )
{
    RwD3D1XRaster* d3dRaster = GetD3D1XRaster( camera->frameBuffer );
    if ( camera->frameBuffer && camera->frameBuffer->cType == rwRASTERTYPECAMERATEXTURE )
        //d3dRaster->resourse->EndRendering();
        m_pRenderer->EndUpdate( camera );
    dgGGlobals = nullptr;
    g_pStateMgr->SetReversedZ( false );
    return true;
}

bool CRwD3D1XEngine::IsReversedZCamera( RwCamera *camera )
{
    // Restrict reversed Z to the main scene camera so shadow maps and auxiliary passes keep standard depth comparisons.
    return camera != nullptr && camera == Scene.m_pRwCamera;
}

bool CRwD3D1XEngine::RasterShowRaster( RwRaster *raster, UINT flags )
{
    m_pRenderer->Present( flags & 1 );
    return true;
}

void destroyNotify( RwResEntry * resEntry )
{
    RxD3D9ResEntryHeader resEntryHeader = static_cast<RxInstanceData*>( resEntry )->header;
    if ( resEntryHeader.indexBuffer )
    {
        CD3D1XIndexBuffer* buffptr = static_cast<CD3D1XIndexBuffer*>( resEntryHeader.indexBuffer );
        delete buffptr;
        resEntryHeader.indexBuffer = nullptr;
    }
    if ( resEntryHeader.vertexStream[0].vertexBuffer )
    {
        CD3D1XVertexBuffer* buffptr = static_cast<CD3D1XVertexBuffer*>( resEntryHeader.vertexStream[0].vertexBuffer );
        CD3D1XVertexBufferManager::Remove( buffptr );
        resEntryHeader.vertexStream[0].vertexBuffer = nullptr;
    }
    if ( resEntryHeader.vertexDeclaration )
    {
        //((ID3D11Buffer*)(resEntryHeader.vertexDeclaration))->Release();
        resEntryHeader.vertexDeclaration = nullptr;
    }
}

void destroyNotifySkin( RwResEntry * resEntry )
{
    RxD3D9ResEntryHeader resEntryHeader = ( (RxInstanceData*)resEntry )->header;
    if ( resEntryHeader.indexBuffer )
    {
        CD3D1XIndexBuffer* buffptr = static_cast<CD3D1XIndexBuffer*>( resEntryHeader.indexBuffer );
        delete buffptr;
        resEntryHeader.indexBuffer = nullptr;
    }
    if ( resEntryHeader.vertexStream[0].vertexBuffer )
    {
        CD3D1XVertexBuffer* buffptr = static_cast<CD3D1XVertexBuffer*>( resEntryHeader.vertexStream[0].vertexBuffer );
        CD3D1XVertexBufferManager::Remove( buffptr );
        resEntryHeader.vertexStream[0].vertexBuffer = nullptr;
    }
    if ( resEntryHeader.vertexDeclaration )
    {
        //((ID3D11Buffer*)(resEntryHeader.vertexDeclaration))->Release();
        resEntryHeader.vertexDeclaration = nullptr;
    }
}

int SortTriangles( const void* a, const void* b )
{
    return rwD3D9SortTriangles( a, b );
}

bool CRwD3D1XEngine::AtomicAllInOneNode( RxPipelineNode *self, const RxPipelineNodeParam *params )
{
    RpAtomic* atomic = (RpAtomic*)params->dataParam;
    RpGeometry* geom = atomic->geometry;
    RxInstanceData* entryData = nullptr;
    RxD3D9Pipelines* callbacks = (RxD3D9Pipelines*)self->privateData;


    if ( geom->numVertices <= 0 )
        return true;

    RpD3DMeshHeader* mesh = (RpD3DMeshHeader*)geom->mesh;
    if ( mesh->numMeshes <= 0 )
        return true;

    RwUInt32 flags = geom->flags;
    if ( ( flags & rpGEOMETRYNATIVEFLAGSMASK ) != rpGEOMETRYNATIVE )
    {
        // If geometry has morph target we use it's resource entry, otherwise atomic one
        if ( geom->numMorphTargets == 1 )
            entryData = (RxInstanceData*)geom->repEntry;
        else
            entryData = (RxInstanceData*)atomic->repEntry;

        if ( entryData )
        {
            if ( entryData->header.serialNumber != mesh->serialNum )
            {
                _RwResourcesFreeResEntry( entryData );
                entryData = nullptr;
            }
        }
        if ( entryData )
        {
            if ( geom->lockedSinceLastInst ||
                 geom->numMorphTargets != 1 )
            {
                auto reinstance = callbacks->reinstance;
                if ( reinstance && !reinstance( atomic, entryData, callbacks->instance ) )
                {
                    _RwResourcesFreeResEntry( entryData );
                    return false;
                }
                atomic->interpolator.flags &= ~rpINTERPOLATORDIRTYINSTANCE;
                geom->lockedSinceLastInst = 0;
            }
            //_RwResourcesUseResEntry(entryData);
            if ( entryData->link.next )
            {
                rwLinkListRemoveLLLink( &entryData->link );
                const RwModuleInfo ResModule = RpResModule;
                UINT engineOffset = reinterpret_cast<UINT>( *static_cast<RwGlobals**>( RwEngineInstance ) );
                auto globalPtr = reinterpret_cast<rwResourcesGlobals*>( engineOffset + ResModule.globalsOffset );
                rwLinkListAddLLLink( globalPtr->res.usedEntries, &entryData->link );
            }
        }
        else
        {
            if ( geom->numMorphTargets == 1 )
                entryData = m_D3DInstance( atomic, geom, 1, &geom->repEntry, mesh, callbacks->instance, ( rpGEOMETRYNATIVEINSTANCE & flags ) != 0 );
            else
                entryData = m_D3DInstance( atomic, atomic, 1, &atomic->repEntry, mesh, callbacks->instance, ( rpGEOMETRYNATIVEINSTANCE & flags ) != 0 );
            if ( entryData == nullptr )
                return false;
            geom->lockedSinceLastInst = 0;
        }
    }
    else
        entryData = static_cast<RxInstanceData*>( geom->repEntry );

    if ( flags & rpGEOMETRYNATIVEINSTANCE )
        return true;
    {
        auto ltm = RwFrameGetLTM( static_cast<RwFrame*>( atomic->object.object.parent ) );
        g_pRenderBuffersMgr->UpdateWorldMatrix( ltm );
        g_pRenderBuffersMgr->SetMatrixBuffer();
        if ( callbacks->render )
            callbacks->render( entryData, atomic, rpATOMIC, geom->flags );
    }

    return true;
}

void CRwD3D1XEngine::DefaultRenderCallback( RwResEntry *repEntry, void *object, RwUInt8 type, RwUInt32 flags )
{
    m_pDefaultPipe->Render( repEntry, object, type, flags );
}

RwBool CRwD3D1XEngine::DefaultInstanceCallback( void *object, RxD3D9ResEntryHeader *resEntryHeader, RwBool reinstance )
{
    return m_pDefaultPipe->Instance( object, resEntryHeader, reinstance );
}

RwBool CRwD3D1XEngine::Im3DSubmitNode()
{
    rwIm3DPool* pool = rwD3D9ImmPool;
    if ( pool == nullptr )
        return true;
    if ( pool->stash.flags&rwIM3D_ALLOPAQUE )
        g_pStateMgr->SetAlphaBlendEnable( false );
    else
        g_pStateMgr->SetAlphaBlendEnable( true );
    g_pRenderBuffersMgr->UpdateWorldMatrix( pool->stash.ltm );
    g_pRenderBuffersMgr->SetMatrixBuffer();
    return m_pIm3DPipe->SubmitNode();
}


RxInstanceData * CRwD3D1XEngine::m_D3DInstance( void * object, void * owner,
                                                RwUInt8 type, RwResEntry ** resEntryPointer, RpD3DMeshHeader * mesh, RxD3D9AllInOneInstanceCallBack instanceCallback, int allocateNative )
{
    // used decompiler output as base and
    // now https://github.com/GTAmodding/rw37/blob/f3fb1bb4b5dfbb65e9ba60746aebaf4cb0c7708e/src/world/pipe/p2/d3d9/D3D9pipe.c as reference
    bool	convertToTriList = false,
        createIndexBuffer = false;
    RxInstanceData *entry;
    RpAtomic* atomic = (RpAtomic*)object;
    auto size = sizeof( RxD3D9InstanceData ) * mesh->numMeshes + sizeof( RxD3D9ResEntryHeader );

    if ( allocateNative )
    {
        entry = (RxInstanceData*)_RwMalloc( sizeof( RwResEntry ) + size,
                                            rwMEMHINTDUR_EVENT | rwID_WORLDPIPEMODULE );
        *resEntryPointer = entry;
        entry->link.next = nullptr;
        entry->link.prev = nullptr;
        entry->size = size;
        entry->owner = nullptr;
        entry->ownerRef = nullptr;
        entry->destroyNotify = destroyNotify;
    }
    else
        entry = (RxInstanceData*)_RwResourcesAllocateResEntry( owner, resEntryPointer, size, destroyNotify );

    memset( &entry->header, 0, size );
    entry->header.serialNumber = mesh->serialNum;
    entry->header.numMeshes = mesh->numMeshes;
    // totalNumIndex is the index count and indexBuffer the buffer built from it; the tristrip conversion can clamp the count, so a null buffer implies a zero count.
    entry->header.indexBuffer = nullptr;
    entry->header.totalNumIndex = 0;

    auto primType = mesh->flags & rpMESHHEADERPRIMMASK;

    if ( ( mesh->flags & rpMESHHEADERUNINDEXED ) == 0 )
    {

        for ( auto i = 0; i < mesh->numMeshes; i++ )
            entry->header.totalNumIndex += GetMeshesData( mesh )[i].numIndices;

        if ( entry->header.totalNumIndex > 0 )
        {
            createIndexBuffer = true;
            if ( primType == rpMESHHEADERTRISTRIP )
            {
                RwUInt32 numTriangles = 0xffffffff / 3;
                if ( type == (RwUInt8)rwSECTORATOMIC )
                {
                    RpWorldSector *sector = (RpWorldSector *)object;
                    numTriangles = sector->numTriangles;
                }
                else if ( type == rpATOMIC )
                {
                    numTriangles = atomic->geometry->numTriangles;
                }
                // renderware converts inefficient tristrips to trilists to reduce primitive count
                if ( entry->header.totalNumIndex > numTriangles * 3 )
                {
                    convertToTriList = true;
                    entry->header.totalNumIndex = 3 * numTriangles;
                }
            }
        }
    }

    if ( convertToTriList )
        entry->header.primType = rwPRIMTYPETRILIST;
    else
        entry->header.primType = (RwPrimitiveType)CD3D1XEnumParser::ConvertPrimTopology( (RpMeshHeaderFlags)primType );

    /* Initialize the vertex buffers pointers */
    for ( int n = 0; n < RWD3D9_MAX_VERTEX_STREAMS; n++ )
    {
        entry->header.vertexStream[n].vertexBuffer = nullptr;
        entry->header.vertexStream[n].offset = 0;
        entry->header.vertexStream[n].stride = 0;
        entry->header.vertexStream[n].geometryFlags = false;
        entry->header.vertexStream[n].managed = false;
        entry->header.vertexStream[n].dynamicLock = false;
    }

    entry->header.vertexDeclaration = nullptr;

    std::vector<RxVertexIndex> indexBufferData( entry->header.totalNumIndex * 3 );

    unsigned int firstVert = 0;
    unsigned int startIndex = 0;

    //	Load index buffer data.
    if ( mesh->numMeshes > 0 )
    {
        RxD3D9InstanceData* meshData = nullptr;
        unsigned int currentIndexOffset = 0;
        for ( unsigned int i = 0; i < mesh->numMeshes; i++ )
        {
            meshData = &GetModelsData( entry )[i];
            auto meshData2 = GetMeshesData( mesh )[i];
            RwUInt32	minVert = 0, numVert = 0;
            if ( mesh->flags & rpMESHHEADERPOINTLIST )
            {
                numVert = meshData2.numIndices;
                minVert = currentIndexOffset;
            }
            else if ( meshData2.numIndices > 0 )
            {
                minVert = UINT_MAX;
                UINT maxIndex = 0;
                for ( unsigned int j = 0; j < meshData2.numIndices; j++ )
                {
                    minVert = min( minVert, meshData2.indices[j] );
                    maxIndex = max( maxIndex, meshData2.indices[j] );
                }
                numVert = maxIndex - minVert + 1;
            }

            meshData->numVertices = numVert;
            meshData->minVert = minVert;
            meshData->material = meshData2.material;
            meshData->vertexShader = nullptr;
            meshData->vertexAlpha = false;

            if ( currentIndexOffset > indexBufferData.size() )
            {
                meshData->numIndex = 0;
                meshData->startIndex = 0;
            }
            else
            {
                meshData->numIndex = meshData2.numIndices;
                meshData->startIndex = currentIndexOffset;
                if ( convertToTriList )
                {
                    meshData->numIndex = rwD3D9ConvertToTriList( &indexBufferData[currentIndexOffset], meshData2.indices, meshData2.numIndices, meshData->minVert );
                }
                else if ( meshData->minVert > 0 )
                {
                    for ( size_t j = 0; j < meshData2.numIndices; j++ )
                        indexBufferData[currentIndexOffset + j] = meshData2.indices[j] - meshData->minVert;
                }
                else
                    memcpy( &indexBufferData[currentIndexOffset], meshData2.indices, meshData2.numIndices * sizeof( RxVertexIndex ) );
                if ( entry->header.primType == rwPRIMTYPETRILIST )
                    qsort( &indexBufferData[currentIndexOffset], meshData->numIndex / 3, 6u, SortTriangles );
                currentIndexOffset += static_cast<size_t>( meshData->numIndex );

            }
            switch ( entry->header.primType )
            {
            case rwPRIMTYPEPOLYLINE:
                meshData->numPrimitives = meshData2.numIndices >> 1;// numPrimitives
                break;
            case rwPRIMTYPETRILIST:
                meshData->numPrimitives = meshData2.numIndices - 1;// numPrimitives
                break;
            case rwPRIMTYPETRISTRIP:
                meshData->numPrimitives = meshData2.numIndices / 3;// numPrimitives
                break;
            case rwPRIMTYPETRIFAN:
            case rwPRIMTYPEPOINTLIST:
                meshData->numPrimitives = meshData2.numIndices - 2;// numPrimitives
                break;
            default:
                meshData->numPrimitives = 0;          // numPrimitives
                break;
            }
            meshData->baseIndex = 0;
        }
    }

    if ( createIndexBuffer )
    {
        D3D11_SUBRESOURCE_DATA	InitData = {};
        InitData.pSysMem = indexBufferData.data();
        entry->header.indexBuffer = new CD3D1XIndexBuffer( (unsigned int)indexBufferData.size(), &InitData );
    }
    else
        entry->header.indexBuffer = nullptr;

    if ( instanceCallback != nullptr )
    {
        if ( !instanceCallback( object, &entry->header, 0 ) )
        {
            if ( allocateNative )
                _RwFree( entry );
            else
                _RwResourcesFreeResEntry( entry );
            return nullptr;
        }
    }
    return entry;
}

RxInstanceData * CRwD3D1XEngine::m_D3DSkinInstance( void * object, void * instanceObject, RwResEntry ** repEntry, RpD3DMeshHeader * mesh )
{
    bool	convertToTriList = false,
        createIndexBuffer = false;
    RxInstanceData *entry;
    RpAtomic* atomic = (RpAtomic*)object;
    size_t size = sizeof( RxD3D9InstanceData ) * mesh->numMeshes + sizeof( RxD3D9ResEntryHeader );
    entry = (RxInstanceData*)_RwResourcesAllocateResEntry( instanceObject, repEntry, size, destroyNotifySkin );

    memset( &entry->header, 0, size );
    entry->header.serialNumber = mesh->serialNum;
    entry->header.numMeshes = mesh->numMeshes;
    entry->header.indexBuffer = 0;
    entry->header.totalNumIndex = 0;
    for ( auto i = 0; i < mesh->numMeshes; i++ )
        entry->header.totalNumIndex += GetMeshesData( mesh )[i].numIndices;
    if ( entry->header.totalNumIndex > 0 )
        createIndexBuffer = true;
    if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERTRISTRIP && atomic->geometry->numTriangles * 3 > 0 )
    {
        convertToTriList = true;
        entry->header.totalNumIndex = atomic->geometry->numTriangles * 3;
    }
    if ( convertToTriList )
        entry->header.primType = rwPRIMTYPETRILIST;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERTRISTRIP )
        entry->header.primType = rwPRIMTYPETRISTRIP;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERTRIFAN )
        entry->header.primType = rwPRIMTYPETRIFAN;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERLINELIST )
        entry->header.primType = rwPRIMTYPELINELIST;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERPOLYLINE )
        entry->header.primType = rwPRIMTYPEPOLYLINE;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == rpMESHHEADERPOINTLIST )
        entry->header.primType = rwPRIMTYPEPOINTLIST;
    else if ( ( mesh->flags & rpMESHHEADERPRIMMASK ) == 0 )
        entry->header.primType = rwPRIMTYPETRILIST;

    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.ByteWidth = entry->header.totalNumIndex * sizeof( RxVertexIndex );
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;

    std::vector<RxVertexIndex> indexBufferData( entry->header.totalNumIndex );
    //	Load index buffer data.
    if ( mesh->numMeshes > 0 )
    {
        RxD3D9InstanceData* meshData = nullptr;
        size_t currentIndexOffset = 0;
        for ( size_t i = 0; i < mesh->numMeshes; i++ )
        {
            meshData = &GetModelsData( entry )[i];
            auto meshData2 = GetMeshesData( mesh )[i];
            RwUInt32	minVert = 0,
                numVert = 0;
            if ( mesh->flags & rpMESHHEADERPOINTLIST )
            {
                numVert = meshData2.numIndices;
                minVert = static_cast<UINT>( currentIndexOffset );
            }
            else if ( meshData2.numIndices > 0 )
            {
                minVert = UINT_MAX;
                UINT maxIndex = 0;
                for ( size_t j = 0; j < static_cast<size_t>( meshData2.numIndices ); j++ )
                {
                    minVert = min( minVert, meshData2.indices[j] );
                    maxIndex = max( maxIndex, meshData2.indices[j] );
                }
                numVert = maxIndex - minVert + 1;
            }
            meshData->numVertices = numVert;
            meshData->minVert = minVert;
            meshData->vertexShader = nullptr;
            meshData->material = meshData2.material;
            meshData->vertexAlpha = false;
            if ( &indexBufferData[currentIndexOffset] == nullptr )
            {
                meshData->numIndex = 0;
                meshData->startIndex = 0;
            }
            else
            {
                meshData->numIndex = meshData2.numIndices;
                meshData->startIndex = static_cast<RwUInt32>( currentIndexOffset );
                if ( convertToTriList )
                {
                    meshData->numIndex = rwD3D9ConvertToTriList( &indexBufferData[currentIndexOffset], meshData2.indices, meshData2.numIndices, meshData->minVert );
                }
                else if ( meshData->minVert > 0 )
                {
                    for ( size_t j = 0; j < static_cast<size_t>( meshData2.numIndices ); j++ )
                        indexBufferData[currentIndexOffset + j] = meshData2.indices[j] - static_cast<RwUInt16>( meshData->minVert );
                }
                else
                    memcpy( &indexBufferData[currentIndexOffset], meshData2.indices, static_cast<size_t>( meshData2.numIndices ) * sizeof( RxVertexIndex ) );
                if ( entry->header.primType == rwPRIMTYPETRILIST )
                    qsort( &indexBufferData[currentIndexOffset], meshData->numIndex / 3, 6u, SortTriangles );
                currentIndexOffset += static_cast<size_t>( meshData->numIndex );

            }
            switch ( entry->header.primType )
            {
            case rwPRIMTYPEPOLYLINE:
                meshData->numPrimitives = meshData2.numIndices >> 1;// numPrimitives
                break;
            case rwPRIMTYPETRILIST:
                meshData->numPrimitives = meshData2.numIndices - 1;// numPrimitives
                break;
            case rwPRIMTYPETRISTRIP:
                meshData->numPrimitives = meshData2.numIndices / 3;// numPrimitives
                break;
            case rwPRIMTYPETRIFAN:
            case rwPRIMTYPEPOINTLIST:
                meshData->numPrimitives = meshData2.numIndices - 2;// numPrimitives
                break;
            default:
                meshData->numPrimitives = 0;          // numPrimitives
                break;
            }
            meshData->baseIndex = 0;
        }
    }

    if ( createIndexBuffer )
    {
        D3D11_SUBRESOURCE_DATA	InitData = {};
        InitData.pSysMem = indexBufferData.data();
        entry->header.indexBuffer = new CD3D1XIndexBuffer( (unsigned int)indexBufferData.size(), &InitData );
    }
    RpHAnimHierarchy* atomicHier = AtomicGetHAnimHier( atomic );
    RpSkin* geomSkin = GeometryGetSkin( atomic->geometry );
    if ( geomSkin )
    {
        if ( geomSkin->meshBoneRLECount )
            geomSkin->boneCount = geomSkin->boneLimit;
        else
            geomSkin->boneCount = geomSkin->numBoneIds;
        if ( atomicHier )
            geomSkin->useVS = true;
        else
            geomSkin->useVS = false;
    }
    entry->header.totalNumVertex = atomic->geometry->numVertices;
    if ( m_pSkinPipe->Instance( atomic, &entry->header, false ) )
        return entry;
    return nullptr;
}

void CRwD3D1XEngine::SetTexture( RwTexture * tex, int Stage )
{
    if ( tex == nullptr )
    {
        if ( Stage == 0 )
            g_pStateMgr->SetRaster( nullptr );
        else
            g_pStateMgr->SetRaster( nullptr, Stage );
        return;
    }
    if ( Stage == 0 )
    {
        const RwInt8 anisotropicDegree = RpAnisotTextureGetMaxAnisotropy( tex );
        // A degree above 1 means the texture asked for anisotropic sampling, which outranks the mapped mode, so the filter is left alone.
        if ( anisotropicDegree <= 1 )
            RenderStateSet( rwRENDERSTATETEXTUREFILTER, RwTextureGetFilterMode( tex ) );
        RenderStateSet( rwRENDERSTATETEXTUREADDRESSU, RwTextureGetAddressingU( tex ) );
        RenderStateSet( rwRENDERSTATETEXTUREADDRESSV, RwTextureGetAddressingV( tex ) );
        g_pStateMgr->SetTextureAnisotropy( anisotropicDegree );
    }
    auto raster = RwTextureGetRaster( tex );
    // An unbound stage samples zero, so a texture with no raster reads as black with zero alpha and the world
    // shader discards it. A null texture isnt a failure and stays silent, so this keys on a supplied one.
    static int s_nMissingRasterReports = 0;
    if ( raster == nullptr && s_nMissingRasterReports < 16 )
    {
        ++s_nMissingRasterReports;
        const char * name = RwTextureGetName( tex );
        std::string report = "SetTexture: texture '";
        report += ( name != nullptr ? name : "(unnamed)" );
        report += "' has no raster, so stage ";
        report += std::to_string( Stage );
        report += " samples zero and the world shader discards the pixel";
        g_pDebug->printError( report );
    }
    if ( Stage == 0 )
        g_pStateMgr->SetRaster( raster );
    else
        g_pStateMgr->SetRaster( raster, Stage );
}

bool CRwD3D1XEngine::SkinAllInOneNode( RxPipelineNode * self, const RxPipelineNodeParam * params )
{
    RpAtomic* atomic = (RpAtomic*)params->dataParam;
    RpGeometry* geom = atomic->geometry;
    RxInstanceData* entryData = nullptr;
    RpSkinPipeCB* callbacks = (RpSkinPipeCB*)self->privateData;
    if ( geom->numVertices <= 0 )
        return true;
    RpD3DMeshHeader* mesh = (RpD3DMeshHeader*)geom->mesh;
    if ( !mesh->numMeshes )
        return true;

    if ( geom->numMorphTargets == 1 )
        entryData = (RxInstanceData*)geom->repEntry;
    else
        entryData = (RxInstanceData*)atomic->repEntry;

    if ( entryData == nullptr || entryData->header.serialNumber != mesh->serialNum )
    {
        if ( entryData != nullptr )
            _RwResourcesFreeResEntry( entryData );
        if ( geom->numMorphTargets == 1 )
            entryData = m_D3DSkinInstance( atomic, geom, &geom->repEntry, mesh );
        else
            entryData = m_D3DSkinInstance( atomic, atomic, &atomic->repEntry, mesh );
        if ( entryData == nullptr )
            return false;
        geom->lockedSinceLastInst = 0;
    }
    else
    {
        if ( geom->lockedSinceLastInst )
        {
            m_pSkinPipe->Instance( atomic, &entryData->header, true );
            geom->lockedSinceLastInst = 0;
        }
        atomic->interpolator.flags &= ~1u;
        if ( entryData->link.next )
        {
            rwLinkListRemoveLLLink( &entryData->link );
            RwModuleInfo ResModule = RpResModule;
            UINT engineOffset = ( UINT )*(RwGlobals**)RwEngineInstance;
            rwResourcesGlobals* globalPtr = (rwResourcesGlobals*)( engineOffset + ResModule.globalsOffset );
            rwLinkListAddLLLink( globalPtr->res.usedEntries, &entryData->link );
        }
    }
    {
        RwMatrix *ltm = RwFrameGetLTM( (RwFrame*)atomic->object.object.parent );
        g_pRenderBuffersMgr->UpdateWorldMatrix( ltm );

        g_pRenderBuffersMgr->SetMatrixBuffer();
        if ( callbacks->render )
            m_pSkinPipe->Render( entryData, atomic, 1, geom->flags );
    }
    return true;
}

// Binds the colour and depth targets the rasters name, clearing the colour targets only when asked. Both public entry
// points route through here, so the clearing and non-clearing paths cannot drift apart in how they derive a view.
static void BindRwRenderTargets( ID3D11DeviceContext * context, RwRaster ** rasters, RwRaster * zBuffer, RwUInt32 rasterCount, bool clear )
{
    // Every index below is read through the caller's array, so an absent array is the same as zero targets.
    if ( rasters == nullptr )
        rasterCount = 0;

    // Fixed-size instead of a vector: this runs several times per frame and per shadow cascade, and the binding count is
    // bounded by what Direct3D itself accepts.
    ID3D11RenderTargetView * pRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    RwUInt32 boundCount = 0;
    for ( RwUInt32 i = 0; i < rasterCount && boundCount < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++ )
    {
        if ( rasters[i] != nullptr )
        {
            RwD3D1XRaster* pd3dRaster = GetD3D1XRaster( rasters[i] );
            auto renderTarget = dynamic_cast<ID3D1XRenderTargetViewable*>( pd3dRaster->resourse );
            pRTVs[boundCount] = renderTarget ? renderTarget->GetRenderTargetView() : nullptr;
        }
        boundCount++;
    }
    if ( rasterCount > 0 && rasters[0] != nullptr )
    {
        D3D11_VIEWPORT vp;
        vp.Width = (float)rasters[0]->width;
        vp.Height = (float)rasters[0]->height;
        vp.MaxDepth = 1;
        vp.MinDepth = 0;
        vp.TopLeftX = 0; vp.TopLeftY = 0;
        g_pStateMgr->SetViewport( vp );
    }
    if ( zBuffer )
    {
        RwD3D1XRaster* pd3dDepthRaster = GetD3D1XRaster( zBuffer );
        // The depth view is bound only when the raster really carries a depth-stencil resource. Anything else binds no
        // depth buffer at all, instead of dereferencing a lookup or a cast that came back empty.
        ID3D11DepthStencilView* depthStencilView = nullptr;
        if ( pd3dDepthRaster != nullptr )
        {
            if ( auto depthTarget = dynamic_cast<CD3D1XDepthStencilTexture*>( pd3dDepthRaster->resourse ) )
                depthStencilView = depthTarget->GetDepthStencilView();
        }
        g_pStateMgr->SetRenderTargets( boundCount, pRTVs, depthStencilView );
    }
    else
        g_pStateMgr->SetRenderTargets( boundCount, pRTVs, nullptr );
    if ( clear && rasterCount >= 1 )
    {
        float clearColor[] = { 0.0f, 0.0f, 0.0f, 0.0f };
        for ( RwUInt32 i = 0; i < boundCount; i++ )
            if ( pRTVs[i] != nullptr )
                context->ClearRenderTargetView( pRTVs[i], clearColor );
    }
}

void CRwD3D1XEngine::SetRenderTargets( RwRaster ** rasters, RwRaster* zBuffer, RwUInt32 rasterCount )
{
    BindRwRenderTargets( m_pRenderer->getContext(), rasters, zBuffer, rasterCount, true );
}

void CRwD3D1XEngine::BindRenderTargetsNoClear( RwRaster ** rasters, RwRaster* zBuffer, RwUInt32 rasterCount )
{
    BindRwRenderTargets( m_pRenderer->getContext(), rasters, zBuffer, rasterCount, false );
}

void CRwD3D1XEngine::SetRenderTargetsAndUAVs( RwRaster ** rasters, RwRaster ** uavs, RwRaster* zBuffer, RwUInt32 rasterCount, RwUInt32 uavCount, RwUInt32 uavStart )
{
    // No colour targets at all is a valid request here: the caller still gets its depth buffer and UAVs bound, which is
    // the reason this entry point exists next to SetRenderTargets. An absent array is therefore the same as zero.
    if ( rasters == nullptr )
        rasterCount = 0;

    ID3D11DepthStencilView* depthStencilRes = nullptr;
    if ( zBuffer )
    {
        RwD3D1XRaster* pd3dDepthRaster = GetD3D1XRaster( zBuffer );
        if ( pd3dDepthRaster )
        {
            if ( auto depthTarget = dynamic_cast<CD3D1XDepthStencilTexture*>( pd3dDepthRaster->resourse ) )
                depthStencilRes = depthTarget->GetDepthStencilView();
        }
    }
    // Slot-preserving like SetRenderTargets: an entry that resolves to nothing keeps its index, so the views after it do
    // not slide down into lower SV_Target numbers.
    ID3D11RenderTargetView * pRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    RwUInt32 boundCount = 0;
    for ( RwUInt32 i = 0; i < rasterCount && boundCount < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++ )
    {
        if ( rasters[i] )
        {
            RwD3D1XRaster* pd3dRaster = GetD3D1XRaster( rasters[i] );
            auto renderTarget = dynamic_cast<ID3D1XRenderTargetViewable*>( pd3dRaster->resourse );
            pRTVs[boundCount] = renderTarget ? renderTarget->GetRenderTargetView() : nullptr;
        }
        boundCount++;
    }
    // The runtime only passes this bind on to the driver when the start slot sits at or past the colour targets being
    // bound and when that slot plus the view count stays inside the u# register file. Breaching either rule drops the
    // colour and depth targets along with the views. The start slot is itself a register index, so clamping towards the
    // register file count would name a register past the end instead of refusing the request.
    const bool uavSlotsInRegisterFile = uavStart >= boundCount && uavStart < D3D11_PS_CS_UAV_REGISTER_COUNT;
    if ( boundCount > 0 && rasters[0] != nullptr )
    {
        D3D11_VIEWPORT vp;
        vp.Width = static_cast<FLOAT>( rasters[0]->width );
        vp.Height = static_cast<FLOAT>( rasters[0]->height );
        vp.MaxDepth = 1;
        vp.MinDepth = 0;
        vp.TopLeftX = 0; vp.TopLeftY = 0;

        g_pStateMgr->SetViewport( vp );
    }
    // A request that names no view at all is a different request from one that names views no register can hold, and
    // only the second loses its views: the first still releases the single register it names.
    const bool uavRequestNamesViews = uavs != nullptr && uavCount > 0 && uavs[0] != nullptr;
    if ( uavSlotsInRegisterFile && uavRequestNamesViews )
    {
        // One entry per requested view with its index preserved, so a raster without an unordered access view keeps its
        // slot instead of letting the views after it slide into lower u# registers. The array is the size of the register
        // file, which also bounds the request: uavStart is a register index, so only registers above it can be filled.
        ID3D11UnorderedAccessView* pUAVs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
        UINT uavBoundCount = 0;
        for ( RwUInt32 i = 0; i < uavCount && uavStart + uavBoundCount < D3D11_PS_CS_UAV_REGISTER_COUNT; i++ )
        {
            if ( uavs[i] )
            {
                RwD3D1XRaster* pd3dUAVRaster = GetD3D1XRaster( uavs[i] );
                if ( auto unorderedAccess = dynamic_cast<ID3D1XUnorderedAccessViewable*>( pd3dUAVRaster->resourse ) )
                    pUAVs[uavBoundCount] = unorderedAccess->GetUnorderedAccessView();
            }
            uavBoundCount++;
        }
        m_pRenderer->getContext()->OMSetRenderTargetsAndUnorderedAccessViews(
            boundCount, pRTVs, depthStencilRes, uavStart, uavBoundCount, pUAVs, nullptr );
    }
    else if ( uavSlotsInRegisterFile )
    {
        // The request names no view to bind, so the register it does name is released rather than left holding whatever
        // an earlier pass put there.
        ID3D11UnorderedAccessView* puav = nullptr;
        m_pRenderer->getContext()->OMSetRenderTargetsAndUnorderedAccessViews(
            boundCount, pRTVs, depthStencilRes, uavStart, 1, &puav, nullptr );
    }
    else
    {
        // The start slot names no u# register, so this request binds no view, and the plain bind is the one call left that
        // can still deliver its colour and depth targets. Any target that call doesnt name is set to null; it documents
        // nothing about the u# registers, so this path doesnt claim to have released anything there.
        m_pRenderer->getContext()->OMSetRenderTargets( boundCount, pRTVs, depthStencilRes );
    }
    // FlushRenderTargets re-issues the colour and depth targets whenever the cache describes a different bind,
    // so recording the targets the device was just given keeps the two in step and leaves a later flush no
    // difference to re-issue.
    g_pStateMgr->SetRenderTargets( boundCount, pRTVs, depthStencilRes );
    // The bound targets were cleared only for a request that named views, so that remains the condition here.
    if ( uavRequestNamesViews && boundCount > 1 )
    {
        float clearColor[] = { 0.0f, 0.0f, 0.0f, 0.0f };
        for ( RwUInt32 i = 0; i < boundCount; i++ )
            if ( pRTVs[i] != nullptr )
                m_pRenderer->getContext()->ClearRenderTargetView( pRTVs[i], clearColor );
    }
}

void CRwD3D1XEngine::ReloadTextures()
{
    if ( !m_pRastersToReload.empty() )
    {
        for ( auto raster : m_pRastersToReload )
        {
            if ( raster )
            {
                auto resource = GetD3D1XRaster( raster )->resourse;
                // resourse is null between RasterDestroy and the next Reallocate, and Reallocate is virtual, so a null
                // receiver faults instead of doing nothing.
                if ( resource )
                    resource->Reallocate();
            }
        }
        m_pRastersToReload = {};
    }
}

RwRaster * CRwD3D1XEngine::CreateD3D9Raster( RwInt32 width, RwInt32 height, D3DFORMAT format, RwInt32 flags )
{
    RwRaster* raster = RwRasterCreate( width, height, 32, flags | rwRASTERDONTALLOCATE );
    RwD3D1XRaster* d3dRaster = GetD3D1XRaster( raster );
    CD3D1XEnumParser::ConvertRasterFormat( raster, flags );
    //if (raster->cType == rwRASTERTYPETEXTURE || raster->cType == rwRASTERTYPENORMAL)
    //	d3dRaster->resourse = new CD3D1XTexture(raster, (flags&rwRASTERFORMATMIPMAP) != 0, (flags&rwRASTERFORMATPAL8) != 0);
    return raster;
}
