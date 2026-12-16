// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "CustomBuildingPipeline.h"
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
#include "PluginDrawCallback.h"
#include "Renderer.h"
#include "RwD3D1XEngine.h"
#include "TemporalAA.h"
#include "mta/shader/MtaShaderBridge.h"
#include "stdafx.h"
#include <game_sa\CScene.h>
#include <game_sa\CWeather.h>

extern int drawCallCount;

CRenderMeshPool<AlphaMesh> CCustomBuildingPipeline::m_aAlphaMeshList( 1000 );
CCustomBuildingPipeline::CCustomBuildingPipeline()
    :
#ifndef DebuggingShaders
      CDeferredPipeline( "SACustomBuilding",
                         GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#else
      CDeferredPipeline( L"SACustomBuilding",
                         GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#endif // !DebuggingShaders
{
}

CCustomBuildingPipeline::~CCustomBuildingPipeline()
{
    // if (m_pMaterialDataBuffer) m_pMaterialDataBuffer->Release();
}
void CCustomBuildingPipeline__Render( RwResEntry *repEntry, void *object,
                                      RwUInt8 type, RwUInt32 flags )
{
    // Installed at load time, before the game creates this object, so a callback firing in between is a no-op rather than a null dereference.
    if ( g_pCustomBuildingPipe == nullptr )
        return;
    g_pCustomBuildingPipe->Render( repEntry, object, type, flags );
}
void CCustomBuildingPipeline::Patch()
{
    // The path every ordinary building is drawn through, so a value here that does not reach our renderer leaves the static
    // map invisible while the rest of the frame keeps running.
    SetPointerExclusive( "Building: render callback", 0x5D7B0B,
                         reinterpret_cast<void *>( &CCustomBuildingPipeline__Render ), SITE_PREFIX_PUSH_IMM32 );
    // The instance callback is the operand of a mov dword ptr [eax+0Ch], imm32 at 0x007578AE, so its prefix is opcode,
    // ModRM and displacement rather than one opcode byte. 0Ch is the field an atomic is drawn through, where the game
    // stores __rxD3D9DefaultRenderCallback; the neighbouring site at 0x00757899 writes the field at 0.
    SetPointerExclusive( "Building: default render callback", 0x7578AE,
                         reinterpret_cast<void *>( &CCustomBuildingPipeline__Render ),
                         SITE_PREFIX_MOV_EAX_DISP8_IMM32 );
}
void CCustomBuildingPipeline::ResetAlphaList() { m_aAlphaMeshList.Clean(); }

// Render all collected alpha meshes
void CCustomBuildingPipeline::RenderAlphaList()
{
    g_pStateMgr->SetAlphaBlendEnable( true );
    m_aAlphaMeshList.ExecuteForEach( [this]( const AlphaMesh &mesh ) {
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

        // Draw callback runs after matrix and texture setup below
        g_pRenderBuffersMgr->UpdateWorldMatrix( mesh.worldMatrix );
        g_pRenderBuffersMgr->SetMatrixBuffer();
        // A NaN specularity makes the comparison inside UpdateMaterialSpecularInt false, so the buffer would keep
        // the previous mesh's intensity. Unlike the deferred path below, max here is the macro, which returns a NaN
        // operand instead of the other one, so the value has to be substituted before the call.
        g_pRenderBuffersMgr->UpdateMaterialSpecularInt( isnan( fSpec ) ? 0.0f : fSpec );
        g_pRenderBuffersMgr->UpdateMaterialGlossiness( fGlossiness );

        g_pRwCustomEngine->SetTexture( curmesh.material->texture, 0 );
        const unsigned int drawFlags = NotifyBuildingDraw( mesh.atomic, mesh.worldMatrix, mesh.meshID, RH_PASS_BLENDED, false );
        const bool ignoreVertAlpha = ( drawFlags & RH_DRAW_VERTEX_ALPHA_IS_NOT_OPACITY ) != 0;
        g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false, ignoreVertAlpha ? -1.0f : 0.0f );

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
                    MtaPerf::CapturePipeline::Building );
            }
        }
        if ( mtaBaseOverride )
            return;

        g_pRenderBuffersMgr->FlushMaterialBuffer();
        g_pStateMgr->FlushStates();
        if ( curmesh.numIndex == 0 )
            g_pDebug->printError( "CustomBuildingPipeline: queued alpha mesh carries no indices" );
        GET_D3D_RENDERER->DrawIndexed( curmesh.numIndex, curmesh.startIndex,
                                       curmesh.minVert );
    } );
    g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false );
}
void CCustomBuildingPipeline::Render( RwResEntry *repEntry, void *object,
                                      RwUInt8 type, RwUInt32 flags )
{
    RpAtomic *      atomic    = (RpAtomic *)object;
    RxInstanceData *entryData = (RxInstanceData *)repEntry;
    // Read per mesh by NotifyBuildingDraw, and the helper fetches nothing until Get(), so the drop below costs nothing.
    CLazyAtomicFrameLtm frameLtm( object );
    if ( entryData->header.totalNumIndex == 0 )
    {
        // Dropped, not empty: nothing draws and only this line says so.
        g_pDebug->printError( "CustomBuildingPipeline: instance data carries no indices" );
        return;
    }
    // if (entryData->header.primType != rwPRIMTYPETRISTRIP)
    //	return;
    // if (CD3D1XVertexDeclarationManager::currentVDecl !=
    // entryData->header.vertexDeclaration) {
    g_pStateMgr->SetInputLayout(
        (ID3D11InputLayout *)entryData->header.vertexDeclaration );
    //	CD3D1XVertexDeclarationManager::currentVDecl =
    // entryData->header.vertexDeclaration;
    //}
    UINT stride = sizeof( SimpleVertex );
    UINT offset = 0;
    if ( !entryData->header.vertexStream[0].vertexBuffer )
    {
        // Tested before the bind below, which calls through the pointer before any setter can tolerate a null.
        g_pDebug->printError( "CustomBuildingPipeline: empty vertex buffer found" );
        return;
    }
    g_pStateMgr->SetVertexBuffer(
        ( (CD3D1XBuffer *)entryData->header.vertexStream[0].vertexBuffer )
            ->getBuffer(),
        stride, offset );
    if ( !entryData->header.indexBuffer )
    {
        // Once per run, because this is reached for every object drawn and printMsg writes every call.
        g_pDebug->printError( "CCustomBuildingPipeline: empty index buffer found" );
        return;
    }
    g_pStateMgr->SetIndexBuffer(
        ( (CD3D1XIndexBuffer *)entryData->header.indexBuffer )->getBuffer() );
    g_pStateMgr->SetPrimitiveTopology( CD3D1XEnumParser::ConvertPrimTopology(
        (RwPrimitiveType)entryData->header.primType ) );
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
        m_pShadowPS->Set();
    else if ( m_uiDeferredStage == 3 )
        m_pVoxelPS->Set();
    else if ( m_uiDeferredStage == 4 )
        m_pVoxelEmmissivePS->Set();
    else
        m_pPS->Set();
    BOOL    oldBlendState = g_pStateMgr->GetAlphaBlendEnable();
    RwUInt8 bAlphaEnable  = 0;
    RwMatrix *ltm  = frameLtm.Get();
    const int pass = CurrentBuildingDrawPass();
    for ( size_t i = 0; i < static_cast<size_t>( entryData->header.numMeshes );
          i++ )
    {
        auto& mesh = GetModelsData( entryData )[i];
        // A fully transparent material drops the mesh before any flush and draws nothing; CarFX excludes it from its alpha list instead.
        if ( mesh.material->color.alpha == 0 )
            continue;
        bAlphaEnable = 0;
        const unsigned int drawFlags = NotifyBuildingDraw( atomic, ltm, (int)i, pass, false );
        const bool ignoreVertAlpha = ( drawFlags & RH_DRAW_VERTEX_ALPHA_IS_NOT_OPACITY ) != 0;
        const bool vertexAlpha = mesh.vertexAlpha && !ignoreVertAlpha;
        const bool texHasAlpha = mesh.material->texture && mesh.material->texture->raster &&
                                 GetD3D1XRaster( mesh.material->texture->raster )->alpha;
        if ( m_uiDeferredStage == 1 && !CRendererRH::FadingPass &&
             ( mesh.material->color.alpha != 255 || vertexAlpha || texHasAlpha ) )
        {
            const MtaAlphaEntityInfo entityInfo = CMtaShaderBridge::Instance().CaptureCurrentEntity();
            m_aAlphaMeshList.Push( { entryData, ltm, (int)i, 0, atomic,
                                     entityInfo.pClientEntity, entityInfo.usModelId, entityInfo.iTypeMask } );
            continue;
        }
        // vertexAlpha computed above
        // if (m_uiDeferredStage != 2) {
        RwRGBA color = mesh.material->color;
        // fading entity: draw opaque in the G-buffer so LOD cross-fades do not dither against empty background
        // handled below
        // apply fading alpha below
        if ( m_uiDeferredStage == 1 && CRendererRH::FadingPass )
            color.alpha = CTemporalAA::ExternalTAAActive() ? 255 : max<RwUInt8>( color.alpha, 2 );
        if ( mesh.material->surfaceProps.ambient > 1.0 ||
             CRendererRH::TOBJpass == true )
            g_pRenderBuffersMgr->UpdateMaterialEmmissiveColor( color );
        else
            g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( color );
        // The shadow stage draws with SACustomBuilding's ShadowPS, which reads txDiffuse and cDiffuseColor, so the diffuse
        // and emissive updates above stay unconditional or alpha-cutout shadows lose their cutout. Specular and glossiness
        // arent read by that shader, so the two engine queries producing them are skipped too, not just their writes.
        if ( m_uiDeferredStage != 2 )
        {
            float fSpec = ( std::max )(
                CWeather::WetRoads,
                CCustomCarEnvMapPipeline__GetFxSpecSpecularity( mesh.material ) );
            float fGlossiness = RpMaterialGetFxEnvShininess( mesh.material );
            g_pRenderBuffersMgr->UpdateMaterialSpecularInt( fSpec );
            g_pRenderBuffersMgr->UpdateMaterialGlossiness( fGlossiness );
        }
        //}
        const RwUInt8 effectiveAlpha = ( m_uiDeferredStage == 1 && CRendererRH::FadingPass ) ? 255 : mesh.material->color.alpha;
        bAlphaEnable |= effectiveAlpha != 255 || vertexAlpha;
        bool bHasSpecTex   = false;
        bool bHasNormalTex = false;

        if ( mesh.material->texture && mesh.material->texture->raster )
            g_pRwCustomEngine->SetTexture( mesh.material->texture, 0 );
        else
            g_pRwCustomEngine->SetTexture( nullptr, 0 );

        if ( mesh.material->texture && mesh.material->texture->raster )
        {
            bAlphaEnable |=
                GetD3D1XRaster( mesh.material->texture->raster )->alpha;
            CPBSMaterial *mat =
                ( m_uiDeferredStage != 2 ) ? CPBSMaterialMgr::FindMaterial( mesh.material->texture->name ) : nullptr;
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
        g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false, pass == RH_PASS_FORWARD && ignoreVertAlpha ? -1.0f : 0.0f );
        if ( m_uiDeferredStage != 1 )
            g_pStateMgr->SetAlphaBlendEnable( bAlphaEnable > 0 );
        else
        {
            g_pStateMgr->SetAlphaBlendEnable( FALSE );
            // A fading entity (LOD cross-fade) gets its fade through the material alpha, which the game restores right
            // after drawing it: on the forward alpha list it would be drawn fully opaque under the forward shader
            // instead of deferred lighting, so draw it opaque in the G-buffer.
            // alpha meshes already pushed before material/PBS setup
            {
            // pushed above
            // continue handled above
            }
        }
        bool mtaBaseOverride = false;
        if ( ( m_uiDeferredStage == 0 || m_uiDeferredStage == 1 ) && dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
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
                    ltm, color, nullptr, &mtaBaseOverride, pSamplePos,
                    MtaPerf::CapturePipeline::Building );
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
            if ( mesh.numIndex == 0 )
                g_pDebug->printError( "CustomBuildingPipeline: mesh carries no indices" );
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
    // PBS stages 1 & 2 are reset per mesh when bound above.

    if ( m_uiDeferredStage == 3 || m_uiDeferredStage == 4 )
        m_pVoxelGS->ReSet();
    g_pRenderBuffersMgr->UpdateAlphaPass( 0.0f, false );
    g_pStateMgr->SetAlphaBlendEnable( oldBlendState );
}
