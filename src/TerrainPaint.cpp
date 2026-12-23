#include "TerrainPaint.h"

#include <map>

namespace {

constexpr float kDrop = 0.5f / 255.0f;      // a relative opacity that rounds to 0 in the game's alpha masks

tr::TextureLayerInfo& slotOf(tr::TerrainSample& s, int index) {
    switch (index) {
        case 0: return s.layer0;
        case 1: return s.layer1;
        case 2: return s.layer2;
        default: return s.layer3;
    }
}

}  // namespace

std::vector<LayerRelativeOpacity> sampleRelativeOpacities(const tr::TerrainSample& sample) {
    // As tr::slotRelativeOpacity: a layer's opacity is its first slot's, times (1 - opacity) of every slot naming a higher layer.
    std::vector<LayerRelativeOpacity> out;
    for (int k = 0; k < 4; ++k) {
        const int layer = tr::sampleLayer(sample, k).channelId;
        if (layer == 0 || std::any_of(out.begin(), out.end(), [&](const LayerRelativeOpacity& c) { return c.layer == layer; })) continue;
        float w = 0;
        for (int j = 0; j < 4; ++j)
            if (tr::sampleLayer(sample, j).channelId == layer) {
                w = tr::sampleLayer(sample, j).opacity / 255.0f;
                break;
            }
        if (w <= 0.001f) continue;
        for (int j = 0; j < 4; ++j)
            if (tr::sampleLayer(sample, j).channelId > layer) w *= 1.0f - tr::sampleLayer(sample, j).opacity / 255.0f;
        if (w > 0.001f) out.push_back(LayerRelativeOpacity{layer, w});
    }
    return out;
}

std::vector<LayerRelativeOpacity> brushRelativeOpacities(const TerrainBrush& brush) {
    tr::TerrainSample s;
    for (int k = 0; k < 4; ++k) {
        const BrushLayer& b = brushSlot(brush, k);
        if (b.channelId >= 1 && b.channelId <= 255 && b.opacity > 0) slotOf(s, k) = tr::TextureLayerInfo{uint8_t(b.channelId), b.opacity};
    }
    return sampleRelativeOpacities(s);
}

tr::TerrainSample paintTerrainSample(const tr::TerrainSample& sample, int layer, float amount, bool erase) {
    if (layer < 1 || layer > 255) return sample;
    return paintTerrainSample(sample, std::vector<LayerRelativeOpacity>{LayerRelativeOpacity{layer, 1.0f}}, amount, erase);
}

tr::TerrainSample paintTerrainSample(const tr::TerrainSample& sample, const std::vector<LayerRelativeOpacity>& target, float amount,
                                     bool erase) {
    if (target.empty() || amount <= 0.0f) return sample;
    amount = std::min(amount, 1.0f);
    const auto find = [](std::vector<LayerRelativeOpacity>& v, int layer) {
        return std::find_if(v.begin(), v.end(), [&](const LayerRelativeOpacity& c) { return c.layer == layer; });
    };
    const auto targetOf = [&](int layer) {
        for (const LayerRelativeOpacity& t : target)
            if (t.layer == layer) return t.relativeOpacity;
        return -1.0f;                                                   // not one of the brush's layers
    };
    const std::vector<LayerRelativeOpacity> before = sampleRelativeOpacities(sample);
    std::vector<LayerRelativeOpacity> cov = before;
    if (!erase) {
        // Every layer (and the uncovered part) moves `amount` of the way to the brush's sample: c' = c + amount (t - c), t = 0 for
        // the layers the brush does not hold. One full-opacity layer gives the plain brush: c + amount (1 - c), the others x (1 - amount).
        for (LayerRelativeOpacity& c : cov) c.relativeOpacity += amount * (std::max(targetOf(c.layer), 0.0f) - c.relativeOpacity);
        for (const LayerRelativeOpacity& t : target)
            if (find(cov, t.layer) == cov.end()) cov.push_back(LayerRelativeOpacity{t.layer, amount * t.relativeOpacity});
    } else {
        // The brush's layers give way: `amount` of each one's share goes to the sample's other layers, in proportion to them.
        float others = 0, removed = 0;
        for (const LayerRelativeOpacity& c : cov)
            if (targetOf(c.layer) < 0.0f) others += c.relativeOpacity;
            else removed += amount * c.relativeOpacity;
        if (others <= 0.0f || removed <= 0.0f) return sample;          // nothing to fill in with: the ground would go black
        for (LayerRelativeOpacity& c : cov)
            c.relativeOpacity = targetOf(c.layer) >= 0.0f ? c.relativeOpacity * (1.0f - amount)
                                                          : c.relativeOpacity + removed * c.relativeOpacity / others;
    }
    // Nothing moved by as much as the game's masks can show: the sample stays as it is.
    float moved = 0;
    for (LayerRelativeOpacity& c : cov) {
        const auto old = std::find_if(before.begin(), before.end(), [&](const LayerRelativeOpacity& b) { return b.layer == c.layer; });
        moved = std::max(moved, std::fabs(c.relativeOpacity - (old == before.end() ? 0.0f : old->relativeOpacity)));
    }
    if (moved < kDrop) return sample;
    // The four layers to keep. Painting: the brush's layers come first by their target (a layer painted lightly into a sample that
    // already has four would else never stay), the others by their share: the key is max(share, target). Erasing: by share.
    float total = 0;
    for (const LayerRelativeOpacity& c : cov) total += c.relativeOpacity;
    cov.erase(std::remove_if(cov.begin(), cov.end(), [&](const LayerRelativeOpacity& c) {
                  return c.relativeOpacity < kDrop && (erase || targetOf(c.layer) < 0.0f);
              }), cov.end());
    const auto key = [&](const LayerRelativeOpacity& c) { return erase ? c.relativeOpacity : std::max(c.relativeOpacity, targetOf(c.layer)); };
    std::stable_sort(cov.begin(), cov.end(), [&](const LayerRelativeOpacity& a, const LayerRelativeOpacity& b) {
        const float ka = key(a), kb = key(b);
        if (ka != kb) return ka > kb;
        return !erase && targetOf(a.layer) >= 0.0f && targetOf(b.layer) < 0.0f;
    });
    if (cov.size() > 4) cov.resize(4);
    cov.erase(std::remove_if(cov.begin(), cov.end(), [](const LayerRelativeOpacity& c) { return c.relativeOpacity < kDrop; }), cov.end());
    // What the dropped layers held goes to the kept layers the brush does not hold (when painting; all kept layers when erasing), in
    // proportion, so the brush's layers get exactly what the brush gave them; with none of those, to every kept layer.
    float kept = 0, keptOthers = 0;
    for (const LayerRelativeOpacity& c : cov) {
        kept += c.relativeOpacity;
        if (erase || targetOf(c.layer) < 0.0f) keptOthers += c.relativeOpacity;
    }
    if (keptOthers > 0) {
        const float scale = (keptOthers + total - kept) / keptOthers;
        for (LayerRelativeOpacity& c : cov)
            if (erase || targetOf(c.layer) < 0.0f) c.relativeOpacity *= scale;
    } else if (kept > 0)
        for (LayerRelativeOpacity& c : cov) c.relativeOpacity *= total / kept;
    // Back to opacities, highest layer first: opacity = relative opacity / what the higher layers leave uncovered.
    std::sort(cov.begin(), cov.end(), [](const LayerRelativeOpacity& a, const LayerRelativeOpacity& b) { return a.layer > b.layer; });
    const bool full = total >= 1.0f - kDrop;
    tr::TerrainSample out = sample;
    for (int k = 0; k < 4; ++k) slotOf(out, k) = tr::TextureLayerInfo{};
    float left = 1.0f;
    int slot = 0;
    for (size_t k = 0; k < cov.size(); ++k) {
        float w = left > 1e-6f ? cov[k].relativeOpacity / left : 1.0f;
        int byte = int(std::lround(std::clamp(w, 0.0f, 1.0f) * 255.0f));
        if (k + 1 == cov.size() && full) byte = 255;                   // the lowest layer of a fully covered sample fills it
        if (byte == 0) continue;
        slotOf(out, slot++) = tr::TextureLayerInfo{uint8_t(cov[k].layer), uint8_t(byte)};
        left *= 1.0f - byte / 255.0f;
    }
    return out;
}

void compactTerrainPatchPalette(tr::Terrain::Patch& patch) {
    if (patch.words.empty() || patch.palette.empty()) return;
    std::vector<int32_t> to(patch.palette.size(), -1);
    std::vector<tr::Terrain::LayerSet> palette;
    for (uint16_t& index : patch.layerSets) {
        if (index >= to.size()) index = 0;
        if (to[index] < 0) {
            to[index] = int32_t(palette.size());
            palette.push_back(patch.palette[index]);
        }
        index = uint16_t(to[index]);
    }
    patch.palette = std::move(palette);
}

void remapTerrainPatchLayers(tr::Terrain::Patch& patch, const std::vector<uint8_t>& map) {
    for (tr::Terrain::LayerSet& s : patch.palette)
        for (tr::TextureLayerInfo* blend : {&s.layer0, &s.layer1, &s.layer2, &s.layer3}) {
            if (blend->channelId == 0 || blend->channelId >= map.size()) continue;
            blend->channelId = map[blend->channelId];
            if (blend->channelId == 0) blend->opacity = 0;
        }
}
