// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"
#include "../MtaPixelPack.h"

namespace
{
    constexpr uint8_t kExpandNone = 0;
    constexpr uint8_t kExpandL8 = 1;
    constexpr uint8_t kExpandA8L8 = 2;
    constexpr uint8_t kExpandA4L4 = 3;
    constexpr uint8_t kExpandL16 = 4;

    DXGI_FORMAT MapD3D11TypelessFormat( DXGI_FORMAT fmt )
    {
        switch ( fmt )
        {
            case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
            case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
            case DXGI_FORMAT_BC1_UNORM:      return DXGI_FORMAT_BC1_TYPELESS;
            case DXGI_FORMAT_BC2_UNORM:      return DXGI_FORMAT_BC2_TYPELESS;
            case DXGI_FORMAT_BC3_UNORM:      return DXGI_FORMAT_BC3_TYPELESS;
            default:                         return DXGI_FORMAT_UNKNOWN;
        }
    }

    DXGI_FORMAT MapD3D11SrgbFormat( DXGI_FORMAT fmt )
    {
        switch ( fmt )
        {
            case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            case DXGI_FORMAT_BC1_UNORM:      return DXGI_FORMAT_BC1_UNORM_SRGB;
            case DXGI_FORMAT_BC2_UNORM:      return DXGI_FORMAT_BC2_UNORM_SRGB;
            case DXGI_FORMAT_BC3_UNORM:      return DXGI_FORMAT_BC3_UNORM_SRGB;
            default:                         return DXGI_FORMAT_UNKNOWN;
        }
    }

    uint32_t SourceBytesPerPixel( uint8_t expandMode, uint32_t outBlockBytes )
    {
        switch ( expandMode )
        {
            case kExpandL8:
            case kExpandA4L4: return 1u;
            case kExpandA8L8:
            case kExpandL16:  return 2u;
            default:          return outBlockBytes;
        }
    }

    void MakeOpaque16Row( const unsigned char* pSrc, unsigned char* pDst, unsigned int width, DXGI_FORMAT fmt11 )
    {
        for ( unsigned int x = 0; x < width; ++x )
        {
            const unsigned char* s = pSrc + static_cast<size_t>( x ) * 2u;
            unsigned char* d = pDst + static_cast<size_t>( x ) * 2u;
            if ( fmt11 == DXGI_FORMAT_B5G5R5A1_UNORM )
            {
                d[0] = s[0];
                d[1] = static_cast<unsigned char>( s[1] | 0x80u );
            }
            else
            {
                d[0] = s[0];
                d[1] = static_cast<unsigned char>( s[1] | 0xF0u );
            }
        }
    }
}

bool CMtaShaderBridge::Impl::MapD3D9TexFormat( D3DFORMAT fmt9, DXGI_FORMAT& fmt11Out, bool& forceOpaqueAlpha, bool& isCompressed, uint8_t& expandMode, uint32_t& blockBytes )
{
    forceOpaqueAlpha = false;
    isCompressed = false;
    expandMode = kExpandNone;
    blockBytes = 4;
    switch ( fmt9 )
    {
        case D3DFMT_A8R8G8B8:       fmt11Out = DXGI_FORMAT_B8G8R8A8_UNORM; return true;
        case D3DFMT_X8R8G8B8:       fmt11Out = DXGI_FORMAT_B8G8R8A8_UNORM; forceOpaqueAlpha = true; return true;
        case D3DFMT_A8B8G8R8:       fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case D3DFMT_X8B8G8R8:       fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; forceOpaqueAlpha = true; return true;
        case D3DFMT_R5G6B5:         fmt11Out = DXGI_FORMAT_B5G6R5_UNORM; blockBytes = 2; return true;
        case D3DFMT_X1R5G5B5:       fmt11Out = DXGI_FORMAT_B5G5R5A1_UNORM; forceOpaqueAlpha = true; blockBytes = 2; return true;
        case D3DFMT_A1R5G5B5:       fmt11Out = DXGI_FORMAT_B5G5R5A1_UNORM; blockBytes = 2; return true;
        case D3DFMT_A4R4G4B4:       fmt11Out = DXGI_FORMAT_B4G4R4A4_UNORM; blockBytes = 2; return true;
        case D3DFMT_X4R4G4B4:       fmt11Out = DXGI_FORMAT_B4G4R4A4_UNORM; forceOpaqueAlpha = true; blockBytes = 2; return true;
        case D3DFMT_A8:             fmt11Out = DXGI_FORMAT_A8_UNORM; blockBytes = 1; return true;
        case D3DFMT_L8:             fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; expandMode = kExpandL8; return true;
        case D3DFMT_A8L8:           fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; expandMode = kExpandA8L8; return true;
        case D3DFMT_A4L4:           fmt11Out = DXGI_FORMAT_R8G8B8A8_UNORM; expandMode = kExpandA4L4; return true;
        case D3DFMT_L16:            fmt11Out = DXGI_FORMAT_R16G16B16A16_UNORM; expandMode = kExpandL16; blockBytes = 8; return true;
        case D3DFMT_G16R16:         fmt11Out = DXGI_FORMAT_R16G16_UNORM; blockBytes = 4; return true;
        case D3DFMT_A16B16G16R16:   fmt11Out = DXGI_FORMAT_R16G16B16A16_UNORM; blockBytes = 8; return true;
        case D3DFMT_R16F:           fmt11Out = DXGI_FORMAT_R16_FLOAT; blockBytes = 2; return true;
        case D3DFMT_G16R16F:        fmt11Out = DXGI_FORMAT_R16G16_FLOAT; blockBytes = 4; return true;
        case D3DFMT_R32F:           fmt11Out = DXGI_FORMAT_R32_FLOAT; blockBytes = 4; return true;
        case D3DFMT_G32R32F:        fmt11Out = DXGI_FORMAT_R32G32_FLOAT; blockBytes = 8; return true;
        case D3DFMT_A16B16G16R16F:  fmt11Out = DXGI_FORMAT_R16G16B16A16_FLOAT; blockBytes = 8; return true;
        case D3DFMT_A32B32G32R32F:  fmt11Out = DXGI_FORMAT_R32G32B32A32_FLOAT; blockBytes = 16; return true;
        case D3DFMT_V8U8:           fmt11Out = DXGI_FORMAT_R8G8_SNORM; blockBytes = 2; return true;
        case D3DFMT_Q8W8V8U8:       fmt11Out = DXGI_FORMAT_R8G8B8A8_SNORM; blockBytes = 4; return true;
        case D3DFMT_Q16W16V16U16:   fmt11Out = DXGI_FORMAT_R16G16B16A16_SNORM; blockBytes = 8; return true;
        case D3DFMT_DXT1:           fmt11Out = DXGI_FORMAT_BC1_UNORM; isCompressed = true; blockBytes = 8; return true;
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:           fmt11Out = DXGI_FORMAT_BC2_UNORM; isCompressed = true; blockBytes = 16; return true;
        case D3DFMT_DXT4:
        case D3DFMT_DXT5:           fmt11Out = DXGI_FORMAT_BC3_UNORM; isCompressed = true; blockBytes = 16; return true;
        default:                    return false;
    }
}

ID3D11ShaderResourceView* CMtaShaderBridge::Impl::MirrorD3D9Texture( IDirect3DBaseTexture9* pTex9, IDirect3DDevice9* pDev9, bool srgbTexture )
{
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfMirrorTotal( MtaPerf::TimerMetric::MirrorTotal, perfEnabled );
    if ( pTex9 == nullptr || pDev9 == nullptr || device == nullptr || context == nullptr )
        return nullptr;

    auto trimMirrorCacheForInsertion = [this]( IDirect3DBaseTexture9* pKeepKey )
    {
        if ( texCache.size() <= kMaxMirroredTextures )
            return;
        auto lru = texCache.end();
        auto oldest = texCache.end();
        for ( auto it = texCache.begin(); it != texCache.end(); ++it )
        {
            if ( it->first == pKeepKey )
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
            ReleaseCom( lru->second.srv11Srgb );
            ReleaseCom( lru->second.srv11 );
            ReleaseCom( lru->second.tex11 );
            ReleaseCom( lru->second.sysSurf9 );
            ReleaseCom( lru->second.srcSurf9 );
            ReleaseCom( lru->second.shared9Surf );
            ForgetLastMirrorEntry( lru->first );
            // The entry's reference on its own key, given back at the same point the entry is dropped.
            lru->first->Release();
            texCache.erase( lru );
        }
    };

    MtaPerf::ScopedTimer perfFastHit( MtaPerf::TimerMetric::MirrorFastHit, perfEnabled );
    auto tryFastHit = [&]( MirroredTexEntry& fast ) -> ID3D11ShaderResourceView*
    {
        if ( fast.lastExaminedFrame != frameCounter || fast.defaultRefreshUnsupported || fast.formatRejected ||
             !fast.metadataValid || fast.srv11 == nullptr ||
             ( fast.hasAbaToken && fast.tokenCheckedFrame != frameCounter ) )
            return nullptr;
        ID3D11ShaderResourceView* pView = nullptr;
        if ( srgbTexture )
        {
            if ( fast.srv11Srgb != nullptr )
                pView = fast.srv11Srgb;
            else if ( fast.srv11 != nullptr &&
                      ( MapD3D11SrgbFormat( fast.fmt11 ) == DXGI_FORMAT_UNKNOWN || fast.srgbViewUnavailable ) )
                pView = fast.srv11;
        }
        else
        {
            pView = fast.srv11;
        }
        if ( pView == nullptr )
            return nullptr;
        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorFastHits );
        pView->AddRef();
        return pView;
    };

    // Repeated binds hit the last-bound entry before the hash map; the first bind each frame does one map lookup and
    // then reuses that iterator instead of looking the texture up again during metadata reuse or insertion.
    if ( lastMirrorKey == pTex9 && lastMirrorEntry != nullptr )
    {
        if ( ID3D11ShaderResourceView* pFast = tryFastHit( *lastMirrorEntry ) )
            return pFast;
    }
    auto texIt = texCache.find( pTex9 );
    if ( texIt != texCache.end() )
    {
        if ( ID3D11ShaderResourceView* pFast = tryFastHit( texIt->second ) )
        {
            lastMirrorKey = pTex9;
            lastMirrorEntry = &texIt->second;
            return pFast;
        }
        if ( texIt->second.defaultRefreshUnsupported )
        {
            texIt->second.lastUsedFrame = frameCounter;
            texIt->second.lastUsedMs = GetTickCount64();
            return nullptr;
        }
    }
    perfFastHit.Cancel();

    // A cache entry owns a COM reference on its key, so an already-cached texture object and its vtable are live; only
    // a first-seen pointer needs the readability proof before any virtual call, and its derived calls.
    if ( texIt == texCache.end() )
    {
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pTex9 ), sizeof( void* ),
                             MtaPerf::ReadabilitySite::Mirror ) )
            return nullptr;
        void** const vt = *reinterpret_cast<void***>( pTex9 );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kTexture9SlotUnlockRect + 1 ) * sizeof( void* ),
                             MtaPerf::ReadabilitySite::Mirror ) )
            return nullptr;
    }

    // A live entry whose validated metadata belongs to this object proves that metadata without repeating the descriptor
    // and format-support queries. A rejected format entry returns immediately after its ABA token confirms identity.
    MirroredTexEntry* pReusable = nullptr;
    if ( texIt != texCache.end() )
    {
        MirroredTexEntry& existing = texIt->second;
        bool tokenOk = true;
        if ( existing.hasAbaToken && existing.tokenCheckedFrame != frameCounter )
        {
            uint64_t liveToken = 0;
            DWORD tokenSize = sizeof( liveToken );
            tokenOk = SUCCEEDED( pTex9->GetPrivateData( kMtaBridgeTexTokenGuid, &liveToken, &tokenSize ) ) &&
                      tokenSize == sizeof( liveToken ) && liveToken == existing.abaToken;
            if ( tokenOk )
                existing.tokenCheckedFrame = frameCounter;
        }
        if ( existing.formatRejected && tokenOk && existing.hasAbaToken )
        {
            existing.lastUsedFrame = frameCounter;
            existing.lastUsedMs = GetTickCount64();
            return nullptr;
        }
        if ( existing.srv11 != nullptr && existing.metadataValid && tokenOk )
            pReusable = &existing;
    }
    const bool bReusedMetadata = pReusable != nullptr;

    D3DRESOURCETYPE resType = D3DRTYPE_TEXTURE;
    D3DSURFACE_DESC desc{};
    DXGI_FORMAT fmt11 = DXGI_FORMAT_UNKNOWN;
    bool forceOpaque = false;
    bool isCompressed = false;
    uint8_t expandMode = kExpandNone;
    uint32_t blockBytes = 4;
    UINT srcMipLevels = 1;
    bool mipAuto = false;
    if ( bReusedMetadata )
    {
        resType = pReusable->resType;
        desc = pReusable->desc;
        fmt11 = pReusable->fmt11;
        forceOpaque = pReusable->forceOpaque;
        isCompressed = pReusable->isCompressed;
        expandMode = pReusable->expandMode;
        blockBytes = pReusable->blockBytes;
        srcMipLevels = pReusable->srcMipLevels;
        mipAuto = pReusable->mipAuto;
    }
    else
    {
        resType = pTex9->GetType();
        if ( resType == D3DRTYPE_VOLUMETEXTURE )
        {
            ReportReplayIssue( ReplayIssueVolumeTextureUnsupported,
                               "a volume texture is bound to a sampler, but the replay mirror has no volume sampling path" );
            return nullptr;
        }
        if ( resType != D3DRTYPE_TEXTURE && resType != D3DRTYPE_CUBETEXTURE )
            return nullptr;
        if ( resType == D3DRTYPE_TEXTURE )
        {
            auto* tex2d = static_cast<IDirect3DTexture9*>( pTex9 );
            if ( FAILED( tex2d->GetLevelDesc( 0, &desc ) ) )
                return nullptr;
            srcMipLevels = tex2d->GetLevelCount();
        }
        else
        {
            auto* texCube = static_cast<IDirect3DCubeTexture9*>( pTex9 );
            if ( FAILED( texCube->GetLevelDesc( 0, &desc ) ) )
                return nullptr;
            srcMipLevels = texCube->GetLevelCount();
        }
        if ( !MapD3D9TexFormat( desc.Format, fmt11, forceOpaque, isCompressed, expandMode, blockBytes ) )
        {
            if ( texIt == texCache.end() )
            {
                pTex9->AddRef();
                texIt = texCache.emplace( pTex9, MirroredTexEntry{} ).first;
            }
            MirroredTexEntry& rejected = texIt->second;
            ReleaseCom( rejected.srv11Srgb );
            ReleaseCom( rejected.srv11 );
            ReleaseCom( rejected.tex11 );
            ReleaseCom( rejected.sysSurf9 );
            ReleaseCom( rejected.srcSurf9 );
            ReleaseCom( rejected.shared9Surf );
            ForgetLastMirrorEntry( pTex9 );
            rejected.formatRejected = true;
            rejected.metadataValid = false;
            rejected.fmt9 = desc.Format;
            rejected.pool9 = desc.Pool;
            rejected.usage9 = desc.Usage;
            rejected.lastExaminedFrame = frameCounter;
            rejected.lastUsedFrame = frameCounter;
            rejected.lastUsedMs = GetTickCount64();
            uint64_t tok = nextTexToken++;
            if ( tok == 0 )
                tok = nextTexToken++;
            if ( SUCCEEDED( pTex9->SetPrivateData( kMtaBridgeTexTokenGuid, &tok, sizeof( tok ), 0 ) ) )
            {
                rejected.abaToken = tok;
                rejected.hasAbaToken = true;
                rejected.tokenCheckedFrame = frameCounter;
            }
            trimMirrorCacheForInsertion( pTex9 );
            char message[192];
            snprintf( message, sizeof( message ),
                      "the bound texture format 0x%08lX is not supported by the replay mirror, so that stage samples nothing",
                      static_cast<unsigned long>( desc.Format ) );
            ReportReplayIssue( ReplayIssueTextureFormatUnsupported, message );
            return nullptr;
        }
        // D3D9 samples a mip chain, and carpaint roughness rides on the cubemap LOD bias, so a one-level mirror
        // leaves every minified sample sharp. Where the format reports autogen support the device builds the
        // chain from the uploaded level 0; otherwise source levels above zero are mirrored by hand, and a source
        // without a chain or with luminance expansion keeps its single mirrored level.
        UINT formatSupport = 0;
        mipAuto = ( srcMipLevels > 1u ) && ( expandMode == kExpandNone ) &&
                  SUCCEEDED( device->CheckFormatSupport( fmt11, &formatSupport ) ) &&
                  ( formatSupport & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN ) != 0;
    }

    const bool isCube = resType == D3DRTYPE_CUBETEXTURE;
    const bool isDynamic = ( desc.Pool == D3DPOOL_DEFAULT ) &&
                           ( ( desc.Usage & ( D3DUSAGE_RENDERTARGET | D3DUSAGE_DYNAMIC ) ) != 0 );
    const bool isManaged = ( desc.Pool == D3DPOOL_MANAGED );
    const bool isDefaultMutable = ( desc.Pool == D3DPOOL_DEFAULT ) && !isDynamic && !isManaged;
    const UINT arraySlices = isCube ? 6u : 1u;
    // Every texture the game ships is compressed, where the device reports no autogen support, so that chain is
    // mirrored by hand from the levels the source already holds. Zero here means the device fills the chain itself.
    const UINT mirrorMips = mipAuto ? 0u : ( ( expandMode == kExpandNone && srcMipLevels > 1u ) ? srcMipLevels : 1u );
    const UINT rows = isCompressed ? (std::max)( 1u, ( desc.Height + 3u ) / 4u ) : desc.Height;
    const UINT rowBytes = isCompressed ? (std::max)( 1u, ( desc.Width + 3u ) / 4u ) * blockBytes : desc.Width * blockBytes;
    const uint32_t srcBlockBytes = SourceBytesPerPixel( expandMode, blockBytes );
    const UINT srcRowBytes = isCompressed ? rowBytes : desc.Width * srcBlockBytes;
    const bool checkAllManagedRows = isManaged && ( static_cast<uint64_t>( rows ) * srcRowBytes <= 131072ull );
    const DXGI_FORMAT srgbFmt = MapD3D11SrgbFormat( fmt11 );
    if ( srgbTexture && srgbFmt == DXGI_FORMAT_UNKNOWN )
    {
        char message[176];
        snprintf( message, sizeof( message ),
                  "a sampler requested sRGB decoding for texture format 0x%08lX, which has no sRGB view, so the mirror keeps linear sampling",
                  static_cast<unsigned long>( desc.Format ) );
        ReportReplayIssue( ReplayIssueSrgbUnsupportedFormat, message );
    }

    // Default-pool resources without dynamic or render-target usage cannot be refreshed; cache the refusal before any
    // mirror allocation and return no SRV on every bind, including repeated binds in the same frame.
    if ( isDefaultMutable )
    {
        if ( texIt == texCache.end() )
        {
            pTex9->AddRef();
            texIt = texCache.emplace( pTex9, MirroredTexEntry{} ).first;
        }
        MirroredTexEntry& unsupported = texIt->second;
        ReleaseCom( unsupported.srv11Srgb );
        ReleaseCom( unsupported.srv11 );
        ReleaseCom( unsupported.tex11 );
        ReleaseCom( unsupported.sysSurf9 );
        ReleaseCom( unsupported.srcSurf9 );
        ReleaseCom( unsupported.shared9Surf );
        ForgetLastMirrorEntry( pTex9 );
        unsupported.width = desc.Width;
        unsupported.height = desc.Height;
        unsupported.fmt9 = desc.Format;
        unsupported.fmt11 = fmt11;
        unsupported.pool9 = desc.Pool;
        unsupported.usage9 = desc.Usage;
        unsupported.isCube = isCube;
        unsupported.isDynamic = false;
        unsupported.isManaged = false;
        unsupported.srcMipLevels = srcMipLevels;
        unsupported.desc = desc;
        unsupported.resType = resType;
        unsupported.metadataValid = false;
        unsupported.formatRejected = false;
        unsupported.defaultRefreshUnsupported = true;
        unsupported.lastExaminedFrame = frameCounter;
        unsupported.lastUsedFrame = frameCounter;
        unsupported.lastUsedMs = GetTickCount64();
        ForgetLastMirrorEntry( pTex9 );
        trimMirrorCacheForInsertion( pTex9 );
        char message[200];
        snprintf( message, sizeof( message ),
                  "a D3DPOOL_DEFAULT texture (pool=%u usage=0x%08lX) without dynamic or render-target usage cannot be read back, so its replay mirror is unavailable",
                  static_cast<unsigned>( desc.Pool ), static_cast<unsigned long>( desc.Usage ) );
        ReportReplayIssue( ReplayIssueDefaultPoolMirrorUnrefreshable, message );
        return nullptr;
    }

    // Looked up before insertion so the entry can hold a reference on its own key. The entry pointer remains valid
    // across map rehash; the local iterator is only used before insertion and re-fetched afterwards.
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
    trimMirrorCacheForInsertion( pTex9 );

    auto publishMirrorResult = [this, pTex9, srgbTexture]( MirroredTexEntry& result ) -> ID3D11ShaderResourceView*
    {
        ID3D11ShaderResourceView* pView = result.srv11;
        if ( srgbTexture && result.srv11Srgb != nullptr )
            pView = result.srv11Srgb;
        if ( pView == nullptr )
            return nullptr;
        pView->AddRef();
        lastMirrorKey = pTex9;
        lastMirrorEntry = &result;
        return pView;
    };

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

    auto uploadLockedSlice = [&]( UINT slice, const D3DLOCKED_RECT& locked ) -> bool
    {
        if ( locked.pBits == nullptr || locked.Pitch <= 0 || static_cast<UINT>( locked.Pitch ) < srcRowBytes )
            return false;
        {
            const unsigned char* uploadPtr = static_cast<const unsigned char*>( locked.pBits );
            UINT uploadPitch = static_cast<UINT>( locked.Pitch );

            // Every branch below reads srcRowBytes per row; the pitch check above gates them all.
            if ( forceOpaque && !isCompressed && blockBytes == 4 )
            {
                mirrorScratch.resize( static_cast<size_t>( rows ) * rowBytes );
                for ( UINT y = 0; y < rows; ++y )
                {
                    const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                    unsigned char* d = mirrorScratch.data() + static_cast<size_t>( y ) * rowBytes;
                    MtaPixelPack::ForceOpaqueAlphaRow( s, d, desc.Width );
                }
                uploadPtr = mirrorScratch.data();
                uploadPitch = rowBytes;
            }
            else if ( forceOpaque && !isCompressed && blockBytes == 2 )
            {
                mirrorScratch.resize( static_cast<size_t>( rows ) * rowBytes );
                for ( UINT y = 0; y < rows; ++y )
                {
                    const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                    unsigned char* d = mirrorScratch.data() + static_cast<size_t>( y ) * rowBytes;
                    MakeOpaque16Row( s, d, desc.Width, fmt11 );
                }
                uploadPtr = mirrorScratch.data();
                uploadPitch = rowBytes;
            }
            else if ( expandMode != kExpandNone )
            {
                // Luminance formats are expanded here; D3D9 samples L8/A8L8/A4L4 as (L,L,L,A) and L16 as four
                // normalized 16-bit channels. A8L8 bytes are luminance then alpha; A4L4 packs alpha high.
                mirrorScratch.resize( static_cast<size_t>( rows ) * rowBytes );
                for ( UINT y = 0; y < rows; ++y )
                {
                    const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                    unsigned char* d = mirrorScratch.data() + static_cast<size_t>( y ) * rowBytes;
                    if ( expandMode == kExpandL8 )
                    {
                        for ( UINT x = 0; x < desc.Width; ++x )
                        {
                            const unsigned char l = s[x];
                            unsigned char* p = d + static_cast<size_t>( x ) * 4u;
                            p[0] = l; p[1] = l; p[2] = l; p[3] = 0xFFu;
                        }
                    }
                    else if ( expandMode == kExpandA8L8 )
                    {
                        for ( UINT x = 0; x < desc.Width; ++x )
                        {
                            const unsigned char l = s[static_cast<size_t>( x ) * 2u];
                            const unsigned char a = s[static_cast<size_t>( x ) * 2u + 1u];
                            unsigned char* p = d + static_cast<size_t>( x ) * 4u;
                            p[0] = l; p[1] = l; p[2] = l; p[3] = a;
                        }
                    }
                    else if ( expandMode == kExpandA4L4 )
                    {
                        for ( UINT x = 0; x < desc.Width; ++x )
                        {
                            const unsigned char v = s[x];
                            const unsigned char l = static_cast<unsigned char>( ( v & 0x0Fu ) * 17u );
                            const unsigned char a = static_cast<unsigned char>( ( ( v >> 4 ) & 0x0Fu ) * 17u );
                            unsigned char* p = d + static_cast<size_t>( x ) * 4u;
                            p[0] = l; p[1] = l; p[2] = l; p[3] = a;
                        }
                    }
                    else
                    {
                        for ( UINT x = 0; x < desc.Width; ++x )
                        {
                            const unsigned char* src = s + static_cast<size_t>( x ) * 2u;
                            unsigned char* dst = d + static_cast<size_t>( x ) * 8u;
                            std::memcpy( dst + 0u, src, 2u );
                            std::memcpy( dst + 2u, src, 2u );
                            std::memcpy( dst + 4u, src, 2u );
                            dst[6] = 0xFFu;
                            dst[7] = 0xFFu;
                        }
                    }
                }
                uploadPtr = mirrorScratch.data();
                uploadPitch = rowBytes;
            }

            if ( uploadPtr == nullptr )
                return false;
            // The level count is the stride between faces, so a chain texture puts face 1 at the subresource a
            // single-level value would land inside face 0.
            const UINT subres = D3D11CalcSubresource( 0, slice, entry.mipMirror );
            context->UpdateSubresource( entry.tex11, subres, nullptr, uploadPtr, uploadPitch, 0 );
            g_bridgeCost.mirrorBytes += static_cast<unsigned long long>( rows ) * uploadPitch;
            return true;
        }
    };

    // Copies source levels above zero only when no device-generated chain is used, the source is not
    // luminance-expanded, and the mirror has more than one level. Returns false when any level is unusable.
    auto uploadRemainingMips = [&]( UINT slice ) -> bool
    {
        const UINT mipCount = entry.mipMirror;
        if ( mipCount <= 1u || expandMode != kExpandNone || entry.mipAuto )
            return true;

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
                return false;
            }

            const UINT levelWidth = (std::max)( 1u, desc.Width >> mip );
            const UINT levelHeight = (std::max)( 1u, desc.Height >> mip );
            const UINT levelRowBytes = isCompressed
                ? (std::max)( 1u, ( levelWidth + 3u ) / 4u ) * blockBytes
                : levelWidth * blockBytes;
            if ( static_cast<UINT>( mipLocked.Pitch ) < levelRowBytes )
            {
                unlockMip( mip );
                return false;
            }
            try
            {
                const unsigned char* uploadPtr = static_cast<const unsigned char*>( mipLocked.pBits );
                UINT uploadPitch = static_cast<UINT>( mipLocked.Pitch );
                if ( forceOpaque && !isCompressed && ( blockBytes == 4 || blockBytes == 2 ) )
                {
                    mirrorScratch.resize( static_cast<size_t>( levelHeight ) * levelRowBytes );
                    for ( UINT y = 0; y < levelHeight; ++y )
                    {
                        const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * uploadPitch;
                        unsigned char* d = mirrorScratch.data() + static_cast<size_t>( y ) * levelRowBytes;
                        if ( blockBytes == 4 )
                            MtaPixelPack::ForceOpaqueAlphaRow( s, d, levelWidth );
                        else
                            MakeOpaque16Row( s, d, levelWidth, fmt11 );
                    }
                    uploadPtr = mirrorScratch.data();
                    uploadPitch = levelRowBytes;
                }
                context->UpdateSubresource( entry.tex11, D3D11CalcSubresource( mip, slice, mipCount ),
                                            nullptr, uploadPtr, uploadPitch, 0 );
                g_bridgeCost.mirrorBytes += static_cast<unsigned long long>( levelHeight ) *
                                            static_cast<unsigned long long>( uploadPitch );
            }
            catch ( ... )
            {
                unlockMip( mip );
                throw;
            }

            unlockMip( mip );
        }
        return true;
    };

    auto acquireSourceSurface = []( IDirect3DTexture9* pTex, IDirect3DSurface9*& cached ) -> bool
    {
        if ( cached != nullptr )
            return true;
        IDirect3DSurface9* pSurface = nullptr;
        const HRESULT hr = pTex->GetSurfaceLevel( 0, &pSurface );
        if ( FAILED( hr ) || pSurface == nullptr )
        {
            ReleaseCom( pSurface );
            return false;
        }
        cached = pSurface;
        return true;
    };

    auto acquireSystemSurface = [&]( IDirect3DSurface9*& cached ) -> bool
    {
        if ( cached != nullptr )
            return true;
        IDirect3DSurface9* pSurface = nullptr;
        const HRESULT hr = pDev9->CreateOffscreenPlainSurface( desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM,
                                                               &pSurface, nullptr );
        if ( FAILED( hr ) || pSurface == nullptr )
        {
            ReleaseCom( pSurface );
            return false;
        }
        cached = pSurface;
        return true;
    };

    bool entryValid = bReusedMetadata ||
                      ( entry.metadataValid && entry.srv11 != nullptr && entry.width == desc.Width &&
                        entry.height == desc.Height && entry.fmt9 == desc.Format && entry.isCube == isCube &&
                        entry.srcMipLevels == srcMipLevels );
    if ( entryValid && !bReusedMetadata && entry.hasAbaToken )
    {
        uint64_t liveToken = 0;
        DWORD tokenSize = sizeof( liveToken );
        if ( FAILED( pTex9->GetPrivateData( kMtaBridgeTexTokenGuid, &liveToken, &tokenSize ) ) ||
             tokenSize != sizeof( liveToken ) || liveToken != entry.abaToken )
        {
            entryValid = false;
        }
        else
        {
            entry.tokenCheckedFrame = frameCounter;
        }
    }

    if ( entryValid && srgbTexture && srgbFmt != DXGI_FORMAT_UNKNOWN && entry.srv11Srgb == nullptr &&
         !entry.srgbViewUnavailable )
    {
        // A linear-only shared/typed entry cannot produce an sRGB view; rebuild once as a typeless non-shared mirror.
        entryValid = false;
    }
    if ( entryValid )
    {
        if ( entry.lastExaminedFrame == frameCounter || ( !isDynamic && !isManaged ) )
        {
            entry.lastExaminedFrame = frameCounter;
            return publishMirrorResult( entry );
        }
        if ( isDynamic && entry.shared9Surf != nullptr && entry.mipMirror == 1 )
        {
            const MtaPerf::ScopedTimer perfDynamicShared( MtaPerf::TimerMetric::MirrorDynamicShared, perfEnabled );
            MtaPerf::Increment( MtaPerf::CounterMetric::MirrorDynamicSharedCalls );
            // Mirror and target are 1 surface to the driver, so a GPU copy refreshes it whole, with no readback or upload.
            // The level-0 surface is cached on the entry while the source texture is alive; a refused copy drops only the
            // shared destination, keeping readback for this entry instead of retrying every frame.
            auto* srcTex = static_cast<IDirect3DTexture9*>( pTex9 );
            bool copied = false;
            if ( acquireSourceSurface( srcTex, entry.srcSurf9 ) )
            {
                copied = SUCCEEDED( pDev9->StretchRect( entry.srcSurf9, nullptr, entry.shared9Surf, nullptr,
                                                        D3DTEXF_NONE ) );
            }
            if ( copied )
            {
                entry.lastExaminedFrame = frameCounter;
                return publishMirrorResult( entry );
            }
            ReleaseCom( entry.shared9Surf );
        }
        if ( isManaged )
        {
            const MtaPerf::ScopedTimer perfManaged( MtaPerf::TimerMetric::MirrorManaged, perfEnabled );
            MtaPerf::ScopedTimer perfManagedHash( MtaPerf::TimerMetric::MirrorManagedHash, perfEnabled );
            const uint32_t band = checkAllManagedRows ? 0u : ( frameCounter % kManagedBandsRotating );
            const uint32_t stride = checkAllManagedRows ? kManagedBandsAll : kManagedBandsRotating;
            if ( isCube )
            {
                auto* texCube = static_cast<IDirect3DCubeTexture9*>( pTex9 );
                bool anyChanged = false;
                bool anyLockFailed = false;
                bool anyPitchFailed = false;
                bool anyUploadFailed = false;
                bool anyMipFailed = false;
                for ( UINT slice = 0; slice < 6u; ++slice )
                {
                    D3DLOCKED_RECT locked{};
                    HRESULT hrLock = texCube->LockRect( static_cast<D3DCUBEMAP_FACES>( slice ), 0, &locked, nullptr, D3DLOCK_READONLY );
                    if ( FAILED( hrLock ) )
                        hrLock = texCube->LockRect( static_cast<D3DCUBEMAP_FACES>( slice ), 0, &locked, nullptr, 0 );
                    if ( SUCCEEDED( hrLock ) && locked.pBits != nullptr && locked.Pitch > 0 )
                    {
                        try
                        {
                            const uint64_t curHash = hashManagedBand( static_cast<const unsigned char*>( locked.pBits ),
                                                                      locked.Pitch, rows, srcRowBytes, band, stride );
                            if ( entry.hasCubeBandHashes && curHash == entry.cubeBandHashes[slice][band] )
                            {
                                MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashHits );
                            }
                            else
                            {
                                const MtaPerf::ScopedTimer perfManagedUpload( MtaPerf::TimerMetric::MirrorManagedUpload, perfEnabled );
                                MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashMisses );
                                if ( uploadLockedSlice( slice, locked ) )
                                {
                                    if ( uploadRemainingMips( slice ) )
                                    {
                                        entry.cubeBandHashes[slice][band] = curHash;
                                        entry.hasCubeBandHashes = true;
                                        anyChanged = true;
                                    }
                                    else
                                    {
                                        anyMipFailed = true;
                                        entry.hasCubeBandHashes = false;
                                    }
                                }
                                else
                                {
                                    anyUploadFailed = true;
                                }
                            }
                        }
                        catch ( ... )
                        {
                            entry.hasCubeBandHashes = false;
                            texCube->UnlockRect( static_cast<D3DCUBEMAP_FACES>( slice ), 0 );
                            throw;
                        }
                    }
                    else if ( SUCCEEDED( hrLock ) )
                    {
                        anyPitchFailed = true;
                    }
                    else
                    {
                        anyLockFailed = true;
                    }
                    if ( SUCCEEDED( hrLock ) )
                        texCube->UnlockRect( static_cast<D3DCUBEMAP_FACES>( slice ), 0 );
                }
                if ( anyLockFailed || anyPitchFailed || anyUploadFailed || anyMipFailed )
                {
                    if ( anyMipFailed )
                        entry.hasCubeBandHashes = false;
                    if ( anyLockFailed )
                        ReportReplayIssue( ReplayIssueTextureMirror,
                                           "a managed cubemap face could not be locked, so its replay mirror is unavailable" );
                    if ( anyPitchFailed )
                        ReportReplayIssue( ReplayIssueTextureMirror,
                                           "a managed cubemap face locked with no usable pitch or bits, so its replay mirror is unavailable" );
                    if ( anyUploadFailed )
                        ReportReplayIssue( ReplayIssueTextureMirror,
                                           "a managed cubemap face locked with a row pitch too narrow to mirror, so its replay mirror is unavailable" );
                    if ( anyMipFailed )
                        ReportReplayIssue( ReplayIssueTextureMirror,
                                           "a managed cubemap mip level could not be locked with a usable row pitch, so its replay mirror is unavailable" );
                    return nullptr;
                }
                if ( anyChanged && entry.mipAuto )
                    context->GenerateMips( entry.srv11 );
                entry.lastExaminedFrame = frameCounter;
                return publishMirrorResult( entry );
            }
            auto* tex2d = static_cast<IDirect3DTexture9*>( pTex9 );
            D3DLOCKED_RECT locked{};
            HRESULT hrLock = tex2d->LockRect( 0, &locked, nullptr, D3DLOCK_READONLY );
            if ( FAILED( hrLock ) )
                hrLock = tex2d->LockRect( 0, &locked, nullptr, 0 );
            if ( SUCCEEDED( hrLock ) && locked.pBits != nullptr && locked.Pitch > 0 )
            {
                bool level0Locked = true;
                auto unlockLevel0 = [&]()
                {
                    if ( level0Locked )
                    {
                        tex2d->UnlockRect( 0 );
                        level0Locked = false;
                    }
                };
                try
                {
                    const uint64_t curHash = hashManagedBand( static_cast<const unsigned char*>( locked.pBits ),
                                                              locked.Pitch, rows, srcRowBytes, band, stride );
                    if ( entry.hasBandHashes && curHash == entry.bandHashes[band] )
                    {
                        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashHits );
                        unlockLevel0();
                        entry.lastExaminedFrame = frameCounter;
                        return publishMirrorResult( entry );
                    }
                    perfManagedHash.End();
                    const MtaPerf::ScopedTimer perfManagedUpload( MtaPerf::TimerMetric::MirrorManagedUpload, perfEnabled );
                    MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashMisses );
                    if ( uploadLockedSlice( 0, locked ) )
                    {
                        entry.hasBandHashes = false;
                        if ( uploadRemainingMips( 0 ) )
                        {
                            recordManagedHashes( static_cast<const unsigned char*>( locked.pBits ), locked.Pitch );
                            if ( entry.mipAuto )
                                context->GenerateMips( entry.srv11 );
                            unlockLevel0();
                            entry.lastExaminedFrame = frameCounter;
                            return publishMirrorResult( entry );
                        }
                        unlockLevel0();
                        ReportReplayIssue( ReplayIssueTextureMirror,
                                           "a managed texture mip level could not be locked with a usable row pitch, so its replay mirror is unavailable" );
                        return nullptr;
                    }
                    unlockLevel0();
                    ReportReplayIssue( ReplayIssueTextureMirror,
                                       "the managed texture locked with a row pitch too narrow to mirror, so its replay mirror is unavailable" );
                    return nullptr;
                }
                catch ( ... )
                {
                    entry.hasBandHashes = false;
                    unlockLevel0();
                    throw;
                }
            }
            if ( SUCCEEDED( hrLock ) )
            {
                tex2d->UnlockRect( 0 );
                ReportReplayIssue( ReplayIssueTextureMirror,
                                   "the managed texture locked with no usable pitch or bits, so its replay mirror is unavailable" );
            }
            else
            {
                ReportReplayIssue( ReplayIssueTextureMirror,
                                   "the managed texture could not be locked, so its replay mirror is unavailable" );
            }
            return nullptr;
        }
    }
    else
    {
        const MtaPerf::ScopedTimer perfMirrorCreate( MtaPerf::TimerMetric::MirrorCreate, perfEnabled );
        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorCreateCalls );
        ReleaseCom( entry.srv11Srgb );
        ReleaseCom( entry.srv11 );
        ReleaseCom( entry.tex11 );
        ReleaseCom( entry.sysSurf9 );
        ReleaseCom( entry.srcSurf9 );
        ReleaseCom( entry.shared9Surf );
        entry.metadataValid = false;
        entry.tokenCheckedFrame = 0;
        entry.hasAbaToken = false;
        entry.abaToken = 0;
        entry.hasBandHashes = false;
        entry.hasCubeBandHashes = false;
        entry.formatRejected = false;
        entry.srgbViewUnavailable = false;
        entry.defaultRefreshUnsupported = false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = desc.Width;
        td.Height = desc.Height;
        td.MipLevels = mirrorMips;
        td.ArraySize = arraySlices;
        // A typeless resource is required for a second sRGB SRV; a shared D3D9-openable mirror stays typed linear.
        const bool wantSrgbView = srgbTexture && srgbFmt != DXGI_FORMAT_UNKNOWN;
        const DXGI_FORMAT typelessFmt = wantSrgbView ? MapD3D11TypelessFormat( fmt11 ) : DXGI_FORMAT_UNKNOWN;
        const bool typelessSrgb = typelessFmt != DXGI_FORMAT_UNKNOWN;
        td.Format = typelessSrgb ? typelessFmt : fmt11;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        // A dynamic target cannot be polled cheaply, so its mirror is worth sharing; a refusal just clears the bit.
        const bool shareable = isDynamic && !isCube && arraySlices == 1 && !mipAuto && srcMipLevels == 1 &&
                               !typelessSrgb && ( desc.Usage & D3DUSAGE_RENDERTARGET ) != 0;
        // GenerateMips and D3D9 shared-mirror opens need BIND_RENDER_TARGET; SRV is still needed for sampling.
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                       ( ( mipAuto || shareable ) ? D3D11_BIND_RENDER_TARGET : 0 );
        td.MiscFlags = ( isCube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0 ) |
                       ( mipAuto ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0 ) |
                       ( shareable ? D3D11_RESOURCE_MISC_SHARED : 0 );

        if ( shareable && FAILED( device->CreateTexture2D( &td, nullptr, &entry.tex11 ) ) )
        {
            MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorRefused );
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
            ReleaseCom( entry.srv11 );
            ReleaseCom( entry.tex11 );
            return nullptr;
        }
        if ( typelessSrgb )
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvdSrgb = srvd;
            srvdSrgb.Format = srgbFmt;
            if ( FAILED( device->CreateShaderResourceView( entry.tex11, &srvdSrgb, &entry.srv11Srgb ) ) ||
                 entry.srv11Srgb == nullptr )
            {
                ReleaseCom( entry.srv11Srgb );
                entry.srgbViewUnavailable = true;
                ReportReplayIssue( ReplayIssueSrgbUnsupportedFormat,
                                   "an sRGB mirror view could not be created for a format the device accepted as typeless, so linear sampling is used" );
            }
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
                    MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorRefused );
                    ReportReplayIssue( ReplayIssueSharedMirrorOpen,
                                      "the shared-mirror D3D9 texture could not be opened, so this mirror keeps using the readback upload path" );
                }
                else if ( FAILED( pShared9->GetSurfaceLevel( 0, &entry.shared9Surf ) ) || entry.shared9Surf == nullptr )
                {
                    ReleaseCom( entry.shared9Surf );
                    MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorRefused );
                    ReportReplayIssue( ReplayIssueSharedMirrorLevel,
                                      "the shared-mirror D3D9 level 0 surface could not be obtained, so this mirror keeps using the readback upload path" );
                }
                else
                {
                    MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorOpened );
                }
                ReleaseCom( pShared9 );
            }
            else
            {
                MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorRefused );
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
        entry.isManaged = isManaged;
        entry.srcMipLevels = srcMipLevels;
        entry.desc = desc;
        entry.resType = resType;
        entry.forceOpaque = forceOpaque;
        entry.isCompressed = isCompressed;
        entry.expandMode = expandMode;
        entry.blockBytes = blockBytes;
        entry.metadataValid = true;
        entry.tokenCheckedFrame = 0;

        uint64_t tok = nextTexToken++;
        if ( tok == 0 )
            tok = nextTexToken++;
        if ( SUCCEEDED( pTex9->SetPrivateData( kMtaBridgeTexTokenGuid, &tok, sizeof( tok ), 0 ) ) )
        {
            entry.abaToken = tok;
            entry.hasAbaToken = true;
            entry.tokenCheckedFrame = frameCounter;
        }
    }

    const bool dynamicReadback = isDynamic && !( entry.shared9Surf != nullptr && entry.mipMirror == 1 );
    if ( dynamicReadback )
        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorDynamicReadbackCalls );
    const MtaPerf::ScopedTimer perfDynamicReadback( MtaPerf::TimerMetric::MirrorDynamicReadback,
                                                    perfEnabled && dynamicReadback );
    const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::MirrorUpload, perfEnabled && !dynamicReadback );
    bool anySourceSurfaceFailed = false;
    bool anySystemSurfaceFailed = false;
    bool anyReadbackFailed = false;
    bool anyLockFailed = false;
    bool anyPitchFailed = false;
    bool anyUploadFailed = false;
    bool anyMipFailed = false;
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
                if ( !acquireSourceSurface( tex2d, entry.srcSurf9 ) )
                {
                    anySourceSurfaceFailed = true;
                }
                else if ( !acquireSystemSurface( entry.sysSurf9 ) )
                {
                    anySystemSurfaceFailed = true;
                }
                else if ( FAILED( pDev9->GetRenderTargetData( entry.srcSurf9, entry.sysSurf9 ) ) )
                {
                    anyReadbackFailed = true;
                }
                else
                {
                    // A lock that succeeded stays held until it is released, so the surface is recorded here and
                    // released by the single slice release below whether or not it yielded bits.
                    hrTexLock = entry.sysSurf9->LockRect( &locked, nullptr, D3DLOCK_READONLY );
                    if ( SUCCEEDED( hrTexLock ) )
                    {
                        pLockedSurf = entry.sysSurf9;
                        if ( locked.pBits != nullptr && locked.Pitch > 0 )
                            lockedOk = true;
                        else
                            anyPitchFailed = true;
                    }
                    else
                    {
                        anyLockFailed = true;
                    }
                }
            }
            else
            {
                hrTexLock = tex2d->LockRect( 0, &locked, nullptr, D3DLOCK_READONLY );
                if ( FAILED( hrTexLock ) )
                    hrTexLock = tex2d->LockRect( 0, &locked, nullptr, 0 );
                if ( SUCCEEDED( hrTexLock ) )
                {
                    if ( locked.pBits != nullptr && locked.Pitch > 0 )
                        lockedOk = true;
                    else
                        anyPitchFailed = true;
                }
                else
                {
                    anyLockFailed = true;
                }
            }
        }
        else
        {
            auto* texCube = static_cast<IDirect3DCubeTexture9*>( pTex9 );
            const D3DCUBEMAP_FACES face = static_cast<D3DCUBEMAP_FACES>( slice );
            if ( ( desc.Usage & D3DUSAGE_RENDERTARGET ) != 0 )
            {
                if ( FAILED( texCube->GetCubeMapSurface( face, 0, &pLevelSurf ) ) || pLevelSurf == nullptr )
                {
                    ReleaseCom( pLevelSurf );
                    anySourceSurfaceFailed = true;
                }
                else if ( !acquireSystemSurface( entry.sysSurf9 ) )
                {
                    anySystemSurfaceFailed = true;
                }
                else if ( FAILED( pDev9->GetRenderTargetData( pLevelSurf, entry.sysSurf9 ) ) )
                {
                    anyReadbackFailed = true;
                }
                else
                {
                    // A lock that succeeded stays held until it is released, so the surface is recorded here and
                    // released by the single slice release below whether or not it yielded bits.
                    hrTexLock = entry.sysSurf9->LockRect( &locked, nullptr, D3DLOCK_READONLY );
                    if ( SUCCEEDED( hrTexLock ) )
                    {
                        pLockedSurf = entry.sysSurf9;
                        if ( locked.pBits != nullptr && locked.Pitch > 0 )
                            lockedOk = true;
                        else
                            anyPitchFailed = true;
                    }
                    else
                    {
                        anyLockFailed = true;
                    }
                }
                ReleaseCom( pLevelSurf );
            }
            else
            {
                hrTexLock = texCube->LockRect( face, 0, &locked, nullptr, D3DLOCK_READONLY );
                if ( FAILED( hrTexLock ) )
                    hrTexLock = texCube->LockRect( face, 0, &locked, nullptr, 0 );
                if ( SUCCEEDED( hrTexLock ) )
                {
                    if ( locked.pBits != nullptr && locked.Pitch > 0 )
                        lockedOk = true;
                    else
                        anyPitchFailed = true;
                }
                else
                {
                    anyLockFailed = true;
                }
            }
        }

        if ( lockedOk )
        {
            try
            {
                if ( uploadLockedSlice( slice, locked ) )
                {
                    if ( uploadRemainingMips( slice ) )
                    {
                        if ( isManaged )
                        {
                            if ( isCube )
                            {
                                const uint32_t band = checkAllManagedRows ? 0u : ( frameCounter % kManagedBandsRotating );
                                const uint32_t stride = checkAllManagedRows ? kManagedBandsAll : kManagedBandsRotating;
                                entry.cubeBandHashes[slice][band] = hashManagedBand( static_cast<const unsigned char*>( locked.pBits ),
                                                                                     locked.Pitch, rows, srcRowBytes, band, stride );
                                entry.hasCubeBandHashes = true;
                            }
                            else if ( slice == 0 )
                            {
                                recordManagedHashes( static_cast<const unsigned char*>( locked.pBits ), locked.Pitch );
                            }
                        }
                    }
                    else
                    {
                        anyMipFailed = true;
                    }
                }
                else
                {
                    anyUploadFailed = true;
                }
            }
            catch ( ... )
            {
                if ( isManaged )
                {
                    entry.hasBandHashes = false;
                    entry.hasCubeBandHashes = false;
                }
                if ( lockedOk || SUCCEEDED( hrTexLock ) )
                    unlockSlice();
                throw;
            }
        }
        // A lock that succeeded stays held until it is released, so the release is keyed on the lock result rather
        // than on whether the lock yielded bits.
        if ( lockedOk || SUCCEEDED( hrTexLock ) )
            unlockSlice();
    }

    if ( anySourceSurfaceFailed || anySystemSurfaceFailed || anyReadbackFailed || anyLockFailed || anyPitchFailed ||
         anyUploadFailed || anyMipFailed )
    {
        if ( isManaged )
        {
            entry.hasBandHashes = false;
            entry.hasCubeBandHashes = false;
        }
        if ( anySourceSurfaceFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic texture's source surface could not be obtained, so its replay mirror is unavailable" );
        if ( anySystemSurfaceFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic texture's system-memory readback surface could not be created, so its replay mirror is unavailable" );
        if ( anyReadbackFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic render-target texture could not be read back, so its replay mirror is unavailable" );
        if ( anyLockFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic texture slice could not be locked, so its replay mirror is unavailable" );
        if ( anyPitchFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic texture slice locked with no usable pitch or bits, so its replay mirror is unavailable" );
        if ( anyUploadFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a dynamic texture slice locked with a row pitch too narrow to mirror, so its replay mirror is unavailable" );
        if ( anyMipFailed )
            ReportReplayIssue( ReplayIssueTextureMirror,
                               "a texture mirror mip level could not be locked with a usable row pitch, so its replay mirror is unavailable" );
        return nullptr;
    }
    entry.lastExaminedFrame = frameCounter;
    if ( entry.mipAuto )
        context->GenerateMips( entry.srv11 );
    return publishMirrorResult( entry );
}
