// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "D3DRenderer.h"
#include "D3D1XDepthStencilTexture.h"
#include "D3D1XBaseTexture.h"
#include "D3D1X2DRenderTarget.h"
#include <directxcolors.h>
#include "D3D1XStateManager.h"
#include "D3DSpecificHelpers.h"
#include "CDebug.h"
#include "CStageTrace.h"
#include "RwD3D1XEngine.h"
#include "mta/bridge/MtaBridge.h"

bool CD3DRenderer::s_bModeDecided = false;
bool CD3DRenderer::s_bModeDecidedByRestore = false;

// How often the host mode index is read until one arrives: about a second at 60 Hz, one loader-lock entry per read.
static const unsigned int kHostModeSampleInterval = 64;
static unsigned int s_uiHostModeSampleCountdown = 0;
static bool s_bHostModeIndexSeen = false;

// Single place the rate gets rounded, so the filter, the swap chain and the video mode cant disagree.
static UINT DisplayModeRefreshHz( const DXGI_MODE_DESC& mode )
{
    if ( mode.RefreshRate.Denominator == 0 )
        return mode.RefreshRate.Numerator;
    // Rounded, not truncated: 60000/1001 is 59.94 and truncating would report 59.
    return ( mode.RefreshRate.Numerator + mode.RefreshRate.Denominator / 2 ) / mode.RefreshRate.Denominator;
}

// A scaled or virtual display often reports nothing for one format and a full list for another.
static const DXGI_FORMAT kDisplayModeFormats[] = {
    DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_B8G8R8A8_UNORM,
    DXGI_FORMAT_R10G10B10A2_UNORM,
};

// The host keeps the index of the display mode it chose at a fixed address inside its own image. Nothing in this
// workspace documents that beyond how it is read here, so the read is confined to the host image and checked as mapped
// before it happens. A refused read means the host chose nothing as far as this plugin can tell, which is a different
// state from a host that chose index zero and is reported as such.
static const uintptr_t kHostModeIndexAddress = 0xBA681C;

// The host image range cant move or be replaced while the process runs, and resolving it through the loader every frame would
// take the process-wide lock on the render thread; so it is cached in plain statics, safe because both callers are on 1 thread.
static bool HostImageRange( uintptr_t& baseOut, uintptr_t& sizeOut )
{
    static uintptr_t s_uiHostImageBase = 0;
    static uintptr_t s_uiHostImageSize = 0;
    if ( s_uiHostImageBase == 0 )
    {
        UINT_PTR base = 0;
        UINT_PTR size = 0;
        if ( !GetHostImageRange( base, size ) )
            return false;
        s_uiHostImageBase = static_cast<uintptr_t>( base );
        s_uiHostImageSize = static_cast<uintptr_t>( size );
    }
    baseOut = s_uiHostImageBase;
    sizeOut = s_uiHostImageSize;
    return true;
}

// True only when the address is a mapped, readable page inside the host image's own allocation and size.
static bool ReadHostModeIndex( unsigned int& indexOut )
{
    indexOut = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    if ( VirtualQuery( reinterpret_cast<LPCVOID>( kHostModeIndexAddress ), &mbi, sizeof( mbi ) ) != sizeof( mbi ) )
        return false;
    if ( mbi.State != MEM_COMMIT || ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) != 0 )
        return false;
    const DWORD protection = mbi.Protect & 0xFF;
    if ( protection != PAGE_READONLY && protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
         protection != PAGE_EXECUTE_READ && protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY )
        return false;
    uintptr_t imageBase = 0;
    uintptr_t imageSize = 0;
    if ( !HostImageRange( imageBase, imageSize ) )
        return false;
    // Image mappings report the module base as the allocation base, so this rejects a mapped page that belongs to
    // something other than the executable the plugin was loaded into.
    if ( reinterpret_cast<uintptr_t>( mbi.AllocationBase ) != imageBase )
        return false;
    const uintptr_t address = static_cast<uintptr_t>( kHostModeIndexAddress );
    if ( address < imageBase || address - imageBase > imageSize ||
         sizeof( DWORD ) > imageSize - ( address - imageBase ) )
        return false;
    indexOut = *reinterpret_cast<const DWORD*>( kHostModeIndexAddress );
    return true;
}

// Under a managing host the game never takes the display itself, so the window is a popup sized to the chosen
// mode while the desktop keeps its own size. Both helpers carry the desktop's rate and put it back, never the size.
static bool s_bDesktopModeSwitched = false;
static DEVMODEW s_DesktopModeOriginal{};
static UINT s_DesktopModeRestoreWidth = 0;
static UINT s_DesktopModeRestoreHeight = 0;

// Carries the panel's own rate into the switch, because the host reads the desktop rate back as its frame ceiling.
static DWORD DesktopRateForSize( UINT modeWidth, UINT modeHeight )
{
    // The fastest rate the display offers at that size. Deliberately not capped by the rate already in use: a desktop
    // sitting at 60 Hz composites at 60 however fast the swap chain asks to present, so a ceiling here reinstates that cap.
    DWORD highestRate = 0;
    // Asks the display itself rather than reusing a mode list, because this runs before the renderer enumerates one.
    DEVMODEW candidate{};
    candidate.dmSize = sizeof( candidate );
    for ( DWORD index = 0; EnumDisplaySettingsExW( nullptr, index, &candidate, 0 ); index++ )
    {
        // An interlaced mode reports twice the field rate and is not what the panel presents at, so it is never the rate
        // to carry. A driver that reports no flags leaves this false and every mode stays usable.
        if ( candidate.dmPelsWidth != modeWidth || candidate.dmPelsHeight != modeHeight || candidate.dmDisplayFrequency < 2 ||
             ( candidate.dmDisplayFlags & DM_INTERLACED ) != 0 )
            continue;
        if ( candidate.dmDisplayFrequency > highestRate )
            highestRate = candidate.dmDisplayFrequency;
    }
    return highestRate;
}

// Reports at most once per call and never refuses to continue: a display that will not switch leaves the
// window where it was, which is the behaviour that shipped before this existed.
static void ApplyDesktopMode( UINT modeWidth, UINT modeHeight )
{
    // Every branch that declines reports once, because a silent one reads in the log exactly like a run where this was
    // never called, and the two need opposite answers. One shot per process keeps a per-reset repeat out of the log.
    static bool s_bRefusalReported = false;
    if ( s_bDesktopModeSwitched || modeWidth == 0 || modeHeight == 0 )
    {
        if ( !s_bRefusalReported )
        {
            char message[224];
            if ( s_bDesktopModeSwitched )
                snprintf( message, sizeof( message ), "Desktop mode check skipped: a rate carry was already applied in this session." );
            else
                snprintf( message, sizeof( message ),
                          "Desktop mode check skipped: the mode the window will use reports no size, so there is nothing to match "
                          "against the display." );
            g_pDebug->printRecord( message );
            s_bRefusalReported = true;
        }
        return;
    }

    DEVMODEW current{};
    current.dmSize = sizeof( current );
    if ( !EnumDisplaySettingsExW( nullptr, ENUM_CURRENT_SETTINGS, &current, 0 ) )
    {
        char message[192];
        snprintf( message, sizeof( message ), "Desktop mode left alone: the display settings could not be read, for %ux%u.",
                  modeWidth, modeHeight );
        g_pDebug->printError( message );
        return;
    }

    // Asked at the display's own size, never the game's: a panel driven below its size upscales.
    const DWORD wantedRate = DesktopRateForSize( current.dmPelsWidth, current.dmPelsHeight );

    // wantedRate is 0 when the display reports nothing for its own size.
    if ( wantedRate == 0 || current.dmDisplayFrequency >= wantedRate )
    {
        // Reported rather than returned on: this is the one outcome a reader cannot tell apart from the function never
        // running, and it is the outcome that decides whether the panel is the frame ceiling.
        char message[224];
        if ( wantedRate == 0 )
            snprintf( message, sizeof( message ),
                      "Desktop mode left alone: the display reports no rate for its own %lux%lu, so there is no faster one to carry.",
                      current.dmPelsWidth, current.dmPelsHeight );
        else
            snprintf( message, sizeof( message ),
                      "Desktop mode left alone: the desktop is already %lux%lu at %lu Hz, which reaches the %lu Hz the display "
                      "offers at that size.", current.dmPelsWidth, current.dmPelsHeight, current.dmDisplayFrequency, wantedRate );
        g_pDebug->printRecord( message );
        return;
    }

    DEVMODEW wanted = current;
    wanted.dmDisplayFrequency = wantedRate;
    wanted.dmFields = DM_DISPLAYFREQUENCY;
    // The read does not carry driver private data, so the record restored later must not claim any.
    wanted.dmDriverExtra = 0;

    // CDS_FULLSCREEN makes the switch temporary, and a session that dies never reaches RestoreDesktopMode. The size stays the desktop's.
    const LONG result = ChangeDisplaySettingsExW( nullptr, &wanted, nullptr, CDS_FULLSCREEN, nullptr );

    char message[224];
    if ( result == DISP_CHANGE_SUCCESSFUL )
    {
        current.dmDriverExtra = 0;
        s_DesktopModeOriginal = current;
        s_DesktopModeRestoreWidth = current.dmPelsWidth;
        s_DesktopModeRestoreHeight = current.dmPelsHeight;
        s_bDesktopModeSwitched = true;
        // Report the rate the display settled on rather than the one asked for: a driver can accept and still settle elsewhere.
        DEVMODEW applied{};
        applied.dmSize = sizeof( applied );
        if ( EnumDisplaySettingsExW( nullptr, ENUM_CURRENT_SETTINGS, &applied, 0 ) )
        {
            snprintf( message, sizeof( message ), "Desktop rate carried from %lu Hz to %lu Hz at %lux%lu, asked for %lu Hz, before the swap "
                                                  "chain exists.",
                      current.dmDisplayFrequency, applied.dmDisplayFrequency, current.dmPelsWidth, current.dmPelsHeight, wantedRate );
        }
        else
        {
            snprintf( message, sizeof( message ), "Desktop rate asked to go from %lu Hz to %lu Hz at %lux%lu, before the swap chain exists; "
                                                  "the rate settled on could not be read back.",
                      current.dmDisplayFrequency, wantedRate, current.dmPelsWidth, current.dmPelsHeight );
        }
        g_pDebug->printRecord( message );
        // Tells a deliberate skip from a switch that failed.
        if ( current.dmPelsWidth != modeWidth || current.dmPelsHeight != modeHeight )
        {
            snprintf( message, sizeof( message ), "Desktop left at its own %lux%lu: %ux%u is a different size, and switching the display to it "
                                                  "would upscale the screen.",
                      current.dmPelsWidth, current.dmPelsHeight, modeWidth, modeHeight );
            g_pDebug->printRecord( message );
        }
    }
    else
    {
        snprintf( message, sizeof( message ), "Desktop mode left alone: the rate change to %lu Hz at %lux%lu was refused with %ld.", wantedRate,
                  current.dmPelsWidth, current.dmPelsHeight, result );
        g_pDebug->printError( message );
    }
}

// Nothing to do unless the switch above succeeded, so a refused switch is never answered with a restore that
// would put the desktop somewhere the user never chose.
static void RestoreDesktopMode()
{
    if ( !s_bDesktopModeSwitched )
        return;

    const LONG result = ChangeDisplaySettingsExW( nullptr, &s_DesktopModeOriginal, nullptr, CDS_FULLSCREEN, nullptr );
    char message[192];
    if ( result != DISP_CHANGE_SUCCESSFUL )
    {
        // Flag stays set: the desktop still holds the carried rate, so a later switch would read it as the user's own.
        snprintf( message, sizeof( message ), "Desktop mode restore to %ux%u was refused with %ld.", s_DesktopModeRestoreWidth,
                  s_DesktopModeRestoreHeight, result );
        g_pDebug->printError( message );
        return;
    }
    s_bDesktopModeSwitched = false;
    DEVMODEW restored{};
    restored.dmSize = sizeof( restored );
    if ( EnumDisplaySettingsExW( nullptr, ENUM_CURRENT_SETTINGS, &restored, 0 ) )
        snprintf( message, sizeof( message ), "Desktop mode restored to %ux%u at %lu Hz.", s_DesktopModeRestoreWidth, s_DesktopModeRestoreHeight,
                  restored.dmDisplayFrequency );
    else
        snprintf( message, sizeof( message ), "Desktop mode restored to %ux%u; the rate settled on could not be read back.",
                  s_DesktopModeRestoreWidth, s_DesktopModeRestoreHeight );
    g_pDebug->printRecord( message );
}

CD3DRenderer::CD3DRenderer( HWND& window )
{
    SetProcessDPIAware();
    m_hWnd = window;
    // dxgi factory initialization
    CALL_D3D_API( CreateDXGIFactory( __uuidof( IDXGIFactory ), reinterpret_cast<void**>( &m_pdxgiFactory ) ),
                  "Failed to create DXGI Factory." );

    IDXGIAdapter * pAdapter = nullptr;
    // Init adapter list. EnumAdapters only writes the output on success, so the enumeration ends
    // at the first failure and only adapters that were actually handed over are kept.
    if ( !gDebugSettings.GetToggleField( "UseDefaultAdapter" ) )
    {
        for ( UINT i = 0; SUCCEEDED( m_pdxgiFactory->EnumAdapters( i, &pAdapter ) ) && pAdapter != nullptr; ++i )
            m_vAdapters.push_back( pAdapter );
    }
    else
    {
        if ( SUCCEEDED( m_pdxgiFactory->EnumAdapters( 0, &pAdapter ) ) && pAdapter != nullptr )
            m_vAdapters.push_back( pAdapter );
    }

    // This index is read before InitDevice can check it, so the adapter list is validated here:
    // a list that enumerated nothing has to stop here instead of being dereferenced.
    if ( m_vAdapters.empty() || m_uiCurrentAdapter >= m_vAdapters.size() )
    {
        // Formatted into a fixed buffer because this reports a failed enumeration out of a constructor,
        // so building a string here would allocate on the way out of the failure it reports.
        char message[160];
        snprintf( message, sizeof( message ),
                  "Display mode enumeration skipped, %zu adapter(s) were enumerated for adapter index %u.",
                  m_vAdapters.size(), m_uiCurrentAdapter );
        g_pDebug->printError( message );
        return;
    }

    // Cleared before the call that fills it in, because the wrapper below only guarantees the pointer on success.
    // DXGI_ERROR_NOT_FOUND ends the enumeration rather than being an error: no attached output returns it, normal for a headless session.
    IDXGIOutput *pOutput = nullptr;
    if ( !CALL_D3D_API_SILENT( m_vAdapters[m_uiCurrentAdapter]->EnumOutputs( 0, &pOutput ),
                               "Adapter output #0 was not enumerated." ) ||
         pOutput == nullptr )
        return;

    // Read before the mode list: this rect survives an empty list, and it is real device pixels.
    DXGI_OUTPUT_DESC outputDesc{};
    if ( SUCCEEDED( pOutput->GetDesc( &outputDesc ) ) )
    {
        const RECT& desktop = outputDesc.DesktopCoordinates;
        if ( desktop.right > desktop.left && desktop.bottom > desktop.top )
        {
            m_desktopMode.Width                   = static_cast<UINT>( desktop.right - desktop.left );
            m_desktopMode.Height                  = static_cast<UINT>( desktop.bottom - desktop.top );
            m_desktopMode.Format                  = kDisplayModeFormats[0];
            // Fallback only, for a scaled or cloned desktop that reports no mode at the desktop size.
            m_desktopMode.RefreshRate.Numerator   = 60;
            m_desktopMode.RefreshRate.Denominator = 1;
        }
    }

    std::vector<DXGI_MODE_DESC> modeDescriptions;
    for ( DXGI_FORMAT format : kDisplayModeFormats )
    {
        UINT modeCount = 0;
        if ( FAILED( pOutput->GetDisplayModeList( format, 0, &modeCount, nullptr ) ) || modeCount == 0 )
            continue;

        // Parentheses, not braces: a brace init is read as an element list wherever the element builds from it.
        std::vector<DXGI_MODE_DESC> descriptions( modeCount );
        if ( FAILED( pOutput->GetDisplayModeList( format, 0, &modeCount, descriptions.data() ) ) || modeCount == 0 )
            continue;

        // Clamped: the count is what was written and can be short of the buffer, and entries past it stay zeroed.
        descriptions.resize( std::min<size_t>( modeCount, descriptions.size() ) );
        modeDescriptions.insert( modeDescriptions.end(), descriptions.begin(), descriptions.end() );
        if ( m_desktopMode.Width != 0 )
            m_desktopMode.Format = format;
        break;
    }

    if ( modeDescriptions.empty() )
    {
        // Once per attempt, not per format: one unsupported format is ordinary and would bury the real case.
        char message[192];
        snprintf( message, sizeof( message ),
                  "No display modes were reported for adapter %u output 0 across %zu format(s); the desktop size will be used instead.",
                  m_uiCurrentAdapter, sizeof( kDisplayModeFormats ) / sizeof( kDisplayModeFormats[0] ) );
        g_pDebug->printError( message );
    }

    for ( DXGI_MODE_DESC& mode : modeDescriptions )
    {
        // Definite rate per entry, since the game reads whole hertz: DXGI's 0 as native is given up.
        const UINT hz = DisplayModeRefreshHz( mode );
        mode.RefreshRate.Numerator   = hz == 0 ? 60 : hz;
        mode.RefreshRate.Denominator = 1;
    }

    // Ordered by size then rate, so the list is the same on every driver, not in the output's own order.
    std::sort( modeDescriptions.begin(), modeDescriptions.end(), []( const DXGI_MODE_DESC& a, const DXGI_MODE_DESC& b )
    {
        if ( a.Width != b.Width ) return a.Width < b.Width;
        if ( a.Height != b.Height ) return a.Height < b.Height;
        return a.RefreshRate.Numerator < b.RefreshRate.Numerator;
    } );

    // Every reported rate is kept. Discarding the modes above 60 left the desktop rate and every selectable mode at 60
    // or below, so a panel running faster was recorded as 60 and presented at 60 with no way to ask for more.

    // No current rate in the output description, so the highest reported at the desktop size stands in for it.
    if ( m_desktopMode.Width != 0 && m_desktopMode.Height != 0 )
    {
        UINT desktopHz = 0;
        for ( const DXGI_MODE_DESC& mode : modeDescriptions )
        {
            if ( mode.Width == m_desktopMode.Width && mode.Height == m_desktopMode.Height )
                // Explicit args because windows.h defines max as a macro; matches the std::min<size_t> above.
                desktopHz = std::max<UINT>( desktopHz, mode.RefreshRate.Numerator );
        }
        if ( desktopHz != 0 )
        {
            m_desktopMode.RefreshRate.Numerator   = desktopHz;
            m_desktopMode.RefreshRate.Denominator = 1;
        }
    }

    // No desktop rect leaves index zero the smallest mode, so the largest stands in for it and is reported.
    if ( ( m_desktopMode.Width == 0 || m_desktopMode.Height == 0 ) && !modeDescriptions.empty() )
    {
        m_desktopMode = modeDescriptions.back();

        char message[192];
        snprintf( message, sizeof( message ),
                  "The desktop rectangle was not reported, so the %ux%u mode is treated as the desktop.",
                  m_desktopMode.Width, m_desktopMode.Height );
        g_pDebug->printError( message );
    }

    // RenderWare reports mode zero as the desktop and the game measures every resolution against it. Do not re-sort.
    if ( CMtaBridge::IsManagedHost() && m_desktopMode.Width != 0 && m_desktopMode.Height != 0 )
    {
        // Rotated, not erased: several rates share a size, so the match carries the rate to pin the fastest.
        auto sameDesktopSize = [this]( const DXGI_MODE_DESC& mode )
        {
            return mode.Width == m_desktopMode.Width && mode.Height == m_desktopMode.Height;
        };
        auto desktopMode = std::find_if( modeDescriptions.begin(), modeDescriptions.end(),
                                         [this, &sameDesktopSize]( const DXGI_MODE_DESC& mode )
        {
            return sameDesktopSize( mode ) && mode.RefreshRate.Numerator == m_desktopMode.RefreshRate.Numerator;
        } );
        if ( desktopMode == modeDescriptions.end() )
            desktopMode = std::find_if( modeDescriptions.begin(), modeDescriptions.end(), sameDesktopSize );
        if ( desktopMode != modeDescriptions.end() )
            std::rotate( modeDescriptions.begin(), desktopMode, desktopMode + 1 );
        else
        {
            // Nothing matched, so the desktop entry is synthesized and reported like the cases above.
            char message[192];
            snprintf( message, sizeof( message ),
                      "No reported mode matched the %ux%u desktop; a %u Hz entry was inserted for it.",
                      m_desktopMode.Width, m_desktopMode.Height, m_desktopMode.RefreshRate.Numerator );
            g_pDebug->printRecord( message );
            modeDescriptions.insert( modeDescriptions.begin(), m_desktopMode );
        }
    }

    // The client reads mode 0 as no selection, so the desktop is appended too.
    const bool bAppendedNativeCopy = CMtaBridge::IsManagedHost() && m_desktopMode.Width != 0 &&
                                     m_desktopMode.Height != 0 && !modeDescriptions.empty();
    if ( bAppendedNativeCopy )
        modeDescriptions.push_back( m_desktopMode );

    m_vAdapterModes = modeDescriptions;

    char modeMessage[192];
    if ( bAppendedNativeCopy )
        snprintf( modeMessage, sizeof( modeMessage ),
                  "Display modes: %u listed, desktop %ux%u at index 0, native copy at index %u.",
                  static_cast<unsigned int>( modeDescriptions.size() ), m_desktopMode.Width, m_desktopMode.Height,
                  static_cast<unsigned int>( modeDescriptions.size() - 1 ) );
    else
        snprintf( modeMessage, sizeof( modeMessage ),
                  "Display modes: %u listed, desktop %ux%u, no native copy appended.",
                  static_cast<unsigned int>( modeDescriptions.size() ), m_desktopMode.Width, m_desktopMode.Height );
    g_pDebug->printRecord( modeMessage );

    pOutput->Release();
}

CD3DRenderer::~CD3DRenderer()
{
    // Safety net for a renderer destroyed without going through DeInitDevice: Close can run before Stop, so without this
    // the device, the context and both swap chain references outlive the object that owned them. DeInitDevice clears every
    // member it releases, so in the usual Stop then Close order there is nothing left for it to do here.
    DeInitDevice();

    for ( auto pAdapter : m_vAdapters )
        pAdapter->Release();
    if ( m_pdxgiFactory )
    {
        m_pdxgiFactory->Release();
        m_pdxgiFactory = nullptr;
    }

    // Both describe m_uiCurrentAdapterMode, so neither may survive.
    s_bModeDecided = false;
    s_bModeDecidedByRestore = false;
}

bool CD3DRenderer::InitDevice()
{
    HRESULT hr = S_OK;
    // A second entry would build a second device and a second swap chain over what this renderer already owns, and the
    // Direct3D 9 factory the bridge opens beside it must stay a single create because MTA's wrapper only handles its
    // first call. What kept this single until now was the call graph, so the entry is refused instead of relied on.
    if ( m_pd3dDevice != nullptr || m_pSwapChain != nullptr )
    {
        g_pDebug->printError( "Device setup was entered twice on one renderer, so the second entry was refused." );
        return false;
    }
    // A device is creatable with no enumerated mode, so size comes from the desktop rect, else the client area.
    if ( m_vAdapterModes.empty() )
    {
        if ( m_desktopMode.Width != 0 && m_desktopMode.Height != 0 )
        {
            m_vAdapterModes.push_back( m_desktopMode );
        }
        else
        {
            RECT clientRect{};
            if ( GetClientRect( m_hWnd, &clientRect ) && clientRect.right > 0 && clientRect.bottom > 0 )
            {
                DXGI_MODE_DESC windowMode{};
                windowMode.Width                   = static_cast<UINT>( clientRect.right );
                windowMode.Height                  = static_cast<UINT>( clientRect.bottom );
                windowMode.Format                  = kDisplayModeFormats[0];
                // No rate can be derived here: this branch runs only when the desktop record holds no size either.
                windowMode.RefreshRate.Numerator   = 60;
                windowMode.RefreshRate.Denominator = 1;
                m_vAdapterModes.push_back( windowMode );
            }
        }
    }

    // Hosts save the resolution but dont hand it back. Index 0 is the desktop under a managing host, else the smallest.
    if ( !s_bModeDecided && m_vAdapterModes.size() > 1 )
    {
        const int storedWidth = gDebugSettings.GetInt( "ModeWidth" );
        const int storedHeight = gDebugSettings.GetInt( "ModeHeight" );
        const int storedRefresh = gDebugSettings.GetInt( "ModeRefresh" );
        UINT restoreIndex = 0;
        bool bRestored = false;
        const char* restoreSource = "no recorded source";

        if ( storedWidth > 0 && storedHeight > 0 )
        {
            // The host offers no rate anywhere in its settings, so a stored rate records what an earlier build picked
            // rather than a player choice and is only reported, never used to pick; rates rank in whole Hz, so 60000/1001 and 60/1 tie.
            UINT bestRate = 0;
            for ( UINT i = 0; i < m_vAdapterModes.size(); i++ )
            {
                const DXGI_MODE_DESC& mode = m_vAdapterModes[i];
                if ( static_cast<int>( mode.Width ) != storedWidth || static_cast<int>( mode.Height ) != storedHeight )
                    continue;
                const UINT modeRate = DisplayModeRefreshHz( mode );
                if ( bRestored && modeRate <= bestRate )
                    continue;
                bestRate = modeRate;
                restoreIndex = i;
                bRestored = true;
                restoreSource = "the previous session, at the fastest rate it offered";
            }
        }

        unsigned int hostModeIndex = 0;
        const bool bHostIndexRead = ReadHostModeIndex( hostModeIndex );
        // The index is formatted once so both messages below say the same thing about a read that did not happen,
        // rather than one of them printing a zero the host never chose.
        char hostIndexText[24];
        if ( bHostIndexRead )
            snprintf( hostIndexText, sizeof( hostIndexText ), "%u", hostModeIndex );
        else
            snprintf( hostIndexText, sizeof( hostIndexText ), "%s", "unreadable" );

        // Modes of one size differ only by rate, and the summary line below reports the size and index but never the
        // rate, so a session pinned to the wrong rate is indistinguishable from a correct one. Recorded while it is known,
        // and recorded with no stored size too, because the host index is what decides the mode when nothing is stored.
        char modeRecord[224];
        snprintf( modeRecord, sizeof( modeRecord ),
                  "Display mode record: desktop %ux%u at %u Hz, stored %dx%d at %d Hz, host index %s, %u modes listed.",
                  m_desktopMode.Width, m_desktopMode.Height, DisplayModeRefreshHz( m_desktopMode ), storedWidth, storedHeight,
                  storedRefresh, hostIndexText, static_cast<unsigned>( m_vAdapterModes.size() ) );
        g_pDebug->printRecord( modeRecord );
        if ( storedWidth > 0 && storedHeight > 0 )
        {
            for ( UINT i = 0; i < m_vAdapterModes.size(); i++ )
            {
                const DXGI_MODE_DESC& candidate = m_vAdapterModes[i];
                if ( static_cast<int>( candidate.Width ) != storedWidth || static_cast<int>( candidate.Height ) != storedHeight )
                    continue;
                snprintf( modeRecord, sizeof( modeRecord ), "Display mode candidate [%u] %ux%u at %u Hz.", i, candidate.Width,
                          candidate.Height, DisplayModeRefreshHz( candidate ) );
                g_pDebug->printRecord( modeRecord );
            }
        }

        // The host's index is reported, never adopted: it was saved against the adapter's own order and
        // this list is sorted by width, so the number names a different mode. The stored size is the only way back.
        if ( bHostIndexRead && hostModeIndex > 0 )
        {
            char notAdopted[224];
            snprintf( notAdopted, sizeof( notAdopted ),
                      "Display mode: the host index %u was not adopted, because it was recorded against a different mode order.",
                      hostModeIndex );
            g_pDebug->printRecord( notAdopted );
        }

        // The window rectangle is reported, never adopted: it is whatever the boot path or an earlier run left, so it cant
        // be told from a size the player chose. Index 0 stays the desktop until the host asks for a mode.
        if ( !bRestored )
        {
            RECT windowRect{};
            if ( GetClientRect( m_hWnd, &windowRect ) && windowRect.right > 0 && windowRect.bottom > 0 )
            {
                const UINT windowWidth = static_cast<UINT>( windowRect.right );
                const UINT windowHeight = static_cast<UINT>( windowRect.bottom );
                if ( windowWidth < m_desktopMode.Width || windowHeight < m_desktopMode.Height )
                {
                    char windowRecord[256];
                    snprintf( windowRecord, sizeof( windowRecord ),
                              "Display mode: the window reports %ux%u under a %ux%u desktop, with a stored size of %dx%d, "
                              "so it was not adopted.",
                              windowWidth, windowHeight, m_desktopMode.Width, m_desktopMode.Height, storedWidth,
                              storedHeight );
                    g_pDebug->printRecord( windowRecord );
                }
            }
        }

        if ( bRestored )
        {
            m_uiCurrentAdapterMode = restoreIndex;
            // Armed after the choice: the gate above reads it.
            s_bModeDecided = true;
            s_bModeDecidedByRestore = true;
            char message[192];
            snprintf( message, sizeof( message ), "Restored display mode %ux%u, mode index %u, from %s.",
                      m_vAdapterModes[restoreIndex].Width, m_vAdapterModes[restoreIndex].Height, restoreIndex, restoreSource );
            g_pDebug->printRecord( message );
        }
        else
        {
            // printMsg needs DebugMessaging this early, and a first launch cant match anything, so only a stale stored size errors.
            char message[192];
            snprintf( message, sizeof( message ),
                      "No display mode matched: host index %s, stored size %dx%d, across %u modes.",
                      hostIndexText, storedWidth, storedHeight, static_cast<unsigned>( m_vAdapterModes.size() ) );
            if ( storedWidth > 0 && storedHeight > 0 )
                g_pDebug->printError( message );
            else
                g_pDebug->printRecord( message );
        }
    }
    else
    {
        char message[224];
        if ( s_bModeDecidedByRestore )
            snprintf( message, sizeof( message ),
                      "Display mode restore skipped: this renderer's own restore already chose a mode, across %u modes.",
                      static_cast<unsigned>( m_vAdapterModes.size() ) );
        else if ( s_bModeDecided )
            snprintf( message, sizeof( message ),
                      "Display mode restore skipped: a mode request already decided it, across %u modes.",
                      static_cast<unsigned>( m_vAdapterModes.size() ) );
        else
            snprintf( message, sizeof( message ),
                      "Display mode restore skipped: %u modes are listed, nothing to choose between.",
                      static_cast<unsigned>( m_vAdapterModes.size() ) );
        // By design on every reset, so it goes to the record channel and the error count keeps meaning faults.
        g_pDebug->printRecord( message );
    }

    // Past-the-end index is a bookkeeping slip, not a reason to refuse to start. Must run after the fill.
    if ( !m_vAdapterModes.empty() && m_uiCurrentAdapterMode >= m_vAdapterModes.size() )
        m_uiCurrentAdapterMode = 0;

    // Fatal, no fallback: no adapter enumerated, the stored index past the end, or no display mode for it.
    if ( m_vAdapters.empty() ||
         m_uiCurrentAdapter >= m_vAdapters.size() ||
         m_vAdapterModes.empty() )
    {
        // Same reason as the enumeration report above: this is the device-failure path.
        char message[224];
        snprintf( message, sizeof( message ),
                  "Device initialization skipped, %zu adapter(s) and %zu display mode(s) are available for adapter %u mode %u.",
                  m_vAdapters.size(), m_vAdapterModes.size(), m_uiCurrentAdapter, m_uiCurrentAdapterMode );
        g_pDebug->printError( message );
        return false;
    }

    auto currentAdapterMode = m_vAdapterModes[m_uiCurrentAdapterMode];
    auto currentAdapter = m_vAdapters[m_uiCurrentAdapter];
    bool isWindowed = gDebugSettings.GetToggleField( "Windowed" );
    // Runs here because this is the first point where the mode is settled and the last one before the swap chain
    // is created. SkipDesktopModeSwitch is the way out if a display refuses the switch or the result is unwanted.
    if ( CMtaBridge::IsManagedHost() && !gDebugSettings.GetToggleField( "SkipDesktopModeSwitch" ) )
        ApplyDesktopMode( currentAdapterMode.Width, currentAdapterMode.Height );
    g_pDebug->printMsg( "Device initialization: start", 1 );
    // Stamps which tree built this binary so a log proves it. A stamp is not a fault, so it goes to the record
    // channel rather than spending the error count on a line every launch writes.
    char buildMessage[192];
    snprintf( buildMessage, sizeof( buildMessage ), "Mode restore build: compiled %s %s.", __DATE__, __TIME__ );
    g_pDebug->printRecord( buildMessage );
    // resize and reposition rendering window if required
    // TODO: add ability to choose wether to center it if we are in windowed mode
    // GetClientRect reports whether it wrote the rectangle, and the members keep their cleared value when it didnt, which the
    // comparison below reads as a mismatch. The render engine reads both back through getWidth and getHeight.
    RECT rc{};
    if ( GetClientRect( m_hWnd, &rc ) != 0 )
    {
        m_uiWidth = static_cast<UINT>( rc.right - rc.left );
        m_uiHeight = static_cast<UINT>( rc.bottom - rc.top );
    }
    if ( isWindowed || m_uiWidth != currentAdapterMode.Width || m_uiHeight != currentAdapterMode.Height )
    {
        m_uiWidth = currentAdapterMode.Width;
        m_uiHeight = currentAdapterMode.Height;
        if ( isWindowed )
        {
            SetWindowLongPtr( m_hWnd, GWL_STYLE, WS_POPUP | WS_VISIBLE );
            SetWindowLongPtr( m_hWnd, GWL_EXSTYLE, 0 );
        }
        SetWindowPos( m_hWnd, nullptr, 0, 0, currentAdapterMode.Width, currentAdapterMode.Height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED );
    }
    // initialize device creation flags
    // TODO: add ability to set some custom flags
    UINT createDeviceFlags = 0;
#ifdef _DEBUG
    createDeviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    //createDeviceFlags |= D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    // initialize driver types and feature levels
    // TODO: move them to header, or store them in memory, perhaps
    D3D_DRIVER_TYPE driverTypes[] =
    {
        D3D_DRIVER_TYPE_UNKNOWN,
        D3D_DRIVER_TYPE_HARDWARE,
        D3D_DRIVER_TYPE_WARP,
        D3D_DRIVER_TYPE_REFERENCE,
    };

    UINT numDriverTypes = ARRAYSIZE( driverTypes );

    D3D_FEATURE_LEVEL featureLevels[] =
    {
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1,
    };

    UINT numFeatureLevels = ARRAYSIZE( featureLevels );


    // Staged into locals for both retry loops and handed to the members only once a device exists. The create call states
    // what its outputs hold on success and nothing about failure, while DeInitDevice releases whatever the members hold, so a
    // failed iteration that left a non device in a member would be released as one. Each iteration clears the locals first.
    ID3D11Device *pCreatedDevice = nullptr;
    ID3D11DeviceContext *pCreatedContext = nullptr;
    D3D_FEATURE_LEVEL createdFeatureLevel = D3D_FEATURE_LEVEL_11_0;

    // loop over each driver type to find supported one
    for ( UINT driverTypeIndex = 0; driverTypeIndex < numDriverTypes; driverTypeIndex++ )
    {
        m_driverType = driverTypes[driverTypeIndex];
        // The adapter is paired with UNKNOWN alone: the only driver type the create call accepts alongside a non null
        // adapter, and any other type with one is refused, which covers the two software types below. HARDWARE still passes
        // no adapter, which isnt the same as passing currentAdapter: the call picks the default one.
        IDXGIAdapter *pSelectedAdapter = m_driverType == D3D_DRIVER_TYPE_UNKNOWN ? currentAdapter : nullptr;
        pCreatedDevice = nullptr;
        pCreatedContext = nullptr;
        hr = D3D11CreateDevice( pSelectedAdapter, m_driverType, nullptr, createDeviceFlags, featureLevels, numFeatureLevels,
                                D3D11_SDK_VERSION, &pCreatedDevice, &createdFeatureLevel, &pCreatedContext );
        // if we failed to create device with invalid arg error,
        // probably it's because current feature level is not supported by GPU,
        // so we will try to find supported feature level set
        if ( hr == E_INVALIDARG )
        {

            // try to find supported feature level by iterating over whole set and removing one feature level after another until success
            // Each attempt asks for every level from i to the end, so the bound stops one short: the final attempt starts at
            // the second to last level and already covers the last one.
            for ( UINT i = 1; i < numFeatureLevels - 1; i++ )
            {
                pCreatedDevice = nullptr;
                pCreatedContext = nullptr;
                hr = D3D11CreateDevice( pSelectedAdapter, m_driverType, nullptr, createDeviceFlags, &featureLevels[i], numFeatureLevels - i,
                                        D3D11_SDK_VERSION, &pCreatedDevice, &createdFeatureLevel, &pCreatedContext );
                if ( SUCCEEDED( hr ) )
                    break;
            }
        }

        if ( SUCCEEDED( hr ) )
            break;
    }

    if ( FAILED( hr ) )
    {
        g_pDebug->printError( "Failed to create device, invalid input arguments" );
        return false;
    }

    // The members are assigned here and nowhere earlier, so every failure path above leaves them as they were.
    m_pd3dDevice = pCreatedDevice;
    m_pImmediateContext = pCreatedContext;
    m_featureLevel = createdFeatureLevel;

    g_pDebug->printMsg( "D3D11 Device created", 1 );
    // Query debug interface
    m_pd3dDevice->QueryInterface( __uuidof( ID3D11Debug ), (void**)&m_pDebug );

    // Create swap chain for device.
    // Held by a smart pointer because neither call in that block reaches the statements after it on failure, so a release written last never runs.
    CComPtr<IDXGIFactory2> dxgiFactory2;
    m_pdxgiFactory->QueryInterface( __uuidof( IDXGIFactory2 ), reinterpret_cast<void**>( &dxgiFactory2 ) );
    if ( dxgiFactory2 != nullptr )
    {
        // DirectX 11.1 or later
        m_pImmediateContext->QueryInterface( __uuidof( ID3DUserDefinedAnnotation ), reinterpret_cast<void**>( &m_pRenderingAnnotation ) );
        // Initialize swap chain parameters
        // TODO: add ability to set flags and some params in settings file
        DXGI_SWAP_CHAIN_DESC1 sd;
        ZeroMemory( &sd, sizeof( sd ) );
        sd.Width = currentAdapterMode.Width;
        sd.Height = currentAdapterMode.Height;
        sd.Format = currentAdapterMode.Format;
        sd.SampleDesc.Count = 1;
        sd.SampleDesc.Quality = 0;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 1;
        // Lets ResizeTarget change the display mode; ResizeBuffers drops it, so the resize site passes it back.
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd;
        ZeroMemory( &fsd, sizeof( fsd ) );
        fsd.Scaling = currentAdapterMode.Scaling;
        fsd.ScanlineOrdering = currentAdapterMode.ScanlineOrdering;
        fsd.Windowed = isWindowed;
        fsd.RefreshRate = currentAdapterMode.RefreshRate;

        // Both return rather than throw, which is the point: this runs from the host's device setup, and unwinding out of that isnt survivable.
        if ( !CALL_D3D_API_SILENT( dxgiFactory2->CreateSwapChainForHwnd( m_pd3dDevice, m_hWnd, &sd, &fsd, nullptr, &m_pSwapChain1 ),
                                   "Failed to create swap chain using DX11.1 API." ) )
            return false;
        // Second reference to the chain above, typed as the base interface the rest of the engine keeps. DeInitDevice releases
        // both and nulls each, which is what keeps them balanced.
        if ( !CALL_D3D_API_SILENT( m_pSwapChain1->QueryInterface( __uuidof( IDXGISwapChain1 ),
                                                                 reinterpret_cast<void**>( &m_pSwapChain ) ),
                                   "Failed to query the created swap chain for IDXGISwapChain1." ) )
            return false;
    }
    else
    {
        // DirectX 11.0 systems
        DXGI_SWAP_CHAIN_DESC sd;
        ZeroMemory( &sd, sizeof( sd ) );
        sd.BufferCount = 1;
        sd.BufferDesc.Width = currentAdapterMode.Width;
        sd.BufferDesc.Height = currentAdapterMode.Height;
        sd.BufferDesc.Format = currentAdapterMode.Format;
        sd.BufferDesc.RefreshRate = currentAdapterMode.RefreshRate;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = m_hWnd;
        sd.SampleDesc.Count = 1;
        sd.SampleDesc.Quality = 0;
        sd.Windowed = isWindowed;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        // Non-throwing for the reason above: a swap chain that cannot be created is reported through the return value.
        if ( !CALL_D3D_API_SILENT( m_pdxgiFactory->CreateSwapChain( m_pd3dDevice, &sd, &m_pSwapChain ), "Failed to create swap chain using DX11 API" ) )
            return false;
    }

    // MTA hooks the d3d9.dll factory export, so this device is the one it attaches to and flips the
    // window with. If creation fails the chain presents on its own, so the frame still gets there.
    if ( m_pMtaBridge )
    {
        m_pMtaBridge->Shutdown();
        delete m_pMtaBridge;
        m_pMtaBridge = nullptr;
    }

    // Kept even when it couldnt present, since it may already hold the 9 device MTA is using.
    m_pMtaBridge = new CMtaBridge();
    m_pMtaBridge->Init( m_pd3dDevice, m_pImmediateContext, m_pSwapChain, m_hWnd );

    g_pDebug->printMsg( "Device initialization: end", 1 );

    return true;
}

void CD3DRenderer::DeInitDevice()
{
    // Torn down before the objects it was built from are released.
    if ( m_pMtaBridge )
    {
        m_pMtaBridge->Shutdown();
        delete m_pMtaBridge;
        m_pMtaBridge = nullptr;
    }

    if ( m_pImmediateContext )
    {
        m_pImmediateContext->ClearState();
        m_pImmediateContext->Flush();
    }

    // The DX11.1 path holds two references to the same swap chain, because the created chain is
    // queried again straight after creation, so both references have to be released here.
    if ( m_pSwapChain1 )
    {
        m_pSwapChain1->Release();
        m_pSwapChain1 = nullptr;
    }
    if ( m_pSwapChain )
    {
        m_pSwapChain->Release();
        m_pSwapChain = nullptr;
    }
    // Deliberately after the chain is released and before the device is: the display goes back while nothing
    // here can present, which is the only place the reverse switch is safe.
    RestoreDesktopMode();
    if ( m_pImmediateContext )
    {
        m_pImmediateContext->Release();
        m_pImmediateContext = nullptr;
    }
    if ( m_pd3dDevice )
    {
        m_pd3dDevice->Release();
        m_pd3dDevice = nullptr;
    }
    if ( m_pRenderingAnnotation )
    {
        m_pRenderingAnnotation->Release();
        m_pRenderingAnnotation = nullptr;
    }
    if ( m_pDebug )
    {
        m_pDebug->ReportLiveDeviceObjects( D3D11_RLDO_DETAIL );
        m_pDebug->Release();
        m_pDebug = nullptr;
    }
}

void CD3DRenderer::BeginUpdate( RwCamera *camera )
{
    RwD3D1XRaster* pd3dDepthRaster = GetD3D1XRaster( camera->zBuffer );
    RwD3D1XRaster* pd3dRTRaster = GetD3D1XRaster( camera->frameBuffer );

    // set render targets and depth buffers for camera
    // texture flags check is used if you want to use UAV for rendering
    // TODO: remove UAV set for camera, and make some separate functions for that
    if ( camera->frameBuffer )
    {
        // Set render targets
        auto rtTex = dynamic_cast<ID3D1XRenderTargetViewable*>( pd3dRTRaster->resourse );
        auto rtrv = rtTex ? rtTex->GetRenderTargetView() : nullptr;
        if ( camera->zBuffer != nullptr )
        {
            auto depthTex = dynamic_cast<CD3D1XDepthStencilTexture*>( pd3dDepthRaster->resourse );
            g_pStateMgr->SetRenderTargets( 1, &rtrv, depthTex ? depthTex->GetDepthStencilView() : nullptr );
        }
        else
            g_pStateMgr->SetRenderTargets( 1, &rtrv, nullptr );
    }
    /*else if(camera->frameBuffer&&pd3dRTRaster->textureFlags == 64) {
        // TODO: remove com pointers, or left as is, don't know if that will affect anything
        CComPtr<ID3D11RenderTargetView> renderTargets;
        CComPtr<ID3D11DepthStencilView> depthStencil;
        m_pImmediateContext->OMGetRenderTargets(1, &renderTargets, &depthStencil);

        auto uav = pd3dRTRaster->resourse->GetUAV();
        m_pImmediateContext->OMSetRenderTargetsAndUnorderedAccessViews(1, &renderTargets.p, nullptr, 2, 1, &uav, nullptr);
    }*/
    else
    {
        if ( camera->zBuffer != nullptr )
        {
            auto depthTex = dynamic_cast<CD3D1XDepthStencilTexture*>( pd3dDepthRaster->resourse );
            g_pStateMgr->SetRenderTargets( 0, nullptr, depthTex ? depthTex->GetDepthStencilView() : nullptr );
        }
    }
    // Setup the viewport
    if ( camera->frameBuffer )
    {
        D3D11_VIEWPORT vp;
        vp.Width = (FLOAT)camera->frameBuffer->width;
        vp.Height = (FLOAT)camera->frameBuffer->height;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        vp.TopLeftX = 0;
        vp.TopLeftY = 0;
        g_pStateMgr->SetViewport( vp );
    }
    g_pStateMgr->FlushRenderTargets();
}

void CD3DRenderer::EndUpdate( RwCamera *camera )
{
    // remove UAV from camera, will remove this later
    RwD3D1XRaster* pd3dRTRaster = GetD3D1XRaster( camera->frameBuffer );
    if ( camera->frameBuffer && pd3dRTRaster->textureFlags == 64 )
    {
        ID3D11UnorderedAccessView* uavs = nullptr;
        m_pImmediateContext->OMSetRenderTargetsAndUnorderedAccessViews( 0, { nullptr }, nullptr, 2, 1, &uavs, nullptr );
        // That call leaves the device with no colour target and no depth view bound, so the state manager is told the same
        // thing. Leaving its cache on the camera's target would let a later SetRenderTargets for those same pointers compare
        // equal, raise no update, and draw into whatever the device really holds.
        g_pStateMgr->SetRenderTargets( 0, nullptr, nullptr );
    }
}

void CD3DRenderer::Clear( RwCamera *camera, RwRGBA& color, RwInt32 flags )
{
    RwD3D1XRaster* pd3dDepthRaster = GetD3D1XRaster( camera->zBuffer );
    RwD3D1XRaster* pd3dRTRaster = GetD3D1XRaster( camera->frameBuffer );

    if ( flags&rwCAMERACLEARIMAGE && camera->frameBuffer )
    {
        auto rtTex = dynamic_cast<ID3D1XRenderTargetViewable*>( pd3dRTRaster->resourse );
        ID3D11RenderTargetView* rtv = rtTex ? rtTex->GetRenderTargetView() : nullptr;
        if ( rtv )
        {
            float clearColor[] = { color.red / 255.0f, color.green / 255.0f, color.blue / 255.0f, color.alpha / 255.0f };
            m_pImmediateContext->ClearRenderTargetView( rtv, clearColor );
        }
    }
    if ( ( flags&rwCAMERACLEARZ || flags & rwCAMERACLEARSTENCIL ) && camera->zBuffer )
    {
        auto depthTex = dynamic_cast<CD3D1XDepthStencilTexture*>( pd3dDepthRaster->resourse );
        // Clear to far-plane depth (0 for reversed Z, 1 for standard depth).
        const float farDepth = CRwD3D1XEngine::IsReversedZCamera( camera ) ? 0.0f : 1.0f;
        ID3D11DepthStencilView* dsv = depthTex ? depthTex->GetDepthStencilView() : nullptr;
        if ( dsv )
        {
            if ( !( flags&rwCAMERACLEARZ ) )
                m_pImmediateContext->ClearDepthStencilView( dsv, D3D11_CLEAR_STENCIL, farDepth, 0 );
            else if ( !( flags&rwCAMERACLEARSTENCIL ) )
                m_pImmediateContext->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, farDepth, 0 );
            else
                m_pImmediateContext->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, farDepth, 0 );
        }
    }
}

// The host never reaches UseMode, so this carries its choice to next start.
void CD3DRenderer::ObserveHostMode()
{
    if ( m_vAdapterModes.empty() )
        return;
    unsigned int hostModeIndex = 0;
    // A refused read records nothing rather than recording a zero the host never chose, and it keeps nothing in
    // m_uiObservedHostMode so a later frame that can read the address still records its choice.
    // Thinned, not dropped: reading is the only way to learn that a host reports an index, so after the first the read runs every frame.
    if ( !s_bHostModeIndexSeen && s_uiHostModeSampleCountdown != 0 )
    {
        s_uiHostModeSampleCountdown--;
        return;
    }
    s_uiHostModeSampleCountdown = kHostModeSampleInterval;
    if ( !ReadHostModeIndex( hostModeIndex ) )
        return;
    // Any successful read ends thinning, including 0; only a failed read keeps the 1-in-64 sampling.
    s_bHostModeIndexSeen = true;
    // A single field answers 2 questions and the answers coincide: "already observed" and "boot value seen and skipped".
    if ( hostModeIndex == m_uiObservedHostMode )
        return;
    // Zero is both unset and the entry the host dialog refuses, so it records nothing.
    if ( hostModeIndex == 0 )
        return;
    if ( hostModeIndex >= m_vAdapterModes.size() )
    {
        // printError so the skip isnt read as recorded; no index kept so a later frame retries.
        char message[192];
        snprintf( message, sizeof( message ), "Host mode index %u is past the %u enumerated modes; nothing recorded.",
                  hostModeIndex, static_cast<unsigned>( m_vAdapterModes.size() ) );
        g_pDebug->printError( message );
        return;
    }
    // The echo repeats what the host already held, so it is skipped once.
    if ( CRwD3D1XEngine::IsBootModeEcho( hostModeIndex ) && m_uiObservedHostMode == 0 )
    {
        char message[192];
        snprintf( message, sizeof( message ),
                  "Boot mode index %u left unrecorded: it is the value the host already held before a mode was chosen.",
                  hostModeIndex );
        // The echo is the normal first observation, so it goes to the record channel rather than the error channel.
        g_pDebug->printRecord( message );
        m_uiObservedHostMode = hostModeIndex;
        return;
    }
    const DXGI_MODE_DESC& chosen = m_vAdapterModes[hostModeIndex];
    if ( chosen.Width == 0 || chosen.Height == 0 )
        return;
    // Kept only after every test passed, so a refused value retries next frame.
    m_uiObservedHostMode = hostModeIndex;
    if ( gDebugSettings.GetInt( "ModeWidth" ) == static_cast<int>( chosen.Width )
        && gDebugSettings.GetInt( "ModeHeight" ) == static_cast<int>( chosen.Height )
        && gDebugSettings.GetInt( "ModeRefresh" ) == static_cast<int>( DisplayModeRefreshHz( chosen ) ) )
        return;
    gDebugSettings.SetInt( "ModeWidth", static_cast<int>( chosen.Width ) );
    gDebugSettings.SetInt( "ModeHeight", static_cast<int>( chosen.Height ) );
    gDebugSettings.SetInt( "ModeRefresh", static_cast<int>( DisplayModeRefreshHz( chosen ) ) );
    bool bUnreadable = false;
    const bool bSaved = SettingsHolder::Instance()->SaveSettings( &bUnreadable );
    if ( bUnreadable )
    {
        g_pDebug->printError( "The settings file could not be read, so it was left unchanged and the host's video mode is "
                              "in effect for this session only." );
        return;
    }
    if ( !bSaved )
    {
        g_pDebug->printError( "Failed to write the settings file; the host's video mode is in effect for this session only." );
        return;
    }
    char message[192];
    snprintf( message, sizeof( message ), "Recorded display mode %ux%u, mode index %u, from the host's settings.",
              chosen.Width, chosen.Height, hostModeIndex );
    g_pDebug->printMsg( message, 1 );
}

void CD3DRenderer::SyncMtaMainCameraTransforms( const RwMatrix& view, const RwMatrix& unjitteredStdZProj, const RwMatrix* pRevZProj )
{
    if ( m_pMtaBridge != nullptr && m_pMtaBridge->IsActive() )
        m_pMtaBridge->SyncMainCameraTransforms( view, unjitteredStdZProj, pRevZProj );
}

void CD3DRenderer::Present( bool VSync )
{
    // Noted first, and the reporting thread started here rather than in the loader for the reason the site watch gives:
    // this is the earliest point that is certainly past the loader. A frame that never returns from here is the case
    // every later marker exists to narrow.
    NoteFlightStage( EFlightStage::FrameEntry );
    StartFlightHeartbeat();

    // Ahead of the bridge check, so a frame the bridge composites is still a frame whose fixed sites were checked.
    // Installing a value proves only what the site held at install time: another module patches in levels and can rewrite
    // a site afterwards. The idle entry runs the same check before it touches the world, and this is here too because a
    // frame can reach this present without passing one; both call one function, which also runs the one site audit a run.
    RevalidateOwnedSites();
    NoteFlightStage( EFlightStage::SiteRevalidation );

    // Before the bridge check: a composited frame returns below without recording.
    ObserveHostMode();
    NoteFlightStage( EFlightStage::HostModeObservation );

    // Once MTA's device exists it owns the frame: copy, present, then its interface draw.
    if ( m_pMtaBridge != nullptr && m_pMtaBridge->IsActive() )
    {
        // Three outcomes rather than a bool, because the frame path has to say which one it got and the two ways of
        // succeeding are not the same event: one drew the scene, the other presented without it. Both leave the frame
        // path here, so only the stamped name differs and the presentation order is unchanged.
        const CMtaBridge::EMtaCompositeOutcome outcome = m_pMtaBridge->Composite( VSync );
        if ( outcome != CMtaBridge::EMtaCompositeOutcome::Failed )
        {
            NoteFlightStage( outcome == CMtaBridge::EMtaCompositeOutcome::Presented
                                 ? EFlightStage::FrameExitComposited
                                 : EFlightStage::FrameExitPresentedWithoutScene );
            return;
        }

        // The bridge declined, and it declines for reasons the window gate below cannot see. The gate below is a second
        // refusal over the same window, so a frame the bridge refused does not reach it - the two are alternatives and
        // neither stands in for the other.
        if ( !m_pMtaBridge->CanPresentToWindow() )
        {
            NoteFlightStage( EFlightStage::FrameExitWindowRefused );
            return;
        }
    }

    // The chain is null between DeInitDevice releasing it and the next device being opened, and it is also null when Start
    // stopped after InitDevice returned false, which is before any chain was created. Both are lifetimes this plugin drives
    // rather than a fault, so the flip is skipped the way a successful composite skips it above.
    if ( m_pSwapChain == nullptr )
    {
        NoteFlightStage( EFlightStage::FrameExitNoSwapChain );
        return;
    }

    NoteFlightStage( EFlightStage::ChainPresent );
    // The result is stamped rather than discarded: a present that failed and a present that placed a frame are two
    // different states for the next reader of the trace, and a discarded result makes them one line.
    const HRESULT hrChainPresent = m_pSwapChain->Present( VSync ? 1 : 0, 0 );
    NoteFlightStage( SUCCEEDED( hrChainPresent ) ? EFlightStage::FrameExitChainPresented
                                                 : EFlightStage::FrameExitChainPresentFailed );
}

void CD3DRenderer::DrawIndexed( UINT indexCount, UINT startIndex, UINT baseVertex )
{
    m_pImmediateContext->DrawIndexed( indexCount, startIndex, baseVertex );
}

unsigned int CD3DRenderer::getAvaliableTextureMemory()
{
    if ( m_uiCurrentAdapter >= m_vAdapters.size() )
        return 0;
    DXGI_ADAPTER_DESC desc;
    // Untested on purpose. CALL_D3D_API returns only after the call has succeeded and throws otherwise, so a test around
    // this line would be a constant false. The return 0 above answers a different question and stays: an adapter index this
    // renderer holds no adapter for is a state that does happen.
    CALL_D3D_API( m_vAdapters[m_uiCurrentAdapter]->GetDesc( &desc ), "Failed to retrieve adapter description." );
    // SIZE_T is 32 bit on Win32 so nothing is lost here; the int engine event is what turns a 2 GB card negative.
    const SIZE_T reportableMax = static_cast<SIZE_T>( ( std::numeric_limits<int>::max )() );
    return static_cast<unsigned int>( desc.DedicatedVideoMemory < reportableMax ? desc.DedicatedVideoMemory
                                                                               : reportableMax );
}

const char* CD3DRenderer::getAdapterInfo( UINT n )
{
    if ( n >= getAdapterCount() )
        return "null";
    char* info = m_sAdapterInfo;
    DXGI_ADAPTER_DESC desc;

    // wcstombs reports failure when the locale cannot represent a character and stores nothing for an empty description, so
    // either case has to report no information. The buffer is a member, so it is cleared here as well: wcstombs writes only
    // what it converts and never a terminator, so a shorter description would keep the previous adapter's tail.
    memset( info, 0, sizeof( m_sAdapterInfo ) );
    size_t converted = static_cast<size_t>( -1 );
    // Untested for the reason the texture memory accessor gives: this helper throws rather than returning a failure value, so
    // a test here would be a constant true. The fallback below covers the wcstombs outcomes, which is all it ever covered.
    CALL_D3D_API( m_vAdapters[n]->GetDesc( &desc ), "Failed to retrieve adapter description." );
    converted = wcstombs( info, desc.Description, sizeof( m_sAdapterInfo ) - 1 );
    if ( converted == static_cast<size_t>( -1 ) || converted == 0 )
    {
        memset( info, 0, sizeof( m_sAdapterInfo ) );
        wcstombs( info, L"no info", sizeof( m_sAdapterInfo ) - 1 );
    }

    return info;
}
