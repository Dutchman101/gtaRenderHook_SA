#pragma once

#include "MtaShaderBridge.h"
#include "../bridge/MtaBridge.h"
#include "../profiling/MtaPerf.h"
#include "CDebug.h"
#include "D3DRenderer.h"
#include "RwD3D1XEngine.h"
#include "D3D1XStateManager.h"
#include "D3D1XShader.h"
#include "D3D1XRenderBuffersManager.h"
#include "D3D1XBaseTexture.h"
#include "D3D1XSkinPipeline.h"
#include <game_sa\CScene.h>
#include <game_sa\CClock.h>
#include <game_sa\CTimeCycle.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <cmath>
#include <cctype>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "MtaShaderBridgeTranslateUtil.h"

constexpr uintptr_t kRwOffClientEntity = 0x44;
constexpr uintptr_t kRwOffModelId      = 0x48;
constexpr uintptr_t kRwOffTypeMask     = 0x4C;

// d3dx9effect.h isnt included; restate the 2 save-state flags. Capture passes only the shader-state flag.
constexpr DWORD kMtaD3DXFXDoNotSaveState = 0x1u;
constexpr DWORD kMtaD3DXFXDoNotSaveShaderState = 0x2u;
static_assert( kMtaD3DXFXDoNotSaveShaderState == 2u * kMtaD3DXFXDoNotSaveState,
               "the shader-state flag is the bit above the state flag; editing one without the other makes this stale" );
static_assert( ( kMtaD3DXFXDoNotSaveShaderState & kMtaD3DXFXDoNotSaveState ) == 0,
               "two distinct flags, so passing one never implies the other" );

// CShaderItem / CShaderInstance / CEffectWrap offsets verified against core.dll.
constexpr uintptr_t kShaderItemOffMaxDistSq = 0x60;
constexpr uintptr_t kShaderItemOffInstance  = 0x6C;
constexpr uintptr_t kShaderInstOffWrap      = 0x54;
constexpr uintptr_t kEffectWrapOffTemplate  = 0x3C;
constexpr uintptr_t kEffectWrapOffEffect    = 0x40;

// Private-data GUID used to detect ABA reuse of freed D3D9 texture pointers without altering COM refcounts.
const GUID kMtaBridgeTexTokenGuid = { 0x6f43c219, 0x8b14, 0x4d3a, { 0x91, 0x5c, 0x3b, 0x7e, 0xa2, 0x04, 0x5d, 0x81 } };

// CRenderItemManager / CRenderWareSA vtable slots verified from headers and core/game_sa binaries.
constexpr size_t kRimSlotGetAppliedShader = 16;
constexpr size_t kRwSlotSetClientEntity   = 31;

// ID3DXEffect COM vtable slots from DirectX SDK (June 2010) d3dx9effect.h.
constexpr size_t kEffectSlotBeginPass = 64;
constexpr size_t kEffectSlotEndPass   = 66;

// Defined by the bridge runtime; the capture path validates callable table entries with the same live page check.
bool IsMtaExecutableAddress( uintptr_t addr );

// IDirect3DVertexShader9 / IDirect3DPixelShader9 COM vtable slot.
constexpr size_t kShader9SlotGetFunction = 4;

// Texture COM slots from d3d9.h: the 2 interfaces share 0..20, covered by the span check before any texture COM call.
constexpr size_t kTexture9SlotGetLevelDesc    = 17;
constexpr size_t kTexture9SlotGetSurfaceLevel = 18;
constexpr size_t kTexture9SlotLockRect        = 19;
constexpr size_t kTexture9SlotUnlockRect      = 20;

template <typename T>
void ReleaseCom( T*& p )
{
    if ( p != nullptr )
    {
        p->Release();
        p = nullptr;
    }
}

inline bool MtaShaderBridgeDebugError( const char* pText )
{
    if ( g_pDebug == nullptr || pText == nullptr )
        return false;
    try
    {
        return g_pDebug->printError( std::string( pText ) );
    }
    catch ( ... )
    {
        return false;
    }
}

inline bool MtaShaderBridgeDebugRecord( const char* pText )
{
    if ( g_pDebug == nullptr || pText == nullptr )
        return false;
    try
    {
        return g_pDebug->printRecord( std::string( pText ) );
    }
    catch ( ... )
    {
        return false;
    }
}

inline uint64_t HashBytesFNV1a( const void* pData, size_t size, uint64_t seed = 14695981039346656037ULL )
{
    uint64_t h = seed;
    const auto* bytes = static_cast<const unsigned char*>( pData );
    for ( size_t i = 0; i < size; ++i )
    {
        h ^= bytes[i];
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool IsReadableMem( uintptr_t addr, size_t size,
                           MtaPerf::ReadabilitySite site = MtaPerf::ReadabilitySite::Other )
{
    MtaPerf::NoteReadability( site );
    if ( addr == 0 || size == 0 || addr + size < addr )
        return false;
    uintptr_t cur = addr;
    const uintptr_t end = addr + size;
    while ( cur < end )
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if ( VirtualQuery( reinterpret_cast<LPCVOID>( cur ), &mbi, sizeof( mbi ) ) != sizeof( mbi ) )
            return false;
        if ( mbi.State != MEM_COMMIT )
            return false;
        const DWORD prot = mbi.Protect & 0xFF;
        if ( prot != PAGE_READONLY && prot != PAGE_READWRITE && prot != PAGE_WRITECOPY &&
             prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY )
            return false;
        if ( ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) != 0 )
            return false;
        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>( mbi.BaseAddress ) + mbi.RegionSize;
        if ( regionEnd <= cur )
            return false;
        cur = regionEnd;
    }
    return true;
}

// Bumped per frame. Kept here so it cannot restart with a new Impl and revive a verdict from an earlier one.
inline unsigned int g_validationEpoch = 1;

// Split between queries taken and reused. BeginFrame's reporting interval clears both.
inline unsigned long long g_spanProofsTaken = 0;
inline unsigned long long g_spanProofsReused = 0;

struct SBridgeCost
{
    unsigned long long captures = 0;
    // Count baseline writes and restores at opposite ends so an early return without restore shows as imbalance.
    unsigned long long baselineWrites = 0;
    unsigned long long baselineRestores = 0;
    unsigned long long baselineWriteRefusals = 0;
    unsigned long long baselineRestoreRefusals = 0;
    unsigned long long mirrorBytes = 0;
    unsigned long long mirrorUploads = 0;
    unsigned long long mirrorMs = 0;
    unsigned long long replayedDraws = 0;
};
inline SBridgeCost g_bridgeCost;

// A verdict is held for its frame only: a proof costs a kernel query, and the frame thread both draws and evicts in it.
enum : size_t { kValidatedSlots = 64 };

struct SValidatedObject
{
    // Kept as states rather than a bool: "not asked" must query while "asked and not readable" is reusable for the frame.
    enum class ESpan : unsigned char { Unproved, Readable, Unreadable };

    const void*      pSubject = nullptr;
    unsigned int     frame = 0;
    size_t           spanBytes = 0;
    ESpan            objectSpan = ESpan::Unproved;
    // Own 3 states and byte count: a longer table span can cross a boundary a shorter one doesnt. pVtbl is null unless Readable.
    size_t           tableSpanBytes = 0;
    ESpan            tableSpan = ESpan::Unproved;
    const uintptr_t* pVtbl = nullptr;
};

inline SValidatedObject g_validatedObjects[kValidatedSlots];

// Folds address bits in, not just the low few: pool blocks share a stride, so masking would map 1 class onto 1 slot.
inline SValidatedObject& ClaimValidated( const void* pSubject, unsigned int frame )
{
    const uintptr_t base = reinterpret_cast<uintptr_t>( pSubject );
    SValidatedObject& slot = g_validatedObjects[(( base >> 4 ) ^ ( base >> 12 )) % kValidatedSlots];
    if ( slot.pSubject != pSubject || slot.frame != frame )
        slot = SValidatedObject{};
    slot.pSubject = pSubject;
    slot.frame = frame;
    return slot;
}

// Proves only the bytes the caller reads. Span is part of the key: the entity capture reads 3 fields, the shader resolve a pointer.
inline bool IsObjectSpanReadable( const void* pSubject, size_t spanBytes, unsigned int frame,
                                  MtaPerf::ReadabilitySite site = MtaPerf::ReadabilitySite::Other )
{
    const uintptr_t base = reinterpret_cast<uintptr_t>( pSubject );
    if ( base == 0 )
        return false;
    SValidatedObject& slot = ClaimValidated( pSubject, frame );
    if ( slot.objectSpan != SValidatedObject::ESpan::Unproved && slot.spanBytes == spanBytes )
    {
        ++g_spanProofsReused;
        return slot.objectSpan == SValidatedObject::ESpan::Readable;
    }
    slot.spanBytes = spanBytes;
    ++g_spanProofsTaken;
    slot.objectSpan = IsReadableMem( base, spanBytes, site ) ? SValidatedObject::ESpan::Readable
                                                             : SValidatedObject::ESpan::Unreadable;
    return slot.objectSpan == SValidatedObject::ESpan::Readable;
}

// Proves the method-table bytes up to uiLastSlot are readable; callable slot validation stays with the caller. Kept apart
// from the object span so a caller reading only fields is never refused.
inline const uintptr_t* ReadMethodTable( const void* pSubject, size_t objectSpanBytes, size_t uiLastSlot,
                                         unsigned int frame,
                                         MtaPerf::ReadabilitySite site = MtaPerf::ReadabilitySite::Other )
{
    if ( !IsObjectSpanReadable( pSubject, objectSpanBytes, frame, site ) )
        return nullptr;
    SValidatedObject& slot = ClaimValidated( pSubject, frame );
    const size_t tableSpanBytes = ( uiLastSlot + 1 ) * sizeof( void* );
    if ( slot.tableSpan != SValidatedObject::ESpan::Unproved && slot.tableSpanBytes == tableSpanBytes )
    {
        ++g_spanProofsReused;
        return slot.pVtbl;
    }
    const auto* vtbl = *reinterpret_cast<const uintptr_t* const*>( pSubject );
    ++g_spanProofsTaken;
    slot.pVtbl = nullptr;
    slot.tableSpanBytes = tableSpanBytes;
    slot.tableSpan = IsReadableMem( reinterpret_cast<uintptr_t>( vtbl ), tableSpanBytes, site )
                         ? SValidatedObject::ESpan::Readable
                         : SValidatedObject::ESpan::Unreadable;
    if ( slot.tableSpan == SValidatedObject::ESpan::Readable )
        slot.pVtbl = vtbl;
    return slot.pVtbl;
}

inline float DwordToFloat( DWORD dw )
{
    float f = 0.0f;
    std::memcpy( &f, &dw, sizeof( float ) );
    return f;
}

inline void RwMatrixToD3DMATRIX( const RwMatrix* pRw, D3DMATRIX& out )
{
    if ( pRw == nullptr )
    {
        std::memset( &out, 0, sizeof( out ) );
        out._11 = out._22 = out._33 = out._44 = 1.0f;
        return;
    }
    out._11 = pRw->right.x; out._12 = pRw->right.y; out._13 = pRw->right.z; out._14 = 0.0f;
    out._21 = pRw->up.x;    out._22 = pRw->up.y;    out._23 = pRw->up.z;    out._24 = 0.0f;
    out._31 = pRw->at.x;    out._32 = pRw->at.y;    out._33 = pRw->at.z;    out._34 = 0.0f;
    out._41 = pRw->pos.x;   out._42 = pRw->pos.y;   out._43 = pRw->pos.z;   out._44 = 1.0f;
}

// Constant buffers bound at register(b13) on VS and PS so b0..b12 remain untouched.
struct alignas( 16 ) MtaVSConstantsCB
{
    float    vc[256][4];
    int      vi[16][4];
    uint32_t vbMask[4];
    float    worldMat[16];
    float    viewMat[16];
    float    projMat[16];
    float    texMat0[16];
    float    matDiffuse[4];
    float    ffControl[4]; // x: isSkin, y: hasTexTransform, z: texCoordSet, w: reserved
};

static_assert( offsetof( MtaVSConstantsCB, vc ) == 0 &&
               offsetof( MtaVSConstantsCB, vi ) == 4096 &&
               offsetof( MtaVSConstantsCB, vbMask ) == 4352 &&
               offsetof( MtaVSConstantsCB, worldMat ) == 4368 &&
               offsetof( MtaVSConstantsCB, ffControl ) == 4640 &&
               sizeof( MtaVSConstantsCB ) == 4656,
               "MtaVSConstantsCB layout must match kMtaVSConstantsHLSL" );

struct alignas( 16 ) MtaPSConstantsCB
{
    // Fixed-function metadata leads the block so fixed-function shaders and alpha-test-only translated shaders can
    // bind a short prefix instead of the whole float table; translated pc/pi/pbMask follow in HLSL declaration order.
    uint32_t alphaMeta[4]; // x: enable, y: cmpFunc, z: asuint(alphaRef), w: reserved, read by no shader here
    float    tfactor[4];
    uint32_t ffStage0[4];  // x: colorOp, y: colorArg1, z: colorArg2, w: hasTex0
    uint32_t ffStage1[4];  // x: alphaOp, y: alphaArg1, z: alphaArg2, w: reserved
    float    pc[224][4];
    int      pi[16][4];
    uint32_t pbMask[4];
};

static_assert( offsetof( MtaPSConstantsCB, alphaMeta ) == 0 &&
               offsetof( MtaPSConstantsCB, tfactor ) == 16 &&
               offsetof( MtaPSConstantsCB, ffStage0 ) == 32 &&
               offsetof( MtaPSConstantsCB, ffStage1 ) == 48 &&
               offsetof( MtaPSConstantsCB, pc ) == 64 &&
               offsetof( MtaPSConstantsCB, pi ) == 3648 &&
               offsetof( MtaPSConstantsCB, pbMask ) == 3904 &&
               sizeof( MtaPSConstantsCB ) == 3920,
               "MtaPSConstantsCB layout must match kMtaPSConstantsHLSL" );

struct BlendStateKey
{
    bool     enable = false;
    uint8_t  srcBlend = 2;  // D3DBLEND_ONE
    uint8_t  dstBlend = 1;  // D3DBLEND_ZERO
    uint8_t  blendOp = 1;   // D3DBLENDOP_ADD
    uint8_t  srcAlpha = 2;
    uint8_t  dstAlpha = 1;
    uint8_t  alphaOp = 1;
    uint8_t  writeMask = 0xF;

    bool operator==( const BlendStateKey& o ) const
    {
        return std::memcmp( this, &o, sizeof( *this ) ) == 0;
    }
};

struct DepthStateKey
{
    bool     depthEnable = true;
    bool     zWrite = true;
    uint8_t  depthFunc = 4; // D3DCMP_LESSEQUAL
    bool     reversedZ = true;

    // Held as raw D3D9 enumerants so the key stays one flat block the hasher can read whole. Only the front face
    // is read when the device is in one-sided stencil mode, and the back face mirrors it then.
    uint8_t  stencilEnable = 0;
    // Kept so the key stays one flat block the hasher can read whole. The device's two-sided mode flag decides which
    // render states the capture reads for the back face, and the one-sided case mirrors the back face from the
    // front, so the descriptor already separates the two modes by their values and needs no field of its own.
    uint8_t  pad1 = 0;
    uint8_t  stencilFunc = 0;           // D3DCMPFUNC
    uint8_t  stencilFailOp = 0;         // D3DSTENCILOP
    uint8_t  stencilDepthFailOp = 0;
    uint8_t  stencilPassOp = 0;
    uint8_t  stencilBackFunc = 0;
    uint8_t  stencilBackFailOp = 0;
    uint8_t  stencilBackDepthFailOp = 0;
    uint8_t  stencilBackPassOp = 0;
    uint8_t  stencilReadMask = 0;
    uint8_t  stencilWriteMask = 0;

    bool operator==( const DepthStateKey& o ) const
    {
        return std::memcmp( this, &o, sizeof( *this ) ) == 0;
    }
};

struct RasterStateKey
{
    uint8_t  cullMode = 3; // D3DCULL_CCW
    uint8_t  fillMode = 3; // D3DFILL_SOLID
    uint8_t  scissorEnable = 0;
    uint8_t  pad1 = 0;
    int32_t  depthBias = 0;
    float    slopeBias = 0.0f;

    bool operator==( const RasterStateKey& o ) const
    {
        // Compare all bytes like the other keys so the hash/compare bytes match; -0.0f and +0.0f stay distinct.
        return std::memcmp( this, &o, sizeof( *this ) ) == 0;
    }
};

struct SamplerStateKey
{
    uint8_t minFilter = 2; // LINEAR
    uint8_t magFilter = 2;
    uint8_t mipFilter = 2;
    uint8_t addrU = 1;     // WRAP
    uint8_t addrV = 1;
    uint8_t addrW = 1;
    uint8_t maxAniso = 1;
    uint8_t srgbTexture = 0;
    DWORD   borderColor = 0;
    DWORD   maxMipLevel = 0;      // D3DSAMP_MAXMIPLEVEL -> D3D11 MinLOD
    float   mipMapLodBias = 0.0f; // D3DSAMP_MIPMAPLODBIAS

    bool operator==( const SamplerStateKey& o ) const
    {
        return std::memcmp( this, &o, sizeof( *this ) ) == 0;
    }
};

// Size pinning stops a later field from adding 1, but equality must read the same bytes the hash reads.
static_assert( sizeof( BlendStateKey ) == 8, "BlendStateKey must stay free of padding to hash correctly" );
static_assert( sizeof( DepthStateKey ) == 16, "DepthStateKey must stay free of padding to hash correctly" );
static_assert( sizeof( RasterStateKey ) == 12, "RasterStateKey must stay free of padding to hash correctly" );
static_assert( sizeof( SamplerStateKey ) == 20, "SamplerStateKey must stay free of padding to hash correctly" );

struct PodHasher
{
    template <typename T>
    size_t operator()( const T& k ) const
    {
        return static_cast<size_t>( HashBytesFNV1a( &k, sizeof( k ) ) );
    }
};

// Every D3D9 state mapper answers with a real state when it meets a value it does not name. A substitution is a
// rendering difference the source did not ask for, so each mapper records its first fallback instead of letting
// the difference reach the screen unexplained. The mappers run on the render thread, so a plain flag is enough, and
// it never re-arms because a value outside the enumeration cannot start existing without a rebuild.
inline void NoteMapperFallback( bool& bAlreadyReported, const char* pWhat, unsigned long ulValue )
{
    if ( bAlreadyReported || g_pDebug == nullptr )
        return;
    try
    {
        std::ostringstream text;
        text << "MTA shader bridge: " << pWhat << " has no mapping for value " << ulValue
             << ", so the replay substitutes the state its fallback returns";
        if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
            bAlreadyReported = true;
    }
    catch ( ... )
    {
    }
}

// A D3D9 "both" factor names both slots in 1 enumerant; expanded before the key so it stays canonical, alpha inverted.
inline void ExpandD3D9BothBlendFactors( uint8_t& src, uint8_t& dst )
{
    if ( src == D3DBLEND_BOTHSRCALPHA )
    {
        src = D3DBLEND_SRCALPHA;
        dst = D3DBLEND_INVSRCALPHA;
    }
    else if ( src == D3DBLEND_BOTHINVSRCALPHA )
    {
        src = D3DBLEND_INVSRCALPHA;
        dst = D3DBLEND_SRCALPHA;
    }
}

// Device/compiler refusals are transient and die with the device; permanent negatives and successes stay until ReleaseAll.
struct CachedVSEntry
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11InputLayout*  il = nullptr;
    bool                transient = false;
    // Translation failures are retried on a bounded schedule rather than permanently suppressing the shader.
    bool                translationFailure = false;
    unsigned long long  retryFrame = 0;
    // One bit per vertex texture sampler stage (0-3) the translated shader uses; fixed-function paths use none.
    unsigned            samplerMask = 0u;
    MtaShaderConstantUsage constantUsage;
};

struct CachedPSEntry
{
    ID3D11PixelShader* ps = nullptr;
    bool               transient = false;
    bool               translationFailure = false;
    unsigned long long retryFrame = 0;
    // One bit per SV_Target slot the shader declares; the default names the single-target case until the compiled
    // shader is asked.
    unsigned           writesColorMask = 1u;
    // One bit per texture sampler stage (0-15) the translated shader uses; fixed-function paths keep bit 0.
    unsigned           samplerMask = 1u;
    MtaShaderConstantUsage constantUsage;
};

// Each regime is a pair: how much of the texture 1 hash covers, and how many record slots it occupies. Switching regime re-uploads everything.
constexpr uint32_t kManagedBandsAll      = 1u;
constexpr uint32_t kManagedBandsRotating = 16u;

struct MirroredTexEntry
{
    ID3D11Texture2D*          tex11 = nullptr;
    ID3D11ShaderResourceView* srv11 = nullptr;
    ID3D11ShaderResourceView* srv11Srgb = nullptr;
    IDirect3DSurface9*        sysSurf9 = nullptr;
    // Cached level-0 surface of a render-target 2D source, used by StretchRect and GetRenderTargetData without a per-frame level lookup.
    IDirect3DSurface9*        srcSurf9 = nullptr;
    UINT                      width = 0;
    UINT                      height = 0;
    D3DFORMAT                 fmt9 = D3DFMT_UNKNOWN;
    DXGI_FORMAT               fmt11 = DXGI_FORMAT_UNKNOWN;
    DWORD                     pool9 = 0;
    DWORD                     usage9 = 0;
    bool                      isCube = false;
    bool                      isDynamic = false;
    bool                      isManaged = false;
    UINT                      srcMipLevels = 1;
    bool                      mipAuto = false;
    // Levels the mirror holds, also the stride the subresource index needs. Later levels are filled by hand for formats without a chain.
    UINT                      mipMirror = 1;
    uint64_t                  abaToken = 0;
    bool                      hasAbaToken = false;
    uint64_t                  bandHashes[kManagedBandsRotating]{};
    bool                      hasBandHashes = false;
    uint64_t                  cubeBandHashes[6][kManagedBandsRotating]{};
    bool                      hasCubeBandHashes = false;
    // Records that the entry was examined this frame, not that the mirror matched: the rotating regime compares 1 band in 16.
    unsigned int              lastExaminedFrame = 0;
    // Frame in which the bridge last confirmed abaToken, so a repeated bind does not query the device again in the same frame.
    unsigned int              tokenCheckedFrame = 0;
    // Frame the entry was last served or created. The LRU floor reads it as an ordinal, since a long frame is not idle.
    unsigned int              lastUsedFrame = 0;
    // Wall-clock stamp of the same event, read by the idle prune: that window is a duration, so frames wont do.
    ULONGLONG                 lastUsedMs = 0;
    // Copy destination shared with Direct3D 11, held only where the device granted a shared mirror for a render target.
    IDirect3DSurface9*        shared9Surf = nullptr;
    // Validated source metadata, reused on a new frame only when the entry still names the same live object.
    D3DSURFACE_DESC           desc{};
    D3DRESOURCETYPE           resType = D3DRTYPE_TEXTURE;
    bool                      forceOpaque = false;
    bool                      isCompressed = false;
    uint8_t                   expandMode = 0;
    uint32_t                  blockBytes = 4;
    bool                      metadataValid = false;
    bool                      formatRejected = false;
    bool                      srgbViewUnavailable = false;
    bool                      defaultRefreshUnsupported = false;
};

// Bone matrices per skinned draw, set by the skin shader's own constant buffer and by every producer that fills it.
constexpr size_t kSkinBoneCount = 64u;
