// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridge.h"
#include "MtaBridge.h"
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
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>

namespace
{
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

    // The colour-output semantic is written in five places: the two detectors that classify a shader and the three
    // sites in the two generators that emit the declaration. Shader semantics compare without case, so a spelling
    // changed in one place would stop a detector matching the text a generator beside it produces, and the refusal
    // that rests on the match only ever weakens when that happens. Every one of the five reads this name: the detectors
    // compare against it, the PSOut generator emits it, and the fixed-function template carries the placeholder below,
    // which the synthesis substitutes for it.
    constexpr const char* kColorOutputSemantic = "SV_Target";
    constexpr const char* kColorOutputSemanticPlaceholder = "@SV_TARGET_SEMANTIC@";

    // Shader semantics compare without regard to case, so a generated name is matched the same way in both detectors.
    bool EqualsIgnoringCase( const char* left, const char* right )
    {
        if ( left == nullptr || right == nullptr )
            return false;
        while ( *left != '\0' && *right != '\0' )
        {
            if ( std::tolower( static_cast<unsigned char>( *left ) ) != std::tolower( static_cast<unsigned char>( *right ) ) )
                return false;
            ++left;
            ++right;
        }
        return *left == *right;
    }

    bool ContainsIgnoringCase( const std::string& text, const std::string& needle )
    {
        if ( needle.empty() || text.size() < needle.size() )
            return false;
        for ( size_t start = 0; start + needle.size() <= text.size(); ++start )
        {
            size_t offset = 0;
            while ( offset < needle.size() &&
                    std::tolower( static_cast<unsigned char>( text[start + offset] ) ) ==
                    std::tolower( static_cast<unsigned char>( needle[offset] ) ) )
                ++offset;
            if ( offset == needle.size() )
                return true;
        }
        return false;
    }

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

    // IDirect3DVertexShader9 / IDirect3DPixelShader9 COM vtable slot.
    constexpr size_t kShader9SlotGetFunction = 4;

    // Texture COM slots from d3d9.h: the 2 interfaces share 0..20, covered by the span check for the 3 calls below.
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

    bool MtaShaderBridgeDebugError( const char* pText )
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

    bool MtaShaderBridgeDebugRecord( const char* pText )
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

    uint64_t HashBytesFNV1a( const void* pData, size_t size, uint64_t seed = 14695981039346656037ULL )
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

    bool IsReadableMem( uintptr_t addr, size_t size )
    {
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
    unsigned int g_validationEpoch = 1;

    // Split between queries taken and reused. BeginFrame's reporting interval clears both.
    unsigned long long g_spanProofsTaken = 0;
    unsigned long long g_spanProofsReused = 0;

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
    SBridgeCost g_bridgeCost;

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

    SValidatedObject g_validatedObjects[kValidatedSlots];

    // Folds address bits in, not just the low few: pool blocks share a stride, so masking would map 1 class onto 1 slot.
    SValidatedObject& ClaimValidated( const void* pSubject, unsigned int frame )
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
    bool IsObjectSpanReadable( const void* pSubject, size_t spanBytes, unsigned int frame )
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
        slot.objectSpan = IsReadableMem( base, spanBytes ) ? SValidatedObject::ESpan::Readable
                                                           : SValidatedObject::ESpan::Unreadable;
        return slot.objectSpan == SValidatedObject::ESpan::Readable;
    }

    // Proves the table entries this file calls. Kept apart from the object span so a caller reading only fields is never refused.
    const uintptr_t* ReadMethodTable( const void* pSubject, size_t objectSpanBytes, size_t uiLastSlot,
                                      unsigned int frame )
    {
        if ( !IsObjectSpanReadable( pSubject, objectSpanBytes, frame ) )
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
        slot.tableSpan = IsReadableMem( reinterpret_cast<uintptr_t>( vtbl ), tableSpanBytes )
                             ? SValidatedObject::ESpan::Readable
                             : SValidatedObject::ESpan::Unreadable;
        if ( slot.tableSpan == SValidatedObject::ESpan::Readable )
            slot.pVtbl = vtbl;
        return slot.pVtbl;
    }

    float DwordToFloat( DWORD dw )
    {
        float f = 0.0f;
        std::memcpy( &f, &dw, sizeof( float ) );
        return f;
    }

    void RwMatrixToD3DMATRIX( const RwMatrix* pRw, D3DMATRIX& out )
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

    struct alignas( 16 ) MtaPSConstantsCB
    {
        float    pc[224][4];
        int      pi[16][4];
        uint32_t pbMask[4];
        float    tfactor[4];
        uint32_t alphaMeta[4]; // x: enable, y: cmpFunc, z: asuint(alphaRef), w: reserved, read by no shader here
        uint32_t ffStage0[4];  // x: colorOp, y: colorArg1, z: colorArg2, w: hasTex0
        uint32_t ffStage1[4];  // x: alphaOp, y: alphaArg1, z: alphaArg2, w: reserved
    };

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
        uint8_t pad = 0;
        DWORD   borderColor = 0;

        bool operator==( const SamplerStateKey& o ) const
        {
            return std::memcmp( this, &o, sizeof( *this ) ) == 0;
        }
    };

    // Size pinning stops a later field from adding 1, but equality must read the same bytes the hash reads.
    static_assert( sizeof( BlendStateKey ) == 8, "BlendStateKey must stay free of padding to hash correctly" );
    static_assert( sizeof( DepthStateKey ) == 16, "DepthStateKey must stay free of padding to hash correctly" );
    static_assert( sizeof( RasterStateKey ) == 12, "RasterStateKey must stay free of padding to hash correctly" );
    static_assert( sizeof( SamplerStateKey ) == 12, "SamplerStateKey must stay free of padding to hash correctly" );

    struct PodHasher
    {
        template <typename T>
        size_t operator()( const T& k ) const
        {
            return static_cast<size_t>( HashBytesFNV1a( &k, sizeof( k ) ) );
        }
    };

    // Every mapper below answers with a real state when it meets a value it does not name. A substitution is a
    // rendering difference the source did not ask for, so each mapper records its first fallback instead of letting
    // the difference reach the screen unexplained. The mappers run on the render thread, so a plain flag is enough, and
    // it never re-arms because a value outside the enumeration cannot start existing without a rebuild.
    void NoteMapperFallback( bool& bAlreadyReported, const char* pWhat, unsigned long ulValue )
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
    void ExpandD3D9BothBlendFactors( uint8_t& src, uint8_t& dst )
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

    D3D11_BLEND MapD3D9Blend( DWORD b, bool isAlpha )
    {
        switch ( b )
        {
            case D3DBLEND_ZERO:         return D3D11_BLEND_ZERO;
            case D3DBLEND_ONE:          return D3D11_BLEND_ONE;
            // One D3D9 factor drives both slots of the DXGI blend state: a factor that names a channel applies to
            // whichever channel the slot blends, so the alpha slot takes the _ALPHA spelling of the same factor.
            case D3DBLEND_SRCCOLOR:     return isAlpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
            case D3DBLEND_INVSRCCOLOR:  return isAlpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
            case D3DBLEND_SRCALPHA:     return D3D11_BLEND_SRC_ALPHA;
            case D3DBLEND_INVSRCALPHA:  return D3D11_BLEND_INV_SRC_ALPHA;
            case D3DBLEND_DESTALPHA:    return D3D11_BLEND_DEST_ALPHA;
            case D3DBLEND_INVDESTALPHA: return D3D11_BLEND_INV_DEST_ALPHA;
            case D3DBLEND_DESTCOLOR:    return isAlpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
            case D3DBLEND_INVDESTCOLOR: return isAlpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
            case D3DBLEND_SRCALPHASAT:  return D3D11_BLEND_SRC_ALPHA_SAT;
            // One factor colour serves both the colour and the alpha slot, so the alpha flag does not split these.
            case D3DBLEND_BLENDFACTOR: return D3D11_BLEND_BLEND_FACTOR;
            case D3DBLEND_INVBLENDFACTOR: return D3D11_BLEND_INV_BLEND_FACTOR;
            default:
            {
                // Both-slot factors are expanded before this point, so a value here is one the table does not cover.
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 blend factor mapper", b );
                return D3D11_BLEND_ONE;
            }
        }
    }

    D3D11_BLEND_OP MapD3D9BlendOp( DWORD op )
    {
        switch ( op )
        {
            case D3DBLENDOP_ADD:         return D3D11_BLEND_OP_ADD;
            case D3DBLENDOP_SUBTRACT:    return D3D11_BLEND_OP_SUBTRACT;
            case D3DBLENDOP_REVSUBTRACT: return D3D11_BLEND_OP_REV_SUBTRACT;
            case D3DBLENDOP_MIN:         return D3D11_BLEND_OP_MIN;
            case D3DBLENDOP_MAX:         return D3D11_BLEND_OP_MAX;
            default:
            {
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 blend operation mapper", op );
                return D3D11_BLEND_OP_ADD;
            }
        }
    }

    // The D3D9 disassembler prints specials in the old MSVC form, 1.#INF and 1.#IND, which is not a valid HLSL
    // literal and makes the whole translation fail to compile. They are rebuilt from their bit patterns instead.
    std::string BuildD3D9FloatLiteral( const std::string& token )
    {
        if ( token.find( '#' ) == std::string::npos )
            return "float(" + token + ")";

        if ( token.find( "INF" ) != std::string::npos )
            return ( !token.empty() && token[0] == '-' ) ? "asfloat(0xFF800000u)" : "asfloat(0x7F800000u)";

        // Indefinite, quiet and signalling NaN all collapse onto the quiet NaN pattern.
        return "asfloat(0x7FC00000u)";
    }

    D3D11_COMPARISON_FUNC MapD3D9DepthFunc( DWORD cmp, bool reversedZ )
    {
        switch ( cmp )
        {
            case D3DCMP_NEVER:        return D3D11_COMPARISON_NEVER;
            case D3DCMP_LESS:         return reversedZ ? D3D11_COMPARISON_GREATER : D3D11_COMPARISON_LESS;
            case D3DCMP_EQUAL:        return D3D11_COMPARISON_EQUAL;
            case D3DCMP_LESSEQUAL:    return reversedZ ? D3D11_COMPARISON_GREATER_EQUAL : D3D11_COMPARISON_LESS_EQUAL;
            case D3DCMP_GREATER:      return reversedZ ? D3D11_COMPARISON_LESS : D3D11_COMPARISON_GREATER;
            case D3DCMP_NOTEQUAL:     return D3D11_COMPARISON_NOT_EQUAL;
            case D3DCMP_GREATEREQUAL: return reversedZ ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_GREATER_EQUAL;
            case D3DCMP_ALWAYS:       return D3D11_COMPARISON_ALWAYS;
            default:
            {
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 depth comparison mapper", cmp );
                return reversedZ ? D3D11_COMPARISON_GREATER_EQUAL : D3D11_COMPARISON_LESS_EQUAL;
            }
        }
    }

    // Mapped by name rather than by ordinal. The two op sets happen to share their current numbering, and relying on
    // that would make the translation follow whichever set changes first.
    D3D11_STENCIL_OP MapD3D9StencilOp( uint8_t op )
    {
        switch ( op )
        {
            case D3DSTENCILOP_KEEP:    return D3D11_STENCIL_OP_KEEP;
            case D3DSTENCILOP_ZERO:    return D3D11_STENCIL_OP_ZERO;
            case D3DSTENCILOP_REPLACE: return D3D11_STENCIL_OP_REPLACE;
            case D3DSTENCILOP_INCRSAT: return D3D11_STENCIL_OP_INCR_SAT;
            case D3DSTENCILOP_DECRSAT: return D3D11_STENCIL_OP_DECR_SAT;
            case D3DSTENCILOP_INVERT:  return D3D11_STENCIL_OP_INVERT;
            case D3DSTENCILOP_INCR:    return D3D11_STENCIL_OP_INCR;
            case D3DSTENCILOP_DECR:    return D3D11_STENCIL_OP_DECR;
            default:
            {
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 stencil operation mapper", op );
                return D3D11_STENCIL_OP_KEEP;
            }
        }
    }

    D3D11_TEXTURE_ADDRESS_MODE MapD3D9Address( DWORD a )
    {
        switch ( a )
        {
            case D3DTADDRESS_WRAP:       return D3D11_TEXTURE_ADDRESS_WRAP;
            case D3DTADDRESS_MIRROR:     return D3D11_TEXTURE_ADDRESS_MIRROR;
            case D3DTADDRESS_CLAMP:      return D3D11_TEXTURE_ADDRESS_CLAMP;
            case D3DTADDRESS_BORDER:     return D3D11_TEXTURE_ADDRESS_BORDER;
            case D3DTADDRESS_MIRRORONCE: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
            default:
            {
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 texture address mapper", a );
                return D3D11_TEXTURE_ADDRESS_WRAP;
            }
        }
    }

    D3D11_FILTER MapD3D9Filter( uint8_t minF, uint8_t magF, uint8_t mipF )
    {
        const bool aniso = ( minF == D3DTEXF_ANISOTROPIC || magF == D3DTEXF_ANISOTROPIC );
        if ( aniso )
            return D3D11_FILTER_ANISOTROPIC;
        const int code = ( ( minF >= D3DTEXF_LINEAR ) ? 4 : 0 ) |
                         ( ( magF >= D3DTEXF_LINEAR ) ? 2 : 0 ) |
                         ( ( mipF >= D3DTEXF_LINEAR ) ? 1 : 0 );
        switch ( code )
        {
            case 0: return D3D11_FILTER_MIN_MAG_MIP_POINT;
            case 1: return D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR;
            case 2: return D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT;
            case 3: return D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR;
            case 4: return D3D11_FILTER_MIN_LINEAR_MAG_MIP_POINT;
            case 5: return D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
            case 6: return D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            case 7: return D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            default:
            {
                // The three flags above build a code in 0..7, so this branch is unreachable while that layout holds.
                // It stays because a filter mode outside the four D3D9 enumerates folds into the same bits as a linear
                // one, and that coincidence is the only reason the substitution below looks correct.
                static bool bFallbackReported = false;
                NoteMapperFallback( bFallbackReported, "the D3D9 texture filter mapper", static_cast<unsigned long>( code ) );
                return D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            }
        }
    }

    // SM2 / SM3 Disassembly to SM4 HLSL Translator
    std::string TrimWhitespace( const std::string& s )
    {
        const size_t a = s.find_first_not_of( " \t\r\n" );
        if ( a == std::string::npos )
            return std::string();
        const size_t b = s.find_last_not_of( " \t\r\n" );
        return s.substr( a, b - a + 1 );
    }

    std::string ToLowerAscii( std::string s )
    {
        for ( char& ch : s )
        {
            if ( ch >= 'A' && ch <= 'Z' )
                ch = static_cast<char>( ch - 'A' + 'a' );
        }
        return s;
    }

    std::vector<std::string> SplitOperands( const std::string& s )
    {
        std::vector<std::string> out;
        size_t start = 0;
        int bracketDepth = 0;
        for ( size_t i = 0; i < s.size(); ++i )
        {
            if ( s[i] == '[' ) ++bracketDepth;
            else if ( s[i] == ']' && bracketDepth > 0 ) --bracketDepth;
            else if ( s[i] == ',' && bracketDepth == 0 )
            {
                out.push_back( TrimWhitespace( s.substr( start, i - start ) ) );
                start = i + 1;
            }
        }
        if ( start < s.size() )
        {
            std::string tail = TrimWhitespace( s.substr( start ) );
            if ( !tail.empty() )
                out.push_back( tail );
        }
        return out;
    }

    std::string ExpandSwizzle4( std::string swz )
    {
        if ( swz.empty() )
            return "xyzw";
        if ( swz.size() > 4 )
            swz.resize( 4 );
        while ( swz.size() < 4 )
            swz.push_back( swz.back() );
        return swz;
    }

    struct AsmTranslatorState
    {
        bool isPixelShader = false;
        int  shaderMajor = 2;
        int  vertexFormat = 0;
        bool usesAddressReg = false;
        bool usesVPos = false;
        bool usesVFace = false;
        bool writesDepth = false;
        // Bit N is set when the D3D9 body writes oCN, so the generated PSOut only declares the extra render targets
        // the shader actually fills.
        unsigned writesColorMask = 0;
        int  branchDepth = 0;

        enum class ESamplerKind { S2D = 0, SCube = 1, SVolume = 2 };
        ESamplerKind samplerKinds[16]{};
        bool         samplerUsed[16]{};

        // Semantic map for SM3 VS/PS numbered vN / oN registers.
        std::unordered_map<int, std::string> vsInSemantic;  // vN -> HLSL expr
        std::unordered_map<int, std::string> vsOutTarget;   // oN -> MtaStageIO member
        std::unordered_map<int, std::string> psInSemantic;  // vN -> HLSL expr

        std::unordered_map<int, std::string> defFloatConsts; // cN -> float4(...)
        std::unordered_map<int, std::string> defIntConsts;   // iN -> int4(...)
        std::unordered_map<int, std::string> defBoolConsts;  // bN -> bool

        int tempCounter = 0;
        std::string NextTmp() { return "_t" + std::to_string( tempCounter++ ); }

        std::string MapSemanticExprVS( const std::string& semUpper, int idx ) const
        {
            if ( semUpper == "POSITION" || semUpper == "POSITIONT" )
            {
                if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
                    return "_skinPos";
                return "float4(i.pos, 1.0f)";
            }
            if ( semUpper == "NORMAL" )
            {
                if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
                    return "float4(_skinNormal, 0.0f)";
                return "float4(i.normal, 0.0f)";
            }
            if ( semUpper == "COLOR" )
            {
                if ( idx == 0 )
                    return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Im3D ) ) ? "i.color.zyxw" : "i.color";
                return "float4(1.0f, 1.0f, 1.0f, 1.0f)";
            }
            if ( semUpper == "TEXCOORD" )
            {
                if ( idx == 0 ) return "float4(i.tex0, 0.0f, 0.0f)";
                if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) )
                {
                    if ( idx == 1 ) return "float4(i.tex1, 0.0f)";
                    if ( idx == 2 ) return "float4(i.tex2, 0.0f)";
                }
                return "float4(0.0f, 0.0f, 0.0f, 0.0f)";
            }
            if ( semUpper == "TANGENT" )
                return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) ) ? "float4(i.tex1, 0.0f)" : "float4(1.0f, 0.0f, 0.0f, 0.0f)";
            if ( semUpper == "BINORMAL" )
                return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) ) ? "float4(i.tex2, 0.0f)" : "float4(0.0f, 1.0f, 0.0f, 0.0f)";
            if ( semUpper == "BLENDWEIGHT" )
                return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) ) ? "i.weights" : "float4(1.0f, 0.0f, 0.0f, 0.0f)";
            if ( semUpper == "BLENDINDICES" )
                return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) ) ? "float4(i.bones)" : "float4(0.0f, 0.0f, 0.0f, 0.0f)";
            return "float4(0.0f, 0.0f, 0.0f, 0.0f)";
        }

        std::string MapStageField( const std::string& semUpper, int idx ) const
        {
            if ( semUpper == "POSITION" || semUpper == "POSITIONT" )
                return "o.svPos";
            if ( semUpper == "COLOR" )
            {
                const int clamped = ( idx >= 0 && idx < 2 ) ? idx : 0;
                return "o.col[" + std::to_string( clamped ) + "]";
            }
            if ( semUpper == "TEXCOORD" )
            {
                const int clamped = ( idx >= 0 && idx < 8 ) ? idx : 7;
                return "o.tex[" + std::to_string( clamped ) + "]";
            }
            if ( semUpper == "NORMAL" )
                return "o.tex[8]";
            if ( semUpper == "TANGENT" )
                return "o.tex[9]";
            if ( semUpper == "BINORMAL" )
                return "o.tex[10]";
            if ( semUpper == "FOG" )
                return "o.tex[11]";
            if ( semUpper == "PSIZE" )
                return "o.tex[12]";
            return "o.tex[7]";
        }

        std::string MapPSInputExpr( const std::string& semUpper, int idx )
        {
            if ( semUpper == "POSITION" || semUpper == "VPOS" )
            {
                usesVPos = true;
                return "float4(floor(i.svPos.xy), 0.0f, 1.0f)";
            }
            if ( semUpper == "VFACE" )
            {
                usesVFace = true;
                return "float4(_faceSign, _faceSign, _faceSign, _faceSign)";
            }
            if ( semUpper == "COLOR" )
            {
                const int clamped = ( idx >= 0 && idx < 2 ) ? idx : 0;
                return "i.col[" + std::to_string( clamped ) + "]";
            }
            if ( semUpper == "TEXCOORD" )
            {
                const int clamped = ( idx >= 0 && idx < 8 ) ? idx : 7;
                return "i.tex[" + std::to_string( clamped ) + "]";
            }
            if ( semUpper == "NORMAL" )
                return "i.tex[8]";
            if ( semUpper == "TANGENT" )
                return "i.tex[9]";
            if ( semUpper == "BINORMAL" )
                return "i.tex[10]";
            if ( semUpper == "FOG" )
                return "i.tex[11]";
            if ( semUpper == "PSIZE" )
                return "i.tex[12]";
            return "i.tex[7]";
        }

        static size_t FindSwizzleDotOutsideBrackets( const std::string& s )
        {
            int depth = 0;
            for ( size_t i = 0; i < s.size(); ++i )
            {
                if ( s[i] == '[' ) ++depth;
                else if ( s[i] == ']' && depth > 0 ) --depth;
                else if ( s[i] == '.' && depth == 0 ) return i;
            }
            return std::string::npos;
        }

        bool ParseRegisterBase( const std::string& tokLower, bool isDest, std::string& outBase, std::string& outSwizzle )
        {
            std::string reg = tokLower;
            const size_t dotPos = FindSwizzleDotOutsideBrackets( reg );
            if ( dotPos != std::string::npos )
            {
                outSwizzle = reg.substr( dotPos + 1 );
                reg = reg.substr( 0, dotPos );
            }
            else
            {
                outSwizzle.clear();
            }

            // Relative addressing forms: c[a0.x + 12], c12[a0.x], c[a0.x]
            const size_t brOpen = reg.find( '[' );
            if ( brOpen != std::string::npos )
            {
                usesAddressReg = true;
                const size_t brClose = reg.find( ']', brOpen );
                if ( brClose == std::string::npos )
                    return false;
                std::string prefix = reg.substr( 0, brOpen );
                std::string inside = reg.substr( brOpen + 1, brClose - brOpen - 1 );
                int baseOffset = 0;
                if ( prefix.size() > 1 && prefix[0] == 'c' )
                    baseOffset = std::atoi( prefix.c_str() + 1 );
                auto isPureUnsignedInt = []( const std::string& tok ) -> bool
                {
                    if ( tok.empty() )
                        return false;
                    for ( char ch : tok )
                    {
                        if ( !std::isdigit( static_cast<unsigned char>( ch ) ) )
                            return false;
                    }
                    return true;
                };

                std::string indexExpr;
                const size_t plusPos = inside.find( '+' );
                const size_t minusPos = ( plusPos == std::string::npos ) ? inside.find( '-' ) : std::string::npos;
                if ( plusPos != std::string::npos )
                {
                    const std::string lhs = TrimWhitespace( inside.substr( 0, plusPos ) );
                    const std::string rhs = TrimWhitespace( inside.substr( plusPos + 1 ) );
                    if ( isPureUnsignedInt( rhs ) )
                    {
                        baseOffset += std::atoi( rhs.c_str() );
                        indexExpr = lhs;
                    }
                    else if ( isPureUnsignedInt( lhs ) )
                    {
                        baseOffset += std::atoi( lhs.c_str() );
                        indexExpr = rhs;
                    }
                    else
                    {
                        indexExpr = TrimWhitespace( inside );
                    }
                }
                else if ( minusPos != std::string::npos && minusPos > 0 )
                {
                    const std::string lhs = TrimWhitespace( inside.substr( 0, minusPos ) );
                    const std::string rhs = TrimWhitespace( inside.substr( minusPos + 1 ) );
                    if ( isPureUnsignedInt( rhs ) )
                    {
                        baseOffset -= std::atoi( rhs.c_str() );
                        indexExpr = lhs;
                    }
                    else
                    {
                        indexExpr = TrimWhitespace( inside );
                    }
                }
                else
                {
                    indexExpr = TrimWhitespace( inside );
                }
                // Replace a0.<comp> (or a0) with int index clamped cleanly to constant table size.
                std::string idxTerm = indexExpr;
                const size_t a0Pos = indexExpr.find( "a0" );
                if ( a0Pos != std::string::npos )
                {
                    char comp = 'x';
                    const size_t dotA0 = indexExpr.find( '.', a0Pos + 2 );
                    if ( dotA0 != std::string::npos && dotA0 + 1 < indexExpr.size() )
                    {
                        const char c = indexExpr[dotA0 + 1];
                        if ( c == 'x' || c == 'y' || c == 'z' || c == 'w' )
                            comp = c;
                    }
                    idxTerm = std::string( "_a0." ) + comp;
                }
                const std::string offsetSuffix = ( baseOffset >= 0 )
                    ? ( " + " + std::to_string( baseOffset ) )
                    : ( " - " + std::to_string( -baseOffset ) );
                outBase = std::string( isPixelShader ? "_pc" : "_vc" ) + "[clamp((" + idxTerm + ")" + offsetSuffix + ", 0, " +
                          ( isPixelShader ? "223" : "255" ) + ")]";
                return true;
            }

            if ( reg == "vpos" )
            {
                usesVPos = true;
                outBase = "float4(floor(i.svPos.xy), 0.0f, 1.0f)";
                return true;
            }
            if ( reg == "vface" )
            {
                usesVFace = true;
                outBase = "float4(_faceSign, _faceSign, _faceSign, _faceSign)";
                return true;
            }
            if ( reg == "opos" ) { outBase = "o.svPos"; return true; }
            if ( reg == "ofog" ) { outBase = "_oFog"; return true; }
            if ( reg == "opts" ) { outBase = "_oPts"; return true; }
            if ( reg == "odepth" ) { writesDepth = true; outBase = "_oDepth"; return true; }
            if ( reg == "a0" ) { usesAddressReg = true; outBase = "_a0"; return true; }
            if ( reg == "p0" ) { outBase = "_p0"; return true; }

            if ( reg.size() >= 2 && reg[0] == 'r' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                outBase = "_r" + std::to_string( idx );
                return idx >= 0 && idx < 32;
            }
            if ( reg.size() >= 2 && reg[0] == 'c' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                auto it = defFloatConsts.find( idx );
                if ( it != defFloatConsts.end() )
                    outBase = it->second;
                else
                    outBase = std::string( isPixelShader ? "pc[" : "vc[" ) + std::to_string( idx ) + "]";
                return true;
            }
            if ( reg.size() >= 2 && reg[0] == 'i' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                auto it = defIntConsts.find( idx );
                if ( it != defIntConsts.end() )
                    outBase = it->second;
                else
                    outBase = std::string( isPixelShader ? "pi[" : "vi[" ) + std::to_string( idx ) + "]";
                return true;
            }
            if ( reg.size() >= 2 && reg[0] == 'b' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                // A boolean register is swizzled like any other operand downstream, so the expression has to carry
                // four lanes. A scalar here turned every swizzled use into an invalid subscript on the bool.
                auto it = defBoolConsts.find( idx );
                if ( it != defBoolConsts.end() )
                    outBase = it->second;
                else
                    outBase = std::string( "(((" ) +
                              std::string( isPixelShader ? "pbMask" : "vbMask" ) + ".x & (1u << " +
                              std::to_string( idx ) + ")) != 0) ? float4(1.0, 1.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0))";
                return true;
            }
            if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 'c' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 2 );
                if ( idx >= 0 && idx < 4 )
                    writesColorMask |= ( 1u << idx );
                outBase = "_oC" + std::to_string( idx );
                return idx >= 0 && idx < 4;
            }
            if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 't' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 2 );
                outBase = "o.tex[" + std::to_string( idx ) + "]";
                return idx >= 0 && idx < 10;
            }
            if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 'd' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 2 );
                outBase = "o.col[" + std::to_string( idx ) + "]";
                return idx >= 0 && idx < 2;
            }
            if ( reg.size() >= 2 && reg[0] == 'o' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                auto it = vsOutTarget.find( idx );
                if ( it != vsOutTarget.end() )
                    outBase = it->second;
                else
                    outBase = ( idx == 0 ) ? "o.svPos" : ( "o.tex[" + std::to_string( (std::min)( idx - 1, 9 ) ) + "]" );
                return true;
            }
            if ( reg.size() >= 2 && reg[0] == 't' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                outBase = "i.tex[" + std::to_string( idx ) + "]";
                return idx >= 0 && idx < 10;
            }
            if ( reg.size() >= 2 && reg[0] == 'v' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                if ( !isPixelShader )
                {
                    auto it = vsInSemantic.find( idx );
                    outBase = ( it != vsInSemantic.end() ) ? it->second : "float4(0.0f, 0.0f, 0.0f, 0.0f)";
                }
                else
                {
                    auto it = psInSemantic.find( idx );
                    if ( it != psInSemantic.end() )
                        outBase = it->second;
                    else
                        outBase = "i.col[" + std::to_string( ( idx < 2 ) ? idx : 0 ) + "]";
                }
                return true;
            }
            if ( reg.size() >= 2 && reg[0] == 's' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                if ( idx >= 0 && idx < 16 )
                    samplerUsed[idx] = true;
                outBase = std::to_string( idx );
                return idx >= 0 && idx < 16;
            }
            return false;
        }

        bool ParseSource( const std::string& rawTok, std::string& outExpr )
        {
            std::string tok = ToLowerAscii( TrimWhitespace( rawTok ) );
            bool neg = false;
            bool oneMinus = false;
            bool isAbs = false;
            bool isBias = false;
            bool isBx2 = false;

            if ( tok.rfind( "1-", 0 ) == 0 )
            {
                oneMinus = true;
                tok = tok.substr( 2 );
            }
            if ( !tok.empty() && tok[0] == '-' )
            {
                neg = true;
                tok = tok.substr( 1 );
            }

            // Strip register modifiers (_abs, _bias, _bx2) before swizzle dot if present.
            const size_t dotPos = FindSwizzleDotOutsideBrackets( tok );
            std::string preDot = ( dotPos == std::string::npos ) ? tok : tok.substr( 0, dotPos );
            std::string postDot = ( dotPos == std::string::npos ) ? std::string() : tok.substr( dotPos );

            auto stripSuffix = [&preDot]( const char* suffix ) -> bool
            {
                const size_t len = std::strlen( suffix );
                if ( preDot.size() > len && preDot.compare( preDot.size() - len, len, suffix ) == 0 )
                {
                    preDot.erase( preDot.size() - len );
                    return true;
                }
                return false;
            };
            isAbs  = stripSuffix( "_abs" );
            isBias = stripSuffix( "_bias" );
            isBx2  = stripSuffix( "_bx2" );

            std::string base, swz;
            if ( !ParseRegisterBase( preDot + postDot, false, base, swz ) )
                return false;

            const std::string swz4 = ExpandSwizzle4( swz );
            std::string val = "(" + base + ")." + swz4;
            if ( isBias )   val = "(" + val + " - 0.5f)";
            if ( isBx2 )    val = "(" + val + " * 2.0f - 1.0f)";
            if ( isAbs )    val = "abs(" + val + ")";
            if ( neg )      val = "(-" + val + ")";
            if ( oneMinus ) val = "(1.0f - " + val + ")";
            outExpr = val;
            return true;
        }

        bool EmitWrite( std::ostringstream& os, const std::string& rawDst, const std::string& rhsFloat4Expr,
                        bool sat, float shiftScale )
        {
            std::string tok = ToLowerAscii( TrimWhitespace( rawDst ) );
            std::string base, mask;
            if ( !ParseRegisterBase( tok, true, base, mask ) )
                return false;

            std::string scaled = rhsFloat4Expr;
            if ( shiftScale != 1.0f )
                scaled = "((" + scaled + ") * " + std::to_string( shiftScale ) + "f)";
            if ( sat )
                scaled = "saturate(" + scaled + ")";

            if ( base == "_oDepth" )
            {
                os << "    _oDepth = (" << scaled << ").x;\n";
                return true;
            }
            if ( base == "_oFog" || base == "_oPts" )
            {
                // Fog and point size are declared on the generated output but nothing downstream consumes them: the
                // forward pipeline computes fog from the same depth the shader writes, and point size has no D3D11
                // equivalent. The write is dropped rather than routed somewhere the value would not be read, and a
                // shader that relies on either declares it through the supported route instead.
                return true;
            }
            if ( base == "_a0" )
            {
                if ( mask.empty() ) mask = "xyzw";
                os << "    _a0." << mask << " = int4(round(" << scaled << "))." << mask << ";\n";
                return true;
            }
            if ( mask.empty() )
                os << "    " << base << " = (" << scaled << ");\n";
            else
                os << "    " << base << "." << mask << " = (" << scaled << ")." << mask << ";\n";
            return true;
        }
    };

    const char* const kSharedStageStructsHLSL = R"(
struct MtaStageIO
{
    float4 svPos  : SV_Position;
    // 0-7 are TEXCOORD0-7, 8 normal, 9 tangent, 10 binormal, 11 fog, 12 point size. Each gets its own slot so a
    // shader that carries normals and tangents together does not have one overwrite the other.
    float4 tex[13] : TEXCOORD0;
    float4 col[2]  : COLOR0;
};
)";

    std::string BuildVSInputStructHLSL( int vertexFormat )
    {
        if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
        {
            return R"(
cbuffer SkinningInfoBuffer : register(b3)
{
    float4x3 maConstBoneWorld[64];
    float4x3 maConstBoneWorldPrev[64];
};
struct VSIn
{
    float3 pos     : POSITION0;
    float3 normal  : NORMAL0;
    float2 tex0    : TEXCOORD0;
    float4 color   : COLOR0;
    float4 weights : WEIGHTS0;
    uint4  bones   : BONES0;
};
)";
        }
        if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Im3D ) )
        {
            return R"(
struct VSIn
{
    float3 pos    : POSITION0;
    float3 normal : NORMAL0;
    float4 color  : COLOR0;
    float2 tex0   : TEXCOORD0;
};
)";
        }
        return R"(
struct VSIn
{
    float3 pos    : POSITION0;
    float3 normal : NORMAL0;
    float2 tex0   : TEXCOORD0;
    float4 color  : COLOR0;
    float3 tex1   : TEXCOORD1;
    float3 tex2   : TEXCOORD2;
};
)";
    }

    const char* const kMtaVSConstantsHLSL = R"(
cbuffer MtaVSConstants : register(b13)
{
    float4   vc[256];
    int4     vi[16];
    uint4    vbMask;
    row_major float4x4 worldMat;
    row_major float4x4 viewMat;
    row_major float4x4 projMat;
    row_major float4x4 texMat0;
    float4   matDiffuse;
    float4   ffControl;
};
)";

    const char* const kMtaPSConstantsHLSL = R"(
cbuffer MtaPSConstants : register(b13)
{
    float4   pc[224];
    int4     pi[16];
    uint4    pbMask;
    float4   tfactor;
    uint4    alphaMeta;
    uint4    ffStage0;
    uint4    ffStage1;
};

void MtaApplyAlphaTest(float a)
{
    if (alphaMeta.x == 0u) return;
    float refVal = asfloat(alphaMeta.z);
    uint fn = alphaMeta.y;
    bool keepPixel = true;
    if      (fn == 1u) keepPixel = false;
    else if (fn == 2u) keepPixel = (a < refVal);
    else if (fn == 3u) keepPixel = (abs(a - refVal) <= (0.5f / 255.0f));
    else if (fn == 4u) keepPixel = (a <= refVal);
    else if (fn == 5u) keepPixel = (a > refVal);
    else if (fn == 6u) keepPixel = (abs(a - refVal) > (0.5f / 255.0f));
    else if (fn == 7u) keepPixel = (a >= refVal);
    if (!keepPixel) discard;
}
)";
} // namespace

// Static translation and depth-bias helpers
void CMtaShaderBridge::ConvertD3D9DepthBiasToReversedZDX11( float  d3d9DepthBias,
                                                            float  d3d9SlopeBias,
                                                            int&   outDx11DepthBias,
                                                            float& outDx11SlopeBias )
{
    outDx11SlopeBias = ( d3d9SlopeBias == 0.0f ) ? 0.0f : -d3d9SlopeBias;
    const double scaled = -static_cast<double>( d3d9DepthBias ) * 16777216.0;
    const double clamped = ( scaled < -1000000.0 ) ? -1000000.0 : ( scaled > 1000000.0 ? 1000000.0 : scaled );
    outDx11DepthBias = static_cast<int>( std::llround( clamped ) );
}

bool CMtaShaderBridge::SynthesizeFixedFunctionHLSL( bool isPixelShader, int vertexFormat, std::string& outHlsl )
{
    std::ostringstream os;
    os << kSharedStageStructsHLSL;
    if ( !isPixelShader )
    {
        os << BuildVSInputStructHLSL( vertexFormat );
        os << kMtaVSConstantsHLSL;
        os << "MtaStageIO main(VSIn i)\n{\n    MtaStageIO o = (MtaStageIO)0;\n";
        if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
        {
            os << "    float4x3 _boneMat = maConstBoneWorld[i.bones.x] * i.weights.x +\n"
                  "                        maConstBoneWorld[i.bones.y] * i.weights.y +\n"
                  "                        maConstBoneWorld[i.bones.z] * i.weights.z +\n"
                  "                        maConstBoneWorld[i.bones.w] * i.weights.w;\n"
                  "    float4 _posLocal = float4(mul(float4(i.pos, 1.0f), _boneMat).xyz, 1.0f);\n";
        }
        else
        {
            os << "    float4 _posLocal = float4(i.pos, 1.0f);\n";
        }
        os << "    float4 _posW = mul(_posLocal, worldMat);\n"
              "    float4 _posV = mul(_posW, viewMat);\n"
              "    o.svPos = mul(_posV, projMat);\n"
              "    float4 _inCol = " << ( vertexFormat == static_cast<int>( EMtaVertexFormat::Im3D ) ? "i.color.zyxw" : "i.color" ) << ";\n"
              "    o.col[0] = float4(_inCol.rgb * matDiffuse.rgb, _inCol.a * matDiffuse.a);\n"
              "    o.col[1] = float4(0.0f, 0.0f, 0.0f, 0.0f);\n"
              "    float4 _uv0 = float4(i.tex0, 0.0f, 1.0f);\n"
              "    if (ffControl.y > 0.5f)\n"
              "        _uv0 = mul(_uv0, texMat0);\n"
              "    o.tex[0] = float4(_uv0.xy, 0.0f, 1.0f);\n"
              "    return o;\n}\n";
    }
    else
    {
        // One stage. The capture records up to eight D3D9 texture stages, but this program declares a single texture
        // and sampler pair and reads ffStage0 only, so stages 1 to 7 stay in the record and are absent here. The
        // success this function returns describes the single-stage program it produced and is not a claim that a
        // multi-stage cascade reproduces; a caller that needs one has to read the record and decide.
        os << "Texture2D tx0 : register(t0);\nSamplerState sam0 : register(s0);\n";
        os << kMtaPSConstantsHLSL;
        os << R"(
// Argument selectors 0 to 3 are handled: diffuse, current, texture and texture factor. Selectors 4 to 6 name the
// specular, temp and constant registers, which the synthesised stage does not carry, so they resolve to diffuse rather
// than failing the compile. The invert bit (0x10) and the replicate-alpha bit (0x20) are applied on top of whichever
// selector was resolved, and every bit above 0x20 is ignored.
float4 MtaPickArg(uint arg, float4 texCol, float4 diffCol, float4 tfCol, float4 curCol)
{
    uint sel = arg & 0x0Fu;
    float4 r = diffCol;
    if      (sel == 2u) r = texCol;
    else if (sel == 3u) r = tfCol;
    else if (sel == 1u) r = curCol;
    if ((arg & 0x10u) != 0u) r = 1.0f - r;
    if ((arg & 0x20u) != 0u) r = r.aaaa;
    return r;
}

// Colour operations 1, 2, 3, 4, 5, 6, 7, 8, 10 and 13 are handled. Every other D3DTOP value, including the
// add-signed, add-smooth, blend and dot-product forms, resolves to MODULATE instead of failing the compile: an
// unhandled operation renders that stage slightly wrong and keeps the frame, where a failed compile leaves the draw
// with no shader at all.
float3 MtaApplyColorOp(uint op, float3 a1, float3 a2, float4 texCol)
{
    if (op == 1u)  return float3(0, 0, 0);
    if (op == 2u)  return a1;
    if (op == 3u)  return a2;
    if (op == 4u)  return a1 * a2;
    if (op == 5u)  return (a1 * a2) * 2.0f;
    if (op == 6u)  return (a1 * a2) * 4.0f;
    if (op == 7u)  return a1 + a2;
    if (op == 8u)  return saturate(a1 + a2 - 0.5f);
    if (op == 10u) return a1 - a2;
    if (op == 13u) return lerp(a2, a1, texCol.a);
    return a1 * a2;
}

// Alpha operations 1, 2, 3, 4, 5 and 7 are handled and every other value resolves to MODULATE, on the same reasoning
// as the colour set above. MODULATE2X saturates here while its colour counterpart does not, because alpha has no
// render target clamp behind it: the saturation is what D3DTOP_MODULATE2X means for alpha, not an oversight.
float MtaApplyAlphaOp(uint op, float a1, float a2)
{
    if (op == 1u) return 1.0f;
    if (op == 2u) return a1;
    if (op == 3u) return a2;
    if (op == 4u) return a1 * a2;
    if (op == 5u) return saturate(a1 * a2 * 2.0f);
    if (op == 7u) return saturate(a1 + a2);
    return a1 * a2;
}

float4 main(MtaStageIO i) : @SV_TARGET_SEMANTIC@0
{
    float4 texCol = (ffStage0.w != 0u) ? tx0.Sample(sam0, i.tex[0].xy) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    float4 diffCol = i.col[0];
    float4 c1 = MtaPickArg(ffStage0.y, texCol, diffCol, tfactor, diffCol);
    float4 c2 = MtaPickArg(ffStage0.z, texCol, diffCol, tfactor, diffCol);
    float4 a1 = MtaPickArg(ffStage1.y, texCol, diffCol, tfactor, diffCol);
    float4 a2 = MtaPickArg(ffStage1.z, texCol, diffCol, tfactor, diffCol);
    float4 outCol;
    outCol.rgb = (ffStage0.x == 1u) ? diffCol.rgb : MtaApplyColorOp(ffStage0.x, c1.rgb, c2.rgb, texCol);
    outCol.a   = (ffStage1.x == 1u) ? diffCol.a   : MtaApplyAlphaOp(ffStage1.x, a1.a, a2.a);
    MtaApplyAlphaTest(outCol.a);
    return outCol;
}
)";
    }
    outHlsl = os.str();
    // The pixel template is a raw string literal, which cannot carry a variable, so it holds the placeholder and the
    // shared name is substituted here. The generators beside this one write the same name directly; this is the third
    // emit site reading one source rather than a second spelling of it.
    //
    // A substitution that found nothing would leave the placeholder in the program and the compiler would reject it.
    // That is the direction a drift should take: a generated declaration that quietly stopped matching the name the
    // detector compares would classify every shader of this kind as writing one target, which is the permissive answer.
    if ( isPixelShader )
    {
        const size_t placeholderPos = outHlsl.find( kColorOutputSemanticPlaceholder );
        if ( placeholderPos != std::string::npos )
            outHlsl.replace( placeholderPos, std::strlen( kColorOutputSemanticPlaceholder ), kColorOutputSemantic );
    }
    return true;
}

bool CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( const char*  asmText,
                                                  bool         isPixelShader,
                                                  int          vertexFormat,
                                                  std::string& outHlsl,
                                                  std::string& outErr,
                                                  unsigned*    outColorMask )
{
    if ( asmText == nullptr || asmText[0] == '\0' )
    {
        outErr = "Empty assembly text";
        return false;
    }

    AsmTranslatorState st;
    st.isPixelShader = isPixelShader;
    st.vertexFormat = vertexFormat;

    std::vector<std::string> lines;
    {
        std::istringstream iss( asmText );
        std::string line;
        while ( std::getline( iss, line ) )
        {
            const size_t commentPos = line.find( "//" );
            if ( commentPos != std::string::npos )
                line.erase( commentPos );
            line = TrimWhitespace( line );
            if ( !line.empty() )
                lines.push_back( line );
        }
    }

    std::ostringstream body;
    std::vector<int> loopCounterStack;
    int uniqueLoopId = 0;

    bool seenShaderModel = false;
    for ( const std::string& rawLine : lines )
    {
        std::string lower = ToLowerAscii( rawLine );

        // Parse shader model token.
        if ( lower.rfind( "vs_", 0 ) == 0 || lower.rfind( "ps_", 0 ) == 0 )
        {
            if ( lower.size() >= 4 )
                st.shaderMajor = std::atoi( lower.c_str() + 3 );
            seenShaderModel = true;
            continue;
        }

        // D3DX9 prints a CPU preshader ahead of the version token whenever the effect carries uniform math
        // expressions. BeginPass has already evaluated it and written the results into the constant registers,
        // which is what the constant reads below pick up, so the block has no GPU meaning and is skipped.
        if ( !seenShaderModel )
            continue;

        // Split opcode and operands.
        const size_t sp = rawLine.find_first_of( " \t" );
        std::string opFull = ToLowerAscii( sp == std::string::npos ? rawLine : rawLine.substr( 0, sp ) );
        std::string opsStr = ( sp == std::string::npos ) ? std::string() : TrimWhitespace( rawLine.substr( sp + 1 ) );

        // Optional predicate prefix: (p0.x) op ... or (!p0.x) op ...
        std::string predGuard;
        if ( !opFull.empty() && opFull[0] == '(' )
        {
            const size_t closeParen = rawLine.find( ')' );
            if ( closeParen == std::string::npos )
            {
                outErr = "Malformed predicate prefix: " + rawLine;
                return false;
            }
            std::string predInner = ToLowerAscii( TrimWhitespace( rawLine.substr( 1, closeParen - 1 ) ) );
            const bool invPred = ( !predInner.empty() && predInner[0] == '!' );
            if ( invPred )
                predInner = TrimWhitespace( predInner.substr( 1 ) );
            std::string pExpr;
            if ( !st.ParseSource( predInner, pExpr ) )
            {
                outErr = "Unknown predicate register: " + predInner;
                return false;
            }
            predGuard = invPred ? ( "if (!(" + pExpr + ").x) " ) : ( "if ((" + pExpr + ").x) " );

            std::string rest = TrimWhitespace( rawLine.substr( closeParen + 1 ) );
            const size_t sp2 = rest.find_first_of( " \t" );
            opFull = ToLowerAscii( sp2 == std::string::npos ? rest : rest.substr( 0, sp2 ) );
            opsStr = ( sp2 == std::string::npos ) ? std::string() : TrimWhitespace( rest.substr( sp2 + 1 ) );
        }

        // Handle dcl_* declarations before splitting op suffixes.
        if ( opFull.rfind( "dcl", 0 ) == 0 )
        {
            auto ops = SplitOperands( opsStr );
            if ( ops.empty() )
                continue;
            const std::string target = ToLowerAscii( ops[0] );
            if ( opFull == "dcl_2d" || opFull == "dcl_cube" || opFull == "dcl_volume" )
            {
                const size_t sIdxPos = target.find( 's' );
                if ( sIdxPos != std::string::npos )
                {
                    const int sIdx = std::atoi( target.c_str() + sIdxPos + 1 );
                    if ( sIdx >= 0 && sIdx < 16 )
                    {
                        st.samplerUsed[sIdx] = true;
                        st.samplerKinds[sIdx] = ( opFull == "dcl_cube" ) ? AsmTranslatorState::ESamplerKind::SCube
                                              : ( opFull == "dcl_volume" ) ? AsmTranslatorState::ESamplerKind::SVolume
                                              : AsmTranslatorState::ESamplerKind::S2D;
                    }
                }
                continue;
            }

            // Input / output semantic declaration: dcl_<sem>[N] vM | oM
            std::string sem = ( opFull.size() > 4 && opFull.rfind( "dcl_", 0 ) == 0 ) ? opFull.substr( 4 ) : std::string();
            // Strip optional _pp / _centroid suffixes in semantic.
            if ( sem.size() > 3 && sem.rfind( "_pp" ) == sem.size() - 3 )
                sem.resize( sem.size() - 3 );
            if ( sem.size() > 9 && sem.rfind( "_centroid" ) == sem.size() - 9 )
                sem.resize( sem.size() - 9 );

            int semIdx = 0;
            if ( !sem.empty() )
            {
                size_t k = sem.size();
                while ( k > 0 && std::isdigit( static_cast<unsigned char>( sem[k - 1] ) ) )
                    --k;
                if ( k < sem.size() )
                {
                    semIdx = std::atoi( sem.c_str() + k );
                    sem.resize( k );
                }
            }
            for ( char& ch : sem )
                ch = static_cast<char>( std::toupper( static_cast<unsigned char>( ch ) ) );

            const size_t dotPos = target.find( '.' );
            std::string regName = ( dotPos == std::string::npos ) ? target : target.substr( 0, dotPos );
            if ( regName == "vpos" ) { st.usesVPos = true; continue; }
            if ( regName == "vface" ) { st.usesVFace = true; continue; }
            if ( regName.size() >= 2 && regName[0] == 'v' && std::isdigit( static_cast<unsigned char>( regName[1] ) ) )
            {
                const int vIdx = std::atoi( regName.c_str() + 1 );
                if ( !isPixelShader )
                    st.vsInSemantic[vIdx] = st.MapSemanticExprVS( sem, semIdx );
                else if ( !sem.empty() )
                    st.psInSemantic[vIdx] = st.MapPSInputExpr( sem, semIdx );
            }
            else if ( !isPixelShader && regName.size() >= 2 && regName[0] == 'o' && std::isdigit( static_cast<unsigned char>( regName[1] ) ) )
            {
                const int oIdx = std::atoi( regName.c_str() + 1 );
                st.vsOutTarget[oIdx] = st.MapStageField( sem, semIdx );
            }
            continue;
        }

        // Parse instruction modifiers (_sat, _pp, _co, _x2, _x4, _x8, _d2, _d4, _d8).
        bool sat = false;
        float shiftScale = 1.0f;
        std::string op = opFull;
        bool stripped = true;
        while ( stripped )
        {
            stripped = false;
            auto tryStrip = [&op]( const char* suf ) -> bool
            {
                const size_t n = std::strlen( suf );
                if ( op.size() > n && op.compare( op.size() - n, n, suf ) == 0 )
                {
                    op.erase( op.size() - n );
                    return true;
                }
                return false;
            };
            if ( tryStrip( "_sat" ) ) { sat = true; stripped = true; }
            else if ( tryStrip( "_pp" ) ) { stripped = true; }
            else if ( tryStrip( "_co" ) ) { stripped = true; }
            else if ( tryStrip( "_x2" ) ) { shiftScale *= 2.0f; stripped = true; }
            else if ( tryStrip( "_x4" ) ) { shiftScale *= 4.0f; stripped = true; }
            else if ( tryStrip( "_x8" ) ) { shiftScale *= 8.0f; stripped = true; }
            else if ( tryStrip( "_d2" ) ) { shiftScale *= 0.5f; stripped = true; }
            else if ( tryStrip( "_d4" ) ) { shiftScale *= 0.25f; stripped = true; }
            else if ( tryStrip( "_d8" ) ) { shiftScale *= 0.125f; stripped = true; }
        }

        auto ops = SplitOperands( opsStr );

        if ( op == "def" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'c' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                std::string vals[4] = { "0.0f", "0.0f", "0.0f", "0.0f" };
                for ( size_t k = 0; k < 4 && ( k + 1 ) < ops.size(); ++k )
                    vals[k] = BuildD3D9FloatLiteral( ops[k + 1] );
                st.defFloatConsts[idx] = "float4(" + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ")";
            }
            continue;
        }
        if ( op == "defi" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'i' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                std::string vals[4] = { "0", "0", "0", "0" };
                for ( size_t k = 0; k < 4 && ( k + 1 ) < ops.size(); ++k )
                    vals[k] = "int(" + ops[k + 1] + ")";
                st.defIntConsts[idx] = "int4(" + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ")";
            }
            continue;
        }
        if ( op == "defb" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'b' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                const std::string v = ToLowerAscii( ops[1] );
                st.defBoolConsts[idx] = ( v == "true" || v == "1" ) ? "float4(1.0, 1.0, 1.0, 1.0)"
                                                                   : "float4(0.0, 0.0, 0.0, 0.0)";
            }
            continue;
        }
        if ( op == "nop" )
            continue;

        // Flow control opcodes.
        if ( op == "if" && ops.size() == 1 )
        {
            std::string cond;
            if ( !st.ParseSource( ops[0], cond ) )
            {
                outErr = "Bad if operand: " + rawLine;
                return false;
            }
            body << "    if ((" << cond << ").x != 0) {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op.rfind( "if_", 0 ) == 0 && ops.size() == 2 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[0], a ) || !st.ParseSource( ops[1], b ) )
            {
                outErr = "Bad if_cc operands: " + rawLine;
                return false;
            }
            std::string cmpOp = "==";
            if      ( op == "if_gt" ) cmpOp = ">";
            else if ( op == "if_lt" ) cmpOp = "<";
            else if ( op == "if_ge" ) cmpOp = ">=";
            else if ( op == "if_le" ) cmpOp = "<=";
            else if ( op == "if_ne" ) cmpOp = "!=";
            body << "    if ((" << a << ").x " << cmpOp << " (" << b << ").x) {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op == "else" )
        {
            body << "    } else {\n";
            continue;
        }
        if ( op == "endif" )
        {
            if ( st.branchDepth > 0 )
                --st.branchDepth;
            body << "    }\n";
            continue;
        }
        if ( op == "rep" && ops.size() == 1 )
        {
            std::string cnt;
            if ( !st.ParseSource( ops[0], cnt ) )
            {
                outErr = "Bad rep operand: " + rawLine;
                return false;
            }
            const int id = uniqueLoopId++;
            loopCounterStack.push_back( id );
            body << "    for (int _rep" << id << " = 0; _rep" << id << " < clamp((" << cnt << ").x, 0, 255); ++_rep" << id << ") {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op == "endrep" )
        {
            if ( st.branchDepth > 0 )
                --st.branchDepth;
            if ( !loopCounterStack.empty() )
                loopCounterStack.pop_back();
            body << "    }\n";
            continue;
        }
        if ( op == "break" )
        {
            body << "    " << predGuard << "break;\n";
            continue;
        }
        if ( op.rfind( "break_", 0 ) == 0 && ops.size() == 2 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[0], a ) || !st.ParseSource( ops[1], b ) )
            {
                outErr = "Bad break_cc operands: " + rawLine;
                return false;
            }
            std::string cmpOp = "==";
            if      ( op == "break_gt" ) cmpOp = ">";
            else if ( op == "break_lt" ) cmpOp = "<";
            else if ( op == "break_ge" ) cmpOp = ">=";
            else if ( op == "break_le" ) cmpOp = "<=";
            else if ( op == "break_ne" ) cmpOp = "!=";
            body << "    " << predGuard << "if ((" << a << ").x " << cmpOp << " (" << b << ").x) break;\n";
            continue;
        }
        if ( op == "texkill" && ops.size() >= 1 )
        {
            std::string s0;
            if ( !st.ParseSource( ops[0], s0 ) )
            {
                outErr = "Bad texkill operand: " + rawLine;
                return false;
            }
            body << "    " << predGuard << "clip((" << s0 << ").xyz);\n";
            continue;
        }

        if ( !predGuard.empty() )
            body << "    " << predGuard << "{\n";

        auto emitExpr = [&]( const std::string& expr ) -> bool
        {
            const std::string tmp = st.NextTmp();
            body << "    float4 " << tmp << " = (" << expr << ");\n";
            return st.EmitWrite( body, ops[0], tmp, sat, shiftScale );
        };

        if ( ( op == "mov" || op == "mova" ) && ops.size() == 2 )
        {
            std::string s0;
            if ( !st.ParseSource( ops[1], s0 ) || !emitExpr( s0 ) )
            {
                outErr = "Failed translating mov: " + rawLine;
                return false;
            }
        }
        else if ( op == "add" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " + " + b ) )
                return ( outErr = "Failed add: " + rawLine, false );
        }
        else if ( op == "sub" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " - " + b ) )
                return ( outErr = "Failed sub: " + rawLine, false );
        }
        else if ( op == "mul" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " * " + b ) )
                return ( outErr = "Failed mul: " + rawLine, false );
        }
        else if ( op == "mad" && ops.size() == 4 )
        {
            std::string a, b, c;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !st.ParseSource( ops[3], c ) ||
                 !emitExpr( a + " * " + b + " + " + c ) )
                return ( outErr = "Failed mad: " + rawLine, false );
        }
        else if ( op == "lrp" && ops.size() == 4 )
        {
            // D3D9 asm: lrp dst, src0(weight), src1(at 1), src2(at 0) => lerp(src2, src1, src0)
            std::string w, s1, s2;
            if ( !st.ParseSource( ops[1], w ) || !st.ParseSource( ops[2], s1 ) || !st.ParseSource( ops[3], s2 ) ||
                 !emitExpr( "lerp(" + s2 + ", " + s1 + ", " + w + ")" ) )
                return ( outErr = "Failed lrp: " + rawLine, false );
        }
        else if ( op == "dp2add" && ops.size() == 4 )
        {
            std::string a, b, c;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !st.ParseSource( ops[3], c ) ||
                 !emitExpr( "(dot((" + a + ").xy, (" + b + ").xy) + (" + c + ").x).xxxx" ) )
                return ( outErr = "Failed dp2add: " + rawLine, false );
        }
        else if ( op == "dp3" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "dot((" + a + ").xyz, (" + b + ").xyz).xxxx" ) )
                return ( outErr = "Failed dp3: " + rawLine, false );
        }
        else if ( op == "dp4" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "dot(" + a + ", " + b + ").xxxx" ) )
                return ( outErr = "Failed dp4: " + rawLine, false );
        }
        else if ( op == "crs" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "float4(cross((" + a + ").xyz, (" + b + ").xyz), 0.0f)" ) )
                return ( outErr = "Failed crs: " + rawLine, false );
        }
        else if ( op == "nrm" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "float4((" + a + ").xyz * rsqrt(max(dot((" + a + ").xyz, (" + a + ").xyz), 1e-12f)), 0.0f)" ) )
                return ( outErr = "Failed nrm: " + rawLine, false );
        }
        else if ( op == "min" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( "min(" + a + ", " + b + ")" ) )
                return ( outErr = "Failed min: " + rawLine, false );
        }
        else if ( op == "max" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( "max(" + a + ", " + b + ")" ) )
                return ( outErr = "Failed max: " + rawLine, false );
        }
        else if ( op == "abs" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "abs(" + a + ")" ) )
                return ( outErr = "Failed abs: " + rawLine, false );
        }
        else if ( op == "frc" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "frac(" + a + ")" ) )
                return ( outErr = "Failed frc: " + rawLine, false );
        }
        else if ( op == "rcp" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "((abs(" + a + ") < 1e-12f) ? 1e12f : (1.0f / (" + a + ")))" ) )
                return ( outErr = "Failed rcp: " + rawLine, false );
        }
        else if ( op == "rsq" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "rsqrt(max(abs(" + a + "), 1e-12f))" ) )
                return ( outErr = "Failed rsq: " + rawLine, false );
        }
        else if ( op == "pow" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "pow(max(abs(" + a + "), 1e-8f), " + b + ")" ) )
                return ( outErr = "Failed pow: " + rawLine, false );
        }
        else if ( ( op == "exp" || op == "expp" ) && ops.size() == 2 )
        {
            // D3D9 asm exp is base-2 (2^x).
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "exp2(" + a + ")" ) )
                return ( outErr = "Failed exp: " + rawLine, false );
        }
        else if ( ( op == "log" || op == "logp" ) && ops.size() == 2 )
        {
            // D3D9 asm log is base-2 (log2(|x|)).
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "log2(max(abs(" + a + "), 1e-12f))" ) )
                return ( outErr = "Failed log: " + rawLine, false );
        }
        else if ( op == "sincos" && ops.size() >= 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "float4(cos((" + a + ").x), sin((" + a + ").x), 0.0f, 0.0f)" ) )
                return ( outErr = "Failed sincos: " + rawLine, false );
        }
        else if ( op == "lit" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) )
                return ( outErr = "Failed lit: " + rawLine, false );
            const std::string t = st.NextTmp();
            body << "    float4 " << t << " = lit((" << a + ").x, (" << a + ").y, clamp((" << a + ").w, -128.0f, 128.0f));\n";
            if ( !st.EmitWrite( body, ops[0], t, sat, shiftScale ) )
                return ( outErr = "Failed lit write: " + rawLine, false );
        }
        else if ( op == "dst" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "float4(1.0f, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)" ) )
                return ( outErr = "Failed dst: " + rawLine, false );
        }
        else if ( op == "cmp" && ops.size() == 4 )
        {
            std::string c, ge0, lt0;
            if ( !st.ParseSource( ops[1], c ) || !st.ParseSource( ops[2], ge0 ) || !st.ParseSource( ops[3], lt0 ) ||
                 !emitExpr( "((" + c + " >= 0.0f) ? " + ge0 + " : " + lt0 + ")" ) )
                return ( outErr = "Failed cmp: " + rawLine, false );
        }
        else if ( op == "sge" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "((" + a + " >= " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed sge: " + rawLine, false );
        }
        else if ( op == "slt" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "((" + a + " < " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed slt: " + rawLine, false );
        }
        else if ( op.rfind( "setp_", 0 ) == 0 && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) )
                return ( outErr = "Failed setp: " + rawLine, false );
            std::string cmp = "==";
            if      ( op == "setp_gt" ) cmp = ">";
            else if ( op == "setp_lt" ) cmp = "<";
            else if ( op == "setp_ge" ) cmp = ">=";
            else if ( op == "setp_le" ) cmp = "<=";
            else if ( op == "setp_ne" ) cmp = "!=";
            // Routed through the write path so the destination mask pN.xyzw selects which predicate lanes change,
            // instead of every setp overwriting the whole register.
            if ( !emitExpr( "((" + a + " " + cmp + " " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed setp: " + rawLine, false );
        }
        else if ( op == "dsx" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( st.branchDepth == 0 ? ( "ddx(" + a + ")" ) : "float4(0,0,0,0)" ) )
                return ( outErr = "Failed dsx: " + rawLine, false );
        }
        else if ( op == "dsy" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( st.branchDepth == 0 ? ( "ddy(" + a + ")" ) : "float4(0,0,0,0)" ) )
                return ( outErr = "Failed dsy: " + rawLine, false );
        }
        else if ( ( op == "texld" || op == "texldb" || op == "texldp" || op == "texldl" ) && ops.size() == 3 )
        {
            std::string coordExpr, sampIdxStr, dummySwz;
            if ( !st.ParseSource( ops[1], coordExpr ) || !st.ParseRegisterBase( ToLowerAscii( ops[2] ), false, sampIdxStr, dummySwz ) )
                return ( outErr = "Failed texld operands: " + rawLine, false );

            const int sIdx = std::atoi( sampIdxStr.c_str() );
            const bool isCube = ( sIdx >= 0 && sIdx < 16 && st.samplerKinds[sIdx] == AsmTranslatorState::ESamplerKind::SCube );
            const bool isVol  = ( sIdx >= 0 && sIdx < 16 && st.samplerKinds[sIdx] == AsmTranslatorState::ESamplerKind::SVolume );
            std::string coordSlice = ( isCube || isVol ) ? ".xyz" : ".xy";
            std::string txName = "tx" + std::to_string( sIdx );
            std::string samName = "sam" + std::to_string( sIdx );

            std::string sampExpr;
            if ( op == "texldp" )
            {
                const std::string cVar = st.NextTmp();
                body << "    float4 " << cVar << " = (" << coordExpr << ");\n";
                sampExpr = txName + ( ( isPixelShader && st.branchDepth == 0 )
                    ? ( ".Sample(" + samName + ", " + cVar + coordSlice + " / ((abs(" + cVar + ".w) < 1e-6f) ? 1.0f : " + cVar + ".w))" )
                    : ( ".SampleLevel(" + samName + ", " + cVar + coordSlice + " / ((abs(" + cVar + ".w) < 1e-6f) ? 1.0f : " + cVar + ".w), 0.0f)" ) );
            }
            else if ( op == "texldl" || !isPixelShader || st.branchDepth > 0 )
            {
                const std::string lodExpr = ( op == "texldl" ) ? ( "(" + coordExpr + ").w" ) : "0.0f";
                sampExpr = txName + ".SampleLevel(" + samName + ", (" + coordExpr + ")" + coordSlice + ", " + lodExpr + ")";
            }
            else if ( op == "texldb" )
            {
                sampExpr = txName + ".SampleBias(" + samName + ", (" + coordExpr + ")" + coordSlice + ", (" + coordExpr + ").w)";
            }
            else
            {
                sampExpr = txName + ".Sample(" + samName + ", (" + coordExpr + ")" + coordSlice + ")";
            }

            if ( !emitExpr( sampExpr ) )
                return ( outErr = "Failed texld write: " + rawLine, false );
        }
        else
        {
            // Every branch above tests the opcode and its operand count together, so reaching this point means the
            // pair was not handled and says nothing about which half of it failed. Both are named here rather than
            // reporting an unsupported opcode for what may be a supported one with an unexpected operand count.
            outErr = "Unhandled opcode or operand count: \"" + opFull + "\" with " + std::to_string( ops.size() ) +
                     " operand(s) in line: " + rawLine;
            return false;
        }

        if ( !predGuard.empty() )
            body << "    }\n";
    }

    // A body with no version token never became a program, so it is refused here rather than at the shader compile.
    if ( !seenShaderModel )
    {
        outErr = "Missing vs_/ps_ version token: " + std::string( asmText == nullptr ? "" : asmText ).substr( 0, 120 );
        return false;
    }

    // Build complete SM4 HLSL source.
    std::ostringstream full;
    full << kSharedStageStructsHLSL;
    if ( !isPixelShader )
    {
        full << BuildVSInputStructHLSL( vertexFormat );
        full << kMtaVSConstantsHLSL;
        for ( int s = 0; s < 16; ++s )
        {
            if ( !st.samplerUsed[s] ) continue;
            const char* texDecl = ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SCube ) ? "TextureCube"
                                : ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SVolume ) ? "Texture3D"
                                : "Texture2D";
            full << texDecl << " tx" << s << " : register(t" << s << ");\n"
                 << "SamplerState sam" << s << " : register(s" << s << ");\n";
        }
        full << "MtaStageIO main(VSIn i)\n{\n    MtaStageIO o = (MtaStageIO)0;\n";
        if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
        {
            full << "    float4x3 _boneMat = maConstBoneWorld[i.bones.x] * i.weights.x +\n"
                    "                        maConstBoneWorld[i.bones.y] * i.weights.y +\n"
                    "                        maConstBoneWorld[i.bones.z] * i.weights.z +\n"
                    "                        maConstBoneWorld[i.bones.w] * i.weights.w;\n"
                    "    float4 _skinPos = float4(mul(float4(i.pos, 1.0f), _boneMat).xyz, 1.0f);\n"
                    "    float3 _skinNormal = mul(i.normal, (float3x3)_boneMat);\n";
        }
        if ( st.usesAddressReg )
        {
            full << "    int4 _a0 = int4(0, 0, 0, 0);\n";
            full << "    float4 _vc[256] = vc;\n";
            for ( const auto& kv : st.defFloatConsts )
            {
                if ( kv.first >= 0 && kv.first < 256 )
                    full << "    _vc[" << kv.first << "] = " << kv.second << ";\n";
            }
        }
        for ( int r = 0; r < 32; ++r )
            full << "    float4 _r" << r << " = float4(0, 0, 0, 0);\n";
        full << "    float4 _p0 = float4(0, 0, 0, 0);\n";
        full << body.str();
        full << "    return o;\n}\n";
    }
    else
    {
        for ( int s = 0; s < 16; ++s )
        {
            if ( !st.samplerUsed[s] ) continue;
            const char* texDecl = ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SCube ) ? "TextureCube"
                                : ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SVolume ) ? "Texture3D"
                                : "Texture2D";
            full << texDecl << " tx" << s << " : register(t" << s << ");\n"
                 << "SamplerState sam" << s << " : register(s" << s << ");\n";
        }
        full << kMtaPSConstantsHLSL;
        full << "struct PSOut\n{\n    float4 oC0 : " << kColorOutputSemantic << "0;\n";
        // D3D9 shaders may write up to four colour outputs. Declaring only the ones the body fills keeps the extra
        // targets from being silently discarded, without paying for always-bound slots the shader never writes.
        for ( int c = 1; c < 4; ++c )
            if ( ( st.writesColorMask & ( 1u << c ) ) != 0 )
                full << "    float4 oC" << c << " : " << kColorOutputSemantic << c << ";\n";
        if ( st.writesDepth )
            full << "    float oDepth : SV_Depth;\n";
        full << "};\n";

        if ( st.usesVFace )
            full << "PSOut main(MtaStageIO i, bool isFrontFace : SV_IsFrontFace)\n{\n    float _faceSign = isFrontFace ? 1.0f : -1.0f;\n";
        else
            full << "PSOut main(MtaStageIO i)\n{\n";

        if ( st.usesAddressReg )
        {
            full << "    int4 _a0 = int4(0, 0, 0, 0);\n";
            full << "    float4 _pc[224] = pc;\n";
            for ( const auto& kv : st.defFloatConsts )
            {
                if ( kv.first >= 0 && kv.first < 224 )
                    full << "    _pc[" << kv.first << "] = " << kv.second << ";\n";
            }
        }
        for ( int r = 0; r < 32; ++r )
            full << "    float4 _r" << r << " = float4(0, 0, 0, 0);\n";
        full << "    float4 _p0 = float4(0, 0, 0, 0);\n"
                "    float4 _oC0 = float4(0, 0, 0, 1);\n"
                "    float4 _oC1 = float4(0, 0, 0, 1);\n"
                "    float4 _oC2 = float4(0, 0, 0, 1);\n"
                "    float4 _oC3 = float4(0, 0, 0, 1);\n"
                "    float _oDepth = 0.0f;\n";
        full << body.str();
        full << "    MtaApplyAlphaTest(_oC0.a);\n"
                "    PSOut _out;\n    _out.oC0 = _oC0;\n";
        for ( int c = 1; c < 4; ++c )
            if ( ( st.writesColorMask & ( 1u << c ) ) != 0 )
                full << "    _out.oC" << c << " = _oC" << c << ";\n";
        if ( st.writesDepth )
        {
            // SV_Depth is compared against the reversed-Z buffer this renderer keeps, so a standard-Z value has to be
            // complemented before it leaves the shader.
            full << "    _out.oDepth = saturate( 1.0f - _oDepth );\n";
        }
        full << "    return _out;\n}\n";
    }

    outHlsl = full.str();
    if ( outColorMask != nullptr )
        *outColorMask = st.writesColorMask;
    return true;
}

// Device/compiler refusals are transient and die with the device; permanent negatives and successes stay until ReleaseAll.
struct CachedVSEntry
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11InputLayout*  il = nullptr;
    bool                transient = false;
};

struct CachedPSEntry
{
    ID3D11PixelShader* ps = nullptr;
    bool               transient = false;
    // One bit per SV_Target slot the shader declares; the default names the single-target case until the compiled
    // shader is asked.
    unsigned           writesColorMask = 1u;
};

// Index over psCache, keyed by the shader object. A miss lets a multi-target draw run, so a mask is published once and never replaced.
std::unordered_map<ID3D11PixelShader*, unsigned> g_psColorMasks;

// Reflects compiler outputs to check them against the assembly parse; UINT32_MAX means reflection failed.
uint32_t WritesColorMaskFromReflection( const void* pBytecode, size_t bytecodeSize )
{
    if ( pBytecode == nullptr || bytecodeSize == 0 )
        return UINT32_MAX;

    CComPtr<ID3D11ShaderReflection> reflection;
    if ( FAILED( D3DReflect( pBytecode, bytecodeSize, __uuidof( ID3D11ShaderReflection ),
                             reinterpret_cast<void**>( &reflection ) ) ) || reflection == nullptr )
        return UINT32_MAX;

    D3D11_SHADER_DESC shaderDesc{};
    if ( FAILED( reflection->GetDesc( &shaderDesc ) ) )
        return UINT32_MAX;

    uint32_t mask = 0u;
    for ( UINT i = 0; i < shaderDesc.OutputParameters; ++i )
    {
        D3D11_SIGNATURE_PARAMETER_DESC paramDesc{};
        // A parameter this class cannot read leaves the mask unknown rather than short, since a mask with no bit above bit 0 permits a replay.
        if ( FAILED( reflection->GetOutputParameterDesc( i, &paramDesc ) ) || paramDesc.SemanticName == nullptr )
            return UINT32_MAX;
        if ( !EqualsIgnoringCase( paramDesc.SemanticName, kColorOutputSemantic ) )
            continue;
        // A slot the mask cannot carry is unknown too. Slots 4 to 31 are carried, since the consumer refuses any bit above bit 0.
        if ( paramDesc.SemanticIndex >= 32u )
            return UINT32_MAX;
        mask |= ( 1u << paramDesc.SemanticIndex );
    }
    return mask;
}

// Each regime is a pair: how much of the texture 1 hash covers, and how many record slots it occupies. Switching regime re-uploads everything.
constexpr uint32_t kManagedBandsAll      = 1u;
constexpr uint32_t kManagedBandsRotating = 16u;

struct MirroredTexEntry
{
    ID3D11Texture2D*          tex11 = nullptr;
    ID3D11ShaderResourceView* srv11 = nullptr;
    IDirect3DSurface9*        sysSurf9 = nullptr;
    UINT                      width = 0;
    UINT                      height = 0;
    D3DFORMAT                 fmt9 = D3DFMT_UNKNOWN;
    DXGI_FORMAT               fmt11 = DXGI_FORMAT_UNKNOWN;
    DWORD                     pool9 = 0;
    DWORD                     usage9 = 0;
    bool                      isCube = false;
    bool                      isDynamic = false;
    UINT                      srcMipLevels = 1;
    bool                      mipAuto = false;
    // Levels the mirror holds, also the stride the subresource index needs. Later levels are filled by hand for formats without a chain.
    UINT                      mipMirror = 1;
    uint64_t                  abaToken = 0;
    bool                      hasAbaToken = false;
    uint64_t                  bandHashes[kManagedBandsRotating]{};
    bool                      hasBandHashes = false;
    // Records that the entry was examined this frame, not that the mirror matched: the rotating regime compares 1 band in 16.
    unsigned int              lastExaminedFrame = 0;
    // Frame the entry was last served or created. The LRU floor reads it as an ordinal, since a long frame is not idle.
    unsigned int              lastUsedFrame = 0;
    // Wall-clock stamp of the same event, read by the idle prune: that window is a duration, so frames wont do.
    ULONGLONG                 lastUsedMs = 0;
    // Copy destination shared with Direct3D 11, held only where the device granted a shared mirror for a render target.
    IDirect3DSurface9*        shared9Surf = nullptr;
};

// Bone matrices per skinned draw, set by the skin shader's own constant buffer and by every producer that fills it.
constexpr size_t kSkinBoneCount = 64u;

// Geometry a draw carried in memory instead of in a buffer, captured once because every pass record names the block.
struct SInlineGeometry
{
    std::vector<unsigned char> vertices;
    std::vector<uint16_t>      indices;
};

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

static SFoundStateTransferResult ReadFoundCaptureState9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found )
{
    SFoundStateTransferResult result;
    if ( pDev9 == nullptr )
        return result;

    for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
    {
        const HRESULT hr = pDev9->GetRenderState( static_cast<D3DRENDERSTATETYPE>( kCaptureRenderStates[i].dwState ),
                                                  &found.renderState[i] );
        if ( SUCCEEDED( hr ) )
            found.renderReadOk |= ( 1u << i );
        else
            SFoundStateTransferResult::Note( hr, result.renderRefused, result.renderFirst );
    }
    for ( size_t i = 0; i < _countof( kCaptureStageStates ); ++i )
    {
        const HRESULT hr = pDev9->GetTextureStageState( 0,
                                                        static_cast<D3DTEXTURESTAGESTATETYPE>( kCaptureStageStates[i].dwState ),
                                                        &found.stageState[i] );
        if ( SUCCEEDED( hr ) )
            found.stageReadOk |= ( 1u << i );
        else
            SFoundStateTransferResult::Note( hr, result.stageRefused, result.stageFirst );
    }
    for ( DWORD s = 0; s < kCaptureStageCount; ++s )
    {
        for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
        {
            const HRESULT hr = pDev9->GetSamplerState( s,
                                                       static_cast<D3DSAMPLERSTATETYPE>( kCaptureSamplerStates[i].dwState ),
                                                       &found.samplerState[s][i] );
            if ( SUCCEEDED( hr ) )
                found.samplerReadOk[s] |= ( 1u << i );
            else
                SFoundStateTransferResult::Note( hr, result.samplerRefused, result.samplerFirst );
        }
        IDirect3DBaseTexture9* pTexture = nullptr;
        const HRESULT hr = pDev9->GetTexture( s, &pTexture );
        if ( SUCCEEDED( hr ) )
        {
            found.texture[s] = pTexture;
            found.textureReadOk[s] = true;
        }
        else
        {
            ReleaseCom( pTexture );
            SFoundStateTransferResult::Note( hr, result.textureRefused, result.textureFirst );
        }
    }
    return result;
}

// Restores slots with read-ok bits, releases texture refs and clears the masks so a 2nd call is a no-op; returns write refusals.
static SFoundStateTransferResult RestoreFoundCaptureState9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found )
{
    SFoundStateTransferResult result;
    if ( pDev9 != nullptr )
    {
        for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
        {
            if ( ( found.renderReadOk & ( 1u << i ) ) != 0 )
            {
                const HRESULT hr = pDev9->SetRenderState(
                    static_cast<D3DRENDERSTATETYPE>( kCaptureRenderStates[i].dwState ), found.renderState[i] );
                SFoundStateTransferResult::Note( hr, result.renderRefused, result.renderFirst );
            }
        }
        for ( size_t i = 0; i < _countof( kCaptureStageStates ); ++i )
        {
            if ( ( found.stageReadOk & ( 1u << i ) ) != 0 )
            {
                const HRESULT hr = pDev9->SetTextureStageState(
                    0, static_cast<D3DTEXTURESTAGESTATETYPE>( kCaptureStageStates[i].dwState ), found.stageState[i] );
                SFoundStateTransferResult::Note( hr, result.stageRefused, result.stageFirst );
            }
        }
        for ( DWORD s = 0; s < kCaptureStageCount; ++s )
        {
            for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
            {
                if ( ( found.samplerReadOk[s] & ( 1u << i ) ) != 0 )
                {
                    const HRESULT hr = pDev9->SetSamplerState(
                        s, static_cast<D3DSAMPLERSTATETYPE>( kCaptureSamplerStates[i].dwState ),
                        found.samplerState[s][i] );
                    SFoundStateTransferResult::Note( hr, result.samplerRefused, result.samplerFirst );
                }
            }
        }
        for ( DWORD s = 0; s < kCaptureStageCount; ++s )
        {
            if ( found.textureReadOk[s] )
            {
                const HRESULT hr = pDev9->SetTexture( s, found.texture[s] );
                SFoundStateTransferResult::Note( hr, result.textureRefused, result.textureFirst );
            }
        }
    }
    found.renderReadOk = 0;
    for ( DWORD s = 0; s < kCaptureStageCount; ++s )
        found.samplerReadOk[s] = 0;
    found.stageReadOk = 0;
    for ( DWORD s = 0; s < kCaptureStageCount; ++s )
    {
        found.textureReadOk[s] = false;
        ReleaseCom( found.texture[s] );
    }
    return result;
}

// Clean baseline written directly (no D3DSBT_ALL re-upload); only bBaseline rows written, transforms/read-only left alone.
// Setters still run after refusal, and the refused count is kept with the 1st HRESULT.
struct SBaselineWriteResult
{
    HRESULT  firstRefused = S_OK;
    uint32_t refused = 0;
};

static SBaselineWriteResult ApplyCleanD3D9CaptureBaseline( IDirect3DDevice9* pDev9 )
{
    SBaselineWriteResult result;
    if ( pDev9 == nullptr )
    {
        result.firstRefused = E_FAIL;
        result.refused = 1;
        return result;
    }

    const auto record = [&result]( HRESULT hr )
    {
        if ( FAILED( hr ) )
        {
            ++result.refused;
            if ( result.firstRefused == S_OK )
                result.firstRefused = hr;
        }
    };

    record( pDev9->SetVertexShader( nullptr ) );
    record( pDev9->SetPixelShader( nullptr ) );
    for ( const SStateValue& entry : kCaptureStageStates )
        record( pDev9->SetTextureStageState( 0, static_cast<D3DTEXTURESTAGESTATETYPE>( entry.dwState ), entry.dwValue ) );
    for ( DWORD s = 0; s < kCaptureStageCount; ++s )
    {
        record( pDev9->SetTexture( s, nullptr ) );
        for ( const SStateValue& entry : kCaptureSamplerStates )
            record( pDev9->SetSamplerState( s, static_cast<D3DSAMPLERSTATETYPE>( entry.dwState ), entry.dwValue ) );
    }
    for ( const SStateValue& entry : kCaptureRenderStates )
    {
        if ( entry.bBaseline )
            record( pDev9->SetRenderState( static_cast<D3DRENDERSTATETYPE>( entry.dwState ), entry.dwValue ) );
    }
    return result;
}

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
// All 64 issue bits are assigned; new families need a 2nd mask, and shared bits are noted at their declarations.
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
    // Every reachable shader is classified where it is compiled and stored, so no entry means never classified, not single-target.
    ReplayIssueColorMaskUnclassified = 1u << 19,
    // Not unclassified: that shader was never classified, this one was classified twice and the index kept the first answer.
    ReplayIssueColorMaskRepublished = 1u << 20,
    // A skinned draw whose bone set is no longer in the frame arena. Never expected, since the queue outlives no frame.
    ReplayIssueSkinBones = 1u << 21,
    // Shared mirror open failures keep the mirror on readback; 2 refusal causes get 2 bits.
    ReplayIssueSharedMirrorOpen = 1u << 22,
    ReplayIssueSharedMirrorLevel = 1u << 23,
    // Per-draw state read failed; replay still runs with defaults. Also covers vertex-declaration reads (no free bit).
    ReplayIssueStateRead = 1u << 24,
    // Capture's baseline write failed after per-device setup, so 1 draw replayed on a partial baseline.
    ReplayIssueCaptureBaselineWrite = 1u << 25,
    // Read families have separate bits; view/projection share 1 (all 64 used) so the 2 are named but a later failure is silent.
    ReplayIssueSceneTransformRead = 1u << 26,
    ReplayIssueTextureTransformRead = 1u << 27,
    ReplayIssueSamplerRead = 1u << 28,
    ReplayIssueStageStateRead = 1u << 29,
    ReplayIssueFoundRenderRead = 1u << 30,
    ReplayIssueFoundSamplerRead = 1u << 31,
    // Reflected replica outputs disagree with the assembly parse, so the published colour mask is wrong.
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

// Cap on live mirrors: each holds a texture and a system copy, more than the time-based sweep can bound. 1 drops per insert.
constexpr size_t kMaxMirroredTextures = 640u;
// How long an entry must go unserved before the cap may drop it, so a texture the current frame draws with is never it.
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
static uintptr_t g_mtaCallStackSlot = 0;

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
    };
    PassStateMemo passStateMemo[kPassStateMemoSlots];

    // Stands in for every slot whose capture failed, so 1 unusable texture doesnt lose the draw and its other 7 bindings.
    ID3D11SamplerState* defaultSampler11 = nullptr;

    ID3D11SamplerState* GetDefaultSamplerState()
    {
        if ( defaultSampler11 != nullptr || device == nullptr || context == nullptr )
            return defaultSampler11;

        D3D11_SAMPLER_DESC desc{};
        desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.MaxAnisotropy = 1;
        desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        desc.MaxLOD = D3D11_FLOAT32_MAX;
        if ( SUCCEEDED( device->CreateSamplerState( &desc, &defaultSampler11 ) ) )
            return defaultSampler11;

        defaultSampler11 = nullptr;
        return nullptr;
    }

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

    bool GetScissorTargetExtent( IDirect3DDevice9* pDev9, unsigned int& outWidth, unsigned int& outHeight )
    {
        outWidth = scissorTargetWidth;
        outHeight = scissorTargetHeight;
        if ( scissorTargetValid && scissorTargetFrame == frameCounter )
            return outWidth != 0 && outHeight != 0;

        // One query a frame, including a failed one: a device that cannot answer now will not answer for the next
        // draw either, and repeating the query per scissor-enabled draw would be work on the capture path for a
        // number that cannot change until the target does.
        scissorTargetValid = true;
        scissorTargetFrame = frameCounter;
        scissorTargetWidth = 0;
        scissorTargetHeight = 0;

        IDirect3DSurface9* pRT0 = nullptr;
        if ( FAILED( pDev9->GetRenderTarget( 0, &pRT0 ) ) || pRT0 == nullptr )
            return false;

        D3DSURFACE_DESC rtDesc{};
        const HRESULT descResult = pRT0->GetDesc( &rtDesc );
        ReleaseCom( pRT0 );
        if ( FAILED( descResult ) )
            return false;

        scissorTargetWidth = rtDesc.Width;
        scissorTargetHeight = rtDesc.Height;
        outWidth = scissorTargetWidth;
        outHeight = scissorTargetHeight;
        return outWidth != 0 && outHeight != 0;
    }

    bool depthNudgeRecorded = false;
    bool replayQueueRecorded = false;
    bool sceneSunReadRefusedReported = false;
    bool sceneSunWriteRefusedReported = false;
    bool captureBaselineDeclined = false;
    bool captureBaselineReady = false;

    uint64_t replayIssuesReported = 0;
    void ReportReplayIssue( EReplayIssue issue, const char* text )
    {
        const uint64_t bit = static_cast<uint64_t>( issue );
        if ( ( replayIssuesReported & bit ) != 0 )
            return;
        if ( g_pDebug == nullptr )
            return;
        bool reported = false;
        try
        {
            // Mark the issue reported only if the sink actually wrote the line.
            reported = g_pDebug->printError( std::string( "RenderHook MTA replay: " ) + text );
        }
        catch ( ... )
        {
            reported = false;
        }
        // Bit means the issue reached the file; a failed write stays clear so a later occurrence retries.
        if ( reported )
            replayIssuesReported |= bit;
    }

    void ReportSceneSunRefusal( bool& flag, const char* text )
    {
        if ( flag || text == nullptr )
            return;
        bool reported = false;
        try
        {
            reported = MtaShaderBridgeDebugError( ( std::string( "RenderHook MTA replay: " ) + text ).c_str() );
        }
        catch ( ... )
        {
            reported = false;
        }
        if ( reported )
            flag = true;
    }

    void ReportRefusalDetail( EReplayIssue issue, const char* text, uint32_t refused, HRESULT hr )
    {
        try
        {
            std::ostringstream hexText;
            hexText << std::hex << static_cast<unsigned long>( hr );
            std::string hex = hexText.str();
            std::ostringstream line;
            line << text << " (" << refused << " refused, first hr=0x";
            if ( hex.size() < 8 )
                line << std::string( 8 - hex.size(), '0' );
            line << hex << ")";
            ReportReplayIssue( issue, line.str().c_str() );
        }
        catch ( ... )
        {
            ReportReplayIssue( issue, text );
        }
    }

    // A cache miss translates and compiles inside the draw that met it, so its cost is paid by that draw's frame. Confined to the first frames.
    void RecordShaderTranslate( const char* stage, uint64_t shaderKey, ULONGLONG startTick )
    {
        if ( g_pDebug == nullptr || startTick == 0 || frameCounter > 5 )
            return;
        try
        {
            std::ostringstream text;
            text << "MTA shader translate: stage=" << stage
                 << " key=" << std::hex << shaderKey << std::dec
                 << " ms=" << static_cast<unsigned long>( GetTickCount64() - startTick );
            MtaShaderBridgeDebugRecord( text.str().c_str() );
        }
        catch ( ... )
        {
        }
    }

    void ReleaseD3D9OwnedObjects()
    {
        for ( auto& kv : texCache )
        {
            ReleaseCom( kv.second.srv11 );
            ReleaseCom( kv.second.tex11 );
            ReleaseCom( kv.second.sysSurf9 );
            // shared9Surf is 1 of 4 owned objects; this is the only whole-cache teardown.
            ReleaseCom( kv.second.shared9Surf );
            // The entry holds a reference on its own key, so the address cannot be recycled under the mapping while a
            // captured draw still names it. Both this path and the frame prune give that reference back.
            kv.first->Release();
        }
        texCache.clear();
        itemChainCache.clear();
        scissorTargetValid = false;
        scissorTargetFrame = 0;
        // Release unwrapped reference strictly before proxy wrapper so CProxyDirect3DTexture reaches count == 0.
        ReleaseCom( realStage0Token9 );
        ReleaseCom( originalStage0Token9 );
        cachedDevice9 = nullptr;
        // Back to the ceiling because the re-awarding caps query can fail, and a failure leaving the floor truncates silently.
        psFloatConstCount9 = kPsFloatConstBudgetMax;
        // Every "already reported" record belongs to the device that just went away, so a stale record would silence its class.
        scissorProbeRecorded = false;
        depthNudgeRecorded = false;
        replayQueueRecorded = false;
        sceneSunReadRefusedReported = false;
        sceneSunWriteRefusedReported = false;
        replayIssuesReported = 0;
        captureBaselineDeclined = false;
        captureBaselineReady = false;
        // Drop transient negative cache entries for the departing device; permanent negatives stay.
        for ( auto it = vsCache.begin(); it != vsCache.end(); )
        {
            if ( !it->second.transient )
            {
                ++it;
                continue;
            }
            ReleaseCom( it->second.vs );
            ReleaseCom( it->second.il );
            it = vsCache.erase( it );
        }
        for ( auto it = psCache.begin(); it != psCache.end(); )
        {
            if ( !it->second.transient )
            {
                ++it;
                continue;
            }
            ReleaseCom( it->second.ps );
            it = psCache.erase( it );
        }
    }

    void ReleaseAll()
    {
        ClearQueuedDraws();
        for ( auto& kv : vsBytecodeKey ) kv.first->Release();
        vsBytecodeKey.clear();
        for ( auto& kv : psBytecodeKey ) kv.first->Release();
        psBytecodeKey.clear();
        ReleaseD3D9OwnedObjects();

        for ( auto& kv : vsCache )
        {
            ReleaseCom( kv.second.vs );
            ReleaseCom( kv.second.il );
        }
        vsCache.clear();
        for ( auto& kv : psCache )
            ReleaseCom( kv.second.ps );
        psCache.clear();
        // Keyed by the shader pointer, so it drops with the shaders: a recompiled shader can take over a released address.
        g_psColorMasks.clear();
        for ( auto& kv : blendCache ) ReleaseCom( kv.second );
        blendCache.clear();
        for ( auto& kv : depthCache ) ReleaseCom( kv.second );
        depthCache.clear();
        for ( auto& kv : rasterCache ) ReleaseCom( kv.second );
        rasterCache.clear();
        for ( auto& kv : samplerCache ) ReleaseCom( kv.second );
        samplerCache.clear();
        // Owned by D3D11, not by the proxy device, so it drops here rather than on a device reset.
        ReleaseCom( defaultSampler11 );

        for ( size_t i = 0; i < kReplayRingDepth; ++i )
        {
            ReleaseCom( im3dDynVB[i] );
            ReleaseCom( im3dDynIB[i] );
            im3dDynVBCap[i] = 0;
            im3dDynIBCap[i] = 0;
            ReleaseCom( skinCB11[i] );
            ReleaseCom( psCB11[i] );
            ReleaseCom( vsCB11[i] );
        }
        replayRingCursor = 0;
        ReleaseCom( context );
        ReleaseCom( device );
    }

    void ClearQueuedDraws()
    {
        for ( auto& d : queuedDraws )
        {
            ReleaseCom( d.vb );
            ReleaseCom( d.ib );
            for ( int s = 0; s < 8; ++s )
                ReleaseCom( d.srvs[s] );
        }
        queuedDraws.clear();
        skinBoneArena.clear();
        vsConstArena.clear();
        psConstArena.clear();
        for ( auto& m : passStateMemo )
            m.valid = false;
    }

    bool EnsureSharedBuffers()
    {
        if ( device == nullptr || context == nullptr )
            return false;

        // A single descriptor shape covers all 3 constant buffers, built once per ring slot. A null slot is retried, never trusted.
        const auto makeConstantBuffer = [this]( UINT structSize, ID3D11Buffer** ppOut ) -> bool
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = ( structSize + 15u ) & ~15u;
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            return SUCCEEDED( device->CreateBuffer( &bd, nullptr, ppOut ) );
        };

        for ( size_t i = 0; i < kReplayRingDepth; ++i )
        {
            if ( vsCB11[i] == nullptr &&
                 !makeConstantBuffer( static_cast<UINT>( sizeof( MtaVSConstantsCB ) ), &vsCB11[i] ) )
                return false;
            if ( psCB11[i] == nullptr &&
                 !makeConstantBuffer( static_cast<UINT>( sizeof( MtaPSConstantsCB ) ), &psCB11[i] ) )
                return false;
            if ( skinCB11[i] == nullptr &&
                 !makeConstantBuffer( static_cast<UINT>( sizeof( PerSkinMatrixBuffer ) ), &skinCB11[i] ) )
                return false;
        }
        return true;
    }

    bool EnsureD3D9CaptureHelpers( IDirect3DDevice9* pDev9 )
    {
        if ( pDev9 == nullptr )
            return false;
        if ( cachedDevice9 != pDev9 )
        {
            ReleaseD3D9OwnedObjects();
            cachedDevice9 = pDev9;
            D3DCAPS9 caps9{};
            if ( SUCCEEDED( pDev9->GetDeviceCaps( &caps9 ) ) )
                psFloatConstCount9 = ( caps9.PixelShaderVersion >= D3DPS_VERSION( 3, 0 ) ) ? kPsFloatConstBudgetMax
                                                                                         : kPsFloatConstBudgetMin;
        }
        if ( originalStage0Token9 == nullptr )
        {
            if ( FAILED( pDev9->CreateTexture( 1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &originalStage0Token9, nullptr ) ) )
                originalStage0Token9 = nullptr;
        }
        if ( originalStage0Token9 != nullptr && realStage0Token9 == nullptr )
        {
            // Probe needs the prior stage-0 binding to restore it; if that read fails, skip the probe rather than clearing stage 0.
            IDirect3DBaseTexture9* prevTex0 = nullptr;
            const HRESULT hrPrev = pDev9->GetTexture( 0, &prevTex0 );
            if ( FAILED( hrPrev ) )
                ReleaseCom( prevTex0 );
            const bool prevRead = SUCCEEDED( hrPrev );
            if ( !prevRead )
            {
                ReportReplayIssue( ReplayIssueStage0ProbeRead,
                                   "the stage-0 binding could not be read, so the probe was not attempted and the saved "
                                   "content is recognised by the token alone" );
            }
            else
            {
                const HRESULT hrBind = pDev9->SetTexture( 0, originalStage0Token9 );
                if ( FAILED( hrBind ) )
                {
                    ReportReplayIssue( ReplayIssueStage0ProbeBind,
                                       "the stage-0 probe binding could not be written, so the probe was not run and "
                                       "the saved content is recognised by the token alone" );
                }
                else
                {
                    const HRESULT hrProbe = pDev9->GetTexture( 0, &realStage0Token9 );
                    if ( FAILED( hrProbe ) || realStage0Token9 == nullptr )
                    {
                        ReleaseCom( realStage0Token9 );
                        ReportReplayIssue( ReplayIssueStage0ProbeRead,
                                           "the stage-0 probe read failed, so the device pointer is unknown and the "
                                           "saved content is recognised by the token alone" );
                    }
                    const HRESULT hrRestore = pDev9->SetTexture( 0, prevTex0 );
                    if ( FAILED( hrRestore ) )
                    {
                        ReportReplayIssue( ReplayIssueStage0ProbeRestore,
                                           "the stage-0 binding could not be restored after the probe, so the live "
                                           "device is left with the probe token bound" );
                    }
                }
                ReleaseCom( prevTex0 );
            }
            if ( realStage0Token9 == nullptr )
            {
                realStage0Token9 = originalStage0Token9;
                realStage0Token9->AddRef();
            }
        }
        if ( !captureBaselineReady )
        {
            if ( captureBaselineDeclined )
                return false;
            // Applying this clean baseline every capture gives passes a known start instead of the prior draw's state.
            // Baseline writes hit the live device; the state block below saves and restores the found state right away.
            IDirect3DStateBlock9* preDefaultsState9 = nullptr;
            // The block is what hands the found state back, so the baseline below is written only once the block
            // exists. Without it, every write would outlive this call and report success on a leaked baseline.
            const HRESULT hrPreDefaultsState9 = pDev9->CreateStateBlock( D3DSBT_ALL, &preDefaultsState9 );
            if ( FAILED( hrPreDefaultsState9 ) || preDefaultsState9 == nullptr )
            {
                captureBaselineDeclined = true;
                ReportReplayIssue( ReplayIssueCaptureBaseline,
                                   "the state block recording the found state could not be created, so the capture baseline is declined" );
                return false;
            }

            const SBaselineWriteResult baseline = ApplyCleanD3D9CaptureBaseline( pDev9 );
            if ( FAILED( baseline.firstRefused ) )
            {
                // Partial baseline is live, so restore found state before declining; read that result too so a failed restore is named.
                const HRESULT hrHandback = preDefaultsState9->Apply();
                ReleaseCom( preDefaultsState9 );
                captureBaselineDeclined = true;
                ReportReplayIssue( ReplayIssueCaptureBaseline,
                                   SUCCEEDED( hrHandback )
                                       ? "a write establishing the capture baseline was refused, so the capture baseline is declined"
                                       : "a write establishing the capture baseline was refused and the found state could not be put back, so every later draw runs on part of it" );
                return false;
            }

            // The apply here is what keeps the baseline from outliving this function on any path that does not reach
            // the capture restore. The block taken before the first write is what makes that possible, and its create
            // is checked above for exactly that reason. A refused hand-back is declined instead of leaving the baseline live.
            const HRESULT hrHandback = preDefaultsState9->Apply();
            ReleaseCom( preDefaultsState9 );
            if ( FAILED( hrHandback ) )
            {
                captureBaselineDeclined = true;
                ReportReplayIssue( ReplayIssueCaptureBaseline,
                                   "the state recorded before the capture baseline could not be put back, so the capture baseline is declined" );
                return false;
            }
            captureBaselineReady = true;
        }
        return originalStage0Token9 != nullptr && captureBaselineReady;
    }

    bool GetOrCompileVS( IDirect3DVertexShader9* pVS9, EMtaVertexFormat fmt,
                         ID3D11VertexShader*& outVS, ID3D11InputLayout*& outIL )
    {
        uint64_t key = 0;
        std::vector<unsigned char> bytecode;
        if ( pVS9 != nullptr )
        {
            auto ptrIt = vsBytecodeKey.find( pVS9 );
            if ( ptrIt != vsBytecodeKey.end() )
            {
                const uint64_t derived = ptrIt->second * 0x9E3779B97F4A7C15ULL +
                                         static_cast<uint64_t>( fmt ) * 0xC2B2AE3D27D4EB4FULL;
                auto cachedIt = vsCache.find( derived );
                if ( cachedIt != vsCache.end() )
                {
                    if ( !cachedIt->second.transient )
                    {
                        outVS = cachedIt->second.vs;
                        outIL = cachedIt->second.il;
                        return outVS != nullptr && outIL != nullptr;
                    }
                    // Drop transient compile/create failure so a later draw retries readback and compile.
                    ReleaseCom( cachedIt->second.vs );
                    ReleaseCom( cachedIt->second.il );
                    vsCache.erase( cachedIt );
                }
            }
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pVS9 ), sizeof( void* ) ) )
                return false;
            const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>( pVS9 );
            using TGetFn = HRESULT ( __stdcall * )( void*, void*, UINT* );
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kShader9SlotGetFunction + 1 ) * sizeof( void* ) ) )
                return false;
            auto pfnGetFn = reinterpret_cast<TGetFn>( vt[kShader9SlotGetFunction] );
            UINT size = 0;
            if ( FAILED( pfnGetFn( pVS9, nullptr, &size ) ) || size == 0 || size > ( 1u << 20 ) )
                return false;
            bytecode.resize( size );
            if ( FAILED( pfnGetFn( pVS9, bytecode.data(), &size ) ) )
                return false;
            const uint64_t bytecodeKey = HashBytesFNV1a( bytecode.data(), bytecode.size(), 0x9E3779B97F4A7C15ULL );
            key = bytecodeKey * 0x9E3779B97F4A7C15ULL +
                  static_cast<uint64_t>( fmt ) * 0xC2B2AE3D27D4EB4FULL;
            if ( ptrIt != vsBytecodeKey.end() )
            {
                if ( ptrIt->second != bytecodeKey )
                    ptrIt->second = bytecodeKey;
            }
            else
            {
                pVS9->AddRef();
                vsBytecodeKey[pVS9] = bytecodeKey;
            }
        }
        else
        {
            key = static_cast<uint64_t>( fmt ) * 0x9E3779B97F4A7C15ULL;
        }

        auto it = vsCache.find( key );
        if ( it != vsCache.end() )
        {
            if ( !it->second.transient )
            {
                outVS = it->second.vs;
                outIL = it->second.il;
                return outVS != nullptr && outIL != nullptr;
            }
            ReleaseCom( it->second.vs );
            ReleaseCom( it->second.il );
            vsCache.erase( it );
        }

        std::string hlsl, err;
        // Only the translate is timed, and only while the record is still worth writing, so a call that compiles
        // nothing pays one comparison rather than a clock read on a path taken once per draw.
        const ULONGLONG translateStart = ( frameCounter <= 5 ) ? GetTickCount64() : 0;
        if ( pVS9 == nullptr )
        {
            CMtaShaderBridge::SynthesizeFixedFunctionHLSL( false, static_cast<int>( fmt ), hlsl );
        }
        else
        {
            CComPtr<ID3DBlob> asmBlob;
            if ( FAILED( D3DDisassemble( bytecode.data(), bytecode.size(),
                                         D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS, nullptr, &asmBlob ) ) || !asmBlob )
            {
                // Cached as failed, because the bytecode cannot change for this hash. Without the negative entry the
                // disassembly would retry every draw; caching it silently would hide why the replica renders nothing.
                ReportReplayIssue( ReplayIssueVSDisassemble,
                                   "a vertex shader could not be disassembled, so every draw that uses it replays with no replica" );
                vsCache[key] = CachedVSEntry{};
                return false;
            }
            if ( !CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( static_cast<const char*>( asmBlob->GetBufferPointer() ),
                                                              false, static_cast<int>( fmt ), hlsl, err ) )
            {
                try
                {
                    // Logged 1 time per session, so include the shader key to identify which shader failed.
                    std::ostringstream text;
                    text << "MtaShaderBridge VS translate failed for key " << std::hex << key << ": " << err;
                    MtaShaderBridgeDebugError( text.str().c_str() );
                }
                catch ( ... )
                {
                }
                vsCache[key] = CachedVSEntry{};
                return false;
            }
        }

        CComPtr<ID3DBlob> dxbc;
        CComPtr<ID3DBlob> errBlob;
        if ( FAILED( D3DCompile( hlsl.data(), hlsl.size(), "MtaBridgeVS", nullptr, nullptr,
                                 "main", "vs_4_0", 0, 0, &dxbc, &errBlob ) ) || !dxbc )
        {
            try
            {
                const char* msg = errBlob ? static_cast<const char*>( errBlob->GetBufferPointer() ) : "unknown compile error";
                std::ostringstream text;
                text << "MtaShaderBridge VS compile failed for key " << std::hex << key << ": " << msg;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            // Mark transient: an out-of-memory compile may succeed later or on a new device.
            CachedVSEntry refusal{};
            refusal.transient = true;
            vsCache[key] = refusal;
            return false;
        }

        CachedVSEntry entry{};
        if ( FAILED( device->CreateVertexShader( dxbc->GetBufferPointer(), dxbc->GetBufferSize(), nullptr, &entry.vs ) ) )
        {
            // A shader that compiles but will not create is otherwise negative-cached with nothing written, leaving a
            // replica that renders nothing silently. Mark the entry transient since the failure can die with the device.
            try
            {
                std::ostringstream text;
                text << "MtaShaderBridge VS create failed for key " << std::hex << key;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            CachedVSEntry refusal{};
            refusal.transient = true;
            vsCache[key] = refusal;
            return false;
        }

        std::vector<D3D11_INPUT_ELEMENT_DESC> layout;
        if ( fmt == EMtaVertexFormat::Skin )
        {
            layout = {
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,     0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "WEIGHTS",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "BONES",    0, DXGI_FORMAT_R8G8B8A8_UINT,      0, 52, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            };
        }
        else if ( fmt == EMtaVertexFormat::Im3D )
        {
            layout = {
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            };
        }
        else
        {
            layout = {
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            };
        }

        if ( FAILED( device->CreateInputLayout( layout.data(), layout.size(), dxbc->GetBufferPointer(),
                                                dxbc->GetBufferSize(), &entry.il ) ) )
        {
            // Report like the create gate; the cached refusal outlives the draw and would silence later mesh failures.
            try
            {
                std::ostringstream text;
                text << "MtaShaderBridge VS input layout create failed for key " << std::hex << key
                     << " and vertex format " << static_cast<int>( fmt );
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            ReleaseCom( entry.vs );
            CachedVSEntry refusal{};
            refusal.transient = true;
            vsCache[key] = refusal;
            return false;
        }

        vsCache[key] = entry;
        RecordShaderTranslate( "vs", key, translateStart );
        outVS = entry.vs;
        outIL = entry.il;
        return true;
    }

    bool GetOrCompilePS( IDirect3DPixelShader9* pPS9, ID3D11PixelShader*& outPS )
    {
        uint64_t key = 0x517CC1B727220A95ULL;
        std::vector<unsigned char> bytecode;
        if ( pPS9 != nullptr )
        {
            auto ptrIt = psBytecodeKey.find( pPS9 );
            if ( ptrIt != psBytecodeKey.end() )
            {
                auto cachedIt = psCache.find( ptrIt->second );
                if ( cachedIt != psCache.end() )
                {
                    if ( !cachedIt->second.transient )
                    {
                        outPS = cachedIt->second.ps;
                        return outPS != nullptr;
                    }
                    // Drop transient compile/create failure so a later draw retries bytecode read and compile.
                    ReleaseCom( cachedIt->second.ps );
                    psCache.erase( cachedIt );
                }
            }
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pPS9 ), sizeof( void* ) ) )
                return false;
            const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>( pPS9 );
            using TGetFn = HRESULT ( __stdcall * )( void*, void*, UINT* );
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kShader9SlotGetFunction + 1 ) * sizeof( void* ) ) )
                return false;
            auto pfnGetFn = reinterpret_cast<TGetFn>( vt[kShader9SlotGetFunction] );
            UINT size = 0;
            if ( FAILED( pfnGetFn( pPS9, nullptr, &size ) ) || size == 0 || size > ( 1u << 20 ) )
                return false;
            bytecode.resize( size );
            if ( FAILED( pfnGetFn( pPS9, bytecode.data(), &size ) ) )
                return false;
            key = HashBytesFNV1a( bytecode.data(), bytecode.size(), 0x517CC1B727220A95ULL );
            if ( ptrIt != psBytecodeKey.end() )
                ptrIt->second = key;
            else
            {
                pPS9->AddRef();
                psBytecodeKey[pPS9] = key;
            }
        }

        auto it = psCache.find( key );
        if ( it != psCache.end() )
        {
            if ( !it->second.transient )
            {
                outPS = it->second.ps;
                return outPS != nullptr;
            }
            ReleaseCom( it->second.ps );
            psCache.erase( it );
        }

        std::string hlsl, err;
        // Assembly-parsed colour mask; fixed-function stays 0 and publication adds target 0.
        unsigned parsedColorMask = 0u;
        // Same gate as the vertex side: the clock read is skipped once the record can no longer be written.
        const ULONGLONG translateStart = ( frameCounter <= 5 ) ? GetTickCount64() : 0;
        if ( pPS9 == nullptr )
        {
            CMtaShaderBridge::SynthesizeFixedFunctionHLSL( true, 0, hlsl );
        }
        else
        {
            CComPtr<ID3DBlob> asmBlob;
            if ( FAILED( D3DDisassemble( bytecode.data(), bytecode.size(),
                                         D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS, nullptr, &asmBlob ) ) || !asmBlob )
            {
                // Cached as failed, because the bytecode cannot change for this hash. Without the negative entry the
                // disassembly would retry each draw; caching it silently would hide why the replica is missing.
                ReportReplayIssue( ReplayIssuePSDisassemble,
                                   "a pixel shader could not be disassembled, so every draw that uses it replays with no replica" );
                psCache[key] = CachedPSEntry{};
                return false;
            }
            if ( !CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( static_cast<const char*>( asmBlob->GetBufferPointer() ),
                                                              true, 0, hlsl, err, &parsedColorMask ) )
            {
                try
                {
                    std::ostringstream text;
                    text << "MtaShaderBridge PS translate failed for key " << std::hex << key << ": " << err;
                    MtaShaderBridgeDebugError( text.str().c_str() );
                }
                catch ( ... )
                {
                }
                psCache[key] = CachedPSEntry{};
                return false;
            }
        }

        CComPtr<ID3DBlob> dxbc;
        CComPtr<ID3DBlob> errBlob;
        if ( FAILED( D3DCompile( hlsl.data(), hlsl.size(), "MtaBridgePS", nullptr, nullptr,
                                 "main", "ps_4_0", 0, 0, &dxbc, &errBlob ) ) || !dxbc )
        {
            try
            {
                const char* msg = errBlob ? static_cast<const char*>( errBlob->GetBufferPointer() ) : "unknown compile error";
                std::ostringstream text;
                text << "MtaShaderBridge PS compile failed for key " << std::hex << key << ": " << msg;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            // Mark transient: an out-of-memory compile may succeed later or on a new device.
            CachedPSEntry refusal{};
            refusal.transient = true;
            psCache[key] = refusal;
            return false;
        }

        CachedPSEntry entry{};
        if ( FAILED( device->CreatePixelShader( dxbc->GetBufferPointer(), dxbc->GetBufferSize(), nullptr, &entry.ps ) ) )
        {
            // Report like the vertex create gate; the cached refusal would otherwise fail later draws silently.
            try
            {
                std::ostringstream text;
                text << "MtaShaderBridge PS create failed for key " << std::hex << key;
                MtaShaderBridgeDebugError( text.str().c_str() );
            }
            catch ( ... )
            {
            }
            CachedPSEntry refusal{};
            refusal.transient = true;
            psCache[key] = refusal;
            return false;
        }

        // Replica always declares SV_Target0 plus higher parsed bits, so published mask = parse | 1.
        entry.writesColorMask = parsedColorMask | 1u;
        // Reflection mismatch means the compiler dropped a target the source fills; UINT32_MAX means unreadable and is skipped.
        const uint32_t reflectedMask = WritesColorMaskFromReflection( dxbc->GetBufferPointer(), dxbc->GetBufferSize() );
        if ( reflectedMask != UINT32_MAX && reflectedMask != entry.writesColorMask )
        {
            try
            {
                std::ostringstream text;
                text << "the compiled replica declares a different set of colour outputs than the assembly writes, so a "
                        "target the source fills has none (assembly 0x" << entry.writesColorMask
                     << ", replica 0x" << reflectedMask << ")";
                ReportReplayIssue( ReplayIssueColorMaskReflectedDisagree, text.str().c_str() );
            }
            catch ( ... )
            {
                ReportReplayIssue( ReplayIssueColorMaskReflectedDisagree,
                                   "the compiled replica declares a different set of colour outputs than the assembly writes" );
            }
        }
        psCache[key] = entry;
        // Insert-only: an existing key is refused, since a second mask for 1 shader object is how this index loses its meaning.
        if ( !g_psColorMasks.emplace( entry.ps, entry.writesColorMask ).second )
            ReportReplayIssue( ReplayIssueColorMaskRepublished,
                               "a shader object already carried a colour-output mask when this one was published" );
        RecordShaderTranslate( "ps", key, translateStart );
        outPS = entry.ps;
        return true;
    }

    static bool MapD3D9TexFormat( D3DFORMAT fmt9, DXGI_FORMAT& fmt11Out, bool& forceOpaqueAlpha, bool& isCompressed, bool& expandLuminance, uint32_t& blockBytes )
    {
        forceOpaqueAlpha = false;
        isCompressed = false;
        expandLuminance = false;
        blockBytes = 4;
        switch ( fmt9 )
        {
            case D3DFMT_A8R8G8B8:      fmt11Out = DXGI_FORMAT_B8G8R8A8_UNORM; return true;
            case D3DFMT_X8R8G8B8:      fmt11Out = DXGI_FORMAT_B8G8R8A8_UNORM; forceOpaqueAlpha = true; return true;
            case D3DFMT_A8B8G8R8:      fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
            case D3DFMT_X8B8G8R8:      fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; forceOpaqueAlpha = true; return true;
            case D3DFMT_R5G6B5:        fmt11Out = DXGI_FORMAT_B5G6R5_UNORM; blockBytes = 2; return true;
            case D3DFMT_A1R5G5B5:      fmt11Out = DXGI_FORMAT_B5G5R5A1_UNORM; blockBytes = 2; return true;
            case D3DFMT_A8:            fmt11Out = DXGI_FORMAT_A8_UNORM; blockBytes = 1; return true;
            case D3DFMT_L8:            fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; expandLuminance = true; return true;
            case D3DFMT_R32F:          fmt11Out = DXGI_FORMAT_R32_FLOAT; blockBytes = 4; return true;
            case D3DFMT_A16B16G16R16F: fmt11Out = DXGI_FORMAT_R16G16B16A16_FLOAT; blockBytes = 8; return true;
            case D3DFMT_A32B32G32R32F: fmt11Out = DXGI_FORMAT_R32G32B32A32_FLOAT; blockBytes = 16; return true;
            case D3DFMT_DXT1:          fmt11Out = DXGI_FORMAT_BC1_UNORM; isCompressed = true; blockBytes = 8; return true;
            case D3DFMT_DXT2:
            case D3DFMT_DXT3:          fmt11Out = DXGI_FORMAT_BC2_UNORM; isCompressed = true; blockBytes = 16; return true;
            case D3DFMT_DXT4:
            case D3DFMT_DXT5:          fmt11Out = DXGI_FORMAT_BC3_UNORM; isCompressed = true; blockBytes = 16; return true;
            default:                   return false;
        }
    }

    ID3D11ShaderResourceView* MirrorD3D9Texture( IDirect3DBaseTexture9* pTex9, IDirect3DDevice9* pDev9 )
    {
        if ( pTex9 == nullptr || pDev9 == nullptr || device == nullptr || context == nullptr )
            return nullptr;

        // Validate object and full vtable span through UnlockRect before any virtual call; also covers the derived calls.
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pTex9 ), sizeof( void* ) ) )
            return nullptr;
        {
            void** const vt = *reinterpret_cast<void***>( pTex9 );
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kTexture9SlotUnlockRect + 1 ) * sizeof( void* ) ) )
                return nullptr;
        }

        // Checked before the per-texture descriptor work: a texture bound by many draws derives 1 descriptor, not 1 per bind.
        auto fastLookup = texCache.find( pTex9 );
        if ( fastLookup != texCache.end() )
        {
            MirroredTexEntry& fast = fastLookup->second;
            if ( fast.srv11 != nullptr && fast.lastExaminedFrame == frameCounter )
            {
                bool tokenMatches = true;
                if ( fast.hasAbaToken )
                {
                    uint64_t liveToken = 0;
                    DWORD tokenSize = sizeof( liveToken );
                    tokenMatches = SUCCEEDED( pTex9->GetPrivateData( kMtaBridgeTexTokenGuid, &liveToken, &tokenSize ) ) &&
                                   tokenSize == sizeof( liveToken ) && liveToken == fast.abaToken;
                }
                if ( tokenMatches )
                {
                    fast.srv11->AddRef();
                    return fast.srv11;
                }
            }
        }

        const D3DRESOURCETYPE resType = pTex9->GetType();
        if ( resType != D3DRTYPE_TEXTURE && resType != D3DRTYPE_CUBETEXTURE )
            return nullptr;

        D3DSURFACE_DESC desc{};
        const bool isCube = ( resType == D3DRTYPE_CUBETEXTURE );
        if ( !isCube )
        {
            auto* tex2d = static_cast<IDirect3DTexture9*>( pTex9 );
            if ( FAILED( tex2d->GetLevelDesc( 0, &desc ) ) )
                return nullptr;
        }
        else
        {
            auto* texCube = static_cast<IDirect3DCubeTexture9*>( pTex9 );
            if ( FAILED( texCube->GetLevelDesc( 0, &desc ) ) )
                return nullptr;
        }

        DXGI_FORMAT fmt11 = DXGI_FORMAT_UNKNOWN;
        bool forceOpaque = false;
        bool isCompressed = false;
        bool expandLuma = false;
        uint32_t blockBytes = 4;
        if ( !MapD3D9TexFormat( desc.Format, fmt11, forceOpaque, isCompressed, expandLuma, blockBytes ) )
            return nullptr;

        // Looked up before insertion so the entry can hold a reference on its own key. The key is an address the draw
        // that captured it may release long before the prune reaches the entry, and a recycled address would hand one
        // texture's mirror to another; holding a reference keeps the address the entry names alive for as long as the
        // entry exists. The hash views add and remove their reference at exactly the same two points.
        auto texIt = texCache.find( pTex9 );
        if ( texIt == texCache.end() )
        {
            pTex9->AddRef();
            texIt = texCache.emplace( pTex9, MirroredTexEntry{} ).first;
        }
        MirroredTexEntry& entry = texIt->second;
        entry.lastUsedFrame = frameCounter;
        entry.lastUsedMs = GetTickCount64();
        // Stamped before the fast path returns, so only a translation that actually runs reaches the total below.
        const ULONGLONG mirrorStartMs = GetTickCount64();

        // Enforced here, since the frame sweep only knows a frame interval. 1 LRU drop per insert holds the cap; none is in use.
        if ( texCache.size() >= kMaxMirroredTextures )
        {
            auto lru = texCache.end();
            auto oldest = texCache.end();
            for ( auto it = texCache.begin(); it != texCache.end(); ++it )
            {
                if ( &it->second == &entry )
                    continue;
                if ( oldest == texCache.end() || it->second.lastUsedFrame < oldest->second.lastUsedFrame )
                    oldest = it;
                // A preference, not a veto: a burst fills the cap inside 1 floor window, so only the globally oldest drops.
                if ( frameCounter - it->second.lastUsedFrame <= kMirrorEvictIdleFloorFrames )
                    continue;
                if ( lru == texCache.end() || it->second.lastUsedFrame < lru->second.lastUsedFrame )
                    lru = it;
            }
            if ( lru == texCache.end() )
                lru = oldest;
            if ( lru != texCache.end() )
            {
                ReleaseCom( lru->second.srv11 );
                ReleaseCom( lru->second.tex11 );
                ReleaseCom( lru->second.sysSurf9 );
                ReleaseCom( lru->second.shared9Surf );
                // The entry's reference on its own key, given back at the same point the entry is dropped.
                lru->first->Release();
                texCache.erase( lru );
            }
        }

        const bool isDynamic = ( desc.Pool == D3DPOOL_DEFAULT ) &&
                               ( ( desc.Usage & ( D3DUSAGE_RENDERTARGET | D3DUSAGE_DYNAMIC ) ) != 0 );
        const bool isManaged = ( desc.Pool == D3DPOOL_MANAGED ) && !isCube;

        const UINT arraySlices = isCube ? 6u : 1u;
        const UINT srcMipLevels = isCube
            ? static_cast<IDirect3DCubeTexture9*>( pTex9 )->GetLevelCount()
            : static_cast<IDirect3DTexture9*>( pTex9 )->GetLevelCount();
        // D3D9 samples a mip chain, and carpaint roughness rides on the cubemap LOD bias, so a one-level mirror
        // leaves every minified sample sharp. The chain is generated by the device from the uploaded level 0
        // rather than locked level by level, and only where the format reports autogen support; anything else
        // keeps the single-level mirror it had before.
        UINT formatSupport = 0;
        const bool mipAuto = ( srcMipLevels > 1u ) && !expandLuma &&
                             SUCCEEDED( device->CheckFormatSupport( fmt11, &formatSupport ) ) &&
                             ( formatSupport & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN ) != 0;
        // Every texture the game ships is compressed, where the device reports no autogen support, so that chain is
        // mirrored by hand from the levels the source already holds. Zero here means the device fills the chain itself.
        const UINT mirrorMips = mipAuto ? 0u : ( ( !expandLuma && srcMipLevels > 1u ) ? srcMipLevels : 1u );
        const UINT rows = isCompressed ? (std::max)( 1u, ( desc.Height + 3u ) / 4u ) : desc.Height;
        const UINT rowBytes = isCompressed ? (std::max)( 1u, ( desc.Width + 3u ) / 4u ) * blockBytes : desc.Width * blockBytes;
        const uint32_t srcBlockBytes = expandLuma ? 1u : blockBytes;
        const UINT srcRowBytes = isCompressed ? rowBytes : desc.Width * srcBlockBytes;
        const bool checkAllManagedRows = isManaged && ( static_cast<uint64_t>( rows ) * srcRowBytes <= 131072ull );

        // A serial chain is latency-bound, so a 64 KB band is ~8,200 steps across 4 lanes. Word i takes lane i & 3.
        auto hashManagedBand = []( const unsigned char* bits, INT pitch, UINT numRows, UINT bytesPerRow, uint32_t band, uint32_t stride ) -> uint64_t
        {
            const uint64_t bandSeed = 14695981039346656037ULL ^ ( static_cast<uint64_t>( band ) * 0x9E3779B97F4A7C15ULL );
            uint64_t lane[4] =
            {
                bandSeed,
                bandSeed ^ 0x9E3779B97F4A7C15ULL,
                bandSeed ^ 0xC2B2AE3D27D4EB4FULL,
                bandSeed ^ 0x165667B19E3779F9ULL
            };
            if ( bits == nullptr || pitch <= 0 || numRows == 0 || bytesPerRow == 0 || static_cast<UINT>( pitch ) < bytesPerRow )
                return lane[0];
            for ( UINT y = band; y < numRows; y += stride )
            {
                const unsigned char* row = bits + static_cast<size_t>( y ) * static_cast<size_t>( pitch );
                const UINT words = bytesPerRow / 8u;
                UINT w = 0;
                for ( ; w + 4u <= words; w += 4u )
                {
                    uint64_t v0 = 0;
                    uint64_t v1 = 0;
                    uint64_t v2 = 0;
                    uint64_t v3 = 0;
                    std::memcpy( &v0, row + static_cast<size_t>( w ) * 8u, 8 );
                    std::memcpy( &v1, row + static_cast<size_t>( w + 1u ) * 8u, 8 );
                    std::memcpy( &v2, row + static_cast<size_t>( w + 2u ) * 8u, 8 );
                    std::memcpy( &v3, row + static_cast<size_t>( w + 3u ) * 8u, 8 );
                    lane[0] = ( lane[0] ^ v0 ) * 1099511628211ULL;
                    lane[1] = ( lane[1] ^ v1 ) * 1099511628211ULL;
                    lane[2] = ( lane[2] ^ v2 ) * 1099511628211ULL;
                    lane[3] = ( lane[3] ^ v3 ) * 1099511628211ULL;
                }
                for ( ; w < words; ++w )
                {
                    uint64_t v = 0;
                    std::memcpy( &v, row + static_cast<size_t>( w ) * 8u, 8 );
                    lane[w & 3u] = ( lane[w & 3u] ^ v ) * 1099511628211ULL;
                }
                const UINT byteStart = words * 8u;
                for ( UINT b = byteStart; b < bytesPerRow; ++b )
                    lane[( b / 8u ) & 3u] = ( lane[( b / 8u ) & 3u] ^ row[b] ) * 1099511628211ULL;
            }
            uint64_t h = ( lane[0] ^ lane[1] ) * 1099511628211ULL;
            h = ( h ^ lane[2] ) * 1099511628211ULL;
            h = ( h ^ lane[3] ) * 1099511628211ULL;
            return h;
        };

        auto recordManagedHashes = [&]( const unsigned char* bits, INT pitch )
        {
            if ( checkAllManagedRows )
            {
                entry.bandHashes[0] = hashManagedBand( bits, pitch, rows, srcRowBytes, 0u, kManagedBandsAll );
            }
            else
            {
                for ( uint32_t b = 0; b < kManagedBandsRotating; ++b )
                    entry.bandHashes[b] = hashManagedBand( bits, pitch, rows, srcRowBytes, b, kManagedBandsRotating );
            }
            entry.hasBandHashes = true;
        };

        std::vector<unsigned char> scratch;
        auto uploadLockedSlice = [&]( UINT slice, const D3DLOCKED_RECT& locked )
        {
            if ( locked.pBits != nullptr && locked.Pitch > 0 )
            {
                const unsigned char* uploadPtr = static_cast<const unsigned char*>( locked.pBits );
                UINT uploadPitch = static_cast<UINT>( locked.Pitch );

                if ( forceOpaque && !isCompressed && blockBytes == 4 )
                {
                    scratch.resize( static_cast<size_t>( rows ) * rowBytes );
                    for ( UINT y = 0; y < rows; ++y )
                    {
                        const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                        unsigned char* d = scratch.data() + static_cast<size_t>( y ) * rowBytes;
                        std::memcpy( d, s, rowBytes );
                        for ( UINT x = 0; x < desc.Width; ++x )
                            d[static_cast<size_t>( x ) * 4u + 3] = 0xFF;
                    }
                    uploadPtr = scratch.data();
                    uploadPitch = rowBytes;
                }
                else if ( expandLuma )
                {
                    // D3D9 samples a luminance texture as (L,L,L,1); no one-byte DXGI format does, so the
                    // mirror carries four channels and the luminance is repeated here.
                    scratch.resize( static_cast<size_t>( rows ) * rowBytes );
                    for ( UINT y = 0; y < rows; ++y )
                    {
                        const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                        unsigned char* d = scratch.data() + static_cast<size_t>( y ) * rowBytes;
                        for ( UINT x = 0; x < desc.Width; ++x )
                        {
                            const unsigned char l = s[x];
                            d[static_cast<size_t>( x ) * 4u + 0] = l;
                            d[static_cast<size_t>( x ) * 4u + 1] = l;
                            d[static_cast<size_t>( x ) * 4u + 2] = l;
                            d[static_cast<size_t>( x ) * 4u + 3] = 0xFF;
                        }
                    }
                    uploadPtr = scratch.data();
                    uploadPitch = rowBytes;
                }
                else if ( static_cast<UINT>( locked.Pitch ) < srcRowBytes )
                {
                    uploadPtr = nullptr;
                }

                if ( uploadPtr != nullptr )
                {
                    // The level count is the stride between faces, so a chain texture puts face 1 at the subresource a
                    // single-level value would land inside face 0.
                    const UINT subres = D3D11CalcSubresource( 0, slice, entry.mipMirror );
                    context->UpdateSubresource( entry.tex11, subres, nullptr, uploadPtr, uploadPitch, 0 );
                    g_bridgeCost.mirrorBytes += static_cast<unsigned long long>( rows ) * uploadPitch;
                }
            }
        };

        // Compressed formats carry no autogen support, so the chain the source already holds is copied level by level.
        auto uploadRemainingMips = [&]( UINT slice )
        {
            const UINT mipCount = entry.mipMirror;
            if ( mipCount <= 1u || expandLuma )
                return;

            // One place knows how to release a level, so every path that locks one releases it through here.
            auto unlockMip = [&]( UINT level )
            {
                if ( isCube )
                    static_cast<IDirect3DCubeTexture9*>( pTex9 )->UnlockRect( static_cast<D3DCUBEMAP_FACES>( slice ), level );
                else
                    static_cast<IDirect3DTexture9*>( pTex9 )->UnlockRect( level );
            };

            for ( UINT mip = 1; mip < mipCount; ++mip )
            {
                D3DLOCKED_RECT mipLocked{};
                const HRESULT hrMip = isCube
                    ? static_cast<IDirect3DCubeTexture9*>( pTex9 )->LockRect( static_cast<D3DCUBEMAP_FACES>( slice ), mip, &mipLocked, nullptr, D3DLOCK_READONLY )
                    : static_cast<IDirect3DTexture9*>( pTex9 )->LockRect( mip, &mipLocked, nullptr, D3DLOCK_READONLY );
                if ( !SUCCEEDED( hrMip ) || mipLocked.pBits == nullptr || mipLocked.Pitch <= 0 )
                {
                    // A lock that succeeded stays held until it is released, so a level that yielded no bits is released
                    // before the loop moves on.
                    if ( SUCCEEDED( hrMip ) )
                        unlockMip( mip );
                    continue;
                }

                const UINT levelWidth = (std::max)( 1u, desc.Width >> mip );
                const UINT levelHeight = (std::max)( 1u, desc.Height >> mip );
                const UINT levelRowBytes = isCompressed
                    ? (std::max)( 1u, ( levelWidth + 3u ) / 4u ) * blockBytes
                    : levelWidth * blockBytes;
                if ( static_cast<UINT>( mipLocked.Pitch ) >= levelRowBytes )
                {
                    context->UpdateSubresource( entry.tex11, D3D11CalcSubresource( mip, slice, mipCount ),
                                                nullptr, mipLocked.pBits, static_cast<UINT>( mipLocked.Pitch ), 0 );
                    g_bridgeCost.mirrorBytes += static_cast<unsigned long long>( levelHeight ) *
                                                static_cast<unsigned long long>( mipLocked.Pitch );
                }

                unlockMip( mip );
            }
        };

        bool entryValid = ( entry.srv11 != nullptr && entry.width == desc.Width && entry.height == desc.Height &&
                            entry.fmt9 == desc.Format && entry.isCube == isCube &&
                            entry.srcMipLevels == srcMipLevels );
        if ( entryValid && entry.hasAbaToken )
        {
            uint64_t liveToken = 0;
            DWORD tokenSize = sizeof( liveToken );
            if ( FAILED( pTex9->GetPrivateData( kMtaBridgeTexTokenGuid, &liveToken, &tokenSize ) ) ||
                 tokenSize != sizeof( liveToken ) || liveToken != entry.abaToken )
            {
                entryValid = false;
            }
        }

        if ( entryValid )
        {
            if ( entry.lastExaminedFrame == frameCounter || ( !isDynamic && !isManaged ) )
            {
                entry.lastExaminedFrame = frameCounter;
                entry.srv11->AddRef();
                return entry.srv11;
            }
            if ( isDynamic && entry.shared9Surf != nullptr && entry.mipMirror == 1 )
            {
                // Mirror and target are 1 surface to the driver, so a GPU copy refreshes it whole, with no readback or upload.
                // Drop the shared surface after a refused copy; keep readback for this entry instead of retrying every frame.
                auto* srcTex = static_cast<IDirect3DTexture9*>( pTex9 );
                IDirect3DSurface9* pSrcSurf = nullptr;
                bool copied = false;
                if ( SUCCEEDED( srcTex->GetSurfaceLevel( 0, &pSrcSurf ) ) && pSrcSurf != nullptr )
                {
                    copied = SUCCEEDED( pDev9->StretchRect( pSrcSurf, nullptr, entry.shared9Surf, nullptr, D3DTEXF_NONE ) );
                    ReleaseCom( pSrcSurf );
                }
                if ( copied )
                {
                    entry.lastExaminedFrame = frameCounter;
                    entry.srv11->AddRef();
                    return entry.srv11;
                }
                ReleaseCom( entry.shared9Surf );
            }
            if ( isManaged )
            {
                auto* tex2d = static_cast<IDirect3DTexture9*>( pTex9 );
                D3DLOCKED_RECT locked{};
                HRESULT hrLock = tex2d->LockRect( 0, &locked, nullptr, D3DLOCK_READONLY );
                if ( FAILED( hrLock ) )
                    hrLock = tex2d->LockRect( 0, &locked, nullptr, 0 );
                if ( SUCCEEDED( hrLock ) && locked.pBits != nullptr && locked.Pitch > 0 )
                {
                    const uint32_t band = checkAllManagedRows ? 0u : ( frameCounter % kManagedBandsRotating );
                    const uint32_t stride = checkAllManagedRows ? kManagedBandsAll : kManagedBandsRotating;
                    const uint64_t curHash = hashManagedBand( static_cast<const unsigned char*>( locked.pBits ),
                                                              locked.Pitch, rows, srcRowBytes, band, stride );
                    if ( entry.hasBandHashes && curHash == entry.bandHashes[band] )
                    {
                        tex2d->UnlockRect( 0 );
                        entry.lastExaminedFrame = frameCounter;
                        entry.srv11->AddRef();
                        return entry.srv11;
                    }
                    recordManagedHashes( static_cast<const unsigned char*>( locked.pBits ), locked.Pitch );
                    uploadLockedSlice( 0, locked );
                    uploadRemainingMips( 0 );
                    if ( entry.mipAuto )
                        context->GenerateMips( entry.srv11 );
                    tex2d->UnlockRect( 0 );
                    entry.lastExaminedFrame = frameCounter;
                    entry.srv11->AddRef();
                    return entry.srv11;
                }
                if ( SUCCEEDED( hrLock ) )
                    tex2d->UnlockRect( 0 );
                // Stamped although the lock failed: the entry was examined and answered from the mirror it already holds.
                entry.lastExaminedFrame = frameCounter;
                entry.srv11->AddRef();
                return entry.srv11;
            }
        }
        else
        {
            ReleaseCom( entry.srv11 );
            ReleaseCom( entry.tex11 );
            ReleaseCom( entry.sysSurf9 );
            ReleaseCom( entry.shared9Surf );
            entry.hasAbaToken = false;
            entry.abaToken = 0;
            entry.hasBandHashes = false;

            D3D11_TEXTURE2D_DESC td{};
            td.Width = desc.Width;
            td.Height = desc.Height;
            td.MipLevels = mirrorMips;
            td.ArraySize = arraySlices;
            td.Format = fmt11;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            // A dynamic target cannot be polled cheaply, so its mirror is worth sharing; a refusal just clears the bit.
            const bool shareable = isDynamic && !isCube && arraySlices == 1 && !mipAuto && srcMipLevels == 1 &&
                                   ( desc.Usage & D3DUSAGE_RENDERTARGET ) != 0;
            // GenerateMips and D3D9 shared-mirror opens need BIND_RENDER_TARGET; SRV is still needed for sampling.
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                           ( ( mipAuto || shareable ) ? D3D11_BIND_RENDER_TARGET : 0 );
            td.MiscFlags = ( isCube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0 ) |
                           ( mipAuto ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0 ) |
                           ( shareable ? D3D11_RESOURCE_MISC_SHARED : 0 );

            if ( shareable && FAILED( device->CreateTexture2D( &td, nullptr, &entry.tex11 ) ) )
            {
                ReleaseCom( entry.tex11 );
                td.MiscFlags &= ~static_cast<UINT>( D3D11_RESOURCE_MISC_SHARED );
            }

            if ( entry.tex11 == nullptr &&
                 ( FAILED( device->CreateTexture2D( &td, nullptr, &entry.tex11 ) ) || entry.tex11 == nullptr ) )
            {
                ReleaseCom( entry.tex11 );
                if ( !mipAuto )
                    return nullptr;
                // The chain allocation is the only part of this path that can fail on a format the support query
                // passed, so the single-level mirror remains the fallback.
                td.MipLevels = 1;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                td.MiscFlags = isCube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
                if ( FAILED( device->CreateTexture2D( &td, nullptr, &entry.tex11 ) ) || entry.tex11 == nullptr )
                {
                    ReleaseCom( entry.tex11 );
                    return nullptr;
                }
                entry.mipAuto = false;
            }
            else
            {
                entry.mipAuto = mipAuto;
            }

            // Read back rather than assumed: a chain requested as zero levels comes back with the count the device
            // chose, and the subresource index for every face and level is computed from it.
            D3D11_TEXTURE2D_DESC createdDesc{};
            entry.tex11->GetDesc( &createdDesc );
            entry.mipMirror = (std::max)( 1u, createdDesc.MipLevels );

            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format = fmt11;
            if ( isCube )
            {
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
                srvd.TextureCube.MipLevels = entry.mipAuto ? static_cast<UINT>( -1 ) : entry.mipMirror;
            }
            else
            {
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvd.Texture2D.MipLevels = entry.mipAuto ? static_cast<UINT>( -1 ) : entry.mipMirror;
            }
            if ( FAILED( device->CreateShaderResourceView( entry.tex11, &srvd, &entry.srv11 ) ) || entry.srv11 == nullptr )
            {
                ReleaseCom( entry.tex11 );
                return nullptr;
            }

            // A completed translation and the time it held the frame thread: a hitch on a game load is attributed here.
            ++g_bridgeCost.mirrorUploads;
            g_bridgeCost.mirrorMs += GetTickCount64() - mirrorStartMs;

            // The shared path needs a D3D9 name for the same surface; resolved once at creation, and a refusal is final.
            if ( ( td.MiscFlags & D3D11_RESOURCE_MISC_SHARED ) != 0 )
            {
                IDXGIResource* pShareRes = nullptr;
                HANDLE hShare = nullptr;
                if ( SUCCEEDED( entry.tex11->QueryInterface( __uuidof( IDXGIResource ), reinterpret_cast<void**>( &pShareRes ) ) ) &&
                     pShareRes != nullptr && SUCCEEDED( pShareRes->GetSharedHandle( &hShare ) ) && hShare != nullptr )
                {
                    IDirect3DTexture9* pShared9 = nullptr;
                    const HRESULT hrMirrorOpen = pDev9->CreateTexture( desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
                                                                      desc.Format, D3DPOOL_DEFAULT, &pShared9, &hShare );
                    if ( FAILED( hrMirrorOpen ) || pShared9 == nullptr )
                    {
                        ReportReplayIssue( ReplayIssueSharedMirrorOpen,
                                          "the shared-mirror D3D9 texture could not be opened, so this mirror keeps using the readback upload path" );
                    }
                    else if ( FAILED( pShared9->GetSurfaceLevel( 0, &entry.shared9Surf ) ) || entry.shared9Surf == nullptr )
                    {
                        ReportReplayIssue( ReplayIssueSharedMirrorLevel,
                                          "the shared-mirror D3D9 level 0 surface could not be obtained, so this mirror keeps using the readback upload path" );
                    }
                    ReleaseCom( pShared9 );
                }
                ReleaseCom( pShareRes );
            }

            entry.width = desc.Width;
            entry.height = desc.Height;
            entry.fmt9 = desc.Format;
            entry.fmt11 = fmt11;
            entry.pool9 = desc.Pool;
            entry.usage9 = desc.Usage;
            entry.isCube = isCube;
            entry.isDynamic = isDynamic;
            entry.srcMipLevels = srcMipLevels;

            uint64_t tok = nextTexToken++;
            if ( tok == 0 )
                tok = nextTexToken++;
            if ( SUCCEEDED( pTex9->SetPrivateData( kMtaBridgeTexTokenGuid, &tok, sizeof( tok ), 0 ) ) )
            {
                entry.abaToken = tok;
                entry.hasAbaToken = true;
            }
        }

        for ( UINT slice = 0; slice < arraySlices; ++slice )
        {
            D3DLOCKED_RECT locked{};
            bool lockedOk = false;
            IDirect3DSurface9* pLockedSurf = nullptr;
            IDirect3DSurface9* pLevelSurf = nullptr;
            HRESULT hrTexLock = E_FAIL;
            // One place knows how to release a texture level, so every path that locks one releases it through here.
            auto unlockTextureLevel = [&]()
            {
                if ( !isCube )
                    static_cast<IDirect3DTexture9*>( pTex9 )->UnlockRect( 0 );
                else
                    static_cast<IDirect3DCubeTexture9*>( pTex9 )->UnlockRect( static_cast<D3DCUBEMAP_FACES>( slice ), 0 );
            };

            // One place decides which object the slice lock was taken on, so both the surface and the texture level
            // reach the release from a single site.
            auto unlockSlice = [&]()
            {
                if ( pLockedSurf != nullptr )
                    pLockedSurf->UnlockRect();
                else
                    unlockTextureLevel();
            };

            if ( !isCube )
            {
                auto* tex2d = static_cast<IDirect3DTexture9*>( pTex9 );
                if ( ( desc.Usage & D3DUSAGE_RENDERTARGET ) != 0 )
                {
                    if ( SUCCEEDED( tex2d->GetSurfaceLevel( 0, &pLevelSurf ) ) && pLevelSurf != nullptr )
                    {
                        if ( entry.sysSurf9 == nullptr )
                        {
                            pDev9->CreateOffscreenPlainSurface( desc.Width, desc.Height, desc.Format,
                                                                D3DPOOL_SYSTEMMEM, &entry.sysSurf9, nullptr );
                        }
                        if ( entry.sysSurf9 != nullptr && SUCCEEDED( pDev9->GetRenderTargetData( pLevelSurf, entry.sysSurf9 ) ) )
                        {
                            // A lock that succeeded stays held until it is released, so the surface is recorded here and
                            // released by the single slice release below whether or not it yielded bits.
                            hrTexLock = entry.sysSurf9->LockRect( &locked, nullptr, D3DLOCK_READONLY );
                            if ( SUCCEEDED( hrTexLock ) )
                            {
                                pLockedSurf = entry.sysSurf9;
                                lockedOk = locked.pBits != nullptr;
                            }
                        }
                        pLevelSurf->Release();
                    }
                }
                else
                {
                    hrTexLock = tex2d->LockRect( 0, &locked, nullptr, D3DLOCK_READONLY );
                    if ( FAILED( hrTexLock ) )
                        hrTexLock = tex2d->LockRect( 0, &locked, nullptr, 0 );
                    lockedOk = SUCCEEDED( hrTexLock ) && locked.pBits != nullptr;
                }
            }
            else
            {
                auto* texCube = static_cast<IDirect3DCubeTexture9*>( pTex9 );
                const D3DCUBEMAP_FACES face = static_cast<D3DCUBEMAP_FACES>( slice );
                if ( ( desc.Usage & D3DUSAGE_RENDERTARGET ) != 0 )
                {
                    if ( SUCCEEDED( texCube->GetCubeMapSurface( face, 0, &pLevelSurf ) ) && pLevelSurf != nullptr )
                    {
                        if ( entry.sysSurf9 == nullptr )
                        {
                            pDev9->CreateOffscreenPlainSurface( desc.Width, desc.Height, desc.Format,
                                                                D3DPOOL_SYSTEMMEM, &entry.sysSurf9, nullptr );
                        }
                        if ( entry.sysSurf9 != nullptr && SUCCEEDED( pDev9->GetRenderTargetData( pLevelSurf, entry.sysSurf9 ) ) )
                        {
                            // A lock that succeeded stays held until it is released, so the surface is recorded here and
                            // released by the single slice release below whether or not it yielded bits.
                            hrTexLock = entry.sysSurf9->LockRect( &locked, nullptr, D3DLOCK_READONLY );
                            if ( SUCCEEDED( hrTexLock ) )
                            {
                                pLockedSurf = entry.sysSurf9;
                                lockedOk = locked.pBits != nullptr;
                            }
                        }
                        pLevelSurf->Release();
                    }
                }
                else
                {
                    hrTexLock = texCube->LockRect( face, 0, &locked, nullptr, D3DLOCK_READONLY );
                    if ( FAILED( hrTexLock ) )
                        hrTexLock = texCube->LockRect( face, 0, &locked, nullptr, 0 );
                    lockedOk = SUCCEEDED( hrTexLock ) && locked.pBits != nullptr;
                }
            }

            if ( lockedOk )
            {
                if ( isManaged && slice == 0 )
                    recordManagedHashes( static_cast<const unsigned char*>( locked.pBits ), locked.Pitch );
                uploadLockedSlice( slice, locked );
                uploadRemainingMips( slice );
            }
            // A lock that succeeded stays held until it is released, so the release is keyed on the lock result rather
            // than on whether the lock yielded bits.
            if ( lockedOk || SUCCEEDED( hrTexLock ) )
                unlockSlice();
        }

        entry.lastExaminedFrame = frameCounter;
        if ( entry.mipAuto )
            context->GenerateMips( entry.srv11 );
        entry.srv11->AddRef();
        return entry.srv11;
    }

    ID3D11BlendState* GetBlendState( const BlendStateKey& key )
    {
        auto it = blendCache.find( key );
        if ( it != blendCache.end() )
            return it->second;

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = key.enable ? TRUE : FALSE;
        bd.RenderTarget[0].SrcBlend = MapD3D9Blend( key.srcBlend, false );
        bd.RenderTarget[0].DestBlend = MapD3D9Blend( key.dstBlend, false );
        bd.RenderTarget[0].BlendOp = MapD3D9BlendOp( key.blendOp );
        bd.RenderTarget[0].SrcBlendAlpha = MapD3D9Blend( key.srcAlpha, true );
        bd.RenderTarget[0].DestBlendAlpha = MapD3D9Blend( key.dstAlpha, true );
        bd.RenderTarget[0].BlendOpAlpha = MapD3D9BlendOp( key.alphaOp );
        bd.RenderTarget[0].RenderTargetWriteMask = key.writeMask;
        ID3D11BlendState* bs = nullptr;
        // A failed create is not cached: the caller aborts the draw on nullptr, and caching it would turn one failure
        // into a permanent one for every later draw that shares this key.
        if ( FAILED( device->CreateBlendState( &bd, &bs ) ) || bs == nullptr )
            return nullptr;
        blendCache[key] = bs;
        return bs;
    }

    ID3D11DepthStencilState* GetDepthState( const DepthStateKey& key )
    {
        auto it = depthCache.find( key );
        if ( it != depthCache.end() )
            return it->second;

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = key.depthEnable ? TRUE : FALSE;
        dsd.DepthWriteMask = key.zWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = MapD3D9DepthFunc( key.depthFunc, key.reversedZ );
        dsd.StencilEnable = key.stencilEnable ? TRUE : FALSE;
        dsd.StencilReadMask = key.stencilReadMask;
        dsd.StencilWriteMask = key.stencilWriteMask;
        // Stencil compares a stencil value, not the depth, so the reversed-Z inversion that MapD3D9DepthFunc applies
        // to D3DRS_ZFUNC must stay off here or every stencil test would run backwards.
        dsd.FrontFace.StencilFailOp = MapD3D9StencilOp( key.stencilFailOp );
        dsd.FrontFace.StencilDepthFailOp = MapD3D9StencilOp( key.stencilDepthFailOp );
        dsd.FrontFace.StencilPassOp = MapD3D9StencilOp( key.stencilPassOp );
        dsd.FrontFace.StencilFunc = MapD3D9DepthFunc( key.stencilFunc, false );
        dsd.BackFace.StencilFailOp = MapD3D9StencilOp( key.stencilBackFailOp );
        dsd.BackFace.StencilDepthFailOp = MapD3D9StencilOp( key.stencilBackDepthFailOp );
        dsd.BackFace.StencilPassOp = MapD3D9StencilOp( key.stencilBackPassOp );
        dsd.BackFace.StencilFunc = MapD3D9DepthFunc( key.stencilBackFunc, false );
        ID3D11DepthStencilState* dss = nullptr;
        // Binding nullptr here would quietly drop the draw onto DX11's default LESS depth convention, which inverts
        // every comparison against the reversed-Z buffer this renderer keeps, so the caller aborts instead.
        if ( FAILED( device->CreateDepthStencilState( &dsd, &dss ) ) || dss == nullptr )
            return nullptr;
        depthCache[key] = dss;
        return dss;
    }

    ID3D11RasterizerState* GetRasterState( const RasterStateKey& key )
    {
        auto it = rasterCache.find( key );
        if ( it != rasterCache.end() )
            return it->second;

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = ( key.fillMode == D3DFILL_WIREFRAME ) ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
        rd.CullMode = ( key.cullMode == D3DCULL_NONE ) ? D3D11_CULL_NONE
                    : ( key.cullMode == D3DCULL_CW ) ? D3D11_CULL_FRONT
                    : D3D11_CULL_BACK;
        // The renderer mirrors the view transform in X, so clip-space winding runs reversed against object space.
        // Matching the state manager keeps these draws under the same front-face convention as every native one.
        rd.FrontCounterClockwise = TRUE;
        rd.DepthBias = key.depthBias;
        rd.DepthBiasClamp = 0.0f;
        rd.SlopeScaledDepthBias = key.slopeBias;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = key.scissorEnable ? TRUE : FALSE;
        // Direct3D 11 has no point fill, and a cull outside the 3 D3D9 values is not a winding, so either is reported.
        if ( key.fillMode == D3DFILL_POINT )
        {
            static bool bPointFillReported = false;
            NoteMapperFallback( bPointFillReported, "the D3D9 point fill mode", key.fillMode );
        }
        else if ( key.fillMode != D3DFILL_SOLID && key.fillMode != D3DFILL_WIREFRAME )
        {
            static bool bFillFallbackReported = false;
            NoteMapperFallback( bFillFallbackReported, "the D3D9 fill mode mapper", key.fillMode );
        }
        if ( key.cullMode != D3DCULL_NONE && key.cullMode != D3DCULL_CW && key.cullMode != D3DCULL_CCW )
        {
            static bool bCullFallbackReported = false;
            NoteMapperFallback( bCullFallbackReported, "the D3D9 cull mode mapper", key.cullMode );
        }
        ID3D11RasterizerState* rs = nullptr;
        if ( FAILED( device->CreateRasterizerState( &rd, &rs ) ) || rs == nullptr )
            return nullptr;
        rasterCache[key] = rs;
        return rs;
    }

    ID3D11SamplerState* GetSamplerState( const SamplerStateKey& key )
    {
        auto it = samplerCache.find( key );
        if ( it != samplerCache.end() )
            return it->second;

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = MapD3D9Filter( key.minFilter, key.magFilter, key.mipFilter );
        sd.AddressU = MapD3D9Address( key.addrU );
        sd.AddressV = MapD3D9Address( key.addrV );
        sd.AddressW = MapD3D9Address( key.addrW );
        sd.MaxAnisotropy = (std::max)( 1u, (std::min)( 16u, static_cast<UINT>( key.maxAniso ) ) );
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        sd.BorderColor[0] = ( ( key.borderColor >> 16 ) & 0xFF ) / 255.0f;
        sd.BorderColor[1] = ( ( key.borderColor >> 8 ) & 0xFF ) / 255.0f;
        sd.BorderColor[2] = ( key.borderColor & 0xFF ) / 255.0f;
        sd.BorderColor[3] = ( ( key.borderColor >> 24 ) & 0xFF ) / 255.0f;
        ID3D11SamplerState* ss = nullptr;
        if ( FAILED( device->CreateSamplerState( &sd, &ss ) ) || ss == nullptr )
            return nullptr;
        samplerCache[key] = ss;
        return ss;
    }

    // The mapped shader parameters read the bound declaration to decide whether the geometry carries normals. Nothing
    // is ever drawn through this declaration: it exists so that question is answered affirmatively while the parameters
    // are applied, and the game's own layout is bound again immediately afterwards.
    // The declaration belongs to the device that created it, so it is released on reset and recreated when a call
    // arrives from another device.
    IDirect3DDevice9*            normalDeclarationDevice = nullptr;
    IDirect3DVertexDeclaration9* normalDeclaration = nullptr;

    void ReleaseNormalDeclaration()
    {
        ReleaseCom( normalDeclaration );
        normalDeclarationDevice = nullptr;
    }

    IDirect3DVertexDeclaration9* EnsureNormalDeclaration( IDirect3DDevice9* pDev9 )
    {
        if ( normalDeclarationDevice == pDev9 && normalDeclaration != nullptr )
            return normalDeclaration;

        ReleaseNormalDeclaration();

        static const D3DVERTEXELEMENT9 kElements[] = {
            { 0, 0,  D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 12, D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL,   0 },
            { 0, 24, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
            { 0, 28, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };

        if ( FAILED( pDev9->CreateVertexDeclaration( kElements, &normalDeclaration ) ) )
            normalDeclaration = nullptr;

        normalDeclarationDevice = pDev9;
        return normalDeclaration;
    }

    // The mapped shader parameters read the scene's directional lights off the D3D9 device, and the game draws its world
    // with prelit vertices so it never enables one. Without a light here the shader receives a black sun. The direction
    // and colour are taken from the same tables the game's own time cycle drives.
    void EnsureSceneSunLight( IDirect3DDevice9* pDev9, bool& outAddedLight, DWORD& outSavedAmbient,
                              bool& outAmbientChanged, D3DLIGHT9& outSavedLight, bool& outLightChanged )
    {
        outAddedLight = false;
        outSavedAmbient = 0;
        outAmbientChanged = false;
        outLightChanged = false;

        // The ambient tables are indexed by time period and then by weather, so an hour is not a valid subscript for
        // them: the game's own interpolated accessors are what the frame is actually lit with.
        auto ambientChannel = []( float unit ) -> DWORD
        {
            if ( !( unit > 0.0f ) )
                return 0;
            if ( unit >= 1.0f )
                return 255;
            return static_cast<DWORD>( unit * 255.0f );
        };
        {
            const DWORD ambient = D3DCOLOR_ARGB( 255,
                                                 ambientChannel( CTimeCycle::GetAmbientRed() ),
                                                 ambientChannel( CTimeCycle::GetAmbientGreen() ),
                                                 ambientChannel( CTimeCycle::GetAmbientBlue() ) );
            // The saved value is only meaningful when the read succeeded, so the restore is gated on this flag rather
            // than on the saved value, which is zero when nothing was read.
            if ( SUCCEEDED( pDev9->GetRenderState( D3DRS_AMBIENT, &outSavedAmbient ) ) )
            {
                if ( SUCCEEDED( pDev9->SetRenderState( D3DRS_AMBIENT, ambient ) ) )
                    outAmbientChanged = true;
                else
                    ReportReplayIssue( ReplayIssueSceneOverrideHandback,
                                       "the ambient write was refused, so this frame draws without the configured ambient" );
            }
            else
            {
                ReportSceneSunRefusal( sceneSunReadRefusedReported,
                                      "the ambient state could not be read, so this frame draws without the configured ambient" );
            }
        }

        BOOL enabled = FALSE;
        // If light-enable read failed, leave the slot alone: exit would otherwise disable whatever was there.
        if ( FAILED( pDev9->GetLightEnable( 0, &enabled ) ) )
        {
            ReportReplayIssue( ReplayIssueLightEnableRead,
                               "the sun light slot could not be read, so this frame draws without the installed sun" );
            return;
        }
        if ( enabled )
            return;

        // The table holds 16 entries and the game steps its index with a mask of 15, so a value at or above the extent
        // means the engine data is not what this expects.
        const auto sunDirs = reinterpret_cast<const RwV3d*>( 0xB7CA50 );
        const auto currentSunDir = *reinterpret_cast<const unsigned int*>( 0xB79FD0 );
        if ( currentSunDir >= 16u )
            return;

        D3DLIGHT9 light{};
        light.Type = D3DLIGHT_DIRECTIONAL;
        light.Direction.x = sunDirs[currentSunDir].x;
        light.Direction.y = sunDirs[currentSunDir].y;
        light.Direction.z = sunDirs[currentSunDir].z;
        light.Diffuse.r = CTimeCycle::m_CurrentColours.m_nSunCoreRed / 255.0f;
        light.Diffuse.g = CTimeCycle::m_CurrentColours.m_nSunCoreGreen / 255.0f;
        light.Diffuse.b = CTimeCycle::m_CurrentColours.m_nSunCoreBlue / 255.0f;
        light.Diffuse.a = 1.0f;
        light.Ambient.r = light.Diffuse.r * 0.25f;
        light.Ambient.g = light.Diffuse.g * 0.25f;
        light.Ambient.b = light.Diffuse.b * 0.25f;
        light.Ambient.a = 1.0f;

        // The definition outlives this call and the baseline carries no lights, so the slot is read
        // before it is overwritten and handed back to the caller with the enable flag.
        if ( FAILED( pDev9->GetLight( 0, &outSavedLight ) ) )
        {
            ReportSceneSunRefusal( sceneSunReadRefusedReported,
                                  "the sun light definition could not be read, so this frame draws without the installed sun" );
            return;
        }

        if ( SUCCEEDED( pDev9->SetLight( 0, &light ) ) )
        {
            outLightChanged = true;
            if ( SUCCEEDED( pDev9->LightEnable( 0, TRUE ) ) )
                outAddedLight = true;
            else
                ReportReplayIssue( ReplayIssueSceneOverrideHandback,
                                   "enabling the sun light was refused, so this frame draws without the installed sun" );
        }
        else
        {
            ReportSceneSunRefusal( sceneSunWriteRefusedReported,
                                  "writing the sun light was refused, so this frame draws without the installed sun" );
        }
    }

    bool CaptureShaderItemPasses( void* pShaderItem, bool isLayer,
                                  RwRaster* pOriginalRaster,
                                  const RwMatrix* pWorldMatrix,
                                  RwRGBA diffuseColor,
                                  const CapturedPassDraw& baseGeometry,
                                  const RwV3d* pSamplePos )
    {
        CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
        if ( bridge == nullptr || !bridge->IsActive() || pShaderItem == nullptr )
            return false;

        IDirect3DDevice9* pDev9 = bridge->GetD3D9Device();
        if ( pDev9 == nullptr )
            return false;

        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pShaderItem ), kShaderItemOffInstance + sizeof( void* ) ) )
            return false;

        // A lookup per item per frame instead of 4 kernel queried proofs; the cached entry is what the walk would return.
        float fMaxDistanceSq = 0.0f;
        void* pShaderInst = nullptr;
        void* pEffectWrap = nullptr;
        void* pEffectObj = nullptr;
        auto chainIt = itemChainCache.find( pShaderItem );
        // Released effects leave stale pointers readable, so re-prove all 3 spans here (cached proof lasts 1 frame).
        const bool bChainCached = chainIt != itemChainCache.end() &&
                                  IsObjectSpanReadable( chainIt->second.pShaderInst, kShaderInstOffWrap + sizeof( void* ), g_validationEpoch ) &&
                                  IsObjectSpanReadable( chainIt->second.pEffectWrap, kEffectWrapOffEffect + sizeof( void* ), g_validationEpoch ) &&
                                  IsObjectSpanReadable( chainIt->second.pEffectObj, sizeof( void* ), g_validationEpoch );
        if ( bChainCached )
        {
            fMaxDistanceSq = chainIt->second.fMaxDistanceSq;
            pShaderInst = chainIt->second.pShaderInst;
            pEffectWrap = chainIt->second.pEffectWrap;
            pEffectObj = chainIt->second.pEffectObj;
        }
        else
        {
            if ( chainIt != itemChainCache.end() )
                itemChainCache.erase( chainIt );
            fMaxDistanceSq = *reinterpret_cast<const float*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffMaxDistSq );

            pShaderInst = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderItem ) + kShaderItemOffInstance );
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pShaderInst ), kShaderInstOffWrap + sizeof( void* ) ) )
                return false;
            pEffectWrap = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pShaderInst ) + kShaderInstOffWrap );
            if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pEffectWrap ), kEffectWrapOffEffect + sizeof( void* ) ) )
                return false;
            pEffectObj = *reinterpret_cast<void* const*>( reinterpret_cast<uintptr_t>( pEffectWrap ) + kEffectWrapOffEffect );
            if ( pEffectObj == nullptr || !IsReadableMem( reinterpret_cast<uintptr_t>( pEffectObj ), sizeof( void* ) ) )
                return false;

            Impl::SItemChain resolved;
            resolved.pShaderInst = pShaderInst;
            resolved.pEffectWrap = pEffectWrap;
            resolved.pEffectObj = pEffectObj;
            resolved.fMaxDistanceSq = fMaxDistanceSq;
            itemChainCache.emplace( pShaderItem, resolved );
        }

        void *pfnApplyParams = nullptr, *pfnApplyCommon = nullptr, *pfnApplyMapped = nullptr;
        void *pfnEffectBegin = nullptr, *pfnEffectEnd = nullptr;
        bridge->GetResolvedShaderCalls( &pfnApplyParams, &pfnApplyCommon, &pfnApplyMapped, &pfnEffectBegin, &pfnEffectEnd );
        if ( !pfnApplyParams || !pfnApplyCommon || !pfnApplyMapped || !pfnEffectBegin || !pfnEffectEnd )
            return false;

        const float* mainView = bridge->GetMainViewMatrix();
        const float* mainRevProj = bridge->GetMainRevZProjMatrix();
        // Two depth conventions coexist by design: this slot carries the reversed-Z projection that matches
        // RenderHook's DSV and its GreaterEqual depth state, while DEPTHBUFFER carries a standard-Z copy produced
        // by the bridge's depth convert pass. A shader that mixes the two must convert, and gProjection must not
        // be changed to the standard form without also flipping the depth comparison.
        D3DMATRIX identityMatrix{};
        identityMatrix._11 = 1.0f;
        identityMatrix._22 = 1.0f;
        identityMatrix._33 = 1.0f;
        identityMatrix._44 = 1.0f;
        D3DMATRIX d3dWorld = identityMatrix;
        D3DMATRIX d3dView = identityMatrix;
        D3DMATRIX d3dProj = identityMatrix;
        RwMatrixToD3DMATRIX( pWorldMatrix, d3dWorld );
        // Read view/projection separately so 1 refusal doesnt drop the other; each failed slot falls back to identity.
        bool viewReadOk = true;
        if ( mainView != nullptr )
        {
            std::memcpy( &d3dView, mainView, sizeof( d3dView ) );
        }
        else if ( FAILED( pDev9->GetTransform( D3DTS_VIEW, &d3dView ) ) )
        {
            d3dView = identityMatrix;
            viewReadOk = false;
        }
        bool projReadOk = true;
        if ( mainRevProj != nullptr )
        {
            std::memcpy( &d3dProj, mainRevProj, sizeof( d3dProj ) );
        }
        else if ( FAILED( pDev9->GetTransform( D3DTS_PROJECTION, &d3dProj ) ) )
        {
            d3dProj = identityMatrix;
            projReadOk = false;
        }
        const bool transformReadOk = viewReadOk && projReadOk;
        if ( !transformReadOk )
        {
            const char* const message =
                !viewReadOk && !projReadOk
                    ? "the camera view and projection transforms could not be read, so the replay uses the identity for both and this draw keeps its place"
                    : !viewReadOk
                        ? "the camera view transform could not be read, so the replay uses the identity for it and this draw keeps its place"
                        : "the camera projection transform could not be read, so the replay uses the identity for it and this draw keeps its place";
            ReportReplayIssue( ReplayIssueSceneTransformRead, message );
        }

        if ( transformReadOk && std::isfinite( fMaxDistanceSq ) && fMaxDistanceSq > 0.0f )
        {
            const float camX = -( d3dView._41 * d3dView._11 + d3dView._42 * d3dView._12 + d3dView._43 * d3dView._13 );
            const float camY = -( d3dView._41 * d3dView._21 + d3dView._42 * d3dView._22 + d3dView._43 * d3dView._23 );
            const float camZ = -( d3dView._41 * d3dView._31 + d3dView._42 * d3dView._32 + d3dView._43 * d3dView._33 );

            bool hasSamplePos = false;
            float objX = 0.0f, objY = 0.0f, objZ = 0.0f;
            // Vertices describe the real world-space location, so they are preferred; the matrix translation is
            // the fallback and is a valid position even when it is the origin.
            if ( baseGeometry.inlineGeometry != nullptr &&
                 !baseGeometry.inlineGeometry->vertices.empty() &&
                 baseGeometry.inlineGeometry->vertices.size() >= sizeof( RwIm3DVertex ) )
            {
                const auto* verts = reinterpret_cast<const RwIm3DVertex*>( baseGeometry.inlineGeometry->vertices.data() );
                const float lx = verts[0].objVertex.x;
                const float ly = verts[0].objVertex.y;
                const float lz = verts[0].objVertex.z;
                objX = lx * d3dWorld._11 + ly * d3dWorld._21 + lz * d3dWorld._31 + d3dWorld._41;
                objY = lx * d3dWorld._12 + ly * d3dWorld._22 + lz * d3dWorld._32 + d3dWorld._42;
                objZ = lx * d3dWorld._13 + ly * d3dWorld._23 + lz * d3dWorld._33 + d3dWorld._43;
                hasSamplePos = true;
            }
            else if ( pSamplePos != nullptr )
            {
                objX = pSamplePos->x;
                objY = pSamplePos->y;
                objZ = pSamplePos->z;
                hasSamplePos = true;
            }
            else if ( pWorldMatrix != nullptr &&
                      ( pWorldMatrix->pos.x != 0.0f || pWorldMatrix->pos.y != 0.0f || pWorldMatrix->pos.z != 0.0f ) )
            {
                objX = pWorldMatrix->pos.x;
                objY = pWorldMatrix->pos.y;
                objZ = pWorldMatrix->pos.z;
                hasSamplePos = true;
            }
            // An identity world matrix is how a pre-transformed static world mesh arrives here: its translation is the
            // map origin for every such mesh, so it says nothing about where the geometry is. Those meshes come with a
            // world-space bounding centre instead, and a draw that has neither keeps its place rather than being culled.

            if ( hasSamplePos )
            {
                const float dx = objX - camX;
                const float dy = objY - camY;
                const float dz = objZ - camZ;
                if ( ( dx * dx + dy * dy + dz * dz ) > fMaxDistanceSq )
                    return false;
            }
        }

        // The helpers write the capture baseline straight onto the device and the restore below puts it back, so they are
        // reached only once this call is certain to reach that restore. Called where the capture begins instead, a cull
        // or an unreadable shader item would return with the baseline still applied, and the native draws that follow
        // would run with alpha blending off, depth write on and a compare the content never asked for.
        if ( !EnsureD3D9CaptureHelpers( pDev9 ) )
            return false;

        // Save caller state before baseline writes; write clean baseline directly instead of a state block.
        SFoundCaptureState9 found;
        const SFoundStateTransferResult foundReadResult = ReadFoundCaptureState9( pDev9, found );
        if ( foundReadResult.renderRefused != 0 )
        {
            ReportRefusalDetail( ReplayIssueFoundRenderRead,
                                 "a found render state could not be read, so the restore leaves the baseline in that slot",
                                 foundReadResult.renderRefused, foundReadResult.renderFirst );
        }
        if ( foundReadResult.samplerRefused != 0 )
        {
            ReportRefusalDetail( ReplayIssueFoundSamplerRead,
                                 "a found sampler state could not be read, so the restore leaves the baseline in that slot",
                                 foundReadResult.samplerRefused, foundReadResult.samplerFirst );
        }
        if ( foundReadResult.stageRefused != 0 )
        {
            ReportRefusalDetail( ReplayIssueFoundStageRead,
                                 "a found texture-stage state could not be read, so the restore leaves the baseline in that slot",
                                 foundReadResult.stageRefused, foundReadResult.stageFirst );
        }
        if ( foundReadResult.textureRefused != 0 )
        {
            ReportRefusalDetail( ReplayIssueFoundTextureRead,
                                 "a found stage texture could not be read, so the restore leaves the baseline binding in that stage",
                                 foundReadResult.textureRefused, foundReadResult.textureFirst );
        }
        ++g_bridgeCost.captures;
        ++g_bridgeCost.baselineWrites;
        const SBaselineWriteResult baselineWrites = ApplyCleanD3D9CaptureBaseline( pDev9 );
        if ( baselineWrites.refused != 0 )
        {
            g_bridgeCost.baselineWriteRefusals += baselineWrites.refused;
            // Dont retry refused setters; report the refusal and capture with the slots that did take.
            ReportRefusalDetail( ReplayIssueCaptureBaselineWrite,
                                 "a write establishing the capture baseline was refused, so this draw replays on a partly written baseline",
                                 baselineWrites.refused, baselineWrites.firstRefused );
        }

        IDirect3DVertexDeclaration9* savedDecl9 = nullptr;
        const HRESULT hrDeclRead = pDev9->GetVertexDeclaration( &savedDecl9 );
        const bool declReadOk = SUCCEEDED( hrDeclRead );
        if ( !declReadOk )
            ReleaseCom( savedDecl9 );
        bool declApplied = false;
        // Im3D vertices carry no normal, so a declaration that exposes one hands the shader a zero vector and the
        // diffuse term collapses to the ambient value. The stock declaration stays in place for that format.
        if ( baseGeometry.vertexFormat != EMtaVertexFormat::Im3D )
        {
            if ( IDirect3DVertexDeclaration9* normalDecl9 = EnsureNormalDeclaration( pDev9 ) )
            {
                const HRESULT hrDeclWrite = pDev9->SetVertexDeclaration( normalDecl9 );
                if ( SUCCEEDED( hrDeclWrite ) )
                    declApplied = true;
                else
                    ReportRefusalDetail( ReplayIssueDeclarationWrite,
                                         "the normal vertex declaration install was refused, so this capture keeps the caller's declaration",
                                         1, hrDeclWrite );
            }
        }
        if ( declApplied && !declReadOk )
        {
            ReportRefusalDetail( ReplayIssueStateRead,
                                 "the caller's vertex declaration could not be read, so the bridge declaration is cleared on hand-back instead of restoring the caller's",
                                 1, hrDeclRead );
        }

        bool sunAdded = false;
        DWORD savedAmbient = 0;
        bool ambientChanged = false;
        D3DLIGHT9 savedLight{};
        bool lightChanged = false;
        EnsureSceneSunLight( pDev9, sunAdded, savedAmbient, ambientChanged, savedLight, lightChanged );

        pDev9->SetTransform( D3DTS_WORLD, &d3dWorld );
        if ( viewReadOk )
            pDev9->SetTransform( D3DTS_VIEW, &d3dView );
        if ( projReadOk )
            pDev9->SetTransform( D3DTS_PROJECTION, &d3dProj );

        // Read before it is overwritten so the exit can hand it back. A read that fails leaves the struct zeroed and
        // reports nothing about what the device held, so the flag keeps a failed read from being written back as a
        // guess at the found material.
        D3DMATERIAL9 savedMaterial9{};
        const bool bMaterialCaptured = SUCCEEDED( pDev9->GetMaterial( &savedMaterial9 ) );

        D3DMATERIAL9 mat9{};
        mat9.Diffuse.r = diffuseColor.red / 255.0f;
        mat9.Diffuse.g = diffuseColor.green / 255.0f;
        mat9.Diffuse.b = diffuseColor.blue / 255.0f;
        mat9.Diffuse.a = diffuseColor.alpha / 255.0f;
        mat9.Ambient = mat9.Diffuse;
        pDev9->SetMaterial( &mat9 );

        // Bind a distinct placeholder token at stage 0 so passes keeping textureState="0,Texture" preserve the mesh SRV.
        pDev9->SetTexture( 0, originalStage0Token9 );

        if ( isLayer )
        {
            const float fSlopeBias = -0.02f;
            const float fDepthBias = -0.00002f;
            DWORD dwSlope = 0, dwBias = 0;
            std::memcpy( &dwSlope, &fSlopeBias, sizeof( DWORD ) );
            std::memcpy( &dwBias, &fDepthBias, sizeof( DWORD ) );
            pDev9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, dwSlope );
            pDev9->SetRenderState( D3DRS_DEPTHBIAS, dwBias );
            pDev9->SetRenderState( D3DRS_ALPHABLENDENABLE, TRUE );
            pDev9->SetRenderState( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
            pDev9->SetRenderState( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
            pDev9->SetRenderState( D3DRS_ALPHATESTENABLE, TRUE );
            pDev9->SetRenderState( D3DRS_ALPHAREF, 0x01 );
            pDev9->SetRenderState( D3DRS_ALPHAFUNC, D3DCMP_GREATER );
            pDev9->SetRenderState( D3DRS_ZWRITEENABLE, FALSE );
            pDev9->SetRenderState( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
        }

        // Restore declaration, light and ambient before passes and from the bracket below; handed-back flag makes 2nd call a no-op.
        bool sceneOverridesHandedBack = false;
        auto restoreSceneOverrides = [&]()
        {
            if ( sceneOverridesHandedBack )
                return;
            sceneOverridesHandedBack = true;
            HRESULT hrFailure = S_OK;
            uint32_t refused = 0;
            auto note = [&hrFailure, &refused]( HRESULT hr )
            {
                if ( FAILED( hr ) )
                {
                    ++refused;
                    if ( hrFailure == S_OK )
                        hrFailure = hr;
                }
            };
            if ( declApplied )
            {
                if ( declReadOk )
                    note( pDev9->SetVertexDeclaration( savedDecl9 ) );
                else
                {
                    // Caller declaration unreadable, so clear to null instead of claiming the original was restored.
                    note( pDev9->SetVertexDeclaration( nullptr ) );
                }
            }
            ReleaseCom( savedDecl9 );
            if ( sunAdded )
                note( pDev9->LightEnable( 0, FALSE ) );
            if ( lightChanged )
                note( pDev9->SetLight( 0, &savedLight ) );
            if ( ambientChanged )
                note( pDev9->SetRenderState( D3DRS_AMBIENT, savedAmbient ) );
            if ( refused != 0 )
            {
                g_bridgeCost.baselineRestoreRefusals += refused;
                ReportRefusalDetail( ReplayIssueSceneOverrideHandback,
                                     "a scene override could not be handed back, so the device keeps part of the capture scene state",
                                     refused, hrFailure );
            }
        };

        // Restore found state, then transforms and material separately; refused writes counted apart from write/restore counts.
        auto restoreCaptureBracket = [&]()
        {
            ++g_bridgeCost.baselineRestores;
            restoreSceneOverrides();
            const SFoundStateTransferResult restored = RestoreFoundCaptureState9( pDev9, found );
            if ( restored.renderRefused != 0 )
            {
                g_bridgeCost.baselineRestoreRefusals += restored.renderRefused;
                ReportRefusalDetail( ReplayIssueFoundRenderRestore,
                                     "a found render state could not be written back, so the device keeps the capture value in that slot",
                                     restored.renderRefused, restored.renderFirst );
            }
            if ( restored.samplerRefused != 0 )
            {
                g_bridgeCost.baselineRestoreRefusals += restored.samplerRefused;
                ReportRefusalDetail( ReplayIssueFoundSamplerRestore,
                                     "a found sampler state could not be written back, so the device keeps the capture value in that slot",
                                     restored.samplerRefused, restored.samplerFirst );
            }
            if ( restored.stageRefused != 0 )
            {
                g_bridgeCost.baselineRestoreRefusals += restored.stageRefused;
                ReportRefusalDetail( ReplayIssueFoundStageRestore,
                                     "a found texture-stage state could not be written back, so the device keeps the capture value in that slot",
                                     restored.stageRefused, restored.stageFirst );
            }
            if ( restored.textureRefused != 0 )
            {
                g_bridgeCost.baselineRestoreRefusals += restored.textureRefused;
                ReportRefusalDetail( ReplayIssueFoundTextureRestore,
                                     "a found stage texture could not be written back, so that stage keeps the capture binding",
                                     restored.textureRefused, restored.textureFirst );
            }
            if ( bMaterialCaptured )
            {
                const HRESULT hrMaterial = pDev9->SetMaterial( &savedMaterial9 );
                if ( FAILED( hrMaterial ) )
                {
                    ++g_bridgeCost.baselineRestoreRefusals;
                    ReportRefusalDetail( ReplayIssueMaterialRestore,
                                         "the found material could not be written back, so the device keeps the capture material",
                                         1, hrMaterial );
                }
            }
            if ( FAILED( bridge->RestoreMainD3D9Transforms( pDev9 ) ) )
                ++g_bridgeCost.baselineRestoreRefusals;
        };

        MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyParams ), pShaderInst );
        MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyCommon ), pEffectWrap );
        MtaCallVoidThisCall( reinterpret_cast<void*>( pfnApplyMapped ), pEffectWrap );

        // The declaration, light and ambient above exist only so the parameters just applied see them. The draw fetches
        // through the game's own layout and lights, so each one is handed back before any pass runs.
        restoreSceneOverrides();

        unsigned int numPasses = 0;
        // The pass count is passed first and the state flag second, which is the order this entry point was reached
        // through rather than the order the documented interface lists. Both readings stay open: nothing here measured
        // which one this target takes, and the trailing bool has no counterpart in the documented signature at all.
        const HRESULT hrBegin = MtaCallBeginThisCall( reinterpret_cast<void*>( pfnEffectBegin ), pEffectWrap, &numPasses, kMtaD3DXFXDoNotSaveShaderState, true );
        if ( SUCCEEDED( hrBegin ) && numPasses == 0 )
        {
            // A Begin that succeeded has to be closed even when the active technique holds no passes, or the effect
            // stays inside its Begin block and refuses every later Begin.
            MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap, true );
        }
        if ( FAILED( hrBegin ) || numPasses == 0 )
        {
            for ( DWORD s = 0; s < 8; ++s )
                pDev9->SetTexture( s, nullptr );
            pDev9->SetVertexShader( nullptr );
            pDev9->SetPixelShader( nullptr );
            restoreCaptureBracket();
            return false;
        }

        const uintptr_t* effectVt = *reinterpret_cast<const uintptr_t* const*>( pEffectObj );
        using TBeginPassFn = HRESULT ( __stdcall * )( void*, UINT );
        using TEndPassFn = HRESULT ( __stdcall * )( void* );
        auto pfnBeginPass = reinterpret_cast<TBeginPassFn>( effectVt[kEffectSlotBeginPass] );
        auto pfnEndPass = reinterpret_cast<TEndPassFn>( effectVt[kEffectSlotEndPass] );

        ID3D11ShaderResourceView* origMeshSRV = nullptr;
        if ( pOriginalRaster != nullptr )
        {
            CD3D1XBaseTexture* baseTex = GetD3D1XRaster( pOriginalRaster )->resourse;
            auto* viewable = dynamic_cast<ID3D1XShaderViewable*>( baseTex );
            if ( viewable != nullptr )
                origMeshSRV = viewable->GetShaderResourceView();
        }
        IDirect3DTexture9* savedDepthTex9 = bridge->GetSavedSceneDepthTex9();

        bool capturedAny = false;
        for ( unsigned int pass = 0; pass < numPasses; ++pass )
        {
            if ( FAILED( pfnBeginPass( pEffectObj, pass ) ) )
            {
                // Capture stops at the refused pass; log the pass index so a shorter replay is explained.
                std::ostringstream text;
                text << "the effect pass " << pass << " of " << numPasses
                     << " could not be begun, so the passes after it are not captured";
                ReportReplayIssue( ReplayIssuePassBegin, text.str().c_str() );
                break;
            }

            IDirect3DVertexShader9* pVS9 = nullptr;
            IDirect3DPixelShader9* pPS9 = nullptr;
            // Refused shader read leaves null like fixed-function, so drop the pass instead of synthesizing the wrong body.
            const bool shadersRead = SUCCEEDED( pDev9->GetVertexShader( &pVS9 ) ) &&
                                     SUCCEEDED( pDev9->GetPixelShader( &pPS9 ) );
            if ( !shadersRead )
                ReportReplayIssue( ReplayIssueShaderObjectRead,
                                   "the pass's shader objects could not be read, so the pass is not captured" );

            ID3D11VertexShader* dx11VS = nullptr;
            ID3D11InputLayout* dx11IL = nullptr;
            ID3D11PixelShader* dx11PS = nullptr;
            const bool compiled = shadersRead &&
                                  GetOrCompileVS( pVS9, baseGeometry.vertexFormat, dx11VS, dx11IL ) &&
                                  GetOrCompilePS( pPS9, dx11PS );

            if ( compiled )
            {
                // Build the record in place; copying a local would duplicate its 8 bindings/samplers and state keys.
                queuedDraws.push_back( baseGeometry );
                CapturedPassDraw& cap = queuedDraws.back();
                if ( cap.vb != nullptr ) cap.vb->AddRef();
                if ( cap.ib != nullptr ) cap.ib->AddRef();
                cap.dx11VS = dx11VS;
                cap.dx11IL = dx11IL;
                cap.dx11PS = dx11PS;

                // Written once per pass at 8,576 B, so they live in the frame arena and the record names a slot, not a copy.
                const size_t vsBase = vsConstArena.size();
                vsConstArena.emplace_back();
                const size_t psBase = psConstArena.size();
                psConstArena.emplace_back();
                MtaVSConstantsCB& vsCB = vsConstArena[vsBase];
                MtaPSConstantsCB& psCB = psConstArena[psBase];
                cap.vsConstOffset = static_cast<uint32_t>( vsBase );
                cap.psConstOffset = static_cast<uint32_t>( psBase );

                // Arena slot is value-initialized, so a refused VS constant read leaves it clear instead of carrying the prior draw.
                if ( FAILED( pDev9->GetVertexShaderConstantF( 0, &vsCB.vc[0][0], 256 ) ) )
                    ReportReplayIssue( ReplayIssueVSFloatConstantRead,
                                       "the vertex shader float constants could not be read, so the replay runs with them cleared" );
                if ( FAILED( pDev9->GetVertexShaderConstantI( 0, &vsCB.vi[0][0], 16 ) ) )
                    ReportReplayIssue( ReplayIssueVSIntConstantRead,
                                       "the vertex shader integer constants could not be read, so the replay runs with them cleared" );
                BOOL vbArr[32]{};
                if ( FAILED( pDev9->GetVertexShaderConstantB( 0, vbArr, 16 ) ) )
                    ReportReplayIssue( ReplayIssueVSBoolConstantRead,
                                       "the vertex shader boolean constants could not be read, so the replay runs with them taken as false" );
                uint32_t vbMask = 0;
                for ( int b = 0; b < 16; ++b )
                    if ( vbArr[b] ) vbMask |= ( 1u << b );
                vsCB.vbMask[0] = vbMask;

                std::memcpy( vsCB.worldMat, &d3dWorld, sizeof( d3dWorld ) );
                std::memcpy( vsCB.viewMat, &d3dView, sizeof( d3dView ) );
                std::memcpy( vsCB.projMat, &d3dProj, sizeof( d3dProj ) );
                // Memo keys on wrap/technique, effect, pass and layer.
                PassStateMemo* memo = nullptr;
                for ( size_t mi = 0; mi < kPassStateMemoSlots; ++mi )
                {
                    if ( passStateMemo[mi].valid && passStateMemo[mi].frame == frameCounter
                         && passStateMemo[mi].effectWrap == pEffectWrap
                         && passStateMemo[mi].effectObj == pEffectObj
                         && passStateMemo[mi].pass == pass && passStateMemo[mi].layer == isLayer )
                    {
                        memo = &passStateMemo[mi];
                        break;
                    }
                }
                const bool memoHit = ( memo != nullptr );
                // probeRS/probeTSS only write out on a miss; a failed read keeps its default and is reported 1 time.
                auto probeRS = [this, pDev9, memoHit]( D3DRENDERSTATETYPE state, DWORD* out ) -> bool
                {
                    if ( memoHit )
                        return false;
                    if ( FAILED( pDev9->GetRenderState( state, out ) ) )
                    {
                        ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                        return false;
                    }
                    return true;
                };
                auto probeTSS = [this, pDev9, memoHit]( DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* out ) -> bool
                {
                    if ( memoHit )
                        return false;
                    if ( FAILED( pDev9->GetTextureStageState( stage, type, out ) ) )
                    {
                        ReportReplayIssue( ReplayIssueStageStateRead, "a texture-stage read failed, so its capture carries the default" );
                        return false;
                    }
                    return true;
                };
                // Per-draw state reads bypass the pass-state memo.
                auto readEachDraw = [this, pDev9]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
                {
                    DWORD dwScratch = 0;
                    if ( FAILED( pDev9->GetRenderState( state, &dwScratch ) ) )
                    {
                        // Failed read keeps the default; report 1 time.
                        ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                        return false;
                    }
                    out = dwScratch;
                    return true;
                };

                // World, view, projection and texture matrices: the producer sets these per draw, so they bypass the memo.
                D3DMATRIX texMat0 = identityMatrix;
                if ( FAILED( pDev9->GetTransform( D3DTS_TEXTURE0, &texMat0 ) ) )
                {
                    texMat0 = identityMatrix;
                    ReportReplayIssue( ReplayIssueTextureTransformRead,
                                       "the texture transform could not be read, so its capture carries the identity" );
                }
                std::memcpy( vsCB.texMat0, &texMat0, sizeof( texMat0 ) );
                vsCB.matDiffuse[0] = mat9.Diffuse.r;
                vsCB.matDiffuse[1] = mat9.Diffuse.g;
                vsCB.matDiffuse[2] = mat9.Diffuse.b;
                vsCB.matDiffuse[3] = mat9.Diffuse.a;
                DWORD ttff = D3DTTFF_DISABLE;
                probeTSS( 0, D3DTSS_TEXTURETRANSFORMFLAGS, &ttff );
                vsCB.ffControl[0] = ( cap.vertexFormat == EMtaVertexFormat::Skin ) ? 1.0f : 0.0f;
                vsCB.ffControl[1] = memoHit ? memo->ffControl1 : ( ( ttff != D3DTTFF_DISABLE ) ? 1.0f : 0.0f );

                // On read failure, drop budget to the floor even if retry fails; report if the floor also refuses.
                const UINT psConstsToRead = (std::min)( psFloatConstCount9, kPsFloatConstBudgetMax );
                HRESULT hrPsConsts = pDev9->GetPixelShaderConstantF( 0, &psCB.pc[0][0], psConstsToRead );
                if ( FAILED( hrPsConsts ) )
                {
                    std::memset( &psCB.pc[0][0], 0, sizeof( psCB.pc ) );
                    if ( psConstsToRead > kPsFloatConstBudgetMin )
                    {
                        const HRESULT hrFloor = pDev9->GetPixelShaderConstantF( 0, &psCB.pc[0][0], kPsFloatConstBudgetMin );
                        if ( SUCCEEDED( hrFloor ) )
                            psFloatConstCount9 = kPsFloatConstBudgetMin;
                        hrPsConsts = hrFloor;
                    }
                    if ( FAILED( hrPsConsts ) )
                    {
                        std::memset( &psCB.pc[0][0], 0, sizeof( psCB.pc ) );
                        // Write the floor count on failure so later captures dont keep paying the refused read.
                        psFloatConstCount9 = kPsFloatConstBudgetMin;
                        ReportReplayIssue( ReplayIssuePSFloatConstantRead,
                                           "the pixel shader float constants could not be read, so the replay runs with them cleared" );
                    }
                }
                if ( FAILED( pDev9->GetPixelShaderConstantI( 0, &psCB.pi[0][0], 16 ) ) )
                    ReportReplayIssue( ReplayIssuePSIntConstantRead,
                                       "the pixel shader integer constants could not be read, so the replay runs with them cleared" );
                BOOL pbArr[32]{};
                if ( FAILED( pDev9->GetPixelShaderConstantB( 0, pbArr, 16 ) ) )
                    ReportReplayIssue( ReplayIssuePSBoolConstantRead,
                                       "the pixel shader boolean constants could not be read, so the replay runs with them taken as false" );
                uint32_t pbMask = 0;
                for ( int b = 0; b < 16; ++b )
                    if ( pbArr[b] ) pbMask |= ( 1u << b );
                psCB.pbMask[0] = pbMask;

                DWORD dwTFactor = 0xFFFFFFFF;
                readEachDraw( D3DRS_TEXTUREFACTOR, dwTFactor );
                psCB.tfactor[0] = ( ( dwTFactor >> 16 ) & 0xFF ) / 255.0f;
                psCB.tfactor[1] = ( ( dwTFactor >> 8 ) & 0xFF ) / 255.0f;
                psCB.tfactor[2] = ( dwTFactor & 0xFF ) / 255.0f;
                psCB.tfactor[3] = ( ( dwTFactor >> 24 ) & 0xFF ) / 255.0f;

                DWORD dwAlphaTest = FALSE, dwAlphaFunc = D3DCMP_ALWAYS, dwAlphaRef = 0, dwColorWrite = 0xF;
                probeRS( D3DRS_ALPHATESTENABLE, &dwAlphaTest );
                probeRS( D3DRS_ALPHAFUNC, &dwAlphaFunc );
                probeRS( D3DRS_ALPHAREF, &dwAlphaRef );
                probeRS( D3DRS_COLORWRITEENABLE, &dwColorWrite );
                const float fAlphaRef = ( (std::min)( 255u, static_cast<unsigned int>( dwAlphaRef ) ) ) / 255.0f;
                uint32_t alphaRefBits = 0;
                std::memcpy( &alphaRefBits, &fAlphaRef, sizeof( uint32_t ) );
                psCB.alphaMeta[0] = dwAlphaTest ? 1u : 0u;
                psCB.alphaMeta[1] = dwAlphaFunc;
                psCB.alphaMeta[2] = alphaRefBits;
                // The colour write mask is not written into the constant block: the shaders here read x, y and z only,
                // and the mask travels to the blend state through blendKey.writeMask further down.

                DWORD cOp = 4, cA1 = 2, cA2 = 0, aOp = 4, aA1 = 2, aA2 = 0;
                probeTSS( 0, D3DTSS_COLOROP, &cOp );
                probeTSS( 0, D3DTSS_COLORARG1, &cA1 );
                probeTSS( 0, D3DTSS_COLORARG2, &cA2 );
                probeTSS( 0, D3DTSS_ALPHAOP, &aOp );
                probeTSS( 0, D3DTSS_ALPHAARG1, &aA1 );
                probeTSS( 0, D3DTSS_ALPHAARG2, &aA2 );
                psCB.ffStage0[0] = cOp;
                psCB.ffStage0[1] = cA1;
                psCB.ffStage0[2] = cA2;
                psCB.ffStage1[0] = aOp;
                psCB.ffStage1[1] = aA1;
                psCB.ffStage1[2] = aA2;

                // Read textures & samplers 0..7.
                // Same scratch rule as the render states below: a failed sampler read assigns nothing, so the field
                // keeps its own type's default instead of the value read for the field above it.
                // Known gap: D3DSAMP_SRGBTEXTURE is not read. A stage that asked the content to decode sRGB on sample
                // is replayed as a linear read, so its sampled values are off by the sRGB curve. The property cannot
                // be carried as it stands, because SamplerStateKey is per sampler and the mirror is cached per source
                // texture, so one shared mirror cannot hold an sRGB view for one stage and a linear view for another.
                // Closing it takes two changes together: a per stage sRGB flag on SamplerStateKey, and an sRGB format
                // variant per mirror entry so the view the stage binds matches the flag. Reading the state alone
                // would change nothing, because a linear format view ignores the sampler flag in D3D11.
                auto readSampler = [this, pDev9, memoHit]( DWORD stage, D3DSAMPLERSTATETYPE type, DWORD& out ) -> bool
                {
                    if ( memoHit )
                        return false;
                    DWORD dwScratch = 0;
                    if ( FAILED( pDev9->GetSamplerState( stage, type, &dwScratch ) ) )
                    {
                        ReportReplayIssue( ReplayIssueSamplerRead, "a sampler read failed, so its capture carries the default" );
                        return false;
                    }
                    out = dwScratch;
                    return true;
                };
                bool bStage0Bound = false;
                for ( DWORD s = 0; s < 8; ++s )
                {
                    IDirect3DBaseTexture9* pTex9 = nullptr;
                    if ( FAILED( pDev9->GetTexture( s, &pTex9 ) ) )
                    {
                        ReleaseCom( pTex9 );
                        ReportReplayIssue( static_cast<EReplayIssue>( 1ull << ( 47 + s ) ),
                                           "a bound stage texture could not be read, so that stage replays unbound" );
                    }
                    if ( pTex9 != nullptr )
                    {
                        if ( s == 0 && ( ( realStage0Token9 != nullptr && pTex9 == realStage0Token9 ) || pTex9 == originalStage0Token9 ) )
                        {
                            // The token stands where the saved content was, so the stage is populated either way.
                            bStage0Bound = true;
                            if ( origMeshSRV != nullptr )
                            {
                                origMeshSRV->AddRef();
                                cap.srvs[0] = origMeshSRV;
                            }
                        }
                        else if ( savedDepthTex9 != nullptr && pTex9 == savedDepthTex9 )
                        {
                            cap.usesDepthBuffer[s] = true;
                            if ( s == 0 )
                                bStage0Bound = true;
                        }
                        else
                        {
                            cap.srvs[s] = MirrorD3D9Texture( pTex9, pDev9 );
                            if ( s == 0 )
                                bStage0Bound = true;
                            if ( cap.srvs[s] == nullptr )
                                ReportReplayIssue( ReplayIssueTextureMirror,
                                                   "a bound stage texture could not be mirrored, so that stage samples nothing for the replay" );
                        }
                        pTex9->Release();
                    }

                    DWORD v = 0;
                    if ( readSampler( s, D3DSAMP_MINFILTER, v ) ) cap.samplers[s].minFilter = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_MAGFILTER, v ) ) cap.samplers[s].magFilter = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_MIPFILTER, v ) ) cap.samplers[s].mipFilter = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_ADDRESSU, v ) )  cap.samplers[s].addrU = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_ADDRESSV, v ) )  cap.samplers[s].addrV = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_ADDRESSW, v ) )  cap.samplers[s].addrW = static_cast<uint8_t>( v );
                    if ( readSampler( s, D3DSAMP_MAXANISOTROPY, v ) ) cap.samplers[s].maxAniso = static_cast<uint8_t>( v );
                    DWORD dwBorder = cap.samplers[s].borderColor;
                    if ( readSampler( s, D3DSAMP_BORDERCOLOR, dwBorder ) ) cap.samplers[s].borderColor = dwBorder;
                }
                // The flag says a texture was bound to stage 0, not that it was mirrored successfully: a mirror that
                // failed still means the content asked to sample, and reading it as untextured would hand the shader
                // the diffuse colour in place of a stage that has content behind it.
                psCB.ffStage0[3] = ( bStage0Bound || cap.usesDepthBuffer[0] ) ? 1u : 0u;

                // Read blend, depth, and raster states (+ convert depth bias sign for Reversed-Z). A failed read leaves
                // its destination untouched, so a single shared scratch would hand the next field the value read for
                // the previous one. Every read below goes through this scratch and assigns only on success, so an
                // unreadable field keeps the default its own type initialises it to.
                auto readState = [this, pDev9, memoHit]( D3DRENDERSTATETYPE state, DWORD& out ) -> bool
                {
                    if ( memoHit )
                        return false;
                    DWORD dwScratch = 0;
                    if ( FAILED( pDev9->GetRenderState( state, &dwScratch ) ) )
                    {
                        ReportReplayIssue( ReplayIssueStateRead, "a state read failed, so its capture carries the default" );
                        return false;
                    }
                    out = dwScratch;
                    return true;
                };
                DWORD dwVal = 0;
                if ( readState( D3DRS_ALPHABLENDENABLE, dwVal ) ) cap.blendKey.enable = ( dwVal != 0 );
                if ( readState( D3DRS_SRCBLEND, dwVal ) )  cap.blendKey.srcBlend = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_DESTBLEND, dwVal ) ) cap.blendKey.dstBlend = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_BLENDOP, dwVal ) )   cap.blendKey.blendOp = static_cast<uint8_t>( dwVal );
                DWORD dwSepAlpha = FALSE;
                probeRS( D3DRS_SEPARATEALPHABLENDENABLE, &dwSepAlpha );
                if ( dwSepAlpha )
                {
                    if ( readState( D3DRS_SRCBLENDALPHA, dwVal ) )  cap.blendKey.srcAlpha = static_cast<uint8_t>( dwVal );
                    if ( readState( D3DRS_DESTBLENDALPHA, dwVal ) ) cap.blendKey.dstAlpha = static_cast<uint8_t>( dwVal );
                    if ( readState( D3DRS_BLENDOPALPHA, dwVal ) )   cap.blendKey.alphaOp = static_cast<uint8_t>( dwVal );
                }
                else
                {
                    cap.blendKey.srcAlpha = cap.blendKey.srcBlend;
                    cap.blendKey.dstAlpha = cap.blendKey.dstBlend;
                    cap.blendKey.alphaOp  = cap.blendKey.blendOp;
                }
                // Expanded before the key is hashed: the mapper takes 1 slot at a time and would collapse "both" to ONE/ONE.
                ExpandD3D9BothBlendFactors( cap.blendKey.srcBlend, cap.blendKey.dstBlend );
                ExpandD3D9BothBlendFactors( cap.blendKey.srcAlpha, cap.blendKey.dstAlpha );
                cap.blendKey.writeMask = static_cast<uint8_t>( dwColorWrite & 0xF );

                if ( readState( D3DRS_ZENABLE, dwVal ) )      cap.depthKey.depthEnable = ( dwVal != D3DZB_FALSE );
                if ( readState( D3DRS_ZWRITEENABLE, dwVal ) ) cap.depthKey.zWrite = ( dwVal != 0 );
                if ( readState( D3DRS_ZFUNC, dwVal ) )        cap.depthKey.depthFunc = static_cast<uint8_t>( dwVal );
                cap.depthKey.reversedZ = true;

                if ( readState( D3DRS_CULLMODE, dwVal ) ) cap.rasterKey.cullMode = static_cast<uint8_t>( dwVal );
                if ( readState( D3DRS_FILLMODE, dwVal ) ) cap.rasterKey.fillMode = static_cast<uint8_t>( dwVal );
                DWORD dwBias = 0, dwSlopeBias = 0;
                probeRS( D3DRS_DEPTHBIAS, &dwBias );
                probeRS( D3DRS_SLOPESCALEDEPTHBIAS, &dwSlopeBias );
                CMtaShaderBridge::ConvertD3D9DepthBiasToReversedZDX11( DwordToFloat( dwBias ), DwordToFloat( dwSlopeBias ),
                                                                       cap.rasterKey.depthBias, cap.rasterKey.slopeBias );

                // Blend factor and sample mask are per draw; read every capture.
                readEachDraw( D3DRS_BLENDFACTOR, cap.blendFactor );
                // Left out, a draw that masked samples would be replayed writing every sample.
                readEachDraw( D3DRS_MULTISAMPLEMASK, cap.sampleMask );

                DWORD dwScissor = FALSE;
                // Scissor enable is per draw; read every capture for the extent check below.
                readEachDraw( D3DRS_SCISSORTESTENABLE, dwScissor );
                cap.rasterKey.scissorEnable = ( dwScissor != 0 ) ? 1 : 0;
                if ( dwScissor != 0 )
                {
                    // Only read while the test is on: the device reports its own default rectangle otherwise, which
                    // would make the key depend on a state the draw never asked the replay to reproduce.
                    RECT scissorRect9{};
                    if ( SUCCEEDED( pDev9->GetScissorRect( &scissorRect9 ) ) )
                    {
                        cap.scissorRect.left = scissorRect9.left;
                        cap.scissorRect.top = scissorRect9.top;
                        cap.scissorRect.right = scissorRect9.right;
                        cap.scissorRect.bottom = scissorRect9.bottom;

                        // A rectangle is an extent on one surface. The capture reads it in the coordinates of the
                        // surface the draw was captured on and the replay applies it to a different one, so the two
                        // have to be the same extent for the rectangle to mean what the content meant. Measured, not
                        // assumed: the proxy target and the camera framebuffer are separate surfaces, and the camera's
                        // can be rebuilt while the proxy's is not.
                        unsigned int targetWidth = 0, targetHeight = 0;
                        bool targetMeasured = GetScissorTargetExtent( pDev9, targetWidth, targetHeight );

                        const RwRaster* pFrameRaster = ( Scene.m_pRwCamera != nullptr ) ? Scene.m_pRwCamera->frameBuffer : nullptr;
                        const unsigned int frameWidth = ( pFrameRaster != nullptr && pFrameRaster->width > 0 )
                                                        ? static_cast<unsigned int>( pFrameRaster->width ) : 0u;
                        const unsigned int frameHeight = ( pFrameRaster != nullptr && pFrameRaster->height > 0 )
                                                        ? static_cast<unsigned int>( pFrameRaster->height ) : 0u;

                        if ( !scissorProbeRecorded && g_pDebug != nullptr )
                        {
                            try
                            {
                                std::ostringstream text;
                                text << "MTA scissor extent: proxy=" << targetWidth << "x" << targetHeight
                                     << " camera=" << frameWidth << "x" << frameHeight;
                                if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                                    scissorProbeRecorded = true;
                            }
                            catch ( ... )
                            {
                            }
                        }

                        if ( !targetMeasured || frameWidth == 0u || frameHeight == 0u ||
                             targetWidth != frameWidth || targetHeight != frameHeight )
                        {
                            // The rectangle was read against a surface of another size, so its edges land somewhere
                            // else on the replay target. Turning the test off reproduces the content without the clip
                            // rather than clipping it to an edge nobody asked for, which is the same direction the
                            // unread-rectangle branch below takes and for the same reason.
                            cap.rasterKey.scissorEnable = 0;
                            ReportReplayIssue( ReplayIssueScissorRect,
                                               "the scissor rectangle was read against a surface of another extent, so the draw is replayed unclipped" );
                        }
                    }
                    else
                    {
                        // An unread rectangle stays zero, and a zero rectangle is empty, so replaying it would clip
                        // the draw away entirely. The test is turned off for this draw instead, which reproduces the
                        // content without the clip rather than reproducing a clip nobody asked for.
                        cap.rasterKey.scissorEnable = 0;
                        ReportReplayIssue( ReplayIssueScissorUnread,
                                           "the scissor rectangle could not be read, so the draw is replayed unclipped" );
                    }
                }

                DWORD dwStencilEnable = FALSE;
                probeRS( D3DRS_STENCILENABLE, &dwStencilEnable );
                cap.depthKey.stencilEnable = ( dwStencilEnable != 0 ) ? 1 : 0;
                if ( dwStencilEnable != 0 )
                {
                    DWORD dwTwoSided = FALSE, dwStencilRef = 0;
                    // Own scratch: dwVal still holds the last fill-mode or scissor word, so a failed read would key on it.
                    DWORD dwStencilScratch = 0;
                    probeRS( D3DRS_TWOSIDEDSTENCILMODE, &dwTwoSided );
                    if ( probeRS( D3DRS_STENCILFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_STENCILZFAIL, &dwStencilScratch ) )
                        cap.depthKey.stencilDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_STENCILPASS, &dwStencilScratch ) )
                        cap.depthKey.stencilPassOp = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_STENCILFUNC, &dwStencilScratch ) )
                        cap.depthKey.stencilFunc = static_cast<uint8_t>( dwStencilScratch );
                    if ( probeRS( D3DRS_STENCILMASK, &dwStencilScratch ) )
                        cap.depthKey.stencilReadMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                    if ( probeRS( D3DRS_STENCILWRITEMASK, &dwStencilScratch ) )
                        cap.depthKey.stencilWriteMask = static_cast<uint8_t>( dwStencilScratch & 0xFF );
                    if ( probeRS( D3DRS_STENCILREF, &dwStencilRef ) )
                        cap.stencilRef = static_cast<uint8_t>( dwStencilRef & 0xFF );
                    if ( dwTwoSided )
                    {
                        if ( probeRS( D3DRS_CCW_STENCILFAIL, &dwStencilScratch ) )
                            cap.depthKey.stencilBackFailOp = static_cast<uint8_t>( dwStencilScratch );
                        if ( probeRS( D3DRS_CCW_STENCILZFAIL, &dwStencilScratch ) )
                            cap.depthKey.stencilBackDepthFailOp = static_cast<uint8_t>( dwStencilScratch );
                        if ( probeRS( D3DRS_CCW_STENCILPASS, &dwStencilScratch ) )
                            cap.depthKey.stencilBackPassOp = static_cast<uint8_t>( dwStencilScratch );
                        if ( probeRS( D3DRS_CCW_STENCILFUNC, &dwStencilScratch ) )
                            cap.depthKey.stencilBackFunc = static_cast<uint8_t>( dwStencilScratch );
                    }
                    else
                    {
                        // The device keeps the counter-clockwise states across a switch to one-sided mode, so the back
                        // face is mirrored from the front instead of being read from whatever the last two-sided
                        // draw left behind.
                        cap.depthKey.stencilBackFailOp = cap.depthKey.stencilFailOp;
                        cap.depthKey.stencilBackDepthFailOp = cap.depthKey.stencilDepthFailOp;
                        cap.depthKey.stencilBackPassOp = cap.depthKey.stencilPassOp;
                        cap.depthKey.stencilBackFunc = cap.depthKey.stencilFunc;
                    }
                }

                // The copies stay byte-wise so they survive a field added either side; ffStage0 copies 3 of its 4 words.
                if ( memoHit )
                {
                    // Scissor enable is per draw, so keep this capture's value after copying the memo.
                    const uint8_t scissorEnableThisDraw = cap.rasterKey.scissorEnable;
                    std::memcpy( &psCB.alphaMeta[0], memo->alphaMeta, sizeof( memo->alphaMeta ) );
                    std::memcpy( &psCB.ffStage0[0], memo->ffStage0, sizeof( memo->ffStage0[0] ) * 3 );
                    std::memcpy( &psCB.ffStage1[0], memo->ffStage1, sizeof( memo->ffStage1 ) );
                    std::memcpy( cap.samplers, memo->samplers, sizeof( cap.samplers ) );
                    cap.blendKey = memo->blendKey;
                    cap.depthKey = memo->depthKey;
                    cap.rasterKey = memo->rasterKey;
                    cap.rasterKey.scissorEnable = scissorEnableThisDraw;
                    cap.stencilRef = memo->stencilRef;
                }
                else
                {
                    PassStateMemo* slot = nullptr;
                    for ( size_t mi = 0; mi < kPassStateMemoSlots; ++mi )
                    {
                        if ( !passStateMemo[mi].valid )
                        {
                            slot = &passStateMemo[mi];
                            break;
                        }
                    }
                    // Overflow reuses slot 0; the displaced key is recomputed on its next capture.
                    if ( slot == nullptr )
                        slot = &passStateMemo[0];
                    slot->effectWrap = pEffectWrap;
                    slot->effectObj = pEffectObj;
                    slot->pass = pass;
                    slot->layer = isLayer;
                    slot->frame = frameCounter;
                    slot->ffControl1 = vsCB.ffControl[1];
                    std::memcpy( slot->alphaMeta, &psCB.alphaMeta[0], sizeof( slot->alphaMeta ) );
                    std::memcpy( slot->ffStage0, &psCB.ffStage0[0], sizeof( slot->ffStage0[0] ) * 3 );
                    std::memcpy( slot->ffStage1, &psCB.ffStage1[0], sizeof( slot->ffStage1 ) );
                    std::memcpy( slot->samplers, cap.samplers, sizeof( slot->samplers ) );
                    slot->blendKey = cap.blendKey;
                    slot->depthKey = cap.depthKey;
                    slot->rasterKey = cap.rasterKey;
                    slot->stencilRef = cap.stencilRef;
                    // Written last so a key is never seen as valid before its fields are in place.
                    slot->valid = true;
                }

                capturedAny = true;
            }

            ReleaseCom( pVS9 );
            ReleaseCom( pPS9 );
            pfnEndPass( pEffectObj );
        }

        MtaCallEndThisCall( reinterpret_cast<void*>( pfnEffectEnd ), pEffectWrap, true );
        for ( DWORD s = 0; s < 8; ++s )
            pDev9->SetTexture( s, nullptr );
        pDev9->SetVertexShader( nullptr );
        pDev9->SetPixelShader( nullptr );
        restoreCaptureBracket();
        return capturedAny;
    }
};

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

void CMtaShaderBridge::BeginFrame()
{
    if ( m_pImpl == nullptr )
        return;

    m_pImpl->ClearQueuedDraws();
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
            ReleaseCom( it->second.srv11 );
            ReleaseCom( it->second.tex11 );
            ReleaseCom( it->second.sysSurf9 );
            ReleaseCom( it->second.shared9Surf );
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
    if ( !IsObjectSpanReadable( pRW, kRwOffTypeMask + sizeof( int ), g_validationEpoch ) )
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
                                               g_validationEpoch );
    if ( rwVtbl == nullptr )
        return;

    const uintptr_t rwBase = reinterpret_cast<uintptr_t>( pRW );
    m_prev.pClientEntity = *reinterpret_cast<void* const*>( rwBase + kRwOffClientEntity );
    m_prev.usModelId     = *reinterpret_cast<const unsigned short*>( rwBase + kRwOffModelId );
    m_prev.iTypeMask     = *reinterpret_cast<const int*>( rwBase + kRwOffTypeMask );
    using TSetEntityFn = void ( __thiscall * )( void*, void*, unsigned short, int );
    reinterpret_cast<TSetEntityFn>( rwVtbl[kRwSlotSetClientEntity] )( pRW, info.pClientEntity, info.usModelId, info.iTypeMask );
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
    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pRW ), sizeof( void* ) ) )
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
    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( rwVtbl ), ( kRwSlotSetClientEntity + 1 ) * sizeof( void* ) ) )
    {
        if ( CMtaShaderBridge::Instance().m_pImpl != nullptr )
            CMtaShaderBridge::Instance().m_pImpl->ReportReplayIssue(
                ReplayIssueEntityContextRestore,
                "the renderware method table became unreadable before the previous entity context could be handed back" );
        return;
    }

    using TSetEntityFn = void ( __thiscall * )( void*, void*, unsigned short, int );
    reinterpret_cast<TSetEntityFn>( rwVtbl[kRwSlotSetClientEntity] )( pRW, m_prev.pClientEntity, m_prev.usModelId, m_prev.iTypeMask );
}

const MtaShaderItemLayersView* CMtaShaderBridge::ResolveAppliedShader( RwRaster* pRaster )
{
    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    if ( bridge == nullptr || !bridge->IsActive() )
        return nullptr;

    void* pRIM = bridge->GetRenderItemManager();
    // One proof of the manager and its table per frame, instead of 2 kernel queries per mesh. The span asked for starts at the pointer.
    const uintptr_t* rimVtbl =
        ReadMethodTable( pRIM, sizeof( void* ), kRimSlotGetAppliedShader, g_validationEpoch );
    if ( rimVtbl == nullptr )
        return nullptr;

    void* pD3DData = ( pRaster != nullptr ) ? static_cast<void*>( GetD3D1XRaster( pRaster )->resourse ) : nullptr;
    using TGetAppliedFn = const MtaShaderItemLayersView* ( __thiscall * )( void*, void* );
    const auto* layers = reinterpret_cast<TGetAppliedFn>( rimVtbl[kRimSlotGetAppliedShader] )( pRIM, pD3DData );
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
                                             const RwV3d*                   pSamplePos )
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
    if ( vertexFormat == EMtaVertexFormat::Skin && pSkinBoneMatrices64x4x3 != nullptr )
    {
        // Copied once for every pass of this draw: the passes share the base offset, so a bone set outlives exactly them.
        const size_t boneBase = m_pImpl->skinBoneArena.size();
        m_pImpl->skinBoneArena.resize( boneBase + kSkinBoneCount );
        std::memcpy( m_pImpl->skinBoneArena.data() + boneBase, pSkinBoneMatrices64x4x3,
                     kSkinBoneCount * sizeof( RwMatrix4x3 ) );
        baseGeo.hasSkinBones = true;
        baseGeo.boneOffset = static_cast<uint32_t>( boneBase );
    }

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

    if ( pLayers->pLayerBegin != nullptr && pLayers->pLayerEnd > pLayers->pLayerBegin &&
         IsReadableMem( reinterpret_cast<uintptr_t>( pLayers->pLayerBegin ),
                        static_cast<size_t>( pLayers->pLayerEnd - pLayers->pLayerBegin ) * sizeof( void* ) ) )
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
                                      bool*                          pOutHasBaseOverride )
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

    CapturedPassDraw baseGeo{};
    baseGeo.vertexFormat = EMtaVertexFormat::Im3D;
    baseGeo.topology = topology;
    baseGeo.vbStride = sizeof( RwIm3DVertex );
    baseGeo.vertexCount = vertexCount;
    baseGeo.indexCount = indexCount;
    baseGeo.indexed = ( pIndices != nullptr && indexCount > 0 );
    auto inlineGeo = std::make_shared<SInlineGeometry>();
    inlineGeo->vertices.resize( static_cast<size_t>( vertexCount ) * sizeof( RwIm3DVertex ) );
    std::memcpy( inlineGeo->vertices.data(), pVertices, inlineGeo->vertices.size() );
    if ( baseGeo.indexed )
    {
        inlineGeo->indices.resize( indexCount );
        std::memcpy( inlineGeo->indices.data(), pIndices, static_cast<size_t>( indexCount ) * sizeof( uint16_t ) );
    }
    baseGeo.inlineGeometry = inlineGeo;

    const RwRGBA white{ 255, 255, 255, 255 };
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
    if ( pLayers->pLayerBegin != nullptr && pLayers->pLayerEnd > pLayers->pLayerBegin &&
         IsReadableMem( reinterpret_cast<uintptr_t>( pLayers->pLayerBegin ),
                        static_cast<size_t>( pLayers->pLayerEnd - pLayers->pLayerBegin ) * sizeof( void* ) ) )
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
    return anyQueued;
}

void CMtaShaderBridge::RenderPostTonemapDraws()
{
    if ( m_pImpl != nullptr && !m_pImpl->replayQueueRecorded && g_pDebug != nullptr )
    {
        // The queue is emptied every frame and an empty one returns before anything below runs, so a frame that
        // captured nothing and a frame that replayed nothing leave the same trace. One record separates them, and it
        // is written before the return so a permanently empty queue is visible rather than silent.
        try
        {
            std::ostringstream text;
            text << "MTA replay queue on first pass: " << static_cast<unsigned int>( m_pImpl->queuedDraws.size() ) << " draws";
            if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                m_pImpl->replayQueueRecorded = true;
        }
        catch ( ... )
        {
        }
    }
    if ( m_pImpl == nullptr || m_pImpl->queuedDraws.empty() )
        return;

    CMtaBridge* bridge = CMtaBridge::GetActiveBridge();
    ID3D11Device* dev = m_pImpl->device;
    ID3D11DeviceContext* ctx = m_pImpl->context;
    // The whole queue is dropped here and not one draw, so the refusal is reported rather than passed over: a frame
    // that captured draws and replayed none leaves no other trace. The two causes are kept apart because they are
    // different questions about the same outcome.
    if ( bridge == nullptr || !bridge->IsActive() )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayBridgeGone,
                                    "the replay queue was dropped because the bridge is no longer active" );
        m_pImpl->ClearQueuedDraws();
        return;
    }
    if ( dev == nullptr || ctx == nullptr || !m_pImpl->EnsureSharedBuffers() )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayDeviceGone,
                                    "the replay queue was dropped because the device or the shared buffers were not available" );
        m_pImpl->ClearQueuedDraws();
        return;
    }

    // Everything below binds and writes the camera framebuffer, and the bind reads it without a test of its own, so
    // the destination is established once here rather than re-tested at each use.
    if ( Scene.m_pRwCamera == nullptr || Scene.m_pRwCamera->frameBuffer == nullptr )
    {
        m_pImpl->ReportReplayIssue( ReplayIssueReplayNoCamera,
                                    "the replay queue was dropped because there is no camera framebuffer to replay onto" );
        m_pImpl->ClearQueuedDraws();
        return;
    }

    // Ensure readable standard-Z depth SRV is ready once if any queued shader uses DEPTHBUFFER.
    bool needsStdDepthSRV = false;
    for ( const auto& draw : m_pImpl->queuedDraws )
    {
        for ( bool b : draw.usesDepthBuffer )
        {
            if ( b ) { needsStdDepthSRV = true; break; }
        }
        if ( needsStdDepthSRV ) break;
    }
    bool stdDepthRefreshed = true;
    if ( needsStdDepthSRV && Scene.m_pRwCamera != nullptr && Scene.m_pRwCamera->zBuffer != nullptr )
        stdDepthRefreshed = bridge->UpdateStdZDepthSRV( Scene.m_pRwCamera->zBuffer );
    ID3D11ShaderResourceView* stdDepthSRV = bridge->GetStdZDepthSRV();
    if ( needsStdDepthSRV && stdDepthSRV == nullptr )
        m_pImpl->ReportReplayIssue( ReplayIssueDepthView,
                                    "the standard-Z depth view is unavailable, so draws that sample depth read zero" );
    else if ( needsStdDepthSRV && !stdDepthRefreshed )
        // The update leaves the previous frame's view in place when it fails, so a non-null view here says nothing
        // about whether this frame's depth reached it. Reporting only the null case hides every stale-frame read.
        m_pImpl->ReportReplayIssue( ReplayIssueDepthRefresh,
                                    "the standard-Z depth view could not be refreshed, so draws that sample depth read the previous frame" );

    // Ensure the main scene color + Reversed-Z depth are bound for replay. The frame is finished at this point, so the
    // bind must not clear the target it is replaying onto.
    if ( g_pRwCustomEngine != nullptr && g_pStateMgr != nullptr )
    {
        RenderHookEngine()->BindRenderTargetsNoClear( &Scene.m_pRwCamera->frameBuffer, Scene.m_pRwCamera->zBuffer, 1 );
        g_pStateMgr->FlushRenderTargets();
    }

    // A stencil test needs a stencil plane, and the view the engine just bound is not required to have one. Asked once
    // per pass rather than per draw: the view cannot change mid-replay, so a per-draw query would add a device call to
    // every draw for an answer that is fixed for all of them.
    bool replayStencilPlaneAvailable = false;
    {
        ID3D11RenderTargetView* probeRtv = nullptr;
        ID3D11DepthStencilView* probeDsv = nullptr;
        ctx->OMGetRenderTargets( 1, &probeRtv, &probeDsv );
        if ( probeDsv != nullptr )
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
            probeDsv->GetDesc( &dsvDesc );
            switch ( dsvDesc.Format )
            {
            // Only the formats a depth-stencil view can be created with are listed: the stencil plane exists for the
            // combined depth-stencil formats and for the typeless forms of the same resources. The view-only
            // encodings of those planes cannot appear in a view description, so naming them here would describe
            // coverage the view can never exercise.
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_R32G8X24_TYPELESS:
                replayStencilPlaneAvailable = true;
                break;
            default:
                break;
            }
        }
        ReleaseCom( probeRtv );
        ReleaseCom( probeDsv );
    }

    // The replay sets a scissor rectangle for every scissor-enabled draw, so the rectangles in force before it runs are
    // captured and handed back afterwards. The passes that follow must not inherit a clip region from a replayed one.
    // Sixteen is the fixed count the pipeline exposes for both viewports and scissor rectangles.
    D3D11_RECT prevScissorRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevScissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetScissorRects( &prevScissorCount, prevScissorRects );
    // The replay binds a blend, depth-stencil and rasterizer state per draw and would otherwise leave the last draw's
    // set in force. Carried through the same save and restore the scissor rectangles use, so the passes that follow
    // start from the state they had rather than from whatever the last replayed draw happened to ask for. The restore
    // is the whole of the mechanism when no state manager is present. Where one is present the restore still runs and
    // the invalidation at the end of this function then drops those three bindings and re-issues them from the
    // manager's own records, so the device is handed back a defined state on both paths and the later issue is the
    // manager's authoritative one rather than a correction of the restore.
    ID3D11BlendState* prevBlendState = nullptr;
    ID3D11DepthStencilState* prevDepthState = nullptr;
    ID3D11RasterizerState* prevRasterState = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFF;
    UINT prevStencilRef = 0;
    ctx->OMGetBlendState( &prevBlendState, prevBlendFactor, &prevSampleMask );
    ctx->OMGetDepthStencilState( &prevDepthState, &prevStencilRef );
    ctx->RSGetState( &prevRasterState );
    // Slot 3 belongs to the native skinning pipeline, which binds it per skinned draw; captured here so the replay
    // hands the slot back as it found it rather than as the replay left it.
    ID3D11Buffer* prevVsCB3 = nullptr;
    ctx->VSGetConstantBuffers( 3, 1, &prevVsCB3 );
    // Only a vertex and pixel shader are bound below, so the other 3 stages are cleared once here and restored at the end.
    ID3D11HullShader* prevHullShader = nullptr;
    ID3D11DomainShader* prevDomainShader = nullptr;
    ID3D11GeometryShader* prevGeometryShader = nullptr;
    ctx->HSGetShader( &prevHullShader, nullptr, nullptr );
    ctx->DSGetShader( &prevDomainShader, nullptr, nullptr );
    ctx->GSGetShader( &prevGeometryShader, nullptr, nullptr );
    ctx->HSSetShader( nullptr, nullptr, 0 );
    ctx->DSSetShader( nullptr, nullptr, 0 );
    ctx->GSSetShader( nullptr, nullptr, 0 );
    // The 4 pipeline bindings are tracked, not re-issued, because consecutive draws in 1 pass usually share them.
    ID3D11InputLayout* boundLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY boundTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader* boundVS = nullptr;
    ID3D11PixelShader* boundPS = nullptr;
    for ( const auto& draw : m_pImpl->queuedDraws )
    {
        ++g_bridgeCost.replayedDraws;
        if ( draw.dx11VS == nullptr || draw.dx11IL == nullptr || draw.dx11PS == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueNoShaders, "a queued draw has no translated shader or input layout" );
            continue;
        }

        // Only target 0 is bound for this replay, so a shader built for a multi-target pass has nowhere to put its
        // auxiliary outputs and would overwrite the tonemapped scene with its own fallback colour instead.
        //
        // A shader with no entry is refused, not passed: the mask is published only where a shader is compiled and stored.
        auto maskIt = g_psColorMasks.find( draw.dx11PS );
        if ( maskIt == g_psColorMasks.end() )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueColorMaskUnclassified,
                                        "a queued draw uses a shader whose colour outputs were never classified" );
            continue;
        }
        // Membership in the admitted set, which holds exactly 1 value; a mask of 0 means the shader declares no colour output.
        if ( maskIt->second != 1u )
        {
            // One message for both reasons the mask fails: a bit above bit 0 is multi-target, a mask of 0 declares no colour output.
            m_pImpl->ReportReplayIssue( ReplayIssueMultiTarget,
                                        "a queued draw's colour-output mask is not the single render target this "
                                        "replay supplies, so it cannot be replayed here" );
            continue;
        }

        // Slot 13 takes both constant buffers, from this draw's ring slot rather than 1 buffer every draw renames.
        const size_t ringSlot = m_pImpl->replayRingCursor;
        m_pImpl->replayRingCursor = ( m_pImpl->replayRingCursor + 1u ) % kReplayRingDepth;

        // Read from the frame arena by the recorded slot; a slot outside it means the record outlived the queue, so refuse.
        if ( draw.vsConstOffset >= m_pImpl->vsConstArena.size() ||
             draw.psConstOffset >= m_pImpl->psConstArena.size() )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData,
                                        "a queued draw's constant block is not in the frame arena" );
            continue;
        }
        const MtaVSConstantsCB& vsConsts = m_pImpl->vsConstArena[draw.vsConstOffset];
        const MtaPSConstantsCB& psConsts = m_pImpl->psConstArena[draw.psConstOffset];

        D3D11_MAPPED_SUBRESOURCE mapRes{};
        if ( FAILED( ctx->Map( m_pImpl->vsCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the vertex constant buffer could not be written" );
            continue;
        }
        std::memcpy( mapRes.pData, &vsConsts, sizeof( vsConsts ) );
        ctx->Unmap( m_pImpl->vsCB11[ringSlot], 0 );

        if ( FAILED( ctx->Map( m_pImpl->psCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the pixel constant buffer could not be written" );
            continue;
        }
        std::memcpy( mapRes.pData, &psConsts, sizeof( psConsts ) );
        ctx->Unmap( m_pImpl->psCB11[ringSlot], 0 );

        ctx->VSSetConstantBuffers( 13, 1, &m_pImpl->vsCB11[ringSlot] );
        ctx->PSSetConstantBuffers( 13, 1, &m_pImpl->psCB11[ringSlot] );

        if ( draw.hasSkinBones )
        {
            // Containment by subtraction: boneOffset is 32-bit, so offset + count would wrap and pass the test.
            const size_t boneBase = static_cast<size_t>( draw.boneOffset );
            if ( boneBase > m_pImpl->skinBoneArena.size() ||
                 m_pImpl->skinBoneArena.size() - boneBase < kSkinBoneCount )
            {
                // The record outlived the arena it names, so refuse instead of skinning from another draw's bones.
                m_pImpl->ReportReplayIssue( ReplayIssueSkinBones,
                                            "a skinned draw names a bone set that is no longer in the frame arena" );
                continue;
            }
            const RwMatrix4x3* bones = m_pImpl->skinBoneArena.data() + boneBase;
            if ( FAILED( ctx->Map( m_pImpl->skinCB11[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueConstantData, "the skin matrix buffer could not be written" );
                continue;
            }
            auto* dstSkin = static_cast<PerSkinMatrixBuffer*>( mapRes.pData );
            std::memcpy( dstSkin->mSkinToWorldMatrices, bones, kSkinBoneCount * sizeof( RwMatrix4x3 ) );
            // Bones for a frame only, no history: a difference reads zero motion, which beats a guessed previous frame.
            std::memcpy( dstSkin->mSkinToWorldMatricesPrev, bones, kSkinBoneCount * sizeof( RwMatrix4x3 ) );
            ctx->Unmap( m_pImpl->skinCB11[ringSlot], 0 );
            ctx->VSSetConstantBuffers( 3, 1, &m_pImpl->skinCB11[ringSlot] );
        }

        // Bind geometry buffers.
        if ( draw.inlineGeometry != nullptr && !draw.inlineGeometry->vertices.empty() )
        {
            if ( m_pImpl->im3dDynVBCap[ringSlot] < draw.vertexCount )
            {
                ReleaseCom( m_pImpl->im3dDynVB[ringSlot] );
                m_pImpl->im3dDynVBCap[ringSlot] = (std::max)( draw.vertexCount, 256u );
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = m_pImpl->im3dDynVBCap[ringSlot] * sizeof( RwIm3DVertex );
                bd.Usage = D3D11_USAGE_DYNAMIC;
                bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if ( FAILED( dev->CreateBuffer( &bd, nullptr, &m_pImpl->im3dDynVB[ringSlot] ) ) )
                {
                    m_pImpl->im3dDynVBCap[ringSlot] = 0;
                    m_pImpl->ReportReplayIssue( ReplayIssueVertexData, "the replay vertex buffer could not be created" );
                    continue;
                }
            }
            if ( FAILED( ctx->Map( m_pImpl->im3dDynVB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
            {
                m_pImpl->ReportReplayIssue( ReplayIssueVertexData, "the replay vertex buffer could not be written" );
                continue;
            }
            std::memcpy( mapRes.pData, draw.inlineGeometry->vertices.data(), draw.inlineGeometry->vertices.size() );
            ctx->Unmap( m_pImpl->im3dDynVB[ringSlot], 0 );
            UINT stride = sizeof( RwIm3DVertex );
            UINT offset = 0;
            ctx->IASetVertexBuffers( 0, 1, &m_pImpl->im3dDynVB[ringSlot], &stride, &offset );

            if ( draw.indexed )
            {
                if ( m_pImpl->im3dDynIBCap[ringSlot] < draw.indexCount )
                {
                    ReleaseCom( m_pImpl->im3dDynIB[ringSlot] );
                    m_pImpl->im3dDynIBCap[ringSlot] = (std::max)( draw.indexCount, 512u );
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = m_pImpl->im3dDynIBCap[ringSlot] * sizeof( uint16_t );
                    bd.Usage = D3D11_USAGE_DYNAMIC;
                    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    if ( FAILED( dev->CreateBuffer( &bd, nullptr, &m_pImpl->im3dDynIB[ringSlot] ) ) )
                    {
                        m_pImpl->im3dDynIBCap[ringSlot] = 0;
                        m_pImpl->ReportReplayIssue( ReplayIssueIndexData, "the replay index buffer could not be created" );
                        continue;
                    }
                }
                if ( FAILED( ctx->Map( m_pImpl->im3dDynIB[ringSlot], 0, D3D11_MAP_WRITE_DISCARD, 0, &mapRes ) ) )
                {
                    m_pImpl->ReportReplayIssue( ReplayIssueIndexData, "the replay index buffer could not be written" );
                    continue;
                }
                std::memcpy( mapRes.pData, draw.inlineGeometry->indices.data(), draw.inlineGeometry->indices.size() * sizeof( uint16_t ) );
                ctx->Unmap( m_pImpl->im3dDynIB[ringSlot], 0 );
                ctx->IASetIndexBuffer( m_pImpl->im3dDynIB[ringSlot], DXGI_FORMAT_R16_UINT, 0 );
            }
        }
        else
        {
            ctx->IASetVertexBuffers( 0, 1, &draw.vb, &draw.vbStride, &draw.vbOffset );
            // Indices come from the caller's buffer, and these pipelines build only 16-bit ones, so a wider buffer misreads.
            ctx->IASetIndexBuffer( draw.ib, DXGI_FORMAT_R16_UINT, 0 );
        }

        // Resolved before anything is bound so a state that failed to create costs one draw instead of leaving the
        // pipeline half-bound with a default state that does not match reversed-Z.
        // A draw that tests the geometry-pass depth without writing it lands exactly on its own surface here, so it is
        // nudged one reversed-Z unit closer rather than flickering. Both bias terms must be zero to land on the surface.
        RasterStateKey replayRasterKey = draw.rasterKey;
        if ( draw.depthKey.depthEnable && !draw.depthKey.zWrite && replayRasterKey.depthBias == 0 &&
             replayRasterKey.slopeBias == 0.0f )
        {
            replayRasterKey.depthBias = 1;
            if ( !m_pImpl->depthNudgeRecorded && g_pDebug != nullptr )
            {
                // Built inside a guard because this runs between the capture and the restore: an escaping failure would skip the restore.
                try
                {
                    std::ostringstream text;
                    text << "MTA replay depth nudge applied: captured bias=" << draw.rasterKey.depthBias
                         << " slope=" << draw.rasterKey.slopeBias;
                    if ( MtaShaderBridgeDebugRecord( text.str().c_str() ) )
                        m_pImpl->depthNudgeRecorded = true;
                }
                catch ( ... )
                {
                }
            }
        }
        // A draw that asks for a stencil test against a view with no stencil plane compares against a plane that does
        // not exist, which decodes to nothing at all. The depth test is kept and the stencil test is dropped, so the
        // geometry the content drew still reaches the target without the mask it drew through. Held in a local copy
        // rather than written back into the queued draw, because the key is the record of what was captured and the
        // adaptation belongs to this pass.
        DepthStateKey replayDepthKey = draw.depthKey;
        if ( draw.depthKey.stencilEnable && !replayStencilPlaneAvailable )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueStencilTarget,
                                        "a queued draw tests stencil against a depth view with no stencil plane, so the stencil test is skipped" );
            replayDepthKey.stencilEnable = 0;
        }
        ID3D11BlendState* blendState = m_pImpl->GetBlendState( draw.blendKey );
        ID3D11DepthStencilState* depthState = m_pImpl->GetDepthState( replayDepthKey );
        ID3D11RasterizerState* rasterState = m_pImpl->GetRasterState( replayRasterKey );
        if ( blendState == nullptr || depthState == nullptr || rasterState == nullptr )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueStateObject, "a pipeline state object could not be created" );
            continue;
        }

        // Samplers are resolved here with the rest of the state rather than at the bind below, so a sampler that
        // failed to create costs this draw before anything is bound rather than after. A null sampler is not fatal to
        // the device but it is fatal to the draw: the slot keeps whatever the previous draw left in it. A sampler that
        // could not be created is therefore replaced by the default one, which samples in the only way that cannot
        // read outside the texture, rather than dropping the draw and its geometry with it.
        ID3D11SamplerState* sams[8]{};
        bool samplersReady = true;
        for ( int s = 0; s < 8; ++s )
        {
            sams[s] = m_pImpl->GetSamplerState( draw.samplers[s] );
            if ( sams[s] == nullptr )
            {
                sams[s] = m_pImpl->GetDefaultSamplerState();
                if ( sams[s] == nullptr )
                    samplersReady = false;
            }
        }
        if ( !samplersReady )
        {
            m_pImpl->ReportReplayIssue( ReplayIssueSamplerState, "a sampler state object could not be created" );
            continue;
        }

        if ( boundLayout != draw.dx11IL )
        {
            ctx->IASetInputLayout( draw.dx11IL );
            boundLayout = draw.dx11IL;
        }
        if ( boundTopology != draw.topology )
        {
            ctx->IASetPrimitiveTopology( draw.topology );
            boundTopology = draw.topology;
        }
        if ( boundVS != draw.dx11VS )
        {
            ctx->VSSetShader( draw.dx11VS, nullptr, 0 );
            boundVS = draw.dx11VS;
        }
        if ( boundPS != draw.dx11PS )
        {
            ctx->PSSetShader( draw.dx11PS, nullptr, 0 );
            boundPS = draw.dx11PS;
        }

        ID3D11ShaderResourceView* srvs[8]{};
        for ( int s = 0; s < 8; ++s )
            srvs[s] = draw.usesDepthBuffer[s] ? stdDepthSRV : draw.srvs[s];
        ctx->PSSetShaderResources( 0, 8, srvs );
        ctx->PSSetSamplers( 0, 8, sams );
        // The 8 slots go to the vertex stage too: an empty slot would blacken a translated vertex shader that samples t0.
        ctx->VSSetShaderResources( 0, 8, srvs );
        ctx->VSSetSamplers( 0, 8, sams );

        // Per-draw bind argument in Direct3D 11, derived from the captured colour in the order the constants use.
        const float drawBlendFactor[4] =
        {
            ( ( draw.blendFactor >> 16 ) & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 8 ) & 0xFF ) / 255.0f,
            ( draw.blendFactor & 0xFF ) / 255.0f,
            ( ( draw.blendFactor >> 24 ) & 0xFF ) / 255.0f
        };

        // Both interfaces index 1 bit per sample, so the low byte passes through: a zero mask must stay zero.
        const UINT drawSampleMask = static_cast<UINT>( draw.sampleMask & 0xFF );
        ctx->OMSetBlendState( blendState, drawBlendFactor, drawSampleMask );
        ctx->OMSetDepthStencilState( depthState, draw.stencilRef );
        ctx->RSSetState( rasterState );
        // A scissor rectangle is also a bind argument rather than part of the rasterizer state, and the rectangle the
        // content set is carried over unchanged. No shift is needed because the rectangle is read from the same proxy
        // device and target 0 that the replay writes, and the capture additionally clears the test when that target
        // does not agree in extent with the camera framebuffer, so a draw reaching this bind was measured against the
        // surface it is about to be replayed onto. A rectangle whose extent could not be established never reaches
        // this bind at all.
        if ( draw.rasterKey.scissorEnable )
            ctx->RSSetScissorRects( 1, &draw.scissorRect );

        if ( draw.indexed )
            ctx->DrawIndexed( draw.indexCount, draw.startIndex, draw.baseVertex );
        else
            ctx->Draw( draw.vertexCount, 0 );
    }

    ID3D11ShaderResourceView* nullSrvs[8]{};
    ctx->PSSetShaderResources( 0, 8, nullSrvs );
    ctx->VSSetShaderResources( 0, 8, nullSrvs );
    ID3D11SamplerState* nullSams[8]{};
    ctx->PSSetSamplers( 0, 8, nullSams );
    ctx->VSSetSamplers( 0, 8, nullSams );
    ctx->VSSetConstantBuffers( 3, 1, &prevVsCB3 );
    ReleaseCom( prevVsCB3 );
    // A count of zero is a meaningful restore for a pipeline that had no rectangle, but the argument is an array
    // pointer that cannot describe one, so the replay leaves a full-target rectangle instead of leaving the last
    // replayed draw's clip in force. The extent comes from the proxy target the scissor test was captured against,
    // which is the surface the replay writes and the one the frame measures. The camera framebuffer is the fallback
    // where the frame recorded no proxy extent, where the recorded extent belongs to an earlier frame, or where it
    // measured zero, so it can be a different surface from the one the rectangles were measured on. A rectangle left
    // behind could not clip anything on its own account, because RSSetState below hands the rasterizer state back and
    // that state carries the scissor test enable, but a full rectangle states the intent instead of relying on that
    // interaction.
    if ( prevScissorCount == 0u )
    {
        LONG restoreWidth = 0;
        LONG restoreHeight = 0;
        if ( m_pImpl->scissorTargetValid && m_pImpl->scissorTargetFrame == m_pImpl->frameCounter &&
             m_pImpl->scissorTargetWidth != 0u && m_pImpl->scissorTargetHeight != 0u )
        {
            restoreWidth = static_cast<LONG>( m_pImpl->scissorTargetWidth );
            restoreHeight = static_cast<LONG>( m_pImpl->scissorTargetHeight );
        }
        else
        {
            const RwRaster* pRestoreRaster = ( Scene.m_pRwCamera != nullptr ) ? Scene.m_pRwCamera->frameBuffer : nullptr;
            if ( pRestoreRaster != nullptr && pRestoreRaster->width > 0 && pRestoreRaster->height > 0 )
            {
                restoreWidth = static_cast<LONG>( pRestoreRaster->width );
                restoreHeight = static_cast<LONG>( pRestoreRaster->height );
            }
        }

        if ( restoreWidth > 0 && restoreHeight > 0 )
        {
            prevScissorRects[0].left = 0;
            prevScissorRects[0].top = 0;
            prevScissorRects[0].right = restoreWidth;
            prevScissorRects[0].bottom = restoreHeight;
            prevScissorCount = 1u;
        }
        else
        {
            m_pImpl->ReportReplayIssue( ReplayIssueScissorRestore,
                                        "the pipeline held no scissor rectangle and the target extent could not be read, so the restore is skipped" );
        }
    }
    if ( prevScissorCount > 0u )
        ctx->RSSetScissorRects( prevScissorCount, prevScissorRects );
    ctx->OMSetBlendState( prevBlendState, prevBlendFactor, prevSampleMask );
    ctx->OMSetDepthStencilState( prevDepthState, prevStencilRef );
    ctx->RSSetState( prevRasterState );
    ReleaseCom( prevBlendState );
    ReleaseCom( prevDepthState );
    ReleaseCom( prevRasterState );
    // The stages go back as this function found them. The invalidation at the end empties every shader record, these 3 included.
    ctx->HSSetShader( prevHullShader, nullptr, 0 );
    ctx->DSSetShader( prevDomainShader, nullptr, 0 );
    ctx->GSSetShader( prevGeometryShader, nullptr, 0 );
    ReleaseCom( prevHullShader );
    ReleaseCom( prevDomainShader );
    ReleaseCom( prevGeometryShader );
    ctx->VSSetShader( nullptr, nullptr, 0 );
    ctx->PSSetShader( nullptr, nullptr, 0 );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_UNDEFINED );
    {
        ID3D11Buffer* nullVertexBuffer = nullptr;
        const UINT nullStride = 0;
        const UINT nullOffset = 0;
        ctx->IASetVertexBuffers( 0, 1, &nullVertexBuffer, &nullStride, &nullOffset );
    }
    ctx->IASetIndexBuffer( nullptr, DXGI_FORMAT_UNKNOWN, 0 );

    // Every slot this replay binds is accounted for here. The pixel and vertex resources, the samplers, the shaders,
    // the input layout, the primitive topology and the vertex and index buffers are nulled rather than restored,
    // because they all belong to the pass that runs next and a stale binding from a replayed draw is a wrong read
    // rather than a missing one. The slot 3 constant buffer is handed back the value it held before the replay, above.
    // The slot 13 vertex and pixel block is not handed back: only the generated shaders here use b13, and no pass
    // outside this replay reads that slot without binding its own first. The blend, depth and rasterizer states are
    // the exception above because a state cannot be null without the pipeline losing its definition, so those three
    // are captured and returned instead. The hull, domain and geometry stages go back because those 3 were taken from a pass.

    // Synchronize RenderHook state manager & constant buffer caches after custom replay.
    if ( g_pStateMgr != nullptr )
        g_pStateMgr->InvalidateStateCache();
    CD3D1XShader::InvalidateStateCache();
    m_pImpl->ClearQueuedDraws();
}
