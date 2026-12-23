#include "NewMap.h"

#include "assetlibrary.h"
#include "image.h"
#include "trformats.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;
namespace py = tr::py;

namespace {

const char* const kGameContext = "generated.client.gamecontext";
const char* const kMapTemplate = "generated.client.maptemplate";

// The shipped empty forms (adv_wargame_indoorarena/lights.xml, adv_arieki_ligo_ashendesert/audioemitters.xml): LF line ends.
const char* const kEmptyLights = "<?xml version=\"1.0\" standalone=\"yes\" ?>\n<LightRoot>\n    <Lights />\n    <Mods />\n</LightRoot>\n";
const char* const kEmptyAudio =
    "<?xml version=\"1.0\" standalone=\"yes\" ?>\n<AudioEmitterRoot>\n    <AudioEmitters />\n</AudioEmitterRoot>\n";

py::Ref makeBytes(const std::string& text) {      // a plain str (the generated tables' class names and descriptions are not unicode)
    auto o = std::make_shared<py::Object>();
    o->kind = py::Kind::String;
    o->text = text;
    return o;
}

py::Ref makeNone() { return std::make_shared<py::Object>(); }

const py::Object* lookupOf(tr::GameData& data, const char* module) {
    const py::Object* lookup = data.global(module, "lookup");
    return lookup && lookup->kind == py::Kind::Dict ? lookup : nullptr;
}

// A copy of a module's globals (the cached original untouched until GameData::reloadArchives takes the copy).
py::Ref copyModule(tr::GameData& data, const char* module) {
    const py::Object& globals = data.module(module);
    py::Ref copy = py::makeDict();
    for (const auto& e : globals.entries) py::dictPut(*copy, e.first, py::deepCopy(e.second));
    return copy;
}

std::string stemOf(tr::GameData& data, const char* module) {
    const std::string entry = data.moduleEntryName(module);
    if (entry.empty()) throw tr::FormatError(std::string("the game data has no ") + module);
    return entry.substr(0, entry.rfind('.'));
}

uint32_t patchesFor(uint32_t size) { return size / 128 + 1; }   // floor(size / 128) + 1, as every shipped .thd

void writeBytes(const fs::path& path, const tr::Bytes& data) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    if (!out) throw tr::FormatError("cannot write " + path.string());
}

void writeText(const fs::path& path, const std::string& text) { writeBytes(path, tr::Bytes(text.begin(), text.end())); }

}  // namespace

uint16_t terrainSampleWord(uint16_t height12, bool exists, bool walkable, bool tribbles, bool completelyWalkable) {
    // The game reads the word big-endian: height12 = word_be >> 4, flags = word_be bits 0-3. Stored little-endian, that is
    // bits 0-7 = height bits 4-11, bits 8-11 = flags 0-3, bits 12-15 = height bits 0-3 (tr::heightFixed13, tr::terrainFlag).
    height12 = std::min<uint16_t>(height12, 0xFFF);
    return uint16_t(((height12 >> 4) & 0xFF) | (exists ? 0x100 : 0) | (walkable ? 0x200 : 0) | (tribbles ? 0x400 : 0) |
                    (completelyWalkable ? 0x800 : 0) | ((height12 & 0xF) << 12));
}

NewMapIds suggestNewMapIds(tr::GameData& data, const std::vector<int32_t>& mapInfoContextIds) {
    int64_t context = 0, templ = 0;
    if (const py::Object* contexts = lookupOf(data, kGameContext))
        for (const auto& e : contexts->entries) {
            context = std::max(context, py::asInt(e.first.get()));
            templ = std::max(templ, py::asInt(py::item(e.second.get(), 3)));
        }
    if (const py::Object* templates = lookupOf(data, kMapTemplate))
        for (const auto& e : templates->entries) templ = std::max(templ, py::asInt(e.first.get()));
    for (int32_t id : mapInfoContextIds) context = std::max<int64_t>(context, id);
    return NewMapIds{int32_t(context + 1), int32_t(templ + 1)};
}

std::string validateNewMap(const NewMapSpec& spec, const tr::AssetLibrary& assets, tr::GameData& data,
                           const std::vector<int32_t>& mapInfoContextIds) {
    if (spec.name.empty()) return "Give the map a name.";
    if (spec.name.size() > 50) return "The name is longer than map_info.map_name allows (50 characters).";
    for (char c : spec.name)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return "Use lower-case letters, digits and '_' in the name.";
    if (assets.mapsDirectory().empty()) return "tabula_rasa.cfg names no Maps folder.";
    if (!assets.mapFolder(spec.name).empty()) return "A map folder of that name exists already.";
    const py::Object* contexts = lookupOf(data, kGameContext);
    const py::Object* templates = lookupOf(data, kMapTemplate);
    if (!contexts || !templates) return "The game data has no gamecontext / maptemplate tables.";
    if (spec.contextId <= 0 || spec.templateId <= 0) return "Context and template ids must be positive.";
    if (py::dictGet(contexts, spec.contextId)) return "The client already has game context " + std::to_string(spec.contextId) + ".";
    if (std::find(mapInfoContextIds.begin(), mapInfoContextIds.end(), spec.contextId) != mapInfoContextIds.end())
        return "map_info already has context " + std::to_string(spec.contextId) + ".";
    if (py::dictGet(templates, spec.templateId)) return "The client already has map template " + std::to_string(spec.templateId) + ".";
    for (const auto& e : contexts->entries)
        if (py::asInt(py::item(e.second.get(), 3), -1) == spec.templateId)
            return "Game context " + std::to_string(py::asInt(e.first.get())) + " already uses template " + std::to_string(spec.templateId) + ".";
    for (const auto& e : templates->entries)
        if (tr::toLowerAscii(py::asString(e.second.get())) == spec.name) return "The client already has a map template named " + spec.name + ".";
    if (spec.sizeX < 128 || spec.sizeZ < 128 || spec.sizeX > 4096 || spec.sizeZ > 4096) return "The size must be 128 - 4096 m a side.";
    if (!(spec.maxHeight > 0.0f) || spec.maxHeight > 4096.0f) return "The height range must be 0 - 4096 m.";
    if (spec.mapVersion <= 0) return "The map version must be positive.";
    if (!spec.heightMapPng.empty() && !fs::exists(spec.heightMapPng)) return "The height map file does not exist.";
    if (spec.sourceMap.empty() || assets.mapFolder(spec.sourceMap).empty()) return "Choose a map to copy the texture layers and sky from.";
    return "";
}

tr::Terrain buildNewTerrain(const NewMapSpec& spec) {
    tr::Terrain t;
    t.header.version = 1;
    t.header.terrainFormat = 2;
    t.header.unknownGridX = 12;
    t.header.unknownGridZ = 12;
    t.header.bounds.min = tr::Vec3{-float(spec.sizeX) / 2.0f, 0.0f, -float(spec.sizeZ) / 2.0f};
    t.header.bounds.max = tr::Vec3{float(spec.sizeX) / 2.0f, spec.maxHeight, float(spec.sizeZ) / 2.0f};
    t.header.spacing = 1.0f;
    t.header.samplesPerPatchX = 128;
    t.header.samplesPerPatchZ = 128;
    t.header.patchesX = patchesFor(spec.sizeX);
    t.header.patchesZ = patchesFor(spec.sizeZ);
    char prefix[16];
    std::snprintf(prefix, sizeof prefix, "t%08x", unsigned(spec.templateId));
    t.prefix = prefix;
    t.terrainId = 0;
    t.columns = t.header.patchesX * 128;
    t.rows = t.header.patchesZ * 128;
    const size_t patches = size_t(t.header.patchesX) * t.header.patchesZ;
    t.patchType.assign(patches, 2);
    t.allocateSamples();                                                     // padding past the bounds: word 0 (as the indoor arena)

    tr::RgbaImage png;
    if (!spec.heightMapPng.empty()) {
        std::ifstream in(spec.heightMapPng, std::ios::binary);
        const tr::Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        png = tr::readPng(bytes);
        if (png.width < 2 || png.height < 2) throw tr::FormatError("the height map is smaller than 2 x 2");
    }
    const uint32_t nx = spec.sizeX + 1, nz = spec.sizeZ + 1;                // samples inside the bounds (edges included)
    auto heightAt = [&](uint32_t column, uint32_t row) -> float {
        if (png.width == 0) return spec.flatHeight;
        // Image row 0 is the top = the largest z (north up, as the radar maps); column 0 the smallest x.
        const float u = float(column) / float(nx - 1) * float(png.width - 1);
        const float v = (1.0f - float(row) / float(nz - 1)) * float(png.height - 1);
        const uint32_t x0 = uint32_t(u), y0 = uint32_t(v);
        const uint32_t x1 = std::min(x0 + 1, png.width - 1), y1 = std::min(y0 + 1, png.height - 1);
        const float fx = u - float(x0), fy = v - float(y0);
        auto at = [&](uint32_t x, uint32_t y) { return float(png.first16[size_t(y) * png.width + x]) / 65535.0f; };
        const float g = (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
        return spec.heightLow + g * (spec.heightHigh - spec.heightLow);
    };
    for (uint32_t row = 0; row < nz && row < t.rows; ++row)
        for (uint32_t column = 0; column < nx && column < t.columns; ++column) {
            const float y = std::clamp(heightAt(column, row), 0.0f, spec.maxHeight);
            const auto h12 = uint16_t(std::lround(y / spec.maxHeight * 4095.0f));
            tr::TerrainSample s;
            s.word = terrainSampleWord(h12, true, true, true, false);
            if (spec.groundLayer > 0) s.layer0 = tr::TextureLayerInfo{uint8_t(spec.groundLayer), 255};
            t.setSample(row, column, s);
        }
    return t;
}

NewMapResult createNewMap(const NewMapSpec& spec, const tr::AssetLibrary& assets, tr::GameData& data,
                          const std::vector<int32_t>& mapInfoContextIds) {
    if (const std::string why = validateNewMap(spec, assets, data, mapInfoContextIds); !why.empty()) throw tr::FormatError(why);
    NewMapResult result;

    // The source map: texture layer list and clutter sets as stored, its settings for the .map.
    const tr::MapBundle source = tr::loadMap(assets, spec.sourceMap);
    if (!source.hasTerrain || !source.terrainArchive) throw tr::FormatError(spec.sourceMap + " has no terrain to copy layers from");
    if (spec.groundLayer > int32_t(source.textureLayers.size()))
        throw tr::FormatError("ground layer " + std::to_string(spec.groundLayer) + " is past " + spec.sourceMap + "'s " +
                              std::to_string(source.textureLayers.size()) + " layers");

    const tr::Terrain terrain = buildNewTerrain(spec);
    std::vector<tr::GlmSource> files = tr::terrainArchiveFiles(terrain);
    for (const tr::GlmEntry& e : source.terrainArchive->entries()) {
        const std::string lower = tr::toLowerAscii(e.name);
        for (const char* suffix : {"_texlayers.tab", "_tribbleset.tab"}) {
            const std::string s = suffix;
            if (lower.size() > s.size() && lower.compare(lower.size() - s.size(), s.size(), s) == 0 &&
                lower.rfind('_') == lower.size() - s.size())
                files.push_back(tr::GlmSource{terrain.prefix + suffix, source.terrainArchive->read(e), true, 0});
        }
    }

    tr::MapFile map = source.map;
    map.majorVersion = 2;
    map.minorVersion = 45;
    map.templateVersion = spec.mapVersion;
    map.terrainIds = {int32_t(terrain.terrainId)};
    map.entities.clear();
    map.generatedAbvs.clear();
    map.cameraScripts.clear();
    map.entityRecordSize = 0;
    map.trailing.clear();
    // Region 0 only (the client appends it to every region list; its sky, environment map, ambient and music apply everywhere),
    // without the source's region name (enabledFlags bit 4 = it supplies the shown name).
    std::vector<tr::MapRegion> regions;
    for (const tr::MapRegion& r : source.map.regions)
        if (r.regionId == 0) {
            tr::MapRegion copy = r;
            copy.enabledFlags &= ~0x10;
            copy.displayName = 0;
            regions.push_back(copy);
        }
    map.regions = regions;

    // Client tables: copies with the new entries.
    py::Ref contexts = copyModule(data, kGameContext);
    py::Ref templates = copyModule(data, kMapTemplate);
    py::Object* contextLookup = const_cast<py::Object*>(py::dictGet(contexts.get(), "lookup"));
    py::Object* templateLookup = const_cast<py::Object*>(py::dictGet(templates.get(), "lookup"));
    if (!contextLookup || !templateLookup) throw tr::FormatError("gamecontext / maptemplate without a lookup table");
    py::dictPut(*contextLookup, py::makeInt(spec.contextId),
                py::makeTuple({makeBytes(spec.name), py::makeInt(spec.contextType), makeBytes(spec.description),
                               py::makeInt(spec.templateId), spec.levelMin > 0 ? py::makeInt(spec.levelMin) : makeNone(),
                               spec.levelMax > 0 ? py::makeInt(spec.levelMax) : makeNone()}));
    py::dictPut(*templateLookup, py::makeInt(spec.templateId), makeBytes(spec.name));
    result.moduleSources[stemOf(data, kGameContext)] = py::moduleSource(*contexts);
    result.moduleSources[stemOf(data, kMapTemplate)] = py::moduleSource(*templates);
    result.modules[kGameContext] = contexts;
    result.modules[kMapTemplate] = templates;

    // The folder last, so nothing is left behind when an earlier step fails.
    const fs::path folder = fs::path(assets.mapsDirectory()) / spec.name;
    std::error_code ec;
    if (!fs::create_directories(folder, ec) || ec) throw tr::FormatError("cannot create " + folder.string());
    try {
        const fs::path archive = folder / (terrain.prefix + "_terrain.glm");
        result.patches = files.size();
        tr::writeGlmArchive(archive.string(), files);
        writeBytes(folder / (spec.name + ".map"), tr::writeMap(map));
        writeText(folder / "lights.xml", kEmptyLights);
        writeText(folder / "audioemitters.xml", kEmptyAudio);
        // Read back: the map, the terrain and its layers as the editor (and the game's readers) see them.
        tr::MapFile check = tr::readMap((folder / (spec.name + ".map")).string());
        tr::GlmArchive glm(archive.string());
        tr::Terrain back = tr::readTerrain(glm);
        if (check.templateVersion != spec.mapVersion || back.rows != terrain.rows || back.columns != terrain.columns ||
            tr::readTextureLayers(glm).size() != source.textureLayers.size())
            throw tr::FormatError("the written map did not read back as written");
        result.files = {archive.string(), (folder / (spec.name + ".map")).string(), (folder / "lights.xml").string(),
                        (folder / "audioemitters.xml").string()};
    } catch (...) {
        fs::remove_all(folder, ec);
        throw;
    }
    result.folder = folder.string();
    result.samples = terrain.sampleCount();
    result.patches = size_t(terrain.header.patchesX) * terrain.header.patchesZ;
    return result;
}
