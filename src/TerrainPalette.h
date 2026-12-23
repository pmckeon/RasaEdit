#pragma once

// Terrain texture layers across the game, for the Map workspace's Terrain layers panel (ClientTerrainLayers.cpp).
//
// A map's terrain archive (data/maps/<map>/t<template>_terrain.glm) holds its texture layer list, *_texlayers.tab: per layer a name,
// a texture path ("assets/art/export/image/<file>.dds" in every shipped entry - the file itself is in the game's image archives),
// version 4 adds a normal and an "extra" map, a scale (metres per repeat) and the clutter sets (*_tribbleset.tab of the same archive)
// that grow on it. Terrain samples name layers by their 1-based position in that list (tr::textureLayerOf), and where two layers are
// painted over each other the higher one covers the lower (tr::slotRelativeOpacity), so the list's order matters and reordering or removing
// an entry renumbers the samples (tr::remapTerrainLayers).
//
// The palette: every map's layers and clutter sets, and every texture any map's layers use, so a map can take a texture or a whole
// layer (with its clutter) from another one. New textures are encoded DXT1 with mip levels (what 121 + 23 of the shipped layer textures
// are, at 512 or 1024) and go into RasaEdit's patch archive.

#include "assetlibrary.h"
#include "image.h"
#include "trformats.h"

#include <string>
#include <vector>

struct TerrainMapLayers {
    std::string map;                              // map folder name
    uint32_t layersVersion = 0;
    std::vector<tr::TextureLayer> layers;
    std::vector<tr::TribbleSetBlock> tribbleSets;
};

struct TerrainTextureUse {
    size_t map = 0;                               // index into TerrainPalette::maps
    size_t layer = 0;                             // index into that map's layers
};

struct TerrainPaletteTexture {
    std::string file;                             // bare file name as the first layer naming it writes it
    std::vector<TerrainTextureUse> uses;          // diffuse textures only
    std::vector<TerrainTextureUse> normalUses;    // as a normal / extra map
};

struct TerrainPalette {
    std::vector<TerrainMapLayers> maps;
    std::vector<TerrainPaletteTexture> textures;  // sorted by file name, case ignored
    std::vector<std::string> errors;
    const TerrainPaletteTexture* find(const std::string& file) const;
};

// Reads every map's terrain archive (the maps without terrain are left out).
TerrainPalette scanTerrainPalette(const tr::AssetLibrary& assets, const std::vector<std::string>& mapNames);

std::string terrainTextureFile(const std::string& path);          // after the last / or \ (the name the archives index)
std::string terrainTexturePath(const std::string& file);          // "assets/art/export/image/<file>", the shipped form

// Square, resized (box filter when shrinking, bilinear when growing), DXT1 with a full mip chain.
tr::RgbaImage resizeImage(const tr::RgbaImage& image, uint32_t width, uint32_t height);
tr::Bytes encodeTerrainTexture(const tr::RgbaImage& image, uint32_t size);

// The clutter sets a layer names, copied from another map's sets into `into` (raw, as stored). A set of the same name already in
// `into` is used as it is when its bytes are the same; otherwise the copy is renamed "<name> (<fromMap>)" and the layer's list follows.
// Returns the layer as it should be added; `notes` gets one line per set copied or renamed.
tr::TextureLayer copyLayerClutter(const tr::TextureLayer& layer, const std::vector<tr::TribbleSetBlock>& from, const std::string& fromMap,
                                  std::vector<tr::TribbleSetBlock>& into, std::vector<std::string>& notes);
// A set block under another name (the name is the block's first string).
tr::TribbleSetBlock renamedTribbleSet(const tr::TribbleSetBlock& set, const std::string& name);

// The terrain archive's files with the given layer list and clutter sets: every entry read and kept as it is, *_texlayers.tab and
// *_tribbleset.tab replaced (the clutter file added when the archive has none and `sets` is not empty), and with `samplesChanged` every
// patch rewritten from `terrain` (after a remap). For tr::buildGlmArchive.
std::vector<tr::GlmSource> terrainArchiveWithLayers(const tr::GlmArchive& archive, const tr::Terrain& terrain, bool samplesChanged,
                                                    const std::vector<tr::TextureLayer>& layers, uint32_t layersVersion,
                                                    const std::vector<tr::TribbleSetBlock>& sets, uint32_t setsVersion);
// The version to write: the file's own, raised to 4 when a layer has a normal or extra map (version 3 cannot hold them).
uint32_t textureLayersVersionFor(const std::vector<tr::TextureLayer>& layers, uint32_t loadedVersion);
