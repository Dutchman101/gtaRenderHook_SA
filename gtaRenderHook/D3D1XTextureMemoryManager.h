#pragma once
class CD3D1XBaseTexture;
/*!
    \class CD3D1XTextureMemoryManager
    \brief Texture management class

    This class manages textures lifecycle
*/
class CD3D1XTextureMemoryManager
{
public:
    // Chosen for removal rather than for order: every raster destruction removes one entry, and a removal that scans
    // the whole container costs the live texture count on a path that runs per texture rather than per frame. A pool
    // would trade that for a fixed ceiling on live textures, which this does not impose. Nothing outside this manager
    // reads it, so no order is promised to anyone.
    static std::unordered_set<CD3D1XBaseTexture*> textureList;
    /*!
        Adds texture reference to texture list.
    */
    static void AddNew( CD3D1XBaseTexture* &texture );
    /*!
        Removes texture reference from texture list.
    */
    static void Remove( CD3D1XBaseTexture* &texture );
    /*
        Cleans up all texture references.
    */
    static void Shutdown();
};

