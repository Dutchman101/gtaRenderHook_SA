#pragma once

#include "MtaShaderBridgeInternal.h"
#include "MtaShaderBridgeReplayTypes.h"

struct CMtaShaderBridge::Impl
{
    ID3D11Device*        device = nullptr;
    ID3D11DeviceContext* context = nullptr;

    ID3D11Buffer* vsCB11[kReplayRingDepth]{};
    ID3D11Buffer* psCB11[kReplayRingDepth]{};
    ID3D11Buffer* skinCB11[kReplayRingDepth]{};
    ID3D11Buffer* im3dDynVB[kReplayRingDepth]{};
    ID3D11Buffer* im3dDynIB[kReplayRingDepth]{};
    UINT          im3dDynVBCap[kReplayRingDepth]{};
    UINT          im3dDynIBCap[kReplayRingDepth]{};
    // Advanced once per draw, so the depth bounds how many draws a slot stays unwritten for.
    size_t        replayRingCursor = 0;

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
    // The 4 kernel queried proofs from item to effect object, once per layer per draw. Held for the frame; a failed chain is not.
    struct SItemChain
    {
        void*  pShaderInst = nullptr;
        void*  pEffectWrap = nullptr;
        void*  pEffectObj = nullptr;
        float  fMaxDistanceSq = 0.0f;
    };
    std::unordered_map<const void*, SItemChain> itemChainCache;
    std::unordered_map<IDirect3DBaseTexture9*, MirroredTexEntry> texCache;
    std::unordered_map<BlendStateKey, ID3D11BlendState*, PodHasher> blendCache;
    std::unordered_map<DepthStateKey, ID3D11DepthStencilState*, PodHasher> depthCache;
    std::unordered_map<RasterStateKey, ID3D11RasterizerState*, PodHasher> rasterCache;
    std::unordered_map<SamplerStateKey, ID3D11SamplerState*, PodHasher> samplerCache;

    std::vector<CapturedPassDraw> queuedDraws;
    // Bone sets for queued draws, appended at capture. Cleared with the queue: a record's boneOffset names a slot here only.
    std::vector<RwMatrix4x3>     skinBoneArena;
    // Constant blocks for the queued draws, a slot per pass, named by the record's offset. Cleared with the queue.
    std::vector<MtaVSConstantsCB> vsConstArena;
    std::vector<MtaPSConstantsCB> psConstArena;

    // Per-pass state memo: same pass across draws shares values; wrap selects the technique so it is in the key.
    struct PassStateMemo
    {
        const void*  effectWrap = nullptr;
        const void*  effectObj = nullptr;
        uint32_t     pass = 0;
        bool         layer = false;
        bool         valid = false;
        // Raw effect addresses can be reused after free, so entries are valid only for the frame they were filled.
        unsigned int frame = 0;
        decltype( CapturedPassDraw::blendKey )    blendKey{};
        decltype( CapturedPassDraw::depthKey )    depthKey{};
        decltype( CapturedPassDraw::rasterKey )   rasterKey{};
        SamplerStateKey samplers[8]{};
        decltype( CapturedPassDraw::stencilRef )  stencilRef{};
        // Per-draw values (blend factor, sample mask, texture factor, scissor) are not memoised.
        uint32_t     alphaMeta[4]{};
        uint32_t     ffStage0[4]{};
        uint32_t     ffStage1[4]{};
        // ffControl.x is per draw (the mesh's vertex format), so only the texture-transform flag is memoised.
        float        ffControl1 = 0.0f;
        // Raw device values the pass leaves behind, kept so restore writes back only entries that can differ.
        DWORD        rawRenderState[_countof( kCaptureRenderStates )]{};
        DWORD        rawStageState[_countof( kCaptureStageStates )]{};
        DWORD        rawSamplerState[kCaptureStageCount][_countof( kCaptureSamplerStates )]{};
        uint32_t     rawRenderOk = 0;
        uint32_t     rawStageOk = 0;
        uint32_t     rawSamplerOk[kCaptureStageCount]{};
    };
    PassStateMemo passStateMemo[kPassStateMemoSlots];

    // Caller render states and bound textures are re-read every capture because they change per draw; stage and sampler
    // state stays cached until external code or the bridge's own D3D9 pass sequence can have written the device.
    SFoundCaptureState9 cachedFoundState{};
    bool cachedFoundStateValid = false;
    void InvalidateFoundState();

    // Stands in for every slot whose capture failed, so 1 unusable texture doesnt lose the draw and its other 7 bindings.
    ID3D11SamplerState* defaultSampler11 = nullptr;

    ID3D11SamplerState* GetDefaultSamplerState();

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

    uint64_t replayIssuesReported = 0;

    void ReportReplayIssue( EReplayIssue issue, const char* text );

    void ReportSceneSunRefusal( bool& flag, const char* text );

    void ReportRefusalDetail( EReplayIssue issue, const char* text, uint32_t refused, HRESULT hr );

    void RecordShaderTranslate( const char* stage, uint64_t shaderKey, ULONGLONG startTick );

    void ReleaseD3D9OwnedObjects();

    void ReleaseAll();

    void ClearQueuedDraws();

    bool EnsureSharedBuffers();

    bool EnsureD3D9CaptureHelpers( IDirect3DDevice9* pDev9 );

    bool GetOrCompileVS( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt,
                         ID3D11VertexShader*& outVS, ID3D11InputLayout*& outIL, uint32_t* outSamplerMask );

    bool GetOrCompilePS( IDirect3DPixelShader9* pPS9, ID3D11PixelShader*& outPS, uint32_t* outColorMask, uint32_t* outSamplerMask );

    static bool MapD3D9TexFormat( D3DFORMAT fmt9, DXGI_FORMAT& fmt11Out, bool& forceOpaqueAlpha, bool& isCompressed, bool& expandLuminance, uint32_t& blockBytes );

    ID3D11ShaderResourceView* MirrorD3D9Texture( IDirect3DBaseTexture9* pTex9, IDirect3DDevice9* pDev9 );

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
