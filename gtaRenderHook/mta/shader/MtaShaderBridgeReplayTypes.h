#pragma once

#include "MtaShaderBridgeInternal.h"

#include <cstdint>

constexpr DWORD kCaptureStageCount = 8;
constexpr size_t kCapturePsSamplerSlotCount = 16;
constexpr size_t kCaptureVsSamplerSlotCount = 4;
constexpr size_t kCaptureVsSamplerSlotBase = kCapturePsSamplerSlotCount;
constexpr size_t kCaptureSamplerSlotCount = kCapturePsSamplerSlotCount + kCaptureVsSamplerSlotCount;

inline DWORD CaptureSamplerSlotStage( size_t slot )
{
    return slot < kCapturePsSamplerSlotCount
               ? static_cast<DWORD>( slot )
               : static_cast<DWORD>( D3DVERTEXTEXTURESAMPLER0 + static_cast<DWORD>( slot - kCaptureVsSamplerSlotBase ) );
}

// Shared table per state family for all passes; bBaseline marks written slots, others are read-only (stage 0 is saved/restored).
struct SStateValue
{
    DWORD dwState;
    DWORD dwValue;
    bool  bBaseline;
};

constexpr SStateValue kCaptureRenderStates[] =
{
    // The 22 baseline render states: raster, blend and lighting baseline for translated shaders.
    { D3DRS_ZENABLE, D3DZB_TRUE, true },
    { D3DRS_ZWRITEENABLE, TRUE, true },
    { D3DRS_ZFUNC, D3DCMP_LESSEQUAL, true },
    { D3DRS_ALPHABLENDENABLE, FALSE, true },
    { D3DRS_SRCBLEND, D3DBLEND_ONE, true },
    { D3DRS_DESTBLEND, D3DBLEND_ZERO, true },
    { D3DRS_BLENDOP, D3DBLENDOP_ADD, true },
    { D3DRS_SRCBLENDALPHA, D3DBLEND_ONE, true },
    { D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO, true },
    { D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD, true },
    { D3DRS_CULLMODE, D3DCULL_CCW, true },
    { D3DRS_FILLMODE, D3DFILL_SOLID, true },
    { D3DRS_SRGBWRITEENABLE, FALSE, true },
    // Lighting on here for translated shaders; off in ApplyCleanD3D9RenderState9 so the host quad isnt lit.
    { D3DRS_LIGHTING, TRUE, true },
    { D3DRS_COLORVERTEX, TRUE, true },
    { D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_COLOR1, true },
    { D3DRS_AMBIENTMATERIALSOURCE, D3DMCS_MATERIAL, true },
    { D3DRS_EMISSIVEMATERIALSOURCE, D3DMCS_MATERIAL, true },
    { D3DRS_SPECULARMATERIALSOURCE, D3DMCS_COLOR2, true },
    { D3DRS_FOGENABLE, FALSE, true },
    { D3DRS_LOCALVIEWER, FALSE, true },
    { D3DRS_NORMALIZENORMALS, FALSE, true },
    // Stencil state is written to a deterministic disabled baseline and restored differentially like the other render states.
    { D3DRS_STENCILENABLE, FALSE, true },
    { D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP, true },
    { D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP, true },
    { D3DRS_STENCILPASS, D3DSTENCILOP_KEEP, true },
    { D3DRS_STENCILFUNC, D3DCMP_ALWAYS, true },
    { D3DRS_STENCILREF, 0, true },
    { D3DRS_STENCILMASK, 0xFFFFFFFF, true },
    { D3DRS_STENCILWRITEMASK, 0xFFFFFFFF, true },
    { D3DRS_TWOSIDEDSTENCILMODE, FALSE, true },
    { D3DRS_CCW_STENCILFAIL, D3DSTENCILOP_KEEP, true },
    { D3DRS_CCW_STENCILZFAIL, D3DSTENCILOP_KEEP, true },
    { D3DRS_CCW_STENCILPASS, D3DSTENCILOP_KEEP, true },
    { D3DRS_CCW_STENCILFUNC, D3DCMP_ALWAYS, true },
    // These 8 are read only; alpha test/depth bias are per-draw or layer state, and the rest feed replay constants.
    { D3DRS_ALPHATESTENABLE, FALSE, false },
    { D3DRS_ALPHAREF, 0, false },
    { D3DRS_ALPHAFUNC, D3DCMP_ALWAYS, false },
    { D3DRS_DEPTHBIAS, 0, false },
    { D3DRS_SLOPESCALEDEPTHBIAS, 0, false },
    // Read for the replay blend key and texture-factor constant; the draw supplies white itself when untextured.
    { D3DRS_SEPARATEALPHABLENDENABLE, FALSE, false },
    { D3DRS_COLORWRITEENABLE, 0xF, false },
    { D3DRS_TEXTUREFACTOR, 0xFFFFFFFF, false },
};

constexpr SStateValue kCaptureSamplerStates[] =
{
    { D3DSAMP_MINFILTER, D3DTEXF_LINEAR, true },
    { D3DSAMP_MAGFILTER, D3DTEXF_LINEAR, true },
    { D3DSAMP_MIPFILTER, D3DTEXF_LINEAR, true },
    { D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP, true },
    { D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP, true },
    { D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP, true },
    { D3DSAMP_MAXANISOTROPY, 1, true },
    { D3DSAMP_BORDERCOLOR, 0, true },
    { D3DSAMP_MIPMAPLODBIAS, 0, true },
    { D3DSAMP_MAXMIPLEVEL, 0, true },
    { D3DSAMP_SRGBTEXTURE, FALSE, true },
};

// Stage-0 states read into fixed-function record; found-state saves/restores them around the baseline.
constexpr SStateValue kCaptureStageStates[] =
{
    { D3DTSS_COLOROP, D3DTOP_MODULATE, true },
    { D3DTSS_COLORARG1, D3DTA_TEXTURE, true },
    { D3DTSS_COLORARG2, D3DTA_DIFFUSE, true },
    { D3DTSS_ALPHAOP, D3DTOP_MODULATE, true },
    { D3DTSS_ALPHAARG1, D3DTA_TEXTURE, true },
    { D3DTSS_ALPHAARG2, D3DTA_DIFFUSE, true },
    { D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE, true },
};

// Read-ok masks hold 1 bit per slot; the render table is wider than 32 and uses a 64-bit mask.
static_assert( _countof( kCaptureRenderStates ) <= 64, "one bit per slot in a 64-bit mask" );
static_assert( _countof( kCaptureSamplerStates ) <= 32, "one bit per slot in a 32-bit mask" );
static_assert( _countof( kCaptureStageStates ) <= 32, "one bit per slot in a 32-bit mask" );
static_assert( kCaptureSamplerSlotCount <= 32, "one bit per sampler slot in a 32-bit mask" );

// Caller state saved before baseline; failed reads keep bits clear so restore writes only observed values.
struct SFoundCaptureState9
{
    DWORD               renderState[ _countof( kCaptureRenderStates ) ] = {};
    DWORD               samplerState[ kCaptureSamplerSlotCount ][ _countof( kCaptureSamplerStates ) ] = {};
    DWORD               stageState[ _countof( kCaptureStageStates ) ] = {};
    uint64_t renderReadOk = 0;
    uint32_t            samplerReadOk[ kCaptureSamplerSlotCount ] = {};
    uint32_t            stageReadOk = 0;
    // Holds GetTexture's reference so restore can rebind a texture the caller still owns.
    IDirect3DBaseTexture9* texture[ kCaptureSamplerSlotCount ] = {};
    bool                textureReadOk[ kCaptureSamplerSlotCount ] = {};
};

// Refusals tracked per state family so 1 family's failure doesnt hide another; 1st HRESULT is kept for reporting.
struct SFoundStateTransferResult
{
    uint32_t renderRefused = 0;
    uint32_t samplerRefused = 0;
    uint32_t stageRefused = 0;
    uint32_t textureRefused = 0;
    HRESULT renderFirst = S_OK;
    HRESULT samplerFirst = S_OK;
    HRESULT stageFirst = S_OK;
    HRESULT textureFirst = S_OK;

    static void Note( HRESULT hr, uint32_t& count, HRESULT& first )
    {
        if ( FAILED( hr ) )
        {
            ++count;
            if ( first == S_OK )
                first = hr;
        }
    }

    bool AnyRefused() const
    {
        return renderRefused != 0 || samplerRefused != 0 || stageRefused != 0 || textureRefused != 0;
    }
};

SFoundStateTransferResult ReadFoundCaptureState9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found );
// Partial re-reads used between captures: render states and bound textures change per draw, so they are refreshed every capture.
SFoundStateTransferResult ReadFoundCaptureRenderStates9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found );
SFoundStateTransferResult ReadFoundCaptureTextures9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found );
void ReleaseFoundCaptureState9( SFoundCaptureState9& found );

// Writes back only entries whose final state is not provably the found value: a captured raw value equal to found
// skips when the baseline matches found or the state is read-only; an entry whose raw value is absent (failed read
// or stage outside the captured range) is written back, except a sampler state outside the captured range whose
// baseline already equals found. stageMask has one bit per unified sampler slot (0-15 PS, 16-19 VS) in range.
SFoundStateTransferResult RestoreFoundCaptureStateDifferences( IDirect3DDevice9* pDev9,
                                                               const SFoundCaptureState9& found,
                                                               const DWORD* rawRender, uint64_t rawRenderOk,
                                                               const DWORD* rawStage, uint32_t rawStageOk,
                                                               const DWORD* rawSampler, const uint32_t* rawSamplerOk,
                                                               uint32_t stageMask, uint32_t textureRestoreMask );

// Clean baseline written directly (no D3DSBT_ALL re-upload); only bBaseline rows written, transforms/read-only left alone.
// Setters still run after refusal, and the refused count is kept with the 1st HRESULT.
struct SBaselineWriteResult
{
    HRESULT  firstRefused = S_OK;
    uint32_t refused = 0;
};

SBaselineWriteResult ApplyCleanD3D9CaptureBaseline( IDirect3DDevice9* pDev9, const SFoundCaptureState9* pFound );

struct CapturedPassDraw
{
    EMtaVertexFormat         vertexFormat = EMtaVertexFormat::Simple;
    // Discriminated by the data: hasInlineGeometry selects the frame arenas; otherwise vb plus vbStride/vbOffset.
    ID3D11Buffer*            vb = nullptr;
    UINT                     vbStride = 0;
    UINT                     vbOffset = 0;
    // Sixteen-bit indices. The record carries the buffer and not a width, so the replay binds R16_UINT from this
    // field: every index buffer these pipelines hand over is 16-bit, and the inline path copies its indices as
    // uint16_t because the bound is shared: 32-bit indices need this record and the R16_UINT format in FlushStates widened together.
    ID3D11Buffer*            ib = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    UINT                     indexCount = 0;
    UINT                     startIndex = 0;
    INT                      baseVertex = 0;
    UINT                     vertexCount = 0;
    bool                     indexed = true;

    // Inline geometry is copied once into Impl::inlineVertexArena/inlineIndexArena for the frame; these name that
    // slice, and every pass of 1 draw repeats the same offsets instead of copying the geometry.
    bool                     hasInlineGeometry = false;
    uint32_t                 inlineVertexOffset = 0;
    uint32_t                 inlineIndexOffset = 0;
    // Held in Impl::skinBoneArena by offset: over 3 kB and empty on unskinned draws, so it stays out of every copy.
    bool                     hasSkinBones = false;
    uint32_t                 boneOffset = 0;

    // Byte offset and used byte count in the frame's compact constant arenas. size 0 means the shader reads none of
    // that stage's D3D9 constant table; unproven ranges and the fixed-function VS use the full struct, the
    // fixed-function PS uses its fixed metadata prefix, and proven ranges use the fields their generated shader reads.
    uint32_t                 vsConstOffset = 0;
    uint32_t                 vsConstSize = 0;
    uint32_t                 psConstOffset = 0;
    uint32_t                 psConstSize = 0;
    ID3D11VertexShader*      dx11VS = nullptr;
    ID3D11InputLayout*       dx11IL = nullptr;
    ID3D11PixelShader*       dx11PS = nullptr;
    // Copied onto each queued draw from the compile-time classification; 0xFFFFFFFF means the shader was never classified.
    uint32_t                 writesColorMask = 0xFFFFFFFFu;
    // PS mask covers s0-s15; VS mask covers the four D3D9 vertex-texture sampler stages 257-260 (bits 0-3).
    // Unified sampler arrays store PS slots 0-15 followed by VS slots 16-19.
    uint16_t                 vsSamplerMask = 0u;
    uint16_t                 psSamplerMask = 1u;
    bool                     replayAdmitted = false;

    ID3D11ShaderResourceView* srvs[kCaptureSamplerSlotCount]{};
    bool                      usesDepthBuffer[kCaptureSamplerSlotCount]{};
    uint32_t                  depthBufferMask = 0;
    SamplerStateKey           samplers[kCaptureSamplerSlotCount]{};

    BlendStateKey            blendKey{};
    DepthStateKey            depthKey{};
    RasterStateKey           rasterKey{};

    // Bind arguments in D3D11, so not part of a state key. Held in D3D9 form because that is how the capture reads them.
    D3D11_RECT               scissorRect{};
    DWORD                    blendFactor = 0xFFFFFFFF;
    // D3D9 per-sample write mask, also a bind argument in D3D11. Read per draw so a masked draw stays masked.
    DWORD                    sampleMask = 0xFFFFFFFF;
    // Narrow because D3D9's whole stencil reference range fits in 8 bits. Read as a DWORD, bound as a UINT, so the type states it.
    uint8_t                  stencilRef = 0;
};

// A distinct diagnostic cause. The reporter is cause-keyed by (issue, message) rather than a one-shot bit, so
// causes that intentionally share an enum entry still each reach the log once while the cache has room.
enum EReplayIssue : uint64_t
{
    ReplayIssueNoShaders = 0,
    ReplayIssueMultiTarget,
    ReplayIssueVertexData,
    ReplayIssueIndexData,
    ReplayIssueConstantData,
    ReplayIssueStateObject,
    ReplayIssueDepthView,
    ReplayIssueDepthRefresh,
    ReplayIssueScissorRect,
    ReplayIssueSamplerState,
    ReplayIssueStencilTarget,
    ReplayIssueScissorRestore,
    ReplayIssueScissorUnread,
    ReplayIssueCaptureBaseline,
    ReplayIssueTextureMirror,
    ReplayIssueEntityContextRestore,
    ReplayIssueReplayBridgeGone,
    ReplayIssueReplayDeviceGone,
    ReplayIssueReplayNoCamera,
    ReplayIssueColorMaskUnclassified,
    ReplayIssueReplayArenaFallback,
    ReplayIssueSkinBones,
    ReplayIssueSharedMirrorOpen,
    ReplayIssueSharedMirrorLevel,
    ReplayIssueStateRead,
    ReplayIssueCaptureBaselineWrite,
    ReplayIssueSceneTransformRead,
    ReplayIssueTextureTransformRead,
    ReplayIssueSamplerRead,
    ReplayIssueStageStateRead,
    ReplayIssueFoundRenderRead,
    ReplayIssueFoundSamplerRead,
    ReplayIssueColorMaskReflectedDisagree,
    ReplayIssueStage0ProbeRead,
    ReplayIssuePassBegin,
    ReplayIssueShaderObjectRead,
    ReplayIssueLightEnableRead,
    ReplayIssueFoundStageRead,
    ReplayIssueFoundTextureRead,
    ReplayIssueVSDisassemble,
    ReplayIssuePSDisassemble,
    ReplayIssueVSFloatConstantRead,
    ReplayIssueVSIntConstantRead,
    ReplayIssueVSBoolConstantRead,
    ReplayIssuePSFloatConstantRead,
    ReplayIssuePSIntConstantRead,
    ReplayIssuePSBoolConstantRead,
    ReplayIssueStageTextureRead,
    ReplayIssueFoundRenderRestore,
    ReplayIssueFoundSamplerRestore,
    ReplayIssueFoundStageRestore,
    ReplayIssueFoundTextureRestore,
    ReplayIssueStage0ProbeBind,
    ReplayIssueStage0ProbeRestore,
    ReplayIssueDeclarationWrite,
    ReplayIssueSceneOverrideHandback,
    ReplayIssueMaterialRestore,
    ReplayIssueShaderTranslate,
    ReplayIssueColorMaskReflectionFailed,
    ReplayIssuePassEnd,
    ReplayIssuePassEndPass,
    ReplayIssueMaterialRead,
    ReplayIssueMaterialOverride,
    ReplayIssueSceneOverrideWrite,
    ReplayIssueFixedFunctionMultiStage,
    ReplayIssueTextureFormatUnsupported,
    ReplayIssueVolumeTextureUnsupported,
    ReplayIssueSrgbUnsupportedFormat,
    ReplayIssueDefaultPoolMirrorUnrefreshable,
    ReplayIssuePSFloatRunRead,
    ReplayIssueStage0TokenCreate,
    ReplayIssueStage0TokenBind,
    ReplayIssueEffectWrapperUnverified,
    ReplayIssueEffectCallReentrant,
    ReplayIssueEffectCallException,
    ReplayIssueEffectBegin,
};

// Both named because the quantity is written in 4 places - initial value, reset, caps derivation and the clamp on the read.
constexpr UINT kPsFloatConstBudgetMax = 224u;
constexpr UINT kPsFloatConstBudgetMin = 32u;

// Cap on live mirrors: an entry can hold a texture, an SRV and optional system/shared copies, more than the time-based sweep can bound. 1 drops per insert.
constexpr size_t kMaxMirroredTextures = 640u;
// Preference: entries unserved longer than this are evicted first; a burst inside this window falls back to the globally oldest entry.
constexpr unsigned int kMirrorEvictIdleFloorFrames = 4u;
// Idle window, releases per run and run interval. The window is a duration, so it measures the same at any frame rate.
constexpr ULONGLONG    kTextureIdleMs        = 3000ull;
constexpr size_t       kMaxPrunedPerFrame    = 32u;
constexpr unsigned int kPruneIntervalFrames  = 60u;

// Slots in the replay's dynamic-buffer ring: a slot grows by releasing its buffer, so sharing 1 drops a buffer a draw bound.
constexpr size_t kReplayRingDepth = 8u;
// D3D11.1 constant-buffer slicing limits: pNumConstants counts 16-byte constants, the maximum is 4096 constants
// (64 KB), and offsets/counts must be multiples of 16 constants (256 bytes).
constexpr UINT kReplayConstantChunkBytes = 4096u * 16u;
constexpr UINT kReplayConstantSliceAlign = 16u * 16u;
static_assert( kReplayConstantChunkBytes == 65536u, "one offset-binding chunk holds the 4096-constant limit" );
static_assert( kReplayConstantSliceAlign == 256u, "offset binding requires 16-constant alignment" );
// Bounds on frame-lifetime GPU arena retention: above these the whole arena path falls back to the ring buffers.
constexpr size_t kReplayArenaMaxChunks = 64u;
constexpr uint64_t kReplayArenaMaxVBBytes = 8ull * 1024ull * 1024ull;
constexpr uint64_t kReplayArenaMaxIBBytes = 4ull * 1024ull * 1024ull;

// Effect wrappers are validated as forwarding thunks before these documented-signature calls are used. The thunks
// save/restore esp so callee stack cleanup cannot corrupt the caller; CaptureShaderItemPasses guards reentrancy.
inline uintptr_t g_mtaCallStackSlot = 0;

#pragma warning( push )
#pragma warning( disable : 4100 )  // parameters are read from stack by asm, not by name
// __cdecl stack: [esp] ret, [esp+4] pfn, [esp+8] pThis; callee pop is undone by the saved esp.
__declspec( naked ) inline void MtaCallVoidThisCall( void* pfn, void* pThis )
{
    __asm
    {
        mov  eax, [ esp + 4 ]
        mov  ecx, [ esp + 8 ]
        mov  dword ptr [ g_mtaCallStackSlot ], esp
        call eax
        mov  ecx, dword ptr [ g_mtaCallStackSlot ]
        mov  esp, ecx
        ret
    }
}

// __cdecl stack: ret, pfn, pThis, pPasses, dwFlags; callee receives documented Begin(pPasses, Flags).
__declspec( naked ) inline HRESULT MtaCallBeginThisCall( void* pfn, void* pThis, unsigned int* pPasses, DWORD dwFlags )
{
    __asm
    {
        mov  eax, [ esp + 4 ]
        mov  ecx, [ esp + 8 ]
        mov  dword ptr [ g_mtaCallStackSlot ], esp
        push [ esp + 16 ]
        push [ esp + 16 ]
        call eax
        mov  ecx, dword ptr [ g_mtaCallStackSlot ]
        mov  esp, ecx
        ret
    }
}

// __cdecl stack: ret, pfn, pThis; documented End() takes no arguments.
__declspec( naked ) inline HRESULT MtaCallEndThisCall( void* pfn, void* pThis )
{
    __asm
    {
        mov  eax, [ esp + 4 ]
        mov  ecx, [ esp + 8 ]
        mov  dword ptr [ g_mtaCallStackSlot ], esp
        call eax
        mov  ecx, dword ptr [ g_mtaCallStackSlot ]
        mov  esp, ecx
        ret
    }
}
#pragma warning( pop )
