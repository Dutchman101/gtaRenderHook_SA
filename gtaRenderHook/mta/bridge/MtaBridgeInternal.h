#pragma once

#include <cstring>
#include <cstddef>
#include <cstdint>
#include <d3dcompiler.h>
#include <game_sa\CEntity.h>
#include "MtaBridge.h"
#include "../shader/MtaShaderBridge.h"
#include "CDebug.h"
#include "CStageTrace.h"
#include "D3D1XBaseTexture.h"
#include "D3D1X2DTexture.h"
#include "D3D1XDepthStencilTexture.h"
#include "D3D1XStateManager.h"
#include "D3D1XShader.h"
#include "../profiling/MtaPerf.h"

inline CMtaBridge* g_pActiveMtaBridge = nullptr;

// Exact render/stage/sampler state written by the present, depth-upload and pass-sequence brackets. Read-ok masks
// keep a failed read from being guessed back; callers report the first refused read/restore and keep the device live.
struct MtaD3D9BracketRenderEntry
{
    D3DRENDERSTATETYPE state;
    const char* name;
};

struct MtaD3D9BracketStageEntry
{
    DWORD stage;
    D3DTEXTURESTAGESTATETYPE type;
    const char* name;
};

struct MtaD3D9BracketSamplerEntry
{
    DWORD stage;
    D3DSAMPLERSTATETYPE type;
    const char* name;
};

inline constexpr MtaD3D9BracketRenderEntry kMtaD3D9BracketRenderStates[] = {
    { D3DRS_LIGHTING, "lighting" },
    { D3DRS_ZENABLE, "z enable" },
    { D3DRS_ZWRITEENABLE, "z write" },
    { D3DRS_ZFUNC, "z func" },
    { D3DRS_DEPTHBIAS, "depth bias" },
    { D3DRS_SLOPESCALEDEPTHBIAS, "slope scaled depth bias" },
    { D3DRS_CLIPPLANEENABLE, "clip plane enable" },
    { D3DRS_CULLMODE, "cull mode" },
    { D3DRS_COLORWRITEENABLE, "color write" },
    { D3DRS_ALPHABLENDENABLE, "alpha blend" },
    { D3DRS_ALPHATESTENABLE, "alpha test" },
    { D3DRS_STENCILENABLE, "stencil enable" },
    { D3DRS_SCISSORTESTENABLE, "scissor enable" },
    { D3DRS_FOGENABLE, "fog enable" },
    { D3DRS_SRGBWRITEENABLE, "sRGB write" },
    { D3DRS_FILLMODE, "fill mode" },
    { D3DRS_TEXTUREFACTOR, "texture factor" },
};

inline constexpr MtaD3D9BracketStageEntry kMtaD3D9BracketStageStates[] = {
    { 0, D3DTSS_COLOROP, "stage 0 color op" },
    { 0, D3DTSS_COLORARG1, "stage 0 color arg 1" },
    { 0, D3DTSS_COLORARG2, "stage 0 color arg 2" },
    { 0, D3DTSS_ALPHAOP, "stage 0 alpha op" },
    { 0, D3DTSS_ALPHAARG1, "stage 0 alpha arg 1" },
    { 0, D3DTSS_ALPHAARG2, "stage 0 alpha arg 2" },
    { 0, D3DTSS_TEXTURETRANSFORMFLAGS, "stage 0 texture transform flags" },
    { 0, D3DTSS_TEXCOORDINDEX, "stage 0 texture coord index" },
    { 1, D3DTSS_COLOROP, "stage 1 color op" },
    { 1, D3DTSS_ALPHAOP, "stage 1 alpha op" },
    { 2, D3DTSS_COLOROP, "stage 2 color op" },
    { 2, D3DTSS_ALPHAOP, "stage 2 alpha op" },
    { 3, D3DTSS_COLOROP, "stage 3 color op" },
    { 3, D3DTSS_ALPHAOP, "stage 3 alpha op" },
    { 4, D3DTSS_COLOROP, "stage 4 color op" },
    { 4, D3DTSS_ALPHAOP, "stage 4 alpha op" },
    { 5, D3DTSS_COLOROP, "stage 5 color op" },
    { 5, D3DTSS_ALPHAOP, "stage 5 alpha op" },
    { 6, D3DTSS_COLOROP, "stage 6 color op" },
    { 6, D3DTSS_ALPHAOP, "stage 6 alpha op" },
    { 7, D3DTSS_COLOROP, "stage 7 color op" },
    { 7, D3DTSS_ALPHAOP, "stage 7 alpha op" },
};

inline constexpr MtaD3D9BracketSamplerEntry kMtaD3D9BracketSamplerStates[] = {
    { 0, D3DSAMP_MINFILTER, "min filter" },
    { 0, D3DSAMP_MAGFILTER, "mag filter" },
    { 0, D3DSAMP_MIPFILTER, "mip filter" },
    { 0, D3DSAMP_ADDRESSU, "address U" },
    { 0, D3DSAMP_ADDRESSV, "address V" },
    { 0, D3DSAMP_SRGBTEXTURE, "sRGB texture" },
};

struct MtaD3D9BracketState
{
    DWORD renderState[_countof( kMtaD3D9BracketRenderStates )]{};
    uint64_t renderReadMask = 0;
    DWORD stageState[_countof( kMtaD3D9BracketStageStates )]{};
    uint32_t stageReadMask = 0;
    DWORD samplerState[_countof( kMtaD3D9BracketSamplerStates )]{};
    uint32_t samplerReadMask = 0;
    HRESULT firstReadFailure = S_OK;
    const char* firstReadFailureName = nullptr;
    uint32_t readFailureCount = 0;
};

static_assert( _countof( kMtaD3D9BracketRenderStates ) <= 64, "one bit per render state in a 64-bit mask" );
static_assert( _countof( kMtaD3D9BracketStageStates ) <= 32, "one bit per stage state in a 32-bit mask" );
static_assert( _countof( kMtaD3D9BracketSamplerStates ) <= 32, "one bit per sampler state in a 32-bit mask" );

inline void CaptureMtaD3D9BracketState( IDirect3DDevice9* pDev, MtaD3D9BracketState& state )
{
    state = MtaD3D9BracketState{};
    if ( pDev == nullptr )
    {
        state.firstReadFailure = E_FAIL;
        state.firstReadFailureName = "device";
        state.readFailureCount = 1;
        return;
    }
    const auto noteFailure = [&state]( HRESULT hr, const char* name )
    {
        if ( SUCCEEDED( hr ) )
            return;
        ++state.readFailureCount;
        if ( SUCCEEDED( state.firstReadFailure ) )
        {
            state.firstReadFailure = hr;
            state.firstReadFailureName = name;
        }
    };
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketRenderStates ); ++i )
    {
        DWORD value = 0;
        const HRESULT hr = pDev->GetRenderState( kMtaD3D9BracketRenderStates[i].state, &value );
        if ( SUCCEEDED( hr ) )
        {
            state.renderState[i] = value;
            state.renderReadMask |= ( 1ull << i );
        }
        noteFailure( hr, kMtaD3D9BracketRenderStates[i].name );
    }
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketStageStates ); ++i )
    {
        DWORD value = 0;
        const MtaD3D9BracketStageEntry& entry = kMtaD3D9BracketStageStates[i];
        const HRESULT hr = pDev->GetTextureStageState( entry.stage, entry.type, &value );
        if ( SUCCEEDED( hr ) )
        {
            state.stageState[i] = value;
            state.stageReadMask |= ( 1u << i );
        }
        noteFailure( hr, entry.name );
    }
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketSamplerStates ); ++i )
    {
        DWORD value = 0;
        const MtaD3D9BracketSamplerEntry& entry = kMtaD3D9BracketSamplerStates[i];
        const HRESULT hr = pDev->GetSamplerState( entry.stage, entry.type, &value );
        if ( SUCCEEDED( hr ) )
        {
            state.samplerState[i] = value;
            state.samplerReadMask |= ( 1u << i );
        }
        noteFailure( hr, entry.name );
    }
}

inline HRESULT RestoreMtaD3D9BracketState( IDirect3DDevice9* pDev, const MtaD3D9BracketState& state )
{
    if ( pDev == nullptr )
        return E_FAIL;
    HRESULT hrFirstRefused = S_OK;
    const auto record = [&hrFirstRefused]( HRESULT hr )
    {
        if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
            hrFirstRefused = hr;
    };
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketRenderStates ); ++i )
    {
        if ( ( state.renderReadMask & ( 1ull << i ) ) != 0 )
            record( pDev->SetRenderState( kMtaD3D9BracketRenderStates[i].state, state.renderState[i] ) );
    }
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketStageStates ); ++i )
    {
        if ( ( state.stageReadMask & ( 1u << i ) ) != 0 )
        {
            const MtaD3D9BracketStageEntry& entry = kMtaD3D9BracketStageStates[i];
            record( pDev->SetTextureStageState( entry.stage, entry.type, state.stageState[i] ) );
        }
    }
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketSamplerStates ); ++i )
    {
        if ( ( state.samplerReadMask & ( 1u << i ) ) != 0 )
        {
            const MtaD3D9BracketSamplerEntry& entry = kMtaD3D9BracketSamplerStates[i];
            record( pDev->SetSamplerState( entry.stage, entry.type, state.samplerState[i] ) );
        }
    }
    return hrFirstRefused;
}

inline bool GetCapturedMtaD3D9BracketRenderState( const MtaD3D9BracketState& state, D3DRENDERSTATETYPE type,
                                                  DWORD& valueOut )
{
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketRenderStates ); ++i )
    {
        if ( kMtaD3D9BracketRenderStates[i].state == type && ( state.renderReadMask & ( 1ull << i ) ) != 0 )
        {
            valueOut = state.renderState[i];
            return true;
        }
    }
    return false;
}

inline bool GetCapturedMtaD3D9BracketSamplerState( const MtaD3D9BracketState& state, D3DSAMPLERSTATETYPE type,
                                                   DWORD& valueOut )
{
    for ( size_t i = 0; i < _countof( kMtaD3D9BracketSamplerStates ); ++i )
    {
        if ( kMtaD3D9BracketSamplerStates[i].stage == 0 && kMtaD3D9BracketSamplerStates[i].type == type &&
             ( state.samplerReadMask & ( 1u << i ) ) != 0 )
        {
            valueOut = state.samplerState[i];
            return true;
        }
    }
    return false;
}

// The bridge callbacks and D3D9 passes write device state outside the capture bracket, so the shader bridge's saved
// caller state is dropped on entry and on every exit path.
struct MtaCaptureStateGuard
{
    explicit MtaCaptureStateGuard( MtaPerf::InvalidationSite site = MtaPerf::InvalidationSite::Other ) : m_site( site )
    {
        MtaPerf::NoteInvalidation( m_site );
        CMtaShaderBridge::Instance().InvalidateCaptureState();
    }
    ~MtaCaptureStateGuard()
    {
        MtaPerf::NoteInvalidation( m_site );
        CMtaShaderBridge::Instance().InvalidateCaptureState();
    }
    MtaCaptureStateGuard( const MtaCaptureStateGuard& ) = delete;
    MtaCaptureStateGuard& operator=( const MtaCaptureStateGuard& ) = delete;

private:
    MtaPerf::InvalidationSite m_site;
};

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

inline const DWORD SCREEN_VERTEX_FVF = D3DFVF_XYZRHW | D3DFVF_TEX1;

MtaRowCopyPool* EnsureMtaRowCopyPool( MtaRowCopyPool*& pPool );
bool ShouldTryMtaRowCopyThreaded( size_t bytes );
bool CopyMtaRowsThreaded( MtaRowCopyPool* pPool, const unsigned char* pSource,
                          unsigned char* pDestination, size_t bytes );
bool CopyMtaRowsThreaded2D( MtaRowCopyPool* pPool, const unsigned char* pSource, size_t sourcePitch,
                            unsigned char* pDestination, size_t destinationPitch, size_t rowBytes, size_t rowCount );
void ReleaseMtaRowCopyPool( MtaRowCopyPool*& pPool );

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

inline bool MtaDebugError( const char* msg )
{
    return g_pDebug != nullptr && g_pDebug->printError( msg );
}

inline bool MtaDebugError( const string& msg )
{
    return g_pDebug != nullptr && g_pDebug->printError( msg );
}

inline bool MtaDebugRecord( const char* msg )
{
    return g_pDebug != nullptr && g_pDebug->printRecord( msg );
}

inline bool MtaDebugRecord( const string& msg )
{
    return g_pDebug != nullptr && g_pDebug->printRecord( msg );
}

inline bool MtaDebugMsg( const char* msg, int level = 0 )
{
    if ( g_pDebug == nullptr )
        return false;
    g_pDebug->printMsg( msg, level );
    return true;
}

// Lost, needs reset, or removed. None is worth drawing into.
inline bool IsDeviceUnavailable( HRESULT hr )
{
    return hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET || hr == D3DERR_DEVICEREMOVED;
}

inline bool IsReadableMemory( uintptr_t addr, size_t size,
                              MtaPerf::ReadabilitySite site = MtaPerf::ReadabilitySite::Other )
{
    MtaPerf::NoteReadability( site );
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

inline bool IsAddressInSpan( uintptr_t addr, uintptr_t base, size_t size )
{
    return addr >= base && size > 0 && addr < base + size;
}

// Foreign call targets must land on a committed executable page, not merely inside the module's address span.
bool IsMtaExecutableAddress( uintptr_t addr );

// MTA's Debug configuration appends a _d suffix to its module names, so both spellings are tried.
inline HMODULE GetMtaModule( const char* szReleaseName, const char* szDebugName )
{
    HMODULE hModule = GetModuleHandleA( szReleaseName );
    if ( hModule == nullptr )
        hModule = GetModuleHandleA( szDebugName );
    return hModule;
}
