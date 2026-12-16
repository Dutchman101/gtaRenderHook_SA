// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaShaderBridgeInternal.h"
#include "MtaShaderBridgeAsmTranslator.h"

bool CMtaShaderBridge::TranslateD3D9AsmToSM4HLSL( const char*  asmText,
                                                  bool         isPixelShader,
                                                  int          vertexFormat,
                                                  std::string& outHlsl,
                                                  std::string& outErr,
                                                  unsigned*    outColorMask,
                                                  unsigned*    outSamplerMask )
{
    if ( asmText == nullptr || asmText[0] == '\0' )
    {
        outErr = "Empty assembly text";
        return false;
    }

    AsmTranslatorState st;
    st.isPixelShader = isPixelShader;
    st.vertexFormat = vertexFormat;

    std::vector<std::string> lines;
    {
        std::istringstream iss( asmText );
        std::string line;
        while ( std::getline( iss, line ) )
        {
            const size_t commentPos = line.find( "//" );
            if ( commentPos != std::string::npos )
                line.erase( commentPos );
            line = TrimWhitespace( line );
            if ( !line.empty() )
                lines.push_back( line );
        }
    }

    std::ostringstream body;
    std::vector<int> loopCounterStack;
    int uniqueLoopId = 0;

    bool seenShaderModel = false;
    for ( const std::string& rawLine : lines )
    {
        std::string lower = ToLowerAscii( rawLine );

        // Parse shader model token.
        if ( lower.rfind( "vs_", 0 ) == 0 || lower.rfind( "ps_", 0 ) == 0 )
        {
            if ( lower.size() >= 4 )
                st.shaderMajor = std::atoi( lower.c_str() + 3 );
            seenShaderModel = true;
            continue;
        }

        // D3DX9 prints a CPU preshader ahead of the version token whenever the effect carries uniform math
        // expressions. BeginPass has already evaluated it and written the results into the constant registers,
        // which is what the constant reads below pick up, so the block has no GPU meaning and is skipped.
        if ( !seenShaderModel )
            continue;

        // Split opcode and operands.
        const size_t sp = rawLine.find_first_of( " \t" );
        std::string opFull = ToLowerAscii( sp == std::string::npos ? rawLine : rawLine.substr( 0, sp ) );
        std::string opsStr = ( sp == std::string::npos ) ? std::string() : TrimWhitespace( rawLine.substr( sp + 1 ) );

        // Optional predicate prefix: (p0.x) op ... or (!p0.x) op ...
        std::string predGuard;
        if ( !opFull.empty() && opFull[0] == '(' )
        {
            const size_t closeParen = rawLine.find( ')' );
            if ( closeParen == std::string::npos )
            {
                outErr = "Malformed predicate prefix: " + rawLine;
                return false;
            }
            std::string predInner = ToLowerAscii( TrimWhitespace( rawLine.substr( 1, closeParen - 1 ) ) );
            const bool invPred = ( !predInner.empty() && predInner[0] == '!' );
            if ( invPred )
                predInner = TrimWhitespace( predInner.substr( 1 ) );
            std::string pExpr;
            if ( !st.ParseSource( predInner, pExpr ) )
            {
                outErr = "Unknown predicate register: " + predInner;
                return false;
            }
            predGuard = invPred ? ( "if (!(" + pExpr + ").x) " ) : ( "if ((" + pExpr + ").x) " );

            std::string rest = TrimWhitespace( rawLine.substr( closeParen + 1 ) );
            const size_t sp2 = rest.find_first_of( " \t" );
            opFull = ToLowerAscii( sp2 == std::string::npos ? rest : rest.substr( 0, sp2 ) );
            opsStr = ( sp2 == std::string::npos ) ? std::string() : TrimWhitespace( rest.substr( sp2 + 1 ) );
        }

        // Handle dcl_* declarations before splitting op suffixes.
        if ( opFull.rfind( "dcl", 0 ) == 0 )
        {
            auto ops = SplitOperands( opsStr );
            if ( ops.empty() )
                continue;
            const std::string target = ToLowerAscii( ops[0] );
            if ( opFull == "dcl_2d" || opFull == "dcl_cube" || opFull == "dcl_volume" )
            {
                const size_t sIdxPos = target.find( 's' );
                if ( sIdxPos != std::string::npos )
                {
                    const int sIdx = std::atoi( target.c_str() + sIdxPos + 1 );
                    if ( sIdx >= 0 && sIdx < 16 )
                    {
                        st.samplerUsed[sIdx] = true;
                        st.samplerKinds[sIdx] = ( opFull == "dcl_cube" ) ? AsmTranslatorState::ESamplerKind::SCube
                                              : ( opFull == "dcl_volume" ) ? AsmTranslatorState::ESamplerKind::SVolume
                                              : AsmTranslatorState::ESamplerKind::S2D;
                    }
                }
                continue;
            }

            // Input / output semantic declaration: dcl_<sem>[N] vM | oM
            std::string sem = ( opFull.size() > 4 && opFull.rfind( "dcl_", 0 ) == 0 ) ? opFull.substr( 4 ) : std::string();
            // Strip optional _pp / _centroid suffixes in semantic.
            if ( sem.size() > 3 && sem.rfind( "_pp" ) == sem.size() - 3 )
                sem.resize( sem.size() - 3 );
            if ( sem.size() > 9 && sem.rfind( "_centroid" ) == sem.size() - 9 )
                sem.resize( sem.size() - 9 );

            int semIdx = 0;
            if ( !sem.empty() )
            {
                size_t k = sem.size();
                while ( k > 0 && std::isdigit( static_cast<unsigned char>( sem[k - 1] ) ) )
                    --k;
                if ( k < sem.size() )
                {
                    semIdx = std::atoi( sem.c_str() + k );
                    sem.resize( k );
                }
            }
            for ( char& ch : sem )
                ch = static_cast<char>( std::toupper( static_cast<unsigned char>( ch ) ) );

            const size_t dotPos = target.find( '.' );
            std::string regName = ( dotPos == std::string::npos ) ? target : target.substr( 0, dotPos );
            if ( regName == "vpos" ) { st.usesVPos = true; continue; }
            if ( regName == "vface" ) { st.usesVFace = true; continue; }
            if ( regName.size() >= 2 && regName[0] == 'v' && std::isdigit( static_cast<unsigned char>( regName[1] ) ) )
            {
                const int vIdx = std::atoi( regName.c_str() + 1 );
                if ( !isPixelShader )
                    st.vsInSemantic[vIdx] = st.MapSemanticExprVS( sem, semIdx );
                else if ( !sem.empty() )
                    st.psInSemantic[vIdx] = st.MapPSInputExpr( sem, semIdx );
            }
            else if ( !isPixelShader && regName.size() >= 2 && regName[0] == 'o' && std::isdigit( static_cast<unsigned char>( regName[1] ) ) )
            {
                const int oIdx = std::atoi( regName.c_str() + 1 );
                st.vsOutTarget[oIdx] = st.MapStageField( sem, semIdx );
            }
            continue;
        }

        // Parse instruction modifiers (_sat, _pp, _co, _x2, _x4, _x8, _d2, _d4, _d8).
        bool sat = false;
        float shiftScale = 1.0f;
        std::string op = opFull;
        bool stripped = true;
        while ( stripped )
        {
            stripped = false;
            auto tryStrip = [&op]( const char* suf ) -> bool
            {
                const size_t n = std::strlen( suf );
                if ( op.size() > n && op.compare( op.size() - n, n, suf ) == 0 )
                {
                    op.erase( op.size() - n );
                    return true;
                }
                return false;
            };
            if ( tryStrip( "_sat" ) ) { sat = true; stripped = true; }
            else if ( tryStrip( "_pp" ) ) { stripped = true; }
            else if ( tryStrip( "_co" ) ) { stripped = true; }
            else if ( tryStrip( "_x2" ) ) { shiftScale *= 2.0f; stripped = true; }
            else if ( tryStrip( "_x4" ) ) { shiftScale *= 4.0f; stripped = true; }
            else if ( tryStrip( "_x8" ) ) { shiftScale *= 8.0f; stripped = true; }
            else if ( tryStrip( "_d2" ) ) { shiftScale *= 0.5f; stripped = true; }
            else if ( tryStrip( "_d4" ) ) { shiftScale *= 0.25f; stripped = true; }
            else if ( tryStrip( "_d8" ) ) { shiftScale *= 0.125f; stripped = true; }
        }

        auto ops = SplitOperands( opsStr );

        if ( op == "def" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'c' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                std::string vals[4] = { "0.0f", "0.0f", "0.0f", "0.0f" };
                for ( size_t k = 0; k < 4 && ( k + 1 ) < ops.size(); ++k )
                    vals[k] = BuildD3D9FloatLiteral( ops[k + 1] );
                st.defFloatConsts[idx] = "float4(" + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ")";
            }
            continue;
        }
        if ( op == "defi" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'i' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                std::string vals[4] = { "0", "0", "0", "0" };
                for ( size_t k = 0; k < 4 && ( k + 1 ) < ops.size(); ++k )
                    vals[k] = "int(" + ops[k + 1] + ")";
                st.defIntConsts[idx] = "int4(" + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ")";
            }
            continue;
        }
        if ( op == "defb" && ops.size() >= 2 )
        {
            std::string reg = ToLowerAscii( ops[0] );
            if ( reg.size() >= 2 && reg[0] == 'b' )
            {
                const int idx = std::atoi( reg.c_str() + 1 );
                const std::string v = ToLowerAscii( ops[1] );
                st.defBoolConsts[idx] = ( v == "true" || v == "1" ) ? "float4(1.0, 1.0, 1.0, 1.0)"
                                                                   : "float4(0.0, 0.0, 0.0, 0.0)";
            }
            continue;
        }
        if ( op == "nop" )
            continue;

        // Flow control opcodes.
        if ( op == "if" && ops.size() == 1 )
        {
            std::string cond;
            if ( !st.ParseSource( ops[0], cond ) )
            {
                outErr = "Bad if operand: " + rawLine;
                return false;
            }
            body << "    if ((" << cond << ").x != 0) {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op.rfind( "if_", 0 ) == 0 && ops.size() == 2 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[0], a ) || !st.ParseSource( ops[1], b ) )
            {
                outErr = "Bad if_cc operands: " + rawLine;
                return false;
            }
            std::string cmpOp = "==";
            if      ( op == "if_gt" ) cmpOp = ">";
            else if ( op == "if_lt" ) cmpOp = "<";
            else if ( op == "if_ge" ) cmpOp = ">=";
            else if ( op == "if_le" ) cmpOp = "<=";
            else if ( op == "if_ne" ) cmpOp = "!=";
            body << "    if ((" << a << ").x " << cmpOp << " (" << b << ").x) {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op == "else" )
        {
            body << "    } else {\n";
            continue;
        }
        if ( op == "endif" )
        {
            if ( st.branchDepth > 0 )
                --st.branchDepth;
            body << "    }\n";
            continue;
        }
        if ( op == "rep" && ops.size() == 1 )
        {
            std::string cnt;
            if ( !st.ParseSource( ops[0], cnt ) )
            {
                outErr = "Bad rep operand: " + rawLine;
                return false;
            }
            const int id = uniqueLoopId++;
            loopCounterStack.push_back( id );
            body << "    for (int _rep" << id << " = 0; _rep" << id << " < clamp((" << cnt << ").x, 0, 255); ++_rep" << id << ") {\n";
            ++st.branchDepth;
            continue;
        }
        if ( op == "endrep" )
        {
            if ( st.branchDepth > 0 )
                --st.branchDepth;
            if ( !loopCounterStack.empty() )
                loopCounterStack.pop_back();
            body << "    }\n";
            continue;
        }
        if ( op == "break" )
        {
            body << "    " << predGuard << "break;\n";
            continue;
        }
        if ( op.rfind( "break_", 0 ) == 0 && ops.size() == 2 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[0], a ) || !st.ParseSource( ops[1], b ) )
            {
                outErr = "Bad break_cc operands: " + rawLine;
                return false;
            }
            std::string cmpOp = "==";
            if      ( op == "break_gt" ) cmpOp = ">";
            else if ( op == "break_lt" ) cmpOp = "<";
            else if ( op == "break_ge" ) cmpOp = ">=";
            else if ( op == "break_le" ) cmpOp = "<=";
            else if ( op == "break_ne" ) cmpOp = "!=";
            body << "    " << predGuard << "if ((" << a << ").x " << cmpOp << " (" << b << ").x) break;\n";
            continue;
        }
        if ( op == "texkill" && ops.size() >= 1 )
        {
            std::string s0;
            if ( !st.ParseSource( ops[0], s0 ) )
            {
                outErr = "Bad texkill operand: " + rawLine;
                return false;
            }
            body << "    " << predGuard << "clip((" << s0 << ").xyz);\n";
            continue;
        }

        if ( !predGuard.empty() )
            body << "    " << predGuard << "{\n";

        auto emitExpr = [&]( const std::string& expr ) -> bool
        {
            const std::string tmp = st.NextTmp();
            body << "    float4 " << tmp << " = (" << expr << ");\n";
            return st.EmitWrite( body, ops[0], tmp, sat, shiftScale );
        };

        if ( ( op == "mov" || op == "mova" ) && ops.size() == 2 )
        {
            std::string s0;
            if ( !st.ParseSource( ops[1], s0 ) || !emitExpr( s0 ) )
            {
                outErr = "Failed translating mov: " + rawLine;
                return false;
            }
        }
        else if ( op == "add" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " + " + b ) )
                return ( outErr = "Failed add: " + rawLine, false );
        }
        else if ( op == "sub" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " - " + b ) )
                return ( outErr = "Failed sub: " + rawLine, false );
        }
        else if ( op == "mul" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( a + " * " + b ) )
                return ( outErr = "Failed mul: " + rawLine, false );
        }
        else if ( op == "mad" && ops.size() == 4 )
        {
            std::string a, b, c;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !st.ParseSource( ops[3], c ) ||
                 !emitExpr( a + " * " + b + " + " + c ) )
                return ( outErr = "Failed mad: " + rawLine, false );
        }
        else if ( op == "lrp" && ops.size() == 4 )
        {
            // D3D9 asm: lrp dst, src0(weight), src1(at 1), src2(at 0) => lerp(src2, src1, src0)
            std::string w, s1, s2;
            if ( !st.ParseSource( ops[1], w ) || !st.ParseSource( ops[2], s1 ) || !st.ParseSource( ops[3], s2 ) ||
                 !emitExpr( "lerp(" + s2 + ", " + s1 + ", " + w + ")" ) )
                return ( outErr = "Failed lrp: " + rawLine, false );
        }
        else if ( op == "dp2add" && ops.size() == 4 )
        {
            std::string a, b, c;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !st.ParseSource( ops[3], c ) ||
                 !emitExpr( "(dot((" + a + ").xy, (" + b + ").xy) + (" + c + ").x).xxxx" ) )
                return ( outErr = "Failed dp2add: " + rawLine, false );
        }
        else if ( op == "dp3" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "dot((" + a + ").xyz, (" + b + ").xyz).xxxx" ) )
                return ( outErr = "Failed dp3: " + rawLine, false );
        }
        else if ( op == "dp4" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "dot(" + a + ", " + b + ").xxxx" ) )
                return ( outErr = "Failed dp4: " + rawLine, false );
        }
        else if ( op == "crs" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "float4(cross((" + a + ").xyz, (" + b + ").xyz), 0.0f)" ) )
                return ( outErr = "Failed crs: " + rawLine, false );
        }
        else if ( op == "nrm" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "float4((" + a + ").xyz * rsqrt(max(dot((" + a + ").xyz, (" + a + ").xyz), 1e-12f)), 0.0f)" ) )
                return ( outErr = "Failed nrm: " + rawLine, false );
        }
        else if ( op == "min" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( "min(" + a + ", " + b + ")" ) )
                return ( outErr = "Failed min: " + rawLine, false );
        }
        else if ( op == "max" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) || !emitExpr( "max(" + a + ", " + b + ")" ) )
                return ( outErr = "Failed max: " + rawLine, false );
        }
        else if ( op == "abs" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "abs(" + a + ")" ) )
                return ( outErr = "Failed abs: " + rawLine, false );
        }
        else if ( op == "frc" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "frac(" + a + ")" ) )
                return ( outErr = "Failed frc: " + rawLine, false );
        }
        else if ( op == "rcp" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "((abs(" + a + ") < 1e-12f) ? 1e12f : (1.0f / (" + a + ")))" ) )
                return ( outErr = "Failed rcp: " + rawLine, false );
        }
        else if ( op == "rsq" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "rsqrt(max(abs(" + a + "), 1e-12f))" ) )
                return ( outErr = "Failed rsq: " + rawLine, false );
        }
        else if ( op == "pow" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "pow(max(abs(" + a + "), 1e-8f), " + b + ")" ) )
                return ( outErr = "Failed pow: " + rawLine, false );
        }
        else if ( ( op == "exp" || op == "expp" ) && ops.size() == 2 )
        {
            // D3D9 asm exp is base-2 (2^x).
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "exp2(" + a + ")" ) )
                return ( outErr = "Failed exp: " + rawLine, false );
        }
        else if ( ( op == "log" || op == "logp" ) && ops.size() == 2 )
        {
            // D3D9 asm log is base-2 (log2(|x|)).
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( "log2(max(abs(" + a + "), 1e-12f))" ) )
                return ( outErr = "Failed log: " + rawLine, false );
        }
        else if ( op == "sincos" && ops.size() >= 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) ||
                 !emitExpr( "float4(cos((" + a + ").x), sin((" + a + ").x), 0.0f, 0.0f)" ) )
                return ( outErr = "Failed sincos: " + rawLine, false );
        }
        else if ( op == "lit" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) )
                return ( outErr = "Failed lit: " + rawLine, false );
            const std::string t = st.NextTmp();
            body << "    float4 " << t << " = lit((" << a + ").x, (" << a + ").y, clamp((" << a + ").w, -128.0f, 128.0f));\n";
            if ( !st.EmitWrite( body, ops[0], t, sat, shiftScale ) )
                return ( outErr = "Failed lit write: " + rawLine, false );
        }
        else if ( op == "dst" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "float4(1.0f, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)" ) )
                return ( outErr = "Failed dst: " + rawLine, false );
        }
        else if ( op == "cmp" && ops.size() == 4 )
        {
            std::string c, ge0, lt0;
            if ( !st.ParseSource( ops[1], c ) || !st.ParseSource( ops[2], ge0 ) || !st.ParseSource( ops[3], lt0 ) ||
                 !emitExpr( "((" + c + " >= 0.0f) ? " + ge0 + " : " + lt0 + ")" ) )
                return ( outErr = "Failed cmp: " + rawLine, false );
        }
        else if ( op == "sge" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "((" + a + " >= " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed sge: " + rawLine, false );
        }
        else if ( op == "slt" && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) ||
                 !emitExpr( "((" + a + " < " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed slt: " + rawLine, false );
        }
        else if ( op.rfind( "setp_", 0 ) == 0 && ops.size() == 3 )
        {
            std::string a, b;
            if ( !st.ParseSource( ops[1], a ) || !st.ParseSource( ops[2], b ) )
                return ( outErr = "Failed setp: " + rawLine, false );
            std::string cmp = "==";
            if      ( op == "setp_gt" ) cmp = ">";
            else if ( op == "setp_lt" ) cmp = "<";
            else if ( op == "setp_ge" ) cmp = ">=";
            else if ( op == "setp_le" ) cmp = "<=";
            else if ( op == "setp_ne" ) cmp = "!=";
            // Routed through the write path so the destination mask pN.xyzw selects which predicate lanes change,
            // instead of every setp overwriting the whole register.
            if ( !emitExpr( "((" + a + " " + cmp + " " + b + ") ? float4(1,1,1,1) : float4(0,0,0,0))" ) )
                return ( outErr = "Failed setp: " + rawLine, false );
        }
        else if ( op == "dsx" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( st.branchDepth == 0 ? ( "ddx(" + a + ")" ) : "float4(0,0,0,0)" ) )
                return ( outErr = "Failed dsx: " + rawLine, false );
        }
        else if ( op == "dsy" && ops.size() == 2 )
        {
            std::string a;
            if ( !st.ParseSource( ops[1], a ) || !emitExpr( st.branchDepth == 0 ? ( "ddy(" + a + ")" ) : "float4(0,0,0,0)" ) )
                return ( outErr = "Failed dsy: " + rawLine, false );
        }
        else if ( ( op == "texld" || op == "texldb" || op == "texldp" || op == "texldl" ) && ops.size() == 3 )
        {
            std::string coordExpr, sampIdxStr, dummySwz;
            if ( !st.ParseSource( ops[1], coordExpr ) || !st.ParseRegisterBase( ToLowerAscii( ops[2] ), false, sampIdxStr, dummySwz ) )
                return ( outErr = "Failed texld operands: " + rawLine, false );

            const int sIdx = std::atoi( sampIdxStr.c_str() );
            const bool isCube = ( sIdx >= 0 && sIdx < 16 && st.samplerKinds[sIdx] == AsmTranslatorState::ESamplerKind::SCube );
            const bool isVol  = ( sIdx >= 0 && sIdx < 16 && st.samplerKinds[sIdx] == AsmTranslatorState::ESamplerKind::SVolume );
            std::string coordSlice = ( isCube || isVol ) ? ".xyz" : ".xy";
            std::string txName = "tx" + std::to_string( sIdx );
            std::string samName = "sam" + std::to_string( sIdx );

            std::string sampExpr;
            if ( op == "texldp" )
            {
                const std::string cVar = st.NextTmp();
                body << "    float4 " << cVar << " = (" << coordExpr << ");\n";
                sampExpr = txName + ( ( isPixelShader && st.branchDepth == 0 )
                    ? ( ".Sample(" + samName + ", " + cVar + coordSlice + " / ((abs(" + cVar + ".w) < 1e-6f) ? 1.0f : " + cVar + ".w))" )
                    : ( ".SampleLevel(" + samName + ", " + cVar + coordSlice + " / ((abs(" + cVar + ".w) < 1e-6f) ? 1.0f : " + cVar + ".w), 0.0f)" ) );
            }
            else if ( op == "texldl" || !isPixelShader || st.branchDepth > 0 )
            {
                const std::string lodExpr = ( op == "texldl" ) ? ( "(" + coordExpr + ").w" ) : "0.0f";
                sampExpr = txName + ".SampleLevel(" + samName + ", (" + coordExpr + ")" + coordSlice + ", " + lodExpr + ")";
            }
            else if ( op == "texldb" )
            {
                sampExpr = txName + ".SampleBias(" + samName + ", (" + coordExpr + ")" + coordSlice + ", (" + coordExpr + ").w)";
            }
            else
            {
                sampExpr = txName + ".Sample(" + samName + ", (" + coordExpr + ")" + coordSlice + ")";
            }

            if ( !emitExpr( sampExpr ) )
                return ( outErr = "Failed texld write: " + rawLine, false );
        }
        else
        {
            // Every branch above tests the opcode and its operand count together, so reaching this point means the
            // pair was not handled and says nothing about which half of it failed. Both are named here rather than
            // reporting an unsupported opcode for what may be a supported one with an unexpected operand count.
            outErr = "Unhandled opcode or operand count: \"" + opFull + "\" with " + std::to_string( ops.size() ) +
                     " operand(s) in line: " + rawLine;
            return false;
        }

        if ( !predGuard.empty() )
            body << "    }\n";
    }

    // A body with no version token never became a program, so it is refused here rather than at the shader compile.
    if ( !seenShaderModel )
    {
        outErr = "Missing vs_/ps_ version token: " + std::string( asmText == nullptr ? "" : asmText ).substr( 0, 120 );
        return false;
    }

    // Build complete SM4 HLSL source.
    std::ostringstream full;
    full << kSharedStageStructsHLSL;
    if ( !isPixelShader )
    {
        full << BuildVSInputStructHLSL( vertexFormat );
        full << kMtaVSConstantsHLSL;
        for ( int s = 0; s < 16; ++s )
        {
            if ( !st.samplerUsed[s] ) continue;
            const char* texDecl = ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SCube ) ? "TextureCube"
                                : ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SVolume ) ? "Texture3D"
                                : "Texture2D";
            full << texDecl << " tx" << s << " : register(t" << s << ");\n"
                 << "SamplerState sam" << s << " : register(s" << s << ");\n";
        }
        full << "MtaStageIO main(VSIn i)\n{\n    MtaStageIO o = (MtaStageIO)0;\n";
        if ( vertexFormat == static_cast<int>( EMtaVertexFormat::Skin ) )
        {
            full << "    float4x3 _boneMat = maConstBoneWorld[i.bones.x] * i.weights.x +\n"
                    "                        maConstBoneWorld[i.bones.y] * i.weights.y +\n"
                    "                        maConstBoneWorld[i.bones.z] * i.weights.z +\n"
                    "                        maConstBoneWorld[i.bones.w] * i.weights.w;\n"
                    "    float4 _skinPos = float4(mul(float4(i.pos, 1.0f), _boneMat).xyz, 1.0f);\n"
                    "    float3 _skinNormal = mul(i.normal, (float3x3)_boneMat);\n";
        }
        if ( st.usesAddressReg )
        {
            full << "    int4 _a0 = int4(0, 0, 0, 0);\n";
            full << "    float4 _vc[256] = vc;\n";
            for ( const auto& kv : st.defFloatConsts )
            {
                if ( kv.first >= 0 && kv.first < 256 )
                    full << "    _vc[" << kv.first << "] = " << kv.second << ";\n";
            }
        }
        for ( int r = 0; r < 32; ++r )
            full << "    float4 _r" << r << " = float4(0, 0, 0, 0);\n";
        full << "    float4 _p0 = float4(0, 0, 0, 0);\n";
        full << body.str();
        full << "    return o;\n}\n";
    }
    else
    {
        for ( int s = 0; s < 16; ++s )
        {
            if ( !st.samplerUsed[s] ) continue;
            const char* texDecl = ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SCube ) ? "TextureCube"
                                : ( st.samplerKinds[s] == AsmTranslatorState::ESamplerKind::SVolume ) ? "Texture3D"
                                : "Texture2D";
            full << texDecl << " tx" << s << " : register(t" << s << ");\n"
                 << "SamplerState sam" << s << " : register(s" << s << ");\n";
        }
        full << kMtaPSConstantsHLSL;
        full << "struct PSOut\n{\n    float4 oC0 : " << kColorOutputSemantic << "0;\n";
        // D3D9 shaders may write up to four colour outputs. Declaring only the ones the body fills keeps the extra
        // targets from being silently discarded, without paying for always-bound slots the shader never writes.
        for ( int c = 1; c < 4; ++c )
            if ( ( st.writesColorMask & ( 1u << c ) ) != 0 )
                full << "    float4 oC" << c << " : " << kColorOutputSemantic << c << ";\n";
        if ( st.writesDepth )
            full << "    float oDepth : SV_Depth;\n";
        full << "};\n";

        if ( st.usesVFace )
            full << "PSOut main(MtaStageIO i, bool isFrontFace : SV_IsFrontFace)\n{\n    float _faceSign = isFrontFace ? 1.0f : -1.0f;\n";
        else
            full << "PSOut main(MtaStageIO i)\n{\n";

        if ( st.usesAddressReg )
        {
            full << "    int4 _a0 = int4(0, 0, 0, 0);\n";
            full << "    float4 _pc[224] = pc;\n";
            for ( const auto& kv : st.defFloatConsts )
            {
                if ( kv.first >= 0 && kv.first < 224 )
                    full << "    _pc[" << kv.first << "] = " << kv.second << ";\n";
            }
        }
        for ( int r = 0; r < 32; ++r )
            full << "    float4 _r" << r << " = float4(0, 0, 0, 0);\n";
        full << "    float4 _p0 = float4(0, 0, 0, 0);\n"
                "    float4 _oC0 = float4(0, 0, 0, 1);\n"
                "    float4 _oC1 = float4(0, 0, 0, 1);\n"
                "    float4 _oC2 = float4(0, 0, 0, 1);\n"
                "    float4 _oC3 = float4(0, 0, 0, 1);\n"
                "    float _oDepth = 0.0f;\n";
        full << body.str();
        full << "    MtaApplyAlphaTest(_oC0.a);\n"
                "    PSOut _out;\n    _out.oC0 = _oC0;\n";
        for ( int c = 1; c < 4; ++c )
            if ( ( st.writesColorMask & ( 1u << c ) ) != 0 )
                full << "    _out.oC" << c << " = _oC" << c << ";\n";
        if ( st.writesDepth )
        {
            // SV_Depth is compared against the reversed-Z buffer this renderer keeps, so a standard-Z value has to be
            // complemented before it leaves the shader.
            full << "    _out.oDepth = saturate( 1.0f - _oDepth );\n";
        }
        full << "    return _out;\n}\n";
    }

    outHlsl = full.str();
    if ( outColorMask != nullptr )
        *outColorMask = st.writesColorMask;
    if ( outSamplerMask != nullptr )
    {
        unsigned mask = 0u;
        for ( int s = 0; s < 16; ++s )
        {
            if ( st.samplerUsed[s] )
                mask |= ( 1u << s );
        }
        *outSamplerMask = mask;
    }
    return true;
}
