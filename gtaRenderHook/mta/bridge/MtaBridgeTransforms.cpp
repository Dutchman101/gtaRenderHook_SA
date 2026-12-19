// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"

namespace
{
    void FillIdentityMatrix( D3DMATRIX& out )
    {
        std::memset( &out, 0, sizeof( out ) );
        out._11 = 1.0f;
        out._22 = 1.0f;
        out._33 = 1.0f;
        out._44 = 1.0f;
    }

    void RwMatrixToD3DMatrix( const RwMatrix& rw, D3DMATRIX& out )
    {
        out._11 = rw.right.x; out._12 = rw.right.y; out._13 = rw.right.z;
        out._21 = rw.up.x;    out._22 = rw.up.y;    out._23 = rw.up.z;
        out._31 = rw.at.x;    out._32 = rw.at.y;    out._33 = rw.at.z;
        out._41 = rw.pos.x;   out._42 = rw.pos.y;   out._43 = rw.pos.z;
        std::memcpy( &out._14, &rw.flags, sizeof( float ) );
        std::memcpy( &out._24, &rw.pad1, sizeof( float ) );
        std::memcpy( &out._34, &rw.pad2, sizeof( float ) );
        std::memcpy( &out._44, &rw.pad3, sizeof( float ) );
    }
} // namespace

void CMtaBridge::PushTransformsToD3D9( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj )
{
    if ( m_pDevice9 == nullptr )
        return;

    D3DMATRIX mat{};
    if ( pWorld != nullptr )
    {
        RwMatrixToD3DMatrix( *pWorld, mat );
        m_pDevice9->SetTransform( D3DTS_WORLD, &mat );
    }
    if ( pView != nullptr )
    {
        RwMatrixToD3DMatrix( *pView, mat );
        m_pDevice9->SetTransform( D3DTS_VIEW, &mat );
    }
    if ( pProj != nullptr )
    {
        RwMatrixToD3DMatrix( *pProj, mat );
        m_pDevice9->SetTransform( D3DTS_PROJECTION, &mat );
    }
}

void CMtaBridge::SyncMainCameraTransforms( const RwMatrix& view, const RwMatrix& unjitteredStdZProj, const RwMatrix* pRevZProj )
{
    if ( !m_bActive || m_pDevice9 == nullptr )
    {
        // The cached matrices describe one frame's camera. A sync that cannot store them must not leave the previous
        // frame's matrices marked as current, or the jitter and the shader slot would act on a camera that is gone.
        m_bHasMainTransforms = false;
        return;
    }

    D3DMATRIX d3dView{};
    D3DMATRIX d3dProj{};
    RwMatrixToD3DMatrix( view, d3dView );
    RwMatrixToD3DMatrix( unjitteredStdZProj, d3dProj );
    std::memcpy( m_mMainView, &d3dView, sizeof( m_mMainView ) );
    std::memcpy( m_mMainStdProj, &d3dProj, sizeof( m_mMainStdProj ) );
    if ( pRevZProj != nullptr )
    {
        D3DMATRIX revProj{};
        RwMatrixToD3DMatrix( *pRevZProj, revProj );
        std::memcpy( m_mMainRevZProj, &revProj, sizeof( m_mMainRevZProj ) );
    }
    else
    {
        std::memcpy( m_mMainRevZProj, m_mMainStdProj, sizeof( m_mMainRevZProj ) );
    }
    m_bHasMainTransforms = true;

    // RestoreMainD3D9Transforms refuses while the flag is clear, so the flag has to be set before the call or the
    // transforms cached just above are never pushed back to the device.
    RestoreMainD3D9Transforms();
}

// _31 and _32 of a row-major D3D projection are the NDC offset terms, which is what the subpixel jitter moves.
void CMtaBridge::ApplyMainProjectionJitter( float offsetX, float offsetY )
{
    // An abandoned bridge keeps its matrices but no longer re-snapshots them, so accumulating here would grow the
    // offset every frame with nothing to consume it. The guard matches the entry points that read the matrices.
    if ( !m_bActive || !m_bHasMainTransforms || ( offsetX == 0.0f && offsetY == 0.0f ) )
        return;

    m_mMainRevZProj[8]  += offsetX;
    m_mMainRevZProj[9]  += offsetY;
    m_mMainStdProj[8]   += offsetX;
    m_mMainStdProj[9]   += offsetY;
}

void CMtaBridge::SetTempD3D9WorldViewProj( const RwMatrix* pWorld, const RwMatrix* pView, const RwMatrix* pProj )
{
    if ( !m_bActive || m_pDevice9 == nullptr )
        return;

    if ( pWorld == nullptr )
    {
        D3DMATRIX id{};
        FillIdentityMatrix( id );
        m_pDevice9->SetTransform( D3DTS_WORLD, &id );
    }
    PushTransformsToD3D9( pWorld, pView, pProj );
}

HRESULT CMtaBridge::ApplyCleanD3D9RenderState9( IDirect3DDevice9* pDevice )
{
    IDirect3DDevice9* pDev9 = ( pDevice != nullptr ) ? pDevice : m_pDevice9;
    if ( pDev9 == nullptr )
        return E_FAIL;

    // Write fixed state directly instead of a D3DSBT_ALL block; keep setting after refusals and return the 1st failure.
    HRESULT hrFirstFailure = S_OK;
    const auto record = [&hrFirstFailure]( HRESULT hr )
    {
        if ( FAILED( hr ) && hrFirstFailure == S_OK )
            hrFirstFailure = hr;
    };
    record( pDev9->SetRenderState( D3DRS_LIGHTING, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_ZENABLE, D3DZB_TRUE ) );
    record( pDev9->SetRenderState( D3DRS_ZWRITEENABLE, TRUE ) );
    record( pDev9->SetRenderState( D3DRS_ZFUNC, D3DCMP_LESSEQUAL ) );
    record( pDev9->SetRenderState( D3DRS_DEPTHBIAS, 0 ) );
    record( pDev9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, 0 ) );
    record( pDev9->SetRenderState( D3DRS_CLIPPLANEENABLE, 0 ) );
    record( pDev9->SetRenderState( D3DRS_CULLMODE, D3DCULL_CCW ) );
    record( pDev9->SetRenderState( D3DRS_COLORWRITEENABLE,
                                   D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                                   D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA ) );
    record( pDev9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    record( pDev9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_MODULATE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE ) );
    record( pDev9->SetTextureStageState( 0, D3DTSS_TEXCOORDINDEX, 0 ) );
    for ( DWORD s = 1; s < 8; ++s )
    {
        record( pDev9->SetTextureStageState( s, D3DTSS_COLOROP, D3DTOP_DISABLE ) );
        record( pDev9->SetTextureStageState( s, D3DTSS_ALPHAOP, D3DTOP_DISABLE ) );
    }
    record( pDev9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
    return hrFirstFailure;
}

HRESULT CMtaBridge::RestoreMainD3D9Transforms( IDirect3DDevice9* pDevice )
{
    // The device argument exists because the caller that overrode the transforms on a device it fetched earlier has
    // to hand that same device back: reading the member again here would write the cached matrices to whatever the
    // member holds at restore time, which is a different device after a reset and no device at all after a loss.
    IDirect3DDevice9* pDev9 = ( pDevice != nullptr ) ? pDevice : m_pDevice9;
    if ( !m_bActive || pDev9 == nullptr || !m_bHasMainTransforms )
        return S_OK;

    D3DMATRIX id{};
    FillIdentityMatrix( id );
    D3DMATRIX d3dView{};
    D3DMATRIX d3dProj{};
    std::memcpy( &d3dView, m_mMainView, sizeof( d3dView ) );
    std::memcpy( &d3dProj, m_mMainStdProj, sizeof( d3dProj ) );
    // The three results are kept rather than dropped: a lost device accepts these calls and does nothing with them, and
    // a restore that does nothing leaves the next draw on the caller's state; all callers report through this 1 record.
    const HRESULT hrWorld = pDev9->SetTransform( D3DTS_WORLD, &id );
    const HRESULT hrView = pDev9->SetTransform( D3DTS_VIEW, &d3dView );
    const HRESULT hrProj = pDev9->SetTransform( D3DTS_PROJECTION, &d3dProj );
    const HRESULT hrFirst = FAILED( hrWorld ) ? hrWorld : ( FAILED( hrView ) ? hrView : hrProj );
    if ( FAILED( hrFirst ) )
    {
        ReportTransformRestoreFailure( hrFirst );
        return hrFirst;
    }
    m_bTransformRestoreFailedReported = false;
    return S_OK;
}

void CMtaBridge::ReportTransformRestoreFailure( HRESULT hr )
{
    if ( m_bTransformRestoreFailedReported )
        return;
    char line[192];
    snprintf( line, sizeof( line ),
              "MTA bridge: restoring the cached camera transforms was refused (0x%08lX), so the next draw keeps the "
              "matrices the caller left set", static_cast<unsigned long>( hr ) );
    m_bTransformRestoreFailedReported = MtaDebugError( line );
}
