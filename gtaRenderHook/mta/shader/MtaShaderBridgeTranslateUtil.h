#pragma once

#include <cctype>
#include <string>
#include <vector>

#include "MtaShaderBridge.h"

// The colour-output semantic is written in five places: the two detectors that classify a shader and the three
// sites in the two generators that emit the declaration. Shader semantics compare without case, so a spelling
// changed in one place would stop a detector matching the text a generator beside it produces, and the refusal
// that rests on the match only ever weakens when that happens. Every one of the five reads this name: the detectors
// compare against it, the PSOut generator emits it, and the fixed-function template carries the placeholder below,
// which the synthesis substitutes for it.
constexpr const char* kColorOutputSemantic = "SV_Target";
constexpr const char* kColorOutputSemanticPlaceholder = "@SV_TARGET_SEMANTIC@";

// Shader semantics compare without regard to case, so a generated name is matched the same way in both detectors.
inline bool EqualsIgnoringCase( const char* left, const char* right )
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

inline bool ContainsIgnoringCase( const std::string& text, const std::string& needle )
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

// The D3D9 disassembler prints specials in the old MSVC form, 1.#INF and 1.#IND, which is not a valid HLSL
// literal and makes the whole translation fail to compile. They are rebuilt from their bit patterns instead.
inline std::string BuildD3D9FloatLiteral( const std::string& token )
{
    if ( token.find( '#' ) == std::string::npos )
        return "float(" + token + ")";

    if ( token.find( "INF" ) != std::string::npos )
        return ( !token.empty() && token[0] == '-' ) ? "asfloat(0xFF800000u)" : "asfloat(0x7F800000u)";

    // Indefinite, quiet and signalling NaN all collapse onto the quiet NaN pattern.
    return "asfloat(0x7FC00000u)";
}

// SM2 / SM3 Disassembly to SM4 HLSL Translator
inline std::string TrimWhitespace( const std::string& s )
{
    const size_t a = s.find_first_not_of( " \t\r\n" );
    if ( a == std::string::npos )
        return std::string();
    const size_t b = s.find_last_not_of( " \t\r\n" );
    return s.substr( a, b - a + 1 );
}

inline std::string ToLowerAscii( std::string s )
{
    for ( char& ch : s )
    {
        if ( ch >= 'A' && ch <= 'Z' )
            ch = static_cast<char>( ch - 'A' + 'a' );
    }
    return s;
}

inline std::vector<std::string> SplitOperands( const std::string& s )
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

inline std::string ExpandSwizzle4( std::string swz )
{
    if ( swz.empty() )
        return "xyzw";
    if ( swz.size() > 4 )
        swz.resize( 4 );
    while ( swz.size() < 4 )
        swz.push_back( swz.back() );
    return swz;
}

const char* const kSharedStageStructsHLSL = R"(
struct MtaStageIO
{
    float4 svPos  : SV_Position;
    // 0-7 are TEXCOORD0-7, 8 normal, 9 tangent, 10 binormal, 11 fog, 12 point size. Each gets its own slot so a
    // shader that carries normals and tangents together does not have one overwrite the other.
    float4 tex[13] : TEXCOORD0;
    float4 col[2]  : COLOR0;
};

float4 MtaNrm(float4 a)
{
    float d = dot(a.xyz, a.xyz);
    float f = (d == 0.0f) ? asfloat(0x7F7FFFFFu) : rsqrt(d);
    return float4(a.x * f, a.y * f, a.z * f, a.w * f);
}

float4 MtaSgn(float4 v)
{
    return float4(
        (v.x < 0.0f) ? -1.0f : ((v.x == 0.0f) ? 0.0f : 1.0f),
        (v.y < 0.0f) ? -1.0f : ((v.y == 0.0f) ? 0.0f : 1.0f),
        (v.z < 0.0f) ? -1.0f : ((v.z == 0.0f) ? 0.0f : 1.0f),
        (v.w < 0.0f) ? -1.0f : ((v.w == 0.0f) ? 0.0f : 1.0f));
}
)";

inline std::string BuildVSInputStructHLSL( int vertexFormat )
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
    uint4    alphaMeta;
    float4   tfactor;
    uint4    ffStage0;
    uint4    ffStage1;
    float4   pc[224];
    int4     pi[16];
    uint4    pbMask;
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
