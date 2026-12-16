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

// MTA's Debug configuration appends a _d suffix to its module names, so both spellings are tried.
inline HMODULE GetMtaModule( const char* szReleaseName, const char* szDebugName )
{
    HMODULE hModule = GetModuleHandleA( szReleaseName );
    if ( hModule == nullptr )
        hModule = GetModuleHandleA( szDebugName );
    return hModule;
}
