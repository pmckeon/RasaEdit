#pragma once

// The use states Rasa.NET gives the usables the client's own .map files place (Rasa.Game/Managers/MapUsables.cs, read 2026-10-20).
// The client makes every .map entity itself, and a usable among them has no state - no state effect, no state animation - until
// the server sends one (usable.py: Usable.__init__ leaves _curStateId None; only Recv_UsableInfo / Recv_ForceState / Recv_Use set
// it). Rasa.NET keeps those states in code, not in the World database: the table `MapUsables.All` of (map context id, entity id,
// class, position, state, ...), written through a few helpers (DissectionTable, Running, Monitor, ...). The editor reads that source
// file - so it follows upstream changes - rather than copying it: Rasa.Game/Data/UseObjectState.cs for the state names,
// MapUsables.cs for the map constants, the helpers and the table.
#include "trformats.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace rasanet {

struct MapUsableStates {
    std::map<uint64_t, int32_t> states;     // entity id -> use state, for one map context
    std::string error;                       // why nothing was read ("" = read, or no Rasa.NET source found)
    std::string source;                      // the MapUsables.cs that was read
};

// The Rasa.NET source folder (the one holding src/Rasa.Game/Managers/MapUsables.cs, or src itself, or Rasa.Game): `configured`
// when set, else found walking up from the World database file's folder (the server's bin folder sits inside the source tree).
std::string findSource(const std::string& configured, const std::string& databasePath);

// The states Rasa.NET sends for the usables of map context `mapContextId`, read from the source at `sourceRoot`.
MapUsableStates mapUsableStates(const std::string& sourceRoot, uint32_t mapContextId);

// Rasa.NavMesh's corrections to one map's navmesh (Rasa.NavMesh/MapNavFixes.cs, read from the source like MapUsables.cs): what its
// builder applies whenever it builds that map without a --profile, where the ordinary build leaves parts no path joins.
struct NavMapFixes {
    bool found = false;                      // the table has an entry for the map
    bool fine = false;                       // the whole map on the fine grid (BuildSettings.Fine)
    std::vector<std::pair<int, int>> fineTiles;                     // x, z on the 51.2 m tile grid: these tiles only on the fine grid
    std::vector<std::pair<tr::Vec3, tr::Vec3>> terrainCuts;         // boxes (min, max): terrain triangles with their centre inside are left out
    std::vector<std::pair<tr::Vec3, tr::Vec3>> offMeshLinks;        // two-way links from point to point
    std::string error;                       // the source was found but not understood (then nothing is applied)
    std::string source;                      // the MapNavFixes.cs that was read ("" = no Rasa.NET source, or an older one without it)
};
NavMapFixes navMapFixes(const std::string& gameSourceFolder, const std::string& mapName);

// The server's navmesh folder (<map name>.nav files, Rasa.Navigation/NavMeshFile.cs): `configured` when set, else - as the server's
// NavMeshManager.ResolveDirectory falls back to it - the `navmesh` folder of the repository holding Rasa.NET.sln above the Rasa.Game
// folder findSource returned. "" when there is none.
std::string navMeshFolder(const std::string& configured, const std::string& gameSourceFolder);
// The navmesh file of a map (its client folder name, lower case, + ".nav") in that folder.
std::string navMeshFile(const std::string& folder, const std::string& mapName);

}  // namespace rasanet
