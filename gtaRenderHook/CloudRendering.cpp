#include "stdafx.h"
#include <algorithm>
#include <cstdio>
#include <DirectXPackedVector.h>
#include "CloudRendering.h"
#include "D3D1X3DTexture.h"
#include "D3D1XShader.h"
#include "D3D1XShaderDefines.h"
#include "FastNoiseSIMD.h"
#include "D3D1XStateManager.h"
#include "D3D1XTextureMemoryManager.h"
#include "CDebug.h"
#include <game_sa\CWeather.h>
#include "FullscreenQuad.h"
#include "RwRenderEngine.h"
#include <game_sa\CScene.h>
#include <game_sa\CTimeCycle.h>
#include <game_sa\CTimer.h>
#include "D3DRenderer.h"
#include "LightManager.h"

namespace
{
// The engine keeps these terms in 0..1 and the shaders multiply them by fixed coefficents, so a value
// outside that range arrives as a density nothing downstream bounds: the atmosphere density alone is 3.0 plus
// sandstorm times 7. One rule for all of them keeps them from drifting apart.
constexpr float kMinUnitRange = 0.0f;
constexpr float kMaxUnitRange = 1.0f;

// A term outside the range the shaders were written for, including one that is not a number.
template <typename T> bool IsOutOfUnitRange( T value )
{
    const auto asFloat = static_cast<float>( value );
    return !( asFloat >= kMinUnitRange && asFloat <= kMaxUnitRange );
}

template <typename T> float ClampUnit( T value )
{
    const auto asFloat = static_cast<float>( value );
    // A value that is not a number fails both comparisons and std::clamp would pass it straight through,
    // so it is mapped to the low end here rather than reaching the buffer as something that is not a number.
    if ( !( asFloat >= kMinUnitRange ) )
        return kMinUnitRange;
    return std::clamp( asFloat, kMinUnitRange, kMaxUnitRange );
}

// One flag per term, because each term leaving the range is its own broken state and a flag over the whole
// group would let whichever term went out first hide the rest.
bool g_bReportedWeatherFoggyness = false;
bool g_bReportedWeatherRain      = false;
bool g_bReportedWeatherWetRoads  = false;
bool g_bReportedWeatherSandstorm = false;
bool g_bReportedCloudCoverage    = false;

// Bounds into 0..1, returns what to store so buffer and report agree, and sets its flag before building the text.
template <typename T>
float ClampUnitOnce( bool &alreadyReported, const char *block, const char *term, T value )
{
    const float bounded = ClampUnit( value );
    if ( IsOutOfUnitRange( value ) && !alreadyReported )
    {
        alreadyReported = true;
        char message[128] = {};
        std::snprintf( message, sizeof( message ), "%s: %s=%.9g is outside 0..1, served %.9g.", block, term,
                       static_cast<double>( value ), static_cast<double>( bounded ) );
        g_pDebug->printError( message );
    }
    return bounded;
}
} // namespace

CD3D1XShader *CCloudRendering::m_pRenderCloudsPS         = nullptr;
CD3D1XShader *CCloudRendering::m_pVolumetricCombinePS          = nullptr;
RwRaster *    CCloudRendering::m_pCloudsRaster         = nullptr;
RwRaster *    CCloudRendering::m_pNoise3DRaster     = nullptr;
CD3D1XConstantBuffer<CBCloudRendering> *CCloudRendering::m_pCloudRenderingCB =
    nullptr;
CD3D1XConstantBuffer<CBWeatherState> *CCloudRendering::m_pWeatherCB = nullptr;
bool                            CCloudRendering::m_bRequiresReloading = false;
CloudRenderingSettingsBlock gCloudRenderingSettings;
void CCloudRendering::Init()
{
    m_pRenderCloudsPS = new CD3D1XPixelShader(
        "shaders/CloudRendering.hlsl", "RenderCloudsPS",
        &gCloudRenderingSettings.m_ShaderDefineList );
    m_pVolumetricCombinePS = new CD3D1XPixelShader(
        "shaders/CloudRendering.hlsl", "CloudsCombinePS",
        &gCloudRenderingSettings.m_ShaderDefineList );
    float renderingScale =
        gCloudRenderingSettings.GetFloat( "CloudsRenderingScale" );
    m_pCloudsRaster =
        RwRasterCreate( ( RwInt32 )( RsGlobal.maximumWidth * renderingScale ),
                        ( RwInt32 )( RsGlobal.maximumHeight * renderingScale ),
                        32, rwRASTERTYPECAMERATEXTURE | rwRASTERFORMAT1555 );
    // Out of memory yields null and the pass already reports that every frame, so bail before the volume is built.
    if ( m_pCloudsRaster == nullptr )
        return;
    // Volume cloud generation
    GenerateCloudsTexture();

    m_pCloudRenderingCB = new CD3D1XConstantBuffer<CBCloudRendering>();
    m_pWeatherCB        = new CD3D1XConstantBuffer<CBWeatherState>();
    gCloudRenderingSettings.m_aShaderPointers.push_back( m_pRenderCloudsPS );
    gCloudRenderingSettings.m_aShaderPointers.push_back(
        m_pVolumetricCombinePS );
    gDebugSettings.DebugRenderTargetList.push_back( m_pCloudsRaster );
}

void CCloudRendering::Shutdown()
{
    // Both lists outlive this call, the shader reload and the debug draw walk them, so entries come off first.
    auto &shaderPointers = gCloudRenderingSettings.m_aShaderPointers;
    shaderPointers.erase( std::remove( shaderPointers.begin(), shaderPointers.end(), m_pRenderCloudsPS ),
                          shaderPointers.end() );
    shaderPointers.erase( std::remove( shaderPointers.begin(), shaderPointers.end(), m_pVolumetricCombinePS ),
                          shaderPointers.end() );
    auto &debugTargets = gDebugSettings.DebugRenderTargetList;
    debugTargets.erase( std::remove( debugTargets.begin(), debugTargets.end(), m_pCloudsRaster ),
                        debugTargets.end() );

    delete m_pCloudRenderingCB;
    delete m_pWeatherCB;
    delete m_pRenderCloudsPS;
    delete m_pVolumetricCombinePS;
    if ( m_pCloudsRaster )
        RwRasterDestroy( m_pCloudsRaster );
    if ( m_pNoise3DRaster )
        RwRasterDestroy( m_pNoise3DRaster );

    // The handles outlive this call, so they are cleared here rather than left set to memory that was just released. A
    // second shutdown then releases nothing, and the reload path sees the same absent handles it sees before setup.
    m_pCloudRenderingCB = nullptr;
    m_pWeatherCB        = nullptr;
    m_pRenderCloudsPS   = nullptr;
    m_pVolumetricCombinePS = nullptr;
    m_pCloudsRaster     = nullptr;
    m_pNoise3DRaster    = nullptr;
}

void CCloudRendering::UpdateWeatherState()
{
    // The buffer is created in Init and cleared in Shutdown, and this runs from the render path, so the only
    // way to arrive without one is a frame drawn inside that window. Leaving the last bound state alone there
    // costs a frame of stale weather instead of a fault.
    if ( m_pWeatherCB == nullptr )
        return;

    m_pWeatherCB->data.Foggyness =
        ClampUnitOnce( g_bReportedWeatherFoggyness, "Weather block", "Foggyness", CWeather::Foggyness );
    m_pWeatherCB->data.Rain =
        ClampUnitOnce( g_bReportedWeatherRain, "Weather block", "Rain", CWeather::Rain );
    m_pWeatherCB->data.WetRoads =
        ClampUnitOnce( g_bReportedWeatherWetRoads, "Weather block", "WetRoads", CWeather::WetRoads );
    m_pWeatherCB->data.Sandstorm =
        ClampUnitOnce( g_bReportedWeatherSandstorm, "Weather block", "Sandstorm", CWeather::Sandstorm );
    m_pWeatherCB->Update();
    // Bound once per frame from the start of the deferred output rather than from the cloud pass, so that a
    // flavour shader set reading these terms in any later pass sees the current frame's values. This tree
    // declares the block and reads none of it, so here the binding changes nothing. b11 is the register
    // Globals.hlsl gives cbuffer WeatherState, and no other buffer uses it.
    g_pStateMgr->SetConstantBufferPS( m_pWeatherCB, 11 );
}

void CCloudRendering::UpdateCloudState()
{
    // Written once per frame from the top of the deferred output rather than from the cloud pass, because the
    // cloud pass sits behind a toggle and a flavour shader set can read members of this block from a pass that
    // runs while the toggle is off. This tree reads the block only from the cloud pass, so the write is inert
    // here. b12 is the register Globals.hlsl gives cbuffer Clouds, and the cloud pass also binds the same block
    // to b10 for sets that declare that slot.
    if ( m_pCloudRenderingCB == nullptr )
        return;

    m_pCloudRenderingCB->data.CloudCoverage =
        ClampUnitOnce( g_bReportedCloudCoverage, "Cloud block", "CloudCoverage", CWeather::CloudCoverage );
    m_pCloudRenderingCB->data.CloudsColor[0] =
        CTimeCycle::m_CurrentColours.m_nFluffyCloudsBottomRed / 255.0f;
    m_pCloudRenderingCB->data.CloudsColor[1] =
        CTimeCycle::m_CurrentColours.m_nFluffyCloudsBottomGreen / 255.0f;
    m_pCloudRenderingCB->data.CloudsColor[2] =
        CTimeCycle::m_CurrentColours.m_nFluffyCloudsBottomBlue / 255.0f;
    // rgb only; the float4 stays whole to keep the 4 scalars behind it at byte 32, where Globals.hlsl puts them.
    m_pCloudRenderingCB->data.CloudStartHeight = 
        gCloudRenderingSettings.GetFloat( "CloudStartHeight" );
    m_pCloudRenderingCB->data.CloudEndHeight =
        gCloudRenderingSettings.GetFloat( "CloudEndHeight" );
    m_pCloudRenderingCB->data.CloudSpeed =
        gCloudRenderingSettings.GetFloat( "CloudSpeed" );
    // The two layer heights are configuration, not engine state: this buffer carries them verbatim. A tree that
    // divides by their separation and a tree that reads them as an animation-phase offset both get the configured
    // value, and neither is rewritten here.
    
    m_pCloudRenderingCB->data.WindDirX = CWeather::WindDir.x;
    m_pCloudRenderingCB->data.WindDirY = CWeather::WindDir.y;
    m_pCloudRenderingCB->data.WindDirZ = CWeather::WindDir.z;
    // Wrap must land on whole tiles for all 4 octaves; the 0.62 * 1.9 one is 589/500, so CloudSpeed must be whole.
    constexpr auto time_interval       = 500.0f / 0.00002f;
    if ( m_pCloudRenderingCB->data.Time < time_interval )
        m_pCloudRenderingCB->data.Time += CTimer::ms_fTimeStep;
    else
        m_pCloudRenderingCB->data.Time = m_pCloudRenderingCB->data.Time -
                                         time_interval + CTimer::ms_fTimeStep;
    
    m_pCloudRenderingCB->Update();

    g_pStateMgr->SetConstantBufferPS( m_pCloudRenderingCB, 12 );
}

bool CCloudRendering::RenderVolumetricEffects( RwRaster *normalsDepth,
                                               RwRaster *from, RwRaster *to )
{
    // The caller blits this pass's target unconditionally, so it adopts that target only when this returns
    // true. Reporting the refusal leaves the caller on the pass that wrote its output this frame. Both rasters
    // and both shaders are created in Init, and a creation that fails leaves its handle null for the rest of
    // the session, so every handle the draws below dereference is checked here and a success verdict means
    // this pass wrote its target. A shader that failed to compile keeps its object but binds no stage, and a
    // draw with no pixel shader writes nothing, so the compile result is checked for the same reason. The
    // cloud constant buffer is left out of this gate because UpdateCloudState owns it. The bind below guards it
    // on its own, and Init creates it alongside the rasters this gate already checks, so it is present whenever
    // the gate passes.
    if ( m_pCloudsRaster == nullptr || m_pNoise3DRaster == nullptr ||
         m_pRenderCloudsPS == nullptr || m_pVolumetricCombinePS == nullptr ||
         !m_pRenderCloudsPS->IsValid() || !m_pVolumetricCombinePS->IsValid() )
    {
        // Each reason leads somewhere different, so each one names itself instead of sharing one message that
        // would read as covering the rest. printError keeps one line per distinct message per run, so a
        // resource that was never created does not repeat every frame.
        if ( m_pCloudsRaster == nullptr )
            g_pDebug->printError( "Cloud pass skipped: the cloud raster was not created." );
        else if ( m_pNoise3DRaster == nullptr )
            g_pDebug->printError( "Cloud pass skipped: the noise texture was not created." );
        else if ( m_pRenderCloudsPS == nullptr )
            g_pDebug->printError( "Cloud pass skipped: the cloud raymarch shader is absent." );
        else if ( m_pVolumetricCombinePS == nullptr )
            g_pDebug->printError( "Cloud pass skipped: the cloud combine shader is absent." );
        else if ( !m_pRenderCloudsPS->IsValid() )
            g_pDebug->printError( "Cloud pass skipped: the cloud raymarch shader did not compile." );
        else
            g_pDebug->printError( "Cloud pass skipped: the cloud combine shader did not compile." );
        return false;
    }
    // The buffer already sits on b12; this pass wants it on b10 too, so fetch the light array that b10 holds first,
    // then put it back, since the setter cant take null and b10 would otherwise be left holding the cloud buffer.
    auto light_buffer = CLightManager::GetBuffer();
    if ( m_pCloudRenderingCB != nullptr && light_buffer != nullptr )
        g_pStateMgr->SetConstantBufferPS( m_pCloudRenderingCB, 10 );
    // First render all volumetric lighting(sun light, volume streetlights,
    // clouds etc.)
    g_pRwCustomEngine->SetRenderTargets( &m_pCloudsRaster, nullptr, 1 );
    g_pStateMgr->FlushRenderTargets();
    g_pStateMgr->SetRaster( normalsDepth, 1 );
    g_pStateMgr->SetTextureAdressUV(
        RwTextureAddressMode::rwTEXTUREADDRESSWRAP );
    g_pStateMgr->SetRaster( m_pNoise3DRaster, 3 );

    m_pRenderCloudsPS->Set();
    CFullscreenQuad::Draw();
    // Than combine them with
    g_pRwCustomEngine->SetRenderTargets( &to, nullptr, 1 );
    g_pStateMgr->FlushRenderTargets();
    g_pStateMgr->SetRaster( from );
    g_pStateMgr->SetRaster( m_pCloudsRaster, 2 );
    m_pVolumetricCombinePS->Set();

    CFullscreenQuad::Draw();

    g_pStateMgr->SetRaster( nullptr );
    g_pStateMgr->SetRaster( nullptr, 1 );
    g_pStateMgr->SetRaster( nullptr, 2 );
    g_pStateMgr->SetRaster( nullptr, 3 );

    if ( light_buffer != nullptr )
        g_pStateMgr->SetConstantBufferPS( light_buffer, 10 );

    return true;
}

void CCloudRendering::QueueTextureReload() {
    CRwD3D1XEngine *dxEngine = (CRwD3D1XEngine *)g_pRwCustomEngine;

    if ( m_bRequiresReloading || dxEngine->m_bScreenSizeChanged )
    {
        float renderingScale =
            gCloudRenderingSettings.GetFloat( "CloudsRenderingScale" );
        // A raster that was never created has no size to change, and the screen size change that reaches here is the same
        // one that can make creation fail. The reload pass runs on its own and clears nothing this call owns, so skipping
        // the queue here leaves it with no entry to process for this effect and nothing left holding a stale size.
        if ( m_pCloudsRaster == nullptr )
            return;

        m_pCloudsRaster->width =
            (int)( RsGlobal.maximumWidth * renderingScale );
        m_pCloudsRaster->height =
            (int)( RsGlobal.maximumHeight * renderingScale );
        dxEngine->m_pRastersToReload.push_back( m_pCloudsRaster );
    }
}

void CCloudRendering::GenerateCloudsTexture() {
    // The 555 token maps to R16G16_FLOAT, 2 halves a texel, so 8 MB resident; 565 would be rgba32 at 32 MB.
    m_pNoise3DRaster = RwRasterCreate(
        128, 128, 128, ( rwRASTERTYPECAMERATEXTURE + 1 ) | rwRASTERFORMAT555 );
    // The lookup below is an offset added to the raster, so a raster that was not created is not a null to compare
    // against afterwards, and the texture would be written into the space just past the null address.
    if ( m_pNoise3DRaster == nullptr )
        return;
    auto raster_impl = GetD3D1XRaster( m_pNoise3DRaster );

    // Nothing here sets the defaults this remap depends on: seed 1337, frequency 0.01, plain distance return, 0.45 jitter.
    std::vector<uint16_t> pixel_array;
    pixel_array.resize( 128 * 128 * 128 * 2 );
    FastNoiseSIMD *noise_gen = FastNoiseSIMD::NewFastNoiseSIMD();
    float *bodySet =
        noise_gen->GetCellularSet( 0, 0, 0, 128, 128, 128, 4.0F );
    float *erosionSet =
        noise_gen->GetCellularSet( 0, 0, 0, 128, 128, 128, 8.0F );
    // Each set is 8 MB; the library writes through the pointer while filling, so a failed alloc faults in the call.
    if ( bodySet == nullptr || erosionSet == nullptr )
    {
        FastNoiseSIMD::FreeNoiseSet( bodySet );
        FastNoiseSIMD::FreeNoiseSet( erosionSet );
        delete noise_gen;
        // The gate reads the raster alone, so releasing it is what makes the volume report as missing.
        RwRasterDestroy( m_pNoise3DRaster );
        m_pNoise3DRaster = nullptr;
        return;
    }
    // x picks the slice and z runs fastest, so the volume reads back mirrored in x and z; safe only while both fields are cubes.
    size_t idx = 0;
    for ( size_t x = 0; x < 128; x++ )
    {
        for ( size_t y = 0; y < 128; y++ )
        {
            size_t y_slice_offset = 128 * 128 * x;
            for ( size_t z = 0; z < 128; z++ )
            {
                size_t voxel       = ( y_slice_offset + 128 * y + z ) * 2;
                pixel_array[voxel] = DirectX::PackedVector::XMConvertFloatToHalf( bodySet[idx] );
                pixel_array[voxel + 1] =
                    DirectX::PackedVector::XMConvertFloatToHalf( erosionSet[idx] );
                idx++;
            }
        }
    }
    FastNoiseSIMD::FreeNoiseSet( bodySet );
    FastNoiseSIMD::FreeNoiseSet( erosionSet );
    delete noise_gen;

    constexpr UINT kNoiseTexelBytes = sizeof( uint16_t ) * 2;
    D3D11_SUBRESOURCE_DATA texture_data{};
    texture_data.pSysMem          = pixel_array.data();
    texture_data.SysMemPitch      = 128 * kNoiseTexelBytes;
    texture_data.SysMemSlicePitch = 128 * 128 * kNoiseTexelBytes;
    auto *noise_texture = new CD3D1X3DTexture( m_pNoise3DRaster, &texture_data );
    // No view still passes the gate and reads as zero density, which clears the clouds, so drop it before AddNew.
    if ( noise_texture->GetShaderResourceView() == nullptr )
    {
        g_pDebug->printError( "Cloud pass skipped: the noise volume has no shader resource view." );
        delete noise_texture;
        RwRasterDestroy( m_pNoise3DRaster );
        m_pNoise3DRaster = nullptr;
        return;
    }
    raster_impl->resourse = noise_texture;

    CD3D1XTextureMemoryManager::AddNew( raster_impl->resourse );
}

void CloudRenderingSettingsBlock::Load( const tinyxml2::XMLDocument &doc ) 
{
    SettingsBlock::Load( doc );
    // AddDefine appends, so a load that follows a reload would leave the previous pair ahead of this one.
    m_ShaderDefineList.Reset();
    m_ShaderDefineList.AddDefine(
        "CLOUD_RM_STEPS", std::to_string( gCloudRenderingSettings.GetUInt(
                              "CloudsRaymarchingSteps" ) ) );
    m_ShaderDefineList.AddDefine(
        "CLOUD_TO_SUN_RM_STEPS", std::to_string( gCloudRenderingSettings.GetUInt(
                              "SunRaymarchingSteps" ) ) );
    
}

void TW_CALL ReloadCloudShadersCallBack( void *value )
{
    gCloudRenderingSettings.m_bShaderReloadRequired = true;
    gCloudRenderingSettings.m_ShaderDefineList.Reset();
    gCloudRenderingSettings.m_ShaderDefineList.AddDefine(
        "CLOUD_RM_STEPS",
        std::to_string( gCloudRenderingSettings.GetUInt(
                              "CloudsRaymarchingSteps" ) ) );
    gCloudRenderingSettings.m_ShaderDefineList.AddDefine(
        "CLOUD_TO_SUN_RM_STEPS",
        std::to_string(
            gCloudRenderingSettings.GetUInt( "SunRaymarchingSteps" ) ) );
}
void TW_CALL ReloadCloudTexturesCallBack( void *value )
{
    CCloudRendering::m_bRequiresReloading = true;
}

void CloudRenderingSettingsBlock::InitGUI( TwBar *mainBar )
{
    SettingsBlock::InitGUI( mainBar );
    TwAddButton( mainBar, "Reload cloud shaders", ReloadCloudShadersCallBack,
                 nullptr,
                 "group=CloudRendering" );
    TwAddButton( mainBar, "Reload cloud textures", ReloadCloudTexturesCallBack,
                 nullptr,
                 "group=CloudRendering" );
}
