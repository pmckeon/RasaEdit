#include "NewMapDialog.h"

#include "EditorContext.h"
#include "GameConfig.h"
#include "ServerWorkspace.h"
#include "assetlibrary.h"
#include "trformats.h"

#include <imgui.h>

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

void SDLCALL NewMapDialog::heightMapCallback(void* userdata, const char* const* files, int) {
    if (!files || !files[0]) return;
    auto* self = static_cast<NewMapDialog*>(userdata);
    std::lock_guard<std::mutex> lock(self->dialogMutex_);
    self->dialogHeightMap_ = files[0];
}

void NewMapDialog::reset() {
    spec_ = NewMapSpec{};
    if (ctx_.gameData) {
        const NewMapIds ids = suggestNewMapIds(*ctx_.gameData, server_.mapInfoContextIds());
        spec_.contextId = ids.contextId;
        spec_.templateId = ids.templateId;
    }
    // Copy from the open map by default, else Bootcamp's (a small, complete map), else the first.
    spec_.sourceMap = !ctx_.currentMapName.empty() ? ctx_.currentMapName : "";
    if (spec_.sourceMap.empty())
        for (const std::string& m : ctx_.mapNames)
            if (tr::toLowerAscii(m) == "adv_bootcamp") spec_.sourceMap = m;
    if (spec_.sourceMap.empty() && !ctx_.mapNames.empty()) spec_.sourceMap = ctx_.mapNames.front();
    std::snprintf(name_, sizeof name_, "rasaedit_newmap_%d", spec_.contextId);
    std::snprintf(description_, sizeof description_, "RasaEdit map");
    heightMap_[0] = 0;
    useHeightMap_ = false;
    addMapInfo_ = server_.hasWritableDatabase();
    sizeX_ = sizeZ_ = 1024;
    layersFor_.clear();
    message_.clear();
}

void NewMapDialog::loadSourceLayers() {
    if (layersFor_ == spec_.sourceMap || !ctx_.assets) return;
    layersFor_ = spec_.sourceMap;
    sourceLayers_.clear();
    try {
        const std::string path = ctx_.assets->terrainArchivePath(spec_.sourceMap);
        if (path.empty()) return;
        tr::GlmArchive glm(path);
        for (const tr::TextureLayer& layer : tr::readTextureLayers(glm)) sourceLayers_.push_back(layer.name);
    } catch (const std::exception&) {
    }
    spec_.groundLayer = sourceLayers_.empty() ? 0 : 1;
}

bool NewMapDialog::create() {
    try {
        spec_.name = name_;
        spec_.description = description_;
        spec_.sizeX = uint32_t(sizeX_);
        spec_.sizeZ = uint32_t(sizeZ_);
        spec_.heightMapPng = useHeightMap_ ? heightMap_ : "";
        const std::vector<int32_t> mapInfoIds = server_.mapInfoContextIds();
        const NewMapResult r = createNewMap(spec_, *ctx_.assets, *ctx_.gameData, mapInfoIds);

        // The client tables into RasaEdit's text patch (game.zip untouched), registered in tabula_rasa.cfg, and read back over game.zip.
        const std::string root = ctx_.assets->root();
        std::string notes = modcfg::migrateOldPatches(root);
        const std::string patch = textpatch::path(root);
        textpatch::write(patch, r.moduleSources);
        if (const std::string done = textpatch::registerInConfig(root); !done.empty()) notes += (notes.empty() ? "" : "; ") + done;
        std::vector<std::string> paths{patch};
        for (const std::string& p : ctx_.gameData->archivePaths())
            if (fs::path(p) != fs::path(patch)) paths.push_back(p);
        ctx_.gameData->reloadArchives(paths, r.modules);

        std::string server = "no World database: add a map_info row (" + std::to_string(spec_.contextId) + ", '" + spec_.name + "', " +
                             std::to_string(spec_.mapVersion) + ", 0) before the server can send players there";
        if (addMapInfo_ && server_.hasWritableDatabase()) {
            std::string error;
            if (server_.addMapInfo(spec_.contextId, spec_.name, spec_.mapVersion, 0, error))
                server = "map_info row added (restart the server to load the map)";
            else
                server = "map_info NOT added: " + error;
        }
        ctx_.mapNames = ctx_.assets->mapNames();
        ctx_.mapDisplayNames = ctx_.gameData->mapDisplayNames();
        ctx_.queueMap(spec_.name);
        ctx_.setStatus("Created map " + spec_.name + " (context " + std::to_string(spec_.contextId) + ", template " +
                           std::to_string(spec_.templateId) + ") in " + r.folder + "; client tables in the text patch; " + server +
                           (notes.empty() ? "" : "; " + notes) + ". In game: .teleport 0 <height> 0 " + std::to_string(spec_.contextId),
                       false);
        return true;
    } catch (const std::exception& e) {
        message_ = e.what();
        messageIsError_ = true;
        return false;
    }
}

void NewMapDialog::draw() {
    {
        std::lock_guard<std::mutex> lock(dialogMutex_);
        if (!dialogHeightMap_.empty()) {
            std::snprintf(heightMap_, sizeof heightMap_, "%s", dialogHeightMap_.c_str());
            useHeightMap_ = true;
            dialogHeightMap_.clear();
        }
    }
    if (openRequested_) {
        openRequested_ = false;
        if (!ctx_.assets || !ctx_.gameData) {
            ctx_.setStatus("Open the game folder first (File > Open Game Folder).", true);
            return;
        }
        reset();
        ImGui::OpenPopup("New Map");
    }
    ImGui::SetNextWindowSize(ImVec2(620, 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("New Map", nullptr)) return;
    if (!ctx_.assets || !ctx_.gameData) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    loadSourceLayers();

    ImGui::SeparatorText("Map");
    ImGui::InputText("Name", name_, sizeof name_);
    ImGui::SetItemTooltip("The map's folder (data/maps/<name>) and the client's maptemplate name: lower-case letters, digits and '_'.");
    ImGui::InputText("Description", description_, sizeof description_);
    ImGui::SetItemTooltip("The gamecontext description (the client's table; not shown to players as far as traced).");
    ImGui::InputInt("Context id", &spec_.contextId);
    ImGui::SetItemTooltip("gamecontext key = map_info.map_context_id: the id the server and .teleport use. Suggested: one past the largest.");
    ImGui::InputInt("Template id", &spec_.templateId);
    ImGui::SetItemTooltip("maptemplate key; names the terrain archive t<id in hex>_terrain.glm.");
    ImGui::InputInt("Map version", &spec_.mapVersion);
    ImGui::SetItemTooltip("Written into the .map and map_info.map_version; the client refuses the map when they differ.");
    {
        const auto types = ctx_.gameData->moduleConstants("generated.client.gamecontexttype");
        std::string current = std::to_string(spec_.contextType);
        for (const auto& [value, label] : types)
            if (value == spec_.contextType) current = label;
        if (ImGui::BeginCombo("Context type", current.c_str())) {
            for (const auto& [value, label] : types)
                if (ImGui::Selectable(label.c_str(), value == spec_.contextType)) spec_.contextType = value;
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("The loading screen the client shows (BATTLEFIELD: the open-world one; MISSION / WARGAME: the instance one).");
    }

    ImGui::SeparatorText("Terrain");
    ImGui::InputInt("Width (x, m)", &sizeX_, 128, 512);
    ImGui::InputInt("Depth (z, m)", &sizeZ_, 128, 512);
    sizeX_ = std::clamp(sizeX_, 128, 4096);
    sizeZ_ = std::clamp(sizeZ_, 128, 4096);
    ImGui::TextDisabled("%d x %d patches of 128 samples (1 m apart), centred on 0", sizeX_ / 128 + 1, sizeZ_ / 128 + 1);
    ImGui::InputFloat("Height range (m)", &spec_.maxHeight, 64.0f, 256.0f, "%.0f");
    ImGui::SetItemTooltip("Heights are stored 0 .. this in 4,096 steps (shipped maps: 256 - 1,024).");
    spec_.maxHeight = std::clamp(spec_.maxHeight, 16.0f, 4096.0f);
    if (ImGui::RadioButton("Flat", !useHeightMap_)) useHeightMap_ = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Height map (PNG)", useHeightMap_)) useHeightMap_ = true;
    if (!useHeightMap_) {
        ImGui::InputFloat("Ground height (m)", &spec_.flatHeight, 1.0f, 10.0f, "%.1f");
    } else {
        ImGui::SetNextItemWidth(420);
        ImGui::InputText("##heightmap", heightMap_, sizeof heightMap_);
        ImGui::SameLine();
        if (ImGui::SmallButton("...##heightmap")) {
            static const SDL_DialogFileFilter filters[] = {{"PNG image", "png"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(heightMapCallback, this, ctx_.window, filters, 2, heightMap_[0] ? heightMap_ : nullptr, false);
        }
        ImGui::InputFloat("Black at (m)", &spec_.heightLow, 1.0f, 10.0f, "%.1f");
        ImGui::InputFloat("White at (m)", &spec_.heightHigh, 1.0f, 10.0f, "%.1f");
        ImGui::TextDisabled("Greyscale (16-bit kept), stretched over the map; the image's top is north (+z).");
    }

    ImGui::SeparatorText("Copy from");
    if (ImGui::BeginCombo("Map", spec_.sourceMap.c_str())) {
        for (const std::string& m : ctx_.mapNames) {
            const std::string display = ctx_.mapDisplayName(m);
            const std::string label = display.empty() ? m : m + "  (" + display + ")";
            if (ImGui::Selectable(label.c_str(), m == spec_.sourceMap)) spec_.sourceMap = m;
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Its terrain texture layers and clutter sets (copied as they are), and region 0's sky, environment map, ambient\n"
                          "sound and music, day length and terrain view distances. Nothing placed on it is copied.");
    {
        const std::string current = spec_.groundLayer > 0 && size_t(spec_.groundLayer) <= sourceLayers_.size()
                                        ? std::to_string(spec_.groundLayer) + ": " + sourceLayers_[size_t(spec_.groundLayer - 1)]
                                        : std::string("(none)");
        if (ImGui::BeginCombo("Ground layer", current.c_str())) {
            if (ImGui::Selectable("(none)", spec_.groundLayer == 0)) spec_.groundLayer = 0;
            for (size_t k = 0; k < sourceLayers_.size(); ++k) {
                const std::string label = std::to_string(k + 1) + ": " + sourceLayers_[k];
                if (ImGui::Selectable(label.c_str(), spec_.groundLayer == int32_t(k + 1))) spec_.groundLayer = int32_t(k + 1);
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("The texture every terrain sample gets at full opacity (and its clutter, where the layer names tribble sets).");
    }

    ImGui::SeparatorText("Server");
    ImGui::BeginDisabled(!server_.hasWritableDatabase());
    ImGui::Checkbox("Add a map_info row to the World database", &addMapInfo_);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip(server_.hasWritableDatabase()
                              ? "Saved as a migration, like every server edit. The server loads it at its next start."
                              : "No writable World database is open (File > Open Server Database); the status line gives the row to add.");

    ImGui::Separator();
    if (!message_.empty())
        ImGui::TextColored(messageIsError_ ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "%s", message_.c_str());
    {
        NewMapSpec check = spec_;
        check.name = name_;
        check.sizeX = uint32_t(sizeX_);
        check.sizeZ = uint32_t(sizeZ_);
        check.heightMapPng = useHeightMap_ ? heightMap_ : "";
        const std::string why = validateNewMap(check, *ctx_.assets, *ctx_.gameData, server_.mapInfoContextIds());
        if (!why.empty()) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", why.c_str());
        ImGui::BeginDisabled(!why.empty());
        if (ImGui::Button("Create")) {
            if (create()) ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
