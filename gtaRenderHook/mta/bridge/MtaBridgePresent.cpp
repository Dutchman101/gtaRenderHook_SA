// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "MtaBridgeInternal.h"
#include "../MtaPixelPack.h"
#include <algorithm>
#include <atomic>
#include <new>
#include <thread>

namespace
{
    const char* const g_szSharedOpaquePS = R"(
Texture2D<float4> txFrame : register(t0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 PS(VSOut i) : SV_Target
{
    float4 c = txFrame.Load(int3(int2(i.pos.xy), 0));
    return float4(c.rgb, 1.0f);
}
)";

    void CopyMtaRowBlock( unsigned char* pDestination, const unsigned char* pSource, size_t bytes )
    {
        std::memcpy( pDestination, pSource, bytes );
    }
}

struct MtaRowCopyPool
{
    static constexpr size_t kMaxWorkers = 7u;
    static constexpr size_t kMinBytes = 2u * 1024u * 1024u;
    static constexpr size_t kAlignment = 64u;

    struct Task
    {
        PTP_WORK work = nullptr;
        std::atomic<const unsigned char*> source{ nullptr };
        std::atomic<unsigned char*> destination{ nullptr };
        std::atomic<size_t> begin{ 0 };
        std::atomic<size_t> end{ 0 };
        std::atomic<size_t> sourcePitch{ 0 };
        std::atomic<size_t> destinationPitch{ 0 };
        std::atomic<size_t> rowBytes{ 0 };

        static VOID CALLBACK Callback( PTP_CALLBACK_INSTANCE, PVOID pContext, PTP_WORK )
        {
            auto* pTask = static_cast<Task*>( pContext );
            const unsigned char* pSource = pTask->source.load( std::memory_order_acquire );
            unsigned char* pDestination = pTask->destination.load( std::memory_order_acquire );
            const size_t begin = pTask->begin.load( std::memory_order_relaxed );
            const size_t end = pTask->end.load( std::memory_order_relaxed );
            const size_t copyRowBytes = pTask->rowBytes.load( std::memory_order_relaxed );
            if ( copyRowBytes != 0u )
            {
                const size_t srcPitch = pTask->sourcePitch.load( std::memory_order_relaxed );
                const size_t dstPitch = pTask->destinationPitch.load( std::memory_order_relaxed );
                for ( size_t y = begin; y < end; ++y )
                    CopyMtaRowBlock( pDestination + y * dstPitch, pSource + y * srcPitch, copyRowBytes );
            }
            else
            {
                CopyMtaRowBlock( pDestination + begin, pSource + begin, end - begin );
            }
            // Flush the worker's writes before the wait can complete.
            std::atomic_thread_fence( std::memory_order_seq_cst );
        }
    };

    Task tasks[kMaxWorkers];
    size_t workerCount = 0;
    bool workCreationFailed = false;
};

MtaRowCopyPool* EnsureMtaRowCopyPool( MtaRowCopyPool*& pPool )
{
    if ( pPool != nullptr )
        return pPool;
    auto* pNew = new ( std::nothrow ) MtaRowCopyPool();
    if ( pNew == nullptr )
        return nullptr;
    const unsigned int cores = std::thread::hardware_concurrency();
    const unsigned int totalThreads = cores > 1u ? ( std::min )( cores, 8u ) : 1u;
    pNew->workerCount = static_cast<size_t>( totalThreads - 1u );
    for ( size_t i = 0; i < pNew->workerCount; ++i )
    {
        pNew->tasks[i].work = CreateThreadpoolWork( &MtaRowCopyPool::Task::Callback, &pNew->tasks[i], nullptr );
        if ( pNew->tasks[i].work == nullptr )
        {
            for ( size_t j = 0; j < i; ++j )
            {
                CloseThreadpoolWork( pNew->tasks[j].work );
                pNew->tasks[j].work = nullptr;
            }
            pNew->workerCount = 0;
            pNew->workCreationFailed = true;
            break;
        }
    }
    pPool = pNew;
    return pPool;
}

bool ShouldTryMtaRowCopyThreaded( size_t bytes )
{
    return bytes >= MtaRowCopyPool::kMinBytes;
}

bool CopyMtaRowsThreaded( MtaRowCopyPool* pPool, const unsigned char* pSource,
                          unsigned char* pDestination, size_t bytes )
{
    if ( pPool == nullptr || pPool->workerCount == 0 || pSource == nullptr || pDestination == nullptr ||
         bytes < MtaRowCopyPool::kMinBytes )
        return false;
    const size_t totalThreads = pPool->workerCount + 1u;
    const size_t chunk = ( bytes / totalThreads ) & ~( MtaRowCopyPool::kAlignment - 1u );
    if ( chunk < MtaRowCopyPool::kAlignment )
        return false;
    const size_t mainBegin = pPool->workerCount * chunk;
    if ( mainBegin >= bytes )
        return false;
    for ( size_t i = 0; i < pPool->workerCount; ++i )
    {
        MtaRowCopyPool::Task& task = pPool->tasks[i];
        task.destination.store( pDestination, std::memory_order_relaxed );
        task.begin.store( i * chunk, std::memory_order_relaxed );
        task.end.store( ( i + 1u ) * chunk, std::memory_order_relaxed );
        task.rowBytes.store( 0u, std::memory_order_relaxed );
        task.source.store( pSource, std::memory_order_release );
        SubmitThreadpoolWork( task.work );
    }
    CopyMtaRowBlock( pDestination + mainBegin, pSource + mainBegin, bytes - mainBegin );
    std::atomic_thread_fence( std::memory_order_seq_cst );
    for ( size_t i = 0; i < pPool->workerCount; ++i )
        WaitForThreadpoolWorkCallbacks( pPool->tasks[i].work, FALSE );
    return true;
}

bool CopyMtaRowsThreaded2D( MtaRowCopyPool* pPool, const unsigned char* pSource, size_t sourcePitch,
                            unsigned char* pDestination, size_t destinationPitch, size_t rowBytes, size_t rowCount )
{
    if ( pPool == nullptr || pPool->workerCount == 0 || pSource == nullptr || pDestination == nullptr ||
         rowBytes == 0u || rowCount < 2u || sourcePitch < rowBytes || destinationPitch < rowBytes )
        return false;
    const size_t totalBytes = rowBytes * rowCount;
    if ( totalBytes < MtaRowCopyPool::kMinBytes )
        return false;
    const size_t totalThreads = pPool->workerCount + 1u;
    const size_t rowsPerWorker = rowCount / totalThreads;
    if ( rowsPerWorker == 0u )
        return false;
    for ( size_t i = 0; i < pPool->workerCount; ++i )
    {
        MtaRowCopyPool::Task& task = pPool->tasks[i];
        task.destination.store( pDestination, std::memory_order_relaxed );
        task.begin.store( i * rowsPerWorker, std::memory_order_relaxed );
        task.end.store( ( i + 1u ) * rowsPerWorker, std::memory_order_relaxed );
        task.sourcePitch.store( sourcePitch, std::memory_order_relaxed );
        task.destinationPitch.store( destinationPitch, std::memory_order_relaxed );
        task.rowBytes.store( rowBytes, std::memory_order_relaxed );
        task.source.store( pSource, std::memory_order_release );
        SubmitThreadpoolWork( task.work );
    }
    const size_t mainBegin = pPool->workerCount * rowsPerWorker;
    for ( size_t y = mainBegin; y < rowCount; ++y )
        CopyMtaRowBlock( pDestination + y * destinationPitch, pSource + y * sourcePitch, rowBytes );
    std::atomic_thread_fence( std::memory_order_seq_cst );
    for ( size_t i = 0; i < pPool->workerCount; ++i )
        WaitForThreadpoolWorkCallbacks( pPool->tasks[i].work, FALSE );
    return true;
}

void ReleaseMtaRowCopyPool( MtaRowCopyPool*& pPool )
{
    if ( pPool == nullptr )
        return;
    for ( size_t i = 0; i < pPool->workerCount; ++i )
    {
        if ( pPool->tasks[i].work != nullptr )
        {
            WaitForThreadpoolWorkCallbacks( pPool->tasks[i].work, TRUE );
            CloseThreadpoolWork( pPool->tasks[i].work );
            pPool->tasks[i].work = nullptr;
        }
    }
    delete pPool;
    pPool = nullptr;
}

void CMtaBridge::EnsureMtaRowCopyPoolReady()
{
    if ( m_pRowCopyPool == nullptr )
        m_pRowCopyPool = EnsureMtaRowCopyPool( m_pRowCopyPool );
    if ( m_pRowCopyPool == nullptr )
    {
        if ( !m_bRowCopyPoolAllocationReported )
        {
            m_bRowCopyPoolAllocationReported = MtaDebugRecord(
                "MTA bridge: the row-copy pool could not be allocated, so frame row copies stay on the calling thread" );
        }
    }
    else if ( m_pRowCopyPool->workCreationFailed && !m_bRowCopyPoolWorkReported )
    {
        m_bRowCopyPoolWorkReported = MtaDebugRecord(
            "MTA bridge: the frame row copy work could not be created, so row copies stay on the calling thread" );
    }
}

bool CMtaBridge::CanPresentToWindow()
{
    // A windowed Direct3D 9 present hands the frame to the window and waits for it. With no window to hand it to, or
    // with the window minimised, there is nothing to consume the frame and the call does not return; a client area
    // collapsed to nothing is the same case by a different route. Each check is cheap enough to run per frame.
    const char* pRefusal = nullptr;
    if ( m_hWnd == nullptr )
        pRefusal = "the bridge holds no window";
    else if ( !IsWindow( m_hWnd ) )
        pRefusal = "the window the bridge holds is no longer a live window";
    else if ( IsIconic( m_hWnd ) )
        pRefusal = "the window is minimised";

    RECT client{};
    if ( pRefusal == nullptr )
    {
        if ( GetClientRect( m_hWnd, &client ) == 0 )
            pRefusal = "the window client area could not be read";
        else if ( client.right <= client.left || client.bottom <= client.top )
            pRefusal = "the window client area is empty";
    }

    if ( pRefusal == nullptr )
    {
        // Re-armed on the frame that presents again, so a later refusal from a different cause is not silenced by this
        // one. This is the same standard the neighbouring size report holds.
        m_bWindowRefusalReported = false;
        return true;
    }

    // A refusal here leaves the frame unpresented on both routes, which is the same picture a stall produces and the one
    // state that otherwise says nothing at all. Reported once per run of refusals, with the facts that explain it: the
    // handle alone does not say whether that window is the one the engine draws into, still alive, or visible.
    if ( !m_bWindowRefusalReported )
    {
        RECT window{};
        const BOOL bWindow = IsWindow( m_hWnd ) ? GetWindowRect( m_hWnd, &window ) : FALSE;
        char line[384];
        snprintf( line, sizeof( line ),
                  "MTA bridge: the frame was not presented because %s; window 0x%p, alive %d, visible %d, minimised %d, "
                  "client %ldx%ld, window %ldx%ld at %ld,%ld, style 0x%08lX, and the frame is %ux%u",
                  pRefusal, static_cast<void*>( m_hWnd ), IsWindow( m_hWnd ) ? 1 : 0,
                  IsWindowVisible( m_hWnd ) ? 1 : 0, IsIconic( m_hWnd ) ? 1 : 0,
                  ( client.right > client.left ) ? static_cast<long>( client.right - client.left ) : 0L,
                  ( client.bottom > client.top ) ? static_cast<long>( client.bottom - client.top ) : 0L,
                  bWindow ? static_cast<long>( window.right - window.left ) : -1L,
                  bWindow ? static_cast<long>( window.bottom - window.top ) : -1L,
                  bWindow ? static_cast<long>( window.left ) : 0L, bWindow ? static_cast<long>( window.top ) : 0L,
                  static_cast<unsigned long>( static_cast<unsigned int>( GetWindowLongPtrA( m_hWnd, GWL_STYLE ) ) ),
                  m_uiSourceWidth, m_uiSourceHeight );
        m_bWindowRefusalReported = MtaDebugError( line );
    }
    return false;
}

CMtaBridge::EMtaCompositeOutcome CMtaBridge::Composite( bool bVSync )
{
    const MtaPerf::ScopedTimer perfCompositeTotal( MtaPerf::TimerMetric::CompositeTotal );
    NoteFlightStage( EFlightStage::BridgeEntry );

    // No chain buffer reference is left behind on any path out, since holding one blocks the engine resize.
    if ( !m_bActive || m_pDevice9 == nullptr || m_pContext == nullptr )
    {
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }
    const MtaCaptureStateGuard captureStateGuard( MtaPerf::InvalidationSite::GuardComposite );

    // The present below is a windowed Direct3D 9 present, and it waits for the window to take the frame. Returning here
    // keeps that call off a window that cannot take one, and leaves the frame to the caller, which asks this same
    // question before it presents through the swap chain.
    NoteFlightStage( EFlightStage::BridgeWindowGate );
    if ( !CanPresentToWindow() )
    {
        // Stamped before the return, because this is a decision and not a place the frame is stuck in. A trace that reads
        // a refusal as work in progress sends its reader after a call that already finished.
        NoteFlightStage( EFlightStage::BridgeWindowRefused );
        return EMtaCompositeOutcome::Failed;
    }

    // Recovered before the frame opens: a lost device has no usable frame to compare sizes with.
    NoteFlightStage( EFlightStage::BridgeDeviceRecovery );
    if ( m_bDeviceLost && !RecoverDevice() )
    {
        // Still lost is worth another try. Anything else leaves no route through this device.
        if ( !m_bDeviceLost )
        {
            m_bActive = false;
            // The camera matrices describe a frame path that has just ended, and the shader slot reads them whenever it
            // is non-null. Cleared here so the slot falls back to the device transforms instead of replaying a camera
            // from before the abandonment.
            m_bHasMainTransforms = false;
            MtaDebugError( "MTA bridge: presentation through Direct3D 9 was abandoned after the device could not be recovered" );
        }
        // The repair opened the chain buffer on its way through, so it is closed here.
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    // Opened for this frame and closed before returning, else the engine's chain resize fails.
    NoteFlightStage( EFlightStage::BridgeBackBuffer );
    if ( !AcquireBackBuffer() )
        return EMtaCompositeOutcome::Failed;

    if ( m_uiSourceWidth != m_uiSurfaceWidth || m_uiSourceHeight != m_uiSurfaceHeight )
    {
        // These surfaces are default-pool textures made against a healthy device, so a new frame size only needs them
        // recreated. Resetting this device from inside the frame being presented would discard its own default-pool
        // surfaces, which is what the rebuild below avoids.
        NoteFlightStage( EFlightStage::BridgeTargetRebuild );
        ReleaseTargets();
        if ( !CreateTargets() )
        {
            // The old surfaces are gone and the replacements were refused, so this frame has nothing to present while
            // the next one retries. A refused size is not a reason to stop presenting altogether.
            ReleaseInterface( m_pBackBuffer );
            return EMtaCompositeOutcome::Failed;
        }

        if ( !m_bSizeMismatchReported )
        {
            m_bSizeMismatchReported =
                MtaDebugMsg( "MTA bridge: the present surfaces were rebuilt at the new frame size", 1 );
        }

        // Rebuilt surfaces hold no frame yet, so this frame goes to the chain.
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    // Re-armed on the ordinary frame where the sizes agree, which is the standard the neighbouring reports already hold:
    // once per resize rather than once per process, so a later rebuild and one that got as far as a refused creation are
    // still told apart in the log.
    m_bSizeMismatchReported = false;

    if ( m_pTexture9 == nullptr )
    {
        // With the surface record cleared by ReleaseTargets, a matching size with no texture is a state foreign to the
        // size rebuild above. Arm device recovery so the next frame rebuilds the target instead of refusing every
        // frame; this frame has nowhere to upload the scene and is left to the chain.
        m_bDeviceLost = true;
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    NoteRequestedVSync( bVSync );

    // Force opaque alpha so ScreenSource and scene copies never carry zero alpha from unused backbuffer bits.
    NoteFlightStage( EFlightStage::BridgeFrameUpload );
    // The flag tracks what the texture holds: cleared on a discard grant, set only once a whole frame is written, so the
    // gate below falls through only while an old frame is genuinely still there.
    bool bUploadOk = false;
    {
        const MtaPerf::ScopedTimer perfUpload( MtaPerf::TimerMetric::CompositeUpload );
        bUploadOk = UploadBackBufferToTexture9( true );
    }
    if ( !bUploadOk && !m_bTextureHasFrame )
    {
        ReleaseInterface( m_pBackBuffer );
        return EMtaCompositeOutcome::Failed;
    }

    const EMtaCompositeOutcome outcome = DrawAndPresent();
    m_bFrameTextureUploaded = false;

    ReleaseInterface( m_pBackBuffer );
    return outcome;
}

void CMtaBridge::ReportFrameCopyFailure( unsigned int uiReason, const char* pReason )
{
    // Counted on every failure, not only the reported ones, so the % 300 line below can say how long copies have been failing.
    ++m_ulConsecutiveFrameCopyFailures;
    if ( ( m_ulConsecutiveFrameCopyFailures % 300 ) == 0 )
    {
        char line[256];
        snprintf( line, sizeof( line ),
                  "MTA bridge: %lu consecutive frames could not be copied, so the interface texture has not been "
                  "updated since the last one that could",
                  m_ulConsecutiveFrameCopyFailures );
        MtaDebugError( line );
        return;
    }

    // A stale frame looks like a frozen one, so each reason is reported once, not every frame.
    if ( ( m_uiFrameCopyFailuresReported & uiReason ) != 0 )
        return;

    // The flag picks the sentence, not the reason: a whole old frame is still there to show.
    const bool bReported = MtaDebugError( string( "MTA bridge: " ) + pReason +
                          ( m_bTextureHasFrame ? ", so the whole frame the texture already holds is not replaced"
                                               : ", and no whole frame is left in the texture, so this frame goes to "
                                                 "the chain instead" ) );
    if ( bReported )
        m_uiFrameCopyFailuresReported |= uiReason;
}

bool CMtaBridge::UploadReadback( bool forceOpaqueAlpha )
{
    const bool perfEnabled = MtaPerf::IsEnabled();
    MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameUploadThreaded, false );
    if ( m_bFrameTextureUploaded && m_bTextureHasFrame )
        return true;
    if ( m_pContext == nullptr || m_pBackBuffer == nullptr || m_pStaging == nullptr || m_pTexture9 == nullptr ||
         m_pDevice9 == nullptr )
    {
        const char* pReason = "the frame copy cannot run because a required resource is not held";
        if ( m_pContext == nullptr )
            pReason = "the frame copy context is not held, so the frame could not be copied";
        else if ( m_pBackBuffer == nullptr )
            pReason = "the swap chain buffer is not held, so the frame had nothing to copy from";
        else if ( m_pStaging == nullptr )
            pReason = "the readback staging texture does not exist, so the frame could not be read back";
        else if ( m_pTexture9 == nullptr )
            pReason = "the interface texture does not exist, so the frame had nowhere to copy to";
        else if ( m_pDevice9 == nullptr )
            pReason = "the Direct3D 9 device is not held, so the staged frame could not be uploaded";
        ReportFrameCopyFailure( FRAME_COPY_TARGET_MISSING, pReason );
        return false;
    }
    if ( m_pFrameStagingSys9 == nullptr && !m_bFrameTextureDynamic )
    {
        ReportFrameCopyFailure( FRAME_COPY_TARGET_UNLOCKABLE,
                                "the frame copy has no system-memory staging or dynamic texture lock path, so the interface texture cannot be written" );
        return false;
    }

    // Unconditional: callers sample this as soon as the call returns, so a skipped copy shows them the previous frame.
    // The lock flags follow the pool, not a lock requirement: managed locks plain, dynamic default-pool must discard.
    {
        const MtaPerf::ScopedTimer perfCopy( MtaPerf::TimerMetric::UploadStagingCopy, perfEnabled );
        m_pContext->CopyResource( m_pStaging, m_pBackBuffer );
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hrMap = E_FAIL;
    {
        const MtaPerf::ScopedTimer perfMap( MtaPerf::TimerMetric::UploadStagingMap, perfEnabled );
        hrMap = m_pContext->Map( m_pStaging, 0, D3D11_MAP_READ, 0, &mapped );
    }
    // A map that succeeded stays held until it is released, so a map that returned no data pointer is released before
    // leaving rather than holding the staging texture against every later map on it.
    if ( FAILED( hrMap ) || mapped.pData == nullptr )
    {
        if ( SUCCEEDED( hrMap ) )
            m_pContext->Unmap( m_pStaging, 0 );
        ReportFrameCopyFailure( FRAME_COPY_MAP_FAILED, "the frame copy target could not be read back" );
        return false;
    }

    // Both sides were made at the frame size, so the walk is bounded by that, not the window.
    const size_t rowBytes = static_cast<size_t>( m_uiSourceWidth ) * 4u;

    // Checked before the lock, so an unfit row never pays for a lock it cannot use. Nothing here has touched the texture
    // yet, so a refusal leaves it holding whatever the flag already describes.
    if ( rowBytes > static_cast<size_t>( mapped.RowPitch ) )
    {
        m_pContext->Unmap( m_pStaging, 0 );
        ReportFrameCopyFailure( FRAME_COPY_SOURCE_PITCH_TOO_NARROW,
                                "the frame row is wider than the row pitch the copy target was mapped with" );
        return false;
    }

    bool bCopied = false;
    D3DLOCKED_RECT locked{};
    IDirect3DTexture9* pLockTexture9 = m_pFrameStagingSys9 != nullptr ? m_pFrameStagingSys9 : m_pTexture9;
    const bool bDiscardLock = pLockTexture9 == m_pTexture9 && m_bFrameTextureDynamic;
    // Locked and unlocked exactly once, else a lock that succeeds with no bits would stay held and block every later lock.
    // Every branch writes the whole row and the tail a wider pitch leaves is never sampled, so a discard lock is safe.
    HRESULT hrLock = E_FAIL;
    {
        const MtaPerf::ScopedTimer perfLock( MtaPerf::TimerMetric::UploadD3D9Lock, perfEnabled );
        hrLock = pLockTexture9->LockRect( 0, &locked, nullptr, bDiscardLock ? D3DLOCK_DISCARD : 0 );
    }
    const bool bLocked = SUCCEEDED( hrLock );
    if ( bLocked && bDiscardLock )
        m_bTextureHasFrame = false;
    if ( bLocked && locked.pBits != nullptr )
    {
        const unsigned char* pSource = static_cast<const unsigned char*>( mapped.pData );
        unsigned char* pDestination = static_cast<unsigned char*>( locked.pBits );

        // The locked pitch is signed and checked before widening, else it would read as a huge limit with a backwards offset.
        if ( locked.Pitch > 0 && rowBytes <= static_cast<size_t>( locked.Pitch ) )
        {
            {
                const MtaPerf::ScopedTimer perfRows( MtaPerf::TimerMetric::UploadRowCopy, perfEnabled );
                const bool bSwapOnSample = m_bSwizzle && m_bSwapOnSample;
                const bool bDirectRows = ( !m_bSwizzle || bSwapOnSample ) &&
                                         ( !forceOpaqueAlpha || m_bFrameTextureOpaqueFormat );
                if ( bDirectRows )
                {
                    const size_t sourcePitch = static_cast<size_t>( mapped.RowPitch );
                    const size_t destinationPitch = static_cast<size_t>( locked.Pitch );
                    const size_t rowCount = static_cast<size_t>( m_uiSourceHeight );
                    const size_t copyBytes = rowBytes * rowCount;
                    bool bThreadedCopy = false;
                    if ( ShouldTryMtaRowCopyThreaded( copyBytes ) )
                    {
                        EnsureMtaRowCopyPoolReady();
                        bThreadedCopy = sourcePitch == rowBytes && destinationPitch == rowBytes
                                            ? CopyMtaRowsThreaded( m_pRowCopyPool, pSource, pDestination, copyBytes )
                                            : CopyMtaRowsThreaded2D( m_pRowCopyPool, pSource, sourcePitch, pDestination,
                                                                     destinationPitch, rowBytes, rowCount );
                        if ( bThreadedCopy )
                            MtaPerf::SetFlag( MtaPerf::RouteFlag::FrameUploadThreaded, true );
                    }
                    if ( !bThreadedCopy )
                    {
                        if ( sourcePitch == rowBytes && destinationPitch == rowBytes )
                            std::memcpy( pDestination, pSource, copyBytes );
                        else
                        {
                            for ( size_t y = 0; y < rowCount; ++y )
                                std::memcpy( pDestination + y * destinationPitch, pSource + y * sourcePitch, rowBytes );
                        }
                    }
                }
                else
                {
                    for ( unsigned int y = 0; y < m_uiSourceHeight; ++y )
                    {
                        const unsigned char* pSourceRow = pSource + static_cast<size_t>( y ) * mapped.RowPitch;
                        unsigned char* pDestinationRow = pDestination + static_cast<size_t>( y ) * locked.Pitch;

                        if ( m_bSwizzle && !bSwapOnSample )
                        {
                            if ( forceOpaqueAlpha && !m_bFrameTextureOpaqueFormat )
                                MtaPixelPack::SwapRedBlueForceOpaqueRow( pSourceRow, pDestinationRow, m_uiSourceWidth );
                            else
                                MtaPixelPack::SwapRedBlueRow( pSourceRow, pDestinationRow, m_uiSourceWidth );
                        }
                        else if ( forceOpaqueAlpha && !m_bFrameTextureOpaqueFormat )
                        {
                            MtaPixelPack::ForceOpaqueAlphaRow( pSourceRow, pDestinationRow, m_uiSourceWidth );
                        }
                        else
                        {
                            std::memcpy( pDestinationRow, pSourceRow, rowBytes );
                        }
                    }
                }
            }

            bCopied = true;
        }
        else
        {
            // Two shapes reach here: a pitch too narrow for the row, or a non-positive one the widen above refuses.
            ReportFrameCopyFailure( FRAME_COPY_PITCH_TOO_NARROW,
                                    "the interface texture locked with a pitch too narrow to hold a frame row" );
        }
    }
    else
    {
        ReportFrameCopyFailure( FRAME_COPY_LOCK_FAILED, "the interface texture returned no usable bits for the frame copy" );
    }

    if ( bLocked )
    {
        const MtaPerf::ScopedTimer perfUnlock( MtaPerf::TimerMetric::UploadD3D9Unlock, perfEnabled );
        pLockTexture9->UnlockRect( 0 );
    }

    m_pContext->Unmap( m_pStaging, 0 );

    if ( bCopied && m_pFrameStagingSys9 != nullptr )
    {
        const HRESULT hrUpdate = m_pDevice9->UpdateTexture( m_pFrameStagingSys9, m_pTexture9 );
        if ( FAILED( hrUpdate ) )
        {
            bCopied = false;
            m_bFrameTextureUploaded = false;
            ReportFrameCopyFailure( FRAME_COPY_UPDATE_FAILED, "the staged frame could not be uploaded to the interface texture" );
        }
    }
    if ( bCopied )
    {
        m_bTextureHasFrame = true;
        m_bFrameTextureUploaded = true;
        // Re-armed on success, else one transient failure silences that reason for good.
        m_uiFrameCopyFailuresReported = 0;
        m_ulConsecutiveFrameCopyFailures = 0;
    }

    // Reported above. False says this frame did not replace the texture: a failed lock leaves it as it was, a discard grant empties it.
    return bCopied;
}

CMtaBridge::EMtaCompositeOutcome CMtaBridge::DrawAndPresent()
{
    const bool perfEnabled = MtaPerf::IsEnabled();
    const MtaPerf::ScopedTimer perfDrawAndPresent( MtaPerf::TimerMetric::CompositeDrawAndPresent, perfEnabled );
    NoteFlightStage( EFlightStage::BridgeSceneBind );
    // Bound here rather than assumed, since the interface code inside present can leave another target behind.
    IDirect3DSurface9* pBackBuffer = nullptr;
    const HRESULT hrBackBuffer = m_pDevice9->GetBackBuffer( 0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer );
    if ( FAILED( hrBackBuffer ) || pBackBuffer == nullptr )
    {
        // Cleared here too, and the release costs nothing if the call already cleared it.
        ReleaseInterface( pBackBuffer );

        // Lost device or a chain being rebuilt, told apart by the cooperative level. The lost case is recorded, and a
        // refusal that is not loss is named once, because a frame that stops here leaves the chain to present a buffer
        // nothing drew into, and that reads exactly like a bridge that drew nothing at all.
        const HRESULT hrCooperativeBuffer = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeBuffer ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bDeviceBackBufferReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device back buffer returned 0x%08lX and the cooperative level returned 0x%08lX, "
                      "so the frame is left to the chain",
                      static_cast<unsigned long>( hrBackBuffer ), static_cast<unsigned long>( hrCooperativeBuffer ) );
            m_bDeviceBackBufferReported = MtaDebugError( line );
        }
        return EMtaCompositeOutcome::Failed;
    }

    HRESULT hrBind = m_pDevice9->SetRenderTarget( 0, pBackBuffer );
    IDirect3DSurface9* pPrevDSV9 = nullptr;
    const HRESULT hrPrevDSV9 = SUCCEEDED( hrBind ) ? m_pDevice9->GetDepthStencilSurface( &pPrevDSV9 ) : E_FAIL;
    const bool bPrevDSV9 = SUCCEEDED( hrPrevDSV9 );

    // The base depth surface goes on before the clear below runs. A clear that names the depth or stencil buffer fails
    // when the device has no depth buffer attached, and the buffer the interface passes test against has to hold the
    // clear depth rather than the depths of the frame before, so the clear cannot be asked for with the surface taken
    // off the device. A missing or refused surface isnt fatal: the frame still draws and the reason logs once.
    bool bDepthAttached = false;
    if ( SUCCEEDED( hrBind ) )
    {
        bDepthAttached = m_pDefaultDSV9 != nullptr && SUCCEEDED( m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 ) );
        if ( !bDepthAttached && !m_bDepthAttachRefusedReported )
        {
            m_bDepthAttachRefusedReported = MtaDebugError( m_pDefaultDSV9 == nullptr
                                  ? "MTA bridge: the device held no base depth surface to attach, so no depth clear is "
                                    "issued and a draw that tests depth runs against whatever the device still holds"
                                  : "MTA bridge: the device refused the base depth surface, so no depth clear is "
                                    "issued and a draw that tests depth runs against whatever the device still holds" );
        }
    }

    // Avoid firing CCore::DoPreFramePulse / SaveReadableDepthBuffer twice when RunInGameMtaPasses already ran this frame.
    IDirect3DDevice9* pRawDevice9 = nullptr;
    if ( m_bSceneRanThisFrame )
    {
        if ( SUCCEEDED( hrBind ) )
        {
            if ( FAILED( pBackBuffer->GetDevice( &pRawDevice9 ) ) || pRawDevice9 == nullptr )
                ReleaseInterface( pRawDevice9 );
        }
        m_bSceneRanThisFrame = false;
    }

    // Read before the surface is released: a device keeps its creation size until reset, so the target is
    // the only authority, and the record can agree with the chain while the target doesnt.
    D3DSURFACE_DESC liveTargetDesc{};
    const bool bLiveTargetRead = SUCCEEDED( pBackBuffer->GetDesc( &liveTargetDesc ) );
    const unsigned int liveTargetWidth = ( bLiveTargetRead && liveTargetDesc.Width != 0 ) ? liveTargetDesc.Width : m_uiSurfaceWidth;
    const unsigned int liveTargetHeight = ( bLiveTargetRead && liveTargetDesc.Height != 0 ) ? liveTargetDesc.Height : m_uiSurfaceHeight;
    pBackBuffer->Release();
    if ( FAILED( hrBind ) )
    {
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperativeBind = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeBind ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bTargetBindReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device back buffer returned 0x%08lX as a render target and the cooperative level "
                      "returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrBind ), static_cast<unsigned long>( hrCooperativeBind ) );
            m_bTargetBindReported = MtaDebugError( line );
        }
        return EMtaCompositeOutcome::Failed;
    }

    IDirect3DDevice9* pSceneDev9 = ( pRawDevice9 != nullptr && pRawDevice9 != m_pDevice9 ) ? pRawDevice9 : m_pDevice9;

    // Read caller state before any write; hand-back restores these slots plus the exact render/stage/sampler snapshot.
    D3DVIEWPORT9 prevViewport{};
    IDirect3DVertexShader9* pPrevVertexShader9 = nullptr;
    IDirect3DPixelShader9* pPrevPixelShader9 = nullptr;
    IDirect3DBaseTexture9* pPrevTexture9 = nullptr;
    IDirect3DVertexDeclaration9* pPrevVertexDecl9 = nullptr;
    DWORD prevFvf = 0;
    MtaD3D9BracketState savedBracketState;
    MtaPerf::ScopedTimer perfStateRead( MtaPerf::TimerMetric::CompositeStateRead, perfEnabled );
    CaptureMtaD3D9BracketState( m_pDevice9, savedBracketState );
    // Read on entry before any write resets these slots; keep each HRESULT so a refused read skips restore for that slot.
    const HRESULT hrViewport = m_pDevice9->GetViewport( &prevViewport );
    const HRESULT hrVertexShader = m_pDevice9->GetVertexShader( &pPrevVertexShader9 );
    const HRESULT hrPixelShader = m_pDevice9->GetPixelShader( &pPrevPixelShader9 );
    const HRESULT hrTexture = m_pDevice9->GetTexture( 0, &pPrevTexture9 );
    const HRESULT hrFvf = m_pDevice9->GetFVF( &prevFvf );
    const HRESULT hrVertexDecl = m_pDevice9->GetVertexDeclaration( &pPrevVertexDecl9 );
    perfStateRead.End();
    const bool bPrevViewport = SUCCEEDED( hrViewport );
    const bool bPrevVertexShader = SUCCEEDED( hrVertexShader );
    const bool bPrevPixelShader = SUCCEEDED( hrPixelShader );
    const bool bPrevTexture = SUCCEEDED( hrTexture );
    const bool bPrevFvf = SUCCEEDED( hrFvf );
    const bool bPrevVertexDecl = SUCCEEDED( hrVertexDecl );
    const char* failedReadNames[12]{};
    unsigned int failedReadCount = 0;
    HRESULT hrReadRefused = S_OK;
    auto noteRead = [&hrReadRefused, &failedReadNames, &failedReadCount]( HRESULT hr, const char* pName )
    {
        if ( FAILED( hr ) )
        {
            if ( SUCCEEDED( hrReadRefused ) )
                hrReadRefused = hr;
            if ( failedReadCount < _countof( failedReadNames ) )
                failedReadNames[failedReadCount++] = pName;
        }
    };
    noteRead( hrViewport, "viewport" );
    noteRead( hrVertexShader, "vertex shader" );
    noteRead( hrPixelShader, "pixel shader" );
    noteRead( hrTexture, "texture 0" );
    noteRead( hrFvf, "FVF" );
    noteRead( hrVertexDecl, "vertex declaration" );
    noteRead( savedBracketState.firstReadFailure,
              savedBracketState.firstReadFailureName != nullptr ? savedBracketState.firstReadFailureName
                                                               : "render/stage/sampler state" );
    noteRead( hrPrevDSV9, "depth stencil surface" );
    if ( FAILED( hrReadRefused ) )
    {
        if ( !m_bPresentStateReadFailedReported )
        {
            char names[160]{};
            size_t nameOffset = 0;
            for ( unsigned int i = 0; i < failedReadCount && nameOffset < sizeof( names ); ++i )
            {
                const int written = snprintf( names + nameOffset, sizeof( names ) - nameOffset, "%s%s",
                                              i == 0 ? "" : ", ", failedReadNames[i] );
                if ( written <= 0 || static_cast<size_t>( written ) >= sizeof( names ) - nameOffset )
                    break;
                nameOffset += static_cast<size_t>( written );
            }
            char line[384];
            snprintf( line, sizeof( line ),
                      "MTA bridge: reading the frame pass state back met a refused read (0x%08lX) on %s, so those "
                      "slots are left as this frame sets them",
                      static_cast<unsigned long>( hrReadRefused ), names );
            m_bPresentStateReadFailedReported = MtaDebugError( line );
        }
    }
    else
    {
        m_bPresentStateReadFailedReported = false;
    }
    auto restorePresentState = [this, &prevViewport, bPrevViewport, &pPrevVertexShader9, bPrevVertexShader,
                                &pPrevPixelShader9, bPrevPixelShader, &pPrevTexture9, bPrevTexture, prevFvf, bPrevFvf,
                                &pPrevVertexDecl9, bPrevVertexDecl, &savedBracketState, &pPrevDSV9, bPrevDSV9]()
    {
        const MtaPerf::ScopedTimer perfPresentRestore( MtaPerf::TimerMetric::CompositePresentRestore );
        // Restore slots in the required order; track the 1st refused HRESULT so a failed hand-back is reported.
        HRESULT hrFirstRefused = S_OK;
        auto record = [&hrFirstRefused]( HRESULT hr )
        {
            if ( FAILED( hr ) && SUCCEEDED( hrFirstRefused ) )
                hrFirstRefused = hr;
        };
        if ( bPrevViewport )
            record( m_pDevice9->SetViewport( &prevViewport ) );
        const HRESULT hrBracketRestore = RestoreMtaD3D9BracketState( m_pDevice9, savedBracketState );
        record( hrBracketRestore );
        record( RestoreMainD3D9Transforms() );
        if ( bPrevVertexShader )
            record( m_pDevice9->SetVertexShader( pPrevVertexShader9 ) );
        if ( bPrevPixelShader )
            record( m_pDevice9->SetPixelShader( pPrevPixelShader9 ) );
        if ( bPrevVertexDecl )
            record( m_pDevice9->SetVertexDeclaration( pPrevVertexDecl9 ) );
        else if ( bPrevFvf )
            record( m_pDevice9->SetFVF( prevFvf ) );
        if ( bPrevTexture )
            record( m_pDevice9->SetTexture( 0, pPrevTexture9 ) );
        // Present rebinds the base depth surface; hand the caller's depth surface back when it was actually read.
        if ( bPrevDSV9 )
            record( m_pDevice9->SetDepthStencilSurface( pPrevDSV9 ) );
        if ( FAILED( savedBracketState.firstReadFailure ) || FAILED( hrBracketRestore ) )
        {
            if ( g_pStateMgr != nullptr )
                g_pStateMgr->InvalidateStateCache();
        }
        // Release and null here; repeated failure paths would otherwise double Release.
        ReleaseInterface( pPrevVertexShader9 );
        ReleaseInterface( pPrevPixelShader9 );
        ReleaseInterface( pPrevTexture9 );
        ReleaseInterface( pPrevVertexDecl9 );
        ReleaseInterface( pPrevDSV9 );
        if ( FAILED( hrFirstRefused ) )
        {
            if ( !m_bPresentStateRestoreFailedReported )
            {
                char line[224];
                snprintf( line, sizeof( line ),
                          "MTA bridge: handing the frame pass state back met a refused write (0x%08lX), so later draws "
                          "inherit whatever this frame left set",
                          static_cast<unsigned long>( hrFirstRefused ) );
                m_bPresentStateRestoreFailedReported = MtaDebugError( line );
            }
        }
        else
        {
            m_bPresentStateRestoreFailedReported = false;
        }
    };

    // Whole back buffer in screen space, or a leftover viewport clips the quad. Sized from the live target, not the record.
    D3DVIEWPORT9 viewport{};
    viewport.Width = liveTargetWidth;
    viewport.Height = liveTargetHeight;
    viewport.MinZ = 0.0f;
    viewport.MaxZ = 1.0f;
    const HRESULT hrPresentViewport = m_pDevice9->SetViewport( &viewport );
    auto attachDefaultDepthForPresent = [this]() -> HRESULT
    {
        if ( m_pDefaultDSV9 == nullptr )
            return S_OK;
        const HRESULT hr = m_pDevice9->SetDepthStencilSurface( m_pDefaultDSV9 );
        if ( FAILED( hr ) && !m_bDepthAttachRefusedReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device refused the base depth surface (0x%08lX), so the frame pass runs "
                      "against the depth surface the device still holds",
                      static_cast<unsigned long>( hr ) );
            m_bDepthAttachRefusedReported = MtaDebugError( line );
        }
        return hr;
    };

    // Only a lost device when the cooperative level says so. Any other refusal means a scene is already
    // open, which MTA reports as expected. Nothing is erased yet, so the buffer still holds a frame.
    NoteFlightStage( EFlightStage::BridgeSceneBegin );
    const HRESULT hrBeginScene = pSceneDev9->BeginScene();
    if ( FAILED( hrBeginScene ) )
    {
        // Nothing below runs on this path, so the depth buffer the interface code works against is set again here. A
        // device left with no depth surface makes the engine's next draw fail depth testing rather than draw, and that
        // failure shows up in the scene rather than here.
        attachDefaultDepthForPresent();
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperative = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperative ) )
        {
            m_bDeviceLost = true;
            restorePresentState();
            return EMtaCompositeOutcome::Failed;
        }

        NoteFlightStage( EFlightStage::BridgeRefusedScenePresent );
        const HRESULT hrNoScenePresent = m_pDevice9->Present( nullptr, nullptr, nullptr, nullptr );
        NoteFlightStage( EFlightStage::BridgeRefusedScenePresentReturned );
        // Asked here for the same reason the other present asks: this one can fail because the device was lost between
        // the cooperative test above and the present, and a lost device that is not recorded leaves the next frame
        // trying to draw through it. A present that failed for any other reason still leaves a frame the caller did not
        // draw, so it counts as presented and the caller does not present a second time through the chain.
        if ( IsDeviceUnavailable( hrNoScenePresent ) )
        {
            m_bDeviceLost = true;
            restorePresentState();
            return EMtaCompositeOutcome::Failed;
        }
        // A present that failed for any other reason leaves the frame to the caller, which is what the bool this replaced
        // said with false: the caller then presents through the chain rather than leaving the window without a frame.
        restorePresentState();
        return SUCCEEDED( hrNoScenePresent ) ? EMtaCompositeOutcome::PresentedWithoutScene
                                             : EMtaCompositeOutcome::Failed;
    }

    // The device is shared with MTA's interface code, so nothing here is assumed about state.
    HRESULT hrQuadSetup = hrPresentViewport;
    auto recordQuadSetup = [&hrQuadSetup]( HRESULT hr )
    {
        if ( FAILED( hr ) && SUCCEEDED( hrQuadSetup ) )
            hrQuadSetup = hr;
    };
    recordQuadSetup( m_pDevice9->SetVertexShader( nullptr ) );
    recordQuadSetup( m_pDevice9->SetPixelShader( nullptr ) );
    recordQuadSetup( m_pDevice9->SetFVF( SCREEN_VERTEX_FVF ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_LIGHTING, FALSE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_ZENABLE, FALSE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_DEPTHBIAS, 0 ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_SLOPESCALEDEPTHBIAS, 0 ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_CLIPPLANEENABLE, 0 ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_ALPHABLENDENABLE, FALSE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
    // What the interface draws inside present leaves behind is inherited here, so the states that would move the quad are set.
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_ALPHATESTENABLE, FALSE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_STENCILENABLE, FALSE ) );
    // The material drawing turns fog on and its restore doesnt put it back, so it is off here.
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_FOGENABLE, FALSE ) );
    recordQuadSetup( m_pDevice9->SetRenderState( D3DRS_TEXTUREFACTOR, 0xFFFFFFFF ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1 ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_COLORARG1, D3DTA_TEXTURE ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1 ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE ) );
    recordQuadSetup( m_pDevice9->SetTextureStageState( 0, D3DTSS_TEXCOORDINDEX, 0 ) );
    for ( DWORD s = 1; s < 8; ++s )
    {
        recordQuadSetup( m_pDevice9->SetTextureStageState( s, D3DTSS_COLOROP, D3DTOP_DISABLE ) );
        recordQuadSetup( m_pDevice9->SetTextureStageState( s, D3DTSS_ALPHAOP, D3DTOP_DISABLE ) );
    }
    recordQuadSetup( m_pDevice9->SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR ) );
    recordQuadSetup( m_pDevice9->SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR ) );
    recordQuadSetup( m_pDevice9->SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE ) );

    // Only once depth is attached, since a clear naming depth fails without it. Depth only: the quad writes every colour
    // pixel and the failed-draw path clears colour instead, so later draws test an empty buffer, not last frame.
    NoteFlightStage( EFlightStage::BridgeClear );
    const DWORD clearFlags = bDepthAttached ? ( D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL ) : 0;
    // Carried rather than restated, because the failure line reports this beside the result it belongs to: the retry
    // below changes the flags, and a line naming the original pair would pair one call's result with another's flags.
    DWORD dwClearFlagsUsed = clearFlags;
    HRESULT hrClear = S_OK;
    if ( clearFlags != 0 )
    {
        const MtaPerf::ScopedTimer perfClear( MtaPerf::TimerMetric::CompositeClear, perfEnabled );
        hrClear = m_pDevice9->Clear( 0, nullptr, clearFlags, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        // A depth surface with no stencil bits refuses the pair, and depth alone still draws this frame.
        if ( FAILED( hrClear ) )
        {
            dwClearFlagsUsed = D3DCLEAR_ZBUFFER;
            hrClear = m_pDevice9->Clear( 0, nullptr, dwClearFlagsUsed, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        }
    }
    if ( FAILED( hrClear ) )
    {
        // The scene opened above is closed here too, so no arm leaves one open, and the depth buffer the interface code
        // works against is set again the same way it is on the success path.
        pSceneDev9->EndScene();
        attachDefaultDepthForPresent();
        ReleaseInterface( pRawDevice9 );
        const HRESULT hrCooperativeClear = m_pDevice9->TestCooperativeLevel();
        if ( IsDeviceUnavailable( hrCooperativeClear ) )
        {
            m_bDeviceLost = true;
        }
        else if ( !m_bFrameClearReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: clearing the frame depth returned 0x%08lX with flags 0x%08lX and the cooperative level "
                      "returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrClear ), static_cast<unsigned long>( dwClearFlagsUsed ),
                      static_cast<unsigned long>( hrCooperativeClear ) );
            m_bFrameClearReported = MtaDebugError( line );
        }
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }

    // Clear matched sRGB read/write while the bridge draws, then restore before EndScene; a failed read cannot leave
    // either enabled, so both are written unconditionally and a refused write fails the quad closed.
    const HRESULT hrSrgbTextureOff = m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE );
    const HRESULT hrSrgbWriteOff = m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE );
    recordQuadSetup( hrSrgbTextureOff );
    recordQuadSetup( hrSrgbWriteOff );

    recordQuadSetup( m_pDevice9->SetTexture( 0, m_pTexture9 ) );

    // Half pixel offset lands on pixel centres, and the quad covers the live target so an older one is filled, not cornered.
    const float width = static_cast<float>( liveTargetWidth );
    const float height = static_cast<float>( liveTargetHeight );
    const SScreenVertex quad[4] = {
        { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
        { width - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
        { -0.5f, height - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
        { width - 0.5f, height - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
    };
    NoteFlightStage( EFlightStage::BridgeQuadDraw );
    HRESULT hrDrawQuad = E_FAIL;
    HRESULT hrSwapBind = S_OK;
    HRESULT hrSwapClear = S_OK;
    {
        const MtaPerf::ScopedTimer perfQuad( MtaPerf::TimerMetric::CompositeQuad, perfEnabled );
        if ( FAILED( hrQuadSetup ) )
        {
            hrDrawQuad = hrQuadSetup;
        }
        else
        {
            hrSwapBind = m_bSwapOnSample
                             ? ( m_pFrameSwapPS9 != nullptr ? m_pDevice9->SetPixelShader( m_pFrameSwapPS9 ) : E_FAIL )
                             : S_OK;
            if ( SUCCEEDED( hrSwapBind ) )
                hrDrawQuad = m_pDevice9->DrawPrimitiveUP( D3DPT_TRIANGLESTRIP, 2, quad, sizeof( SScreenVertex ) );
            if ( m_bSwapOnSample )
                hrSwapClear = m_pDevice9->SetPixelShader( nullptr );
        }
    }

    m_pDevice9->SetTexture( 0, nullptr );
    DWORD prevSrgbTexture = 0;
    DWORD prevSrgbWrite = FALSE;
    if ( GetCapturedMtaD3D9BracketSamplerState( savedBracketState, D3DSAMP_SRGBTEXTURE, prevSrgbTexture ) )
        m_pDevice9->SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, prevSrgbTexture );
    if ( GetCapturedMtaD3D9BracketRenderState( savedBracketState, D3DRS_SRGBWRITEENABLE, prevSrgbWrite ) )
        m_pDevice9->SetRenderState( D3DRS_SRGBWRITEENABLE, prevSrgbWrite );
    NoteFlightStage( EFlightStage::BridgeSceneEnd );
    const HRESULT hrEndScene = pSceneDev9->EndScene();
    ReleaseInterface( pRawDevice9 );

    // Draw, the swap-shader clear when one is used, and EndScene are all read: a failure leaves the target undefined,
    // since the swap effect discards it.
    const bool bSceneDrawn = SUCCEEDED( hrDrawQuad ) && SUCCEEDED( hrSwapClear ) && SUCCEEDED( hrEndScene );
    if ( bSceneDrawn )
    {
        m_bSceneDrawFailedReported = false;
    }
    else
    {
        // A failed quad setup/draw or swap-shader clear leaves the scene unusable; filled on this path only.
        const HRESULT hrBlackClear = m_pDevice9->Clear( 0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB( 0, 0, 0 ), 1.0f, 0 );
        if ( !m_bSceneDrawFailedReported )
        {
            char drawLine[256];
            if ( FAILED( hrQuadSetup ) )
            {
                snprintf( drawLine, sizeof( drawLine ),
                          "the scene quad setup returned 0x%08lX, so the scene quad did not run and EndScene returned "
                          "0x%08lX",
                          static_cast<unsigned long>( hrQuadSetup ), static_cast<unsigned long>( hrEndScene ) );
            }
            else if ( !m_bSwapOnSample )
            {
                snprintf( drawLine, sizeof( drawLine ),
                          "the scene quad returned 0x%08lX and EndScene returned 0x%08lX",
                          static_cast<unsigned long>( hrDrawQuad ), static_cast<unsigned long>( hrEndScene ) );
            }
            else if ( FAILED( hrSwapBind ) )
            {
                snprintf( drawLine, sizeof( drawLine ),
                          "binding the frame swap shader did not succeed (0x%08lX), so the scene quad did not run, "
                          "clearing the frame swap shader returned 0x%08lX and EndScene returned 0x%08lX",
                          static_cast<unsigned long>( hrSwapBind ), static_cast<unsigned long>( hrSwapClear ),
                          static_cast<unsigned long>( hrEndScene ) );
            }
            else
            {
                snprintf( drawLine, sizeof( drawLine ),
                          "the scene quad returned 0x%08lX, clearing the frame swap shader returned 0x%08lX and "
                          "EndScene returned 0x%08lX",
                          static_cast<unsigned long>( hrDrawQuad ), static_cast<unsigned long>( hrSwapClear ),
                          static_cast<unsigned long>( hrEndScene ) );
            }
            char line[384];
            snprintf( line, sizeof( line ),
                      "MTA bridge: %s, and filling the frame returned 0x%08lX, so the frame carries %s",
                      drawLine, static_cast<unsigned long>( hrBlackClear ),
                      SUCCEEDED( hrBlackClear ) ? "no scene" : "whatever the run left" );
            m_bSceneDrawFailedReported = MtaDebugError( line );
        }
    }

    // Present runs the interface code over the image, and that code works against the device's own depth buffer rather
    // than the one this function clears, so it is set again here. It is already on when the attach above succeeded, and
    // this is the only attempt left when the device refused that attach.
    attachDefaultDepthForPresent();

    // Present runs MTA's handler, which raises the post frame pulse and draws the interface over the image.
    NoteFlightStage( EFlightStage::BridgePresent );
    HRESULT hrPresent = E_FAIL;
    {
        const MtaPerf::ScopedTimer perfPresent( MtaPerf::TimerMetric::CompositePresent, perfEnabled );
        hrPresent = m_pDevice9->Present( nullptr, nullptr, nullptr, nullptr );
    }
    NoteFlightStage( EFlightStage::BridgePresentReturned );
    if ( IsDeviceUnavailable( hrPresent ) )
    {
        m_bDeviceLost = true;
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }

    // A present that failed for any other reason leaves the frame to the caller, which presents it through the chain
    // the same way it does when the bridge declines. A present that succeeded is classified by what the frame actually
    // carried, so a frame whose scene draw failed does not leave here recorded as a composited one.
    if ( FAILED( hrPresent ) )
    {
        // Told apart from loss above and named once: the image reached the device and the interface draw over it did
        // not, which no other line in the file can say.
        if ( !m_bPresentRefusedReported )
        {
            char line[224];
            snprintf( line, sizeof( line ),
                      "MTA bridge: the device present returned 0x%08lX, so the frame is left to the chain",
                      static_cast<unsigned long>( hrPresent ) );
            m_bPresentRefusedReported = MtaDebugError( line );
        }
        restorePresentState();
        return EMtaCompositeOutcome::Failed;
    }
    restorePresentState();
    return bSceneDrawn ? EMtaCompositeOutcome::Presented : EMtaCompositeOutcome::PresentedWithoutScene;
}

bool CMtaBridge::UploadBackBufferToTexture9( bool forceOpaqueAlpha )
{
    if ( m_pBackBuffer == nullptr || m_pTexture9 == nullptr || m_pContext == nullptr )
    {
        // Named rather than silent: the return carries no reason, so neither caller can tell a missing target from a
        // refused lock.
        ReportFrameCopyFailure( FRAME_COPY_TARGET_MISSING,
                                m_pBackBuffer == nullptr
                                    ? "the swap chain buffer is not held, so the frame had nothing to copy from"
                                    : ( m_pTexture9 == nullptr
                                            ? "the interface texture does not exist, so the frame had nowhere to copy to"
                                            : "the frame copy context is not held, so the copy could not be issued" ) );
        return false;
    }

    if ( m_bFrameTextureUploaded && m_bTextureHasFrame )
        return true;

    if ( m_bShared )
    {
        MtaPerf::Increment( MtaPerf::CounterMetric::UploadSharedCalls );
        if ( !forceOpaqueAlpha )
        {
            // The whole point of the share: the frame moves on the card, so no staging copy, no map and no lock to stall on.
            m_pContext->CopyResource( m_pShared, m_pBackBuffer );
            MtaPerf::Increment( MtaPerf::CounterMetric::UploadSharedFlushes );
            m_pContext->Flush();
            m_bTextureHasFrame = true;
            m_bFrameTextureUploaded = true;
            m_uiFrameCopyFailuresReported = 0;
            m_ulConsecutiveFrameCopyFailures = 0;
            return true;
        }

        // Forced alpha rewrites every pixel, so it runs an explicit GPU copy pass into an opaque-alpha target and then
        // hands that result to the shared texture; a resource failure reports the copy failure instead of entering the
        // readback route whose resources the shared route does not create.
        bool bConversionReady = EnsureFullscreenPipeline11();
        D3D11_TEXTURE2D_DESC sourceDesc{};
        m_pBackBuffer->GetDesc( &sourceDesc );
        auto releaseConversionResources = [this]()
        {
            ReleaseInterface( m_pSharedRTV11 );
            ReleaseInterface( m_pSharedOpaque );
            ReleaseInterface( m_pSharedUploadSRV11 );
            ReleaseInterface( m_pSharedUploadSource );
        };
        auto resourceMatches = [&sourceDesc]( ID3D11Texture2D* pTexture )
        {
            if ( pTexture == nullptr )
                return false;
            D3D11_TEXTURE2D_DESC desc{};
            pTexture->GetDesc( &desc );
            return desc.Width == sourceDesc.Width && desc.Height == sourceDesc.Height && desc.Format == sourceDesc.Format;
        };
        if ( bConversionReady && ( !resourceMatches( m_pSharedUploadSource ) || !resourceMatches( m_pSharedOpaque ) ||
                                   m_pSharedUploadSRV11 == nullptr || m_pSharedRTV11 == nullptr ) )
            releaseConversionResources();
        if ( bConversionReady && m_pSharedOpaquePS11 == nullptr )
        {
            CComPtr<ID3DBlob> psBlob;
            if ( FAILED( D3DCompile( g_szSharedOpaquePS, std::strlen( g_szSharedOpaquePS ), "MtaSharedOpaquePS",
                                     nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psBlob, nullptr ) ) || !psBlob ||
                 FAILED( m_pDevice->CreatePixelShader( psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                                                       &m_pSharedOpaquePS11 ) ) )
            {
                ReleaseInterface( m_pSharedOpaquePS11 );
                bConversionReady = false;
            }
        }
        if ( bConversionReady && m_pSharedUploadSource == nullptr )
        {
            D3D11_TEXTURE2D_DESC desc = sourceDesc;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;
            if ( FAILED( m_pDevice->CreateTexture2D( &desc, nullptr, &m_pSharedUploadSource ) ) ||
                 m_pSharedUploadSource == nullptr ||
                 FAILED( m_pDevice->CreateShaderResourceView( m_pSharedUploadSource, nullptr, &m_pSharedUploadSRV11 ) ) ||
                 m_pSharedUploadSRV11 == nullptr )
            {
                releaseConversionResources();
                bConversionReady = false;
            }
        }
        if ( bConversionReady && m_pSharedOpaque == nullptr )
        {
            D3D11_TEXTURE2D_DESC desc = sourceDesc;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;
            if ( FAILED( m_pDevice->CreateTexture2D( &desc, nullptr, &m_pSharedOpaque ) ) ||
                 m_pSharedOpaque == nullptr ||
                 FAILED( m_pDevice->CreateRenderTargetView( m_pSharedOpaque, nullptr, &m_pSharedRTV11 ) ) ||
                 m_pSharedRTV11 == nullptr )
            {
                releaseConversionResources();
                bConversionReady = false;
            }
        }
        if ( !bConversionReady )
        {
            if ( !m_bSharedOpaqueFallbackReported )
            {
                const char* pFallbackOutcome = m_bTextureHasFrame
                    ? "MTA bridge: the shared-route opaque-alpha conversion could not be created, so the whole frame the "
                      "texture already holds is kept rather than reading back through resources the shared route does not create"
                    : "MTA bridge: the shared-route opaque-alpha conversion could not be created, so the frame is left to "
                      "the chain rather than reading back through resources the shared route does not create";
                m_bSharedOpaqueFallbackReported = MtaDebugRecord( pFallbackOutcome );
            }
            ReportFrameCopyFailure( FRAME_COPY_SHARED_FALLBACK_FAILED,
                                    "the shared-route opaque-alpha conversion could not be created, so the frame was not copied" );
            return false;
        }

        ID3D11RenderTargetView* pSavedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* pSavedDSV = nullptr;
        m_pContext->OMGetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pSavedRTVs, &pSavedDSV );
        UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT savedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        m_pContext->RSGetViewports( &viewportCount, savedViewports );
        ID3D11VertexShader* pSavedVS = nullptr;
        ID3D11PixelShader* pSavedPS = nullptr;
        ID3D11GeometryShader* pSavedGS = nullptr;
        ID3D11HullShader* pSavedHS = nullptr;
        ID3D11DomainShader* pSavedDS = nullptr;
        m_pContext->VSGetShader( &pSavedVS, nullptr, nullptr );
        m_pContext->PSGetShader( &pSavedPS, nullptr, nullptr );
        m_pContext->GSGetShader( &pSavedGS, nullptr, nullptr );
        m_pContext->HSGetShader( &pSavedHS, nullptr, nullptr );
        m_pContext->DSGetShader( &pSavedDS, nullptr, nullptr );
        ID3D11ShaderResourceView* pSavedSRV = nullptr;
        ID3D11SamplerState* pSavedSampler = nullptr;
        m_pContext->PSGetShaderResources( 0, 1, &pSavedSRV );
        m_pContext->PSGetSamplers( 0, 1, &pSavedSampler );
        ID3D11BlendState* pSavedBlend = nullptr;
        float savedBlendFactor[4]{};
        UINT savedSampleMask = 0xFFFFFFFF;
        m_pContext->OMGetBlendState( &pSavedBlend, savedBlendFactor, &savedSampleMask );
        ID3D11DepthStencilState* pSavedDepthState = nullptr;
        UINT savedStencilRef = 0;
        m_pContext->OMGetDepthStencilState( &pSavedDepthState, &savedStencilRef );
        ID3D11RasterizerState* pSavedRaster = nullptr;
        m_pContext->RSGetState( &pSavedRaster );
        ID3D11InputLayout* pSavedLayout = nullptr;
        m_pContext->IAGetInputLayout( &pSavedLayout );
        D3D11_PRIMITIVE_TOPOLOGY savedTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        m_pContext->IAGetPrimitiveTopology( &savedTopology );

        m_pContext->CopyResource( m_pSharedUploadSource, m_pBackBuffer );
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>( sourceDesc.Width );
        vp.Height = static_cast<float>( sourceDesc.Height );
        vp.MaxDepth = 1.0f;
        m_pContext->OMSetRenderTargets( 1, &m_pSharedRTV11, nullptr );
        m_pContext->RSSetViewports( 1, &vp );
        m_pContext->VSSetShader( m_pFullscreenVS11, nullptr, 0 );
        m_pContext->PSSetShader( m_pSharedOpaquePS11, nullptr, 0 );
        m_pContext->GSSetShader( nullptr, nullptr, 0 );
        m_pContext->HSSetShader( nullptr, nullptr, 0 );
        m_pContext->DSSetShader( nullptr, nullptr, 0 );
        m_pContext->PSSetShaderResources( 0, 1, &m_pSharedUploadSRV11 );
        m_pContext->PSSetSamplers( 0, 1, &m_pPointSampler11 );
        m_pContext->IASetInputLayout( nullptr );
        m_pContext->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        m_pContext->OMSetBlendState( m_pOpaqueBlend11, nullptr, 0xFFFFFFFF );
        m_pContext->OMSetDepthStencilState( m_pNoDepthState11, 0 );
        m_pContext->RSSetState( m_pNoCullState11 );
        m_pContext->Draw( 3, 0 );

        m_pContext->OMSetRenderTargets( D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, pSavedRTVs, pSavedDSV );
        if ( viewportCount == 0u && g_pStateMgr != nullptr )
            g_pStateMgr->InvalidateStateCache();
        m_pContext->RSSetViewports( viewportCount, savedViewports );
        m_pContext->VSSetShader( pSavedVS, nullptr, 0 );
        m_pContext->PSSetShader( pSavedPS, nullptr, 0 );
        m_pContext->GSSetShader( pSavedGS, nullptr, 0 );
        m_pContext->HSSetShader( pSavedHS, nullptr, 0 );
        m_pContext->DSSetShader( pSavedDS, nullptr, 0 );
        m_pContext->PSSetShaderResources( 0, 1, &pSavedSRV );
        m_pContext->PSSetSamplers( 0, 1, &pSavedSampler );
        m_pContext->IASetInputLayout( pSavedLayout );
        m_pContext->IASetPrimitiveTopology( savedTopology );
        m_pContext->OMSetBlendState( pSavedBlend, savedBlendFactor, savedSampleMask );
        m_pContext->OMSetDepthStencilState( pSavedDepthState, savedStencilRef );
        m_pContext->RSSetState( pSavedRaster );
        ReleaseInterface( pSavedRaster );
        ReleaseInterface( pSavedDepthState );
        ReleaseInterface( pSavedBlend );
        ReleaseInterface( pSavedSampler );
        ReleaseInterface( pSavedSRV );
        ReleaseInterface( pSavedDS );
        ReleaseInterface( pSavedHS );
        ReleaseInterface( pSavedGS );
        ReleaseInterface( pSavedPS );
        ReleaseInterface( pSavedVS );
        ReleaseInterface( pSavedDSV );
        for ( auto*& pSavedRTV : pSavedRTVs )
            ReleaseInterface( pSavedRTV );

        m_pContext->CopyResource( m_pShared, m_pSharedOpaque );
        MtaPerf::Increment( MtaPerf::CounterMetric::UploadSharedFlushes );
        m_pContext->Flush();
        m_bTextureHasFrame = true;
        m_bFrameTextureUploaded = true;
        m_uiFrameCopyFailuresReported = 0;
        m_ulConsecutiveFrameCopyFailures = 0;
        return true;
    }

    MtaPerf::Increment( MtaPerf::CounterMetric::UploadReadbackCalls );
    return UploadReadback( forceOpaqueAlpha );
}
