#ifndef D3DRenderer_h__
#define D3DRenderer_h__
class CD3D1XStateManager;
class CMtaBridge;
class CD3DRenderer
{
public:
    /*! \brief Initializes D3D renderer.

       Initializes window handle, GPUs and display mode lists.
     */
    CD3DRenderer( HWND& window );
    /*! \brief Releases D3D interfaces.

       Releases adapters and DXGIFactory.
     */
    ~CD3DRenderer();

    /*! \brief Initializes D3D device.

      Initializes device, immediate context and swap chain.
     */
    bool InitDevice();
    /*!
       Releases D3D device interfaces.
     */
    void DeInitDevice();
    /*! \brief Begins camera rendering.

       Sets camera frame and depthstencilbuffer to output merger stage.
     */
    void BeginUpdate( RwCamera *camera );
    /*! \brief Ends camera rendering.

       Resets output merger stage state.
     */
    void EndUpdate( RwCamera *camera );
    /*!
       Clears camera framebufer and/or depthstencilbufer.
     */
    void Clear( RwCamera *camera, RwRGBA& color, RwInt32 flags );
    /*!
       Shows image on the screen
     */
    void Present( bool VSync );
    // Records the host's mode each frame so a boot echo can be told from a request.
    void ObserveHostMode();
    /*!
       Draws indexed primitive.
     */
    void DrawIndexed( UINT indexCount, UINT startIndex, UINT baseVertex );
    /*!
       Returns avaliable video memory.
     */
    unsigned int			getAvaliableTextureMemory();
    /*!
       Returns d3d device pointer.
     */
    ID3D11Device*			getDevice() { return m_pd3dDevice; }
    /*!
       Returns d3d context pointer.
     */
    ID3D11DeviceContext*	getContext() { return m_pImmediateContext; }
    /*!
       Returns current feature level.
     */
    D3D_FEATURE_LEVEL		&getFeatureLevel() { return m_featureLevel; }
    /*!
       Returns found adapter count.
     */
    UINT					getAdapterCount() { return m_vAdapters.size(); }
    /*!
       Returns selected adapter id.
     */
    UINT					getCurrentAdapter() { return m_uiCurrentAdapter; }
    /*!
       Returns selected adapter mode id.
     */
    UINT					getCurrentAdapterMode() { return m_uiCurrentAdapterMode; }
    // True once the mode the next device renders at is decided.
    static bool				isModeDecided() { return s_bModeDecided; }
    /*!
       Changes selected adapter id.
     */
    void					setCurrentAdapter( UINT n ) { if ( n < getAdapterCount() ) m_uiCurrentAdapter = n; }
    // False past the end. Decides the mode only when a device exists: the game applies boot mode first.
    bool					setCurrentAdapterMode( UINT n )
    {
        if ( n >= getAdapterModeCount() )
            return false;
        m_uiCurrentAdapterMode = n;
        if ( m_pd3dDevice != nullptr )
        {
            s_bModeDecided = true;
            s_bModeDecidedByRestore = false;
        }
        return true;
    }
    /*!
       Returns avaliable adapter mode count.
     */
    UINT					getAdapterModeCount() { return m_vAdapterModes.size(); }
    // Past the end, the first entry, or the desktop when the list is empty.
    DXGI_MODE_DESC			getAdapterModeDesc( UINT n )
    {
        if ( n < getAdapterModeCount() ) return m_vAdapterModes[n];
        // The game reads a zeroed description as a zero size, so an empty list reports the desktop instead.
        if ( m_vAdapterModes.empty() ) return m_desktopMode;
        return m_vAdapterModes[0];
    }
    /*!
       Returns selected adapter mode description.
     */
    DXGI_MODE_DESC			getCurrentAdapterModeDesc()
    {
        // The list comes back empty when enumeration failed, and the render path reads this every frame.
        if ( m_uiCurrentAdapterMode < m_vAdapterModes.size() ) return m_vAdapterModes[m_uiCurrentAdapterMode];
        if ( m_vAdapterModes.empty() ) return m_desktopMode;
        return m_vAdapterModes[0];
    }
    /*!
       Returns the desktop mode of the selected output, else the largest mode it reported, else zeroed.
     */
    DXGI_MODE_DESC			getDesktopModeDesc() { return m_desktopMode; }
    /*!
       Returns selected adapter name.
     */
    const char*				getAdapterInfo( UINT n );
    /*!
       Returns selected adapter id.
     */
    IDXGISwapChain*		getSwapChain() { return m_pSwapChain; }
    /*!
       Returns window handle.
     */
    HWND					getHWND() { return m_hWnd; }
    UINT					getWidth() const { return m_uiWidth; }
    UINT					getHeight() const { return m_uiHeight; }
    void					setSize( UINT w, UINT h ) { m_uiWidth = w; m_uiHeight = h; }
    /*!
       Starts debugging event.
     */
    void BeginDebugEvent( LPCWSTR name )
    {
        if ( m_pRenderingAnnotation != nullptr )
            m_pRenderingAnnotation->BeginEvent( name );
    }
    /*!
       Ends debugging event.
     */
    void EndDebugEvent()
    {
        if ( m_pRenderingAnnotation != nullptr )
            m_pRenderingAnnotation->EndEvent();
    }

private:
    HWND					m_hWnd = nullptr;
    D3D_DRIVER_TYPE         m_driverType = D3D_DRIVER_TYPE_NULL;
    D3D_FEATURE_LEVEL       m_featureLevel = D3D_FEATURE_LEVEL_11_0;
    IDXGIFactory*			m_pdxgiFactory = nullptr;
    ID3D11Device*           m_pd3dDevice = nullptr;
    ID3D11DeviceContext*    m_pImmediateContext = nullptr;
    IDXGISwapChain*         m_pSwapChain = nullptr;
    IDXGISwapChain1*        m_pSwapChain1 = nullptr;
    ID3D11Debug*			m_pDebug = nullptr;
    ID3DUserDefinedAnnotation* m_pRenderingAnnotation = nullptr;
    UINT					m_uiWidth = 0,
        m_uiHeight = 0,
        m_uiCurrentAdapter = 0,
        m_uiCurrentAdapterMode = 0;
    std::vector <IDXGIAdapter*>	m_vAdapters{};
    std::vector <DXGI_MODE_DESC>	m_vAdapterModes{};
    // Last host index seen; zero is unset, and is what the host holds before settings load.
    UINT					m_uiObservedHostMode = 0;
    // Set by the restore and setCurrentAdapterMode; the second names which. Cleared with the renderer.
    static bool				s_bModeDecided;
    static bool				s_bModeDecidedByRestore;
    // Desktop size of the selected output, or its largest mode. Survives the mode list coming back empty.
    DXGI_MODE_DESC			m_desktopMode{};
    char					m_sAdapterInfo[80]{};
    // Null unless MTA's 9 device exists, in which case that device presents and this renderer doesnt.
    CMtaBridge*				m_pMtaBridge = nullptr;
public:
    CMtaBridge*             getMtaBridge() const { return m_pMtaBridge; }
    void                    SyncMtaMainCameraTransforms( const RwMatrix& view, const RwMatrix& unjitteredStdZProj, const RwMatrix* pRevZProj = nullptr );
};

#endif // D3DRenderer_h__
