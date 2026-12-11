#include "Globals.hlsl"
#include "GBuffer.hlsl"
#include "GameMath.hlsl"
#include "VolumetricClouds.hlsli"

Texture2D txScreen : register( t0 );
Texture2D txGB1 : register( t1 );
Texture2D txVolumetric : register( t2 );

struct PS_QUAD_IN
{
    float4 vPosition : SV_Position;
    float4 vTexCoord : TEXCOORD0;
};

float4 RenderCloudsPS( PS_QUAD_IN i ) : SV_TARGET
{
    // frac() splits depth across 2 channels, so a bilinear tap across a silhouette decodes to
    // neither. Load the exact texel, the way the ambient occlusion pass reads this buffer.
    uint gbWidth, gbHeight;
    txGB1.GetDimensions( gbWidth, gbHeight );
    int2 gbTexel = clamp( (int2)( i.vTexCoord.xy * float2( gbWidth, gbHeight ) ),
                          int2( 0, 0 ), int2( gbWidth - 1, gbHeight - 1 ) );
    float ViewZ = DecodeFloatRG( txGB1.Load( int3( gbTexel, 0 ) ).zw );
    // No depth is sky, and NaN fails both compares so it lands here too. A sky ray needs past every deck, not fFarClip.
    const bool skyPixel = !( ViewZ > 0 );
    ViewZ = skyPixel ? CLOUD_SKY_DISTANCE : ViewZ;

    const float3 ViewPos = mViewInv[3].xyz;

    float3 WorldPos = DepthToWorldPos( ViewZ, i.vTexCoord.xy ).xyz;
    float3 ViewDir = normalize( WorldPos - ViewPos );

    float Distance = min( length( WorldPos - ViewPos ),
                          skyPixel ? CLOUD_SKY_DISTANCE : fFarClip );

    // vMotionJitter is in NDC, so half the viewport converts it to pixels.
    float Jitter = InterleavedGradientNoise(
        i.vPosition.xy + vMotionJitter.xy * ( 0.5f * float2( fScreenWidth, fScreenHeight ) ) );

    return GatherCloudscape( ViewPos, ViewDir, Distance, Jitter );
}

float4 CloudsCombinePS( PS_QUAD_IN i ) : SV_TARGET
{
    float4 OutLighting;

    float4 ScreenColor = txScreen.Sample( samLinear, i.vTexCoord.xy );
    float4 CloudRadiance = txVolumetric.Sample( samLinear, i.vTexCoord.xy );

    // Premultiplied radiance, coverage in a, so the background scales by what got through and the cloud adds on top.
    OutLighting.rgb = ScreenColor.rgb * ( 1.0f - saturate( CloudRadiance.a ) ) + CloudRadiance.rgb;
    OutLighting.a   = 1;

    return OutLighting;
}