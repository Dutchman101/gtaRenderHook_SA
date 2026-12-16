// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "D3D1XSkinPipeline.h"
#include "D3DRenderer.h"
#include "D3D1XShader.h"
#include "D3D1XEnumParser.h"
#include "CDebug.h"
#include "RwRenderEngine.h"
#include "D3D1XStateManager.h"
#include "DeferredRenderer.h"
#include "RwD3D1XEngine.h"
#include "D3D1XVertexDeclarationManager.h"
#include "D3D1XVertexBufferManager.h"
#include "D3D1XIndexBuffer.h"
#include "PBSMaterial.h"
#include "D3D1XRenderBuffersManager.h"
#include "mta/shader/MtaShaderBridge.h"
#include <game_sa\CScene.h>

CD3D1XSkinPipeline::CD3D1XSkinPipeline() :
#ifndef DebuggingShaders
    CDeferredPipeline( "RwSkin", false )
#else
    CDeferredPipeline( L"RwSkin" )
#endif // !DebuggingShaders
{
    std::vector<D3D11_INPUT_ELEMENT_DESC> layout =
    {
        { "POSITION",	0, DXGI_FORMAT_R32G32B32_FLOAT,		0, 0,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "NORMAL",		0, DXGI_FORMAT_R32G32B32_FLOAT,		0, 12,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",	0, DXGI_FORMAT_R32G32_FLOAT,		0, 24,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",		0, DXGI_FORMAT_R8G8B8A8_UNORM,		0, 32,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "WEIGHTS",	0, DXGI_FORMAT_R32G32B32A32_FLOAT,	0, 36,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "BONES",		0, DXGI_FORMAT_R8G8B8A8_UINT,		0, 52,	D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    m_pVertexDeclaration = new CD3D1XVertexDeclaration( layout, sizeof( SimpleVertexSkin ), m_pVS );
    m_pSkinningDataBuffer = new CD3D1XConstantBuffer<PerSkinMatrixBuffer>();
    m_pSkinningDataBuffer->SetDebugName( "SkinningCB" );
}


CD3D1XSkinPipeline::~CD3D1XSkinPipeline()
{
    delete m_pSkinningDataBuffer;
    delete m_pVertexDeclaration;
}

bool CD3D1XSkinPipeline::Instance( void *object, RxD3D9ResEntryHeader *resEntryHeader, RwBool reinstance )
{
    RpAtomic* atomic = (RpAtomic*)object;
    RpGeometry* geom = atomic->geometry;
    RpHAnimHierarchy* atomicHier = AtomicGetHAnimHier( atomic );
    RpSkin* geomskin = GeometryGetSkin( geom );

    resEntryHeader->totalNumVertex = geom->numVertices;
    // for some reason cutscene crashes with kernel error if we set vertex declaration
    // A null declaration is a designed state, produced here and by RwD3D1XEngine's instance paths; Render guards vertexStream[0].vertexBuffer, not this.
    resEntryHeader->vertexDeclaration = nullptr;//m_pVertexDeclaration->getInputLayout();

    SimpleVertexSkin* vertexData = new SimpleVertexSkin[resEntryHeader->totalNumVertex];

    RwUInt8	indexRemap[252];
    memset( indexRemap, 0, sizeof( indexRemap ) );

    // TODO: rewrite rle bone remapping
    if ( geomskin->meshBoneRLECount > 0 )
    {
        g_pDebug->printMsg( "D3D1XSkinPipeline: skin data has run length encoding bones", 2 );
    }
    else
    {
        if ( atomicHier->numNodes > 0 )
        {
            for ( RwUInt8 i = 0; i < static_cast<RwUInt8>( atomicHier->numNodes ); i++ )
                indexRemap[i] = i;
        }
        else
        {
            g_pDebug->printMsg( "D3D1XSkinPipeline: skin data has zero bone indices", 2 );
        }
    }

    bool	hasNormals = geom->morphTarget[0].normals != nullptr,
        hasTexCoords = geom->texCoords[0] != nullptr,
        hasColors = geom->preLitLum&&geom->flags&rpGEOMETRYPRELIT;
    // copy vertex data to data structure that represents vertex in shader
    for ( RwUInt32 i = 0; i < resEntryHeader->totalNumVertex; i++ )
    {
        vertexData[i].pos = geom->morphTarget[0].verts[i];
        vertexData[i].normal = hasNormals ? geom->morphTarget[0].normals[i] : RwV3d{ 1, 1, 1 };
        vertexData[i].uv = hasTexCoords ? geom->texCoords[0][i] : RwTexCoords{ 0, 0 };
        vertexData[i].color = hasColors ? geom->preLitLum[i] : RwRGBA{ 255, 255, 255, 255 };
        vertexData[i].weights = geomskin->vertexBoneWeights[i];

        RwUInt8* indicesToRemap = (RwUInt8*)&geomskin->vertexBoneIndices[i];
        RwUInt8* remapedIndices = (RwUInt8*)&vertexData[i].indices;
        remapedIndices[0] = indexRemap[indicesToRemap[0]];
        remapedIndices[1] = indexRemap[indicesToRemap[1]];
        remapedIndices[2] = indexRemap[indicesToRemap[2]];
        remapedIndices[3] = indexRemap[indicesToRemap[3]];
    }
    // if mesh doesn't have normals generate them on the fly
    if ( geom->morphTarget[0].normals == nullptr )
        GenerateNormals( vertexData, resEntryHeader->totalNumVertex, geom->triangles, geom->numTriangles );

    D3D11_SUBRESOURCE_DATA InitData;
    InitData.SysMemPitch = 0;
    InitData.SysMemSlicePitch = 0;
    InitData.pSysMem = vertexData;

    auto buffer = new CD3D1XVertexBuffer( sizeof( SimpleVertexSkin ) * resEntryHeader->totalNumVertex, &InitData );
    resEntryHeader->vertexStream[0].vertexBuffer = buffer;
    CD3D1XVertexBufferManager::AddNew( buffer );

    delete[] vertexData;

    return true;
}

void CD3D1XSkinPipeline::Render( RwResEntry * repEntry, void * object, RwUInt8 type, RwUInt32 flags )
{
    // TODO: replace this ugly hardcoded stuff with something nice, e.g. dont render skinned objects in these stages
    // Refused in the voxel stage (3) and the present stage (5), drawn in stage 4. No voxel program pair here or in the default pipeline.
    if ( m_uiDeferredStage == 3 || m_uiDeferredStage == 5 )
        return;
    RpAtomic* atomic = (RpAtomic*)object;
    CLazyAtomicFrameLtm frameLtm( object );

    RxInstanceData* entryData = (RxInstanceData*)repEntry;
    if ( entryData->header.totalNumIndex == 0 )
    {
        // Dropped, not empty: nothing draws and only this line says so.
        g_pDebug->printError( "D3D1XSkinPipeline: instance data carries no indices" );
        return;
    }
    if ( !entryData->header.indexBuffer )
    {
        // Separate from the count above: the two fields are independent, and the bind below calls through the pointer.
        g_pDebug->printError( "D3D1XSkinPipeline: empty index buffer found" );
        return;
    }
    if ( !entryData->header.vertexStream[0].vertexBuffer )
    {
        g_pDebug->printError( "D3D1XSkinPipeline: empty vertex buffer found" );
        return;
    }
    // initialize mesh states
    g_pStateMgr->SetInputLayout( m_pVertexDeclaration->getInputLayout() );
    g_pStateMgr->SetVertexBuffer( ( (CD3D1XBuffer*)entryData->header.vertexStream[0].vertexBuffer )->getBuffer(), sizeof( SimpleVertexSkin ), 0 );
    g_pStateMgr->SetIndexBuffer( ( (CD3D1XIndexBuffer*)entryData->header.indexBuffer )->getBuffer() );
    g_pStateMgr->SetPrimitiveTopology( CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)entryData->header.primType ) );
    m_pVS->Set();
    // TODO: replace checks with different pipelines or pipeline variants or something like that
    if ( m_uiDeferredStage == 1 && m_pDeferredPS && m_pDeferredPS->IsValid() )
        m_pDeferredPS->Set();
    else if ( m_uiDeferredStage == 2 )
        m_pShadowPS->Set();
    else
        m_pPS->Set();

    // update skin bone matrices
    RpSkin* geomSkin;
    geomSkin = GeometryGetSkin( atomic->geometry );
    RpHAnimHierarchy* hier = AtomicGetHAnimHier( atomic );
    _rwD3D9VSSetActiveWorldMatrix( RwFrameGetLTM( (RwFrame*)atomic->object.object.parent ) );
    rpD3D9SkinVertexShaderMatrixUpdate( (RwMatrix*)&RpSkinGlobals.alignedMatrixCache[0], atomic, geomSkin );
    memcpy( &m_pSkinningDataBuffer->data.mSkinToWorldMatrices, &RpSkinGlobals.alignedMatrixCache[0], sizeof( m_pSkinningDataBuffer->data.mSkinToWorldMatrices ) );

    // last frame's pose of this atomic, for the limbs' own motion; none for an atomic not drawn last frame
    const unsigned int frame   = g_pRenderBuffersMgr->GetFrame();
    auto &             history = m_boneHistory[atomic];
    if ( history.frame != frame )
    {
        if ( history.frame + 1 == frame )
            memcpy( history.previous, history.current, sizeof( history.previous ) );
        else
            memcpy( history.previous, m_pSkinningDataBuffer->data.mSkinToWorldMatrices, sizeof( history.previous ) );
        memcpy( history.current, m_pSkinningDataBuffer->data.mSkinToWorldMatrices, sizeof( history.current ) );
        history.frame = frame;
        static unsigned int s_lastCleanupFrame = 0;
        if ( s_lastCleanupFrame != frame && ( s_lastCleanupFrame = frame ) != 0 )
        {
            for ( auto it = m_boneHistory.begin(); it != m_boneHistory.end(); )
                it = frame - it->second.frame > 1 ? m_boneHistory.erase( it ) : std::next( it );
        }
    }
    memcpy( m_pSkinningDataBuffer->data.mSkinToWorldMatricesPrev, history.previous,
            sizeof( m_pSkinningDataBuffer->data.mSkinToWorldMatricesPrev ) );
    m_pSkinningDataBuffer->Update();

    g_pStateMgr->SetConstantBufferVS( m_pSkinningDataBuffer, 3 );

    // The shadow stage substitutes m_pShadowPS for the forward and deferred shaders, and RwSkin's ShadowPS body is
    // empty, so nothing in that stage reads the per-material constants written below. Leaving them alone for the stage
    // avoids four constant-buffer comparisons per drawn mesh without changing what the shadow pass sees.
    const bool bUpdatesMaterial = m_uiDeferredStage != 2;
    // The blend state is set per mesh below, so the caller's value is saved and restored the way the two building
    // pipelines do it rather than being left at whatever the last mesh needed.
    const BOOL oldBlendState = g_pStateMgr->GetAlphaBlendEnable();

    // iterate over materials and draw them

    RxD3D9InstanceData* model;
    RpMaterial* material;
    for ( size_t i = 0; i < static_cast<size_t>( entryData->header.numMeshes ); i++ )
    {
        RwUInt8 alphaBlend;
        model = &GetModelsData( entryData )[i];
        material = model->material;
        alphaBlend = material->color.alpha != 255 || model->vertexAlpha;
        bool bHasSpecTex = false;
        // set texture
        if ( material->texture && material->texture->raster )
        {
            alphaBlend |= GetD3D1XRaster( material->texture->raster )->alpha;
            g_pRwCustomEngine->SetTexture( material->texture, 0 );
            if ( bUpdatesMaterial )
            {
                g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( material->color );
                auto glossiness = 0.1f;
                auto intensity = 0.2f;
                g_pRenderBuffersMgr->UpdateMaterialGlossiness( glossiness );
                g_pRenderBuffersMgr->UpdateMaterialSpecularInt( intensity );
            }

            // set physically based shading material params
            // TODO: add a method for material initialization
            CPBSMaterial* mat = ( m_uiDeferredStage != 2 ) ? CPBSMaterialMgr::FindMaterial( material->texture->name ) : nullptr;
            if ( mat != nullptr && mat->m_tSpecRoughness != nullptr && mat->m_tSpecRoughness->raster != nullptr )
            {
                g_pStateMgr->SetRaster( mat->m_tSpecRoughness->raster, 1 );

                g_pRenderBuffersMgr->UpdateHasSpecTex( 1 );
                bHasSpecTex = true;
            }
            else
                (void)0;
        }
        else
        {
            g_pRwCustomEngine->SetTexture( nullptr, 0 );
            if ( bUpdatesMaterial )
            {
                g_pRenderBuffersMgr->UpdateMaterialDiffuseColor( material->color );
                g_pRenderBuffersMgr->UpdateMaterialGlossiness( 0.1f );
                g_pRenderBuffersMgr->UpdateMaterialSpecularInt( 0.2f );
            }
        }
        // set alpha blending
        g_pStateMgr->SetAlphaBlendEnable( m_uiDeferredStage == 1 ? FALSE : alphaBlend > 0 );

        bool mtaBaseOverride = false;
        if ( ( m_uiDeferredStage == 0 || m_uiDeferredStage == 1 ) && dgGGlobals != nullptr && dgGGlobals == Scene.m_pRwCamera )
        {
            RwRaster* meshRaster = ( material->texture && material->texture->raster != nullptr )
                                   ? material->texture->raster : nullptr;
            if ( const auto* pMtaLayers = CMtaShaderBridge::Instance().ResolveAppliedShader( meshRaster ) )
            {
                CMtaShaderBridge::Instance().QueueIndexedMeshDraw(
                    meshRaster, pMtaLayers, EMtaVertexFormat::Skin,
                    ( (CD3D1XBuffer*)entryData->header.vertexStream[0].vertexBuffer )->getBuffer(),
                    sizeof( SimpleVertexSkin ), 0,
                    ( (CD3D1XIndexBuffer*)entryData->header.indexBuffer )->getBuffer(),
                    CD3D1XEnumParser::ConvertPrimTopology( (RwPrimitiveType)entryData->header.primType ),
                    model->numIndex, model->startIndex, model->minVert,
                    frameLtm.Get(), material->color, m_pSkinningDataBuffer->data.mSkinToWorldMatrices, &mtaBaseOverride,
                    nullptr, MtaPerf::CapturePipeline::Skin );
            }
        }
        // Suppressing the native draw is only correct in the forward stage, where it and the post-tonemap replay both
        // reach the camera framebuffer and the later one would double a surface the first already laid down. The
        // geometry pass writes the G-buffer instead, so its native draw has to run or the deferred inputs miss the mesh.
        if ( !( mtaBaseOverride && m_uiDeferredStage == 0 ) )
        {
            // flush and draw
            g_pRenderBuffersMgr->FlushMaterialBuffer();
            g_pStateMgr->FlushStates();
            if ( model->numIndex == 0 )
                g_pDebug->printError( "D3D1XSkinPipeline: mesh carries no indices" );
            GET_D3D_RENDERER->DrawIndexed( model->numIndex, model->startIndex, model->minVert );
        }
        if ( bHasSpecTex )
            g_pRenderBuffersMgr->UpdateHasSpecTex( 0 );
        if ( bHasSpecTex )
            g_pStateMgr->SetRaster( nullptr, 1 );
    }
    g_pStateMgr->SetAlphaBlendEnable( oldBlendState );
}

void CD3D1XSkinPipeline::GenerateNormals( SimpleVertexSkin * verticles, unsigned int vertexCount, RpTriangle* triangles, unsigned int triangleCount )
{
    // generate normal for each triangle and vertex in mesh
    for ( RwUInt32 i = 0; i < triangleCount; i++ )
    {
        auto triangle = triangles[i];
        auto iA = triangle.vertIndex[0], iB = triangle.vertIndex[1], iC = triangle.vertIndex[2];
        // The indices come straight out of the model, so one at or past vertexCount would read and then write
        // this triangle's normal past the end of the vertex array. Skipping it leaves those vertices as they were.
        if ( static_cast<unsigned int>( iA ) >= vertexCount ||
             static_cast<unsigned int>( iB ) >= vertexCount ||
             static_cast<unsigned int>( iC ) >= vertexCount )
            continue;
        auto vA = verticles[iA],
            vB = verticles[iB],
            vC = verticles[iC];
        // tangent vector
        RwV3d tangent = {
            vB.pos.x - vA.pos.x,
            vB.pos.y - vA.pos.y,
            vB.pos.z - vA.pos.z
        };
        // bitangent vector
        RwV3d bitangent = {
            vA.pos.x - vC.pos.x,
            vA.pos.y - vC.pos.y,
            vA.pos.z - vC.pos.z
        };
        // normal vector as cross product of (tangent X bitangent)
        RwV3d normal = {
            tangent.y*bitangent.z - tangent.z*bitangent.y,
            tangent.z*bitangent.x - tangent.x*bitangent.z,
            tangent.x*bitangent.y - tangent.y*bitangent.x
        };
        // increase normals of each vertex in triangle 
        verticles[iA].normal = {
            verticles[iA].normal.x + normal.x,
            verticles[iA].normal.y + normal.y,
            verticles[iA].normal.z + normal.z
        };
        verticles[iB].normal = {
            verticles[iB].normal.x + normal.x,
            verticles[iB].normal.y + normal.y,
            verticles[iB].normal.z + normal.z
        };
        verticles[iC].normal = {
            verticles[iC].normal.x + normal.x,
            verticles[iC].normal.y + normal.y,
            verticles[iC].normal.z + normal.z
        };
    }
    // normalize normals
    for ( RwUInt32 i = 0; i < vertexCount; i++ )
    {
        RwReal length = sqrt( verticles[i].normal.x*verticles[i].normal.x + verticles[i].normal.y*verticles[i].normal.y + verticles[i].normal.z*verticles[i].normal.z );
        // Opposed windings cancel to a zero length, which this guard must skip. The skin shader reads the normal
        // unnormalised, so the zero stays defined instead of dividing to a NaN.
        if ( length > 0.001f )
            verticles[i].normal = { verticles[i].normal.x / length, verticles[i].normal.y / length, verticles[i].normal.z / length };
    }
}
