// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com

#include "stdafx.h"
#include "D3D1XTextureMemoryManager.h"
#include "D3D1XBaseTexture.h"

std::list<CD3D1XBaseTexture*> CD3D1XTextureMemoryManager::textureList = {};

void CD3D1XTextureMemoryManager::AddNew( CD3D1XBaseTexture* &tex )
{
    textureList.push_back( tex );
}

void CD3D1XTextureMemoryManager::Remove( CD3D1XBaseTexture * &tex )
{
    // This list is what decides whether the call owns the release. A raster outlives the registry whenever its destroy
    // was refused for want of a device, and the destroy that finally arrives then names a texture Shutdown has already
    // deleted, so only a texture the list still holds is released here. The raster's slot is cleared on both paths.
    const auto uiHeldBefore = textureList.size();
    textureList.remove( tex );
    const bool bHeld = textureList.size() != uiHeldBefore;
    if ( bHeld )
        delete tex;
    // The name the caller passed in is the raster's own slot, and it is cleared on both paths. A slot left naming
    // released memory reaches SetRaster, which hands it to a dynamic_cast, and that cast reads the object it is given,
    // so an empty slot and a stale one are not the same thing to that reader.
    tex = nullptr;
}

void CD3D1XTextureMemoryManager::Shutdown()
{
    // No parent is followed from here. A raster belongs to the engine and is released by the engine, and a destroy this
    // plugin refuses for want of a device leaves that raster's texture in this list, so a parent can already be an
    // address that was given back: a test for null says nothing about that, because the address is not null and the
    // field past it is read from released memory. The raster's own slot is left alone because RasterDestroy clears it
    // when a destroy is accepted and RasterCreate writes it when a raster is built again. What this emptying doesnt
    // reach is a raster whose destroy stays refused past the next Start, which republishes the frame gate: that raster
    // keeps a slot naming a texture deleted here, and SetRaster reads such a slot rather than clearing it.
    for ( auto &tex : textureList )
        delete tex;
    // The list outlives this call, so what it still holds names textures that no longer exist. Emptied instead of just released,
    // because a later removal compares the address a raster carries, and a new texture can be given one of these.
    textureList.clear();
}
