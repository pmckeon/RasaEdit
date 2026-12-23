#include "Gpu.h"
#include "EditorContext.h"
#include "RasaNetMapUsables.h"

#include <cstdlib>

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

EditorContext::EditorContext(SDL_Window* window_, gpu::Device* device_) : window(window_), device(device_) {
    if (char* pref = SDL_GetPrefPath("RasaEdit", "RasaEdit")) {
        settingsPath_ = std::string(pref) + "settings.ini";
        imguiIniPath = std::string(pref) + "imgui.ini";
        SDL_free(pref);
    } else {
        settingsPath_ = "rasaedit_settings.ini";
        imguiIniPath = "imgui.ini";
    }
    // RASAEDIT_SETTINGS=<file>: another settings file (tests point it at a copy, so they never touch the user's database).
    // The ImGui layout goes next to it, so a test or capture never changes the user's own layout.
    if (const char* overridePath = std::getenv("RASAEDIT_SETTINGS"); overridePath && *overridePath) {
        settingsPath_ = overridePath;
        imguiIniPath = (std::filesystem::path(overridePath).parent_path() / "imgui.ini").string();
    }
    try {
        renderer = createRenderer(device);
        renderer->setDeferred(false);      // RasaEdit draws forward (light and quick); the deferred path is OpenRasa's
    } catch (const std::exception& e) {
        setStatus(std::string("3D viewport unavailable: ") + e.what(), true);
    }
    loadSettings();
}

// ------------------------------------------------------------------------------------------
// Settings, status
// ------------------------------------------------------------------------------------------
void EditorContext::loadSettings() {
    std::ifstream file(settingsPath_);
    std::string line;
    while (std::getline(file, line)) {
        const size_t eq = line.find('=');
        if (eq != std::string::npos) settings_[line.substr(0, eq)] = line.substr(eq + 1);
    }
}

void EditorContext::saveSettings() const {
    std::ofstream file(settingsPath_);
    for (const auto& s : settings_) file << s.first << "=" << s.second << "\n";
}

std::string EditorContext::setting(const std::string& key, const std::string& fallback) const {
    const auto it = settings_.find(key);
    return it == settings_.end() ? fallback : it->second;
}

void EditorContext::setSetting(const std::string& key, const std::string& value) {
    settings_[key] = value;
    saveSettings();
}

void EditorContext::setStatus(const std::string& text, bool isError) {
    statusText = text;
    statusIsError = isError;
}

// ------------------------------------------------------------------------------------------
// Queued work
// ------------------------------------------------------------------------------------------
void EditorContext::queueGameRoot(const std::string& root) {
    std::lock_guard<std::mutex> lock(pendingMutex_);
    pending_.gameRoot = root;
}

void EditorContext::queueMap(const std::string& name) {
    std::lock_guard<std::mutex> lock(pendingMutex_);
    pending_.map = name;
}

void EditorContext::queueDatabase(const std::string& path) {
    std::lock_guard<std::mutex> lock(pendingMutex_);
    pending_.database = path;
}

EditorContext::Pending EditorContext::takePending() {
    std::lock_guard<std::mutex> lock(pendingMutex_);
    Pending taken = pending_;
    pending_ = Pending{};
    return taken;
}

void SDLCALL EditorContext::folderDialogCallback(void* userdata, const char* const* filelist, int) {
    if (filelist == nullptr || filelist[0] == nullptr) return;   // error or cancelled
    static_cast<EditorContext*>(userdata)->queueGameRoot(filelist[0]);
}

void EditorContext::showGameFolderDialog() {
    SDL_ShowOpenFolderDialog(folderDialogCallback, this, window, gameRoot.empty() ? nullptr : gameRoot.c_str(), false);
}

// ------------------------------------------------------------------------------------------
// Game and map
// ------------------------------------------------------------------------------------------
bool EditorContext::openGame(const std::string& root) {
    try {
        auto newAssets = std::make_unique<tr::AssetLibrary>(root);
        std::unique_ptr<tr::GameData> newGameData;
        const std::string gameDataPath = newAssets->gameDataPath();
        std::error_code ec;
        // Every [Data] zip in the client's import order: a text patch (mods/rasaedit/data/rasaedit_text.zip) is read over game.zip, as in game.
        if (!gameDataPath.empty() && fs::exists(gameDataPath, ec)) newGameData = std::make_unique<tr::GameData>(newAssets->gameDataPaths());

        scene.reset();
        overview.reset();
        radars_.clear();
        radarErrors_.clear();
        radarRegions.clear();
        map.reset();
        currentMapName.clear();
        classInfoCache_.clear();
        assets = std::move(newAssets);
        gameData = std::move(newGameData);
        gameRoot = root;
        mapNames = assets->mapNames();
        mapDisplayNames = gameData ? gameData->mapDisplayNames() : std::map<std::string, std::string>{};
        setSetting("gameRoot", root);
        setStatus("Opened " + root + (gameData ? "" : "  (no game data zip: class names unavailable)"), !gameData);
        return true;
    } catch (const std::exception& e) {
        setStatus(std::string("Could not open game folder: ") + e.what(), true);
        return false;
    }
}

int32_t EditorContext::findMapTemplateId(const std::string& mapName) {
    if (!gameData) return -1;
    const tr::py::Object* lookup = gameData->global("generated.client.maptemplate", "lookup");
    if (lookup == nullptr || lookup->kind != tr::py::Kind::Dict) return -1;
    const std::string wanted = tr::toLowerAscii(mapName);
    for (const auto& entry : lookup->entries)
        if (tr::toLowerAscii(tr::py::asString(entry.second.get())) == wanted) return int32_t(tr::py::asInt(entry.first.get()));
    return -1;
}

bool EditorContext::openMap(const std::string& name) {
    if (!assets) return false;
    try {
        auto bundle = std::make_unique<tr::MapBundle>(tr::loadMap(*assets, name));
        std::unique_ptr<TerrainOverview> newOverview;
        if (bundle->hasTerrain) newOverview = std::make_unique<TerrainOverview>(device, bundle->terrain);

        // Map template id: from the map-template table by name (works for interior maps too),
        // else from the terrain archive name t<id hex>_terrain.glm.
        int32_t templateId = -1;
        try { templateId = findMapTemplateId(bundle->name); } catch (const std::exception&) {}
        if (templateId < 0 && bundle->terrainArchive) {
            const std::string file = fs::path(bundle->terrainArchive->path()).filename().string();
            templateId = int32_t(std::stoul(file.substr(1, 8), nullptr, 16));
        }

        // The game's radar maps: the first game context for this template that has radar data for region 0, and every region
        // (0 and the map's regions) with radar data in that context and its first tile in the archive. Loaded on first use.
        std::vector<int32_t> newRadarRegions;
        int32_t contextId = -1;
        std::string radarProblem;
        if (gameData && templateId >= 0 && !bundle->radarArchivePath.empty()) {
            try {
                for (int32_t context : gameData->contextIdsForMapTemplate(templateId)) {
                    tr::RadarInfo info;
                    if (!gameData->radarInfo(context, 0, info)) continue;
                    contextId = context;
                    break;
                }
                if (contextId >= 0) {
                    std::vector<int32_t> candidates{0};
                    for (const tr::MapRegion& r : bundle->map.regions) candidates.push_back(r.regionId);
                    std::sort(candidates.begin(), candidates.end());
                    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
                    for (int32_t region : candidates) {
                        tr::RadarInfo info;
                        if (gameData->radarInfo(contextId, region, info) && RadarMap::hasTiles(bundle->radarArchivePath, templateId, region))
                            newRadarRegions.push_back(region);
                    }
                }
            } catch (const std::exception& e) {
                radarProblem = std::string("  (radar map: ") + e.what() + ")";
            }
        }

        scene.reset();                                   // references the old bundle
        overview = std::move(newOverview);               // old textures released here (no draw list holds them)
        radars_.clear();
        radarErrors_.clear();
        radarRegions = std::move(newRadarRegions);
        map = std::move(bundle);
        if (renderer) {
            scene = std::make_unique<SceneView>(*renderer, *assets, *map, [this](int32_t id) { return classInfo(id).mesh; },
                                                [this](int32_t id) { return !gameData || classInfo(id).known; },
                                                [this](int32_t id) { return classInfo(id).cullingLayer; });
            // The game's placed-light shadow limits come from the user's client.cfg (100 = full when absent - the game's own
            // default is NOT traced).
            scene->shadowMaxSimultaneous = clientConfigValue(gameRoot, "Client.Graphics.ShadowMaxSimultaneous", 100.0f) / 100.0f;
            scene->shadowDistance = clientConfigValue(gameRoot, "Client.Graphics.ShadowDistance", 100.0f) / 100.0f;
            scene->viewDistanceOption = clientConfigValue(gameRoot, "Client.Graphics.ViewDistance", 100.0f) / 100.0f;
            // Region skies: MapRegion.sky is a string-table id of a .sky file (-1 / 0 = none).
            std::vector<std::pair<int32_t, std::string>> regionSkies;
            if (gameData)
                for (const tr::MapRegion& r : map->map.regions)
                    if (r.sky > 0) {
                        try { regionSkies.emplace_back(r.regionId, gameData->stringById(r.sky)); } catch (const std::exception&) {}
                    }
            scene->setRegionSkies(regionSkies);
            std::vector<std::pair<int32_t, std::string>> regionEnvironmentMaps;
            for (const tr::MapRegion& r : map->map.regions) {
                std::string name;
                if (gameData && r.environmentMap > 0) {
                    try { name = gameData->stringById(r.environmentMap); } catch (const std::exception&) {}
                }
                regionEnvironmentMaps.emplace_back(r.regionId, name);
            }
            scene->setRegionEnvironmentMaps(regionEnvironmentMaps);
            if (gameData) {
                scene->setClassHues([this](int32_t classId, tr::HueColour& hue1, tr::HueColour& hue2) {
                    try { return gameData->classHue(classId, hue1, hue2); } catch (const std::exception&) { return false; }
                });
                scene->setClassShadowCasting([this](int32_t classId) {
                    try { return gameData->classCastsShadow(classId); } catch (const std::exception&) { return true; }
                });
                scene->setUsableStatePackages([this](int32_t classId, int32_t stateId) { return gameData->usableStatePackage(classId, stateId); });
                scene->setStringLookup([this](int32_t stringId) { return gameData->stringById(stringId); });
                scene->setUsableStateAnimations([this](int32_t classId, int32_t stateId) { return gameData->usableStateAnimation(classId, stateId); });
                // The states Rasa.NET gives this map's own usables (its MapUsables table, read from the server's source when it sits
                // beside the World database or the setting rasaNetSource names it; RasaNetMapUsables.h).
                const std::string rasaNet = rasanet::findSource(setting("rasaNetSource"), setting("database"));
                const rasanet::MapUsableStates usableStates = contextId >= 0 ? rasanet::mapUsableStates(rasaNet, uint32_t(contextId)) : rasanet::MapUsableStates{};
                if (!usableStates.error.empty()) SDL_Log("%s", usableStates.error.c_str());
                scene->setMapUsableStates(usableStates.states);
            }
            // The server's navmesh for this map (Navmesh layer): Rasa.NET's <map>.nav, read when the layer is first shown.
            scene->setNavMeshFile(rasanet::navMeshFile(
                rasanet::navMeshFolder(setting("navMeshFolder"), rasanet::findSource(setting("rasaNetSource"), setting("database"))), map->name));
        }
        currentMapName = map->name;
        mapTemplateId = templateId;
        radarContextId = contextId;
        mapTemplateName = (gameData && templateId >= 0) ? gameData->mapTemplateName(templateId) : "";
        setSetting("map", map->name);
        setStatus("Loaded map " + map->name + radarProblem, !radarProblem.empty());
        return true;
    } catch (const std::exception& e) {
        setStatus("Could not load map " + name + ": " + e.what(), true);
        return false;
    }
}

const ClassInfo& EditorContext::classInfo(int32_t classId) {
    const auto it = classInfoCache_.find(classId);
    if (it != classInfoCache_.end()) return it->second;
    ClassInfo info;
    if (gameData) {
        try {
            info.name = gameData->className(classId);
            info.mesh = gameData->classMeshName(classId);
            info.known = !info.name.empty();
            info.cullingLayer = gameData->classCullingLayer(classId);
        } catch (const std::exception&) {
            info.known = false;
        }
    }
    return classInfoCache_.emplace(classId, std::move(info)).first->second;
}

void EditorContext::releaseGpuResources() {
    scene.reset();
    renderer.reset();
    overview.reset();
    radars_.clear();
}

RadarMap* EditorContext::radarFor(int32_t regionId) {
    const auto loaded = radars_.find(regionId);
    if (loaded != radars_.end()) return loaded->second.get();
    if (!map || !gameData || radarContextId < 0 || mapTemplateId < 0 || radarErrors_.count(regionId) ||
        std::find(radarRegions.begin(), radarRegions.end(), regionId) == radarRegions.end())
        return nullptr;
    try {
        tr::RadarInfo info;
        if (!gameData->radarInfo(radarContextId, regionId, info)) throw std::runtime_error("no radar data");
        RadarMap* radar = (radars_[regionId] = std::make_unique<RadarMap>(device, map->radarArchivePath, mapTemplateId, regionId, info)).get();
        return radar;
    } catch (const std::exception& e) {
        radars_.erase(regionId);
        radarErrors_[regionId] = e.what();
        setStatus("Radar map of region " + std::to_string(regionId) + ": " + e.what(), true);
        return nullptr;
    }
}

std::string EditorContext::mapDisplayName(const std::string& folder) const {
    const auto it = mapDisplayNames.find(tr::toLowerAscii(folder));
    return it == mapDisplayNames.end() ? std::string() : it->second;
}

std::string EditorContext::regionName(int32_t regionId) {
    if (!map || !gameData) return "";
    for (const tr::MapRegion& r : map->map.regions)
        if (r.regionId == regionId && r.displayName > 0) {
            try { return gameData->regionDisplayName(r.displayName); } catch (const std::exception&) { return ""; }
        }
    return "";
}

std::string EditorContext::regionLabel(int32_t regionId) {
    const std::string name = regionName(regionId);
    return "Region " + std::to_string(regionId) + (name.empty() ? "" : ": " + name);
}

int32_t EditorContext::radarRegionAtCamera() const {
    if (radarRegions.empty()) return -1;
    std::vector<int32_t> regions = scene ? scene->regionsAtCamera() : std::vector<int32_t>{0};
    if (std::find(regions.begin(), regions.end(), 0) == regions.end()) regions.push_back(0);
    std::sort(regions.begin(), regions.end());
    int32_t chosen = -1;
    for (int32_t id : regions)
        if (std::find(radarRegions.begin(), radarRegions.end(), id) != radarRegions.end()) chosen = id;
    return chosen;
}
