// NavMeshBuild.cpp - see NavMeshBuild.h.
#include "NavMeshBuild.h"

#include "geofile.h"

#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"
#include "DetourNavMeshQuery.h"
#include "Recast.h"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <mutex>

NavBuildSettings rasaNavMeshDefaults() { return NavBuildSettings{}; }

NavBuildSettings rasaWildernessProfile() {
    NavBuildSettings s;
    s.cellSize = 0.2f;
    s.cellHeight = 0.2f;
    s.agentHeight = 2.0f;
    s.agentRadius = 0.6f;
    s.agentMaxClimb = 0.9f;
    s.agentMaxSlope = 50.0f;
    s.tileSize = 256;
    s.borderSize = 10;
    s.regionMinSize = 16;
    s.regionMergeSize = 40;
    s.edgeMaxLength = 12.0f;
    s.edgeMaxError = 2.6f;
    s.vertsPerPoly = 6;
    s.detailSampleDistance = 12.0f;
    s.detailSampleMaxError = 1.0f;
    s.terrainStep = 2;
    s.terrainMaxSlope = 60.0f;
    return s;
}

NavBuildSettings rasaFineProfile() {
    NavBuildSettings s;
    s.cellSize = 0.2f;
    s.cellHeight = 0.2f;
    s.tileSize = 256;
    s.borderSize = 10;
    s.regionMinSize = 16;
    s.regionMergeSize = 40;
    s.edgeMaxLength = 2.0f;
    s.edgeMaxError = 1.3f;
    s.detailSampleDistance = 6.0f;
    s.detailSampleMaxError = 0.5f;
    return s;
}

NavBuildSettings onFineGrid(const NavBuildSettings& settings) {
    NavBuildSettings s = rasaFineProfile();
    s.agentHeight = settings.agentHeight;
    s.agentRadius = settings.agentRadius;
    s.agentMaxClimb = settings.agentMaxClimb;
    s.agentMaxSlope = settings.agentMaxSlope;
    s.borderSize = std::max(s.borderSize, int(std::ceil(s.agentRadius / s.cellSize)) + 3);
    s.vertsPerPoly = settings.vertsPerPoly;
    s.terrainStep = settings.terrainStep;
    s.terrainMaxSlope = settings.terrainMaxSlope;
    s.cutTerrainHoles = settings.cutTerrainHoles;
    s.walkableMask = settings.walkableMask;
    s.generatedVolumes = settings.generatedVolumes;
    s.mapFixes = settings.mapFixes;
    s.threads = settings.threads;
    return s;
}

NavBuildSettings settingsForMap(const NavBuildSettings& settings, const rasanet::NavMapFixes* fixes) {
    return fixes && settings.mapFixes && fixes->fine ? onFineGrid(settings) : settings;
}

namespace {

tr::Vec3 rotate(const tr::Quat& q, const tr::Vec3& v) {
    const tr::Vec3 u{q.x, q.y, q.z};
    const tr::Vec3 t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
    return tr::Vec3{v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z), v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

// An entity's placement: scale, rotation, translation (placementMatrix).
tr::Vec3 placed(const tr::MapEntity& e, const tr::Vec3& v) {
    const tr::Vec3 r = rotate(e.orientation, tr::Vec3{v.x * e.scale, v.y * e.scale, v.z * e.scale});
    return tr::Vec3{r.x + e.location.x, r.y + e.location.y, r.z + e.location.z};
}

// The stored 12-bit height of a sample whatever its hole flag (as the game reads height and flags apart; Rasa.NavMesh likewise).
float rawHeight(const tr::Terrain& terrain, uint32_t row, uint32_t column) {
    return tr::worldHeight(terrain.header, uint16_t(terrain.sampleAt(row, column).word | 0x100));
}
// Rasa.NavMesh's reading of a sample's height (Rasa.ClientData TerrainHeightmap): the whole big-endian word, its low flag bits
// included, x maxY / 65535 - up to a few centimetres above the game's 12-bit height. A map with corrections is fed these heights: the
// corrections were made and checked on them, and a step at the climb limit joins or parts by those centimetres (Village Ruins' deck).
float serverHeight(const tr::Terrain& terrain, uint32_t row, uint32_t column) {
    const uint16_t word = terrain.sampleAt(row, column).word;
    return float(uint16_t((word << 8) | (word >> 8))) * (terrain.header.bounds.max.y / 65535.0f);
}
bool holeSample(const tr::Terrain& terrain, uint32_t row, uint32_t column) { return !tr::terrainFlag(terrain.sampleAt(row, column).word, 0); }

// Rasa.NavMesh's TerrainHeightmap.Height: the sample at or below (x, z), its stored height; false off the grid or without data.
bool sampleHeight(const tr::Terrain& terrain, float x, float z, float& height, bool* hole = nullptr) {
    const float ox = x - terrain.header.bounds.min.x, oz = z - terrain.header.bounds.min.z;
    if (ox < 0 || oz < 0 || terrain.header.spacing <= 0) return false;
    const uint32_t c = uint32_t(ox / terrain.header.spacing), r = uint32_t(oz / terrain.header.spacing);
    if (c >= terrain.columns || r >= terrain.rows || !terrain.hasData(r, c)) return false;
    height = rawHeight(terrain, r, c);
    if (hole) *hole = holeSample(terrain, r, c);
    return true;
}

struct Builder {
    NavInput& in;
    uint8_t obstacle = 0;                       // the flag the next triangles get
    int addVertex(const tr::Vec3& p) {
        in.vertices.push_back(p.x);
        in.vertices.push_back(p.y);
        in.vertices.push_back(p.z);
        return int(in.vertices.size() / 3 - 1);
    }
    // A triangle as Recast reads it: cross(b - a, c - a) points to the walkable side (y up for floors). Recast's convention and the
    // client's (Direct3D: clockwise seen from the front) agree for game coordinates, so authored surfaces go in as stored.
    void triangle(int a, int b, int c) {
        in.triangles.push_back(a);
        in.triangles.push_back(b);
        in.triangles.push_back(c);
        in.obstacle.push_back(obstacle);
        in.obstacleTriangles += obstacle;
    }
};

// A convex shape's triangles turned to face away from its centre.
void addConvex(Builder& b, const std::vector<tr::Vec3>& points, const std::vector<int>& tris, const tr::Vec3& centre) {
    std::vector<int> index(points.size());
    for (size_t i = 0; i < points.size(); ++i) index[i] = b.addVertex(points[i]);
    for (size_t t = 0; t + 2 < tris.size(); t += 3) {
        const tr::Vec3 &p0 = points[size_t(tris[t])], &p1 = points[size_t(tris[t + 1])], &p2 = points[size_t(tris[t + 2])];
        const tr::Vec3 e0{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, e1{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
        const tr::Vec3 n{e0.y * e1.z - e0.z * e1.y, e0.z * e1.x - e0.x * e1.z, e0.x * e1.y - e0.y * e1.x};
        const tr::Vec3 out{(p0.x + p1.x + p2.x) / 3 - centre.x, (p0.y + p1.y + p2.y) / 3 - centre.y, (p0.z + p1.z + p2.z) / 3 - centre.z};
        if (n.x * out.x + n.y * out.y + n.z * out.z >= 0) b.triangle(index[size_t(tris[t])], index[size_t(tris[t + 1])], index[size_t(tris[t + 2])]);
        else b.triangle(index[size_t(tris[t])], index[size_t(tris[t + 2])], index[size_t(tris[t + 1])]);
    }
}

// A generated volume in the entity's frame (CreateCollisionShape FUN_00921190 with onBase: 1 sphere r x at (0, y, 0); 2 box half (x,
// y, z) at (0, y, 0); 3 capsule radius x, axis (0, y +- max(y - x, 0), 0); 4 cylinder radius x from (0, 0, 0) up 2y). Curved shapes
// are approximated by 16 sides / 8 rings (the client tests them exactly).
size_t addVolume(Builder& b, const tr::MapEntity& e, int shape, const tr::Vec3& ext) {
    const size_t before = b.in.triangles.size();
    std::vector<tr::Vec3> local;
    std::vector<int> tris;
    const int sides = 16;
    const float pi = 3.14159265f;
    auto ring = [&](float y, float r) {
        const int first = int(local.size());
        for (int k = 0; k < sides; ++k) {
            const float a = 2 * pi * float(k) / float(sides);
            local.push_back(tr::Vec3{r * std::cos(a), y, r * std::sin(a)});
        }
        return first;
    };
    auto band = [&](int a, int bRing) {
        for (int k = 0; k < sides; ++k) {
            const int k1 = (k + 1) % sides;
            tris.insert(tris.end(), {a + k, bRing + k, bRing + k1, a + k, bRing + k1, a + k1});
        }
    };
    auto cap = [&](int r, float y) {
        const int c = int(local.size());
        local.push_back(tr::Vec3{0, y, 0});
        for (int k = 0; k < sides; ++k) tris.insert(tris.end(), {c, r + k, r + (k + 1) % sides});
    };
    tr::Vec3 centre{0, ext.y, 0};
    if (shape == 2) {
        for (int c = 0; c < 8; ++c)
            local.push_back(tr::Vec3{(c & 1 ? 1 : -1) * ext.x, ext.y + (c & 2 ? 1 : -1) * ext.y, (c & 4 ? 1 : -1) * ext.z});
        tris = {0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3};
    } else if (shape == 4) {
        const int bottom = ring(0, ext.x), top = ring(2 * ext.y, ext.x);
        band(bottom, top);
        cap(bottom, 0);
        cap(top, 2 * ext.y);
    } else if (shape == 1 || shape == 3) {
        const float r = ext.x, h = shape == 3 ? std::max(ext.y - ext.x, 0.0f) : 0.0f;
        const int rings = 8;
        std::vector<int> made;
        for (int i = 1; i < rings; ++i) {           // the lower half then the upper (a capsule's halves apart by 2h)
            const float phi = -pi / 2 + pi * float(i) / float(rings);
            const float y = r * std::sin(phi) + ext.y + (phi < 0 ? -h : phi > 0 ? h : 0);
            made.push_back(ring(y, r * std::cos(phi)));
            if (std::fabs(phi) < 1e-4f && h > 0) made.push_back(ring(ext.y + h, r));
        }
        for (size_t i = 0; i + 1 < made.size(); ++i) band(made[i], made[i + 1]);
        cap(made.front(), ext.y - h - r);
        cap(made.back(), ext.y + h + r);
    } else {
        return 0;
    }
    std::vector<tr::Vec3> world(local.size());
    for (size_t i = 0; i < local.size(); ++i) world[i] = placed(e, local[i]);
    addConvex(b, world, tris, placed(e, centre));
    return (b.in.triangles.size() - before) / 3;
}

std::string lowerCase(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool solidPiece(const tr::GeoPiece& piece) {
    const std::string effect = lowerCase(piece.effectName);
    std::string phase;
    for (const tr::GeoParameter& p : piece.parameters)
        if (p.key == "Phase") phase = lowerCase(p.value);
    return !(effect.rfind("tradditive", 0) == 0 || effect.rfind("trrefract", 0) == 0 || effect.rfind("trwater", 0) == 0 ||
             effect.rfind("trsphbillboard", 0) == 0 || phase == "additive" || phase == "translucent" || piece.lod > 0 || piece.swapId == 99);
}

// A point in bone `index`'s frame to model space through the bind chain (scale, rotation, translation, parent by parent).
tr::Vec3 bindChain(const std::vector<tr::GeoBone>& bones, size_t index, tr::Vec3 p) {
    for (size_t at = index, guard = 0; at < bones.size() && guard < 256; ++guard) {
        const tr::GeoBone& b = bones[at];
        p = rotate(b.rotation, tr::Vec3{p.x * b.scale.x, p.y * b.scale.y, p.z * b.scale.z});
        p = tr::Vec3{p.x + b.translation.x, p.y + b.translation.y, p.z + b.translation.z};
        if (b.parent < 0 || size_t(b.parent) == at) break;
        at = size_t(b.parent);
    }
    return p;
}

// An excluded entity's footprint: its solid pieces' triangles placed as drawn without an animation - static pieces by their bone's
// bind world, skinned ones as posed in the bind pose (bind world x the stored inverse bind, weighted) - plus its own collision
// (in.triangles from ownFirst on: its walkable surfaces and generated volumes, which can stand above what is drawn). False when
// there is nothing to cut.
bool addFootprint(NavInput& in, const tr::MapEntity& e, const std::string& mesh, const tr::AssetLibrary& assets,
                  std::map<std::string, std::shared_ptr<tr::GeoModel>>& models, size_t ownFirst) {
    auto& model = models[mesh];
    if (!model && (mesh.empty() || mesh == "default.geo")) model = std::make_shared<tr::GeoModel>();
    if (!model) {
        model = std::make_shared<tr::GeoModel>();
        tr::Bytes bytes;
        if (assets.tryRead(mesh, bytes)) {
            try { *model = tr::readGeo(bytes); } catch (const std::exception&) {}
        }
    }
    std::map<std::string, size_t> boneIndex;
    for (size_t i = 0; i < model->bones.size(); ++i) boneIndex.emplace(lowerCase(model->bones[i].name), i);
    const size_t first = in.cutTriangles.size();
    float minY = std::numeric_limits<float>::max(), maxY = -std::numeric_limits<float>::max();
    for (const tr::GeoPiece& piece : model->pieces) {
        if (!solidPiece(piece)) continue;
        std::vector<tr::Vec3> world(piece.vertices.size());
        const auto staticBone = boneIndex.find(lowerCase(piece.boneName));
        for (size_t k = 0; k < piece.vertices.size(); ++k) {
            const tr::GeoVertex& v = piece.vertices[k];
            tr::Vec3 p = v.position;
            if (piece.skinned) {
                tr::Vec3 sum{0, 0, 0};
                float total = 0;
                for (uint32_t i = 0; i < 4; ++i) {
                    const float w = tr::blendWeight(v, i);
                    const uint32_t slot = tr::blendIndex(v, i);
                    if (w <= 0 || slot >= piece.skinBones.size()) continue;
                    const auto bone = boneIndex.find(lowerCase(piece.skinBones[slot]));
                    if (bone == boneIndex.end()) continue;
                    const tr::GeoBone& b = model->bones[bone->second];
                    tr::Vec3 q = v.position;
                    if (b.hasInverseBind) {
                        const tr::Vec3& x = b.inverseBindX, &y = b.inverseBindY, &z = b.inverseBindZ, &t = b.inverseBindT;
                        q = tr::Vec3{p.x * x.x + p.y * y.x + p.z * z.x + t.x, p.x * x.y + p.y * y.y + p.z * z.y + t.y, p.x * x.z + p.y * y.z + p.z * z.z + t.z};
                        q = bindChain(model->bones, bone->second, q);
                    }
                    sum = tr::Vec3{sum.x + w * q.x, sum.y + w * q.y, sum.z + w * q.z};
                    total += w;
                }
                if (total > 0) p = tr::Vec3{sum.x / total, sum.y / total, sum.z / total};
            } else if (staticBone != boneIndex.end()) {
                p = bindChain(model->bones, staticBone->second, p);
            }
            world[k] = placed(e, p);
        }
        for (size_t t = 0; t + 2 < piece.indices.size(); t += 3) {
            if (piece.indices[t] >= world.size() || piece.indices[t + 1] >= world.size() || piece.indices[t + 2] >= world.size()) continue;
            for (int c = 0; c < 3; ++c) {
                const tr::Vec3& p = world[piece.indices[t + size_t(c)]];
                in.cutTriangles.insert(in.cutTriangles.end(), {p.x, p.y, p.z});
                minY = std::min(minY, p.y);
                maxY = std::max(maxY, p.y);
            }
        }
    }
    for (size_t t = ownFirst; t + 2 < in.triangles.size(); t += 3)
        for (int c = 0; c < 3; ++c) {
            const float* v = &in.vertices[size_t(in.triangles[t + size_t(c)]) * 3];
            in.cutTriangles.insert(in.cutTriangles.end(), {v[0], v[1], v[2]});
            minY = std::min(minY, v[1]);
            maxY = std::max(maxY, v[1]);
        }
    if (in.cutTriangles.size() == first) return false;
    for (size_t t = first; t < in.cutTriangles.size(); t += 9) in.cutRanges.insert(in.cutRanges.end(), {minY, maxY});
    ++in.cutEntities;
    return true;
}

}  // namespace

bool hasSolidPieces(const std::string& mesh, const tr::AssetLibrary& assets) {
    if (mesh.empty() || mesh == "default.geo") return false;
    tr::Bytes bytes;
    if (!assets.tryRead(mesh, bytes)) return false;
    try {
        for (const tr::GeoPiece& piece : tr::readGeo(bytes).pieces)
            if (solidPiece(piece)) return true;
    } catch (const std::exception&) {}
    return false;
}

NavInput gatherNavInput(const tr::MapBundle& map, const std::vector<std::string>& entityMeshes, const tr::AssetLibrary& assets,
                        const NavBuildSettings& settings, const std::set<uint64_t>& excluded, const rasanet::NavMapFixes* fixes,
                        const tr::Vec3* gridOrigin) {
    NavInput in;
    if (!settings.mapFixes) fixes = nullptr;
    Builder b{in};
    // Terrain (Rasa.NavMesh TerrainHeightmap.AppendTriangles): a vertex every `step` samples over the patch grid, clipped a sample
    // past the bounds and to samples with data; quads steeper than terrainMaxSlope (either triangle) are left out per triangle.
    if (map.hasTerrain && map.terrain.columns && map.terrain.rows) {
        const tr::Terrain& t = map.terrain;
        const uint32_t step = uint32_t(std::max(1, settings.terrainStep));
        const uint32_t nx = t.columns / step + 1, nz = t.rows / step + 1;
        const float minNormalY = std::cos(settings.terrainMaxSlope * 3.14159265f / 180.0f);
        std::vector<int> index(size_t(nx) * nz, -1);
        for (uint32_t j = 0; j < nz; ++j) {
            const uint32_t sz = std::min(j * step, t.rows - 1);
            const float z = t.worldZ(sz);
            for (uint32_t i = 0; i < nx; ++i) {
                const uint32_t sx = std::min(i * step, t.columns - 1);
                const float x = t.worldX(sx);
                if (x > t.header.bounds.max.x + t.header.spacing || z > t.header.bounds.max.z + t.header.spacing || !t.hasData(sz, sx)) continue;
                index[size_t(j) * nx + i] = b.addVertex(tr::Vec3{x, fixes && fixes->found ? serverHeight(t, sz, sx) : rawHeight(t, sz, sx), z});
            }
        }
        auto holeIn = [&](uint32_t i, uint32_t j) {     // a hole sample anywhere in the quad's samples
            for (uint32_t r = j * step; r <= std::min((j + 1) * step, t.rows - 1); ++r)
                for (uint32_t c = i * step; c <= std::min((i + 1) * step, t.columns - 1); ++c)
                    if (t.hasData(r, c) && holeSample(t, r, c)) return true;
            return false;
        };
        auto unwalkableIn = [&](uint32_t i, uint32_t j) {   // a sample with data but m_bWalkable clear anywhere in the quad
            for (uint32_t r = j * step; r <= std::min((j + 1) * step, t.rows - 1); ++r)
                for (uint32_t c = i * step; c <= std::min((i + 1) * step, t.columns - 1); ++c)
                    if (t.hasData(r, c) && !holeSample(t, r, c) && !tr::terrainWalkable(t.sampleAt(r, c).word)) return true;
            return false;
        };
        auto walkable = [&](int i0, int i1, int i2) {
            const float* v = in.vertices.data();
            const float e1x = v[i1 * 3] - v[i0 * 3], e1y = v[i1 * 3 + 1] - v[i0 * 3 + 1], e1z = v[i1 * 3 + 2] - v[i0 * 3 + 2];
            const float e2x = v[i2 * 3] - v[i0 * 3], e2y = v[i2 * 3 + 1] - v[i0 * 3 + 1], e2z = v[i2 * 3 + 2] - v[i0 * 3 + 2];
            const float cx = e1y * e2z - e1z * e2y, cy = e1z * e2x - e1x * e2z, cz = e1x * e2y - e1y * e2x;
            const float len = std::sqrt(cx * cx + cy * cy + cz * cz);
            return !(len > 0 && std::fabs(cy) / len < minNormalY);
        };
        // Rasa.NavMesh's terrain cuts (MapGeometry.CutTerrain): the heightmap where it runs over a tunnel's floor.
        auto cut = [&](int i0, int i1, int i2) {
            if (!fixes) return false;
            tr::Vec3 c{0, 0, 0};
            for (int k : {i0, i1, i2}) {
                const float* v = &in.vertices[size_t(k) * 3];
                c = tr::Vec3{c.x + v[0] / 3, c.y + v[1] / 3, c.z + v[2] / 3};
            }
            for (const auto& box : fixes->terrainCuts)
                if (c.x >= box.first.x && c.x <= box.second.x && c.y >= box.first.y && c.y <= box.second.y && c.z >= box.first.z && c.z <= box.second.z)
                    return true;
            return false;
        };
        auto addTerrain = [&](int i0, int i1, int i2) {
            if (cut(i0, i1, i2)) {
                ++in.terrainCutTriangles;
                return;
            }
            b.triangle(i0, i1, i2);
            ++in.terrainTriangles;
        };
        for (uint32_t j = 0; j + 1 < nz; ++j)
            for (uint32_t i = 0; i + 1 < nx; ++i) {
                const int a = index[size_t(j) * nx + i], bb = index[size_t(j) * nx + i + 1];
                const int c = index[size_t(j + 1) * nx + i], d = index[size_t(j + 1) * nx + i + 1];
                if (a < 0 || bb < 0 || c < 0 || d < 0) continue;
                if (settings.cutTerrainHoles && holeIn(i, j)) {
                    ++in.holeQuads;
                    continue;
                }
                // The level designers' walkability mask (TerrainSample::m_bWalkable, the flag the server-side
                // GetTerrainWalkable query reads): such quads stay solid but are never walked on, as excluded entities.
                const bool unwalkable = settings.walkableMask && unwalkableIn(i, j);
                b.obstacle = unwalkable ? 1 : 0;
                in.unwalkableQuads += unwalkable;
                // (x, z), (x, z + 1), (x + 1, z): normal up in Recast's cross product.
                bool steep = false;
                if (walkable(a, c, bb)) addTerrain(a, c, bb); else steep = true;
                if (walkable(bb, c, d)) addTerrain(bb, c, d); else steep = true;
                in.steepTerrainQuads += steep;
            }
        b.obstacle = 0;
    }
    // Map entities: walkable surfaces on bones with a WSName, placed by the bind chain then the entity; generated volumes.
    std::map<std::string, std::shared_ptr<tr::GeoFile>> cache;
    std::map<std::string, std::shared_ptr<tr::GeoModel>> models;      // decoded pieces, for excluded entities' footprints
    for (size_t ei = 0; ei < map.map.entities.size(); ++ei) {
        const tr::MapEntity& e = map.map.entities[ei];
        const bool isExcluded = excluded.count(e.entityId) != 0;
        b.obstacle = isExcluded ? 1 : 0;
        in.excludedEntities += isExcluded;
        const size_t ownFirst = in.triangles.size();
        if (settings.generatedVolumes)
            for (const tr::MapGeneratedAbv& abv : map.map.generatedAbvs)
                if (abv.entityId == e.entityId) {
                    const size_t n = addVolume(b, e, abv.shape, abv.extents);
                    in.volumeTriangles += n;
                    in.volumes += n ? 1 : 0;
                }
        const std::string mesh = ei < entityMeshes.size() ? entityMeshes[ei] : std::string();
        if (mesh.empty() || mesh == "default.geo") {
            if (isExcluded && !addFootprint(in, e, mesh, assets, models, ownFirst)) in.excludedWithoutSolid.push_back(e.entityId);
            continue;
        }
        auto& file = cache[mesh];
        if (!file) {
            file = std::make_shared<tr::GeoFile>();
            tr::Bytes bytes;
            if (assets.tryRead(mesh, bytes)) {
                try { *file = tr::readGeoFile(bytes); } catch (const std::exception&) {}
            }
        }
        bool any = false;
        for (size_t bi = 0; bi < file->bones.size(); ++bi) {
            const tr::GeoFileBone& bone = file->bones[bi];
            if (bone.boundingVolume.empty()) continue;
            std::vector<tr::GeoBoneVolume> volumes;
            try { volumes = tr::readBoneVolumes(bone.boundingVolume); } catch (const std::exception&) {}
            bool named = false;
            for (const tr::GeoPropertyGroup& g : file->properties)
                if (g.id == int32_t(bi))
                    for (const tr::GeoParameter& p : g.pairs) named = named || p.key == "WSName";
            auto chain = [&](tr::Vec3 p) {
                for (size_t at = bi, guard = 0; at < file->bones.size() && guard < 256; ++guard) {
                    const tr::GeoFileBone& fb = file->bones[at];
                    p = tr::Vec3{p.x * fb.scale.x, p.y * fb.scale.y, p.z * fb.scale.z};
                    p = rotate(fb.rotation, p);
                    p = tr::Vec3{p.x + fb.translation.x, p.y + fb.translation.y, p.z + fb.translation.z};
                    if (fb.parent < 0 || size_t(fb.parent) == at) break;
                    at = size_t(fb.parent);
                }
                return p;
            };
            for (const tr::GeoBoneVolume& v : volumes) {
                if (v.kind != tr::fourcc("BVWS")) continue;
                if (!named) {
                    ++in.unnamedSurfaceBones;
                    continue;
                }
                if (e.flags & 0x2) continue;
                std::vector<int> index(v.vertices.size());
                for (size_t k = 0; k < v.vertices.size(); ++k) index[k] = b.addVertex(placed(e, chain(v.vertices[k])));
                for (size_t t = 0; t + 2 < v.indices.size(); t += 3) {
                    if (v.indices[t] >= index.size() || v.indices[t + 1] >= index.size() || v.indices[t + 2] >= index.size()) continue;
                    b.triangle(index[v.indices[t]], index[v.indices[t + 1]], index[v.indices[t + 2]]);
                    ++in.surfaceTriangles;
                }
                any = true;
            }
        }
        if (any) ++in.entitiesWithSurfaces;
        if (any && (e.flags & 0x2)) ++in.entitiesIgnored;
        if (isExcluded && !addFootprint(in, e, mesh, assets, models, ownFirst)) in.excludedWithoutSolid.push_back(e.entityId);
    }
    // Bounds of everything fed.
    in.bounds.min = tr::Vec3{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    in.bounds.max = tr::Vec3{-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
    for (size_t i = 0; i + 2 < in.vertices.size(); i += 3) {
        in.bounds.min = tr::Vec3{std::min(in.bounds.min.x, in.vertices[i]), std::min(in.bounds.min.y, in.vertices[i + 1]), std::min(in.bounds.min.z, in.vertices[i + 2])};
        in.bounds.max = tr::Vec3{std::max(in.bounds.max.x, in.vertices[i]), std::max(in.bounds.max.y, in.vertices[i + 1]), std::max(in.bounds.max.z, in.vertices[i + 2])};
    }
    if (fixes) {
        in.offMeshLinks = fixes->offMeshLinks;
        const float tile = 51.2f, ox = gridOrigin ? gridOrigin->x : in.bounds.min.x, oz = gridOrigin ? gridOrigin->z : in.bounds.min.z;
        for (const auto& t : fixes->fineTiles)
            in.fineRects.push_back({ox + float(t.first) * tile, oz + float(t.second) * tile, ox + float(t.first + 1) * tile, oz + float(t.second + 1) * tile});
    }
    return in;
}

// ------------------------------------------------------------------------------------------
// Detour tile data <-> tr::NavTile
// ------------------------------------------------------------------------------------------
namespace {

// A tile from dtCreateNavMeshData's blob (the C layout, DT_NAVMESH_VERSION 7; sections as dtNavMesh::addTile reads them).
tr::NavTile tileFromDetour(const unsigned char* data) {
    const dtMeshHeader* h = reinterpret_cast<const dtMeshHeader*>(data);
    const unsigned char* d = data + dtAlign4(sizeof(dtMeshHeader));
    const float* verts = reinterpret_cast<const float*>(d); d += dtAlign4(sizeof(float) * 3 * h->vertCount);
    const dtPoly* polys = reinterpret_cast<const dtPoly*>(d); d += dtAlign4(sizeof(dtPoly) * h->polyCount);
    d += dtAlign4(sizeof(dtLink) * h->maxLinkCount);
    const dtPolyDetail* details = reinterpret_cast<const dtPolyDetail*>(d); d += dtAlign4(sizeof(dtPolyDetail) * h->detailMeshCount);
    const float* detailVerts = reinterpret_cast<const float*>(d); d += dtAlign4(sizeof(float) * 3 * h->detailVertCount);
    const unsigned char* detailTris = d; d += dtAlign4(sizeof(unsigned char) * 4 * h->detailTriCount);
    const dtBVNode* bv = reinterpret_cast<const dtBVNode*>(d); d += dtAlign4(sizeof(dtBVNode) * h->bvNodeCount);
    const dtOffMeshConnection* off = reinterpret_cast<const dtOffMeshConnection*>(d);
    tr::NavTile t;
    t.x = h->x;
    t.y = h->y;
    t.layer = h->layer;
    t.userId = int32_t(h->userId);
    t.maxLinkCount = h->maxLinkCount;
    t.offMeshBase = h->offMeshBase;
    t.walkableHeight = h->walkableHeight;
    t.walkableRadius = h->walkableRadius;
    t.walkableClimb = h->walkableClimb;
    t.bvQuantFactor = h->bvQuantFactor;
    t.bounds.min = tr::Vec3{h->bmin[0], h->bmin[1], h->bmin[2]};
    t.bounds.max = tr::Vec3{h->bmax[0], h->bmax[1], h->bmax[2]};
    for (int i = 0; i < h->vertCount; ++i) t.verts.push_back(tr::Vec3{verts[i * 3], verts[i * 3 + 1], verts[i * 3 + 2]});
    for (int i = 0; i < h->polyCount; ++i) {
        tr::NavPoly p;
        for (int j = 0; j < 6; ++j) {
            p.verts[j] = polys[i].verts[j];
            p.neighbours[j] = polys[i].neis[j];
        }
        p.flags = polys[i].flags;
        p.vertCount = polys[i].vertCount;
        p.areaAndType = polys[i].areaAndtype;
        t.polys.push_back(p);
    }
    for (int i = 0; i < h->detailMeshCount; ++i)
        t.detailMeshes.push_back(tr::NavDetailMesh{details[i].vertBase, details[i].triBase, details[i].vertCount, details[i].triCount});
    for (int i = 0; i < h->detailVertCount; ++i) t.detailVerts.push_back(tr::Vec3{detailVerts[i * 3], detailVerts[i * 3 + 1], detailVerts[i * 3 + 2]});
    t.detailTris.assign(detailTris, detailTris + size_t(h->detailTriCount) * 4);
    for (int i = 0; i < h->bvNodeCount; ++i) {
        tr::NavBvNode n;
        for (int k = 0; k < 3; ++k) {
            n.bmin[k] = bv[i].bmin[k];
            n.bmax[k] = bv[i].bmax[k];
        }
        n.i = bv[i].i;
        t.bvNodes.push_back(n);
    }
    for (int i = 0; i < h->offMeshConCount; ++i) {
        tr::NavOffMeshConnection c;
        c.start = tr::Vec3{off[i].pos[0], off[i].pos[1], off[i].pos[2]};
        c.end = tr::Vec3{off[i].pos[3], off[i].pos[4], off[i].pos[5]};
        c.radius = off[i].rad;
        c.poly = off[i].poly;
        c.flags = off[i].flags;
        c.side = off[i].side;
        c.userId = off[i].userId;
        t.offMeshConnections.push_back(c);
    }
    return t;
}

// The C blob of a tile (for dtNavMesh::addTile, which then owns it: DT_TILE_FREE_DATA). Links are made by addTile.
unsigned char* tileToDetour(const tr::NavTile& t, int& size) {
    const int headerSize = dtAlign4(sizeof(dtMeshHeader));
    const int vertsSize = dtAlign4(int(sizeof(float) * 3 * t.verts.size()));
    const int polysSize = dtAlign4(int(sizeof(dtPoly) * t.polys.size()));
    const int linksSize = dtAlign4(int(sizeof(dtLink) * size_t(std::max(0, t.maxLinkCount))));
    const int detailMeshesSize = dtAlign4(int(sizeof(dtPolyDetail) * t.detailMeshes.size()));
    const int detailVertsSize = dtAlign4(int(sizeof(float) * 3 * t.detailVerts.size()));
    const int detailTrisSize = dtAlign4(int(t.detailTris.size()));
    const int bvSize = dtAlign4(int(sizeof(dtBVNode) * t.bvNodes.size()));
    const int offSize = dtAlign4(int(sizeof(dtOffMeshConnection) * t.offMeshConnections.size()));
    size = headerSize + vertsSize + polysSize + linksSize + detailMeshesSize + detailVertsSize + detailTrisSize + bvSize + offSize;
    unsigned char* data = static_cast<unsigned char*>(dtAlloc(size_t(size), DT_ALLOC_PERM));
    if (!data) return nullptr;
    std::memset(data, 0, size_t(size));
    unsigned char* d = data;
    dtMeshHeader* h = reinterpret_cast<dtMeshHeader*>(d); d += headerSize;
    float* verts = reinterpret_cast<float*>(d); d += vertsSize;
    dtPoly* polys = reinterpret_cast<dtPoly*>(d); d += polysSize;
    d += linksSize;
    dtPolyDetail* details = reinterpret_cast<dtPolyDetail*>(d); d += detailMeshesSize;
    float* detailVerts = reinterpret_cast<float*>(d); d += detailVertsSize;
    unsigned char* detailTris = d; d += detailTrisSize;
    dtBVNode* bv = reinterpret_cast<dtBVNode*>(d); d += bvSize;
    dtOffMeshConnection* off = reinterpret_cast<dtOffMeshConnection*>(d);
    h->magic = DT_NAVMESH_MAGIC;
    h->version = DT_NAVMESH_VERSION;
    h->x = t.x;
    h->y = t.y;
    h->layer = t.layer;
    h->userId = unsigned(t.userId);
    h->polyCount = int(t.polys.size());
    h->vertCount = int(t.verts.size());
    h->maxLinkCount = t.maxLinkCount;
    h->detailMeshCount = int(t.detailMeshes.size());
    h->detailVertCount = int(t.detailVerts.size());
    h->detailTriCount = int(t.detailTris.size() / 4);
    h->bvNodeCount = int(t.bvNodes.size());
    h->offMeshConCount = int(t.offMeshConnections.size());
    h->offMeshBase = t.offMeshBase;
    h->walkableHeight = t.walkableHeight;
    h->walkableRadius = t.walkableRadius;
    h->walkableClimb = t.walkableClimb;
    h->bmin[0] = t.bounds.min.x; h->bmin[1] = t.bounds.min.y; h->bmin[2] = t.bounds.min.z;
    h->bmax[0] = t.bounds.max.x; h->bmax[1] = t.bounds.max.y; h->bmax[2] = t.bounds.max.z;
    h->bvQuantFactor = t.bvQuantFactor;
    for (size_t i = 0; i < t.verts.size(); ++i) {
        verts[i * 3] = t.verts[i].x; verts[i * 3 + 1] = t.verts[i].y; verts[i * 3 + 2] = t.verts[i].z;
    }
    for (size_t i = 0; i < t.polys.size(); ++i) {
        polys[i].firstLink = DT_NULL_LINK;
        for (int j = 0; j < 6; ++j) {
            polys[i].verts[j] = t.polys[i].verts[j];
            polys[i].neis[j] = t.polys[i].neighbours[j];
        }
        polys[i].flags = t.polys[i].flags;
        polys[i].vertCount = t.polys[i].vertCount;
        polys[i].areaAndtype = t.polys[i].areaAndType;
    }
    for (size_t i = 0; i < t.detailMeshes.size(); ++i) {
        details[i].vertBase = t.detailMeshes[i].vertBase;
        details[i].triBase = t.detailMeshes[i].triBase;
        details[i].vertCount = t.detailMeshes[i].vertCount;
        details[i].triCount = t.detailMeshes[i].triCount;
    }
    for (size_t i = 0; i < t.detailVerts.size(); ++i) {
        detailVerts[i * 3] = t.detailVerts[i].x; detailVerts[i * 3 + 1] = t.detailVerts[i].y; detailVerts[i * 3 + 2] = t.detailVerts[i].z;
    }
    if (!t.detailTris.empty()) std::memcpy(detailTris, t.detailTris.data(), t.detailTris.size());
    for (size_t i = 0; i < t.bvNodes.size(); ++i) {
        for (int k = 0; k < 3; ++k) {             // the C tree is 16-bit (DotRecast's 0x8809 files 32-bit; shipped values fit)
            bv[i].bmin[k] = (unsigned short)std::clamp(t.bvNodes[i].bmin[k], 0, 0xffff);
            bv[i].bmax[k] = (unsigned short)std::clamp(t.bvNodes[i].bmax[k], 0, 0xffff);
        }
        bv[i].i = t.bvNodes[i].i;
    }
    for (size_t i = 0; i < t.offMeshConnections.size(); ++i) {
        const tr::NavOffMeshConnection& c = t.offMeshConnections[i];
        off[i].pos[0] = c.start.x; off[i].pos[1] = c.start.y; off[i].pos[2] = c.start.z;
        off[i].pos[3] = c.end.x; off[i].pos[4] = c.end.y; off[i].pos[5] = c.end.z;
        off[i].rad = c.radius;
        off[i].poly = c.poly;
        off[i].flags = c.flags;
        off[i].side = c.side;
        off[i].userId = c.userId;
    }
    return data;
}

int ilog2(unsigned v) {
    int r = 0;
    while (v > 1) v >>= 1, ++r;
    return r;
}
unsigned nextPow2(unsigned v) {
    unsigned p = 1;
    while (p < v) p <<= 1;
    return p;
}

}  // namespace

// ------------------------------------------------------------------------------------------
// The build
// ------------------------------------------------------------------------------------------
NavMeshBuild::NavMeshBuild(std::shared_ptr<const NavInput> input, const NavBuildSettings& settings, const tr::Terrain* terrain,
                           std::vector<NavBrushStroke> strokes)
    : input_(std::move(input)), settings_(settings), terrain_(terrain), strokes_(std::move(strokes)) {
    thread_ = std::thread([this] { run(); });
}

NavMeshBuild::NavMeshBuild(std::shared_ptr<const NavInput> input, const NavBuildSettings& settings, const tr::Terrain* terrain,
                           std::vector<NavBrushStroke> strokes, const Result& previous, std::set<int> tiles)
    : input_(std::move(input)), settings_(settings), terrain_(terrain), strokes_(std::move(strokes)),
      previous_(std::make_unique<Result>(previous)), patchTiles_(std::move(tiles)) {
    thread_ = std::thread([this] { run(); });
}

namespace {

int borderCells(const NavBuildSettings& s) {
    const int minimum = int(std::ceil(s.agentRadius / s.cellSize)) + 3;
    return s.borderSize < 0 ? minimum : s.borderSize;
}

// A brush dab's cells: calls f(column, row) for every cell of a w x h grid (origin bmin, cell cs) whose centre is within r of (x, z).
template <class F>
void cellsInDab(const float* bmin, float cs, int w, int h, const tr::Vec3& c, float r, F f) {
    const int x0 = std::max(0, int(std::floor((c.x - r - bmin[0]) / cs))), x1 = std::min(w - 1, int(std::floor((c.x + r - bmin[0]) / cs)));
    const int z0 = std::max(0, int(std::floor((c.z - r - bmin[2]) / cs))), z1 = std::min(h - 1, int(std::floor((c.z + r - bmin[2]) / cs)));
    for (int z = z0; z <= z1; ++z)
        for (int x = x0; x <= x1; ++x) {
            const float dx = bmin[0] + (float(x) + 0.5f) * cs - c.x, dz = bmin[2] + (float(z) + 0.5f) * cs - c.z;
            if (dx * dx + dz * dz <= r * r) f(x, z);
        }
}

// Paint in the solid heightfield (after the filters, before the compact heightfield takes the walkable spans): spans whose top lies
// in a paint dab's height range and that leave walkableHeight cells of headroom become walkable.
void paintHeightfield(rcHeightfield& hf, int walkableHeight, const std::vector<NavBrushStroke>& strokes) {
    for (const NavBrushStroke& st : strokes) {
        if (st.erase) continue;
        for (const tr::Vec3& d : st.dabs)
            cellsInDab(hf.bmin, hf.cs, hf.width, hf.height, d, st.radius, [&](int x, int z) {
                for (rcSpan* span = hf.spans[x + z * hf.width]; span; span = span->next) {
                    const float top = hf.bmin[1] + float(span->smax) * hf.ch;
                    if (top < d.y - st.height || top > d.y + st.height) continue;
                    const int headroom = span->next ? int(span->next->smin) - int(span->smax) : 0x7fffffff;
                    if (headroom >= walkableHeight) span->area = RC_WALKABLE_AREA;
                }
            });
    }
}

// Paint and erase in the compact heightfield after the erosion, in stroke order.
void brushCompact(rcCompactHeightfield& chf, const std::vector<NavBrushStroke>& strokes) {
    for (const NavBrushStroke& st : strokes)
        for (const tr::Vec3& d : st.dabs)
            cellsInDab(chf.bmin, chf.cs, chf.width, chf.height, d, st.radius, [&](int x, int z) {
                const rcCompactCell& cell = chf.cells[x + z * chf.width];
                for (unsigned i = cell.index, end = cell.index + cell.count; i < end; ++i) {
                    const float floor = chf.bmin[1] + float(chf.spans[i].y) * chf.ch;
                    if (floor < d.y - st.height || floor > d.y + st.height) continue;
                    chf.areas[i] = st.erase ? RC_NULL_AREA : RC_WALKABLE_AREA;
                }
            });
}

}  // namespace

NavTileGrid navTileGrid(const NavInput& in, const NavBuildSettings& s) {
    NavTileGrid g;
    if (in.empty() || s.cellSize <= 0 || s.tileSize <= 0) return g;
    const float bmin[3] = {in.bounds.min.x, in.bounds.min.y, in.bounds.min.z};
    const float bmax[3] = {in.bounds.max.x, in.bounds.max.y, in.bounds.max.z};
    int gridW = 0, gridH = 0;
    rcCalcGridSize(bmin, bmax, s.cellSize, &gridW, &gridH);
    g.tilesX = (gridW + s.tileSize - 1) / s.tileSize;
    g.tilesZ = (gridH + s.tileSize - 1) / s.tileSize;
    g.originX = bmin[0];
    g.originZ = bmin[2];
    g.tileWorld = float(s.tileSize) * s.cellSize;
    g.borderWorld = float(borderCells(s)) * s.cellSize;
    if (!in.fineRects.empty()) {
        const NavBuildSettings fine = onFineGrid(s);
        g.borderWorld = std::max(g.borderWorld, float(borderCells(fine)) * fine.cellSize);
    }
    g.valid = true;
    return g;
}

std::set<int> tilesTouched(const NavTileGrid& g, const NavBrushStroke& stroke) {
    std::set<int> tiles;
    if (!g.valid) return tiles;
    for (const tr::Vec3& d : stroke.dabs) {
        const float reach = stroke.radius + g.borderWorld;
        const int x0 = std::max(0, int(std::floor((d.x - reach - g.originX) / g.tileWorld)));
        const int x1 = std::min(g.tilesX - 1, int(std::floor((d.x + reach - g.originX) / g.tileWorld)));
        const int z0 = std::max(0, int(std::floor((d.z - reach - g.originZ) / g.tileWorld)));
        const int z1 = std::min(g.tilesZ - 1, int(std::floor((d.z + reach - g.originZ) / g.tileWorld)));
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) tiles.insert(z * g.tilesX + x);
    }
    return tiles;
}

NavMeshBuild::~NavMeshBuild() {
    cancel_ = true;
    if (thread_.joinable()) thread_.join();
}

void NavMeshBuild::run() {
    const auto started = std::chrono::steady_clock::now();
    const NavInput& in = *input_;
    const NavBuildSettings& s = settings_;
    Result& r = result_;
    auto finish = [&](bool ok, const std::string& error) {
        r.ok = ok;
        r.error = error;
        r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        done_ = true;
    };
    if (in.empty()) return finish(false, "nothing to walk on: no terrain or collision triangles");
    if (s.vertsPerPoly < 3 || s.vertsPerPoly > DT_VERTS_PER_POLYGON) return finish(false, "vertices per polygon must be 3 - 6");
    // Recast's config, as recastnavigation's tiled sample (and DotRecast's RcConfig) derive it from the settings.
    auto configOf = [](const NavBuildSettings& s) {
        rcConfig base{};
        base.cs = s.cellSize;
        base.ch = s.cellHeight;
        base.walkableSlopeAngle = s.agentMaxSlope;
        base.walkableHeight = int(std::ceil(s.agentHeight / base.ch));
        base.walkableClimb = int(std::floor(s.agentMaxClimb / base.ch));
        base.walkableRadius = int(std::ceil(s.agentRadius / base.cs));
        base.maxEdgeLen = int(s.edgeMaxLength / s.cellSize);
        base.maxSimplificationError = s.edgeMaxError;
        base.minRegionArea = s.regionMinSize * s.regionMinSize;
        base.mergeRegionArea = s.regionMergeSize * s.regionMergeSize;
        base.maxVertsPerPoly = s.vertsPerPoly;
        base.tileSize = s.tileSize;
        base.borderSize = borderCells(s);
        base.width = base.tileSize + base.borderSize * 2;
        base.height = base.tileSize + base.borderSize * 2;
        base.detailSampleDist = s.detailSampleDistance < 0.9f ? 0 : s.cellSize * s.detailSampleDistance;
        base.detailSampleMaxError = s.cellHeight * s.detailSampleMaxError;
        return base;
    };
    const rcConfig base = configOf(s);
    const int minimumBorder = base.walkableRadius + 3;
    if (base.borderSize < minimumBorder) return finish(false, "the border must cover at least " + std::to_string(minimumBorder) + " cells");
    // The fine grid some of the map's tiles are built on (NavInput::fineRects), its tiles as wide as these.
    NavBuildSettings fineSettings = onFineGrid(s);
    fineSettings.tileSize = int(std::lround(double(s.tileSize) * s.cellSize / fineSettings.cellSize));
    const rcConfig fineBase = configOf(fineSettings);
    if (!in.fineRects.empty() && std::fabs(float(fineSettings.tileSize) * fineSettings.cellSize - float(s.tileSize) * s.cellSize) > 0.001f)
        return finish(false, "the map's fine tiles need tiles a whole number of 0.2 m cells wide");
    const float bmin[3] = {in.bounds.min.x, in.bounds.min.y, in.bounds.min.z};
    const float bmax[3] = {in.bounds.max.x, in.bounds.max.y, in.bounds.max.z};
    int gridW = 0, gridH = 0;
    rcCalcGridSize(bmin, bmax, s.cellSize, &gridW, &gridH);
    const int tilesX = (gridW + s.tileSize - 1) / s.tileSize, tilesZ = (gridH + s.tileSize - 1) / s.tileSize;
    r.tilesX = size_t(tilesX);
    r.tilesZ = size_t(tilesZ);
    tilesTotal_ = tilesX * tilesZ;
    const float tileWorld = float(s.tileSize) * s.cellSize;
    const float borderWorld = in.fineRects.empty() ? float(base.borderSize) * base.cs
                                                   : std::max(float(base.borderSize) * base.cs, float(fineBase.borderSize) * fineBase.cs);
    auto isFine = [&](int x, int z) {                  // the tile's centre lies in one of the fine rectangles
        const float cx = bmin[0] + (float(x) + 0.5f) * tileWorld, cz = bmin[2] + (float(z) + 0.5f) * tileWorld;
        for (const auto& f : in.fineRects)
            if (cx >= f[0] && cx < f[2] && cz >= f[1] && cz < f[3]) return true;
        return false;
    };
    // Off-mesh links as Detour takes them: every tile is given every link and keeps those that start in it.
    std::vector<float> linkVerts, linkRadius(in.offMeshLinks.size(), 0.6f);
    std::vector<unsigned char> linkDirection(in.offMeshLinks.size(), DT_OFFMESH_CON_BIDIR), linkArea(in.offMeshLinks.size(), 0);
    std::vector<unsigned short> linkFlags(in.offMeshLinks.size(), 0x01);
    std::vector<unsigned> linkId;
    for (const auto& l : in.offMeshLinks) {
        linkVerts.insert(linkVerts.end(), {l.first.x, l.first.y, l.first.z, l.second.x, l.second.y, l.second.z});
        linkId.push_back(unsigned(linkId.size() + 1));
    }
    {
        char line[200];
        std::snprintf(line, sizeof line, "grid %d x %d cells, %d x %d tiles of %.1f m, border %d cells", gridW, gridH, tilesX, tilesZ, tileWorld,
                      base.borderSize);
        r.log.push_back(line);
    }
    // Triangles per tile (each tile's rectangle widened by the border).
    std::vector<std::vector<int>> tileTris(size_t(tilesX) * size_t(tilesZ));
    const size_t triCount = in.triangles.size() / 3;
    for (size_t t = 0; t < triCount; ++t) {
        float minX = std::numeric_limits<float>::max(), maxX = -minX, minZ = minX, maxZ = -minX;
        for (int k = 0; k < 3; ++k) {
            const float* v = &in.vertices[size_t(in.triangles[t * 3 + k]) * 3];
            minX = std::min(minX, v[0]); maxX = std::max(maxX, v[0]);
            minZ = std::min(minZ, v[2]); maxZ = std::max(maxZ, v[2]);
        }
        const int x0 = std::max(0, int(std::floor((minX - borderWorld - bmin[0]) / tileWorld)));
        const int x1 = std::min(tilesX - 1, int(std::floor((maxX + borderWorld - bmin[0]) / tileWorld)));
        const int z0 = std::max(0, int(std::floor((minZ - borderWorld - bmin[2]) / tileWorld)));
        const int z1 = std::min(tilesZ - 1, int(std::floor((maxZ + borderWorld - bmin[2]) / tileWorld)));
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) tileTris[size_t(z) * size_t(tilesX) + size_t(x)].push_back(int(t));
    }
    // Underground (NavMeshBuilder.IsUnderTerrain): most of the polygon's vertices more than 2 m below the heightmap's sample.
    auto underTerrain = [&](const rcPolyMesh& pm, int poly) {
        if (!terrain_) return false;
        const unsigned short* p = &pm.polys[poly * pm.nvp * 2];
        int count = 0, under = 0;
        for (int j = 0; j < pm.nvp; ++j) {
            if (p[j] == RC_MESH_NULL_IDX) break;
            const unsigned short* v = &pm.verts[p[j] * 3];
            const float x = pm.bmin[0] + v[0] * pm.cs, y = pm.bmin[1] + v[1] * pm.ch, z = pm.bmin[2] + v[2] * pm.cs;
            float ground = 0;
            ++count;
            if (sampleHeight(*terrain_, x, z, ground) && y < ground - 2.0f) ++under;
        }
        return count > 0 && under * 2 > count;
    };
    struct TileOut {
        int x = 0, z = 0;
        tr::NavTile tile;
        bool has = false;
        size_t polys = 0, underground = 0;
        bool failed = false;
    };
    // The tiles to build: all of them, or a patch's.
    std::vector<size_t> todo;
    if (previous_) {
        for (int t : patchTiles_)
            if (t >= 0 && size_t(t) < tileTris.size()) todo.push_back(size_t(t));
        tilesTotal_ = int(todo.size());
    } else {
        for (size_t t = 0; t < tileTris.size(); ++t) todo.push_back(t);
    }
    std::vector<TileOut> outs(tileTris.size());
    std::atomic<size_t> next{0};
    auto work = [&]() {
        rcContext ctx(false);
        std::vector<unsigned char> areas;
        for (;;) {
            const size_t job = next++;
            if (job >= todo.size() || cancel_) return;
            const size_t ti = todo[job];
            TileOut& o = outs[ti];
            o.x = int(ti % size_t(tilesX));
            o.z = int(ti / size_t(tilesX));
            const std::vector<int>& tris = tileTris[ti];
            if (tris.empty()) {
                ++tilesDone_;
                continue;
            }
            rcConfig cfg = isFine(o.x, o.z) ? fineBase : base;
            const float borderWorld = float(cfg.borderSize) * cfg.cs;
            cfg.bmin[0] = bmin[0] + float(o.x) * tileWorld - borderWorld;
            cfg.bmin[1] = bmin[1];
            cfg.bmin[2] = bmin[2] + float(o.z) * tileWorld - borderWorld;
            cfg.bmax[0] = bmin[0] + float(o.x + 1) * tileWorld + borderWorld;
            cfg.bmax[1] = bmax[1];
            cfg.bmax[2] = bmin[2] + float(o.z + 1) * tileWorld + borderWorld;
            rcHeightfield* hf = rcAllocHeightfield();
            rcCompactHeightfield* chf = nullptr;
            rcContourSet* cset = nullptr;
            rcPolyMesh* pmesh = nullptr;
            rcPolyMeshDetail* dmesh = nullptr;
            auto cleanup = [&]() {
                rcFreeHeightField(hf);
                rcFreeCompactHeightfield(chf);
                rcFreeContourSet(cset);
                rcFreePolyMesh(pmesh);
                rcFreePolyMeshDetail(dmesh);
            };
            bool ok = hf && rcCreateHeightfield(&ctx, *hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch);
            if (ok) {
                std::vector<int> local(tris.size() * 3);
                for (size_t k = 0; k < tris.size(); ++k)
                    for (int c = 0; c < 3; ++c) local[k * 3 + size_t(c)] = in.triangles[size_t(tris[k]) * 3 + size_t(c)];
                areas.assign(tris.size(), 0);
                rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, in.vertices.data(), int(in.vertices.size() / 3), local.data(), int(tris.size()),
                                        areas.data());
                for (size_t k = 0; k < tris.size(); ++k)
                    if (in.obstacle[size_t(tris[k])]) areas[k] = RC_NULL_AREA;      // an excluded entity: blocks, never walked on
                ok = rcRasterizeTriangles(&ctx, in.vertices.data(), int(in.vertices.size() / 3), local.data(), areas.data(), int(tris.size()), *hf,
                                          cfg.walkableClimb);
            }
            if (ok) {
                rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *hf);
                rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf);
                rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *hf);
                paintHeightfield(*hf, cfg.walkableHeight, strokes_);
                chf = rcAllocCompactHeightfield();
                ok = chf && rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf, *chf);
            }
            // Excluded entities' footprints, before the erosion so the agent radius keeps creatures clear of them too.
            if (ok)
                for (size_t c = 0; c * 9 < in.cutTriangles.size(); ++c) {
                    const float* v = &in.cutTriangles[c * 9];
                    if (std::max({v[0], v[3], v[6]}) < cfg.bmin[0] || std::min({v[0], v[3], v[6]}) > cfg.bmax[0] ||
                        std::max({v[2], v[5], v[8]}) < cfg.bmin[2] || std::min({v[2], v[5], v[8]}) > cfg.bmax[2])
                        continue;
                    rcMarkConvexPolyArea(&ctx, v, 3, in.cutRanges[c * 2] - s.agentMaxClimb, in.cutRanges[c * 2 + 1] + s.agentMaxClimb,
                                         RC_NULL_AREA, *chf);
                }
            ok = ok && rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf);
            if (ok) brushCompact(*chf, strokes_);
            ok = ok && rcBuildDistanceField(&ctx, *chf);
            ok = ok && rcBuildRegions(&ctx, *chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea);
            if (ok) {
                cset = rcAllocContourSet();
                ok = cset && rcBuildContours(&ctx, *chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset);
            }
            if (ok && cset->nconts > 0) {
                pmesh = rcAllocPolyMesh();
                ok = pmesh && rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh);
                if (ok) {
                    dmesh = rcAllocPolyMeshDetail();
                    ok = dmesh && rcBuildPolyMeshDetail(&ctx, *pmesh, *chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *dmesh);
                }
            }
            if (!ok) o.failed = true;
            if (ok && pmesh && pmesh->npolys > 0) {
                for (int i = 0; i < pmesh->npolys; ++i) {
                    const bool under = underTerrain(*pmesh, i);
                    pmesh->areas[i] = under ? 1 : 0;
                    pmesh->flags[i] = under ? 0x03 : 0x01;
                    o.underground += under;
                }
                dtNavMeshCreateParams params{};
                params.verts = pmesh->verts;
                params.vertCount = pmesh->nverts;
                params.polys = pmesh->polys;
                params.polyAreas = pmesh->areas;
                params.polyFlags = pmesh->flags;
                params.polyCount = pmesh->npolys;
                params.nvp = pmesh->nvp;
                params.detailMeshes = dmesh->meshes;
                params.detailVerts = dmesh->verts;
                params.detailVertsCount = dmesh->nverts;
                params.detailTris = dmesh->tris;
                params.detailTriCount = dmesh->ntris;
                params.walkableHeight = s.agentHeight;
                params.walkableRadius = s.agentRadius;
                params.walkableClimb = s.agentMaxClimb;
                params.tileX = o.x;
                params.tileY = o.z;
                params.tileLayer = 0;
                rcVcopy(params.bmin, pmesh->bmin);
                rcVcopy(params.bmax, pmesh->bmax);
                params.cs = cfg.cs;
                params.ch = cfg.ch;
                params.buildBvTree = true;
                params.offMeshConVerts = linkVerts.data();
                params.offMeshConRad = linkRadius.data();
                params.offMeshConFlags = linkFlags.data();
                params.offMeshConAreas = linkArea.data();
                params.offMeshConDir = linkDirection.data();
                params.offMeshConUserID = linkId.data();
                params.offMeshConCount = int(in.offMeshLinks.size());
                unsigned char* data = nullptr;
                int dataSize = 0;
                if (dtCreateNavMeshData(&params, &data, &dataSize)) {
                    o.tile = tileFromDetour(data);
                    o.has = true;
                    o.polys = size_t(pmesh->npolys);
                    dtFree(data);
                } else {
                    o.failed = true;
                }
            }
            cleanup();
            ++tilesDone_;
        }
    };
    const int threads = std::max(1, s.threads > 0 ? s.threads : int(std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) pool.emplace_back(work);
    for (std::thread& t : pool) t.join();
    if (cancel_) return finish(false, "cancelled");
    // The mesh set, as Rasa.NavMesh lays it out: origin = the input's bounds min, tiles in slot order (here row by row).
    tr::NavMesh& mesh = r.mesh;
    mesh.origin = in.bounds.min;
    mesh.tileWidth = tileWorld;
    mesh.tileHeight = tileWorld;
    const int tileBits = std::min(ilog2(nextPow2(unsigned(std::max(1, tilesX * tilesZ)))), 14);
    mesh.maxTiles = 1 << tileBits;
    mesh.maxPolys = 1 << (22 - tileBits);
    mesh.maxVertsPerPoly = s.vertsPerPoly;
    if (previous_) {
        // A patch: the previous result's tiles, the rebuilt ones replaced (or dropped when they now have no polygons), in row order.
        const std::set<int> rebuilt(patchTiles_.begin(), patchTiles_.end());
        std::vector<tr::NavTile> tiles;
        for (tr::NavTile& t : previous_->mesh.tiles)
            if (!rebuilt.count(t.y * tilesX + t.x)) tiles.push_back(std::move(t));
        for (size_t ti : todo)
            if (outs[ti].has) tiles.push_back(std::move(outs[ti].tile));
        std::sort(tiles.begin(), tiles.end(), [](const tr::NavTile& a, const tr::NavTile& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
        for (int t : previous_->failedTileIndices)
            if (!rebuilt.count(t)) r.failedTileIndices.insert(t);
        for (size_t ti : todo)
            if (outs[ti].failed) r.failedTileIndices.insert(int(ti));
        for (tr::NavTile& t : tiles) {
            t.ref = tr::navTileRef(uint32_t(mesh.tiles.size()));
            r.polygons += t.polys.size() - t.offMeshConnections.size();
            for (const tr::NavPoly& p : t.polys) r.underground += p.area() == 1;
            mesh.tiles.push_back(std::move(t));
        }
        r.tilesRebuilt = todo.size();
        r.log = previous_->log;
    } else {
        for (size_t ti = 0; ti < outs.size(); ++ti) {
            TileOut& o = outs[ti];
            if (o.failed) r.failedTileIndices.insert(int(ti));
            if (!o.has) continue;
            o.tile.ref = tr::navTileRef(uint32_t(mesh.tiles.size()));
            r.polygons += o.polys;
            r.underground += o.underground;
            mesh.tiles.push_back(std::move(o.tile));
        }
    }
    r.failedTiles = r.failedTileIndices.size();
    r.tilesWithPolys = mesh.tiles.size();
    for (const tr::NavTile& t : mesh.tiles) {
        r.fineTiles += isFine(t.x, t.y);
        r.links += t.offMeshConnections.size();
    }
    for (const tr::NavTile& t : mesh.tiles)
        if (t.polys.size() > 0xffff) return finish(false, "a tile has more than 65535 polygons");     // mesh.maxPolys does not bind: references are 64-bit here and in DotRecast
    finish(true, std::string());
}

// ------------------------------------------------------------------------------------------
// Queries
// ------------------------------------------------------------------------------------------
NavQuery::NavQuery(const tr::NavMesh& mesh) {
    dtNavMesh* nav = dtAllocNavMesh();
    dtNavMeshParams params{};
    params.orig[0] = mesh.origin.x; params.orig[1] = mesh.origin.y; params.orig[2] = mesh.origin.z;
    params.tileWidth = mesh.tileWidth;
    params.tileHeight = mesh.tileHeight;
    params.maxTiles = mesh.maxTiles;
    params.maxPolys = mesh.maxPolys;
    if (!nav || dtStatusFailed(nav->init(&params))) {
        error_ = "Detour could not make a mesh of " + std::to_string(mesh.maxTiles) + " tiles x " + std::to_string(mesh.maxPolys) + " polygons";
        dtFreeNavMesh(nav);
        return;
    }
    for (const tr::NavTile& t : mesh.tiles) {
        int size = 0;
        unsigned char* data = tileToDetour(t, size);
        if (!data || dtStatusFailed(nav->addTile(data, size, DT_TILE_FREE_DATA, 0, nullptr))) {
            dtFree(data);
            error_ = "Detour refused tile " + std::to_string(t.x) + ", " + std::to_string(t.y);
            dtFreeNavMesh(nav);
            return;
        }
    }
    dtNavMeshQuery* q = dtAllocNavMeshQuery();
    if (!q || dtStatusFailed(q->init(nav, 65535))) {
        error_ = "Detour could not make a query";
        dtFreeNavMeshQuery(q);
        dtFreeNavMesh(nav);
        return;
    }
    navMesh_ = nav;
    query_ = q;
}

NavQuery::~NavQuery() {
    dtFreeNavMeshQuery(query_);
    dtFreeNavMesh(navMesh_);
}

namespace {
const float kExtents[3] = {4.0f, 8.0f, 4.0f};      // NavMeshQuery.SearchExtents
}

bool NavQuery::nearest(const tr::Vec3& p, tr::Vec3& out, bool* underground) const {
    if (!query_) return false;
    dtQueryFilter filter;
    const float centre[3] = {p.x, p.y, p.z};
    float point[3];
    dtPolyRef ref = 0;
    dtNavMeshQuery* q = query_;
    if (dtStatusFailed(q->findNearestPoly(centre, kExtents, &filter, &ref, point)) || !ref) return false;
    out = tr::Vec3{point[0], point[1], point[2]};
    if (underground) {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        *underground = dtStatusSucceed(navMesh_->getTileAndPolyByRef(ref, &tile, &poly)) && (poly->flags & 0x02);
    }
    return true;
}

bool NavQuery::findPath(const tr::Vec3& start, const tr::Vec3& end, std::vector<tr::Vec3>& corners, bool& complete, int& polyCount) const {
    corners.clear();
    complete = false;
    polyCount = 0;
    if (!query_) return false;
    dtNavMeshQuery* q = query_;
    dtQueryFilter filter;
    const float s[3] = {start.x, start.y, start.z}, e[3] = {end.x, end.y, end.z};
    float sp[3], ep[3];
    dtPolyRef sref = 0, eref = 0;
    if (dtStatusFailed(q->findNearestPoly(s, kExtents, &filter, &sref, sp)) || !sref) return false;
    if (dtStatusFailed(q->findNearestPoly(e, kExtents, &filter, &eref, ep)) || !eref) return false;
    static const int kMaxPolys = 4096, kMaxStraight = 256;
    std::vector<dtPolyRef> polys(kMaxPolys);
    int n = 0;
    if (dtStatusFailed(q->findPath(sref, eref, sp, ep, &filter, polys.data(), &n, kMaxPolys)) || n == 0) return false;
    polyCount = n;
    float target[3] = {ep[0], ep[1], ep[2]};
    if (polys[size_t(n - 1)] != eref) q->closestPointOnPoly(polys[size_t(n - 1)], ep, target, nullptr);
    else complete = true;
    std::vector<float> straight(kMaxStraight * 3);
    int count = 0;
    if (dtStatusFailed(q->findStraightPath(sp, target, polys.data(), n, straight.data(), nullptr, nullptr, &count, kMaxStraight, 0)) || count == 0)
        return false;
    for (int i = 0; i < count; ++i) corners.push_back(tr::Vec3{straight[size_t(i) * 3], straight[size_t(i) * 3 + 1], straight[size_t(i) * 3 + 2]});
    return true;
}

// ------------------------------------------------------------------------------------------
// Cover
// ------------------------------------------------------------------------------------------
std::vector<uint8_t> buildCoverFile(const NavInput& input, const tr::Terrain* terrain, const NavBuildSettings& settings) {
    struct Node {
        float min[3], max[3];
        int32_t first = 0, count = 0;
    };
    const size_t first = input.terrainTriangles;
    const size_t count = input.triangles.size() / 3 > first ? input.triangles.size() / 3 - first : 0;
    std::vector<tr::Vec3> corners(count * 3), centres(count);
    std::vector<int> order(count);
    for (size_t t = 0; t < count; ++t) {
        for (int k = 0; k < 3; ++k) {
            const float* v = &input.vertices[size_t(input.triangles[(first + t) * 3 + size_t(k)]) * 3];
            corners[t * 3 + size_t(k)] = tr::Vec3{v[0], v[1], v[2]};
        }
        const tr::Vec3 &a = corners[t * 3], &b = corners[t * 3 + 1], &c = corners[t * 3 + 2];
        centres[t] = tr::Vec3{(a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3};
        order[t] = int(t);
    }
    std::vector<Node> nodes;
    auto axisOf = [](const tr::Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; };
    // CoverMesh.Split: bounds of the range; a leaf of up to 4, else split at the median of the centres' longest axis.
    std::function<void(size_t, size_t, size_t)> split = [&](size_t index, size_t from, size_t n) {
        Node node;
        float cmin[3], cmax[3];
        for (int k = 0; k < 3; ++k) node.min[k] = cmin[k] = std::numeric_limits<float>::max(), node.max[k] = cmax[k] = -std::numeric_limits<float>::max();
        for (size_t i = from; i < from + n; ++i) {
            const size_t t = size_t(order[i]);
            for (int c = 0; c < 3; ++c)
                for (int k = 0; k < 3; ++k) {
                    node.min[k] = std::min(node.min[k], axisOf(corners[t * 3 + size_t(c)], k));
                    node.max[k] = std::max(node.max[k], axisOf(corners[t * 3 + size_t(c)], k));
                }
            for (int k = 0; k < 3; ++k) cmin[k] = std::min(cmin[k], axisOf(centres[t], k)), cmax[k] = std::max(cmax[k], axisOf(centres[t], k));
        }
        if (n <= 4) {
            node.first = int32_t(from);
            node.count = int32_t(n);
            nodes[index] = node;
            return;
        }
        const float ex = cmax[0] - cmin[0], ey = cmax[1] - cmin[1], ez = cmax[2] - cmin[2];
        const int axis = ex >= ey && ex >= ez ? 0 : ey >= ez ? 1 : 2;
        std::sort(order.begin() + std::ptrdiff_t(from), order.begin() + std::ptrdiff_t(from + n),
                  [&](int a, int b) { return axisOf(centres[size_t(a)], axis) < axisOf(centres[size_t(b)], axis); });
        const size_t half = n / 2, left = nodes.size();
        nodes.push_back(Node{});
        nodes.push_back(Node{});
        node.first = int32_t(left);
        node.count = 0;
        nodes[index] = node;
        split(left, from, half);
        split(left + 1, from + half, n - half);
    };
    if (count > 0) {
        nodes.push_back(Node{});
        split(0, 0, count);
    }
    // Terrain heights at cell centres (CoverBuilder), NaN off the terrain or in a hole.
    float originX = 0, originZ = 0, spacing = 0;
    int32_t columns = 0, rows = 0;
    std::vector<float> heights;
    if (terrain && terrain->columns && terrain->header.spacing > 0) {
        spacing = terrain->header.spacing * float(std::max(1, settings.terrainStep));
        originX = terrain->header.bounds.min.x;
        originZ = terrain->header.bounds.min.z;
        columns = std::max(1, int32_t(std::ceil((terrain->header.bounds.max.x - originX) / spacing)));
        rows = std::max(1, int32_t(std::ceil((terrain->header.bounds.max.z - originZ) / spacing)));
        heights.assign(size_t(columns) * size_t(rows), std::numeric_limits<float>::quiet_NaN());
        for (int32_t r = 0; r < rows; ++r)
            for (int32_t c = 0; c < columns; ++c) {
                float h = 0;
                bool hole = false;
                if (sampleHeight(*terrain, originX + (float(c) + 0.5f) * spacing, originZ + (float(r) + 0.5f) * spacing, h, &hole) &&
                    !(hole && settings.cutTerrainHoles))
                    heights[size_t(r) * size_t(columns) + size_t(c)] = h;
            }
    }
    std::vector<uint8_t> raw;
    auto put = [&](const void* p, size_t n) { raw.insert(raw.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    auto i32 = [&](int32_t v) { put(&v, 4); };
    auto f32 = [&](float v) { put(&v, 4); };
    put("RCOV", 4);
    i32(1);
    i32(int32_t(count));
    for (size_t t = 0; t < count; ++t)
        for (int k = 0; k < 3; ++k) {
            const tr::Vec3& p = corners[size_t(order[t]) * 3 + size_t(k)];
            f32(p.x); f32(p.y); f32(p.z);
        }
    i32(int32_t(nodes.size()));
    for (const Node& n : nodes) {
        for (float v : n.min) f32(v);
        for (float v : n.max) f32(v);
        i32(n.first);
        i32(n.count);
    }
    f32(originX); f32(originZ); f32(spacing);
    i32(columns); i32(rows);
    for (float h : heights) f32(h);
    // gzip (zlib with a gzip wrapper: window bits 15 + 16), as .NET's GZipStream writes.
    std::vector<uint8_t> out(compressBound(uLong(raw.size())) + 64);
    z_stream z{};
    deflateInit2(&z, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
    z.next_in = raw.data();
    z.avail_in = uInt(raw.size());
    z.next_out = out.data();
    z.avail_out = uInt(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}
