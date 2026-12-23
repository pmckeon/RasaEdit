// The Map workspace's Terrain layers panel: the map's texture layer list (texlayers.tab) and clutter sets (tribbleset.tab) - see
// TerrainPalette.h for what they are. Layers take any texture the game's terrains use (the palette, every map's layers), any .dds in
// the game, or a new image (encoded DXT1 into RasaEdit's patch archive); a whole layer with its clutter can be copied from another
// map. Edits are undone with the map's other edits and saved into the map's terrain archive by Save Map.

#include "ClientWorkspace.h"

#include "GpuTexture.h"
#include "ModelExchange.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <set>

#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#include "stb_image.h"

namespace fs = std::filesystem;

namespace {

// TribbleAlignment's names as the game has them (2007 exe _tribbleAlignmentNames).
const char* tribbleAlignmentName(uint32_t a) {
    static const char* const names[] = {"Vertical", "Near Vertical", "Normal Bias", "Normal", "Near Normal"};
    return a < 5 ? names[a] : "?";
}

}  // namespace

namespace {

constexpr float kThumb = 48.0f;

std::string lower(std::string s) { return tr::toLowerAscii(std::move(s)); }

bool contains(const std::string& text, const std::string& filter) {
    return filter.empty() || lower(text).find(lower(filter)) != std::string::npos;
}

void copyInto(char* buffer, size_t size, const std::string& text) {
    std::snprintf(buffer, size, "%s", text.c_str());
}

tr::RgbaImage loadImageFile(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot open " + path);
    tr::Bytes data;
    unsigned char buffer[65536];
    for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) data.insert(data.end(), buffer, buffer + n);
    std::fclose(f);
    int w = 0, h = 0, channels = 0;
    stbi_uc* rgba = stbi_load_from_memory(data.data(), int(data.size()), &w, &h, &channels, 4);
    if (!rgba) throw std::runtime_error(std::string("not a readable image (PNG, JPEG, TGA or BMP): ") + stbi_failure_reason());
    tr::RgbaImage image;
    image.width = uint32_t(w);
    image.height = uint32_t(h);
    image.pixels.resize(size_t(w) * size_t(h));
    for (size_t k = 0; k < image.pixels.size(); ++k)
        image.pixels[k] = tr::Rgba8{rgba[4 * k], rgba[4 * k + 1], rgba[4 * k + 2], rgba[4 * k + 3]};
    stbi_image_free(rgba);
    return image;
}

// A file name for a new texture: lower case letters, digits and underscores, ending .dds.
std::string textureFileFor(const std::string& source) {
    std::string stem = lower(fs::u8path(source).stem().string());
    for (char& c : stem)
        if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
    return "terra_custom_" + stem + "_df.dds";
}

bool validTextureFile(const std::string& name) {
    if (name.size() < 5 || lower(name.substr(name.size() - 4)) != ".dds") return false;
    for (char c : name.substr(0, name.size() - 4))
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) return false;
    return true;
}

bool layersEqual(const std::vector<tr::TextureLayer>& a, const std::vector<tr::TextureLayer>& b) {
    return a.size() == b.size() && tr::writeTextureLayers(a, 4) == tr::writeTextureLayers(b, 4);
}

bool setsEqual(const std::vector<tr::TribbleSetBlock>& a, const std::vector<tr::TribbleSetBlock>& b) {
    if (a.size() != b.size()) return false;
    for (size_t k = 0; k < a.size(); ++k)
        if (a[k].raw != b[k].raw) return false;
    return true;
}

}  // namespace

// ------------------------------------------------------------------------------------------
// State
// ------------------------------------------------------------------------------------------
void ClientWorkspace::releaseGpuResources() {
    for (auto& t : thumbnails_)
        if (t.second) gpu::ReleaseTexture(ctx_.device, t.second);
    thumbnails_.clear();
    allTextures_.clear();
    if (newImageThumb_) gpu::ReleaseTexture(ctx_.device, newImageThumb_);
    newImageThumb_ = nullptr;
}

void ClientWorkspace::terrainLayersLoaded() {
    layerIds_.clear();
    tribbleBlocks_.clear();
    tribbleVersion_ = 1;
    texLayersVersion_ = 4;
    selectedLayer_ = -1;
    layerUseDirty_ = true;
    layerNotes_.clear();
    paint_.clear();
    originalPatches_.clear();
    strokeOpen_ = false;
    strokeDabs_.clear();
    strokePatches_.clear();
    pickPress_ = false;
    clutterSet_ = clutterModel_ = -1;
    for (int k = 0; k < 4; ++k) brushSlot(paintBrush, k) = BrushLayer{};     // another map's layer numbers mean nothing here
    brushLayerIds_.clear();
    if (!ctx_.map || !ctx_.map->terrainArchive) return;
    for (size_t k = 0; k < ctx_.map->textureLayers.size(); ++k) layerIds_.push_back(int(k) + 1);
    nextLayerId_ = int(layerIds_.size()) + 1;
    brushLayerIds_ = layerIds_;
    try {
        for (const tr::GlmEntry& e : ctx_.map->terrainArchive->entries()) {
            const std::string name = lower(e.name);
            if (name.size() >= 14 && name.compare(name.size() - 14, 14, "_texlayers.tab") == 0)
                tr::parseTextureLayers(ctx_.map->terrainArchive->read(e), &texLayersVersion_);
            else if (name.size() >= 15 && name.compare(name.size() - 15, 15, "_tribbleset.tab") == 0)
                tribbleBlocks_ = tr::parseTribbleSetBlocks(ctx_.map->terrainArchive->read(e), &tribbleVersion_);
        }
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("Reading the terrain's layer files failed: ") + e.what(), true);
    }
}

void ClientWorkspace::terrainLayersReset() {
    terrainLayersLoaded();
    saved_ = snapshot();
}

void ClientWorkspace::terrainLayersChanged() {
    if (!ctx_.map) return;
    try {
        ctx_.map->tribbleSets = tr::parseTribbleSets(tr::writeTribbleSetBlocks(tribbleBlocks_, tribbleVersion_));
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("A clutter set does not read: ") + e.what(), true);
    }
    layerUseDirty_ = true;
    if (selectedLayer_ >= int(ctx_.map->textureLayers.size())) selectedLayer_ = int(ctx_.map->textureLayers.size()) - 1;
    if (ctx_.scene) ctx_.scene->refreshTerrainLayers();
}

bool ClientWorkspace::terrainLayersDiffer(const MapEdit& a, const MapEdit& b) const {
    return a.layerIds != b.layerIds || !layersEqual(a.layers, b.layers) || !setsEqual(a.tribbleSets, b.tribbleSets) ||
           !samePaint(a.paint, b.paint);
}

bool ClientWorkspace::samePaint(const PaintState& a, const PaintState& b) {
    const size_t n = std::max(a.size(), b.size());
    for (size_t k = 0; k < n; ++k)
        if ((k < a.size() ? a[k] : nullptr) != (k < b.size() ? b[k] : nullptr)) return false;
    return true;
}

bool ClientWorkspace::terrainSamplesMoved() const {
    // A saved layer whose position changed (or which went away, moving the ones after it) means the samples were renumbered.
    for (size_t k = 0; k < saved_.layerIds.size(); ++k)
        if (k >= layerIds_.size() || layerIds_[k] != saved_.layerIds[k]) return true;
    return false;
}

void ClientWorkspace::restoreTerrainLayers(const MapEdit& edit) {
    if (!ctx_.map || !ctx_.map->terrainArchive) return;
    const MapEdit now = snapshot();
    if (!terrainLayersDiffer(now, edit)) return;
    const bool listDiffers = now.layerIds != edit.layerIds || !layersEqual(now.layers, edit.layers) || !setsEqual(now.tribbleSets, edit.tribbleSets);
    if (layerIds_ != edit.layerIds) {
        // Samples name layers by position: take each current position to where its layer sits in the restored list.
        std::vector<uint8_t> map(layerIds_.size() + 1, 0);
        for (size_t k = 0; k < layerIds_.size(); ++k) {
            const auto at = std::find(edit.layerIds.begin(), edit.layerIds.end(), layerIds_[k]);
            map[k + 1] = at == edit.layerIds.end() ? 0 : uint8_t(at - edit.layerIds.begin() + 1);
        }
        tr::remapTerrainLayers(ctx_.map->terrain, map);
    }
    // Painted patches: each patch whose paint differs gets the restored state's content (or its content as loaded), renumbered from the
    // layer order it was kept in to the restored one.
    std::set<size_t> restored;
    const size_t patches = std::max(paint_.size(), edit.paint.size());
    for (size_t n = 0; n < patches && n < ctx_.map->terrain.patches.size(); ++n) {
        const std::shared_ptr<const PaintedPatch> from = n < paint_.size() ? paint_[n] : nullptr;
        const std::shared_ptr<const PaintedPatch> to = n < edit.paint.size() ? edit.paint[n] : nullptr;
        if (from == to) continue;
        const std::shared_ptr<const PaintedPatch> source = to ? to : (n < originalPatches_.size() ? originalPatches_[n] : nullptr);
        if (!source) continue;
        tr::Terrain::Patch patch = source->patch;
        if (source->layerIds != edit.layerIds) {
            std::vector<uint8_t> map(source->layerIds.size() + 1, 0);
            for (size_t k = 0; k < source->layerIds.size(); ++k) {
                const auto at = std::find(edit.layerIds.begin(), edit.layerIds.end(), source->layerIds[k]);
                map[k + 1] = at == edit.layerIds.end() ? 0 : uint8_t(at - edit.layerIds.begin() + 1);
            }
            remapTerrainPatchLayers(patch, map);
        }
        ctx_.map->terrain.patches[n] = std::move(patch);
        restored.insert(n);
    }
    paint_ = edit.paint;
    ctx_.map->textureLayers = edit.layers;
    layerIds_ = edit.layerIds;
    tribbleBlocks_ = edit.tribbleSets;
    if (listDiffers) terrainLayersChanged();
    else {
        layerUseDirty_ = true;
        refreshPatches(restored);
    }
}

const TerrainPalette& ClientWorkspace::terrainPalette() {
    if (!palette_) {
        palette_ = std::make_unique<TerrainPalette>();
        if (ctx_.assets) *palette_ = scanTerrainPalette(*ctx_.assets, ctx_.mapNames);
    }
    return *palette_;
}

gpu::Texture* ClientWorkspace::thumbnail(const std::string& path) {
    const std::string file = lower(terrainTextureFile(path));
    if (file.empty() || !ctx_.assets) return nullptr;
    const auto it = thumbnails_.find(file);
    if (it != thumbnails_.end()) return it->second;
    if (thumbnailBudget_ <= 0) return nullptr;        // a few a frame: decoding a 1024 texture takes milliseconds
    --thumbnailBudget_;
    gpu::Texture* texture = nullptr;
    try {
        tr::Bytes data;
        if (ctx_.assets->tryRead(file, data)) {
            const tr::RgbaImage small = resizeImage(tr::ddsImage(data), 64, 64);
            texture = uploadRgbaTexture(ctx_.device, small.pixels.data(), 64, 64);
        }
    } catch (const std::exception&) {
        texture = nullptr;
    }
    thumbnails_.emplace(file, texture);
    return texture;
}

// ------------------------------------------------------------------------------------------
// Edits
// ------------------------------------------------------------------------------------------
bool ClientWorkspace::addTerrainLayer(const tr::TextureLayer& layer) {
    if (!ctx_.map || !ctx_.map->terrainArchive) return false;
    // Samples hold a layer in one byte; the editor's terrain shader takes 127 (shipped maps have at most 51).
    if (ctx_.map->textureLayers.size() >= 127) {
        ctx_.setStatus("The map has 127 texture layers, the most the editor draws.", true);
        return false;
    }
    beginEdit();
    ctx_.map->textureLayers.push_back(layer);
    layerIds_.push_back(nextLayerId_++);
    selectedLayer_ = int(ctx_.map->textureLayers.size()) - 1;
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::copyTerrainLayer(const std::string& fromMap, size_t layer) {
    const TerrainPalette& palette = terrainPalette();
    for (const TerrainMapLayers& m : palette.maps) {
        if (lower(m.map) != lower(fromMap) || layer >= m.layers.size()) continue;
        std::vector<tr::TribbleSetBlock> sets = tribbleBlocks_;
        std::vector<std::string> notes;
        const tr::TextureLayer copy = copyLayerClutter(m.layers[layer], m.tribbleSets, m.map, sets, notes);
        if (!addTerrainLayer(copy)) return false;    // the undo step taken here holds the sets before the copy
        tribbleBlocks_ = std::move(sets);
        terrainLayersChanged();
        layerNotes_ = notes;
        layerNotes_.insert(layerNotes_.begin(), "Added \"" + copy.name + "\" from " + m.map + ".");
        return true;
    }
    ctx_.setStatus("No layer " + std::to_string(layer) + " on " + fromMap + ".", true);
    return false;
}

bool ClientWorkspace::moveTerrainLayer(size_t index, int direction) {
    if (!ctx_.map) return false;
    const size_t count = ctx_.map->textureLayers.size();
    const size_t other = direction > 0 ? index + 1 : index - 1;
    if (index >= count || other >= count) return false;
    beginEdit();
    std::vector<uint8_t> map(count + 1);
    for (size_t k = 0; k <= count; ++k) map[k] = uint8_t(k);
    map[index + 1] = uint8_t(other + 1);
    map[other + 1] = uint8_t(index + 1);
    tr::remapTerrainLayers(ctx_.map->terrain, map);
    std::swap(ctx_.map->textureLayers[index], ctx_.map->textureLayers[other]);
    std::swap(layerIds_[index], layerIds_[other]);
    selectedLayer_ = int(other);
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::deleteTerrainLayer(size_t index) {
    if (!ctx_.map || index >= ctx_.map->textureLayers.size()) return false;
    if (layerUseDirty_ || layerUse_.size() != ctx_.map->textureLayers.size()) {
        layerUse_.assign(ctx_.map->textureLayers.size(), 0);
        for (const tr::TerrainSample& s : ctx_.map->terrain.allSamples())
            for (int slot = 0; slot < 4; ++slot) {
                const tr::TextureLayerInfo& b = tr::sampleLayer(s, slot);
                if (b.opacity > 0 && b.channelId >= 1 && b.channelId <= layerUse_.size()) ++layerUse_[b.channelId - 1];
            }
        layerUseDirty_ = false;
    }
    if (layerUse_[index] > 0) {
        ctx_.setStatus("\"" + ctx_.map->textureLayers[index].name + "\" is painted on " + std::to_string(layerUse_[index]) +
                           " terrain samples: only a layer nothing paints can be deleted.",
                       true);
        return false;
    }
    beginEdit();
    const size_t count = ctx_.map->textureLayers.size();
    std::vector<uint8_t> map(count + 1);
    for (size_t k = 0; k <= count; ++k) map[k] = k == index + 1 ? 0 : k > index + 1 ? uint8_t(k - 1) : uint8_t(k);
    tr::remapTerrainLayers(ctx_.map->terrain, map);
    ctx_.map->textureLayers.erase(ctx_.map->textureLayers.begin() + std::ptrdiff_t(index));
    layerIds_.erase(layerIds_.begin() + std::ptrdiff_t(index));
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::setTerrainLayer(size_t index, const tr::TextureLayer& layer, bool undoStep) {
    if (!ctx_.map || index >= ctx_.map->textureLayers.size()) return false;
    if (layersEqual({ctx_.map->textureLayers[index]}, {layer})) return true;
    const bool onlyScale = [&] {
        tr::TextureLayer a = ctx_.map->textureLayers[index];
        a.scale = layer.scale;
        return layersEqual({a}, {layer});
    }();
    if (undoStep) beginEdit();
    ctx_.map->textureLayers[index] = layer;
    if (onlyScale && ctx_.scene) ctx_.scene->refreshTerrainScales();   // no texture to read again (a drag changes it every frame)
    else terrainLayersChanged();
    return true;
}

bool ClientWorkspace::writeTerrainTexture(const std::string& file, const tr::RgbaImage& image, uint32_t size, bool replace) {
    if (!ctx_.assets || ctx_.gameRoot.empty()) return false;
    if (!validTextureFile(file)) {
        ctx_.setStatus("A texture file name is letters, digits, _ and -, ending .dds.", true);
        return false;
    }
    tr::Bytes data;
    const bool exists = ctx_.assets->exists(file);
    try {
        if (replace) {
            if (!exists) throw std::runtime_error(file + " is not a game texture");
            const tr::DdsHeader header = tr::readDdsHeader(ctx_.assets->read(file));
            const tr::RgbaImage sized = resizeImage(image, header.width, header.height);
            data = tr::encodeDds(sized, tr::ddsEncodingLike(header), header.mipCount > 1);
        } else {
            if (exists) throw std::runtime_error(file + " is already a game texture: choose another name, or replace it");
            data = encodeTerrainTexture(image, size);
        }
        const std::string done = addToPatchArchive(ctx_.gameRoot, {ImportedFile{file, data, "terrain texture"}}, ctx_.assets.get());
        // The archive may not be mounted yet (the first patch, named in tabula_rasa.cfg only now): the editor reads it from memory
        // until the game folder is opened again.
        ctx_.assets->setOverride(file, data);
        allTextures_.clear();
        const auto it = thumbnails_.find(lower(file));
        if (it != thumbnails_.end()) {
            if (it->second) gpu::ReleaseTexture(ctx_.device, it->second);
            thumbnails_.erase(it);
        }
        if (ctx_.scene) ctx_.scene->refreshTerrainLayers();
        ctx_.setStatus((replace ? "Replaced " : "Added ") + file + " (" + std::to_string(data.size() / 1024) + " KB): " + done +
                           (replace ? ". Every map using it shows the new image." : ". Save the map to keep the layer that uses it."),
                       false);
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("Writing the texture failed: ") + e.what(), true);
        return false;
    }
    return true;
}

// ------------------------------------------------------------------------------------------
// Panel
// ------------------------------------------------------------------------------------------
void ClientWorkspace::openImageDialog() {
    static const SDL_DialogFileFilter filters[] = {{"Images", "png;jpg;jpeg;tga;bmp"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(
        [](void* userdata, const char* const* files, int) {
            if (!files || !files[0]) return;
            auto* self = static_cast<ClientWorkspace*>(userdata);
            std::lock_guard<std::mutex> lock(self->imageDialogMutex_);
            self->imageDialogPath_ = files[0];
        },
        this, ctx_.window, filters, 2, nullptr, false);
}

void ClientWorkspace::drawTerrainLayersPanel() {
    thumbnailBudget_ = 6;
    {
        std::lock_guard<std::mutex> lock(imageDialogMutex_);
        if (!imageDialogPath_.empty()) {
            try {
                newImage_ = loadImageFile(imageDialogPath_);
                newImagePath_ = imageDialogPath_;
                if (newImageThumb_) gpu::ReleaseTexture(ctx_.device, newImageThumb_);
                const tr::RgbaImage small = resizeImage(newImage_, 128, 128);
                newImageThumb_ = uploadRgbaTexture(ctx_.device, small.pixels.data(), 128, 128);
                copyInto(newTextureName_, sizeof newTextureName_, imageUse_ == ImageUse::Replace ? replaceFile_ : textureFileFor(newImagePath_));
                newTextureSize_ = newImage_.width >= 1024 && newImage_.height >= 1024 ? 1024 : 512;
                newImageOpen_ = true;
            } catch (const std::exception& e) {
                ctx_.setStatus(std::string("Reading the image failed: ") + e.what(), true);
            }
            imageDialogPath_.clear();
        }
    }
    // The pickers are windows of their own, drawn whether or not the panel's tab is in front.
    drawTexturePicker();
    drawLayerPicker();
    drawNewTexturePopup();
    if (!ImGui::Begin("Terrain layers###Client.TerrainLayers")) { ImGui::End(); return; }
    if (!ctx_.map) { ImGui::TextDisabled("Select a map."); ImGui::End(); return; }
    if (!ctx_.map->terrainArchive) { ImGui::TextDisabled("This map has no terrain."); ImGui::End(); return; }
    std::vector<tr::TextureLayer>& layers = ctx_.map->textureLayers;
    if (layerUseDirty_ || layerUse_.size() != layers.size()) {
        layerUse_.assign(layers.size(), 0);
        for (const tr::TerrainSample& s : ctx_.map->terrain.allSamples())
            for (int slot = 0; slot < 4; ++slot) {
                const tr::TextureLayerInfo& b = tr::sampleLayer(s, slot);
                if (b.opacity > 0 && b.channelId >= 1 && b.channelId <= layerUse_.size()) ++layerUse_[b.channelId - 1];
            }
        layerUseDirty_ = false;
    }
    if (selectedLayer_ >= int(layers.size())) selectedLayer_ = -1;

    ImGui::TextDisabled("%zu layers, %zu clutter sets (%s). Higher layers cover lower ones where both are painted.", layers.size(),
                        tribbleBlocks_.size(), fs::path(ctx_.map->terrainArchive->path()).filename().string().c_str());
    drawPaintSection();
    drawClutterSetsSection();
    if (ImGui::Button("Add layer...")) ImGui::OpenPopup("AddLayer");
    if (ImGui::BeginPopup("AddLayer")) {
        if (ImGui::MenuItem("Copy a layer from another map...")) layerPickOpen_ = true, layerPickClutterOnly_ = false;
        if (ImGui::MenuItem("With a game texture...")) texturePick_ = TexturePick::NewLayer, texturePickChoice_.clear();
        if (ImGui::MenuItem("From a new image...")) imageUse_ = ImageUse::NewLayer, openImageDialog();
        ImGui::EndPopup();
    }
    const bool selected = selectedLayer_ >= 0;
    ImGui::SameLine();
    ImGui::BeginDisabled(!selected);
    if (ImGui::Button("Duplicate") && selected) {
        tr::TextureLayer copy = layers[size_t(selectedLayer_)];
        copy.name += " copy";
        addTerrainLayer(copy);
    }
    ImGui::SameLine();
    if (ImGui::ArrowButton("##layerup", ImGuiDir_Up) && selected) moveTerrainLayer(size_t(selectedLayer_), -1);
    ImGui::SetItemTooltip("Earlier in the list: drawn under the layers after it. The terrain samples are renumbered.");
    ImGui::SameLine();
    if (ImGui::ArrowButton("##layerdown", ImGuiDir_Down) && selected) moveTerrainLayer(size_t(selectedLayer_), +1);
    ImGui::SetItemTooltip("Later in the list: drawn over the layers before it. The terrain samples are renumbered.");
    ImGui::SameLine();
    if (ImGui::Button("Delete") && selected) deleteTerrainLayer(size_t(selectedLayer_));
    ImGui::SetItemTooltip("Only a layer no terrain sample paints.");
    ImGui::EndDisabled();
    for (const std::string& note : layerNotes_) ImGui::TextWrapped("%s", note.c_str());

    const float listHeight = selected ? std::max(120.0f, ImGui::GetContentRegionAvail().y * 0.45f) : 0.0f;
    if (ImGui::BeginTable("TerrainLayerTable", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                          ImVec2(0, listHeight))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 28);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, kThumb * 0.6f);
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Texture");
        ImGui::TableSetupColumn("Scale (m)", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Painted", ImGuiTableColumnFlags_WidthFixed, 80);
        ImGui::TableHeadersRow();
        for (size_t k = 0; k < layers.size(); ++k) {
            const tr::TextureLayer& layer = layers[k];
            ImGui::PushID(int(k));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(std::to_string(k + 1).c_str(), selectedLayer_ == int(k), ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, kThumb * 0.6f)))
                selectedLayer_ = int(k);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) setBrushToLayer(k);
            ImGui::SetItemTooltip("Double-click: the brush paints this layer alone.");
            ImGui::TableNextColumn();
            if (gpu::Texture* t = thumbnail(layer.textureName)) ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)t), ImVec2(kThumb * 0.6f, kThumb * 0.6f));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(layer.name.c_str());
            ImGui::TableNextColumn();
            const std::string file = terrainTextureFile(layer.textureName);
            if (!ctx_.assets->exists(file)) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s (missing)", file.c_str());
            else ImGui::TextUnformatted(file.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%g", layer.scale);
            ImGui::TableNextColumn();
            if (layerUse_[k] == 0) ImGui::TextDisabled("none");
            else ImGui::Text("%llu", static_cast<unsigned long long>(layerUse_[k]));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (selected) drawTerrainLayerEditor(size_t(selectedLayer_));
    ImGui::End();
}

void ClientWorkspace::drawTerrainLayerEditor(size_t index) {
    tr::TextureLayer layer = ctx_.map->textureLayers[index];
    ImGui::SeparatorText(("Layer " + std::to_string(index + 1)).c_str());
    if (ImGui::BeginChild("LayerEditor")) {
        char name[128];
        copyInto(name, sizeof name, layer.name);
        if (ImGui::InputText("Name", name, sizeof name, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            layer.name = name;
            setTerrainLayer(index, layer);
        }
        // Texture.
        if (gpu::Texture* t = thumbnail(layer.textureName)) {
            ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)t), ImVec2(kThumb * 2, kThumb * 2));
            ImGui::SameLine();
        }
        ImGui::BeginGroup();
        const std::string file = terrainTextureFile(layer.textureName);
        ImGui::Text("Texture: %s", file.c_str());
        if (!ctx_.assets->exists(file)) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "Not in the game's archives: the game draws nothing for it.");
        if (ImGui::Button("Choose...")) texturePick_ = TexturePick::LayerTexture, texturePickChoice_ = file;
        ImGui::SetItemTooltip("Any texture the game's terrains use, or any .dds in the game.");
        ImGui::SameLine();
        if (ImGui::Button("New image...")) imageUse_ = ImageUse::SelectedLayer, openImageDialog();
        ImGui::SetItemTooltip("A new texture from an image file, into RasaEdit's patch archive; this layer uses it.");
        ImGui::SameLine();
        if (ImGui::Button("Replace image...") && ctx_.assets->exists(file)) imageUse_ = ImageUse::Replace, replaceFile_ = file, openImageDialog();
        ImGui::SetItemTooltip("Replace %s itself with an image: every map using it changes.", file.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Open in Assets")) ctx_.showAssetRequest = file;
        if (const TerrainPaletteTexture* t = terrainPalette().find(file)) {
            std::string maps;
            for (const TerrainTextureUse& use : t->uses) {
                const std::string& m = terrainPalette().maps[use.map].map;
                if (maps.find(m) == std::string::npos) maps += (maps.empty() ? "" : ", ") + m;
            }
            ImGui::TextDisabled("Used on: %s", maps.c_str());
        }
        ImGui::EndGroup();

        float scale = layer.scale;
        if (ImGui::DragFloat("Scale (m)", &scale, 0.1f, 0.25f, 500.0f, "%.2f")) {
            noteEdit();                                  // one undo step per drag
            layer.scale = std::clamp(scale, 0.25f, 500.0f);
            setTerrainLayer(index, layer, false);
        }
        ImGui::SetItemTooltip("Metres the texture covers before it repeats (shipped layers 4 - 50).");

        // Normal / extra maps (texlayers.tab version 4).
        if (ImGui::TreeNode("Normal and extra maps")) {
            ImGui::TextWrapped("Version 4 layer lists name these; the game draws them only in its high-quality terrain debug view (/dl_hqt), "
                               "and 3 shipped layers have a real normal map.");
            for (int which = 0; which < 2; ++which) {
                ImGui::PushID(which);
                std::string& value = which == 0 ? layer.normalMap : layer.extraMap;
                ImGui::Text("%s: %s", which == 0 ? "Normal map" : "Extra map", value.empty() ? "(none)" : terrainTextureFile(value).c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton("Choose...")) texturePick_ = which == 0 ? TexturePick::NormalMap : TexturePick::ExtraMap, texturePickChoice_.clear();
                if (!value.empty()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Clear")) {
                        value.clear();
                        setTerrainLayer(index, layer);
                    }
                }
                ImGui::PopID();
            }
            ImGui::TreePop();
        }

        // Clutter sets.
        ImGui::SeparatorText("Clutter");
        for (size_t s = 0; s < layer.tribbleSets.size(); ++s) {
            ImGui::PushID(int(s));
            const std::string& setName = layer.tribbleSets[s];
            const auto it = std::find_if(tribbleBlocks_.begin(), tribbleBlocks_.end(), [&](const tr::TribbleSetBlock& b) { return b.name == setName; });
            if (it == tribbleBlocks_.end()) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s (not in this map's clutter sets)", setName.c_str());
            else {
                const auto parsed = std::find_if(ctx_.map->tribbleSets.begin(), ctx_.map->tribbleSets.end(), [&](const tr::TribbleSet& t) { return t.name == setName; });
                std::string models;
                if (parsed != ctx_.map->tribbleSets.end())
                    for (const tr::TribbleLayer& m : parsed->tribbleVec) models += (models.empty() ? "" : ", ") + m.geoName;
                ImGui::BulletText("%s", setName.c_str());
                if (!models.empty()) ImGui::SetItemTooltip("%s", models.c_str());
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) {
                layer.tribbleSets.erase(layer.tribbleSets.begin() + std::ptrdiff_t(s));
                setTerrainLayer(index, layer);
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
        if (ImGui::BeginCombo("##addset", "Add one of this map's clutter sets")) {
            for (const tr::TribbleSetBlock& b : tribbleBlocks_) {
                if (std::find(layer.tribbleSets.begin(), layer.tribbleSets.end(), b.name) != layer.tribbleSets.end()) continue;
                if (ImGui::Selectable(b.name.c_str())) {
                    layer.tribbleSets.push_back(b.name);
                    setTerrainLayer(index, layer);
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::Button("Copy clutter from another map's layer...")) layerPickOpen_ = true, layerPickClutterOnly_ = true;
    }
    ImGui::EndChild();
}

void ClientWorkspace::drawTexturePicker() {
    if (texturePick_ == TexturePick::None) return;
    if (!ctx_.map || !ctx_.assets) {
        texturePick_ = TexturePick::None;
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(720, 520), ImGuiCond_FirstUseEver);
    bool open = true;
    if (!ImGui::Begin("Choose a texture###Client.TexturePicker", &open)) {
        ImGui::End();
        if (!open) texturePick_ = TexturePick::None;
        return;
    }
    const TerrainPalette& palette = terrainPalette();
    if (ImGui::RadioButton("Terrain textures", !texturePickAll_)) texturePickAll_ = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Every texture in the game", texturePickAll_)) texturePickAll_ = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220);
    ImGui::InputTextWithHint("##filter", "Filter by name or map", pickFilter_, sizeof pickFilter_);
    const std::string filter = pickFilter_;
    ImGui::BeginChild("TextureList", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 2.2f), ImGuiChildFlags_Borders);
    if (!texturePickAll_) {
        // Grid of the textures the game's terrains use, with the maps using each.
        const float cell = kThumb + 8;
        const int perRow = std::max(1, int(ImGui::GetContentRegionAvail().x / cell));
        int column = 0;
        for (const TerrainPaletteTexture& t : palette.textures) {
            std::string maps;
            for (const TerrainTextureUse& use : t.uses) {
                const std::string& m = palette.maps[use.map].map;
                if (maps.find(m) == std::string::npos) maps += (maps.empty() ? "" : ", ") + m;
            }
            if (!contains(t.file, filter) && !contains(maps, filter)) continue;
            if (t.uses.empty() && texturePick_ != TexturePick::NormalMap && texturePick_ != TexturePick::ExtraMap) continue;
            ImGui::PushID(t.file.c_str());
            if (column > 0) ImGui::SameLine();
            const bool chosen = lower(texturePickChoice_) == lower(t.file);
            ImGui::BeginGroup();
            gpu::Texture* thumb = thumbnail(t.file);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            if (thumb) ImGui::ImageButton("##t", ImTextureRef((ImTextureID)(intptr_t)thumb), ImVec2(kThumb, kThumb));
            else ImGui::Button("##t", ImVec2(kThumb + 2 * ImGui::GetStyle().FramePadding.x, kThumb + 2 * ImGui::GetStyle().FramePadding.y));
            if (ImGui::IsItemClicked()) texturePickChoice_ = t.file;
            if (chosen) ImGui::GetWindowDrawList()->AddRect(at, ImVec2(at.x + kThumb + 6, at.y + kThumb + 6), IM_COL32(255, 220, 0, 255), 0, 0, 2.5f);
            ImGui::SetItemTooltip("%s\n%zu layer(s) on: %s", t.file.c_str(), t.uses.size(), maps.c_str());
            ImGui::EndGroup();
            ImGui::PopID();
            column = (column + 1) % perRow;
        }
    } else {
        if (allTextures_.empty()) allTextures_ = ctx_.assets->namesWithExtension(".dds");
        size_t shown = 0;
        for (const std::string& n : allTextures_) {
            if (!contains(n, filter)) continue;
            if (++shown > 300) {
                ImGui::TextDisabled("... more: narrow the filter.");
                break;
            }
            if (ImGui::Selectable(n.c_str(), lower(texturePickChoice_) == lower(n))) texturePickChoice_ = n;
            if (ImGui::IsItemHovered())
                if (gpu::Texture* t = thumbnail(n)) {
                    ImGui::BeginTooltip();
                    ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)t), ImVec2(128, 128));
                    ImGui::EndTooltip();
                }
        }
    }
    ImGui::EndChild();
    ImGui::Text("Chosen: %s", texturePickChoice_.empty() ? "(none)" : texturePickChoice_.c_str());
    ImGui::BeginDisabled(texturePickChoice_.empty());
    const char* label = texturePick_ == TexturePick::NewLayer ? "Add a layer with it" : "Use it";
    if (ImGui::Button(label) && !texturePickChoice_.empty()) {
        const std::string path = terrainTexturePath(texturePickChoice_);
        if (texturePick_ == TexturePick::NewLayer) {
            tr::TextureLayer layer;
            layer.name = fs::path(texturePickChoice_).stem().string();
            layer.textureName = path;
            layer.scale = 6.0f;
            // The scale most layers using this texture have.
            if (const TerrainPaletteTexture* t = palette.find(texturePickChoice_); t && !t->uses.empty())
                layer.scale = palette.maps[t->uses.front().map].layers[t->uses.front().layer].scale;
            addTerrainLayer(layer);
        } else if (selectedLayer_ >= 0 && size_t(selectedLayer_) < ctx_.map->textureLayers.size()) {
            tr::TextureLayer layer = ctx_.map->textureLayers[size_t(selectedLayer_)];
            (texturePick_ == TexturePick::LayerTexture ? layer.textureName : texturePick_ == TexturePick::NormalMap ? layer.normalMap : layer.extraMap) = path;
            setTerrainLayer(size_t(selectedLayer_), layer);
        }
        open = false;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) open = false;
    if (!palette.errors.empty()) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "%zu map(s) could not be read.", palette.errors.size());
    ImGui::End();
    if (!open) texturePick_ = TexturePick::None;
}

void ClientWorkspace::drawLayerPicker() {
    if (!layerPickOpen_) return;
    if (!ctx_.map) {
        layerPickOpen_ = false;
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(720, 480), ImGuiCond_FirstUseEver);
    bool open = true;
    if (!ImGui::Begin(layerPickClutterOnly_ ? "Copy clutter from a layer###Client.LayerPicker" : "Copy a layer from another map###Client.LayerPicker", &open)) {
        ImGui::End();
        layerPickOpen_ = open;
        return;
    }
    const TerrainPalette& palette = terrainPalette();
    if (layerPickMap_ < 0 || size_t(layerPickMap_) >= palette.maps.size()) layerPickMap_ = palette.maps.empty() ? -1 : 0, layerPickLayer_ = -1;
    if (layerPickMap_ >= 0) {
        const auto label = [&](size_t m) {
            const std::string display = ctx_.mapDisplayName(palette.maps[m].map);
            return palette.maps[m].map + (display.empty() ? "" : " (" + display + ")");
        };
        if (ImGui::BeginCombo("Map", label(size_t(layerPickMap_)).c_str(), ImGuiComboFlags_HeightLarge)) {
            for (size_t m = 0; m < palette.maps.size(); ++m)
                if (ImGui::Selectable(label(m).c_str(), int(m) == layerPickMap_)) layerPickMap_ = int(m), layerPickLayer_ = -1;
            ImGui::EndCombo();
        }
        const TerrainMapLayers& map = palette.maps[size_t(layerPickMap_)];
        ImGui::BeginChild("Layers", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 1.5f), ImGuiChildFlags_Borders);
        for (size_t k = 0; k < map.layers.size(); ++k) {
            const tr::TextureLayer& l = map.layers[k];
            if (layerPickClutterOnly_ && l.tribbleSets.empty()) continue;
            ImGui::PushID(int(k));
            if (ImGui::Selectable("##row", layerPickLayer_ == int(k), 0, ImVec2(0, kThumb * 0.75f))) layerPickLayer_ = int(k);
            ImGui::SameLine();
            if (gpu::Texture* t = thumbnail(l.textureName)) ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)t), ImVec2(kThumb * 0.75f, kThumb * 0.75f));
            else ImGui::Dummy(ImVec2(kThumb * 0.75f, kThumb * 0.75f));
            ImGui::SameLine();
            std::string sets;
            for (const std::string& s : l.tribbleSets) sets += (sets.empty() ? "" : ", ") + s;
            ImGui::Text("%zu. %s - %s, %g m%s%s", k + 1, l.name.c_str(), terrainTextureFile(l.textureName).c_str(), l.scale, sets.empty() ? "" : ", clutter: ",
                        sets.c_str());
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::BeginDisabled(layerPickLayer_ < 0);
        if (ImGui::Button(layerPickClutterOnly_ ? "Copy its clutter sets to the selected layer" : "Add this layer") && layerPickLayer_ >= 0) {
            if (!layerPickClutterOnly_) copyTerrainLayer(map.map, size_t(layerPickLayer_));
            else if (selectedLayer_ >= 0) {
                std::vector<tr::TribbleSetBlock> sets = tribbleBlocks_;
                std::vector<std::string> notes;
                const tr::TextureLayer copy = copyLayerClutter(map.layers[size_t(layerPickLayer_)], map.tribbleSets, map.map, sets, notes);
                tr::TextureLayer layer = ctx_.map->textureLayers[size_t(selectedLayer_)];
                for (const std::string& s : copy.tribbleSets)
                    if (std::find(layer.tribbleSets.begin(), layer.tribbleSets.end(), s) == layer.tribbleSets.end()) layer.tribbleSets.push_back(s);
                beginEdit();
                tribbleBlocks_ = std::move(sets);
                ctx_.map->textureLayers[size_t(selectedLayer_)] = layer;
                terrainLayersChanged();
                layerNotes_ = notes;
            }
            open = false;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (ImGui::Button("Cancel")) open = false;
    ImGui::End();
    layerPickOpen_ = open;
}

void ClientWorkspace::drawNewTexturePopup() {
    if (!newImageOpen_) return;
    if (!ctx_.map || !ctx_.assets) {
        newImageOpen_ = false;
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
    bool open = true;
    const char* title = imageUse_ == ImageUse::Replace ? "Replace a terrain texture###Client.NewTexture" : "New terrain texture###Client.NewTexture";
    if (!ImGui::Begin(title, &open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        newImageOpen_ = open;
        return;
    }
    if (newImageThumb_) ImGui::Image(ImTextureRef((ImTextureID)(intptr_t)newImageThumb_), ImVec2(128, 128));
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::TextWrapped("%s", reinterpret_cast<const char*>(fs::u8path(newImagePath_).filename().u8string().c_str()));
    ImGui::Text("%u x %u", newImage_.width, newImage_.height);
    if (newImage_.width != newImage_.height) ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "Not square: it is stretched to a square.");
    ImGui::EndGroup();
    std::string file = newTextureName_;
    bool ok = validTextureFile(file);
    if (imageUse_ == ImageUse::Replace) {
        ImGui::TextWrapped("Replaces %s in RasaEdit's patch archive, in its own format and size. Every map using it changes, in game and here.", replaceFile_.c_str());
        file = replaceFile_;
        ok = true;
    } else {
        ImGui::InputText("File name", newTextureName_, sizeof newTextureName_);
        file = newTextureName_;
        ok = validTextureFile(file);
        if (!ok) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "Letters, digits, _ and -, ending .dds.");
        else if (ctx_.assets->exists(file)) {
            ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "The game already has %s: choose another name.", file.c_str());
            ok = false;
        }
        ImGui::RadioButton("512 x 512", &newTextureSize_, 512);
        ImGui::SameLine();
        ImGui::RadioButton("1024 x 1024", &newTextureSize_, 1024);
        ImGui::TextDisabled("DXT1 with mip levels, as the shipped terrain textures (most are 512, some 1024). Seamless (tiling) images look best.");
        ImGui::TextDisabled("Written into RasaEdit's patch archive at once (a file outside the map, not undone).");
    }
    ImGui::BeginDisabled(!ok);
    const char* action = imageUse_ == ImageUse::Replace ? "Replace" : imageUse_ == ImageUse::NewLayer ? "Add a layer with it" : "Use it for the selected layer";
    if (ImGui::Button(action) && ok) {
        if (writeTerrainTexture(file, newImage_, uint32_t(newTextureSize_), imageUse_ == ImageUse::Replace)) {
            if (imageUse_ == ImageUse::NewLayer) {
                tr::TextureLayer layer;
                layer.name = fs::path(file).stem().string();
                layer.textureName = terrainTexturePath(file);
                layer.scale = 6.0f;
                addTerrainLayer(layer);
            } else if (imageUse_ == ImageUse::SelectedLayer && selectedLayer_ >= 0 && size_t(selectedLayer_) < ctx_.map->textureLayers.size()) {
                tr::TextureLayer layer = ctx_.map->textureLayers[size_t(selectedLayer_)];
                layer.textureName = terrainTexturePath(file);
                setTerrainLayer(size_t(selectedLayer_), layer);
            }
            open = false;
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) open = false;
    ImGui::End();
    newImageOpen_ = open;
}

// ------------------------------------------------------------------------------------------
// Painting
// ------------------------------------------------------------------------------------------
void ClientWorkspace::notePatchBeforePaint(size_t patch) {
    const size_t count = ctx_.map->terrain.patches.size();
    if (paint_.size() < count) paint_.resize(count);
    if (originalPatches_.size() < count) originalPatches_.resize(count);
    if (!paint_[patch] && !originalPatches_[patch])
        originalPatches_[patch] = std::make_shared<const PaintedPatch>(PaintedPatch{ctx_.map->terrain.patches[patch], layerIds_});
    strokePatches_.insert(patch);
}

void ClientWorkspace::notePatchPainted(size_t patch) {
    tr::Terrain::Patch& p = ctx_.map->terrain.patches[patch];
    compactTerrainPatchPalette(p);
    paint_[patch] = std::make_shared<const PaintedPatch>(PaintedPatch{p, layerIds_});
}

void ClientWorkspace::refreshPatches(const std::set<size_t>& patches) {
    if (!ctx_.scene || !ctx_.map) return;
    const tr::Terrain& t = ctx_.map->terrain;
    const uint32_t sx = t.header.samplesPerPatchX, sz = t.header.samplesPerPatchZ;
    for (size_t n : patches) {
        const uint32_t px = uint32_t(n % t.header.patchesX), pz = uint32_t(n / t.header.patchesX);
        ctx_.scene->refreshTerrainSamples(pz * sz, px * sx, pz * sz + sz - 1, px * sx + sx - 1, true);
    }
}

void ClientWorkspace::syncBrushLayers() {
    // The brush's layer numbers follow their layers through moves, deletes and undo (by the stable layer ids); a deleted layer's
    // slot empties.
    if (!ctx_.map || brushLayerIds_ == layerIds_) return;
    for (int k = 0; k < 4; ++k) {
        BrushLayer& b = brushSlot(paintBrush, k);
        if (b.channelId < 1 || size_t(b.channelId) > brushLayerIds_.size()) {
            b.channelId = 0;
            continue;
        }
        const auto at = std::find(layerIds_.begin(), layerIds_.end(), brushLayerIds_[size_t(b.channelId - 1)]);
        b.channelId = at == layerIds_.end() ? 0 : int(at - layerIds_.begin()) + 1;
    }
    brushLayerIds_ = layerIds_;
}

void ClientWorkspace::setBrushToLayer(size_t index) {
    if (!ctx_.map || index >= ctx_.map->textureLayers.size()) return;
    syncBrushLayers();
    paintBrush.slot0 = BrushLayer{int(index) + 1, 255};
    paintBrush.slot1 = paintBrush.slot2 = paintBrush.slot3 = BrushLayer{};
}

bool ClientWorkspace::pickBrushSample(const tr::Vec3& point) {
    if (!ctx_.map || !ctx_.map->terrainArchive) return false;
    const tr::Terrain& t = ctx_.map->terrain;
    const float spacing = t.header.spacing > 0 ? t.header.spacing : 1.0f;
    const long column = std::lround((point.x - t.header.bounds.min.x) / spacing), row = std::lround((point.z - t.header.bounds.min.z) / spacing);
    if (column < 0 || row < 0 || uint32_t(column) >= t.boundedColumns() || uint32_t(row) >= t.boundedRows() ||
        !t.hasData(uint32_t(row), uint32_t(column))) {
        ctx_.setStatus("No terrain sample there to pick.", true);
        return false;
    }
    syncBrushLayers();
    const tr::TerrainSample s = t.sampleAt(uint32_t(row), uint32_t(column));
    const size_t count = ctx_.map->textureLayers.size();
    for (int k = 0; k < 4; ++k) {
        const tr::TextureLayerInfo& b = tr::sampleLayer(s, k);
        brushSlot(paintBrush, k) = b.channelId >= 1 && b.channelId <= count && b.opacity > 0 ? BrushLayer{b.channelId, b.opacity} : BrushLayer{};
    }
    ctx_.setStatus("The brush took the sample at row " + std::to_string(row) + ", column " + std::to_string(column) + ".", false);
    return true;
}

bool ClientWorkspace::paintDab(const tr::Vec3& point) {
    if (!ctx_.map || !ctx_.map->terrainArchive || paintTool == 0) return false;
    if (pickPress_) return true;                     // the press that picked: the rest of its drag paints nothing
    if (paintTool == 3) {
        pickPress_ = true;
        if (!pickBrushSample(point)) return false;
        paintTool = 1;
        return true;
    }
    if (!strokeOpen_) {
        syncBrushLayers();
        if (brushRelativeOpacities(paintBrush).empty()) {
            ctx_.setStatus("Give the brush a layer first (its sample in the Paint section, or double-click a layer).", true);
            return false;
        }
        beginEdit();                                 // one undo step for the whole stroke
        strokeOpen_ = true;
        strokePatches_.clear();
        strokeDabs_.clear();
        strokeRect_ = TerrainSampleRect{};
        paintBrush.erase = paintTool == 2;
    } else if (!strokeDabs_.empty()) {
        // Dabs a quarter of the radius apart: overlapping dabs build up, as an airbrush's do.
        const tr::Vec3& last = strokeDabs_.back();
        const float dx = point.x - last.x, dz = point.z - last.z, step = std::max(paintBrush.radius * 0.25f, 0.1f);
        if (dx * dx + dz * dz < step * step) return true;
    }
    strokeDabs_.push_back(point);
    const TerrainSampleRect rect = paintTerrainDab(ctx_.map->terrain, paintBrush, point.x, point.z, [&](size_t n) { notePatchBeforePaint(n); });
    if (rect.empty()) return true;
    if (ctx_.scene) ctx_.scene->refreshTerrainSamples(rect.row0, rect.col0, rect.row1, rect.col1, false);
    if (strokeRect_.empty()) strokeRect_ = rect;
    strokeRect_.row0 = std::min(strokeRect_.row0, rect.row0), strokeRect_.col0 = std::min(strokeRect_.col0, rect.col0);
    strokeRect_.row1 = std::max(strokeRect_.row1, rect.row1), strokeRect_.col1 = std::max(strokeRect_.col1, rect.col1);
    return true;
}

void ClientWorkspace::paintEndStroke() {
    pickPress_ = false;
    if (!strokeOpen_) return;
    strokeOpen_ = false;
    strokeDabs_.clear();
    if (strokePatches_.empty()) {                    // nothing changed: no undo step
        if (!undoStack_.empty()) undoStack_.pop_back();
        return;
    }
    for (size_t n : strokePatches_) notePatchPainted(n);
    strokePatches_.clear();
    layerUseDirty_ = true;
    if (ctx_.scene && !strokeRect_.empty())
        ctx_.scene->refreshTerrainSamples(strokeRect_.row0, strokeRect_.col0, strokeRect_.row1, strokeRect_.col1, true);   // clutter too
}

bool ClientWorkspace::fillTerrainLayer(size_t index) {
    if (!ctx_.map || index >= ctx_.map->textureLayers.size()) return false;
    return fillTerrainSample(std::vector<LayerRelativeOpacity>{LayerRelativeOpacity{int(index) + 1, 1.0f}});
}

bool ClientWorkspace::fillTerrainBrush() {
    syncBrushLayers();
    const std::vector<LayerRelativeOpacity> target = brushRelativeOpacities(paintBrush);
    if (target.empty()) return false;
    return fillTerrainSample(target);
}

bool ClientWorkspace::fillTerrainSample(const std::vector<LayerRelativeOpacity>& target) {
    if (!ctx_.map || !ctx_.map->terrainArchive || target.empty()) return false;
    if (strokeOpen_) paintEndStroke();
    tr::Terrain& t = ctx_.map->terrain;
    beginEdit();
    strokePatches_.clear();
    const uint32_t rows = t.boundedRows(), columns = t.boundedColumns();
    const uint32_t sx = t.header.samplesPerPatchX, sz = t.header.samplesPerPatchZ;
    for (uint32_t row = 0; row < rows; ++row)
        for (uint32_t column = 0; column < columns; ++column) {
            if (!t.hasData(row, column)) continue;
            const tr::TerrainSample before = t.sampleAt(row, column);
            const tr::TerrainSample after = paintTerrainSample(before, target, 1.0f, false);
            if (std::memcmp(&before, &after, sizeof before) == 0) continue;
            const size_t n = size_t(row / sz) * t.header.patchesX + column / sx;
            if (!strokePatches_.count(n)) notePatchBeforePaint(n);
            t.setSample(row, column, after);
        }
    if (strokePatches_.empty()) {
        undoStack_.pop_back();
        ctx_.setStatus("Every sample is that sample already.", false);
        return true;
    }
    std::set<size_t> filled;
    filled.swap(strokePatches_);
    for (size_t n : filled) notePatchPainted(n);
    layerUseDirty_ = true;
    refreshPatches(filled);
    return true;
}

void ClientWorkspace::drawPaintSection() {
    if (const char* hook = std::getenv("RASAEDIT_CLUTTERSET"); hook && *hook) ImGui::SetNextItemOpen(false, ImGuiCond_Once);   // room for it
    if (!ImGui::CollapsingHeader("Paint", ImGuiTreeNodeFlags_DefaultOpen)) return;
    syncBrushLayers();
    std::vector<tr::TextureLayer>& layers = ctx_.map->textureLayers;
    ImGui::RadioButton("Off##painttool", &paintTool, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Paint##painttool", &paintTool, 1);   // ##: the section header is "Paint" too
    ImGui::SetItemTooltip("Drag in the viewport: the ground under the brush moves towards the brush's sample.");
    ImGui::SameLine();
    ImGui::RadioButton("Erase##painttool", &paintTool, 2);
    ImGui::SetItemTooltip("Drag in the viewport: the brush's layers give way to the other layers painted there.\n"
                          "Where only the brush's layers are painted, nothing changes (the ground would go black).");
    ImGui::SameLine();
    ImGui::RadioButton("Pick##painttool", &paintTool, 3);
    ImGui::SetItemTooltip("Click the terrain: the brush takes that spot's four layers and opacities (the terrain is not changed),\n"
                          "then the tool goes back to Paint.");

    // The brush's sample: four slots as a terrain sample has, stacked by layer number (higher on top) whatever the slot order.
    ImGui::TextUnformatted("Brush sample");
    ImGui::SameLine();
    ImGui::TextDisabled("(stacked by layer number: higher on top)");
    const std::vector<LayerRelativeOpacity> shown = brushRelativeOpacities(paintBrush);
    const auto relativeOf = [&](int layer) {
        for (const LayerRelativeOpacity& r : shown)
            if (r.layer == layer) return r.relativeOpacity;
        return 0.0f;
    };
    const auto layerLabel = [&](int layer) {
        if (layer < 1 || size_t(layer) > layers.size()) return std::string("(none)");
        return std::to_string(layer) + ": " + layers[size_t(layer - 1)].name;
    };
    if (ImGui::BeginTable("##brushsample", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("Layer", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Opacity", ImGuiTableColumnFlags_WidthFixed, 150);
        ImGui::TableSetupColumn("Shows", ImGuiTableColumnFlags_WidthFixed, 50);
        ImGui::TableHeadersRow();
        for (int k = 0; k < 4; ++k) {
            BrushLayer& b = brushSlot(paintBrush, k);
            ImGui::PushID(k);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##layer", layerLabel(b.channelId).c_str(), ImGuiComboFlags_HeightLarge)) {
                if (ImGui::Selectable("(none)", b.channelId == 0)) b.channelId = 0;
                for (size_t n = 0; n < layers.size(); ++n) {
                    const bool used = [&] {          // a layer another slot holds already (the game takes a layer's first slot)
                        for (int j = 0; j < 4; ++j)
                            if (j != k && brushSlot(paintBrush, j).channelId == int(n) + 1) return true;
                        return false;
                    }();
                    ImGui::BeginDisabled(used);
                    if (ImGui::Selectable(layerLabel(int(n) + 1).c_str(), b.channelId == int(n) + 1)) b.channelId = int(n) + 1;
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(b.channelId == 0);
            int opacity = b.opacity;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderInt("##opacity", &opacity, 0, 255, "%d")) b.opacity = uint8_t(std::clamp(opacity, 0, 255));
            ImGui::SetItemTooltip("The opacity this slot stores (0 - 255), as a terrain sample's slot.");
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            if (b.channelId != 0) ImGui::Text("%3.0f%%", relativeOf(b.channelId) * 100.0f);
            ImGui::SetItemTooltip("Relative opacity: how much of the ground this layer shows once the layers above it are counted.");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    float total = 0;
    for (const LayerRelativeOpacity& r : shown) total += r.relativeOpacity;
    if (shown.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Give the brush a layer (or double-click one in the list, or Pick).");
    else if (total < 1.0f - 0.5f / 255.0f)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%.0f%% uncovered: the game draws that part black. Give the lowest layer 255.",
                           (1.0f - total) * 100.0f);
    const bool haveSelected = selectedLayer_ >= 0 && selectedLayer_ < int(layers.size());
    ImGui::BeginDisabled(!haveSelected);
    if (ImGui::Button("Brush = selected layer alone") && haveSelected) setBrushToLayer(size_t(selectedLayer_));
    ImGui::EndDisabled();

    ImGui::SetNextItemWidth(200);
    ImGui::SliderFloat("Radius (m)", &paintBrush.radius, 0.5f, 100.0f, "%.1f", ImGuiSliderFlags_Logarithmic);
    ImGui::SetItemTooltip("Ctrl + wheel in the viewport changes it too.");
    ImGui::SetNextItemWidth(200);
    ImGui::SliderFloat("Strength", &paintBrush.strength, 0.01f, 1.0f, "%.2f");
    ImGui::SetItemTooltip("How far one dab moves the ground at the brush's centre towards the brush's sample. Overlapping dabs build up;\n"
                          "at 1 the ground inside the hard part becomes the brush's sample.");
    ImGui::SetNextItemWidth(200);
    ImGui::SliderFloat("Hardness", &paintBrush.hardness, 0.0f, 1.0f, "%.2f");
    ImGui::SetItemTooltip("The part of the radius painted at full strength; outside it the brush fades smoothly to its edge.");
    ImGui::BeginDisabled(shown.empty());
    if (ImGui::Button("Fill the whole terrain with the brush's sample") && !shown.empty()) ImGui::OpenPopup("FillTerrain");
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("FillTerrain")) {
        ImGui::TextUnformatted("Every terrain sample becomes the brush's sample.");
        ImGui::TextDisabled("Holes, heights and flags are kept. Undo puts the painting back.");
        if (ImGui::Button("Fill")) {
            fillTerrainBrush();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Separator();
}

// ------------------------------------------------------------------------------------------
// Clutter sets (t<id>_tribbleset.tab): the map's sets and their models (TRasa::Terrain::TribbleSet / TribbleLayer). An edited set is
// stored again as format 5 (tr::writeTribbleSetBlock); untouched sets keep their bytes. Layers name sets in their clutter list.
// ------------------------------------------------------------------------------------------
bool ClientWorkspace::setClutterSet(size_t index, const tr::TribbleSet& set, bool undoStep) {
    if (index >= tribbleBlocks_.size()) return false;
    tr::TribbleSetBlock block;
    try {
        block = tr::writeTribbleSetBlock(set);
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("The clutter set does not write: ") + e.what(), true);
        return false;
    }
    if (block.raw == tribbleBlocks_[index].raw) return true;
    if (undoStep) beginEdit();
    tribbleBlocks_[index] = std::move(block);
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::addClutterSet(const tr::TribbleSet& set) {
    if (std::any_of(tribbleBlocks_.begin(), tribbleBlocks_.end(), [&](const tr::TribbleSetBlock& b) { return b.name == set.name; })) {
        ctx_.setStatus("This map has a clutter set called \"" + set.name + "\" already.", true);
        return false;
    }
    beginEdit();
    tribbleBlocks_.push_back(tr::writeTribbleSetBlock(set));
    clutterSet_ = int(tribbleBlocks_.size()) - 1;
    clutterModel_ = set.tribbleVec.empty() ? -1 : 0;
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::renameClutterSet(size_t index, const std::string& name) {
    if (index >= tribbleBlocks_.size() || name.empty() || name == tribbleBlocks_[index].name) return false;
    if (std::any_of(tribbleBlocks_.begin(), tribbleBlocks_.end(), [&](const tr::TribbleSetBlock& b) { return b.name == name; })) {
        ctx_.setStatus("This map has a clutter set called \"" + name + "\" already.", true);
        return false;
    }
    tr::TribbleSet set = tr::parseTribbleSetBlock(tribbleBlocks_[index]);
    const std::string old = set.name;
    set.name = name;
    beginEdit();
    tribbleBlocks_[index] = tr::writeTribbleSetBlock(set);
    for (tr::TextureLayer& layer : ctx_.map->textureLayers)          // the layers that grow it follow the new name
        for (std::string& s : layer.tribbleSets)
            if (s == old) s = name;
    terrainLayersChanged();
    return true;
}

bool ClientWorkspace::deleteClutterSet(size_t index) {
    if (index >= tribbleBlocks_.size()) return false;
    const std::string name = tribbleBlocks_[index].name;
    beginEdit();
    tribbleBlocks_.erase(tribbleBlocks_.begin() + std::ptrdiff_t(index));
    for (tr::TextureLayer& layer : ctx_.map->textureLayers)          // and the layers no longer grow it
        layer.tribbleSets.erase(std::remove(layer.tribbleSets.begin(), layer.tribbleSets.end(), name), layer.tribbleSets.end());
    clutterSet_ = tribbleBlocks_.empty() ? -1 : std::min(int(index), int(tribbleBlocks_.size()) - 1);
    clutterModel_ = -1;
    terrainLayersChanged();
    return true;
}

void ClientWorkspace::drawClutterSetsSection() {
    // Preview hook RASAEDIT_CLUTTERSET=<set name>: the section opens on that set, its first model selected.
    static bool hookDone = false;
    const char* hook = std::getenv("RASAEDIT_CLUTTERSET");
    if (hook && *hook && !hookDone) {
        for (size_t k = 0; k < tribbleBlocks_.size(); ++k)
            if (tribbleBlocks_[k].name == hook) {
                clutterSet_ = int(k);
                clutterModel_ = 0;
                hookDone = true;
                ImGui::SetNextItemOpen(true);
            }
    }
    if (!ImGui::CollapsingHeader("Clutter sets")) return;
    std::vector<tr::TextureLayer>& layers = ctx_.map->textureLayers;
    if (clutterSet_ >= int(tribbleBlocks_.size())) clutterSet_ = int(tribbleBlocks_.size()) - 1;
    const auto usedBy = [&](const std::string& name) {
        std::vector<size_t> out;
        for (size_t k = 0; k < layers.size(); ++k)
            if (std::find(layers[k].tribbleSets.begin(), layers[k].tribbleSets.end(), name) != layers[k].tribbleSets.end()) out.push_back(k);
        return out;
    };
    ImGui::TextDisabled("Models scattered over the layers that list a set (Clutter, in a layer's own settings below).");
    // The set.
    const std::string current = clutterSet_ >= 0 ? tribbleBlocks_[size_t(clutterSet_)].name : std::string("(none)");
    ImGui::SetNextItemWidth(260);
    if (ImGui::BeginCombo("Set", current.c_str(), ImGuiComboFlags_HeightLarge)) {
        for (size_t k = 0; k < tribbleBlocks_.size(); ++k) {
            const size_t uses = usedBy(tribbleBlocks_[k].name).size();
            const std::string label = tribbleBlocks_[k].name + (uses == 0 ? "  (no layer)" : "  (" + std::to_string(uses) + " layer" + (uses == 1 ? ")" : "s)"));
            if (ImGui::Selectable(label.c_str(), clutterSet_ == int(k))) clutterSet_ = int(k), clutterModel_ = -1;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("New##clutterset")) {
        tr::TribbleSet set;
        std::string name = "New clutter set";
        for (int n = 2; std::any_of(tribbleBlocks_.begin(), tribbleBlocks_.end(), [&](const tr::TribbleSetBlock& b) { return b.name == name; }); ++n)
            name = "New clutter set " + std::to_string(n);
        set.name = name;
        set.format = 5;
        addClutterSet(set);
    }
    if (clutterSet_ < 0) {
        ImGui::TextDisabled(tribbleBlocks_.empty() ? "This map has no clutter sets." : "Choose a set.");
        return;
    }
    tr::TribbleSet set;
    try {
        set = tr::parseTribbleSetBlock(tribbleBlocks_[size_t(clutterSet_)]);
    } catch (const std::exception& e) {
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "The set does not read: %s", e.what());
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Duplicate##clutterset")) {
        tr::TribbleSet copy = set;
        copy.name = set.name + " copy";
        for (int n = 2; std::any_of(tribbleBlocks_.begin(), tribbleBlocks_.end(), [&](const tr::TribbleSetBlock& b) { return b.name == copy.name; }); ++n)
            copy.name = set.name + " copy " + std::to_string(n);
        addClutterSet(copy);
        return;
    }
    ImGui::SameLine();
    const std::vector<size_t> users = usedBy(set.name);
    if (ImGui::Button("Delete##clutterset")) ImGui::OpenPopup("DeleteClutterSet");
    if (ImGui::BeginPopup("DeleteClutterSet")) {
        ImGui::Text("Delete the clutter set \"%s\"?", set.name.c_str());
        if (!users.empty()) ImGui::TextDisabled("%zu layer(s) list it; they stop growing it. Undo puts it back.", users.size());
        if (ImGui::Button("Delete")) {
            deleteClutterSet(size_t(clutterSet_));
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    // Name (Enter or leaving the field renames it everywhere).
    char name[128];
    copyInto(name, sizeof name, set.name);
    ImGui::SetNextItemWidth(260);
    if ((ImGui::InputText("Name##clutterset", name, sizeof name, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) &&
        name[0] && set.name != name) {
        renameClutterSet(size_t(clutterSet_), name);
        return;
    }
    std::string userNames;
    for (size_t k : users) userNames += (userNames.empty() ? "" : ", ") + std::to_string(k + 1) + " " + layers[k].name;
    ImGui::TextDisabled("Grown by: %s", userNames.empty() ? "no layer" : userNames.c_str());

    // Its models. The order counts: the first model using a mesh gives that mesh its fade distance, sway and shadows in a cell, and the
    // cell's random stream runs through the models in order.
    if (clutterModel_ >= int(set.tribbleVec.size())) clutterModel_ = int(set.tribbleVec.size()) - 1;
    if (ImGui::BeginTable("##tribbles", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, std::min(8.0f, float(set.tribbleVec.size()) + 1.5f) * ImGui::GetTextLineHeightWithSpacing()))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Model", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Per m2", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Fade (m)", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Alignment", ImGuiTableColumnFlags_WidthFixed, 95);
        ImGui::TableSetupColumn("Sways", ImGuiTableColumnFlags_WidthFixed, 45);
        ImGui::TableSetupColumn("Shadow", ImGuiTableColumnFlags_WidthFixed, 50);
        ImGui::TableHeadersRow();
        for (size_t k = 0; k < set.tribbleVec.size(); ++k) {
            const tr::TribbleLayer& t = set.tribbleVec[k];
            ImGui::PushID(int(k));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(t.geoName.empty() ? "(no model)" : t.geoName.c_str(), clutterModel_ == int(k), ImGuiSelectableFlags_SpanAllColumns))
                clutterModel_ = int(k);
            ImGui::TableNextColumn();
            ImGui::Text("%g", t.density);
            ImGui::TableNextColumn();
            ImGui::Text("%g", t.fadeDistance);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(tribbleAlignmentName(t.alignment));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(tr::tribbleSwaying(t) ? "yes" : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(t.castsShadows ? "yes" : "-");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Add model")) {
        tr::TribbleLayer t = clutterModel_ >= 0 ? set.tribbleVec[size_t(clutterModel_)] : tr::TribbleLayer{};
        if (clutterModel_ < 0) {                     // the shipped models' commonest values
            t.alignment = 1;
            t.flags = 1;
            t.castsShadows = 1;
            t.slopeMax = 1.5707964f;
            t.scaleMin = 0.8f;
        }
        set.tribbleVec.push_back(t);
        clutterModel_ = int(set.tribbleVec.size()) - 1;
        setClutterSet(size_t(clutterSet_), set);
        return;
    }
    ImGui::SetItemTooltip("A copy of the selected model (or a new one), added at the end.");
    const bool haveModel = clutterModel_ >= 0;
    ImGui::BeginDisabled(!haveModel);
    ImGui::SameLine();
    if (ImGui::ArrowButton("##tribbleup", ImGuiDir_Up) && haveModel && clutterModel_ > 0) {
        std::swap(set.tribbleVec[size_t(clutterModel_)], set.tribbleVec[size_t(clutterModel_ - 1)]);
        --clutterModel_;
        setClutterSet(size_t(clutterSet_), set);
        ImGui::EndDisabled();
        return;
    }
    ImGui::SameLine();
    if (ImGui::ArrowButton("##tribbledown", ImGuiDir_Down) && haveModel && clutterModel_ + 1 < int(set.tribbleVec.size())) {
        std::swap(set.tribbleVec[size_t(clutterModel_)], set.tribbleVec[size_t(clutterModel_ + 1)]);
        ++clutterModel_;
        setClutterSet(size_t(clutterSet_), set);
        ImGui::EndDisabled();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Remove model") && haveModel) {
        set.tribbleVec.erase(set.tribbleVec.begin() + clutterModel_);
        clutterModel_ = std::min(clutterModel_, int(set.tribbleVec.size()) - 1);
        setClutterSet(size_t(clutterSet_), set);
        ImGui::EndDisabled();
        return;
    }
    ImGui::EndDisabled();
    if (!haveModel) return;

    // The selected model's values (one undo step per field; the clutter is placed again as they change).
    tr::TribbleLayer& t = set.tribbleVec[size_t(clutterModel_)];
    if (t.geoName.empty()) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Choose this model's mesh (the game cannot place a model without one).");
    bool changed = false;
    ImGui::PushID("tribble");
    ImGui::PushItemWidth(200);
    // Model: any .geo in the game, searched by name.
    if (ImGui::BeginCombo("Model", t.geoName.empty() ? "(choose a model)" : t.geoName.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (geoNames_.empty() && ctx_.assets) {
            geoNames_ = ctx_.assets->namesWithExtension(".geo");
            std::sort(geoNames_.begin(), geoNames_.end());
        }
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##filter", "search (e.g. flora_ grass)", clutterMeshFilter_, sizeof clutterMeshFilter_);
        std::vector<std::string> words;
        {
            std::string w;
            for (const char* p = clutterMeshFilter_;; ++p) {
                if (*p == ' ' || *p == 0) {
                    if (!w.empty()) words.push_back(lower(w)), w.clear();
                    if (!*p) break;
                } else w += *p;
            }
        }
        std::vector<const std::string*> shown;
        for (const std::string& g : geoNames_) {
            const std::string l = lower(g);
            if (std::all_of(words.begin(), words.end(), [&](const std::string& w) { return l.find(w) != std::string::npos; })) shown.push_back(&g);
        }
        ImGuiListClipper clipper;
        clipper.Begin(int(shown.size()));
        while (clipper.Step())
            for (int k = clipper.DisplayStart; k < clipper.DisplayEnd; ++k)
                if (ImGui::Selectable(shown[size_t(k)]->c_str(), *shown[size_t(k)] == t.geoName)) {
                    t.geoName = *shown[size_t(k)];
                    changed = true;
                    beginEdit();
                }
        ImGui::EndCombo();
    }
    if (ImGui::DragFloat("Density (per m2)", &t.density, 0.001f, 0.001f, 100.0f, "%.4g", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp))
        noteEdit(), changed = true;
    ImGui::SetItemTooltip("Instances per square metre where the layer shows fully; thinned by the layer's relative opacity.");
    if (ImGui::DragFloat("Fade distance (m)", &t.fadeDistance, 0.5f, 1.0f, 1000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) noteEdit(), changed = true;
    ImGui::SetItemTooltip("How far from the camera the clutter is drawn.");
    int alignment = int(std::min<uint32_t>(t.alignment, 4));
    if (ImGui::Combo("Alignment", &alignment, "Vertical\0Near Vertical\0Normal Bias\0Normal\0Near Normal\0")) {
        noteEdit();
        t.alignment = uint32_t(alignment);
        changed = true;
    }
    ImGui::SetItemTooltip("Vertical: straight up. Near Vertical: up with a small random tilt. Normal Bias: halfway between up and the ground's\n"
                          "slope, with a tilt. Normal: along the slope. Near Normal: along the slope, with a tilt.");
    int orientation = t.orientation == 1 ? 1 : 0;
    if (ImGui::Combo("Orientation", &orientation, "Static\0Random\0")) {
        noteEdit();
        t.orientation = uint32_t(orientation);
        changed = true;
    }
    ImGui::SetItemTooltip("Random: each instance turned at random about the vertical.");
    float scale[2] = {t.scaleMin, t.scaleMax};
    if (ImGui::DragFloat2("Scale (min, max)", scale, 0.01f, 0.01f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        noteEdit();
        t.scaleMin = std::min(scale[0], scale[1]);
        t.scaleMax = std::max(scale[0], scale[1]);
        changed = true;
    }
    // Slope band in degrees (stored in radians; the game clamps to 0 - 90).
    float slope[2] = {t.slopeMin * 57.29578f, std::min(t.slopeMax, 1.5707964f) * 57.29578f};
    if (ImGui::DragFloat2("Slope (min, max deg)", slope, 0.5f, 0.0f, 90.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
        noteEdit();
        t.slopeMin = std::min(slope[0], slope[1]) / 57.29578f;
        t.slopeMax = std::max(slope[0], slope[1]) / 57.29578f;
        changed = true;
    }
    ImGui::SetItemTooltip("Ground slopes it grows on; it fades out over the last 10 %% at each end.");
    // Height band: used only when its minimum is above 0 (the game skips it otherwise).
    bool heightBand = t.altitudeMin > 1e-5f;
    if (ImGui::Checkbox("Height band", &heightBand)) {
        beginEdit();
        if (heightBand) {
            t.altitudeMin = 1.0f;
            if (t.altitudeMax <= t.altitudeMin || t.altitudeMax > 1e9f) t.altitudeMax = 1000.0f;
        } else {
            t.altitudeMin = -1e10f;
            t.altitudeMax = 1e10f;
        }
        changed = true;
    }
    ImGui::SetItemTooltip("Grow only between two heights (world y, metres), fading out over the last 10 %% at each end.");
    if (heightBand) {
        float altitude[2] = {t.altitudeMin, t.altitudeMax};
        if (ImGui::DragFloat2("Height (min, max m)", altitude, 0.5f, 0.01f, 5000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
            noteEdit();
            t.altitudeMin = std::min(altitude[0], altitude[1]);
            t.altitudeMax = std::max(altitude[0], altitude[1]);
            changed = true;
        }
    }
    bool swaying = tr::tribbleSwaying(t);
    if (ImGui::Checkbox("Sways", &swaying)) {
        beginEdit();
        t.flags = swaying ? (t.flags | 1u) : (t.flags & ~1u);
        changed = true;
    }
    ImGui::SetItemTooltip("Without it the game gives the model no sway at all, whatever its material says.");
    ImGui::BeginDisabled(!swaying);
    if (ImGui::DragFloat("Sway rate", &t.swayRate, 0.1f, 0.0f, 200.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) noteEdit(), changed = true;
    if (ImGui::DragFloat("Sway amplitude", &t.swayAmplitude, 0.01f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) noteEdit(), changed = true;
    ImGui::EndDisabled();
    bool shadows = t.castsShadows != 0;
    if (ImGui::Checkbox("Casts shadows", &shadows)) {
        beginEdit();
        t.castsShadows = shadows ? 1 : 0;
        changed = true;
    }
    int seed = int(t.seedModifier);
    if (ImGui::InputInt("Seed", &seed)) {
        noteEdit();
        t.seedModifier = uint32_t(std::max(seed, 0));
        changed = true;
    }
    ImGui::SetItemTooltip("Varies where the instances land; two models with the same seed and density land in the same spots.");
    ImGui::PopItemWidth();
    ImGui::PopID();
    if (changed) setClutterSet(size_t(clutterSet_), set, false);
}
