// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include <cstring>
#include <d3dcompiler.h>
#include <game_sa\CEntity.h>
#include "MtaBridge.h"
#include "MtaShaderBridge.h"
#include "CDebug.h"
#include "CStageTrace.h"
#include "D3D1XBaseTexture.h"
#include "D3D1X2DTexture.h"
#include "D3D1XDepthStencilTexture.h"
#include "D3D1XStateManager.h"
#include "D3D1XShader.h"

namespace
{
    CMtaBridge* g_pActiveMtaBridge = nullptr;

    // Pre transformed screen vertex: position in pixels, rhw at one.
    struct SScreenVertex
    {
        float x;
        float y;
        float z;
        float rhw;
        float u;
        float v;
    };

    const DWORD SCREEN_VERTEX_FVF = D3DFVF_XYZRHW | D3DFVF_TEX1;

    constexpr UINT_PTR GTA_CLOUDS_SKY_HOOK = 0x714650;
    constexpr UINT_PTR GTA_PREFX_HOOK = 0x049E650;
    constexpr UINT_PTR GTA_POST_CF_HOOK = 0x705099;
    constexpr UINT_PTR GTA_PREHUD_HOOK = 0x053EAD8;
    constexpr UINT_PTR GTA_RENDER_NONROAD_HOOK = 0x553260;
    constexpr UINT_PTR GTA_ENTITY_RENDER_HOOK = 0x534310;

    template <typename T>
    void ReleaseInterface( T*& pInterface )
    {
        if ( pInterface != nullptr )
        {
            pInterface->Release();
            pInterface = nullptr;
        }
    }

    bool MtaDebugError( const char* msg )
    {
        return g_pDebug != nullptr && g_pDebug->printError( msg );
    }

    bool MtaDebugError( const string& msg )
    {
        return g_pDebug != nullptr && g_pDebug->printError( msg );
    }

    bool MtaDebugRecord( const char* msg )
    {
        return g_pDebug != nullptr && g_pDebug->printRecord( msg );
    }

    bool MtaDebugRecord( const string& msg )
    {
        return g_pDebug != nullptr && g_pDebug->printRecord( msg );
    }

    bool MtaDebugMsg( const char* msg, int level = 0 )
    {
        if ( g_pDebug == nullptr )
            return false;
        g_pDebug->printMsg( msg, level );
        return true;
    }

    // Lost, needs reset, or removed. None is worth drawing into.
    bool IsDeviceUnavailable( HRESULT hr )
    {
        return hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET || hr == D3DERR_DEVICEREMOVED;
    }

    bool IsReadableMemory( uintptr_t addr, size_t size )
    {
        if ( addr == 0 || size == 0 || addr + size < addr )
            return false;

        uintptr_t cur = addr;
        const uintptr_t end = addr + size;
        while ( cur < end )
        {
            MEMORY_BASIC_INFORMATION mbi{};
            if ( VirtualQuery( reinterpret_cast<LPCVOID>( cur ), &mbi, sizeof( mbi ) ) != sizeof( mbi ) )
                return false;
            if ( mbi.State != MEM_COMMIT )
                return false;
            const DWORD prot = mbi.Protect & 0xFF;
            if ( prot != PAGE_READONLY && prot != PAGE_READWRITE && prot != PAGE_WRITECOPY &&
                 prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY )
                return false;
            if ( ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) != 0 )
                return false;
            const uintptr_t regionEnd = reinterpret_cast<uintptr_t>( mbi.BaseAddress ) + mbi.RegionSize;
            if ( regionEnd <= cur )
                return false;
            cur = regionEnd;
        }
        return true;
    }

    bool GetModuleSpan( HMODULE hMod, uintptr_t& baseOut, size_t& sizeOut )
    {
        if ( hMod == nullptr )
            return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>( hMod );
        if ( !IsReadableMemory( base, sizeof( IMAGE_DOS_HEADER ) ) )
            return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>( base );
        if ( dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x4000 )
            return false;
        const uintptr_t ntAddr = base + static_cast<uintptr_t>( dos->e_lfanew );
        if ( !IsReadableMemory( ntAddr, sizeof( IMAGE_NT_HEADERS32 ) ) )
            return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>( ntAddr );
        if ( nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage == 0 )
            return false;
        baseOut = base;
        sizeOut = nt->OptionalHeader.SizeOfImage;
        return true;
    }

    bool IsAddressInSpan( uintptr_t addr, uintptr_t base, size_t size )
    {
        return addr >= base && size > 0 && addr < base + size;
    }

    struct SExecutableRangeCacheEntry
    {
        uintptr_t base = 0;
        uintptr_t size = 0;
        bool executable = false;
    };

    constexpr size_t kExecutableRangeCacheSlots = 8;
    SExecutableRangeCacheEntry g_executableRangeCache[kExecutableRangeCacheSlots];
    size_t g_executableRangeCacheNext = 0;

    // Cached range checks are cleared whenever the module generation resets.
    void ClearExecutableRangeCache()
    {
        for ( auto& entry : g_executableRangeCache )
            entry = SExecutableRangeCacheEntry{};
        g_executableRangeCacheNext = 0;
    }

    bool LookupExecutableRangeCache( uintptr_t addr, bool& executableOut )
    {
        for ( const auto& entry : g_executableRangeCache )
        {
            if ( entry.size != 0 && addr >= entry.base && addr - entry.base < entry.size )
            {
                executableOut = entry.executable;
                return true;
            }
        }
        return false;
    }

    void StoreExecutableRangeCache( uintptr_t base, uintptr_t size, bool executable )
    {
        if ( base == 0 || size == 0 || base + size < base )
            return;
        SExecutableRangeCacheEntry& entry = g_executableRangeCache[g_executableRangeCacheNext];
        entry.base = base;
        entry.size = size;
        entry.executable = executable;
        g_executableRangeCacheNext = ( g_executableRangeCacheNext + 1 ) % kExecutableRangeCacheSlots;
    }

    // A slot that is about to be called must land on a committed page whose protection permits execution. Span
    // membership only says the address lies somewhere inside the module, which is equally true of the data that sits
    // between its code sections, and a __thiscall into such a page faults rather than being refused.
    bool IsExecutableAddress( uintptr_t addr )
    {
        if ( addr == 0 )
            return false;
        bool cachedExecutable = false;
        if ( LookupExecutableRangeCache( addr, cachedExecutable ) )
            return cachedExecutable;

        MEMORY_BASIC_INFORMATION mbi{};
        if ( VirtualQuery( reinterpret_cast<LPCVOID>( addr ), &mbi, sizeof( mbi ) ) != sizeof( mbi ) )
            return false;
        const DWORD protection = mbi.Protect & 0xFF;
        const bool executable =
            mbi.State == MEM_COMMIT &&
            ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) == 0 &&
            ( protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
              protection == PAGE_EXECUTE_WRITECOPY );
        StoreExecutableRangeCache(
            reinterpret_cast<uintptr_t>( mbi.BaseAddress ), static_cast<uintptr_t>( mbi.RegionSize ), executable );
        return executable;
    }

    bool DecodeRelJumpTarget( uintptr_t site, uintptr_t modBase, size_t modSize, uintptr_t& targetOut )
    {
        if ( !IsReadableMemory( site, 5 ) )
            return false;
        const auto* p = reinterpret_cast<const unsigned char*>( site );
        if ( p[0] != 0xE9 )
            return false;
        int32_t rel = 0;
        std::memcpy( &rel, p + 1, sizeof( rel ) );
        const uintptr_t tgt = static_cast<uintptr_t>( static_cast<intptr_t>( site + 5 ) + static_cast<intptr_t>( rel ) );
        if ( !IsAddressInSpan( tgt, modBase, modSize ) )
            return false;
        targetOut = tgt;
        return true;
    }

    bool DecodeRelCallTarget( uintptr_t site, uintptr_t modBase, size_t modSize, uintptr_t& targetOut )
    {
        if ( !IsReadableMemory( site, 5 ) )
            return false;
        const auto* p = reinterpret_cast<const unsigned char*>( site );
        if ( p[0] != 0xE8 )
            return false;
        int32_t rel = 0;
        std::memcpy( &rel, p + 1, sizeof( rel ) );
        const uintptr_t tgt = static_cast<uintptr_t>( static_cast<intptr_t>( site + 5 ) + static_cast<intptr_t>( rel ) );
        if ( !IsAddressInSpan( tgt, modBase, modSize ) )
            return false;
        targetOut = tgt;
        return true;
    }

    void FillIdentityMatrix( D3DMATRIX& out )
    {
        std::memset( &out, 0, sizeof( out ) );
        out._11 = 1.0f;
        out._22 = 1.0f;
        out._33 = 1.0f;
        out._44 = 1.0f;
    }

    void RwMatrixToD3DMatrix( const RwMatrix& rw, D3DMATRIX& out )
    {
        out._11 = rw.right.x; out._12 = rw.right.y; out._13 = rw.right.z;
        out._21 = rw.up.x;    out._22 = rw.up.y;    out._23 = rw.up.z;
        out._31 = rw.at.x;    out._32 = rw.at.y;    out._33 = rw.at.z;
        out._41 = rw.pos.x;   out._42 = rw.pos.y;   out._43 = rw.pos.z;
        std::memcpy( &out._14, &rw.flags, sizeof( float ) );
        std::memcpy( &out._24, &rw.pad1, sizeof( float ) );
        std::memcpy( &out._34, &rw.pad2, sizeof( float ) );
        std::memcpy( &out._44, &rw.pad3, sizeof( float ) );
    }

    const char* const g_szDepthConvertHLSL = R"(
Texture2D<float> txRevDepth : register(t0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VS(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}
float PS_R32F(VSOut i) : SV_Target
{
    float revZ = txRevDepth.Load(int3(int2(i.pos.xy), 0));
    return saturate(1.0f - revZ);
}
float4 PS_RGBA8(VSOut i) : SV_Target
{
    float revZ = txRevDepth.Load(int3(int2(i.pos.xy), 0));
    // Clamp strictly below 1.0 so far-plane sky pixels do not wrap via frac() to 0.0.
    float d = min(saturate(1.0f - revZ), 65534.0f / 65535.0f);
    float3 enc = frac(d * float3(1.0f, 255.0f, 65025.0f));
    enc -= enc.yzx * float2(1.0f / 255.0f, 0.0f).xxy;
    return float4(enc, 1.0f);
}
)";

    const char* const g_szD3D9DepthR32FPS = R"(
sampler2D sDepth : register(s0);
void PS(float2 uv : TEXCOORD0, out float4 color : COLOR0, out float depth : DEPTH)
{
    color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    depth = saturate(tex2D(sDepth, uv).r);
}
)";

    const char* const g_szD3D9DepthRGBA8PS = R"(
sampler2D sDepth : register(s0);
void PS(float2 uv : TEXCOORD0, out float4 color : COLOR0, out float depth : DEPTH)
{
    float3 c = tex2D(sDepth, uv).rgb;
    color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    depth = saturate(dot(c, float3(1.0f, 1.0f / 255.0f, 1.0f / 65025.0f)));
}
)";
} // namespace

CMtaBridge::~CMtaBridge()
{
    Shutdown();
}

CMtaBridge* CMtaBridge::GetActiveBridge()
{
    return g_pActiveMtaBridge;
}

// MTA's Debug configuration appends a _d suffix to its module names, so both spellings are tried.
static HMODULE GetMtaModule( const char* szReleaseName, const char* szDebugName )
{
    HMODULE hModule = GetModuleHandleA( szReleaseName );
    if ( hModule == nullptr )
        hModule = GetModuleHandleA( szDebugName );
    return hModule;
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
    ReleaseInterface( m_pPointSampler11 );
    ReleaseInterface( m_pOpaqueBlend11 );
    ReleaseInterface( m_pNoDepthState11 );
    ReleaseInterface( m_pNoCullState11 );
    ReleaseInterface( m_pFullscreenVS11 );
    ReleaseInterface( m_pDepthConvertPS11 );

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
    m_bDepthUploadStateReported = false;
    m_bPresentStateRestoreFailedReported = false;
    m_bPresentStateReadFailedReported = false;
    m_bSequenceStateReadFailedReported = false;
    m_bSequenceReadbackFailedReported = false;
    m_bCleanPassStateReported = false;
    m_bPassDepthSurfaceReported = false;
    m_bEntityCallbackOrderRecorded = false;
    m_bEntityCallbacksUndecidedReported = false;
    m_bWindowRefusalReported = false;
    m_bDeviceBackBufferReported = false;
    m_bTargetBindReported = false;
    m_bDepthAttachRefusedReported = false;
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
    if ( !bFactoryExtended )
        ReleaseInterface( pFactory9Ex );

    HRESULT hr = E_FAIL;
    bool bDeviceExtended = false;
    bool bManagedCarried = false;
    if ( bFactoryExtended )
    {
        IDirect3DDevice9Ex* pDevice9Ex = nullptr;
        hr = pFactory9Ex->CreateDeviceEx( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_hWnd, dwBehaviorFlags, &parameters,
                                          nullptr, &pDevice9Ex );
        ReleaseInterface( pFactory9Ex );
        if ( SUCCEEDED( hr ) && pDevice9Ex != nullptr )
        {
            m_pDevice9 = pDevice9Ex;
            bDeviceExtended = true;

            // The game asks for the managed pool, so the capability this device is kept for is measured, not assumed.
            // 4x4 and released at once: the pool is on trial, not the format or the size.
            IDirect3DTexture9* pProbe = nullptr;
            bManagedCarried =
                SUCCEEDED( m_pDevice9->CreateTexture( 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pProbe, nullptr ) ) &&
                pProbe != nullptr;
            ReleaseInterface( pProbe );
            if ( !bManagedCarried )
            {
                // Dropped rather than kept: this device would leave the game's textures uncreated, so the plain create runs.
                ReleaseInterface( m_pDevice9 );
            }
        }
        else
        {
            ReleaseInterface( pDevice9Ex );
        }
    }

    if ( m_pDevice9 == nullptr )
        hr = m_pD3D9->CreateDevice( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_hWnd, dwBehaviorFlags, &parameters,
                                    &m_pDevice9 );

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
    // This line states only what the device create established. Whether the share opens is settled in CreateTargets
    // below it, which names the route that actually runs, because the share refuses itself silently after here.
    char message[224];
    if ( bManagedCarried )
        snprintf( message, sizeof( message ), "MTA bridge: the Direct3D 9 device came from the extended interface and "
                                              "carries managed textures, so the frame can be shared with the 11 side" );
    else
        snprintf( message, sizeof( message ),
                  "MTA bridge: the Direct3D 9 device came from the plain create, so no managed-texture capability was "
                  "measured on it (%s)",
                  bDeviceExtended ? "the extended device refused a managed texture"
                                  : ( bFactoryExtended ? "the extended interface created no device"
                                                       : "the factory offered no extended interface of its own" ) );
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
    parameters.Flags = 0;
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
        m_pDevice9->GetDepthStencilSurface( &m_pDefaultDSV9 );

    // A fresh surface holds whatever the driver left in that memory. Full-screen hardware-Z draws test against it, so
    // it is cleared once here rather than being read as depth.
    if ( m_pDefaultDSV9 != nullptr )
        m_pDevice9->Clear( 0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0 );

    // Shared first, because it is the route with no system memory in it. It refuses itself when the device or the format
    // cant carry it, so the readback only runs when sharing is impossible.
    m_bShared = CreateSharedTarget();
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

    // A share is a 9Ex feature. A plain device answers no here and the readback takes over. The interface has to belong
    // to the device the factory handed out, the same test the factory above makes: a forwarded one is not this device.
    IDirect3DDevice9Ex* pDevice9Ex = nullptr;
    const bool bDeviceExtended =
        SUCCEEDED( m_pDevice9->QueryInterface( __uuidof( IDirect3DDevice9Ex ), reinterpret_cast<void**>( &pDevice9Ex ) ) ) &&
        pDevice9Ex != nullptr && static_cast<IDirect3DDevice9*>( pDevice9Ex ) == m_pDevice9;
    ReleaseInterface( pDevice9Ex );
    if ( !bDeviceExtended )
        return false;

    // The interface code allocates managed textures on this device, and an extended one may refuse them. Measured here
    // as well as at the create, because this is where the share is decided and either create can reach it.
    IDirect3DTexture9* pProbe = nullptr;
    const bool bManagedCarried =
        SUCCEEDED( m_pDevice9->CreateTexture( 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pProbe, nullptr ) ) &&
        pProbe != nullptr;
    ReleaseInterface( pProbe );
    if ( !bManagedCarried )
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
    m_bSwizzle = false;
    return true;
}

bool CMtaBridge::CreateReadbackTarget()
{
    D3D11_TEXTURE2D_DESC stagingDescription{};
    m_pBackBuffer->GetDesc( &stagingDescription );

    // The copy swaps channels by byte position, so only the four channel formats it knows can be read.
    switch ( stagingDescription.Format )
    {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            break;
        default:
            MtaDebugError( "MTA bridge: the frame format is not one the copy route can read, presenting through the swap chain instead" );
            return false;
    }

    stagingDescription.Usage = D3D11_USAGE_STAGING;
    stagingDescription.BindFlags = 0;
    stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDescription.MiscFlags = 0;

    if ( FAILED( m_pDevice->CreateTexture2D( &stagingDescription, nullptr, &m_pStaging ) ) || m_pStaging == nullptr )
    {
        // Cleared here too, so no exit leaves it set.
        MtaDebugError( "MTA bridge: the frame copy target could not be created" );
        ReleaseInterface( m_pStaging );
        return false;
    }

    // Same byte order as the frame means no channel work, otherwise the outer channels are swapped.
    const bool bFrameIsRedFirst = stagingDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM || stagingDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    // Asks about the texture with no usage flags, which is the managed fallback shape below.
    const bool bWideOrderAvailable = SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
                                                                              D3DRTYPE_TEXTURE, D3DFMT_A8B8G8R8 ) );

    m_TextureFormat = bWideOrderAvailable ? D3DFMT_A8B8G8R8 : D3DFMT_A8R8G8B8;

    const bool bTextureIsRedFirst = m_TextureFormat == D3DFMT_A8B8G8R8;
    m_bSwizzle = bFrameIsRedFirst != bTextureIsRedFirst;

    // Dynamic first, managed only as fallback: a managed lock goes through system memory before the card sees it.
    const bool bDynamicCarried = SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                        D3DUSAGE_DYNAMIC, D3DRTYPE_TEXTURE, m_TextureFormat ) );
    bool bDynamic = false;
    if ( bDynamicCarried )
    {
        bDynamic = SUCCEEDED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, D3DUSAGE_DYNAMIC, m_TextureFormat,
                                                         D3DPOOL_DEFAULT, &m_pTexture9, nullptr ) ) &&
                   m_pTexture9 != nullptr;
        if ( !bDynamic )
            ReleaseInterface( m_pTexture9 );
    }
    if ( !bDynamic )
    {
        if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, m_TextureFormat, D3DPOOL_MANAGED,
                                                &m_pTexture9, nullptr ) ) || m_pTexture9 == nullptr )
        {
            // Cleared too, so no exit leaves it set. MTA's wrapper stores nothing on failure, so this is hygiene.
            MtaDebugError( "MTA bridge: the frame texture could not be created" );
            ReleaseInterface( m_pTexture9 );
            ReleaseInterface( m_pStaging );
            m_bFrameTextureDynamic = false;
            return false;
        }
    }
    m_bFrameTextureDynamic = bDynamic;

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
    return true;
}

void CMtaBridge::NoteRequestedVSync( bool bVSync )
{
    if ( bVSync == m_bRequestedVSync )
        return;

    m_bRequestedVSync = bVSync;

    // The interval in force is the one being asked for, so nothing is left to apply. This runs only on a frame that
    // reached the present, so no reset is outstanding and the interval here is the one the live device was built with.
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

    // D3D_OK means there is nothing to recover, and only a device asking for a reset may be reset. Resetting a healthy
    // one would discard every default-pool resource the game holds without anything being lost in the first place.
    if ( hrCooperative == D3D_OK )
    {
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

    // The flag is cleared only once the rebuild it authorises has succeeded. Clearing it first made a refused rebuild the
    // one state the retry machinery cannot leave: not lost, no targets, and nothing that re-arms the retry, because the
    // only caller of this function is gated on the flag. ResetD3D9 reports its own failures and this one must too, else
    // the terminal state is silent while producing the same symptom as a stall.
    if ( !CreateTargets() )
    {
        m_bDeviceLost = true;
        if ( !m_bTargetRebuildReported )
        {
            m_bTargetRebuildReported = MtaDebugError( "MTA bridge: the device reset succeeded but the targets could not be rebuilt, so the "
                                                      "frame is refused and the rebuild is retried" );
        }
        return false;
    }

    m_bTargetRebuildReported = false;
    m_bDeviceLost = false;
    return true;
}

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
    m_bFrameClearReported                   = false;
    m_bPresentRefusedReported               = false;
    m_bTargetRebuildReported                = false;
    m_bWindowGateSkippedReported            = false;
    m_bStateRestoreFailedReported           = false;
    m_bSequenceBracketFailedReported        = false;
    m_bDepthUploadStateReported             = false;
    m_bDepthUploadStateReadReported         = false;
    m_bTransformRestoreFailedReported       = false;
    m_bPresentStateRestoreFailedReported    = false;
    m_bPresentStateReadFailedReported       = false;
    m_bSequenceStateReadFailedReported      = false;
    m_bSequenceReadbackFailedReported       = false;
    m_bCleanPassStateReported               = false;
    m_bPassDepthSurfaceReported             = false;
    m_bEntityCallbacksUndecidedReported     = false;
}

void CMtaBridge::ReleaseTargets()
{
    CMtaShaderBridge::Instance().OnD3D9Reset();
    ReleaseInterface( m_pSavedSceneDepthTex9 );
    ReleaseInterface( m_pDefaultDSV9 );
    ReleaseInterface( m_pReadbackSurf9 );
    ReleaseInterface( m_pTexture9 );
    m_bFrameTextureDynamic = false;
    // After the 9 side: the share is what that texture was opened on, so the opener goes first.
    ReleaseInterface( m_pShared );
    ReleaseInterface( m_pStaging );
    ReleaseInterface( m_pBackBuffer );
    // Released here too: recovery skips the depth group's release. The depth format record stays to gate its rebuild.
    ReleaseInterface( m_pDepthUploadTex9 );
    m_bDepthUploadDynamic = false;
    m_bDepthShared11 = false;
    m_TextureFormat = D3DFMT_UNKNOWN;
    m_bSwizzle = false;
    // Cleared with the share, so the frame branch never answers for a texture that no longer exists.
    m_bShared = false;
    m_bTextureHasFrame = false;
    ResetReportFlags();
}

void CMtaBridge::ReleaseDepthTargets()
{
    ReleaseInterface( m_pDepthConvertSRV11 );
    ReleaseInterface( m_pDepthConvertRTV11 );
    ReleaseInterface( m_pDepthConvertRT11 );
    ReleaseInterface( m_pDepthStaging11 );
    ReleaseInterface( m_pDepthUploadTex9 );
    m_bDepthUploadDynamic = false;
    m_bDepthShared11 = false;
    m_DepthUploadFormat9 = D3DFMT_UNKNOWN;
}

void CMtaBridge::ClearResolvedRuntime()
{
    ClearExecutableRangeCache();
    m_ppPreRenderSkyHandler = nullptr;
    m_ppPreFxHandler = nullptr;
    m_ppPostColorFilterHandler = nullptr;
    m_ppPreHudHandler = nullptr;
    m_pfnEntityRenderPre = nullptr;
    m_pfnEntityRenderPost = nullptr;
    m_multiBase = 0;
    m_multiSize = 0;
    // The module cache goes with its spans: the probe fails first on a module that unloaded, forcing a fresh lookup.
    m_hMultiModule = nullptr;
    m_hCoreModule = nullptr;
    m_hGameModule = nullptr;
    m_hClientModule = nullptr;
    m_bModulesCached = false;
    m_coreBase = 0;
    m_coreSize = 0;
    m_clientBase = 0;
    m_clientSize = 0;
    m_pResolvedHandlerSlot = nullptr;
    m_bEntityRenderHookPresent = false;
    m_pCore = nullptr;
    m_pGame = nullptr;
    m_pGraphics = nullptr;
    m_pRenderItemMgr = nullptr;
    m_pRenderWare = nullptr;
    m_pfnApplyShaderParams = nullptr;
    m_pfnApplyCommonHandles = nullptr;
    m_pfnApplyMappedHandles = nullptr;
    m_pfnEffectBegin = nullptr;
    m_pfnEffectEnd = nullptr;
    // The stub contents do not change while the modules stay loaded, but a resolve that runs again after they were
    // reloaded is a new decision and gets its own record rather than being suppressed by the previous one.
    m_bEntityCallbackOrderRecorded = false;
    m_bEntityCallbacksUndecidedReported = false;
    // The next probe is a new attempt, so its verdict gets a record of its own. Without this the retry that follows a
    // device loss resolved silently, and the caller learned of the miss only through whatever the absent hook did.
    m_bResolveOutcomeReported = false;
    m_bClientModulePendingReported = false;
    m_bRuntimeHooksChecked = false;
}

// Locates the two calls a shader draw makes into the effect wrapper. Both are entered with the wrapper in ecx, read the
// effect pointer at +3C, and hand the call straight on, which is what separates them from the parameter passes called
// before them. They are taken in call order, so a build that does not keep the wrapper entry points in one adjacent
// block still resolves.
static bool FindEffectWrapCallPair( uintptr_t fnAddr, size_t maxBytes, uintptr_t coreBase, size_t coreSize,
                                    uintptr_t& outBegin, uintptr_t& outEnd )
{
    outBegin = 0;
    outEnd = 0;

    if ( !IsAddressInSpan( fnAddr, coreBase, coreSize ) || !IsReadableMemory( fnAddr, maxBytes ) )
        return false;

    const auto* code = reinterpret_cast<const unsigned char*>( fnAddr );
    for ( size_t i = 0; i + 5 <= maxBytes && outEnd == 0; ++i )
    {
        if ( code[i] != 0xE8 )
            continue;

        uintptr_t target = 0;
        if ( !DecodeRelCallTarget( fnAddr + i, coreBase, coreSize, target ) || target == outBegin )
            continue;
        if ( !IsReadableMemory( target, 16 ) )
            continue;

        const auto* callee = reinterpret_cast<const unsigned char*>( target );
        if ( callee[0] != 0x55 || callee[1] != 0x8B || callee[2] != 0xEC )
            continue;

        bool handsOff = false;
        for ( size_t k = 3; k + 4 <= 16; ++k )
        {
            if ( callee[k] == 0x8B && callee[k + 1] == 0x49 && callee[k + 2] == 0x3C &&
                 ( callee[k + 3] == 0xE9 || callee[k + 3] == 0xE8 ) )
            {
                handsOff = true;
                break;
            }
        }
        if ( !handsOff )
            continue;

        if ( outBegin == 0 )
            outBegin = target;
        else
            outEnd = target;
    }

    if ( outBegin != 0 && outEnd != 0 )
        return true;

    outBegin = 0;
    outEnd = 0;
    return false;
}

bool CMtaBridge::ResolveMtaRuntime()
{
    if ( !IsMtaRuntimePresent() )
    {
        ClearResolvedRuntime();
        return false;
    }

    // The 4 lookups and both spans hold while the modules stay loaded, and the probe above notices when they dont.
    if ( !m_bModulesCached )
    {
        m_hMultiModule = GetMtaModule( "multiplayer_sa.dll", "multiplayer_sa_d.dll" );
        m_hCoreModule = GetMtaModule( "core.dll", "core_d.dll" );
        m_hGameModule = GetMtaModule( "game_sa.dll", "game_sa_d.dll" );
        m_hClientModule = GetMtaModule( "client.dll", "client_d.dll" );
        // Cache only when all 4 modules are present; the presence probe cant catch a client.dll still arriving.
        if ( m_hMultiModule != nullptr && m_hCoreModule != nullptr && m_hGameModule != nullptr && m_hClientModule != nullptr )
            m_bModulesCached = true;
    }
    HMODULE hMulti = m_hMultiModule;
    HMODULE hCore = m_hCoreModule;
    HMODULE hGame = m_hGameModule;
    HMODULE hClient = m_hClientModule;

    uintptr_t multiBase = 0, coreBase = 0, gameBase = 0, clientBase = 0;
    size_t multiSize = 0, coreSize = 0, gameSize = 0, clientSize = 0;
    if ( m_multiBase == 0 )
    {
        uintptr_t derivedMultiBase = 0, derivedCoreBase = 0;
        size_t derivedMultiSize = 0, derivedCoreSize = 0;
        if ( !GetModuleSpan( hMulti, derivedMultiBase, derivedMultiSize ) ||
             !GetModuleSpan( hCore, derivedCoreBase, derivedCoreSize ) )
        {
            ClearResolvedRuntime();
            return false;
        }
        m_multiBase = derivedMultiBase;
        m_multiSize = derivedMultiSize;
        m_coreBase = derivedCoreBase;
        m_coreSize = derivedCoreSize;
    }
    multiBase = m_multiBase;
    multiSize = m_multiSize;
    coreBase = m_coreBase;
    coreSize = m_coreSize;

    // Presence only: hook present means the pre is alpha-override only, absent means it is the only notification.
    {
        // Re-derived on every resolve, so a stub replaced later cant leave the flag set on the old one.
        uintptr_t entityStub = 0;
        bool bEntityRenderHookPresent = false;
        if ( DecodeRelJumpTarget( GTA_ENTITY_RENDER_HOOK, multiBase, multiSize, entityStub ) &&
             IsReadableMemory( entityStub, 64 ) )
        {
            const auto *entityCode = reinterpret_cast<const unsigned char *>( entityStub );
            // Require the non-road stub pair (pushad, push [esp+24h] call), so a foreign jump cant pose as MTA's hook.
            for ( size_t i = 0; i + 6 <= 64; ++i )
            {
                if ( entityCode[i] == 0x60 && entityCode[i + 1] == 0xFF && entityCode[i + 2] == 0x74 &&
                     entityCode[i + 3] == 0x24 && entityCode[i + 4] == 0x24 && entityCode[i + 5] == 0xE8 )
                {
                    bEntityRenderHookPresent = true;
                    break;
                }
            }
        }
        m_bEntityRenderHookPresent = bEntityRenderHookPresent;
    }

    // Helper: decode pushad + handler-slot check inside multiplayer_sa naked hook stubs.
    auto resolveHookHandlerSlot = [multiBase, multiSize]( UINT_PTR gtaAddr ) -> TMtaVoidHandler*
    {
        uintptr_t stub = 0;
        if ( !DecodeRelJumpTarget( gtaAddr, multiBase, multiSize, stub ) || !IsReadableMemory( stub, 64 ) )
            return nullptr;
        const auto* code = reinterpret_cast<const unsigned char*>( stub );
        for ( size_t i = 0; i + 12 <= 56; ++i )
        {
            // Matches: 83 3D <slot32> 00 74 <disp> FF 15 <slot32>
            if ( code[i] == 0x83 && code[i + 1] == 0x3D && code[i + 6] == 0x00 &&
                 code[i + 7] == 0x74 && code[i + 9] == 0xFF && code[i + 10] == 0x15 )
            {
                uintptr_t s1 = 0, s2 = 0;
                std::memcpy( &s1, code + i + 2, sizeof( uint32_t ) );
                std::memcpy( &s2, code + i + 11, sizeof( uint32_t ) );
                if ( s1 == s2 && IsAddressInSpan( s1, multiBase, multiSize ) && IsReadableMemory( s1, sizeof( void* ) ) )
                    return reinterpret_cast<TMtaVoidHandler*>( s1 );
            }
        }
        return nullptr;
    };

    if ( m_ppPreRenderSkyHandler == nullptr )
    {
        uintptr_t stub = 0;
        if ( DecodeRelJumpTarget( GTA_CLOUDS_SKY_HOOK, multiBase, multiSize, stub ) && IsReadableMemory( stub, 16 ) )
        {
            const auto* code = reinterpret_cast<const unsigned char*>( stub );
            if ( code[0] == 0x60 )
            {
                uintptr_t onSky = 0;
                if ( DecodeRelCallTarget( stub + 1, multiBase, multiSize, onSky ) && IsReadableMemory( onSky, 12 ) )
                {
                    const auto* fn = reinterpret_cast<const unsigned char*>( onSky );
                    if ( fn[0] == 0xA1 )
                    {
                        uint32_t slot = 0;
                        std::memcpy( &slot, fn + 1, sizeof( slot ) );
                        if ( IsAddressInSpan( slot, multiBase, multiSize ) && IsReadableMemory( slot, sizeof( void* ) ) )
                            m_ppPreRenderSkyHandler = reinterpret_cast<TMtaVoidHandler*>( static_cast<uintptr_t>( slot ) );
                    }
                }
            }
        }
    }

    if ( m_ppPreFxHandler == nullptr )
        m_ppPreFxHandler = resolveHookHandlerSlot( GTA_PREFX_HOOK );
    if ( m_ppPostColorFilterHandler == nullptr )
        m_ppPostColorFilterHandler = resolveHookHandlerSlot( GTA_POST_CF_HOOK );
    if ( m_ppPreHudHandler == nullptr )
        m_ppPreHudHandler = resolveHookHandlerSlot( GTA_PREHUD_HOOK );

    if ( m_pfnEntityRenderPre == nullptr || m_pfnEntityRenderPost == nullptr )
    {
        uintptr_t stub = 0;
        if ( DecodeRelJumpTarget( GTA_RENDER_NONROAD_HOOK, multiBase, multiSize, stub ) && IsReadableMemory( stub, 80 ) )
        {
            const auto* code = reinterpret_cast<const unsigned char*>( stub );
            // Both entries are resolved before either is stored, because order in the stub is the only thing that tells
            // them apart. Storing the first match and leaving the other null made the next scan hand that same first
            // match to the second slot, which swapped the two callbacks for every frame after the partial resolve.
            uintptr_t found[2] = { 0, 0 };
            size_t foundCount = 0;
            for ( size_t i = 0; i + 10 <= 70 && foundCount < 2; ++i )
            {
                if ( code[i] == 0x60 && code[i + 1] == 0xFF && code[i + 2] == 0x74 &&
                     code[i + 3] == 0x24 && code[i + 4] == 0x24 && code[i + 5] == 0xE8 )
                {
                    uintptr_t target = 0;
                    if ( DecodeRelCallTarget( stub + i + 5, multiBase, multiSize, target ) )
                        found[foundCount++] = target;
                }
            }
            if ( foundCount == 2 && found[0] != found[1] &&
                 IsExecutableAddress( found[0] ) && IsExecutableAddress( found[1] ) )
            {
                m_pfnEntityRenderPre = reinterpret_cast<TMtaEntityPreFn>( found[0] );
                m_pfnEntityRenderPost = reinterpret_cast<TMtaEntityPostFn>( found[1] );
                if ( !m_bEntityCallbackOrderRecorded )
                {
                    // Recorded because the assignment rests on call order and on nothing else, so a stub whose two
                    // calls were reordered would read exactly like a correct one.
                    m_bEntityCallbackOrderRecorded = MtaDebugRecord( "MTA bridge: the entity pre and post callbacks were told apart by the order "
                                           "their calls appear in the non-road stub, which is the only evidence the scan "
                                           "has for which is which" );
                }
            }
            else if ( foundCount >= 1 && !m_bEntityCallbacksUndecidedReported )
            {
                // One match, or two that name one address, cannot say which is pre and which is post, so neither is
                // stored and the scan runs again on a later frame. Told once, and only when the stub was reached.
                m_bEntityCallbacksUndecidedReported = MtaDebugRecord( "MTA bridge: the non-road stub did not yield two distinct callbacks, so the entity "
                                       "passes stay unbridged rather than being guessed from a single match" );
            }
        }
    }

    // Resolve internal core DrawIndexedPrimitive shader helpers from device9 vtable[82].
    // Supports both direct 56 53 E8 -> OnDIP and CProxyDirect3DDevice9 -> E8 midFn -> 56 53 E8 -> DrawIndexedPrimitiveShader.
    if ( m_pfnApplyShaderParams == nullptr && m_pDevice9 != nullptr && IsReadableMemory( reinterpret_cast<uintptr_t>( m_pDevice9 ), sizeof( void* ) ) )
    {
        auto tryResolveFromShaderFn = [this, coreBase, coreSize]( uintptr_t shaderFn ) -> bool
        {
            if ( !IsAddressInSpan( shaderFn, coreBase, coreSize ) || !IsReadableMemory( shaderFn, 0x380 ) )
                return false;
            const auto* dipCode = reinterpret_cast<const unsigned char*>( shaderFn );
            for ( size_t i = 0; i + 22 <= 0x360; ++i )
            {
                if ( dipCode[i] == 0x8B && dipCode[i + 1] == 0xCE && dipCode[i + 2] == 0xE8 &&
                     dipCode[i + 7] == 0x8B && dipCode[i + 8] == 0xCB && dipCode[i + 9] == 0xE8 &&
                     dipCode[i + 14] == 0x8B && dipCode[i + 15] == 0xCB && dipCode[i + 16] == 0xE8 )
                {
                    uintptr_t applyParams = 0, applyCommon = 0, applyMapped = 0;
                    if ( DecodeRelCallTarget( shaderFn + i + 2, coreBase, coreSize, applyParams ) &&
                         DecodeRelCallTarget( shaderFn + i + 9, coreBase, coreSize, applyCommon ) &&
                         DecodeRelCallTarget( shaderFn + i + 16, coreBase, coreSize, applyMapped ) )
                    {
                        if ( IsAddressInSpan( applyCommon, coreBase, coreSize ) && IsReadableMemory( applyCommon, 0x48 ) )
                        {
                            const auto* ew = reinterpret_cast<const unsigned char*>( applyCommon );
                            if ( ew[0] == 0x8B && ew[1] == 0x49 && ew[2] == 0x3C && ew[3] == 0xE9 &&
                                 applyMapped == applyCommon + 0x10 &&
                                 ew[0x10] == 0x8B && ew[0x11] == 0x49 && ew[0x12] == 0x3C && ew[0x13] == 0xE9 &&
                                 ew[0x20] == 0x55 && ew[0x21] == 0x8B && ew[0x22] == 0xEC && ew[0x23] == 0x8B && ew[0x24] == 0x49 && ew[0x25] == 0x3C &&
                                 ew[0x30] == 0x55 && ew[0x31] == 0x8B && ew[0x32] == 0xEC && ew[0x33] == 0x8B && ew[0x34] == 0x49 && ew[0x35] == 0x3C )
                            {
                                m_pfnApplyShaderParams = reinterpret_cast<void*>( applyParams );
                                m_pfnApplyCommonHandles = reinterpret_cast<void*>( applyCommon );
                                m_pfnApplyMappedHandles = reinterpret_cast<void*>( applyMapped );
                                m_pfnEffectBegin = reinterpret_cast<void*>( applyCommon + 0x20 );
                                m_pfnEffectEnd = reinterpret_cast<void*>( applyCommon + 0x30 );
                                return true;
                            }
                        }

                        // The offsets above hold only while the four entry points sit in one adjacent block, which a
                        // debug build does not arrange. The wrapper's two calls are located from their own call sites
                        // instead, so the draw can still be bridged when the block layout cannot be confirmed.
                        uintptr_t wrapBegin = 0, wrapEnd = 0;
                        if ( FindEffectWrapCallPair( shaderFn, 0x360, coreBase, coreSize, wrapBegin, wrapEnd ) )
                        {
                            m_pfnApplyShaderParams = reinterpret_cast<void*>( applyParams );
                            m_pfnApplyCommonHandles = reinterpret_cast<void*>( applyCommon );
                            m_pfnApplyMappedHandles = reinterpret_cast<void*>( applyMapped );
                            m_pfnEffectBegin = reinterpret_cast<void*>( wrapBegin );
                            m_pfnEffectEnd = reinterpret_cast<void*>( wrapEnd );
                            return true;
                        }
                        break;
                    }
                }
            }
            return false;
        };

        auto scanFunctionForShaderDraw = [coreBase, coreSize, &tryResolveFromShaderFn]( uintptr_t fnAddr, size_t maxBytes ) -> bool
        {
            if ( !IsAddressInSpan( fnAddr, coreBase, coreSize ) || !IsReadableMemory( fnAddr, maxBytes ) )
                return false;
            const auto* code = reinterpret_cast<const unsigned char*>( fnAddr );
            for ( size_t i = 0; i + 10 <= maxBytes; ++i )
            {
                if ( code[i] == 0x56 && code[i + 1] == 0x53 && code[i + 2] == 0xE8 )
                {
                    uintptr_t candidate = 0;
                    if ( DecodeRelCallTarget( fnAddr + i + 2, coreBase, coreSize, candidate ) &&
                         tryResolveFromShaderFn( candidate ) )
                    {
                        return true;
                    }
                }
            }
            return tryResolveFromShaderFn( fnAddr );
        };

        const uintptr_t* devVtbl = *reinterpret_cast<const uintptr_t* const*>( m_pDevice9 );
        if ( IsReadableMemory( reinterpret_cast<uintptr_t>( devVtbl ), 85 * sizeof( void* ) ) )
        {
            const uintptr_t dipFn = devVtbl[82];
            if ( IsAddressInSpan( dipFn, coreBase, coreSize ) && IsReadableMemory( dipFn, 0x100 ) )
            {
                if ( !scanFunctionForShaderDraw( dipFn, 0x100 ) )
                {
                    const auto* code = reinterpret_cast<const unsigned char*>( dipFn );
                    for ( size_t i = 0; i + 5 <= 0x100; ++i )
                    {
                        if ( code[i] == 0xE8 )
                        {
                            uintptr_t midFn = 0;
                            if ( DecodeRelCallTarget( dipFn + i, coreBase, coreSize, midFn ) &&
                                 scanFunctionForShaderDraw( midFn, 0x240 ) )
                            {
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    // Resolve CCore safely from client.dll's registered handler stub when a session is active.
    if ( m_clientBase == 0 )
    {
        uintptr_t derivedClientBase = 0;
        size_t derivedClientSize = 0;
        if ( !GetModuleSpan( hClient, derivedClientBase, derivedClientSize ) )
        {
            m_pCore = nullptr;
            m_pGame = nullptr;
            m_pGraphics = nullptr;
            m_pRenderItemMgr = nullptr;
            m_pRenderWare = nullptr;
            m_bRuntimeHooksChecked = true;
            // Drop only the module and range caches so the next resolve retries; ClearResolvedRuntime would re-arm the outcome record.
            m_bModulesCached = false;
            ClearExecutableRangeCache();
            if ( !m_bClientModulePendingReported )
            {
                m_bClientModulePendingReported = MtaDebugRecord( "MTA bridge: client.dll was found but its address range could not be read yet, so "
                                       "the effect passes stay unbridged until a later frame resolves it" );
            }
            return false;
        }
        m_clientBase = derivedClientBase;
        m_clientSize = derivedClientSize;
    }
    clientBase = m_clientBase;
    clientSize = m_clientSize;

    auto readHandlerFn = [clientBase, clientSize]( TMtaVoidHandler* ppHandler ) -> uintptr_t
    {
        if ( ppHandler == nullptr || !IsReadableMemory( reinterpret_cast<uintptr_t>( ppHandler ), sizeof( void* ) ) )
            return 0;
        const uintptr_t fn = reinterpret_cast<uintptr_t>( *ppHandler );
        if ( !IsAddressInSpan( fn, clientBase, clientSize ) || !IsReadableMemory( fn, 24 ) )
            return 0;
        return fn;
    };

    // Kept as the slot, not the handler: the session clears handlers, and a cleared slot stops the harvest. A zero is never cached.
    uintptr_t handlerFn = 0;
    if ( m_pResolvedHandlerSlot != nullptr )
        handlerFn = readHandlerFn( static_cast<TMtaVoidHandler*>( m_pResolvedHandlerSlot ) );
    // A null read from the pinned slot means the session cleared it, so unpin and re-read all 3; report only if none remain.
    if ( handlerFn == 0 )
    {
        m_pResolvedHandlerSlot = nullptr;
        TMtaVoidHandler* candidates[3] = { m_ppPreHudHandler, m_ppPostColorFilterHandler, m_ppPreFxHandler };
        for ( int i = 0; i < 3; ++i )
        {
            handlerFn = readHandlerFn( candidates[i] );
            if ( handlerFn != 0 )
            {
                m_pResolvedHandlerSlot = candidates[i];
                break;
            }
        }
    }

    if ( handlerFn == 0 )
    {
        m_pCore = nullptr;
        m_pGame = nullptr;
        m_pGraphics = nullptr;
        m_pRenderItemMgr = nullptr;
        m_pRenderWare = nullptr;
        m_bRuntimeHooksChecked = true;
        if ( !m_bResolveOutcomeReported )
        {
            m_bResolveOutcomeReported = MtaDebugError( "MTA bridge: client.dll is loaded but no PreHud, PostColorFilter or PreFx handler could be read, so MTA effect passes stay unbridged" );
        }
        return false;
    }

    if ( m_pCore == nullptr )
    {
        const auto* stub = reinterpret_cast<const unsigned char*>( handlerFn );
        // Matches: 8B 0D <g_pCore> 8B 01 FF (A0|60|50|90) ...
        if ( stub[0] == 0x8B && stub[1] == 0x0D && stub[6] == 0x8B && stub[7] == 0x01 && stub[8] == 0xFF )
        {
            uint32_t gCoreAddr = 0;
            std::memcpy( &gCoreAddr, stub + 2, sizeof( gCoreAddr ) );
            if ( IsAddressInSpan( gCoreAddr, clientBase, clientSize ) && IsReadableMemory( gCoreAddr, sizeof( void* ) ) )
            {
                void* pCore = *reinterpret_cast<void* const*>( static_cast<uintptr_t>( gCoreAddr ) );
                if ( IsReadableMemory( reinterpret_cast<uintptr_t>( pCore ), sizeof( void* ) ) )
                {
                    const uintptr_t* coreVtbl = *reinterpret_cast<const uintptr_t* const*>( pCore );
                    // Each slot below is read out of a foreign vtable and then called, so each is tested for the property
                    // a call needs: inside the module that owns the vtable, and on a page that may be entered. The
                    // version call is the one slot no result of its own can gate, because it produces the value the gate
                    // would use, so the two tests above are what stand in front of it and the remaining four are called
                    // only after it has answered.
                    if ( IsReadableMemory( reinterpret_cast<uintptr_t>( coreVtbl ), 10 * sizeof( void* ) ) &&
                         IsAddressInSpan( coreVtbl[0], coreBase, coreSize ) && IsExecutableAddress( coreVtbl[0] ) &&
                         IsAddressInSpan( coreVtbl[3], coreBase, coreSize ) && IsExecutableAddress( coreVtbl[3] ) &&
                         IsAddressInSpan( coreVtbl[4], coreBase, coreSize ) && IsExecutableAddress( coreVtbl[4] ) )
                    {
                        using TGetVersionFn = int ( __thiscall * )( void* );
                        using TGetPtrFn = void* ( __thiscall * )( void* );
                        const int ver = reinterpret_cast<TGetVersionFn>( coreVtbl[0] )( pCore );
                        if ( ver >= 1 )
                        {
                            void* pGame = reinterpret_cast<TGetPtrFn>( coreVtbl[3] )( pCore );
                            void* pGraphics = reinterpret_cast<TGetPtrFn>( coreVtbl[4] )( pCore );
                            void* pRim = nullptr;
                            void* pRw = nullptr;

                            if ( pGraphics != nullptr && IsReadableMemory( reinterpret_cast<uintptr_t>( pGraphics ), sizeof( void* ) ) )
                            {
                                const uintptr_t* gfxVtbl = *reinterpret_cast<const uintptr_t* const*>( pGraphics );
                                if ( IsReadableMemory( reinterpret_cast<uintptr_t>( gfxVtbl ), 42 * sizeof( void* ) ) &&
                                     IsAddressInSpan( gfxVtbl[39], coreBase, coreSize ) && IsExecutableAddress( gfxVtbl[39] ) )
                                {
                                    pRim = reinterpret_cast<TGetPtrFn>( gfxVtbl[39] )( pGraphics );
                                }
                            }
                            if ( pGame != nullptr && GetModuleSpan( hGame, gameBase, gameSize ) &&
                                 IsReadableMemory( reinterpret_cast<uintptr_t>( pGame ), sizeof( void* ) ) )
                            {
                                const uintptr_t* gameVtbl = *reinterpret_cast<const uintptr_t* const*>( pGame );
                                if ( IsReadableMemory( reinterpret_cast<uintptr_t>( gameVtbl ), 32 * sizeof( void* ) ) &&
                                     IsAddressInSpan( gameVtbl[28], gameBase, gameSize ) && IsExecutableAddress( gameVtbl[28] ) )
                                {
                                    pRw = reinterpret_cast<TGetPtrFn>( gameVtbl[28] )( pGame );
                                }
                            }

                            if ( pRim != nullptr && IsReadableMemory( reinterpret_cast<uintptr_t>( pRim ), sizeof( void* ) ) )
                            {
                                const uintptr_t* rimVtbl = *reinterpret_cast<const uintptr_t* const*>( pRim );
                                if ( IsReadableMemory( reinterpret_cast<uintptr_t>( rimVtbl ), 32 * sizeof( void* ) ) &&
                                     IsAddressInSpan( rimVtbl[16], coreBase, coreSize ) && IsExecutableAddress( rimVtbl[16] ) )
                                {
                                    m_pCore = pCore;
                                    m_pGame = pGame;
                                    m_pGraphics = pGraphics;
                                    m_pRenderItemMgr = pRim;
                                    m_pRenderWare = pRw;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    m_bRuntimeHooksChecked = true;

    const bool bResolved = m_pCore != nullptr && m_pRenderItemMgr != nullptr;
    // Reported once, and each message is written from its own test rather than from the verdict, because the shader
    // helpers are a separate resolution and the two can disagree. Naming the pointer that failed is what makes the cause
    // read rather than guessed at, and a clause in the success record would hide the case where they do.
    if ( !m_bResolveOutcomeReported )
    {
        bool bReported = true;
        if ( bResolved )
            bReported = MtaDebugRecord( "MTA bridge: CCore and CRenderItemManager resolved, so the MTA effect wrappers are entered inside the Direct3D 11 frame" ) && bReported;
        if ( m_pfnApplyShaderParams == nullptr )
            bReported = MtaDebugError( "MTA bridge: the DrawIndexedPrimitive shader helpers were not found in core, so MTA effect passes stay unbridged" ) && bReported;
        if ( m_pCore == nullptr )
            bReported = MtaDebugError( "MTA bridge: CCore was not reachable from the client handlers, so MTA effect passes stay unbridged" ) && bReported;
        if ( m_pRenderItemMgr == nullptr )
            bReported = MtaDebugError( "MTA bridge: CRenderItemManager was not reachable through CGUI, so MTA effect passes stay unbridged" ) && bReported;
        m_bResolveOutcomeReported = bReported;
    }
    return bResolved;
}

void CMtaBridge::PushTransformsToD3D9( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj )
{
    if ( m_pDevice9 == nullptr )
        return;

    D3DMATRIX mat{};
    if ( pWorld != nullptr )
    {
        RwMatrixToD3DMatrix( *pWorld, mat );
        m_pDevice9->SetTransform( D3DTS_WORLD, &mat );
    }
    if ( pView != nullptr )
    {
        RwMatrixToD3DMatrix( *pView, mat );
        m_pDevice9->SetTransform( D3DTS_VIEW, &mat );
    }
    if ( pProj != nullptr )
    {
        RwMatrixToD3DMatrix( *pProj, mat );
        m_pDevice9->SetTransform( D3DTS_PROJECTION, &mat );
    }
}

void CMtaBridge::SyncMainCameraTransforms( const RwMatrix& view, const RwMatrix& unjitteredStdZProj, const RwMatrix* pRevZProj )
{
    if ( !m_bActive || m_pDevice9 == nullptr )
    {
        // The cached matrices describe one frame's camera. A sync that cannot store them must not leave the previous
        // frame's matrices marked as current, or the jitter and the shader slot would act on a camera that is gone.
        m_bHasMainTransforms = false;
        return;
    }

    D3DMATRIX d3dView{};
    D3DMATRIX d3dProj{};
    RwMatrixToD3DMatrix( view, d3dView );
    RwMatrixToD3DMatrix( unjitteredStdZProj, d3dProj );
    std::memcpy( m_mMainView, &d3dView, sizeof( m_mMainView ) );
    std::memcpy( m_mMainStdProj, &d3dProj, sizeof( m_mMainStdProj ) );
    if ( pRevZProj != nullptr )
    {
        D3DMATRIX revProj{};
        RwMatrixToD3DMatrix( *pRevZProj, revProj );
        std::memcpy( m_mMainRevZProj, &revProj, sizeof( m_mMainRevZProj ) );
    }
    else
    {
        std::memcpy( m_mMainRevZProj, m_mMainStdProj, sizeof( m_mMainRevZProj ) );
    }
    m_bHasMainTransforms = true;

    // RestoreMainD3D9Transforms refuses while the flag is clear, so the flag has to be set before the call or the
    // transforms cached just above are never pushed back to the device.
    RestoreMainD3D9Transforms();
}

// _31 and _32 of a row-major D3D projection are the NDC offset terms, which is what the subpixel jitter moves.
void CMtaBridge::ApplyMainProjectionJitter( float offsetX, float offsetY )
{
    // An abandoned bridge keeps its matrices but no longer re-snapshots them, so accumulating here would grow the
    // offset every frame with nothing to consume it. The guard matches the entry points that read the matrices.
    if ( !m_bActive || !m_bHasMainTransforms || ( offsetX == 0.0f && offsetY == 0.0f ) )
        return;

    m_mMainRevZProj[8]  += offsetX;
    m_mMainRevZProj[9]  += offsetY;
    m_mMainStdProj[8]   += offsetX;
    m_mMainStdProj[9]   += offsetY;
}

void CMtaBridge::SetTempD3D9WorldViewProj( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj )
{
    if ( !m_bActive || m_pDevice9 == nullptr )
        return;

    if ( pWorld == nullptr )
    {
        D3DMATRIX id{};
        FillIdentityMatrix( id );
        m_pDevice9->SetTransform( D3DTS_WORLD, &id );
    }
    PushTransformsToD3D9( pWorld, pView, pProj );
}

HRESULT CMtaBridge::ApplyCleanD3D9RenderState9( IDirect3DDevice9* pDevice )
{
    IDirect3DDevice9* pDev9 = ( pDevice != nullptr ) ? pDevice : m_pDevice9;
    if ( pDev9 == nullptr )
        return E_FAIL;

    // Write fixed state directly instead of a D3DSBT_ALL block; keep setting after refusals and return the 1st failure.
    HRESULT hrFirstFailure = S_OK;
    const auto record = [&hrFirstFailure]( HRESULT hr )
    {
        if ( FAILED( hr ) && hrFirstFailure == S_OK )
            hrFirstFailure = hr;
    };
    record( pDev9->SetRenderState( D3DRS_LIGHTING, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_ZENABLE, D3DZB_TRUE ) );
    record( pDev9->SetRenderState( D3DRS_ZWRITEENABLE, TRUE ) );
    record( pDev9->SetRenderState( D3DRS_ZFUNC, D3DCMP_LESSEQUAL ) );
    record( pDev9->SetRenderState( D3DRS_CULLMODE, D3DCULL_CCW ) );
    record( pDev9->SetRenderState( D3DRS_COLORWRITEENABLE,
                                   D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                                   D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA ) );
    record( pDev9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_MODULATE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE ) );
    record( pDev9->SetTextureStageState( 1, D3DTSS_COLOROP, D3DTOP_DISABLE ) );
    record( pDev9->SetTextureStageState( 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE ) );
    record( pDev9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
    return hrFirstFailure;
}

HRESULT CMtaBridge::RestoreMainD3D9Transforms( IDirect3DDevice9* pDevice )
{
    // The device argument exists because the caller that overrode the transforms on a device it fetched earlier has
    // to hand that same device back: reading the member again here would write the cached matrices to whatever the
    // member holds at restore time, which is a different device after a reset and no device at all after a loss.
    IDirect3DDevice9* pDev9 = ( pDevice != nullptr ) ? pDevice : m_pDevice9;
    if ( !m_bActive || pDev9 == nullptr || !m_bHasMainTransforms )
        return S_OK;

    D3DMATRIX id{};
    FillIdentityMatrix( id );
    D3DMATRIX d3dView{};
    D3DMATRIX d3dProj{};
    std::memcpy( &d3dView, m_mMainView, sizeof( d3dView ) );
    std::memcpy( &d3dProj, m_mMainStdProj, sizeof( d3dProj ) );
    // The three results are kept rather than dropped: a lost device accepts these calls and does nothing with them, and
    // a restore that does nothing leaves the next draw on the caller's state; all callers report through this 1 record.
    const HRESULT hrWorld = pDev9->SetTransform( D3DTS_WORLD, &id );
    const HRESULT hrView = pDev9->SetTransform( D3DTS_VIEW, &d3dView );
    const HRESULT hrProj = pDev9->SetTransform( D3DTS_PROJECTION, &d3dProj );
    const HRESULT hrFirst = FAILED( hrWorld ) ? hrWorld : ( FAILED( hrView ) ? hrView : hrProj );
    if ( FAILED( hrFirst ) )
    {
        ReportTransformRestoreFailure( hrFirst );
        return hrFirst;
    }
    m_bTransformRestoreFailedReported = false;
    return S_OK;
}

void CMtaBridge::ReportTransformRestoreFailure( HRESULT hr )
{
    if ( m_bTransformRestoreFailedReported )
        return;
    char line[192];
    snprintf( line, sizeof( line ),
              "MTA bridge: restoring the cached camera transforms was refused (0x%08lX), so the next draw keeps the "
              "matrices the caller left set", static_cast<unsigned long>( hr ) );
    m_bTransformRestoreFailedReported = MtaDebugError( line );
}

void CMtaBridge::InvokePreDrawWorld()
{
    m_bSceneRanThisFrame = false;
    m_bDepthConvertedThisFrame = false;
    if ( !m_bActive || m_pDevice9 == nullptr )
        return;
    if ( !ResolveMtaRuntime() )
        return;

    // Capture the base D3D9 depth-stencil surface before PreDrawWorld may swap to INTZ/DF24.
    if ( m_pDefaultDSV9 == nullptr )
        m_pDevice9->GetDepthStencilSurface( &m_pDefaultDSV9 );

    // PreDrawWorld only keeps the scene depth a DEPTHBUFFER can read when the device already holds one, and a present
    // that ran earlier in the frame leaves none bound, so the base surface is put back before the handler is called.
    if ( m_pDefaultDSV9 != nullptr )
    {
        IDirect3DSurface9* pBoundDSV9 = nullptr;
        const bool bHasDepthBound = SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pBoundDSV9 ) ) && pBoundDSV9 != nullptr;
        ReleaseInterface( pBoundDSV9 );
        if ( !bHasDepthBound )
            m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );
    }

    // Ensure MainSceneState.TransformState captured inside PreDrawWorld gets current view/proj.
    RestoreMainD3D9Transforms();

    // The span is the resolve's own rather than a second walk of client.dll's headers, so a zero here means it refused.
    const uintptr_t clientBase = m_clientBase;
    const size_t clientSize = m_clientSize;
    if ( m_ppPreRenderSkyHandler != nullptr && clientBase != 0 &&
         IsReadableMemory( reinterpret_cast<uintptr_t>( m_ppPreRenderSkyHandler ), sizeof( void* ) ) )
    {
        TMtaVoidHandler fn = *m_ppPreRenderSkyHandler;
        if ( fn != nullptr && IsAddressInSpan( reinterpret_cast<uintptr_t>( fn ), clientBase, clientSize ) )
            fn();
    }

    // Track readable scene depth container created by PreDrawWorld for world DEPTHBUFFER lookups.
    ReleaseInterface( m_pSavedSceneDepthTex9 );
    IDirect3DSurface9* pCurDSV9 = nullptr;
    if ( SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pCurDSV9 ) ) && pCurDSV9 != nullptr )
    {
        if ( pCurDSV9 != m_pDefaultDSV9 )
        {
            IDirect3DTexture9* pContainerTex = nullptr;
            if ( SUCCEEDED( pCurDSV9->GetContainer( __uuidof( IDirect3DTexture9 ), reinterpret_cast<void**>( &pContainerTex ) ) ) &&
                 pContainerTex != nullptr )
            {
                m_pSavedSceneDepthTex9 = pContainerTex;
            }
        }
        pCurDSV9->Release();
    }
}

bool CMtaBridge::BeginMtaEntityRender( void* pEntity, bool& outEntered )
{
    outEntered = false;

    // The close needs the post callback, so a pair that could not be closed is never opened.
    if ( pEntity == nullptr || !m_bActive || m_pfnEntityRenderPre == nullptr || m_pfnEntityRenderPost == nullptr )
        return true;

    // A null RwObject cant draw and the pre logs 8645 for one, so skip it.
    static_assert( offsetof( CEntity, m_pRwObject ) == 0x18,
                   "CPlaceable is 0x18 bytes in this build, so the entity's RwObject sits immediately after it" );
    if ( reinterpret_cast<CEntity*>( pEntity )->m_pRwObject == nullptr )
        return false;

    if ( m_multiSize == 0 ||
         !IsAddressInSpan( reinterpret_cast<uintptr_t>( m_pfnEntityRenderPre ), m_multiBase, m_multiSize ) )
    {
        return true;
    }

    // MTA's own hook calls the post callback after a pre that refused the draw, so the close is owed either way and the
    // two answers reach the caller separately.
    outEntered = true;
    ++m_iEntityRenderDepth;
    // The bound is on how many entries are recorded this session, and it is counted before the text is built, because
    // the record costs a string per entity: a depth test would spend one on every entity of the session while
    // admitting almost nothing after the first frames. A hundred entries show the shape of the nesting once.
    if ( m_iEntityRenderLogged < 100 && g_pDebug != nullptr )
    {
        ++m_iEntityRenderLogged;
        MtaDebugRecord( "MTA entity render entered: entity=" +
                               std::to_string( reinterpret_cast<uintptr_t>( pEntity ) ) +
                               " depth=" + std::to_string( m_iEntityRenderDepth ) );
    }
    return m_pfnEntityRenderPre( pEntity );
}

void CMtaBridge::EndMtaEntityRender( void* pEntity )
{
    // Counted down before anything can return, so the depth describes what is open rather than what was attempted.
    if ( m_iEntityRenderDepth > 0 )
        --m_iEntityRenderDepth;

    if ( pEntity == nullptr || !m_bActive || m_pfnEntityRenderPost == nullptr )
        return;

    if ( m_multiSize == 0 ||
         !IsAddressInSpan( reinterpret_cast<uintptr_t>( m_pfnEntityRenderPost ), m_multiBase, m_multiSize ) )
    {
        return;
    }
    m_pfnEntityRenderPost( pEntity );
}

void CMtaBridge::GetResolvedShaderCalls( void** ppfnApplyParams, void** ppfnApplyCommon, void** ppfnApplyMapped,
                                         void** ppfnEffectBegin, void** ppfnEffectEnd ) const
{
    if ( ppfnApplyParams ) *ppfnApplyParams = m_pfnApplyShaderParams;
    if ( ppfnApplyCommon ) *ppfnApplyCommon = m_pfnApplyCommonHandles;
    if ( ppfnApplyMapped ) *ppfnApplyMapped = m_pfnApplyMappedHandles;
    if ( ppfnEffectBegin ) *ppfnEffectBegin = m_pfnEffectBegin;
    if ( ppfnEffectEnd ) *ppfnEffectEnd = m_pfnEffectEnd;
}

bool CMtaBridge::CreateDepthUploadTargets()
{
    if ( m_uiSourceWidth == 0 || m_uiSourceHeight == 0 || m_pDevice == nullptr || m_pDevice9 == nullptr ||
         m_pD3D9 == nullptr )
        return false;

    if ( m_pFullscreenVS11 == nullptr )
    {
        CComPtr<ID3DBlob> vsBlob;
        CComPtr<ID3DBlob> errBlob;
        if ( FAILED( D3DCompile( g_szDepthConvertHLSL, std::strlen( g_szDepthConvertHLSL ), "MtaDepthVS", nullptr, nullptr,
                                 "VS", "vs_4_0", 0, 0, &vsBlob, &errBlob ) ) || !vsBlob )
            return false;
        if ( FAILED( m_pDevice->CreateVertexShader( vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_pFullscreenVS11 ) ) )
            return false;
    }

    const bool useR32F = SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                 0, D3DRTYPE_TEXTURE, D3DFMT_R32F ) );
    const DXGI_FORMAT rtFmt = useR32F ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    const D3DFORMAT d3d9Fmt = useR32F ? D3DFMT_R32F : D3DFMT_A8R8G8B8;

    if ( m_pDepthConvertPS11 == nullptr || m_DepthUploadFormat9 != d3d9Fmt )
    {
        ReleaseInterface( m_pDepthConvertPS11 );
        ReleaseInterface( m_pDepthUploadPS9 );
        ReleaseInterface( m_pDepthUploadTex9 );
        m_bDepthUploadDynamic = false;
        m_bDepthShared11 = false;
        CComPtr<ID3DBlob> ps11Blob;
        if ( FAILED( D3DCompile( g_szDepthConvertHLSL, std::strlen( g_szDepthConvertHLSL ), "MtaDepthPS11", nullptr, nullptr,
                                 useR32F ? "PS_R32F" : "PS_RGBA8", "ps_4_0", 0, 0, &ps11Blob, nullptr ) ) || !ps11Blob )
            return false;
        if ( FAILED( m_pDevice->CreatePixelShader( ps11Blob->GetBufferPointer(), ps11Blob->GetBufferSize(), nullptr, &m_pDepthConvertPS11 ) ) )
            return false;

        const char* ps9Src = useR32F ? g_szD3D9DepthR32FPS : g_szD3D9DepthRGBA8PS;
        CComPtr<ID3DBlob> ps9Blob;
        if ( FAILED( D3DCompile( ps9Src, std::strlen( ps9Src ), "MtaDepthPS9", nullptr, nullptr,
                                 "PS", "ps_2_0", 0, 0, &ps9Blob, nullptr ) ) || !ps9Blob )
            return false;
        if ( FAILED( m_pDevice9->CreatePixelShader( static_cast<const DWORD*>( ps9Blob->GetBufferPointer() ), &m_pDepthUploadPS9 ) ) )
            return false;

        m_DepthUploadFormat9 = d3d9Fmt;
    }

    if ( m_pPointSampler11 == nullptr )
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if ( FAILED( m_pDevice->CreateSamplerState( &sd, &m_pPointSampler11 ) ) )
            return false;
    }

    if ( m_pOpaqueBlend11 == nullptr )
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if ( FAILED( m_pDevice->CreateBlendState( &bd, &m_pOpaqueBlend11 ) ) )
            return false;
    }

    if ( m_pNoDepthState11 == nullptr )
    {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if ( FAILED( m_pDevice->CreateDepthStencilState( &dsd, &m_pNoDepthState11 ) ) )
            return false;
    }

    if ( m_pNoCullState11 == nullptr )
    {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        if ( FAILED( m_pDevice->CreateRasterizerState( &rd, &m_pNoCullState11 ) ) )
            return false;
    }

    if ( m_pDepthConvertRT11 != nullptr )
    {
        D3D11_TEXTURE2D_DESC existing{};
        m_pDepthConvertRT11->GetDesc( &existing );
        if ( existing.Width != m_uiSourceWidth || existing.Height != m_uiSourceHeight || existing.Format != rtFmt )
        {
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            ReleaseInterface( m_pDepthStaging11 );
            ReleaseInterface( m_pDepthUploadTex9 );
            m_bDepthUploadDynamic = false;
            m_bDepthShared11 = false;
        }
    }

    if ( m_pDepthConvertRT11 == nullptr )
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = m_uiSourceWidth;
        td.Height = m_uiSourceHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = rtFmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        // The guard above tests only the texture, so a group left standing on a failed view create is not retried until
        // the size or format next changes, and the depth pass runs against a target it cannot bind in the meantime.
        // Every failure here releases the whole group, which is what lets the next call build it again.
        // The 9 side wants this as a texture, so it is asked for as shareable first; a refusal drops the flag and rebuilds.
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        bool bShareable = SUCCEEDED( m_pDevice->CreateTexture2D( &td, nullptr, &m_pDepthConvertRT11 ) ) &&
                          m_pDepthConvertRT11 != nullptr;
        bool bTargetCreated = bShareable;
        if ( !bTargetCreated )
        {
            ReleaseInterface( m_pDepthConvertRT11 );
            td.MiscFlags = 0;
            bTargetCreated = SUCCEEDED( m_pDevice->CreateTexture2D( &td, nullptr, &m_pDepthConvertRT11 ) ) &&
                             m_pDepthConvertRT11 != nullptr;
            // The retry carries no flag, so leave it clear: a set flag sends later readers down a route with no handle.
            bShareable = false;
        }
        m_bDepthShared11 = bShareable;
        // Build the staging copy below after the route is known; the shared route reads the surface directly.
        const bool bTargetsBuilt =
            bTargetCreated &&
            SUCCEEDED( m_pDevice->CreateRenderTargetView( m_pDepthConvertRT11, nullptr, &m_pDepthConvertRTV11 ) ) &&
            SUCCEEDED( m_pDevice->CreateShaderResourceView( m_pDepthConvertRT11, nullptr, &m_pDepthConvertSRV11 ) );
        if ( !bTargetsBuilt )
        {
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            m_bDepthShared11 = false;
            return false;
        }
    }

    if ( m_pDepthUploadTex9 == nullptr )
    {
        // Read the shared flag from the target each time; the member flag can be cleared while the target still has it.
        D3D11_TEXTURE2D_DESC depthRtDesc{};
        if ( m_pDepthConvertRT11 != nullptr )
            m_pDepthConvertRT11->GetDesc( &depthRtDesc );
        // Name the step that refused so the readback log distinguishes a non-shared target from a share-handle failure.
        const char* pShareStepRefused = nullptr;
        if ( ( depthRtDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED ) != 0 )
        {
            IDXGIResource* pShareRes = nullptr;
            HANDLE hShare = nullptr;
            const HRESULT hrShareRes = m_pDepthConvertRT11->QueryInterface( __uuidof( IDXGIResource ),
                                                                            reinterpret_cast<void**>( &pShareRes ) );
            if ( FAILED( hrShareRes ) || pShareRes == nullptr )
            {
                pShareStepRefused = "the shared depth target did not answer for its share handle";
            }
            else
            {
                const HRESULT hrSharedHandle = pShareRes->GetSharedHandle( &hShare );
                if ( FAILED( hrSharedHandle ) || hShare == nullptr )
                {
                    pShareStepRefused = "the shared depth target returned no share handle";
                }
                else
                {
                    // Handle stays owned by the target; only the opened texture is released.
                    if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, d3d9Fmt, D3DPOOL_DEFAULT,
                                                            &m_pDepthUploadTex9, &hShare ) ) )
                    {
                        ReleaseInterface( m_pDepthUploadTex9 );
                        pShareStepRefused = "the D3D9 side could not open the share handle";
                    }
                }
            }
            ReleaseInterface( pShareRes );
            m_bDepthShared11 = m_pDepthUploadTex9 != nullptr;
            if ( m_bDepthShared11 )
            {
                m_bDepthUploadDynamic = false;
                m_DepthUploadFormat9 = d3d9Fmt;
                // Drop the staging copy when switching to the shared route so it doesnt stay allocated.
                ReleaseInterface( m_pDepthStaging11 );
                MtaDebugRecord( "MTA bridge: the D3D9 depth copy reads the shared surface directly, so no staging "
                                       "readback runs" );
                return true;
            }
        }

        // Every byte is overwritten under the lock, so a dynamic target can discard rather than keep a managed copy.
        const bool bDynamicCarried = m_pD3D9 != nullptr &&
                                     SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                           D3DUSAGE_DYNAMIC, D3DRTYPE_TEXTURE, d3d9Fmt ) );
        bool bDynamic = false;
        if ( bDynamicCarried )
        {
            bDynamic = SUCCEEDED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, D3DUSAGE_DYNAMIC, d3d9Fmt,
                                                             D3DPOOL_DEFAULT, &m_pDepthUploadTex9, nullptr ) ) &&
                       m_pDepthUploadTex9 != nullptr;
            if ( !bDynamic )
                ReleaseInterface( m_pDepthUploadTex9 );
        }
        if ( !bDynamic )
        {
            if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, d3d9Fmt, D3DPOOL_MANAGED,
                                                    &m_pDepthUploadTex9, nullptr ) ) || m_pDepthUploadTex9 == nullptr )
            {
                ReleaseInterface( m_pDepthUploadTex9 );
                return false;
            }
        }
        m_bDepthUploadDynamic = bDynamic;
        m_DepthUploadFormat9 = d3d9Fmt;
        // Name the step that stopped the shared route; non-shared targets keep the default wording.
        char routeLine[256];
        snprintf( routeLine, sizeof( routeLine ),
                  "MTA bridge: %s, so every frame that wants a D3D9 depth copy pays a staging readback under a %s lock",
                  pShareStepRefused != nullptr ? pShareStepRefused : "no shared depth surface",
                  m_bDepthUploadDynamic ? "dynamic" : "managed" );
        MtaDebugRecord( routeLine );
    }

    // Route is known: the shared path drops any old staging copy and returns. The readback path needs that copy, and a
    // build failure releases the group so the next call can retry.
    if ( m_bDepthShared11 )
    {
        ReleaseInterface( m_pDepthStaging11 );
        return true;
    }

    if ( m_pDepthStaging11 == nullptr )
    {
        D3D11_TEXTURE2D_DESC staging{};
        staging.Width = m_uiSourceWidth;
        staging.Height = m_uiSourceHeight;
        staging.MipLevels = 1;
        staging.ArraySize = 1;
        staging.Format = rtFmt;
        staging.SampleDesc.Count = 1;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if ( FAILED( m_pDevice->CreateTexture2D( &staging, nullptr, &m_pDepthStaging11 ) ) || m_pDepthStaging11 == nullptr )
        {
            ReleaseInterface( m_pDepthStaging11 );
            ReleaseInterface( m_pDepthUploadTex9 );
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            m_bDepthUploadDynamic = false;
            m_bDepthShared11 = false;
            return false;
        }
    }

    return true;
}

bool CMtaBridge::ConvertStdZDepthToRT11( RwRaster* pDepthBuffer )
{
    if ( pDepthBuffer == nullptr || m_pContext == nullptr || m_pDevice9 == nullptr )
        return false;

    CD3D1XBaseTexture* baseTex = GetD3D1XRaster( pDepthBuffer )->resourse;
    auto* srvViewable = dynamic_cast<ID3D1XShaderViewable*>( baseTex );
    ID3D11ShaderResourceView* revDepthSRV = srvViewable ? srvViewable->GetShaderResourceView() : nullptr;
    if ( revDepthSRV == nullptr )
        return false;

    if ( !CreateDepthUploadTargets() )
        return false;

    // Save DX11 pipeline bindings and unbind DSV to avoid read-while-write hazard on depth SRV.
    ID3D11RenderTargetView* prevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDSV = nullptr;
    m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, &prevDSV );

    UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT prevVPs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    m_pContext->RSGetViewports( &numVP, prevVPs );

    ID3D11VertexShader* prevVS = nullptr;
    ID3D11PixelShader* prevPS = nullptr;
    ID3D11ShaderResourceView* prevPS0 = nullptr;
    ID3D11SamplerState* prevSamp0 = nullptr;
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
    m_pContext->PSGetShaderResources( 0, 1, &prevPS0 );
    m_pContext->PSGetSamplers( 0, 1, &prevSamp0 );
    m_pContext->OMGetBlendState( &prevBS, prevBlendFactor, &prevSampleMask );
    m_pContext->OMGetDepthStencilState( &prevDSS, &prevStencilRef );
    m_pContext->RSGetState( &prevRS );
    m_pContext->IAGetInputLayout( &prevIL );
    m_pContext->IAGetPrimitiveTopology( &prevTopo );

    ID3D11ShaderResourceView* nullSRV = nullptr;
    m_pContext->OMSetRenderTargets( 1, &m_pDepthConvertRTV11, nullptr );

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>( m_uiSourceWidth );
    vp.Height = static_cast<float>( m_uiSourceHeight );
    vp.MaxDepth = 1.0f;
    m_pContext->RSSetViewports( 1, &vp );
    m_pContext->IASetInputLayout( nullptr );
    m_pContext->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    m_pContext->VSSetShader( m_pFullscreenVS11, nullptr, 0 );
    m_pContext->PSSetShader( m_pDepthConvertPS11, nullptr, 0 );
    m_pContext->PSSetShaderResources( 0, 1, &revDepthSRV );
    m_pContext->PSSetSamplers( 0, 1, &m_pPointSampler11 );
    const float blendZero[4] = { 0, 0, 0, 0 };
    m_pContext->OMSetBlendState( m_pOpaqueBlend11, blendZero, 0xFFFFFFFF );
    m_pContext->OMSetDepthStencilState( m_pNoDepthState11, 0 );
    m_pContext->RSSetState( m_pNoCullState11 );
    m_pContext->Draw( 3, 0 );

    m_pContext->PSSetShaderResources( 0, 1, &nullSRV );
    m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, prevDSV );
    // Zero is a legitimate count here and it is a restore, not a no-op: a pipeline with no viewport set had none, and
    // leaving this conversion's single full-target viewport in force would hand the next pass a viewport it never set.
    // The pipeline then holds no viewport at all, which draws nothing until something sets one, so the cached viewport
    // is dropped in that case and the next pass re-issues its own rather than inheriting the emptiness.
    if ( numVP == 0u && g_pStateMgr != nullptr )
        g_pStateMgr->InvalidateStateCache();
    m_pContext->RSSetViewports( numVP, prevVPs );
    m_pContext->VSSetShader( prevVS, nullptr, 0 );
    m_pContext->PSSetShader( prevPS, nullptr, 0 );
    m_pContext->PSSetShaderResources( 0, 1, &prevPS0 );
    m_pContext->PSSetSamplers( 0, 1, &prevSamp0 );
    m_pContext->OMSetBlendState( prevBS, prevBlendFactor, prevSampleMask );
    m_pContext->OMSetDepthStencilState( prevDSS, prevStencilRef );
    m_pContext->RSSetState( prevRS );
    m_pContext->IASetInputLayout( prevIL );
    m_pContext->IASetPrimitiveTopology( prevTopo );

    for ( auto*& rtv : prevRTVs ) ReleaseInterface( rtv );
    ReleaseInterface( prevDSV );
    ReleaseInterface( prevVS );
    ReleaseInterface( prevPS );
    ReleaseInterface( prevPS0 );
    ReleaseInterface( prevSamp0 );
    ReleaseInterface( prevBS );
    ReleaseInterface( prevDSS );
    ReleaseInterface( prevRS );
    ReleaseInterface( prevIL );

    return true;
}

// The readback half of the depth path. It costs a staging copy plus a map and a lock, so it runs only for a D3D9 target
// that is going to receive the result; the shader side reads m_pDepthConvertSRV11 straight off the GPU.
bool CMtaBridge::UploadStdZDepthToD3D9Texture()
{
    if ( m_pContext == nullptr || m_pDepthConvertRT11 == nullptr || m_pDepthUploadTex9 == nullptr )
        return false;

    // Shared path samples the surface directly after Flush, since conversion is only queued on D3D11; readback uses Map.
    if ( m_bDepthShared11 )
    {
        m_pContext->Flush();
        return true;
    }

    if ( m_pDepthStaging11 == nullptr )
        return false;

    m_pContext->CopyResource( m_pDepthStaging11, m_pDepthConvertRT11 );
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = m_pContext->Map( m_pDepthStaging11, 0, D3D11_MAP_READ, 0, &mapped );
    // A map that succeeded stays held until it is released, so a map that returned no data pointer is released before
    // leaving rather than holding the staging texture against every later map on it.
    if ( FAILED( hrMap ) || mapped.pData == nullptr )
    {
        if ( SUCCEEDED( hrMap ) )
            m_pContext->Unmap( m_pDepthStaging11, 0 );
        return false;
    }

    D3DLOCKED_RECT locked9{};
    bool ok = false;
    const bool bLocked9 = SUCCEEDED( m_pDepthUploadTex9->LockRect( 0, &locked9, nullptr,
                                                                    m_bDepthUploadDynamic ? D3DLOCK_DISCARD : 0 ) );
    if ( bLocked9 && locked9.pBits != nullptr )
    {
        const size_t rowBytes = static_cast<size_t>( m_uiSourceWidth ) * 4u;
        if ( locked9.Pitch > 0 && rowBytes <= static_cast<size_t>( locked9.Pitch ) && rowBytes <= static_cast<size_t>( mapped.RowPitch ) )
        {
            const unsigned char* src = static_cast<const unsigned char*>( mapped.pData );
            unsigned char* dst = static_cast<unsigned char*>( locked9.pBits );
            if ( m_DepthUploadFormat9 == D3DFMT_R32F )
            {
                for ( unsigned int y = 0; y < m_uiSourceHeight; ++y )
                    std::memcpy( dst + static_cast<size_t>( y ) * locked9.Pitch, src + static_cast<size_t>( y ) * mapped.RowPitch, rowBytes );
            }
            else
            {
                // Swizzle DXGI RGBA8 -> D3DFMT_A8R8G8B8 (BGRA).
                for ( unsigned int y = 0; y < m_uiSourceHeight; ++y )
                {
                    const unsigned char* sRow = src + static_cast<size_t>( y ) * mapped.RowPitch;
                    unsigned char* dRow = dst + static_cast<size_t>( y ) * locked9.Pitch;
                    for ( unsigned int x = 0; x < m_uiSourceWidth; ++x )
                    {
                        const size_t off = static_cast<size_t>( x ) * 4u;
                        unsigned int source = 0;
                        std::memcpy( &source, sRow + off, sizeof( source ) );
                        const unsigned int packed = ( source & 0x0000FF00u ) | ( ( source << 16 ) & 0x00FF0000u ) |
                                                    ( ( source >> 16 ) & 0x000000FFu ) | ( source & 0xFF000000u );
                        std::memcpy( dRow + off, &packed, sizeof( packed ) );
                    }
                }
            }
            ok = true;
        }
    }
    // A lock that succeeded stays held until it is released, so the unlock sits outside the copy branch: a lock that
    // returned no data pointer would otherwise hold the texture against every later lock on it.
    if ( bLocked9 )
        m_pDepthUploadTex9->UnlockRect( 0 );
    m_pContext->Unmap( m_pDepthStaging11, 0 );
    return ok;
}

// Caller owns the active BeginScene/EndScene bracket so depth uploads never trigger extra DoPreFramePulse/SaveReadableDepthBuffer.
bool CMtaBridge::UploadDepthToD3D9Surface( IDirect3DSurface9* pTargetDSV )
{
    if ( pTargetDSV == nullptr || m_pDevice9 == nullptr || m_pDepthUploadTex9 == nullptr || m_pDepthUploadPS9 == nullptr )
        return false;

    D3DSURFACE_DESC dsvDesc{};
    if ( FAILED( pTargetDSV->GetDesc( &dsvDesc ) ) )
        return false;

    IDirect3DSurface9* pBackBuffer = nullptr;
    if ( FAILED( m_pDevice9->GetBackBuffer( 0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer ) ) || pBackBuffer == nullptr )
    {
        ReleaseInterface( pBackBuffer );
        return false;
    }

    D3DSURFACE_DESC bbDesc{};
    // Checked rather than discarded: a failed read leaves bbDesc zeroed, which the size test below turns into a refusal
    // that reads as a mismatch. The two are different faults and this one is cheap to name.
    if ( FAILED( pBackBuffer->GetDesc( &bbDesc ) ) )
    {
        pBackBuffer->Release();
        return false;
    }
    if ( dsvDesc.Width != bbDesc.Width || dsvDesc.Height != bbDesc.Height )
    {
        pBackBuffer->Release();
        return false;
    }

    // Clean state covers render/stage/sRGB; shaders, FVF, fill mode, 5 sampler states, stage-0 texture and viewport are read/restored.
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    DWORD prevFvf = 0;
    DWORD prevFillMode = D3DFILL_SOLID;
    DWORD prevMinFilter = 0;
    DWORD prevMagFilter = 0;
    DWORD prevMipFilter = 0;
    DWORD prevAddressU = 0;
    DWORD prevAddressV = 0;
    D3DVIEWPORT9 vpSaved{};
    HRESULT hrReadFirst = S_OK;
    char failedReadNames[128] = {};
    size_t failedReadNamesLen = 0;
    const auto noteRead = [&]( HRESULT hr, const char* name ) -> bool
    {
        if ( SUCCEEDED( hr ) )
            return true;
        if ( SUCCEEDED( hrReadFirst ) )
            hrReadFirst = hr;
        const size_t remaining = sizeof( failedReadNames ) - failedReadNamesLen;
        if ( remaining > 1 )
        {
            const int written = snprintf( failedReadNames + failedReadNamesLen, remaining, "%s%s",
                                          failedReadNamesLen > 0 ? ", " : "", name );
            if ( written > 0 && static_cast<size_t>( written ) < remaining )
                failedReadNamesLen += static_cast<size_t>( written );
        }
        return false;
    };
    const bool bPrevVertexShader = noteRead( m_pDevice9->GetVertexShader( &pPrevVertexShader9 ), "vertex shader" );
    const bool bPrevPixelShader = noteRead( m_pDevice9->GetPixelShader( &pPrevPixelShader9 ), "pixel shader" );
    const bool bPrevTexture = noteRead( m_pDevice9->GetTexture( 0, &pPrevTexture9 ), "stage 0 texture" );
    const bool bPrevFvf = noteRead( m_pDevice9->GetFVF( &prevFvf ), "FVF" );
    const bool bPrevFillMode = noteRead( m_pDevice9->GetRenderState( D3DRS_FILLMODE, &prevFillMode ), "fill mode" );
    const bool bPrevMinFilter = noteRead( m_pDevice9->GetSamplerState( 0, D3DSAMP_MINFILTER, &prevMinFilter ), "min filter" );
    const bool bPrevMagFilter = noteRead( m_pDevice9->GetSamplerState( 0, D3DSAMP_MAGFILTER, &prevMagFilter ), "mag filter" );
    const bool bPrevMipFilter = noteRead( m_pDevice9->GetSamplerState( 0, D3DSAMP_MIPFILTER, &prevMipFilter ), "mip filter" );
    const bool bPrevAddressU = noteRead( m_pDevice9->GetSamplerState( 0, D3DSAMP_ADDRESSU, &prevAddressU ), "address U" );
    const bool bPrevAddressV = noteRead( m_pDevice9->GetSamplerState( 0, D3DSAMP_ADDRESSV, &prevAddressV ), "address V" );
    const bool bPrevViewport = noteRead( m_pDevice9->GetViewport( &vpSaved ), "viewport" );

    if ( SUCCEEDED( hrReadFirst ) )
    {
        m_bDepthUploadStateReadReported = false;
    }
    else if ( !m_bDepthUploadStateReadReported )
    {
        char line[384];
        snprintf( line, sizeof( line ),
                  "MTA bridge: reading the depth upload's incoming state was refused for %s (first 0x%08lX), so those "
                  "slots are left as the bracket leaves them",
                  failedReadNames, static_cast<unsigned long>( hrReadFirst ) );
        m_bDepthUploadStateReadReported = MtaDebugError( line );
    }

    // Record every bind and hand-back. A failed bind skips the draw; a failed hand-back after a good draw is logged but keeps the depth.
    HRESULT hrFirstRefused = S_OK;
    auto record = [&hrFirstRefused]( HRESULT hr )
    {
        if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
            hrFirstRefused = hr;
    };
    record( m_pDevice9->SetRenderTarget( 0, pBackBuffer ) );
    record( m_pDevice9->SetDepthStencilSurface( pTargetDSV ) );
    pBackBuffer->Release();

    D3DVIEWPORT9 vp{};
    vp.Width = bbDesc.Width;
    vp.Height = bbDesc.Height;
    vp.MinZ = 0.0f;
    vp.MaxZ = 1.0f;
    record( m_pDevice9->SetViewport( &vp ) );

    record( m_pDevice9->SetVertexShader( nullptr ) );
    record( m_pDevice9->SetPixelShader( m_pDepthUploadPS9 ) );
    record( m_pDevice9->SetFVF( SCREEN_VERTEX_FVF ) );
    record( m_pDevice9->SetRenderState( D3DRS_FILLMODE, D3DFILL_SOLID ) );
    record( m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE, 0 ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZENABLE, D3DZB_TRUE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZWRITEENABLE, TRUE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZFUNC, D3DCMP_ALWAYS ) );
    record( m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE ) );
    record( m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_POINT ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP ) );
    record( m_pDevice9->SetTexture( 0, m_pDepthUploadTex9 ) );
    const HRESULT hrBeforeDraw = hrFirstRefused;

    const float w = static_cast<float>( bbDesc.Width );
    const float h = static_cast<float>( bbDesc.Height );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { w - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, h - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { w - 0.5f, h - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    HRESULT hrDepthQuad = E_FAIL;
    if ( SUCCEEDED( hrBeforeDraw ) )
        hrDepthQuad = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
    record( m_pDevice9->SetTexture( 0, nullptr ) );
    record( m_pDevice9->SetPixelShader( nullptr ) );
    // Restore this bracket's own slots whatever the draw returned; the clean write owns the rest. Skip any slot whose read failed.
    if ( bPrevViewport )
        record( m_pDevice9->SetViewport( &vpSaved ) );
    if ( bPrevVertexShader )
        record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
    if ( bPrevPixelShader )
        record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
    if ( bPrevFvf )
        record( m_pDevice9->SetFVF( prevFvf ) );
    if ( bPrevFillMode )
        record( m_pDevice9->SetRenderState( D3DRS_FILLMODE, prevFillMode ) );
    if ( bPrevMinFilter )
        record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, prevMinFilter ) );
    if ( bPrevMagFilter )
        record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, prevMagFilter ) );
    if ( bPrevMipFilter )
        record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, prevMipFilter ) );
    if ( bPrevAddressU )
        record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSU, prevAddressU ) );
    if ( bPrevAddressV )
        record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSV, prevAddressV ) );
    if ( bPrevTexture )
        record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
    ReleaseInterface( pPrevVertexShader9 );
    ReleaseInterface( pPrevPixelShader9 );
    ReleaseInterface( pPrevTexture9 );
    record( ApplyCleanD3D9RenderState9() );
    if ( SUCCEEDED( hrFirstRefused ) )
    {
        m_bDepthUploadStateReported = false;
    }
    else if ( !m_bDepthUploadStateReported )
    {
        char line[224];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the depth upload bracket met a refused write (first 0x%08lX), so at least one slot it set "
                  "may stay bound for the next pass", static_cast<unsigned long>( hrFirstRefused ) );
        m_bDepthUploadStateReported = MtaDebugError( line );
    }

    return SUCCEEDED( hrBeforeDraw ) && SUCCEEDED( hrDepthQuad );
}

bool CMtaBridge::ReadbackD3D9BackBufferToDX11( IDirect3DSurface9* pBackBuffer9 )
{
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
        {
            for ( unsigned int x = 0; x < dxDesc.Width; ++x )
            {
                const size_t off = static_cast<size_t>( x ) * 4u;
                unsigned int source = 0;
                std::memcpy( &source, dRow + off, sizeof( source ) );
                const unsigned int packed = ( source & 0x0000FF00u ) | ( ( source << 16 ) & 0x00FF0000u ) |
                                            ( ( source >> 16 ) & 0x000000FFu ) | 0xFF000000u;
                std::memcpy( dRow + off, &packed, sizeof( packed ) );
            }
        }
        else
        {
            for ( unsigned int x = 0; x < dxDesc.Width; ++x )
            {
                const size_t off = static_cast<size_t>( x ) * 4u;
                unsigned int source = 0;
                std::memcpy( &source, dRow + off, sizeof( source ) );
                const unsigned int packed = source | 0xFF000000u;
                std::memcpy( dRow + off, &packed, sizeof( packed ) );
            }
        }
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

bool CMtaBridge::UpdateStdZDepthSRV( RwRaster* pDepthBuffer )
{
    if ( !m_bActive || pDepthBuffer == nullptr )
        return false;
    if ( m_bDepthConvertedThisFrame && m_pDepthConvertSRV11 != nullptr )
        return true;
    if ( !ConvertStdZDepthToRT11( pDepthBuffer ) )
        return false;
    m_bDepthConvertedThisFrame = true;
    return m_pDepthConvertSRV11 != nullptr;
}

void CMtaBridge::RunInGameMtaPasses( RwRaster* /*pColorFramebuffer*/, RwRaster* pDepthBuffer )
{
    m_bSceneRanThisFrame = false;
    if ( !m_bActive || m_pDevice9 == nullptr || m_pContext == nullptr )
        return;

    // Marked here because the nine markers in this file all sat inside the present path, so a stall in this function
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

    if ( !UploadBackBufferToTexture9( true ) )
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
    const HRESULT hrBlit = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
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

    auto restoreCleanPassDefaults = [this, pBackBuffer9, &fullVp]()
    {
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
        fnPreFx();
    NoteFlightStage( EFlightStage::InGamePassPreFxReturned );

    // Preserve any DSV bound by PreFX (e.g. SaveReadableDepthBuffer) rather than re-forcing pActiveDSV9.
    auto restoreBetweenPasses = [this, &restoreCleanPassDefaults, &bindPassDepthSurface]()
    {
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
        restoreBetweenPasses();
    NoteFlightStage( EFlightStage::InGamePassPostColorFilter );
    if ( fnPostCF != nullptr )
        fnPostCF();
    NoteFlightStage( EFlightStage::InGamePassPostColorFilterReturned );

    if ( fnPreHud != nullptr )
        restoreBetweenPasses();
    NoteFlightStage( EFlightStage::InGamePassPreHud );
    if ( fnPreHud != nullptr )
        fnPreHud();
    NoteFlightStage( EFlightStage::InGamePassPreHudReturned );

    // Always restore after passes; the clean write leaves viewport and other slots to this hand-back.
    restoreBetweenPasses();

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
