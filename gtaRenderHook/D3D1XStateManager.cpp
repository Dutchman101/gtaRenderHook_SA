// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com

#include "stdafx.h"
#include "D3D1XStateManager.h"
#include "D3DRenderer.h"
#include "CDebug.h"
#include "D3D1XBaseTexture.h"
#include "D3D1X2DTexture.h"
#include "D3D1XRenderBuffersManager.h"
#include "RwD3D1XEngine.h"
#include "D3DSpecificHelpers.h"


CD3D1XStateManager::CD3D1XStateManager()
{
    auto dev = GET_D3D_DEVICE;
    auto context = GET_D3D_CONTEXT;
    // initialize render target list
    for ( int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++ )
        m_pCurrentRenderTargets[i] = nullptr;
    // default blend description with blending disabled
    m_blendDesc.RenderTarget[0].BlendEnable = false;
    m_blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    m_blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    m_blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    m_blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    m_blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    m_blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    m_blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    m_blendDescOld = m_blendDesc;
    // create blend state
    CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState ),
                  "Failed to create blend state with default blend description." );

    // depth test parameters
    m_depthStencilDesc.DepthEnable = true;
    m_depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    m_depthStencilDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;

    // stencil test parameters. Nothing in the render path asks for stencil, so the default keeps it off and
    // uses KEEP everywhere: an INCR/DECR depth-fail op makes every pixel of every draw read and write the
    // stencil buffer even when no one requested stencil. SetStencilZFail rewrites both faces for any request
    // other than KEEP, so a caller that does want stencil still gets its op on both faces.
    m_depthStencilDesc.StencilEnable = false;
    m_depthStencilDesc.StencilReadMask = 0xFF;
    m_depthStencilDesc.StencilWriteMask = 0xFF;

    // stencil operations if pixel is front-facing
    m_depthStencilDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;

    // stencil operations if pixel is back-facing
    m_depthStencilDesc.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    m_depthStencilDesc.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    m_depthStencilDescOld = m_depthStencilDesc;

    // create depth stencil state
    CALL_D3D_API( dev->CreateDepthStencilState( &m_depthStencilDesc, &m_pDepthStencilState ),
                  "Failed to create depth stencil state" );

    // default rasterizer state description
    // TODO: review parameters, maybe add some of them to setting file or set better values  
    m_rasterDesc.AntialiasedLineEnable = false;
    m_rasterDesc.CullMode = D3D11_CULL_BACK;
    m_rasterDesc.DepthBias = 0;
    m_rasterDesc.DepthBiasClamp = 0.0f;
    m_rasterDesc.DepthClipEnable = true;
    m_rasterDesc.FillMode = D3D11_FILL_SOLID;
    m_rasterDesc.FrontCounterClockwise = true;
    m_rasterDesc.MultisampleEnable = true;
    m_rasterDesc.ScissorEnable = false;
    m_rasterDesc.SlopeScaledDepthBias = 0.0f;

    m_rasterDescOld = m_rasterDesc;

    // create the rasterizer state.
    CALL_D3D_API( dev->CreateRasterizerState( &m_rasterDesc, &m_pRasterState ),
                  "Failed to create rasterizer state." );

    // default sampler state
    // TODO: add control for anisotropy as well as lod quality
    m_sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    m_sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    m_sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    m_sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    m_sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    m_sampDesc.MinLOD = 0;
    m_sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    m_sampDesc.MaxAnisotropy = 16;

    m_sampDescOld = m_sampDesc;

    // create default sampler state
    CALL_D3D_API( dev->CreateSamplerState( &m_sampDesc, &m_pSamplerState ), "Failed to create sampler state" );

    // default shadow sampler state
    // TODO: remove it from here, maybe add some sampler state array to handle different sampler states for different stuff. also decide on format of structure filling 
    m_compSampDesc = { D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT,// Filter;
        D3D11_TEXTURE_ADDRESS_BORDER, //AddressU;
        D3D11_TEXTURE_ADDRESS_BORDER, //AddressV;
        D3D11_TEXTURE_ADDRESS_BORDER, //AddressW;
        0,//MipLODBias;
        0,//MaxAnisotropy;
        D3D11_COMPARISON_LESS , //ComparisonFunc;
        1.0,1.0,1.0,1.0,//BorderColor[ 4 ];
        0,//MinLOD;
        0//MaxLOD;
    };
    // create shadow sampler state
    CALL_D3D_API( dev->CreateSamplerState( &m_compSampDesc, &m_pCompSamplerState ), "Failed to create shadow sampler state" );

    // initialize global shader render state buffer
    // TODO: convert it to existing buffer template
    g_shaderRenderStateBuffer = {};
    g_shaderRenderStateBuffer.fAlphaTestRef = 0.5f;
    g_shaderRenderStateBuffer.uiAlphaTestType = 1;

    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.ByteWidth = sizeof( ShaderRenderStateBuffer );
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = 0;
    CALL_D3D_API( dev->CreateBuffer( &bd, nullptr, &m_pGlobalValuesBuffer ),
                  "Failed to create constant buffer" );
    // set render states
    context->OMSetBlendState( m_pBlendState, 0, UINT_MAX );
    context->OMSetDepthStencilState( m_pDepthStencilState, m_currentStencilRef );
    context->RSSetState( m_pRasterState );
    context->DSSetSamplers( 0, 1, &m_pSamplerState );
    context->PSSetSamplers( 0, 1, &m_pSamplerState );
    context->PSSetSamplers( 1, 1, &m_pCompSamplerState );

    // set constant buffers
    // TODO: set buffers only for required shaders and with dynamic alignment perhaps
    context->PSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->VSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->HSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->DSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->CSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );

    m_pBlendState_Default = m_pBlendState;
    m_pBlendState_Default->AddRef();
    // default alpha blending state
    m_blendDesc.RenderTarget[0].BlendEnable = true;
    CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState_AlphaBlend ),
                  "Failed to create alpha blending state." );
    // blend source*alpha over destination
    m_blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND::D3D11_BLEND_ONE;
    CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState_BlendDestOne ),
                  "Failed to create blend state" );
    // some other blending used in gta sa, probably should remove this
    m_blendDesc.RenderTarget[0].BlendEnable = false;
    CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState_NoBlendDestOne ),
                  "Failed to create blend state" );
    // additive blending(alpha is additive as well)
    m_blendDesc.RenderTarget[0].BlendEnable = true;
    m_blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND::D3D11_BLEND_ONE;
    m_blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND::D3D11_BLEND_ONE;
    m_blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND::D3D11_BLEND_ONE;
    CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState_BlendAdditive ),
                  "Failed to create blend state" );
}

CD3D1XStateManager::~CD3D1XStateManager()
{
    if ( m_pGlobalValuesBuffer )	m_pGlobalValuesBuffer->Release();
    if ( m_pDepthStencilState )	m_pDepthStencilState->Release();
    if ( m_pRasterState )			m_pRasterState->Release();
    if ( m_pSamplerState )		m_pSamplerState->Release();
    if ( m_pCompSamplerState )	m_pCompSamplerState->Release();
    if ( m_pBlendState )			m_pBlendState->Release();
    if ( m_pBlendState_BlendAdditive )			m_pBlendState_BlendAdditive->Release();
    if ( m_pBlendState_NoBlendDestOne )			m_pBlendState_NoBlendDestOne->Release();
    if ( m_pBlendState_BlendDestOne )			m_pBlendState_BlendDestOne->Release();
    if ( m_pBlendState_AlphaBlend )			m_pBlendState_AlphaBlend->Release();
    if ( m_pBlendState_Default )			m_pBlendState_Default->Release();
    // The cache holds its own reference per slot, so releasing here never frees a state the pipeline still holds.
    for ( auto& entry : m_rasterStateCache )
        if ( entry.pState != nullptr ) entry.pState->Release();
}

void CD3D1XStateManager::SetCullMode( RwCullMode mode )
{
    auto cullmode = CD3D1XEnumParser::ConvertCullMode( mode );
    if ( m_rasterDesc.CullMode != cullmode )
    {
        m_rasterDesc.CullMode = cullmode;
        m_bRasterDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetDepthBias( int bias, float slopeScaledBias )
{
    if ( m_rasterDesc.DepthBias != bias || m_rasterDesc.SlopeScaledDepthBias != slopeScaledBias )
    {
        m_rasterDesc.DepthBias = bias;
        m_rasterDesc.SlopeScaledDepthBias = slopeScaledBias;
        m_bRasterDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetDepthBiasClamp( float clamp )
{
    if ( m_rasterDesc.DepthBiasClamp != clamp )
    {
        m_rasterDesc.DepthBiasClamp = clamp;
        m_bRasterDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetFillMode( D3D11_FILL_MODE mode )
{
    if ( m_rasterDesc.FillMode != mode )
    {
        m_rasterDesc.FillMode = mode;
        m_bRasterDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetDepthClipEnable( bool enable )
{
    if ( ( m_rasterDesc.DepthClipEnable != FALSE ) != enable )
    {
        m_rasterDesc.DepthClipEnable = enable;
        m_bRasterDescReqUpdate = true;
    }
}



void CD3D1XStateManager::SetAlphaTestEnable( bool bEnable )
{
    auto context = GET_D3D_CONTEXT;
    // Disabling remembers the live type when it is not already the no-test marker and writes the marker; enabling puts
    // the remembered type back. Changed values share the same guarded upload.
    if ( !bEnable && g_shaderRenderStateBuffer.uiAlphaTestType != 7u )
        m_currentAlphaTestType = g_shaderRenderStateBuffer.uiAlphaTestType;
    const unsigned int wanted = bEnable ? m_currentAlphaTestType : 7u;
    // Guarded like every other setter here, so an unchanged value isnt written twice; its 3 callers each change another field first.
    if ( g_shaderRenderStateBuffer.uiAlphaTestType == wanted )
        return;
    g_shaderRenderStateBuffer.uiAlphaTestType = wanted;
    // Marked for the deferred upload as well as written now: FlushStates only publishes when the flag is set.
    m_bGlobalValuesReqUpdate = true;
    // Assigned by the constructor and released only by the destructor, so the test guards a future reset path.
    if ( m_pGlobalValuesBuffer != nullptr )
        context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );
}

void CD3D1XStateManager::SetDepthEnable( BOOL bEnable )
{
    if ( m_depthStencilDesc.DepthEnable != bEnable )
    {
        m_depthStencilDesc.DepthEnable = bEnable;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetZWriteEnable( bool bEnable )
{
    if ( m_depthStencilDesc.DepthWriteMask != (D3D11_DEPTH_WRITE_MASK)bEnable )
    {
        m_depthStencilDesc.DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)bEnable;
        m_bDepthStencilDescReqUpdate = true;
    }
}
static D3D11_COMPARISON_FUNC MirrorDepthFunc( D3D11_COMPARISON_FUNC func )
{
    switch ( func )
    {
    case D3D11_COMPARISON_LESS:          return D3D11_COMPARISON_GREATER;
    case D3D11_COMPARISON_LESS_EQUAL:    return D3D11_COMPARISON_GREATER_EQUAL;
    case D3D11_COMPARISON_GREATER:       return D3D11_COMPARISON_LESS;
    case D3D11_COMPARISON_GREATER_EQUAL: return D3D11_COMPARISON_LESS_EQUAL;
    default:                             return func;
    }
}
void CD3D1XStateManager::SetDepthFunc( D3D11_COMPARISON_FUNC func )
{
    m_depthFunc = func;
    func = m_bReversedZ ? MirrorDepthFunc( func ) : func;
    if ( m_depthStencilDesc.DepthFunc != func )
    {
        m_depthStencilDesc.DepthFunc = func;
        m_bDepthStencilDescReqUpdate = true;
    }
}
void CD3D1XStateManager::SetReversedZ( bool reversed )
{
    if ( m_bReversedZ == reversed )
        return;
    m_bReversedZ = reversed;
    g_shaderRenderStateBuffer.fReversedZ = reversed ? 1.0f : 0.0f;
    m_bGlobalValuesReqUpdate = true;
    SetDepthFunc( m_depthFunc );
}
void CD3D1XStateManager::SetStencilEnable( BOOL bEnable )
{
    if ( m_depthStencilDesc.StencilEnable != bEnable )
    {
        m_depthStencilDesc.StencilEnable = bEnable;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilFail( RwStencilOperation op )
{
    D3D11_STENCIL_OP d3dOp = CD3D1XEnumParser::ConvertStencilOp( op );

    if ( m_depthStencilDesc.FrontFace.StencilFailOp != d3dOp )
    {
        m_depthStencilDesc.FrontFace.StencilFailOp = d3dOp;
        m_depthStencilDesc.BackFace.StencilFailOp = d3dOp;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilZFail( RwStencilOperation op )
{
    D3D11_STENCIL_OP d3dOp = CD3D1XEnumParser::ConvertStencilOp( op );

    if ( m_depthStencilDesc.FrontFace.StencilDepthFailOp != d3dOp )
    {
        m_depthStencilDesc.FrontFace.StencilDepthFailOp = d3dOp;
        m_depthStencilDesc.BackFace.StencilDepthFailOp = d3dOp;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilPass( RwStencilOperation op )
{
    D3D11_STENCIL_OP d3dOp = CD3D1XEnumParser::ConvertStencilOp( op );

    if ( m_depthStencilDesc.FrontFace.StencilPassOp != d3dOp )
    {
        m_depthStencilDesc.FrontFace.StencilPassOp = d3dOp;
        m_depthStencilDesc.BackFace.StencilPassOp = d3dOp;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilFunc( RwStencilFunction fn )
{
    D3D11_COMPARISON_FUNC d3dFn = CD3D1XEnumParser::ConvertStencilFunc( fn );

    if ( m_depthStencilDesc.FrontFace.StencilFunc != d3dFn )
    {
        m_depthStencilDesc.FrontFace.StencilFunc = d3dFn;
        m_depthStencilDesc.BackFace.StencilFunc = d3dFn;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilFuncRef( UINT ref )
{

    if ( m_currentStencilRef != ref )
    {
        m_currentStencilRef = ref;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilFuncMask( int mask )
{
    if ( m_depthStencilDesc.StencilReadMask != mask )
    {
        m_depthStencilDesc.StencilReadMask = mask;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetStencilFuncWriteMask( int mask )
{
    if ( m_depthStencilDesc.StencilWriteMask != mask )
    {
        m_depthStencilDesc.StencilWriteMask = mask;
        m_bDepthStencilDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetAlphaBlendEnable( BOOL bEnable )
{
    if ( m_blendDesc.RenderTarget[0].BlendEnable != bEnable )
    {
        m_blendDesc.RenderTarget[0].BlendEnable = bEnable;
        m_bBlendDescReqUpdate = true;

    }
}
void CD3D1XStateManager::SetDestAlphaBlend( RwBlendFunction func )
{
    D3D11_BLEND blendFunc = CD3D1XEnumParser::ConvertBlendFunc( func );

    if ( m_blendDesc.RenderTarget[0].DestBlend != blendFunc )
    {
        m_blendDesc.RenderTarget[0].DestBlend = blendFunc;
        m_bBlendDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetSrcAlphaBlend( RwBlendFunction func )
{
    D3D11_BLEND blendFunc = CD3D1XEnumParser::ConvertBlendFunc( func );

    if ( m_blendDesc.RenderTarget[0].SrcBlend != blendFunc )
    {
        m_blendDesc.RenderTarget[0].SrcBlend = blendFunc;
        m_bBlendDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureAdressUV( RwTextureAddressMode mode )
{
    D3D11_TEXTURE_ADDRESS_MODE d3dMode = CD3D1XEnumParser::ConvertTextureAddressMode( mode );

    if ( m_sampDesc.AddressU != d3dMode || m_sampDesc.AddressV != d3dMode ||
         m_sampDesc.AddressW != d3dMode )
    {
        m_sampDesc.AddressU = d3dMode;
        m_sampDesc.AddressV = d3dMode;
        m_sampDesc.AddressW = d3dMode;
        m_bSampDescReqUpdate = true;

    }
}

void CD3D1XStateManager::SetTextureAdressU( RwTextureAddressMode mode )
{
    D3D11_TEXTURE_ADDRESS_MODE d3dMode = CD3D1XEnumParser::ConvertTextureAddressMode( mode );

    if ( m_sampDesc.AddressU != d3dMode )
    {
        m_sampDesc.AddressU = d3dMode;
        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureAdressV( RwTextureAddressMode mode )
{
    D3D11_TEXTURE_ADDRESS_MODE d3dMode = CD3D1XEnumParser::ConvertTextureAddressMode( mode );

    if ( m_sampDesc.AddressV != d3dMode )
    {
        m_sampDesc.AddressV = d3dMode;
        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureAdressW( RwTextureAddressMode mode )
{
    D3D11_TEXTURE_ADDRESS_MODE d3dMode = CD3D1XEnumParser::ConvertTextureAddressMode( mode );

    if ( m_sampDesc.AddressW != d3dMode )
    {
        m_sampDesc.AddressW = d3dMode;
        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureFilterMode( RwTextureFilterMode mode )
{
    D3D11_FILTER d3dMode = CD3D1XEnumParser::ConvertTextureFilterMode( mode );

    if ( m_sampDesc.Filter != d3dMode )
    {
        m_sampDesc.Filter = d3dMode;
        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureAnisotropy( RwInt8 maxAnisotropy )
{
    if ( maxAnisotropy >= 0 && m_sampDesc.MaxAnisotropy != maxAnisotropy )
    {
        m_sampDesc.MaxAnisotropy = maxAnisotropy;
        m_bSampDescReqUpdate = true;
    }
    // Set on every call, since inside the changed-guard a run of textures sharing a degree kept the previous filter.
    // Only promotes to anisotropic; caller must set the mapped filter before calling.
    if ( maxAnisotropy > 1 && m_sampDesc.Filter != D3D11_FILTER_ANISOTROPIC )
    {
        m_sampDesc.Filter = D3D11_FILTER_ANISOTROPIC;
        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureBorderColor( RwRGBA color )
{
    float borderColor[] = { color.red / 255.0f, color.green / 255.0f, color.blue / 255.0f, color.alpha / 255.0f };
    if ( m_sampDesc.BorderColor[0] != borderColor[0] || m_sampDesc.BorderColor[1] != borderColor[1] ||
         m_sampDesc.BorderColor[2] != borderColor[2] || m_sampDesc.BorderColor[3] != borderColor[3] )
    {

        m_sampDesc.BorderColor[0] = borderColor[0];
        m_sampDesc.BorderColor[1] = borderColor[1];
        m_sampDesc.BorderColor[2] = borderColor[2];
        m_sampDesc.BorderColor[3] = borderColor[3];

        m_bSampDescReqUpdate = true;
    }
}

void CD3D1XStateManager::SetTextureEnable( UINT enable )
{
    if ( g_shaderRenderStateBuffer.bHasTexture != enable )
    {
        g_shaderRenderStateBuffer.bHasTexture = enable;
        m_bGlobalValuesReqUpdate = true;
    }
}

void CD3D1XStateManager::SetAlphaTestFunc( RwAlphaTestFunction func )
{
    UINT atType = 1;
    switch ( func )
    {
    case rwALPHATESTFUNCTIONNEVER:
        atType = 8;
        break;
    case rwALPHATESTFUNCTIONLESS:
        atType = 3;
        break;
    case rwALPHATESTFUNCTIONEQUAL:
        atType = 6;
        break;
    case rwALPHATESTFUNCTIONLESSEQUAL:
        atType = 4;
        break;
    case rwALPHATESTFUNCTIONGREATER:
        atType = 1;
        break;
    case rwALPHATESTFUNCTIONNOTEQUAL:
        atType = 5;
        break;
    case rwALPHATESTFUNCTIONGREATEREQUAL:
        atType = 2;
        break;
    case rwALPHATESTFUNCTIONALWAYS:
        atType = 0;
        break;
    default:
        break;
    }
    // A function change while disabled only updates the remembered type; enabling writes it to the buffer later.
    m_currentAlphaTestType = atType;
    if ( g_shaderRenderStateBuffer.uiAlphaTestType != 7u &&
         g_shaderRenderStateBuffer.uiAlphaTestType != atType )
    {
        g_shaderRenderStateBuffer.uiAlphaTestType = atType;
        m_bGlobalValuesReqUpdate = true;
    }
}

void CD3D1XStateManager::SetAlphaTestRef( float ref )
{
    if ( fabs( g_shaderRenderStateBuffer.fAlphaTestRef - ref ) > 0.001f )
    {
        g_shaderRenderStateBuffer.fAlphaTestRef = ref;
        m_bGlobalValuesReqUpdate = true;
    }
}

void CD3D1XStateManager::SetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY topology )
{
    if ( m_currentPrimitiveTopology != topology )
    {
        m_bTopologyReqUpdate = true;
        m_currentPrimitiveTopology = topology;
    }
}

void CD3D1XStateManager::SetInputLayout( ID3D11InputLayout * layout )
{
    if ( m_pCurrentInputLayout != layout )
    {
        m_bInputLayoutReqUpdate = true;
        m_pCurrentInputLayout = layout;
    }
}

void CD3D1XStateManager::SetVertexBuffer( ID3D11Buffer * buffer, UINT stride, UINT offset )
{
    if ( m_pCurrentVertexBuffer != buffer || m_currentVBufferStride != stride || m_currentVBufferOffset != offset )
    {
        m_pCurrentVertexBuffer = buffer;
        m_currentVBufferStride = stride;
        m_currentVBufferOffset = offset;
        m_bVertexBufferReqUpdate = true;
    }
}

void CD3D1XStateManager::SetIndexBuffer( ID3D11Buffer * buffer )
{
    if ( m_pCurrentIndexBuffer != buffer )
    {
        m_pCurrentIndexBuffer = buffer;
        m_bIndexBufferReqUpdate = true;
    }
}

void CD3D1XStateManager::SetScreenSize( float w, float h )
{
    if ( fabs( g_shaderRenderStateBuffer.fScreenWidth - w ) > 0.001f || fabs( g_shaderRenderStateBuffer.fScreenHeight - h ) > 0.001f )
    {
        g_shaderRenderStateBuffer.fScreenWidth = w;
        g_shaderRenderStateBuffer.fScreenHeight = h;
        m_bGlobalValuesReqUpdate = true;
    }
}

void CD3D1XStateManager::SetRaster( RwRaster * raster, int Stage )
{
    auto context = GET_D3D_CONTEXT;
    // todo: add lazy set
    // GetD3D1XRaster is a field offset, so it cannot be null while raster is not, which made the test that used to sit
    // here dead. The resource and the cast result are what can be null, and both were dereferenced. Binding the null
    // view in that case clears the stage, which is what the branch that could never be reached was written to do.
    ID3D11ShaderResourceView * srv = nullptr;
    if ( raster != nullptr )
    {
        auto d3dRaster = GetD3D1XRaster( raster );
        if ( auto shaderViewable = dynamic_cast<ID3D1XShaderViewable *>( d3dRaster->resourse ) )
            srv = shaderViewable->GetShaderResourceView();
        // A supplied raster that yields no view binds null and doesnt say so, and its 2 reasons name different
        // faults, so they are reported apart. A null raster means unbind and stays out. Capped, single threaded.
        static int s_nNullViewReports = 0;
        if ( srv == nullptr && s_nNullViewReports < 16 )
        {
            ++s_nNullViewReports;
            std::string report = "SetRaster: stage " + to_string( Stage )
                + " gets no shader view for a supplied raster, because its D3D resource is ";
            report += ( d3dRaster->resourse == nullptr ? "absent, so the upload never produced one"
                                                       : "present but not shader-viewable" );
            report += ", so the stage samples zero and a world draw loses the pixel wherever alpha testing is enabled";
            g_pDebug->printError( report );
        }
    }
    context->PSSetShaderResources( Stage, 1, &srv );
}

void CD3D1XStateManager::SetRasterCS( RwRaster * raster, int Stage )
{
    auto context = GET_D3D_CONTEXT;
    // todo: add lazy set
    // Same shape as SetRaster, and cast to the interface rather than to CD3D1X2DTexture, which a 3D or cube resource
    // does not derive from even though all three are shader-viewable.
    ID3D11ShaderResourceView * srv = nullptr;
    if ( raster != nullptr )
    {
        if ( auto shaderViewable = dynamic_cast<ID3D1XShaderViewable *>( GetD3D1XRaster( raster )->resourse ) )
            srv = shaderViewable->GetShaderResourceView();
    }
    context->CSSetShaderResources( Stage, 1, &srv );
}

void CD3D1XStateManager::SetSunDir( RwV3d * vec, float dnBalance )
{
    auto context = GET_D3D_CONTEXT;
    // todo: move out of this, remove hardcoded constants
    g_shaderRenderStateBuffer.vSunDir = { vec->x,vec->y,vec->z, 1.0f - dnBalance };
    context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );
}

void CD3D1XStateManager::SetLightCount( int count )
{
    auto context = GET_D3D_CONTEXT;
    g_shaderRenderStateBuffer.uiLightCount = count;
    context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );
}

void CD3D1XStateManager::SetFogStart( float start )
{
    auto context = GET_D3D_CONTEXT;
    g_shaderRenderStateBuffer.fFogStart = start;
    context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );
}

void CD3D1XStateManager::SetFogRange( float range )
{
    auto context = GET_D3D_CONTEXT;
    g_shaderRenderStateBuffer.fFogRange = range;
    context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );
}

void CD3D1XStateManager::SetRenderTargets( unsigned int count, ID3D11RenderTargetView * const * ppRenderTargets, ID3D11DepthStencilView * pDepthTarget )
{
    // Both loops below index the cached array, which holds exactly this many slots, so a larger caller count would write
    // past its end.
    count = min( count, static_cast< unsigned int >( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ) );
    if ( ppRenderTargets == nullptr )
    {
        for ( UINT i = 0; i < count; i++ )
        {
            if ( m_pCurrentRenderTargets[i] != nullptr )
            {
                m_pCurrentRenderTargets[i] = nullptr;
                m_bRenderTargetReqUpdate = true;
            }
        }
    }
    else
    {
        for ( UINT i = 0; i < count; i++ )
        {
            if ( m_pCurrentRenderTargets[i] != ppRenderTargets[i] )
            {
                m_pCurrentRenderTargets[i] = ppRenderTargets[i];
                m_bRenderTargetReqUpdate = true;
            }
        }
    }
    // Slots at or past count are not written by this caller, so whatever is still cached there belongs to an earlier
    // binding that this call replaces with fewer targets, including none. FlushRenderTargets only re-issues when one of
    // these flags is raised, so without clearing them the previous colour targets stay bound in the device while the
    // caller believes it asked for a different set.
    for ( UINT i = count; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++ )
    {
        if ( m_pCurrentRenderTargets[i] != nullptr )
        {
            m_pCurrentRenderTargets[i] = nullptr;
            m_bRenderTargetReqUpdate = true;
        }
    }
    if ( pDepthTarget != m_pCurrentDepthStencilView )
    {
        m_pCurrentDepthStencilView = pDepthTarget;
        m_bRenderTargetReqUpdate = true;
    }
}

void CD3D1XStateManager::SetViewport( const D3D11_VIEWPORT &vp )
{
    m_viewport = vp;
}


void CD3D1XStateManager::FlushStates()
{
    // TODO: split state manager into different parts, that manage different states, so it would be easier to understand and to refactor
    // If we have any state changed we should update it.
    auto context = GET_D3D_CONTEXT;
    auto dev = GET_D3D_DEVICE;
    // Render targets
    FlushRenderTargets();

    if ( IsViewportRequiresUpdate() )
    {
        context->RSSetViewports( 1, &m_viewport );
        m_viewportOld = m_viewport;
    }
    // Depth and stencil state.
    if ( IsDepthDescRequiresUpdate() )
    {
        if ( m_pDepthStencilState ) m_pDepthStencilState->Release();
        // Cleared after the release: D3D11 leaves the out-parameter untouched on failure, so it would still name the freed object.
        m_pDepthStencilState = nullptr;

        CALL_D3D_API( dev->CreateDepthStencilState( &m_depthStencilDesc, &m_pDepthStencilState ),
                      "Failed to create depth stencil state" );

        context->OMSetDepthStencilState( m_pDepthStencilState, m_currentStencilRef );
        m_depthStencilDescOld = m_depthStencilDesc;
    }
    // Blend state.
    if ( IsBlendDescRequiresUpdate() )
    {
        if ( m_pBlendState )
        {
            m_pBlendState->Release();
            m_pBlendState = nullptr;
        }

        if ( m_blendDesc.RenderTarget[0].SrcBlend == D3D11_BLEND::D3D11_BLEND_SRC_ALPHA &&
             m_blendDesc.RenderTarget[0].DestBlend == D3D11_BLEND::D3D11_BLEND_INV_SRC_ALPHA )
        {
            if ( !m_blendDesc.RenderTarget[0].BlendEnable )
            {
                m_pBlendState = m_pBlendState_Default;
                m_pBlendState_Default->AddRef();
            }
            else
            {
                m_pBlendState = m_pBlendState_AlphaBlend;
                m_pBlendState_AlphaBlend->AddRef();
            }
            context->OMSetBlendState( m_pBlendState, 0, UINT_MAX );
        }
        else if ( m_blendDesc.RenderTarget[0].DestBlend == D3D11_BLEND::D3D11_BLEND_ONE )
        {
            if ( m_blendDesc.RenderTarget[0].BlendEnable )
            {
                if ( m_blendDesc.RenderTarget[0].SrcBlend == D3D11_BLEND::D3D11_BLEND_SRC_ALPHA )
                {
                    m_pBlendState = m_pBlendState_BlendDestOne;
                    m_pBlendState_BlendDestOne->AddRef();
                }
                else if ( m_blendDesc.RenderTarget[0].SrcBlend == D3D11_BLEND::D3D11_BLEND_ONE )
                {
                    m_pBlendState = m_pBlendState_BlendAdditive;
                    m_pBlendState_BlendAdditive->AddRef();
                }
                else
                    g_pDebug->printMsg( "Blend state: SRC:" + to_string( m_blendDesc.RenderTarget[0].SrcBlend ) + " DST: " +
                                        to_string( m_blendDesc.RenderTarget[0].DestBlend ) + " Blend: " +
                                        to_string( m_blendDesc.RenderTarget[0].BlendEnable ), 2 );
            }
            else if ( m_blendDesc.RenderTarget[0].SrcBlend == D3D11_BLEND::D3D11_BLEND_SRC_ALPHA )
            {
                m_pBlendState = m_pBlendState_NoBlendDestOne;
                m_pBlendState_NoBlendDestOne->AddRef();
            }
            else
                g_pDebug->printMsg( "Blend state: SRC:" + to_string( m_blendDesc.RenderTarget[0].SrcBlend ) + " DST: " +
                                    to_string( m_blendDesc.RenderTarget[0].DestBlend ) + " Blend: " +
                                    to_string( m_blendDesc.RenderTarget[0].BlendEnable ), 2 );
            // An unhandled combination has no cached state to bind, so it is created from the description rather than
            // replaced by alpha blending, which is a different blend than the one that was asked for.
            if ( m_pBlendState == nullptr )
                CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState ), "Failed to create blend state" );
            // The create can fail, and a failed create also leaves nothing to bind. The fallback is bound through a
            // local rather than cached, since caching it would answer this description with alpha blending from then on.
            ID3D11BlendState* pBlendToBind = m_pBlendState;
            if ( pBlendToBind == nullptr )
                pBlendToBind = m_pBlendState_AlphaBlend;
            if ( pBlendToBind != nullptr )
                context->OMSetBlendState( pBlendToBind, 0, UINT_MAX );
        }
        else
        {

            CALL_D3D_API( dev->CreateBlendState( &m_blendDesc, &m_pBlendState ), "Failed to create blend state" );
            g_pDebug->printMsg( "Blend state realtime create event: SRC:" +
                                to_string( m_blendDesc.RenderTarget[0].SrcBlend ) + " DST: " +
                                to_string( m_blendDesc.RenderTarget[0].DestBlend ) + " Blend: " +
                                to_string( m_blendDesc.RenderTarget[0].BlendEnable ), 2 );
            //m_pBlendState;m_pBlendStateCache[found];
            // The realtime create can fail, and a failed create also leaves nothing to bind. Bound through a local for
            // the same reason as above: the cache keeps the state that belongs to this description.
            ID3D11BlendState* pBlendToBind = m_pBlendState;
            if ( pBlendToBind == nullptr )
                pBlendToBind = m_pBlendState_AlphaBlend;
            if ( pBlendToBind != nullptr )
                context->OMSetBlendState( pBlendToBind, 0, UINT_MAX );
        }
        m_blendDescOld = m_blendDesc;
    }
    // Raster state.
    if ( IsRasterDescRequiresUpdate() )
    {
        if ( m_pRasterState ) m_pRasterState->Release();
        // Cleared after the release for the same reason as the depth block above.
        m_pRasterState = nullptr;

        // Answered from the description cache, so toggling one raster field around a draw binds an object already paid for.
        m_pRasterState = ResolveRasterState( dev, m_rasterDesc );

        context->RSSetState( m_pRasterState );
        m_rasterDescOld = m_rasterDesc;
    }
    // Sampler state.
    if ( IsSamplerDescRequiresUpdate() )
    {
        if ( m_pSamplerState ) m_pSamplerState->Release();
        // Cleared after the release for the same reason as the depth block above.
        m_pSamplerState = nullptr;

        CALL_D3D_API( dev->CreateSamplerState( &m_sampDesc, &m_pSamplerState ), "Failed to create sampler state" );

        context->DSSetSamplers( 0, 1, &m_pSamplerState );
        context->PSSetSamplers( 0, 1, &m_pSamplerState );
        m_sampDescOld = m_sampDesc;
        m_bSampDescReqUpdate = false;
    }
    // Primitive topology.
    if ( m_bTopologyReqUpdate )
    {
        context->IASetPrimitiveTopology( m_currentPrimitiveTopology );
        m_bTopologyReqUpdate = false;
    }

    // Input layout.
    if ( m_bInputLayoutReqUpdate )
    {
        context->IASetInputLayout( m_pCurrentInputLayout );
        m_bInputLayoutReqUpdate = false;
    }
    // First texture.
    // The test is on the raster pointer, but its bound view can be replaced while the raster survives and that doesnt show here;
    // so every path that replaces a resource must call InvalidateStateCache, which writes the always-different value below.
    if ( m_pOldRaster != m_pCurrentRaster )
    {

        if ( m_pCurrentRaster != nullptr )
        {
            RwD3D1XRaster* d3dRaster = GetD3D1XRaster( m_pCurrentRaster );
            // Cast to the interface, because the concrete CD3D1X2DTexture cast that stood here rejected the cube and
            // 3D resources this slot legitimately receives. Texture enable follows the view rather than the resource,
            // so texturing is never turned on for a raster that binds nothing.
            if ( auto shaderViewable = dynamic_cast<ID3D1XShaderViewable *>( d3dRaster->resourse ) )
            {
                SetTextureEnable( true );

                auto srv = shaderViewable->GetShaderResourceView();
                // TODO: add ability to set raster-to-shader binding inside pipeline, to allow setting textures to different shaders
                // The only route slot zero takes, so the SetRaster report above never sees it. Capped, single threaded.
                static int s_nSlotZeroNullView = 0;
                if ( srv == nullptr && s_nSlotZeroNullView < 8 )
                {
                    ++s_nSlotZeroNullView;
                    g_pDebug->printError( "SetRaster: stage 0 gets a raster whose texture yields a null shader view, so the "
                                          "slot samples zero and a world draw loses the pixel wherever alpha testing is enabled" );
                }
                context->PSSetShaderResources( 0, 1, &srv );
                //context->DSSetShaderResources(0, 1, &srv);
            }
            else
            {
                // Nothing is bound, so slot zero keeps whatever view it held. Only a shader that checks bHasTexture
                // is safe from that, and RwMain isnt one of them: it samples t0 unconditionally.
                static int s_nSlotZeroNoView = 0;
                if ( s_nSlotZeroNoView < 8 )
                {
                    ++s_nSlotZeroNoView;
                    std::string report = "SetRaster: stage 0 leaves its previous view bound because the supplied "
                                         "raster's D3D resource is ";
                    report += ( d3dRaster->resourse == nullptr ? "absent, so the upload never produced one"
                                                               : "present but not shader-viewable" );
                    report += ", so the slot samples a texture that does not belong to it";
                    g_pDebug->printError( report );
                }
                SetTextureEnable( false );
            }
        }
        else
        {
            SetTextureEnable( false );
            ID3D11ShaderResourceView* srv[] = { nullptr };
            context->PSSetShaderResources( 0, 1, srv );
            //context->DSSetShaderResources(0, 1, srv);
        }
        m_pOldRaster = m_pCurrentRaster;
    }
    // Vertex Buffer.
    if ( m_bVertexBufferReqUpdate )
    {
        context->IASetVertexBuffers( 0, 1, &m_pCurrentVertexBuffer, &m_currentVBufferStride, &m_currentVBufferOffset );
        m_bVertexBufferReqUpdate = false;
    }
    // Index Buffer.
    if ( m_bIndexBufferReqUpdate )
    {
        context->IASetIndexBuffer( m_pCurrentIndexBuffer, DXGI_FORMAT_R16_UINT, 0 );
        m_bIndexBufferReqUpdate = false;
    }
    // Global values CB.
    if ( m_bGlobalValuesReqUpdate )
    {
        context->UpdateSubresource( m_pGlobalValuesBuffer, 0, nullptr, &g_shaderRenderStateBuffer, 0, 0 );

        m_bGlobalValuesReqUpdate = false;
    }
}

void CD3D1XStateManager::FlushRenderTargets()
{
    auto context = GET_D3D_CONTEXT;
    if ( m_bRenderTargetReqUpdate )
    {
        // SetRenderTargets leaves every slot at or past the requested count null in the cache, so binding the whole
        // array releases the colour targets an earlier call left behind without a separate clearing pass. Clearing
        // from a tracked index instead would retire targets the caller is still rendering to.
        context->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_pCurrentRenderTargets, m_pCurrentDepthStencilView );
        m_bRenderTargetReqUpdate = false;
    }
}

bool CD3D1XStateManager::IsDepthDescRequiresUpdate()
{
    // Every field the create call reads is compared, back face included; those setters keep both faces equal, so an omission looks harmless.
    return m_depthStencilDescOld.DepthEnable != m_depthStencilDesc.DepthEnable ||
        m_depthStencilDescOld.StencilWriteMask != m_depthStencilDesc.StencilWriteMask ||
        m_depthStencilDescOld.StencilReadMask != m_depthStencilDesc.StencilReadMask ||
        m_depthStencilDescOld.FrontFace.StencilFunc != m_depthStencilDesc.FrontFace.StencilFunc ||
        m_depthStencilDescOld.FrontFace.StencilPassOp != m_depthStencilDesc.FrontFace.StencilPassOp ||
        m_depthStencilDescOld.FrontFace.StencilDepthFailOp != m_depthStencilDesc.FrontFace.StencilDepthFailOp ||
        m_depthStencilDescOld.FrontFace.StencilFailOp != m_depthStencilDesc.FrontFace.StencilFailOp ||
        m_depthStencilDescOld.BackFace.StencilFunc != m_depthStencilDesc.BackFace.StencilFunc ||
        m_depthStencilDescOld.BackFace.StencilPassOp != m_depthStencilDesc.BackFace.StencilPassOp ||
        m_depthStencilDescOld.BackFace.StencilDepthFailOp != m_depthStencilDesc.BackFace.StencilDepthFailOp ||
        m_depthStencilDescOld.BackFace.StencilFailOp != m_depthStencilDesc.BackFace.StencilFailOp ||
        m_depthStencilDescOld.StencilEnable != m_depthStencilDesc.StencilEnable ||
        m_depthStencilDescOld.DepthWriteMask != m_depthStencilDesc.DepthWriteMask ||
        m_depthStencilDescOld.DepthFunc != m_depthStencilDesc.DepthFunc;
}
namespace
{
    // The same raster fields CreateRasterizerState reads; equal on all of them means interchangeable objects.
    bool SameRasterDesc( const D3D11_RASTERIZER_DESC& left, const D3D11_RASTERIZER_DESC& right )
    {
        return	left.CullMode == right.CullMode &&
            left.FillMode == right.FillMode &&
            left.DepthClipEnable == right.DepthClipEnable &&
            left.FrontCounterClockwise == right.FrontCounterClockwise &&
            left.MultisampleEnable == right.MultisampleEnable &&
            left.ScissorEnable == right.ScissorEnable &&
            left.AntialiasedLineEnable == right.AntialiasedLineEnable &&
            left.DepthBias == right.DepthBias &&
            left.DepthBiasClamp == right.DepthBiasClamp &&
            left.SlopeScaledDepthBias == right.SlopeScaledDepthBias;
    }
}

ID3D11RasterizerState* CD3D1XStateManager::ResolveRasterState( ID3D11Device* dev, const D3D11_RASTERIZER_DESC& desc )
{
    for ( size_t i = 0; i < m_rasterStateCacheCount; ++i )
    {
        if ( m_rasterStateCache[i].pState != nullptr && SameRasterDesc( m_rasterStateCache[i].desc, desc ) )
        {
            m_rasterStateCache[i].pState->AddRef();
            return m_rasterStateCache[i].pState;
        }
    }

    ID3D11RasterizerState* pCreated = nullptr;
    CALL_D3D_API( dev->CreateRasterizerState( &desc, &pCreated ), "Failed to create rasterizer state" );

    const size_t slot = m_rasterStateCacheCount < kRasterStateCacheCapacity
        ? m_rasterStateCacheCount++
        : m_rasterStateCacheNext++ % kRasterStateCacheCapacity;
    // The previous object is dropped through the cache's own reference, so a state the pipeline still holds stays valid.
    if ( m_rasterStateCache[slot].pState != nullptr )
        m_rasterStateCache[slot].pState->Release();
    m_rasterStateCache[slot].desc = desc;
    m_rasterStateCache[slot].pState = pCreated;
    if ( pCreated != nullptr )
        pCreated->AddRef();
    return pCreated;
}

bool CD3D1XStateManager::IsRasterDescRequiresUpdate()
{
    // Every field the create call reads is compared: the raster flush reads only this test, so a field left out never reaches the GPU.
    return	m_rasterDescOld.CullMode != m_rasterDesc.CullMode ||
        m_rasterDescOld.FillMode != m_rasterDesc.FillMode ||
        m_rasterDescOld.DepthClipEnable != m_rasterDesc.DepthClipEnable ||
        m_rasterDescOld.FrontCounterClockwise != m_rasterDesc.FrontCounterClockwise ||
        m_rasterDescOld.MultisampleEnable != m_rasterDesc.MultisampleEnable ||
        m_rasterDescOld.ScissorEnable != m_rasterDesc.ScissorEnable ||
        m_rasterDescOld.AntialiasedLineEnable != m_rasterDesc.AntialiasedLineEnable ||
        m_rasterDescOld.DepthBias != m_rasterDesc.DepthBias ||
        m_rasterDescOld.DepthBiasClamp != m_rasterDesc.DepthBiasClamp ||
        m_rasterDescOld.SlopeScaledDepthBias != m_rasterDesc.SlopeScaledDepthBias;
}
bool CD3D1XStateManager::IsBlendDescRequiresUpdate()
{
    // Every field the create call reads is compared, operation and write mask included; a field left out never reaches the GPU.
    return	m_blendDescOld.RenderTarget[0].SrcBlend != m_blendDesc.RenderTarget[0].SrcBlend ||
        m_blendDescOld.RenderTarget[0].DestBlend != m_blendDesc.RenderTarget[0].DestBlend ||
        m_blendDescOld.RenderTarget[0].BlendOp != m_blendDesc.RenderTarget[0].BlendOp ||
        m_blendDescOld.RenderTarget[0].SrcBlendAlpha != m_blendDesc.RenderTarget[0].SrcBlendAlpha ||
        m_blendDescOld.RenderTarget[0].DestBlendAlpha != m_blendDesc.RenderTarget[0].DestBlendAlpha ||
        m_blendDescOld.RenderTarget[0].BlendOpAlpha != m_blendDesc.RenderTarget[0].BlendOpAlpha ||
        m_blendDescOld.RenderTarget[0].RenderTargetWriteMask != m_blendDesc.RenderTarget[0].RenderTargetWriteMask ||
        m_blendDescOld.RenderTarget[0].BlendEnable != m_blendDesc.RenderTarget[0].BlendEnable;
}

bool CD3D1XStateManager::IsSamplerDescRequiresUpdate()
{
    // MaxAnisotropy is compared for the same reason as every other field: the first anisotropic texture set Filter, and later ones differed only in degree.
    return		m_sampDescOld.AddressU != m_sampDesc.AddressU ||
        m_sampDescOld.AddressV != m_sampDesc.AddressV ||
        m_sampDescOld.AddressW != m_sampDesc.AddressW ||
        m_sampDescOld.Filter != m_sampDesc.Filter ||
        m_sampDescOld.MaxAnisotropy != m_sampDesc.MaxAnisotropy ||
        m_sampDescOld.ComparisonFunc != m_sampDesc.ComparisonFunc ||
        fabs( m_sampDescOld.MipLODBias - m_sampDesc.MipLODBias ) > 0.0001f ||
        fabs( m_sampDescOld.MinLOD - m_sampDesc.MinLOD ) > 0.0001f ||
        fabs( m_sampDescOld.MaxLOD - m_sampDesc.MaxLOD ) > 0.0001f ||
        fabs( m_sampDescOld.BorderColor[0] - m_sampDesc.BorderColor[0] ) > 0.01 ||
        fabs( m_sampDescOld.BorderColor[1] - m_sampDesc.BorderColor[1] ) > 0.01 ||
        fabs( m_sampDescOld.BorderColor[2] - m_sampDesc.BorderColor[2] ) > 0.01 ||
        fabs( m_sampDescOld.BorderColor[3] - m_sampDesc.BorderColor[3] ) > 0.01;
}

bool CD3D1XStateManager::IsViewportRequiresUpdate()
{
    return m_viewport.Height != m_viewportOld.Height ||
        m_viewport.Width != m_viewportOld.Width ||
        m_viewport.TopLeftX != m_viewportOld.TopLeftX ||
        m_viewport.TopLeftY != m_viewportOld.TopLeftY ||
        m_viewport.MaxDepth != m_viewportOld.MaxDepth ||
        m_viewport.MinDepth != m_viewportOld.MinDepth;
}

void CD3D1XStateManager::InvalidateStateCache()
{
    auto context = GET_D3D_CONTEXT;
    context->OMSetBlendState( m_pBlendState, 0, UINT_MAX );
    context->OMSetDepthStencilState( m_pDepthStencilState, m_currentStencilRef );
    context->RSSetState( m_pRasterState );
    context->DSSetSamplers( 0, 1, &m_pSamplerState );
    context->PSSetSamplers( 0, 1, &m_pSamplerState );
    context->PSSetSamplers( 1, 1, &m_pCompSamplerState );
    context->PSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->VSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->HSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->DSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );
    context->CSSetConstantBuffers( 0, 1, &m_pGlobalValuesBuffer );

    m_viewportOld.Width          = -1.0f;
    // A value no raster can hold rather than null: null is a legitimate current raster, so it couldnt force the block to run.
    m_pOldRaster                 = reinterpret_cast<RwRaster *>( -1 );
    m_bRasterDescReqUpdate       = true;
    m_bDepthStencilDescReqUpdate = true;
    m_bBlendDescReqUpdate        = true;
    m_bSampDescReqUpdate         = true;
    m_bTopologyReqUpdate         = true;
    m_bInputLayoutReqUpdate      = true;
    m_bVertexBufferReqUpdate     = true;
    m_bIndexBufferReqUpdate      = true;
    m_bGlobalValuesReqUpdate     = true;
    if ( g_pRenderBuffersMgr )
        g_pRenderBuffersMgr->RebindConstantBuffers();
    FlushStates();
    // FlushStates records the viewport it bound; a caller that restores a zero-viewport pipeline still needs the cache
    // to re-issue the manager's viewport on the next FlushStates.
    m_viewportOld.Width = -1.0f;
    // The device kept its bindings while the external pass ran, so the cache reads them back from the device instead of
    // reporting an empty pipeline. Emptying the cache here would arm a flush that unbinds every render target, and the
    // stage that draws next may rely on the binding it left in place rather than asking for one of its own.
    ID3D11RenderTargetView * liveRenderTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView * liveDepthStencil = nullptr;
    context->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, liveRenderTargets, &liveDepthStencil );
    // The query hands back a reference per view and the cache holds borrowed pointers, so each reference is returned
    // here; keeping it would leak one reference for every invalidation.
    for ( int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++ )
    {
        m_pCurrentRenderTargets[i] = liveRenderTargets[i];
        if ( liveRenderTargets[i] != nullptr )
            liveRenderTargets[i]->Release();
    }
    m_pCurrentDepthStencilView       = liveDepthStencil;
    if ( liveDepthStencil != nullptr )
        liveDepthStencil->Release();
    // The render-target cache and the device agree again, so no render-target re-issue is owed.
    m_bRenderTargetReqUpdate         = false;
}