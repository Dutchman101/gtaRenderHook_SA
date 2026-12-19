#pragma once

#include "MtaShaderBridgeInternal.h"
#include "MtaShaderBridgeReplayTypes.h"

struct CMtaShaderBridge::Impl
{
    ID3D11Device*        device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    // Offset binding lives on the 11.1 context. A null pointer selects the per-draw ring fallback and is re-derived after release.
    ID3D11DeviceContext1* context1 = nullptr;
    bool                 context1Queried = false;

    ID3D11Buffer* vsCB11[kReplayRingDepth]{};
    ID3D11Buffer* psCB11[kReplayRingDepth]{};
    ID3D11Buffer* skinCB11[kReplayRingDepth]{};
    ID3D11Buffer* im3dDynVB[kReplayRingDepth]{};
    ID3D11Buffer* im3dDynIB[kReplayRingDepth]{};
    UINT          im3dDynVBCap[kReplayRingDepth]{};
    UINT          im3dDynIBCap[kReplayRingDepth]{};
    // Advanced once per draw, so the depth bounds how many draws a slot stays unwritten for.
    size_t        replayRingCursor = 0;

    // Frame-lifetime replay constant arena: 64 KB chunks are mapped once per frame and bound with ID3D11.1
    // offset ranges. The slice tables time each queued draw's VS/PS/skin ranges to a chunk and constant offset.
    struct ReplayConstantArenaSlice
    {
        size_t chunkIndex = 0;
        UINT   firstConstant = 0;
        UINT   numConstants = 0;
        bool   available = false;
    };
    std::vector<ID3D11Buffer*> replayConstChunkPool;
    std::vector<ReplayConstantArenaSlice> replayVsSlices;
    std::vector<ReplayConstantArenaSlice> replayPsSlices;
    std::vector<ReplayConstantArenaSlice> replaySkinSlices;
    // Persistent mapping scratch avoids a per-frame heap allocation while retaining bounded peak capacity.
    std::vector<D3D11_MAPPED_SUBRESOURCE> replayMapScratch;
    bool replayGeometryArenaActive = false;

    // Persistent replay inline-geometry arenas, filled once per frame and bound with per-draw byte offsets.
    ID3D11Buffer* replayGeomVB = nullptr;
    ID3D11Buffer* replayGeomIB = nullptr;
    UINT          replayGeomVBCap = 0;
    UINT          replayGeomIBCap = 0;

    IDirect3DTexture9*     originalStage0Token9 = nullptr;
    IDirect3DBaseTexture9* realStage0Token9 = nullptr;
    IDirect3DDevice9*      cachedDevice9 = nullptr;
    // Set by CaptureShaderItemPasses' caps query. Defaults to the ceiling: a failed query leaves it, and too low truncates silently.
    UINT                   psFloatConstCount9 = kPsFloatConstBudgetMax;
    uint64_t               nextTexToken = 1;

    unsigned int frameCounter = 1;

    std::unordered_map<uint64_t, CachedVSEntry> vsCache;
    std::unordered_map<uint64_t, CachedPSEntry> psCache;
    // Shader object to the hash of bytecode read from it. Each entry holds a reference so the address cannot be recycled.
    std::unordered_map<IDirect3DVertexShader9*, uint64_t> vsBytecodeKey;
    std::unordered_map<IDirect3DPixelShader9*, uint64_t> psBytecodeKey;
    // Direct-mapped front caches for repeated (shader object, format) pairs. Entries borrow the compiled objects from
    // vsCache/psCache and are cleared wherever those maps can drop an entry or a D3D9 shader pointer can be recycled.
    static constexpr size_t kShaderFastCacheSlots = 8u;
    struct VSFastCacheEntry
    {
        IDirect3DVertexShader9* pVS9 = nullptr;
        EMtaVertexFormat        fmt = EMtaVertexFormat::Simple;
        ID3D11VertexShader*     vs = nullptr;
        ID3D11InputLayout*      il = nullptr;
        uint32_t                samplerMask = 1u;
        MtaShaderConstantUsage  constantUsage;
        bool                    valid = false;
    };
    struct PSFastCacheEntry
    {
        IDirect3DPixelShader9* pPS9 = nullptr;
        ID3D11PixelShader*     ps = nullptr;
        uint32_t               writesColorMask = 1u;
        uint32_t               samplerMask = 1u;
        MtaShaderConstantUsage constantUsage;
        bool                   valid = false;
    };
    VSFastCacheEntry vsFastCache[kShaderFastCacheSlots]{};
    PSFastCacheEntry psFastCache[kShaderFastCacheSlots]{};
    static size_t ShaderFastSlot( const void* pShader, uint32_t format ) noexcept;
    void ClearShaderFastCaches() noexcept;
    void PublishVSFast( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt, const CachedVSEntry& entry ) noexcept;
    void InvalidateVSFast( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt ) noexcept;
    void PublishPSFast( IDirect3DPixelShader9* pPS9, const CachedPSEntry& entry ) noexcept;
    void InvalidatePSFast( IDirect3DPixelShader9* pPS9 ) noexcept;
    // The 4 kernel queried proofs from item to effect object, once per layer per draw. Held for the frame; a failed chain is not.
    struct SItemChain
    {
        void*  pShaderInst = nullptr;
        void*  pEffectWrap = nullptr;
        void*  pEffectObj = nullptr;
        float  fMaxDistanceSq = 0.0f;
        const uintptr_t* pEffectVtbl = nullptr;
        unsigned int frame = 0;
    };
    std::unordered_map<const void*, SItemChain> itemChainCache;
    std::unordered_map<IDirect3DBaseTexture9*, MirroredTexEntry> texCache;
    // Direct-mapped last-bound lookup ahead of texCache. Cleared wherever the named entry is erased or the cache is cleared.
    IDirect3DBaseTexture9* lastMirrorKey = nullptr;
    MirroredTexEntry*      lastMirrorEntry = nullptr;
    // Reused row staging for alpha/luminance conversion, bounded to a single conversion buffer instead of one per entry.
    std::vector<unsigned char> mirrorScratch;
    std::unordered_map<BlendStateKey, ID3D11BlendState*, PodHasher> blendCache;
    std::unordered_map<DepthStateKey, ID3D11DepthStencilState*, PodHasher> depthCache;
    std::unordered_map<RasterStateKey, ID3D11RasterizerState*, PodHasher> rasterCache;
    std::unordered_map<SamplerStateKey, ID3D11SamplerState*, PodHasher> samplerCache;
    // Direct-mapped front caches for the resolved state objects; cleared wherever the owning maps are cleared.
    static constexpr size_t kStateFastCacheSlots = 8u;
    struct BlendFastCacheEntry
    {
        BlendStateKey      key{};
        ID3D11BlendState*  state = nullptr;
        bool               valid = false;
    };
    struct DepthFastCacheEntry
    {
        DepthStateKey             key{};
        ID3D11DepthStencilState*  state = nullptr;
        bool                      valid = false;
    };
    struct RasterFastCacheEntry
    {
        RasterStateKey          key{};
        ID3D11RasterizerState*  state = nullptr;
        bool                    valid = false;
    };
    struct SamplerFastCacheEntry
    {
        SamplerStateKey       key{};
        ID3D11SamplerState*   state = nullptr;
        bool                  valid = false;
    };
    BlendFastCacheEntry   blendFastCache[kStateFastCacheSlots]{};
    DepthFastCacheEntry   depthFastCache[kStateFastCacheSlots]{};
    RasterFastCacheEntry  rasterFastCache[kStateFastCacheSlots]{};
    SamplerFastCacheEntry samplerFastCache[kStateFastCacheSlots]{};
    void ClearStateFastCaches() noexcept;

    std::vector<CapturedPassDraw> queuedDraws;
    // Inline Im3D geometry slices for the frame, named by CapturedPassDraw offsets. Cleared with the queue; clear keeps capacity.
    std::vector<RwIm3DVertex>    inlineVertexArena;
    std::vector<uint16_t>        inlineIndexArena;
    // Bone sets for queued draws, appended at capture. Cleared with the queue: a record's boneOffset names a slot here only.
    std::vector<RwMatrix4x3>     skinBoneArena;
    // Compact per-pass constant payloads, named by byte offset/size on the record. Cleared with the queue; capacity stays.
    std::vector<unsigned char> vsConstArena;
    std::vector<unsigned char> psConstArena;

    // Caller render states and bound textures are re-read every capture because they change per draw; stage and sampler
    // state stays cached until external code or the bridge's own D3D9 pass sequence can have written the device.
    SFoundCaptureState9 cachedFoundState{};
    bool cachedFoundStateValid = false;
    void InvalidateFoundState();

    // Stands in for every slot whose capture failed, so 1 unusable texture doesnt lose the draw and its other bindings.
    ID3D11SamplerState* defaultSampler11 = nullptr;
    // A 1x1 opaque-white view bound where an untextured token stood, so fixed-function and translated shaders never sample null.
    ID3D11ShaderResourceView* whiteSRV11 = nullptr;
    bool foundStateAuthoritativeForItem = false;
    bool effectCallActive = false;

    ID3D11SamplerState* GetDefaultSamplerState();
    ID3D11ShaderResourceView* GetWhiteSRV();

    // The proxy device's target 0 extent, read once per frame rather than once per scissor-enabled draw, so the record
    // of a mismatch between the surface a rectangle was captured against and the surface it is replayed against costs
    // one description a frame instead of one per queued draw. The measurement is keyed on the frame and not on the
    // bound target, so a frame that binds a second target 0 part-way through is answered from the first one it bound.
    // Reading it again per draw would remove that window at the cost of a device call on every scissor-enabled draw.
    // That cost was not measured here, so the window stays open rather than being closed on an unmeasured trade.
    //
    // Two consumers read the number, and the window reaches them differently. The capture compares it against the
    // camera framebuffer extent and turns the scissor test off when the two differ, so a stale extent hides the
    // mismatch only when it happens to equal that framebuffer extent while the later bound target does not, and the
    // rectangle is then replayed as though the surfaces had matched. The restore uses it as the literal extent of a
    // full-surface rectangle, so a stale extent smaller than the real target clips every draw that follows and a
    // larger one is clamped back by the device. The reverse ordering is bounded the same way: a frame whose first
    // bound target is the larger one produces a stale extent that matches no smaller framebuffer, so the comparison
    // reports the mismatch and the draw is replayed unclipped.
    unsigned int scissorTargetFrame = 0;
    bool         scissorTargetValid = false;
    unsigned int scissorTargetWidth = 0;
    unsigned int scissorTargetHeight = 0;
    bool         scissorProbeRecorded = false;

    bool GetScissorTargetExtent( IDirect3DDevice9* pDev9, unsigned int& outWidth, unsigned int& outHeight );

    bool depthNudgeRecorded = false;
    bool replayQueueRecorded = false;
    bool sceneSunReadRefusedReported = false;
    bool sceneSunWriteRefusedReported = false;
    bool captureBaselineDeclined = false;
    bool captureBaselineReady = false;

    static constexpr size_t kReportedReplayIssueSlots = 128u;
    struct ReportedReplayIssueKey
    {
        uint64_t key = 0;
        bool     used = false;
    };
    ReportedReplayIssueKey reportedReplayIssues[kReportedReplayIssueSlots]{};

    void ReportReplayIssue( EReplayIssue issue, const char* text );

    void ReportSceneSunRefusal( bool& flag, const char* text );

    void ReportRefusalDetail( EReplayIssue issue, const char* text, uint32_t refused, HRESULT hr );

    void RecordShaderTranslate( const char* stage, uint64_t shaderKey, ULONGLONG startTick );

    void ReleaseD3D9OwnedObjects();

    void ReleaseAll();

    void ClearQueuedDraws();

    bool EnsureSharedBuffers();

    bool EnsureReplayConstantChunk( size_t index );

    bool PrepareReplayArenas( bool perfEnabled );
    bool PrepareReplayGeometryArena( bool perfEnabled );

    bool EnsureD3D9CaptureHelpers( IDirect3DDevice9* pDev9 );

    bool GetOrCompileVS( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt,
                         ID3D11VertexShader*& outVS, ID3D11InputLayout*& outIL, uint32_t* outSamplerMask,
                         MtaShaderConstantUsage* outUsage );

    bool GetOrCompilePS( IDirect3DPixelShader9* pPS9, ID3D11PixelShader*& outPS, uint32_t* outColorMask,
                         uint32_t* outSamplerMask, MtaShaderConstantUsage* outUsage );

    static bool MapD3D9TexFormat( D3DFORMAT fmt9, DXGI_FORMAT& fmt11Out, bool& forceOpaqueAlpha, bool& isCompressed, uint8_t& expandMode, uint32_t& blockBytes );

    ID3D11ShaderResourceView* MirrorD3D9Texture( IDirect3DBaseTexture9* pTex9, IDirect3DDevice9* pDev9, bool srgbTexture );

    void ForgetLastMirrorEntry( const IDirect3DBaseTexture9* pTex9 = nullptr ) noexcept
    {
        if ( pTex9 == nullptr || lastMirrorKey == pTex9 )
        {
            lastMirrorKey = nullptr;
            lastMirrorEntry = nullptr;
        }
    }

    ID3D11BlendState* GetBlendState( const BlendStateKey& key );

    ID3D11DepthStencilState* GetDepthState( const DepthStateKey& key );

    ID3D11RasterizerState* GetRasterState( const RasterStateKey& key );

    ID3D11SamplerState* GetSamplerState( const SamplerStateKey& key );

    // The mapped shader parameters read the bound declaration to decide whether the geometry carries normals. Nothing
    // is ever drawn through this declaration: it exists so that question is answered affirmatively while the parameters
    // are applied, and the game's own layout is bound again immediately afterwards.
    // The declaration belongs to the device that created it, so it is released on reset and recreated when a call
    // arrives from another device.
    IDirect3DDevice9*            normalDeclarationDevice = nullptr;
    IDirect3DVertexDeclaration9* normalDeclaration = nullptr;

    void ReleaseNormalDeclaration();

    IDirect3DVertexDeclaration9* EnsureNormalDeclaration( IDirect3DDevice9* pDev9 );

    void EnsureSceneSunLight( IDirect3DDevice9* pDev9, bool& outAddedLight, DWORD& outSavedAmbient,
                              bool& outAmbientChanged, D3DLIGHT9& outSavedLight, bool& outLightChanged );

    bool CaptureShaderItemPasses( void* pShaderItem, bool isLayer,
                                  RwRaster* pOriginalRaster,
                                  const RwMatrix* pWorldMatrix,
                                  RwRGBA diffuseColor,
                                  const CapturedPassDraw& baseGeometry,
                                  const RwV3d* pSamplePos );
};
