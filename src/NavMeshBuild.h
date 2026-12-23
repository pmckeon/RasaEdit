#pragma once

// Building a server navmesh from the client's own collision (the Navmesh workspace, NavMeshWorkspace).
//
// Rasa.NET's NavMeshManager reads <map>.nav (a Detour tiled mesh in DotRecast's MSET format, tr::readNavMesh / tr::writeNavMesh)
// and <map>.cover (gzip "RCOV": collision triangles in a BVH plus a terrain height grid; Rasa.Navigation/CoverMesh.cs). Rasa.NavMesh
// builds both with DotRecast; this builds them with recastnavigation (external/recastnavigation, the C++ original DotRecast ports)
// from what the client collides with (CLAUDE.md "What the client collides with", "The collision manager"):
//   - the terrain heightmap, quads of terrainStep samples, steeper than terrainMaxSlope left out (Rasa.NavMesh's rule), and terrain
//     holes (samples whose flag 0 is clear) cut out - Rasa.NavMesh feeds hole samples as ground;
//   - every map entity's walkable surfaces (BVWS on a bone that has a WSName), placed by the skeleton's bind chain and the entity,
//     unless the entity's .map flag bit 1 (0x2, IgnoreWS) is set - Rasa.NavMesh places each bone by its own local transform and also
//     feeds surfaces without WSName and box volumes, which the client ignores on map objects;
//   - the .map's generated collision volumes (ABV boxes / cylinders / capsules / spheres, collidees in the client's collision
//     manager), triangulated.
// The Recast steps and their parameters follow Rasa.NavMesh's NavMeshBuilder / BuildSettings (watershed regions, all three span
// filters, walkable area 0x3f), tile by tile like recastnavigation's tiled sample; polygons get area 0 / flags 0x01, or area 1 /
// flags 0x03 when most of their vertices lie more than 2 m under the heightmap (NavMeshBuilder.IsUnderTerrain).

#include "assetlibrary.h"
#include "navmesh.h"
#include "trformats.h"
#include "RasaNetMapUsables.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

class dtNavMesh;
class dtNavMeshQuery;

struct NavBuildSettings {
    float cellSize = 0.4f;
    float cellHeight = 0.2f;
    float agentHeight = 2.0f;
    float agentRadius = 0.6f;
    float agentMaxClimb = 0.9f;
    float agentMaxSlope = 50.0f;
    int tileSize = 128;                         // cells
    int borderSize = -1;                        // cells; -1 = the least the agent radius needs (3 + ceil(radius / cell))
    int regionMinSize = 8;                      // cells per side (area = size squared)
    int regionMergeSize = 20;
    float edgeMaxLength = 12.0f;
    float edgeMaxError = 1.3f;
    int vertsPerPoly = 6;
    float detailSampleDistance = 6.0f;          // in cells, as Recast's sample (x cell size)
    float detailSampleMaxError = 1.0f;          // in cell heights
    int terrainStep = 2;                        // heightmap samples per terrain quad
    float terrainMaxSlope = 60.0f;              // steeper terrain triangles are not fed
    bool cutTerrainHoles = true;                // the client's holes (flag 0 clear) cut out
    bool walkableMask = false;                  // terrain quads holding an unwalkable sample (m_bWalkable clear) fed as obstacles
    bool generatedVolumes = true;               // the .map's generated ABVs
    bool mapFixes = true;                       // Rasa.NavMesh's corrections for the map (rasanet::NavMapFixes)
    int threads = 0;                            // 0 = the hardware's
};
// Rasa.NavMesh's BuildSettings defaults and its "wilderness-horizontal-v1" profile (BuildSettings.WildernessHorizontal).
NavBuildSettings rasaNavMeshDefaults();
NavBuildSettings rasaWildernessProfile();
// Its fine grid (BuildSettings.Fine: 0.2 m cells, 2 m edges, half the height error), which MapNavFixes uses for whole maps or tiles.
NavBuildSettings rasaFineProfile();
// `settings` on the fine grid: the grid, region, edge and detail values of rasaFineProfile, the agent and input options kept.
NavBuildSettings onFineGrid(const NavBuildSettings& settings);
// The settings a map is built with: on the fine grid when its fixes say so for the whole map.
NavBuildSettings settingsForMap(const NavBuildSettings& settings, const rasanet::NavMapFixes* fixes);

// The triangles fed to Recast. Terrain triangles come first, then entity surfaces and generated volumes.
struct NavInput {
    std::vector<float> vertices;                // x, y, z
    std::vector<int> triangles;                 // 3 indices each
    std::vector<uint8_t> obstacle;              // per triangle: 1 = never walkable (an excluded entity's: NPCs go around it)
    size_t terrainTriangles = 0, surfaceTriangles = 0, volumeTriangles = 0;
    size_t steepTerrainQuads = 0, holeQuads = 0, unwalkableQuads = 0;
    size_t entitiesWithSurfaces = 0, entitiesIgnored = 0, unnamedSurfaceBones = 0, volumes = 0;
    size_t excludedEntities = 0, obstacleTriangles = 0;
    // Excluded entities' footprints: the triangles of their solid pieces (as drawn, placed in the world), each cutting the navmesh
    // wherever its plan (x, z) covers a cell between the entity's lowest point - climb and highest + climb.
    std::vector<float> cutTriangles;            // 9 floats each (three x, y, z)
    std::vector<float> cutRanges;               // 2 floats per cut triangle: the entity's min y, max y
    size_t cutEntities = 0;                     // excluded entities with solid pieces
    std::vector<uint64_t> excludedWithoutSolid; // excluded entities with nothing to cut (only effect pieces, or no model)
    // Rasa.NavMesh's corrections for the map (NavBuildSettings::mapFixes): terrain left out, links, and the world rectangles (min x,
    // min z, max x, max z) of the tiles built on the fine grid.
    size_t terrainCutTriangles = 0;
    std::vector<std::pair<tr::Vec3, tr::Vec3>> offMeshLinks;
    std::vector<std::array<float, 4>> fineRects;
    tr::Bounds bounds;
    bool empty() const { return triangles.empty(); }
};
// The map entities' meshes are named by the caller (class -> .geo, GameData::classMeshName; "" = none). Entities whose ids are in
// `excluded` (the Navmesh workspace's exclusions) still go in - their surfaces and generated volumes block - but their triangles are
// never walkable (Recast area RC_NULL_AREA), and the plan of their solid pieces is cut out of the navmesh (whatever lies under or
// on the model within its height): creatures path around them, not over them. Solid = not an effect piece (TRAdditive*, TRRefract,
// TRWater*, TRSphBillboard, Additive / Translucent phase) and full detail (LOD 0, not swap 99) - generateCollision's rule.
// `fixes` = Rasa.NavMesh's corrections for the map (nullptr = none). Their fine tiles are numbered on Rasa.NavMesh's own tile grid,
// whose origin (the server's .nav origin, `gridOrigin`) need not be this input's: nullptr = taken to be the same. A map with an entry
// also takes its terrain heights as Rasa.NavMesh reads them (serverHeight in NavMeshBuild.cpp).
NavInput gatherNavInput(const tr::MapBundle& map, const std::vector<std::string>& entityMeshes, const tr::AssetLibrary& assets,
                        const NavBuildSettings& settings, const std::set<uint64_t>& excluded = {},
                        const rasanet::NavMapFixes* fixes = nullptr, const tr::Vec3* gridOrigin = nullptr);
// Whether a model has a solid piece (so excluding its entity cuts something).
bool hasSolidPieces(const std::string& mesh, const tr::AssetLibrary& assets);

// A brush stroke over the navmesh (the Navmesh workspace's Paint / Erase): dabs of a vertical cylinder, `radius` across, from the
// surface point it was dabbed on - `height` to + `height`. Erase removes the walkable surface inside it after the erosion (what is
// erased goes, no agent-radius margin around it). Paint makes the surfaces inside it walkable whatever the slope test, the ledge and
// low-hanging filters and the erosion decided, wherever a creature still has its height of headroom (a surface with no geometry
// under it cannot be painted: the navmesh lies on something). Strokes apply in order: a later one wins where they overlap.
struct NavBrushStroke {
    bool erase = false;
    float radius = 2.0f, height = 2.0f;
    std::vector<tr::Vec3> dabs;
};

// The tile grid a build lays over its input (row-major tile index z * tilesX + x).
struct NavTileGrid {
    int tilesX = 0, tilesZ = 0;
    float originX = 0, originZ = 0, tileWorld = 0, borderWorld = 0;
    bool valid = false;
};
NavTileGrid navTileGrid(const NavInput& input, const NavBuildSettings& settings);
// The tiles whose result a stroke changes (their border-widened rectangles overlap one of its dabs).
std::set<int> tilesTouched(const NavTileGrid& grid, const NavBrushStroke& stroke);

// A build running on worker threads. Start it, poll done(), then take the result.
class NavMeshBuild {
public:
    struct Result {
        bool ok = false;
        std::string error;
        tr::NavMesh mesh;
        size_t tilesX = 0, tilesZ = 0, tilesWithPolys = 0, polygons = 0, underground = 0, failedTiles = 0;
        std::set<int> failedTileIndices;
        size_t fineTiles = 0;                   // tiles on the fine grid (NavInput::fineRects)
        size_t links = 0;                       // off-mesh links in the mesh
        size_t tilesRebuilt = 0;                // a patch: the tiles built again (the rest copied from the previous result)
        double seconds = 0;
        std::vector<std::string> log;
    };
    // A whole build. Brush strokes apply to every tile they touch.
    NavMeshBuild(std::shared_ptr<const NavInput> input, const NavBuildSettings& settings, const tr::Terrain* terrain,
                 std::vector<NavBrushStroke> strokes = {});
    // A patch: only `tiles` are built again (with the same input and settings as `previous`); the other tiles are copied from it.
    NavMeshBuild(std::shared_ptr<const NavInput> input, const NavBuildSettings& settings, const tr::Terrain* terrain,
                 std::vector<NavBrushStroke> strokes, const Result& previous, std::set<int> tiles);
    ~NavMeshBuild();
    void cancel() { cancel_ = true; }
    bool done() const { return done_; }
    int tilesDone() const { return tilesDone_; }
    int tilesTotal() const { return tilesTotal_; }
    Result& result() { return result_; }       // valid once done()

private:
    void run();
    std::shared_ptr<const NavInput> input_;
    NavBuildSettings settings_;
    const tr::Terrain* terrain_;
    std::vector<NavBrushStroke> strokes_;
    std::unique_ptr<Result> previous_;          // a patch's starting point (copied: the caller's result may change meanwhile)
    std::set<int> patchTiles_;
    std::atomic<bool> cancel_{false}, done_{false};
    std::atomic<int> tilesDone_{0}, tilesTotal_{0};
    Result result_;
    std::thread thread_;
};

// Detour queries on a navmesh (a built one or a .nav read from disk), as Rasa.Navigation's NavMeshQuery runs them: polygons searched
// within (4, 8, 4) m of a point, every polygon allowed, FindPath then FindStraightPath.
class NavQuery {
public:
    explicit NavQuery(const tr::NavMesh& mesh);
    ~NavQuery();
    bool valid() const { return navMesh_ != nullptr; }
    const std::string& error() const { return error_; }
    // The nearest point on the mesh, false when none is within the search extents.
    bool nearest(const tr::Vec3& p, tr::Vec3& out, bool* underground = nullptr) const;
    // The path's corners (start and end included); complete = the end polygon was reached. False when either end is off the mesh.
    bool findPath(const tr::Vec3& start, const tr::Vec3& end, std::vector<tr::Vec3>& corners, bool& complete, int& polys) const;
private:
    dtNavMesh* navMesh_ = nullptr;
    dtNavMeshQuery* query_ = nullptr;
    std::string error_;
};

// The map's cover file (Rasa.Navigation CoverMesh, version 1) from the same input: the triangles after the terrain's in a BVH (leaves
// of at most 4, split at the median along the centres' longest axis, as CoverMesh.Build), and the terrain as a grid of heights at the
// cell centres every terrainStep samples - NaN where there is no terrain or (cutTerrainHoles) a hole.
std::vector<uint8_t> buildCoverFile(const NavInput& input, const tr::Terrain* terrain, const NavBuildSettings& settings);
