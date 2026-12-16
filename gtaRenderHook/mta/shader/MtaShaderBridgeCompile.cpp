// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

// Reflects compiler outputs to check them against the assembly parse; UINT32_MAX means reflection failed.
uint32_t WritesColorMaskFromReflection( const void* pBytecode, size_t bytecodeSize )
{
    if ( pBytecode == nullptr || bytecodeSize == 0 )
        return UINT32_MAX;

    CComPtr<ID3D11ShaderReflection> reflection;
    if ( FAILED( D3DReflect( pBytecode, bytecodeSize, __uuidof( ID3D11ShaderReflection ),
                             reinterpret_cast<void**>( &reflection ) ) ) || reflection == nullptr )
        return UINT32_MAX;

    D3D11_SHADER_DESC shaderDesc{};
    if ( FAILED( reflection->GetDesc( &shaderDesc ) ) )
        return UINT32_MAX;

    uint32_t mask = 0u;
    for ( UINT i = 0; i < shaderDesc.OutputParameters; ++i )
    {
        D3D11_SIGNATURE_PARAMETER_DESC paramDesc{};
        // A parameter this class cannot read leaves the mask unknown rather than short, since a mask with no bit above bit 0 permits a replay.
        if ( FAILED( reflection->GetOutputParameterDesc( i, &paramDesc ) ) || paramDesc.SemanticName == nullptr )
            return UINT32_MAX;
        if ( !EqualsIgnoringCase( paramDesc.SemanticName, kColorOutputSemantic ) )
            continue;
        // A slot the mask cannot carry is unknown too. Slots 4 to 31 are carried, since the consumer refuses any bit above bit 0.
        if ( paramDesc.SemanticIndex >= 32u )
            return UINT32_MAX;
        mask |= ( 1u << paramDesc.SemanticIndex );
    }
    return mask;
}

bool CMtaShaderBridge::Impl::GetOrCompileVS( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt,
                     ID3D11VertexShader*& outVS, ID3D11InputLayout*& outIL, uint32_t* outSamplerMask )
{
    if ( outSamplerMask != nullptr )
        *outSamplerMask = 0xFFFFu;
    uint64_t key = 0;
    std::vector<unsigned char> bytecode;
    if ( pVS9 != nullptr )
    {
        auto ptrIt = vsBytecodeKey.find( pVS9 );
        if ( ptrIt != vsBytecodeKey.end() )
        {
            const uint64_t derived = ptrIt->second * 0x9E3779B97F4A7C15ULL +
                                     static_cast<uint64_t>( fmt ) * 0xC2B2AE3D27D4EB4FULL;
            auto cachedIt = vsCache.find( derived );
            if ( cachedIt != vsCache.end() )
            {
                if ( !cachedIt->second.transient )
                {
                    outVS = cachedIt->second.vs;
                    outIL = cachedIt->second.il;
                    if ( outVS != nullptr && outIL != nullptr && outSamplerMask != nullptr )
                        *outSamplerMask = cachedIt->second.samplerMask;
                    return outVS != nullptr && outIL != nullptr;
                }
                // Drop transient compile/create failure so a later draw retries readback and compile.
                ReleaseCom( cachedIt->second.vs );
                ReleaseCom( cachedIt->second.il );
                vsCache.erase( cachedIt );
            }
        }
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pVS9 ), sizeof( void* ) ) )
            return false;
        const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>( pVS9 );
        using TGetFn = HRESULT ( __stdcall * )( void*, void*, UINT* );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kShader9SlotGetFunction + 1 ) * sizeof( void* ) ) )
            return false;
        auto pfnGetFn = reinterpret_cast<TGetFn>( vt[kShader9SlotGetFunction] );
        UINT size = 0;
        if ( FAILED( pfnGetFn( pVS9, nullptr, &size ) ) || size == 0 || size > ( 1u << 20 ) )
            return false;
        bytecode.resize( size );
        if ( FAILED( pfnGetFn( pVS9, bytecode.data(), &size ) ) )
            return false;
        const uint64_t bytecodeKey = HashBytesFNV1a( bytecode.data(), bytecode.size(), 0x9E3779B97F4A7C15ULL );
        key = bytecodeKey * 0x9E3779B97F4A7C15ULL +
              static_cast<uint64_t>( fmt ) * 0xC2B2AE3D27D4EB4FULL;
        if ( ptrIt != vsBytecodeKey.end() )
        {
            if ( ptrIt->second != bytecodeKey )
                ptrIt->second = bytecodeKey;
        }
        else
        {
            pVS9->AddRef();
            vsBytecodeKey[pVS9] = bytecodeKey;
        }
    }
    else
    {
        key = static_cast<uint64_t>( fmt ) * 0x9E3779B97F4A7C15ULL;
    }

    auto it = vsCache.find( key );
    if ( it != vsCache.end() )
    {
        if ( !it->second.transient )
        {
            outVS = it->second.vs;
            outIL = it->second.il;
            if ( outVS != nullptr && outIL != nullptr && outSamplerMask != nullptr )
                *outSamplerMask = it->second.samplerMask;
            return outVS != nullptr && outIL != nullptr;
        }
        ReleaseCom( it->second.vs );
        ReleaseCom( it->second.il );
        vsCache.erase( it );
    }

    MtaPerf::Increment( MtaPerf::CounterMetric::ShaderCompileMisses );
    const MtaPerf::ScopedTimer perfCompile( MtaPerf::TimerMetric::ShaderCompile );
    std::string hlsl, err;
    // Only the translate is timed, and only while the record is still worth writing, so a call that compiles
    // nothing pays one comparison rather than a clock read on a path taken once per draw.
    const ULONGLONG translateStart = ( frameCounter <= 5 ) ? GetTickCount64() : 0;
    unsigned parsedSamplerMask = 0u;
    if ( pVS9 == nullptr )
    {
        CMtaShaderBridge::SynthesizeFixedFunctionHLSL( false, static_cast<int>( fmt ), hlsl );
        parsedSamplerMask = 1u;
    }
    else
    {
        CComPtr<ID3DBlob> asmBlob;
        if ( FAILED( D3DDisassemble( bytecode.data(), bytecode.size(),
                                     D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS, nullptr, &asmBlob ) ) || !asmBlob )
        {
            // Cached as failed, because the bytecode cannot change for this hash. Without the negative entry the
            // disassembly would retry every draw; caching it silently would hide why the replica renders nothing.
            ReportReplayIssue( ReplayIssueVSDisassemble,
                               "a vertex shader could not be disassembled, so every draw that uses it replays with no replica" );
            vsCache[key] = CachedVSEntry{};
            return false;
        }
        if ( !CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( static_cast<const char*>( asmBlob->GetBufferPointer() ),
                                                          false, static_cast<int>( fmt ), hlsl, err, nullptr, &parsedSamplerMask ) )
        {
            try
            {
                // Logged 1 time per session, so include the shader key to identify which shader failed.
                std::ostringstream text;
                text << "MtaShaderBridge VS translate failed for key " << std::hex << key << ": " << err;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            vsCache[key] = CachedVSEntry{};
            return false;
        }
    }

    CComPtr<ID3DBlob> dxbc;
    CComPtr<ID3DBlob> errBlob;
    if ( FAILED( D3DCompile( hlsl.data(), hlsl.size(), "MtaBridgeVS", nullptr, nullptr,
                             "main", "vs_4_0", 0, 0, &dxbc, &errBlob ) ) || !dxbc )
    {
        try
        {
            const char* msg = errBlob ? static_cast<const char*>( errBlob->GetBufferPointer() ) : "unknown compile error";
            std::ostringstream text;
            text << "MtaShaderBridge VS compile failed for key " << std::hex << key << ": " << msg;
            MtaShaderBridgeDebugError( text.str().c_str() );
        }
        catch ( ... )
        {
        }
        // Mark transient: an out-of-memory compile may succeed later or on a new device.
        CachedVSEntry refusal{};
        refusal.transient = true;
        vsCache[key] = refusal;
        return false;
    }

    CachedVSEntry entry{};
    if ( FAILED( device->CreateVertexShader( dxbc->GetBufferPointer(), dxbc->GetBufferSize(), nullptr, &entry.vs ) ) )
    {
        // A shader that compiles but will not create is otherwise negative-cached with nothing written, leaving a
        // replica that renders nothing silently. Mark the entry transient since the failure can die with the device.
        try
        {
            std::ostringstream text;
            text << "MtaShaderBridge VS create failed for key " << std::hex << key;
            MtaShaderBridgeDebugError( text.str().c_str() );
        }
        catch ( ... )
        {
        }
        CachedVSEntry refusal{};
        refusal.transient = true;
        vsCache[key] = refusal;
        return false;
    }

    std::vector<D3D11_INPUT_ELEMENT_DESC> layout;
    if ( fmt == EMtaVertexFormat::Skin )
    {
        layout = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,     0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "WEIGHTS",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "BONES",    0, DXGI_FORMAT_R8G8B8A8_UINT,      0, 52, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
    }
    else if ( fmt == EMtaVertexFormat::Im3D )
    {
        layout = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
    }
    else
    {
        layout = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
    }

    if ( FAILED( device->CreateInputLayout( layout.data(), layout.size(), dxbc->GetBufferPointer(),
                                            dxbc->GetBufferSize(), &entry.il ) ) )
    {
        // Report like the create gate; the cached refusal outlives the draw and would silence later mesh failures.
        try
        {
            std::ostringstream text;
            text << "MtaShaderBridge VS input layout create failed for key " << std::hex << key
                 << " and vertex format " << static_cast<int>( fmt );
            MtaShaderBridgeDebugError( text.str().c_str() );
        }
        catch ( ... )
        {
        }
        ReleaseCom( entry.vs );
        CachedVSEntry refusal{};
        refusal.transient = true;
        vsCache[key] = refusal;
        return false;
    }

    entry.samplerMask = parsedSamplerMask & 0xFFFFu;
    vsCache[key] = entry;
    RecordShaderTranslate( "vs", key, translateStart );
    outVS = entry.vs;
    outIL = entry.il;
    if ( outSamplerMask != nullptr )
        *outSamplerMask = entry.samplerMask;
    return true;
}

bool CMtaShaderBridge::Impl::GetOrCompilePS( IDirect3DPixelShader9* pPS9, ID3D11PixelShader*& outPS, uint32_t* outColorMask, uint32_t* outSamplerMask )
{
    if ( outColorMask != nullptr )
        *outColorMask = 0xFFFFFFFFu;
    if ( outSamplerMask != nullptr )
        *outSamplerMask = 0xFFu;
    uint64_t key = 0x517CC1B727220A95ULL;
    std::vector<unsigned char> bytecode;
    if ( pPS9 != nullptr )
    {
        auto ptrIt = psBytecodeKey.find( pPS9 );
        if ( ptrIt != psBytecodeKey.end() )
        {
            auto cachedIt = psCache.find( ptrIt->second );
            if ( cachedIt != psCache.end() )
            {
                if ( !cachedIt->second.transient )
                {
                    outPS = cachedIt->second.ps;
                    if ( outPS != nullptr )
                    {
                        if ( outColorMask != nullptr )
                            *outColorMask = cachedIt->second.writesColorMask;
                        if ( outSamplerMask != nullptr )
                            *outSamplerMask = cachedIt->second.samplerMask;
                    }
                    return outPS != nullptr;
                }
                // Drop transient compile/create failure so a later draw retries bytecode read and compile.
                ReleaseCom( cachedIt->second.ps );
                psCache.erase( cachedIt );
            }
        }
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pPS9 ), sizeof( void* ) ) )
            return false;
        const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>( pPS9 );
        using TGetFn = HRESULT ( __stdcall * )( void*, void*, UINT* );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kShader9SlotGetFunction + 1 ) * sizeof( void* ) ) )
            return false;
        auto pfnGetFn = reinterpret_cast<TGetFn>( vt[kShader9SlotGetFunction] );
        UINT size = 0;
        if ( FAILED( pfnGetFn( pPS9, nullptr, &size ) ) || size == 0 || size > ( 1u << 20 ) )
            return false;
        bytecode.resize( size );
        if ( FAILED( pfnGetFn( pPS9, bytecode.data(), &size ) ) )
            return false;
        key = HashBytesFNV1a( bytecode.data(), bytecode.size(), 0x517CC1B727220A95ULL );
        if ( ptrIt != psBytecodeKey.end() )
            ptrIt->second = key;
        else
        {
            pPS9->AddRef();
            psBytecodeKey[pPS9] = key;
        }
    }

    auto it = psCache.find( key );
    if ( it != psCache.end() )
    {
        if ( !it->second.transient )
        {
            outPS = it->second.ps;
            if ( outPS != nullptr )
            {
                if ( outColorMask != nullptr )
                    *outColorMask = it->second.writesColorMask;
                if ( outSamplerMask != nullptr )
                    *outSamplerMask = it->second.samplerMask;
            }
            return outPS != nullptr;
        }
        ReleaseCom( it->second.ps );
        psCache.erase( it );
    }

    MtaPerf::Increment( MtaPerf::CounterMetric::ShaderCompileMisses );
    const MtaPerf::ScopedTimer perfCompile( MtaPerf::TimerMetric::ShaderCompile );
    std::string hlsl, err;
    // Assembly-parsed colour mask; fixed-function stays 0 and the stored entry adds target 0.
    unsigned parsedColorMask = 0u;
    unsigned parsedSamplerMask = 0u;
    // Same gate as the vertex side: the clock read is skipped once the record can no longer be written.
    const ULONGLONG translateStart = ( frameCounter <= 5 ) ? GetTickCount64() : 0;
    if ( pPS9 == nullptr )
    {
        CMtaShaderBridge::SynthesizeFixedFunctionHLSL( true, 0, hlsl );
        parsedSamplerMask = 1u;
    }
    else
    {
        CComPtr<ID3DBlob> asmBlob;
        if ( FAILED( D3DDisassemble( bytecode.data(), bytecode.size(),
                                     D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS, nullptr, &asmBlob ) ) || !asmBlob )
        {
            // Cached as failed, because the bytecode cannot change for this hash. Without the negative entry the
            // disassembly would retry each draw; caching it silently would hide why the replica is missing.
            ReportReplayIssue( ReplayIssuePSDisassemble,
                               "a pixel shader could not be disassembled, so every draw that uses it replays with no replica" );
            psCache[key] = CachedPSEntry{};
            return false;
        }
        if ( !CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( static_cast<const char*>( asmBlob->GetBufferPointer() ),
                                                          true, 0, hlsl, err, &parsedColorMask, &parsedSamplerMask ) )
        {
            try
            {
                std::ostringstream text;
                text << "MtaShaderBridge PS translate failed for key " << std::hex << key << ": " << err;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            psCache[key] = CachedPSEntry{};
            return false;
        }
    }

    CComPtr<ID3DBlob> dxbc;
    CComPtr<ID3DBlob> errBlob;
    if ( FAILED( D3DCompile( hlsl.data(), hlsl.size(), "MtaBridgePS", nullptr, nullptr,
                             "main", "ps_4_0", 0, 0, &dxbc, &errBlob ) ) || !dxbc )
    {
        try
        {
            const char* msg = errBlob ? static_cast<const char*>( errBlob->GetBufferPointer() ) : "unknown compile error";
            std::ostringstream text;
            text << "MtaShaderBridge PS compile failed for key " << std::hex << key << ": " << msg;
            MtaShaderBridgeDebugError( text.str().c_str() );
        }
        catch ( ... )
        {
        }
        // Mark transient: an out-of-memory compile may succeed later or on a new device.
        CachedPSEntry refusal{};
        refusal.transient = true;
        psCache[key] = refusal;
        return false;
    }

    CachedPSEntry entry{};
    if ( FAILED( device->CreatePixelShader( dxbc->GetBufferPointer(), dxbc->GetBufferSize(), nullptr, &entry.ps ) ) )
    {
        // Report like the vertex create gate; the cached refusal would otherwise fail later draws silently.
        try
        {
            std::ostringstream text;
            text << "MtaShaderBridge PS create failed for key " << std::hex << key;
            MtaShaderBridgeDebugError( text.str().c_str() );
        }
        catch ( ... )
        {
        }
        CachedPSEntry refusal{};
        refusal.transient = true;
        psCache[key] = refusal;
        return false;
    }

    // Replica always declares SV_Target0 plus higher parsed bits, so the stored mask = parse | 1.
    entry.writesColorMask = parsedColorMask | 1u;
    entry.samplerMask = parsedSamplerMask & 0xFFFFu;
    // Reflection mismatch means the compiler dropped a target the source fills; UINT32_MAX means unreadable and is skipped.
    const uint32_t reflectedMask = WritesColorMaskFromReflection( dxbc->GetBufferPointer(), dxbc->GetBufferSize() );
    if ( reflectedMask != UINT32_MAX && reflectedMask != entry.writesColorMask )
    {
        try
        {
            std::ostringstream text;
            text << "the compiled replica declares a different set of colour outputs than the assembly writes, so a "
                    "target the source fills has none (assembly 0x" << entry.writesColorMask
                 << ", replica 0x" << reflectedMask << ")";
            ReportReplayIssue( ReplayIssueColorMaskReflectedDisagree, text.str().c_str() );
        }
        catch ( ... )
        {
            ReportReplayIssue( ReplayIssueColorMaskReflectedDisagree,
                               "the compiled replica declares a different set of colour outputs than the assembly writes" );
        }
    }
    psCache[key] = entry;
    RecordShaderTranslate( "ps", key, translateStart );
    outPS = entry.ps;
    if ( outColorMask != nullptr )
        *outColorMask = entry.writesColorMask;
    if ( outSamplerMask != nullptr )
        *outSamplerMask = entry.samplerMask;
    return true;
}
