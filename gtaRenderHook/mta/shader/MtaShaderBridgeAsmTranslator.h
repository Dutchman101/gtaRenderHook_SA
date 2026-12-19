#pragma once

#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "MtaShaderBridge.h"
#include "MtaShaderBridgeTranslateUtil.h"

struct AsmTranslatorState
{
    bool isPixelShader = false;
    int  shaderMajor = 2;
    int  vertexFormat = 0;
    bool usesAddressReg = false;
    bool usesVPos = false;
    bool usesVFace = false;
    bool writesDepth = false;
    // Bit N is set when the D3D9 body writes oCN, so the generated PSOut only declares the extra render targets
    // the shader actually fills.
    unsigned writesColorMask = 0;
    MtaShaderConstantUsage constantUsage;
    int  branchDepth = 0;
    // HLSL expression for the innermost active D3D9 loop counter (aL), or empty outside loop/endloop.
    std::string loopCounterExpr;

    enum class ESamplerKind { S2D = 0, SCube = 1, SVolume = 2 };
    ESamplerKind samplerKinds[16]{};
    bool         samplerUsed[16]{};

    // Semantic map for SM3 VS/PS numbered vN / oN registers.
    std::unordered_map<int, std::string> vsInSemantic;  // vN -> HLSL expr
    std::unordered_map<int, std::string> vsOutTarget;   // oN -> MtaStageIO member
    std::unordered_map<int, std::string> psInSemantic;  // vN -> HLSL expr

    std::unordered_map<int, std::string> defFloatConsts; // cN -> float4(...)
    std::unordered_map<int, std::string> defIntConsts;   // iN -> int4(...)
    std::unordered_map<int, std::string> defBoolConsts;  // bN -> bool

    int tempCounter = 0;
    std::string NextTmp() { return "_t" + std::to_string( tempCounter++ ); }

    std::string MapSemanticExprVS( const std::string& semUpper, int idx ) const
    {
        if ( semUpper == "POSITION" || semUpper == "POSITIONT" )
        {
            if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
                return "_skinPos";
            return "float4(i.pos, 1.0f)";
        }
        if ( semUpper == "NORMAL" )
        {
            if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
                return "float4(_skinNormal, 0.0f)";
            return "float4(i.normal, 0.0f)";
        }
        if ( semUpper == "COLOR" )
        {
            if ( idx == 0 )
                return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Im3D ) ) ? "i.color.zyxw" : "i.color";
            return "float4(1.0f, 1.0f, 1.0f, 1.0f)";
        }
        if ( semUpper == "TEXCOORD" )
        {
            if ( idx == 0 ) return "float4(i.tex0, 0.0f, 0.0f)";
            if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) )
            {
                if ( idx == 1 ) return "float4(i.tex1, 0.0f)";
                if ( idx == 2 ) return "float4(i.tex2, 0.0f)";
            }
            return "float4(0.0f, 0.0f, 0.0f, 0.0f)";
        }
        if ( semUpper == "TANGENT" )
            return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) ) ? "float4(i.tex1, 0.0f)" : "float4(1.0f, 0.0f, 0.0f, 0.0f)";
        if ( semUpper == "BINORMAL" )
            return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Simple ) ) ? "float4(i.tex2, 0.0f)" : "float4(0.0f, 1.0f, 0.0f, 0.0f)";
        if ( semUpper == "BLENDWEIGHT" )
            return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) ) ? "i.weights" : "float4(1.0f, 0.0f, 0.0f, 0.0f)";
        if ( semUpper == "BLENDINDICES" )
            return ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) ) ? "float4(i.bones)" : "float4(0.0f, 0.0f, 0.0f, 0.0f)";
        return "float4(0.0f, 0.0f, 0.0f, 0.0f)";
    }

    std::string MapStageField( const std::string& semUpper, int idx ) const
    {
        if ( semUpper == "POSITION" || semUpper == "POSITIONT" )
            return "o.svPos";
        if ( semUpper == "COLOR" )
        {
            const int clamped = ( idx >= 0 && idx < 2 ) ? idx : 0;
            return "o.col[" + std::to_string( clamped ) + "]";
        }
        if ( semUpper == "TEXCOORD" )
        {
            const int clamped = ( idx >= 0 && idx < 8 ) ? idx : 7;
            return "o.tex[" + std::to_string( clamped ) + "]";
        }
        if ( semUpper == "NORMAL" )
            return "o.tex[8]";
        if ( semUpper == "TANGENT" )
            return "o.tex[9]";
        if ( semUpper == "BINORMAL" )
            return "o.tex[10]";
        if ( semUpper == "FOG" )
            return "o.tex[11]";
        if ( semUpper == "PSIZE" )
            return "o.tex[12]";
        return "o.tex[7]";
    }

    std::string MapPSInputExpr( const std::string& semUpper, int idx )
    {
        if ( semUpper == "POSITION" || semUpper == "VPOS" )
        {
            usesVPos = true;
            return "float4(floor(i.svPos.xy), 0.0f, 1.0f)";
        }
        if ( semUpper == "VFACE" )
        {
            usesVFace = true;
            return "float4(_faceSign, _faceSign, _faceSign, _faceSign)";
        }
        if ( semUpper == "COLOR" )
        {
            const int clamped = ( idx >= 0 && idx < 2 ) ? idx : 0;
            return "i.col[" + std::to_string( clamped ) + "]";
        }
        if ( semUpper == "TEXCOORD" )
        {
            const int clamped = ( idx >= 0 && idx < 8 ) ? idx : 7;
            return "i.tex[" + std::to_string( clamped ) + "]";
        }
        if ( semUpper == "NORMAL" )
            return "i.tex[8]";
        if ( semUpper == "TANGENT" )
            return "i.tex[9]";
        if ( semUpper == "BINORMAL" )
            return "i.tex[10]";
        if ( semUpper == "FOG" )
            return "i.tex[11]";
        if ( semUpper == "PSIZE" )
            return "i.tex[12]";
        return "i.tex[7]";
    }

    static size_t FindSwizzleDotOutsideBrackets( const std::string& s )
    {
        int depth = 0;
        for ( size_t i = 0; i < s.size(); ++i )
        {
            if ( s[i] == '[' ) ++depth;
            else if ( s[i] == ']' && depth > 0 ) --depth;
            else if ( s[i] == '.' && depth == 0 ) return i;
        }
        return std::string::npos;
    }

    static bool IsLiteralRegisterToken( const std::string& tok, char prefix )
    {
        if ( tok.size() < 2u || tok[0] != prefix )
            return false;
        for ( size_t i = 1u; i < tok.size(); ++i )
        {
            if ( std::isdigit( static_cast<unsigned char>( tok[i] ) ) == 0 )
                return false;
        }
        return true;
    }

    static bool IsValidSwizzleToken( const std::string& swz )
    {
        if ( swz.empty() || swz.size() > 4u )
            return false;
        bool hasXyzw = false;
        bool hasRgba = false;
        for ( char ch : swz )
        {
            const bool xyzw = ( ch == 'x' || ch == 'y' || ch == 'z' || ch == 'w' );
            const bool rgba = ( ch == 'r' || ch == 'g' || ch == 'b' || ch == 'a' );
            if ( !xyzw && !rgba )
                return false;
            hasXyzw = hasXyzw || xyzw;
            hasRgba = hasRgba || rgba;
        }
        return !( hasXyzw && hasRgba );
    }

    // The replay supports constant-relative addressing only, so validate the index grammar before it is copied into
    // generated HLSL; malformed punctuation and unknown identifiers must not reach D3DCompile as expressions.
    static bool IsValidRelativeIndexExpression( const std::string& expr )
    {
        const std::string lower = ToLowerAscii( expr );
        auto isIdentChar = []( char ch ) -> bool
        {
            return std::isalnum( static_cast<unsigned char>( ch ) ) != 0 || ch == '_';
        };
        size_t i = 0u;
        int parenDepth = 0;
        bool expectOperand = true;
        bool sawOperand = false;
        while ( i < lower.size() )
        {
            const char ch = lower[i];
            if ( std::isspace( static_cast<unsigned char>( ch ) ) != 0 )
            {
                ++i;
                continue;
            }
            if ( ( ch == '+' || ch == '-' ) && i + 1u < lower.size() && lower[i + 1u] == ch )
                return false;
            if ( expectOperand )
            {
                if ( ch == '+' || ch == '-' )
                {
                    ++i;
                    continue;
                }
                if ( ch == '(' )
                {
                    ++parenDepth;
                    ++i;
                    continue;
                }
                if ( ch == 'a' && i + 2u <= lower.size() && lower.compare( i, 2u, "a0" ) == 0 )
                {
                    if ( !( i + 2u == lower.size() || !isIdentChar( lower[i + 2u] ) || lower[i + 2u] == '.' ) )
                        return false;
                    i += 2u;
                    if ( i < lower.size() && lower[i] == '.' )
                    {
                        if ( i + 1u >= lower.size() || std::strchr( "xyzw", lower[i + 1u] ) == nullptr )
                            return false;
                        i += 2u;
                        if ( i < lower.size() && isIdentChar( lower[i] ) )
                            return false;
                    }
                    expectOperand = false;
                    sawOperand = true;
                    continue;
                }
                if ( ch == 'a' && i + 2u <= lower.size() && lower.compare( i, 2u, "al" ) == 0 )
                {
                    if ( !( i + 2u == lower.size() || !isIdentChar( lower[i + 2u] ) || lower[i + 2u] == '.' ) )
                        return false;
                    i += 2u;
                    if ( i < lower.size() && lower[i] == '.' )
                    {
                        if ( i + 1u >= lower.size() || lower[i + 1u] != 'x' )
                            return false;
                        i += 2u;
                        if ( i < lower.size() && isIdentChar( lower[i] ) )
                            return false;
                    }
                    expectOperand = false;
                    sawOperand = true;
                    continue;
                }
                if ( std::isdigit( static_cast<unsigned char>( ch ) ) != 0 )
                {
                    while ( i < lower.size() && std::isdigit( static_cast<unsigned char>( lower[i] ) ) != 0 )
                        ++i;
                    if ( i < lower.size() && isIdentChar( lower[i] ) )
                        return false;
                    expectOperand = false;
                    sawOperand = true;
                    continue;
                }
                return false;
            }
            if ( ch == ')' )
            {
                if ( parenDepth <= 0 )
                    return false;
                --parenDepth;
                ++i;
                if ( i < lower.size() && isIdentChar( lower[i] ) )
                    return false;
                continue;
            }
            if ( ch == '+' || ch == '-' || ch == '*' || ch == '/' )
            {
                ++i;
                expectOperand = true;
                continue;
            }
            return false;
        }
        return !expectOperand && sawOperand && parenDepth == 0;
    }

    bool ParseRegisterBase( const std::string& tokLower, bool isDest, std::string& outBase, std::string& outSwizzle )
    {
        std::string reg = tokLower;
        const size_t dotPos = FindSwizzleDotOutsideBrackets( reg );
        if ( dotPos != std::string::npos )
        {
            outSwizzle = reg.substr( dotPos + 1 );
            if ( !IsValidSwizzleToken( outSwizzle ) )
                return false;
            reg = reg.substr( 0, dotPos );
        }
        else
        {
            outSwizzle.clear();
        }

        // Relative addressing forms: c[a0.x + 12], c12[a0.x], c[a0.x]
        const size_t brOpen = reg.find( '[' );
        if ( brOpen != std::string::npos )
        {
            const size_t brClose = reg.find( ']', brOpen );
            if ( brClose == std::string::npos || brClose + 1u != reg.size() )
                return false;
            const std::string prefix = TrimWhitespace( reg.substr( 0, brOpen ) );
            bool constantPrefix = !prefix.empty() && prefix[0] == 'c';
            if ( constantPrefix )
            {
                for ( size_t k = 1; k < prefix.size(); ++k )
                {
                    if ( !std::isdigit( static_cast<unsigned char>( prefix[k] ) ) )
                    {
                        constantPrefix = false;
                        break;
                    }
                }
            }
            if ( !constantPrefix )
                return false;
            const std::string inside = TrimWhitespace( reg.substr( brOpen + 1, brClose - brOpen - 1 ) );
            if ( inside.empty() || isDest || !IsValidRelativeIndexExpression( inside ) )
                return false;
            usesAddressReg = true;
            // A computed index can address every float slot; the generated body also copies the whole table.
            constantUsage.fullFloat = true;
            int baseOffset = prefix.size() > 1 ? std::atoi( prefix.c_str() + 1 ) : 0;
            auto isPureUnsignedInt = []( const std::string& tok ) -> bool
            {
                if ( tok.empty() )
                    return false;
                for ( char ch : tok )
                {
                    if ( !std::isdigit( static_cast<unsigned char>( ch ) ) )
                        return false;
                }
                return true;
            };

            std::string indexExpr;
            const size_t plusPos = inside.find( '+' );
            const size_t minusPos = ( plusPos == std::string::npos ) ? inside.find( '-' ) : std::string::npos;
            if ( plusPos != std::string::npos )
            {
                const std::string lhs = TrimWhitespace( inside.substr( 0, plusPos ) );
                const std::string rhs = TrimWhitespace( inside.substr( plusPos + 1 ) );
                if ( isPureUnsignedInt( rhs ) )
                {
                    baseOffset += std::atoi( rhs.c_str() );
                    indexExpr = lhs;
                }
                else if ( isPureUnsignedInt( lhs ) )
                {
                    baseOffset += std::atoi( lhs.c_str() );
                    indexExpr = rhs;
                }
                else
                {
                    indexExpr = TrimWhitespace( inside );
                }
            }
            else if ( minusPos != std::string::npos && minusPos > 0 )
            {
                const std::string lhs = TrimWhitespace( inside.substr( 0, minusPos ) );
                const std::string rhs = TrimWhitespace( inside.substr( minusPos + 1 ) );
                if ( isPureUnsignedInt( rhs ) )
                {
                    baseOffset -= std::atoi( rhs.c_str() );
                    indexExpr = lhs;
                }
                else
                {
                    indexExpr = TrimWhitespace( inside );
                }
            }
            else
            {
                indexExpr = TrimWhitespace( inside );
            }
            // Replace a0.<comp> and aL inside the full index expression so arithmetic around the register (for example
            // c[aL * 16 + 4]) is preserved, then clamp the result to the constant table size.
            auto isIdentChar = []( char ch ) -> bool
            {
                return std::isalnum( static_cast<unsigned char>( ch ) ) != 0 || ch == '_';
            };
            std::string idxTerm;
            idxTerm.reserve( indexExpr.size() + 16u );
            bool replacedIndex = false;
            for ( size_t i = 0; i < indexExpr.size(); )
            {
                const bool boundaryBefore = i == 0 || !isIdentChar( indexExpr[i - 1] );
                if ( boundaryBefore && i + 2u <= indexExpr.size() && indexExpr.compare( i, 2u, "a0" ) == 0 &&
                     ( i + 2u == indexExpr.size() || !isIdentChar( indexExpr[i + 2u] ) || indexExpr[i + 2u] == '.' ) )
                {
                    char comp = 'x';
                    size_t consumed = 2u;
                    if ( i + 3u < indexExpr.size() && indexExpr[i + 2u] == '.' )
                    {
                        const char c = indexExpr[i + 3u];
                        if ( c == 'x' || c == 'y' || c == 'z' || c == 'w' )
                        {
                            comp = c;
                            consumed = 4u;
                        }
                    }
                    idxTerm += std::string( "_a0." ) + comp;
                    i += consumed;
                    replacedIndex = true;
                    continue;
                }
                if ( boundaryBefore && i + 2u <= indexExpr.size() && indexExpr.compare( i, 2u, "al" ) == 0 &&
                     ( i + 2u == indexExpr.size() || !isIdentChar( indexExpr[i + 2u] ) || indexExpr[i + 2u] == '.' ) )
                {
                    idxTerm += loopCounterExpr.empty() ? std::string( "0" ) : ( "int(" + loopCounterExpr + ")" );
                    i += 2u;
                    if ( i + 1u < indexExpr.size() && indexExpr[i] == '.' && indexExpr[i + 1u] == 'x' )
                        i += 2u;
                    replacedIndex = true;
                    continue;
                }
                idxTerm += indexExpr[i++];
            }
            if ( !replacedIndex )
                idxTerm = indexExpr;
            const std::string offsetSuffix = ( baseOffset >= 0 )
                ? ( " + " + std::to_string( baseOffset ) )
                : ( " - " + std::to_string( -baseOffset ) );
            outBase = std::string( isPixelShader ? "_pc" : "_vc" ) + "[clamp((" + idxTerm + ")" + offsetSuffix + ", 0, " +
                      ( isPixelShader ? "223" : "255" ) + ")]";
            return true;
        }

        if ( reg == "vpos" )
        {
            usesVPos = true;
            outBase = "float4(floor(i.svPos.xy), 0.0f, 1.0f)";
            return true;
        }
        if ( reg == "vface" )
        {
            usesVFace = true;
            outBase = "float4(_faceSign, _faceSign, _faceSign, _faceSign)";
            return true;
        }
        if ( reg == "opos" ) { outBase = "o.svPos"; return true; }
        if ( reg == "ofog" ) { outBase = "_oFog"; return true; }
        if ( reg == "opts" ) { outBase = "_oPts"; return true; }
        if ( reg == "odepth" ) { writesDepth = true; outBase = "_oDepth"; return true; }
        if ( reg == "a0" ) { usesAddressReg = true; outBase = "_a0"; return true; }
        if ( reg == "al" )
        {
            outBase = loopCounterExpr.empty() ? "float4(0.0f, 0.0f, 0.0f, 0.0f)"
                                              : ( "float4(float(" + loopCounterExpr + "), 0.0f, 0.0f, 0.0f)" );
            return true;
        }
        if ( reg == "p0" ) { outBase = "_p0"; return true; }

        if ( reg.size() >= 2 && reg[0] == 'r' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            outBase = "_r" + std::to_string( idx );
            return idx >= 0 && idx < 32;
        }
        if ( reg.size() >= 2 && reg[0] == 'c' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            auto it = defFloatConsts.find( idx );
            if ( it != defFloatConsts.end() )
                outBase = it->second;
            else
            {
                const int floatLimit = isPixelShader ? 224 : 256;
                if ( idx >= 0 && idx < floatLimit )
                    constantUsage.floatMask[idx >> 6] |= ( 1ull << ( idx & 63 ) );
                else
                    constantUsage.fullFloat = true;
                outBase = std::string( isPixelShader ? "pc[" : "vc[" ) + std::to_string( idx ) + "]";
            }
            return true;
        }
        if ( reg.size() >= 2 && reg[0] == 'i' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            auto it = defIntConsts.find( idx );
            if ( it != defIntConsts.end() )
                outBase = it->second;
            else
            {
                if ( idx >= 0 && idx < 16 )
                    constantUsage.intMask = static_cast<uint16_t>( constantUsage.intMask | ( 1u << idx ) );
                else
                    constantUsage.fullInt = true;
                outBase = std::string( isPixelShader ? "pi[" : "vi[" ) + std::to_string( idx ) + "]";
            }
            return true;
        }
        if ( reg.size() >= 2 && reg[0] == 'b' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            // A boolean register is swizzled like any other operand downstream, so the expression has to carry
            // four lanes. A scalar here turned every swizzled use into an invalid subscript on the bool.
            auto it = defBoolConsts.find( idx );
            if ( it != defBoolConsts.end() )
                outBase = it->second;
            else
            {
                if ( idx >= 0 && idx < 16 )
                    constantUsage.boolMask = static_cast<uint16_t>( constantUsage.boolMask | ( 1u << idx ) );
                else
                    constantUsage.fullBool = true;
                outBase = std::string( "(((" ) +
                          std::string( isPixelShader ? "pbMask" : "vbMask" ) + ".x & (1u << " +
                          std::to_string( idx ) + ")) != 0) ? float4(1.0, 1.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0))";
            }
            return true;
        }
        if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 'c' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 2 );
            if ( idx >= 0 && idx < 4 )
                writesColorMask |= ( 1u << idx );
            outBase = "_oC" + std::to_string( idx );
            return idx >= 0 && idx < 4;
        }
        if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 't' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 2 );
            outBase = "o.tex[" + std::to_string( idx ) + "]";
            return idx >= 0 && idx < 10;
        }
        if ( reg.size() >= 3 && reg[0] == 'o' && reg[1] == 'd' && std::isdigit( static_cast<unsigned char>( reg[2] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 2 );
            outBase = "o.col[" + std::to_string( idx ) + "]";
            return idx >= 0 && idx < 2;
        }
        if ( reg.size() >= 2 && reg[0] == 'o' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            auto it = vsOutTarget.find( idx );
            if ( it != vsOutTarget.end() )
                outBase = it->second;
            else
                outBase = ( idx == 0 ) ? "o.svPos" : ( "o.tex[" + std::to_string( (std::min)( idx - 1, 9 ) ) + "]" );
            return true;
        }
        if ( reg.size() >= 2 && reg[0] == 't' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            outBase = "i.tex[" + std::to_string( idx ) + "]";
            return idx >= 0 && idx < 10;
        }
        if ( reg.size() >= 2 && reg[0] == 'v' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            if ( !isPixelShader )
            {
                auto it = vsInSemantic.find( idx );
                outBase = ( it != vsInSemantic.end() ) ? it->second : "float4(0.0f, 0.0f, 0.0f, 0.0f)";
            }
            else
            {
                auto it = psInSemantic.find( idx );
                if ( it != psInSemantic.end() )
                    outBase = it->second;
                else
                    outBase = "i.col[" + std::to_string( ( idx < 2 ) ? idx : 0 ) + "]";
            }
            return true;
        }
        if ( reg.size() >= 2 && reg[0] == 's' && std::isdigit( static_cast<unsigned char>( reg[1] ) ) )
        {
            const int idx = std::atoi( reg.c_str() + 1 );
            if ( idx >= 0 && idx < 16 )
                samplerUsed[idx] = true;
            outBase = std::to_string( idx );
            return idx >= 0 && idx < 16;
        }
        return false;
    }

    bool ParseSource( const std::string& rawTok, std::string& outExpr )
    {
        std::string tok = ToLowerAscii( TrimWhitespace( rawTok ) );
        bool neg = false;
        bool oneMinus = false;
        bool isAbs = false;
        bool isBias = false;
        bool isBx2 = false;

        if ( tok.rfind( "1-", 0 ) == 0 )
        {
            oneMinus = true;
            tok = tok.substr( 2 );
        }
        if ( !tok.empty() && tok[0] == '-' )
        {
            neg = true;
            tok = tok.substr( 1 );
        }

        // Strip register modifiers (_abs, _bias, _bx2) before swizzle dot if present.
        const size_t dotPos = FindSwizzleDotOutsideBrackets( tok );
        std::string preDot = ( dotPos == std::string::npos ) ? tok : tok.substr( 0, dotPos );
        std::string postDot = ( dotPos == std::string::npos ) ? std::string() : tok.substr( dotPos );

        auto stripSuffix = [&preDot]( const char* suffix ) -> bool
        {
            const size_t len = std::strlen( suffix );
            if ( preDot.size() > len && preDot.compare( preDot.size() - len, len, suffix ) == 0 )
            {
                preDot.erase( preDot.size() - len );
                return true;
            }
            return false;
        };
        isAbs  = stripSuffix( "_abs" );
        isBias = stripSuffix( "_bias" );
        isBx2  = stripSuffix( "_bx2" );

        std::string base, swz;
        if ( !ParseRegisterBase( preDot + postDot, false, base, swz ) )
            return false;

        const std::string swz4 = ExpandSwizzle4( swz );
        std::string val = "(" + base + ")." + swz4;
        if ( isBias )   val = "(" + val + " - 0.5f)";
        if ( isBx2 )    val = "(" + val + " * 2.0f - 1.0f)";
        if ( isAbs )    val = "abs(" + val + ")";
        if ( neg )      val = "(-" + val + ")";
        if ( oneMinus ) val = "(1.0f - " + val + ")";
        outExpr = val;
        return true;
    }

    bool EmitWrite( std::ostringstream& os, const std::string& rawDst, const std::string& rhsFloat4Expr,
                    bool sat, float shiftScale )
    {
        std::string tok = ToLowerAscii( TrimWhitespace( rawDst ) );
        std::string base, mask;
        if ( !ParseRegisterBase( tok, true, base, mask ) )
            return false;

        std::string scaled = rhsFloat4Expr;
        if ( shiftScale != 1.0f )
            scaled = "((" + scaled + ") * " + std::to_string( shiftScale ) + "f)";
        if ( sat )
            scaled = "saturate(" + scaled + ")";

        if ( base == "_oDepth" )
        {
            os << "    _oDepth = (" << scaled << ").x;\n";
            return true;
        }
        if ( base == "_oFog" || base == "_oPts" )
        {
            // Fog and point size are declared on the generated output but nothing downstream consumes them: the
            // forward pipeline computes fog from the same depth the shader writes, and point size has no D3D11
            // equivalent. The write is dropped rather than routed somewhere the value would not be read, and a
            // shader that relies on either declares it through the supported route instead.
            return true;
        }
        if ( base == "_a0" )
        {
            if ( mask.empty() ) mask = "xyzw";
            os << "    _a0." << mask << " = int4(round(" << scaled << "))." << mask << ";\n";
            return true;
        }
        if ( mask.empty() )
            os << "    " << base << " = (" << scaled << ");\n";
        else
            os << "    " << base << "." << mask << " = (" << scaled << ")." << mask << ";\n";
        return true;
    }
};
