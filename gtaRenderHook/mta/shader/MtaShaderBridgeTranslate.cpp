// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeInternal.h"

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
