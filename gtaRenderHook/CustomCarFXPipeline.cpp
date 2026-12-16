// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "CustomCarFXPipeline.h"
#include "CDebug.h"
#include "D3DRenderer.h"
#include "D3D1XShader.h"
#include "D3D1XTexture.h"
#include "D3D1XStateManager.h"
#include "D3D1XEnumParser.h"
#include "RwD3D1XEngine.h"
#include "DeferredRenderer.h"
#include "D3D1XVertexDeclarationManager.h"
#include "D3D1XRenderBuffersManager.h"
#include "D3D1XIndexBuffer.h"
#include "mta/shader/MtaShaderBridge.h"
#include <game_sa\CScene.h>
#include <game_sa\CVehicleModelInfo.h>

// GTA SA marks a part-coloured vehicle poly by writing a paint-slot index into the material colour. The index is an
// identifier and not a shade, so handing it to a shader as the diffuse multiplies the texel by a colour that means
// nothing, and the MTA path takes neutral white instead so the texel stays the only colour source.
static RwRGBA MtaDiffuseFromMaterial( const RwRGBA& color )
{
    const bool isSlotMarker =
        ( color.red == 0x00 && color.green == 0xFF && ( color.blue == 0x3C || color.blue == 0xB9 ) ) ||
        ( color.red == 0xAF && color.green == 0x00 && color.blue == 0xFF ) ||
        ( color.red == 0xC8 && color.green == 0xFF && color.blue == 0x00 ) ||
        ( color.red == 0xFF && color.green == 0x00 && color.blue == 0xFF ) ||
        ( color.red == 0xFF && color.green == 0xFF && color.blue == 0x00 );

    if ( !isSlotMarker )
        return color;

    const RwRGBA neutral{ 255, 255, 255, color.alpha };
    return neutral;
}

CRenderMeshPool<AlphaMesh> CCustomCarFXPipeline::m_aAlphaMeshList( 1000 );
CCustomCarFXPipeline::CCustomCarFXPipeline() :
#ifndef DebuggingShaders
    CDeferredPipeline( "SACustomCarFX", GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#else
    CDeferredPipeline( L"SACustomCarFX", GET_D3D_FEATURE_LVL >= D3D_FEATURE_LEVEL_11_0 )
#endif // !DebuggingShaders
{
}


CCustomCarFXPipeline::~CCustomCarFXPipeline()
{
}

void CCustomCarFXPipeline__Render( RwResEntry * repEntry, void * object, RwUInt8 type, RwUInt32 flags )
{
    // Installed at load time, before the game creates the object this forwards through, so a callback firing in between is a no-op.
    if ( g_pCustomCarFXPipe == nullptr )
        return;
    g_pCustomCarFXPipe->Render( repEntry, object, type, flags );
}
void CCustomCarFXPipeline::Patch()
{
    // The vehicle callback, so a displaced value here is traffic that drives and collides and is never drawn.
    SetPointerExclusive( "Car FX: render callback", 0x5D9FE4,
                         reinterpret_cast<void *>( &CCustomCarFXPipeline__Render ), SITE_PREFIX_PUSH_IMM32 );
}

void CCustomCarFXPipeline::ResetAlphaList()
{
    m_aAlphaMeshList.Clean();
}

// Render all collected alpha meshes
void CCustomCarFXPipeline::RenderAlphaList()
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
        RwRGBA paintColor;
        paintColor.red   = curmesh.material->color.red;
        paintColor.green = curmesh.material->color.green;
        paintColor.blue  = curmesh.material->color.blue;
        paintColor.alpha = curmesh.material->color.alpha;
        UINT colorHEX    = ( *(UINT *)&paintColor ) & 0xFFFFFF;

        if ( colorHEX < 0xAF00FF )
        {
            if ( colorHEX < 0xFF3C || colorHEX == 0xFFB9 || colorHEX == 0xFF3C )
            {
                paintColor.blue  = 0;
                paintColor.green = 0;
                paintColor.red   = 0;
            }
        }
        if ( colorHEX == 0xC8FF00 || colorHEX == 0xFF00FF ||
             colorHEX == 0xFFFF00 || colorHEX == 0xAF00FF )
        {
            paintColor.blue  = 0;
            paintColor.green = 0;
            paintColor.red   = 0;
        }
        if ( curmesh.material->surfaceProps.ambient > 1.0 )
            g_pRenderBuffersMgr->UpdateMaterialEmmissiveColor( paintColor );
        else
            g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( paintColor );
        // g_pRenderBuffersMgr->UpdateMaterialDiffuseColor(paintColor);
        float fShininess =
            1.0f - RpMaterialGetFxEnvShininess( curmesh.material );
        float fSpec =
            CCustomCarEnvMapPipeline__GetFxSpecSpecularity( curmesh.material );
        float fMetal = curmesh.material->surfaceProps.specular;
        // RwMatrix *ltm =
        // RwFrameGetLTM((RwFrame*)((RpAtomic*)mesh->entryptr->owner)->object.object.parent);
        g_pRenderBuffersMgr->UpdateWorldMatrix( mesh.worldMatrix );
        g_pRenderBuffersMgr->SetMatrixBuffer();
        g_pRenderBuffersMgr->UpdateMaterialSpecularInt(
            isnan( fSpec ) ? 0.0f : fSpec );
        g_pRenderBuffersMgr->UpdateMaterialGlossiness( fShininess );
        g_pRenderBuffersMgr->UpdateMaterialMetalness( fMetal );

        if ( curmesh.material->texture &&
             curmesh.material->texture->raster != nullptr )
            g_pRwCustomEngine->SetTexture( curmesh.material->texture, 0 );
        else
            g_pRwCustomEngine->SetTexture( nullptr, 0 );

        bool mtaBaseOverride = false;
        if ( dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
        {
            RwRaster* meshRaster = ( curmesh.material->texture && curmesh.material->texture->raster != nullptr )
                                   ? curmesh.material->texture->raster : nullptr;
            if ( const auto* pMtaLayers = CMtaShaderBridge::Instance().ResolveAppliedShader( meshRaster ) )
            {
                CMtaShaderBridge::Instance().QueueIndexedMeshDraw(
                    meshRaster, pMtaLayers, EMtaVertexFormat::Simple,
                    ( (CD3D1XBuffer *)mesh.entryptr->header.vertexStream[0].vertexBuffer )->getBuffer(),
                    stride, offset,
                    ( (CD3D1XIndexBuffer *)mesh.entryptr->header.indexBuffer )->getBuffer(),
                    CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)mesh.entryptr->header.primType ),
                    curmesh.numIndex, curmesh.startIndex, curmesh.minVert,
                    mesh.worldMatrix, MtaDiffuseFromMaterial( curmesh.material->color ), nullptr, &mtaBaseOverride,
                    nullptr, MtaPerf::CapturePipeline::CarFX );
            }
        }
        if ( mtaBaseOverride )
            return;

        g_pRenderBuffersMgr->FlushMaterialBuffer();
        g_pStateMgr->FlushStates();
        if ( curmesh.numIndex == 0 )
            g_pDebug->printError( "CustomCarFXPipeline: queued alpha mesh carries no indices" );
        GET_D3D_RENDERER->DrawIndexed( curmesh.numIndex, curmesh.startIndex,
                                       curmesh.minVert );
    } );
}

void CCustomCarFXPipeline::Render( RwResEntry * repEntry, void * object, RwUInt8 type, RwUInt32 flags )
{
    if ( m_uiDeferredStage == 5 )
        return;
    RpAtomic* atomic = (RpAtomic*)object;
    RxInstanceData* entryData = (RxInstanceData*)repEntry;
    // A single frame walk for the atomic, shared by the alpha list and the queued draw, and skipped when neither asks.
    CLazyAtomicFrameLtm frameLtm( object );

    if ( entryData->header.totalNumIndex == 0 )
    {
        // Dropped, not empty: nothing draws and only this line says so.
        g_pDebug->printError( "CCustomCarFXPipeline: instance data carries no indices" );
        return;
    }
    if ( !entryData->header.indexBuffer )
    {
        // Once per run, because this is reached for every object drawn and printMsg writes every call.
        g_pDebug->printError( "CCustomCarFXPipeline: empty index buffer found" );
        return;
    }
    if ( !entryData->header.vertexStream[0].vertexBuffer )
    {
        // Apart from the count above: a record can carry indices with no vertex stream, and the bind calls through it.
        g_pDebug->printError( "CCustomCarFXPipeline: empty vertex buffer found" );
        return;
    }

    UINT stride = sizeof( SimpleVertex );
    UINT offset = 0;

    // Init model states 
    g_pStateMgr->SetInputLayout( (ID3D11InputLayout*)entryData->header.vertexDeclaration );
    g_pStateMgr->SetVertexBuffer( ( (CD3D1XBuffer*)entryData->header.vertexStream[0].vertexBuffer )->getBuffer(), stride, offset );
    g_pStateMgr->SetIndexBuffer( ( (CD3D1XIndexBuffer*)entryData->header.indexBuffer )->getBuffer() );
    g_pStateMgr->SetPrimitiveTopology( CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)entryData->header.primType ) );

    // Set apropriate shaders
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




    // Render each material in model
    // A zero material alpha draws here and is skipped by the building and default pipelines. A vehicle mesh carries alpha
    // through its own paint and vertex channels, so this is 1 contribution, and the alpha list below refuses it explicitly.
    for ( size_t i = 0; i < static_cast<size_t>( entryData->header.numMeshes ); i++ )
    {
        RwUInt8 bAlphaEnable = 0;
        auto& mesh = GetModelsData( entryData )[i];
        bAlphaEnable = 0;
        // Setup material properties
        if ( m_uiDeferredStage != 2 )
        {
            RwRGBA paintColor;
            paintColor.red = mesh.material->color.red;
            paintColor.green = mesh.material->color.green;
            paintColor.blue = mesh.material->color.blue;
            paintColor.alpha = mesh.material->color.alpha;
            UINT colorHEX = ( *(UINT*)&paintColor ) & 0xFFFFFF;

            if ( colorHEX < 0xAF00FF )
            {
                if ( colorHEX < 0xFF3C || colorHEX == 0xFFB9 || colorHEX == 0xFF3C )
                {
                    paintColor.blue = 0;
                    paintColor.green = 0;
                    paintColor.red = 0;
                }
            }
            if ( colorHEX == 0xC8FF00 || colorHEX == 0xFF00FF || colorHEX == 0xFFFF00 || colorHEX == 0xAF00FF )
            {
                paintColor.blue = 0;
                paintColor.green = 0;
                paintColor.red = 0;
            }

            float fShininess = 1.0f - RpMaterialGetFxEnvShininess( mesh.material );
            float fSpec = CCustomCarEnvMapPipeline__GetFxSpecSpecularity( mesh.material );

            if ( mesh.material->surfaceProps.ambient > 1.0 )
                g_pRenderBuffersMgr->UpdateMaterialEmmissiveColor( paintColor );
            else
                g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( paintColor );
            g_pRenderBuffersMgr->UpdateMaterialSpecularInt( fSpec );
            g_pRenderBuffersMgr->UpdateMaterialGlossiness( fShininess );
        }
        bAlphaEnable |= mesh.material->color.alpha != 255 || mesh.vertexAlpha;
        g_pRenderBuffersMgr->UpdateHasSpecTex( 0 );
        // Setup texture
        if ( mesh.material->texture && mesh.material->texture->raster != nullptr )
            g_pRwCustomEngine->SetTexture( mesh.material->texture, 0 );
        else
            g_pRwCustomEngine->SetTexture( nullptr, 0 );

        // Setup alpha blending
        if ( m_uiDeferredStage != 1 && m_uiDeferredStage != 2 )
            g_pStateMgr->SetAlphaBlendEnable( bAlphaEnable > 0 );
        else
        {
            g_pStateMgr->SetAlphaBlendEnable( FALSE );
            if ( bAlphaEnable > 0 && mesh.material->color.alpha != 0 )// If mesh has alpha chanel and it's not hiden than we need to add it to alpha render list  
            {
                const MtaAlphaEntityInfo entityInfo = CMtaShaderBridge::Instance().CaptureCurrentEntity();
                m_aAlphaMeshList.Push( { entryData, frameLtm.Get(), (int)i,
                                         0, atomic, entityInfo.pClientEntity, entityInfo.usModelId, entityInfo.iTypeMask } );
                continue;
            }
        }
        bool mtaBaseOverride = false;
        if ( ( m_uiDeferredStage == 0 || m_uiDeferredStage == 1 ) && dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
        {
            RwRaster* meshRaster = ( mesh.material->texture && mesh.material->texture->raster != nullptr )
                                   ? mesh.material->texture->raster : nullptr;
            if ( const auto* pMtaLayers = CMtaShaderBridge::Instance().ResolveAppliedShader( meshRaster ) )
            {
                CMtaShaderBridge::Instance().QueueIndexedMeshDraw(
                    meshRaster, pMtaLayers, EMtaVertexFormat::Simple,
                    ( (CD3D1XBuffer*)entryData->header.vertexStream[0].vertexBuffer )->getBuffer(),
                    stride, offset,
                    ( (CD3D1XIndexBuffer*)entryData->header.indexBuffer )->getBuffer(),
                    CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)entryData->header.primType ),
                    mesh.numIndex, mesh.startIndex, mesh.minVert,
                    frameLtm.Get(), MtaDiffuseFromMaterial( mesh.material->color ), nullptr, &mtaBaseOverride,
                    nullptr, MtaPerf::CapturePipeline::CarFX );
            }
        }
        // Suppressing the native draw is only correct in the forward stage, where it and the post-tonemap replay both
        // reach the camera framebuffer and the later one would double a surface the first already laid down. The
        // geometry pass writes the G-buffer instead, so its native draw has to run or the deferred inputs miss the mesh.
        if ( mtaBaseOverride && m_uiDeferredStage == 0 )
            continue;
        // Draw mesh
        g_pRenderBuffersMgr->FlushMaterialBuffer();
        g_pStateMgr->FlushStates();
        if ( mesh.numIndex == 0 )
            g_pDebug->printError( "CustomCarFXPipeline: mesh carries no indices" );
        GET_D3D_RENDERER->DrawIndexed( mesh.numIndex, mesh.startIndex, mesh.minVert );
    }
    if ( m_uiDeferredStage == 3 || m_uiDeferredStage == 4 )
        m_pVoxelGS->ReSet();
}
