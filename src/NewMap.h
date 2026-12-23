#pragma once

// A brand-new map: the client files a map needs and the entries that name it (CLAUDE.md "New maps").
//
// What the game needs, traced 2026-11-16:
//   - Rasa.NET: a map_info row (map_context_id, map_name, map_version, base_region). Every row becomes a map channel at start-up
//     (MapChannelManager.MapChannelInit); Wonkavate sends the client (context id, instance, map_version, position, yaw). A map
//     without a navmesh loads (NavMeshManager: HasNavMesh false). `.teleport x y z <context id>` reaches it.
//   - The client (inputstate/wonkavator.py, gamemap.py): gamecontext.lookup[context] = (class name, context type, description,
//     map template id, level min, level max) - index 1 picks the loading screen, 3 the template; maptemplate.lookup[template] =
//     the map folder's name. gamecontextlocation, maptemplateloadingscreen and the radar tables are read with .get (optional).
//   - data/maps/<name>/<name>.map whose template version equals map_info.map_version (VersionMismatchError otherwise);
//     t<template %08x>_terrain.glm opened by path (<Maps path><name>/, else the Maps folder; FUN_004d1960) - the .thd must be
//     version 1 (FUN_0090a990); lights.xml and audioemitters.xml loaded from the folder.
// The client tables go into RasaEdit's text patch (mods/rasaedit/data/rasaedit_text.zip), so game.zip stays untouched.

#include "gamedata.h"
#include "trformats.h"

#include <map>
#include <string>
#include <vector>

namespace tr {
class AssetLibrary;
}

struct NewMapSpec {
    std::string name;                 // folder and maptemplate name: lower-case letters, digits, '_'
    std::string description;          // gamecontext description (shown nowhere the player sees, as far as traced)
    int32_t contextId = -1;           // gamecontext key = map_info.map_context_id
    int32_t templateId = -1;          // maptemplate key; the terrain archive is t<templateId %08x>_terrain.glm
    int32_t mapVersion = 1;           // the .map's template version = map_info.map_version
    int32_t contextType = 4;          // generated.client.gamecontexttype: 4 BATTLEFIELD (open world), 5 MISSION (instance), ...
    int32_t levelMin = 0, levelMax = 0;   // gamecontext fields 4 / 5 (0 = None, as most test maps)
    // Terrain: bounds centred on 0, sizeX x sizeZ metres, floor(size / 128) + 1 patches of 128 samples a side (the rule every
    // shipped .thd follows), 1 m spacing, heights 0 .. maxHeight in 4,096 steps.
    uint32_t sizeX = 1024, sizeZ = 1024;
    float maxHeight = 512.0f;
    std::string heightMapPng;         // a greyscale PNG (16-bit kept) stretched over the bounds; "" = flat
    float heightLow = 0.0f;           // the PNG's black ...
    float heightHigh = 256.0f;        // ... and white, in metres
    float flatHeight = 100.0f;        // without a PNG
    // Copied from an existing map: its texture layer list and clutter sets (byte for byte), region 0's sky / environment map /
    // ambient / music, day length, starting sky time and terrain view distances.
    std::string sourceMap;
    int32_t groundLayer = 1;          // 1-based texture layer every sample gets at full opacity; 0 = none
};

// Ids unused by the client's tables (and map_info): one past the largest.
struct NewMapIds {
    int32_t contextId = -1;
    int32_t templateId = -1;
};
NewMapIds suggestNewMapIds(tr::GameData& data, const std::vector<int32_t>& mapInfoContextIds);

// "" when the spec can be created; otherwise why not.
std::string validateNewMap(const NewMapSpec& spec, const tr::AssetLibrary& assets, tr::GameData& data,
                           const std::vector<int32_t>& mapInfoContextIds);

struct NewMapResult {
    std::string folder;                              // data/maps/<name>
    std::vector<std::string> files;                  // what was written
    // The client tables with the new entries: module stem (generated/client/gamecontext) -> Python source, for textpatch::write,
    // and dotted module name -> globals, for GameData::reloadArchives.
    std::map<std::string, std::string> moduleSources;
    std::map<std::string, tr::py::Ref> modules;
    size_t samples = 0, patches = 0;
};

// The 16-bit word of a terrain sample: 12-bit height (0 .. 4095 over bounds.min.y .. max.y) and flags 0-3 (exists, walkable,
// tribbles, completely walkable), laid out as the .tpc stores it (tr::worldHeight / terrainFlag read it back).
uint16_t terrainSampleWord(uint16_t height12, bool exists, bool walkable, bool tribbles, bool completelyWalkable);

// Builds the terrain for a spec (no files written): the source map's archive supplies nothing here.
tr::Terrain buildNewTerrain(const NewMapSpec& spec);

// Writes data/maps/<name>/ (the .map, the terrain archive, lights.xml, audioemitters.xml) under the game root, and returns the client
// table sources. Refuses (throws tr::FormatError) when validateNewMap does; a folder it created is removed again on failure.
NewMapResult createNewMap(const NewMapSpec& spec, const tr::AssetLibrary& assets, tr::GameData& data,
                          const std::vector<int32_t>& mapInfoContextIds);
