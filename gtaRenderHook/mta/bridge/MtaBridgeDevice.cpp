// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

namespace
{
    const char* const g_szFrameSwapPS9 = R"(
sampler2D s0 : register(s0);
float4 PS(float2 uv : TEXCOORD0) : COLOR0
{
    float4 c = tex2D(s0, uv);
    return float4(c.b, c.g, c.r, 1.0f);
}
)";
}

bool CMtaBridge::CreateD3D9Device()
{
    // One factory and one device per bridge: Init clears both members, so a second Init opens a fresh pair and this
    // refuses only a second open inside one session. The fallback create below re-enters this same factory.
    if ( m_pD3D9 != nullptr || m_pDevice9 != nullptr )
    {
        MtaDebugError( "MTA bridge: the Direct3D 9 device was asked to open twice on one bridge, so the second "
                              "open was refused" );
        return false;
    }

    // The export is only the host's when its module is already loaded, and loading it here cannot make it so.
    HMODULE hD3D9 = GetModuleHandleA( "d3d9.dll" );
    if ( hD3D9 == nullptr )
    {
        // The error call, not a debug message: that one is filtered out at the default debug level.
        MtaDebugError( "MTA bridge: d3d9.dll was not loaded at device setup, so its export is the "
                              "original one and no client interface attaches to the frame, presenting "
                              "through the swap chain instead" );
        return false;
    }

    typedef IDirect3D9* (WINAPI *PDirect3DCreate9)(UINT);
    PDirect3DCreate9 pCreate = reinterpret_cast<PDirect3DCreate9>( GetProcAddress( hD3D9, "Direct3DCreate9" ) );
    if ( pCreate == nullptr )
    {
        MtaDebugError( "MTA bridge: the Direct3DCreate9 export was not found" );
        return false;
    }

    m_pD3D9 = pCreate( D3D_SDK_VERSION );
    if ( m_pD3D9 == nullptr )
    {
        MtaDebugError( "MTA bridge: Direct3DCreate9 returned no interface" );
        return false;
    }

    D3DPRESENT_PARAMETERS parameters{};
    FillPresentParameters( parameters );

    // Carried or not, not a count: the create below fails on a size the adapter doesnt list.
    {
        const UINT uiModeCount = m_pD3D9->GetAdapterModeCount( D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8 );
        UINT uiMatchingModes = 0;
        for ( UINT i = 0; i < uiModeCount; ++i )
        {
            D3DDISPLAYMODE displayMode{};
            if ( SUCCEEDED( m_pD3D9->EnumAdapterModes( D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8, i, &displayMode ) ) &&
                 displayMode.Width == m_uiSourceWidth && displayMode.Height == m_uiSourceHeight )
                ++uiMatchingModes;
        }
        char message[224];
        snprintf( message, sizeof( message ),
                  "MTA bridge: the %ux%u the target presented %s in the adapter's %u listed modes.",
                  m_uiSourceWidth, m_uiSourceHeight,
                  uiMatchingModes > 0 ? "is carried" : "is not carried", uiModeCount );
        MtaDebugRecord( message );
    }

    // Hardware vertex processing lets MTA effects run VS 2.0/3.0 shaders, and the FPU flag keeps the x87 state they
    // expect. A second create is possible below, but it runs only after the first device was given up.
    DWORD dwBehaviorFlags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    D3DCAPS9 caps{};
    if ( SUCCEEDED( m_pD3D9->GetDeviceCaps( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps ) ) &&
         ( caps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT ) != 0 )
    {
        dwBehaviorFlags = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    }

    // The shared route needs an extended device, and only the extended factory hands one out, so that is asked for
    // first. The plain create stays behind it as the route every other case falls back to.
    IDirect3D9Ex* pFactory9Ex = nullptr;
    // Same object or not at all: a forwarded interface would hand out a device MTA never saw, and the interface pass
    // would then run against a device of its own.
    const bool bQueried =
        SUCCEEDED( m_pD3D9->QueryInterface( __uuidof( IDirect3D9Ex ), reinterpret_cast<void**>( &pFactory9Ex ) ) ) &&
        pFactory9Ex != nullptr;
    const bool bFactoryExtended = bQueried && static_cast<IDirect3D9*>( pFactory9Ex ) == m_pD3D9;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FactoryExtended, bFactoryExtended );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FallbackCreate, false );
    if ( !bFactoryExtended )
        ReleaseInterface( pFactory9Ex );

    HRESULT hr = E_FAIL;
    bool bKeptExtendedDevice = false;
    if ( bFactoryExtended )
    {
        IDirect3DDevice9Ex* pDevice9Ex = nullptr;
        D3DPRESENT_PARAMETERS exParameters = parameters;
        // The extended route cannot lock a back buffer and does not need the lockable flag; the plain fallback keeps it.
        exParameters.Flags = 0;
        MtaPerf::IncrementRoute( MtaPerf::RouteCounter::CreateDeviceExAttempts );
        hr = pFactory9Ex->CreateDeviceEx( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_hWnd, dwBehaviorFlags, &exParameters,
                                          nullptr, &pDevice9Ex );
        MtaPerf::SetDeviceResult( MtaPerf::DeviceResultField::Extended, static_cast<std::int32_t>( hr ) );
        ReleaseInterface( pFactory9Ex );
        if ( SUCCEEDED( hr ) && pDevice9Ex != nullptr )
        {
            m_pDevice9 = pDevice9Ex;
            bKeptExtendedDevice = true;
        }
        else
        {
            ReleaseInterface( pDevice9Ex );
        }
    }

    if ( m_pDevice9 == nullptr )
    {
        MtaPerf::IncrementRoute( MtaPerf::RouteCounter::CreateDeviceAttempts );
        hr = m_pD3D9->CreateDevice( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_hWnd, dwBehaviorFlags, &parameters,
                                    &m_pDevice9 );
        MtaPerf::SetDeviceResult( MtaPerf::DeviceResultField::Plain, static_cast<std::int32_t>( hr ) );
        MtaPerf::SetFlag( MtaPerf::RouteFlag::FallbackCreate, bFactoryExtended );
    }
    m_bExtendedDevice = bKeptExtendedDevice;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DeviceExtended, bKeptExtendedDevice );

    if ( FAILED( hr ) || m_pDevice9 == nullptr )
    {
        // A failed create can still store a device, so it is released rather than dropped.
        ReleaseInterface( m_pDevice9 );
        char message[160];
        snprintf( message, sizeof( message ), "MTA bridge: the Direct3D 9 device could not be created (%08x)",
                  static_cast<unsigned int>( hr ) );
        MtaDebugError( message );
        return false;
    }

    // Named per route rather than as one line, because which device answered decides whether the frame can be shared.
    // No managed-pool probe gates the route: conforming D3D9Ex devices reject managed resources, while the bridge's
    // own resources are default/system-memory pools. Whether the share opens is settled in CreateTargets.
    char message[224];
    if ( bKeptExtendedDevice )
        snprintf( message, sizeof( message ), "MTA bridge: the Direct3D 9 device came from the extended interface, so "
                                              "the frame can be shared with the 11 side" );
    else
        snprintf( message, sizeof( message ),
                  "MTA bridge: the Direct3D 9 device came from the plain create (%s)",
                  bFactoryExtended ? "the extended interface created no device"
                                   : "the factory offered no extended interface of its own" );
    MtaDebugRecord( message );
    return true;
}

void CMtaBridge::FillPresentParameters( D3DPRESENT_PARAMETERS& parameters ) const
{
    parameters = D3DPRESENT_PARAMETERS{};
    parameters.BackBufferWidth = m_uiSourceWidth;
    parameters.BackBufferHeight = m_uiSourceHeight;
    parameters.BackBufferFormat = D3DFMT_X8R8G8B8;
    parameters.BackBufferCount = 1;
    parameters.MultiSampleType = D3DMULTISAMPLE_NONE;
    parameters.MultiSampleQuality = 0;
    parameters.SwapEffect = D3DSWAPEFFECT_DISCARD;
    parameters.hDeviceWindow = m_hWnd;
    // Windowed on every style: exclusive takes the display and the panel goes black.
    parameters.Windowed = TRUE;
    // MTA's wrapper turns the depth flag on itself, and depth without a format is refused.
    parameters.EnableAutoDepthStencil = TRUE;
    parameters.AutoDepthStencilFormat = D3DFMT_D24S8;
    // Lockable backbuffer lets the readback route lock the backbuffer directly; D3D9Ex cannot use that flag and its
    // shared route never locks the chain buffer.
    parameters.Flags = m_bExtendedDevice ? 0 : D3DPRESENTFLAG_LOCKABLE_BACKBUFFER;
    parameters.FullScreen_RefreshRateInHz = 0;
    parameters.PresentationInterval = m_bVSync ? D3DPRESENT_INTERVAL_DEFAULT : D3DPRESENT_INTERVAL_IMMEDIATE;
}

bool CMtaBridge::CreateTargets()
{
    if ( !AcquireBackBuffer() )
        return false;

    // The surface the device made with the swap chain is the base every later INTZ/DF24 swap is measured against, and
    // this is the one point after both the device create and the reset where it exists and is still bound. A frame that
    // presents before a server is joined leaves the device without one, and a null here keeps every DEPTHBUFFER
    // binding refused for the rest of the session.
    if ( m_pDefaultDSV9 == nullptr && m_pDevice9 != nullptr )
    {
        IDirect3DSurface9* pDefaultDSV9 = nullptr;
        if ( SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pDefaultDSV9 ) ) && pDefaultDSV9 != nullptr )
            m_pDefaultDSV9 = pDefaultDSV9;
        else
            ReleaseInterface( pDefaultDSV9 );
    }

    // A fresh surface holds whatever the driver left in that memory. Full-screen hardware-Z draws test against it, so
    // it is cleared once here rather than being read as depth.
    if ( m_pDefaultDSV9 != nullptr )
        m_pDevice9->Clear( 0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0 );

    // Shared first, because it is the route with no system memory in it. It refuses itself when the device or the format
    // cant carry it, so the readback only runs when sharing is impossible.
    m_bShared = CreateSharedTarget();
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameShared, m_bShared );
    if ( m_bShared )
        MtaPerf::IncrementRoute( MtaPerf::RouteCounter::FrameSharedTargetsOpened );
    const bool bCreated = m_bShared ? true : CreateReadbackTarget();

    // The two members below are the record of the size the live surface was made at, not a copy of the source size:
    // both readers compare the live buffer against them to decide whether a rebuild is owed. Advancing the record before
    // the creation made it describe a surface that never existed, so the mismatch test then found agreement with a
    // missing surface and the only retry was suppressed for the rest of the session.
    if ( bCreated )
    {
        m_uiSurfaceWidth = m_uiSourceWidth;
        m_uiSurfaceHeight = m_uiSourceHeight;
    }

    // Which frame route is really running is decided here rather than at the device create: the share refuses itself at
    // eight points after that create without a word, so the create-time line can only say the frame can be shared. Named
    // when the route is first known and again only when a rebuild lands on a different one, because a reset for a larger
    // size can lose the share to video memory while the device object itself is unchanged.
    const int iFrameRoute = m_bShared ? 1 : 0;
    if ( bCreated && iFrameRoute != m_iFrameRouteReported )
    {
        if ( MtaDebugRecord( m_bShared ? "MTA bridge: the frame is shared with the 11 side, so the copy stays on the card"
                                       : "MTA bridge: the frame is copied through system memory, because the share was "
                                         "refused" ) )
        {
            m_iFrameRouteReported = iFrameRoute;
        }
    }
    return bCreated;
}

bool CMtaBridge::AcquireBackBuffer()
{
    ReleaseInterface( m_pBackBuffer );

    if ( FAILED( m_pSwapChain->GetBuffer( 0, __uuidof( ID3D11Texture2D ), reinterpret_cast<void**>( &m_pBackBuffer ) ) ) || m_pBackBuffer == nullptr )
    {
        // A refused call can still store a buffer, and a leftover one blocks the engine chain resize.
        ReleaseInterface( m_pBackBuffer );

        // Runs every frame while active, so reported once.
        if ( !m_bBackBufferFailureReported )
        {
            m_bBackBufferFailureReported = MtaDebugError( "MTA bridge: the swap chain buffer could not be opened" );
        }
        return false;
    }

    D3D11_TEXTURE2D_DESC description{};
    m_pBackBuffer->GetDesc( &description );
    m_uiSourceWidth = description.Width;
    m_uiSourceHeight = description.Height;

    if ( m_uiSourceWidth == 0 || m_uiSourceHeight == 0 )
    {
        // Nothing can be drawn into a buffer with no extent, and holding it blocks the chain resize. A minimised window
        // is refused before the per-frame callers reach here, so this catches a buffer with no extent for any other reason.
        ReleaseInterface( m_pBackBuffer );
        if ( !m_bBackBufferSizeReported )
        {
            m_bBackBufferSizeReported = MtaDebugError( "MTA bridge: the swap chain buffer reported no size" );
        }
        return false;
    }

    // A buffer that opened re-arms both reports, so a failure that happens later is still told.
    m_bBackBufferFailureReported = false;
    m_bBackBufferSizeReported = false;
    return true;
}

bool CMtaBridge::CreateSharedTarget()
{
    if ( m_pBackBuffer == nullptr || m_pDevice9 == nullptr )
        return false;

    // A share is a 9Ex feature. A plain device answers no here and the readback takes over.
    if ( !m_bExtendedDevice )
        return false;

    // The 9 side must be able to open the format the 11 side rendered into, so only the pairings the two agree on are
    // carried and everything else declines to the readback.
    D3D11_TEXTURE2D_DESC frameDescription{};
    m_pBackBuffer->GetDesc( &frameDescription );

    D3DFORMAT textureFormat9 = D3DFMT_UNKNOWN;
    switch ( frameDescription.Format )
    {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            textureFormat9 = D3DFMT_A8R8G8B8;
            break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            textureFormat9 = D3DFMT_A8B8G8R8;
            break;
        default:
            return false;
    }

    if ( FAILED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE,
                                             textureFormat9 ) ) )
        return false;

    // No CPU access and no staging: this texture is only ever the 11 side's render target and the 9 side's source.
    D3D11_TEXTURE2D_DESC sharedDescription{};
    sharedDescription.Width = frameDescription.Width;
    sharedDescription.Height = frameDescription.Height;
    sharedDescription.MipLevels = 1;
    sharedDescription.ArraySize = 1;
    sharedDescription.Format = frameDescription.Format;
    sharedDescription.SampleDesc.Count = 1;
    sharedDescription.SampleDesc.Quality = 0;
    sharedDescription.Usage = D3D11_USAGE_DEFAULT;
    sharedDescription.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    sharedDescription.CPUAccessFlags = 0;
    sharedDescription.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    if ( FAILED( m_pDevice->CreateTexture2D( &sharedDescription, nullptr, &m_pShared ) ) || m_pShared == nullptr )
    {
        ReleaseInterface( m_pShared );
        return false;
    }

    IDXGIResource* pResource = nullptr;
    HANDLE hShared = nullptr;
    const bool bHandleRead =
        SUCCEEDED( m_pShared->QueryInterface( __uuidof( IDXGIResource ), reinterpret_cast<void**>( &pResource ) ) ) &&
        pResource != nullptr && SUCCEEDED( pResource->GetSharedHandle( &hShared ) ) && hShared != nullptr;
    ReleaseInterface( pResource );
    if ( !bHandleRead )
    {
        ReleaseInterface( m_pShared );
        return false;
    }

    // Usage 0, not dynamic: the 9 side only samples this, so no lock is ever asked of it and the pool stays default.
    if ( FAILED( m_pDevice9->CreateTexture( frameDescription.Width, frameDescription.Height, 1, 0, textureFormat9,
                                            D3DPOOL_DEFAULT, &m_pTexture9, &hShared ) ) ||
         m_pTexture9 == nullptr )
    {
        ReleaseInterface( m_pTexture9 );
        ReleaseInterface( m_pShared );
        return false;
    }

    // Neither flag is set by the copy, so both are set here: a share keeps the channels and never locks.
    m_TextureFormat = textureFormat9;
    m_bFrameTextureDynamic = false;
    m_bFrameTextureOpaqueFormat = false;
    m_bSwizzle = false;
    m_bSwapOnSample = false;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureDynamic, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureOpaque, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwizzle, false );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwapOnSample, false );
    return true;
}

bool CMtaBridge::EnsureFrameSwapShader()
{
    if ( m_pFrameSwapPS9 != nullptr )
        return true;
    if ( m_bFrameSwapCompileFailed || m_pDevice9 == nullptr )
        return false;

    CComPtr<ID3DBlob> psBlob;
    if ( FAILED( D3DCompile( g_szFrameSwapPS9, std::strlen( g_szFrameSwapPS9 ), "MtaFrameSwapPS9", nullptr, nullptr,
                             "PS", "ps_2_0", 0, 0, &psBlob, nullptr ) ) || !psBlob )
    {
        m_bFrameSwapCompileFailed = true;
        MtaDebugRecord( "MTA bridge: the frame channel swap shader could not be compiled, so uploads keep the CPU row conversion" );
        return false;
    }
    if ( FAILED( m_pDevice9->CreatePixelShader( static_cast<const DWORD*>( psBlob->GetBufferPointer() ), &m_pFrameSwapPS9 ) ) ||
         m_pFrameSwapPS9 == nullptr )
    {
        ReleaseInterface( m_pFrameSwapPS9 );
        m_bFrameSwapCompileFailed = true;
        MtaDebugRecord( "MTA bridge: the frame channel swap shader could not be created, so uploads keep the CPU row conversion" );
        return false;
    }
    return true;
}

bool CMtaBridge::CreateReadbackTarget()
{
    D3D11_TEXTURE2D_DESC stagingDescription{};
    m_pBackBuffer->GetDesc( &stagingDescription );
    ReleaseInterface( m_pFrameStagingSys9 );

    const auto clearRouteState = [this]()
    {
        m_TextureFormat = D3DFMT_UNKNOWN;
        m_bFrameTextureDynamic = false;
        m_bFrameTextureOpaqueFormat = false;
        m_bSwizzle = false;
        m_bSwapOnSample = false;
        MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureDynamic, false );
        MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureOpaque, false );
        MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwizzle, false );
        MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwapOnSample, false );
    };

    // The readback route only handles the four 32-bit channel orders below, whether on the CPU or GPU.
    switch ( stagingDescription.Format )
    {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            break;
        default:
            clearRouteState();
            MtaDebugError( "MTA bridge: the frame format is not one the copy route can read, presenting through the swap chain instead" );
            return false;
    }

    stagingDescription.Usage = D3D11_USAGE_STAGING;
    stagingDescription.BindFlags = 0;
    stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDescription.MiscFlags = 0;

    if ( FAILED( m_pDevice->CreateTexture2D( &stagingDescription, nullptr, &m_pStaging ) ) || m_pStaging == nullptr )
    {
        // Clear the route facts too, so this failure cannot leave a previous selection behind.
        clearRouteState();
        MtaDebugError( "MTA bridge: the frame copy target could not be created" );
        ReleaseInterface( m_pStaging );
        return false;
    }

    // X8 formats are preferred because their undefined alpha lane samples as 1.0, so the upload does not need a
    // per-pixel alpha pass either. Both channel orders are listed so an opposite-order X8 target can take the raw
    // frame bytes while the shader performs the channel swap.
    const bool bFrameIsRedFirst = stagingDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM || stagingDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    auto formatAvailable = [this]( D3DFORMAT format, DWORD usage ) -> bool
    {
        return SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                      usage, D3DRTYPE_TEXTURE, format ) );
    };

    D3DFORMAT preferredFormats[4]{};
    unsigned int preferredCount = 0;
    if ( bFrameIsRedFirst )
    {
        preferredFormats[preferredCount++] = D3DFMT_X8B8G8R8;
        preferredFormats[preferredCount++] = D3DFMT_X8R8G8B8;
        preferredFormats[preferredCount++] = D3DFMT_A8B8G8R8;
        preferredFormats[preferredCount++] = D3DFMT_A8R8G8B8;
    }
    else
    {
        preferredFormats[preferredCount++] = D3DFMT_X8R8G8B8;
        preferredFormats[preferredCount++] = D3DFMT_X8B8G8R8;
        preferredFormats[preferredCount++] = D3DFMT_A8R8G8B8;
        preferredFormats[preferredCount++] = D3DFMT_A8B8G8R8;
    }

    // Dynamic default first; if no dynamic format exists, a default-pool receiver is updated from a system-memory
    // texture with UpdateTexture. No managed-pool fallback is used, so the route works on D3D9Ex.
    D3DFORMAT selectedFormat = D3DFMT_UNKNOWN;
    bool bDynamic = false;
    for ( unsigned int i = 0; i < preferredCount && selectedFormat == D3DFMT_UNKNOWN; ++i )
    {
        const D3DFORMAT format = preferredFormats[i];
        if ( !formatAvailable( format, D3DUSAGE_DYNAMIC ) )
            continue;
        if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, D3DUSAGE_DYNAMIC, format,
                                                D3DPOOL_DEFAULT, &m_pTexture9, nullptr ) ) || m_pTexture9 == nullptr )
        {
            ReleaseInterface( m_pTexture9 );
            continue;
        }
        selectedFormat = format;
        bDynamic = true;
    }
    if ( selectedFormat == D3DFMT_UNKNOWN )
    {
        for ( unsigned int i = 0; i < preferredCount && selectedFormat == D3DFMT_UNKNOWN; ++i )
        {
            const D3DFORMAT format = preferredFormats[i];
            if ( !formatAvailable( format, 0 ) )
                continue;
            if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, format,
                                                    D3DPOOL_DEFAULT, &m_pTexture9, nullptr ) ) || m_pTexture9 == nullptr )
            {
                ReleaseInterface( m_pTexture9 );
                continue;
            }
            if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, format,
                                                    D3DPOOL_SYSTEMMEM, &m_pFrameStagingSys9, nullptr ) ) ||
                 m_pFrameStagingSys9 == nullptr )
            {
                ReleaseInterface( m_pFrameStagingSys9 );
                ReleaseInterface( m_pTexture9 );
                continue;
            }
            selectedFormat = format;
            bDynamic = false;
        }
    }

    if ( selectedFormat == D3DFMT_UNKNOWN )
    {
        // Clear the route facts too, so no failure leaves a previous selection behind.
        clearRouteState();
        MtaDebugError( "MTA bridge: the frame texture could not be created" );
        ReleaseInterface( m_pFrameStagingSys9 );
        ReleaseInterface( m_pTexture9 );
        ReleaseInterface( m_pStaging );
        return false;
    }

    m_TextureFormat = selectedFormat;
    const bool bTextureIsRedFirst = selectedFormat == D3DFMT_A8B8G8R8 || selectedFormat == D3DFMT_X8B8G8R8;
    const bool bOrderMismatch = bFrameIsRedFirst != bTextureIsRedFirst;
    m_bSwizzle = bOrderMismatch;
    m_bFrameTextureOpaqueFormat = selectedFormat == D3DFMT_X8B8G8R8 || selectedFormat == D3DFMT_X8R8G8B8;
    m_bFrameTextureDynamic = bDynamic;
    m_bSwapOnSample = bOrderMismatch && m_bFrameTextureOpaqueFormat && EnsureFrameSwapShader();
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureDynamic, m_bFrameTextureDynamic );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameTextureOpaque, m_bFrameTextureOpaqueFormat );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwizzle, m_bSwizzle );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameSwapOnSample, m_bSwapOnSample );

    return true;
}

bool CMtaBridge::ResetD3D9()
{
    // The interval is taken here and at device creation and at no other point, so a request recorded since the last
    // reset is applied before the parameters are filled from it. The caller releases every target first and the
    // present path has not opened this frame's chain buffer yet, so no surface either of them holds is at risk.
    m_bVSync = m_bRequestedVSync;
    m_bIntervalMismatchReported = false;

    D3DPRESENT_PARAMETERS parameters{};
    FillPresentParameters( parameters );

    const HRESULT hr = m_pDevice9->Reset( &parameters );
    if ( FAILED( hr ) )
    {
        if ( hr == D3DERR_DEVICEREMOVED )
        {
            // Removed never comes back, so the caller stops retrying and reports it.
            m_bDeviceLost = false;
        }
        else if ( hr == D3DERR_DEVICELOST )
            m_bDeviceLost = true;
        else
        {
            // Anything else doesnt clear on its own, so the flag is cleared and the caller told not to retry.
            m_bDeviceLost = false;
            if ( !m_bResetFailureReported )
            {
                // Reported once, not once per retried frame.
                char message[160];
                snprintf( message, sizeof( message ), "MTA bridge: the Direct3D 9 device could not be reset (%08x)", static_cast<unsigned int>( hr ) );
                m_bResetFailureReported = MtaDebugError( message );
            }
        }
        return false;
    }

    // A reset that worked re-arms the report, so a failure that happens later is still told.
    m_bResetFailureReported = false;
    m_bShaderHelpersScanned = false;
    m_shaderHelpersDipFn = 0;
    m_shaderHelpersRetryTick = 0;
    m_bFrameSwapCompileFailed = false;
    return true;
}

void CMtaBridge::NoteRequestedVSync( bool bVSync )
{
    if ( bVSync == m_bRequestedVSync )
        return;

    m_bRequestedVSync = bVSync;

    // The interval in force is the one being asked for, so nothing is left to apply. This runs before the frame's
    // upload and present attempt, after recovery, so no reset is outstanding and the interval here is the one the live
    // device was built with.
    if ( bVSync == m_bVSync )
        return;

    // The interval is taken at device creation and at Reset and nowhere else, and only a lost device may be reset, so
    // the request cannot be honoured where it is made. It is recorded instead and the next Reset applies it. The note
    // is written once between resets, so a setting that flips repeatedly cannot write it on every flip.
    if ( !m_bIntervalMismatchReported )
    {
        m_bIntervalMismatchReported = MtaDebugMsg( "MTA bridge: the requested swap interval differs from the one in force, so it is applied at the next device reset", 1 );
    }
}

bool CMtaBridge::RecoverDevice()
{
    const HRESULT hrCooperative = m_pDevice9->TestCooperativeLevel();
    const auto rebuildTargets = [this]() -> bool
    {
        if ( !CreateTargets() )
        {
            m_bDeviceLost = true;
            if ( !m_bTargetRebuildReported )
            {
                m_bTargetRebuildReported =
                    MtaDebugError( "MTA bridge: the frame targets could not be rebuilt after device recovery, so the "
                                   "frame is refused and the rebuild is retried" );
            }
            return false;
        }
        m_bTargetRebuildReported = false;
        m_bDeviceLost = false;
        return true;
    };
    if ( hrCooperative == D3DERR_DEVICEREMOVED )
    {
        // Removed never comes back, so the caller stops retrying from here on.
        m_bDeviceLost = false;
        return false;
    }
    if ( hrCooperative == D3DERR_DEVICELOST )
    {
        // Only loss clears on its own, and the caller decides from this flag whether to retry.
        m_bDeviceLost = true;
        return false;
    }
    if ( FAILED( hrCooperative ) && hrCooperative != D3DERR_DEVICENOTRESET )
    {
        // Nothing else clears on its own, so this isnt worth another attempt.
        m_bDeviceLost = false;
        return false;
    }

    // D3D_OK asks for no reset, and only a device asking for a reset may be reset. A target left missing by a refused
    // rebuild is still rebuilt here, because a healthy device needs its target back without discarding every
    // default-pool resource the game holds.
    if ( hrCooperative == D3D_OK )
    {
        if ( m_pTexture9 == nullptr )
            return rebuildTargets();
        m_bDeviceLost = false;
        return true;
    }

    ReleaseTargets();

    // A loss usually comes from the resize that changed the frame size, so the new size is read here.
    if ( !AcquireBackBuffer() )
    {
        // Surfaces are gone, so the repair stays pending, else the next frame has nothing that rebuilds one.
        m_bDeviceLost = true;
        return false;
    }
    ReleaseInterface( m_pBackBuffer );

    if ( !ResetD3D9() )
        return false;

    // The flag is cleared only once targets exist again. A refused rebuild stays lost-pending so the next call
    // reaches the D3D_OK branch above and retries the rebuild rather than treating a missing target as recovered.
    // ResetD3D9 reports its own failures and this one must too, else the terminal state is silent while producing the
    // same symptom as a stall.
    return rebuildTargets();
}
