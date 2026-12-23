#pragma once

// Painting terrain texture layers (the Map workspace's terrain brush). A sample holds up to four (layer, opacity) slots and the game
// composites them in layer-number order (tr::slotRelativeOpacity: a layer covers its opacity x (1 - opacity) of every higher-numbered layer in the
// sample). The brush holds a sample of its own (up to four layers with opacities) and painting works on relative opacities: each sample
// under the brush moves towards the brush sample's (erasing: the brush's layers give their share to the others), then the relative
// opacities are written back as opacities - the exact inverse of the game's rule, highest layer first. A sample keeps four layers (the
// brush's first); flags and heights are untouched.

#include "trformats.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

// One layer of the brush's sample, as a terrain sample's slot (tr::TextureLayerInfo): the layer's channel id = its number in the layer
// list (1-based; 0 = the slot is empty) and its opacity.
struct BrushLayer {
    int channelId = 0;
    uint8_t opacity = 255;
};

// The brush carries a whole terrain sample - up to four (layer, opacity) slots, stacked by layer number as the game stacks a sample's -
// and paints it: the ground under the brush moves towards that sample's relative opacities.
struct TerrainBrush {
    BrushLayer slot0;
    BrushLayer slot1;
    BrushLayer slot2;
    BrushLayer slot3;
    bool erase = false;       // false: paint the brush's sample in; true: take the brush's layers out (the others fill in)
    float radius = 4.0f;      // metres
    float strength = 0.5f;    // 0..1: how far one dab moves a sample at the brush's centre
    float hardness = 0.5f;    // 0..1: the part of the radius at full strength; outside it the strength falls off smoothly to 0
};
inline BrushLayer& brushSlot(TerrainBrush& brush, int index) {
    return index == 0 ? brush.slot0 : index == 1 ? brush.slot1 : index == 2 ? brush.slot2 : brush.slot3;
}
inline const BrushLayer& brushSlot(const TerrainBrush& brush, int index) {
    return index == 0 ? brush.slot0 : index == 1 ? brush.slot1 : index == 2 ? brush.slot2 : brush.slot3;
}

// The float relative opacities of a sample's layers, as tr::slotRelativeOpacity computes them before rounding (layer number -> relative opacity).
struct LayerRelativeOpacity {
    int layer = 0;
    float relativeOpacity = 0;
};
std::vector<LayerRelativeOpacity> sampleRelativeOpacities(const tr::TerrainSample& sample);
// The relative opacities the brush's sample has (its slots through the game's rule; empty slots and opacity 0 left out).
std::vector<LayerRelativeOpacity> brushRelativeOpacities(const TerrainBrush& brush);

// One sample painted with `amount` (0..1) of the brush's sample, given as its relative opacities `target`: every layer moves `amount` of
// the way to its target (0 for layers the brush lacks); erasing, the target's layers give `amount` of their share to the other layers.
// Returns the sample unchanged when nothing would change. The int form paints one layer at full opacity.
tr::TerrainSample paintTerrainSample(const tr::TerrainSample& sample, const std::vector<LayerRelativeOpacity>& target, float amount,
                                     bool erase);
tr::TerrainSample paintTerrainSample(const tr::TerrainSample& sample, int layer, float amount, bool erase);

struct TerrainSampleRect {
    uint32_t row0 = 1, col0 = 1, row1 = 0, col1 = 0;    // inclusive; empty when row0 > row1
    bool empty() const { return row0 > row1 || col0 > col1; }
};

// One dab centred at world (x, z): every existing sample within the radius (inside the .thd bounds, in a present patch). Returns the
// samples changed; touchedPatches gets the patches (row-major index) holding them, before any of their samples changes
// (beforeChange is called once per patch the first time one of its samples is about to change).
template <typename BeforeChange>
TerrainSampleRect paintTerrainDab(tr::Terrain& terrain, const TerrainBrush& brush, float x, float z, BeforeChange&& beforeChange);

// A patch's palette without entries no sample names (painting adds entries; the index is 16-bit).
void compactTerrainPatchPalette(tr::Terrain::Patch& patch);
// Renumbers a patch's layers: map[old number] = new number (0 = none: that slot is cleared), as tr::remapTerrainLayers per patch.
void remapTerrainPatchLayers(tr::Terrain::Patch& patch, const std::vector<uint8_t>& map);

// ------------------------------------------------------------------------------------------
template <typename BeforeChange>
TerrainSampleRect paintTerrainDab(tr::Terrain& terrain, const TerrainBrush& brush, float x, float z, BeforeChange&& beforeChange) {
    TerrainSampleRect changed;
    const float spacing = terrain.header.spacing > 0 ? terrain.header.spacing : 1.0f;
    const float r = std::max(brush.radius, 0.01f);
    const uint32_t rows = terrain.boundedRows(), columns = terrain.boundedColumns();
    const std::vector<LayerRelativeOpacity> target = brushRelativeOpacities(brush);
    if (rows == 0 || columns == 0 || target.empty()) return changed;
    const auto clampIndex = [](float v, uint32_t n) { return uint32_t(std::clamp(v, 0.0f, float(n - 1))); };
    const uint32_t c0 = clampIndex(std::floor((x - r - terrain.header.bounds.min.x) / spacing), columns);
    const uint32_t c1 = clampIndex(std::ceil((x + r - terrain.header.bounds.min.x) / spacing), columns);
    const uint32_t r0 = clampIndex(std::floor((z - r - terrain.header.bounds.min.z) / spacing), rows);
    const uint32_t r1 = clampIndex(std::ceil((z + r - terrain.header.bounds.min.z) / spacing), rows);
    const float inner = std::clamp(brush.hardness, 0.0f, 1.0f) * r;
    const uint32_t sx = terrain.header.samplesPerPatchX, sz = terrain.header.samplesPerPatchZ;
    std::set<size_t> seen;
    for (uint32_t row = r0; row <= r1; ++row)
        for (uint32_t column = c0; column <= c1; ++column) {
            const float dx = terrain.worldX(column) - x, dz = terrain.worldZ(row) - z;
            const float d = std::sqrt(dx * dx + dz * dz);
            if (d >= r || !terrain.hasData(row, column)) continue;
            float falloff = 1.0f;
            if (d > inner) {
                const float t = (d - inner) / std::max(r - inner, 1e-4f);
                falloff = 1.0f - t * t * (3.0f - 2.0f * t);
            }
            const float amount = std::clamp(brush.strength, 0.0f, 1.0f) * falloff;
            if (amount <= 0.0f) continue;
            const tr::TerrainSample before = terrain.sampleAt(row, column);
            const tr::TerrainSample after = paintTerrainSample(before, target, amount, brush.erase);
            if (std::memcmp(&before, &after, sizeof before) == 0) continue;
            const size_t patch = size_t(row / sz) * terrain.header.patchesX + column / sx;
            if (seen.insert(patch).second) beforeChange(patch);
            terrain.setSample(row, column, after);
            if (changed.empty()) changed = TerrainSampleRect{row, column, row, column};
            changed.row0 = std::min(changed.row0, row), changed.col0 = std::min(changed.col0, column);
            changed.row1 = std::max(changed.row1, row), changed.col1 = std::max(changed.col1, column);
        }
    return changed;
}
