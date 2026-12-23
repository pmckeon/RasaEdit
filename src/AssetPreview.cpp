#include "AssetPreview.h"

#include "EditorContext.h"
#include "GpuTexture.h"
#include "particles.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>

// stb_image (vcpkg "stb"): the plain images the game ships beside its .dds textures - 20 .tga (32-bit icons and the soldier /
// specialist colour palettes) and trlogo.jpg - and any .png / .bmp. Only these decoders are compiled in.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#include "stb_image.h"

namespace {

std::string lowerExtension(const std::string& name) {
    const size_t dot = name.rfind('.');
    return dot == std::string::npos ? std::string() : tr::toLowerAscii(name.substr(dot));
}

bool isTextExtension(const std::string& ext) {
    for (const char* e : {".xml", ".sky", ".ltmp", ".txt", ".cfg", ".ini", ".py", ".csv", ".lua", ".htm", ".html"})
        if (ext == e) return true;
    return false;
}

const char* primitiveName(uint8_t p) {
    switch (p) {
        case 0: return "point";
        case 1: return "line";
        case 2: return "sprite";
        case 3: return "aligned sprite";
        case 4: return "oriented sprite";
        default: return "?";
    }
}

// A catalogue's records: the first (owner INON) is the load list, the rest an asset's dependencies.
struct CatalogRecordsSplit {
    std::vector<std::string> load;
    std::vector<const tr::CatalogRecord*> dependencies;
};
CatalogRecordsSplit splitCatalogRecords(const tr::Catalog& c) {
    CatalogRecordsSplit out;
    for (size_t k = 0; k < c.records.size(); ++k) {
        if (k == 0 && c.records[k].owner.empty()) out.load = c.records[k].assets;
        else out.dependencies.push_back(&c.records[k]);
    }
    return out;
}

}  // namespace

AssetPreview::~AssetPreview() { release(); }

void AssetPreview::release() {
    releaseModel();
    renderer_.reset();
    releaseTexture();
    releaseSound();
    releaseMovie();
    packageSound_.release();
    if (mixer_) MIX_DestroyMixer(mixer_);      // destroys its tracks too
    mixer_ = nullptr;
    track_ = nullptr;
    if (mixerInitialised_) MIX_Quit();
    mixerInitialised_ = false;
}

void AssetPreview::releaseModel() {
    scene_.reset();            // before the map it refers to
    map_.reset();
    modelFitted_ = false;
    modelVisible_ = false;
}

void AssetPreview::releaseTexture() {
    if (texture_ && device_) gpu::ReleaseTexture(device_, texture_);
    texture_ = nullptr;
    pixels_.clear();
    textureWidth_ = textureHeight_ = 0;
}

void AssetPreview::stopSound() {
    if (track_) MIX_StopTrack(track_, 0);
}

void AssetPreview::releaseSound() {
    stopSound();
    if (track_) MIX_SetTrackAudio(track_, nullptr);
    if (sound_) MIX_DestroyAudio(sound_);
    sound_ = nullptr;
    soundFile_.clear();
    soundFrames_ = -1;
}

void AssetPreview::select(EditorContext& ctx, const std::string& name) {
    // Selection happens while ImGui is building the frame; the previous model's renderer target may still be referenced
    // by draw lists of earlier frames only, which have been submitted - SDL defers the release until they finish.
    releaseModel();
    releaseTexture();
    releaseSound();
    releaseMovie();
    links_ = nullptr;
    playing_.clear();
    animationFile_.clear();
    animationModels_.clear();
    animationModelsLooking_ = false;
    animationModel_.clear();
    particlesOnly_ = false;
    package_ = false;
    packageBodies_.clear();
    packageBody_ = 0;
    packageSounds_.clear();
    packageSound_.stop();
    kind_ = Kind::None;
    text_.clear();
    summary_.clear();
    contents_.clear();
    contentsFilter_[0] = 0;
    name_ = name;
    device_ = ctx.device;
    if (name.empty() || !ctx.assets) return;

    const auto location = ctx.assets->locate(name);
    if (location && location->inArchive) {
        char line[512];
        std::snprintf(line, sizeof line, "%s\n%u bytes (%u stored%s)\n",
                      std::filesystem::path(ctx.assets->archives()[location->archiveIndex].archive->path()).filename().string().c_str(),
                      location->entry->rawSize, location->entry->storedSize, location->entry->flags ? ", zlib" : "");
        summary_ = line;
    } else if (location) {
        summary_ = location->filePath + "\n";
    }
    tr::Bytes data;
    if (!ctx.assets->tryRead(name, data)) {
        summary_ += "\n(could not be read)\n";
        return;
    }
    const std::string ext = lowerExtension(name);
    try {
        if (ext == ".geo") {
            const tr::GeoModel model = tr::readGeo(data);
            size_t vertices = 0, triangles = 0;
            for (const auto& p : model.pieces) {
                vertices += p.vertices.size();
                triangles += p.indices.size() / 3;
            }
            summary_ += "\n" + std::to_string(model.pieces.size()) + " pieces, " + std::to_string(model.bones.size()) + " bones, " +
                        std::to_string(vertices) + " vertices, " + std::to_string(triangles) + " triangles, " +
                        std::to_string(model.contactPoints.size()) + " contact points\n";
            for (const auto& p : model.pieces)
                summary_ += "  " + std::string(p.skinned ? "skinned " : "") + p.effectName + "  " + p.diffuseTexture + "\n";
            const std::string anm = name.substr(0, name.size() - 4) + ".anm";
            if (ctx.assets->exists(anm)) summary_ += "plays " + anm + "\n";
            openScene(ctx, name);
        } else if (ext == ".dds") {
            tr::DdsHeader header;
            pixels_ = tr::decodeDds(data, header);
            textureWidth_ = header.width;
            textureHeight_ = header.height;
            summary_ += "\n" + tr::ddsFormatName(header) + ", " + std::to_string(header.width) + " x " + std::to_string(header.height) + ", " +
                        std::to_string(header.mipCount) + " mip levels\n";
            buildTextureView();
            kind_ = Kind::Texture;
        } else if (ext == ".tga" || ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp") {
            int w = 0, h = 0, channels = 0;
            stbi_uc* rgba = stbi_load_from_memory(data.data(), int(data.size()), &w, &h, &channels, 4);
            if (!rgba) throw std::runtime_error(std::string("not decodable: ") + stbi_failure_reason());
            pixels_.resize(size_t(w) * size_t(h));
            for (size_t k = 0; k < pixels_.size(); ++k) {
                pixels_[k].red = rgba[4 * k];
                pixels_[k].green = rgba[4 * k + 1];
                pixels_[k].blue = rgba[4 * k + 2];
                pixels_[k].alpha = rgba[4 * k + 3];
            }
            stbi_image_free(rgba);
            textureWidth_ = uint32_t(w);
            textureHeight_ = uint32_t(h);
            static const char* const kinds[] = {"", "grey", "grey + alpha", "RGB", "RGBA"};
            summary_ += "\n" + std::to_string(w) + " x " + std::to_string(h) + ", " + (channels >= 1 && channels <= 4 ? kinds[channels] : "?") + "\n";
            buildTextureView();
            kind_ = Kind::Texture;
        } else if (ext == ".bik") {
            // Bink video (RAD Game Tools; the game's intro, logos and the movies data/movies names after maps): the header only, as
            // FFmpeg's bink demuxer reads it - "BIK" + revision, u32 size - 8, u32 frames, u32 largest frame, u32 frames, u32 width,
            // u32 height, u32 fps numerator, u32 denominator, u32 video flags, u32 audio tracks; per track u32 (decoded size), then
            // u16 sample rate + u16 flags (0x2000 stereo, 0x1000 DCT) each, then a u32 id each. Played from the loose file (Bink.h).
            tr::ByteReader r(data);
            const uint32_t magic = r.u32();
            if ((magic & 0xFFFFFF) != 0x4B4942 && (magic & 0xFFFFFF) != 0x32424B) throw std::runtime_error("not a Bink file");
            const char version = char(magic >> 24);
            r.u32();
            const uint32_t frames = r.u32(), largest = r.u32();
            r.u32();
            const uint32_t width = r.u32(), height = r.u32(), fpsNum = r.u32(), fpsDen = r.u32();
            r.u32();
            const uint32_t tracks = r.u32();
            const double fps = fpsDen ? double(fpsNum) / double(fpsDen) : 0.0;
            char line[256];
            std::snprintf(line, sizeof line, "\nBink %s video (revision %c): %u x %u, %u frames at %.3f fps = %.1f s, largest frame %u bytes\n",
                          (magic & 0xFFFFFF) == 0x32424B ? "2" : "1", version, width, height, frames, fps, fps > 0 ? frames / fps : 0.0, largest);
            summary_ += line;
            if (tracks < 16) {
                r.skip(4 * size_t(tracks));
                for (uint32_t t = 0; t < tracks; ++t) {
                    const uint32_t rate = r.u16(), flags = r.u16();
                    std::snprintf(line, sizeof line, "audio track %u: %u Hz, %s, %s\n", t + 1, rate, (flags & 0x2000) ? "stereo" : "mono",
                                  (flags & 0x1000) ? "DCT" : "RDFT");
                    summary_ += line;
                }
            }
            kind_ = Kind::Info;
            if (location && !location->inArchive) {
                moviePath_ = location->filePath;
                if (restartMovie()) kind_ = Kind::Movie;
            } else {
                summary_ += "(not played: only loose movie files are played)\n";
            }
        } else if (ext == ".wav" || ext == ".ogg" || ext == ".mp3") {
            // Decoded on the fly while playing, from the file kept in memory (the stream reads soundFile_).
            if (!mixerInitialised_) mixerInitialised_ = MIX_Init();
            soundFile_ = std::move(data);
            SDL_IOStream* io = mixerInitialised_ ? SDL_IOFromConstMem(soundFile_.data(), soundFile_.size()) : nullptr;
            sound_ = io ? MIX_LoadAudio_IO(mixer_, io, false, true) : nullptr;
            if (sound_ && MIX_GetAudioFormat(sound_, &soundSpec_)) {
                soundFrames_ = MIX_GetAudioDuration(sound_);
                char line[160];
                if (soundFrames_ >= 0)
                    std::snprintf(line, sizeof line, "\n%d Hz, %d channel%s, %.2f s\n", soundSpec_.freq, soundSpec_.channels,
                                  soundSpec_.channels == 1 ? "" : "s", double(MIX_AudioFramesToMS(sound_, soundFrames_)) / 1000.0);
                else
                    std::snprintf(line, sizeof line, "\n%d Hz, %d channel%s, length unknown\n", soundSpec_.freq, soundSpec_.channels,
                                  soundSpec_.channels == 1 ? "" : "s");
                summary_ += line;
                kind_ = Kind::Sound;
            } else {
                summary_ += std::string("\nnot playable: ") + SDL_GetError() + "\n";
                releaseSound();
            }
        } else if (isTextExtension(ext)) {
            text_.assign(data.begin(), data.end());
            kind_ = Kind::Text;
        } else if (ext == ".anm") {
            const tr::Animation a = tr::readAnimation(data);
            char line[160];
            std::snprintf(line, sizeof line, "\n%.2f s, %zu bone tracks, %zu material tracks\n", a.duration, a.tracks.size(), a.materialTracks.size());
            summary_ += line;
            for (const tr::AnimTrack& t : a.tracks) summary_ += "  " + t.name + " (" + std::to_string(t.keys.size()) + " keys)\n";
            for (const tr::MaterialTrack& t : a.materialTracks) summary_ += "  material: " + t.group + " / " + t.parameter + "\n";
            animationFile_ = name;
            kind_ = Kind::Info;                       // until a model to play it on is chosen (setAnimationModels)
        } else if (ext == ".pfx") {
            const tr::ParticleSystem s = tr::readParticleSystem(data);
            summary_ += "\n" + std::to_string(s.groups.size()) + " particle groups\n";
            for (const tr::ParticleGroup& g : s.groups)
                summary_ += "  " + g.name + ": " + primitiveName(g.primitive) + ", max " + std::to_string(g.maxParticles) + ", " +
                            (g.texture.empty() ? std::string("no texture") : g.texture) + (g.enabled ? "" : " (disabled)") + "\n";
            openScene(ctx, "");
            scene_->setStandaloneParticles(name);
            particlesOnly_ = true;
        } else if (ext == ".pkg") {
            const tr::SfxPackage p = tr::readSfxPackage(data);
            summary_ += "\n" + std::to_string(p.events.size()) + " events: " + std::to_string(p.accessories.size()) + " accessories, " +
                        std::to_string(p.particles.size()) + " particle attaches, " + std::to_string(p.lights.size()) + " lights\n";
            for (const tr::SfxAccessory& a : p.accessories)
                summary_ += "  accessory " + a.mesh + (a.animation.empty() ? "" : " + " + a.animation) + (a.package.empty() ? "" : " -> " + a.package) + "\n";
            for (const tr::SfxParticleAttach& a : p.particles) summary_ += "  particles " + a.file + "\n";
            for (const tr::SfxLight& l : p.lights)
                summary_ += "  light " + std::string(l.spot ? "spot" : "point") + ", " + (l.durationMs ? std::to_string(l.durationMs) + " ms" : std::string("persistent")) + "\n";
            for (const tr::SfxBeam& b : p.beams)
                summary_ += "  beam " + b.texture + ", " + (b.durationMs ? std::to_string(b.durationMs) + " ms" : std::string("persistent")) + "\n";
            for (const tr::SfxParticleTowards& t : p.towards)
                summary_ += "  particles towards " + t.file + (t.location == 0 && t.sourceAccessory == 0 ? "" : " (aimed at another body: not played)") + "\n";
            for (const tr::SfxTracer& t : p.tracers)
                summary_ += "  tracer " + t.asset + " (a trail swept by two moving points: not drawn)\n";
            for (const tr::SfxProjectile& pr : p.projectiles)
                summary_ += "  projectile " + pr.projectile + (pr.particle.empty() ? "" : " + " + pr.particle) + " (not drawn)\n";
            for (const tr::SfxSound& s : p.sounds) packageSounds_.push_back(int32_t(s.audioSet));
            // The bodies it plays on: objects whose usable state (or a transition into it) attaches it, then the effect proxy.
            if (ctx.gameData) {
                for (const tr::GameData::UsablePackageUse& u : ctx.gameData->usablePackageUsers(name)) {
                    const std::string mesh = ctx.gameData->classMeshName(u.classId);
                    if (mesh.empty() || mesh == "default.geo") continue;
                    std::string label = ctx.gameData->className(u.classId) + " (state " + std::to_string(u.stateId) +
                                        (u.previousState == 97 ? "" : ", from " + std::to_string(u.previousState)) + ") - " + mesh;
                    bool seen = false;
                    for (const auto& b : packageBodies_) seen = seen || b.second == mesh;
                    if (!seen) packageBodies_.emplace_back(label, mesh);
                }
            }
            packageBodies_.emplace_back("the effect proxy (particle_proxy.geo: every HPS_ point at its origin)", "particle_proxy.geo");
            package_ = true;
            openPackageBody(ctx);
        } else if (ext == ".cat") {
            const tr::Catalog c = tr::readCatalog(data);
            // What it preloads for: class<id> = an entity class, ability<id>+<n> / action<id>+<n>, startup.
            const std::string base = name.substr(0, name.size() - 4);
            if (ctx.gameData && base.rfind("class", 0) == 0 && base.size() > 5 &&
                std::all_of(base.begin() + 5, base.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
                const int32_t classId = int32_t(std::strtol(base.c_str() + 5, nullptr, 10));
                const std::string className = ctx.gameData->className(classId);
                summary_ += "\npreload list of entity class " + std::to_string(classId) + (className.empty() ? "" : " " + className) + "\n";
            }
            const CatalogRecordsSplit split = splitCatalogRecords(c);
            summary_ += "\n" + std::to_string(c.direct.size()) + " direct assets, load list of " + std::to_string(split.load.size()) +
                        ", " + std::to_string(split.dependencies.size()) + " assets with dependencies\n";
            std::vector<std::vector<std::string>> rows;
            for (const tr::CatalogAsset& a : c.direct) rows.push_back({a.name, std::to_string(a.count)});
            addContentSection(ctx, "Direct assets", {"Asset", "Listed"}, std::move(rows), {0});
            rows.clear();
            for (size_t k = 0; k < split.load.size(); ++k) rows.push_back({std::to_string(k + 1), split.load[k]});
            addContentSection(ctx, "Load list", {"#", "Asset"}, std::move(rows), {1});
            rows.clear();
            for (const tr::CatalogRecord* r : split.dependencies)
                for (const std::string& a : r->assets) rows.push_back({r->owner, a});
            addContentSection(ctx, "Dependencies", {"Asset", "Needs"}, std::move(rows), {0, 1});
            kind_ = Kind::Info;
        } else if (ext == ".map") {
            const tr::MapFile m = tr::readMap(data);
            char line[256];
            const int start = m.startingSkyTime, day = m.dayLengthSeconds;
            const double hours = day > 0 ? 24.0 * double(start) / double(day) : 0.0;
            std::snprintf(line, sizeof line, "\nmap %u.%u, template version %d, status %d\nday %d s, starts at %d s (%02d:%02d)\n", m.majorVersion,
                          m.minorVersion, m.templateVersion, m.status, day, start, int(hours), int((hours - int(hours)) * 60.0 + 0.5) % 60);
            summary_ += line;
            std::string terrain;
            for (int32_t id : m.terrainIds) terrain += (terrain.empty() ? "" : ", ") + std::to_string(id);
            summary_ += "terrain " + (terrain.empty() ? std::string("none") : terrain) + "\n" + std::to_string(m.entities.size()) + " entities, " +
                        std::to_string(m.regions.size()) + " regions, " + std::to_string(m.generatedAbvs.size()) + " generated collision volumes, " +
                        std::to_string(m.cameraScripts.size()) + " camera scripts\n";
            std::vector<std::vector<std::string>> rows;
            for (const tr::MapEntity& e : m.entities) {
                std::snprintf(line, sizeof line, "%.2f %.2f %.2f", e.location.x, e.location.y, e.location.z);
                const std::string className = ctx.gameData ? ctx.gameData->className(e.classId) : std::string();
                const std::string mesh = ctx.gameData ? ctx.gameData->classMeshName(e.classId) : std::string();
                char scale[32];
                std::snprintf(scale, sizeof scale, "%g", e.scale);
                rows.push_back({std::to_string(e.entityId), std::to_string(e.classId), className, mesh, line, scale, std::to_string(e.cullLayer),
                                std::to_string(e.flags)});
            }
            addContentSection(ctx, "Entities", {"Entity id", "Class", "Class name", "Mesh", "Position", "Scale", "Cull layer", "Flags"},
                              std::move(rows), {3});
            rows.clear();
            for (const tr::MapRegion& r : m.regions) {
                const std::string sky = ctx.gameData && r.sky ? ctx.gameData->stringById(r.sky) : std::string();
                const std::string env = ctx.gameData && r.environmentMap ? ctx.gameData->stringById(r.environmentMap) : std::string();
                const std::string shown = ctx.gameData && r.displayName ? ctx.gameData->regionDisplayName(r.displayName) : std::string();
                std::snprintf(line, sizeof line, "0x%x", unsigned(r.enabledFlags));
                rows.push_back({std::to_string(r.regionId), std::to_string(r.priority), line, sky, env, shown});
            }
            addContentSection(ctx, "Regions", {"Region", "Priority", "Flags", "Sky", "Environment map", "Name"}, std::move(rows), {3, 4});
            rows.clear();
            for (const tr::MapGeneratedAbv& a : m.generatedAbvs) {
                std::snprintf(line, sizeof line, "%.2f %.2f %.2f", a.extents.x, a.extents.y, a.extents.z);
                rows.push_back({std::to_string(a.entityId), std::to_string(int(a.shape)), line});
            }
            addContentSection(ctx, "Generated collision volumes", {"Entity id", "Shape", "Extents"}, std::move(rows));
            rows.clear();
            for (const tr::MapCameraScript& c : m.cameraScripts)
                rows.push_back({std::to_string(c.id), std::to_string(c.keyframes.size()), std::to_string(c.returnTimeMs)});
            addContentSection(ctx, "Camera scripts", {"Script", "Keyframes", "Return (ms)"}, std::move(rows));
            kind_ = Kind::Info;
        } else if (ext == ".vis") {
            const tr::VisFile v = tr::readVis(data);
            size_t leaves = 0, withData = 0;
            double density = 0;
            for (const tr::VisNode& n : v.nodes) leaves += n.isLeaf() ? 1 : 0;
            std::vector<std::vector<std::string>> rows;
            char line[256];
            for (const tr::VisNode& n : v.nodes) {
                if (!n.isLeaf()) continue;
                std::string seen = "all (no data)";
                if (n.leafIndex < v.rows.size() && tr::pvsHasData(v.rows[n.leafIndex])) {
                    size_t visible = 0;
                    for (uint32_t k = 0; k < v.leafCount; ++k) visible += tr::pvsLeafVisible(v.rows[n.leafIndex], k) ? 1 : 0;
                    seen = std::to_string(visible);
                    ++withData;
                    density += v.leafCount ? double(visible) / double(v.leafCount) : 0.0;
                }
                std::snprintf(line, sizeof line, "%.1f %.1f %.1f .. %.1f %.1f %.1f", n.bounds.min.x, n.bounds.min.y, n.bounds.min.z, n.bounds.max.x,
                              n.bounds.max.y, n.bounds.max.z);
                rows.push_back({std::to_string(n.leafIndex), line, seen});
            }
            std::snprintf(line, sizeof line, "\n%zu tree nodes, %zu leaves; PVS v%u: %zu rows with data (mean %.0f %% of the leaves seen), the rest see every leaf\n",
                          v.nodes.size(), leaves, v.pvsVersion, withData, withData ? 100.0 * density / double(withData) : 0.0);
            summary_ += line;
            addContentSection(ctx, "Leaves", {"Leaf", "Bounds", "Leaves seen"}, std::move(rows));
            kind_ = Kind::Info;
        } else if (ext == ".mkr") {
            const tr::AnimationMarkers m = tr::readAnimationMarkers(data);
            const std::string anm = name.substr(0, name.size() - 4) + ".anm";
            summary_ += "\n" + std::to_string(m.markers.size()) + " markers of " + anm + "\n";
            std::vector<std::vector<std::string>> rows;
            for (const tr::AnimMarker& k : m.markers) rows.push_back({std::to_string(k.timeMs), std::to_string(int(k.type)), tr::animMarkerTypeName(k.type)});
            addContentSection(ctx, "Markers", {"Time (ms)", "Type", "Name"}, std::move(rows));
            if (ctx.assets->exists(anm)) addContentSection(ctx, "Animation", {"File"}, {{anm}}, {0});
            kind_ = Kind::Info;
        }
    } catch (const std::exception& e) {
        summary_ += std::string("\nparse error: ") + e.what() + "\n";
        releaseModel();
        kind_ = Kind::None;
    }
}

// The shown texture for the current mode (ImGui draws textures alpha-blended, so the modes are separate images).
void AssetPreview::buildTextureView() {
    if (texture_ && device_) gpu::ReleaseTexture(device_, texture_);
    texture_ = nullptr;
    if (pixels_.empty() || !device_) return;
    std::vector<tr::Rgba8> view = pixels_;
    for (size_t k = 0; k < view.size(); ++k) {
        tr::Rgba8& p = view[k];
        if (textureMode_ == 1) {
            p.alpha = 255;
        } else if (textureMode_ == 2) {
            p.red = p.green = p.blue = p.alpha;
            p.alpha = 255;
        } else {
            // Over a checkerboard of 8-pixel squares, so transparency shows.
            const uint32_t x = uint32_t(k % textureWidth_), y = uint32_t(k / textureWidth_);
            const uint32_t back = ((x >> 3) ^ (y >> 3)) & 0x1 ? 0x99 : 0x66;
            auto over = [&](uint8_t c) { return uint8_t((c * p.alpha + back * (255 - p.alpha)) / 255); };
            p.red = over(p.red);
            p.green = over(p.green);
            p.blue = over(p.blue);
            p.alpha = 255;
        }
    }
    texture_ = uploadRgbaTexture(device_, view.data(), textureWidth_, textureHeight_);
}

void AssetPreview::openScene(EditorContext& ctx, const std::string& mesh) {
    releaseModel();
    // The scene: one entity of class 1 at the origin (none for a particle system); everything else empty.
    if (!renderer_) {
        renderer_ = createRenderer(ctx.device);
        renderer_->setDeferred(false);     // RasaEdit draws forward (light and quick); the deferred path is OpenRasa's
    }
    map_ = std::make_unique<tr::MapBundle>();
    map_->name = "preview";
    if (!mesh.empty()) {
        tr::MapEntity entity;
        entity.classId = 1;
        map_->map.entities.push_back(entity);
    }
    scene_ = std::make_unique<SceneView>(*renderer_, *ctx.assets, *map_, [mesh](int32_t) { return mesh; }, [](int32_t) { return true; });
    scene_->showPlaceholders = false;
    // The game's distance culling (culling layers: 100 m for most objects, never past 250 m) is about the world; a preview frames the
    // model from as far as its size needs (the 260 m Bane mining drill from ~300 m), so it is off here.
    scene_->gameDistances = false;
    scene_->setRegionEnvironmentMaps({});        // Env1.dds, the client's default cube
    target_ = tr::Vec3{0, 1, 0};
    distance_ = 5.0f;
    yaw_ = 2.6f;
    pitch_ = -0.25f;
    animationTime_ = 0;
    modelFitted_ = false;
    frontEndCamera_ = tr::toLowerAscii(mesh).rfind("ui_fe_", 0) == 0;
    kind_ = Kind::Model;
}

// gfxView's projection (tabula_rasa.exe FUN_005e7360, traced 2026-10-20): s = 1 / tan(fieldOfView / 2) is the scale of the view's
// LONGER side and the other is s x long / short, so a wide view's fieldOfView is horizontal (1.047 = 60 degrees across).
// The front-end screens' light set: gameuiutil.py g_kLoginFrontEndLightInfo (login, credits, options) and g_kCharacterFrontEndLightInfo
// (character select / create) are the same - directional light 1 travelling (10, 0, 10), colour (0.9, 0.8, 0.8), light 2 black,
// hemisphere top 0.95, bottom 0.3 - handed to the SceneView by SetupSceneView. VERIFIED in OpenRasa's login.trace (2026-10-25, the login
// screen at 1920 x 1080): the game draws that view FORWARD - texture x vertex colour x (lerp(bottom, top, (N.y + 1) / 2) + Color x
// sat(N . -Direction)) (the backdrop plates' TRDiffMapVertColorNoFog: vs_2_x gHemiLight / gDirLight[0], ps texture x oD0 x MatDiffuse
// x 2, MatDiffuse 0.5), no fog; gDirLight[0] is the light combiner's CombinedDirLight, direction normalize((0, -1, 0) + travel x
// luminance(colour)) = (0.4516 -0.7695 0.4516). The character screens' mannequins are drawn forward too (OpenRasa's
// tabula_rasa.10.trace, 2026-10-25: Pal per-pixel forward shaders with the hemi and combined directional light unscaled), so the full
// light set applies, and the non-Pal pieces (the plates) get MatDiffuse x 0.5 (SceneView::forwardScene); the plates are flat, so per
// vertex = per pixel. Matched the in-game login shot within 0 - 12 % per region.
SceneLighting AssetPreview::frontEndLighting() {
    const float colour[3] = {0.9f, 0.8f, 0.8f};
    const float lum = 0.3f * colour[0] + 0.59f * colour[1] + 0.11f * colour[2];
    const float k = lum / std::sqrt(2.0f);   // normalize(10, 0, 10) x luminance
    tr::Vec3 travel{k, -1.0f, k};
    const float n = std::sqrt(travel.x * travel.x + travel.y * travel.y + travel.z * travel.z);
    travel = tr::Vec3{travel.x / n, travel.y / n, travel.z / n};
    SceneLighting l;
    l.towardsLight = tr::Vec3{-travel.x, -travel.y, -travel.z};
    l.sunFront = Vec4f{colour[0], colour[1], colour[2], 1};
    l.sunBack = Vec4f{0, 0, 0, 1};
    l.forwardTowards = l.towardsLight;
    l.forwardColour = Vec4f{colour[0], colour[1], colour[2], 1};
    l.hemiTop = Vec4f{0.95f, 0.95f, 0.95f, 1};
    l.hemiBottom = Vec4f{0.3f, 0.3f, 0.3f, 1};
    l.fog = false;
    l.sunShadows = false;
    l.clearColour = SDL_FColor{0, 0, 0, 1};
    return l;
}

float AssetPreview::frontEndFovY(float aspect) const {
    const float halfAcross = 1.047f * 0.5f;
    return aspect >= 1.0f ? 2.0f * std::atan(std::tan(halfAcross) / aspect) : 2.0f * halfAcross;
}

void AssetPreview::setAnimationModels(EditorContext& ctx, const std::vector<ModelUse>& models, bool stillLooking) {
    if (animationFile_.empty()) return;
    animationModels_ = models;
    animationModelsLooking_ = stillLooking;
    if (animationModel_.empty() && !animationModels_.empty()) {
        // The first model it plays on, playing it from the start.
        animationModel_ = animationModels_.front().model;
        openScene(ctx, animationModel_);
        scene_->setEntityAnimation(0, animationFile_);
    }
}

void AssetPreview::drawAnimationModels(EditorContext& ctx) {
    if (animationFile_.empty()) return;
    if (animationModels_.empty()) {
        ImGui::TextDisabled(animationModelsLooking_ ? "Looking for the models it plays on..." : "No model plays it in the game's files.");
        return;
    }
    if (!ImGui::CollapsingHeader("Plays on", ImGuiTreeNodeFlags_DefaultOpen)) return;
    ImGui::TextDisabled("%zu model(s)%s; a click shows it on that one", animationModels_.size(), animationModelsLooking_ ? " so far" : "");
    if (ImGui::BeginChild("animationmodels", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * std::min<size_t>(animationModels_.size(), 8) + 4),
                          ImGuiChildFlags_Borders)) {
        for (size_t k = 0; k < animationModels_.size(); ++k) {
            const ModelUse& u = animationModels_[k];
            ImGui::PushID(int(k));
            if (ImGui::Selectable((u.model + "  (" + u.why + ")").c_str(), tr::toLowerAscii(u.model) == tr::toLowerAscii(animationModel_))) {
                animationModel_ = u.model;
                openScene(ctx, u.model);
                scene_->setEntityAnimation(0, animationFile_);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void AssetPreview::draw(EditorContext& ctx) {
    modelVisible_ = false;
    if (name_.empty()) {
        ImGui::TextDisabled("Select an asset.");
        return;
    }
    ImGui::TextWrapped("%s", name_.c_str());
    drawAnimationModels(ctx);
    switch (kind_) {
        case Kind::Model: drawModel(ctx); break;
        case Kind::Texture: drawTexture(); break;
        case Kind::Sound: drawSound(); break;
        case Kind::Movie: drawMovie(); break;
        default: break;
    }
    ImGui::TextWrapped("%s", summary_.c_str());
    drawContents(ctx);
    if (kind_ == Kind::Text) {
        ImGui::InputTextMultiline("##assettext", text_.data(), text_.size() + 1, ImVec2(-1, -1), ImGuiInputTextFlags_ReadOnly);
    }
}

void AssetPreview::addContentSection(EditorContext& ctx, std::string title, std::vector<std::string> columns,
                                     std::vector<std::vector<std::string>> rows, std::vector<int> assetColumns) {
    ContentSection section;
    section.title = std::move(title);
    section.columns = std::move(columns);
    section.rows.reserve(rows.size());
    for (std::vector<std::string>& cells : rows) {
        ContentRow row;
        for (int c : assetColumns)
            if (c < int(cells.size()) && !cells[size_t(c)].empty() && ctx.assets && ctx.assets->exists(cells[size_t(c)])) row.links |= 1u << c;
        row.cells = std::move(cells);
        section.rows.push_back(std::move(row));
    }
    contents_.push_back(std::move(section));
    filterContents();
}

// Rows with a cell containing the filter text (case-insensitive), in every section.
void AssetPreview::filterContents() {
    const std::string filter = tr::toLowerAscii(contentsFilter_);
    for (ContentSection& section : contents_) {
        section.shown.clear();
        for (size_t r = 0; r < section.rows.size(); ++r) {
            bool match = filter.empty();
            for (const std::string& cell : section.rows[r].cells)
                if (!match && tr::toLowerAscii(cell).find(filter) != std::string::npos) match = true;
            if (match) section.shown.push_back(int(r));
        }
    }
}

void AssetPreview::drawContents(EditorContext& ctx) {
    if (contents_.empty()) return;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##contentsfilter", "Filter the contents", contentsFilter_, sizeof contentsFilter_)) filterContents();
    for (size_t s = 0; s < contents_.size(); ++s) {
        ContentSection& section = contents_[s];
        if (section.rows.empty()) continue;
        const std::string header = section.title + " (" +
                                   (section.shown.size() == section.rows.size() ? std::to_string(section.rows.size())
                                                                                : std::to_string(section.shown.size()) + " of " + std::to_string(section.rows.size())) +
                                   ")###contents" + std::to_string(s);
        if (!ImGui::CollapsingHeader(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) continue;
        if (section.shown.empty()) continue;
        const float rowHeight = ImGui::GetTextLineHeightWithSpacing();
        const float height = rowHeight * float(std::min<size_t>(section.shown.size(), 16) + 1) + ImGui::GetStyle().CellPadding.y * 2.0f;
        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable |
                                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit;
        ImGui::PushID(int(s));
        if (ImGui::BeginTable("##contents", int(section.columns.size()), flags, ImVec2(0, height))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            for (const std::string& column : section.columns) ImGui::TableSetupColumn(column.c_str());
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(int(section.shown.size()));
            while (clipper.Step())
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const ContentRow& row = section.rows[size_t(section.shown[size_t(i)])];
                    ImGui::TableNextRow();
                    for (size_t c = 0; c < row.cells.size() && c < section.columns.size(); ++c) {
                        ImGui::TableSetColumnIndex(int(c));
                        if ((row.links >> c) & 0x1) {
                            ImGui::PushID(i * 64 + int(c));
                            if (ImGui::TextLink(row.cells[c].c_str())) ctx.showAssetRequest = row.cells[c];
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open %s", row.cells[c].c_str());
                            ImGui::PopID();
                        } else {
                            ImGui::TextUnformatted(row.cells[c].c_str());
                        }
                    }
                }
            ImGui::EndTable();
        }
        ImGui::PopID();
    }
}

void AssetPreview::openPackageBody(EditorContext& ctx) {
    const std::string& mesh = packageBodies_[size_t(std::clamp(packageBody_, 0, int(packageBodies_.size()) - 1))].second;
    openScene(ctx, mesh);
    scene_->previewTimedEffects = true;
    scene_->setEntityPackage(0, name_);
    if (mesh == "particle_proxy.geo") {          // nothing to fit to: frame the origin
        target_ = tr::Vec3{0, 1, 0};
        distance_ = 6.0f;
        modelFitted_ = true;
    }
}

// The package's controls: the body it plays on, Restart (the package clock, timed lights and beams again), its sounds.
void AssetPreview::drawPackage(EditorContext& ctx) {
    if (!package_ || !scene_) return;
    if (packageBodies_.size() > 1) {
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##pkgbody", ("On " + packageBodies_[size_t(packageBody_)].first).c_str())) {
            for (size_t k = 0; k < packageBodies_.size(); ++k)
                if (ImGui::Selectable(packageBodies_[k].first.c_str(), int(k) == packageBody_) && int(k) != packageBody_) {
                    packageBody_ = int(k);
                    openPackageBody(ctx);
                }
            ImGui::EndCombo();
        }
    }
    if (!scene_) return;
    if (ImGui::SmallButton("Restart package")) scene_->setEntityPackage(0, name_);
    ImGui::SameLine();
    if (ImGui::SmallButton("Stop")) scene_->stopPackage();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ends what runs and fires marker 24 (Stop), as a STOP event does.");
    ImGui::SameLine();
    ImGui::TextDisabled("%.1f s", scene_->packageTime());
    if (const size_t timers = scene_->packageTimersRunning(); timers > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("%zu timer%s running", timers, timers == 1 ? "" : "s");
    }
    // The markers its events wait for (tr::SfxPackage): starting fires 0 and TIME events fire Timer markers; the rest come from the
    // body's animation or an ability script in the game - fired here by hand.
    const std::vector<uint32_t> markers = scene_->packageMarkers();
    bool any = false;
    for (uint32_t m : markers) {
        if (m == 0) continue;
        if (!any) {
            ImGui::TextUnformatted("Fire marker:");
            any = true;
        }
        ImGui::SameLine();
        ImGui::PushID(int(m));
        if (ImGui::SmallButton(tr::animMarkerTypeName(int(m)))) scene_->firePackageMarker(m);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Marker %u: the events waiting for it trigger.", m);
        ImGui::PopID();
    }
    if (!scene_->packageFired().empty()) {
        std::string fired;
        const auto& log = scene_->packageFired();
        for (size_t k = log.size() > 8 ? log.size() - 8 : 0; k < log.size(); ++k) {
            char item[64];
            std::snprintf(item, sizeof(item), "%s%s %.1f s", fired.empty() ? "" : ", ", tr::animMarkerTypeName(int(log[k].second)), log[k].first);
            fired += item;
        }
        ImGui::TextDisabled("Fired: %s", fired.c_str());
    }
    if (packageSounds_.empty() || !ctx.gameData) return;
    if (ImGui::TreeNode("pkgsounds", "Sounds (%zu)", packageSounds_.size())) {
        for (size_t k = 0; k < packageSounds_.size(); ++k) {
            const int32_t set = packageSounds_[k];
            ImGui::PushID(int(k));
            ImGui::Text("audio set %d %s", set, ctx.gameData->audioSetName(set).c_str());
            const std::vector<tr::GameData::AudioSetSound> members = ctx.gameData->audioSetSounds(set);
            for (size_t m = 0; m < members.size(); ++m) {
                ImGui::PushID(int(m));
                const bool playing = packageSound_.playing(members[m].file);
                if (ImGui::SmallButton(playing ? "Stop" : "Play")) {
                    if (playing) packageSound_.stop();
                    else if (ctx.assets && ctx.assets->exists(members[m].file)) packageSound_.play(members[m].file, ctx.assets->read(members[m].file));
                }
                ImGui::SameLine();
                ImGui::TextUnformatted(members[m].file.c_str());
                ImGui::PopID();
            }
            if (members.empty()) ImGui::TextDisabled("  (no sounds in this set)");
            ImGui::PopID();
        }
        if (!packageSound_.error().empty()) ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "%s", packageSound_.error().c_str());
        ImGui::TreePop();
    }
}

void AssetPreview::drawModel(EditorContext& ctx) {
    drawPackage(ctx);
    if (!scene_ || !renderer_) return;
    if (ImGui::Checkbox("Front-end camera", &frontEndCamera_) && !frontEndCamera_) modelFitted_ = false;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("As the login / character screens show it: camera at (0, 0.9, 0) looking +z, 60 degrees across, black behind\n"
                          "(client/gameui.py SetupFrontEndSceneView, FrontEnd/BkgdView).");
    if (frontEndCamera_) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        const char* shapes[] = {"16:9", "4:3"};
        ImGui::Combo("##feaspect", &frontEndAspect_, shapes, 2);
    }
    const float width = std::max(64.0f, ImGui::GetContentRegionAvail().x);
    const ImVec2 size = frontEndCamera_ ? ImVec2(width, width / (frontEndAspect_ == 0 ? 16.0f / 9.0f : 4.0f / 3.0f))
                                        : ImVec2(width, std::max(160.0f, std::min(width, ImGui::GetContentRegionAvail().y * 0.6f)));
    const float scale = ImGui::GetIO().DisplayFramebufferScale.x;
    renderer_->resize(uint32_t(size.x * scale), uint32_t(size.y * scale));     // before the image is referenced
    ImGui::InvisibleButton("modelpreview", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const ImVec2 origin = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddImage(ImTextureRef((ImTextureID)(intptr_t)renderer_->colourTarget()), origin, ImVec2(origin.x + size.x, origin.y + size.y));
    if (!frontEndCamera_ && ImGui::IsItemActive() && (ImGui::IsMouseDragging(ImGuiMouseButton_Left) || ImGui::IsMouseDragging(ImGuiMouseButton_Right))) {
        const ImVec2 d = ImGui::GetIO().MouseDelta;
        yaw_ += d.x * 0.01f;
        pitch_ = std::clamp(pitch_ - d.y * 0.01f, -1.5f, 1.5f);
    }
    // Middle drag moves the camera (and the point it turns about) in the view plane, the model following the cursor.
    if (!frontEndCamera_ && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        const ImVec2 d = ImGui::GetIO().MouseDelta;
        const ViewCamera& camera = scene_->camera();
        const float metresPerPixel = 2.0f * distance_ * std::tan(camera.fovY * 0.5f) / size.y;
        target_ = add(target_, add(scaled(camera.right(), -d.x * metresPerPixel), scaled(camera.up(), d.y * metresPerPixel)));
    }
    // Ctrl + wheel zooms (the plain wheel scrolls the panel); with Ctrl held the preview owns the wheel, so the panel does not scroll too.
    if (!frontEndCamera_ && ImGui::GetIO().KeyCtrl && ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY) && ImGui::GetIO().MouseWheel != 0)
        distance_ *= std::pow(0.85f, ImGui::GetIO().MouseWheel);
    modelVisible_ = true;
    const size_t total = scene_->modelsTotal(), loaded = scene_->modelsLoaded(), failed = scene_->modelsFailed();
    if (failed > 0) ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "The model failed to load.");
    else if (loaded < total) ImGui::TextDisabled("Loading...");
    else if (frontEndCamera_) ImGui::TextDisabled("The game's front-end camera (fixed).");
    else ImGui::TextDisabled("Drag to turn, middle drag to move, Ctrl + wheel to zoom.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset view")) modelFitted_ = false;
    if (particlesOnly_ || !animationFile_.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Restart")) {
            if (particlesOnly_) scene_->setStandaloneParticles(name_);
            else scene_->setEntityAnimation(0, animationFile_);
        }
    }
    ImGui::SameLine();
    ImGui::Checkbox("Textures", &scene_->showTextures);
    ImGui::SameLine();
    ImGui::Checkbox("Effects", &scene_->showEffects);
    ImGui::SameLine();
    ImGui::Checkbox("Particles", &scene_->showParticles);
    // The animations the game's files tie to this model (ModelAnimations.h): a click plays one, looping, from its start.
    if (links_ && !links_->groups.empty() && ImGui::CollapsingHeader("Animations", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Text("Playing: %s", playing_.empty() ? "the model's own animation (if any)" : playing_.c_str());
        if (!playing_.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Back to its own")) {
                playing_.clear();
                scene_->setEntityAnimation(0, "");
            }
        }
        drawAnimationGroups(*links_, [&](const AnimationChoice& c) {
            const std::string label = c.frequency > 0 ? c.name + "  (weight " + std::to_string(c.frequency) + ")" : c.name;
            if (ImGui::Selectable(label.c_str(), tr::toLowerAscii(c.name) == tr::toLowerAscii(playing_))) {
                playing_ = c.name;
                scene_->setEntityAnimation(0, c.name);
            }
        });
        ImGui::Spacing();
    }
}

void AssetPreview::render(EditorContext&, gpu::CommandBuffer* commands) {
    if (kind_ == Kind::Movie) {
        // The movie's picture: a texture of its size, re-uploaded when a new frame was decoded (outside any pass).
        if (!movie_ || movieRgba_.empty() || !device_) return;
        if (!movieTexture_) {
            gpu::TextureCreateInfo info = {};
            info.type = gpu::TEXTURETYPE_2D;
            info.format = gpu::TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.usage = gpu::TEXTUREUSAGE_SAMPLER;
            info.width = uint32_t(movie_->width());
            info.height = uint32_t(movie_->height());
            info.layer_count_or_depth = 1;
            info.num_levels = 1;
            movieTexture_ = gpu::CreateTexture(device_, &info);
            movieChanged_ = true;
        }
        if (!movieChanged_ || !movieTexture_) return;
        gpu::TransferBufferCreateInfo tb = {};
        tb.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        tb.size = uint32_t(movieRgba_.size());
        gpu::TransferBuffer* buffer = gpu::CreateTransferBuffer(device_, &tb);
        void* mapped = gpu::MapTransferBuffer(device_, buffer, false);
        std::memcpy(mapped, movieRgba_.data(), movieRgba_.size());
        gpu::UnmapTransferBuffer(device_, buffer);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TextureTransferInfo from = {};
        from.transfer_buffer = buffer;
        gpu::TextureRegion to = {};
        to.texture = movieTexture_;
        to.w = uint32_t(movie_->width());
        to.h = uint32_t(movie_->height());
        to.d = 1;
        gpu::UploadToTexture(copy, &from, &to, false);
        gpu::EndCopyPass(copy);
        gpu::ReleaseTransferBuffer(device_, buffer);
        movieChanged_ = false;
        return;
    }
    if (kind_ != Kind::Model || !modelVisible_ || !scene_ || !renderer_ || !renderer_->colourTarget()) return;
    scene_->loadPending(0.05);
    if (particlesOnly_) {
        // A particle system: framed on where its particles are once it has run two seconds (most systems are steady by then), then left alone.
        tr::Vec3 centre;
        float radius = 0;
        if (!modelFitted_ && scene_->standaloneParticleTime() >= 2.0f && scene_->standaloneParticleBounds(centre, radius)) {
            target_ = centre;
            distance_ = std::max(1.0f, std::max(radius, 0.5f) / std::sin(scene_->camera().fovY * 0.5f) * 1.1f);
            modelFitted_ = true;
        }
    } else if (!modelFitted_ && scene_->fitEntityToModel(0)) {
        // Frame the model's bounds: centre, and far enough that its bounding sphere fits the view.
        tr::Vec3 centre;
        float radius = 1;
        scene_->entityBounds(0, centre, radius);
        target_ = centre;
        distance_ = std::max(0.5f, radius / std::sin(scene_->camera().fovY * 0.5f) * 1.05f);
        yaw_ = 2.6f;
        pitch_ = -0.25f;
        modelFitted_ = true;
    }
    ViewCamera& camera = scene_->camera();
    scene_->blackBackground = frontEndCamera_;
    if (frontEndCamera_) scene_->fixedLighting = frontEndLighting();
    else scene_->fixedLighting.reset();
    scene_->forwardScene = frontEndCamera_;
    if (frontEndCamera_) {
        camera.yaw = 0;
        camera.pitch = 0;
        camera.position = tr::Vec3{0, 0.9f, 0};
        camera.fovY = frontEndFovY(frontEndAspect_ == 0 ? 16.0f / 9.0f : 4.0f / 3.0f);
        camera.nearZ = 0.1f;
        camera.farZ = 10000.0f;
    } else {
        camera.fovY = 1.0f;
        camera.yaw = yaw_;
        camera.pitch = pitch_;
        camera.position = subtract(target_, scaled(camera.forward(), distance_));
        camera.nearZ = std::max(0.01f, distance_ * 0.01f);
        camera.farZ = std::max(100.0f, distance_ * 20.0f);
    }
    scene_->drawDistance = camera.farZ;
    scene_->particleDistance = camera.farZ;
    const float dt = ImGui::GetIO().DeltaTime;
    scene_->advanceParticles(dt);
    scene_->advanceLights(dt);
    scene_->queueDraws(Selection{});
    renderer_->record(commands);
}

void AssetPreview::drawTexture() {
    if (!texture_) return;
    const char* modes[] = {"Colour + alpha", "Colour", "Alpha"};
    ImGui::SetNextItemWidth(140);
    if (ImGui::Combo("##texmode", &textureMode_, modes, 3)) buildTextureView();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::SliderFloat("##texzoom", &textureZoom_, 0.0f, 4.0f, textureZoom_ <= 0.0f ? "fit" : "%.2fx");
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) textureZoom_ = 0;
    const float available = std::max(32.0f, ImGui::GetContentRegionAvail().x);
    const float zoom = textureZoom_ > 0.0f ? textureZoom_ : std::min(1.0f, available / float(textureWidth_));
    const ImVec2 size(float(textureWidth_) * zoom, float(textureHeight_) * zoom);
    if (ImGui::BeginChild("texview", ImVec2(0, std::min(size.y + 16, std::max(160.0f, ImGui::GetContentRegionAvail().y * 0.6f))), ImGuiChildFlags_None,
                          ImGuiWindowFlags_HorizontalScrollbar))
        ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)texture_), size);
    ImGui::EndChild();
}

void AssetPreview::releaseMovie() {
    if (movieAudio_) SDL_DestroyAudioStream(movieAudio_);
    movieAudio_ = nullptr;
    if (movieAudioSubsystem_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    movieAudioSubsystem_ = false;
    if (movieTexture_ && device_) gpu::ReleaseTexture(device_, movieTexture_);
    movieTexture_ = nullptr;
    movie_.reset();
    moviePath_.clear();
    movieAudioPending_.clear();
    movieRgba_.clear();
    moviePlaying_ = false;
    movieShown_ = -1;
}

// (Re)opens moviePath_ and decodes the first frame; the audio stream (when open) is emptied and given the new audio.
bool AssetPreview::restartMovie() {
    movie_ = std::make_unique<media::BinkMovie>();
    std::string error;
    if (!movie_->open(moviePath_, &error)) {
        summary_ += "(not played: " + error + ")\n";
        movie_.reset();
        return false;
    }
    if (movieAudio_) {
        SDL_PauseAudioStreamDevice(movieAudio_);
        SDL_ClearAudioStream(movieAudio_);
    }
    movieAudioPending_.clear();
    moviePushed_ = 0;
    movieWallClock_ = 0;
    movieShown_ = -1;
    moviePlaying_ = false;
    advanceMovie();
    return movieShown_ == 0;
}

// Decodes the frames the clock has reached (the first at once) and converts the newest to RGBA: limited-range BT.601 (full range for
// the 'k' revision), each chroma sample over 2 x 2 pixels - binkw32's own conversion is not traced. Unlike the game (which closes a
// movie once Bink's next frame number reaches the frame count), the preview shows every frame.
void AssetPreview::advanceMovie() {
    if (!movie_) return;
    const uint64_t now = SDL_GetTicksNS();
    double clock = 0;
    if (movieAudio_ && movie_->audioChannels()) {
        const int queued = std::max(SDL_GetAudioStreamQueued(movieAudio_), 0);
        clock = std::max(double(moviePushed_) - double(queued) / (4.0 * movie_->audioChannels()), 0.0) / movie_->audioRate();
    } else {
        if (moviePlaying_) movieWallClock_ += double(now - movieLastNs_) / 1e9;
        clock = movieWallClock_;
    }
    movieLastNs_ = now;
    const int due = movieShown_ < 0 ? 0 : moviePlaying_ ? int(std::floor(clock * movie_->framesPerSecond())) : movieShown_;
    bool decoded = false;
    while (movieShown_ < due && movie_->nextFrame() < movie_->frameCount()) {
        std::string error;
        if (!movie_->decodeNext(&error)) {
            summary_ += "(frame " + std::to_string(movie_->nextFrame()) + ": " + error + ")\n";
            moviePlaying_ = false;
            break;
        }
        ++movieShown_;
        decoded = true;
        const std::vector<float> samples = movie_->takeAudio();
        if (movieAudio_) {
            SDL_PutAudioStreamData(movieAudio_, samples.data(), int(samples.size() * sizeof(float)));
            moviePushed_ += samples.size() / size_t(std::max(movie_->audioChannels(), 1));
        } else {
            movieAudioPending_.insert(movieAudioPending_.end(), samples.begin(), samples.end());
        }
    }
    // The end: the last frame has had its time.
    if (moviePlaying_ && movie_->nextFrame() >= movie_->frameCount() && clock * movie_->framesPerSecond() >= double(movie_->frameCount())) {
        moviePlaying_ = false;
        if (movieAudio_) SDL_PauseAudioStreamDevice(movieAudio_);
    }
    if (!decoded) return;
    const int w = movie_->width(), h = movie_->height();
    movieRgba_.resize(size_t(w) * size_t(h) * 4);
    const bool full = movie_->fullRange();
    const int ky = full ? 65536 : 76309, rv = full ? 91881 : 104597, gu = full ? 22554 : 25675, gv = full ? 46802 : 53279,
              bu = full ? 116130 : 132201, y0 = full ? 0 : 16;
    for (int y = 0; y < h; ++y) {
        const uint8_t* yr = movie_->plane(0) + y * movie_->stride(0);
        const uint8_t* ur = movie_->plane(1) + (y >> 1) * movie_->stride(1);
        const uint8_t* vr = movie_->plane(2) + (y >> 1) * movie_->stride(2);
        uint8_t* out = movieRgba_.data() + size_t(y) * size_t(w) * 4;
        for (int x = 0; x < w; ++x, out += 4) {
            const int l = (yr[x] - y0) * ky, u = ur[x >> 1] - 128, v = vr[x >> 1] - 128;
            out[0] = uint8_t(std::clamp((l + rv * v + 32768) >> 16, 0, 255));
            out[1] = uint8_t(std::clamp((l - gu * u - gv * v + 32768) >> 16, 0, 255));
            out[2] = uint8_t(std::clamp((l + bu * u + 32768) >> 16, 0, 255));
            out[3] = 255;
        }
    }
    movieChanged_ = true;
}

void AssetPreview::drawMovie() {
    if (!movie_) return;
    advanceMovie();
    const bool atEnd = movie_->nextFrame() >= movie_->frameCount() && !moviePlaying_;
    if (ImGui::Button(moviePlaying_ ? "Pause" : atEnd ? "Play again" : "Play")) {
        if (atEnd) restartMovie();
        moviePlaying_ = !moviePlaying_ || atEnd;
        if (moviePlaying_ && !movieAudio_ && movie_->audioChannels()) {
            // The audio device opens on the first Play only; the audio decoded so far goes in first.
            movieAudioSubsystem_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
            const SDL_AudioSpec spec = {SDL_AUDIO_F32, movie_->audioChannels(), movie_->audioRate()};
            movieAudio_ = movieAudioSubsystem_ ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr) : nullptr;
            if (!movieAudio_) summary_ += std::string("(no audio output: ") + SDL_GetError() + ")\n";
        }
        if (movieAudio_ && !movieAudioPending_.empty()) {
            SDL_SetAudioStreamGain(movieAudio_, movieMuted_ ? 0.0f : 1.0f);
            SDL_PutAudioStreamData(movieAudio_, movieAudioPending_.data(), int(movieAudioPending_.size() * sizeof(float)));
            moviePushed_ += movieAudioPending_.size() / size_t(movie_->audioChannels());
            movieAudioPending_.clear();
        }
        if (movieAudio_) {
            if (moviePlaying_) SDL_ResumeAudioStreamDevice(movieAudio_);
            else SDL_PauseAudioStreamDevice(movieAudio_);
        }
        movieLastNs_ = SDL_GetTicksNS();
    }
    ImGui::SameLine();
    if (ImGui::Button("Restart")) {
        const bool was = moviePlaying_;
        restartMovie();
        moviePlaying_ = was;
        if (movieAudio_) {
            SDL_PutAudioStreamData(movieAudio_, movieAudioPending_.data(), int(movieAudioPending_.size() * sizeof(float)));
            moviePushed_ += movieAudioPending_.size() / size_t(std::max(movie_->audioChannels(), 1));
            movieAudioPending_.clear();
            if (was) SDL_ResumeAudioStreamDevice(movieAudio_);
        }
        movieLastNs_ = SDL_GetTicksNS();
    }
    if (movie_->audioChannels()) {
        ImGui::SameLine();
        if (ImGui::Checkbox("Mute", &movieMuted_) && movieAudio_) SDL_SetAudioStreamGain(movieAudio_, movieMuted_ ? 0.0f : 1.0f);
    }
    ImGui::SameLine();
    const double fps = movie_->framesPerSecond();
    char label[96];
    std::snprintf(label, sizeof label, "frame %d / %u   %.1f / %.1f s", movieShown_ + 1, movie_->frameCount(),
                  fps > 0 ? (movieShown_ + 1) / fps : 0.0, fps > 0 ? movie_->frameCount() / fps : 0.0);
    ImGui::ProgressBar(float(movieShown_ + 1) / float(std::max<uint32_t>(movie_->frameCount(), 1)), ImVec2(-1, 0), label);
    if (!movieTexture_) return;
    // The picture keeps the movie's shape (the game's UIMovie fits it the same way), as wide as the panel allows.
    const ImVec2 room = ImGui::GetContentRegionAvail();
    const float scale = std::max(0.05f, std::min(std::max(32.0f, room.x) / float(movie_->width()),
                                                 std::max(120.0f, room.y * 0.7f) / float(movie_->height())));
    ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)movieTexture_), ImVec2(float(movie_->width()) * scale, float(movie_->height()) * scale));
}

void AssetPreview::drawSound() {
    if (!sound_) return;
    const bool playing = track_ && MIX_TrackPlaying(track_);
    if (ImGui::Button(playing ? "Restart" : "Play")) {
        // The audio device is opened on the first play only (headless tests and silent sessions never open one).
        if (!mixer_) mixer_ = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
        if (mixer_ && !track_) track_ = MIX_CreateTrack(mixer_);
        const bool started = track_ && MIX_SetTrackAudio(track_, sound_) && MIX_SetTrackPlaybackPosition(track_, 0) && MIX_PlayTrack(track_, 0);
        if (!started) summary_ += std::string("audio: ") + SDL_GetError() + "\n";
    }
    if (!playing) return;
    ImGui::SameLine();
    if (ImGui::Button("Stop")) stopSound();
    ImGui::SameLine();
    const int64_t position = MIX_GetTrackPlaybackPosition(track_);
    if (soundFrames_ > 0) {
        char label[64];
        std::snprintf(label, sizeof label, "%.1f / %.1f s", double(MIX_TrackFramesToMS(track_, position)) / 1000.0,
                      double(MIX_AudioFramesToMS(sound_, soundFrames_)) / 1000.0);
        ImGui::ProgressBar(float(std::max<int64_t>(position, 0)) / float(soundFrames_), ImVec2(-1, 0), label);
    } else {
        ImGui::Text("%.1f s", double(MIX_TrackFramesToMS(track_, position)) / 1000.0);
    }
}
