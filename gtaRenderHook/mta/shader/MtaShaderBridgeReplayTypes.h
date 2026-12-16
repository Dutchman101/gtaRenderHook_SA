#pragma once

#include "MtaShaderBridgeInternal.h"

#include <cstdint>
#include <memory>
#include <vector>

constexpr DWORD kCaptureStageCount = 8;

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

// Read-ok masks hold 1 bit per slot; lists over 32 would silently lose the extra slots.
static_assert( _countof( kCaptureRenderStates ) <= 32, "one bit per slot in a 32-bit mask" );
static_assert( _countof( kCaptureSamplerStates ) <= 32, "one bit per slot in a 32-bit mask" );
static_assert( _countof( kCaptureStageStates ) <= 32, "one bit per slot in a 32-bit mask" );

// Caller state saved before baseline; failed reads keep bits clear so restore writes only observed values.
struct SFoundCaptureState9
{
    DWORD               renderState[ _countof( kCaptureRenderStates ) ] = {};
    DWORD               samplerState[ kCaptureStageCount ][ _countof( kCaptureSamplerStates ) ] = {};
    DWORD               stageState[ _countof( kCaptureStageStates ) ] = {};
    uint32_t            renderReadOk = 0;
    uint32_t            samplerReadOk[ kCaptureStageCount ] = {};
    uint32_t            stageReadOk = 0;
    // Holds GetTexture's reference so restore can rebind a texture the caller still owns.
    IDirect3DBaseTexture9* texture[ kCaptureStageCount ] = {};
    bool                textureReadOk[ kCaptureStageCount ] = {};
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
// baseline already equals found. stageMask has bit s set for every stage in the captured range.
SFoundStateTransferResult RestoreFoundCaptureStateDifferences( IDirect3DDevice9* pDev9,
                                                               const SFoundCaptureState9& found,
                                                               const DWORD* rawRender, uint32_t rawRenderOk,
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
    // Discriminated by the data: vb plus vbStride/vbOffset, or a non-null inlineGeometry, which the replay prefers.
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

    // Null unless the draw arrived with its geometry in memory. Shared, not copied: every pass of 1 draw repeats it.
    std::shared_ptr<const SInlineGeometry> inlineGeometry;
    // Held in Impl::skinBoneArena by offset: over 3 kB and empty on unskinned draws, so it stays out of every copy.
    bool                     hasSkinBones = false;
    uint32_t                 boneOffset = 0;

    uint32_t                 vsConstOffset = 0;
    uint32_t                 psConstOffset = 0;
    ID3D11VertexShader*      dx11VS = nullptr;
    ID3D11InputLayout*       dx11IL = nullptr;
    ID3D11PixelShader*       dx11PS = nullptr;
    // Copied onto each queued draw from the compile-time classification; 0xFFFFFFFF means the shader was never classified.
    uint32_t                 writesColorMask = 0xFFFFFFFFu;
    // Highest stage below kCaptureStageCount named by the translated shaders' sampler masks, plus one; higher mask bits
    // are ignored, and stages above stageCount are not bound or captured.
    uint8_t                  stageCount = 8;

    ID3D11ShaderResourceView* srvs[8]{};
    bool                      usesDepthBuffer[8]{};
    SamplerStateKey           samplers[8]{};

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

// A single bit per reason the replay reports a queued draw it could not reproduce. Each reaches the log once per session.
// Bits 0-63 are assigned except bit 20, which stays free; shared bits are noted at their declarations.
enum EReplayIssue : uint64_t
{
    ReplayIssueNoShaders = 1u << 0,
    // Both shapes of a mask the replay cannot serve - more than 1 target, or none - share 1 bit; the message names the mask.
    ReplayIssueMultiTarget = 1u << 1,
    ReplayIssueVertexData = 1u << 2,
    ReplayIssueIndexData = 1u << 3,
    ReplayIssueConstantData = 1u << 4,
    ReplayIssueStateObject = 1u << 5,
    ReplayIssueDepthView = 1u << 6,
    ReplayIssueDepthRefresh = 1u << 7,
    ReplayIssueScissorRect = 1u << 8,
    ReplayIssueSamplerState = 1u << 9,
    ReplayIssueStencilTarget = 1u << 10,
    // Apart from the rectangle bit: that one says a rectangle was captured against another extent, this says none was found.
    ReplayIssueScissorRestore = 1u << 11,
    ReplayIssueScissorUnread = 1u << 12,
    // The baseline is written straight onto the live device, so a baseline that cannot be recorded is a refusal, not a degraded capture.
    ReplayIssueCaptureBaseline = 1u << 13,
    // A failed mirror samples nothing, while an untextured stage takes the diffuse colour. Its own bit so the 2 arent confused.
    ReplayIssueTextureMirror = 1u << 14,
    // A restore the destructor couldnt perform leaves the replayed draw's entity installed for whatever runs next.
    ReplayIssueEntityContextRestore = 1u << 15,
    // The queue is refused before any draw when the bridge is gone or the device is not there. 2 bits, since they read as different causes.
    ReplayIssueReplayBridgeGone = 1u << 16,
    ReplayIssueReplayDeviceGone = 1u << 17,
    ReplayIssueReplayNoCamera = 1u << 18,
    // Every reachable shader is classified where it is compiled and the mask travels on its draw record; 0xFFFFFFFF
    // means never classified, not single-target.
    ReplayIssueColorMaskUnclassified = 1u << 19,
    // Bit 20 is unused after the color-mask publication index was retired.
    // A skinned draw whose bone set is no longer in the frame arena. Never expected, since the queue outlives no frame.
    ReplayIssueSkinBones = 1u << 21,
    // Shared mirror open failures keep the mirror on readback; 2 refusal causes get 2 bits.
    ReplayIssueSharedMirrorOpen = 1u << 22,
    ReplayIssueSharedMirrorLevel = 1u << 23,
    // Per-draw state read failed; replay still runs with defaults. Also covers vertex-declaration reads.
    ReplayIssueStateRead = 1u << 24,
    // Capture's baseline write failed after per-device setup, so 1 draw replayed on a partial baseline.
    ReplayIssueCaptureBaselineWrite = 1u << 25,
    // Read families have separate bits; view/projection share 1, so either is named but a later failure is silent.
    ReplayIssueSceneTransformRead = 1u << 26,
    ReplayIssueTextureTransformRead = 1u << 27,
    ReplayIssueSamplerRead = 1u << 28,
    ReplayIssueStageStateRead = 1u << 29,
    ReplayIssueFoundRenderRead = 1u << 30,
    ReplayIssueFoundSamplerRead = 1u << 31,
    // Reflected replica outputs disagree with the assembly parse, so the stored colour mask is wrong.
    ReplayIssueColorMaskReflectedDisagree = 1ull << 32,
    // Stage-0 probe couldnt read the original binding; capture still uses its token, but the device's own pointer is unknown.
    ReplayIssueStage0ProbeRead = 1ull << 33,
    ReplayIssuePassBegin = 1ull << 34,
    ReplayIssueShaderObjectRead = 1ull << 35,
    ReplayIssueLightEnableRead = 1ull << 36,
    ReplayIssueFoundStageRead = 1ull << 37,
    ReplayIssueFoundTextureRead = 1ull << 38,
    ReplayIssueVSDisassemble = 1ull << 39,
    ReplayIssuePSDisassemble = 1ull << 40,
    ReplayIssueVSFloatConstantRead = 1ull << 41,
    ReplayIssueVSIntConstantRead = 1ull << 42,
    ReplayIssueVSBoolConstantRead = 1ull << 43,
    ReplayIssuePSFloatConstantRead = 1ull << 44,
    ReplayIssuePSIntConstantRead = 1ull << 45,
    ReplayIssuePSBoolConstantRead = 1ull << 46,
    ReplayIssueStageTextureRead0 = 1ull << 47,
    ReplayIssueStageTextureRead1 = 1ull << 48,
    ReplayIssueStageTextureRead2 = 1ull << 49,
    ReplayIssueStageTextureRead3 = 1ull << 50,
    ReplayIssueStageTextureRead4 = 1ull << 51,
    ReplayIssueStageTextureRead5 = 1ull << 52,
    ReplayIssueStageTextureRead6 = 1ull << 53,
    ReplayIssueStageTextureRead7 = 1ull << 54,
    ReplayIssueFoundRenderRestore = 1ull << 55,
    ReplayIssueFoundSamplerRestore = 1ull << 56,
    ReplayIssueFoundStageRestore = 1ull << 57,
    ReplayIssueFoundTextureRestore = 1ull << 58,
    ReplayIssueStage0ProbeBind = 1ull << 59,
    ReplayIssueStage0ProbeRestore = 1ull << 60,
    ReplayIssueDeclarationWrite = 1ull << 61,
    ReplayIssueSceneOverrideHandback = 1ull << 62,
    ReplayIssueMaterialRestore = 1ull << 63,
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
constexpr size_t kPassStateMemoSlots = 16u;

// The resolver cant prove effect entry arity, so these thunks save/restore esp around each call. They are naked,
// file-scope, not reentrant (D3DX code cant re-enter), and use 1 global slot since naked code has no saved register.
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

// __cdecl stack: ret, pfn, pThis, pPasses, dwFlags, bSaveState; 3 pushes read 20 bytes above current esp each.
__declspec( naked ) inline HRESULT MtaCallBeginThisCall( void* pfn, void* pThis, unsigned int* pPasses,
                                                         DWORD dwFlags, bool bSaveState )
{
    __asm
    {
        mov  eax, [ esp + 4 ]
        mov  ecx, [ esp + 8 ]
        mov  dword ptr [ g_mtaCallStackSlot ], esp
        push [ esp + 20 ]
        push [ esp + 20 ]
        push [ esp + 20 ]
        call eax
        mov  ecx, dword ptr [ g_mtaCallStackSlot ]
        mov  esp, ecx
        ret
    }
}

// __cdecl stack: ret, pfn, pThis, bSaveState.
__declspec( naked ) inline HRESULT MtaCallEndThisCall( void* pfn, void* pThis, bool bSaveState )
{
    __asm
    {
        mov  eax, [ esp + 4 ]
        mov  ecx, [ esp + 8 ]
        mov  dword ptr [ g_mtaCallStackSlot ], esp
        push [ esp + 12 ]
        call eax
        mov  ecx, dword ptr [ g_mtaCallStackSlot ]
        mov  esp, ecx
        ret
    }
}
#pragma warning( pop )
