// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#include "stdafx.h"
#include "CVisibilityPluginsRH.h"
#include "DeferredRenderer.h"
#include "Renderer.h"
#include "mta/bridge/MtaBridge.h"
#include <game_sa\CPed.h>
#include <game_sa\common.h>
RwV3d &g_vParachuteOffset = *(RwV3d*)0x8D60B0;
RwV3d &g_vSecondWeaponOffset = *(RwV3d*)0x8D60A4;
RwV3d &g_vSecondWeaponAxis = *(RwV3d*)0x8D6098;

// hope this will be added to pluginsdk soon
RwV3d& CPedIK__YaxisIK = *(RwV3d *)0x8D2338;
std::list<CPed*> CVisibilityPluginsRH::ms_weaponPeds = {};
void CVisibilityPluginsRH::RenderWeaponPedsNoMuzzleFlash()
{
    for ( CPed* pedWithWeapon : ms_weaponPeds )
        RenderWeaponsForPed( pedWithWeapon );
}

void CVisibilityPluginsRH::RenderWeaponsForPed( CPed * pedWithWeapon )
{
    if ( pedWithWeapon == nullptr || pedWithWeapon->m_pRwObject == nullptr )
        return;

    // The weapon is drawn here rather than through CPed::RenderWeapon, so this path opens its own entity scope.
    if ( pedWithWeapon->m_pWeaponObject == nullptr )
        return;

    {
        // Bounds-check the game-supplied slot; widening each side avoids signedness warnings.
        const long long llWeaponSlots = static_cast<long long>( sizeof( pedWithWeapon->m_aWeapons ) / sizeof( pedWithWeapon->m_aWeapons[0] ) );
        const long long llWeaponSlot = static_cast<long long>( pedWithWeapon->m_nActiveWeaponSlot );
        if ( llWeaponSlot < 0 || llWeaponSlots <= llWeaponSlot )
            return;
        auto pedWeaponType = pedWithWeapon->m_aWeapons[llWeaponSlot].m_nType;
        bool isParachute = pedWeaponType == eWeaponType::WEAPON_PARACHUTE;

        auto boneID = !isParachute ? 24 : 3;
        auto animHierarchy = GetAnimHierarchyFromSkinClump( pedWithWeapon->m_pRwClump );
        if ( animHierarchy == nullptr )
            return;
        auto matrixID = RpHAnimIDGetIndex( animHierarchy, boneID );
        // A custom ped skeleton can be missing the hand bone, and RpHAnimIDGetIndex reports that as -1, so a
        // negative result indexes the matrix array out of bounds and the weapon is drawn from other memory.
        if ( matrixID < 0 )
            return;
        auto matrixArray = RpHAnimHierarchyGetMatrixArray( animHierarchy );
        if ( matrixArray == nullptr )
            return;
        auto matrix = matrixArray[matrixID];
        auto weaponFrame = (RwFrame*)rwObjectGetParent( pedWithWeapon->m_pWeaponObject );
        if ( weaponFrame == nullptr )
            return;

        memcpy( &weaponFrame->modelling, &matrix, sizeof( RwMatrix ) );

        if ( isParachute )
        {
            RwMatrixTranslate( &weaponFrame->modelling, &g_vParachuteOffset, rwCOMBINEPRECONCAT );
            RwMatrixRotate( &weaponFrame->modelling, &CPedIK__YaxisIK, 90.0f, rwCOMBINEPRECONCAT );
        }
        // The entity scope opens at the 1st statement that reaches the renderer.
        CMtaBridge* pMtaBridge = CMtaBridge::GetActiveBridge();
        bool bEntityRenderEntered = false;
        const bool bEntityRenderOpened = pMtaBridge == nullptr || pMtaBridge->BeginMtaEntityRender( pedWithWeapon, bEntityRenderEntered );
        CMtaBridge::MtaEntityRenderScope mtaEntityScope( pMtaBridge, pedWithWeapon, bEntityRenderEntered );
        if ( !bEntityRenderOpened )
            return;

        DisableGunFlashAlpha( pedWithWeapon );
        //pedWithWeapon->SetGunFlashAlpha(false);
        RwFrameUpdateObjects( weaponFrame );
        RpClumpRender( (RpClump *)pedWithWeapon->m_pWeaponObject );

        auto weapInfo = CWeaponInfo::GetWeaponInfo( pedWeaponType, pedWithWeapon->GetWeaponSkill() );
        if ( weapInfo != nullptr && weapInfo->m_nFlags.bTwinPistol )
        {
            matrixID = RpHAnimIDGetIndex( animHierarchy, 34 );
            // Without the second hand bone there is nothing to place the left weapon from, and drawing it at the
            // first bone would put both weapons in one hand.
            if ( matrixID >= 0 )
            {
                matrix = matrixArray[matrixID];
                memcpy( &weaponFrame->modelling, &matrix, sizeof( RwMatrix ) );
                // The two vectors below are passed opposite to their names, which matches the values GTA stores at
                // those addresses. Swapping them needs the live contents of both, so the pairing stays as it is.
                RwMatrixRotate( &weaponFrame->modelling, &g_vSecondWeaponOffset, 180.0, rwCOMBINEPRECONCAT );
                RwMatrixTranslate( &weaponFrame->modelling, &g_vSecondWeaponAxis, rwCOMBINEPRECONCAT );
                //pedWithWeapon->SetGunFlashAlpha(true);
                DisableGunFlashAlpha( pedWithWeapon );
                RwFrameUpdateObjects( weaponFrame );
                RpClumpRender( (RpClump *)pedWithWeapon->m_pWeaponObject );
            }
        }
        pedWithWeapon->ResetGunFlashAlpha();
    }
}

void CVisibilityPluginsRH::AddPedWithWeapons( CPed * ped )
{
    ms_weaponPeds.push_back( ped );
}

void CVisibilityPluginsRH::ClearWeaponPedsList()
{
    ms_weaponPeds.clear();
}

RpAtomic* CVisibilityPluginsRH::RenderAlphaAtomic( RpAtomic *atomic, int fadeAlpha )
{
    if ( atomic == nullptr || atomic->geometry == nullptr )
        return atomic;
    RwUInt8 savedAlpha[160];
    RpGeometry *geometry = atomic->geometry;
    RwUInt32 oldFlags = geometry->flags;
    geometry->flags = oldFlags | rpGEOMETRYMODULATEMATERIALCOLOR;

    const RwInt32 numMaterials = min( geometry->matList.numMaterials, 160 );
    const RwUInt8 clampedFade  = static_cast<RwUInt8>( max( 0, min( fadeAlpha, 255 ) ) );
    for ( RwInt32 i = 0; i < numMaterials; ++i )
    {
        RpMaterial *mat = geometry->matList.materials[i];
        savedAlpha[i] = mat->color.alpha;
        if ( mat->color.alpha > clampedFade )
            mat->color.alpha = clampedFade;
    }

    const bool prevFading = CRendererRH::FadingPass;
    CRendererRH::FadingPass = ( m_uiDeferredStage == 1 );
    ( (RpAtomic * (__cdecl *)( RpAtomic * ))0x7491C0 )( atomic );
    CRendererRH::FadingPass = prevFading;

    for ( RwInt32 i = 0; i < numMaterials; ++i )
    {
        geometry->matList.materials[i]->color.alpha = savedAlpha[i];
    }
    geometry->flags = oldFlags;
    return atomic;
}

void CVisibilityPluginsRH::Patch()
{
    InstallCall( 0x5E7859, AddPedWithWeapons );
    RedirectJump( 0x732480, RenderAlphaAtomic );
}

void CVisibilityPluginsRH::DisableGunFlashAlpha( CPed *ped )
{
    if ( !ped->m_pGunflashObject )
        return;
    auto gunFlash = GetFirstObject( ped->m_pGunflashObject );
    if ( gunFlash )
        CVehicle::SetComponentAtomicAlpha( (RpAtomic*)gunFlash, 0 );
}