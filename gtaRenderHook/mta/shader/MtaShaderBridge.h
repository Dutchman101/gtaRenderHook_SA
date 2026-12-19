// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "../profiling/MtaPerfTypes.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;

enum class EMtaVertexFormat : int
{
    Simple = 0,
    Skin   = 1,
    Im3D   = 2,
};

// Constant registers a translated shader can read, recorded while its assembly is parsed. Bit masks cover
// D3D9's 256/224 float slots and 16 int/bool slots; the full flags cover relative addressing, where the
// generated shader copies the whole table and no narrower read range can be proven.
struct MtaShaderConstantUsage
{
    uint64_t floatMask[4]{};
    uint16_t intMask = 0;
    uint16_t boolMask = 0;
    bool     fullFloat = false;
    bool     fullInt = false;
    bool     fullBool = false;
    // False means the ranges were not proven (fallback); ComputeUsedVS/PSConstantBytes then use the full struct,
    // except the fixed-function PS which uses its fixed metadata prefix (the fixed-function VS still uses the full struct).
    bool     rangesProven = false;
};

struct MtaShaderItemLayersView
{
    void*        pBase = nullptr;
    void* const* pLayerBegin = nullptr;
    void* const* pLayerEnd = nullptr;
    void*        pLayerCap = nullptr;
    bool         bUsesVertexShader = false;
};

struct MtaAlphaEntityInfo
{
    void*          pClientEntity = nullptr;
    unsigned short usModelId = 0xFFFF;
    int            iTypeMask = 0;
};

// Translates and replays MTA:SA world/vehicle/ped/object ID3DXEffect shaders onto RenderHook DX11
// post-tonemap in sRGB LDR while preserving per-entity attribution, Reversed-Z depth testing,
// depth-bias sign inversion, readable scene depth, and D3D9->DX11 texture mirroring.
class CMtaShaderBridge
{
public:
    static CMtaShaderBridge& Instance();

    void Initialize( ID3D11Device* pDevice, ID3D11DeviceContext* pContext );
    void Shutdown();
    void OnD3D9Reset();
    void BeginFrame();
    // External code has written the D3D9 device; the next capture re-reads the caller state it saves and restores.
    void InvalidateCaptureState();

    MtaAlphaEntityInfo CaptureCurrentEntity() const;

    class ScopedEntityContext
    {
    public:
        explicit ScopedEntityContext( const MtaAlphaEntityInfo& info );
        ~ScopedEntityContext();

        ScopedEntityContext( const ScopedEntityContext& ) = delete;
        ScopedEntityContext& operator=( const ScopedEntityContext& ) = delete;

    private:
        MtaAlphaEntityInfo m_prev{};
        // The object the previous context was read from. The hand-back writes here, since a later draw has moved the bridge's pointer on.
        void*              m_pTarget = nullptr;
        bool               m_bActive = false;
    };

    // Records frame texture usage inside MTA and resolves applied shader layers for pRaster.
    const MtaShaderItemLayersView* ResolveAppliedShader( RwRaster* pRaster );

    // Resolves a world-space centre for the atomic a draw belongs to, so the shader distance limit has a real position
    // even when the world matrix is the identity a pre-transformed static mesh arrives with.
    static const RwV3d* MeshWorldCentre( void* pAtomic, const RwMatrix* pWorldMatrix, RwV3d& outCentre );

    // Captures D3D9 shader passes for an indexed mesh and queues Post-Tonemap DX11 replay.
    bool QueueIndexedMeshDraw( RwRaster*                      pOriginalRaster,
                               const MtaShaderItemLayersView* pLayers,
                               EMtaVertexFormat               vertexFormat,
                               ID3D11Buffer*                  pVertexBuffer,
                               UINT                           vertexStride,
                               UINT                           vertexOffset,
                               ID3D11Buffer*                  pIndexBuffer,
                               D3D11_PRIMITIVE_TOPOLOGY       topology,
                               UINT                           indexCount,
                               UINT                           startIndex,
                               INT                            baseVertex,
                               const RwMatrix*                pWorldMatrix,
                               RwRGBA                         diffuseColor,
                               const void*                    pSkinBoneMatrices64x4x3,
                               bool*                          pOutHasBaseOverride,
                               const RwV3d*                   pSamplePos = nullptr,
                               MtaPerf::CapturePipeline       pipeline = MtaPerf::CapturePipeline::Unknown );

    // Captures D3D9 shader passes for an immediate-mode 3D batch and queues Post-Tonemap replay.
    bool QueueIm3DDraw( RwRaster*                      pOriginalRaster,
                        const MtaShaderItemLayersView* pLayers,
                        const void*                    pVertices,
                        UINT                           vertexCount,
                        const void*                    pIndices,
                        UINT                           indexCount,
                        D3D11_PRIMITIVE_TOPOLOGY       topology,
                        const RwMatrix*                pWorldMatrix,
                        bool*                          pOutHasBaseOverride,
                        MtaPerf::CapturePipeline       pipeline = MtaPerf::CapturePipeline::Unknown );

    // Replays all queued world/vehicle/ped/object MTA shader passes onto the bound RT + Reversed-Z depth.
    void RenderPostTonemapDraws();

    // Public static helpers used both at runtime and in standalone translator checks.
    // outColorMask and outSamplerMask, when given, receive the assembly parse's colour mask and sampler mask
    // (one bit per declared or used sampler stage). outConstantUsage receives the D3D9 constant registers the
    // translated body reads; a false rangesProven means the caller must keep the full-buffer path.
    static bool TranslateD3D9AsmToSM4HLSL( const char*  asmText,
                                            bool         isPixelShader,
                                            int          vertexFormat,
                                            std::string& outHlsl,
                                            std::string& outErr,
                                            unsigned*    outColorMask = nullptr,
                                            unsigned*    outSamplerMask = nullptr,
                                            MtaShaderConstantUsage* outConstantUsage = nullptr );

    static bool SynthesizeFixedFunctionHLSL( bool         isPixelShader,
                                             int          vertexFormat,
                                             std::string& outHlsl );

    static void ConvertD3D9DepthBiasToReversedZDX11( float  d3d9DepthBias,
                                                     float  d3d9SlopeBias,
                                                     int&   outDx11DepthBias,
                                                     float& outDx11SlopeBias );

private:
    CMtaShaderBridge() = default;
    ~CMtaShaderBridge();
    CMtaShaderBridge( const CMtaShaderBridge& ) = delete;
    CMtaShaderBridge& operator=( const CMtaShaderBridge& ) = delete;

    struct Impl;
    Impl* m_pImpl = nullptr;
};
