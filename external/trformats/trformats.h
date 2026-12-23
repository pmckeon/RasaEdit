// trformats.h - readers for Tabula Rasa data formats (C++17, depends only on zlib).
//
//   .glm   packed archive ("CHNKBLXX")                          GlmArchive
//   .thd/.tpc terrain, *_texlayers.tab, *_tribbleset.tab        readTerrain(), readTextureLayers(), readTribbleSets()
//   .map   map file (format 2.43 - 2.45)                        readMap()
//   .vis   axis-aligned BSP + potentially-visible sets          readVis()
//   .geo   model chunk file                                     readGeo()
//
// Status: .map follows the client's own loader (client/gamemap.py) and parses all 77 shipped maps
// byte-exactly. .vis follows the client's deserializers (BodyContainerAABSP / PVS) and parses all 77.
// Terrain layout and height formula are verified against in-game positions (Bootcamp, Concordia) and parse on all 66 terrains.
// Fields marked UNKNOWN were not decoded.
//
// COORDINATES: the game is LEFT-HANDED (Direct3D convention): +x right, +y up, +z forward.
// All readers return data exactly as stored. Use toRightHanded() to convert for right-handed tools
// (negate z; quaternion (w,x,y,z) -> (w,-x,-y,z); mirroring flips triangle winding).
#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace tr {

struct Vec2 { float x = 0, y = 0; };
struct Vec3 { float x = 0, y = 0, z = 0; };
struct Quat { float x = 0, y = 0, z = 0, w = 1; };
struct Bounds { Vec3 min; Vec3 max; };

using Bytes = std::vector<uint8_t>;

class FormatError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

Bytes readFile(const std::string& path);

inline float component(const Vec3& v, uint32_t axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

// Left-handed (game) -> right-handed conversion.
inline Vec3 toRightHanded(const Vec3& v) { return Vec3{v.x, v.y, -v.z}; }
inline Quat toRightHanded(const Quat& q) { return Quat{-q.x, -q.y, q.z, q.w}; }

// Little-endian, bounds-checked reader over a byte buffer (or a window of it).
class ByteReader {
public:
    explicit ByteReader(const Bytes& data, size_t start = 0, size_t end = SIZE_MAX);
    size_t tell() const { return pos_; }
    size_t end() const { return end_; }
    size_t remaining() const { return end_ - pos_; }
    void seek(size_t pos);
    void skip(size_t count) { seek(pos_ + count); }
    uint8_t u8();
    uint16_t u16();
    uint32_t u32();
    int32_t i32();
    uint64_t u64();
    float f32();
    Vec3 vec3();
    std::string cstr();
    Bytes bytes(size_t count);
    uint32_t peekU32() const;          // 0 if fewer than 4 bytes remain
    const uint8_t* at(size_t pos) const;
private:
    void need(size_t count) const;
    const Bytes* data_;
    size_t pos_;
    size_t end_;
};

// ------------------------------------------------------------------------------------------
// .glm packed archive
//   [file data: one zlib stream per file, each starting on a 1 KiB boundary]
//   [name table: NUL-terminated names, same order as the directory]
//   [directory: char[8] "CHNKBLXX", u32 nameTableOffset, u32 nameTableLength, u32 fileCount,
//               fileCount x { u32 offset, u32 storedSize, u32 rawSize, u32 nameOffset,
//                             u16 flags, u32 unixTime }]          (22 bytes each, byte-order sorted by name)
//   [footer: u32 0, u32 directoryOffset]                          <- read the last u32 first
//   flags != 0 means zlib-compressed. File names are unique across all shipped archives.
// ------------------------------------------------------------------------------------------
struct GlmEntry {
    std::string name;
    uint32_t offset = 0;
    uint32_t storedSize = 0;
    uint32_t rawSize = 0;
    uint32_t nameOffset = 0;
    uint16_t flags = 0;
    uint32_t timestamp = 0;
};

// Streams from disk: only the directory and name table are read up front; entries are read and
// inflated on demand (thread-safe). Name lookup is case-insensitive.
class GlmArchive {
public:
    explicit GlmArchive(const std::string& path);
    GlmArchive(const GlmArchive&) = delete;
    GlmArchive& operator=(const GlmArchive&) = delete;
    const std::string& path() const { return path_; }
    const std::vector<GlmEntry>& entries() const { return entries_; }
    const GlmEntry* find(const std::string& name) const;
    Bytes read(const GlmEntry& entry) const;
    Bytes read(const std::string& name) const;
private:
    std::string path_;
    mutable std::ifstream file_;
    mutable std::mutex mutex_;
    std::vector<GlmEntry> entries_;
    std::unordered_map<std::string, size_t> index_;     // lower-case name -> entry
};

// Writes a .glm laid out like the shipped ones (survey of all 181 archives, 2026-10-16): file data from offset 0, each entry on
// a 1 KiB boundary (zero padding), the name table after the data, the directory after the names, then u32 0 and the directory
// offset; entries sorted by name case-insensitively (180 of 181; the exception is the user's own re-packed ui.glm, which the
// game loads, so the order is a convention, not a lookup requirement). Compressed entries are one zlib stream at level 1
// (every shipped one starts 78 01) with flags 1; an entry is stored (flags 0) when compressing does not make it smaller or
// `compress` is false. Names must be unique ignoring case. The archive is built in memory and written to `path` through a
// temporary file. How the game is pointed at a new archive: see CLAUDE.md "How client changes reach the game".
struct GlmSource {
    std::string name;                  // bare file name, e.g. "npc_hum_m_officer_v01_df.dds"
    Bytes data;
    bool compress = true;
    uint32_t timestamp = 0;            // unix time; 0 = now
};
// Whether the shipped archives compress a file of this name: only compiled shaders (.fxc 521, .shc 42) are zlib entries; every other
// shipped file - all 7,240 .geo, .anm, .dds, .mkr, .pfx, .pkg, ... (36,800 in all) - is stored (survey 2026-10-19). Stored matters:
// the game ignored a zlib-compressed static map model in the patch archive and drew the stored original from mesh10.glm instead
// (2026-10-19, arch_forean_crystal_torch_v01.geo), although compressed accessories, animations and markers loaded.
bool glmShippedCompressed(const std::string& name);
Bytes buildGlmArchive(std::vector<GlmSource> files);
void writeGlmArchive(const std::string& path, std::vector<GlmSource> files);

// ASCII lower-casing used for every case-insensitive name comparison.
std::string toLowerAscii(std::string text);

// ------------------------------------------------------------------------------------------
// Terrain (inside t<id hex8>_terrain.glm)
//   t<id>_<terrainId>.thd (60 bytes): u32 version (1), u32 terrainFormat (1 or 2; meaning UNKNOWN),
//       u32 UNKNOWN x2 (always 12, 12), f32 boundsMin x,y,z, f32 boundsMax x,y,z, f32 sampleSpacing (1.0),
//       u32 samplesPerPatch x,z (128), u32 patchCount x,z
//   t<id>_<patch index, lowercase hex>_<terrainId>.tpc: u32 type (2), then samplesPerPatch^2 samples
//       of 12 bytes, row-major. Patch n is at patch row n / patchesX, column n % patchesX.
//       Patches do NOT share edges: patch column p covers samples p*128 .. p*128+127 (world x =
//       boundsMin.x + sample * spacing). Patches may be absent (treat as no data).
//   Sample: u16 word, 4 x { u8 channelId, u8 opacity }, 2 x game layer { u8: channel << 2 | weight code }.
//   word: bits 0-8 integer height, bits 9-11 surface category, bits 12-15 fractional height. (The game reads the
//       word big-endian: 12-bit height + three flags; see terrainFlag. Bit 8 here is flag 0, not height.)
//   World height: h13 = (integer << 4) | fraction;  y = (h13 & 0xFFF) * (boundsMax.y - boundsMin.y) / 4095 + boundsMin.y, and
//       boundsMax.y lower when h13's bit 12 (flag 0) is clear (worldHeight; was h13 * 2 * boundsMax.y / 8192 - boundsMax.y until
//       2026-10-26, up to boundsMax.y / 4096 low)
//   World position of grid sample (row, column): x = boundsMin.x + column * spacing,
//                                                z = boundsMin.z + row * spacing
//   "Surface category" (bits 9-11) is really three flags: m_bWalkable, m_bTribbles, m_bCompletelyWalkable (terrainFlag
//       1-3, 2007 PDB). The old reading - 0 padding, 2 cliff, 3 ordinary ground - was a guess from slope statistics.
// ------------------------------------------------------------------------------------------
struct TerrainHeader {
    uint32_t version = 0;
    uint32_t terrainFormat = 0;
    uint32_t unknownGridX = 0;
    uint32_t unknownGridZ = 0;
    Bounds bounds;
    float spacing = 1.0f;
    uint32_t samplesPerPatchX = 0;
    uint32_t samplesPerPatchZ = 0;
    uint32_t patchesX = 0;
    uint32_t patchesZ = 0;
};

// One of a sample's four texture-layer slots (2007 PDB: TRasa::Terrain::TextureLayerInfo {m_iChannelID, m_iOpacity}).
struct TextureLayerInfo {
    uint8_t channelId = 0;       // the layer's number, 1-based: entry channelId - 1 of readTextureLayers(); 0 = none (textureLayerOf)
    uint8_t opacity = 0;         // 0-255 (the client turns these into per-layer alpha masks, see slotRelativeOpacity)
};

struct TerrainSample {
    uint16_t word = 0;
    TextureLayerInfo layer0;
    TextureLayerInfo layer1;
    TextureLayerInfo layer2;
    TextureLayerInfo layer3;
    // Bytes 10 / 11: the two game layers (2007 PDB: TerrainSampleCompressed::m_aGameLayers, GameLayerInfo {uchar:6
    // m_iChannelID, uchar:2 m_iWeight}); the byte is channel << 2 | weight code, channel 0 = none (retail reader FUN_0094d6b0).
    // Only TerrainSample::AddGameLayer (no callers) sets them; 0 in all 174,931,968 shipped samples. Kept as read.
    uint8_t gameLayer1 = 0;
    uint8_t gameLayer2 = 0;
};

// A game layer byte: channel 1-63 (0 = none), weight ((code & 3) + 1) x 0.25 (the retail reader's decoding).
inline uint8_t gameLayerChannel(uint8_t gameLayer) { return static_cast<uint8_t>(gameLayer >> 2); }
inline float gameLayerWeight(uint8_t gameLayer) { return gameLayerChannel(gameLayer) == 0 ? 0.0f : float((gameLayer & 0x3) + 1) * 0.25f; }

inline uint16_t heightInteger(uint16_t word) { return static_cast<uint16_t>(word & 0x1FF); }
inline uint8_t surfaceCategory(uint16_t word) { return static_cast<uint8_t>((word >> 9) & 0x7); }
inline uint8_t heightFraction(uint16_t word) { return static_cast<uint8_t>(word >> 12); }
inline uint16_t heightFixed13(uint16_t word) {
    return static_cast<uint16_t>((heightInteger(word) << 4) | heightFraction(word));
}
float worldHeight(const TerrainHeader& header, uint16_t word);
const TextureLayerInfo& sampleLayer(const TerrainSample& sample, int index);    // index 0-3
// The texlayers.tab entry a slot names, or -1 for layer 0 (no layer). Verified in tabula_rasa.exe: FUN_0072f3b0 maps
// layer n to entry n - 1 when 1 <= n <= the entry count, else -1; the largest index in shipped samples is the count.
inline int textureLayerOf(const TextureLayerInfo& blend) { return int(blend.channelId) - 1; }
// A slot's relative opacity, 0-255: how much of the sample its layer covers once the layers above it are counted (2007 PDB:
// TerrainSample::GetTextureLayerRelativeOpacity), as the client builds its terrain alpha masks (alphamaskmgr / FUN_00743230;
// TerrainSample::GetTextureLayerOpacity FUN_0072aa20 / ComputeRelativeOpacity FUN_0093fdd0): layers composite in layer-index order, higher indices over
// lower - the slot's opacity times (1 - opacity) of every slot with a higher layer index, 0 at or below 0.001, then
// int(x * 255 + 0.5). Not normalised: the colour is the sum of layer texture x relative opacity, and what no layer covers
// stays black (the base pass writes albedo 0). Layer 0 means no layer (it feeds only the base pass's mask), so its
// slots return 0. (A layer named in two slots would count twice; no shipped sample does that.)
uint8_t slotRelativeOpacity(const TerrainSample& sample, int index);

struct Terrain {
    TerrainHeader header;
    std::string prefix;                         // "t<mapTemplateId %08x>": the file names' stem
    uint32_t terrainId = 0;                     // 0 in every shipped terrain
    std::vector<uint32_t> patchType;            // per patch, the .tpc's leading u32 (2 in all 10,677 shipped patches)
    uint32_t rows = 0;                          // full grid, including padding past the bounds
    uint32_t columns = 0;
    // The samples, kept per patch (a 32-bit process has to keep large maps out of single huge blocks: Concordia's 4.7 M samples were
    // one 45 MB allocation): each present patch holds its height words and, per sample, an index into the patch's palette of distinct
    // layer slots (Concordia: 1.4 M distinct slot sets in 4.7 M samples - 30 MB in all against 50 MB as plain samples).
    struct LayerSet {
        TextureLayerInfo layer0, layer1, layer2, layer3;
        uint8_t gameLayer1 = 0, gameLayer2 = 0;
    };
    struct Patch {
        std::vector<uint16_t> words;            // samplesPerPatchZ x samplesPerPatchX, row-major; empty = the patch is absent
        std::vector<uint16_t> layerSets;        // per sample, an index into palette
        std::vector<LayerSet> palette;
    };
    std::vector<Patch> patches;                 // patchesX * patchesZ, row-major
    std::vector<uint8_t> patchPresent;          // patchesX * patchesZ, row-major

    const Patch& patchOf(uint32_t row, uint32_t column, size_t& local) const {
        const uint32_t sx = header.samplesPerPatchX, sz = header.samplesPerPatchZ;
        local = size_t(row % sz) * sx + column % sx;
        return patches[size_t(row / sz) * header.patchesX + column / sx];
    }
    // A sample as stored (zero where the patch is absent).
    TerrainSample sampleAt(uint32_t row, uint32_t column) const {
        size_t local;
        const Patch& p = patchOf(row, column, local);
        TerrainSample s;
        if (p.words.empty()) return s;
        s.word = p.words[local];
        const LayerSet& l = p.palette[p.layerSets[local]];
        s.layer0 = l.layer0; s.layer1 = l.layer1; s.layer2 = l.layer2; s.layer3 = l.layer3;
        s.gameLayer1 = l.gameLayer1; s.gameLayer2 = l.gameLayer2;
        return s;
    }
    // Sample k in row-major order over the whole grid (k = row x columns + column).
    TerrainSample sampleAtIndex(size_t k) const { return sampleAt(uint32_t(k / columns), uint32_t(k % columns)); }
    // Every sample, row-major (a copy: for comparisons and tools, not for the 32-bit client).
    std::vector<TerrainSample> allSamples() const;
    // Sets a sample (editing: new maps, layer renumbering). An absent patch is made present, its other samples zero.
    void setSample(uint32_t row, uint32_t column, const TerrainSample& sample);
    // Every patch present with all samples zero (a new terrain; rows / columns / header set first).
    void allocateSamples();
    uint16_t wordAt(uint32_t row, uint32_t column) const {
        size_t local;
        const Patch& p = patchOf(row, column, local);
        return p.words.empty() ? uint16_t(0) : p.words[local];
    }
    bool hasData(uint32_t row, uint32_t column) const {
        size_t local;
        return !patchOf(row, column, local).words.empty();
    }
    size_t sampleCount() const { return size_t(rows) * columns; }
    bool hasPatch(uint32_t patchX, uint32_t patchZ) const {
        return patchPresent[static_cast<size_t>(patchZ) * header.patchesX + patchX] != 0;
    }
    float worldX(uint32_t column) const { return header.bounds.min.x + float(column) * header.spacing; }
    float worldZ(uint32_t row) const { return header.bounds.min.z + float(row) * header.spacing; }
    float worldHeightAt(uint32_t row, uint32_t column) const {
        return worldHeight(header, wordAt(row, column));
    }
    // Bilinear height at a world position; returns false outside the grid or where data is missing.
    bool heightAtWorld(float x, float z, float& height) const;
    uint32_t boundedRows() const;               // rows inside the header bounds
    uint32_t boundedColumns() const;
};

Terrain readTerrain(const GlmArchive& glm);
// Writing terrain (2026-11-16; survey of the 66 shipped t*_terrain.glm in the map folders): every entry is zlib level 1 (78 01; level 1
// re-compresses all 10,865 entries byte for byte), directory sorted by name ignoring case, data on 1 KiB boundaries - what
// buildGlmArchive writes. Each .thd is 60 bytes (version 1, terrainFormat 2 in 63 / 1 in 3 - Concordia Wilderness / Divide / Palisades
// - grid fields 12, 12); each .tpc is u32 2 + 128 x 128 samples (196,612 bytes). Besides .thd / .tpc / *_texlayers.tab / *_tribbleset.tab
// a few archives carry leftovers the client does not name (t000006df_terrainxx.glm, a pathfind.dat, a texlayersPOOP.tab).
Bytes writeTerrainHeader(const TerrainHeader& header);
std::string terrainHeaderName(const Terrain& terrain);                 // "<prefix>_<terrainId>.thd"
std::string terrainPatchName(const Terrain& terrain, uint32_t patch);  // "<prefix>_<patch hex>_<terrainId>.tpc"
Bytes writeTerrainPatch(const Terrain& terrain, uint32_t patch);       // patch index row-major (row n / patchesX)
// The .thd and every present patch, ready for buildGlmArchive (compressed). Add the .tab files (and anything else) yourself.
std::vector<GlmSource> terrainArchiveFiles(const Terrain& terrain);
// OBJ export. rightHanded = true negates z and reverses winding (correct for OBJ / Blender / OpenGL).
void writeTerrainObj(const Terrain& terrain, const std::string& path, uint32_t step, bool rightHanded = true);

// t<id>_texlayers.tab: u32 version (3 or 4), u32 count,
//   count x { name\0, texturePath\0, [version 4: normalMapPath\0, extraMapPath\0], f32 scale,
//             u32 n, n x tribbleSetName\0 }
// In version 4 the extra paths are often empty or placeholders (normal_standin_terrain.dds,
// default_black.dds); the meaning of the third map is UNKNOWN (gloss or specular are likely).
// One entry of texlayers.tab (2007 PDB: TRasa::Terrain::TextureLayer {m_iChannelID, m_sName, m_sTextureName, m_tribbleSets, m_fScale};
// the channel id is the entry's place in the list + 1, not stored here). The normal and extra maps came with version 4, after that
// build: their official names are not known.
struct TextureLayer {
    std::string name;
    std::string textureName;
    std::string normalMap;               // version 4 only
    std::string extraMap;                // version 4 only
    float scale = 0;                     // metres the texture covers before it repeats
    std::vector<std::string> tribbleSets;
};
std::vector<TextureLayer> readTextureLayers(const GlmArchive& glm);
// t<id>_texlayers.tab in the given version (3 or 4; version 3 drops normalMap / extraMap). readTextureLayersVersion gives a file's.
Bytes writeTextureLayers(const std::vector<TextureLayer>& layers, uint32_t version);
uint32_t readTextureLayersVersion(const GlmArchive& glm);
// The same from a file's bytes; `version` (optional) gets the file's version.
std::vector<TextureLayer> parseTextureLayers(const Bytes& data, uint32_t* version = nullptr);

// t<id>_tribbleset.tab (optional; empty result if absent) - terrain clutter ("tribbles": grass, ferns, flowers,
// debris). Layout verified in tabula_rasa.exe (FUN_0072d040, entry readers FUN_0072dd40 format 1 / FUN_0072df60
// formats 2-5) and on all 50 shipped files (every byte parsed; all are version 1, every set format 5):
//   u32 version (1), u32 setCount,
//   setCount x { name\0, u32 format (1-5), u32 modelCount, modelCount x {
//       model.geo\0, f32 density (clamped 0.001..100), f32 drawDistance (at least 1), u32 orientation,
//       u32 randomYaw, f32 heightMin, f32 heightMax, f32 slopeMin, f32 slopeMax (radians, clamped 0..pi/2),
//       [format >= 2: f32 scaleMin, f32 scaleMax], u32 flags, u32 seed,
//       [format 3: u32 unknown54 | format >= 4: u8 unknown54], [format 5: f32 unknown24, f32 unknown28] } }
// The texlayers.tab entry of a terrain layer names its sets (TextureLayer::tribbleSets).
// One model of a clutter set (2007 PDB: TRasa::Terrain::TribbleLayer - the field names below are its own, m_ dropped; m_altitudeBounds,
// m_slopeBounds and m_scale are (min, max) pairs). Stored in this order in tribbleset.tab.
struct TribbleLayer {
    std::string geoName;
    float density = 0.1f;        // instances per square metre at full layer opacity
    // How far from the camera the clutter is drawn: the cell visibility radius is the largest of a cell's models (FUN_0074c140); the
    // clutter's container fades it out from 0.8 x the distance (gStartFadeDist / gFadeRate, TribbleGeoContainer constructor 0x0073a7..).
    float fadeDistance = 25.0f;
    // TribbleAlignment (the game's names): 0 Vertical, 1 Near Vertical (random tilt +-0.1 in x and z), 2 Normal Bias (halfway between up
    // and the terrain normal + random tilt), 3 Normal (the terrain normal), 4 Near Normal (normal + random tilt) - FUN_0074c690, see
    // placeTribbleCell.
    uint32_t alignment = 0;
    uint32_t orientation = 1;    // TribbleOrientation: 0 Static, 1 Random (a random turn about the up axis)
    float altitudeMin = -1e10f;  // height band (only applied when altitudeMin > 1e-5; 10 % fades at both ends)
    float altitudeMax = 1e10f;
    float slopeMin = 0.0f;       // slope band, radians (acos of the normal's y; 10 % fades)
    float slopeMax = 3.1415999f;  // default before reading (the reader clamps to pi/2)
    float scaleMin = 1.0f;
    float scaleMax = 1.0f;
    // TribbleFlags: bit 0 Swaying. Without it the container hands the effect gSwayRate = gSwayAmplitude = 0 (no sway); with it, the
    // two values below (TribbleGeoContainer constructor; Submit sets them on every piece of the clutter model).
    uint32_t flags = 0;
    uint32_t seedModifier = 0;   // random stream = cell index + seed modifier (0 -> 342)
    uint8_t castsShadows = 0;    // 0: the container draws nothing in the shadow pass (TribbleGeoContainer::Submit)
    float swayRate = 25.0f;      // format 5 only (earlier formats: the defaults)
    float swayAmplitude = 1.0f;
};
inline bool tribbleSwaying(const TribbleLayer& t) { return (t.flags & 0x1) != 0; }
struct TribbleSet {
    std::string name;
    uint32_t format = 0;
    std::vector<TribbleLayer> tribbleVec;
};
std::vector<TribbleSet> readTribbleSets(const GlmArchive& glm);
std::vector<TribbleSet> parseTribbleSets(const Bytes& data);
// A set exactly as stored (its name through its last model), for copying sets between maps without the reader's clamping.
// parseTribbleSetBlocks + writeTribbleSetBlocks rewrite a file byte for byte (viewport_test RASA_TERRAINLAYERTEST).
struct TribbleSetBlock {
    std::string name;
    uint32_t format = 0;
    Bytes raw;
};
std::vector<TribbleSetBlock> parseTribbleSetBlocks(const Bytes& data, uint32_t* version = nullptr);
Bytes writeTribbleSetBlocks(const std::vector<TribbleSetBlock>& sets, uint32_t version);
// One set read from its stored block (as readTribbleSets reads it, clamps included), and one written as format 5 - the format of all
// 3,509 shipped models - from its parsed form, for an edited set (untouched sets keep their stored bytes). Format 5 per model: geoName ,
// f32 density, f32 fadeDistance, u32 alignment, u32 orientation, f32 altitude min / max, f32 slope min / max, f32 scale min / max,
// u32 flags, u32 seedModifier, u8 castsShadows, f32 swayRate, f32 swayAmplitude.
TribbleSet parseTribbleSetBlock(const TribbleSetBlock& block);
TribbleSetBlock writeTribbleSetBlock(const TribbleSet& set);
// Renumbers the texture layers the samples name: a slot naming layer n (1-based) names map[n] afterwards (0 = no layer, its opacity
// cleared too); layers past the map's end and slot layer 0 are left alone. For reordering / removing texlayers.tab entries.
void remapTerrainLayers(Terrain& terrain, const std::vector<uint8_t>& map);

// Terrain sample flags. The .tpc word is big-endian in the game's reader (FUN_0094d6b0; writer FUN_0094d540):
// height12 = word_be >> 4, flags 0-2 = word_be bits 0-2. In terms of the little-endian `word` stored here, flag n is
// bit 8 + n - so flag 0 is the bit heightInteger() includes as height bit 12 (worldHeight sinks samples without it by
// boundsMax.y), and flags 1 and 2 are surfaceCategory() bits 0 and 1. The in-memory sample keeps them as byte + 4
// bits 0-2 (FUN_0090a3f0), copied into the 28-byte cell record at + 0xC / 0xD / 0xE (FUN_00565010).
// Flag 0 feeds the terrain base mask (see terrain layer blending); flag 2 allows terrain clutter.
// Names (2007 PDB, TerrainSampleCompressed bit fields in this order): 0 m_bExists, 1 m_bWalkable, 2 m_bTribbles,
// 3 m_bCompletelyWalkable (bit 11 here; retail's reader keeps only flags 0-2, so 3 is stored but never read).
// m_bWalkable is read by ClientWalkableSurfaceManager::GetTerrainWalkable (0x005667d0; no client caller found) and by the
// Molder's TerrainVisualizerMolder::CellNode::BuildWalkableTexture (0x009fef00: unwalkable samples ARGB 0x15800080).
inline bool terrainFlag(uint16_t word, int index) { return ((word >> (8 + index)) & 0x1) != 0; }
inline bool terrainExists(uint16_t word) { return terrainFlag(word, 0); }
inline bool terrainWalkable(uint16_t word) { return terrainFlag(word, 1); }
inline bool terrainTribbles(uint16_t word) { return terrainFlag(word, 2); }
inline bool terrainCompletelyWalkable(uint16_t word) { return terrainFlag(word, 3); }

// Terrain clutter placement, as TribbleLayer builds one cell (tabula_rasa.exe FUN_0074bc20 / FUN_0074c2c0 /
// FUN_0074c3a0 / FUN_0074c690). Cells are 32 x 32 samples, numbered row-major (tribbleCellsX across); a cell covers
// samples x0 .. x0 + 32, z0 .. z0 + 32 inclusive (clamped to the grid). The client keeps the cells within 3 of the
// camera's cell (FUN_0073b930).
struct TribbleInstance {
    uint32_t set = 0;            // index into the TribbleSet list
    uint32_t model = 0;          // index into that set's tribbleVec
    uint32_t layer = 0;          // the sample layer (1-based, texlayers entry layer - 1) that placed it
    // Drawing: the cell keeps one TribbleGeoContainer per mesh name (FUN_0074c140), created by the first model entry
    // that uses the mesh (its fade distance, seed, sway and casts-shadows apply). When first shown, a container shuffles its instances
    // (seed cell index + that entry's seed: for i, j = trunc(random x (N - 1)), swap i and j - FUN_00751050) and draws
    // the first trunc(N x factor), factor = FloraDensity x the RQS flora scalar (1 at full quality). placeTribbleCell
    // returns each container's instances in shuffled order: draw an instance when rank < trunc(containerSize x factor).
    uint32_t container = 0;      // container index within the cell (creation order)
    uint32_t rank = 0;           // position after the shuffle
    uint32_t containerSize = 0;
    float containerFadeDistance = 0;
    // The container's effect values (TribbleGeoContainer::Submit sets them on every piece of the model, replacing the material's):
    // gSwayRate / gSwayAmplitude (0 / 0 when its entry is not Swaying); casts-shadows = drawn in the shadow pass at all.
    float containerSwayRate = 0;
    float containerSwayAmplitude = 0;
    bool containerCastsShadows = true;
    Vec3 position;
    Quat rotation;               // D3DX quaternion (yaw about +y, then the tilt)
    float scale = 1.0f;
};
// TerrainManagerBase::GetNormal (FUN_0090b520) at a sample of the tribble grid (row = z index, column = x index): the normalised sum over
// its 8 neighbours of v x d, d = neighbour - centre, v = (-d.z, 0, d.x).
Vec3 terrainSampleNormal(const Terrain& terrain, uint32_t row, uint32_t column);
uint32_t tribbleCellsX(const Terrain& terrain);
uint32_t tribbleCellsZ(const Terrain& terrain);
std::vector<TribbleInstance> placeTribbleCell(const Terrain& terrain, const std::vector<TextureLayer>& layers,
                                              const std::vector<TribbleSet>& sets, uint32_t cellIndex);

// ------------------------------------------------------------------------------------------
// .map (format 2.43 - 2.45, as read by the client's client/gamemap.py)
//   u16 minorVersion, u16 majorVersion (2), i32 templateVersion (checked against the server)
//   MapDesc:            i32 status
//   Terrain:            i32 count, count x i32 terrainId   (archive t<mapTemplateId hex8>_terrain.glm)
//   TerrainVisSettings: i32 detailLevel, i32 algorithm, f32 maxDistance, f32 fadeDistance
//   Entities 2.45:      i32 count, each { i32 classId, u32 idLow, u32 idHigh, f32 location x,y,z,
//                         f32 orientation w,x,y,z, u8 hue1 rgba, u8 hue2 rgba, f32 scale, i32 flags,
//                         i32 cullLayer, i32 numParticles, numParticles x particle, f32 boundsMin x,y,z,
//                         f32 boundsMax x,y,z }
//   Entities 2.43/2.44: i32 entitySize, i32 count, each { entitySize bytes (first 60 parsed: classId,
//                         idLow, idHigh, location, orientation w,x,y,z, hue rgba, scale, flags, cullLayer,
//                         numParticles), particles, i32 isWater [, i32 waterVersion, 172 or 44 bytes] }
//   particle:           i32 assetId (string table), i32 connectionPoint, f32 direction x,y,z, u8 type
//   GeneratedABVs:      i32 count, each { u32 idLow, u32 idHigh, u8 shape, f32 extents x,y,z }
//   TimeSettings:       i32 dayLengthSeconds, i32 startingSkyTime
//   CameraScripts:      i32 count, each { i32 id, i32 returnTimeMs, i32 n, n x { i32 frame, f32 position x,y,z,
//                         f32 rotation w,x,y,z, f32 focalLength, i32 arriveTimeMs, i32 holdTimeMs } }
//   RegionSettings:     i32 count, 2.44+: 8 x i32 each; 2.43: 10 x i32 each (three music ids)
//   PointLights / AudioEmitters: no data (the client loads lights.xml / audioemitters.xml)
// Mesh of an entity: generated.client.entityclass.lookup[classId][1] -> stringtable -> .geo name.
// ------------------------------------------------------------------------------------------
struct HueColour {
    uint8_t red = 0;
    uint8_t green = 0;
    uint8_t blue = 0;
    uint8_t alpha = 0;
};

struct MapParticle {
    int32_t assetId = 0;
    int32_t connectionPoint = 0;
    Vec3 direction;
    uint8_t type = 0;
};

struct MapEntity {
    int32_t classId = 0;
    uint64_t entityId = 0;
    Vec3 location;
    Quat orientation;                     // unit quaternion; stored in the file as w, x, y, z
    HueColour hue1;
    HueColour hue2;                       // 2.45 only
    float scale = 1;
    int32_t flags = 0;
    int32_t cullLayer = 0;
    std::vector<MapParticle> particles;
    bool hasBounds = false;               // 2.45 only
    Bounds bounds;                        // local (model-space) bounds
    bool hasWater = false;                // 2.43/2.44 only
    int32_t waterVersion = 0;
    Bytes waterData;                      // UNKNOWN layout (172 bytes for version 1, 44 for version 2)
    Bytes recordTail;                     // 2.43/2.44: the record's bytes after the 60 parsed ones (UNKNOWN; kept for writeMap)
};

inline uint32_t entityIdLow(uint64_t id) { return static_cast<uint32_t>(id & 0xFFFFFFFF); }
inline uint32_t entityIdHigh(uint64_t id) { return static_cast<uint32_t>(id >> 32); }
inline uint64_t makeEntityId(uint32_t low, uint32_t high) { return (static_cast<uint64_t>(high) << 32) | low; }

struct MapGeneratedAbv {
    uint64_t entityId = 0;
    uint8_t shape = 0;
    Vec3 extents;
};

struct MapCameraKeyframe {
    int32_t frameNumber = 0;
    Vec3 position;
    Quat rotation;
    float focalLength = 0;
    int32_t arriveTimeMs = 0;
    int32_t holdTimeMs = 0;
};

struct MapCameraScript {
    int32_t id = 0;
    int32_t returnTimeMs = 0;
    std::vector<MapCameraKeyframe> keyframes;
};

struct MapRegion {
    int32_t regionId = 0;
    int32_t priority = 0;
    int32_t enabledFlags = 0;
    int32_t ambient = 0;
    int32_t music = 0;
    int32_t music2 = -1;                  // 2.43 only
    int32_t music3 = -1;                  // 2.43 only
    int32_t environmentMap = 0;
    int32_t sky = 0;
    int32_t displayName = 0;
};

struct MapTerrainVisSettings {
    int32_t detailLevel = 0;
    int32_t algorithm = 0;
    float maxDistance = 0;
    float fadeDistance = 0;
};

struct MapFile {
    uint16_t minorVersion = 0;
    uint16_t majorVersion = 0;
    int32_t templateVersion = 0;
    int32_t status = 0;
    std::vector<int32_t> terrainIds;
    MapTerrainVisSettings terrainVis;
    std::vector<MapEntity> entities;
    std::vector<MapGeneratedAbv> generatedAbvs;
    int32_t dayLengthSeconds = 0;
    int32_t startingSkyTime = 0;
    std::vector<MapCameraScript> cameraScripts;
    std::vector<MapRegion> regions;
    int32_t entityRecordSize = 0;         // 2.43/2.44: the file's entity record size (>= 60)
    Bytes trailing;                       // bytes after the parsed sections (none in the shipped maps; kept for writeMap)
    size_t bytesConsumed = 0;
    size_t fileSize = 0;
};

MapFile readMap(const Bytes& data);
MapFile readMap(const std::string& path);
// The inverse of readMap: the same layout for the map's own version. A map read and written back unchanged is byte-identical
// (checked on every shipped map: viewport_test RASA_MAPROUNDTRIP=1). New entities in a 2.43/2.44 map get a zero-filled record tail.
Bytes writeMap(const MapFile& map);

// ------------------------------------------------------------------------------------------
// .vis (as read by the client's BodyContainerAABSP / PVS deserializers)
//   u8 streamFlags (2 = binary), u32 containerVersion (1), u8 hasTree
//   tree: u32 treeVersion (1-3; all shipped maps are 3), u32 nodeFormatVersion (1), u32 nodeCount,
//         nodes (52 bytes): u32 index, i32 parent, i32 child0, i32 child1, u32 leafIndex (0xFFFFFFFF = interior),
//         f32 boundsMin x,y,z, f32 boundsMax x,y,z, u32 splitAxis (0..2, 3 = leaf), f32 d (split = -d)
//   u8 hasPvs; PVS: u32 version (1-2), u32 leafCount,
//         leafCount x { u32 dataSize, u64 timestamp, u32 compressed (version 2 only), data }
//         data = zlib stream of a bitset: leaf i visible <=> bit (i & 0x1F) of u32 word (i >> 5)
//   u8 flag; then one trailing byte the client never reads
// ------------------------------------------------------------------------------------------
struct VisNode {
    uint32_t index = 0;
    int32_t parent = -1;
    int32_t child0 = -1;
    int32_t child1 = -1;
    uint32_t leafIndex = 0xFFFFFFFF;
    Bounds bounds;
    uint32_t splitAxis = 3;
    float planeD = 0;

    bool isLeaf() const { return splitAxis == 3; }
    float splitPosition() const { return -planeD; }
};

struct VisPvsRow {
    uint32_t dataSize = 0;
    uint64_t timestamp = 0;
    bool compressed = false;
    bool damaged = false;                 // stream ended early (seen in characterselection.vis); padded with zeros
    std::vector<uint32_t> words;          // empty when the leaf has no PVS data
    Bytes stored;                         // the row's bytes as in the file (written back unchanged by writeVis)
};

inline bool pvsHasData(const VisPvsRow& row) { return !row.words.empty(); }
inline bool pvsLeafVisible(const VisPvsRow& row, uint32_t leaf) {
    return ((row.words[leaf >> 5] >> (leaf & 0x1F)) & 0x1) != 0;
}

struct VisFile {
    uint8_t streamFlags = 0;
    uint32_t containerVersion = 0;
    bool hasTree = false;
    uint32_t treeVersion = 0;
    uint32_t nodeFormatVersion = 0;
    std::vector<VisNode> nodes;
    bool hasPvs = false;
    uint32_t pvsVersion = 0;
    uint32_t leafCount = 0;
    std::vector<VisPvsRow> rows;          // indexed by leaf index
    bool hasTrailingFlag = false;
    uint8_t trailingFlag = 0;
    size_t damagedRows = 0;
    size_t bytesConsumed = 0;
    size_t fileSize = 0;
    Bytes tail;                           // everything after the rows: the flag byte and the byte the client never reads
};

VisFile readVis(const Bytes& data);
VisFile readVis(const std::string& path);
// The file again: unchanged rows keep their stored bytes, so a file read and written back is byte-identical (all 77 shipped maps).
Bytes writeVis(const VisFile& vis);
// A row the way the game's TRasa::PVS::SetPVS (tabula_rasa.exe FUN_00855090) stores one: the words as given, zlib level 1 (every
// shipped row re-compresses byte for byte at level 1), "compressed" 1 - or stored raw, "compressed" 0, when that is larger - and
// the time as its timestamp. clearPvsRow leaves a row
// without data, which the game reads as every leaf visible (TRasa::PVS::LoadPVS FUN_00855260 fills it with 0xFF) - always safe.
void setPvsRow(VisFile& vis, uint32_t leaf, const std::vector<uint32_t>& words, uint64_t timestamp);
void clearPvsRow(VisFile& vis, uint32_t leaf);
// Index of the leaf node containing a point (descends by split planes); -1 if outside the root.
int32_t findLeafNode(const VisFile& vis, const Vec3& point);
// Whether the PVS lets a box be seen from a point, as the game's cull tests a body (FUN_007cfc10): the point's leaf row (a row
// without data, a point outside the tree or a file without a PVS: everything visible; a leaf always sees itself) against the
// leaves the box overlaps.
bool pvsBoxVisible(const VisFile& vis, const Vec3& eye, const Bounds& box);

// ------------------------------------------------------------------------------------------
// .geo model (chunk file). File starts "CHNK" 'B' 'L' "XX" (binary, little-endian). Every chunk:
//   u32 tag (FourCC as a little-endian u32, so "GBOD" is stored as the bytes D O B G),
//   u32 payloadSize, u32 version, u32 reserved (0), then payloadSize bytes.
// GBOD (gfxBody) -> BBOX, CPDG, property table, PSKE skeleton, pieces (GPCE / GSKN), shadows.
// GPCE (gfxGeometryPiece) -> EFCT material, INDX indices, VERT vertices (DECL layout), BBOX, bone name.
// GSKN wraps a GPCE plus the bone palette for skinning (3 bones per vertex: BLENDWEIGHT FLOAT2 +
// BLENDINDICES D3DCOLOR). Sub-chunks that are not needed are skipped by size.
// ------------------------------------------------------------------------------------------
constexpr uint32_t fourcc(const char (&tag)[5]) {
    return (uint32_t(uint8_t(tag[0])) << 24) | (uint32_t(uint8_t(tag[1])) << 16) |
           (uint32_t(uint8_t(tag[2])) << 8) | uint32_t(uint8_t(tag[3]));
}
std::string tagName(uint32_t tag);

// D3D9 vertex element: type = D3DDECLTYPE, method = D3DDECLMETHOD, usage = D3DDECLUSAGE.
struct VertexElement {
    uint8_t type = 0;
    uint8_t method = 0;
    uint8_t usage = 0;
    uint8_t usageIndex = 0;
    uint32_t offset = 0;
};

struct GeoVertex {
    Vec3 position;
    Vec3 position1;                    // POSITION1, if present (TRSphBillboard: the sprite's centre; POSITION is the corner offset)
    Vec3 normal;
    Vec2 uv;
    Vec2 uv1;                          // TEXCOORD1, if present (e.g. GlowTexCoord 1)
    Vec2 uv2;                          // TEXCOORD2, if present (e.g. DecalTexCoord 2)
    Vec2 uv3;                          // TEXCOORD3, if present (water: VolMapTexCoord 3)
    // Tangent frame for normal maps (Pal* effects): TANGENT0 = tangent, TANGENT1 = binormal (the Pal vertex shader
    // vs2x_OffsetVSNoParallax reads dcl_tangent / dcl_tangent1; verified 2026-10-11).
    Vec3 tangent;
    Vec3 binormal;
    uint32_t colour = 0xFFFFFFFF;      // D3DCOLOR (ARGB)
    // Skinning (GSKN pieces): BLENDWEIGHT holds weightCount - 1 explicit weights, the last is 1 - their sum;
    // BLENDINDICES is a D3DCOLOR whose bytes 0, 1, 2, 3 (no swizzle; verified 2026-10-10) index the piece's skinBones.
    float blendWeight0 = 1, blendWeight1 = 0, blendWeight2 = 0, blendWeight3 = 0;
    uint32_t blendIndices = 0;
};

inline uint32_t blendIndex(const GeoVertex& v, uint32_t i) { return (v.blendIndices >> (i * 8)) & 0xFF; }
inline float blendWeight(const GeoVertex& v, uint32_t i) {
    switch (i) {
        case 0: return v.blendWeight0;
        case 1: return v.blendWeight1;
        case 2: return v.blendWeight2;
        default: return v.blendWeight3;
    }
}

struct GeoParameter {
    std::string key;
    std::string value;                 // stringified
    // PARM v2 type (material parameters only; 0 for user data): 1 bool, 2 int, 3 floats (value = them space-separated), 4 string,
    // 5 / 8 an asset id (a texture).
    int32_t type = 0;
};

struct GeoPiece {
    bool skinned = false;
    uint32_t version = 0;
    std::string effectName;
    std::vector<GeoParameter> parameters;
    std::string diffuseTexture;        // the "DiffuseTexture" parameter, if present
    std::vector<VertexElement> layout;
    uint32_t stride = 0;
    std::vector<GeoVertex> vertices;
    std::vector<uint8_t> rawVertices;  // the VERT chunk's vertex bytes as stored (vertices.size() x stride, in `layout`)
    std::vector<uint32_t> indices;     // triangle list, Direct3D (clockwise-front) winding
    Bounds bounds;
    std::string boneName;              // bone this piece is attached to
    std::vector<std::string> skinBones;
    // Avatar swap sets (GPCE v8+, verified over all 18,748 such pieces): the body region this piece belongs to
    // (equipmentdata.swapset: 1 Torso, 2 Legs, 3 Boots, 4 Skin/Face, 5 Hair/Helm, 6 Gloves, 7 Face Hi, 8 Face Lo;
    // 0 = not swappable, 99 = low-LOD stand-in), its group ("flesh", "undies", "hair", the suit's name) and name.
    uint32_t swapId = 0;
    std::string swapGroup;
    std::string pieceName;             // e.g. "Torso", "Torso_LOD1"
    std::vector<GeoParameter> userData;    // USDA key/value pairs, e.g. SwapID, LOD, LODPercentage
    uint32_t lod = 0;                  // USDA "LOD" (any case); 0 = full detail
};

// Avatar skin/hair/clothing hueing: effects with "Hue" in the name add a colour weighted by the diffuse alpha.
bool isHuedEffect(const std::string& effectName);

struct GeoBone {
    std::string name;
    int32_t parent = -1;
    Quat rotation;
    Vec3 translation;
    Vec3 scale{1, 1, 1};
    // BDAT's 4x4 matrix: the inverse bind pose in mesh space (Direct3D row-vector layout, translation in the last row):
    // bone-local = v.x * inverseBindX + v.y * inverseBindY + v.z * inverseBindZ + inverseBindT. Skinning uses it as
    // posed world x inverse bind; it can differ from the inverse of the PSKE transforms (npc_eloh_hologram_large).
    bool hasInverseBind = false;
    Vec3 inverseBindX{1, 0, 0};
    Vec3 inverseBindY{0, 1, 0};
    Vec3 inverseBindZ{0, 0, 1};
    Vec3 inverseBindT{0, 0, 0};
};

struct GeoProperty {
    int32_t id = 0;
    std::string key;
    std::string value;
};

// Contact point (GBOD CPDG chunk; verified 2026-10-10 on all 7,238 models, 36,840 points): CPDG v1 { u32 count,
// count x CPDF v1 { u32 id, i32 bone (PSKE index, -1 = model space), quaternion x y z w, position, u32 pairCount,
// pairCount x (cstr key, cstr value) } }. Keys: cpName, lsys "<cp>,<light>.ltmp", psys "<cp>,<system>.pfx", light
// parameters (Range, ConeAngle, ...).
struct GeoContactPoint {
    uint32_t id = 0;
    int32_t bone = -1;
    Quat rotation;
    Vec3 position;
    std::vector<GeoParameter> values;
};

// A contact point's connection-point identity (TRasa::ConnectionPointUtil::ParseName, tabula_rasa.exe FUN_00924470,
// verified 2026-10-13): from its "cpNameId" value ("<type letter><usage letter><number>": H 1, P 2, S 3, D 4; S 1, P 2)
// or else its "cpName": a 4-character prefix from the table at 0x00d02aa0 (HPP_ 1/2, HPS_ 1/1, PPP_ 2/2, PPS_ 2/1,
// SPP_ 3/2, SPS_ 3/1, DPP_ 4/2, DPS_ 4/1 = type / usage) and the rest matched case-insensitively against the name table at
// 0x00d02b10 (= generated.client.connectionpoint: 11 Right_Hand, 14 Left_Hand, 28 VFX1, 66 Pistol_Holster, ...).
// The CPDF id is NOT this id (avatar_hum_m_nude_caucasian_v01: HPS_Right_Hand has CPDF id 8). Lookups by connection point
// (FUN_00924880) match type 1 and the requested usage: 1 (HPS_, the socket on a body; special-FX events, an avatar's side
// of an accessory) or 2 (HPP_, the plug on an accessory, TRasa::EntityBody::FinalizeAddAccessory FUN_00502060).
struct ConnectionPointName {
    bool valid = false;
    uint32_t type = 0;
    uint32_t usage = 0;
    uint32_t id = 0;
};
ConnectionPointName parseConnectionPointName(const GeoContactPoint& cp);
std::string connectionPointIdName(uint32_t id);       // "Right_Hand" etc.; "" if unknown

struct GeoModel {
    uint32_t version = 0;
    Bounds bounds;
    std::vector<GeoContactPoint> contactPoints;
    std::vector<GeoProperty> properties;
    std::vector<GeoBone> bones;
    std::vector<GeoPiece> pieces;
    uint32_t shadowCount = 0;
};

GeoModel readGeo(const Bytes& data);
// Only the GBOD header: version, bounds, contact points and the property table (no skeleton, pieces or vertices).
GeoModel readGeoHeader(const Bytes& data);
// OBJ export. Pieces attached to a bone are moved by it (rotate, scale, translate - as TRRM does).
// rightHanded = true negates z (Direct3D winding then reads correctly as OBJ's counter-clockwise).
void writeGeoObj(const GeoModel& model, const std::string& objPath, bool applyBoneTransforms, bool rightHanded = true);

// ------------------------------------------------------------------------------------------
// Animation (.anm). Verified 2026-10-10 over all 6,238 files (6,236 parse; 2 are 68-byte stubs):
//   ANIM v4 { u32 trackCount, u8 0, then per track: fourcc (UNKNOWN; often the key chunk's), TRAK v3 {
//     u8 0, fourcc target ("SKEL" bone / "EFCT" material), cstr name, u8 0, u32 flags (UNKNOWN: 95, 26, 0),
//     u32 keyCount, key chunk } }, then 4 UNKNOWN bytes.
// Key chunks list their components in the order scale, rotation, translation, then time:
//   K* (KEYT, KEYR, KEYS, KERT, KEST, KESR, KSRT): float32 scale xyz, quaternion xyzw, translation xyz, time
//   X* (XKER, XKRT, XKSR, XSRT): half scale, int16/32767 quaternion, half translation, half time
// Keys are absolute local bone transforms in the .geo skeleton's convention (track names = PSKE bone names);
// 30 keys per second. Components a track lacks keep the bone's bind value.
// ------------------------------------------------------------------------------------------
struct AnimKey {
    float time = 0;                    // seconds
    Vec3 scale{1, 1, 1};
    Quat rotation;
    Vec3 translation;
};

struct AnimTrack {
    std::string name;                  // bone name for "SKEL" tracks
    uint32_t target = 0;               // fourcc as read (u32 little-endian of the reversed text, like chunk tags)
    uint32_t keyKind = 0;              // key chunk tag
    uint32_t flags = 0;                // UNKNOWN
    // > 0: sampleTrack wraps its time by this itself - a track of a second animation merged into a model's (SceneView: a model with
    // several "anim" properties plays each looping on its own length).
    float period = 0;
    bool hasScale = false;
    bool hasRotation = false;
    bool hasTranslation = false;
    std::vector<AnimKey> keys;
};

// Material ("EFCT") tracks animate a texture transform of every .geo piece whose GPCE group (GeoPiece::swapGroup) is the
// track's group. Layout (verified on all .anm, 106,229 keys): cstr group, cstr parameter (TexCoordTransform0..2), u32 0,
// u32 keyCount, KEUV chunk of keyCount x 8 f32. Key = scaleU, scaleV, rotation (3), translateU, translateV, time (exe
// FUN_00609c90 reader, FUN_006d2360 interpolates every component linearly). Verified in game 2026-10-13: the Bootcamp
// hologram's "hologram 2d" pieces (TexCoordTransform0 translateV 0 -> 3 over 6 s) repeat every 1.99 s in a capture.
struct MaterialKey {
    float scaleU = 1, scaleV = 1;
    Vec3 rotation;                     // only z (component 4) is used, radians
    float translateU = 0, translateV = 0;
    float time = 0;                    // seconds
};

struct MaterialTrack {
    std::string group;                 // .geo piece group
    std::string parameter;             // effect parameter, e.g. "TexCoordTransform0"
    float period = 0;                  // > 0: wraps its own time (see AnimTrack::period)
    std::vector<MaterialKey> keys;
};

struct Animation {
    uint32_t version = 0;
    float duration = 0;                // last key time over all tracks (bone and material)
    std::vector<AnimTrack> tracks;     // bone ("SKEL") tracks
    std::vector<MaterialTrack> materialTracks;
};

Animation readAnimation(const Bytes& data);

// ------------------------------------------------------------------------------------------
// Animation markers (.mkr, anim01/02.glm): events at times in the animation of the same name (x.mkr <-> x.anm), e.g. the
// strike of an attack, footsteps, sounds. Chunk file AMRK v1 { u32 count, count x { u8 type, u32 time (milliseconds) } }.
// Marker types: the engine's name table (tabula_rasa.exe, the switch at 0x00820e00, 61 cases; anything else "unknown") - 0-28
// equal client/animmarkers.py (START .. UNPAUSE_HEAD_TRACKING), 29 PreStrike, 30-36 Footstep2-8, 37-44 Audio1-8, 45-48
// Windup5-8, 49-52 Resolve5-8, 53-60 Timer1-8.
// ------------------------------------------------------------------------------------------
struct AnimMarker {
    uint8_t type = 0;
    uint32_t timeMs = 0;
};

struct AnimationMarkers {
    uint32_t version = 0;
    std::vector<AnimMarker> markers;   // in file order
};

AnimationMarkers readAnimationMarkers(const Bytes& data);
// The inverse: "CHNKBLXX" (or `header`, the first 8 bytes of a file read), AMRK chunk { u32 count, count x (u8 type, u32 ms) }.
// Byte-identical on every shipped .mkr (viewport_test RASA_MKRSCAN).
Bytes writeAnimationMarkers(const AnimationMarkers& markers, const Bytes& header = {});
const char* animMarkerTypeName(int type);

// Asset catalogues (.cat, catalogs.glm, 5,205 files - the preload lists the client reads for an entity class / ability / action /
// start-up; named class<id>, ability<id>+<n>, action<id>+<n>, startup). Chunk file CTLG v3 {
//   u32 1, u32 N, N x (asset id, u32 count)          - the direct assets and how often each is listed
//   u32 1, records: (asset id, u32 n, n x asset id)  - ended by (INON, 0); the first record (owner INON) is the load list, the
//                                                      others a .pfx / .geo's dependencies (shaders, textures) }
// An asset id is a chunk: ISTR (a file name, C string) or INON (none). Grammar checked exactly on every shipped file.
struct CatalogAsset {
    std::string name;
    uint32_t count = 0;
};
struct CatalogRecord {
    std::string owner;                 // "" = INON (the load list)
    std::vector<std::string> assets;
};
struct Catalog {
    uint32_t version = 0;
    std::vector<CatalogAsset> direct;
    std::vector<CatalogRecord> records;
};
Catalog readCatalog(const Bytes& data);   // the engine's names ("Strike", "Footstep1", ...); "unknown" outside 0-60
const AnimTrack* findTrack(const Animation& animation, const std::string& boneName);
// Interpolated key at time (clamped to the track's range): linear scale/translation, normalised lerp rotation.
AnimKey sampleTrack(const AnimTrack& track, float time);
MaterialKey sampleMaterialTrack(const MaterialTrack& track, float time);   // linear, clamped to the track's range
// A key as the TexCoordTransform the vertex shaders apply: u' = dot((u, v, 1), rowU), v' = dot((u, v, 1), rowV), from
// c = (u, v) - 0.5 rotated by rotation.z, scaled, + 0.5 + translation. The exe's conversion is not found; this is fitted
// exactly to the .geo files' stored matrices (written from the first key; see CLAUDE.md "Material animation tracks").
void materialKeyTransform(const MaterialKey& key, Vec3& rowU, Vec3& rowV);

}  // namespace tr
