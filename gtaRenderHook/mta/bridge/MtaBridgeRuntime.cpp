// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

namespace
{
    constexpr ULONGLONG kMtaShaderScanRetryMs = 1000ull;

    bool GetModuleSpan( HMODULE hMod, uintptr_t& baseOut, size_t& sizeOut )
    {
        if ( hMod == nullptr )
            return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>( hMod );
        if ( !IsReadableMemory( base, sizeof( IMAGE_DOS_HEADER ), MtaPerf::ReadabilitySite::ResolveRuntime ) )
            return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>( base );
        if ( dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x4000 )
            return false;
        const uintptr_t ntAddr = base + static_cast<uintptr_t>( dos->e_lfanew );
        if ( !IsReadableMemory( ntAddr, sizeof( IMAGE_NT_HEADERS32 ), MtaPerf::ReadabilitySite::ResolveRuntime ) )
            return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>( ntAddr );
        if ( nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage == 0 )
            return false;
        baseOut = base;
        sizeOut = nt->OptionalHeader.SizeOfImage;
        return true;
    }

    // A slot that is about to be called must land on a committed page whose protection permits execution. Span
    // membership only says the address lies somewhere inside the module, which is equally true of the data that sits
    // between its code sections, and a __thiscall into such a page faults rather than being refused. The query is
    // always live: a cached region verdict can go stale when page protection changes or regions split.
    bool IsExecutableAddress( uintptr_t addr )
    {
        if ( addr == 0 )
            return false;
        MEMORY_BASIC_INFORMATION mbi{};
        if ( VirtualQuery( reinterpret_cast<LPCVOID>( addr ), &mbi, sizeof( mbi ) ) != sizeof( mbi ) )
            return false;
        const DWORD protection = mbi.Protect & 0xFF;
        return mbi.State == MEM_COMMIT &&
               ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) == 0 &&
               ( protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
                 protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY );
    }

    bool DecodeRelJumpTarget( uintptr_t site, uintptr_t modBase, size_t modSize, uintptr_t& targetOut )
    {
        if ( !IsReadableMemory( site, 5, MtaPerf::ReadabilitySite::ResolveRuntime ) )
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

    bool DecodeRelCallTarget( uintptr_t site, uintptr_t modBase, size_t modSize, uintptr_t& targetOut,
                              bool* outReadIncomplete = nullptr )
    {
        if ( !IsReadableMemory( site, 5, MtaPerf::ReadabilitySite::ResolveRuntime ) )
        {
            if ( outReadIncomplete != nullptr )
                *outReadIncomplete = true;
            return false;
        }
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

    bool DecodeEffectWrapperForwardTarget( uintptr_t entry, uintptr_t coreBase, size_t coreSize, uintptr_t& targetOut )
    {
        targetOut = 0;
        if ( !IsReadableMemory( entry, 16, MtaPerf::ReadabilitySite::ResolveRuntime ) )
            return false;
        const auto* code = reinterpret_cast<const unsigned char*>( entry );
        if ( code[0] != 0x55 || code[1] != 0x8B || code[2] != 0xEC )
            return false;
        for ( size_t i = 3; i + 8 <= 16; ++i )
        {
            if ( code[i] == 0x8B && code[i + 1] == 0x49 && code[i + 2] == 0x3C &&
                 ( code[i + 3] == 0xE9 || code[i + 3] == 0xE8 ) )
            {
                int32_t rel = 0;
                std::memcpy( &rel, code + i + 4, sizeof( rel ) );
                const uintptr_t site = entry + i + 8;
                const uintptr_t target = static_cast<uintptr_t>( static_cast<intptr_t>( site ) +
                                                                 static_cast<intptr_t>( rel ) );
                if ( !IsAddressInSpan( target, coreBase, coreSize ) || !IsExecutableAddress( target ) ||
                     !IsReadableMemory( target, 16, MtaPerf::ReadabilitySite::ResolveRuntime ) )
                    return false;
                targetOut = target;
                return true;
            }
        }
        return false;
    }

    bool ValidateEffectForwardThunk( uintptr_t entry, uintptr_t coreBase, size_t coreSize )
    {
        if ( !IsAddressInSpan( entry, coreBase, coreSize ) || !IsExecutableAddress( entry ) )
            return false;
        uintptr_t forwardTarget = 0;
        if ( DecodeEffectWrapperForwardTarget( entry, coreBase, coreSize, forwardTarget ) )
            return true;
        if ( !IsReadableMemory( entry, 8, MtaPerf::ReadabilitySite::ResolveRuntime ) )
            return false;
        const auto* code = reinterpret_cast<const unsigned char*>( entry );
        if ( code[0] != 0x8B || code[1] != 0x49 || code[2] != 0x3C || code[3] != 0xE9 )
            return false;
        int32_t rel = 0;
        std::memcpy( &rel, code + 4, sizeof( rel ) );
        const uintptr_t target = static_cast<uintptr_t>( static_cast<intptr_t>( entry + 8u ) +
                                                         static_cast<intptr_t>( rel ) );
        return IsAddressInSpan( target, coreBase, coreSize ) && IsExecutableAddress( target ) &&
               IsReadableMemory( target, 16, MtaPerf::ReadabilitySite::ResolveRuntime );
    }
} // namespace

bool IsMtaExecutableAddress( uintptr_t addr )
{
    return IsExecutableAddress( addr );
}

bool ValidateEffectWrapperEntry( uintptr_t entry, uintptr_t coreBase, size_t coreSize )
{
    if ( !IsAddressInSpan( entry, coreBase, coreSize ) || !IsExecutableAddress( entry ) ||
         !IsReadableMemory( entry, 16, MtaPerf::ReadabilitySite::ResolveRuntime ) )
        return false;
    uintptr_t forwardTarget = 0;
    return DecodeEffectWrapperForwardTarget( entry, coreBase, coreSize, forwardTarget );
}

bool CMtaBridge::CachedModulesCurrent()
{
    if ( !m_bModulesCached )
        return false;
    auto moduleCurrent = []( const char* pName, const char* pDebugName, HMODULE hCached,
                             uintptr_t expectedBase, size_t expectedSize ) -> bool
    {
        if ( hCached == nullptr )
            return false;
        HMODULE hNow = GetModuleHandleA( pName );
        if ( hNow == nullptr )
            hNow = GetModuleHandleA( pDebugName );
        if ( hNow != hCached )
            return false;
        if ( expectedBase == 0 || expectedSize == 0 )
            return false;
        uintptr_t base = 0;
        size_t size = 0;
        if ( !GetModuleSpan( hCached, base, size ) )
            return false;
        if ( base != expectedBase || size != expectedSize )
            return false;
        return true;
    };
    return moduleCurrent( "multiplayer_sa.dll", "multiplayer_sa_d.dll", m_hMultiModule, m_multiBase, m_multiSize ) &&
           moduleCurrent( "core.dll", "core_d.dll", m_hCoreModule, m_coreBase, m_coreSize ) &&
           moduleCurrent( "game_sa.dll", "game_sa_d.dll", m_hGameModule, m_gameBase, m_gameSize ) &&
           moduleCurrent( "client.dll", "client_d.dll", m_hClientModule, m_clientBase, m_clientSize );
}

void CMtaBridge::ClearResolvedRuntime()
{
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
    m_gameBase = 0;
    m_gameSize = 0;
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
    m_bShaderHelpersScanned = false;
    m_shaderHelpersDipFn = 0;
    m_shaderHelpersRetryTick = 0;
    m_bRuntimeFullyResolved = false;
    m_bEffectWrapperShapeReported = false;
}

// Locates the two calls a shader draw makes into the effect wrapper. Both are entered with the wrapper in ecx, read the
// effect pointer at +3C, and hand the call straight on, which is what separates them from the parameter passes called
// before them. They are taken in call order, so a build that does not keep the wrapper entry points in one adjacent
// block still resolves.
static bool FindEffectWrapCallPair( uintptr_t fnAddr, size_t maxBytes, uintptr_t coreBase, size_t coreSize,
                                    uintptr_t& outBegin, uintptr_t& outEnd, bool& outReadIncomplete )
{
    outBegin = 0;
    outEnd = 0;
    outReadIncomplete = false;

    if ( !IsAddressInSpan( fnAddr, coreBase, coreSize ) || !IsExecutableAddress( fnAddr ) )
        return false;
    if ( !IsReadableMemory( fnAddr, maxBytes, MtaPerf::ReadabilitySite::ResolveRuntime ) )
    {
        outReadIncomplete = true;
        return false;
    }

    const auto* code = reinterpret_cast<const unsigned char*>( fnAddr );
    for ( size_t i = 0; i + 5 <= maxBytes && outEnd == 0; ++i )
    {
        if ( code[i] != 0xE8 )
            continue;

        uintptr_t target = 0;
        if ( !DecodeRelCallTarget( fnAddr + i, coreBase, coreSize, target, &outReadIncomplete ) || target == outBegin )
            continue;
        if ( !IsExecutableAddress( target ) )
            continue;
        if ( !IsReadableMemory( target, 16, MtaPerf::ReadabilitySite::ResolveRuntime ) )
        {
            outReadIncomplete = true;
            continue;
        }

        const auto* callee = reinterpret_cast<const unsigned char*>( target );
        if ( callee[0] != 0x55 || callee[1] != 0x8B || callee[2] != 0xEC )
            continue;

        uintptr_t forwardTarget = 0;
        if ( !DecodeEffectWrapperForwardTarget( target, coreBase, coreSize, forwardTarget ) )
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
    const MtaPerf::ScopedTimer perfResolve( MtaPerf::TimerMetric::RuntimeResolve );
    MtaPerf::Increment( MtaPerf::CounterMetric::RuntimeResolveCalls );
    const auto readResolve = []( uintptr_t address, size_t size ) noexcept -> bool
    {
        return IsReadableMemory( address, size, MtaPerf::ReadabilitySite::ResolveRuntime );
    };
    if ( !IsMtaRuntimePresent() )
    {
        ClearResolvedRuntime();
        return false;
    }

    // A cached module generation that no longer matches the live handles/spans (a partial DLL reload) invalidates the
    // resolved state so the slow path below rebuilds hooks and handler slots against the current modules.
    if ( m_bModulesCached && !CachedModulesCurrent() )
        ClearResolvedRuntime();

    // Fast path: the resolved pointers and pinned handler slot are reused while the module generation and slot proof
    // stay current. A cleared handler slot fails the proof and falls through to the slow revalidation path.
    if ( m_bRuntimeFullyResolved && m_bModulesCached && m_pCore != nullptr && m_pRenderItemMgr != nullptr &&
         m_pResolvedHandlerSlot != nullptr && m_multiBase != 0 && m_multiSize != 0 &&
         m_clientBase != 0 && m_clientSize != 0 )
    {
        const uintptr_t slotAddr = reinterpret_cast<uintptr_t>( m_pResolvedHandlerSlot );
        if ( IsAddressInSpan( slotAddr, m_multiBase, m_multiSize ) &&
             readResolve( slotAddr, sizeof( void* ) ) )
        {
            const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>( slotAddr );
            if ( fnAddr != 0 && IsAddressInSpan( fnAddr, m_clientBase, m_clientSize ) &&
                 readResolve( fnAddr, 24 ) && IsExecutableAddress( fnAddr ) )
                return true;
        }
        m_bRuntimeFullyResolved = false;
        m_pResolvedHandlerSlot = nullptr;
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
    if ( m_gameBase == 0 || m_gameSize == 0 )
    {
        uintptr_t derivedGameBase = 0;
        size_t derivedGameSize = 0;
        if ( GetModuleSpan( hGame, derivedGameBase, derivedGameSize ) )
        {
            m_gameBase = derivedGameBase;
            m_gameSize = derivedGameSize;
        }
    }
    multiBase = m_multiBase;
    multiSize = m_multiSize;
    coreBase = m_coreBase;
    coreSize = m_coreSize;
    gameBase = m_gameBase;
    gameSize = m_gameSize;

    // Presence only: hook present means the pre is alpha-override only, absent means it is the only notification.
    {
        // Re-derived on every resolve, so a stub replaced later cant leave the flag set on the old one.
        uintptr_t entityStub = 0;
        bool bEntityRenderHookPresent = false;
        if ( DecodeRelJumpTarget( GTA_ENTITY_RENDER_HOOK, multiBase, multiSize, entityStub ) &&
             readResolve( entityStub, 64 ) )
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
    auto resolveHookHandlerSlot = [multiBase, multiSize, readResolve]( UINT_PTR gtaAddr ) -> TMtaVoidHandler*
    {
        uintptr_t stub = 0;
        if ( !DecodeRelJumpTarget( gtaAddr, multiBase, multiSize, stub ) || !readResolve( stub, 64 ) )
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
                if ( s1 == s2 && IsAddressInSpan( s1, multiBase, multiSize ) && readResolve( s1, sizeof( void* ) ) )
                    return reinterpret_cast<TMtaVoidHandler*>( s1 );
            }
        }
        return nullptr;
    };

    if ( m_ppPreRenderSkyHandler == nullptr )
    {
        uintptr_t stub = 0;
        if ( DecodeRelJumpTarget( GTA_CLOUDS_SKY_HOOK, multiBase, multiSize, stub ) && readResolve( stub, 16 ) )
        {
            const auto* code = reinterpret_cast<const unsigned char*>( stub );
            if ( code[0] == 0x60 )
            {
                uintptr_t onSky = 0;
                if ( DecodeRelCallTarget( stub + 1, multiBase, multiSize, onSky ) && readResolve( onSky, 12 ) )
                {
                    const auto* fn = reinterpret_cast<const unsigned char*>( onSky );
                    if ( fn[0] == 0xA1 )
                    {
                        uint32_t slot = 0;
                        std::memcpy( &slot, fn + 1, sizeof( slot ) );
                        if ( IsAddressInSpan( slot, multiBase, multiSize ) && readResolve( slot, sizeof( void* ) ) )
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
        if ( DecodeRelJumpTarget( GTA_RENDER_NONROAD_HOOK, multiBase, multiSize, stub ) && readResolve( stub, 80 ) )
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
    if ( m_pfnApplyShaderParams == nullptr && m_pDevice9 != nullptr &&
         readResolve( reinterpret_cast<uintptr_t>( m_pDevice9 ), sizeof( void* ) ) )
    {
        bool bScanReadIncomplete = false;
        auto tryResolveFromShaderFn = [this, coreBase, coreSize, readResolve, &bScanReadIncomplete]( uintptr_t shaderFn ) -> bool
        {
            if ( !IsAddressInSpan( shaderFn, coreBase, coreSize ) || !IsExecutableAddress( shaderFn ) )
                return false;
            if ( !readResolve( shaderFn, 0x380 ) )
            {
                bScanReadIncomplete = true;
                return false;
            }
            const auto* dipCode = reinterpret_cast<const unsigned char*>( shaderFn );
            for ( size_t i = 0; i + 22 <= 0x360; ++i )
            {
                if ( dipCode[i] == 0x8B && dipCode[i + 1] == 0xCE && dipCode[i + 2] == 0xE8 &&
                     dipCode[i + 7] == 0x8B && dipCode[i + 8] == 0xCB && dipCode[i + 9] == 0xE8 &&
                     dipCode[i + 14] == 0x8B && dipCode[i + 15] == 0xCB && dipCode[i + 16] == 0xE8 )
                {
                    uintptr_t applyParams = 0, applyCommon = 0, applyMapped = 0;
                    if ( DecodeRelCallTarget( shaderFn + i + 2, coreBase, coreSize, applyParams, &bScanReadIncomplete ) &&
                         DecodeRelCallTarget( shaderFn + i + 9, coreBase, coreSize, applyCommon, &bScanReadIncomplete ) &&
                         DecodeRelCallTarget( shaderFn + i + 16, coreBase, coreSize, applyMapped, &bScanReadIncomplete ) &&
                         IsExecutableAddress( applyParams ) && IsExecutableAddress( applyCommon ) &&
                         IsExecutableAddress( applyMapped ) )
                    {
                        if ( !ValidateEffectForwardThunk( applyCommon, coreBase, coreSize ) ||
                             !ValidateEffectForwardThunk( applyMapped, coreBase, coreSize ) )
                        {
                            if ( !m_bEffectWrapperShapeReported )
                            {
                                m_bEffectWrapperShapeReported = MtaDebugError(
                                    "MTA bridge: the resolved effect wrapper parameter thunks did not expose an accepted in-core, "
                                    "readable, executable forwarding target, so this effect wrapper candidate is refused" );
                            }
                            return false;
                        }
                        if ( IsAddressInSpan( applyCommon, coreBase, coreSize ) )
                        {
                            if ( !readResolve( applyCommon, 0x48 ) )
                                bScanReadIncomplete = true;
                            else
                            {
                                const auto* ew = reinterpret_cast<const unsigned char*>( applyCommon );
                                if ( ew[0] == 0x8B && ew[1] == 0x49 && ew[2] == 0x3C && ew[3] == 0xE9 &&
                                     applyMapped == applyCommon + 0x10 &&
                                     ew[0x10] == 0x8B && ew[0x11] == 0x49 && ew[0x12] == 0x3C && ew[0x13] == 0xE9 &&
                                     ew[0x20] == 0x55 && ew[0x21] == 0x8B && ew[0x22] == 0xEC && ew[0x23] == 0x8B && ew[0x24] == 0x49 && ew[0x25] == 0x3C &&
                                     ew[0x30] == 0x55 && ew[0x31] == 0x8B && ew[0x32] == 0xEC && ew[0x33] == 0x8B && ew[0x34] == 0x49 && ew[0x35] == 0x3C &&
                                     ValidateEffectWrapperEntry( applyCommon + 0x20, coreBase, coreSize ) &&
                                     ValidateEffectWrapperEntry( applyCommon + 0x30, coreBase, coreSize ) )
                                {
                                    m_pfnApplyShaderParams = reinterpret_cast<void*>( applyParams );
                                    m_pfnApplyCommonHandles = reinterpret_cast<void*>( applyCommon );
                                    m_pfnApplyMappedHandles = reinterpret_cast<void*>( applyMapped );
                                    m_pfnEffectBegin = reinterpret_cast<void*>( applyCommon + 0x20 );
                                    m_pfnEffectEnd = reinterpret_cast<void*>( applyCommon + 0x30 );
                                    return true;
                                }
                            }
                        }

                        // The offsets above hold only while the four entry points sit in one adjacent block, which a
                        // debug build does not arrange. The wrapper's two calls are located from their own call sites
                        // instead, so the draw can still be bridged when the block layout cannot be confirmed.
                        uintptr_t wrapBegin = 0, wrapEnd = 0;
                        bool bWrapReadIncomplete = false;
                        const bool bWrapFound = FindEffectWrapCallPair( shaderFn, 0x360, coreBase, coreSize, wrapBegin, wrapEnd, bWrapReadIncomplete );
                        if ( bWrapReadIncomplete )
                            bScanReadIncomplete = true;
                        if ( bWrapFound )
                        {
                            if ( !ValidateEffectWrapperEntry( wrapBegin, coreBase, coreSize ) ||
                                 !ValidateEffectWrapperEntry( wrapEnd, coreBase, coreSize ) )
                            {
                                if ( !m_bEffectWrapperShapeReported )
                                {
                                    m_bEffectWrapperShapeReported = MtaDebugError(
                                        "MTA bridge: the resolved effect wrapper entry points did not expose an in-core, "
                                        "readable, executable forwarding target, so this effect wrapper candidate is refused" );
                                }
                                return false;
                            }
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

        auto scanFunctionForShaderDraw = [coreBase, coreSize, &tryResolveFromShaderFn, readResolve, &bScanReadIncomplete]( uintptr_t fnAddr, size_t maxBytes ) -> bool
        {
            if ( !IsAddressInSpan( fnAddr, coreBase, coreSize ) || !IsExecutableAddress( fnAddr ) )
                return false;
            if ( !readResolve( fnAddr, maxBytes ) )
            {
                bScanReadIncomplete = true;
                return false;
            }
            const auto* code = reinterpret_cast<const unsigned char*>( fnAddr );
            for ( size_t i = 0; i + 10 <= maxBytes; ++i )
            {
                if ( code[i] == 0x56 && code[i + 1] == 0x53 && code[i + 2] == 0xE8 )
                {
                    uintptr_t candidate = 0;
                    if ( DecodeRelCallTarget( fnAddr + i + 2, coreBase, coreSize, candidate, &bScanReadIncomplete ) &&
                         tryResolveFromShaderFn( candidate ) )
                    {
                        return true;
                    }
                }
            }
            return tryResolveFromShaderFn( fnAddr );
        };

        const uintptr_t* devVtbl = *reinterpret_cast<const uintptr_t* const*>( m_pDevice9 );
        if ( readResolve( reinterpret_cast<uintptr_t>( devVtbl ), 85 * sizeof( void* ) ) )
        {
            const uintptr_t dipFn = devVtbl[82];
            const ULONGLONG now = GetTickCount64();
            const bool neverTested = ( m_shaderHelpersDipFn == 0 && m_shaderHelpersRetryTick == 0 );
            const bool dipChanged = m_shaderHelpersDipFn != dipFn;
            const bool retryDue = ( m_shaderHelpersRetryTick == 0 ) || now >= m_shaderHelpersRetryTick;
            if ( !m_bShaderHelpersScanned && ( neverTested || dipChanged || retryDue ) )
            {
                m_shaderHelpersDipFn = dipFn;
                if ( coreBase == 0 || coreSize == 0 )
                {
                    m_bShaderHelpersScanned = false;
                    m_shaderHelpersRetryTick = now + kMtaShaderScanRetryMs;
                }
                else if ( !IsAddressInSpan( dipFn, coreBase, coreSize ) )
                {
                    // The scan only inspects functions inside core, so an outside-core slot leaves no candidate.
                    // Retry when the vtable slot changes or after the bounded interval rather than latching.
                    m_bShaderHelpersScanned = false;
                    m_shaderHelpersRetryTick = now + kMtaShaderScanRetryMs;
                }
                else if ( IsExecutableAddress( dipFn ) && readResolve( dipFn, 0x100 ) )
                {
                    if ( !scanFunctionForShaderDraw( dipFn, 0x100 ) )
                    {
                        const auto* code = reinterpret_cast<const unsigned char*>( dipFn );
                        for ( size_t i = 0; i + 5 <= 0x100; ++i )
                        {
                            if ( code[i] == 0xE8 )
                            {
                                uintptr_t midFn = 0;
                                if ( DecodeRelCallTarget( dipFn + i, coreBase, coreSize, midFn, &bScanReadIncomplete ) &&
                                     scanFunctionForShaderDraw( midFn, 0x240 ) )
                                {
                                    break;
                                }
                            }
                        }
                    }
                    if ( m_pfnApplyShaderParams != nullptr )
                    {
                        m_bShaderHelpersScanned = true;
                        m_shaderHelpersRetryTick = 0;
                    }
                    else if ( !bScanReadIncomplete )
                    {
                        // A complete negative scan is retried after a bounded interval or when the slot changes.
                        m_bShaderHelpersScanned = false;
                        m_shaderHelpersRetryTick = now + kMtaShaderScanRetryMs;
                    }
                    else
                    {
                        // A truncated read is retried on the next resolve without waiting for the interval.
                        m_bShaderHelpersScanned = false;
                        m_shaderHelpersRetryTick = 0;
                    }
                }
                else
                {
                    m_bShaderHelpersScanned = false;
                    m_shaderHelpersRetryTick = now + kMtaShaderScanRetryMs;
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
            m_bRuntimeFullyResolved = false;
            // Drop only the module cache so the next resolve retries; ClearResolvedRuntime would re-arm the outcome record.
            m_bModulesCached = false;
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

    auto readHandlerFn = [clientBase, clientSize, readResolve]( TMtaVoidHandler* ppHandler ) -> uintptr_t
    {
        if ( ppHandler == nullptr || !readResolve( reinterpret_cast<uintptr_t>( ppHandler ), sizeof( void* ) ) )
            return 0;
        const uintptr_t fn = reinterpret_cast<uintptr_t>( *ppHandler );
        if ( !IsAddressInSpan( fn, clientBase, clientSize ) || !readResolve( fn, 24 ) || !IsExecutableAddress( fn ) )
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
        m_bRuntimeFullyResolved = false;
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
            if ( IsAddressInSpan( gCoreAddr, clientBase, clientSize ) && readResolve( gCoreAddr, sizeof( void* ) ) )
            {
                void* pCore = *reinterpret_cast<void* const*>( static_cast<uintptr_t>( gCoreAddr ) );
                if ( readResolve( reinterpret_cast<uintptr_t>( pCore ), sizeof( void* ) ) )
                {
                    const uintptr_t* coreVtbl = *reinterpret_cast<const uintptr_t* const*>( pCore );
                    // Each slot below is read out of a foreign vtable and then called, so each is tested for the property
                    // a call needs: inside the module that owns the vtable, and on a page that may be entered. The
                    // version call is the one slot no result of its own can gate, because it produces the value the gate
                    // would use, so the two tests above are what stand in front of it and the remaining four are called
                    // only after it has answered.
                    if ( readResolve( reinterpret_cast<uintptr_t>( coreVtbl ), 10 * sizeof( void* ) ) &&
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

                            if ( pGraphics != nullptr && readResolve( reinterpret_cast<uintptr_t>( pGraphics ), sizeof( void* ) ) )
                            {
                                const uintptr_t* gfxVtbl = *reinterpret_cast<const uintptr_t* const*>( pGraphics );
                                if ( readResolve( reinterpret_cast<uintptr_t>( gfxVtbl ), 42 * sizeof( void* ) ) &&
                                     IsAddressInSpan( gfxVtbl[39], coreBase, coreSize ) && IsExecutableAddress( gfxVtbl[39] ) )
                                {
                                    pRim = reinterpret_cast<TGetPtrFn>( gfxVtbl[39] )( pGraphics );
                                }
                            }
                            if ( pGame != nullptr && gameBase != 0 && gameSize != 0 &&
                                 readResolve( reinterpret_cast<uintptr_t>( pGame ), sizeof( void* ) ) )
                            {
                                const uintptr_t* gameVtbl = *reinterpret_cast<const uintptr_t* const*>( pGame );
                                if ( readResolve( reinterpret_cast<uintptr_t>( gameVtbl ), 32 * sizeof( void* ) ) &&
                                     IsAddressInSpan( gameVtbl[28], gameBase, gameSize ) && IsExecutableAddress( gameVtbl[28] ) )
                                {
                                    pRw = reinterpret_cast<TGetPtrFn>( gameVtbl[28] )( pGame );
                                }
                            }

                            if ( pRim != nullptr && readResolve( reinterpret_cast<uintptr_t>( pRim ), sizeof( void* ) ) )
                            {
                                const uintptr_t* rimVtbl = *reinterpret_cast<const uintptr_t* const*>( pRim );
                                if ( readResolve( reinterpret_cast<uintptr_t>( rimVtbl ), 32 * sizeof( void* ) ) &&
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

    const bool bResolved = m_pCore != nullptr && m_pRenderItemMgr != nullptr;
    m_bRuntimeFullyResolved = bResolved && m_pfnApplyShaderParams != nullptr && m_pResolvedHandlerSlot != nullptr;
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

void CMtaBridge::InvokePreDrawWorld()
{
    m_bSceneRanThisFrame = false;
    m_bDepthConvertedThisFrame = false;
    m_bFrameTextureUploaded = false;
    if ( !m_bActive || m_pDevice9 == nullptr )
        return;
    const MtaCaptureStateGuard captureStateGuard( MtaPerf::InvalidationSite::GuardPreDrawWorld );
    if ( !ResolveMtaRuntime() )
        return;

    // Capture the base D3D9 depth-stencil surface before PreDrawWorld may swap to INTZ/DF24.
    if ( m_pDefaultDSV9 == nullptr )
    {
        IDirect3DSurface9* pDefaultDSV9 = nullptr;
        if ( SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pDefaultDSV9 ) ) && pDefaultDSV9 != nullptr )
            m_pDefaultDSV9 = pDefaultDSV9;
        else
            ReleaseInterface( pDefaultDSV9 );
    }

    // PreDrawWorld only keeps the scene depth a DEPTHBUFFER can read when the device already holds one, and a present
    // that ran earlier in the frame leaves none bound, so the base surface is put back before the handler is called.
    if ( m_pDefaultDSV9 != nullptr )
    {
        IDirect3DSurface9* pBoundDSV9 = nullptr;
        const bool bHasDepthBound = SUCCEEDED( m_pDevice9->GetDepthStencilSurface( &pBoundDSV9 ) ) && pBoundDSV9 != nullptr;
        ReleaseInterface( pBoundDSV9 );
        if ( !bHasDepthBound )
        {
            const HRESULT hrAttach = m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );
            if ( FAILED( hrAttach ) )
            {
                if ( !m_bPreDrawDepthAttachRefusedReported )
                {
                    char line[256];
                    snprintf( line, sizeof( line ),
                              "MTA bridge: the device refused the base depth surface before PreDrawWorld (0x%08lX), "
                              "so the handler is skipped and the saved scene depth is dropped",
                              static_cast<unsigned long>( hrAttach ) );
                    m_bPreDrawDepthAttachRefusedReported = MtaDebugError( line );
                }
                ReleaseInterface( m_pSavedSceneDepthTex9 );
                return;
            }
            m_bPreDrawDepthAttachRefusedReported = false;
        }
        else
        {
            m_bPreDrawDepthAttachRefusedReported = false;
        }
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
        if ( fn != nullptr && IsAddressInSpan( reinterpret_cast<uintptr_t>( fn ), clientBase, clientSize ) &&
             IsExecutableAddress( reinterpret_cast<uintptr_t>( fn ) ) )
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
            else
            {
                ReleaseInterface( pContainerTex );
            }
        }
    }
    ReleaseInterface( pCurDSV9 );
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
    {
        const MtaCaptureStateGuard captureStateGuard( MtaPerf::InvalidationSite::GuardEntityPre );
        return m_pfnEntityRenderPre( pEntity );
    }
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
    {
        const MtaCaptureStateGuard captureStateGuard( MtaPerf::InvalidationSite::GuardEntityPost );
        m_pfnEntityRenderPost( pEntity );
    }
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
