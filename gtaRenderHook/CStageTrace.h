// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#ifndef STAGE_TRACE_H
#define STAGE_TRACE_H

#include <windows.h>

#include <atomic>
#include <stdio.h>

#include "CDebug.h"

/*
    Where the frame path is, and proof that the process was still running while it was there.

    A log written only by the frame path cannot answer the question a stall raises. When the lines stop, the same file
    results whether the frame path is blocked inside a call or the process is gone, because every line in it was written by
    the thread that would be blocked. Two things close that.

    The first is a stamp the frame path writes as it crosses each stage: one atomic store of a tick and a stage id packed
    into a single word, so a reader never sees a tick from one stage beside the id of another. It holds no pointer and
    allocates nothing, which is what lets it run on every frame.

    The second is a thread that reads that stamp on its own schedule and writes what it sees. The file therefore keeps
    growing while the frame path does not: those lines continuing is proof the process is alive, and their absence is proof
    it is not. Nothing else in the file can carry that distinction.

    There is deliberately no per-stage timing here. The span between two stamps counts time this plugin spent as well as
    time the host spent between frames, so a load pause would be reported as a stage duration. The stall duration comes
    from the thread below instead, where a stamp that has not moved is unambiguous.
*/

enum class EFlightStage : unsigned
{
    NotStarted = 0,
    FrameEntry,
    SiteRevalidation,
    HostModeObservation,
    BridgeEntry,
    BridgeWindowGate,
    BridgeDeviceRecovery,
    BridgeBackBuffer,
    BridgeTargetRebuild,
    BridgeFrameUpload,
    BridgeSceneBind,
    BridgeSceneBegin,
    BridgeClear,
    BridgeQuadDraw,
    BridgeSceneEnd,
    BridgePresent,
    BridgePresentReturned,
    BridgeRefusedScenePresent,
    BridgeRefusedScenePresentReturned,
    BridgeWindowRefused,
    InGamePassEntry,
    InGamePassPreFx,
    InGamePassPreFxReturned,
    InGamePassPostColorFilter,
    InGamePassPostColorFilterReturned,
    InGamePassPreHud,
    InGamePassPreHudReturned,
    ChainPresent,
    FrameExitComposited,
    FrameExitPresentedWithoutScene,
    FrameExitWindowRefused,
    FrameExitNoSwapChain,
    FrameExitChainPresented,
    FrameExitChainPresentFailed,
    Count
};

// Whether a stage names where a frame finished rather than where it currently is. One marker per call site means the
// resting stamp is a disposition: a stage read at the top of a stall report says what the last completed frame did,
// while an entry stage says what the frame that never returned was doing. Reporting the two in one sentence is what
// makes a refusal look like a hang.
constexpr bool FlightStageIsExit( EFlightStage stage )
{
    return stage == EFlightStage::FrameExitComposited || stage == EFlightStage::FrameExitPresentedWithoutScene ||
           stage == EFlightStage::FrameExitWindowRefused || stage == EFlightStage::FrameExitNoSwapChain ||
           stage == EFlightStage::FrameExitChainPresented || stage == EFlightStage::FrameExitChainPresentFailed ||
           stage == EFlightStage::BridgeWindowRefused;
}

// The only place a stage becomes words. A stage added to the enum without a case here reads as unnamed rather than as a
// plausible neighbour, so a marker that was never given a name is visible instead of misleading.
inline const char *FlightStageName( EFlightStage stage )
{
    switch ( stage )
    {
    case EFlightStage::NotStarted:
        return "before the first frame entered";
    case EFlightStage::FrameEntry:
        return "entering the frame path";
    case EFlightStage::SiteRevalidation:
        return "checking the sites it holds";
    case EFlightStage::HostModeObservation:
        return "reading the host mode";
    case EFlightStage::BridgeEntry:
        return "inside the bridge composite";
    case EFlightStage::BridgeWindowGate:
        return "asking whether the window can take a frame";
    case EFlightStage::BridgeDeviceRecovery:
        return "recovering the device";
    case EFlightStage::BridgeBackBuffer:
        return "taking the back buffer";
    case EFlightStage::BridgeTargetRebuild:
        return "rebuilding its render targets";
    case EFlightStage::BridgeFrameUpload:
        return "copying the frame into its texture";
    case EFlightStage::BridgeSceneBind:
        return "binding the back buffer as a target";
    case EFlightStage::BridgeSceneBegin:
        return "beginning its scene";
    case EFlightStage::BridgeClear:
        return "clearing the target";
    case EFlightStage::BridgeQuadDraw:
        return "drawing the copy";
    case EFlightStage::BridgeSceneEnd:
        return "ending its scene";
    case EFlightStage::BridgePresent:
        return "inside the D3D9 present that carries the frame";
    case EFlightStage::BridgePresentReturned:
        return "the D3D9 present that carries the frame returned";
    case EFlightStage::BridgeRefusedScenePresent:
        return "inside the D3D9 present of a frame whose scene never opened, so nothing was drawn";
    case EFlightStage::BridgeRefusedScenePresentReturned:
        return "the D3D9 present of a frame whose scene never opened returned";
    case EFlightStage::BridgeWindowRefused:
        return "having refused this frame because the window could not take it";
    case EFlightStage::InGamePassEntry:
        return "having entered the in-game pass sequence";
    case EFlightStage::InGamePassPreFx:
        return "inside the host PreFX pass";
    case EFlightStage::InGamePassPreFxReturned:
        return "the host PreFX pass returned";
    case EFlightStage::InGamePassPostColorFilter:
        return "inside the host post colour filter pass";
    case EFlightStage::InGamePassPostColorFilterReturned:
        return "the host post colour filter pass returned";
    case EFlightStage::InGamePassPreHud:
        return "inside the host pre-HUD pass";
    case EFlightStage::InGamePassPreHudReturned:
        return "the host pre-HUD pass returned";
    case EFlightStage::ChainPresent:
        return "inside the swap chain present";
    case EFlightStage::FrameExitComposited:
        return "having left the frame path after the bridge composited the frame";
    case EFlightStage::FrameExitPresentedWithoutScene:
        return "having left the frame path after the bridge presented a frame it had not drawn";
    case EFlightStage::FrameExitWindowRefused:
        return "having left the frame path because the window could not take a frame";
    case EFlightStage::FrameExitNoSwapChain:
        return "having left the frame path because there was no swap chain to present through";
    case EFlightStage::FrameExitChainPresented:
        return "having left the frame path after presenting through the swap chain";
    case EFlightStage::FrameExitChainPresentFailed:
        return "having left the frame path after the swap chain present failed";
    case EFlightStage::Count:
        break;
    }
    return "a stage this build does not name";
}

constexpr unsigned long long FLIGHT_STAGE_ID_MASK = 0xFFull;
constexpr unsigned long long FLIGHT_TICK_SHIFT = 8;

constexpr DWORD FLIGHT_HEARTBEAT_TICK_MS = 500;
constexpr unsigned long long FLIGHT_STALL_AFTER_MS = 2000;
constexpr unsigned long long FLIGHT_ALIVE_REPORT_MS = 30000;
constexpr size_t FLIGHT_TRACE_TEXT_LENGTH = 384;

// One word for the tick and the stage, because two words let a reader pair the tick of one stage with the id of another
// and report a stall that did not happen. The tick keeps 56 bits, which is about 2.2 million years of uptime before it
// would wrap into the stage field.
inline std::atomic<unsigned long long> g_ullFlightStamp{ 0 };
inline std::atomic<unsigned long long> g_ullFlightFrames{ 0 };

// One bit per way out of the frame path that a frame has actually taken this run. Written by the frame thread and not
// sampled by the reporter: about twenty stamps are written per frame and only one of them names a way out, so a thread
// polling twice a second would read a disposition only by luck. The bit is what makes the answer exact, and there are
// fewer ways out than there are stages, so the mask stays small.
inline std::atomic<unsigned long long> g_ullFlightDispositions{ 0 };

inline void NoteFlightStage( EFlightStage stage )
{
    if ( stage == EFlightStage::FrameEntry )
        g_ullFlightFrames.fetch_add( 1, std::memory_order_relaxed );
    const unsigned long long ullId = static_cast<unsigned long long>( stage ) & FLIGHT_STAGE_ID_MASK;
    const unsigned long long ullPacked = ( GetTickCount64() << FLIGHT_TICK_SHIFT ) | ullId;
    g_ullFlightStamp.store( ullPacked, std::memory_order_release );
    if ( FlightStageIsExit( stage ) && ullId < 64ull )
        g_ullFlightDispositions.fetch_or( 1ull << ullId, std::memory_order_release );
}

// Claims the right to create the thread; it attests nothing about the handles, which are published afterwards. The
// detach path deliberately does not read it, because a detach that arrives mid creation must still be able to silence
// the sink, and it does that through the flag below rather than through this one. Published last would not help here:
// creating the handles before claiming would let two concurrent frames both create and leak a pair.
inline std::atomic<bool> g_bFlightHeartbeatStarted{ false };
inline std::atomic<bool> g_bFlightHeartbeatStop{ false };
inline std::atomic<HANDLE> g_hFlightHeartbeatStopEvent{ nullptr };
inline std::atomic<HANDLE> g_hFlightHeartbeatThread{ nullptr };

// Set before anything the thread reads is released. The thread writes through the debug sink rather than a file it owns,
// so unlike a reader of static tables it can outlive its channel, and a pointer into a freed sink is worse than a lost
// line in a process already unloading.
inline std::atomic<bool> g_bFlightHeartbeatSinkClosed{ false };

// Counts a writer that is inside the sink right now. Setting the flag stops new writers, but a writer that passed the
// flag check a moment earlier is still on its way into the sink, and freeing the sink under it is the one failure here
// that costs more than a lost line. The count is what turns "no new writer" into "no writer at all".
inline std::atomic<long> g_lFlightWritersInFlight{ 0 };

struct SFlightWriterScope
{
    SFlightWriterScope() { g_lFlightWritersInFlight.fetch_add( 1, std::memory_order_acq_rel ); }
    ~SFlightWriterScope() { g_lFlightWritersInFlight.fetch_sub( 1, std::memory_order_acq_rel ); }
    SFlightWriterScope( const SFlightWriterScope & ) = delete;
    SFlightWriterScope &operator=( const SFlightWriterScope & ) = delete;
};

// Bounded, and it states what it proves rather than what it hopes: once the flag is set no writer can pass the second
// check, so a count that reaches zero means the sink cannot be written to again and the caller may release it. A count
// that does not reach zero inside the limit belongs to a process already tearing down, where waiting longer buys less
// than returning does, so it returns instead of spinning.
inline void DrainFlightWriters( unsigned long ulLimitMs )
{
    const unsigned long long ullStart = GetTickCount64();
    while ( g_lFlightWritersInFlight.load( std::memory_order_acquire ) != 0 )
    {
        if ( GetTickCount64() - ullStart >= ulLimitMs )
            return;
        Sleep( 1 );
    }
}

// The sink the reporting thread writes through. It is separate from g_pDebug because that one is published and cleared
// by the loader with no ordering against this thread, so reading it here would be a read of a plain global racing a
// store on another thread. This one is atomic, and it is cleared before the sink is released.
inline std::atomic<CDebug *> g_pFlightTraceSink{ nullptr };

// Whether the bounded drain above actually reached zero. A caller about to release the sink asks this rather than
// assuming it: the drain returns on its limit whether or not the count arrived, so "no new writer" is not "no writer",
// and the difference is the one that decides whether the sink may be freed or has to be left alone.
inline bool FlightHeartbeatWritersDrained()
{
    return g_lFlightWritersInFlight.load( std::memory_order_acquire ) == 0;
}

// Returns whether the line reached the file. The caller counts what it lost so a run whose channel broke is not read as a
// run that had nothing to say.
inline bool WriteFlightLine( unsigned long *pulLost, const char *pText )
{
    if ( pulLost == nullptr || pText == nullptr )
        return false;
    if ( g_bFlightHeartbeatSinkClosed.load( std::memory_order_acquire ) )
    {
        ++*pulLost;
        return false;
    }
    SFlightWriterScope writerScope;
    // Read again now the count has risen. A closer that sampled the count before that rise has already set the flag, so
    // this read is what makes the drain sound: a writer that sees the flag here does not write, and one that does not
    // see it is inside the count the drain waits on.
    if ( g_bFlightHeartbeatSinkClosed.load( std::memory_order_acquire ) )
    {
        ++*pulLost;
        return false;
    }
    CDebug *pSink = g_pFlightTraceSink.load( std::memory_order_acquire );
    if ( pSink == nullptr )
    {
        ++*pulLost;
        return false;
    }
    char text[FLIGHT_TRACE_TEXT_LENGTH];
    if ( *pulLost == 0 )
    {
        _snprintf_s( text, sizeof( text ), _TRUNCATE, "%s", pText );
    }
    else
    {
        // The notice is measured before the text it follows, so the truncation lands on the text and never on the
        // count. Formatting both through one call with a single size is what loses the notice: the text is filled
        // first, and a long one leaves no room for the sentence that says lines were dropped.
        char notice[64];
        _snprintf_s( notice, sizeof( notice ), _TRUNCATE, "; %lu earlier line(s) from this thread did not reach the file",
                     *pulLost );
        const int iRoom = static_cast<int>( sizeof( text ) ) - static_cast<int>( strlen( notice ) ) - 1;
        if ( iRoom <= 0 )
            _snprintf_s( text, sizeof( text ), _TRUNCATE, "%s", notice );
        else
            _snprintf_s( text, sizeof( text ), _TRUNCATE, "%.*s%s", iRoom, pText, notice );
    }
    if ( !pSink->printTrace( text ) )
    {
        ++*pulLost;
        return false;
    }
    *pulLost = 0;
    return true;
}

inline void ReportFlightAlive( unsigned long *pulLost )
{
    const unsigned long long ullStamp = g_ullFlightStamp.load( std::memory_order_acquire );
    const unsigned long long ullFrames = g_ullFlightFrames.load( std::memory_order_relaxed );
    char text[FLIGHT_TRACE_TEXT_LENGTH];
    _snprintf_s( text, sizeof( text ), _TRUNCATE,
                 "alive; %llu frame(s) have entered the frame path and it is %s, reported from another thread so that a "
                 "stall leaves a line instead of silence",
                 ullFrames, FlightStageName( static_cast<EFlightStage>( ullStamp & FLIGHT_STAGE_ID_MASK ) ) );
    WriteFlightLine( pulLost, text );
}

// Two states, two sentences. A stamp that never moved means no frame has reached the path at all, and reporting that with
// the same words as a stall inside a stage would send a reader after a call that was never entered. The elapsed figure is
// a lower bound: the moment the stamp was last written is only observed once per poll, so the true silence is up to one
// poll interval longer than the difference measured here, and saying "at least" is what stops the number being read as
// exact.
inline void ReportFlightStall( unsigned long *pulLost, unsigned long long ullStamp, unsigned long long ullStalled )
{
    char text[FLIGHT_TRACE_TEXT_LENGTH];
    const EFlightStage stage = static_cast<EFlightStage>( ullStamp & FLIGHT_STAGE_ID_MASK );
    if ( stage == EFlightStage::NotStarted )
        _snprintf_s( text, sizeof( text ), _TRUNCATE,
                     "no frame has entered the frame path in at least %llu ms; this line is written from another thread, "
                     "so the process is alive while the frame path is never reached",
                     ullStalled );
    else if ( FlightStageIsExit( stage ) )
        // A stage that names a way out of the frame path is a resting place, not a place being worked in. Reading it as
        // work in progress turns an ordinary refusal, or a frame the bridge presented without drawing, into a hang.
        _snprintf_s( text, sizeof( text ), _TRUNCATE,
                     "no frame has left the frame path in at least %llu ms; the last one %s and nothing has entered "
                     "since, and this line is written from another thread, so the process is alive while the frame path "
                     "is not being called",
                     ullStalled, FlightStageName( stage ) );
    else
        _snprintf_s( text, sizeof( text ), _TRUNCATE,
                     "the frame path has not moved for at least %llu ms and it is %s; this line is written from another "
                     "thread, so the process is alive while the frame is not returning",
                     ullStalled, FlightStageName( stage ) );
    WriteFlightLine( pulLost, text );
}

// Every way out of the thread below passes through here, so a run whose lines stopped landing says so instead of ending
// on the silence the thread exists to break. A count that is non-zero at the exit is the last thing this channel can
// still report, and dropping it would leave the file looking like a run that had nothing left to say.
inline DWORD FlightHeartbeatLeave( unsigned long ulLost )
{
    if ( ulLost != 0 )
    {
        char text[FLIGHT_TRACE_TEXT_LENGTH];
        _snprintf_s( text, sizeof( text ), _TRUNCATE,
                     "liveness reporting is ending with %lu line(s) that never reached the file, so the silence before "
                     "this line covers more than it appears to",
                     ulLost );
        unsigned long ulIgnored = 0;
        WriteFlightLine( &ulIgnored, text );
    }
    return 0;
}

inline DWORD WINAPI FlightHeartbeatThreadProc( void * )
{
    unsigned long long ullLastStamp = g_ullFlightStamp.load( std::memory_order_acquire );
    unsigned long long ullLastProgress = GetTickCount64();
    unsigned long long ullLastAliveLine = ullLastProgress;
    unsigned long long ullNextStallReport = FLIGHT_STALL_AFTER_MS;
    unsigned long ulLost = 0;
    unsigned long long ullDispositionsReported = 0;
    for ( ;; )
    {
        // An event rather than a sleep, so the stop below wakes this at once instead of after the interval, and a
        // frame-rate host pays nothing: the thread is either waiting or reading, never spinning.
        const HANDLE hStop = g_hFlightHeartbeatStopEvent.load( std::memory_order_acquire );
        if ( hStop == nullptr )
            return FlightHeartbeatLeave( ulLost );
        // What this wait costs over a day is decided here rather than by the poll interval alone. While the stamp moves
        // the thread wakes twice a second, which is 172800 wakeups a day on an idle host, and it accepts that price to
        // give a stall a start time within half a second. Once a stall is in progress the same interval buys nothing:
        // the report deadlines are already minutes apart, so the wait stretches to the next deadline and is capped at
        // the alive interval, which is what keeps a resumed frame path noticed without a minute of blindness.
        DWORD ulWait = FLIGHT_HEARTBEAT_TICK_MS;
        if ( g_ullFlightStamp.load( std::memory_order_acquire ) == ullLastStamp )
        {
            // Stretched, not shortened. The next thing this thread has to say is the stall report already scheduled, and
            // the only other thing it has to notice is the frame path resuming, so waiting to that deadline costs nothing
            // a shorter wait would buy. The cap keeps a resumed frame path noticed inside the alive interval instead of
            // after the next doubling, and the floor keeps a deadline that has already passed from turning the wait into a
            // spin. While frames are running the stamp moves and none of this applies, so the disposition lines below
            // still land within one poll.
            const unsigned long long ullElapsed = GetTickCount64() - ullLastProgress;
            const unsigned long long ullRemaining = ( ullNextStallReport > ullElapsed ) ? ullNextStallReport - ullElapsed : 0;
            const unsigned long long ullStretch =
                ( ullRemaining + 1 < FLIGHT_ALIVE_REPORT_MS ) ? ullRemaining + 1 : FLIGHT_ALIVE_REPORT_MS;
            ulWait = static_cast<DWORD>( ullStretch == 0 ? 1 : ullStretch );
        }
        switch ( WaitForSingleObject( hStop, ulWait ) )
        {
        case WAIT_OBJECT_0:
            return FlightHeartbeatLeave( ulLost );
        case WAIT_TIMEOUT:
            break;
        default:
            // A wait that didnt wait returns at once, so carrying on would turn this into a loop reading the stamp as fast
            // as the processor allows, on a thread whose whole purpose is to cost the host nothing. The thread ends
            // instead, and says so, because a liveness channel that stopped must not read as a process that died.
            WriteFlightLine( &ulLost, "liveness reporting stopped waiting on its own event, so nothing reports whether "
                                      "the process is alive for the rest of the run" );
            g_bFlightHeartbeatStop.store( true, std::memory_order_release );
            return FlightHeartbeatLeave( ulLost );
        }
        if ( g_bFlightHeartbeatStop.load( std::memory_order_acquire ) )
            return FlightHeartbeatLeave( ulLost );

        // Each way out of the frame path is reported the first time a frame takes it. This is the one answer a short run
        // can still carry: the alive line is a whole interval away, and a stall line exists only once something stopped,
        // so without this a healthy run that composed and presented nothing visible says only that reporting started.
        // Reported per distinct stage rather than per frame, so the count of lines is bounded by the ways out.
        const unsigned long long ullDispositions = g_ullFlightDispositions.load( std::memory_order_acquire );
        while ( ( ullDispositions & ~ullDispositionsReported ) != 0 )
        {
            const unsigned long long ullNew = ullDispositions & ~ullDispositionsReported;
            unsigned int uiBit = 0;
            while ( ( ( ullNew >> uiBit ) & 1ull ) == 0 )
                ++uiBit;
            ullDispositionsReported |= ( 1ull << uiBit );
            char text[FLIGHT_TRACE_TEXT_LENGTH];
            _snprintf_s( text, sizeof( text ), _TRUNCATE,
                         "after %llu frame(s) the frame path has taken a way out this run had not taken before: %s",
                         g_ullFlightFrames.load( std::memory_order_relaxed ),
                         FlightStageName( static_cast<EFlightStage>( uiBit ) ) );
            WriteFlightLine( &ulLost, text );
        }

        const unsigned long long ullStamp = g_ullFlightStamp.load( std::memory_order_acquire );
        const unsigned long long ullNow = GetTickCount64();
        if ( ullStamp != ullLastStamp )
        {
            ullLastStamp = ullStamp;
            ullLastProgress = ullNow;
            ullNextStallReport = FLIGHT_STALL_AFTER_MS;
            if ( ullNow - ullLastAliveLine >= FLIGHT_ALIVE_REPORT_MS )
            {
                ullLastAliveLine = ullNow;
                ReportFlightAlive( &ulLost );
            }
            continue;
        }
        const unsigned long long ullStalled = ullNow - ullLastProgress;
        if ( ullStalled < ullNextStallReport )
            continue;
        ReportFlightStall( &ulLost, ullStamp, ullStalled );
        // Doubling, so a stall that lasts a minute leaves a handful of lines rather than one per tick, and a stall that
        // lasts an hour still leaves a line an hour later.
        ullNextStallReport = ( ullStalled > ( 0x7FFFFFFFFFFFFFFFull / 2 ) ) ? 0xFFFFFFFFFFFFFFFFull : ullStalled * 2;
    }
}

// Called from the frame path, lazily and once, for the same reason the site watch is: a thread created inside the loader
// is the shape this plugin avoids everywhere else. A host that never reaches a frame path never gets one, and the line
// written on success is what tells a later reader that a silent file means something.
inline void StartFlightHeartbeat()
{
    if ( g_bFlightHeartbeatStop.load( std::memory_order_acquire ) )
        return;
    // Read before the compare and exchange, because the exchange is a read-modify-write on a line every frame touches
    // and the frame that finds it already set does not need one. What this leaves is a per-frame acquire load, which is
    // not free and has not been measured; it is recorded here as an unmeasured cost rather than a measured one, and a
    // frame-rate profile is what would settle it.
    if ( g_bFlightHeartbeatStarted.load( std::memory_order_acquire ) )
        return;
    bool bExpectedStarted = false;
    if ( !g_bFlightHeartbeatStarted.compare_exchange_strong( bExpectedStarted, true, std::memory_order_acq_rel ) )
        return;
    const HANDLE hStop = CreateEventA( nullptr, TRUE, FALSE, nullptr );
    if ( hStop == nullptr )
    {
        g_bFlightHeartbeatStarted.store( false, std::memory_order_release );
        if ( g_pDebug != nullptr )
            g_pDebug->printError( "liveness reporting could not create the event its thread waits on, so nothing reports "
                                  "whether the process is alive while the frame path is not returning; every later frame "
                                  "tries again" );
        return;
    }
    g_hFlightHeartbeatStopEvent.store( hStop, std::memory_order_release );
    const HANDLE hThread = CreateThread( nullptr, 0, &FlightHeartbeatThreadProc, nullptr, 0, nullptr );
    if ( hThread == nullptr )
    {
        // The event is closed again so the thread procedure's own guard cannot see a handle nothing will signal.
        g_hFlightHeartbeatStopEvent.store( nullptr, std::memory_order_release );
        CloseHandle( hStop );
        g_bFlightHeartbeatStarted.store( false, std::memory_order_release );
        if ( g_pDebug != nullptr )
            g_pDebug->printError( "liveness reporting could not create its thread, so nothing reports whether the process "
                                  "is alive while the frame path is not returning; every later frame tries again" );
        return;
    }
    g_hFlightHeartbeatThread.store( hThread, std::memory_order_release );
    // After the thread exists, never before: a marker written first would claim a channel that a later failure then
    // removed, and a reader would take a silent file as a dead process.
    unsigned long ulLost = 0;
    WriteFlightLine( &ulLost, "liveness reporting started on its own thread; from here a frame path that stops returning "
                              "leaves a line naming the stage it stopped in, and only a process that died leaves none" );
}

// Called first in the detach path, before anything the thread can reach is released. Sets the flag that stops it writing
// through the debug sink, stops it, and wakes it without waiting or closing a handle it might be using.
inline void RequestStopFlightHeartbeat()
{
    g_bFlightHeartbeatSinkClosed.store( true, std::memory_order_release );
    // Drained after the flag is set, so a writer already inside the sink finishes and no later one can start. The
    // caller frees the sink once this returns, and this drain is the whole reason that free is safe rather than lucky.
    DrainFlightWriters( 1000 );
    g_bFlightHeartbeatStop.store( true, std::memory_order_release );
    const HANDLE hStop = g_hFlightHeartbeatStopEvent.load( std::memory_order_acquire );
    if ( hStop != nullptr )
        SetEvent( hStop );
}

// The ordinary unload path: asks for the stop, waits for the thread to leave, and closes both handles.
inline void StopFlightHeartbeat()
{
    RequestStopFlightHeartbeat();
    const HANDLE hStop = g_hFlightHeartbeatStopEvent.load( std::memory_order_acquire );
    const HANDLE hThread = g_hFlightHeartbeatThread.load( std::memory_order_acquire );
    if ( hThread == nullptr )
        return;
    // A bounded wait, and the handles are left open when it expires: closing an event a running thread waits on is worse
    // than leaking two handles in a process already tearing down. What this does not establish is that the thread has
    // left the sink, so the caller must not read this as permission to release it - the drain count, not this wait, is
    // what says the sink is unreferenced.
    if ( WaitForSingleObject( hThread, 5000 ) != WAIT_OBJECT_0 )
        return;
    CloseHandle( hThread );
    g_hFlightHeartbeatThread.store( nullptr, std::memory_order_release );
    if ( hStop != nullptr )
    {
        CloseHandle( hStop );
        g_hFlightHeartbeatStopEvent.store( nullptr, std::memory_order_release );
    }
}

#endif
