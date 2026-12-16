// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "CustomBuildingDNPipeline.h"
#include "CDebug.h"
#include "D3D1XEnumParser.h"
#include "D3D1XIndexBuffer.h"
#include "D3D1XRenderBuffersManager.h"
#include "D3D1XShader.h"
#include "D3D1XStateManager.h"
#include "D3D1XTexture.h"
#include "D3D1XVertexDeclarationManager.h"
#include "D3DRenderer.h"
#include "DeferredRenderer.h"
#include "PBSMaterial.h"
#include "Renderer.h"
#include "RwD3D1XEngine.h"
#include "RwRenderEngine.h"
#include "PluginDrawCallback.h"
#include "TemporalAA.h"
#include "mta/shader/MtaShaderBridge.h"
#include "stdafx.h"
#include <game_sa\CScene.h>
#include <game_sa\CWeather.h>
extern int      drawCallCount;
CRenderMeshPool<AlphaMesh> CCustomBuildingDNPipeline::m_aAlphaMeshList( 1000 );
CCustomBuildingDNPipeline::CCustomBuildingDNPipeline()
    :
#ifndef DebuggingShaders
      CDeferredPipeline( "SACustomBuildingDN",
                         GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#else
      CDeferredPipeline( L"SACustomBuildingDN",
                         GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#endif // !DebuggingShaders
{
}

CCustomBuildingDNPipeline::~CCustomBuildingDNPipeline() {}
void CCustomBuildingDNPipeline__Render( RwResEntry *repEntry, void *object,
                                        RwUInt8 type, RwUInt32 flags )
{
    // Installed at load time, before the game creates the object this forwards through, so a callback firing in between is a no-op.
    if ( g_pCustomBuildingDNPipe == nullptr )
        return;
    g_pCustomBuildingDNPipe->Render( repEntry, object, type, flags );
}
void CCustomBuildingDNPipeline::Patch()
{
    // The first site is this pipeline's own render callback, pushed where its object pipe is created. The other two are the
    // MatFX atomic render callback, and that is what an ordinary atomic is drawn through, so a value there that does not
    // reach this renderer takes the whole map while anything drawn by another pipeline still appears.
    SetPointerExclusive( "Building DN: render callback", 0x5D67F4,
                         reinterpret_cast<void *>( &CCustomBuildingDNPipeline__Render ), SITE_PREFIX_PUSH_IMM32 );
    SetPointerExclusive( "MatFX: atomic render callback (first)", 0x815EDF,
                         reinterpret_cast<void *>( &CCustomBuildingDNPipeline__Render ), SITE_PREFIX_PUSH_IMM32 );
    SetPointerExclusive( "MatFX: atomic render callback (second)", 0x815F65,
                         reinterpret_cast<void *>( &CCustomBuildingDNPipeline__Render ), SITE_PREFIX_PUSH_IMM32 );
}

void CCustomBuildingDNPipeline::Render( RwResEntry *repEntry, void *object,
                                        RwUInt8 type, RwUInt32 flags )
{
    RpAtomic *      atomic    = (RpAtomic *)object;
    RxInstanceData *entryData = (RxInstanceData *)repEntry;
    // Read per mesh by NotifyBuildingDraw, and the helper fetches nothing until Get(), so the drop below costs nothing.
    CLazyAtomicFrameLtm frameLtm( object );

    if ( entryData->header.totalNumIndex == 0 )
    {
        // Dropped, not empty: nothing draws and only this line says so.
        g_pDebug->printError( "CustomBuildingDNPipeline: instance data carries no indices" );
        return;
    }

    g_pStateMgr->SetInputLayout(
        (ID3D11InputLayout *)entryData->header.vertexDeclaration );
    if ( !entryData->header.vertexStream[0].vertexBuffer )
    {
        // Tested before the bind below, which calls through the pointer before any setter can tolerate a null.
        g_pDebug->printError( "CustomBuildingDNPipeline: empty vertex buffer found" );
        return;
    }
    g_pStateMgr->SetVertexBuffer(
        ( (CD3D1XBuffer *)entryData->header.vertexStream[0].vertexBuffer )
            ->getBuffer(),
        sizeof( SimpleVertex ), 0 );

    if ( !entryData->header.indexBuffer )
    {
        // Once per run, because this is reached for every object drawn and printMsg writes every call.
        g_pDebug->printError( "CustomBuildingDNPipeline: empty index buffer found" );
        return;
    }

    g_pStateMgr->SetIndexBuffer(
        ( (CD3D1XIndexBuffer *)entryData->header.indexBuffer )->getBuffer() );

    g_pStateMgr->SetPrimitiveTopology( CD3D1XEnumParser::ConvertPrimTopology(
        (RwPrimitiveType)entryData->header.primType ) );

    bool hasAlphaTextures = false;
    for ( RwUInt32 i = 0; i < entryData->header.numMeshes; i++ )
    {
        auto& mesh = GetModelsData( entryData )[i];
        if ( mesh.material->texture && mesh.material->texture->raster )
            hasAlphaTextures =
                hasAlphaTextures ||
                GetD3D1XRaster( mesh.material->texture->raster )->alpha != 0;
    }

    if ( m_uiDeferredStage == 3 || m_uiDeferredStage == 4 )
    {
        m_pVoxelVS->Set();
        m_pVoxelGS->Set();
    }
    else
        m_pVS->Set();
    if ( m_uiDeferredStage == 1 && m_pDeferredPS && m_pDeferredPS->IsValid() )
        m_pDeferredPS->Set();
    else if ( m_uiDeferredStage == 2 )
        SetShadowPipeShader( hasAlphaTextures );
    else if ( m_uiDeferredStage == 3 )
        m_pVoxelPS->Set();
    else if ( m_uiDeferredStage == 4 )
        m_pVoxelEmmissivePS->Set();
    else
        m_pPS->Set();

    BOOL oldBlendState = g_pStateMgr->GetAlphaBlendEnable();

    // dithering needs RenderHook's TAA to average the pattern; under an external TAA (DLAA) use the dual pass
    const bool  dithering = gDeferredSettings.GetToggleField( "UseDitheringForAlphaObjects" ) &&
                           !CTemporalAA::ExternalTAAActive();
    const bool  dualPassEnabled =
        !dithering && gDeferredSettings.GetToggleField( "UseDualPassForAlphaObjects" );
    const float alphaCutoff = gDeferredSettings.GetFloat( "AlphaObjectsCutoff" );
    // Fading entities skip the forward alpha list in stage 1, so no soft-edge pass runs for them and mip coverage
    // must compensate in the G-buffer just as when blended edges are disabled.
    const bool  blendEdges  = gDeferredSettings.GetToggleField( "AlphaObjectsBlendEdges" ) &&
                             !( m_uiDeferredStage == 1 && CRendererRH::FadingPass );
    const float mipCoverage = blendEdges ? 0.0f : gDeferredSettings.GetFloat( "AlphaObjectsMipCoverage" );
    RwMatrix *  ltm  = frameLtm.Get();
    const int   pass = CurrentBuildingDrawPass();

    // set<RpMaterial*> materialSet{};
    // To improve preformance we try to reduce texture set calls, to do that we
    // need to sort every object by texture pointer.
    // list<RxD3D9InstanceData> meshList{};
    // for (size_t i = 0; i < static_cast<size_t>(entryData->header.numMeshes);
    // i++) 	meshList.push_back(entryData->models[i]); meshList.sort([](const
    // RxD3D9InstanceData &a, const RxD3D9InstanceData &b) {return
    // a.material->texture > b.material->texture; });
    for ( RwUInt32 i = 0; i < entryData->header.numMeshes; i++ )
    {
        RwUInt8 bAlphaEnable = 0;
        auto&   mesh         = GetModelsData( entryData )[i];
        bAlphaEnable         = 0;
        // A fully transparent material drops the mesh before any flush and draws nothing; CarFX excludes it from its alpha list instead.
        if ( mesh.material->color.alpha == 0 )
            continue;
        const unsigned int drawFlags = NotifyBuildingDraw( atomic, ltm, (int)i, pass, false );
        const bool ignoreVertAlpha = ( drawFlags & RH_DRAW_VERTEX_ALPHA_IS_NOT_OPACITY ) != 0;
        const bool vertexAlpha     = mesh.vertexAlpha && !ignoreVertAlpha;
        const bool texHasAlpha     = mesh.material->texture && mesh.material->texture->raster &&
                                     GetD3D1XRaster( mesh.material->texture->raster )->alpha;
        if ( m_uiDeferredStage == 1 && !dithering && !CRendererRH::FadingPass &&
             ( mesh.material->color.alpha != 255 || vertexAlpha || ( texHasAlpha && !dualPassEnabled ) ) )
        {
            const MtaAlphaEntityInfo entityInfo = CMtaShaderBridge::Instance().CaptureCurrentEntity();
            m_aAlphaMeshList.Push( { entryData, ltm, (int)i, 0, atomic,
                                     entityInfo.pClientEntity, entityInfo.usModelId, entityInfo.iTypeMask } );
            continue;
        }
        // vertexAlpha computed above
        // zero-alpha materials skipped above
        if ( m_uiDeferredStage != 2 )
        {
            RwRGBA color = mesh.material->color;
            if ( m_uiDeferredStage == 1 )
            {
                color.alpha = ( CRendererRH::FadingPass && CTemporalAA::ExternalTAAActive() ) ? 255 : max<RwUInt8>( color.alpha, 2 );
                // fading entity: draw opaque so LOD cross-fades do not dither against empty background
                // handled above
                // handled above
            }
            if ( mesh.material->surfaceProps.ambient > 1.0 )
                g_pRenderBuffersMgr->UpdateMaterialEmmissiveColor( color );
            else
                g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( color );
            float fSpec       = max( CWeather::WetRoads,
                               CCustomCarEnvMapPipeline__GetFxSpecSpecularity(
                                   mesh.material ) );
            float fGlossiness = RpMaterialGetFxEnvShininess( mesh.material );
            g_pRenderBuffersMgr->UpdateMaterialSpecularInt( fSpec );
            g_pRenderBuffersMgr->UpdateMaterialGlossiness( fGlossiness );
        }
        const RwUInt8 effectiveAlpha =
            ( m_uiDeferredStage == 1 && CRendererRH::FadingPass ) ? 255 : mesh.material->color.alpha;
        bAlphaEnable |= effectiveAlpha != 255 || vertexAlpha;
        bool bHasSpecTex   = false;
        bool bHasNormalTex = false;

        if ( mesh.material->texture && mesh.material->texture->raster )
        {
            bAlphaEnable |=
                GetD3D1XRaster( mesh.material->texture->raster )->alpha;

            g_pRwCustomEngine->SetTexture( mesh.material->texture, 0 );
            if ( m_uiDeferredStage != 2 )
            {
                CPBSMaterial *mat =
                    CPBSMaterialMgr::FindMaterial( mesh.material->texture->name );
                if ( mat != nullptr && mat->m_tSpecRoughness != nullptr && mat->m_tSpecRoughness->raster != nullptr )
                {
                    g_pStateMgr->SetRaster( mat->m_tSpecRoughness->raster, 1 );
                    g_pRenderBuffersMgr->UpdateHasSpecTex( 1 );
                    bHasSpecTex = true;
                    if ( mat->m_tNormals != nullptr && mat->m_tNormals->raster != nullptr )
                    {
                        g_pStateMgr->SetRaster( mat->m_tNormals->raster, 2 );
                        g_pRenderBuffersMgr->UpdateHasNormalTex( 1 );
                        bHasNormalTex = true;
                    }
                }
            }
        }
        else
            g_pRwCustomEngine->SetTexture( nullptr, 0 );
        // Dual pass: the transparency comes from the texture alone (material alpha 255, no vertex alpha), so the
        // solid texels can go to the G-buffer and only the soft edges need blending.
        const bool dualPass = dualPassEnabled && bAlphaEnable > 0 &&
                              effectiveAlpha == 255 && !vertexAlpha;
        const bool gBufferPass = m_uiDeferredStage == 1 || m_uiDeferredStage == 2;
        const float passMipCoverage = ( dualPass && m_uiDeferredStage == 1 ) ? mipCoverage : ( pass == RH_PASS_FORWARD && ignoreVertAlpha ) ? -1.0f : 0.0f;
        g_pRenderBuffersMgr->UpdateAlphaPass( dualPass && gBufferPass ? alphaCutoff : 0.0f, false, passMipCoverage );
        // mipCoverage passed above
        if ( m_uiDeferredStage != 1 )
            g_pStateMgr->SetAlphaBlendEnable( bAlphaEnable > 0 );
        else
        {
            // Without blended edges a dual-pass mesh is drawn only into the G-buffer. A fading entity (LOD cross-fade)
            // gets its fade through the material alpha, which the game restores right after drawing it: on the forward
            // alpha list it would be drawn opaque under forward lighting instead of deferred, so draw it in G-buffer.
            if ( bAlphaEnable > 0 && !dithering && !( dualPass && !blendEdges ) && !CRendererRH::FadingPass )
            {
                const MtaAlphaEntityInfo entityInfo = CMtaShaderBridge::Instance().CaptureCurrentEntity();
                m_aAlphaMeshList.Push(
                    {entryData, ltm, (int)i, dualPass ? ALPHA_MESH_DUAL_PASS : 0, atomic,
                     entityInfo.pClientEntity, entityInfo.usModelId, entityInfo.iTypeMask} );
                if ( !dualPass )
                {
                    if ( bHasSpecTex )
                    {
                        g_pRenderBuffersMgr->UpdateHasSpecTex( 0 );
                        g_pStateMgr->SetRaster( nullptr, 1 );
                    }
                    if ( bHasNormalTex )
                    {
                        g_pRenderBuffersMgr->UpdateHasNormalTex( 0 );
                        g_pStateMgr->SetRaster( nullptr, 2 );
                    }
                }
                if ( !dualPass )
                    continue;
            }
            g_pStateMgr->SetAlphaBlendEnable( FALSE );
        }
        bool mtaBaseOverride = false;
        // A dual-pass mesh without blended edges is deliberately absent from the alpha list above, so it would get no
        // capture at all if the guard only accepted the non-dual mask: its G-buffer draw is the only pass it has, and
        // the shader capture has to happen there.
        if ( ( m_uiDeferredStage == 0 || ( m_uiDeferredStage == 1 && ( !dualPass || !blendEdges ) ) ) && dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
        {
            RwRaster* meshRaster = ( mesh.material->texture && mesh.material->texture->raster != nullptr )
                                   ? mesh.material->texture->raster : nullptr;
            if ( const auto* pMtaLayers = CMtaShaderBridge::Instance().ResolveAppliedShader( meshRaster ) )
            {
                RwV3d        sampleCentre{};
                const RwV3d* pSamplePos = CMtaShaderBridge::MeshWorldCentre( atomic, ltm, sampleCentre );
                CMtaShaderBridge::Instance().QueueIndexedMeshDraw(
                    meshRaster, pMtaLayers, EMtaVertexFormat::Simple,
                    ( (CD3D1XBuffer *)entryData->header.vertexStream[0].vertexBuffer )->getBuffer(),
                    sizeof( SimpleVertex ), 0,
                    ( (CD3D1XIndexBuffer *)entryData->header.indexBuffer )->getBuffer(),
                    CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)entryData->header.primType ),
                    mesh.numIndex, mesh.startIndex, mesh.minVert,
                    ltm, mesh.material->color, nullptr, &mtaBaseOverride, pSamplePos,
                    MtaPerf::CapturePipeline::BuildingDN );
            }
        }
        // Suppressing the native draw is only correct in the forward stage, where it and the post-tonemap replay both
        // reach the camera framebuffer and the later one would double a surface the first already laid down. The
        // geometry pass writes the G-buffer instead, so its native draw has to run or the deferred inputs miss the mesh.
        if ( !( mtaBaseOverride && m_uiDeferredStage == 0 ) )
        {
            drawCallCount++;
            g_pRenderBuffersMgr->FlushMaterialBuffer();
            g_pStateMgr->FlushStates();
            // The entry guard above only sees the header total, so a single empty mesh inside a populated entry
            // still draws nothing with no trace. This is the building path, where that erases the static map.
            if ( mesh.numIndex == 0 )
                g_pDebug->printError( "CustomBuildingDNPipeline: mesh carries no indices" );
            GET_D3D_RENDERER->DrawIndexed( mesh.numIndex, mesh.startIndex,
                                           mesh.minVert );
        }
        if ( bHasSpecTex )
            g_pRenderBuffersMgr->UpdateHasSpecTex( 0 );
        if ( bHasNormalTex )
            g_pRenderBuffersMgr->UpdateHasNormalTex( 0 );
        if ( bHasSpecTex )
            g_pStateMgr->SetRaster( nullptr, 1 );
        if ( bHasNormalTex )
            g_pStateMgr->SetRaster( nullptr, 2 );
    }

    if ( m_uiDeferredStage == 3 || m_uiDeferredStage == 4 )
        m_pVoxelGS->ReSet();

    g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false );
    g_pStateMgr->SetAlphaBlendEnable( oldBlendState );
}

void CCustomBuildingDNPipeline::ResetAlphaList() { m_aAlphaMeshList.Clean(); }

void CCustomBuildingDNPipeline::RenderAlphaList()
{
    g_pStateMgr->SetAlphaBlendEnable( true );
    const float alphaCutoff = gDeferredSettings.GetFloat( "AlphaObjectsCutoff" );
    m_aAlphaMeshList.ExecuteForEach( [this, alphaCutoff]( const AlphaMesh &mesh ) {
        CMtaShaderBridge::ScopedEntityContext mtaEntityScope(
            { mesh.mtaClientEntity, mesh.mtaModelId, mesh.mtaTypeMask } );
        UINT stride  = sizeof( SimpleVertex );
        UINT offset  = 0;
        auto curmesh = GetModelsData( mesh.entryptr )[mesh.meshID];
        g_pStateMgr->SetInputLayout(
            (ID3D11InputLayout *)mesh.entryptr->header.vertexDeclaration );
        g_pStateMgr->SetVertexBuffer(
            ( (CD3D1XBuffer *)mesh.entryptr->header.vertexStream[0]
                  .vertexBuffer )
                ->getBuffer(),
            stride, offset );
        g_pStateMgr->SetIndexBuffer(
            ( (CD3D1XIndexBuffer *)mesh.entryptr->header.indexBuffer )
                ->getBuffer() );
        g_pStateMgr->SetPrimitiveTopology(
            CD3D1XEnumParser::ConvertPrimTopology(
                (RwPrimitiveType)mesh.entryptr->header.primType ) );
        m_pVS->Set();
        m_pPS->Set();
        if ( curmesh.material->surfaceProps.ambient > 1.0 ||
             CRendererRH::TOBJpass == true )
            g_pRenderBuffersMgr->UpdateMaterialEmmissiveColor(
                curmesh.material->color );
        else
            g_pRenderBuffersMgr->UpdateMaterialDiffuseColor(
                curmesh.material->color );
        float fSpec       = max( CWeather::WetRoads,
                           CCustomCarEnvMapPipeline__GetFxSpecSpecularity(
                               curmesh.material ) );
        float fGlossiness = RpMaterialGetFxEnvShininess( curmesh.material );

        g_pRenderBuffersMgr->UpdateWorldMatrix( mesh.worldMatrix );
        g_pRenderBuffersMgr->SetMatrixBuffer();
        g_pRenderBuffersMgr->UpdateMaterialSpecularInt( fSpec );
        g_pRenderBuffersMgr->UpdateMaterialGlossiness( fGlossiness );

        g_pRwCustomEngine->SetTexture( curmesh.material->texture, 0 );

        const bool dualPass = ( mesh.flags & ALPHA_MESH_DUAL_PASS ) != 0;
        const unsigned int drawFlags = NotifyBuildingDraw( mesh.atomic, mesh.worldMatrix, mesh.meshID, RH_PASS_BLENDED, dualPass );
        const bool ignoreVertAlpha = ( drawFlags & RH_DRAW_VERTEX_ALPHA_IS_NOT_OPACITY ) != 0;
        g_pRenderBuffersMgr->UpdateAlphaPass( dualPass ? alphaCutoff : 0.0f, dualPass, ignoreVertAlpha ? -1.0f : 0.0f );

        bool mtaBaseOverride = false;
        if ( dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
        {
            RwRaster* meshRaster = ( curmesh.material->texture && curmesh.material->texture->raster != nullptr )
                                   ? curmesh.material->texture->raster : nullptr;
            if ( const auto* pMtaLayers = CMtaShaderBridge::Instance().ResolveAppliedShader( meshRaster ) )
            {
                RwV3d        sampleCentre{};
                const RwV3d* pSamplePos = CMtaShaderBridge::MeshWorldCentre( mesh.atomic, mesh.worldMatrix, sampleCentre );
                CMtaShaderBridge::Instance().QueueIndexedMeshDraw(
                    meshRaster, pMtaLayers, EMtaVertexFormat::Simple,
                    ( (CD3D1XBuffer *)mesh.entryptr->header.vertexStream[0].vertexBuffer )->getBuffer(),
                    stride, offset,
                    ( (CD3D1XIndexBuffer *)mesh.entryptr->header.indexBuffer )->getBuffer(),
                    CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)mesh.entryptr->header.primType ),
                    curmesh.numIndex, curmesh.startIndex, curmesh.minVert,
                    mesh.worldMatrix, curmesh.material->color, nullptr, &mtaBaseOverride, pSamplePos,
                    MtaPerf::CapturePipeline::BuildingDN );
            }
        }
        if ( mtaBaseOverride )
            return;

        g_pRenderBuffersMgr->FlushMaterialBuffer();
        g_pStateMgr->FlushStates();
        if ( curmesh.numIndex == 0 )
            g_pDebug->printError( "CustomBuildingDNPipeline: queued alpha mesh carries no indices" );
        GET_D3D_RENDERER->DrawIndexed( curmesh.numIndex, curmesh.startIndex,
                                       curmesh.minVert );
    } );
    g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false );
}
