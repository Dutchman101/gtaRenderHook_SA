#ifndef VOLUMETRIC_CLOUDS
#define VOLUMETRIC_CLOUDS
#include "Globals.hlsl"

// Fallbacks, the cloud pass defines both. Ceiling is CLOUD_RM_STEPS * ( 2 + 2 * CLOUD_TO_SUN_RM_STEPS ) taps.
#ifndef CLOUD_RM_STEPS
#define CLOUD_RM_STEPS 16
#endif
#ifndef CLOUD_TO_SUN_RM_STEPS
#define CLOUD_TO_SUN_RM_STEPS 4
#endif

#ifndef CLOUD_NOISE_VOLUME
#define CLOUD_NOISE_VOLUME
// Volume is 128^3: rgb are 1 - cellular at 2.0/4.0/8.0, a is fractal Perlin. Body reads .g, erosion .b.
Texture3D    txNoise : register( t3 );
#endif

// Guarded like the rest of the tree, so a second include doesnt redeclare it.
#ifndef SAMLIN
#define SAMLIN
SamplerState samLinear : register( s0 );
#endif

static const float CLOUD_EXTINCTION      = 0.075;          // per metre at unit density
static const float CLOUD_OPACITY_CUTOFF  = 0.004;          // stop here; a half float step at 1.0 is ~0.0005
// Zero coverage tops out the 0..1 coarse channel. Lower leaves every value above the cutoff at
// full density, so a clear sky still draws solid cloud.
static const float CLOUD_BODY_CUTOFF_TOP = 1.00;           // body cutoff at zero coverage
static const float CLOUD_BODY_CUTOFF_LOW = 0.14;           // body cutoff at full coverage
static const float CLOUD_EROSION         = 0.50;

// CLOUD_COARSE_METRES per coarse tile, so drift is authored in metres. The fine octave runs at
// CLOUD_UV_FINE_SCALE and drifts CLOUD_FINE_DRIFT of that, reading as faster detail, not a copy.
static const float CLOUD_COARSE_METRES   = 1900.0;
static const float CLOUD_UV_COARSE       = 1.0 / CLOUD_COARSE_METRES;
static const float CLOUD_UV_FINE_SCALE   = 3.7;
static const float CLOUD_FINE_DRIFT      = 1.9 / CLOUD_UV_FINE_SCALE;
static const float CLOUD_FINE_VERTICAL   = 0.11;           // decorrelates the two octaves in altitude
// Zeroes past CLOUD_EROSION_LOD fine texels a step, where the octave is only noise and the 2nd fetch can go.
static const float CLOUD_EROSION_LOD     = 4.0;
// CloudRendering.cpp builds the volume at this size, nothing cross-checks it.
static const float CLOUD_NOISE_RESOLUTION = 128.0;

// Time wraps at 6e6 ms, advancing 5400 * CloudSpeed whole tiles, so a fractional CloudSpeed jumps per wrap.
static const float CLOUD_WIND_RATE       = 0.0009;
static const float2 CLOUD_SHEAR          = float2( 0.418, -0.247 );   // metres per metre of altitude

static const float CLOUD_HEIGHT_SOFT_BASE = 0.14;          // base softening, fraction of the deck
static const float CLOUD_HEIGHT_SOFT_TOP  = 0.55;          // top fraying, fraction of the deck

// Caps the deck-derived first sun step so the nearest sample stays near 1 / CLOUD_EXTINCTION metres.
static const float CLOUD_LIGHT_STEP_MAX  = 12.0;
static const float CLOUD_LIGHT_GROWTH    = 2.0;
static const float CLOUD_LIGHT_DEPTH_MAX = 8.0;            // stop the sun march past this optical depth

static const float CLOUD_STEP_PER_THICK  = 1.0;            // view step cap, multiples of deck thickness

static const float CLOUD_ALBEDO_WHITEN   = 0.45;
static const float CLOUD_AMBIENT_GAIN    = 0.60;
static const float CLOUD_AMBIENT_LOW     = 0.33;           // horizon weight
static const float CLOUD_AMBIENT_HIGH    = 0.55;           // sky weight
static const float3 CLOUD_INSCATTER_TINT = float3( 0.55, 0.43, 0.33 );
static const float CLOUD_INSCATTER_GAIN  = 0.35;
static const float CLOUD_SILVER_GAIN     = 0.45;
static const float CLOUD_SILVER_POWER    = 10.0;
static const float CLOUD_PHASE_FORWARD   = 0.72;
static const float CLOUD_PHASE_BACKWARD  = -0.30;
static const float CLOUD_PHASE_MIX       = 0.75;

static const float CLOUD_HIGH_DECK_SCALE = 6.0;
static const float CLOUD_HIGH_DECK_DEPTH = 0.35;
static const float CLOUD_HIGH_DECK_COVER = 0.60;
static const float CLOUD_HIGH_DECK_DENS  = 0.40;
static const float CLOUD_HIGH_DECK_UV    = 0.62;
static const float CLOUD_HIGH_DECK_ERODE = 1.6;

// Deck geometry as data, so the marcher can run whichever is nearer first.
struct CloudDeck
{
    float base;
    float top;
    float coverage;
    float density;
    float uvScale;
    float erosion;
};

struct CloudRaySlab
{
    float entry;
    float exit;
    bool  hit;
};

CloudRaySlab CloudSlab( float3 rayOrigin, float3 rayDir, CloudDeck deck )
{
    CloudRaySlab slab;

    // Horizontal ray, so classify by where it sits; dividing by dir.z here would be singular.
    if ( abs( rayDir.z ) < 1e-5f )
    {
        slab.hit   = rayOrigin.z >= deck.base && rayOrigin.z <= deck.top;
        slab.entry = 0.0f;
        slab.exit  = slab.hit ? 1e8f : 0.0f;
        return slab;
    }

    float inverse = 1.0f / rayDir.z;
    float nearT   = ( deck.base - rayOrigin.z ) * inverse;
    float farT    = ( deck.top - rayOrigin.z ) * inverse;

    slab.entry = max( min( nearT, farT ), 0.0f );
    slab.exit  = max( nearT, farT );
    slab.hit   = slab.exit > slab.entry;

    return slab;
}

float CloudHeightProfile( float altitude, CloudDeck deck )
{
    float fraction = saturate( ( altitude - deck.base ) /
                               max( deck.top - deck.base, 1e-3f ) );

    // Narrow floor, wide ceiling: cumulus base is flat, the top frays. Written as 1 - smoothstep
    // because a smoothstep with its first edge above its second is undefined.
    return smoothstep( 0.0f, CLOUD_HEIGHT_SOFT_BASE, fraction ) *
           ( 1.0f - smoothstep( CLOUD_HEIGHT_SOFT_TOP, 1.0f, fraction ) );
}

float CloudDensity( float3 position, float2 windOffsetWorld, float stepLength,
                    CloudDeck deck )
{
    float profile = CloudHeightProfile( position.z, deck );
    if ( profile <= 0.0f )
        return 0.0f;

    // Drift is in metres and each octave scales it, so both decks share a ground speed whatever
    // their uvScale. Shear grows with altitude, else a column reads as a stack of identical slices.
    float2 driftWorld = windOffsetWorld + position.z * CLOUD_SHEAR;
    float3 sampled    = position + float3( driftWorld, 0.0f );

    float4 coarse = txNoise.SampleLevel( samLinear, sampled * deck.uvScale, 0 );

    float cutoff = lerp( CLOUD_BODY_CUTOFF_TOP, CLOUD_BODY_CUTOFF_LOW,
                         saturate( deck.coverage ) );
    float body = saturate( ( coarse.g - cutoff ) / max( 1.0f - cutoff, 1e-3f ) );

    // Nothing survived the cutoff, so the fine octave cant change it. Most rays bail here.
    if ( body <= 0.0f )
        return 0.0f;

    float fineScale = deck.uvScale * CLOUD_UV_FINE_SCALE;
    float fineTexel = 1.0f / ( fineScale * CLOUD_NOISE_RESOLUTION );
    float lod = saturate( ( CLOUD_EROSION_LOD - stepLength / fineTexel ) /
                          ( CLOUD_EROSION_LOD - 1.0f ) );

    if ( lod > 0.0f )
    {
        float3 sampledFine = position + float3( driftWorld * CLOUD_FINE_DRIFT, 0.0f );
        float4 fine = txNoise.SampleLevel( samLinear,
                                           sampledFine * fineScale +
                                               float3( 0.0f, 0.0f, CLOUD_FINE_VERTICAL ), 0 );

        body = saturate( body - ( 1.0f - fine.b ) * deck.erosion * lod );
    }

    return body * profile * deck.density;
}

float CloudPhase( float cosine )
{
    float forward = 1.0f + CLOUD_PHASE_FORWARD * CLOUD_PHASE_FORWARD -
                    2.0f * CLOUD_PHASE_FORWARD * cosine;
    float backward = 1.0f + CLOUD_PHASE_BACKWARD * CLOUD_PHASE_BACKWARD -
                     2.0f * CLOUD_PHASE_BACKWARD * cosine;

    float forwardLobe = ( 1.0f - CLOUD_PHASE_FORWARD * CLOUD_PHASE_FORWARD ) /
                        ( 4.0f * 3.14159265f * pow( max( forward, 1e-4f ), 1.5f ) );
    float backwardLobe = ( 1.0f - CLOUD_PHASE_BACKWARD * CLOUD_PHASE_BACKWARD ) /
                         ( 4.0f * 3.14159265f * pow( max( backward, 1e-4f ), 1.5f ) );

    float mixed = lerp( forwardLobe, backwardLobe, CLOUD_PHASE_MIX );

    // Silver rim for a sun behind the deck. Added, not blended, so the ray average keeps it.
    return mixed + pow( saturate( cosine ), CLOUD_SILVER_POWER ) * CLOUD_SILVER_GAIN;
}

float3 CloudSunTransmittance( float3 position, float3 sunDir, float2 windOffsetWorld,
                              CloudDeck deck )
{
    float depth = 0.0f;

    // reach / series puts the series across exactly the deck. CLOUD_LIGHT_STEP_MAX then caps the first
    // step near 1 mean free path, or the nearest sample reads clear and the whole slab lights up.
    float reach  = max( deck.top - deck.base, 1.0f );
    float series = ( pow( CLOUD_LIGHT_GROWTH, (float)CLOUD_TO_SUN_RM_STEPS ) - 1.0f ) /
                   ( CLOUD_LIGHT_GROWTH - 1.0f );
    float step   = min( reach / max( series, 1.0f ), CLOUD_LIGHT_STEP_MAX );

    for ( int i = 0; i < CLOUD_TO_SUN_RM_STEPS; i++ )
    {
        position += sunDir * step;
        depth += CloudDensity( position, windOffsetWorld, step, deck ) * step;

        // exp( -8 ) is ~3e-4 in every channel, so the rest of the series cant move the result.
        if ( depth * CLOUD_EXTINCTION > CLOUD_LIGHT_DEPTH_MAX )
            break;

        step *= CLOUD_LIGHT_GROWTH;
    }

    float3 direct = exp( -depth * CLOUD_EXTINCTION );

    // Bounce light reads as tinted by the medium, so blend to a fixed warm tint rather than let a
    // per channel extinction turn a thick deck blue.
    return saturate( lerp( direct, CLOUD_INSCATTER_TINT,
                           saturate( CLOUD_INSCATTER_GAIN * ( 1.0f - direct ) ) ) );
}

void MarchDeck( float3 rayOrigin, float3 rayDir, CloudDeck deck, CloudRaySlab slab,
                float2 windOffsetWorld, float3 sunDir, float phase, float3 sunRadiance,
                float3 albedo, float jitter, inout float transmittance,
                inout float3 scattered )
{
    // The caller already clipped to the scene, so this only rejects a miss or a fully cut deck.
    if ( !slab.hit || slab.exit <= slab.entry )
        return;

    // Uniform steps over a fixed count are cheaper than growing them and always reach the far end.
    // The cap stops a grazing ray spreading 16 samples over km; it only binds below ~3.6 degrees.
    float step = min( ( slab.exit - slab.entry ) / max( (float)CLOUD_RM_STEPS, 1.0f ),
                      ( deck.top - deck.base ) * CLOUD_STEP_PER_THICK );
    float travel = slab.entry + jitter * step;

    float thickness = max( deck.top - deck.base, 1.0f );

    for ( int i = 0; i < CLOUD_RM_STEPS && transmittance > CLOUD_OPACITY_CUTOFF; i++ )
    {
        float3 position = rayOrigin + rayDir * travel;
        float density = CloudDensity( position, windOffsetWorld, step, deck );

        if ( density > 0.0f )
        {
            float  extinction = density * CLOUD_EXTINCTION;
            float  clear = exp( -extinction * step );
            float3 sunlight = CloudSunTransmittance( position, sunDir, windOffsetWorld, deck );

            float  altitude = saturate( ( position.z - deck.base ) / thickness );
            float3 ambient = lerp( vHorizonCol.rgb * CLOUD_AMBIENT_LOW,
                                   vSkyLightCol.rgb * CLOUD_AMBIENT_HIGH, altitude );

            // The albedo is the medium tint, so it belongs on both terms.
            float3 radiance = ( sunRadiance * sunlight * phase +
                                ambient * CLOUD_AMBIENT_GAIN ) * albedo;

            scattered += transmittance * radiance * ( 1.0f - clear );
            transmittance *= clear;
        }

        travel += step;
    }
}

float4 GatherCloudscape( float3 rayOrigin, float3 rayDir, float sceneDistance,
                         float jitter )
{
    float4 result = float4( 0.0f, 0.0f, 0.0f, 0.0f );

    // Either nothing is configured or the deck is collapsed; both mean a clear sky.
    if ( CloudCoverage <= 0.001f || CloudEndHeight <= CloudStartHeight + 1.0f )
        return result;

    CloudDeck lowDeck;
    lowDeck.base     = CloudStartHeight;
    lowDeck.top      = CloudEndHeight;
    lowDeck.coverage = CloudCoverage;
    lowDeck.density  = 1.0f;
    lowDeck.uvScale  = CLOUD_UV_COARSE;
    lowDeck.erosion  = CLOUD_EROSION;

    CloudDeck highDeck;
    // max() keeps this deck clear of the cumulus top. A small CloudStartHeight would otherwise nest
    // the 2 fields and darken the same pixels twice.
    highDeck.base     = max( CloudStartHeight * CLOUD_HIGH_DECK_SCALE,
                             CloudEndHeight + 1.0f );
    highDeck.top      = highDeck.base +
                        ( CloudEndHeight - CloudStartHeight ) * CLOUD_HIGH_DECK_DEPTH;
    highDeck.coverage = saturate( CloudCoverage * CLOUD_HIGH_DECK_COVER );
    highDeck.density  = lowDeck.density * CLOUD_HIGH_DECK_DENS;
    highDeck.uvScale  = lowDeck.uvScale * CLOUD_HIGH_DECK_UV;
    highDeck.erosion  = CLOUD_EROSION * CLOUD_HIGH_DECK_ERODE;

    // Offset is built in world metres so each octave can scale it. Divided by a floored length
    // because CWeather::WindDir arrives here unnormalised.
    float2 windDir = float2( WindDir.x, WindDir.y );
    float2 windOffsetWorld = windDir / max( length( windDir ), 1e-4f ) *
                             ( Time * CLOUD_WIND_RATE * CLOUD_COARSE_METRES *
                               max( CloudSpeed, 0.0f ) );

    // Floored length instead of normalize, so a zero sun vector cant put NaN in the sky colour.
    float3 sunDir      = vSunLightDir.xyz /
                         max( length( vSunLightDir.xyz ), 1e-4f );
    // vSunColor.a is the disc alpha at 4.5, so daylight comes from vSunLightDir.w, already the 0..1.
    float  sunAmount   = saturate( vSunLightDir.w );
    float3 sunRadiance = vSunColor.rgb * sunAmount;

    CloudRaySlab lowSlab  = CloudSlab( rayOrigin, rayDir, lowDeck );
    CloudRaySlab highSlab = CloudSlab( rayOrigin, rayDir, highDeck );

    lowSlab.exit  = min( lowSlab.exit, sceneDistance );
    highSlab.exit = min( highSlab.exit, sceneDistance );

    // The veil sits above the cumulus so it shadows them, and a march inside a deck never sees the
    // other. 1 probe is enough: sunlight travels 36 m, the default decks are 800 m apart.
    float3 veilShadow = float3( 1.0f, 1.0f, 1.0f );
    if ( sunDir.z > 0.0f && lowSlab.hit && lowSlab.exit > lowSlab.entry )
    {
        // Dividing by sun.z turns height and thickness into ray distances. Keep the floor tiny, or
        // the veil gets sampled from the wrong point and under-integrates.
        float3 lowEntry  = rayOrigin + rayDir * lowSlab.entry;
        float  midHeight = 0.5f * ( highDeck.base + highDeck.top );
        float  sunDirZ   = max( sunDir.z, 1e-4f );
        float  climb     = ( midHeight - lowEntry.z ) / sunDirZ;

        if ( climb > 0.0f )
        {
            float  veilPath = ( highDeck.top - highDeck.base ) / sunDirZ;
            float3 probePos = float3( lowEntry.xy + sunDir.xy * climb, midHeight );
            float  veilDensity = CloudDensity( probePos, windOffsetWorld, veilPath, highDeck );
            veilShadow = exp( -veilDensity * veilPath * CLOUD_EXTINCTION );
        }
    }

    CloudDeck    first      = lowDeck;
    CloudDeck    second     = highDeck;
    CloudRaySlab firstSlab  = lowSlab;
    CloudRaySlab secondSlab = highSlab;
    float3       sunFirst   = sunRadiance * veilShadow;
    float3       sunSecond  = sunRadiance;

    if ( highSlab.hit && ( !lowSlab.hit || highSlab.entry < lowSlab.entry ) )
    {
        first      = highDeck;
        second     = lowDeck;
        firstSlab  = highSlab;
        secondSlab = lowSlab;
        sunFirst   = sunRadiance;
        sunSecond  = sunRadiance * veilShadow;
    }

    // Pushed towards white so a warm sunset tints the deck instead of turning it into fog.
    float3 albedo = lerp( saturate( CloudsColor.rgb ), float3( 1.0f, 1.0f, 1.0f ),
                          CLOUD_ALBEDO_WHITEN );

    float  phase = CloudPhase( dot( rayDir, sunDir ) );
    float  transmittance = 1.0f;
    float3 scattered = float3( 0.0f, 0.0f, 0.0f );

    MarchDeck( rayOrigin, rayDir, first, firstSlab, windOffsetWorld, sunDir,
               phase, sunFirst, albedo, jitter, transmittance, scattered );

    // Half a step later so the 2 jitter patterns dont line up into banding. Wrapped, since an
    // unwrapped 0.5..1.5 would push the last sample past the slab.
    MarchDeck( rayOrigin, rayDir, second, secondSlab, windOffsetWorld, sunDir,
               phase, sunSecond, albedo, frac( jitter + 0.5f ), transmittance, scattered );

    if ( transmittance >= 0.999f )
        return result;

    // Colour and coverage ride separately so the combine stays 1 lerp, and the early return above
    // keeps the divisor at 0.001 or more.
    result.rgb = scattered / ( 1.0f - transmittance );
    result.a   = saturate( 1.0f - transmittance );

    return result;
}

#endif // VOLUMETRIC_CLOUDS
