// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

namespace
{
    int CaptureRenderStateIndex( D3DRENDERSTATETYPE state )
    {
        for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
        {
            if ( kCaptureRenderStates[i].dwState == static_cast<DWORD>( state ) )
                return static_cast<int>( i );
        }
        return -1;
    }

    int CaptureStageStateIndex( D3DTEXTURESTAGESTATETYPE state )
    {
        for ( size_t i = 0; i < _countof( kCaptureStageStates ); ++i )
        {
            if ( kCaptureStageStates[i].dwState == static_cast<DWORD>( state ) )
                return static_cast<int>( i );
        }
        return -1;
    }

    int CaptureSamplerStateIndex( D3DSAMPLERSTATETYPE state )
    {
        for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
        {
            if ( kCaptureSamplerStates[i].dwState == static_cast<DWORD>( state ) )
                return static_cast<int>( i );
        }
        return -1;
    }
}

bool CMtaShaderBridge::Impl::CaptureShaderItemPasses( void* pShaderItem, bool isLayer,
                              RwRaster* pOriginalRaster,
                              const RwMatrix* pWorldMatrix,
                              RwRGBA diffuseColor,
                              const CapturedPassDraw& baseGeometry,
                              const RwV3d* pSamplePos )
{
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() || pShaderItem == nullptr )
        return false;

    IDirect3DDevice9* pDev9 = bridge->GetD3D9Device();
    if ( pDev9 == nullptr )
        return false;
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfCaptureTotal( MtaPerf::TimerMetric::CaptureTotal, perfEnabled );

    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pShaderItem ), kShaderItemOffInstance + sizeof( void* ),
                         MtaPerf::ReadabilitySite::CaptureItem ) )
        return false;

    // A lookup per item per frame instead of 4 kernel queried proofs; the cached entry is what the walk would return.
    float fMaxDistanceSq = 0.0f;
    void* pShaderInst = nullptr;
    void* pEffectWrap = nullptr;
    void* pEffectObj = nullptr;
    auto chainIt = itemChainCache.find( pShaderItem );
    // Released effects leave stale pointers readable, so re-prove all 3 spans here (cached proof lasts 1 frame).
    const bool bChainCached = chainIt != itemChainCache.end() &&
                              IsObjectSpanReadable( chainIt->second.pShaderInst, kShaderInstOffWrap + sizeof( void* ), g_validationEpoch,
                                                    MtaPerf::ReadabilitySite::CaptureItem ) &&
                              IsObjectSpanReadable( chainIt->second.pEffectWrap, kEffectWrapOffEffect + sizeof( void* ), g_validationEpoch,
                                                    MtaPerf::ReadabilitySite::CaptureItem ) &&
                              IsObjectSpanReadable( chainIt->second.pEffectObj, sizeof( void* ), g_validationEpoch,
                                                    MtaPerf::ReadabilitySite::CaptureItem );
    if ( bChainCached )
    {
        fMaxDistanceSq = chainIt->second.fMaxDistanceSq;
        pShaderInst = chainIt->second.pShaderInst;
        pEffectWrap = chainIt->second.pEffectWrap;
        pEffectObj = chainIt->second.pEffectObj;
    }
    else
    {
        if ( chainIt != itemChainCache.end() )
            itemChainCache.erase( chainIt );
        fMaxDistanceSq = *reinterpret_cast<const float*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffMaxDistSq );

        pShaderInst = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffInstance );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pShaderInst ), kShaderInstOffWrap + sizeof( void* ),
                             MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;
        pEffectWrap = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderInst ) + kShaderInstOffWrap );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pEffectWrap ), kEffectWrapOffEffect + sizeof( void* ),
                             MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;
        pEffectObj = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pEffectWrap ) + kEffectWrapOffEffect );
        if ( pEffectObj == nullptr || !IsReadableMem( reinterpret_cast<uintptr_t>( pEffectObj ), sizeof( void* ),
                                                      MtaPerf::ReadabilitySite::CaptureItem ) )
            return false;

        Impl::SItemChain resolved;
        resolved.pShaderInst = pShaderInst;
        resolved.pEffectWrap = pEffectWrap;
        resolved.pEffectObj = pEffectObj;
        resolved.fMaxDistanceSq = fMaxDistanceSq;
        itemChainCache.emplace( pShaderItem, resolved );
        MtaPerf::Increment( MtaPerf::CounterMetric::ItemChainInsertions );
        MtaPerf::RecordMaximum( MtaPerf::CounterMetric::ItemChainMaxEntries,
                                static_cast<std::uint64_t>( itemChainCache.size() ) );
    }

    void *pfnApplyParams = nullptr, *pfnApplyCommon = nullptr, *pfnApplyMapped = nullptr;
    void *pfnEffectBegin = nullptr, *pfnEffectEnd = nullptr;
    bridge->GetResolvedShaderCalls( &pfnApplyParams, &pfnApplyCommon, &pfnApplyMapped, &pfnEffectBegin, &pfnEffectEnd );
    if ( !pfnApplyParams || !pfnApplyCommon || !pfnApplyMapped || !pfnEffectBegin || !pfnEffectEnd )
        return false;

    const float* mainView = bridge->GetMainViewMatrix();
    const float* mainRevProj = bridge->GetMainRevZProjMatrix();
    // Two depth conventions coexist by design: this slot carries the reversed-Z projection that matches
    // RenderHook's DSV and its GreaterEqual depth state, while DEPTHBUFFER carries a standard-Z copy produced
    // by the bridge's depth convert pass. A shader that mixes the two must convert, and gProjection must not
    // be changed to the standard form without also flipping the depth comparison.
    D3DMATRIX identityMatrix{};
    identityMatrix._11 = 1.0f;
    identityMatrix._22 = 1.0f;
    identityMatrix._33 = 1.0f;
    identityMatrix._44 = 1.0f;
    D3DMATRIX d3dWorld = identityMatrix;
    D3DMATRIX d3dView = identityMatrix;
    D3DMATRIX d3dProj = identityMatrix;
    RwMatrixToD3DMATRIX( pWorldMatrix, d3dWorld );
    // Read view/projection separately so 1 refusal doesnt drop the other; each failed slot falls back to identity.
    bool viewReadOk = true;
    if ( mainView != nullptr )
    {
        std::memcpy( &d3dView, mainView, sizeof( d3dView ) );
    }
    else
    {
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
        if ( FAILED( pDev9->GetTransform( D3DTS_VIEW, &d3dView ) ) )
        {
            d3dView = identityMatrix;
            viewReadOk = false;
        }
    }
    bool projReadOk = true;
    if ( mainRevProj != nullptr )
    {
        std::memcpy( &d3dProj, mainRevProj, sizeof( d3dProj ) );
    }
    else
    {
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
        if ( FAILED( pDev9->GetTransform( D3DTS_PROJECTION, &d3dProj ) ) )
        {
            d3dProj = identityMatrix;
            projReadOk = false;
        }
    }
    const bool transformReadOk = viewReadOk && projReadOk;
    if ( !transformReadOk )
    {
        const char* const message =
            !viewReadOk && !projReadOk
                ? "the camera view and projection transforms could not be read, so the replay uses the identity for both and this draw keeps its place"
                : !viewReadOk
                    ? "the camera view transform could not be read, so the replay uses the identity for it and this draw keeps its place"
                    : "the camera projection transform could not be read, so the replay uses the identity for it and this draw keeps its place";
        ReportReplayIssue( ReplayIssueSceneTransformRead, message );
    }

    if ( transformReadOk && std::isfinite( fMaxDistanceSq ) && fMaxDistanceSq > 0.0f )
    {
        const float camX = -( d3dView._41 * d3dView._11 + d3dView._42 * d3dView._12 + d3dView._43 * d3dView._13 );
        const float camY = -( d3dView._41 * d3dView._21 + d3dView._42 * d3dView._22 + d3dView._43 * d3dView._23 );
        const float camZ = -( d3dView._41 * d3dView._31 + d3dView._42 * d3dView._32 + d3dView._43 * d3dView._33 );

        bool hasSamplePos = false;
        float objX = 0.0f, objY = 0.0f, objZ = 0.0f;
        // Vertices describe the real world-space location, so they are preferred; the matrix translation is
        // the fallback and is a valid position even when it is the origin.
        if ( baseGeometry.inlineGeometry != nullptr &&
             !baseGeometry.inlineGeometry->vertices.empty() &&
             baseGeometry.inlineGeometry->vertices.size() >= sizeof( RwIm3DVertex ) )
        {
            const auto* verts = reinterpret_cast<const RwIm3DVertex*>( baseGeometry.inlineGeometry->vertices.data() );
            const float lx = verts[0].objVertex.x;
            const float ly = verts[0].objVertex.y;
            const float lz = verts[0].objVertex.z;
            objX = lx * d3dWorld._11 + ly * d3dWorld._21 + lz * d3dWorld._31 + d3dWorld._41;
            objY = lx * d3dWorld._12 + ly * d3dWorld._22 + lz * d3dWorld._32 + d3dWorld._42;
            objZ = lx * d3dWorld._13 + ly * d3dWorld._23 + lz * d3dWorld._33 + d3dWorld._43;
            hasSamplePos = true;
        }
        else if ( pSamplePos != nullptr )
        {
            objX = pSamplePos->x;
            objY = pSamplePos->y;
            objZ = pSamplePos->z;
            hasSamplePos = true;
        }
        else if ( pWorldMatrix != nullptr &&
                  ( pWorldMatrix->pos.x != 0.0f || pWorldMatrix->pos.y != 0.0f || pWorldMatrix->pos.z != 0.0f ) )
        {
            objX = pWorldMatrix->pos.x;
            objY = pWorldMatrix->pos.y;
            objZ = pWorldMatrix->pos.z;
            hasSamplePos = true;
        }
        // An identity world matrix is how a pre-transformed static world mesh arrives here: its translation is the
        // map origin for every such mesh, so it says nothing about where the geometry is. Those meshes come with a
        // world-space bounding centre instead, and a draw that has neither keeps its place rather than being culled.

        if ( hasSamplePos )
        {
            const float dx = objX - camX;
            const float dy = objY - camY;
            const float dz = objZ - camZ;
            if ( ( dx * dx + dy * dy + dz * dz ) > fMaxDistanceSq )
                return false;
        }
    }

    // The helpers write the capture baseline straight onto the device and the restore below puts it back, so they are
    // reached only once this call is certain to reach that restore. Called where the capture begins instead, a cull
    // or an unreadable shader item would return with the baseline still applied, and the native draws that follow
    // would run with alpha blending off, depth write on and a compare the content never asked for.
    if ( !EnsureD3D9CaptureHelpers( pDev9 ) )
        return false;

    // Caller state is cached for the capture session; render states and bound textures change between draws so they are
    // re-read every capture, while stage and sampler state is refreshed when external code or the bridge's own D3D9
    // pass sequence can have written the device (InvalidateCaptureState). The restore below keeps the snapshot and its
    // texture references alive.
    bool foundRefreshRefused = false;
    {
        const MtaPerf::ScopedTimer perfFoundRead( MtaPerf::TimerMetric::CaptureFoundRead, perfEnabled );
        if ( !cachedFoundStateValid )
        {
            ReleaseFoundCaptureState9( cachedFoundState );
            const SFoundStateTransferResult foundReadResult = ReadFoundCaptureState9( pDev9, cachedFoundState );
            foundRefreshRefused = foundReadResult.AnyRefused();
            if ( foundReadResult.renderRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundRenderRead,
                                     "a found render state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.renderRefused, foundReadResult.renderFirst );
            }
            if ( foundReadResult.samplerRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundSamplerRead,
                                     "a found sampler state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.samplerRefused, foundReadResult.samplerFirst );
            }
            if ( foundReadResult.stageRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundStageRead,
                                     "a found texture-stage state could not be read, so the restore leaves the baseline in that slot",
                                     foundReadResult.stageRefused, foundReadResult.stageFirst );
            }
            if ( foundReadResult.textureRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundTextureRead,
                                     "a found stage texture could not be read, so the restore leaves the baseline binding in that stage",
                                     foundReadResult.textureRefused, foundReadResult.textureFirst );
            }
            cachedFoundStateValid = true;
        }
        else
        {
            MtaPerf::NoteRefreshSnapshot();
            const SFoundStateTransferResult renderRead = ReadFoundCaptureRenderStates9( pDev9, cachedFoundState );
            if ( renderRead.renderRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundRenderRead,
                                     "a found render state could not be read, so the restore leaves the baseline in that slot",
                                     renderRead.renderRefused, renderRead.renderFirst );
            }
            const SFoundStateTransferResult textureRead = ReadFoundCaptureTextures9( pDev9, cachedFoundState );
            if ( textureRead.textureRefused != 0 )
            {
                ReportRefusalDetail( ReplayIssueFoundTextureRead,
                                     "a found stage texture could not be read, so the restore leaves the baseline binding in that stage",
                                     textureRead.textureRefused, textureRead.textureFirst );
            }
            foundRefreshRefused = renderRead.renderRefused != 0 || textureRead.textureRefused != 0;
        }
    }
    const SFoundCaptureState9& found = cachedFoundState;
    ++g_bridgeCost.captures;
    MtaPerf::Increment( MtaPerf::CounterMetric::Captures );
    if ( isLayer && perfEnabled )
        MtaPerf::Increment( MtaPerf::CounterMetric::CaptureLayers );
    MtaPerf::NoteCaptureStage();
    ++g_bridgeCost.baselineWrites;
    SBaselineWriteResult baselineWrites;
    {
        const MtaPerf::ScopedTimer perfBaseline( MtaPerf::TimerMetric::CaptureBaseline, perfEnabled );
        baselineWrites = ApplyCleanD3D9CaptureBaseline( pDev9, &found );
    }
    if ( baselineWrites.refused != 0 )
    {
        g_bridgeCost.baselineWriteRefusals += baselineWrites.refused;
        // Dont retry refused setters; report the refusal and capture with the slots that did take.
        ReportRefusalDetail( ReplayIssueCaptureBaselineWrite,
                             "a write establishing the capture baseline was refused, so this draw replays on a partly written baseline",
                             baselineWrites.refused, baselineWrites.firstRefused );
    }

    IDirect3DVertexDeclaration9* savedDecl9 = nullptr;
    const HRESULT hrDeclRead = pDev9->GetVertexDeclaration( &savedDecl9 );
    const bool declReadOk = SUCCEEDED( hrDeclRead );
    if ( !declReadOk )
        ReleaseCom( savedDecl9 );
    bool declApplied = false;
    // Im3D vertices carry no normal, so a declaration that exposes one hands the shader a zero vector and the
    // diffuse term collapses to the ambient value. The stock declaration stays in place for that format.
    if ( baseGeometry.vertexFormat != EMtaVertexFormat::Im3D )
    {
        if ( IDirect3DVertexDeclaration9* normalDecl9 = EnsureNormalDeclaration( pDev9 ) )
        {
            const HRESULT hrDeclWrite = pDev9->SetVertexDeclaration( normalDecl9 );
            if ( SUCCEEDED( hrDeclWrite ) )
                declApplied = true;
            else
                ReportRefusalDetail( ReplayIssueDeclarationWrite,
                                     "the normal vertex declaration install was refused, so this capture keeps the caller's declaration",
                                     1, hrDeclWrite );
        }
    }
    if ( declApplied && !declReadOk )
    {
        ReportRefusalDetail( ReplayIssueStateRead,
                             "the caller's vertex declaration could not be read, so the bridge declaration is cleared on hand-back instead of restoring the caller's",
                             1, hrDeclRead );
    }

    bool sunAdded = false;
    DWORD savedAmbient = 0;
    bool ambientChanged = false;
    D3DLIGHT9 savedLight{};
    bool lightChanged = false;
    MtaPerf::ScopedTimer perfSceneOverride( MtaPerf::TimerMetric::CaptureSceneOverride, perfEnabled );
    EnsureSceneSunLight( pDev9, sunAdded, savedAmbient, ambientChanged, savedLight, lightChanged );

    pDev9->SetTransform( D3DTS_WORLD, &d3dWorld );
    if ( viewReadOk )
        pDev9->SetTransform( D3DTS_VIEW, &d3dView );
    if ( projReadOk )
        pDev9->SetTransform( D3DTS_PROJECTION, &d3dProj );

    // Read before it is overwritten so the exit can hand it back. A read that fails leaves the struct zeroed and
    // reports nothing about what the device held, so the flag keeps a failed read from being written back as a
    // guess at the found material.
    D3DMATERIAL9 savedMaterial9{};
    const bool bMaterialCaptured = SUCCEEDED( pDev9->GetMaterial( &savedMaterial9 ) );

    D3DMATERIAL9 mat9{};
    mat9.Diffuse.r = diffuseColor.red / 255.0f;
    mat9.Diffuse.g = diffuseColor.green / 255.0f;
    mat9.Diffuse.b = diffuseColor.blue / 255.0f;
    mat9.Diffuse.a = diffuseColor.alpha / 255.0f;
    mat9.Ambient = mat9.Diffuse;
    pDev9->SetMaterial( &mat9 );

    // Bind a distinct placeholder token at stage 0 so passes keeping textureState="0,Texture" preserve the mesh SRV.
    pDev9->SetTexture( 0, originalStage0Token9 );

    if ( isLayer )
    {
        const float fSlopeBias = -0.02f;
        const float fDepthBias = -0.00002f;
        DWORD dwSlope = 0, dwBias = 0;
        std::memcpy( &dwSlope, &fSlopeBias, sizeof( DWORD ) );
        std::memcpy( &dwBias, &fDepthBias, sizeof( DWORD ) );
        pDev9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, dwSlope );
        pDev9->SetRenderState( D3DRS_DEPTHBIAS, dwBias );
        pDev9->SetRenderState( D3DRS_ALPHABLENDENABLE, TRUE );
        pDev9->SetRenderState( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
        pDev9->SetRenderState( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
        pDev9->SetRenderState( D3DRS_ALPHATESTENABLE, TRUE );
        pDev9->SetRenderState( D3DRS_ALPHAREF, 0x01 );
        pDev9->SetRenderState( D3DRS_ALPHAFUNC, D3DCMP_GREATER );
        pDev9->SetRenderState( D3DRS_ZWRITEENABLE, FALSE );
        pDev9->SetRenderState( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
    }
    perfSceneOverride.End();

    // Restore declaration, light and ambient before passes and from the bracket below; handed-back flag makes 2nd call a no-op.
    bool sceneOverridesHandedBack = false;
    auto restoreSceneOverrides = [&]()
    {
        if ( sceneOverridesHandedBack )
            return;
        sceneOverridesHandedBack = true;
        HRESULT hrFailure = S_OK;
        uint32_t refused = 0;
        auto note = [&hrFailure, &refused]( HRESULT hr )
        {
            if ( FAILED( hr ) )
            {
                ++refused;
                if ( hrFailure == S_OK )
                    hrFailure = hr;
            }
        };
        if ( declApplied )
        {
            if ( declReadOk )
                note( pDev9->SetVertexDeclaration( savedDecl9 ) );
            else
            {
                // Caller declaration unreadable, so clear to null instead of claiming the original was restored.
                note( pDev9->SetVertexDeclaration( nullptr ) );
            }
        }
        ReleaseCom( savedDecl9 );
        if ( sunAdded )
            note( pDev9->LightEnable( 0, FALSE ) );
        if ( lightChanged )
            note( pDev9->SetLight( 0, &savedLight ) );
        if ( ambientChanged )
            note( pDev9->SetRenderState( D3DRS_AMBIENT, savedAmbient ) );
        if ( refused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += refused;
            ReportRefusalDetail( ReplayIssueSceneOverrideHandback,
                                 "a scene override could not be handed back, so the device keeps part of the capture scene state",
                                 refused, hrFailure );
        }
    };

    // Last captured raw values across the passes; restore writes back only entries whose final state can differ.
    DWORD capturedRawRender[_countof( kCaptureRenderStates )]{};
    DWORD capturedRawStage[_countof( kCaptureStageStates )]{};
    DWORD capturedRawSampler[kCaptureStageCount][_countof( kCaptureSamplerStates )]{};
    uint32_t capturedRawRenderOk = 0;
    uint32_t capturedRawStageOk = 0;
    uint32_t capturedRawSamplerOk[kCaptureStageCount]{};
    // The capture clears every stage texture to null before restoring, so only non-null found bindings differ; a
    // refused clear widens the restore to every known stage binding.
    uint32_t textureRestoreMask = 0;
    for ( DWORD s = 0; s < kCaptureStageCount; ++s )
    {
        if ( found.textureReadOk[s] && found.texture[s] != nullptr )
            textureRestoreMask |= ( 1u << s );
    }
    uint32_t capturedStageMask = 0;
    uint32_t textureCleanupRefusals = 0;
    HRESULT textureCleanupFirstRefused = S_OK;
    const auto clearStageTextures = [&]()
    {
        for ( DWORD s = 0; s < kCaptureStageCount; ++s )
        {
            const HRESULT hr = pDev9->SetTexture( s, nullptr );
            if ( FAILED( hr ) )
            {
                ++textureCleanupRefusals;
                if ( SUCCEEDED( textureCleanupFirstRefused ) )
                    textureCleanupFirstRefused = hr;
            }
        }
    };

    // Restore found state, then transforms and material separately; refused writes counted apart from write/restore counts.
    auto restoreCaptureBracket = [&]()
    {
        const MtaPerf::ScopedTimer perfRestore( MtaPerf::TimerMetric::CaptureRestore, perfEnabled );
        ++g_bridgeCost.baselineRestores;
        restoreSceneOverrides();
        // Layer captures override these render states before the effect begins, and the effect's End hands the device
        // back at that overridden Begin state. A during-pass read equal to found cannot prove those slots end at found,
        // so their raw-ok bits are dropped and the restore writes found unconditionally.
        uint32_t restoreRawRenderOk = capturedRawRenderOk;
        if ( isLayer )
        {
            static const D3DRENDERSTATETYPE kLayerOverriddenStates[] = {
                D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_DEPTHBIAS, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
                D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC
            };
            for ( D3DRENDERSTATETYPE state : kLayerOverriddenStates )
            {
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                    restoreRawRenderOk &= ~( 1u << idx );
            }
        }
        uint32_t restoreTextureMask = textureRestoreMask;
        if ( textureCleanupRefusals != 0 )
        {
            for ( DWORD s = 0; s < kCaptureStageCount; ++s )
            {
                if ( found.textureReadOk[s] )
                    restoreTextureMask |= ( 1u << s );
            }
        }
        const SFoundStateTransferResult restored = RestoreFoundCaptureStateDifferences(
            pDev9, found, capturedRawRender, restoreRawRenderOk, capturedRawStage, capturedRawStageOk,
            &capturedRawSampler[0][0], capturedRawSamplerOk, capturedStageMask, restoreTextureMask );
        if ( restored.renderRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.renderRefused;
            ReportRefusalDetail( ReplayIssueFoundRenderRestore,
                                 "a found render state could not be written back, so the device keeps the capture value in that slot",
                                 restored.renderRefused, restored.renderFirst );
        }
        if ( restored.samplerRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.samplerRefused;
            ReportRefusalDetail( ReplayIssueFoundSamplerRestore,
                                 "a found sampler state could not be written back, so the device keeps the capture value in that slot",
                                 restored.samplerRefused, restored.samplerFirst );
        }
        if ( restored.stageRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.stageRefused;
            ReportRefusalDetail( ReplayIssueFoundStageRestore,
                                 "a found texture-stage state could not be written back, so the device keeps the capture value in that slot",
                                 restored.stageRefused, restored.stageFirst );
        }
        if ( restored.textureRefused != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += restored.textureRefused;
            ReportRefusalDetail( ReplayIssueFoundTextureRestore,
                                 "a found stage texture could not be written back, so that stage keeps the capture binding",
                                 restored.textureRefused, restored.textureFirst );
        }
        if ( textureCleanupRefusals != 0 )
        {
            g_bridgeCost.baselineRestoreRefusals += textureCleanupRefusals;
            ReportRefusalDetail( ReplayIssueFoundTextureRestore,
                                 "a stage texture could not be cleared while handing the capture back, so the restore retries every known stage binding",
                                 textureCleanupRefusals, textureCleanupFirstRefused );
        }
        if ( bMaterialCaptured )
        {
            const HRESULT hrMaterial = pDev9->SetMaterial( &savedMaterial9 );
            if ( FAILED( hrMaterial ) )
            {
                ++g_bridgeCost.baselineRestoreRefusals;
                ReportRefusalDetail( ReplayIssueMaterialRestore,
                                     "the found material could not be written back, so the device keeps the capture material",
                                     1, hrMaterial );
            }
        }
        if ( FAILED( bridge->RestoreMainD3D9Transforms( pDev9 ) ) )
            ++g_bridgeCost.baselineRestoreRefusals;
        // A refused read or write leaves the cached snapshot no longer matching the device; drop it so the next
        // capture rebuilds the caller-state snapshot instead of filtering baseline and restore writes against stale data.
        if ( foundRefreshRefused || baselineWrites.refused != 0 || restored.AnyRefused() || textureCleanupRefusals != 0 )
        {
            MtaPerf::NoteInvalidation( MtaPerf::InvalidationSite::RefusedCapture );
            InvalidateFoundState();
        }
    };

    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyParams ), pShaderInst );
    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyCommon ), pEffectWrap );
    MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyMapped ), pEffectWrap );

    // The declaration, light and ambient above exist only so the parameters just applied see them. The draw fetches
    // through the game's own layout and lights, so each one is handed back before any pass runs.
    restoreSceneOverrides();

    unsigned int numPasses = 0;
    // The pass count is passed first and the state flag second, which is the order this entry point was reached
    // through rather than the order the documented interface lists. Both readings stay open: nothing here measured
    // which one this target takes, and the trailing bool has no counterpart in the documented signature at all.
    const HRESULT hrBegin = MtaCallBeginThisCall( reinterpret_cast<void*>( pfnEffectBegin ), pEffectWrap, &numPasses, kMtaD3DXFXDoNotSaveShaderState, true );
    if ( SUCCEEDED( hrBegin ) && numPasses == 0 )
    {
        // A Begin that succeeded has to be closed even when the active technique holds no passes, or the effect
        // stays inside its Begin block and refuses every later Begin.
        MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap, true );
    }
    if ( FAILED( hrBegin ) || numPasses == 0 )
    {
        clearStageTextures();
        pDev9->SetVertexShader( nullptr );
        pDev9->SetPixelShader( nullptr );
        // ApplyParams/ApplyCommon/ApplyMapped already ran, so every found slot is written back on this error path.
        capturedStageMask = 0xFFFFFFFFu;
        restoreCaptureBracket();
        return false;
    }

    const uintptr_t* effectVt = *reinterpret_cast<const uintptr_t* const*>( pEffectObj );
    using TBeginPassFn = HRESULT ( __stdcall * )( void*, UINT );
    using TEndPassFn = HRESULT ( __stdcall * )( void* );
    auto pfnBeginPass = reinterpret_cast<TBeginPassFn>( effectVt[kEffectSlotBeginPass] );
    auto pfnEndPass = reinterpret_cast<TEndPassFn>( effectVt[kEffectSlotEndPass] );

    ID3D11ShaderResourceView* origMeshSRV = nullptr;
    if ( pOriginalRaster != nullptr )
    {
        CD3D1XBaseTexture* baseTex = GetD3D1XRaster( pOriginalRaster )->resourse;
        auto* viewable = dynamic_cast<ID3D1XShaderViewable*>( baseTex );
        if ( viewable != nullptr )
            origMeshSRV = viewable->GetShaderResourceView();
    }
    IDirect3DTexture9* savedDepthTex9 = bridge->GetSavedSceneDepthTex9();

    bool capturedAny = false;
    for ( unsigned int pass = 0; pass < numPasses; ++pass )
    {
        if ( FAILED( pfnBeginPass( pEffectObj, pass ) ) )
        {
            // Capture stops at the refused pass; log the pass index so a shorter replay is explained.
            std::ostringstream text;
            text << "the effect pass " << pass << " of " << numPasses
                 << " could not be begun, so the passes after it are not captured";
            ReportReplayIssue( ReplayIssuePassBegin, text.str().c_str() );
            // A partly applied pass leaves the final state unknown, so restore writes every found entry back.
            capturedRawRenderOk = 0;
            capturedRawStageOk = 0;
            for ( DWORD s = 0; s < kCaptureStageCount; ++s )
                capturedRawSamplerOk[s] = 0;
            capturedStageMask = 0xFFFFFFFFu;
            break;
        }

        IDirect3DVertexShader9* pVS9 = nullptr;
        IDirect3DPixelShader9* pPS9 = nullptr;
        // Refused shader read leaves null like fixed-function, so drop the pass instead of synthesizing the wrong body.
        const bool shadersRead = SUCCEEDED( pDev9->GetVertexShader( &pVS9 ) ) &&
                                 SUCCEEDED( pDev9->GetPixelShader( &pPS9 ) );
        if ( !shadersRead )
            ReportReplayIssue( ReplayIssueShaderObjectRead,
                               "the pass's shader objects could not be read, so the pass is not captured" );

        ID3D11VertexShader* dx11VS = nullptr;
        ID3D11InputLayout* dx11IL = nullptr;
        ID3D11PixelShader* dx11PS = nullptr;
        uint32_t psColorMask = 0xFFFFFFFFu;
        uint32_t psSamplerMask = 0xFFu;
        uint32_t vsSamplerMask = 0xFFu;
        const bool compiled = shadersRead &&
                              GetOrCompileVS( pVS9, baseGeometry.vertexFormat, dx11VS, dx11IL, &vsSamplerMask ) &&
                              GetOrCompilePS( pPS9, dx11PS, &psColorMask, &psSamplerMask );

        if ( compiled )
        {
            // Build the record in place; copying a local would duplicate its 8 bindings/samplers and state keys.
            queuedDraws.push_back( baseGeometry );
            CapturedPassDraw& cap = queuedDraws.back();
            if ( cap.vb != nullptr ) cap.vb->AddRef();
            if ( cap.ib != nullptr ) cap.ib->AddRef();
            cap.dx11VS = dx11VS;
            cap.dx11IL = dx11IL;
            cap.dx11PS = dx11PS;
            cap.writesColorMask = psColorMask;
            // Stages 0..stageCount-1 are captured: textures read, mirrored and bound where applicable and sampler
            // states read; stages at or above stageCount are not. stageCount is the highest stage in the low
            // kCaptureStageCount bits of the sampler masks plus one; Stage 0 is always kept so the placeholder token
            // and fixed-function path keep their slot.
            const uint32_t usedStageMask = ( ( vsSamplerMask | psSamplerMask ) & 0xFFu ) | 1u;
            uint8_t stageCount = 1;
            for ( DWORD s = 1; s < kCaptureStageCount; ++s )
            {
                if ( ( usedStageMask & ( 1u << s ) ) != 0 )
                    stageCount = static_cast<uint8_t>( s + 1 );
            }
            cap.stageCount = stageCount;
            // Every stage the loop reads is captured, including unused gap stages below the highest used stage.
            capturedStageMask |= ( 1u << stageCount ) - 1u;

            // Written once per pass at 8,576 B, so they live in the frame arena and the record names a slot, not a copy.
            const size_t vsBase = vsConstArena.size();
            vsConstArena.emplace_back();
            const size_t psBase = psConstArena.size();
            psConstArena.emplace_back();
            MtaVSConstantsCB& vsCB = vsConstArena[vsBase];
            MtaPSConstantsCB& psCB = psConstArena[psBase];
            cap.vsConstOffset = static_cast<uint32_t>( vsBase );
            cap.psConstOffset = static_cast<uint32_t>( psBase );
            const std::uint64_t constantBytes = static_cast<std::uint64_t>( sizeof( MtaVSConstantsCB ) + sizeof( MtaPSConstantsCB ) );
            if ( perfEnabled )
            {
                MtaPerf::Increment( MtaPerf::CounterMetric::CapturePasses );
                MtaPerf::Add( MtaPerf::CounterMetric::CaptureConstantBytes, constantBytes );
                MtaPerf::RecordMaximum( MtaPerf::CounterMetric::CaptureConstantPeakBytes, constantBytes );
            }

            // Arena slot is value-initialized, so a refused VS constant read leaves it clear instead of carrying the prior draw.
            {
                const MtaPerf::ScopedTimer perfVsConst( MtaPerf::TimerMetric::CaptureVsConstants, perfEnabled );
                if ( FAILED( pDev9->GetVertexShaderConstantF( 0, &vsCB.vc[0][0], 256 ) ) )
                    ReportReplayIssue( ReplayIssueVSFloatConstantRead,
                                       "the vertex shader float constants could not be read, so the replay runs with them cleared" );
                if ( FAILED( pDev9->GetVertexShaderConstantI( 0, &vsCB.vi[0][0], 16 ) ) )
                    ReportReplayIssue( ReplayIssueVSIntConstantRead,
                                       "the vertex shader integer constants could not be read, so the replay runs with them cleared" );
                BOOL vbArr[32]{};
                if ( FAILED( pDev9->GetVertexShaderConstantB( 0, vbArr, 16 ) ) )
                    ReportReplayIssue( ReplayIssueVSBoolConstantRead,
                                       "the vertex shader boolean constants could not be read, so the replay runs with them taken as false" );
                uint32_t vbMask = 0;
                for ( int b = 0; b < 16; ++b )
                    if ( vbArr[b] ) vbMask |= ( 1u << b );
                vsCB.vbMask[0] = vbMask;
            }

            std::memcpy( vsCB.worldMat, &d3dWorld, sizeof( d3dWorld ) );
            std::memcpy( vsCB.viewMat, &d3dView, sizeof( d3dView ) );
            std::memcpy( vsCB.projMat, &d3dProj, sizeof( d3dProj ) );
            // Memo keys on wrap/technique, effect, pass and layer.
            PassStateMemo* memo = nullptr;
            for ( size_t mi = 0; mi < kPassStateMemoSlots; ++mi )
            {
                if ( passStateMemo[mi].valid && passStateMemo[mi].frame == frameCounter
                     && passStateMemo[mi].effectWrap == pEffectWrap
                     && passStateMemo[mi].effectObj == pEffectObj
                     && passStateMemo[mi].pass == pass && passStateMemo[mi].layer == isLayer )
                {
                    memo = &passStateMemo[mi];
                    break;
                }
            }
            const bool memoHit = ( memo != nullptr );
            if ( memoHit )
                MtaPerf::Increment( MtaPerf::CounterMetric::PassMemoHits );
            else
                MtaPerf::Increment( MtaPerf::CounterMetric::PassMemoMisses );
            // Raw values left by this pass, recorded alongside the memoised fields so restore knows what can differ.
            DWORD rawRender[_countof( kCaptureRenderStates )]{};
            DWORD rawStage[_countof( kCaptureStageStates )]{};
            DWORD rawSampler[kCaptureStageCount][_countof( kCaptureSamplerStates )]{};
            uint32_t rawRenderOk = 0;
            uint32_t rawStageOk = 0;
            uint32_t rawSamplerOk[kCaptureStageCount]{};
            // probeRS/probeTSS only write out on a miss; a failed read keeps its default and is reported 1 time.
            auto probeRS = [this, pDev9, memoHit, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD* out ) -> bool
            {
                if ( memoHit )
                    return false;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                if ( FAILED( pDev9->GetRenderState( state, out ) ) )
                {
                    ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                    return false;
                }
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = *out;
                    rawRenderOk |= ( 1u << idx );
                }
                return true;
            };
            auto probeTSS = [this, pDev9, memoHit, &rawStage, &rawStageOk, perfEnabled]( DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* out ) -> bool
            {
                if ( memoHit )
                    return false;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassStageGetCalls );
                if ( FAILED( pDev9->GetTextureStageState( stage, type, out ) ) )
                {
                    ReportReplayIssue( ReplayIssueStageStateRead, "a texture-stage read failed, so its capture carries the default" );
                    return false;
                }
                if ( stage == 0 )
                {
                    const int idx = CaptureStageStateIndex( type );
                    if ( idx >= 0 )
                    {
                        rawStage[idx] = *out;
                        rawStageOk |= ( 1u << idx );
                    }
                }
                return true;
            };
            // Per-draw state reads bypass the pass-state memo.
            auto readEachDraw = [this, pDev9, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
            {
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                if ( FAILED( pDev9->GetRenderState( state, &dwScratch ) ) )
                {
                    // Failed read keeps the default; report 1 time.
                    ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                    return false;
                }
                out = dwScratch;
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = dwScratch;
                    rawRenderOk |= ( 1u << idx );
                }
                return true;
            };

            // World, view, projection and texture matrices: the producer sets these per draw, so they bypass the memo.
            D3DMATRIX texMat0 = identityMatrix;
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::PassTransformGetCalls );
            if ( FAILED( pDev9->GetTransform( D3DTS_TEXTURE0, &texMat0 ) ) )
            {
                texMat0 = identityMatrix;
                ReportReplayIssue( ReplayIssueTextureTransformRead,
                                   "the texture transform could not be read, so its capture carries the identity" );
            }
            std::memcpy( vsCB.texMat0, &texMat0, sizeof( texMat0 ) );
            vsCB.matDiffuse[0] = mat9.Diffuse.r;
            vsCB.matDiffuse[1] = mat9.Diffuse.g;
            vsCB.matDiffuse[2] = mat9.Diffuse.b;
            vsCB.matDiffuse[3] = mat9.Diffuse.a;
            DWORD ttff = D3DTTFF_DISABLE;
            probeTSS( 0, D3DTSS_TEXTURETRANSFORMFLAGS, &ttff );
            vsCB.ffControl[0] = ( cap.vertexFormat == EMtaVertexFormat::Skin ) ? 1.0f : 0.0f;
            vsCB.ffControl[1] = memoHit ? memo->ffControl1 : ( ( ttff != D3DTTFF_DISABLE ) ? 1.0f : 0.0f );

            // On read failure, drop budget to the floor even if retry fails; report if the floor also refuses.
            {
                const MtaPerf::ScopedTimer perfPsConst( MtaPerf::TimerMetric::CapturePsConstants, perfEnabled );
                const UINT psConstsToRead = (std::min)( psFloatConstCount9, kPsFloatConstBudgetMax );
                HRESULT hrPsConsts = pDev9->GetPixelShaderConstantF( 0, &psCB.pc[0][0], psConstsToRead );
                if ( FAILED( hrPsConsts ) )
                {
                    std::memset( &psCB.pc[0][0], 0, sizeof( psCB.pc ) );
                    if ( psConstsToRead > kPsFloatConstBudgetMin )
                    {
                        const HRESULT hrFloor = pDev9->GetPixelShaderConstantF( 0, &psCB.pc[0][0], kPsFloatConstBudgetMin );
                        if ( SUCCEEDED( hrFloor ) )
                            psFloatConstCount9 = kPsFloatConstBudgetMin;
                        hrPsConsts = hrFloor;
                    }
                    if ( FAILED( hrPsConsts ) )
                    {
                        std::memset( &psCB.pc[0][0], 0, sizeof( psCB.pc ) );
                        // Write the floor count on failure so later captures dont keep paying the refused read.
                        psFloatConstCount9 = kPsFloatConstBudgetMin;
                        ReportReplayIssue( ReplayIssuePSFloatConstantRead,
                                           "the pixel shader float constants could not be read, so the replay runs with them cleared" );
                    }
                }
                if ( FAILED( pDev9->GetPixelShaderConstantI( 0, &psCB.pi[0][0], 16 ) ) )
                    ReportReplayIssue( ReplayIssuePSIntConstantRead,
                                       "the pixel shader integer constants could not be read, so the replay runs with them cleared" );
                BOOL pbArr[32]{};
                if ( FAILED( pDev9->GetPixelShaderConstantB( 0, pbArr, 16 ) ) )
                    ReportReplayIssue( ReplayIssuePSBoolConstantRead,
                                       "the pixel shader boolean constants could not be read, so the replay runs with them taken as false" );
                uint32_t pbMask = 0;
                for ( int b = 0; b < 16; ++b )
                    if ( pbArr[b] ) pbMask |= ( 1u << b );
                psCB.pbMask[0] = pbMask;
            }

            DWORD dwTFactor = 0xFFFFFFFF;
            readEachDraw( D3DRS_TEXTUREFACTOR, dwTFactor );
            psCB.tfactor[0] = ( ( dwTFactor >> 16 ) & 0xFF ) / 255.0f;
            psCB.tfactor[1] = ( ( dwTFactor >> 8 ) & 0xFF ) / 255.0f;
            psCB.tfactor[2] = ( dwTFactor & 0xFF ) / 255.0f;
            psCB.tfactor[3] = ( ( dwTFactor >> 24 ) & 0xFF ) / 255.0f;

            DWORD dwAlphaTest = FALSE, dwAlphaFunc = D3DCMP_ALWAYS, dwAlphaRef = 0, dwColorWrite = 0xF;
            probeRS( D3DRS_ALPHATESTENABLE, &dwAlphaTest );
            probeRS( D3DRS_ALPHAFUNC, &dwAlphaFunc );
            probeRS( D3DRS_ALPHAREF, &dwAlphaRef );
            probeRS( D3DRS_COLORWRITEENABLE, &dwColorWrite );
            const float fAlphaRef = ( (std::min)( 255u, static_cast<unsigned int>( dwAlphaRef ) ) ) / 255.0f;
            uint32_t alphaRefBits = 0;
            std::memcpy( &alphaRefBits, &fAlphaRef, sizeof( uint32_t ) );
            psCB.alphaMeta[0] = dwAlphaTest ? 1u : 0u;
            psCB.alphaMeta[1] = dwAlphaFunc;
            psCB.alphaMeta[2] = alphaRefBits;
            // The colour write mask is not written into the constant block: the shaders here read x, y and z only,
            // and the mask travels to the blend state through blendKey.writeMask further down.

            DWORD cOp = 4, cA1 = 2, cA2 = 0, aOp = 4, aA1 = 2, aA2 = 0;
            probeTSS( 0, D3DTSS_COLOROP, &cOp );
            probeTSS( 0, D3DTSS_COLORARG1, &cA1 );
            probeTSS( 0, D3DTSS_COLORARG2, &cA2 );
            probeTSS( 0, D3DTSS_ALPHAOP, &aOp );
            probeTSS( 0, D3DTSS_ALPHAARG1, &aA1 );
            probeTSS( 0, D3DTSS_ALPHAARG2, &aA2 );
            psCB.ffStage0[0] = cOp;
            psCB.ffStage0[1] = cA1;
            psCB.ffStage0[2] = cA2;
            psCB.ffStage1[0] = aOp;
            psCB.ffStage1[1] = aA1;
            psCB.ffStage1[2] = aA2;

            // Read textures & samplers for stages 0..stageCount-1 (the captured range computed from the low
            // kCaptureStageCount bits of the sampler masks).
            // Same scratch rule as the render states below: a failed sampler read assigns nothing, so the field
            // keeps its own type's default instead of the value read for the field above it.
            // Known gap: D3DSAMP_SRGBTEXTURE is not read. A stage that asked the content to decode sRGB on sample
            // is replayed as a linear read, so its sampled values are off by the sRGB curve. The property cannot
            // be carried as it stands, because SamplerStateKey is per sampler and the mirror is cached per source
            // texture, so one shared mirror cannot hold an sRGB view for one stage and a linear view for another.
            // Closing it takes two changes together: a per stage sRGB flag on SamplerStateKey, and an sRGB format
            // variant per mirror entry so the view the stage binds matches the flag. Reading the state alone
            // would change nothing, because a linear format view ignores the sampler flag in D3D11.
            auto readSampler = [this, pDev9, memoHit, &rawSampler, &rawSamplerOk, perfEnabled]( DWORD stage, D3DSAMPLERSTATETYPE type, DWORD& out ) -> bool
            {
                if ( memoHit )
                    return false;
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassSamplerGetCalls );
                if ( FAILED( pDev9->GetSamplerState( stage, type, &dwScratch ) ) )
                {
                    ReportReplayIssue( ReplayIssueSamplerRead, "a sampler read failed, so its capture carries the default" );
                    return false;
                }
                out = dwScratch;
                if ( stage < kCaptureStageCount )
                {
                    const int idx = CaptureSamplerStateIndex( type );
                    if ( idx >= 0 )
                    {
                        rawSampler[stage][idx] = dwScratch;
                        rawSamplerOk[stage] |= ( 1u << idx );
                    }
                }
                return true;
            };
            bool bStage0Bound = false;
            for ( DWORD s = 0; s < stageCount; ++s )
            {
                IDirect3DBaseTexture9* pTex9 = nullptr;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassTextureGetCalls );
                if ( FAILED( pDev9->GetTexture( s, &pTex9 ) ) )
                {
                    ReleaseCom( pTex9 );
                    ReportReplayIssue( static_cast<EReplayIssue>( 1ull << ( 47 + s ) ),
                                       "a bound stage texture could not be read, so that stage replays unbound" );
                }
                if ( pTex9 != nullptr )
                {
                    if ( s == 0 && ( ( realStage0Token9 != nullptr && pTex9 == realStage0Token9 ) || pTex9 == originalStage0Token9 ) )
                    {
                        // The token stands where the saved content was, so the stage is populated either way.
                        bStage0Bound = true;
                        if ( origMeshSRV != nullptr )
                        {
                            origMeshSRV->AddRef();
                            cap.srvs[0] = origMeshSRV;
                        }
                    }
                    else if ( savedDepthTex9 != nullptr && pTex9 == savedDepthTex9 )
                    {
                        cap.usesDepthBuffer[s] = true;
                        if ( s == 0 )
                            bStage0Bound = true;
                    }
                    else
                    {
                        cap.srvs[s] = MirrorD3D9Texture( pTex9, pDev9 );
                        if ( s == 0 )
                            bStage0Bound = true;
                        if ( cap.srvs[s] == nullptr )
                            ReportReplayIssue( ReplayIssueTextureMirror,
                                               "a bound stage texture could not be mirrored, so that stage samples nothing for the replay" );
                    }
                    pTex9->Release();
                }

                DWORD v = 0;
                if ( readSampler( s, D3DSAMP_MINFILTER, v ) ) cap.samplers[s].minFilter = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_MAGFILTER, v ) ) cap.samplers[s].magFilter = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_MIPFILTER, v ) ) cap.samplers[s].mipFilter = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_ADDRESSU, v ) )  cap.samplers[s].addrU = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_ADDRESSV, v ) )  cap.samplers[s].addrV = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_ADDRESSW, v ) )  cap.samplers[s].addrW = static_cast<uint8_t>( v );
                if ( readSampler( s, D3DSAMP_MAXANISOTROPY, v ) ) cap.samplers[s].maxAniso = static_cast<uint8_t>( v );
                DWORD dwBorder = cap.samplers[s].borderColor;
                if ( readSampler( s, D3DSAMP_BORDERCOLOR, dwBorder ) ) cap.samplers[s].borderColor = dwBorder;
            }
            // The flag says a texture was bound to stage 0, not that it was mirrored successfully: a mirror that
            // failed still means the content asked to sample, and reading it as untextured would hand the shader
            // the diffuse colour in place of a stage that has content behind it.
            psCB.ffStage0[3] = ( bStage0Bound || cap.usesDepthBuffer[0] ) ? 1u : 0u;

            // Read blend, depth, and raster states (+ convert depth bias sign for Reversed-Z). A failed read leaves
            // its destination untouched, so a single shared scratch would hand the next field the value read for
            // the previous one. Every read below goes through this scratch and assigns only on success, so an
            // unreadable field keeps the default its own type initialises it to.
            auto readState = [this, pDev9, memoHit, &rawRender, &rawRenderOk, perfEnabled]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
            {
                if ( memoHit )
                    return false;
                DWORD dwScratch = 0;
                if ( perfEnabled )
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassRenderGetCalls );
                if ( FAILED( pDev9->GetRenderState( state, &dwScratch ) ) )
                {
                    ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                    return false;
                }
                out = dwScratch;
                const int idx = CaptureRenderStateIndex( state );
                if ( idx >= 0 )
                {
                    rawRender[idx] = dwScratch;
                    rawRenderOk |= ( 1u << idx );
                }
                return true;
            };
            DWORD dwVal = 0;
            if ( readState( D3DRS_ALPHABLENDENABLE, dwVal ) ) cap.blendKey.enable = ( dwVal != 0 );
            if ( readState( D3DRS_SRCBLEND, dwVal ) )  cap.blendKey.srcBlend = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_DESTBLEND, dwVal ) ) cap.blendKey.dstBlend = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_BLENDOP, dwVal ) )   cap.blendKey.blendOp = static_cast<uint8_t>( dwVal );
            DWORD dwSepAlpha = FALSE;
            probeRS( D3DRS_SEPARATEALPHABLENDENABLE, &dwSepAlpha );
            if ( dwSepAlpha )
            {
                if ( readState( D3DRS_SRCBLENDALPHA, dwVal ) )  cap.blendKey.srcAlpha = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_DESTBLENDALPHA, dwVal ) ) cap.blendKey.dstAlpha = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_BLENDOPALPHA, dwVal ) )   cap.blendKey.alphaOp = static_cast<uint8_t>( dwVal );
            }
            else
            {
                cap.blendKey.srcAlpha = cap.blendKey.srcBlend;
                cap.blendKey.dstAlpha = cap.blendKey.dstBlend;
                cap.blendKey.alphaOp  = cap.blendKey.blendOp;
            }
            // Expanded before the key is hashed: the mapper takes 1 slot at a time and would collapse "both" to ONE/ONE.
            ExpandD3D9BothBlendFactors( cap.blendKey.srcBlend, cap.blendKey.dstBlend );
            ExpandD3D9BothBlendFactors( cap.blendKey.srcAlpha, cap.blendKey.dstAlpha );
            cap.blendKey.writeMask = static_cast<uint8_t>( dwColorWrite & 0xF );

            if ( readState( D3DRS_ZENABLE, dwVal ) )      cap.depthKey.depthEnable = ( dwVal != D3DZB_FALSE );
            if ( readState( D3DRS_ZWRITEENABLE, dwVal ) ) cap.depthKey.zWrite = ( dwVal != 0 );
            if ( readState( D3DRS_ZFUNC, dwVal ) )        cap.depthKey.depthFunc = static_cast<uint8_t>( dwVal );
            cap.depthKey.reversedZ = true;

            if ( readState( D3DRS_CULLMODE, dwVal ) ) cap.rasterKey.cullMode = static_cast<uint8_t>( dwVal );
            if ( readState( D3DRS_FILLMODE, dwVal ) ) cap.rasterKey.fillMode = static_cast<uint8_t>( dwVal );
            DWORD dwBias = 0, dwSlopeBias = 0;
            probeRS( D3DRS_DEPTHBIAS, &dwBias );
            probeRS( D3DRS_SLOPESCALEDEPTHBIAS, &dwSlopeBias );
            CMtaShaderBridge::ConvertD3D9DepthBiasToReversedZDX11( DwordToFloat( dwBias ), DwordToFloat( dwSlopeBias ),
                                                                   cap.rasterKey.depthBias, cap.rasterKey.slopeBias );

            // Blend factor and sample mask are per draw; read every capture.
            readEachDraw( D3DRS_BLENDFACTOR, cap.blendFactor );
            // Left out, a draw that masked samples would be replayed writing every sample.
            readEachDraw( D3DRS_MULTISAMPLEMASK, cap.sampleMask );

            DWORD dwScissor = FALSE;
            // Scissor enable is per draw; read every capture for the extent check below.
            readEachDraw( D3DRS_SCISSORTESTENABLE, dwScissor );
            cap.rasterKey.scissorEnable = ( dwScissor != 0 ) ? 1 : 0;
            if ( dwScissor != 0 )
            {
                // Only read while the test is on: the device reports its own default rectangle otherwise, which
                // would make the key depend on a state the draw never asked the replay to reproduce.
                RECT scissorRect9{};
                if ( SUCCEEDED( pDev9->GetScissorRect( &scissorRect9 ) ) )
                {
                    cap.scissorRect.left = scissorRect9.left;
                    cap.scissorRect.top = scissorRect9.top;
                    cap.scissorRect.right = scissorRect9.right;
                    cap.scissorRect.bottom = scissorRect9.bottom;

                    // A rectangle is an extent on one surface. The capture reads it in the coordinates of the
                    // surface the draw was captured on and the replay applies it to a different one, so the two
                    // have to be the same extent for the rectangle to mean what the content meant. Measured, not
                    // assumed: the proxy target and the camera framebuffer are separate surfaces, and the camera's
                    // can be rebuilt while the proxy's is not.
                    unsigned int targetWidth = 0, targetHeight = 0;
                    bool targetMeasured = GetScissorTargetExtent( pDev9, targetWidth, targetHeight );

                    const RwRaster* pFrameRaster = ( Scene.m_pRwCamera != nullptr ) ? Scene.m_pRwCamera->frameBuffer : nullptr;
                    const unsigned int frameWidth = ( pFrameRaster != nullptr && pFrameRaster->width > 0 )
                                                    ? static_cast<unsigned int>( pFrameRaster->width ) : 0u;
                    const unsigned int frameHeight = ( pFrameRaster != nullptr && pFrameRaster->height > 0 )
                                                    ? static_cast<unsigned int>( pFrameRaster->height ) : 0u;

                    if ( !scissorProbeRecorded && g_pDebug != nullptr )
                    {
                        try
                        {
                            std::ostringstream text;
                            text << "MTA scissor extent: proxy=" << targetWidth << "x" << targetHeight
                                 << " camera=" << frameWidth << "x" << frameHeight;
                            if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                                scissorProbeRecorded = true;
                        }
                        catch ( ... )
                        {
                        }
                    }

                    if ( !targetMeasured || frameWidth == 0u || frameHeight == 0u ||
                         targetWidth != frameWidth || targetHeight != frameHeight )
                    {
                        // The rectangle was read against a surface of another size, so its edges land somewhere
                        // else on the replay target. Turning the test off reproduces the content without the clip
                        // rather than clipping it to an edge nobody asked for, which is the same direction the
                        // unread-rectangle branch below takes and for the same reason.
                        cap.rasterKey.scissorEnable = 0;
                        ReportReplayIssue( ReplayIssueScissorRect,
                                           "the scissor rectangle was read against a surface of another extent, so the draw is replayed unclipped" );
                    }
                }
                else
                {
                    // An unread rectangle stays zero, and a zero rectangle is empty, so replaying it would clip
                    // the draw away entirely. The test is turned off for this draw instead, which reproduces the
                    // content without the clip rather than reproducing a clip nobody asked for.
                    cap.rasterKey.scissorEnable = 0;
                    ReportReplayIssue( ReplayIssueScissorUnread,
                                       "the scissor rectangle could not be read, so the draw is replayed unclipped" );
                }
            }

            DWORD dwStencilEnable = FALSE;
            probeRS( D3DRS_STENCILENABLE, &dwStencilEnable );
            cap.depthKey.stencilEnable = ( dwStencilEnable != 0 ) ? 1 : 0;
            if ( dwStencilEnable != 0 )
            {
                DWORD dwTwoSided = FALSE, dwStencilRef = 0;
                // Own scratch: dwVal still holds the last fill-mode or scissor word, so a failed read would key on it.
                DWORD dwStencilScratch = 0;
                probeRS( D3DRS_TWOSIDEDSTENCILMODE, &dwTwoSided );
                if ( probeRS( D3DRS_STENCILFAIL, &dwStencilScratch ) )
                    cap.depthKey.stencilFailOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILZFAIL, &dwStencilScratch ) )
                    cap.depthKey.stencilDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILPASS, &dwStencilScratch ) )
                    cap.depthKey.stencilPassOp = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILFUNC, &dwStencilScratch ) )
                    cap.depthKey.stencilFunc = static_cast<uint8_t>( dwStencilScratch );
                if ( probeRS( D3DRS_STENCILMASK, &dwStencilScratch ) )
                    cap.depthKey.stencilReadMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                if ( probeRS( D3DRS_STENCILWRITEMASK, &dwStencilScratch ) )
                    cap.depthKey.stencilWriteMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                if ( probeRS( D3DRS_STENCILREF, &dwStencilRef ) )
                    cap.stencilRef = static_cast<uint8_t>( dwStencilRef & 0xFF );
                if ( dwTwoSided )
                {
                    if ( probeRS( D3DRS_CCW_STENCILFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilBackFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILZFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilBackDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILPASS, &dwStencilScratch ) )
                        cap.depthKey.stencilBackPassOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_CCW_STENCILFUNC, &dwStencilScratch ) )
                        cap.depthKey.stencilBackFunc = static_cast<uint8_t>( dwStencilScratch );
                }
                else
                {
                    // The device keeps the counter-clockwise states across a switch to one-sided mode, so the back
                    // face is mirrored from the front instead of being read from whatever the last two-sided
                    // draw left behind.
                    cap.depthKey.stencilBackFailOp = cap.depthKey.stencilFailOp;
                    cap.depthKey.stencilBackDepthFailOp = cap.depthKey.stencilDepthFailOp;
                    cap.depthKey.stencilBackPassOp = cap.depthKey.stencilPassOp;
                    cap.depthKey.stencilBackFunc = cap.depthKey.stencilFunc;
                }
            }

            // The copies stay byte-wise so they survive a field added either side; ffStage0 copies 3 of its 4 words.
            if ( memoHit )
            {
                // Scissor enable is per draw, so keep this capture's value after copying the memo.
                const uint8_t scissorEnableThisDraw = cap.rasterKey.scissorEnable;
                std::memcpy( &psCB.alphaMeta[0], memo->alphaMeta, sizeof( memo->alphaMeta ) );
                std::memcpy( &psCB.ffStage0[0], memo->ffStage0, sizeof( memo->ffStage0[0] ) * 3 );
                std::memcpy( &psCB.ffStage1[0], memo->ffStage1, sizeof( memo->ffStage1 ) );
                std::memcpy( cap.samplers, memo->samplers, sizeof( cap.samplers ) );
                cap.blendKey = memo->blendKey;
                cap.depthKey = memo->depthKey;
                cap.rasterKey = memo->rasterKey;
                cap.rasterKey.scissorEnable = scissorEnableThisDraw;
                cap.stencilRef = memo->stencilRef;
                std::memcpy( capturedRawRender, memo->rawRenderState, sizeof( capturedRawRender ) );
                std::memcpy( capturedRawStage, memo->rawStageState, sizeof( capturedRawStage ) );
                std::memcpy( capturedRawSampler, memo->rawSamplerState, sizeof( capturedRawSampler ) );
                capturedRawRenderOk = memo->rawRenderOk;
                capturedRawStageOk = memo->rawStageOk;
                std::memcpy( capturedRawSamplerOk, memo->rawSamplerOk, sizeof( capturedRawSamplerOk ) );
                // Per-draw reads ran even on a hit, so their current values replace the memo's older copy.
                static const D3DRENDERSTATETYPE kPerDrawStates[] = {
                    D3DRS_TEXTUREFACTOR, D3DRS_BLENDFACTOR, D3DRS_MULTISAMPLEMASK, D3DRS_SCISSORTESTENABLE
                };
                for ( D3DRENDERSTATETYPE perDraw : kPerDrawStates )
                {
                    const int idx = CaptureRenderStateIndex( perDraw );
                    if ( idx < 0 )
                        continue;
                    const uint32_t bit = 1u << idx;
                    if ( ( rawRenderOk & bit ) != 0 )
                    {
                        capturedRawRender[idx] = rawRender[idx];
                        capturedRawRenderOk |= bit;
                    }
                    else
                    {
                        capturedRawRenderOk &= ~bit;
                    }
                }
            }
            else
            {
                PassStateMemo* slot = nullptr;
                for ( size_t mi = 0; mi < kPassStateMemoSlots; ++mi )
                {
                    if ( !passStateMemo[mi].valid )
                    {
                        slot = &passStateMemo[mi];
                        break;
                    }
                }
                // Overflow reuses slot 0; the displaced key is recomputed on its next capture.
                if ( slot == nullptr )
                {
                    MtaPerf::Increment( MtaPerf::CounterMetric::PassMemoEvictions );
                    slot = &passStateMemo[0];
                }
                slot->effectWrap = pEffectWrap;
                slot->effectObj = pEffectObj;
                slot->pass = pass;
                slot->layer = isLayer;
                slot->frame = frameCounter;
                slot->ffControl1 = vsCB.ffControl[1];
                std::memcpy( slot->alphaMeta, &psCB.alphaMeta[0], sizeof( slot->alphaMeta ) );
                std::memcpy( slot->ffStage0, &psCB.ffStage0[0], sizeof( slot->ffStage0[0] ) * 3 );
                std::memcpy( slot->ffStage1, &psCB.ffStage1[0], sizeof( slot->ffStage1 ) );
                std::memcpy( slot->samplers, cap.samplers, sizeof( slot->samplers ) );
                slot->blendKey = cap.blendKey;
                slot->depthKey = cap.depthKey;
                slot->rasterKey = cap.rasterKey;
                slot->stencilRef = cap.stencilRef;
                std::memcpy( slot->rawRenderState, rawRender, sizeof( rawRender ) );
                std::memcpy( slot->rawStageState, rawStage, sizeof( rawStage ) );
                std::memcpy( slot->rawSamplerState, rawSampler, sizeof( rawSampler ) );
                slot->rawRenderOk = rawRenderOk;
                slot->rawStageOk = rawStageOk;
                std::memcpy( slot->rawSamplerOk, rawSamplerOk, sizeof( rawSamplerOk ) );
                std::memcpy( capturedRawRender, rawRender, sizeof( capturedRawRender ) );
                std::memcpy( capturedRawStage, rawStage, sizeof( capturedRawStage ) );
                std::memcpy( capturedRawSampler, rawSampler, sizeof( capturedRawSampler ) );
                capturedRawRenderOk = rawRenderOk;
                capturedRawStageOk = rawStageOk;
                std::memcpy( capturedRawSamplerOk, rawSamplerOk, sizeof( capturedRawSamplerOk ) );
                // Written last so a key is never seen as valid before its fields are in place.
                slot->valid = true;
            }

            capturedAny = true;
        }
        else
        {
            // A begun pass whose states were not captured leaves the final state unknown; restore everything found.
            capturedRawRenderOk = 0;
            capturedRawStageOk = 0;
            for ( DWORD s = 0; s < kCaptureStageCount; ++s )
                capturedRawSamplerOk[s] = 0;
            capturedStageMask = 0xFFFFFFFFu;
        }

        ReleaseCom( pVS9 );
        ReleaseCom( pPS9 );
        pfnEndPass( pEffectObj );
    }

    MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap, true );
    clearStageTextures();
    pDev9->SetVertexShader( nullptr );
    pDev9->SetPixelShader( nullptr );
    restoreCaptureBracket();
    return capturedAny;
}
