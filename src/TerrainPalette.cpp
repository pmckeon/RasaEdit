#include "TerrainPalette.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace {

bool endsWithIgnoreCase(const std::string& name, const std::string& suffix) {
    if (name.size() < suffix.size()) return false;
    return tr::toLowerAscii(name.substr(name.size() - suffix.size())) == tr::toLowerAscii(suffix);
}

// The set name a raw block starts with.
std::string blockName(const tr::Bytes& raw) {
    const auto end = std::find(raw.begin(), raw.end(), uint8_t(0));
    return std::string(raw.begin(), end);
}

}  // namespace

const TerrainPaletteTexture* TerrainPalette::find(const std::string& file) const {
    const std::string key = tr::toLowerAscii(terrainTextureFile(file));
    for (const TerrainPaletteTexture& t : textures)
        if (tr::toLowerAscii(t.file) == key) return &t;
    return nullptr;
}

std::string terrainTextureFile(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string terrainTexturePath(const std::string& file) { return "assets/art/export/image/" + terrainTextureFile(file); }

TerrainPalette scanTerrainPalette(const tr::AssetLibrary& assets, const std::vector<std::string>& mapNames) {
    TerrainPalette palette;
    std::map<std::string, size_t> textureIndex;     // lower-case file -> textures index
    const auto addUse = [&](const std::string& path, size_t map, size_t layer, bool normal) {
        const std::string file = terrainTextureFile(path);
        if (file.empty()) return;
        const std::string key = tr::toLowerAscii(file);
        auto it = textureIndex.find(key);
        if (it == textureIndex.end()) {
            it = textureIndex.emplace(key, palette.textures.size()).first;
            palette.textures.push_back(TerrainPaletteTexture{file, {}, {}});
        }
        (normal ? palette.textures[it->second].normalUses : palette.textures[it->second].uses).push_back(TerrainTextureUse{map, layer});
    };
    for (const std::string& name : mapNames) {
        const std::string path = assets.terrainArchivePath(name);
        if (path.empty()) continue;
        try {
            const tr::GlmArchive glm(path);
            TerrainMapLayers map;
            map.map = name;
            for (const tr::GlmEntry& e : glm.entries()) {
                if (endsWithIgnoreCase(e.name, "_texlayers.tab")) map.layers = tr::parseTextureLayers(glm.read(e), &map.layersVersion);
                else if (endsWithIgnoreCase(e.name, "_tribbleset.tab")) map.tribbleSets = tr::parseTribbleSetBlocks(glm.read(e));
            }
            const size_t m = palette.maps.size();
            for (size_t k = 0; k < map.layers.size(); ++k) {
                addUse(map.layers[k].textureName, m, k, false);
                addUse(map.layers[k].normalMap, m, k, true);
                addUse(map.layers[k].extraMap, m, k, true);
            }
            palette.maps.push_back(std::move(map));
        } catch (const std::exception& e) {
            palette.errors.push_back(name + ": " + e.what());
        }
    }
    // Sorted by name; the uses keep pointing at maps / layers, which do not move.
    std::sort(palette.textures.begin(), palette.textures.end(),
              [](const TerrainPaletteTexture& a, const TerrainPaletteTexture& b) { return tr::toLowerAscii(a.file) < tr::toLowerAscii(b.file); });
    return palette;
}

tr::RgbaImage resizeImage(const tr::RgbaImage& image, uint32_t width, uint32_t height) {
    tr::RgbaImage out;
    out.width = width;
    out.height = height;
    out.pixels.resize(size_t(width) * height);
    if (image.width == 0 || image.height == 0) return out;
    if (image.width == width && image.height == height) {
        out.pixels = image.pixels;
        return out;
    }
    const double sx = double(image.width) / width, sy = double(image.height) / height;
    const auto texel = [&](int64_t x, int64_t y) -> const tr::Rgba8& {
        x = std::clamp<int64_t>(x, 0, int64_t(image.width) - 1);
        y = std::clamp<int64_t>(y, 0, int64_t(image.height) - 1);
        return image.pixels[size_t(y) * image.width + size_t(x)];
    };
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            double r = 0, g = 0, b = 0, a = 0, n = 0;
            if (sx > 1.0 || sy > 1.0) {
                // Box: the source texels the output texel covers.
                const auto x0 = int64_t(std::floor(x * sx)), x1 = std::max(x0 + 1, int64_t(std::ceil((x + 1) * sx)));
                const auto y0 = int64_t(std::floor(y * sy)), y1 = std::max(y0 + 1, int64_t(std::ceil((y + 1) * sy)));
                for (int64_t v = y0; v < y1; ++v)
                    for (int64_t u = x0; u < x1; ++u) {
                        const tr::Rgba8& p = texel(u, v);
                        r += p.red, g += p.green, b += p.blue, a += p.alpha, n += 1;
                    }
            } else {
                // Bilinear about texel centres.
                const double fx = (x + 0.5) * sx - 0.5, fy = (y + 0.5) * sy - 0.5;
                const auto ix = int64_t(std::floor(fx)), iy = int64_t(std::floor(fy));
                const double tx = fx - double(ix), ty = fy - double(iy);
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        const double w = (dx ? tx : 1 - tx) * (dy ? ty : 1 - ty);
                        const tr::Rgba8& p = texel(ix + dx, iy + dy);
                        r += w * p.red, g += w * p.green, b += w * p.blue, a += w * p.alpha, n += w;
                    }
            }
            const auto c = [&](double v) { return uint8_t(std::clamp(v / n + 0.5, 0.0, 255.0)); };
            out.pixels[size_t(y) * width + x] = tr::Rgba8{c(r), c(g), c(b), c(a)};
        }
    return out;
}

tr::Bytes encodeTerrainTexture(const tr::RgbaImage& image, uint32_t size) {
    tr::RgbaImage square = resizeImage(image, size, size);
    for (tr::Rgba8& p : square.pixels) p.alpha = 255;        // opaque DXT1, as the shipped layer textures
    return tr::encodeDds(square, tr::DdsEncoding::Dxt1, true);
}

tr::TribbleSetBlock renamedTribbleSet(const tr::TribbleSetBlock& set, const std::string& name) {
    tr::TribbleSetBlock out = set;
    const size_t oldLength = blockName(set.raw).size();
    out.raw.erase(out.raw.begin(), out.raw.begin() + std::ptrdiff_t(oldLength));
    out.raw.insert(out.raw.begin(), name.begin(), name.end());
    out.name = name;
    return out;
}

tr::TextureLayer copyLayerClutter(const tr::TextureLayer& layer, const std::vector<tr::TribbleSetBlock>& from, const std::string& fromMap,
                                  std::vector<tr::TribbleSetBlock>& into, std::vector<std::string>& notes) {
    tr::TextureLayer out = layer;
    out.tribbleSets.clear();
    for (const std::string& setName : layer.tribbleSets) {
        const auto source = std::find_if(from.begin(), from.end(), [&](const tr::TribbleSetBlock& s) { return s.name == setName; });
        if (source == from.end()) {
            notes.push_back("Clutter set \"" + setName + "\" is named by the layer but missing from " + fromMap + "; left out.");
            continue;
        }
        const auto same = std::find_if(into.begin(), into.end(), [&](const tr::TribbleSetBlock& s) { return s.name == setName; });
        if (same != into.end() && same->raw == source->raw) {
            out.tribbleSets.push_back(setName);
            continue;
        }
        std::string name = setName;
        if (same != into.end()) {
            name = setName + " (" + fromMap + ")";
            for (int n = 2; std::any_of(into.begin(), into.end(), [&](const tr::TribbleSetBlock& s) { return s.name == name; }); ++n)
                name = setName + " (" + fromMap + " " + std::to_string(n) + ")";
        }
        const auto existing = std::find_if(into.begin(), into.end(), [&](const tr::TribbleSetBlock& s) { return s.name == name; });
        if (existing == into.end()) {
            into.push_back(name == setName ? *source : renamedTribbleSet(*source, name));
            notes.push_back(name == setName ? "Copied clutter set \"" + name + "\" from " + fromMap + "."
                                            : "Copied clutter set \"" + setName + "\" from " + fromMap + " as \"" + name +
                                                  "\" (this map has a different set of that name).");
        }
        out.tribbleSets.push_back(name);
    }
    return out;
}

uint32_t textureLayersVersionFor(const std::vector<tr::TextureLayer>& layers, uint32_t loadedVersion) {
    uint32_t version = loadedVersion >= 3 && loadedVersion <= 4 ? loadedVersion : 4;
    for (const tr::TextureLayer& layer : layers)
        if (!layer.normalMap.empty() || !layer.extraMap.empty()) version = 4;
    return version;
}

std::vector<tr::GlmSource> terrainArchiveWithLayers(const tr::GlmArchive& archive, const tr::Terrain& terrain, bool samplesChanged,
                                                    const std::vector<tr::TextureLayer>& layers, uint32_t layersVersion,
                                                    const std::vector<tr::TribbleSetBlock>& sets, uint32_t setsVersion) {
    std::map<std::string, uint32_t> patches;           // lower-case patch entry name -> patch index
    if (samplesChanged) {
        const uint32_t count = terrain.header.patchesX * terrain.header.patchesZ;
        for (uint32_t n = 0; n < count; ++n)
            if (n < terrain.patchPresent.size() && terrain.patchPresent[n]) patches.emplace(tr::toLowerAscii(tr::terrainPatchName(terrain, n)), n);
    }
    std::vector<tr::GlmSource> files;
    bool hadSets = false, hadLayers = false;
    for (const tr::GlmEntry& e : archive.entries()) {
        tr::GlmSource s;
        s.name = e.name;
        s.timestamp = e.timestamp;
        s.compress = e.flags != 0;
        if (endsWithIgnoreCase(e.name, "_texlayers.tab") && !hadLayers) {
            hadLayers = true;
            s.data = tr::writeTextureLayers(layers, layersVersion);
            s.timestamp = 0;
        } else if (endsWithIgnoreCase(e.name, "_tribbleset.tab") && !hadSets) {
            hadSets = true;
            s.data = tr::writeTribbleSetBlocks(sets, setsVersion);
            s.timestamp = 0;
        } else if (const auto p = patches.find(tr::toLowerAscii(e.name)); p != patches.end()) {
            s.data = tr::writeTerrainPatch(terrain, p->second);
            s.timestamp = 0;
        } else {
            s.data = archive.read(e);
        }
        files.push_back(std::move(s));
    }
    if (!hadLayers) files.push_back(tr::GlmSource{terrain.prefix + "_texlayers.tab", tr::writeTextureLayers(layers, layersVersion), true, 0});
    if (!hadSets && !sets.empty()) files.push_back(tr::GlmSource{terrain.prefix + "_tribbleset.tab", tr::writeTribbleSetBlocks(sets, setsVersion), true, 0});
    return files;
}
