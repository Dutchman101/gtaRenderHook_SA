// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeImpl.h"

namespace
{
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
            // D3D9Ex dual-source factors select the second pixel-shader output; D3D11 spells it SRC1.
            case D3DBLEND_SRCCOLOR2:     return isAlpha ? D3D11_BLEND_SRC1_ALPHA : D3D11_BLEND_SRC1_COLOR;
            case D3DBLEND_INVSRCCOLOR2:  return isAlpha ? D3D11_BLEND_INV_SRC1_ALPHA : D3D11_BLEND_INV_SRC1_COLOR;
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
} // namespace

SFoundStateTransferResult ReadFoundCaptureRenderStates9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found )
{
    SFoundStateTransferResult result;
    if ( pDev9 == nullptr )
        return result;
    MtaPerf::Add( MtaPerf::CounterMetric::FoundRenderGetCalls, static_cast<std::uint64_t>( _countof( kCaptureRenderStates ) ) );
    found.renderReadOk = 0;
    for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
    {
        const HRESULT hr = pDev9->GetRenderState( static_cast<D3DRENDERSTATETYPE>( kCaptureRenderStates[i].dwState ),
                                                  &found.renderState[i] );
        if ( SUCCEEDED( hr ) )
            found.renderReadOk |= ( 1ull << i );
        else
            SFoundStateTransferResult::Note( hr, result.renderRefused, result.renderFirst );
    }
    return result;
}

SFoundStateTransferResult ReadFoundCaptureTextures9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found )
{
    SFoundStateTransferResult result;
    if ( pDev9 == nullptr )
        return result;
    MtaPerf::Add( MtaPerf::CounterMetric::FoundTextureGetCalls, static_cast<std::uint64_t>( kCaptureSamplerSlotCount ) );
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        ReleaseCom( found.texture[s] );
        found.textureReadOk[s] = false;
        IDirect3DBaseTexture9* pTexture = nullptr;
        const HRESULT hr = pDev9->GetTexture( CaptureSamplerSlotStage( s ), &pTexture );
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

SFoundStateTransferResult ReadFoundCaptureState9( IDirect3DDevice9* pDev9, SFoundCaptureState9& found )
{
    SFoundStateTransferResult result;
    if ( pDev9 == nullptr )
        return result;
    MtaPerf::NoteFullSnapshot();
    MtaPerf::Add( MtaPerf::CounterMetric::FoundStageGetCalls, static_cast<std::uint64_t>( _countof( kCaptureStageStates ) ) );
    MtaPerf::Add( MtaPerf::CounterMetric::FoundSamplerGetCalls,
                  static_cast<std::uint64_t>( kCaptureSamplerSlotCount * _countof( kCaptureSamplerStates ) ) );

    result = ReadFoundCaptureRenderStates9( pDev9, found );
    found.stageReadOk = 0;
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
        found.samplerReadOk[s] = 0;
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
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        const DWORD stageNumber = CaptureSamplerSlotStage( s );
        for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
        {
            const HRESULT hr = pDev9->GetSamplerState( stageNumber,
                                                       static_cast<D3DSAMPLERSTATETYPE>( kCaptureSamplerStates[i].dwState ),
                                                       &found.samplerState[s][i] );
            if ( SUCCEEDED( hr ) )
                found.samplerReadOk[s] |= ( 1u << i );
            else
                SFoundStateTransferResult::Note( hr, result.samplerRefused, result.samplerFirst );
        }
    }
    const SFoundStateTransferResult textures = ReadFoundCaptureTextures9( pDev9, found );
    result.textureRefused += textures.textureRefused;
    if ( result.textureFirst == S_OK )
        result.textureFirst = textures.textureFirst;
    return result;
}

void ReleaseFoundCaptureState9( SFoundCaptureState9& found )
{
    found.renderReadOk = 0;
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
        found.samplerReadOk[s] = 0;
    found.stageReadOk = 0;
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        found.textureReadOk[s] = false;
        ReleaseCom( found.texture[s] );
    }
}

// Restores entries whose final state is not provably the found value, keeping the snapshot and its texture refs alive.
SFoundStateTransferResult RestoreFoundCaptureStateDifferences( IDirect3DDevice9* pDev9,
                                                               const SFoundCaptureState9& found,
                                                               const DWORD* rawRender, uint64_t rawRenderOk,
                                                               const DWORD* rawStage, uint32_t rawStageOk,
                                                               const DWORD* rawSampler, const uint32_t* rawSamplerOk,
                                                               uint32_t stageMask, uint32_t textureRestoreMask )
{
    SFoundStateTransferResult result;
    if ( pDev9 == nullptr )
        return result;
    const bool perfEnabled = MtaPerf::IsEnabled();

    for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
    {
        const uint64_t bit = 1ull << i;
        if ( ( found.renderReadOk & bit ) == 0 )
            continue;
        const SStateValue& entry = kCaptureRenderStates[i];
        const bool rawKnown = rawRender != nullptr && ( rawRenderOk & bit ) != 0;
        const bool rawSame = rawKnown && rawRender[i] == found.renderState[i];
        const bool baselineSame = entry.bBaseline && found.renderState[i] == entry.dwValue;
        if ( rawKnown && rawSame && ( baselineSame || !entry.bBaseline ) )
        {
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSkippedSlots );
            continue;
        }
        MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSetCalls );
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreRenderSetCalls );
        const HRESULT hr = pDev9->SetRenderState( static_cast<D3DRENDERSTATETYPE>( entry.dwState ), found.renderState[i] );
        SFoundStateTransferResult::Note( hr, result.renderRefused, result.renderFirst );
    }
    for ( size_t i = 0; i < _countof( kCaptureStageStates ); ++i )
    {
        const uint32_t bit = 1u << i;
        if ( ( found.stageReadOk & bit ) == 0 )
            continue;
        const SStateValue& entry = kCaptureStageStates[i];
        const bool rawKnown = rawStage != nullptr && ( rawStageOk & bit ) != 0;
        const bool rawSame = rawKnown && rawStage[i] == found.stageState[i];
        const bool baselineSame = entry.bBaseline && found.stageState[i] == entry.dwValue;
        if ( rawKnown && rawSame && ( baselineSame || !entry.bBaseline ) )
        {
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSkippedSlots );
            continue;
        }
        MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSetCalls );
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreStageSetCalls );
        const HRESULT hr = pDev9->SetTextureStageState(
            0, static_cast<D3DTEXTURESTAGESTATETYPE>( entry.dwState ), found.stageState[i] );
        SFoundStateTransferResult::Note( hr, result.stageRefused, result.stageFirst );
    }
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        const DWORD stageNumber = CaptureSamplerSlotStage( s );
        for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
        {
            const uint32_t bit = 1u << i;
            if ( ( found.samplerReadOk[s] & bit ) == 0 )
                continue;
            const SStateValue& entry = kCaptureSamplerStates[i];
            const uint32_t rawOk = rawSamplerOk != nullptr ? rawSamplerOk[s] : 0u;
            const bool rawKnown = rawSampler != nullptr && ( rawOk & bit ) != 0;
            const DWORD rawValue = rawKnown ? rawSampler[s * _countof( kCaptureSamplerStates ) + i] : 0;
            const bool rawSame = rawKnown && rawValue == found.samplerState[s][i];
            const bool baselineSame = entry.bBaseline && found.samplerState[s][i] == entry.dwValue;
            if ( rawKnown )
            {
                if ( rawSame && ( baselineSame || !entry.bBaseline ) )
                {
                    MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSkippedSlots );
                    continue;
                }
            }
            else if ( baselineSame && ( stageMask & ( 1u << s ) ) == 0 )
            {
                // The slot is outside the captured range and baseline equals found: the differential restore leaves it alone.
                MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSkippedSlots );
                continue;
            }
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSetCalls );
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSamplerSetCalls );
            const HRESULT hr = pDev9->SetSamplerState(
                stageNumber, static_cast<D3DSAMPLERSTATETYPE>( entry.dwState ), found.samplerState[s][i] );
            SFoundStateTransferResult::Note( hr, result.samplerRefused, result.samplerFirst );
        }
    }
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        if ( found.textureReadOk[s] && ( textureRestoreMask & ( 1u << s ) ) != 0 )
        {
            MtaPerf::Increment( MtaPerf::CounterMetric::RestoreSetCalls );
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::RestoreTextureSetCalls );
            const HRESULT hr = pDev9->SetTexture( CaptureSamplerSlotStage( s ), found.texture[s] );
            SFoundStateTransferResult::Note( hr, result.textureRefused, result.textureFirst );
        }
    }
    return result;
}

SBaselineWriteResult ApplyCleanD3D9CaptureBaseline( IDirect3DDevice9* pDev9, const SFoundCaptureState9* pFound )
{
    SBaselineWriteResult result;
    if ( pDev9 == nullptr )
    {
        result.firstRefused = E_FAIL;
        result.refused = 1;
        return result;
    }
    const bool perfEnabled = MtaPerf::IsEnabled();

    const auto record = [&result]( HRESULT hr )
    {
        MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSetCalls );
        if ( FAILED( hr ) )
        {
            ++result.refused;
            if ( result.firstRefused == S_OK )
                result.firstRefused = hr;
        }
    };

    record( pDev9->SetVertexShader( nullptr ) );
    if ( perfEnabled )
        MtaPerf::Increment( MtaPerf::CounterMetric::BaselineShaderSetCalls );
    record( pDev9->SetPixelShader( nullptr ) );
    if ( perfEnabled )
        MtaPerf::Increment( MtaPerf::CounterMetric::BaselineShaderSetCalls );
    for ( size_t i = 0; i < _countof( kCaptureStageStates ); ++i )
    {
        const SStateValue& entry = kCaptureStageStates[i];
        if ( pFound != nullptr && ( pFound->stageReadOk & ( 1u << i ) ) != 0 && pFound->stageState[i] == entry.dwValue )
        {
            MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSkippedSlots );
            continue;
        }
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::BaselineStageSetCalls );
        record( pDev9->SetTextureStageState( 0, static_cast<D3DTEXTURESTAGESTATETYPE>( entry.dwState ), entry.dwValue ) );
    }
    for ( size_t s = 0; s < kCaptureSamplerSlotCount; ++s )
    {
        const DWORD stageNumber = CaptureSamplerSlotStage( s );
        if ( pFound == nullptr || !pFound->textureReadOk[s] || pFound->texture[s] != nullptr )
        {
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::BaselineTextureSetCalls );
            record( pDev9->SetTexture( stageNumber, nullptr ) );
        }
        else
            MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSkippedSlots );
        for ( size_t i = 0; i < _countof( kCaptureSamplerStates ); ++i )
        {
            const SStateValue& entry = kCaptureSamplerStates[i];
            if ( pFound != nullptr && ( pFound->samplerReadOk[s] & ( 1u << i ) ) != 0
                 && pFound->samplerState[s][i] == entry.dwValue )
            {
                MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSkippedSlots );
                continue;
            }
            if ( perfEnabled )
                MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSamplerSetCalls );
            record( pDev9->SetSamplerState( stageNumber, static_cast<D3DSAMPLERSTATETYPE>( entry.dwState ), entry.dwValue ) );
        }
    }
    for ( size_t i = 0; i < _countof( kCaptureRenderStates ); ++i )
    {
        const SStateValue& entry = kCaptureRenderStates[i];
        if ( !entry.bBaseline )
            continue;
        if ( pFound != nullptr && ( pFound->renderReadOk & ( 1ull << i ) ) != 0 && pFound->renderState[i] == entry.dwValue )
        {
            MtaPerf::Increment( MtaPerf::CounterMetric::BaselineSkippedSlots );
            continue;
        }
        if ( perfEnabled )
            MtaPerf::Increment( MtaPerf::CounterMetric::BaselineRenderSetCalls );
        record( pDev9->SetRenderState( static_cast<D3DRENDERSTATETYPE>( entry.dwState ), entry.dwValue ) );
    }
    return result;
}

void CMtaShaderBridge::Impl::InvalidateFoundState()
{
    if ( cachedFoundStateValid )
    {
        ReleaseFoundCaptureState9( cachedFoundState );
        cachedFoundStateValid = false;
    }
}

void CMtaShaderBridge::Impl::ClearStateFastCaches() noexcept
{
    for ( auto& entry : blendFastCache )
        entry = BlendFastCacheEntry{};
    for ( auto& entry : depthFastCache )
        entry = DepthFastCacheEntry{};
    for ( auto& entry : rasterFastCache )
        entry = RasterFastCacheEntry{};
    for ( auto& entry : samplerFastCache )
        entry = SamplerFastCacheEntry{};
}

ID3D11BlendState* CMtaShaderBridge::Impl::GetBlendState( const BlendStateKey& key )
{
    const size_t fastSlot = static_cast<size_t>( HashBytesFNV1a( &key, sizeof( key ) ) ) & ( kStateFastCacheSlots - 1u );
    BlendFastCacheEntry& fast = blendFastCache[fastSlot];
    if ( fast.valid && fast.key == key )
        return fast.state;
    auto it = blendCache.find( key );
    if ( it != blendCache.end() )
    {
        fast.key = key;
        fast.state = it->second;
        fast.valid = true;
        return it->second;
    }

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
    fast.key = key;
    fast.state = bs;
    fast.valid = true;
    return bs;
}

ID3D11DepthStencilState* CMtaShaderBridge::Impl::GetDepthState( const DepthStateKey& key )
{
    const size_t fastSlot = static_cast<size_t>( HashBytesFNV1a( &key, sizeof( key ) ) ) & ( kStateFastCacheSlots - 1u );
    DepthFastCacheEntry& fast = depthFastCache[fastSlot];
    if ( fast.valid && fast.key == key )
        return fast.state;
    auto it = depthCache.find( key );
    if ( it != depthCache.end() )
    {
        fast.key = key;
        fast.state = it->second;
        fast.valid = true;
        return it->second;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = key.depthEnable ? TRUE : FALSE;
    dsd.DepthWriteMask = key.zWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = MapD3D9DepthFunc( key.depthFunc, key.reversedZ );
    dsd.StencilEnable = key.stencilEnable ? TRUE : FALSE;
    dsd.StencilReadMask = key.stencilReadMask;
    dsd.StencilWriteMask = key.stencilWriteMask;
    // Stencil compares a stencil value, not the depth, so the reversed-Z inversion that MapD3D9DepthFunc applies
    // to D3DRS_ZFUNC must stay off here or every stencil test would run backwards. FrontCounterClockwise is TRUE, so
    // D3D9's explicitly counter-clockwise states map to the D3D11 front face and its remaining states to the back face.
    dsd.FrontFace.StencilFailOp = MapD3D9StencilOp( key.stencilBackFailOp );
    dsd.FrontFace.StencilDepthFailOp = MapD3D9StencilOp( key.stencilBackDepthFailOp );
    dsd.FrontFace.StencilPassOp = MapD3D9StencilOp( key.stencilBackPassOp );
    dsd.FrontFace.StencilFunc = MapD3D9DepthFunc( key.stencilBackFunc, false );
    dsd.BackFace.StencilFailOp = MapD3D9StencilOp( key.stencilFailOp );
    dsd.BackFace.StencilDepthFailOp = MapD3D9StencilOp( key.stencilDepthFailOp );
    dsd.BackFace.StencilPassOp = MapD3D9StencilOp( key.stencilPassOp );
    dsd.BackFace.StencilFunc = MapD3D9DepthFunc( key.stencilFunc, false );
    ID3D11DepthStencilState* dss = nullptr;
    // Binding nullptr here would quietly drop the draw onto DX11's default LESS depth convention, which inverts
    // every comparison against the reversed-Z buffer this renderer keeps, so the caller aborts instead.
    if ( FAILED( device->CreateDepthStencilState( &dsd, &dss ) ) || dss == nullptr )
        return nullptr;
    depthCache[key] = dss;
    fast.key = key;
    fast.state = dss;
    fast.valid = true;
    return dss;
}

ID3D11RasterizerState* CMtaShaderBridge::Impl::GetRasterState( const RasterStateKey& key )
{
    const size_t fastSlot = static_cast<size_t>( HashBytesFNV1a( &key, sizeof( key ) ) ) & ( kStateFastCacheSlots - 1u );
    RasterFastCacheEntry& fast = rasterFastCache[fastSlot];
    if ( fast.valid && fast.key == key )
        return fast.state;
    auto it = rasterCache.find( key );
    if ( it != rasterCache.end() )
    {
        fast.key = key;
        fast.state = it->second;
        fast.valid = true;
        return it->second;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = ( key.fillMode == D3DFILL_WIREFRAME ) ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    // With FrontCounterClockwise TRUE, D3D11 front faces are counter-clockwise and back faces clockwise. D3D9's
    // D3DCULL_CW culls clockwise back faces, so it maps to CULL_BACK; D3DCULL_CCW culls counter-clockwise front faces,
    // so it maps to CULL_FRONT.
    rd.CullMode = ( key.cullMode == D3DCULL_NONE ) ? D3D11_CULL_NONE
                : ( key.cullMode == D3DCULL_CW ) ? D3D11_CULL_BACK
                : D3D11_CULL_FRONT;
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
    fast.key = key;
    fast.state = rs;
    fast.valid = true;
    return rs;
}

ID3D11SamplerState* CMtaShaderBridge::Impl::GetSamplerState( const SamplerStateKey& key )
{
    const size_t fastSlot = static_cast<size_t>( HashBytesFNV1a( &key, sizeof( key ) ) ) & ( kStateFastCacheSlots - 1u );
    SamplerFastCacheEntry& fast = samplerFastCache[fastSlot];
    if ( fast.valid && fast.key == key )
        return fast.state;
    auto it = samplerCache.find( key );
    if ( it != samplerCache.end() )
    {
        fast.key = key;
        fast.state = it->second;
        fast.valid = true;
        return it->second;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = MapD3D9Filter( key.minFilter, key.magFilter, key.mipFilter );
    sd.AddressU = MapD3D9Address( key.addrU );
    sd.AddressV = MapD3D9Address( key.addrV );
    sd.AddressW = MapD3D9Address( key.addrW );
    sd.MaxAnisotropy = (std::max)( 1u, (std::min)( 16u, static_cast<UINT>( key.maxAniso ) ) );
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MipLODBias = key.mipMapLodBias;
    // D3DTEXF_NONE disables mip levels; D3D11 has no such filter mode, so clamp sampling to level 0. Keeping MinLOD
    // at level 0 too avoids producing a sampler with MinLOD above MaxLOD when content also set MAXMIPLEVEL.
    if ( key.mipFilter == D3DTEXF_NONE )
    {
        sd.MinLOD = 0.0f;
        sd.MaxLOD = 0.0f;
    }
    else
    {
        sd.MinLOD = static_cast<float>( key.maxMipLevel );
        sd.MaxLOD = D3D11_FLOAT32_MAX;
    }
    sd.BorderColor[0] = ( ( key.borderColor >> 16 ) & 0xFF ) / 255.0f;
    sd.BorderColor[1] = ( ( key.borderColor >> 8 ) & 0xFF ) / 255.0f;
    sd.BorderColor[2] = ( key.borderColor & 0xFF ) / 255.0f;
    sd.BorderColor[3] = ( ( key.borderColor >> 24 ) & 0xFF ) / 255.0f;
    ID3D11SamplerState* ss = nullptr;
    if ( FAILED( device->CreateSamplerState( &sd, &ss ) ) || ss == nullptr )
        return nullptr;
    samplerCache[key] = ss;
    fast.key = key;
    fast.state = ss;
    fast.valid = true;
    return ss;
}
