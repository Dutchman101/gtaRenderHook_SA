#pragma once
#include <game_sa\CEntity.h>
#include <game_sa\CLinkList.h>

class CStreamingRH
{
public:
    static void Patch();
    /*
        Fixed function for original GTA SA memory leak when there is more than 1000 entities
        streamed simultaneously.
    */
    static CLink<CEntity*>* AddEntity( CEntity *pEntity );
    // Set while the streamed rw object list refused an insert; the shadow scan checks it before recreating a caster.
    static bool IsStreamedObjectListFull();
    // Raises both limits; called at load and from the hook over CStreaming::Init2. The frame path re-raises a lowering.
    static void RaiseStreamedObjectLimits( bool bReport = true );
    // Asks the frame path to re-raise the 2 Init2 operands; the streaming thread cant write code bytes, so it only flags.
    static void RequestStreamedObjectLimitReassert();
    static void ReassertStreamedObjectLimitsOnFrame();
    // Runs in place of the call to CExternalScripts::initialize inside CStreaming::Init2, which is after every module has
    // written and before the list is sized. Its argument list is the displaced stub's, forwarded as is.
    static int __fastcall ReassertStreamedObjectLimits( int iThis, int iReserved );
};

