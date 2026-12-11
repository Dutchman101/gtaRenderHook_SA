// This is an open source non-commercial project. Dear PVS-Studio, please check it.
// PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com

#include "stdafx.h"
#include "D3D1XTextureMemoryManager.h"
#include "D3D1XBaseTexture.h"

std::unordered_set<CD3D1XBaseTexture*> CD3D1XTextureMemoryManager::textureList = {};

void CD3D1XTextureMemoryManager::AddNew( CD3D1XBaseTexture* &tex )
{
    // A texture added twice is held once, which is what the single release in Remove needs: the container answers
    // whether it holds the texture at all, not how many times it was told about it.
    textureList.insert( tex );
}

void CD3D1XTextureMemoryManager::Remove( CD3D1XBaseTexture * &tex )
{
    // This list is what decides whether the call owns the release. Shutdown deletes every texture the list holds and
    // empties it, while the rasters that name those textures belong to the engine and are untouched there, so a destroy
    // arriving after that teardown names a texture this side has already deleted. Only a texture the list still holds is
    // released here.
    const bool bHeld = textureList.erase( tex ) != 0;
    if ( bHeld )
        delete tex;
    // The name the caller passed in is the raster's own slot, and it is cleared on both paths. A slot left naming
    // released memory reaches SetRaster, which hands it to a dynamic_cast, and that cast reads the object it is given,
    // so an empty slot and a stale one are not the same thing to that reader.
    tex = nullptr;
}

void CD3D1XTextureMemoryManager::Shutdown()
{
    // No parent is followed from here. Every texture in this list was added by RasterCreate and no raster references
    // another, so the rasters behind these textures are engine-owned and can already be addresses that were given back:
    // a test for null says nothing about that, because the address is not null and the field past it is read from
    // released memory. The rasters' own slots are left alone because RasterDestroy clears one when a destroy is
    // accepted and RasterCreate writes it whenever the raster is built again. What this emptying does not reach is a
    // raster that is neither destroyed nor rebuilt, whose slot keeps naming a texture deleted here until something
    // samples it; SetRaster reads such a slot rather than clearing it, and the RasterCreate reset is what eventually
    // covers it.
    // The destructors below free device resources only and never touch this container, which is what keeps the loop
    // below safe: an insertion from a destructor would rehash and invalidate the iterator the loop holds.
    for ( auto &tex : textureList )
        delete tex;
    // The list outlives this call, so what it still holds names textures that no longer exist. Emptied instead of just released,
    // because a later removal compares the address a raster carries, and a new texture can be given one of these.
    textureList.clear();
}
