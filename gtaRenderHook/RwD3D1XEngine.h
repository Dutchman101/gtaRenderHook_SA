#pragma once
#include <atomic>
#include "RwRenderEngine.h"
#include "D3DRenderer.h"
class CD3DRenderer;
class CD3D1XIm2DPipeline;
class CD3D1XIm3DPipeline;
class CD3D1XDefaultPipeline;
class CD3D1XSkinPipeline;
class CD3D1XVertexDeclarationManager;
/*!
    \brief Graphics matrix(in homogenous space)

    RenderWare treated all matrices the same, but often in graphics
    we need to use 4th column-vector so this structure is needed to
    remap renderware matrices to 4x4 matrices.
*/
struct RwGraphicsMatrix
{
    RwV4d m[4];
};
// RwFrameGetLTM walks the parent chain; its result cant change between the meshes of 1 atomic, so 1 fetch per atomic is safe.
class CLazyAtomicFrameLtm
{
public:
    // The type is checked rather than assumed, so a non-atomic yields no matrix; the default pipeline passes its own type because it already tested it.
    explicit CLazyAtomicFrameLtm( void* pObject, RwUInt8 type = rpATOMIC )
        : m_pAtomic( ( pObject != nullptr && type == rpATOMIC ) ? static_cast<RpAtomic*>( pObject ) : nullptr ) {}

    RwMatrix* Get()
    {
        if ( !m_bFetched )
        {
            m_bFetched = true;
            m_pLtm = ( m_pAtomic != nullptr && m_pAtomic->object.object.parent != nullptr )
                         ? RwFrameGetLTM( static_cast<RwFrame*>( m_pAtomic->object.object.parent ) )
                         : nullptr;
        }
        return m_pLtm;
    }

private:
    RpAtomic* m_pAtomic = nullptr;
    RwMatrix* m_pLtm = nullptr;
    bool      m_bFetched = false;
};
class CRwD3D1XEngine :
    public CIRwRenderEngine
{
public:
    CRwD3D1XEngine( CDebug* d );
    CD3DRenderer*			getRenderer() { return m_pRenderer; }

private:// D3D11 Instance methods.
    RxInstanceData* m_D3DInstance( void* object, void* instanceObject, RwUInt8 type, RwResEntry ** repEntry, RpD3DMeshHeader* mesh, RxD3D9AllInOneInstanceCallBack instance, int bNativeInstance );

protected:
    RxInstanceData* m_D3DSkinInstance( void* object, void* instanceObject, RwResEntry ** repEntry, RpD3DMeshHeader* mesh );

private:// D3D11 API objects
    CD3DRenderer*			m_pRenderer = nullptr;
    CD3D1XIm2DPipeline*		m_pIm2DPipe = nullptr;
    CD3D1XIm3DPipeline*		m_pIm3DPipe = nullptr;
    CD3D1XDefaultPipeline*	m_pDefaultPipe = nullptr;
    CD3D1XSkinPipeline*		m_pSkinPipe = nullptr;

private://Virtual methods.
    virtual bool Open( HWND ) override;
    virtual bool Close() override;
    virtual bool Start() override;
    virtual bool Stop() override;

    virtual bool GetNumModes( int& ) override;
    virtual bool GetModeInfo( RwVideoMode&, int ) override;
    virtual bool UseMode( int ) override;
    virtual bool GetMode( int& ) override;

    virtual bool Focus( bool ) override;
    virtual bool Standards( int*, int ) override;


    virtual bool GetNumSubSystems( int& ) override;
    virtual bool GetSubSystemInfo( RwSubSystemInfo&, int ) override;
    virtual bool GetCurrentSubSystem( int& ) override;
    virtual bool SetSubSystem( int ) override;

    virtual bool GetTexMemSize( int& ) override;
    virtual bool GetMaxTextureSize( int& ) override;
    virtual int  GetMaxMultiSamplingLevels() override;
    virtual void SetMultiSamplingLevels( int ) override;

    virtual bool BaseEventHandler( int State, int* a2, void* a3, int a4 ) override;

    virtual bool RenderStateSet( RwRenderState, UINT ) override;
    virtual bool RenderStateGet( RwRenderState, UINT& ) override;

    virtual bool Im2DRenderPrimitive( RwPrimitiveType primType, RwIm2DVertex *vertices, RwUInt32 numVertices ) override;
    virtual bool Im2DRenderIndexedPrimitive( RwPrimitiveType primType, RwIm2DVertex *vertices, RwUInt32 numVertices, RwImVertexIndex *indices, RwInt32 numIndices ) override;

    virtual bool RasterCreate( RwRaster *raster, UINT flags ) override;
    virtual bool RasterDestroy( RwRaster *raster ) override;

    virtual bool NativeTextureRead( RwStream *stream, RwTexture** tex ) override;

    virtual bool RasterLock( RwRaster *raster, UINT flags, void** data ) override;
    virtual bool RasterUnlock( RwRaster *raster ) override;

    virtual bool CameraClear( RwCamera *camera, RwRGBA *color, RwInt32 flags ) override;
    virtual bool CameraBeginUpdate( RwCamera *camera ) override;
    virtual bool CameraEndUpdate( RwCamera *camera ) override;

    virtual bool RasterShowRaster( RwRaster *raster, UINT flags ) override;

    virtual bool AtomicAllInOneNode( RxPipelineNode *self, const RxPipelineNodeParam *params ) override;
    virtual bool SkinAllInOneNode( RxPipelineNode * self, const RxPipelineNodeParam * params ) override;

    virtual void DefaultRenderCallback( RwResEntry *repEntry, void *object, RwUInt8 type, RwUInt32 flags ) override;
    virtual RwBool DefaultInstanceCallback( void *object, RxD3D9ResEntryHeader *resEntryHeader, RwBool reinstance ) override;

    virtual RwBool Im3DSubmitNode() override;

    virtual void SetTexture( RwTexture * tex, int Stage ) override;

    // Inherited via CIRwRenderEngine
    virtual void SetRenderTargets( RwRaster ** rasters, RwRaster *zBuffer, RwUInt32 rasterCount ) override;

public:
    /*!
        Returns true for cameras rendered with reversed Z (near = 1, far = 0) into a float depth buffer.
    */
    static bool IsReversedZCamera( RwCamera *camera );
    // True for the mode index asked for before the device existed, which the game repeats once up.
    static bool IsBootModeEcho( unsigned int modeIndex );
    void SetRenderTargetsAndUAVs( RwRaster ** rasters, RwRaster ** uavs, RwRaster *zBuffer, RwUInt32 rasterCount, RwUInt32 uavCount, RwUInt32 uavStart );
    // Binds the same targets SetRenderTargets would bind, without clearing them. The post-tonemap overlays bind the
    // camera target to draw over a frame that is already finished, so a clearing bind there erases what they land on.
    void BindRenderTargetsNoClear( RwRaster ** rasters, RwRaster *zBuffer, RwUInt32 rasterCount );
    void ReloadTextures();
    RwRaster * CreateD3D9Raster( RwInt32 width, RwInt32 height, D3DFORMAT format, RwInt32 flags );
    std::list<RwRaster*> m_pRastersToReload{};
    bool m_bScreenSizeChanged = false;
    // A resize that freed the camera raster and couldnt rebuild it leaves nothing to compare, so the request is carried here rather than dropped.
    bool m_bFrameRasterRebuildPending = false;
    // Frames left before the next attempt. 0 attempts now, armed only after a failed attempt.
    int m_nFrameRebuildRetryDelay = 0;
};

// True only between a Start that finished building every manager and pipeline and the first release in Stop, and false
// again from the moment a Stop or a Close begins. Atomic because a host can drive frames on its own thread.
inline std::atomic<bool> g_bRenderEngineFrameReady{ false };

// The engine the RenderWare dispatch calls through, or null when there is none.
inline CRwD3D1XEngine *RenderHookEngine()
{
    return static_cast<CRwD3D1XEngine *>( g_pRwCustomEngine );
}

// A renderer exists, so the entry points that only reach the renderer can run. Wider than the frame gate below, because a
// pipeline built during Start creates rasters through these same entry points.
inline bool IsRendererOpen()
{
    CRwD3D1XEngine *pEngine = RenderHookEngine();
    return pEngine != nullptr && pEngine->getRenderer() != nullptr;
}

// A renderer exists and both parts of its device binding exist. Narrower than the test above for the window between a Stop
// and the next Start: the renderer object survives there, so that test answers true and every call below would reach a
// device that isnt there. The context is tested with it because InitDevice assigns the device then the context and
// DeInitDevice releases them in the opposite order, and RasterLock and RasterUnlock reach the context.
inline bool IsRendererDeviceReady()
{
    CRwD3D1XEngine *pEngine = RenderHookEngine();
    if ( pEngine == nullptr )
        return false;
    CD3DRenderer *pRenderer = pEngine->getRenderer();
    if ( pRenderer == nullptr )
        return false;
    return pRenderer->getDevice() != nullptr && pRenderer->getContext() != nullptr;
}

// Everything a frame draws through exists. Stop releases the managers and pipelines before the device and Close deletes the
// renderer, so a frame arriving after either began would reach a null pointer; the wrappers refuse on this instead.
inline bool IsRenderFrameReady()
{
    return g_bRenderEngineFrameReady.load( std::memory_order_acquire ) && IsRendererOpen();
}

