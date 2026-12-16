// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

ID3D11SamplerState* CMtaShaderBridge::Impl::GetDefaultSamplerState()
{
    if ( defaultSampler11 != nullptr || device == nullptr || context == nullptr )
        return defaultSampler11;

    D3D11_SAMPLER_DESC desc{};
    desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.MaxAnisotropy = 1;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    if ( SUCCEEDED( device->CreateSamplerState( &desc, &defaultSampler11 ) ) )
        return defaultSampler11;

    defaultSampler11 = nullptr;
    return nullptr;
}

bool CMtaShaderBridge::Impl::GetScissorTargetExtent( IDirect3DDevice9* pDev9, unsigned int& outWidth, unsigned int& outHeight )
{
    outWidth = scissorTargetWidth;
    outHeight = scissorTargetHeight;
    if ( scissorTargetValid && scissorTargetFrame == frameCounter )
        return outWidth != 0 && outHeight != 0;

    // One query a frame, including a failed one: a device that cannot answer now will not answer for the next
    // draw either, and repeating the query per scissor-enabled draw would be work on the capture path for a
    // number that cannot change until the target does.
    scissorTargetValid = true;
    scissorTargetFrame = frameCounter;
    scissorTargetWidth = 0;
    scissorTargetHeight = 0;

    IDirect3DSurface9* pRT0 = nullptr;
    if ( FAILED( pDev9->GetRenderTarget( 0, &pRT0 ) ) || pRT0 == nullptr )
        return false;

    D3DSURFACE_DESC rtDesc{};
    const HRESULT descResult = pRT0->GetDesc( &rtDesc );
    ReleaseCom( pRT0 );
    if ( FAILED( descResult ) )
        return false;

    scissorTargetWidth = rtDesc.Width;
    scissorTargetHeight = rtDesc.Height;
    outWidth = scissorTargetWidth;
    outHeight = scissorTargetHeight;
    return outWidth != 0 && outHeight != 0;
}

void CMtaShaderBridge::Impl::ReportReplayIssue( EReplayIssue issue, const char* text )
{
    const uint64_t bit = static_cast<uint64_t>( issue );
    if ( ( replayIssuesReported & bit ) != 0 )
        return;
    if ( g_pDebug == nullptr )
        return;
    bool reported = false;
    try
    {
        // Mark the issue reported only if the sink actually wrote the line.
        reported = g_pDebug->printError( std::string( "RenderHook MTA replay: " ) + text );
    }
    catch ( ... )
    {
        reported = false;
    }
    // Bit means the issue reached the file; a failed write stays clear so a later occurrence retries.
    if ( reported )
        replayIssuesReported |= bit;
}

void CMtaShaderBridge::Impl::ReportSceneSunRefusal( bool& flag, const char* text )
{
    if ( flag || text == nullptr )
        return;
    bool reported = false;
    try
    {
        reported = MtaShaderBridgeDebugError( ( std::string( "RenderHook MTA replay: " ) + text ).c_str() );
    }
    catch ( ... )
    {
        reported = false;
    }
    if ( reported )
        flag = true;
}

void CMtaShaderBridge::Impl::ReportRefusalDetail( EReplayIssue issue, const char* text, uint32_t refused, HRESULT hr )
{
    try
    {
        std::ostringstream hexText;
        hexText << std::hex << static_cast<unsigned long>( hr );
        std::string hex = hexText.str();
        std::ostringstream line;
        line << text << " (" << refused << " refused, first hr=0x";
        if ( hex.size() < 8 )
            line << std::string( 8 - hex.size(), '0' );
        line << hex << ")";
        ReportReplayIssue( issue, line.str().c_str() );
    }
    catch ( ... )
    {
        ReportReplayIssue( issue, text );
    }
}

// A cache miss translates and compiles inside the draw that met it, so its cost is paid by that draw's frame. Confined to the first frames.
void CMtaShaderBridge::Impl::RecordShaderTranslate( const char* stage, uint64_t shaderKey, ULONGLONG startTick )
{
    if ( g_pDebug == nullptr || startTick == 0 || frameCounter > 5 )
        return;
    try
    {
        std::ostringstream text;
        text << "MTA shader translate: stage=" << stage
             << " key=" << std::hex << shaderKey << std::dec
             << " ms=" << static_cast<unsigned long>( GetTickCount64() - startTick );
        MtaShaderBridgeDebugRecord( text.str().c_str() );
    }
    catch ( ... )
    {
    }
}

void CMtaShaderBridge::Impl::ReleaseD3D9OwnedObjects()
{
    for ( auto& kv : texCache )
    {
        ReleaseCom( kv.second.srv11 );
        ReleaseCom( kv.second.tex11 );
        ReleaseCom( kv.second.sysSurf9 );
        // shared9Surf is 1 of 4 owned objects; this is the only whole-cache teardown.
        ReleaseCom( kv.second.shared9Surf );
        // The entry holds a reference on its own key, so the address cannot be recycled under the mapping while a
        // captured draw still names it. Both this path and the frame prune give that reference back.
        kv.first->Release();
    }
    texCache.clear();
    itemChainCache.clear();
    scissorTargetValid = false;
    scissorTargetFrame = 0;
    // Release unwrapped reference strictly before proxy wrapper so CProxyDirect3DTexture reaches count == 0.
    ReleaseCom( realStage0Token9 );
    ReleaseCom( originalStage0Token9 );
    cachedDevice9 = nullptr;
    // Back to the ceiling because the re-awarding caps query can fail, and a failure leaving the floor truncates silently.
    psFloatConstCount9 = kPsFloatConstBudgetMax;
    // Every "already reported" record belongs to the device that just went away, so a stale record would silence its class.
    scissorProbeRecorded = false;
    depthNudgeRecorded = false;
    replayQueueRecorded = false;
    sceneSunReadRefusedReported = false;
    sceneSunWriteRefusedReported = false;
    replayIssuesReported = 0;
    captureBaselineDeclined = false;
    captureBaselineReady = false;
    // Drop transient negative cache entries for the departing device; permanent negatives stay.
    for ( auto it = vsCache.begin(); it != vsCache.end(); )
    {
        if ( !it->second.transient )
        {
            ++it;
            continue;
        }
        ReleaseCom( it->second.vs );
        ReleaseCom( it->second.il );
        it = vsCache.erase( it );
    }
    for ( auto it = psCache.begin(); it != psCache.end(); )
    {
        if ( !it->second.transient )
        {
            ++it;
            continue;
        }
        ReleaseCom( it->second.ps );
        it = psCache.erase( it );
    }
}

void CMtaShaderBridge::Impl::ReleaseAll()
{
    ClearQueuedDraws();
    for ( auto& kv : vsBytecodeKey ) kv.first->Release();
    vsBytecodeKey.clear();
    for ( auto& kv : psBytecodeKey ) kv.first->Release();
    psBytecodeKey.clear();
    ReleaseD3D9OwnedObjects();

    for ( auto& kv : vsCache )
    {
        ReleaseCom( kv.second.vs );
        ReleaseCom( kv.second.il );
    }
    vsCache.clear();
    for ( auto& kv : psCache )
        ReleaseCom( kv.second.ps );
    psCache.clear();
    // Keyed by the shader pointer, so it drops with the shaders: a recompiled shader can take over a released address.
    g_psColorMasks.clear();
    for ( auto& kv : blendCache ) ReleaseCom( kv.second );
    blendCache.clear();
    for ( auto& kv : depthCache ) ReleaseCom( kv.second );
    depthCache.clear();
    for ( auto& kv : rasterCache ) ReleaseCom( kv.second );
    rasterCache.clear();
    for ( auto& kv : samplerCache ) ReleaseCom( kv.second );
    samplerCache.clear();
    // Owned by D3D11, not by the proxy device, so it drops here rather than on a device reset.
    ReleaseCom( defaultSampler11 );

    for ( size_t i = 0; i < kReplayRingDepth; ++i )
    {
        ReleaseCom( im3dDynVB[i] );
        ReleaseCom( im3dDynIB[i] );
        im3dDynVBCap[i] = 0;
        im3dDynIBCap[i] = 0;
        ReleaseCom( skinCB11[i] );
        ReleaseCom( psCB11[i] );
        ReleaseCom( vsCB11[i] );
    }
    replayRingCursor = 0;
    ReleaseCom( context );
    ReleaseCom( device );
}

void CMtaShaderBridge::Impl::ClearQueuedDraws()
{
    for ( auto& d : queuedDraws )
    {
        ReleaseCom( d.vb );
        ReleaseCom( d.ib );
        for ( int s = 0; s < 8; ++s )
            ReleaseCom( d.srvs[s] );
    }
    queuedDraws.clear();
    skinBoneArena.clear();
    vsConstArena.clear();
    psConstArena.clear();
    for ( auto& m : passStateMemo )
        m.valid = false;
}

bool CMtaShaderBridge::Impl::EnsureSharedBuffers()
{
    if ( device == nullptr || context == nullptr )
        return false;

    // A single descriptor shape covers all 3 constant buffers, built once per ring slot. A null slot is retried, never trusted.
    const auto makeConstantBuffer = [this]( UINT structSize, ID3D11Buffer** ppOut ) -> bool
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = ( structSize + 15u ) & ~15u;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        return SUCCEEDED( device->CreateBuffer( &bd, nullptr, ppOut ) );
    };

    for ( size_t i = 0; i < kReplayRingDepth; ++i )
    {
        if ( vsCB11[i] == nullptr &&
             !makeConstantBuffer( static_cast<UINT>( sizeof( MtaVSConstantsCB ) ), &vsCB11[i] ) )
            return false;
        if ( psCB11[i] == nullptr &&
             !makeConstantBuffer( static_cast<UINT>( sizeof( MtaPSConstantsCB ) ), &psCB11[i] ) )
            return false;
        if ( skinCB11[i] == nullptr &&
             !makeConstantBuffer( static_cast<UINT>( sizeof( PerSkinMatrixBuffer ) ), &skinCB11[i] ) )
            return false;
    }
    return true;
}

bool CMtaShaderBridge::Impl::EnsureD3D9CaptureHelpers( IDirect3DDevice9* pDev9 )
{
    if ( pDev9 == nullptr )
        return false;
    if ( cachedDevice9 != pDev9 )
    {
        ReleaseD3D9OwnedObjects();
        cachedDevice9 = pDev9;
        D3DCAPS9 caps9{};
        if ( SUCCEEDED( pDev9->GetDeviceCaps( &caps9 ) ) )
            psFloatConstCount9 = ( caps9.PixelShaderVersion >= D3DPS_VERSION( 3, 0 ) ) ? kPsFloatConstBudgetMax
                                                                                     : kPsFloatConstBudgetMin;
    }
    if ( originalStage0Token9 == nullptr )
    {
        if ( FAILED( pDev9->CreateTexture( 1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &originalStage0Token9, nullptr ) ) )
            originalStage0Token9 = nullptr;
    }
    if ( originalStage0Token9 != nullptr && realStage0Token9 == nullptr )
    {
        // Probe needs the prior stage-0 binding to restore it; if that read fails, skip the probe rather than clearing stage 0.
        IDirect3DBaseTexture9* prevTex0 = nullptr;
        const HRESULT hrPrev = pDev9->GetTexture( 0, &prevTex0 );
        if ( FAILED( hrPrev ) )
            ReleaseCom( prevTex0 );
        const bool prevRead = SUCCEEDED( hrPrev );
        if ( !prevRead )
        {
            ReportReplayIssue( ReplayIssueStage0ProbeRead,
                               "the stage-0 binding could not be read, so the probe was not attempted and the saved "
                               "content is recognised by the token alone" );
        }
        else
        {
            const HRESULT hrBind = pDev9->SetTexture( 0, originalStage0Token9 );
            if ( FAILED( hrBind ) )
            {
                ReportReplayIssue( ReplayIssueStage0ProbeBind,
                                   "the stage-0 probe binding could not be written, so the probe was not run and "
                                   "the saved content is recognised by the token alone" );
            }
            else
            {
                const HRESULT hrProbe = pDev9->GetTexture( 0, &realStage0Token9 );
                if ( FAILED( hrProbe ) || realStage0Token9 == nullptr )
                {
                    ReleaseCom( realStage0Token9 );
                    ReportReplayIssue( ReplayIssueStage0ProbeRead,
                                       "the stage-0 probe read failed, so the device pointer is unknown and the "
                                       "saved content is recognised by the token alone" );
                }
                const HRESULT hrRestore = pDev9->SetTexture( 0, prevTex0 );
                if ( FAILED( hrRestore ) )
                {
                    ReportReplayIssue( ReplayIssueStage0ProbeRestore,
                                       "the stage-0 binding could not be restored after the probe, so the live "
                                       "device is left with the probe token bound" );
                }
            }
            ReleaseCom( prevTex0 );
        }
        if ( realStage0Token9 == nullptr )
        {
            realStage0Token9 = originalStage0Token9;
            realStage0Token9->AddRef();
        }
    }
    if ( !captureBaselineReady )
    {
        if ( captureBaselineDeclined )
            return false;
        // Applying this clean baseline every capture gives passes a known start instead of the prior draw's state.
        // Baseline writes hit the live device; the state block below saves and restores the found state right away.
        IDirect3DStateBlock9* preDefaultsState9 = nullptr;
        // The block is what hands the found state back, so the baseline below is written only once the block
        // exists. Without it, every write would outlive this call and report success on a leaked baseline.
        const HRESULT hrPreDefaultsState9 = pDev9->CreateStateBlock( D3DSBT_ALL, &preDefaultsState9 );
        if ( FAILED( hrPreDefaultsState9 ) || preDefaultsState9 == nullptr )
        {
            captureBaselineDeclined = true;
            ReportReplayIssue( ReplayIssueCaptureBaseline,
                               "the state block recording the found state could not be created, so the capture baseline is declined" );
            return false;
        }

        const SBaselineWriteResult baseline = ApplyCleanD3D9CaptureBaseline( pDev9 );
        if ( FAILED( baseline.firstRefused ) )
        {
            // Partial baseline is live, so restore found state before declining; read that result too so a failed restore is named.
            const HRESULT hrHandback = preDefaultsState9->Apply();
            ReleaseCom( preDefaultsState9 );
            captureBaselineDeclined = true;
            ReportReplayIssue( ReplayIssueCaptureBaseline,
                               SUCCEEDED( hrHandback )
                                   ? "a write establishing the capture baseline was refused, so the capture baseline is declined"
                                   : "a write establishing the capture baseline was refused and the found state could not be put back, so every later draw runs on part of it" );
            return false;
        }

        // The apply here is what keeps the baseline from outliving this function on any path that does not reach
        // the capture restore. The block taken before the first write is what makes that possible, and its create
        // is checked above for exactly that reason. A refused hand-back is declined instead of leaving the baseline live.
        const HRESULT hrHandback = preDefaultsState9->Apply();
        ReleaseCom( preDefaultsState9 );
        if ( FAILED( hrHandback ) )
        {
            captureBaselineDeclined = true;
            ReportReplayIssue( ReplayIssueCaptureBaseline,
                               "the state recorded before the capture baseline could not be put back, so the capture baseline is declined" );
            return false;
        }
        captureBaselineReady = true;
    }
    return originalStage0Token9 != nullptr && captureBaselineReady;
}

void CMtaShaderBridge::Impl::ReleaseNormalDeclaration()
{
    ReleaseCom( normalDeclaration );
    normalDeclarationDevice = nullptr;
}

IDirect3DVertexDeclaration9* CMtaShaderBridge::Impl::EnsureNormalDeclaration( IDirect3DDevice9* pDev9 )
{
    if ( normalDeclarationDevice == pDev9 && normalDeclaration != nullptr )
        return normalDeclaration;

    ReleaseNormalDeclaration();

    static const D3DVERTEXELEMENT9 kElements[] = {
        { 0, 0,  D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 12, D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL,   0 },
        { 0, 24, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
        { 0, 28, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END()
    };

    if ( FAILED( pDev9->CreateVertexDeclaration( kElements, &normalDeclaration ) ) )
        normalDeclaration = nullptr;

    normalDeclarationDevice = pDev9;
    return normalDeclaration;
}

// The mapped shader parameters read the scene's directional lights off the D3D9 device, and the game draws its world
// with prelit vertices so it never enables one. Without a light here the shader receives a black sun. The direction
// and colour are taken from the same tables the game's own time cycle drives.
void CMtaShaderBridge::Impl::EnsureSceneSunLight( IDirect3DDevice9* pDev9, bool& outAddedLight, DWORD& outSavedAmbient,
                          bool& outAmbientChanged, D3DLIGHT9& outSavedLight, bool& outLightChanged )
{
    outAddedLight = false;
    outSavedAmbient = 0;
    outAmbientChanged = false;
    outLightChanged = false;

    // The ambient tables are indexed by time period and then by weather, so an hour is not a valid subscript for
    // them: the game's own interpolated accessors are what the frame is actually lit with.
    auto ambientChannel = []( float unit ) -> DWORD
    {
        if ( !( unit > 0.0f ) )
            return 0;
        if ( unit >= 1.0f )
            return 255;
        return static_cast<DWORD>( unit * 255.0f );
    };
    {
        const DWORD ambient = D3DCOLOR_ARGB( 255,
                                             ambientChannel( CTimeCycle::GetAmbientRed() ),
                                             ambientChannel( CTimeCycle::GetAmbientGreen() ),
                                             ambientChannel( CTimeCycle::GetAmbientBlue() ) );
        // The saved value is only meaningful when the read succeeded, so the restore is gated on this flag rather
        // than on the saved value, which is zero when nothing was read.
        if ( SUCCEEDED( pDev9->GetRenderState( D3DRS_AMBIENT, &outSavedAmbient ) ) )
        {
            if ( SUCCEEDED( pDev9->SetRenderState( D3DRS_AMBIENT, ambient ) ) )
                outAmbientChanged = true;
            else
                ReportReplayIssue( ReplayIssueSceneOverrideHandback,
                                   "the ambient write was refused, so this frame draws without the configured ambient" );
        }
        else
        {
            ReportSceneSunRefusal( sceneSunReadRefusedReported,
                                  "the ambient state could not be read, so this frame draws without the configured ambient" );
        }
    }

    BOOL enabled = FALSE;
    // If light-enable read failed, leave the slot alone: exit would otherwise disable whatever was there.
    if ( FAILED( pDev9->GetLightEnable( 0, &enabled ) ) )
    {
        ReportReplayIssue( ReplayIssueLightEnableRead,
                           "the sun light slot could not be read, so this frame draws without the installed sun" );
        return;
    }
    if ( enabled )
        return;

    // The table holds 16 entries and the game steps its index with a mask of 15, so a value at or above the extent
    // means the engine data is not what this expects.
    const auto sunDirs = reinterpret_cast<const RwV3d*>( 0xB7CA50 );
    const auto currentSunDir = *reinterpret_cast<const unsigned int*>( 0xB79FD0 );
    if ( currentSunDir >= 16u )
        return;

    D3DLIGHT9 light{};
    light.Type = D3DLIGHT_DIRECTIONAL;
    light.Direction.x = sunDirs[currentSunDir].x;
    light.Direction.y = sunDirs[currentSunDir].y;
    light.Direction.z = sunDirs[currentSunDir].z;
    light.Diffuse.r = CTimeCycle::m_CurrentColours.m_nSunCoreRed / 255.0f;
    light.Diffuse.g = CTimeCycle::m_CurrentColours.m_nSunCoreGreen / 255.0f;
    light.Diffuse.b = CTimeCycle::m_CurrentColours.m_nSunCoreBlue / 255.0f;
    light.Diffuse.a = 1.0f;
    light.Ambient.r = light.Diffuse.r * 0.25f;
    light.Ambient.g = light.Diffuse.g * 0.25f;
    light.Ambient.b = light.Diffuse.b * 0.25f;
    light.Ambient.a = 1.0f;

    // The definition outlives this call and the baseline carries no lights, so the slot is read
    // before it is overwritten and handed back to the caller with the enable flag.
    if ( FAILED( pDev9->GetLight( 0, &outSavedLight ) ) )
    {
        ReportSceneSunRefusal( sceneSunReadRefusedReported,
                              "the sun light definition could not be read, so this frame draws without the installed sun" );
        return;
    }

    if ( SUCCEEDED( pDev9->SetLight( 0, &light ) ) )
    {
        outLightChanged = true;
        if ( SUCCEEDED( pDev9->LightEnable( 0, TRUE ) ) )
            outAddedLight = true;
        else
            ReportReplayIssue( ReplayIssueSceneOverrideHandback,
                               "enabling the sun light was refused, so this frame draws without the installed sun" );
    }
    else
    {
        ReportSceneSunRefusal( sceneSunWriteRefusedReported,
                              "writing the sun light was refused, so this frame draws without the installed sun" );
    }
}
