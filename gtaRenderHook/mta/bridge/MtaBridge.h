#pragma once
#include <cstddef>
#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11SamplerState;
struct ID3D11BlendState;
struct ID3D11DepthStencilState;
struct ID3D11RasterizerState;
struct IDXGISwapChain;
struct IDirect3D9;
struct IDirect3DDevice9;
struct IDirect3DTexture9;
struct IDirect3DSurface9;
struct IDirect3DPixelShader9;
struct MtaRowCopyPool;

// Presents the Direct3D 11 frame through the MTA client's Direct3D 9 device, hosts in-game
// PreFX / PostColorFilter / PreHUD passes with synced unjittered standard-Z camera matrices and depth,
// and exposes validated runtime MTA interfaces for MtaShaderBridge.
class CMtaBridge
{
public:
    CMtaBridge() = default;
    ~CMtaBridge();

    CMtaBridge( const CMtaBridge& ) = delete;
    CMtaBridge& operator=( const CMtaBridge& ) = delete;

    // Must run on the window thread: 9 only allows creating and resetting a device there.
    bool Init( ID3D11Device* pDevice, ID3D11DeviceContext* pContext, IDXGISwapChain* pSwapChain, HWND hWnd );

    // Call while the 11 objects handed to Init are alive, since the surfaces reference them.
    void Shutdown();

    bool IsActive() const { return m_bActive; }

    // True when MTA's CEntity::Render stub is present; the render paths then rely on it for the handler notification.
    bool HasEntityRenderHook() const { return m_bEntityRenderHookPresent; }

    // False while the device window cannot consume a frame: minimised, destroyed, or collapsed to no client area. A
    // windowed Direct3D 9 present has nowhere to go in that state, so the call stalls and the frame never returns.
    // The caller's own present cannot place a frame in that state either, so it needs this answer and not only the
    // bridge's. Not const because a refusal is reported once, and both routes to the window ask this same question.
    bool CanPresentToWindow();

    // True when a managing host is loaded; the mode-list and stored-mode changes are gated on it.
    static bool IsManagedHost();

    // True when MTA runtime modules (multiplayer_sa.dll and core.dll) are both loaded.
    static bool IsMtaRuntimePresent();

    // Active bridge instance for the live renderer device, or null outside device lifetime.
    static CMtaBridge* GetActiveBridge();

    IDirect3DDevice9* GetD3D9Device() const { return m_pDevice9; }
    void* GetCoreInterface() const { return m_pCore; }
    // Both return the pointer the last resolve stored; neither is a lifetime guarantee, since the object belongs to the game.
    void* GetRenderItemManager() const { return m_pRenderItemMgr; }
    void* GetRenderWare() const { return m_pRenderWare; }
    IDirect3DTexture9* GetSavedSceneDepthTex9() const { return m_pSavedSceneDepthTex9; }
    ID3D11ShaderResourceView* GetStdZDepthSRV() const { return m_pDepthConvertSRV11; }

    // Stores main scene view and unjittered standard-Z [0,1] / reversed-Z [1,0] projections and pushes std-Z to D3D9.
    void SyncMainCameraTransforms( const RwMatrix& view, const RwMatrix& unjitteredStdZProj, const RwMatrix* pRevZProj = nullptr );
    const float* GetMainViewMatrix() const { return m_bHasMainTransforms ? m_mMainView : nullptr; }
    const float* GetMainRevZProjMatrix() const { return m_bHasMainTransforms ? m_mMainRevZProj : nullptr; }
    // The camera snapshot is taken before the frame's subpixel offset is chosen, so the cached projection has to be
    // nudged to match the depth the G-buffer pass actually wrote.
    void         ApplyMainProjectionJitter( float offsetX, float offsetY );

    // Ensures current frame standard-Z [0,1] DX11 depth SRV is up-to-date for shader DEPTHBUFFER bindings.
    bool UpdateStdZDepthSRV( RwRaster* pDepthBuffer );

    // Temporarily overrides D3D9 World/View/Projection matrices for shader evaluation, then restores.
    void SetTempD3D9WorldViewProj( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj );
    // Writes the cached World/View/Projection matrices back to a D3D9 device. A caller that overrode the transforms
    // on a device it obtained earlier passes that device here, so the write lands on the same one the override went
    // to; the bridge's current device is used when the argument is null, which is what the frame's own callers want.
    HRESULT RestoreMainD3D9Transforms( IDirect3DDevice9* pDevice = nullptr );
    // Writes clean render/stage/sampler state to pDevice (or bridge device); returns the 1st refused setter or S_OK.
    HRESULT ApplyCleanD3D9RenderState9( IDirect3DDevice9* pDevice = nullptr );

    // Resolves MTA hooks safely and dispatches CClouds_RenderSkyPolys -> PreDrawWorld before G-buffer.
    void InvokePreDrawWorld();

    // Runs Post-Tonemap MTA in-game stages (PreFX, PostColorFilter, PreHUD) with color and [0,1] depth.
    // Skipped or refused stages report 1 line per streak through the bridge diagnostics.
    void RunInGameMtaPasses( RwRaster* pColorFramebuffer, RwRaster* pDepthBuffer );

    // Binds world textures for an entity draw; outEntered says a matching post is owed. A null RwObject is refused (8645).
    bool BeginMtaEntityRender( void* pEntity, bool& outEntered );
    void EndMtaEntityRender( void* pEntity );

    // How many entity renders are open. Nesting is normal, so the count records what is open rather than indicating a
    // fault; the entry record carries it so the depth at which a render path was entered is available from the log
    // rather than worked out afterwards.
    int m_iEntityRenderDepth = 0;
    // How many entity renders have been recorded this session. The bound is on the number of records, not on the depth
    // at which they are taken, because depth is a nesting level and stays small on every frame; a depth test would
    // record the whole session's nesting on the first frames and nothing afterwards.
    int m_iEntityRenderLogged = 0;

    // Closes the entity render scope on destruction, so an early return inside the path cannot leave it open. The flag
    // records whether the open reached MTA, which is not the same as whether MTA allowed the draw: MTA calls its post
    // callback after a pre that refused, so a refused open still has to be closed even though the caller does not draw.
    struct MtaEntityRenderScope
    {
        CMtaBridge* bridge;
        void*       entity;
        bool        armed;

        MtaEntityRenderScope( CMtaBridge* pBridge, void* pEntity, bool bEntered )
            : bridge( pBridge ), entity( pEntity ), armed( bEntered ) {}

        MtaEntityRenderScope( const MtaEntityRenderScope& ) = delete;
        MtaEntityRenderScope& operator=( const MtaEntityRenderScope& ) = delete;

        ~MtaEntityRenderScope()
        {
            if ( armed && bridge != nullptr )
                bridge->EndMtaEntityRender( entity );
        }
    };

    // Returns resolved internal core shader apply/begin/end entrypoints when validated.
    void GetResolvedShaderCalls( void** ppfnApplyParams, void** ppfnApplyCommon, void** ppfnApplyMapped,
                                 void** ppfnEffectBegin, void** ppfnEffectEnd ) const;

    // What a frame the bridge handled came to. Failed means nothing was presented and the caller must present the chain,
    // which is the answer a bool gave as false. The other two both leave the frame with the bridge, and the caller cannot
    // tell them apart from a bool: one frame drew its scene and one presented without drawing, and a reader of the trace
    // needs the difference because the second is a frame that changed nothing on screen.
    enum class EMtaCompositeOutcome
    {
        Failed,
        PresentedWithoutScene,
        Presented
    };

    // Copies the frame just rendered and presents it, which also runs MTA's post frame pulse and its
    // interface draw. Returns Failed when nothing was presented and the caller must present the chain.
    EMtaCompositeOutcome Composite( bool bVSync );

private:
    bool CreateD3D9Device();
    bool CreateTargets();
    bool CreateDepthUploadTargets();
    bool EnsureFullscreenPipeline11();
    bool AcquireBackBuffer();
    bool CreateReadbackTarget();
    bool EnsureFrameSwapShader();
    bool CreateSharedTarget();
    bool ResetD3D9();
    bool RecoverDevice();
    bool ResolveMtaRuntime();
    bool CachedModulesCurrent();
    void ClearResolvedRuntime();
    bool UploadBackBufferToTexture9( bool forceOpaqueAlpha );
    bool ConvertStdZDepthToRT11( RwRaster* pDepthBuffer );
    bool UploadStdZDepthToD3D9Texture();
    // Sets target, viewport, shaders and stages with no capture; one bracket uploads to one or two depth surfaces and exits restore named slots.
    bool UploadDepthToD3D9Surface( IDirect3DSurface9* pTargetDSV, IDirect3DSurface9* pSecondTargetDSV = nullptr );
    bool ReadbackD3D9BackBufferToDX11( IDirect3DSurface9* pBackBuffer, RwRaster* pColorFramebuffer );
    void PushTransformsToD3D9( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj );

    // One bit per reason the frame copy can fail, so each reason reaches the log once.
    enum FrameCopyFailure : unsigned int
    {
        FRAME_COPY_MAP_FAILED = 1u << 0,
        FRAME_COPY_LOCK_FAILED = 1u << 1,
        FRAME_COPY_PITCH_TOO_NARROW = 1u << 2,
        FRAME_COPY_TARGET_MISSING = 1u << 3,
        FRAME_COPY_SOURCE_PITCH_TOO_NARROW = 1u << 4,
        FRAME_COPY_UPDATE_FAILED = 1u << 5,
        FRAME_COPY_SHARED_FALLBACK_FAILED = 1u << 6,
        FRAME_COPY_TARGET_UNLOCKABLE = 1u << 7
    };

    void NoteRequestedVSync( bool bVSync );
    void ReportTransformRestoreFailure( HRESULT hr );
    void FillPresentParameters( D3DPRESENT_PARAMETERS& parameters ) const;
    void ReportFrameCopyFailure( unsigned int uiReason, const char* pReason );
    void EnsureMtaRowCopyPoolReady();
    bool UploadReadback( bool forceOpaqueAlpha );
    // The same three answers as Composite, because this is where the difference between a frame that drew and a frame that
    // presented without drawing is decided.
    EMtaCompositeOutcome DrawAndPresent();
    void ReleaseTargets();
    void ReleaseDepthTargets();
    // Every report-once flag in 1 list, so a device loss or target rebuild re-arms the whole diagnostic set as a group.
    void ResetReportFlags();

    ID3D11Device*             m_pDevice = nullptr;
    ID3D11DeviceContext*      m_pContext = nullptr;
    IDXGISwapChain*           m_pSwapChain = nullptr;

    // The buffer the frame was rendered into. Kept as a texture because the chain is only read now.
    ID3D11Texture2D*          m_pBackBuffer = nullptr;
    // System memory copy of the frame, used by the copy route.
    ID3D11Texture2D*          m_pStaging = nullptr;
    // The frame as the 9 side opens it, with no system memory in between. Held only while the shared route is live.
    ID3D11Texture2D*          m_pShared = nullptr;
    // Set once a shared-route conversion resource failure was reported, so the refusal is logged once.
    bool                      m_bSharedOpaqueFallbackReported = false;
    // Shared-route upload conversion resources: source texture/SRV, opaque-alpha DX11 target/view and its shader.
    ID3D11Texture2D*          m_pSharedUploadSource = nullptr;
    ID3D11ShaderResourceView* m_pSharedUploadSRV11 = nullptr;
    ID3D11Texture2D*          m_pSharedOpaque = nullptr;
    ID3D11RenderTargetView*   m_pSharedRTV11 = nullptr;
    ID3D11PixelShader*        m_pSharedOpaquePS11 = nullptr;

    // DX11 -> D3D9 depth conversion pipeline (1.0 - reversedZ -> [0,1] standard-Z).
    ID3D11Texture2D*          m_pDepthConvertRT11 = nullptr;
    ID3D11RenderTargetView*   m_pDepthConvertRTV11 = nullptr;
    ID3D11ShaderResourceView* m_pDepthConvertSRV11 = nullptr;
    // Separate B8G8R8A8_UNORM encode target used only for the D3D9 A8R8G8B8 upload when D3D9 R32F is unavailable.
    ID3D11Texture2D*          m_pDepthRgbaRT11 = nullptr;
    ID3D11RenderTargetView*   m_pDepthRgbaRTV11 = nullptr;
    ID3D11Texture2D*          m_pDepthStaging11 = nullptr;
    ID3D11VertexShader*       m_pFullscreenVS11 = nullptr;
    ID3D11PixelShader*        m_pDepthConvertPS11 = nullptr;
    ID3D11PixelShader*        m_pDepthRgbaEncodePS11 = nullptr;
    ID3D11SamplerState*       m_pPointSampler11 = nullptr;
    ID3D11BlendState*         m_pOpaqueBlend11 = nullptr;
    ID3D11DepthStencilState*  m_pNoDepthState11 = nullptr;
    ID3D11RasterizerState*    m_pNoCullState11 = nullptr;

    // Readback conversion target/pipeline: raw D3D9 scanout bytes are uploaded once and swizzled/opacified on the GPU.
    ID3D11Texture2D*          m_pReadbackRaw11 = nullptr;
    ID3D11Texture2D*          m_pReadbackStaging11 = nullptr;
    ID3D11ShaderResourceView* m_pReadbackRawSRV11 = nullptr;
    ID3D11PixelShader*        m_pReadbackConvertPS11 = nullptr;
    MtaRowCopyPool*           m_pRowCopyPool = nullptr;
    // Set once the row-copy pool allocation failure reached the record sink; reset with the other report-once flags.
    bool                      m_bRowCopyPoolAllocationReported = false;
    // Set once the row-copy work creation failure reached the record sink; kept separate so allocation cannot silence
    // it, reset with the other report-once flags.
    bool                      m_bRowCopyPoolWorkReported = false;

    IDirect3D9*               m_pD3D9 = nullptr;
    IDirect3DDevice9*         m_pDevice9 = nullptr;
    IDirect3DTexture9*        m_pTexture9 = nullptr;
    IDirect3DTexture9*        m_pFrameStagingSys9 = nullptr;
    IDirect3DTexture9*        m_pDepthUploadTex9 = nullptr;
    IDirect3DTexture9*        m_pDepthUploadSys9 = nullptr;
    // True when the depth upload texture is a dynamic default-pool target whose lock may discard; false uses a
    // default-pool receiver updated from a system-memory texture with UpdateTexture.
    bool                      m_bDepthUploadDynamic = false;
    // Set when the upload texture is the target's own memory via a shared handle, so the readback must not lock it.
    bool                      m_bDepthShared11 = false;
    // Same rule as the depth upload texture: true when made dynamic, the only pool whose lock may discard.
    bool                      m_bFrameTextureDynamic = false;
    // True when the upload texture uses an X8 format, whose undefined alpha lane samples as 1.0, so no alpha pass is needed.
    bool                      m_bFrameTextureOpaqueFormat = false;
    IDirect3DSurface9*        m_pReadbackSurf9 = nullptr;
    IDirect3DSurface9*        m_pDefaultDSV9 = nullptr;
    IDirect3DPixelShader9*    m_pDepthUploadPS9 = nullptr;
    // Swaps red and blue and forces opaque alpha while sampling a frame texture stored in the frame's channel order.
    IDirect3DPixelShader9*    m_pFrameSwapPS9 = nullptr;
    bool                      m_bFrameSwapCompileFailed = false;
    IDirect3DTexture9*        m_pSavedSceneDepthTex9 = nullptr;
    D3DFORMAT                 m_DepthUploadFormat9 = D3DFMT_UNKNOWN;
    D3DFORMAT                 m_BackBufferFormat9 = D3DFMT_X8R8G8B8;

    // Cached unjittered main camera matrices (standard-Z [0,1] and reversed-Z [1,0] projections).
    float                     m_mMainView[16]{};
    float                     m_mMainStdProj[16]{};
    float                     m_mMainRevZProj[16]{};
    bool                      m_bHasMainTransforms = false;
    bool                      m_bDepthConvertedThisFrame = false;

    // Validated runtime MTA hook slots and interfaces (inert in SP).
    using TMtaVoidHandler = void ( __cdecl * )();
    using TMtaEntityPreFn = bool ( __cdecl * )( void* );
    using TMtaEntityPostFn = void ( __cdecl * )( void* );
    TMtaVoidHandler*          m_ppPreRenderSkyHandler = nullptr;
    TMtaVoidHandler*          m_ppPreFxHandler = nullptr;
    TMtaVoidHandler*          m_ppPostColorFilterHandler = nullptr;
    TMtaVoidHandler*          m_ppPreHudHandler = nullptr;
    TMtaEntityPreFn           m_pfnEntityRenderPre = nullptr;
    TMtaEntityPostFn          m_pfnEntityRenderPost = nullptr;

    // multiplayer_sa span from ResolveMtaRuntime, kept so per-entity entry and exit dont walk module headers.
    uintptr_t                 m_multiBase = 0;
    size_t                    m_multiSize = 0;
    // Set when the 0x534310 stub resolves; presence only, it chooses whether the non-road pre still has to notify.
    bool                      m_bEntityRenderHookPresent = false;

    // Cached handles and spans: constant while the modules stay loaded, cleared only on a failed presence probe.
    HMODULE                   m_hMultiModule = nullptr;
    HMODULE                   m_hCoreModule = nullptr;
    HMODULE                   m_hGameModule = nullptr;
    HMODULE                   m_hClientModule = nullptr;
    bool                      m_bModulesCached = false;
    uintptr_t                 m_coreBase = 0;
    size_t                    m_coreSize = 0;
    uintptr_t                 m_gameBase = 0;
    size_t                    m_gameSize = 0;
    uintptr_t                 m_clientBase = 0;
    size_t                    m_clientSize = 0;
    // The harvest slot, not the handler in it: the session clears handlers, so it is read again on every resolve.
    void*                     m_pResolvedHandlerSlot = nullptr;

    void*                     m_pCore = nullptr;
    void*                     m_pGame = nullptr;
    void*                     m_pGraphics = nullptr;
    void*                     m_pRenderItemMgr = nullptr;
    void*                     m_pRenderWare = nullptr;
    void*                     m_pfnApplyShaderParams = nullptr;
    void*                     m_pfnApplyCommonHandles = nullptr;
    void*                     m_pfnApplyMappedHandles = nullptr;
    void*                     m_pfnEffectBegin = nullptr;
    void*                     m_pfnEffectEnd = nullptr;
    // A completed core shader-helper scan is not repeated until the device resets, the runtime clears, or a
    // negative/outside-core result reaches its retry tick or sees a changed device-vtable slot.
    bool                      m_bShaderHelpersScanned = false;
    uintptr_t                 m_shaderHelpersDipFn = 0;
    ULONGLONG                 m_shaderHelpersRetryTick = 0;
    bool                      m_bRuntimeFullyResolved = false;
    bool                      m_bSceneRanThisFrame = false;

    HWND                  m_hWnd = nullptr;
    // Swap chain buffer size. Device and surfaces stay at it, since a reset would release MTA's default pool resources.
    unsigned int          m_uiSourceWidth = 0;
    unsigned int          m_uiSourceHeight = 0;
    // Size the surfaces were built at, checked against the frame size every frame.
    unsigned int          m_uiSurfaceWidth = 0;
    unsigned int          m_uiSurfaceHeight = 0;
    D3DFORMAT             m_TextureFormat = D3DFMT_UNKNOWN;

    bool                  m_bActive = false;
    bool                  m_bDeviceLost = false;
    bool                  m_bExtendedDevice = false;
    // Recorded once per lost episode: the first healthy cooperative-level check ends the streak.
    bool                  m_bPassSequenceDeviceLostReported = false;
    // Set once the texture holds a frame, since a fresh texture holds no defined content.
    bool                  m_bTextureHasFrame = false;
    // Set when the current back-buffer version has been uploaded to the D3D9 frame texture; cleared when the back
    // buffer changes, so a second present of the same frame does not re-upload it.
    bool                  m_bFrameTextureUploaded = false;
    // Set when the upload texture's outer channel order differs from the frame's, so red and blue must be swapped.
    bool                  m_bSwizzle = false;
    // Set when the channel swap runs while sampling the frame texture, so the upload copies the frame bytes unchanged.
    bool                  m_bSwapOnSample = false;
    // Set when the frame reaches the 9 side through a shared handle rather than through the readback copy.
    bool                  m_bShared = false;
    // The interval is taken only when the device is created and when it is reset, and a reset is performed only for a
    // device that has been lost. It starts false because a composite that succeeds returns to the caller before the
    // engine presents its own chain, so this device's present is the only one on that frame and its interval is the
    // only wait in it. CanPresentToWindow already refuses the windows whose present would not return, and a refresh
    // wait is the one part of that risk it cannot see, so the created interval leaves it out.
    bool                  m_bVSync = false;
    // The interval NoteRequestedVSync was last asked for, applied by the next Reset. The request cannot be honoured
    // where it is made, because the interval is taken at no other point and only a lost device may be reset.
    bool                  m_bRequestedVSync = false;
    bool                  m_bIntervalMismatchReported = false;
    bool                  m_bSizeMismatchReported = false;
    // Set once a reset failed for something other than loss, so it is reported once.
    bool                  m_bResetFailureReported = false;
    // Set once the chain buffer failed to open, so a chain that stays unreadable is reported once.
    bool                  m_bBackBufferFailureReported = false;
    // Set once the chain buffer reported no size, which a minimized window does on every frame.
    bool                  m_bBackBufferSizeReported = false;
    // Set once a frame was refused because the window could not take it, and cleared by the frame that presents again.
    // Both routes to the window refuse on the same state, so a persistent refusal would say nothing new, and the first
    // one is the one the file has to carry.
    bool                  m_bWindowRefusalReported = false;
    bool                  m_bDepthUploadFailedReported = false;
    bool                  m_bDepthUploadSkippedReported = false;
    // Set when a frame wanted a D3D9 depth copy and the standard-Z conversion produced nothing. Its own flag, because a
    // conversion that failed and a frame that wanted no copy are different faults and one must not silence the other.
    bool                  m_bDepthConversionFailedReported = false;
    // Set once the runtime resolution reported its outcome, so a session that reconnects doesnt repeat it.
    bool                  m_bResolveOutcomeReported = false;
    bool                  m_bClientModulePendingReported = false;
    // Reasons the frame copy already reported, so a persistent failure doesnt fill the log.
    unsigned int          m_uiFrameCopyFailuresReported = 0;
    // Frames in a row whose copy did not land. A run is what distinguishes a hiccup from a handle that stopped changing,
    // and it is counted rather than derived because the texture keeps the last good frame and cannot date it.
    unsigned long         m_ulConsecutiveFrameCopyFailures = 0;
    // Set once the scene quad, the swap-shader clear, or the scene close failed, and cleared by the next frame that
    // draws. A failure that persists is one line rather than one per frame, and the clear is what lets a later one
    // report again.
    bool                  m_bSceneDrawFailedReported = false;
    // The dead ends between the scene and the draw, each with its own flag so one cannot silence another: the device back
    // buffer, the render target bind, the base depth surface, the clear, and the present. Every one of them leaves the
    // frame to the chain without a frame in it, which is indistinguishable from a bridge that drew nothing unless the
    // path that stopped is named.
    bool                  m_bDeviceBackBufferReported = false;
    bool                  m_bTargetBindReported = false;
    bool                  m_bDepthAttachRefusedReported = false;
    bool                  m_bPreDrawDepthAttachRefusedReported = false;
    bool                  m_bFrameClearReported = false;
    bool                  m_bPresentRefusedReported = false;
    // Set once a target rebuild during device recovery failed, whether after a reset or from the D3D_OK retry path.
    // Cleared by the next rebuild that succeeds, so a rebuild that keeps failing is one line and a later one is told.
    bool                  m_bTargetRebuildReported = false;
    // The frame route last named: -1 before the first successful target build, 0 for system memory, 1 for a share. Held
    // across ReleaseTargets and a device recovery, so the line is emitted when the route is first known and again only
    // when a rebuild lands on a different one, which a reset for a larger size can do out of video memory.
    int                   m_iFrameRouteReported = -1;
    // Set once the in-game pass sequence was skipped because the window cannot consume a frame. Cleared by the next
    // sequence that runs, so a window left minimised is one line and a later refusal is still told.
    bool                  m_bWindowGateSkippedReported = false;
    // Per-step report flags clear only when their own write/read succeeds, so failures dont hide each other.
    bool                  m_bStateRestoreFailedReported = false;
    bool                  m_bSequenceBracketFailedReported = false;
    bool                  m_bSequenceCriticalStateReported = false;
    // The same record for the depth upload bracket, kept separate so a persistent failure there is not cleared by a
    // successful sequence elsewhere and left untold.
    bool                  m_bDepthUploadStateReported = false;
    bool                  m_bDepthUploadStateReadReported = false;
    bool                  m_bTransformRestoreFailedReported = false;
    bool                  m_bPresentStateRestoreFailedReported = false;
    bool                  m_bPresentStateReadFailedReported = false;
    bool                  m_bSequenceStateReadFailedReported = false;
    bool                  m_bSequenceReadbackFailedReported = false;
    // Set once an eligible GPU readback target could not start conversion and fell back to the CPU path.
    bool                  m_bReadbackGpuFallbackReported = false;
    bool                  m_bCleanPassStateReported = false;
    bool                  m_bPassDepthSurfaceReported = false;
    // Set once the entity pre and post callbacks were assigned from their order in the stub, because that order is the
    // only evidence for which is which and a reordered stub would otherwise look correct.
    bool                  m_bEntityCallbackOrderRecorded = false;
    // Set once the stub failed to yield two distinct callbacks, so the undecided verdict is told once rather than on
    // every frame that retries it.
    bool                  m_bEntityCallbacksUndecidedReported = false;
    bool                  m_bEffectWrapperShapeReported = false;
};
