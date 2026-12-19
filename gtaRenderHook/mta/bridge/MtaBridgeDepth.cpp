// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

namespace
{
    const char* const g_szDepthConvertHLSL = R"(
Texture2D<float> txRevDepth : register(t0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VS(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}
float PS_R32F(VSOut i) : SV_Target
{
    float revZ = txRevDepth.Load(int3(int2(i.pos.xy), 0));
    return saturate(1.0f - revZ);
}
float4 PS_RGBA8(VSOut i) : SV_Target
{
    float revZ = txRevDepth.Load(int3(int2(i.pos.xy), 0));
    float depth = saturate(1.0f - revZ);
    float rScaled = depth * 255.0f;
    float r = floor(rScaled);
    float gScaled = (rScaled - r) * 255.0f;
    float g = floor(gScaled);
    float b = clamp(floor((gScaled - g) * 255.0f + 0.5f), 0.0f, 255.0f);
    return float4(r / 255.0f, g / 255.0f, b / 255.0f, 1.0f);
}
)";

    const char* const g_szD3D9DepthR32FPS = R"(
sampler2D sDepth : register(s0);
void PS(float2 uv : TEXCOORD0, out float4 color : COLOR0, out float depth : DEPTH)
{
    color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    depth = saturate(tex2D(sDepth, uv).r);
}
)";

    const char* const g_szD3D9DepthRGBA8PS = R"(
sampler2D sDepth : register(s0);
void PS(float2 uv : TEXCOORD0, out float4 color : COLOR0, out float depth : DEPTH)
{
    float3 c = tex2D(sDepth, uv).rgb;
    color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    depth = saturate(dot(c, float3(1.0f, 1.0f / 255.0f, 1.0f / 65025.0f)));
}
)";

} // namespace

bool CMtaBridge::EnsureFullscreenPipeline11()
{
    if ( m_pDevice == nullptr )
        return false;

    if ( m_pFullscreenVS11 == nullptr )
    {
        CComPtr<ID3DBlob> vsBlob;
        CComPtr<ID3DBlob> errBlob;
        if ( FAILED( D3DCompile( g_szDepthConvertHLSL, std::strlen( g_szDepthConvertHLSL ), "MtaDepthVS", nullptr, nullptr,
                                 "VS", "vs_4_0", 0, 0, &vsBlob, &errBlob ) ) || !vsBlob )
            return false;
        if ( FAILED( m_pDevice->CreateVertexShader( vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_pFullscreenVS11 ) ) ||
             m_pFullscreenVS11 == nullptr )
        {
            ReleaseInterface( m_pFullscreenVS11 );
            return false;
        }
    }

    if ( m_pPointSampler11 == nullptr )
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if ( FAILED( m_pDevice->CreateSamplerState( &sd, &m_pPointSampler11 ) ) || m_pPointSampler11 == nullptr )
        {
            ReleaseInterface( m_pPointSampler11 );
            return false;
        }
    }

    if ( m_pOpaqueBlend11 == nullptr )
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if ( FAILED( m_pDevice->CreateBlendState( &bd, &m_pOpaqueBlend11 ) ) || m_pOpaqueBlend11 == nullptr )
        {
            ReleaseInterface( m_pOpaqueBlend11 );
            return false;
        }
    }

    if ( m_pNoDepthState11 == nullptr )
    {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if ( FAILED( m_pDevice->CreateDepthStencilState( &dsd, &m_pNoDepthState11 ) ) || m_pNoDepthState11 == nullptr )
        {
            ReleaseInterface( m_pNoDepthState11 );
            return false;
        }
    }

    if ( m_pNoCullState11 == nullptr )
    {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        if ( FAILED( m_pDevice->CreateRasterizerState( &rd, &m_pNoCullState11 ) ) || m_pNoCullState11 == nullptr )
        {
            ReleaseInterface( m_pNoCullState11 );
            return false;
        }
    }

    return true;
}

bool CMtaBridge::CreateDepthUploadTargets()
{
    if ( m_uiSourceWidth == 0 || m_uiSourceHeight == 0 || m_pDevice == nullptr || m_pDevice9 == nullptr ||
         m_pD3D9 == nullptr )
        return false;

    if ( !EnsureFullscreenPipeline11() )
        return false;

    const bool useR32F = SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                 0, D3DRTYPE_TEXTURE, D3DFMT_R32F ) );
    // The scalar R32F target is the replay contract on both routes. Non-R32F devices additionally encode standard-Z
    // into a separate B8G8R8A8 target matching D3D9 A8R8G8B8 memory order for the D3D9 depth upload.
    const DXGI_FORMAT rtFmt = DXGI_FORMAT_R32_FLOAT;
    const D3DFORMAT d3d9Fmt = useR32F ? D3DFMT_R32F : D3DFMT_A8R8G8B8;
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthFormatR32F, useR32F );

    if ( m_pDepthConvertPS11 == nullptr || m_DepthUploadFormat9 != d3d9Fmt ||
         ( !useR32F && m_pDepthRgbaEncodePS11 == nullptr ) )
    {
        ReleaseInterface( m_pDepthConvertPS11 );
        ReleaseInterface( m_pDepthRgbaEncodePS11 );
        ReleaseInterface( m_pDepthUploadPS9 );
        ReleaseInterface( m_pDepthUploadSys9 );
        ReleaseInterface( m_pDepthUploadTex9 );
        ReleaseInterface( m_pDepthStaging11 );
        ReleaseInterface( m_pDepthConvertSRV11 );
        ReleaseInterface( m_pDepthConvertRTV11 );
        ReleaseInterface( m_pDepthConvertRT11 );
        ReleaseInterface( m_pDepthRgbaRTV11 );
        ReleaseInterface( m_pDepthRgbaRT11 );
        m_DepthUploadFormat9 = D3DFMT_UNKNOWN;
        m_bDepthUploadDynamic = false;
        m_bDepthShared11 = false;
        MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
        MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
        CComPtr<ID3DBlob> ps11Blob;
        if ( FAILED( D3DCompile( g_szDepthConvertHLSL, std::strlen( g_szDepthConvertHLSL ), "MtaDepthPS11", nullptr, nullptr,
                                 "PS_R32F", "ps_4_0", 0, 0, &ps11Blob, nullptr ) ) || !ps11Blob )
            return false;
        if ( FAILED( m_pDevice->CreatePixelShader( ps11Blob->GetBufferPointer(), ps11Blob->GetBufferSize(), nullptr, &m_pDepthConvertPS11 ) ) ||
             m_pDepthConvertPS11 == nullptr )
        {
            ReleaseInterface( m_pDepthConvertPS11 );
            return false;
        }
        if ( !useR32F )
        {
            CComPtr<ID3DBlob> rgbaBlob;
            if ( FAILED( D3DCompile( g_szDepthConvertHLSL, std::strlen( g_szDepthConvertHLSL ), "MtaDepthRgbaPS11", nullptr, nullptr,
                                     "PS_RGBA8", "ps_4_0", 0, 0, &rgbaBlob, nullptr ) ) || !rgbaBlob )
                return false;
            if ( FAILED( m_pDevice->CreatePixelShader( rgbaBlob->GetBufferPointer(), rgbaBlob->GetBufferSize(), nullptr,
                                                       &m_pDepthRgbaEncodePS11 ) ) || m_pDepthRgbaEncodePS11 == nullptr )
            {
                ReleaseInterface( m_pDepthRgbaEncodePS11 );
                return false;
            }
        }

        const char* ps9Src = useR32F ? g_szD3D9DepthR32FPS : g_szD3D9DepthRGBA8PS;
        CComPtr<ID3DBlob> ps9Blob;
        if ( FAILED( D3DCompile( ps9Src, std::strlen( ps9Src ), "MtaDepthPS9", nullptr, nullptr,
                                 "PS", "ps_2_0", 0, 0, &ps9Blob, nullptr ) ) || !ps9Blob )
            return false;
        if ( FAILED( m_pDevice9->CreatePixelShader( static_cast<const DWORD*>( ps9Blob->GetBufferPointer() ), &m_pDepthUploadPS9 ) ) ||
             m_pDepthUploadPS9 == nullptr )
        {
            ReleaseInterface( m_pDepthUploadPS9 );
            return false;
        }

        m_DepthUploadFormat9 = d3d9Fmt;
    }

    if ( m_pDepthConvertRT11 != nullptr )
    {
        D3D11_TEXTURE2D_DESC existing{};
        m_pDepthConvertRT11->GetDesc( &existing );
        if ( existing.Width != m_uiSourceWidth || existing.Height != m_uiSourceHeight || existing.Format != rtFmt )
        {
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            ReleaseInterface( m_pDepthRgbaRTV11 );
            ReleaseInterface( m_pDepthRgbaRT11 );
            ReleaseInterface( m_pDepthStaging11 );
            ReleaseInterface( m_pDepthUploadSys9 );
            ReleaseInterface( m_pDepthUploadTex9 );
            m_bDepthUploadDynamic = false;
            m_bDepthShared11 = false;
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
        }
    }
    if ( useR32F )
    {
        ReleaseInterface( m_pDepthRgbaRTV11 );
        ReleaseInterface( m_pDepthRgbaRT11 );
    }
    else if ( m_pDepthRgbaRT11 != nullptr )
    {
        D3D11_TEXTURE2D_DESC rgbaExisting{};
        m_pDepthRgbaRT11->GetDesc( &rgbaExisting );
        if ( rgbaExisting.Width != m_uiSourceWidth || rgbaExisting.Height != m_uiSourceHeight ||
             rgbaExisting.Format != DXGI_FORMAT_B8G8R8A8_UNORM || m_pDepthRgbaRTV11 == nullptr )
        {
            ReleaseInterface( m_pDepthRgbaRTV11 );
            ReleaseInterface( m_pDepthRgbaRT11 );
        }
    }

    if ( m_pDepthConvertRT11 == nullptr )
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = m_uiSourceWidth;
        td.Height = m_uiSourceHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = rtFmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        // Only the D3D9 R32F format can open this scalar target, so the share flag is requested on that route alone.
        td.MiscFlags = useR32F ? D3D11_RESOURCE_MISC_SHARED : 0;
        bool bShareable = false;
        bool bTargetCreated = false;
        if ( useR32F )
        {
            bShareable = SUCCEEDED( m_pDevice->CreateTexture2D( &td, nullptr, &m_pDepthConvertRT11 ) ) &&
                         m_pDepthConvertRT11 != nullptr;
            bTargetCreated = bShareable;
            if ( !bTargetCreated )
            {
                ReleaseInterface( m_pDepthConvertRT11 );
                td.MiscFlags = 0;
            }
        }
        if ( !bTargetCreated )
        {
            bTargetCreated = SUCCEEDED( m_pDevice->CreateTexture2D( &td, nullptr, &m_pDepthConvertRT11 ) ) &&
                             m_pDepthConvertRT11 != nullptr;
            bShareable = false;
        }
        m_bDepthShared11 = bShareable;
        MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, m_bDepthShared11 );
        const bool bTargetsBuilt =
            bTargetCreated &&
            SUCCEEDED( m_pDevice->CreateRenderTargetView( m_pDepthConvertRT11, nullptr, &m_pDepthConvertRTV11 ) ) &&
            SUCCEEDED( m_pDevice->CreateShaderResourceView( m_pDepthConvertRT11, nullptr, &m_pDepthConvertSRV11 ) );
        if ( !bTargetsBuilt )
        {
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            m_bDepthShared11 = false;
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
            return false;
        }
    }

    if ( !useR32F && m_pDepthRgbaRT11 == nullptr )
    {
        D3D11_TEXTURE2D_DESC rgba{};
        rgba.Width = m_uiSourceWidth;
        rgba.Height = m_uiSourceHeight;
        rgba.MipLevels = 1;
        rgba.ArraySize = 1;
        rgba.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rgba.SampleDesc.Count = 1;
        rgba.Usage = D3D11_USAGE_DEFAULT;
        rgba.BindFlags = D3D11_BIND_RENDER_TARGET;
        if ( FAILED( m_pDevice->CreateTexture2D( &rgba, nullptr, &m_pDepthRgbaRT11 ) ) || m_pDepthRgbaRT11 == nullptr ||
             FAILED( m_pDevice->CreateRenderTargetView( m_pDepthRgbaRT11, nullptr, &m_pDepthRgbaRTV11 ) ) ||
             m_pDepthRgbaRTV11 == nullptr )
        {
            ReleaseInterface( m_pDepthRgbaRTV11 );
            ReleaseInterface( m_pDepthRgbaRT11 );
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            m_bDepthShared11 = false;
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
            return false;
        }
    }

    if ( m_pDepthUploadTex9 == nullptr )
    {
        ReleaseInterface( m_pDepthUploadSys9 );
        // Read the shared flag from the target each time; the member flag can be cleared while the target still has it.
        D3D11_TEXTURE2D_DESC depthRtDesc{};
        if ( m_pDepthConvertRT11 != nullptr )
            m_pDepthConvertRT11->GetDesc( &depthRtDesc );
        // Name the step that refused so the readback log distinguishes a non-shared target from a share-handle failure.
        const char* pShareStepRefused = nullptr;
        if ( ( depthRtDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED ) != 0 )
        {
            IDXGIResource* pShareRes = nullptr;
            HANDLE hShare = nullptr;
            const HRESULT hrShareRes = m_pDepthConvertRT11->QueryInterface( __uuidof( IDXGIResource ),
                                                                            reinterpret_cast<void**>( &pShareRes ) );
            if ( FAILED( hrShareRes ) || pShareRes == nullptr )
            {
                pShareStepRefused = "the shared depth target did not answer for its share handle";
            }
            else
            {
                const HRESULT hrSharedHandle = pShareRes->GetSharedHandle( &hShare );
                if ( FAILED( hrSharedHandle ) || hShare == nullptr )
                {
                    pShareStepRefused = "the shared depth target returned no share handle";
                }
                else
                {
                    // Handle stays owned by the target; only the opened texture is released.
                    if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, d3d9Fmt, D3DPOOL_DEFAULT,
                                                            &m_pDepthUploadTex9, &hShare ) ) )
                    {
                        ReleaseInterface( m_pDepthUploadTex9 );
                        pShareStepRefused = "the D3D9 side could not open the share handle";
                    }
                }
            }
            ReleaseInterface( pShareRes );
            m_bDepthShared11 = m_pDepthUploadTex9 != nullptr;
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, m_bDepthShared11 );
            if ( m_bDepthShared11 )
            {
                MtaPerf::IncrementRoute( MtaPerf::RouteCounter::DepthSharedTargetsOpened );
                m_bDepthUploadDynamic = false;
                MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
                m_DepthUploadFormat9 = d3d9Fmt;
                // Drop the staging copy when switching to the shared route so it doesnt stay allocated.
                ReleaseInterface( m_pDepthStaging11 );
                ReleaseInterface( m_pDepthUploadSys9 );
                MtaDebugRecord( "MTA bridge: the D3D9 depth copy reads the shared surface directly, so no staging "
                                       "readback runs" );
                return true;
            }
        }

        // Every byte is overwritten under the lock, so a dynamic target can discard; without dynamic support, a
        // default-pool receiver is updated from a system-memory texture with UpdateTexture, keeping D3D9Ex valid.
        const bool bDynamicCarried = m_pD3D9 != nullptr &&
                                     SUCCEEDED( m_pD3D9->CheckDeviceFormat( D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                           D3DUSAGE_DYNAMIC, D3DRTYPE_TEXTURE, d3d9Fmt ) );
        bool bDynamic = false;
        if ( bDynamicCarried )
        {
            bDynamic = SUCCEEDED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, D3DUSAGE_DYNAMIC, d3d9Fmt,
                                                             D3DPOOL_DEFAULT, &m_pDepthUploadTex9, nullptr ) ) &&
                       m_pDepthUploadTex9 != nullptr;
            if ( !bDynamic )
                ReleaseInterface( m_pDepthUploadTex9 );
        }
        if ( !bDynamic )
        {
            if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, d3d9Fmt, D3DPOOL_DEFAULT,
                                                    &m_pDepthUploadTex9, nullptr ) ) || m_pDepthUploadTex9 == nullptr )
            {
                ReleaseInterface( m_pDepthUploadTex9 );
                return false;
            }
            if ( FAILED( m_pDevice9->CreateTexture( m_uiSourceWidth, m_uiSourceHeight, 1, 0, d3d9Fmt, D3DPOOL_SYSTEMMEM,
                                                    &m_pDepthUploadSys9, nullptr ) ) || m_pDepthUploadSys9 == nullptr )
            {
                ReleaseInterface( m_pDepthUploadSys9 );
                ReleaseInterface( m_pDepthUploadTex9 );
                return false;
            }
        }
        m_bDepthUploadDynamic = bDynamic;
        MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, m_bDepthUploadDynamic );
        m_DepthUploadFormat9 = d3d9Fmt;
        // Name the step that stopped the shared route; non-shared targets keep the default wording.
        char routeLine[256];
        snprintf( routeLine, sizeof( routeLine ),
                  "MTA bridge: %s, so every frame that wants a D3D9 depth copy pays a staging readback under a %s lock",
                  pShareStepRefused != nullptr ? pShareStepRefused : "no shared depth surface",
                  m_bDepthUploadDynamic ? "dynamic" : "default-pool UpdateTexture" );
        MtaDebugRecord( routeLine );
    }

    // Route is known: the shared path drops any old staging copy and returns. The readback path needs that copy, and a
    // build failure releases the group so the next call can retry.
    if ( m_bDepthShared11 )
    {
        ReleaseInterface( m_pDepthStaging11 );
        return true;
    }

    if ( m_pDepthStaging11 == nullptr )
    {
        D3D11_TEXTURE2D_DESC staging{};
        staging.Width = m_uiSourceWidth;
        staging.Height = m_uiSourceHeight;
        staging.MipLevels = 1;
        staging.ArraySize = 1;
        staging.Format = useR32F ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        staging.SampleDesc.Count = 1;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if ( FAILED( m_pDevice->CreateTexture2D( &staging, nullptr, &m_pDepthStaging11 ) ) || m_pDepthStaging11 == nullptr )
        {
            ReleaseInterface( m_pDepthStaging11 );
            ReleaseInterface( m_pDepthUploadSys9 );
            ReleaseInterface( m_pDepthUploadTex9 );
            ReleaseInterface( m_pDepthConvertSRV11 );
            ReleaseInterface( m_pDepthConvertRTV11 );
            ReleaseInterface( m_pDepthConvertRT11 );
            ReleaseInterface( m_pDepthRgbaRTV11 );
            ReleaseInterface( m_pDepthRgbaRT11 );
            m_bDepthUploadDynamic = false;
            m_bDepthShared11 = false;
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, false );
            MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, false );
            return false;
        }
    }

    return true;
}

bool CMtaBridge::ConvertStdZDepthToRT11( RwRaster* pDepthBuffer )
{
    const MtaPerf::ScopedTimer perfDepthConvert( MtaPerf::TimerMetric::DepthConvertTotal );
    if ( pDepthBuffer == nullptr || m_pContext == nullptr || m_pDevice9 == nullptr )
        return false;

    CD3D1XBaseTexture* baseTex = GetD3D1XRaster( pDepthBuffer )->resourse;
    auto* srvViewable = dynamic_cast<ID3D1XShaderViewable*>( baseTex );
    ID3D11ShaderResourceView* revDepthSRV = srvViewable ? srvViewable->GetShaderResourceView() : nullptr;
    if ( revDepthSRV == nullptr )
        return false;

    if ( !CreateDepthUploadTargets() )
        return false;
    const bool needsRgbaEncode = m_pDepthRgbaRT11 != nullptr;
    if ( needsRgbaEncode && ( m_pDepthRgbaRTV11 == nullptr || m_pDepthRgbaEncodePS11 == nullptr ) )
        return false;

    // Save DX11 pipeline bindings and unbind DSV to avoid read-while-write hazard on depth SRV.
    ID3D11RenderTargetView* prevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDSV = nullptr;
    m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, &prevDSV );

    UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT prevVPs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    m_pContext->RSGetViewports( &numVP, prevVPs );

    ID3D11VertexShader* prevVS = nullptr;
    ID3D11PixelShader* prevPS = nullptr;
    ID3D11HullShader* prevHullShader = nullptr;
    ID3D11DomainShader* prevDomainShader = nullptr;
    ID3D11GeometryShader* prevGeometryShader = nullptr;
    ID3D11ShaderResourceView* prevPS0 = nullptr;
    ID3D11SamplerState* prevSamp0 = nullptr;
    ID3D11BlendState* prevBS = nullptr;
    FLOAT prevBlendFactor[4]{};
    UINT prevSampleMask = 0xFFFFFFFF;
    ID3D11DepthStencilState* prevDSS = nullptr;
    UINT prevStencilRef = 0;
    ID3D11RasterizerState* prevRS = nullptr;
    ID3D11InputLayout* prevIL = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

    m_pContext->VSGetShader( &prevVS, nullptr, nullptr );
    m_pContext->PSGetShader( &prevPS, nullptr, nullptr );
    m_pContext->HSGetShader( &prevHullShader, nullptr, nullptr );
    m_pContext->DSGetShader( &prevDomainShader, nullptr, nullptr );
    m_pContext->GSGetShader( &prevGeometryShader, nullptr, nullptr );
    m_pContext->PSGetShaderResources( 0, 1, &prevPS0 );
    m_pContext->PSGetSamplers( 0, 1, &prevSamp0 );
    m_pContext->OMGetBlendState( &prevBS, prevBlendFactor, &prevSampleMask );
    m_pContext->OMGetDepthStencilState( &prevDSS, &prevStencilRef );
    m_pContext->RSGetState( &prevRS );
    m_pContext->IAGetInputLayout( &prevIL );
    m_pContext->IAGetPrimitiveTopology( &prevTopo );

    ID3D11ShaderResourceView* nullSRV = nullptr;
    m_pContext->OMSetRenderTargets( 1, &m_pDepthConvertRTV11, nullptr );

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>( m_uiSourceWidth );
    vp.Height = static_cast<float>( m_uiSourceHeight );
    vp.MaxDepth = 1.0f;
    m_pContext->RSSetViewports( 1, &vp );
    m_pContext->IASetInputLayout( nullptr );
    m_pContext->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    m_pContext->HSSetShader( nullptr, nullptr, 0 );
    m_pContext->DSSetShader( nullptr, nullptr, 0 );
    m_pContext->GSSetShader( nullptr, nullptr, 0 );
    m_pContext->VSSetShader( m_pFullscreenVS11, nullptr, 0 );
    m_pContext->PSSetShader( m_pDepthConvertPS11, nullptr, 0 );
    m_pContext->PSSetShaderResources( 0, 1, &revDepthSRV );
    m_pContext->PSSetSamplers( 0, 1, &m_pPointSampler11 );
    const float blendZero[4] = { 0, 0, 0, 0 };
    m_pContext->OMSetBlendState( m_pOpaqueBlend11, blendZero, 0xFFFFFFFF );
    m_pContext->OMSetDepthStencilState( m_pNoDepthState11, 0 );
    m_pContext->RSSetState( m_pNoCullState11 );
    m_pContext->Draw( 3, 0 );

    // The D3D9 upload route needs base-255 encoded depth; it reads the same reversed-Z source into its own target,
    // while the scalar R32F target above remains the replay SRV on every device.
    if ( needsRgbaEncode )
    {
        m_pContext->OMSetRenderTargets( 1, &m_pDepthRgbaRTV11, nullptr );
        m_pContext->PSSetShader( m_pDepthRgbaEncodePS11, nullptr, 0 );
        m_pContext->Draw( 3, 0 );
    }

    m_pContext->PSSetShaderResources( 0, 1, &nullSRV );
    m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRTVs, prevDSV );
    // Zero is a legitimate count here and it is a restore, not a no-op: a pipeline with no viewport set had none, and
    // leaving this conversion's single full-target viewport in force would hand the next pass a viewport it never set.
    // The pipeline then holds no viewport at all, which draws nothing until something sets one, so the cached viewport
    // is dropped in that case and the next pass re-issues its own rather than inheriting the emptiness.
    if ( numVP == 0u && g_pStateMgr != nullptr )
        g_pStateMgr->InvalidateStateCache();
    m_pContext->RSSetViewports( numVP, prevVPs );
    m_pContext->VSSetShader( prevVS, nullptr, 0 );
    m_pContext->PSSetShader( prevPS, nullptr, 0 );
    m_pContext->HSSetShader( prevHullShader, nullptr, 0 );
    m_pContext->DSSetShader( prevDomainShader, nullptr, 0 );
    m_pContext->GSSetShader( prevGeometryShader, nullptr, 0 );
    m_pContext->PSSetShaderResources( 0, 1, &prevPS0 );
    m_pContext->PSSetSamplers( 0, 1, &prevSamp0 );
    m_pContext->OMSetBlendState( prevBS, prevBlendFactor, prevSampleMask );
    m_pContext->OMSetDepthStencilState( prevDSS, prevStencilRef );
    m_pContext->RSSetState( prevRS );
    m_pContext->IASetInputLayout( prevIL );
    m_pContext->IASetPrimitiveTopology( prevTopo );

    for ( auto*& rtv : prevRTVs ) ReleaseInterface( rtv );
    ReleaseInterface( prevDSV );
    ReleaseInterface( prevVS );
    ReleaseInterface( prevPS );
    ReleaseInterface( prevHullShader );
    ReleaseInterface( prevDomainShader );
    ReleaseInterface( prevGeometryShader );
    ReleaseInterface( prevPS0 );
    ReleaseInterface( prevSamp0 );
    ReleaseInterface( prevBS );
    ReleaseInterface( prevDSS );
    ReleaseInterface( prevRS );
    ReleaseInterface( prevIL );

    return true;
}

// The readback half of the depth path. It costs a staging copy plus a map and a lock, so it runs only for a D3D9 target
// that is going to receive the result; the shader side reads the scalar m_pDepthConvertSRV11 straight off the GPU.
bool CMtaBridge::UploadStdZDepthToD3D9Texture()
{
    const MtaPerf::ScopedTimer perfStdZUpload( MtaPerf::TimerMetric::DepthStdZUploadTotal );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthShared, m_bDepthShared11 );
    MtaPerf::SetFlag( MtaPerf::RouteFlag::DepthUploadDynamic, m_bDepthUploadDynamic );
    if ( m_pContext == nullptr || m_pDepthConvertRT11 == nullptr || m_pDepthUploadTex9 == nullptr )
        return false;

    // Shared path samples the surface directly after Flush, since conversion is only queued on D3D11; readback uses Map.
    if ( m_bDepthShared11 )
    {
        MtaPerf::Increment( MtaPerf::CounterMetric::DepthSharedFlushes );
        m_pContext->Flush();
        return true;
    }

    if ( m_pDepthStaging11 == nullptr )
        return false;

    ID3D11Texture2D* pUploadSource = ( m_pDepthRgbaRT11 != nullptr ) ? m_pDepthRgbaRT11 : m_pDepthConvertRT11;
    if ( pUploadSource == nullptr )
        return false;
    m_pContext->CopyResource( m_pDepthStaging11, pUploadSource );
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = m_pContext->Map( m_pDepthStaging11, 0, D3D11_MAP_READ, 0, &mapped );
    // A map that succeeded stays held until it is released, so a map that returned no data pointer is released before
    // leaving rather than holding the staging texture against every later map on it.
    if ( FAILED( hrMap ) || mapped.pData == nullptr )
    {
        if ( SUCCEEDED( hrMap ) )
            m_pContext->Unmap( m_pDepthStaging11, 0 );
        return false;
    }

    IDirect3DTexture9* const pUploadDst = ( m_pDepthUploadSys9 != nullptr ) ? m_pDepthUploadSys9 : m_pDepthUploadTex9;
    D3DLOCKED_RECT locked9{};
    bool ok = false;
    const bool bLocked9 = SUCCEEDED( pUploadDst->LockRect( 0, &locked9, nullptr,
                                                          ( pUploadDst == m_pDepthUploadTex9 && m_bDepthUploadDynamic )
                                                              ? D3DLOCK_DISCARD : 0 ) );
    if ( bLocked9 && locked9.pBits != nullptr )
    {
        const size_t rowBytes = static_cast<size_t>( m_uiSourceWidth ) * 4u;
        if ( locked9.Pitch > 0 && rowBytes <= static_cast<size_t>( locked9.Pitch ) && rowBytes <= static_cast<size_t>( mapped.RowPitch ) )
        {
            const unsigned char* src = static_cast<const unsigned char*>( mapped.pData );
            unsigned char* dst = static_cast<unsigned char*>( locked9.pBits );
            for ( unsigned int y = 0; y < m_uiSourceHeight; ++y )
                std::memcpy( dst + static_cast<size_t>( y ) * locked9.Pitch, src + static_cast<size_t>( y ) * mapped.RowPitch, rowBytes );
            ok = true;
        }
    }
    // A lock that succeeded stays held until it is released, so the unlock sits outside the copy branch: a lock that
    // returned no data pointer would otherwise hold the texture against every later lock on it.
    if ( bLocked9 )
        pUploadDst->UnlockRect( 0 );
    m_pContext->Unmap( m_pDepthStaging11, 0 );
    if ( ok && m_pDepthUploadSys9 != nullptr )
        ok = SUCCEEDED( m_pDevice9->UpdateTexture( m_pDepthUploadSys9, m_pDepthUploadTex9 ) );
    return ok;
}

// Caller owns the active BeginScene/EndScene bracket so depth uploads never trigger extra DoPreFramePulse/SaveReadableDepthBuffer.
bool CMtaBridge::UploadDepthToD3D9Surface( IDirect3DSurface9* pTargetDSV, IDirect3DSurface9* pSecondTargetDSV )
{
    const MtaPerf::ScopedTimer perfDepthUploadSurface( MtaPerf::TimerMetric::DepthUploadSurfaceTotal );
    if ( pTargetDSV == nullptr || m_pDevice9 == nullptr || m_pDepthUploadTex9 == nullptr || m_pDepthUploadPS9 == nullptr )
        return false;
    MtaPerf::Increment( MtaPerf::CounterMetric::DepthUploadCalls );

    D3DSURFACE_DESC dsvDesc{};
    if ( FAILED( pTargetDSV->GetDesc( &dsvDesc ) ) )
        return false;

    IDirect3DSurface9* pBackBuffer = nullptr;
    if ( FAILED( m_pDevice9->GetBackBuffer( 0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer ) ) || pBackBuffer == nullptr )
    {
        ReleaseInterface( pBackBuffer );
        return false;
    }

    D3DSURFACE_DESC bbDesc{};
    // Checked rather than discarded: a failed read leaves bbDesc zeroed, which the size test below turns into a refusal
    // that reads as a mismatch. The two are different faults and this one is cheap to name.
    if ( FAILED( pBackBuffer->GetDesc( &bbDesc ) ) )
    {
        pBackBuffer->Release();
        return false;
    }
    if ( dsvDesc.Width != bbDesc.Width || dsvDesc.Height != bbDesc.Height )
    {
        pBackBuffer->Release();
        return false;
    }
    if ( pSecondTargetDSV != nullptr )
    {
        D3DSURFACE_DESC secondDesc{};
        if ( FAILED( pSecondTargetDSV->GetDesc( &secondDesc ) ) || secondDesc.Width != bbDesc.Width ||
             secondDesc.Height != bbDesc.Height )
        {
            pBackBuffer->Release();
            return false;
        }
    }

    // The snapshot covers render/stage/sampler state including sRGB; shaders, FVF/vertex declaration, stage-0 texture
    // and viewport are restored separately below.
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    IDirect3DVertexDeclaration9* pPrevVertexDecl9 = nullptr;
    DWORD prevFvf = 0;
    MtaD3D9BracketState savedBracketState;
    CaptureMtaD3D9BracketState( m_pDevice9, savedBracketState );
    D3DVIEWPORT9 vpSaved{};
    HRESULT hrReadFirst = S_OK;
    char failedReadNames[128] = {};
    size_t failedReadNamesLen = 0;
    const auto noteRead = [&]( HRESULT hr, const char* name ) -> bool
    {
        if ( SUCCEEDED( hr ) )
            return true;
        if ( SUCCEEDED( hrReadFirst ) )
            hrReadFirst = hr;
        const size_t remaining = sizeof( failedReadNames ) - failedReadNamesLen;
        if ( remaining > 1 )
        {
            const int written = snprintf( failedReadNames + failedReadNamesLen, remaining, "%s%s",
                                          failedReadNamesLen > 0 ? ", " : "", name );
            if ( written > 0 && static_cast<size_t>( written ) < remaining )
                failedReadNamesLen += static_cast<size_t>( written );
        }
        return false;
    };
    noteRead( savedBracketState.firstReadFailure,
              savedBracketState.firstReadFailureName != nullptr ? savedBracketState.firstReadFailureName
                                                               : "render/stage/sampler state" );
    const bool bPrevVertexShader = noteRead( m_pDevice9->GetVertexShader( &pPrevVertexShader9 ), "vertex shader" );
    const bool bPrevPixelShader = noteRead( m_pDevice9->GetPixelShader( &pPrevPixelShader9 ), "pixel shader" );
    const bool bPrevTexture = noteRead( m_pDevice9->GetTexture( 0, &pPrevTexture9 ), "stage 0 texture" );
    const bool bPrevFvf = noteRead( m_pDevice9->GetFVF( &prevFvf ), "FVF" );
    const bool bPrevVertexDecl = noteRead( m_pDevice9->GetVertexDeclaration( &pPrevVertexDecl9 ), "vertex declaration" );
    const bool bPrevViewport = noteRead( m_pDevice9->GetViewport( &vpSaved ), "viewport" );

    if ( SUCCEEDED( hrReadFirst ) )
    {
        m_bDepthUploadStateReadReported = false;
    }
    else if ( !m_bDepthUploadStateReadReported )
    {
        char line[384];
        snprintf( line, sizeof( line ),
                  "MTA bridge: reading the depth upload's incoming state was refused for %s (first 0x%08lX), so those "
                  "slots are left as the bracket leaves them",
                  failedReadNames, static_cast<unsigned long>( hrReadFirst ) );
        m_bDepthUploadStateReadReported = MtaDebugError( line );
    }

    // Record every bind and hand-back. A failed bind skips the draw; a failed hand-back after a good draw is logged but keeps the depth.
    HRESULT hrFirstRefused = S_OK;
    auto record = [&hrFirstRefused]( HRESULT hr )
    {
        if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
            hrFirstRefused = hr;
    };
    record( m_pDevice9->SetRenderTarget( 0, pBackBuffer ) );
    record( m_pDevice9->SetDepthStencilSurface( pTargetDSV ) );
    pBackBuffer->Release();

    D3DVIEWPORT9 vp{};
    vp.Width = bbDesc.Width;
    vp.Height = bbDesc.Height;
    vp.MinZ = 0.0f;
    vp.MaxZ = 1.0f;
    record( m_pDevice9->SetViewport( &vp ) );

    record( m_pDevice9->SetVertexShader( nullptr ) );
    record( m_pDevice9->SetPixelShader( m_pDepthUploadPS9 ) );
    record( m_pDevice9->SetFVF( SCREEN_VERTEX_FVF ) );
    record( m_pDevice9->SetRenderState( D3DRS_FILLMODE, D3DFILL_SOLID ) );
    record( m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE, 0 ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZENABLE, D3DZB_TRUE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZWRITEENABLE, TRUE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ZFUNC, D3DCMP_ALWAYS ) );
    record( m_pDevice9->SetRenderState( D3DRS_DEPTHBIAS, 0 ) );
    record( m_pDevice9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, 0 ) );
    record( m_pDevice9->SetRenderState( D3DRS_CLIPPLANEENABLE, 0 ) );
    record( m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE ) );
    record( m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    record( m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
    record( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE ) );
    record( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXCOORDINDEX, 0 ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_POINT ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP ) );
    record( m_pDevice9->SetSamplerState( 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP ) );
    record( m_pDevice9->SetTexture( 0, m_pDepthUploadTex9 ) );
    const HRESULT hrBeforeDraw = hrFirstRefused;

    const float w = static_cast<float>( bbDesc.Width );
    const float h = static_cast<float>( bbDesc.Height );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { w - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, h - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { w - 0.5f, h - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    HRESULT hrDepthQuad = E_FAIL;
    if ( SUCCEEDED( hrBeforeDraw ) )
        hrDepthQuad = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
    bool bSecondTargetOk = true;
    if ( pSecondTargetDSV != nullptr )
    {
        const HRESULT hrSecondBind = m_pDevice9->SetDepthStencilSurface( pSecondTargetDSV );
        record( hrSecondBind );
        HRESULT hrSecondDraw = E_FAIL;
        if ( SUCCEEDED( hrBeforeDraw ) && SUCCEEDED( hrSecondBind ) )
            hrSecondDraw = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
        bSecondTargetOk = SUCCEEDED( hrSecondBind ) && SUCCEEDED( hrSecondDraw );
        if ( FAILED( hrSecondDraw ) && SUCCEEDED( hrDepthQuad ) )
            hrDepthQuad = hrSecondDraw;
    }
    record( m_pDevice9->SetTexture( 0, nullptr ) );
    record( m_pDevice9->SetPixelShader( nullptr ) );
    // Restore this bracket's own slots plus the exact render/stage/sampler snapshot; a failed read skips its slot.
    if ( bPrevViewport )
        record( m_pDevice9->SetViewport( &vpSaved ) );
    if ( bPrevVertexShader )
        record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
    if ( bPrevPixelShader )
        record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
    if ( bPrevVertexDecl )
        record( m_pDevice9->SetVertexDeclaration( pPrevVertexDecl9 ) );
    else if ( bPrevFvf )
        record( m_pDevice9->SetFVF( prevFvf ) );
    if ( bPrevTexture )
        record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
    const HRESULT hrBracketRestore = RestoreMtaD3D9BracketState( m_pDevice9, savedBracketState );
    record( hrBracketRestore );
    ReleaseInterface( pPrevVertexShader9 );
    ReleaseInterface( pPrevPixelShader9 );
    ReleaseInterface( pPrevTexture9 );
    ReleaseInterface( pPrevVertexDecl9 );
    if ( FAILED( savedBracketState.firstReadFailure ) || FAILED( hrBracketRestore ) )
    {
        if ( g_pStateMgr != nullptr )
            g_pStateMgr->InvalidateStateCache();
    }
    if ( SUCCEEDED( hrFirstRefused ) )
    {
        m_bDepthUploadStateReported = false;
    }
    else if ( !m_bDepthUploadStateReported )
    {
        char line[224];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the depth upload bracket met a refused write (first 0x%08lX), so at least one slot it set "
                  "may stay bound for the next pass", static_cast<unsigned long>( hrFirstRefused ) );
        m_bDepthUploadStateReported = MtaDebugError( line );
    }

    return SUCCEEDED( hrBeforeDraw ) && SUCCEEDED( hrDepthQuad ) && bSecondTargetOk;
}

bool CMtaBridge::UpdateStdZDepthSRV( RwRaster* pDepthBuffer )
{
    if ( !m_bActive || pDepthBuffer == nullptr )
        return false;
    if ( m_bDepthConvertedThisFrame && m_pDepthConvertSRV11 != nullptr )
        return true;
    if ( !ConvertStdZDepthToRT11( pDepthBuffer ) )
        return false;
    m_bDepthConvertedThisFrame = true;
    return m_pDepthConvertSRV11 != nullptr;
}
