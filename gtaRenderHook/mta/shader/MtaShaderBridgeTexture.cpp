// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"
#include "../MtaPixelPack.h"

bool CMtaShaderBridge::Impl::MapD3D9TexFormat( D3DFORMAT fmt9, DXGI_FORMAT& fmt11Out, bool& forceOpaqueAlpha, bool& isCompressed, bool& expandLuminance, uint32_t& blockBytes )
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

ID3D11ShaderResourceView* CMtaShaderBridge::Impl::MirrorD3D9Texture( IDirect3DBaseTexture9* pTex9, IDirect3DDevice9* pDev9 )
{
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfMirrorTotal( MtaPerf::TimerMetric::MirrorTotal, perfEnabled );
    if ( pTex9 == nullptr || pDev9 == nullptr || device == nullptr || context == nullptr )
        return nullptr;

    // Validate object and full vtable span through UnlockRect before any virtual call; also covers the derived calls.
    if ( !IsReadableMem( reinterpret_cast<uintptr_t>( pTex9 ), sizeof( void* ),
                         MtaPerf::ReadabilitySite::Mirror ) )
        return nullptr;
    {
        void** const vt = *reinterpret_cast<void***>( pTex9 );
        if ( !IsReadableMem( reinterpret_cast<uintptr_t>( vt ), ( kTexture9SlotUnlockRect + 1 ) * sizeof( void* ),
                             MtaPerf::ReadabilitySite::Mirror ) )
            return nullptr;
    }

    // Checked before the per-texture descriptor work: a texture bound by many draws derives 1 descriptor, not 1 per bind.
    MtaPerf::ScopedTimer perfFastHit( MtaPerf::TimerMetric::MirrorFastHit, perfEnabled );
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
                MtaPerf::Increment( MtaPerf::CounterMetric::MirrorFastHits );
                fast.srv11->AddRef();
                return fast.srv11;
            }
        }
    }
    perfFastHit.Cancel();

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
    if ( texCache.size() > kMaxMirroredTextures )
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

            // Every branch below reads srcRowBytes per row, so the pitch check runs before any of them.
            if ( static_cast<UINT>( locked.Pitch ) < srcRowBytes )
            {
                uploadPtr = nullptr;
            }
            else if ( forceOpaque && !isCompressed && blockBytes == 4 )
            {
                scratch.resize( static_cast<size_t>( rows ) * rowBytes );
                for ( UINT y = 0; y < rows; ++y )
                {
                    const unsigned char* s = uploadPtr + static_cast<size_t>( y ) * locked.Pitch;
                    unsigned char* d = scratch.data() + static_cast<size_t>( y ) * rowBytes;
                    MtaPixelPack::ForceOpaqueAlphaRow( s, d, desc.Width );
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
            const MtaPerf::ScopedTimer perfDynamicShared( MtaPerf::TimerMetric::MirrorDynamicShared, perfEnabled );
            MtaPerf::Increment( MtaPerf::CounterMetric::MirrorDynamicSharedCalls );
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
            const MtaPerf::ScopedTimer perfManaged( MtaPerf::TimerMetric::MirrorManaged, perfEnabled );
            MtaPerf::ScopedTimer perfManagedHash( MtaPerf::TimerMetric::MirrorManagedHash, perfEnabled );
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
                    MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashHits );
                    tex2d->UnlockRect( 0 );
                    entry.lastExaminedFrame = frameCounter;
                    entry.srv11->AddRef();
                    return entry.srv11;
                }
                perfManagedHash.End();
                const MtaPerf::ScopedTimer perfManagedUpload( MtaPerf::TimerMetric::MirrorManagedUpload, perfEnabled );
                MtaPerf::Increment( MtaPerf::CounterMetric::MirrorManagedHashMisses );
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
        const MtaPerf::ScopedTimer perfMirrorCreate( MtaPerf::TimerMetric::MirrorCreate, perfEnabled );
        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorCreateCalls );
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
                    MtaPerf::IncrementRoute( MtaPerf::RouteCounter::SharedMirrorRefused );
                    ReportReplayIssue( ReplayIssueSharedMirrorOpen,
                                      "the shared-mirror D3D9 texture could not be opened, so this mirror keeps using the readback upload path" );
                }
                else if ( FAILED( pShared9->GetSurfaceLevel( 0, &entry.shared9Surf ) ) || entry.shared9Surf == nullptr )
                {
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

    const bool dynamicReadback = isDynamic && !( entry.shared9Surf != nullptr && entry.mipMirror == 1 );
    if ( dynamicReadback )
        MtaPerf::Increment( MtaPerf::CounterMetric::MirrorDynamicReadbackCalls );
    const MtaPerf::ScopedTimer perfDynamicReadback( MtaPerf::TimerMetric::MirrorDynamicReadback,
                                                    perfEnabled && dynamicReadback );
    const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::MirrorUpload, perfEnabled && !dynamicReadback );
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
