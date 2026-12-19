// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"
#include "../profiling/MtaPerfReport.h"

extern UINT m_uiDeferredStage;

namespace
{
    class ShaderBridgeRecordSink final : public MtaPerf::RecordSink
    {
    public:
        bool CanRecord() const noexcept override
        {
            return g_pDebug != nullptr;
        }

        bool Write( const std::string& line ) noexcept override
        {
            return MtaShaderBridgeDebugRecord( line.c_str() );
        }
    };

    ShaderBridgeRecordSink g_shaderBridgeRecordSink;
}

// CMtaShaderBridge Public API
CMtaShaderBridge& CMtaShaderBridge::Instance()
{
    static CMtaShaderBridge s_instance;
    return s_instance;
}

// The shader distance limit is measured from the camera, so a draw needs a real world position. A static world mesh
// arrives pre-transformed with an identity world matrix, whose translation is the map origin for every such mesh, so
// the atomic's own bounding centre is the only position that tells one static mesh from another.
const RwV3d* CMtaShaderBridge::MeshWorldCentre( void* pAtomic, const RwMatrix* pWorldMatrix, RwV3d& outCentre )
{
    const RpAtomic* pRwAtomic = static_cast<const RpAtomic*>( pAtomic );
    // The count is what the read below is bounded by, so a geometry whose pointer is set while its count is zero is
    // declined here rather than read through.
    if ( pRwAtomic == nullptr || pRwAtomic->geometry == nullptr || pRwAtomic->geometry->morphTarget == nullptr ||
         pRwAtomic->geometry->numMorphTargets == 0 )
        return nullptr;

    const RwV3d& localCentre = pRwAtomic->geometry->morphTarget[0].boundingSphere.center;

    if ( pWorldMatrix == nullptr )
    {
        outCentre = localCentre;
        return &outCentre;
    }

    outCentre.x = localCentre.x * pWorldMatrix->right.x + localCentre.y * pWorldMatrix->up.x +
                  localCentre.z * pWorldMatrix->at.x + pWorldMatrix->pos.x;
    outCentre.y = localCentre.x * pWorldMatrix->right.y + localCentre.y * pWorldMatrix->up.y +
                  localCentre.z * pWorldMatrix->at.y + pWorldMatrix->pos.y;
    outCentre.z = localCentre.x * pWorldMatrix->right.z + localCentre.y * pWorldMatrix->up.z +
                  localCentre.z * pWorldMatrix->at.z + pWorldMatrix->pos.z;
    return &outCentre;
}

CMtaShaderBridge::~CMtaShaderBridge()
{
    Shutdown();
}

void CMtaShaderBridge::Initialize( ID3D11Device* pDevice, ID3D11DeviceContext* pContext )
{
    if ( m_pImpl == nullptr )
        m_pImpl = new Impl();
    if ( m_pImpl->device == pDevice && m_pImpl->context == pContext )
        return;

    m_pImpl->ReleaseAll();
    // A re-initialized bridge starts a new frame timeline, so the first frame must not measure the absent gap.
    MtaPerf::ResetFrameInterval();
    m_pImpl->device = pDevice;
    m_pImpl->context = pContext;
    if ( m_pImpl->device ) m_pImpl->device->AddRef();
    if ( m_pImpl->context ) m_pImpl->context->AddRef();
}

void CMtaShaderBridge::Shutdown()
{
    if ( m_pImpl != nullptr )
    {
        m_pImpl->ReleaseAll();
        delete m_pImpl;
        m_pImpl = nullptr;
    }
}

void CMtaShaderBridge::OnD3D9Reset()
{
    if ( m_pImpl != nullptr )
    {
        // The declaration dies with the device, and the proxy pointer survives the reset, so the cached one is dropped
        // here rather than handed back for the device that replaced it.
        m_pImpl->ReleaseNormalDeclaration();
        m_pImpl->ClearQueuedDraws();
        m_pImpl->ReleaseD3D9OwnedObjects();
    }
}

void CMtaShaderBridge::InvalidateCaptureState()
{
    if ( m_pImpl != nullptr )
        m_pImpl->InvalidateFoundState();
}

void CMtaShaderBridge::BeginFrame()
{
    if ( m_pImpl == nullptr )
        return;

    MtaPerf::NoteFrameInterval();
    MtaPerf::OnFrameBoundary( g_shaderBridgeRecordSink );

    m_pImpl->ClearQueuedDraws();
    MtaPerf::NoteInvalidation( MtaPerf::InvalidationSite::BeginFrame );
    m_pImpl->InvalidateFoundState();
    ++m_pImpl->frameCounter;
    ++g_validationEpoch;
    m_pImpl->itemChainCache.clear();

    // Sampled on a frame interval: the span caches hold nothing during their first frames, so an early record would report the fill cost.
    constexpr unsigned int kProofReportIntervalFrames = 600;
    if ( m_pImpl->frameCounter % kProofReportIntervalFrames == 0 )
    {
        if ( g_pDebug != nullptr )
        {
            bool recorded = false;
            try
            {
                std::ostringstream text;
                text << "MTA span proofs: taken=" << g_spanProofsTaken << " reused=" << g_spanProofsReused
                     << " frames=" << kProofReportIntervalFrames;
                recorded = MtaShaderBridgeDebugRecord( text.str().c_str() );
            }
            catch ( ... )
            {
                recorded = false;
            }
            if ( recorded )
            {
                g_spanProofsTaken = 0;
                g_spanProofsReused = 0;
            }
        }
    }

    // Same interval as span proofs; clear totals only if the report landed.
    if ( m_pImpl->frameCounter % kProofReportIntervalFrames == 0 )
    {
        if ( g_pDebug != nullptr &&
             ( g_bridgeCost.captures != 0 || g_bridgeCost.mirrorUploads != 0 || g_bridgeCost.replayedDraws != 0 ||
               g_bridgeCost.baselineWriteRefusals != 0 || g_bridgeCost.baselineRestoreRefusals != 0 ) )
        {
            // Built inside a guard: this runs on the frame path and a report is never worth an escaping failure.
            bool recorded = false;
            try
            {
                std::ostringstream text;
                text << "MTA cost over " << kProofReportIntervalFrames << " frames: captures=" << g_bridgeCost.captures
                     << " baselineWrites=" << g_bridgeCost.baselineWrites
                     << " baselineRestores=" << g_bridgeCost.baselineRestores
                     // Refusals are counted separately; matching write/restore counts dont prove either write landed.
                     << " baselineImbalance="
                     << ( g_bridgeCost.baselineWrites >= g_bridgeCost.baselineRestores
                              ? g_bridgeCost.baselineWrites - g_bridgeCost.baselineRestores
                              : g_bridgeCost.baselineRestores - g_bridgeCost.baselineWrites )
                     << " baselineWriteRefusals=" << g_bridgeCost.baselineWriteRefusals
                     << " baselineRestoreRefusals=" << g_bridgeCost.baselineRestoreRefusals
                     << " replayedDraws=" << g_bridgeCost.replayedDraws
                     << " mirrorUploads=" << g_bridgeCost.mirrorUploads
                     << " mirrorBytes=" << g_bridgeCost.mirrorBytes << " mirrorMs=" << g_bridgeCost.mirrorMs;
                recorded = MtaShaderBridgeDebugRecord( text.str().c_str() );
            }
            catch ( ... )
            {
                recorded = false;
            }
            if ( recorded )
                g_bridgeCost = SBridgeCost{};
        }
        else if ( g_pDebug != nullptr )
        {
            g_bridgeCost = SBridgeCost{};
        }
    }

    // Drop mirrors unserved for a while. The window is a duration in ms so it measures the same at any frame rate.
    if ( m_pImpl->frameCounter % kPruneIntervalFrames != 0 )
        return;

    const ULONGLONG nowMs = GetTickCount64();
    size_t prunedThisFrame = 0;
    for ( auto it = m_pImpl->texCache.begin(); it != m_pImpl->texCache.end() && prunedThisFrame < kMaxPrunedPerFrame; )
    {
        if ( nowMs - it->second.lastUsedMs > kTextureIdleMs )
        {
            ++prunedThisFrame;
            ReleaseCom( it->second.srv11Srgb );
            ReleaseCom( it->second.srv11 );
            ReleaseCom( it->second.tex11 );
            ReleaseCom( it->second.sysSurf9 );
            ReleaseCom( it->second.srcSurf9 );
            ReleaseCom( it->second.shared9Surf );
            m_pImpl->ForgetLastMirrorEntry( it->first );
            // The entry's reference on its own key, given back at the same point the entry is dropped.
            it->first->Release();
            it = m_pImpl->texCache.erase( it );
        }
        else
        {
            ++it;
        }
    }
}

MtaAlphaEntityInfo CMtaShaderBridge::CaptureCurrentEntity() const
{
    MtaAlphaEntityInfo info{};
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() )
        return info;
    void* pRW = bridge->GetRenderWare();
    // Only the fields this call reads are proved, shared by every mesh. The method table isnt part of it - this never calls through it.
    if ( !IsObjectSpanReadable( pRW, kRwOffTypeMask + sizeof( int ), g_validationEpoch,
                                MtaPerf::ReadabilitySite::EntityContext ) )
        return info;

    const uintptr_t base = reinterpret_cast<uintptr_t>( pRW );
    info.pClientEntity = *reinterpret_cast<void* const*>( base + kRwOffClientEntity );
    info.usModelId     = *reinterpret_cast<const unsigned short*>( base + kRwOffModelId );
    info.iTypeMask     = *reinterpret_cast<const int*>( base + kRwOffTypeMask );
    return info;
}

CMtaShaderBridge::ScopedEntityContext::ScopedEntityContext( const MtaAlphaEntityInfo& info )
{
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() )
        return;
    void* pRW = bridge->GetRenderWare();
    // Remembered so the hand-back targets the object this context was installed on: a later draw has already moved the bridge's pointer.
    m_pTarget = pRW;
    // The span is the one the context capture reads, not just the one the vtable pointer needs: a constructor that
    // marked itself active after reading only the vtable pointer would claim a previous context it had never read, and
    // the destructor would then write that unread context back over the real one.
    const uintptr_t* rwVtbl = ReadMethodTable( pRW, kRwOffTypeMask + sizeof( int ), kRwSlotSetClientEntity,
                                               g_validationEpoch, MtaPerf::ReadabilitySite::EntityContext );
    if ( rwVtbl == nullptr )
        return;
    const uintptr_t setEntity = rwVtbl[kRwSlotSetClientEntity];
    if ( setEntity == 0u || !IsMtaExecutableAddress( setEntity ) )
        return;

    const uintptr_t rwBase = reinterpret_cast<uintptr_t>( pRW );
    m_prev.pClientEntity = *reinterpret_cast<void* const*>( rwBase + kRwOffClientEntity );
    m_prev.usModelId     = *reinterpret_cast<const unsigned short*>( rwBase + kRwOffModelId );
    m_prev.iTypeMask     = *reinterpret_cast<const int*>( rwBase + kRwOffTypeMask );
    using TSetEntityFn = void ( __thiscall * )( void*, void*, unsigned short, int );
    reinterpret_cast<TSetEntityFn>( setEntity )( pRW, info.pClientEntity, info.usModelId, info.iTypeMask );
    m_bActive = true;
}

CMtaShaderBridge::ScopedEntityContext::~ScopedEntityContext()
{
    if ( !m_bActive )
        return;
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    void* pRW = m_pTarget;
    // The context is installed and this destructor wont remove it, so this is reported like the unreadable case below.
    if ( bridge == nullptr || !bridge->IsActive() )
    {
        if ( CMtaShaderBridge::Instance().m_pImpl != nullptr )
            CMtaShaderBridge::Instance().m_pImpl->ReportReplayIssue(
                ReplayIssueEntityContextRestore,
                "the bridge became inactive before the previous entity context could be handed back" );
        return;
    }
    // Proved again rather than from the frame cache: this is the last point where an object that went away can be noticed.
    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pRW ), sizeof( void* ),
                         MtaPerf::ReadabilitySite::EntityContext ) )
    {
        // The capture could reach this object and the restore cannot, so the replayed draw's entity stays installed
        // for whatever runs next. That is a content-visible outcome and is reported rather than left to be discovered.
        if ( CMtaShaderBridge::Instance().m_pImpl != nullptr )
            CMtaShaderBridge::Instance().m_pImpl->ReportReplayIssue(
                ReplayIssueEntityContextRestore,
                "the renderware object became unreadable before the previous entity context could be handed back" );
        return;
    }

    const uintptr_t* rwVtbl = *reinterpret_cast<const uintptr_t* const*>( pRW );
    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( rwVtbl ), ( kRwSlotSetClientEntity + 1 ) * sizeof( void* ),
                         MtaPerf::ReadabilitySite::EntityContext ) )
    {
        if ( CMtaShaderBridge::Instance().m_pImpl != nullptr )
            CMtaShaderBridge::Instance().m_pImpl->ReportReplayIssue(
                ReplayIssueEntityContextRestore,
                "the renderware method table became unreadable before the previous entity context could be handed back" );
        return;
    }

    const uintptr_t setEntity = rwVtbl[kRwSlotSetClientEntity];
    if ( setEntity == 0u || !IsMtaExecutableAddress( setEntity ) )
    {
        if ( CMtaShaderBridge::Instance().m_pImpl != nullptr )
            CMtaShaderBridge::Instance().m_pImpl->ReportReplayIssue(
                ReplayIssueEntityContextRestore,
                "the renderware SetClientEntity slot is not an executable code address, so the previous entity context could not be handed back" );
        return;
    }
    using TSetEntityFn = void ( __thiscall * )( void*, void*, unsigned short, int );
    reinterpret_cast<TSetEntityFn>( setEntity )( pRW, m_prev.pClientEntity, m_prev.usModelId, m_prev.iTypeMask );
}

const MtaShaderItemLayersView* CMtaShaderBridge::ResolveAppliedShader( RwRaster* pRaster )
{
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() || pRaster == nullptr )
        return nullptr;

    void* pRIM = bridge->GetRenderItemManager();
    // One proof of the manager and its table per frame, instead of 2 kernel queries per mesh. The span asked for starts at the pointer.
    const uintptr_t* rimVtbl =
        ReadMethodTable( pRIM, sizeof( void* ), kRimSlotGetAppliedShader, g_validationEpoch );
    if ( rimVtbl == nullptr )
        return nullptr;
    const uintptr_t getApplied = rimVtbl[kRimSlotGetAppliedShader];
    if ( getApplied == 0u || !IsMtaExecutableAddress( getApplied ) )
        return nullptr;

    IDirect3DDevice9* pDevice9 = bridge->GetD3D9Device();
    if ( pDevice9 == nullptr )
        return nullptr;

    // The lookup is keyed by the Direct3D 9 texture the draw has bound, which is the value MTA's own call site hands
    // over, so the device is asked for stage 0 instead of the raster's DX11 view.
    IDirect3DBaseTexture9* pTexture9 = nullptr;
    if ( FAILED( pDevice9->GetTexture( 0, &pTexture9 ) ) || pTexture9 == nullptr )
    {
        ReleaseCom( pTexture9 );
        return nullptr;
    }

    using TGetAppliedFn = const MtaShaderItemLayersView* ( __thiscall * )( void*, void* );
    const MtaShaderItemLayersView* layers = nullptr;

    // The match walks MTA's tables, which can still hold an entry whose texture name was cleared. A fault there draws
    // the mesh without the bridge for that frame, instead of ending the process.
    __try
    {
        layers = reinterpret_cast<TGetAppliedFn>( getApplied )( pRIM, pTexture9 );
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        layers = nullptr;
    }
    ReleaseCom( pTexture9 );

    if ( layers == nullptr )
        return nullptr;
    if ( layers->pBase == nullptr && layers->pLayerBegin == layers->pLayerEnd )
        return nullptr;
    return layers;
}

bool CMtaShaderBridge::QueueIndexedMeshDraw( RwRaster*                      pOriginalRaster,
                                             const MtaShaderItemLayersView* pLayers,
                                             EMtaVertexFormat               vertexFormat,
                                             ID3D11Buffer*                  pVertexBuffer,
                                             UINT                           vertexStride,
                                             UINT                           vertexOffset,
                                             ID3D11Buffer*                  pIndexBuffer,
                                             D3D11_PRIMITIVE_TOPOLOGY       topology,
                                             UINT                           indexCount,
                                             UINT                           startIndex,
                                             INT                            baseVertex,
                                             const RwMatrix*                pWorldMatrix,
                                             RwRGBA                         diffuseColor,
                                             const void*                    pSkinBoneMatrices64x4x3,
                                             bool*                          pOutHasBaseOverride,
                                             const RwV3d*                   pSamplePos,
                                             MtaPerf::CapturePipeline       pipeline )
{
    // True means the replay owns this draw: a base pass was captured, so the native draw would lay the same surface
    // down twice. It is set only by the base branch, so a draw whose layers were captured and whose base was not comes
    // back false and still draws natively, with the layer passes adding to it.
    if ( pOutHasBaseOverride )
        *pOutHasBaseOverride = false;
    if ( pLayers == nullptr || pVertexBuffer == nullptr || pIndexBuffer == nullptr || indexCount == 0 )
        return false;

    if ( m_pImpl == nullptr )
        Initialize( GET_D3D_DEVICE, GET_D3D_CONTEXT );
    if ( m_pImpl == nullptr )
        return false;

    if ( MtaPerf::IsEnabled() )
    {
        MtaPerf::NoteQueueStage( MtaPerf::QueueKind::IndexedMesh, m_uiDeferredStage );
        MtaPerf::SetCaptureStage( m_uiDeferredStage );
        MtaPerf::SetCapturePipeline( pipeline );
    }

    CapturedPassDraw baseGeo{};
    baseGeo.vertexFormat = vertexFormat;
    baseGeo.vb = pVertexBuffer;
    baseGeo.vbStride = vertexStride;
    baseGeo.vbOffset = vertexOffset;
    baseGeo.ib = pIndexBuffer;
    baseGeo.topology = topology;
    baseGeo.indexCount = indexCount;
    baseGeo.startIndex = startIndex;
    baseGeo.baseVertex = baseVertex;
    baseGeo.indexed = true;
    const size_t boneBase = m_pImpl->skinBoneArena.size();
    if ( vertexFormat == EMtaVertexFormat::Skin && pSkinBoneMatrices64x4x3 != nullptr )
    {
        // Copied once for every pass of this draw: the passes share the base offset, so a bone set outlives exactly them.
        m_pImpl->skinBoneArena.resize( boneBase + kSkinBoneCount );
        std::memcpy( m_pImpl->skinBoneArena.data() + boneBase, pSkinBoneMatrices64x4x3,
                     kSkinBoneCount * sizeof( RwMatrix4x3 ) );
        baseGeo.hasSkinBones = true;
        baseGeo.boneOffset = static_cast<uint32_t>( boneBase );
    }

    // False at item entry so the first capture refreshes the per-draw render state/texture snapshot; later passes of
    // the same item then reuse the snapshot the prior capture restored. Leaving it true across items would restore the
    // previous item's texture bindings when native draws changed state between items.
    m_pImpl->foundStateAuthoritativeForItem = false;
    bool anyQueued = false;
    if ( pLayers->pBase != nullptr )
    {
        if ( m_pImpl->CaptureShaderItemPasses( pLayers->pBase, false, pOriginalRaster, pWorldMatrix, diffuseColor, baseGeo, pSamplePos ) )
        {
            anyQueued = true;
            if ( pOutHasBaseOverride )
                *pOutHasBaseOverride = true;
        }
    }

    if ( pLayers->pLayerBegin != nullptr && pLayers->pLayerEnd > pLayers->pLayerBegin )
    {
        if ( IsObjectSpanReadable( pLayers->pLayerBegin,
                                   static_cast<size_t>( pLayers->pLayerEnd - pLayers->pLayerBegin ) * sizeof( void* ),
                                   g_validationEpoch, MtaPerf::ReadabilitySite::CaptureItem ) )
        {
            for ( void* const* it = pLayers->pLayerBegin; it < pLayers->pLayerEnd; ++it )
            {
                if ( *it != nullptr &&
                     m_pImpl->CaptureShaderItemPasses( *it, true, pOriginalRaster, pWorldMatrix, diffuseColor, baseGeo, pSamplePos ) )
                {
                    anyQueued = true;
                }
            }
        }
    }
    m_pImpl->foundStateAuthoritativeForItem = false;
    if ( !anyQueued )
        m_pImpl->skinBoneArena.resize( boneBase );

    return anyQueued;
}

bool CMtaShaderBridge::QueueIm3DDraw( RwRaster*                      pOriginalRaster,
                                      const MtaShaderItemLayersView* pLayers,
                                      const void*                    pVertices,
                                      UINT                           vertexCount,
                                      const void*                    pIndices,
                                      UINT                           indexCount,
                                      D3D11_PRIMITIVE_TOPOLOGY       topology,
                                      const RwMatrix*                pWorldMatrix,
                                      bool*                          pOutHasBaseOverride,
                                      MtaPerf::CapturePipeline       pipeline )
{
    // Same meaning as the indexed path: true when a base pass was captured, which is what makes the replay own the
    // draw. Layers captured without a base leave it false and the native draw still runs under them.
    if ( pOutHasBaseOverride )
        *pOutHasBaseOverride = false;
    if ( pLayers == nullptr || pVertices == nullptr || vertexCount == 0 )
        return false;

    if ( m_pImpl == nullptr )
        Initialize( GET_D3D_DEVICE, GET_D3D_CONTEXT );
    if ( m_pImpl == nullptr )
        return false;

    if ( MtaPerf::IsEnabled() )
    {
        MtaPerf::NoteQueueStage( MtaPerf::QueueKind::Immediate3D, m_uiDeferredStage );
        MtaPerf::SetCaptureStage( m_uiDeferredStage );
        MtaPerf::SetCapturePipeline( pipeline );
    }

    CapturedPassDraw baseGeo{};
    baseGeo.vertexFormat = EMtaVertexFormat::Im3D;
    baseGeo.topology = topology;
    baseGeo.vbStride = sizeof( RwIm3DVertex );
    baseGeo.vertexCount = vertexCount;
    baseGeo.indexCount = indexCount;
    baseGeo.indexed = ( pIndices != nullptr && indexCount > 0 );

    const size_t vertexBase = m_pImpl->inlineVertexArena.size();
    if ( vertexBase > 0xFFFFFFFFu ||
         static_cast<size_t>( vertexCount ) > m_pImpl->inlineVertexArena.max_size() - vertexBase )
        return false;
    size_t indexBase = 0;
    if ( baseGeo.indexed )
    {
        indexBase = m_pImpl->inlineIndexArena.size();
        if ( indexBase > 0xFFFFFFFFu ||
             static_cast<size_t>( indexCount ) > m_pImpl->inlineIndexArena.max_size() - indexBase )
            return false;
    }

    const size_t vertexOldCapacity = m_pImpl->inlineVertexArena.capacity();
    const auto* pVertexBegin = static_cast<const RwIm3DVertex*>( pVertices );
    m_pImpl->inlineVertexArena.insert( m_pImpl->inlineVertexArena.end(), pVertexBegin,
                                       pVertexBegin + vertexCount );
    size_t indexOldCapacity = 0;
    if ( baseGeo.indexed )
    {
        indexOldCapacity = m_pImpl->inlineIndexArena.capacity();
        const auto* pIndexBegin = static_cast<const uint16_t*>( pIndices );
        m_pImpl->inlineIndexArena.insert( m_pImpl->inlineIndexArena.end(), pIndexBegin,
                                          pIndexBegin + indexCount );
    }
    baseGeo.hasInlineGeometry = true;
    baseGeo.inlineVertexOffset = static_cast<uint32_t>( vertexBase );
    baseGeo.inlineIndexOffset = static_cast<uint32_t>( indexBase );

    // Count arena growths rather than per-draw copies: every pass of 1 draw shares the same copied slice.
    if ( m_pImpl->inlineVertexArena.capacity() != vertexOldCapacity )
        MtaPerf::Increment( MtaPerf::CounterMetric::Im3dGeometryAllocs );
    if ( baseGeo.indexed && m_pImpl->inlineIndexArena.capacity() != indexOldCapacity )
        MtaPerf::Increment( MtaPerf::CounterMetric::Im3dGeometryAllocs );
    MtaPerf::Add( MtaPerf::CounterMetric::Im3dGeometryBytes,
                  static_cast<std::uint64_t>( vertexCount ) * sizeof( RwIm3DVertex ) +
                      ( baseGeo.indexed ? static_cast<std::uint64_t>( indexCount ) * sizeof( uint16_t )
                                        : static_cast<std::uint64_t>( 0 ) ) );

    const RwRGBA white{ 255, 255, 255, 255 };
    m_pImpl->foundStateAuthoritativeForItem = false;
    bool anyQueued = false;
    if ( pLayers->pBase != nullptr )
    {
        if ( m_pImpl->CaptureShaderItemPasses( pLayers->pBase, false, pOriginalRaster, pWorldMatrix, white, baseGeo, nullptr ) )
        {
            anyQueued = true;
            if ( pOutHasBaseOverride )
                *pOutHasBaseOverride = true;
        }
    }
    if ( pLayers->pLayerBegin != nullptr && pLayers->pLayerEnd > pLayers->pLayerBegin )
    {
        if ( IsObjectSpanReadable( pLayers->pLayerBegin,
                                   static_cast<size_t>( pLayers->pLayerEnd - pLayers->pLayerBegin ) * sizeof( void* ),
                                   g_validationEpoch, MtaPerf::ReadabilitySite::CaptureItem ) )
        {
            for ( void* const* it = pLayers->pLayerBegin; it < pLayers->pLayerEnd; ++it )
            {
                if ( *it != nullptr &&
                     m_pImpl->CaptureShaderItemPasses( *it, true, pOriginalRaster, pWorldMatrix, white, baseGeo, nullptr ) )
                {
                    anyQueued = true;
                }
            }
        }
    }
    m_pImpl->foundStateAuthoritativeForItem = false;
    if ( !anyQueued )
    {
        m_pImpl->inlineVertexArena.resize( vertexBase );
        if ( baseGeo.indexed )
            m_pImpl->inlineIndexArena.resize( indexBase );
    }
    return anyQueued;
}
