// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "Renderer.h"
#include "RwD3D1XEngine.h"
#include "RwMethods.h"
#include "ShadowRenderer.h"
#include "RwVectorMath.h"
#include <game_sa\CCamera.h>
#include <game_sa\common.h>
#include <game_sa\CStreaming.h>
#include <game_sa\CWorld.h>
#include <game_sa\CEntity.h>
#include <game_sa\CVisibilityPlugins.h>
#include <game_sa\CClock.h>
#include <game_sa\CGame.h>
#include "DebugRendering.h"
#include <game_sa\CGeneral.h>
#include <game_sa\CVehicle.h>
#include "DeferredRenderer.h"
#include "CVisibilityPluginsRH.h"
#include "StreamingRH.h"
#include "D3D1XStateManager.h"
#include "SAIdleHook.h"
#include "DebugBBox.h"
#include "mta/bridge/MtaBridge.h"
#include <algorithm>
#include <unordered_set>
// The map grid isnt a compile time quantity: Limit adjusters resize the world, and it mirrors
// only the world pair back into the game's globals, so the LOD pair falls back to the 4 to 1 ratio.
namespace
{
    // Sanity band for a resolved grid value; an inverse sits near 0.005 and a half count near 30.
    constexpr float kGridValueMinimum = 0.0f;
    constexpr float kGridValueMaximum = 1.0e6f;

    // Source flags separate a failed read from a value never resized; bRepointed says the adjuster has run.
    struct SGridProbe
    {
        float fValue;
        bool bFromOperand;
        bool bFromGlobal;
        bool bRepointed;
    };

    SGridProbe ProbeGridFloat( DWORD ulOperandSite, DWORD ulGlobalAddress, float fShippedDefault )
    {
        // `fmul ds:[disp32]` and `fadd ds:[disp32]` are 6 bytes, so the displacement holds the live float's address.
        SGridProbe probe = { fShippedDefault, false, false, false };
        if ( IsReadableRangeAcrossRegions( reinterpret_cast<const void *>( ulOperandSite ), 6 ) )
        {
            const DWORD ulDisplacement = *reinterpret_cast<const DWORD *>( ulOperandSite + 2 );
            probe.bRepointed = ( ulDisplacement != ulGlobalAddress );
            if ( IsReadableRangeAcrossRegions( reinterpret_cast<const void *>( ulDisplacement ), sizeof( float ) ) )
            {
                const float fOperand = *reinterpret_cast<const float *>( ulDisplacement );
                if ( fOperand > kGridValueMinimum && fOperand < kGridValueMaximum )
                {
                    probe.fValue = fOperand;
                    probe.bFromOperand = true;
                    return probe;
                }
            }
        }
        if ( IsReadableRangeAcrossRegions( reinterpret_cast<const void *>( ulGlobalAddress ), sizeof( float ) ) )
        {
            const float fGlobal = *reinterpret_cast<const float *>( ulGlobalAddress );
            if ( fGlobal > kGridValueMinimum && fGlobal < kGridValueMaximum )
            {
                probe.fValue = fGlobal;
                probe.bFromGlobal = true;
            }
        }
        return probe;
    }

    const char *ProbeSource( const SGridProbe &probe )
    {
        if ( probe.bFromOperand )
            return "operand";
        return probe.bFromGlobal ? "global" : "default";
    }

    struct SMapGrid
    {
        float fWorldSectorSizeInverse;
        float fWorldSectorHalfCount;
        float fLodSectorSizeInverse;
        float fLodSectorHalfCount;
    };

    constexpr SMapGrid kShippedMapGrid = { 0.02f, 60.0f, 0.005f, 15.0f };

    // Fallback only: world and LOD scaling are separate adjuster decisions, and the game sectors its lists by the LOD one.
    constexpr float kLodSectorRatio = 4.0f;

    // GetLodPtrList indexes a literal 30 by 30 array with no clamp, so a wider grid cant be read back.
    constexpr int kLodSectorGridSize = 30;

    // Time, not call count: a frame issues hundreds of calls, so a counted budget would shut this window in frame 1.
    constexpr DWORD kMapGridResolveMilliseconds = 5000;

    // Frequent enough to adopt a repoint quickly, sparse enough to cost a few dozen probes rather than one per call.
    constexpr DWORD kMapGridReprobeMilliseconds = 250;

    // Roles come from each site's instruction, not the values: a live LOD operand wins over the 4 to 1 ratio.
    SMapGrid ResolveMapGrid( char *pNote, size_t uiNoteSize, bool *pbRepointed )
    {
        const SGridProbe worldInverse = ProbeGridFloat( 0x554DED, 0x858B38, kShippedMapGrid.fWorldSectorSizeInverse );
        const SGridProbe worldHalf = ProbeGridFloat( 0x554DFF, 0x858B34, kShippedMapGrid.fWorldSectorHalfCount );
        const SGridProbe lodInverse = ProbeGridFloat( 0x534870, 0x858B4C, kShippedMapGrid.fLodSectorSizeInverse );
        const SGridProbe lodHalf = ProbeGridFloat( 0x534876, 0x858B48, kShippedMapGrid.fLodSectorHalfCount );

        SMapGrid grid = kShippedMapGrid;
        const char *pVerdict = "kept the shipped grid";
        if ( worldInverse.fValue > kGridValueMinimum && worldHalf.fValue > kGridValueMinimum )
        {
            grid.fWorldSectorSizeInverse = worldInverse.fValue;
            grid.fWorldSectorHalfCount = worldHalf.fValue;

            // The 4 to 1 ratio is the fallback for a LOD operand that couldnt be read, not a rule that overrides one.
            const float fRatioInverse = worldInverse.fValue / kLodSectorRatio;
            const float fRatioHalf = worldHalf.fValue / kLodSectorRatio;
            const bool bLodInverseLive = lodInverse.bFromOperand && lodInverse.fValue > kGridValueMinimum;
            const bool bLodHalfLive = lodHalf.bFromOperand && lodHalf.fValue > kGridValueMinimum;

            grid.fLodSectorSizeInverse = bLodInverseLive ? lodInverse.fValue : fRatioInverse;
            grid.fLodSectorHalfCount = bLodHalfLive ? lodHalf.fValue : fRatioHalf;

            if ( bLodInverseLive && bLodHalfLive )
                pVerdict = "both lod operands are live";
            else if ( bLodInverseLive )
                pVerdict = "lod inverse is live and the lod half count was derived from the world pair";
            else if ( bLodHalfLive )
                pVerdict = "lod half count is live and the lod inverse was derived from the world pair";
            else
                pVerdict = "lod operands unavailable, derived from the world pair by the four to one ratio";
        }
        if ( pNote != nullptr && uiNoteSize != 0 )
        {
            _snprintf_s( pNote, uiNoteSize, _TRUNCATE,
                         "world %.5f/%s %.2f/%s lod %.5f/%s %.2f/%s, %s",
                         worldInverse.fValue, ProbeSource( worldInverse ),
                         worldHalf.fValue, ProbeSource( worldHalf ),
                         lodInverse.fValue, ProbeSource( lodInverse ),
                         lodHalf.fValue, ProbeSource( lodHalf ),
                         pVerdict );
        }
        if ( pbRepointed != nullptr )
            *pbRepointed = worldInverse.bRepointed;
        return grid;
    }

    // Resolved on first use, as the adjuster may patch after load; final once repointed or the settle window closes.
    const SMapGrid &MapGrid()
    {
        static SMapGrid s_grid = kShippedMapGrid;
        static DWORD s_ulDeadline = 0;
        static DWORD s_ulNextProbe = 0;
        static bool s_bResolved = false;
        // Held so the announce below can be retried after the resolve has run, which happens once.
        static char s_szResolvedNote[LATCHED_NOTE_TEXT_LENGTH]{};
        static bool s_bAnnounced = false;
        if ( !s_bResolved )
        {
            const DWORD ulNow = GetTickCount( );
            if ( s_ulDeadline == 0 )
                s_ulDeadline = ulNow + kMapGridResolveMilliseconds;
            // Throttled; the deadline is tested after the probe, so one landing past it still resolves then.
            if ( s_ulNextProbe == 0 || static_cast<int>( ulNow - s_ulNextProbe ) >= 0 )
            {
                s_ulNextProbe = ulNow + kMapGridReprobeMilliseconds;
                char szNote[LATCHED_NOTE_TEXT_LENGTH];
                bool bRepointed = false;
                const SMapGrid candidate = ResolveMapGrid( szNote, sizeof( szNote ), &bRepointed );
                if ( bRepointed || static_cast<int>( ulNow - s_ulDeadline ) >= 0 )
                {
                    s_grid = candidate;
                    _snprintf_s( s_szResolvedNote, sizeof( s_szResolvedNote ), _TRUNCATE, "%s", szNote );
                    s_bResolved = true;
                    s_bAnnounced = LatchPatchNote( ELatchedNoteSlot::MapGrid, "Map grid", s_szResolvedNote );
                }
            }
        }
        // Retried: the resolve above never runs again, so a refused latch would lose the only line naming the grid.
        if ( s_bResolved && !s_bAnnounced )
            s_bAnnounced = LatchPatchNote( ELatchedNoteSlot::MapGrid, "Map grid", s_szResolvedNote );
        return s_grid;
    }

    inline float WorldSectorSize() { return 1.0f / MapGrid().fWorldSectorSizeInverse; }
    inline float LodSectorSize() { return 1.0f / MapGrid().fLodSectorSizeInverse; }

    // GetSector clamps and GetRepeatSector wraps modulo its own grid, so a wider count is no memory safety bound.
    inline int WorldSectorCount() { return static_cast<int>( MapGrid().fWorldSectorHalfCount * 2.0f ); }
    inline int LodSectorCount()
    {
        const int nLiveCount = static_cast<int>( MapGrid().fLodSectorHalfCount * 2.0f );
        if ( nLiveCount <= kLodSectorGridSize )
            return nLiveCount;
        // Every index in the camera window lands past the last row, so the gather scans nothing with no other trace.
        static bool s_bCapReported = false;
        if ( !s_bCapReported )
            s_bCapReported = LatchPatchNote( ELatchedNoteSlot::MapGrid, "LOD sector grid",
                                             "live LOD sector grid is wider than the engine LOD pointer table, so the "
                                             "shadow caster gather scans no sector" );
        return kLodSectorGridSize;
    }

    inline float WorldSectorToMapCoord( int iSector )
    {
        const float fSize = WorldSectorSize();
        return ( iSector - MapGrid().fWorldSectorHalfCount ) * fSize + fSize * 0.5f;
    }
    inline float LodSectorToMapCoord( int iSector )
    {
        const float fSize = LodSectorSize();
        return ( iSector - MapGrid().fLodSectorHalfCount ) * fSize + fSize * 0.5f;
    }

    inline float MapCoordToWorldSector( float fCoord )
    {
        return fCoord * MapGrid().fWorldSectorSizeInverse + MapGrid().fWorldSectorHalfCount;
    }
    inline float MapCoordToLodSector( float fCoord )
    {
        return fCoord * MapGrid().fLodSectorSizeInverse + MapGrid().fLodSectorHalfCount;
    }
}

// The game's low lod scale: ramp from camera height 80 to 250, ceiling 2.2. Area code 0 is the normal world.
constexpr float kLowLodCameraHeightThreshold = 80.0f;
constexpr float kLowLodCameraCeiling = 250.0f;
constexpr float kLowLodDistScaleCeiling = 2.2f;
constexpr int kAreaCodeNormalWorld = 0;

// These live in Renderer.h, which cannot see the cascade bound, so the two are pinned together
// here: a mismatch indexes past the arrays once the cascade count reaches the bound.
static_assert( ARRAYSIZE( CRendererRH::ms_aShadowCasterBoundingPlanes ) == kMaxShadowCascades,
               "cascade plane array must match the cascade bound" );
static_assert( ARRAYSIZE( CRendererRH::ms_aVisibleShadowCasters ) == kMaxShadowCascades,
               "per-cascade caster list array must match the cascade bound" );
bool		&CRendererRH::ms_bRenderTunnels = *(bool*)0xB745C0;
bool		&CRendererRH::ms_bRenderOutsideTunnels = *(bool*)0xB745C1;
bool&		CRendererRH::ms_bInTheSky = *(bool*)0xB76851;
UINT&		CRendererRH::ms_nNoOfVisibleEntities = *(UINT*)0xB76844;
UINT&		CRendererRH::ms_nNoOfVisibleLods = *(UINT*)0xB76840;
UINT&		CRendererRH::ms_nNoOfInVisibleEntities = *(UINT*)0xB7683C;
unsigned char&	CRendererRH::m_loadingPriority = *(unsigned char*)0xB76850;
CEntity*	CRendererRH::m_pFirstPersonVehicle = (CEntity*)0xB745D4;
RwPlane CRendererRH::ms_aShadowCasterBoundingPlanes[4][5] = { {}, {}, {}, {} };

sLodListEntry*&	CRendererRH::ms_pLodRenderList = *(sLodListEntry**)0xB745D0;
sLodListEntry*&	CRendererRH::ms_pLodDontRenderList = *(sLodListEntry**)0xB745CC;

// The lists the game fills during its scan, at the addresses this build links against, and their shipped capacity.
CEntity** const kGameVisibleEntityPtrs = (CEntity**)0xB75898;
CEntity** const kGameVisibleLodPtrs = (CEntity**)0xB748F8;
constexpr SIZE_T kGameVisibleEntityCapacity = 1000;
constexpr SIZE_T kGameVisibleLodCapacity = 1000;

CEntity**	CRendererRH::ms_aVisibleEntityPtrs = kGameVisibleEntityPtrs;
CEntity**	CRendererRH::ms_aInVisibleEntityPtrs = (CEntity**)0xB745D8;

CEntity**	CRendererRH::ms_aVisibleLodPtrs = kGameVisibleLodPtrs;
//CBaseModelInfo**	CRenderer::ms_modelInfoPtrs = (CBaseModelInfo**)0xA9B0C8;
CVector&			CRendererRH::ms_vecCameraPosition = *(CVector*)0xB76870;
float&				CRendererRH::ms_fCameraHeading = *(float*)0xB7684C;
float&				CRendererRH::ms_lowLodDistScale = *(float*)0x8CD804;
float&				CRendererRH::ms_fFarClipPlane = *(float*)0xB76848;
bool CRendererRH::TOBJpass = false;
bool CRendererRH::FadingPass = false;
// Neither list is filled: both adds forward into the game, and no pass walks them. Restoring either would draw twice.
std::list<CEntity*> CRendererRH::ms_aVisibleEntities{};
std::list<CEntity*> CRendererRH::ms_aVisibleLods{};
std::vector<CEntity*> CRendererRH::ms_aVisibleShadowCasters[4] = { {}, {},{},{} };
std::vector<CEntity*> CRendererRH::ms_aActiveShadowCasters{};
std::vector<CEntity*> CRendererRH::ms_aVisibleReflectionObjects{};

//9654B0     ; CStreaming::ms_disableStreaming
#define CStreaming__ms_disableStreaming (*(unsigned char *)0x9654B0)
//8E4CB8     ; CStreaming::ms_numModelsRequested
#define CStreaming__ms_numPriorityRequests (*(int *)0x8E4CB8)

// A model limit adjuster moves CStreaming::ms_aInfoForModel off 0x8E4CC0 into its own heap and repoints what indexed
// it, leaving this binding on unrelated memory. ms_pArrayBase follows that move, and lands after this module loads.
static constexpr DWORD kStreamingTableReprobeMilliseconds = 250;

CStreamingInfo *LiveStreamingInfoTable()
{
    // Only a confirmed live base is stored: caching the shipped address would settle the session before the move.
    static CStreamingInfo *pTable = nullptr;
    static DWORD ulNextProbe = 0;

    if ( pTable != nullptr )
        return pTable;

    // One probe per interval or the scan loop pays a VirtualQuery per entity. The unset tick is tested first because
    // while ulNextProbe is 0 the difference below is the raw tick, which reads negative past 2^31 ms and never probes.
    const DWORD ulNow = GetTickCount( );
    if ( ulNextProbe != 0 && static_cast<int>( ulNow - ulNextProbe ) < 0 )
        return CStreaming::ms_aInfoForModel;
    ulNextProbe = ulNow + kStreamingTableReprobeMilliseconds;

    // One element, deliberately: sizing to the shipped count would refuse a table an adjuster made smaller.
    CStreamingInfo *pLive = CStreamingInfo::ms_pArrayBase;
    if ( pLive != nullptr && IsReadableRangeAcrossRegions( pLive, sizeof( CStreamingInfo ) ) )
        pTable = pLive;

    // The shipped table answers every caller so none indexes a null, and a failed probe records nothing, so it reruns.
    return pTable != nullptr ? pTable : CStreaming::ms_aInfoForModel;
}

#define CStreaming__ms_aInfoForModel ( ::LiveStreamingInfoTable() )

#define CRenderer__SetupEntityVisibility(a1,a2) ((int (__cdecl *)(CEntity *, float *))0x554230)(a1,a2)
#define CRenderer__ProcessLodRenderLists() ((void (__cdecl *)())0x553770)() // CStreaming::RequestModel in ProcessLodRenderLists Loop 2
#define CRenderer__ResetLodRenderLists() ((void (__cdecl *)())0x5536F0)()
#define COcclusion__ProcessBeforeRendering() ((void (__cdecl *)())0x7201C0)()
#define CVehicle__SetupRender(veh) ((void(__thiscall *)(void*))0x6D64F0)(veh)
#define CVehicle__ResetAfterRender(veh) ((void(__thiscall *)(void*))0x6D0E20)(veh)
//733D90     ; bool __cdecl CVisibilityPlugins::InsertEntityIntoUnderwaterList(CEntity *entity, float dist)
// The sdk declares the sorted-list insert but not this one, so it is called by address like the rest above.
#define CVisibilityPlugins__InsertEntityIntoUnderwaterList(entity,dist) ((bool (__cdecl *)(CEntity *, float))0x733D90)(entity,dist)
//56E0D0     ; CVehicle *__cdecl FindPlayerVehicle(int playerNum, char includeRemote)
//#define FindPlayerVehicle(playerNum, includeRemote) ((CVehicle* (__cdecl *)(int, bool))0x56E0D0)(playerNum,includeRemote)

// Limit adjusters ("VisibleEntityPtrs = unlimited") move these lists and patch the address AddEntityToRenderList
// reads, so read it from there. It is an instruction displacement, not a symbol, so different bytes mean garbage.
enum : unsigned
{
    VISIBLE_ARRAY_EMPTY        = 1u << 0,
    VISIBLE_ARRAY_MISALIGNED   = 1u << 1,
    VISIBLE_ARRAY_COUNT_WRAPS  = 1u << 2,
    VISIBLE_ARRAY_NOT_READABLE = 1u << 3,
    VISIBLE_ARRAY_TOO_SMALL    = 1u << 4,
    VISIBLE_ARRAY_HEAD_JUNK    = 1u << 5,
    VISIBLE_ARRAY_BASE_MOVED   = 1u << 6
};

// Capacity of a list this code did not allocate: unknown, so the run being walked is the only extent to check.
constexpr SIZE_T kAdoptedListCapacity = static_cast<SIZE_T>( -1 );

// PC_Scratch[24..0x2000], 8 bytes each: 1021 LOD entries before the dont-render list; the game insert doesnt bound itself.
constexpr SIZE_T kLodRenderListCapacity = ( 0xC900C8u - 0xC8E0E0u ) / sizeof( sLodListEntry );
static_assert( kLodRenderListCapacity == 1021, "the LOD render list ends where the don't-render list begins" );

// Bare subscript with no range check: null means not loaded; the index is unsigned, and no cap fits adjuster models.
static CBaseModelInfo *SafeModelInfo( unsigned short modelID )
{
    return CModelInfo::GetModelInfo( modelID );
}

static SIZE_T VisibleEntityCapacity( CEntity **pArray )
{
    return pArray == kGameVisibleEntityPtrs ? kGameVisibleEntityCapacity : kAdoptedListCapacity;
}

static SIZE_T VisibleLodCapacity( CEntity **pArray )
{
    return pArray == kGameVisibleLodPtrs ? kGameVisibleLodCapacity : kAdoptedListCapacity;
}

static bool HasVisibleArrayCapacity( CEntity *entity )
{
    if ( entity == nullptr )
        return false;
    // Same array AddEntityToRenderList picks: lod when there are lod children and it isnt underwater.
    const bool bLod = entity->m_nNumLodChildren != 0u && !entity->m_bUnderwater;
    CEntity **pArray = bLod ? CRendererRH::ms_aVisibleLodPtrs : CRendererRH::ms_aVisibleEntityPtrs;
    const SIZE_T nCapacity = bLod ? VisibleLodCapacity( pArray ) : VisibleEntityCapacity( pArray );
    if ( nCapacity == kAdoptedListCapacity )
        return true;
    return ( bLod ? CRendererRH::ms_nNoOfVisibleLods : CRendererRH::ms_nNoOfVisibleEntities ) < nCapacity;
}

static bool IsVisibleListAtCapacity()
{
    CEntity **pEntityPtrs = CRendererRH::ms_aVisibleEntityPtrs;
    CEntity **pLodPtrs = CRendererRH::ms_aVisibleLodPtrs;
    const SIZE_T nEntityCapacity = VisibleEntityCapacity( pEntityPtrs );
    const SIZE_T nLodCapacity = VisibleLodCapacity( pLodPtrs );
    const bool bEntityFull = nEntityCapacity != kAdoptedListCapacity &&
                             CRendererRH::ms_nNoOfVisibleEntities >= nEntityCapacity;
    const bool bLodFull = nLodCapacity != kAdoptedListCapacity &&
                         CRendererRH::ms_nNoOfVisibleLods >= nLodCapacity;
    const bool bLodScratchFull =
        CRendererRH::ms_pLodRenderList >= CRendererRH::GetLodRenderListBase() + kLodRenderListCapacity;
    return bEntityFull || bLodFull || bLodScratchFull;
}

static void ReportVisibleListFull()
{
    // s_bReported stays false while the slot still holds a note, so the report is retried on a later frame.
    static bool s_bReported = false;
    if ( s_bReported )
        return;
    char note[LATCHED_NOTE_TEXT_LENGTH];
    _snprintf_s( note, sizeof( note ), _TRUNCATE,
                 "one of the visible render lists is at capacity (entities %u, LODs %u, LOD scratch at %p), so this "
                 "frame refuses the append rather than writing past the array; the shipped entity and LOD arrays hold "
                 "1000 each, the LOD scratch holds 1021, and an adopted array's capacity is unknown",
                 static_cast<unsigned>( CRendererRH::ms_nNoOfVisibleEntities ),
                 static_cast<unsigned>( CRendererRH::ms_nNoOfVisibleLods ),
                 static_cast<const void *>( CRendererRH::ms_pLodRenderList ) );
    s_bReported = LatchPatchNote( ELatchedNoteSlot::VisibleCapacity, "Visible capacity", note );
}

static void ReportModelInfoMissing( CEntity *entity )
{
    static bool s_bReported = false;
    if ( s_bReported || g_pDebug == nullptr )
        return;
    s_bReported = true;
    char report[256];
    _snprintf_s( report, sizeof( report ), _TRUNCATE,
                 "Render list: an entity names model index %u, which has no model-info slot this build can read, so the "
                 "entity was skipped rather than dereferenced",
                 entity != nullptr ? static_cast<unsigned>( entity->m_nModelIndex ) : 0u );
    g_pDebug->printError( report );
}

// Entries each pass may walk this frame. Zero means draw nothing rather than walk a base that cant hold the count.
static SIZE_T g_nVisibleEntityWalk = 0;
static SIZE_T g_nVisibleLodWalk = 0;

// Zero when the array is usable for the run the passes walk, else the reason it isnt; nCapacity is what the base holds.
static unsigned ClassifyVisibleEntityArray( CEntity** pArray, SIZE_T elementCount, SIZE_T nCapacity )
{
    // The scan that precedes this call fills both counts, so this is the extent the passes are about to walk.
    const SIZE_T elementsToCheck = elementCount != 0 ? elementCount : 1;
    if ( pArray == nullptr )
        return VISIBLE_ARRAY_EMPTY;
    if ( ( reinterpret_cast<UINT_PTR>( pArray ) & ( sizeof( CEntity * ) - 1 ) ) != 0 )
        return VISIBLE_ARRAY_MISALIGNED;
    // Capped before the multiply: a count whose byte span wraps would pass a check over a handful of bytes.
    if ( elementsToCheck > ( static_cast<SIZE_T>( -1 ) / sizeof( CEntity * ) ) )
        return VISIBLE_ARRAY_COUNT_WRAPS;
    // From the capacity, not the range test below: an overrun reads the globals behind the array back as pointers.
    if ( elementCount > nCapacity )
        return VISIBLE_ARRAY_TOO_SMALL;
    // The linked list is that list by identity, so a run crossing a region is still it. Any other base is a candidate
    // only: one region ties its slots to one allocation, else a recycled one hands the passes another owner's pointers.
    const bool bKnownBase = nCapacity != kAdoptedListCapacity;
    if ( bKnownBase ? !IsReadableRangeAcrossRegions( pArray, elementsToCheck * sizeof( CEntity * ) )
                    : !IsReadableRange( pArray, elementsToCheck * sizeof( CEntity * ) ) )
        return VISIBLE_ARRAY_NOT_READABLE;
    // First entry only. A recycled block passes every region test above while holding its next owner's data.
    if ( elementCount != 0 )
    {
        CEntity *pHead = pArray[0];
        if ( pHead != nullptr && ( ( reinterpret_cast<UINT_PTR>( pHead ) & ( sizeof( void * ) - 1 ) ) != 0 ||
                                   !IsReadableRange( pHead, sizeof( void * ) ) ) )
            return VISIBLE_ARRAY_HEAD_JUNK;
    }
    return 0;
}

// Notes a refusal once per reason, marking it reported only once the slot took the note, so a refused one retries.
static bool ReportVisibleArrayRefusal( const char *pName, unsigned refusal, unsigned &ulReported, CEntity** pArray,
                                      SIZE_T nWalk )
{
    if ( refusal == 0 || ( ulReported & refusal ) != 0 )
        return false;
    const char *pBecause = "the value read from this site is not usable";
    if ( refusal == VISIBLE_ARRAY_EMPTY )
        pBecause = "the displacement it is read from holds no address";
    else if ( refusal == VISIBLE_ARRAY_MISALIGNED )
        pBecause = "it is not aligned for a pointer, so it cannot be the address that instruction encoded";
    else if ( refusal == VISIBLE_ARRAY_COUNT_WRAPS )
        pBecause = "the element count is long enough that its byte span wraps before it can be checked";
    else if ( refusal == VISIBLE_ARRAY_NOT_READABLE )
        pBecause = "part of its run is not committed readable memory, or its slots are not all in one allocation";
    else if ( refusal == VISIBLE_ARRAY_TOO_SMALL )
        pBecause = "the count is past the entries this address was built to hold";
    else if ( refusal == VISIBLE_ARRAY_HEAD_JUNK )
        pBecause = "its first entry is not a pointer to readable memory, so it does not hold the entities it is being "
                   "read as holding";
    else if ( refusal == VISIBLE_ARRAY_BASE_MOVED )
        pBecause = "the base this frame reads is not the base an earlier frame adopted, so the adopted one is not the "
                   "list the game is filling this frame";
    // States the walk, since a count past capacity is walked to capacity rather than past it.
    char szNote[384];
    _snprintf_s( szNote, sizeof( szNote ), _TRUNCATE,
                 "read as %p is refused this frame, because %s, and this frame walks %llu entries of the list it keeps; "
                 "reported once per reason, not every frame",
                 static_cast<const void *>( pArray ), pBecause, static_cast<unsigned long long>( nWalk ) );
    if ( !LatchPatchNote( ELatchedNoteSlot::ArrayRefusal, pName, szNote ) )
        return false;
    ulReported |= refusal;
    return true;
}

// Only these 2 leave the base in doubt; the rest say it isnt the list, so a prefix walk would hand passes bad entries.
static bool PrefixWalkEligible( unsigned ulRefusal )
{
    return ulRefusal == VISIBLE_ARRAY_NOT_READABLE || ulRefusal == VISIBLE_ARRAY_TOO_SMALL;
}

// How many leading entries are readable: a refused list costs the entries it cant hold rather than the whole frame.
static SIZE_T ReadableEntryPrefix( CEntity** pArray, SIZE_T elementCount, SIZE_T nCapacity )
{
    if ( pArray == nullptr || elementCount == 0 )
        return 0;
    SIZE_T nLimit = elementCount;
    if ( nCapacity != kAdoptedListCapacity && nLimit > nCapacity )
        nLimit = nCapacity;
    // The same distinction the classifier draws: a known base is the list by identity, an adopted one only within a region.
    if ( nCapacity != kAdoptedListCapacity )
    {
        SIZE_T nReadable = 0;
        while ( nReadable < nLimit && IsReadableRangeAcrossRegions( pArray + nReadable, sizeof( CEntity * ) ) )
            ++nReadable;
        return nReadable;
    }
    // Cut at the end of the first slot's region: a 4 byte slot never straddles one, so a per-slot test steps past it.
    MEMORY_BASIC_INFORMATION headRegion{};
    if ( !IsSingleCommittedRegion( pArray, sizeof( CEntity * ), headRegion ) )
        return 0;
    const SIZE_T nSlotsToRegionEnd =
        ( reinterpret_cast<UINT_PTR>( headRegion.BaseAddress ) + headRegion.RegionSize -
          reinterpret_cast<UINT_PTR>( pArray ) ) / sizeof( CEntity * );
    if ( nLimit > nSlotsToRegionEnd )
        nLimit = nSlotsToRegionEnd;
    SIZE_T nReadable = 0;
    while ( nReadable < nLimit && IsReadableRange( pArray + nReadable, sizeof( CEntity * ) ) )
        ++nReadable;
    return nReadable;
}

void CRendererRH::UpdateVisibleListPointers()
{
    static unsigned ulEntityListRefusals = 0;
    static unsigned ulLodListRefusals = 0;
    CEntity** pEntityPtrs = *reinterpret_cast<CEntity***>( 0x553529 ); // mov [eax*4+ms_aVisibleEntityPtrs], esi
    CEntity** pLodPtrs = *reinterpret_cast<CEntity***>( 0x5534F5 );    // mov [eax*4+ms_aVisibleLodPtrs], esi
    const SIZE_T nEntityCapacity =
        pEntityPtrs == kGameVisibleEntityPtrs ? kGameVisibleEntityCapacity : kAdoptedListCapacity;
    const SIZE_T nLodCapacity = pLodPtrs == kGameVisibleLodPtrs ? kGameVisibleLodCapacity : kAdoptedListCapacity;
    const unsigned ulEntityRefusal = ClassifyVisibleEntityArray( pEntityPtrs, ms_nNoOfVisibleEntities, nEntityCapacity );
    const unsigned ulLodRefusal = ClassifyVisibleEntityArray( pLodPtrs, ms_nNoOfVisibleLods, nLodCapacity );
    // A refusal keeps the earlier frame's base, which was checked against that frame's count, so the base actually
    // walked is classified again below. A count past what the base holds walks to what it does hold, else zero.
    unsigned ulEntityKeptRefusal = 0;
    unsigned ulLodKeptRefusal = 0;
    if ( ulEntityRefusal == 0 )
    {
        ms_aVisibleEntityPtrs = pEntityPtrs;
        g_nVisibleEntityWalk = ms_nNoOfVisibleEntities;
    }
    else if ( pEntityPtrs == ms_aVisibleEntityPtrs )
    {
        // Only when this frame's read still returns the adopted base, so the scan just filled it and its count applies.
        const SIZE_T nKeptCapacity =
            ms_aVisibleEntityPtrs == kGameVisibleEntityPtrs ? kGameVisibleEntityCapacity : kAdoptedListCapacity;
        ulEntityKeptRefusal =
            ClassifyVisibleEntityArray( ms_aVisibleEntityPtrs, ms_nNoOfVisibleEntities, nKeptCapacity );
        if ( ulEntityKeptRefusal == 0 )
            g_nVisibleEntityWalk = ms_nNoOfVisibleEntities;
        else if ( ulEntityKeptRefusal == VISIBLE_ARRAY_TOO_SMALL &&
                  IsReadableRangeAcrossRegions( ms_aVisibleEntityPtrs, nKeptCapacity * sizeof( CEntity * ) ) )
            g_nVisibleEntityWalk = nKeptCapacity;
        else if ( PrefixWalkEligible( ulEntityKeptRefusal ) )
            g_nVisibleEntityWalk = ReadableEntryPrefix( ms_aVisibleEntityPtrs, ms_nNoOfVisibleEntities, nKeptCapacity );
        else
            g_nVisibleEntityWalk = 0;
    }
    else
    {
        // Recorded so a walk of zero is never silent about why it is zero.
        ulEntityKeptRefusal = VISIBLE_ARRAY_BASE_MOVED;
        g_nVisibleEntityWalk = 0;
    }
    if ( ulLodRefusal == 0 )
    {
        ms_aVisibleLodPtrs = pLodPtrs;
        g_nVisibleLodWalk = ms_nNoOfVisibleLods;
    }
    else if ( pLodPtrs == ms_aVisibleLodPtrs )
    {
        const SIZE_T nLodKeptCapacity =
            ms_aVisibleLodPtrs == kGameVisibleLodPtrs ? kGameVisibleLodCapacity : kAdoptedListCapacity;
        ulLodKeptRefusal = ClassifyVisibleEntityArray( ms_aVisibleLodPtrs, ms_nNoOfVisibleLods, nLodKeptCapacity );
        if ( ulLodKeptRefusal == 0 )
            g_nVisibleLodWalk = ms_nNoOfVisibleLods;
        else if ( ulLodKeptRefusal == VISIBLE_ARRAY_TOO_SMALL &&
                  IsReadableRangeAcrossRegions( ms_aVisibleLodPtrs, nLodKeptCapacity * sizeof( CEntity * ) ) )
            g_nVisibleLodWalk = nLodKeptCapacity;
        else if ( PrefixWalkEligible( ulLodKeptRefusal ) )
            g_nVisibleLodWalk = ReadableEntryPrefix( ms_aVisibleLodPtrs, ms_nNoOfVisibleLods, nLodKeptCapacity );
        else
            g_nVisibleLodWalk = 0;
    }
    else
    {
        // Recorded so a walk of zero is never silent about why it is zero.
        ulLodKeptRefusal = VISIBLE_ARRAY_BASE_MOVED;
        g_nVisibleLodWalk = 0;
    }
    // Note once per frame: the first unreported condition takes it, the rest wait, so the moved and kept bases are offered last.
    (void)ReportVisibleArrayRefusal( "Visible entity list", ulEntityRefusal, ulEntityListRefusals, pEntityPtrs,
                                     g_nVisibleEntityWalk );
    (void)ReportVisibleArrayRefusal( "Visible lod list", ulLodRefusal, ulLodListRefusals, pLodPtrs,
                                     g_nVisibleLodWalk );
    if ( ulEntityKeptRefusal != 0 )
        (void)ReportVisibleArrayRefusal( "Visible entity list", ulEntityKeptRefusal, ulEntityListRefusals,
                                         ms_aVisibleEntityPtrs, g_nVisibleEntityWalk );
    if ( ulLodKeptRefusal != 0 )
        (void)ReportVisibleArrayRefusal( "Visible lod list", ulLodKeptRefusal, ulLodListRefusals, ms_aVisibleLodPtrs,
                                         g_nVisibleLodWalk );
}

void CRendererRH::RenderRoads()
{
    // The game splits visible entities across two complementary passes, so each is drawn once between them. Of the
    // game's state writes only culling is reproduced: fog is a no-op here and vertex alpha is a G-buffer concern.
    g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, rwCULLMODECULLBACK );
    for ( size_t i = 0; i < g_nVisibleEntityWalk; ++i )
    {
        CEntity *entity = ms_aVisibleEntityPtrs[i];
        if ( entity == nullptr || entity->m_nType != eEntityType::ENTITY_TYPE_BUILDING )
            continue;
        // Through the model table, skipping an unloaded model rather than asking IsRoad through a null entry.
        CBaseModelInfo *modelInfo = SafeModelInfo( entity->m_nModelIndex );
        if ( modelInfo == nullptr || !modelInfo->IsRoad() )
            continue;
        RenderOneRoad( entity );
    }
}

void CRendererRH::RenderCubemapEntities()
{
    // The reference set below displaces whatever the previous pass left, and nothing restores it until DefinedState
    // runs after the G-buffer pass. Captured and put back per face, since this is the per face callback.
    const UINT uiSavedAlphaTestRef = g_pStateMgr->GetAlphaTestRef();
    // The ref goes in before the enable, since the enable writes the remembered alpha-test type back; either change marks the buffer.
    g_pStateMgr->SetAlphaTestRef( 0.8f );
    g_pStateMgr->SetAlphaTestEnable( true );
    for ( auto entity : ms_aVisibleReflectionObjects )
        RenderReflectionEntity( entity );
    // GetAlphaTestRef reports the 0 to 255 value the shader tests, so it goes back in the same units.
    g_pStateMgr->SetAlphaTestRef( static_cast<float>( uiSavedAlphaTestRef ) / 255.0f );
}

void CRendererRH::RenderEverythingBarRoads()
{
    // Everything RenderRoads did not take, which is what the game's pass of this name draws.
    g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, rwCULLMODECULLBACK );
    // The game pins the alpha test ref to 140 of 255 outside an interior. DefinedState ends it after the G-buffer pass.
    if ( CGame::currArea == 0 )
        g_pRwCustomEngine->RenderStateSet( rwRENDERSTATEALPHATESTFUNCTIONREF, 140u );
    for ( size_t i = 0; i < g_nVisibleEntityWalk; ++i )
    {
        CEntity *entity = ms_aVisibleEntityPtrs[i];
        if ( entity == nullptr )
            continue;
        CBaseModelInfo *modelInfo = SafeModelInfo( entity->m_nModelIndex );
        // The game's draw reads the slot with no null test, so refuse before inserting.
        if ( modelInfo == nullptr )
        {
            ReportModelInfoMissing( entity );
            continue;
        }
        if ( entity->m_nType == eEntityType::ENTITY_TYPE_BUILDING && modelInfo != nullptr && modelInfo->IsRoad() )
            continue;
        bool bInserted = false;
        const bool isVehicle = entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE;
        // Vehicles and partially faded peds go into one of the game's alpha lists, drawn later in this callback. The
        // game draws a faded ped inline; here it is inserted, since vertex alpha is off in the deferred pass.
        if ( isVehicle )
        {
            // Physics water contact sends a vehicle to the underwater list even when its own flag is clear, as the game does.
            const bool bBoat = modelInfo != nullptr && CModelInfo::IsBoatModel( entity->m_nModelIndex );
            bool bInsertIntoSortedList = !bBoat && !( (CVehicle *)entity )->m_nPhysicalFlags.bTouchingWater;
            // A boat goes to the sorted list only while mid fade; camera modes are not reproduced, no clump keeps underwater.
            if ( bBoat && entity->m_pRwObject != nullptr )
                bInsertIntoSortedList =
                    CVisibilityPlugins::GetClumpAlpha( reinterpret_cast<RpClump*>( entity->m_pRwObject ) ) != 255;
            const float fMagnitude = DistanceBetweenPoints( entity->GetPosition(), ms_vecCameraPosition );
            bInserted = bInsertIntoSortedList
                ? CVisibilityPlugins::InsertEntityIntoSortedList( entity, fMagnitude )
                : CVisibilityPlugins__InsertEntityIntoUnderwaterList( entity, fMagnitude );
        }
        // A driving ped belongs to its vehicle, which draws it, so it is not inserted: the list draws through the
        // game's own RenderOneNonRoad, which skips one, so inserting it here would drop the ped rather than draw it.
        else if ( entity->m_nType == eEntityType::ENTITY_TYPE_PED && entity->m_pRwObject != nullptr &&
                  ( (CPed *)entity )->m_nPedState != PEDSTATE_DRIVING &&
                  CVisibilityPlugins::GetClumpAlpha( reinterpret_cast<RpClump*>( entity->m_pRwObject ) ) != 255 )
        {
            // InsertEntityIntoSortedList picks by the entity's own underwater flag, so a ped under water needs no choice here.
            const float fMagnitude = DistanceBetweenPoints( entity->GetPosition(), ms_vecCameraPosition );
            bInserted = CVisibilityPlugins::InsertEntityIntoSortedList( entity, fMagnitude );
        }
        if ( !bInserted )
            RenderOneNonRoad( entity );
    }
    // Last, as the game draws them, so an LOD covers the scene it stands in for.
    // The game lowers camera zShift by 100 across its LOD loop, and only a camera begin reads that field, so
    // reproducing it needs a second begin inside this pass. That begin re-binds the game framebuffer over the deferred
    // targets, and this frame's projection is built and uploaded before the pass starts, so LODs draw without it.
    // The view-space offset becomes a rasterizer depth bias: the same fragments pushed back, targets and
    // projection untouched. It must be constant, since a slope scaled term is multiplied by a depth slope an LOD
    // shares with the geometry under it and cancels. 1 unit is 2^(exponent-23) of the depth value, hence thousands.
    constexpr int kLodDepthBias = 4096;
    const int   nSavedDepthBias = g_pStateMgr->GetDepthBias();
    const float fSavedSlopeBias = g_pStateMgr->GetSlopeScaledDepthBias();
    // Restores on every way out of this scope, so a bail-out added to the walk below cannot leave the bias
    // applied to the passes that follow.
    struct RasterBiasRestore
    {
        int   nBias;
        float fSlopeBias;
        RasterBiasRestore( int nSaved, float fSavedSlope ) : nBias( nSaved ), fSlopeBias( fSavedSlope ) {}
        ~RasterBiasRestore() { g_pStateMgr->SetDepthBias( nBias, fSlopeBias ); }
    } biasRestore( nSavedDepthBias, fSavedSlopeBias );
    g_pStateMgr->SetDepthBias( nSavedDepthBias + ( g_pStateMgr->IsReversedZ() ? -kLodDepthBias : kLodDepthBias ),
                              fSavedSlopeBias );
    for ( size_t i = 0; i < g_nVisibleLodWalk; ++i )
    {
        CEntity *entity = ms_aVisibleLodPtrs[i];
        if ( entity != nullptr )
            RenderOneNonRoad( entity );
    }
}

void CRendererRH::RenderTOBJs()
{
    // Time models through 0x553230. Nothing calls this pass; the guards match the passes above against streaming.
    const bool bPrevTOBJpass = TOBJpass;
    TOBJpass = true;
    for ( size_t i = 0; i < g_nVisibleEntityWalk; ++i )
    {
        CEntity *entity = ms_aVisibleEntityPtrs[i];
        if ( entity == nullptr )
            continue;
        CBaseModelInfo *modelInfo = SafeModelInfo( entity->m_nModelIndex );
        if ( modelInfo != nullptr && modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME )
            ( ( void( __cdecl * )( CEntity * ) )0x553230 )( entity );
    }
    for ( size_t i = 0; i < g_nVisibleLodWalk; ++i )
    {
        CEntity *entity = ms_aVisibleLodPtrs[i];
        if ( entity == nullptr )
            continue;
        CBaseModelInfo *modelInfo = SafeModelInfo( entity->m_nModelIndex );
        if ( modelInfo != nullptr && modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME )
            ( ( void( __cdecl * )( CEntity * ) )0x553230 )( entity );
    }
    TOBJpass = bPrevTOBJpass;
}

void CRendererRH::RenderShadowCascade( int i )
{
    for ( auto shadowEntity : ms_aVisibleShadowCasters[gShadowSettings.GetToggleField( "CullPerCascade" ) ? i : 0] )
        RenderShadowCasterEntity( shadowEntity );//shadowEntity->Render();

}

void CRendererRH::ConstructShadowList()
{
    // Empty, and nothing calls it: casters are added while the world is scanned.
}


void CRendererRH::ConstructRenderList()
{
    // auto cullzoneattribs=CCullZones::FindTunnelAttributesForCoors(cameraPos);
    ms_bRenderTunnels = true;
    ms_bRenderOutsideTunnels = true;
    ms_bInTheSky = false;
    // Game order: 1.0, ramp above the height threshold, then the timecycle multiply. Visibility reads it back here.
    ms_lowLodDistScale = 1.0f;

    CPlayerPed* player = FindPlayerPed();
    const CVector camPos = TheCamera.GetPosition();
    if ( player != nullptr && player->m_nAreaCode == kAreaCodeNormalWorld )
    {
        const float playerZCoord = player->GetPosition().z;
        const float groundHeightA = TheCamera.CalculateGroundHeight( 0 );
        const float groundHeightB = TheCamera.CalculateGroundHeight( 2 );
        if ( playerZCoord - groundHeightA > 50.0f )
        {
            if ( FindPlayerVehicle( -1, 0 ) && playerZCoord - groundHeightB > 10.0f )
                ms_bInTheSky = true;
        }
        if ( camPos.z > kLowLodCameraHeightThreshold )
        {
            // Fraction of the way from threshold to ceiling, so clamping to 1.0 caps the scale at the ceiling.
            const float fRamp = ( camPos.z - kLowLodCameraHeightThreshold ) /
                                ( kLowLodCameraCeiling - kLowLodCameraHeightThreshold );
            ms_lowLodDistScale = std::clamp( fRamp, 0.0f, 1.0f ) * ( kLowLodDistScaleCeiling - 1.0f ) + 1.0f;
        }
    }
    // Applies inside and outside interiors, which is the game's order.
    ms_lowLodDistScale *= CTimeCycle::m_CurrentColours.m_fLodDistMult;
    // After the scale is final, as the game does: occlusion must see the scale the rest of the frame will use.
    COcclusion__ProcessBeforeRendering();
    // From the same camPos the scale used, so the two cannot disagree within a frame.
    ms_vecCameraPosition = camPos;
    ms_fCameraHeading = TheCamera.GetHeading();
    ms_fFarClipPlane = TheCamera.m_pRwCamera->farPlane;

    ms_nNoOfVisibleEntities = 0;
    ms_nNoOfVisibleLods = 0;
    ms_nNoOfInVisibleEntities = 0;

    ResetLodRenderLists();

    ScanWorld();
    ProcessLodRenderLists();
    // Every AddEntityToRenderList call happens in ScanWorld/ProcessLodRenderLists, so the lists can only move above.
    UpdateVisibleListPointers();

    CStreaming::StartRenderEntities();

    // One report per process: a walk that found entries with nothing on screen faults the draw, finding none faults the scan.
    static bool     s_bVisibleWalkReported = false;
    static unsigned s_ulVisibleWalkFrames = 0;
    constexpr unsigned kVisibleWalkSettleFrames = 120;
    constexpr unsigned kVisibleWalkSampleFrames = 600;
    if ( !s_bVisibleWalkReported )
    {
        ++s_ulVisibleWalkFrames;
        if ( s_ulVisibleWalkFrames >= kVisibleWalkSettleFrames &&
             ( g_nVisibleEntityWalk > 0 || s_ulVisibleWalkFrames >= kVisibleWalkSampleFrames ) )
        {
            char szWalkNote[LATCHED_NOTE_TEXT_LENGTH];
            _snprintf_s( szWalkNote, sizeof( szWalkNote ), _TRUNCATE,
                         "frame %u: world list holds %u entries and walks %u, lod list holds %u entries and walks %u,"
                         " camera %.2f %.2f %.2f",
                         s_ulVisibleWalkFrames, static_cast<unsigned>( ms_nNoOfVisibleEntities ),
                         static_cast<unsigned>( g_nVisibleEntityWalk ),
                         static_cast<unsigned>( ms_nNoOfVisibleLods ),
                         static_cast<unsigned>( g_nVisibleLodWalk ),
                         ms_vecCameraPosition.x, ms_vecCameraPosition.y, ms_vecCameraPosition.z );
            s_bVisibleWalkReported = LatchPatchNote( ELatchedNoteSlot::WorldWalk, "Visible list", szWalkNote );
        }
    }
}

void CRendererRH::RenderFadingInEntities()
{
    // Empty, and nothing calls it: the game draws fading entities in CVisibilityPlugins::RenderFadingEntities.
}

void CRendererRH::AddEntityToRenderList( CEntity * entity, float renderDistance )
{
    if ( entity == nullptr )
        return;
    if ( SafeModelInfo( entity->m_nModelIndex ) == nullptr )
    {
        ReportModelInfoMissing( entity );
        return;
    }
    // The game writes then asserts, and Release drops the assert, so the count is checked here.
    if ( !HasVisibleArrayCapacity( entity ) )
    {
        ReportVisibleListFull();
        return;
    }
    CRenderer__AddEntityToRenderList( entity, renderDistance );
}

void CRendererRH::AddEntityToReflectionList( CEntity * entity, float renderDistance )
{
    // Make lod everything >50 units away and cull everything >100 units away
    if ( ms_aVisibleReflectionObjects.size() > 500 )
        return;
    if ( renderDistance < 50 )
        ms_aVisibleReflectionObjects.push_back( entity );
    else if ( entity->m_pLod != nullptr&&renderDistance < 100 )
        ms_aVisibleReflectionObjects.push_back( entity->m_pLod );
}

static bool CanEntityCastShadow( CEntity *entity )
{
    if ( entity == nullptr || !entity->m_bIsVisible )
        return false;
    if ( entity->m_nAreaCode != CGame::currArea && entity->m_nAreaCode != 13 )
        return false;
    CBaseModelInfo *modelInfo = SafeModelInfo( entity->m_nModelIndex );
    if ( modelInfo == nullptr )
        return false;
    if ( modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME )
    {
        tTimeInfo *timeInfo = modelInfo->GetTimeInfo();
        if ( timeInfo != nullptr && !CClock::GetIsTimeInRange( timeInfo->m_nTimeOn, timeInfo->m_nTimeOff ) )
            return false;
    }
    if ( entity->m_pRwObject != nullptr )
        return true;
    if ( entity->m_nType != eEntityType::ENTITY_TYPE_BUILDING )
        return false;
    // modelInfo validated above
    return modelInfo != nullptr && modelInfo->m_pRwObject != nullptr;
}

char CRendererRH::AddEntityToShadowCasterList( CEntity * entity, float renderDistance, int shadowCascade )
{
    //if (ms_aVisibleShadowCasters[shadowCascade].size() > 1000)
    //	return true;
    // Off screen the game deletes a building's instance; a caster without one isn't drawn, so recreate it while the
    // model is loaded (buildings only: peds and vehicles manage their own).
    if ( !CanEntityCastShadow( entity ) )
        return false;
    if ( entity->m_pRwObject == nullptr )
    {
        // CreateRwObject goes through AddEntity, which can evict a live entity when the list is full.
        if ( CStreamingRH::IsStreamedObjectListFull() )
            return false;
        entity->CreateRwObject();
        if ( entity->m_pRwObject == nullptr )
            return false;
    }
    ms_aVisibleShadowCasters[shadowCascade].push_back( entity );
    return true;
}

char CRendererRH::AddToLodRenderList( CEntity * entity, float renderDistance )
{
    // Nothing executes this: both callers are dead bodies below. The game's AddToLodRenderList is the live one.
    //if (ms_aVisibleLods.size()<4000)
    //	ms_aVisibleLods.push_back(entity);

    return CRenderer__AddToLodRenderList( entity, renderDistance );
}

void CRendererRH::AddEntityToShadowCastersIfNeeded( CEntity * entity, bool checkBoundBox )
{
    // TODO: cleanup, improve performance, improve culling heuristics, perhaps add occlusion checks
    if ( !gShadowSettings.GetToggleField( "Enable" ) || CGame::currArea != 0 || CSAIdleHook::m_fShadowDNBalance >= 1.0f )
        return;
    if ( entity == nullptr || !entity->m_bIsVisible )
        return;
    int modelID = entity->m_nModelIndex;
    CVector pos = entity->GetPosition();
    float xDist = ms_vecCameraPosition.x - pos.x;
    float yDist = ms_vecCameraPosition.y - pos.y;
    float zDist = ms_vecCameraPosition.z - pos.z;
    float renderDistance = xDist * xDist + yDist * yDist + zDist * zDist;

    CBaseModelInfo* modelInfo = SafeModelInfo( modelID );
    auto shadowEntity = entity;
    // We add entity to render list only if it has bbox, because we need to cull entities that don't affect objects on screen
    if ( shadowEntity != nullptr && modelInfo != nullptr && modelInfo->m_pColModel != nullptr )
    {
        // Use lods if entity is not road and it's outside of lod rendering distance
        //if (renderDistance > lodStartDist && !modelInfo->bIsRoad&&shadowEntity->m_pLod!=nullptr)
        //	shadowEntity = shadowEntity->m_pLod;
        for ( int hop = 0; hop < 16 && shadowEntity->m_pLod != nullptr; ++hop )
        {
            CBaseModelInfo *curInfo = SafeModelInfo( shadowEntity->m_nModelIndex );
            if ( curInfo == nullptr || curInfo->m_nAlpha != 0 )
                break;
            shadowEntity = shadowEntity->m_pLod;
        }
        // multi-hop LOD walk above handles m_nAlpha == 0
        // resolved above
        CBaseModelInfo *shadowModelInfo = SafeModelInfo( shadowEntity->m_nModelIndex );
        if ( shadowModelInfo == nullptr )
            return;
        if ( !CanEntityCastShadow( shadowEntity ) )
            return;
        CEntity *bboxEntity = shadowModelInfo->m_pColModel != nullptr ? shadowEntity : entity;
        CBaseModelInfo *bboxModelInfo = shadowModelInfo->m_pColModel != nullptr ? shadowModelInfo : modelInfo;
        //if (shadowEntity->m_pRwObject == nullptr)
        //	shadowEntity->CreateRwObject();
        auto entityPos = bboxEntity->GetPosition().ToRwV3d();
        auto clump        = reinterpret_cast<RpClump*> (shadowModelInfo->m_pRwObject);
        auto entityRadius = bboxModelInfo->m_pColModel->m_boundSphere.m_fRadius;

        // World-space box around the entity's collision box, rotated with the entity: shifting the model-space box by
        // the position alone leaves a rotated object (a fence running along X instead of Y) outside its own box, so
        // it gets culled from cascades it should cast into.
        const CVector bmin = bboxModelInfo->m_pColModel->m_boundBox.m_vecMin;
        const CVector bmax = bboxModelInfo->m_pColModel->m_boundBox.m_vecMax;
        CVector axisX, axisY, axisZ;
        if ( bboxEntity->m_matrix != nullptr )
        {
            axisX = bboxEntity->m_matrix->right;
            axisY = bboxEntity->m_matrix->up;
            axisZ = bboxEntity->m_matrix->at;
        }
        else
        {
            const float heading = bboxEntity->m_placement.m_fHeading;
            axisX = CVector( cosf( heading ), sinf( heading ), 0.0f );
            axisY = CVector( -sinf( heading ), cosf( heading ), 0.0f );
            axisZ = CVector( 0.0f, 0.0f, 1.0f );
        }
        const CVector localCenter = ( bmin + bmax ) * 0.5f;
        const CVector halfSize = ( bmax - bmin ) * 0.5f;
        RW::V3d worldCenter = RW::V3d{ entityPos } +
            RW::V3d{ ( axisX * localCenter.x + axisY * localCenter.y + axisZ * localCenter.z ).ToRwV3d() };
        RW::V3d worldHalfSize{ fabsf( axisX.x ) * halfSize.x + fabsf( axisY.x ) * halfSize.y + fabsf( axisZ.x ) * halfSize.z,
                                     fabsf( axisX.y ) * halfSize.x + fabsf( axisY.y ) * halfSize.y + fabsf( axisZ.y ) * halfSize.z,
                                     fabsf( axisX.z ) * halfSize.x + fabsf( axisY.z ) * halfSize.y + fabsf( axisZ.z ) * halfSize.z };
        RW::BBox entityBBox = { worldCenter - worldHalfSize, worldCenter + worldHalfSize };
        //DebugRendering::AddToRenderList(new DebugBBox(entityBBox));


        // Add entity to shadow caster list if it exists, inside frustum bbox and bigger than minimum shadow caster size
        bool isInsideLightBBox = false;
        if ( !gShadowSettings.GetToggleField( "CullPerCascade" ) )
        {
            // Check if entity is inside any of existing light bounding volumes
            for ( auto i = 0; i < gShadowSettings.ShadowCascadeCount; i++ )
                isInsideLightBBox |= IsAABBInsideBoundingVolume( ms_aShadowCasterBoundingPlanes[i], 5, entityBBox );

            if ( isInsideLightBBox && AddEntityToShadowCasterList( shadowEntity, renderDistance, 0 ) )
                ms_aActiveShadowCasters.push_back( shadowEntity );
        }
        else
        {
            bool isActiveCaster = false;
            for ( auto i = 0; i < gShadowSettings.ShadowCascadeCount; i++ )
            {
                const bool cascadeUpdated = g_pDeferredRenderer->m_pShadowRenderer->IsCascadeUpdated( i );
                // Cascades kept from an earlier frame aren't re-rendered, but entities able to cast in them still hold
                // shadows there and must suppress their coarser big-building LODs.
                if ( !cascadeUpdated && ( isActiveCaster || !CanEntityCastShadow( shadowEntity ) ) )
                    continue;
                // Check if entity is inside light bounding volume 
                isInsideLightBBox = IsAABBInsideBoundingVolume( ms_aShadowCasterBoundingPlanes[i], 5, entityBBox );
                if ( !isInsideLightBBox )
                    continue;
                if ( cascadeUpdated && !AddEntityToShadowCasterList( shadowEntity, renderDistance, i ) )
                {
                    isActiveCaster = false;
                    break;
                }
                isActiveCaster = true;
            }
            if ( isActiveCaster )
                ms_aActiveShadowCasters.push_back( shadowEntity );
        }
    }
}

bool CRendererRH::IsAABBInsideBoundingVolume( RwPlane * boundingPlanes, int planeCount,
                                              const RW::BBox& b )
{

    // The box is outside when even its corner furthest along a plane's normal is behind that plane. Testing only the
    // min and max corners misses the other six, which matters for planes that aren't axis-aligned (the light frustum
    // turns with the sun): a box could be rejected while some of it is inside.
    const auto min = b.getMin();
    const auto max = b.getMax();
    for ( auto i = 0; i < planeCount; i++ )
    {
        const RwV3d normal = boundingPlanes[i].normal;
        const float x = normal.x >= 0 ? max.getX() : min.getX();
        const float y = normal.y >= 0 ? max.getY() : min.getY();
        const float z = normal.z >= 0 ? max.getZ() : min.getZ();
        if ( x * normal.x + y * normal.y + z * normal.z - boundingPlanes[i].distance < 0 )
            return false;
    }
    return true;
}

// The 3 bodies below are a record, not live code: delegates return first or the callers are dead, so edits there do nothing.
RendererVisibility CRendererRH::SetupEntityVisibility( CEntity * entity, float * renderDistance )
{
    return (RendererVisibility)CRenderer__SetupEntityVisibility( entity, renderDistance );
    // Unreachable: the line above delegates to the game, so this body never runs.

    int modelID = entity->m_nModelIndex;
    CBaseModelInfo* modelInfo = CModelInfo::ms_modelInfoPtrs[modelID];
    CBaseModelInfo* atomicModelInfo = modelInfo->AsAtomicModelInfoPtr();

    int a4 = 1;

    // Don't render vehicles inside tunnels
    if ( entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE &&
         IsCulledByTunnel( entity ) )
        return RendererVisibility::INVISIBLE;

    if ( !atomicModelInfo )
    {
        // if model is not clump and not weapon
        if ( modelInfo->GetModelType() != ModelInfoType::MODEL_INFO_CLUMP && modelInfo->GetModelType() != ModelInfoType::MODEL_INFO_WEAPON )
        {
            /*auto playerVeh = reinterpret_cast<CEntity*>(FindPlayerVehicle(-1, false));
            if (playerVeh == entity)
            {
                if (gbFirstPersonRunThisFrame)
                {
                    if (CReplay__Mode != 1)
                    {
                        v9 = TheCamera->Cams[TheCamera->ActiveCam].m_dwDirectionWasLooking;
                        if (FindPlayerVehicle(-1, 0)->Class != 9
                            || !(LOBYTE(FindPlayerVehicle(-1, 0)[1].__parent.m_vForce.x) & 0x80))
                        {
                            if (v9 == 3)
                                return 2;
                            v10 = a1->m_wModelIndex;
                            if (v10 == 432 || v10 == 437 || TheCamera->m_bInATunnelAndABigVehicle)
                                return 2;
                            if (v9)
                                goto LABEL_81;
                            v11 = *(LODWORD(entity[16].__parent.placement.pos.x) + 204);
                            if (BYTE1(v11) & 0x40)
                                return 2;
                            if (entity[25].m_pRWObject != 5 || v10 == 453 || v10 == 454 || v10 == 430 || v10 == 460)
                            {
                            LABEL_81:
                                CRenderer::m_pFirstPersonVehicle = entity;
                                return 2;
                            }
                        }
                    }
                }
            }*/
            // Don't render object if entity doesn't have rwObject or is invisible or vehicle inside interior?
            if ( !entity->m_pRwObject
                 || ( !entity->m_bIsVisible && (/*!CMirrors__TypeOfMirror || */entity->m_nModelIndex != 0 ) ) // is invisible and has model index
                 || ( !( entity->m_nAreaCode != CGame::currArea && entity->m_nAreaCode != 13 ) && ( entity->m_nType ) == eEntityType::ENTITY_TYPE_VEHICLE ) )
            {
                return RendererVisibility::INVISIBLE;
            }
            if ( !entity->GetIsOnScreen() || entity->IsEntityOccluded() )
                return RendererVisibility::OFFSCREEN;
            if ( !entity->m_bDistanceFade )// If entity is not distance fading, add it to render list.
                return RendererVisibility::VISIBLE;

            //entity->entity.m_Flags.m_dwFlags &= 0xFFFF7FFF;

            CVector pos = entity->GetPosition();
            float xDist = ms_vecCameraPosition.x - pos.x;
            float yDist = ms_vecCameraPosition.y - pos.y;
            float zDist = ms_vecCameraPosition.z - pos.z;

            CRendererRH::AddEntityToRenderList( entity, sqrt( xDist*xDist + yDist * yDist + zDist * zDist ) );
            return RendererVisibility::INVISIBLE;
        }
        goto LABEL_49;
    }

    // if it's time dependent model
    if ( modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME )
    {
        /*v17 = (v4->vmt->GetTimeInfo)(v4);
        v18 = *(v17 + 2);
        if (CClock__GetIsTimeInRange(*v17, *(v17 + 1)))
        {
            if (v18 != -1 && CModelInfo::ms_modelInfoPtrs[v18]->m_pRwObject)
                v4->m_Alpha = -1;
        }
        else
        {
            if (v18 == -1 || CModelInfo::ms_modelInfoPtrs[v18]->m_pRwObject)
            {
                (a1->__parent.__vmt.entity->DeleteRwObject)(a1);
                return 0;
            }
            a4 = 0;
        }*/
    LABEL_49:
        //if (entity->entity.m_nbInterior != CGame__currArea && entity->entity.m_nbInterior != 13)
        //	return 0;
        CEntity* lod = entity->m_pLod;

        CVector pos;
        // if lod exists use it's position to calculate distance
        if ( lod )
            pos = lod->GetPosition();
        else
            pos = entity->GetPosition();

        float xDist = ms_vecCameraPosition.x - pos.x;
        float yDist = ms_vecCameraPosition.y - pos.y;
        float zDist = ms_vecCameraPosition.z - pos.z;
        *renderDistance = sqrt( xDist*xDist + yDist * yDist + zDist * zDist );

        //if (*renderDistance <= 300.0)
        return SetupMapEntityVisibility( entity, modelInfo, *renderDistance, a4 );

        float dist = TheCamera.m_fLODDistMultiplier * modelInfo->m_fDrawDistance;
        if ( dist > 300.0 && dist + 20.0 > *renderDistance )
            *renderDistance += dist - 300.0f;
        return SetupMapEntityVisibility( entity, modelInfo, *renderDistance, a4 );
    }

    //if (!(entity->m_Flags.m_dwFlags & 0x80000))
    //	goto LABEL_49;
    //if (!entity->entity.m_pRWObject || entity->entity.m_Flags.m_dwFlags >= 0 && (entity->entity.m_wModelIndex))
    //	return 0;
    //if (!CEntity::GetIsOnScreen(a1) || CEntity::IsEntityOccluded(a1))
    //	return 2;
    //if (!(BYTE1(entity->entity.m_Flags.m_dwFlags) & 0x40))
    //	return RendererVisibility::VISIBLE;
    CVector pos = entity->GetPosition();
    float xDist = ms_vecCameraPosition.x - pos.x;
    float yDist = ms_vecCameraPosition.y - pos.y;
    float zDist = ms_vecCameraPosition.z - pos.z;
    *renderDistance = sqrt( xDist*xDist + yDist * yDist + zDist * zDist );
    AddEntityToRenderList( entity, *renderDistance );
    //CVisibilityPlugins::InsertEntityIntoSortedList(a1, v27);
    //entity->entity.m_Flags.m_dwFlags &= 0xFFFF7FFF;
    return RendererVisibility::INVISIBLE;
}

RendererVisibility CRendererRH::SetupBigBuildingVisibility( CEntity * entity, float * renderDistance )
{
    return (RendererVisibility)CRenderer__SetupBigBuildingVisibility( entity, renderDistance );
    // Unreachable: the delegate above returns first, so the big-building accounting below never runs.
    auto modelInfo = CModelInfo::ms_modelInfoPtrs[entity->m_nModelIndex];
    bool b = 1;
    if ( entity->m_nAreaCode != CGame::currArea && entity->m_nAreaCode != 13 )
        return RendererVisibility::INVISIBLE;
    if ( modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME )
    {
        auto timeInfo = modelInfo->GetTimeInfo();
        auto nextTimeID = timeInfo->m_wOtherTimeModel;
        if ( CClock::GetIsTimeInRange( timeInfo->m_nTimeOn, timeInfo->m_nTimeOff ) )
        {
            if ( nextTimeID != -1 && CModelInfo::ms_modelInfoPtrs[nextTimeID]->m_pRwObject )
                modelInfo->m_nAlpha = 0xFF;
        }
        else
        {
            if ( nextTimeID == -1 || CModelInfo::ms_modelInfoPtrs[nextTimeID]->m_pRwObject )
            {
                entity->DeleteRwObject();
                return RendererVisibility::INVISIBLE;
            }
            b = 0;
        }
    }
    else if ( modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_VEHICLE )
    {
        return entity->IsVisible() && !entity->IsEntityOccluded() ?
            RendererVisibility::VISIBLE : RendererVisibility::INVISIBLE;
    }
    auto entityPos = entity->m_pLod != nullptr ? entity->m_pLod->GetPosition() : entity->GetPosition();

    auto xDist = entityPos.x - ms_vecCameraPosition.x;
    auto yDist = entityPos.y - ms_vecCameraPosition.y;
    auto zDist = entityPos.z - ms_vecCameraPosition.z;
    *renderDistance = sqrt( xDist * xDist + yDist * yDist + zDist * zDist );
    if ( entity->m_nNumLodChildrenRendered <= 0 )
    {
        auto mapVis = SetupMapEntityVisibility( entity, modelInfo, *renderDistance, b );
        if ( mapVis != RendererVisibility::VISIBLE || entity->m_nNumLodChildren <= 1u )
            return mapVis;
        if ( entity->m_pLod && modelInfo->m_nAlpha == 0xFFu )
            ++entity->m_pLod->m_nNumLodChildrenRendered;
        AddToLodRenderList( entity, *renderDistance );
        return RendererVisibility::INVISIBLE;
    }
    if ( entity->m_pLod )
        ++entity->m_pLod->m_nNumLodChildrenRendered;
    if ( entity->m_nNumLodChildren <= 1u )
    {
        entity->m_nNumLodChildrenRendered = 0;
    }
    else
    {
        ms_pLodRenderList->entity = entity;
        ms_pLodRenderList->distance = *renderDistance;
        ms_pLodRenderList++;
    }
    if ( !entity->m_pRwObject )
        entity->CreateRwObject();
    return RendererVisibility::NOT_LOADED;
}

RendererVisibility CRendererRH::SetupMapEntityVisibility( CEntity * entity, CBaseModelInfo * mapInfo, float renderDistance, char a4 )
{
    // Unreachable: all three call sites sit in bodies that delegate and return first.
    //return CRenderer__SetupMapEntityVisibility(entity,mapInfo,renderDistance,a4);
    CEntity* pLOD_Object = entity->m_pLod;
    RwObject* rwObject = mapInfo->m_pRwObject;
    float maxDrawDist = mapInfo->m_pColModel->m_boundSphere.m_fRadius + CRenderer__ms_fFarClipPlane;
    float distance = 20.0;
    float drawDist = *&TheCamera.m_fLODDistMultiplier * mapInfo->m_fDrawDistance;

    if ( drawDist >= maxDrawDist )
        drawDist = maxDrawDist;
    UINT flags = 0;//entity->m_Flags.m_dwFlags;
    // Cull everything that is outside
    if ( IsCulledByTunnel( entity ) )
        return RendererVisibility::INVISIBLE;
    if ( !pLOD_Object )
    {
        float mapInfoDrawDist = mapInfo->m_fDrawDistance;
        if ( mapInfoDrawDist >= drawDist )
            mapInfoDrawDist = drawDist;
        if ( mapInfoDrawDist > 150.0f )
            distance = mapInfoDrawDist / 15.0f + 10.0f;

        //if (entity->entity.m_Flags.m_bIsBIGBuilding)
            //drawDist *= CRenderer::ms_lowLodDistScale;
    }
    if ( !rwObject )
    {
        if ( pLOD_Object && pLOD_Object->m_nNumLodChildren > 1u && (1.0*distance + renderDistance - 20.0) < drawDist )
        {
            CRendererRH::AddToLodRenderList( entity, renderDistance );
            return RendererVisibility::NOT_LOADED;
        }
        goto LABEL_39;
    }
    if ( ( 1.0 * distance + renderDistance - 20.0 ) >= drawDist )
    {
    LABEL_39:
        //if (entity->entity.m_Flags.m_bDontStream)
        //	return 0;
        if ( rwObject && renderDistance - 20.0 < drawDist )
        {
            // If rwObject inside entity is none, try to create one
            if ( !entity->m_pRwObject )
            {
                entity->CreateRwObject();
                if ( !entity->m_pRwObject )
                    return RendererVisibility::INVISIBLE;
            }
            //if (flags&0xFFFF >= 0)
            //	return 0;
            /*if (!CEntity::GetIsOnScreen(v4) || CEntity::IsEntityOccluded(v4))
            {
                v17 = mapInfo->m_wFlags;
                if (!(v17 & 1))
                    mapInfo->m_Alpha = -1;
                mapInfo->m_wFlags = v17 & 0xFFFE;
                result = 0;
            }
            else
            {*/
            //entity->entity.m_Flags.m_bDistanceFade = true;
            if ( entity->m_pLod && entity->m_pLod->m_nNumLodChildren > 1u )
                AddToLodRenderList( entity, renderDistance );
            else
                AddEntityToRenderList( entity, renderDistance );
            //}
            return RendererVisibility::INVISIBLE;
        }
        //if (renderDistance - 50.0 >= drawDist || !a4 /*|| flags >= 0*/)
        //	return 0;
        if ( !entity->m_pRwObject )
            entity->CreateRwObject();
        return RendererVisibility::NOT_LOADED;
    }
    if ( !entity->m_pRwObject )
    {
        entity->CreateRwObject();
        if ( !entity->m_pRwObject )
            return RendererVisibility::INVISIBLE;
    }
    //if (entity->entity.m_Flags.m_dwFlags&0xFFFF >= 0)
    //	return 0;
    //if (CEntity::GetIsOnScreen(v4) && !CEntity::IsEntityOccluded(v4))
    //{
        /*if (mapInfo->m_nAlpha == 0xFF)
            entity->entity.m_Flags.m_bDistanceFade = false;
        else
            entity->entity.m_Flags.m_bDistanceFade = true;*/
    if ( !pLOD_Object )
        return RendererVisibility::VISIBLE;
    if ( mapInfo->m_nAlpha == 0xFF )
        ++pLOD_Object->m_nNumLodChildrenRendered;
    if ( pLOD_Object->m_nNumLodChildren <= 1u )
        return RendererVisibility::VISIBLE;
    //CRenderer::AddEntityToRenderList(entity, renderDistance);
    CRendererRH::AddToLodRenderList( entity, renderDistance );
    return RendererVisibility::INVISIBLE;
    //}
    if ( !( mapInfo->m_nFlags & 1 ) )
        mapInfo->m_nAlpha = 0xFF;
    mapInfo->m_nFlags = mapInfo->m_nFlags & 0xFFFE;
    return RendererVisibility::OFFSCREEN;
}

void CRendererRH::RenderOneRoad( CEntity * entity )
{
    // CEntity::Render bails on a null RwObject anyway; this also keeps SetupRender off a missing clump.
    if ( entity == nullptr || entity->m_pRwObject == nullptr )
        return;
    CBaseModelInfo * modelInfo = SafeModelInfo( entity->m_nModelIndex );
    if ( modelInfo == nullptr )
    {
        ReportModelInfoMissing( entity );
        return;
    }

    // The entity hook already notifies here, so the pre runs only for the alpha override types; without it, it notifies all.
    CMtaBridge* pMtaBridge = CMtaBridge::GetActiveBridge();
    const bool bNeedsMtaAlphaOverride = entity->m_nType == eEntityType::ENTITY_TYPE_OBJECT ||
                                        entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE ||
                                        entity->m_nType == eEntityType::ENTITY_TYPE_PED;
    const bool bSkipMtaBridge = pMtaBridge != nullptr && !bNeedsMtaAlphaOverride && pMtaBridge->HasEntityRenderHook();
    bool bEntityRenderEntered = false;
    const bool bEntityRenderOpened = pMtaBridge == nullptr || bSkipMtaBridge ||
                                     pMtaBridge->BeginMtaEntityRender( entity, bEntityRenderEntered );
    CMtaBridge::MtaEntityRenderScope mtaEntityScope( pMtaBridge, entity, bEntityRenderEntered );

    if ( !bEntityRenderOpened )
        return;

    if ( entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE )
        ( (CVehicle*)entity )->SetupRender();

    // This path draws a road building directly, so TOBJpass is set from the model type; saved and restored per draw.
    const bool bPrevTOBJpass = TOBJpass;
    TOBJpass = modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME;
    ( ( void( __cdecl * )( CEntity * ) )0x553230 )( entity );
    TOBJpass = bPrevTOBJpass;

    if ( entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE )
        ( (CVehicle*)entity )->ResetAfterRender();

}

//6D64F0     ; void __thiscall CVehicle::SetupRender(CVehicle *this)
void CRendererRH::RenderOneNonRoad( CEntity * entity )
{
    if ( entity == nullptr || entity->m_pRwObject == nullptr )
        return;
    CBaseModelInfo * modelInfo = SafeModelInfo( entity->m_nModelIndex );
    if ( modelInfo == nullptr )
    {
        ReportModelInfoMissing( entity );
        return;
    }

    CMtaBridge* pMtaBridge = CMtaBridge::GetActiveBridge();
    const bool bNeedsMtaAlphaOverride = entity->m_nType == eEntityType::ENTITY_TYPE_OBJECT ||
                                        entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE ||
                                        entity->m_nType == eEntityType::ENTITY_TYPE_PED;
    const bool bSkipMtaBridge = pMtaBridge != nullptr && !bNeedsMtaAlphaOverride && pMtaBridge->HasEntityRenderHook();
    bool bEntityRenderEntered = false;
    const bool bEntityRenderOpened = pMtaBridge == nullptr || bSkipMtaBridge ||
                                     pMtaBridge->BeginMtaEntityRender( entity, bEntityRenderEntered );
    CMtaBridge::MtaEntityRenderScope mtaEntityScope( pMtaBridge, entity, bEntityRenderEntered );

    if ( !bEntityRenderOpened )
        return;

    // The game draws a vehicle's occupants inside the vehicle's own draw and skips them here, so each is drawn once.
    // Both halves are reproduced below: the skip without that draw loses the ped, the draw without the skip doubles it.
    if ( entity->m_nType == eEntityType::ENTITY_TYPE_PED &&
         ( (CPed *)entity )->m_nPedState == PEDSTATE_DRIVING )
        return;
    bool isVehicle = ( entity->m_nType ) == eEntityType::ENTITY_TYPE_VEHICLE;
    if ( isVehicle )
    {
        // Reset before the draw, so the last vehicle's atomics cant be redrawn.
        CVisibilityPlugins::InitAlphaAtomicList();
        // Game order: vehicle variables and the occupants, both of which need the clump and are skipped when it is gone.
        if ( entity->m_pRwObject != nullptr )
        {
            CVisibilityPlugins::SetupVehicleVariables( reinterpret_cast<RpClump*>( entity->m_pRwObject ) );
            ( (CVehicle *)entity )->RenderDriverAndPassengers();
        }
        CVehicle__SetupRender( entity );
    }
    // Models with IDE flag 0x200000 (no backface culling) have one-sided faces that must be visible
    // from both sides, same as CRenderer::RenderOneNonRoad does in the original game.
    bool disableCulling = !isVehicle && !entity->m_bBackfaceCulled;
    if ( disableCulling )
        g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, rwCULLMODECULLNONE );
    // RenderTOBJs is the pass that selects time-of-day models and nothing calls it, so the same test is applied here.
    const bool bPrevTOBJpass = TOBJpass;
    TOBJpass = modelInfo->GetModelType() == ModelInfoType::MODEL_INFO_TIME;
    entity->Render();
    TOBJpass = bPrevTOBJpass;
    if ( disableCulling )
        g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, rwCULLMODECULLBACK );
    if ( isVehicle )
    {
        // Draws what the atomic list received above. Marked as rendering so streaming doesnt retire a resource mid-draw.
        entity->m_bImBeingRendered = true;
        CVisibilityPlugins::RenderAlphaAtomics();
        entity->m_bImBeingRendered = false;
        CVehicle__ResetAfterRender( entity );
    }
    // Two steps of the game's version of this pass are not reproduced and each is a gap: it brackets the draw with
    // SetupLighting/RemoveLighting, and swaps the vision lights. This plugin lights the world once per frame from
    // LightUpdate and has no vision FX path, so neither is reproduced.
}

bool CRendererRH::IsCulledByTunnel( CEntity * entity )
{
    return  ( !CRenderer__ms_bRenderTunnels		 &&	 entity->m_bTunnel ||
              !CRenderer__ms_bRenderOutsideTunnels && !entity->m_bTunnel );
}

void CRendererRH::ScanSectorList( int x, int y )
{
    // Currently standard version is used, to many bugs so far
    //CRenderer__ScanSectorList(x, y);
    //return;

    bool loadIfRequired = false;
    // Off-grid indices alias onto another sector rather than reading past a table, but the walk stays in grid.
    if ( x < 0 || y < 0 || x >= WorldSectorCount() || y >= WorldSectorCount() )
        return;
    CSector*	  sector = GetSector( x, y );
    CRepeatSector* repeatSector = GetRepeatSector( x, y );
    // Calculate sector world space position on the live grid
    // TODO: move it out of this method
    float sectorPosX = WorldSectorToMapCoord( x );
    float sectorPosY = WorldSectorToMapCoord( y );

    // Calculate distance to camera
    float camDistX = sectorPosX - ms_vecCameraPosition.x;
    float camDistY = sectorPosY - ms_vecCameraPosition.y;
    if ( camDistY * camDistY + camDistX * camDistX < 10000.0f
         || ( fabs( CGeneral::LimitRadianAngle( atan2( -camDistX, camDistY ) - ms_fCameraHeading ) ) < 0.36f ) )
    {
        loadIfRequired = true;
    }

    ScanPtrList( &sector->m_buildings, loadIfRequired );

    ScanPtrList( &repeatSector->m_lists[REPEATSECTOR_OBJECTS], loadIfRequired );
    ScanPtrList( &repeatSector->m_lists[REPEATSECTOR_VEHICLES], loadIfRequired );
    ScanPtrList( &repeatSector->m_lists[REPEATSECTOR_PEDS], loadIfRequired );

    ScanPtrList( &sector->m_dummies, loadIfRequired );

}

// Scans entity pointer list, and adds models to render list.
void CRendererRH::ScanPtrList( CPtrList* ptrList, bool loadIfRequired )
{
    // If entity list is empty, than return. 
    if ( ptrList == nullptr )
        return;
    auto current = ptrList->GetNode();
    CEntity* entity;
    while ( current != nullptr )
    {
        entity = (CEntity*)current->pItem;
        // If this entity has the same scan code as current, than we could skip it
        if ( entity->m_nScanCode == CWorld__ms_nCurrentScanCode )
        {
            current = current->pNext;
            continue;
        }
        float renderDistance;

        entity->m_nScanCode = CWorld__ms_nCurrentScanCode;

        // entity is on screen by default
        entity->m_bOffscreen = false;

        // No null test in the game insert path, and it can still push into the LOD scratch; the scan code above retries.
        if ( SafeModelInfo( entity->m_nModelIndex ) == nullptr )
        {
            ReportModelInfoMissing( entity );
            current = current->pNext;
            continue;
        }
        if ( IsVisibleListAtCapacity() )
        {
            ReportVisibleListFull();
            break;
        }

        RendererVisibility visibility = SetupEntityVisibility( entity, &renderDistance );
        if ( visibility == RendererVisibility::VISIBLE || visibility == RendererVisibility::OFFSCREEN )
            AddEntityToShadowCastersIfNeeded( entity, false );
        int modelID = entity->m_nModelIndex;

        // Depending on visibility value, request model, add to render list or invisible render list
        switch ( visibility )
        {
        case RendererVisibility::NOT_LOADED:
            // don't request model if streaming is disabled or entity is offscreen or we are in the sky
            if ( CStreaming::ms_disableStreaming || !entity->GetIsOnScreen() || ms_bInTheSky )
                break;
            // if model is loaded and loading priority is 0 or there is no priority requests
            if ( ( CStreaming__ms_aInfoForModel[modelID].m_nLoadState == eStreamingLoadState::LOADSTATE_LOADED )
                 &&
                 ( loadIfRequired || m_loadingPriority == 0 || CStreaming::ms_numPriorityRequests < 1 ) )
            {
                CStreaming::RequestModel( modelID, 0 );
                break;
            }
            // if entity is not occluded
            if ( !entity->IsEntityOccluded() && loadIfRequired )
            {
                m_loadingPriority = 1;
                CStreaming::RequestModel( modelID, 0 );
                break;
            }
            if ( m_loadingPriority == 0 || CStreaming::ms_numPriorityRequests < 1 )
                CStreaming::RequestModel( modelID, 0 );
            break;
        case RendererVisibility::VISIBLE:
            AddEntityToRenderList( entity, renderDistance );
            break;
        case RendererVisibility::INVISIBLE:
            if ( entity->m_nType == eEntityType::ENTITY_TYPE_OBJECT )
            {
                CBaseModelInfo* modelInfo = SafeModelInfo( modelID );
                CBaseModelInfo* atomicModelInfo = modelInfo != nullptr ? modelInfo->AsAtomicModelInfoPtr() : nullptr;
                if ( atomicModelInfo )
                {
                    auto modelInfoFlags = atomicModelInfo->m_nFlags & 0x7800;
                    if ( modelInfoFlags & 0x2000 || modelInfoFlags & 0x2800 )
                    {
                        entity->m_bOffscreen = true;
                        if ( entity->m_bHasPreRenderEffects )
                        {
                            auto pos = entity->GetPosition();
                            auto maxDist = 30.0f;

                            if ( abs( pos.x - ms_vecCameraPosition.x ) < maxDist && abs( pos.y - ms_vecCameraPosition.y ) < maxDist )
                            {
                                if ( ms_nNoOfInVisibleEntities < 149 )
                                {
                                    ms_aInVisibleEntityPtrs[ms_nNoOfInVisibleEntities] = entity;
                                    ms_nNoOfInVisibleEntities++;
                                }
                            }

                        }
                    }
                }
            }
            else
                AddEntityToRenderList( entity, renderDistance );
            break;
        case RendererVisibility::OFFSCREEN:
            entity->m_bOffscreen = true;
            //AddEntityToShadowCasterList(entity, renderDistance);
            if ( entity->m_bHasPreRenderEffects )
            {
                auto pos = entity->GetPosition();
                auto maxDist = 30.0;
                if ( ( entity->m_nType == eEntityType::ENTITY_TYPE_VEHICLE &&
                    ( (CVehicle*)entity )->m_nVehicleFlags.bAlwaysSkidMarks ) )
                    maxDist = 200.0f;
                if ( abs( pos.x - ms_vecCameraPosition.x ) < maxDist&&abs( pos.y - ms_vecCameraPosition.y ) < maxDist )
                {
                    if ( ms_nNoOfInVisibleEntities < 149 )
                    {
                        ms_aInVisibleEntityPtrs[ms_nNoOfInVisibleEntities] = entity;
                        ms_nNoOfInVisibleEntities++;
                    }
                }
            }
            break;
        default:
            break;
        }
        current = current->pNext;
    }
}
// Scans entity pointer list, and adds models to render list.
void CRendererRH::ScanPtrListForShadows( CPtrList* ptrList, bool loadIfRequired )
{
    // If entity list is empty, than return. 
    if ( ptrList == nullptr )
        return;
    auto current = ptrList->GetNode();
    while ( current != nullptr )
    {
        CEntity* entity = (CEntity*)current->pItem;
        // If this entity has the same scan code as current, than we could skip it
        if ( entity->m_nScanCode == CWorld__ms_nCurrentScanCode )
        {
            current = current->pNext;
            continue;
        }
        entity->m_nScanCode = CWorld__ms_nCurrentScanCode;

        AddEntityToShadowCastersIfNeeded( entity, true );
        current = current->pNext;
    }
}

void CRendererRH::ScanPtrListForReflections( CPtrList * ptrList, bool loadIfRequired )
{
    // If entity list is empty, than return. 
    if ( ptrList == nullptr )
        return;
    auto current = ptrList->GetNode();
    CEntity* entity;
    while ( current != nullptr )
    {
        entity = (CEntity*)current->pItem;
        // If this entity has the same scan code as current, than we could skip it
        if ( entity->m_nScanCode == CWorld__ms_nCurrentScanCode )
        {
            current = current->pNext;
            continue;
        }
        entity->m_nScanCode = CWorld__ms_nCurrentScanCode;
        if ( entity->m_nType == eEntityType::ENTITY_TYPE_BUILDING || entity->m_nType == eEntityType::ENTITY_TYPE_OBJECT )
        {
            CVector entityPos = entity->m_pLod != nullptr ? entity->m_pLod->GetPosition() : entity->GetPosition();
            CVector playerPos = FindPlayerCoors( 0 );
            auto xDist = entityPos.x - playerPos.x;
            auto yDist = entityPos.y - playerPos.y;
            auto zDist = entityPos.z - playerPos.z;
            float renderDistance = sqrt( xDist * xDist + yDist * yDist + zDist * zDist );
            AddEntityToReflectionList( entity, renderDistance );
        }
        current = current->pNext;
    }
}

void CRendererRH::ScanBigBuildingList( int x, int y )
{
    //CRenderer__ScanBigBuildingList(x, y);
    //return;
    bool loadIfRequired = false;
    if ( x < 0 || y < 0 || x >= LodSectorCount() || y >= LodSectorCount() )
        return;

    auto lodPtrList = GetLodPtrList( x, y );
    auto camDistX = LodSectorToMapCoord( x ) - ms_vecCameraPosition.x;
    auto camDistY = LodSectorToMapCoord( y ) - ms_vecCameraPosition.y;
    if ( camDistX * camDistX + camDistY * camDistY < 80000.0f
         || fabs( CGeneral::LimitRadianAngle( atan2( -camDistX, camDistY ) - ms_fCameraHeading ) ) <= 0.7f )
    {
        loadIfRequired = true;
    }
    auto current = lodPtrList->GetNode();
    for ( ; current != nullptr; current = current->pNext )
    {
        auto entity = (CEntity*)current->pItem;
        if ( entity->m_nScanCode != CWorld__ms_nCurrentScanCode )
        {
            entity->m_nScanCode = CWorld__ms_nCurrentScanCode;
            float distance;

            if ( SafeModelInfo( entity->m_nModelIndex ) == nullptr )
            {
                ReportModelInfoMissing( entity );
                continue;
            }
            if ( IsVisibleListAtCapacity() )
            {
                ReportVisibleListFull();
                break;
            }

            auto visibility = SetupBigBuildingVisibility( entity, &distance );
            if ( visibility != RendererVisibility::VISIBLE )
            {
                if ( visibility == RendererVisibility::NOT_LOADED &&
                     !CStreaming::ms_disableStreaming )
                {
                    if ( loadIfRequired )
                        CStreaming::RequestModel( entity->m_nModelIndex, 0 );
                }
            }
            else
            {
                float dist = distance + 0.01f;
                AddEntityToShadowCastersIfNeeded( entity, true );
                AddEntityToRenderList( entity, dist );
                entity->m_bOffscreen = false;
            }
        }
    }
    //ScanSectorList(x, y);


}

// Big buildings (LODs) as shadow casters: a tall building towards a low sun shades the scene from hundreds of metres away,
// even while off screen (where the game drops the building's own RwObject instance).
// Scan the LOD sectors that reach into a cascade's light volume and add the LODs that aren't casting yet.
void CRendererRH::ScanBigBuildingsForShadowCasters()
{
    // ScanBigBuildingList stamps every big building of the sectors it scans, also the ones it doesn't draw (off screen),
    // so the scan code can't tell which ones already cast: include casters residing in retained cascades so their coarse
    // LODs don't cast into updated cascades on staggered frames.
    if ( !gShadowSettings.GetToggleField( "Enable" ) || CGame::currArea != 0 || CSAIdleHook::m_fShadowDNBalance >= 1.0f )
        return;
    static std::unordered_set<CEntity *> casters;
    casters.clear();
    casters.insert( ms_aActiveShadowCasters.begin(), ms_aActiveShadowCasters.end() );
    // LODs of casters stand in for geometry that already casts: a LOD sits a little above or below its detailed
    // version, so casting both shadows the detailed ground with the LOD (large straight-edged shadows around the camera)
    static std::unordered_set<CEntity *> replacedLods;
    replacedLods.clear();
    for ( CEntity *caster : casters )
        for ( CEntity *lod = caster->m_pLod; lod != nullptr && replacedLods.insert( lod ).second; lod = lod->m_pLod )
            ;

    // Big buildings span multiple 200 m LOD sectors and can chain into coarser SuperLODs across sector boundaries, so
    // deduplicate across all cascade-intersecting sectors and test finer LOD children before their coarser parents.
    static std::vector<std::pair<CEntity *, int>> candidates;
    candidates.clear();
    static std::unordered_set<CEntity *> seen;
    seen.clear();
    const int lodSectorRange = 3; // 200 m sectors: about 700 m around the camera
    // Exact division rather than MapCoordToLodSector's reciprocal form, so the index doesnt depend on how that rounds.
    const float fLodSectorSize = LodSectorSize( );
    const float fLodSectorHalfCount = MapGrid( ).fLodSectorHalfCount;
    const int camSectorX = (int)floorf( ms_vecCameraPosition.x / fLodSectorSize + fLodSectorHalfCount );
    const int camSectorY = (int)floorf( ms_vecCameraPosition.y / fLodSectorSize + fLodSectorHalfCount );
    for ( int x = camSectorX - lodSectorRange; x <= camSectorX + lodSectorRange; x++ )
    {
        for ( int y = camSectorY - lodSectorRange; y <= camSectorY + lodSectorRange; y++ )
        {
            if ( x < 0 || y < 0 || x >= LodSectorCount() || y >= LodSectorCount() )
                continue;
            const float minX = LodSectorToMapCoord( x ) - LodSectorSize() * 0.5f;
            const float minY = LodSectorToMapCoord( y ) - LodSectorSize() * 0.5f;
            RW::BBox sectorBBox = { { minX, minY, -3000 }, { minX + LodSectorSize(), minY + LodSectorSize(), 3000 } };
            bool isInsideLightBBox = false;
            for ( int i = 0; i < gShadowSettings.ShadowCascadeCount && !isInsideLightBBox; i++ )
                isInsideLightBBox = IsAABBInsideBoundingVolume( ms_aShadowCasterBoundingPlanes[i], 5, sectorBBox );
            if ( !isInsideLightBBox )
                continue;
            for ( auto current = GetLodPtrList( x, y )->GetNode(); current != nullptr; current = current->pNext )
            {
                auto entity = (CEntity*)current->pItem;
                if ( !seen.insert( entity ).second || casters.count( entity ) != 0 ||
                     replacedLods.count( entity ) != 0 || !entity->m_bIsVisible ||
                     ( entity->m_nAreaCode != CGame::currArea && entity->m_nAreaCode != 13 ) ) // 13: every area
                    continue;
                if ( !CanEntityCastShadow( entity ) )
                    continue;
                int depth = 0;
                for ( const CEntity *lod = entity->m_pLod; lod != nullptr && depth < 16; lod = lod->m_pLod )
                    ++depth;
                candidates.emplace_back( entity, depth );
            }
        }
    }

    std::stable_sort( candidates.begin(), candidates.end(),
                      []( const std::pair<CEntity *, int> &a, const std::pair<CEntity *, int> &b ) { return a.second > b.second; } );

    for ( const auto &cand : candidates )
    {
        CEntity *entity = cand.first;
        CEntity *resolvedTarget = entity;
        for ( int hop = 0; hop < 16 && resolvedTarget->m_pLod != nullptr; ++hop )
        {
            CBaseModelInfo *curInfo = SafeModelInfo( resolvedTarget->m_nModelIndex );
            if ( curInfo == nullptr || curInfo->m_nAlpha != 0 )
                break;
            resolvedTarget = resolvedTarget->m_pLod;
        }
        if ( !CanEntityCastShadow( resolvedTarget ) )
            continue;
        if ( casters.count( entity ) != 0 || replacedLods.count( entity ) != 0 ||
             casters.count( resolvedTarget ) != 0 || replacedLods.count( resolvedTarget ) != 0 )
            continue;
        const size_t prevActiveCount = ms_aActiveShadowCasters.size();
        AddEntityToShadowCastersIfNeeded( entity, true );
        for ( size_t idx = prevActiveCount; idx < ms_aActiveShadowCasters.size(); ++idx )
        {
            CEntity *addedCaster = ms_aActiveShadowCasters[idx];
            casters.insert( addedCaster );
            for ( CEntity *lod = addedCaster->m_pLod;
                  lod != nullptr && replacedLods.insert( lod ).second;
                  lod = lod->m_pLod )
                ;
        }
    }
}

void CRendererRH::ScanSectorListForReflections( int x, int y )
{
    // Same rule as ScanSectorList: an off-grid index aliases onto another sector, so only in-grid ones are walked.
    if ( x < 0 || y < 0 || x >= WorldSectorCount() || y >= WorldSectorCount() )
        return;

    CSector*      sector = GetSector( x, y );
    CRepeatSector* repeatSector = GetRepeatSector( x, y );

    ScanPtrListForReflections( &sector->m_buildings, false );
    ScanPtrListForReflections( &repeatSector->m_lists[REPEATSECTOR_OBJECTS], false );
}

void CRendererRH::ScanSectorListForShadowCasters( int x, int y )
{
    // Same rule again: dropped before either lookup, because an off-grid index aliases onto another sector.
    if ( x < 0 || y < 0 || x >= WorldSectorCount() || y >= WorldSectorCount() )
        return;
    CSector*	  sector = GetSector( x, y );
    // TODO: Add sector skip to improve performance
    ScanPtrListForShadows( &sector->m_buildings, false );

    //if (!dontRenderSectorEntities)
    //	ScanPtrListForShadows(sector->m_dummies, loadIfRequired);
}

void CRendererRH::PreRender()
{
    // Unreachable: SAIdleHook calls the game's PreRender instead, so nothing calls this and its loops never run.
    //if (ms_nNoOfVisibleEntities == 0) {
    for ( auto entity : ms_aVisibleEntities )
    {
        if ( entity != nullptr )
            entity->PreRender();
    }
    //for (auto entity : ms_aVisibleLods)
    //	((void(__thiscall *)(CEntity *))entity->_vmt->preRender)(entity);
/*}
else {*/
    for ( size_t i = 0; i < g_nVisibleEntityWalk; ++i )
    {
        if ( ms_aVisibleEntityPtrs[i] != nullptr )
            ms_aVisibleEntityPtrs[i]->PreRender();
    }
    for ( size_t i = 0; i < g_nVisibleLodWalk; ++i )
    {
        if ( ms_aVisibleLodPtrs[i] != nullptr )
            ms_aVisibleLodPtrs[i]->PreRender();
    }
    //}

}

// Same as the game's CRenderer::ProcessLodRenderLists. m_nNumLodChildrenRendered is a signed byte in the game: the count of
// LOD children rendered this frame, or negative (0x80) when they can't render (their models aren't loaded). plugin-sdk
// declares it unsigned, so it is compared as signed here.
void CRendererRH::ProcessLodRenderLists()
{
    sLodListEntry *pBase = GetLodRenderListBase();
    sLodListEntry *pEnd = pBase + kLodRenderListCapacity;
    // The game insert doesnt bound itself, so a pointer outside the scratch isnt a list; dropping costs a frame of LODs.
    const uintptr_t nList = reinterpret_cast<uintptr_t>( ms_pLodRenderList );
    const uintptr_t nBase = reinterpret_cast<uintptr_t>( pBase );
    const uintptr_t nEnd = reinterpret_cast<uintptr_t>( pEnd );
    // End means a full list: the loops walk [base, end) inside the array, and any other value would run past it.
    if ( nList < nBase || nList > nEnd || ( ( nList - nBase ) % sizeof( sLodListEntry ) ) != 0 )
    {
        static bool s_bReported = false;
        if ( !s_bReported && g_pDebug != nullptr )
        {
            s_bReported = true;
            char note[LATCHED_NOTE_TEXT_LENGTH];
            _snprintf_s( note, sizeof( note ), _TRUNCATE,
                         "the LOD render list pointer is %p, not an entry boundary in the scratch array [%p, %p), so "
                         "this frame's LOD pass is skipped rather than walked past the array",
                         static_cast<const void *>( ms_pLodRenderList ), reinterpret_cast<const void *>( nBase ),
                         reinterpret_cast<const void *>( nEnd ) );
            g_pDebug->printError( note );
        }
        ms_pLodRenderList = pBase;
        return;
    }
    if ( ms_pLodRenderList == pBase )
        return;
    // first remove all invisible entities from lod list
    for ( auto current = GetLodRenderListBase(); current != ms_pLodRenderList; current++ )
    {
        auto entity = current->entity;
        if ( entity && !entity->m_bIsVisible )
        {
            entity->m_nNumLodChildrenRendered = 0;
            current->entity = nullptr;
        }
    }
    // Process hierarchical LODs and request unloaded LOD models (gta_sa.exe 0x5537B0..0x553843 do-while loop)
    bool renderedLodsExist = false;
    do
    {
        renderedLodsExist = false;
        for ( auto current = GetLodRenderListBase(); current != ms_pLodRenderList; current++ )
        {
            auto entity = current->entity;
            if ( !entity )
                continue;
            auto numLodChildren = entity->m_nNumLodChildren;
            if ( numLodChildren > 0 && static_cast<signed char>( entity->m_nNumLodChildrenRendered ) == numLodChildren )
            {
                entity->m_nNumLodChildrenRendered = 0;
                current->entity = nullptr;
                renderedLodsExist = true;
            }
            else if ( entity->m_pLod )
            {
                auto modelInfo = SafeModelInfo( entity->m_nModelIndex );
                if ( modelInfo == nullptr )
                {
                    ReportModelInfoMissing( entity );
                    current->entity = nullptr;
                    entity->m_nNumLodChildrenRendered = 0;
                    continue;
                }
                if ( modelInfo->m_nAlpha < 255u &&
                     entity->m_pLod->m_nNumLodChildrenRendered != 0x80u &&
                     entity->m_pLod->m_bDisplayedSuperLowLOD )
                {
                    entity->m_pLod->m_nNumLodChildrenRendered = 0;
                }
                if ( entity->m_pRwObject == nullptr )
                {
                    if ( entity->m_pLod->m_bDisplayedSuperLowLOD )
                        entity->m_pLod->m_nNumLodChildrenRendered = 0x80u;
                    current->entity = nullptr;
                    entity->m_nNumLodChildrenRendered = 0;
                    CStreaming::RequestModel( entity->m_nModelIndex, 0 );
                }
            }
        }
    } while ( renderedLodsExist );
    // remove the lods whose children were rendered
    for ( auto current = GetLodRenderListBase(); current != ms_pLodRenderList; current++ )
    {
        auto entity = current->entity;
        if ( entity && static_cast<signed char>( entity->m_nNumLodChildrenRendered ) > 0 )
        {
            entity->m_bDisplayedSuperLowLOD = false;
            entity->m_nNumLodChildrenRendered = 0;
            current->entity = nullptr;
        }
    }
    // render the remaining lods: their children can't render (negative) or none of them was rendered
    for ( auto current = GetLodRenderListBase(); current != ms_pLodRenderList; current++ )
    {
        auto entity = current->entity;
        if ( entity )
        {
            if ( entity->m_nNumLodChildrenRendered == 0 || entity->m_nNumLodChildrenRendered == 0x80u )
            {
                entity->m_bDisplayedSuperLowLOD = true;
                auto modelInfo = SafeModelInfo( entity->m_nModelIndex );
                if ( modelInfo == nullptr )
                {
                    ReportModelInfoMissing( entity );
                    entity->m_nNumLodChildrenRendered = 0;
                    continue;
                }
                if ( !HasVisibleArrayCapacity( entity ) )
                {
                    ReportVisibleListFull();
                    entity->m_nNumLodChildrenRendered = 0;
                    continue;
                }
                if ( modelInfo->m_nAlpha != 0xFF )
                    entity->m_bDistanceFade = true;
                AddEntityToRenderList( entity, current->distance );
            }
            entity->m_nNumLodChildrenRendered = 0;
        }
    }
}

static RwIm3DVertex LineList[14];

void CRendererRH::ScanWorld( RwCamera* camera, RwV3d* gameCamPos, float shadowStart, float shadowEnd )
{
    CRenderer__ScanWorld();
    return;
    // Unreachable: the return above ends the function, and nothing calls it either.
    auto farPlane = camera->farPlane;
    auto viewWindow = camera->viewWindow;
    //viewWindow.x = 1.0;
    //viewWindow.y = 1.0;
    RwV3d points[13];
    points[0].x = points[0].y = points[0].z = 0;

    points[1].x = -( farPlane * viewWindow.x );
    points[1].y = farPlane * viewWindow.y;
    points[1].z = farPlane;

    points[2].x = farPlane * viewWindow.x;
    points[2].y = farPlane * viewWindow.y;
    points[2].z = farPlane;

    points[3].x = farPlane * viewWindow.x;
    points[3].y = -( farPlane * viewWindow.y );
    points[3].z = farPlane;

    points[4].x = -( farPlane * viewWindow.x );
    points[4].y = -( farPlane * viewWindow.y );
    points[4].z = farPlane;
    memset( &points[5], 0, 96u );

    RwMatrix* m = &( ( (RwFrame*)camera->object.object.parent )->modelling );
    m_pFirstPersonVehicle = nullptr;
    CVisibilityPlugins__InitAlphaEntityList();
    // Resets scan codes if it exceeds 2^16
    SetNextScanCode();

    points[5].x = -( viewWindow.x ) * 300.0f;
    points[5].y = viewWindow.y * 300.0f;
    points[5].z = 300.0f;

    points[6].x = viewWindow.x * 300.0f;
    points[6].y = viewWindow.y * 300.0f;
    points[6].z = 300.0f;

    points[7].x = -( viewWindow.x ) * 60.0f;
    points[7].y = viewWindow.y * 60.0f;
    points[7].z = 300.0f;

    points[8].x = viewWindow.x * 60.0f;
    points[8].y = viewWindow.y * 60.0f;
    points[8].z = 300.0f;

    points[9].x = viewWindow.x * 300.0f;
    points[9].y = -( viewWindow.y ) * 300.0f;
    points[9].z = 300.0f;

    points[10].x = -( viewWindow.x ) * 300.0f;
    points[10].y = -( viewWindow.y ) * 300.0f;
    points[10].z = 300.0f;

    points[11].x = viewWindow.x * 	60.0f;
    points[11].y = -( viewWindow.y ) * 60.0f;
    points[11].z = 300.0f;

    points[12].x = -( viewWindow.x ) * 60.0f;
    points[12].y = -( viewWindow.y ) * 60.0f;
    points[12].z = 300.0f;

    RwV3dTransformPoints( points, points, 13, m );
    m_loadingPriority = 0;

    RwBBox bbox = camera->frustumBoundBox;

    RwV2d sector[5];
    sector[0].x = points[0].x * 0.02f + 60.0f;
    sector[0].y = points[0].y * 0.02f + 60.0f;
    sector[1].x = points[5].x * 0.02f + 60.0f;
    sector[1].y = points[5].y * 0.02f + 60.0f;
    sector[2].x = points[6].x * 0.02f + 60.0f;
    sector[2].y = points[6].y * 0.02f + 60.0f;
    sector[3].x = points[9].x * 0.02f + 60.0f;
    sector[3].y = points[9].y * 0.02f + 60.0f;
    sector[4].x = points[10].x * 0.02f + 60.0f;
    sector[4].y = points[10].y * 0.02f + 60.0f;
    ms_aVisibleEntities.clear();
    ms_aVisibleLods.clear();
    ms_aActiveShadowCasters.clear();
    for ( int i = 0; i < 4; i++ )
        ms_aVisibleShadowCasters[i].clear();
    //RwBBox bbox;
    //GenerateCameraBBox(camera, bbox);
    /*for (int x = 0; x < 120; x++)
        for (int y = 0; y < 120; y++)
            CRenderer::ScanSectorList(camera, camera->frustumBoundBox, 0, CRenderer__ms_fFarClipPlane,x, y);*/
    CWorldScan__ScanWorld( sector, 5, CRendererRH::ScanSectorList );

    sector[0].x = points[0].x * 0.005f + 15.0f;
    sector[0].y = points[0].y * 0.005f + 15.0f;
    sector[1].x = points[1].x * 0.005f + 15.0f;
    sector[1].y = points[1].y * 0.005f + 15.0f;
    sector[2].x = points[2].x * 0.005f + 15.0f;
    sector[2].y = points[2].y * 0.005f + 15.0f;
    sector[3].x = points[3].x * 0.005f + 15.0f;
    sector[3].y = points[3].y * 0.005f + 15.0f;
    sector[4].x = points[4].x * 0.005f + 15.0f;
    sector[4].y = points[4].y * 0.005f + 15.0f;
    CWorldScan__ScanWorld( sector, 5, CRendererRH::ScanBigBuildingList );
    // Resets scan codes if it exceeds 2^16
    if ( CWorld__ms_nCurrentScanCode >= 0xFFFF )
    {
        CWorld__ClearScanCodes();
        CWorld__ms_nCurrentScanCode = 1;
    }
    else
        ++CWorld__ms_nCurrentScanCode;
    float minX = ms_vecCameraPosition.x - farPlane;
    float maxX = ms_vecCameraPosition.x + farPlane;
    float minY = ms_vecCameraPosition.y - farPlane;
    float maxY = ms_vecCameraPosition.y + farPlane;
    sector[0].x = minX * 0.02f + 60.0f;
    sector[0].y = minY * 0.02f + 60.0f;
    sector[1].x = minX * 0.02f + 60.0f;
    sector[1].y = maxY * 0.02f + 60.0f;
    sector[2].x = maxX * 0.02f + 60.0f;
    sector[2].y = minY * 0.02f + 60.0f;
    sector[3].x = maxX * 0.02f + 60.0f;
    sector[3].y = maxY * 0.02f + 60.0f;
    CWorldScan__ScanWorld( sector, 4, CRendererRH::ScanSectorListForShadowCasters );


    /*for (int x = 0; x < 120; x++)
        for (int y = 0; y < 120; y++)
            CRenderer::ScanSectorListForShadowCasters(x, y);*/
            /*for (int i = 0; i<5; i++)
            {
                RwIm3DVertexSetPos(&LineList[i],
                    sector[i].x, sector[i].y, 0);
            }
            if (RwIm3DTransform(LineList, 5, nullptr, 0))
            {
                RwIm3DRenderPrimitive(rwPRIMTYPELINELIST);

                RwIm3DEnd();
            }*/
}

void CRendererRH::ScanWorld()
{
    RwV3d points[17];
    auto viewWindow = TheCamera.m_pRwCamera->viewWindow;
    float farPlane = TheCamera.m_pRwCamera->farPlane;
    points[0].x = 0;
    points[0].y = 0;
    points[0].z = 0;// -TheCamera.m_pRwCamera->farPlane/4;
    // first 4 far frustum plane points in camera space
    points[1].x = -( farPlane * viewWindow.x );
    points[1].y = farPlane * viewWindow.y;
    points[1].z = farPlane;

    points[2].x = farPlane * viewWindow.x;
    points[2].y = farPlane * viewWindow.y;
    points[2].z = farPlane;

    points[3].x = farPlane * viewWindow.x;
    points[3].y = -( farPlane * viewWindow.y );
    points[3].z = farPlane;

    points[4].x = -( farPlane * viewWindow.x );
    points[4].y = -( farPlane * viewWindow.y );
    points[4].z = farPlane;
    memset( &points[5], 0, ( 12 * 12 ) );

    RwMatrix* m = &( RwCameraGetFrame( TheCamera.m_pRwCamera )->modelling );
    m_pFirstPersonVehicle = nullptr;
    CVisibilityPlugins::InitAlphaEntityList();

    points[5].x = -( viewWindow.x ) * 300.0f;
    points[5].y = viewWindow.y * 300.0f;
    points[5].z = 300.0f;

    points[6].x = viewWindow.x * 300.0f;
    points[6].y = viewWindow.y * 300.0f;
    points[6].z = 300.0f;

    points[7].x = -( viewWindow.x ) * 60.0f;
    points[7].y = viewWindow.y * 60.0f;
    points[7].z = 300.0f;

    points[8].x = viewWindow.x * 60.0f;
    points[8].y = viewWindow.y * 60.0f;
    points[8].z = 300.0f;

    points[9].x = viewWindow.x * 300.0f;
    points[9].y = -( viewWindow.y ) * 300.0f;
    points[9].z = 300.0f;

    points[10].x = -( viewWindow.x ) * 300.0f;
    points[10].y = -( viewWindow.y ) * 300.0f;
    points[10].z = 300.0f;

    points[11].x = viewWindow.x * 	60.0f;
    points[11].y = -( viewWindow.y ) * 60.0f;
    points[11].z = 300.0f;

    points[12].x = -( viewWindow.x ) * 60.0f;
    points[12].y = -( viewWindow.y ) * 60.0f;
    points[12].z = 300.0f;

    points[13].x = 0;
    points[13].y = 0;
    points[13].z = -300.0f;

    //points[13].x = -viewWindow.x  * 300.0f;
    //points[13].y = viewWindow.y * 300.0f;
    //points[13].z = -300.0f;

    points[14].x = viewWindow.x * 300.0f;
    points[14].y = viewWindow.y * 300.0f;
    points[14].z = -300.0f;

    points[15].x = viewWindow.x  * 300.0f;
    points[15].y = -( viewWindow.y ) * 300.0f;
    points[15].z = -300.0f;

    points[16].x = -( viewWindow.x ) * 300.0f;
    points[16].y = -( viewWindow.y ) * 300.0f;
    points[16].z = -300.0f;

    RwV3dTransformPoints( points, points, 17, m );
    m_loadingPriority = 0;
    ms_aVisibleReflectionObjects.clear();
    ms_aActiveShadowCasters.clear();
    // No live producer, but their only reset sits in the ScanWorld overload that returns immediately, so clearing
    // here bounds a restored producer by the frame that fills them. Neither list is walked today.
    ms_aVisibleEntities.clear();
    ms_aVisibleLods.clear();
    for ( int i = 0; i < kMaxShadowCascades; i++ )
        ms_aVisibleShadowCasters[i].clear();
    // The only writers of the light space matrix, the light box and the light position are PrepareRealTimeShadows and
    // CShadowRenderer::CalculateCameraPos, which RenderInGame skips whenever shadows are disabled, the camera is in an
    // interior, or the day-night balance has fully faded them in. The plane inputs are frozen there, so rebuilding the
    // planes would reproduce the same five distances; skipping the rebuild is therefore equivalent and not a stale-data
    // gamble. Every reader of ms_aShadowCasterBoundingPlanes loops below ShadowCascadeCount, so no cascade past the
    // configured count is ever read either.
    if ( gShadowSettings.GetToggleField( "Enable" ) && !CGame::currArea && CSAIdleHook::m_fShadowDNBalance < 1.0f )
    {
        for ( int i = 0; i < gShadowSettings.ShadowCascadeCount; i++ )
            CalculateShadowBoundingPlanes( i );
    }
    int currentSectorX = (int)ceil( MapCoordToWorldSector( ms_vecCameraPosition.x - WorldSectorSize() * 0.5f ) );
    int currentSectorY = (int)ceil( MapCoordToWorldSector( ms_vecCameraPosition.y - WorldSectorSize() * 0.5f ) );
    // TODO: Add reflections culling
    // Resets scan codes if it exceeds 2^16
    SetNextScanCode();
    int sectorCount = gShadowSettings.GetUInt( "MaxSectorsAroundPlayer" );
    // TODO: replace to reflection settings
    for ( int x = -sectorCount; x < sectorCount + 1; x++ )
    {
        for ( int y = -sectorCount; y < sectorCount + 1; y++ )
        {
            CRendererRH::ScanSectorListForReflections( currentSectorX + x, currentSectorY + y );
        }
    }


    // Resets scan codes if it exceeds 2^16
    SetNextScanCode();
    m_loadingPriority = 0;
    CVisibilityPlugins::InitAlphaEntityList();
    // The scan works in grid units, so a frustum point already in world space converts back through the live grid.
    RwV2d sector[5];
    sector[0].x = MapCoordToWorldSector( points[0].x );
    sector[0].y = MapCoordToWorldSector( points[0].y );
    sector[1].x = MapCoordToWorldSector( points[5].x );
    sector[1].y = MapCoordToWorldSector( points[5].y );
    sector[2].x = MapCoordToWorldSector( points[6].x );
    sector[2].y = MapCoordToWorldSector( points[6].y );
    sector[3].x = MapCoordToWorldSector( points[9].x );
    sector[3].y = MapCoordToWorldSector( points[9].y );
    sector[4].x = MapCoordToWorldSector( points[10].x );
    sector[4].y = MapCoordToWorldSector( points[10].y );

    CWorldScan__ScanWorld( sector, 5, CRendererRH::ScanSectorList );

    sector[0].x = MapCoordToLodSector( points[0].x );
    sector[0].y = MapCoordToLodSector( points[0].y );
    sector[1].x = MapCoordToLodSector( points[1].x );
    sector[1].y = MapCoordToLodSector( points[1].y );
    sector[2].x = MapCoordToLodSector( points[2].x );
    sector[2].y = MapCoordToLodSector( points[2].y );
    sector[3].x = MapCoordToLodSector( points[3].x );
    sector[3].y = MapCoordToLodSector( points[3].y );
    sector[4].x = MapCoordToLodSector( points[4].x );
    sector[4].y = MapCoordToLodSector( points[4].y );

    CWorldScan__ScanWorld( sector, 5, CRendererRH::ScanBigBuildingList );
    // Scan for shadowcasters

    //SetNextScanCode();
    float minX = ms_vecCameraPosition.x - farPlane / 2;
    float maxX = ms_vecCameraPosition.x + farPlane / 2;
    float minY = ms_vecCameraPosition.y - farPlane / 2;
    float maxY = ms_vecCameraPosition.y + farPlane / 2;
    sector[0].x = MapCoordToLodSector( points[13].x );
    sector[0].y = MapCoordToLodSector( points[13].y );
    sector[1].x = MapCoordToLodSector( points[1].x );
    sector[1].y = MapCoordToLodSector( points[1].y );
    sector[2].x = MapCoordToLodSector( points[2].x );
    sector[2].y = MapCoordToLodSector( points[2].y );
    sector[3].x = MapCoordToLodSector( points[3].x );
    sector[3].y = MapCoordToLodSector( points[3].y );
    sector[4].x = MapCoordToLodSector( points[4].x );
    sector[4].y = MapCoordToLodSector( points[4].y );

    if ( !gShadowSettings.GetToggleField( "Enable" ) || CGame::currArea != 0 || ( CSAIdleHook::m_fShadowDNBalance >= 1.0 ) || !gShadowSettings.GetToggleField( "ScanShadowsBehindPlayer" ) )
        return;

    m_loadingPriority = 0;
    /*std::thread *tt = new std::thread[gShadowSettings.MaxSectorsAroundPlayer*2-1];
    for (int i = 0; i < gShadowSettings.MaxSectorsAroundPlayer * 2 - 1; i++)
    {
        tt[i] = std::thread(ScanShadowsMT, currentSectorX + i - gShadowSettings.MaxSectorsAroundPlayer, currentSectorY);
    }*/
    for ( int x = -sectorCount; x < sectorCount + 1; x++ )
    {
        float sectorPosX = WorldSectorToMapCoord( currentSectorX + x );
        float sectorBoundXMin = min( sectorPosX - WorldSectorSize() * 0.5f, sectorPosX + WorldSectorSize() * 0.5f );
        float sectorBoundXMax = max( sectorPosX - WorldSectorSize() * 0.5f, sectorPosX + WorldSectorSize() * 0.5f );

        for ( int y = -sectorCount; y < sectorCount + 1; y++ )
        {
            float sectorPosY = WorldSectorToMapCoord( currentSectorY + y );
            float sectorBoundYMin = min( sectorPosY - WorldSectorSize() * 0.5f, sectorPosY + WorldSectorSize() * 0.5f );
            float sectorBoundYMax = max( sectorPosY - WorldSectorSize() * 0.5f, sectorPosY + WorldSectorSize() * 0.5f );

            RW::BBox	 sectorBBox = { { sectorBoundXMin , sectorBoundYMin, -3000 },
                                        { sectorBoundXMax , sectorBoundYMax, 3000 } };
            bool isInsideLightBBox = false;
            for ( int i = 0; i < gShadowSettings.ShadowCascadeCount; i++ )
                isInsideLightBBox = isInsideLightBBox || IsAABBInsideBoundingVolume( ms_aShadowCasterBoundingPlanes[i], 5, sectorBBox );

            if ( isInsideLightBBox )
                CRendererRH::ScanSectorListForShadowCasters( currentSectorX + x, currentSectorY + y );

        }
    }
    ScanBigBuildingsForShadowCasters();
    /*for (size_t i = 0; i < gShadowSettings.MaxSectorsAroundPlayer * 2 - 1; i++)
    {
        tt[i].join();
    }
    delete[] tt;*/
    /*shadowSector[0].x = minX * 0.02 + 60.0;
    shadowSector[0].y = minY * 0.02 + 60.0;
    shadowSector[1].x = maxX * 0.02 + 60.0;
    shadowSector[1].y = maxY * 0.02 + 60.0;
    shadowSector[2].x = minX * 0.02 + 60.0;
    shadowSector[2].y = maxY * 0.02 + 60.0;
    shadowSector[3].x = maxX * 0.02 + 60.0;
    shadowSector[3].y = minY * 0.02 + 60.0;
    shadowSector[4].x = points[1].x * 0.02f + 60.0f;
    shadowSector[4].y = points[1].y * 0.02f + 60.0f;
    shadowSector[5].x = points[2].x * 0.02f + 60.0f;
    shadowSector[5].y = points[2].y * 0.02f + 60.0f;
    shadowSector[6].x = points[3].x * 0.02f + 60.0f;
    shadowSector[6].y = points[3].y * 0.02f + 60.0f;
    shadowSector[7].x = points[4].x * 0.02f + 60.0f;
    shadowSector[7].y = points[4].y * 0.02f + 60.0f;*/
    //CWorldScan__ScanWorld(sector, 5, CRenderer::ScanSectorListForShadowCasters);
    //m_loadingPriority = 0;
}

void CRendererRH::ResetLodRenderLists()
{
    ms_pLodRenderList = GetLodRenderListBase();
    ms_pLodDontRenderList = GetLodDontRenderListBase();
}

void CRendererRH::RenderShadowCasterEntity( CEntity *entity )
{
    if ( entity->m_pRwObject == nullptr )
        return;
    entity->m_bImBeingRendered = true;
    // Models with IDE flag 0x200000 have one-sided faces that have to stay visible from the sun too, which is the
    // same rule RenderOneNonRoad applies in the main pass. The cascade pass runs with back-face culling on, so
    // without this those casters lose their shadow once the sun crosses the plane of the face.
    const bool disableCulling = entity->m_nType != eEntityType::ENTITY_TYPE_VEHICLE && !entity->m_bBackfaceCulled;
    UINT savedCullMode = rwCULLMODECULLBACK;
    if ( disableCulling )
    {
        g_pRwCustomEngine->RenderStateGet( rwRENDERSTATECULLMODE, savedCullMode );
        g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, rwCULLMODECULLNONE );
    }
    // We need to render some sub-entities for peds
    if ( entity->m_nType == eEntityType::ENTITY_TYPE_PED )
    {
        CPed* ped = (CPed*)entity;
        auto jetPackTask = ped->m_pIntelligence->GetTaskJetPack();
        if ( jetPackTask && jetPackTask->m_pJetPackClump )
            _RpClumpRender( jetPackTask->m_pJetPackClump );
        CVisibilityPluginsRH::RenderWeaponsForPed( ped );
    }
    if ( entity->m_pRwObject->type == rpATOMIC )
        entity->m_pRwAtomic->renderCallBack( entity->m_pRwAtomic );
    else
        _RpClumpRender( entity->m_pRwClump );
    if ( disableCulling )
        g_pRwCustomEngine->RenderStateSet( rwRENDERSTATECULLMODE, savedCullMode );
    entity->m_bImBeingRendered = false;
}

void CRendererRH::RenderReflectionEntity( CEntity *entity )
{
    if ( entity->m_pRwObject == nullptr )
        return;
    entity->m_bImBeingRendered = true;
    if ( entity->m_pRwObject->type == rpATOMIC )
        entity->m_pRwAtomic->renderCallBack( entity->m_pRwAtomic );
    else
        _RpClumpRender( entity->m_pRwClump );
    entity->m_bImBeingRendered = false;
}

sLodListEntry *CRendererRH::GetLodRenderListBase()
{
    return &( *(sLodListEntry *)0xC8E0E0 );
}

sLodListEntry *CRendererRH::GetLodDontRenderListBase()
{
    return &( *(sLodListEntry *)0xC900C8 );
}

void CRendererRH::CalculateShadowBoundingPlanes( int shadowCascade )
{
    auto lightSpaceFrustum = g_pDeferredRenderer->m_pShadowRenderer->m_LightSpaceMatrix[shadowCascade];
    RW::V3d  LightAABBCenter = { g_pDeferredRenderer->m_pShadowRenderer->m_LightPos[shadowCascade] };
    RW::BBox lightAABB = g_pDeferredRenderer->m_pShadowRenderer->m_LightBBox[shadowCascade];
    // The shadow camera's view window is set from half the crate size (ShadowRenderer.cpp), so the two side planes sit
    // half a size from the centre, not a full size. Narrowing them can only reject a caster that is entirely behind
    // them, which the shadow map does not contain either. The Z plane has to reach the shadow camera's far clip, which
    // is the crate's Z size plus kShadowFarClipMargin, or casters in that last stretch are culled while the shadow map
    // still renders them.
    auto lightAABBX = lightAABB.getSizeX() * 0.5f;
    auto lightAABBY = lightAABB.getSizeY() * 0.5f;
    auto lightAABBZ = lightAABB.getSizeZ() + kShadowFarClipMargin;
    auto rightAxis = lightSpaceFrustum.getRightv3();
    auto upAxis = lightSpaceFrustum.getUpv3();
    auto atAxis = lightSpaceFrustum.getAtv3();
    // Calculate light frustum planes
    ms_aShadowCasterBoundingPlanes[shadowCascade][0].normal = rightAxis.getRWVector();
    ms_aShadowCasterBoundingPlanes[shadowCascade][0].distance = ( LightAABBCenter - rightAxis * lightAABBX ).
        dot( rightAxis );

    ms_aShadowCasterBoundingPlanes[shadowCascade][1].normal = ( -rightAxis ).getRWVector();
    ms_aShadowCasterBoundingPlanes[shadowCascade][1].distance = ( LightAABBCenter + rightAxis * lightAABBX ).
        dot( -rightAxis );

    ms_aShadowCasterBoundingPlanes[shadowCascade][2].normal = upAxis.getRWVector();
    ms_aShadowCasterBoundingPlanes[shadowCascade][2].distance = ( LightAABBCenter - upAxis * lightAABBY ).
        dot( upAxis );

    ms_aShadowCasterBoundingPlanes[shadowCascade][3].normal = ( -upAxis ).getRWVector();
    ms_aShadowCasterBoundingPlanes[shadowCascade][3].distance = ( LightAABBCenter + upAxis * lightAABBY ).
        dot( -upAxis );

    ms_aShadowCasterBoundingPlanes[shadowCascade][4].normal = ( -atAxis ).getRWVector();
    ms_aShadowCasterBoundingPlanes[shadowCascade][4].distance = ( LightAABBCenter + atAxis * lightAABBZ ).
        dot( -atAxis );
}

void CRendererRH::ScanShadowsMT( const int& x, const int& cs_y )
{
    int currentSectorX = (int)ceil( MapCoordToWorldSector( ms_vecCameraPosition.x - WorldSectorSize() * 0.5f ) );
    int currentSectorY = (int)ceil( MapCoordToWorldSector( ms_vecCameraPosition.y - WorldSectorSize() * 0.5f ) );
    float sectorPosX = WorldSectorToMapCoord( currentSectorX + x );
    float sectorBoundXMin = min( sectorPosX - WorldSectorSize() * 0.5f, sectorPosX + WorldSectorSize() * 0.5f );
    float sectorBoundXMax = max( sectorPosX - WorldSectorSize() * 0.5f, sectorPosX + WorldSectorSize() * 0.5f );
    int sectorCount = gShadowSettings.GetUInt( "MaxSectorsAroundPlayer" );
    for ( int y = -sectorCount; y < sectorCount + 1; y++ )
    {
        float sectorPosY = WorldSectorToMapCoord( currentSectorY + y );
        float sectorBoundYMin = min( sectorPosY - WorldSectorSize() * 0.5f, sectorPosY + WorldSectorSize() * 0.5f );
        float sectorBoundYMax = max( sectorPosY - WorldSectorSize() * 0.5f, sectorPosY + WorldSectorSize() * 0.5f );

        RW::BBox	 sectorBBox = { { sectorBoundXMin , sectorBoundYMin, -3000 },
        { sectorBoundXMax , sectorBoundYMax, 3000 } };
        bool isInsideLightBBox = false;
        for ( int i = 0; i < gShadowSettings.ShadowCascadeCount; i++ )
            isInsideLightBBox = isInsideLightBBox || IsAABBInsideBoundingVolume( ms_aShadowCasterBoundingPlanes[i], 5, sectorBBox );

        if ( isInsideLightBBox )
            CRendererRH::ScanSectorListForShadowCasters( currentSectorX + x, currentSectorY + y );

    }
}
