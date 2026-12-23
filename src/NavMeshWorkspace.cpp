// NavMeshWorkspace.cpp - see NavMeshWorkspace.h.
#include "Gpu.h"
#include "NavMeshWorkspace.h"

#include "ClientWorkspace.h"
#include "Json.h"
#include "MarkerColours.h"
#include "SceneView.h"
#include "gamedata.h"

#include "imgui_internal.h"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

namespace fs = std::filesystem;

namespace {

std::string utf8(const fs::path& p) {
    const auto text = p.u8string();
    return std::string(text.begin(), text.end());
}

std::string defaultOutputFolder() {
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const fs::path base = documents ? fs::u8path(documents) : fs::current_path();
    return utf8(base / "RasaEdit" / "NavMesh");
}

// The settings as "key=value;..." (setting navBuildSettings), every field by name.
struct Field {
    const char* key;
    float NavBuildSettings::*f = nullptr;
    int NavBuildSettings::*i = nullptr;
    bool NavBuildSettings::*b = nullptr;
};
const Field kFields[] = {
    {"cellSize", &NavBuildSettings::cellSize}, {"cellHeight", &NavBuildSettings::cellHeight}, {"agentHeight", &NavBuildSettings::agentHeight},
    {"agentRadius", &NavBuildSettings::agentRadius}, {"agentMaxClimb", &NavBuildSettings::agentMaxClimb},
    {"agentMaxSlope", &NavBuildSettings::agentMaxSlope}, {"tileSize", nullptr, &NavBuildSettings::tileSize},
    {"borderSize", nullptr, &NavBuildSettings::borderSize}, {"regionMinSize", nullptr, &NavBuildSettings::regionMinSize},
    {"regionMergeSize", nullptr, &NavBuildSettings::regionMergeSize}, {"edgeMaxLength", &NavBuildSettings::edgeMaxLength},
    {"edgeMaxError", &NavBuildSettings::edgeMaxError}, {"vertsPerPoly", nullptr, &NavBuildSettings::vertsPerPoly},
    {"detailSampleDistance", &NavBuildSettings::detailSampleDistance}, {"detailSampleMaxError", &NavBuildSettings::detailSampleMaxError},
    {"terrainStep", nullptr, &NavBuildSettings::terrainStep}, {"terrainMaxSlope", &NavBuildSettings::terrainMaxSlope},
    {"cutTerrainHoles", nullptr, nullptr, &NavBuildSettings::cutTerrainHoles},
    {"walkableMask", nullptr, nullptr, &NavBuildSettings::walkableMask},
    {"generatedVolumes", nullptr, nullptr, &NavBuildSettings::generatedVolumes},
    {"mapFixes", nullptr, nullptr, &NavBuildSettings::mapFixes}, {"threads", nullptr, &NavBuildSettings::threads},
};

std::string serialize(const NavBuildSettings& s) {
    std::string out;
    char value[64];
    for (const Field& f : kFields) {
        if (f.f) std::snprintf(value, sizeof value, "%g", double(s.*(f.f)));
        else if (f.i) std::snprintf(value, sizeof value, "%d", s.*(f.i));
        else std::snprintf(value, sizeof value, "%d", s.*(f.b) ? 1 : 0);
        out += std::string(f.key) + "=" + value + ";";
    }
    return out;
}

void parse(const std::string& text, NavBuildSettings& s) {
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, ';')) {
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = item.substr(0, eq);
        const double v = std::atof(item.c_str() + eq + 1);
        for (const Field& f : kFields)
            if (key == f.key) {
                if (f.f) s.*(f.f) = float(v);
                else if (f.i) s.*(f.i) = int(v);
                else s.*(f.b) = v != 0;
            }
    }
}

bool sameSettings(const NavBuildSettings& a, const NavBuildSettings& b) { return serialize(a) == serialize(b); }

// The preset a build's settings are (the map corrections' switch and the thread count aside).
int presetOf(NavBuildSettings s) {
    s.mapFixes = true;
    s.threads = 0;
    return sameSettings(s, rasaNavMeshDefaults()) ? 0 : sameSettings(s, rasaWildernessProfile()) ? 1 : sameSettings(s, rasaFineProfile()) ? 2 : 3;
}

bool sameStrokes(const std::vector<NavBrushStroke>& a, const std::vector<NavBrushStroke>& b) {
    if (a.size() != b.size()) return false;
    for (size_t k = 0; k < a.size(); ++k) {
        if (a[k].erase != b[k].erase || a[k].radius != b[k].radius || a[k].height != b[k].height || a[k].dabs.size() != b[k].dabs.size()) return false;
        for (size_t d = 0; d < a[k].dabs.size(); ++d)
            if (a[k].dabs[d].x != b[k].dabs[d].x || a[k].dabs[d].y != b[k].dabs[d].y || a[k].dabs[d].z != b[k].dabs[d].z) return false;
    }
    return true;
}

ImVec4 colour(const Vec4f& c) { return ImVec4(c.x, c.y, c.z, 1.0f); }
const Vec4f kPath{1.0f, 0.95f, 0.2f, 1};               // the path test's route

}  // namespace

NavMeshWorkspace::NavMeshWorkspace(EditorContext& ctx) : Workspace(ctx) {
    parse(ctx_.setting("navBuildSettings"), settings);
    preset_ = presetOf(settings);
    std::snprintf(folder_, sizeof folder_, "%s", outputFolder().c_str());
}

NavMeshWorkspace::~NavMeshWorkspace() = default;

std::string NavMeshWorkspace::outputFolder() const {
    const std::string folder = ctx_.setting("navMeshOutputFolder");
    return folder.empty() ? defaultOutputFolder() : folder;
}

void NavMeshWorkspace::saveSettings() { ctx_.setSetting("navBuildSettings", serialize(settings)); }

void NavMeshWorkspace::buildDefaultLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID left = 0, leftBottom = 0, centre = 0, right = 0, rightBottom = 0;
    ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Left, 0.18f, &left, &centre);
    ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.55f, &leftBottom, &left);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.30f, &right, &centre);
    ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.45f, &rightBottom, &right);
    ImGui::DockBuilderDockWindow("Game###Nav.Game", left);
    ImGui::DockBuilderDockWindow("Maps###Nav.Maps", left);
    ImGui::DockBuilderDockWindow("Exclusions###Nav.Exclusions", leftBottom);
    ImGui::DockBuilderDockWindow("Brush###Nav.Brush", leftBottom);
    ImGui::DockBuilderDockWindow("Viewport###Nav.Viewport", centre);      // first docked = the visible tab
    ImGui::DockBuilderDockWindow("Overview###Nav.Overview", centre);
    ImGui::DockBuilderDockWindow("Build###Nav.Build", right);
    ImGui::DockBuilderDockWindow("Result###Nav.Result", rightBottom);
    ImGui::DockBuilderDockWindow("Path test###Nav.Path", rightBottom);
    ImGui::DockBuilderFinish(dockspace);
}

void NavMeshWorkspace::onGameOpened() { onMapLoaded(); }

void NavMeshWorkspace::onMapLoaded() {
    build_.reset();                                    // joins a running build (it reads the old map's terrain)
    result_.reset();
    builtQuery_.reset();
    serverQuery_.reset();
    serverQueryPath_.clear();
    serverQueryError_.clear();
    input_.reset();
    saveMessage_.clear();
    selection_ = Selection{};
    if (ctx_.scene) ctx_.scene->setBuiltNavMesh(nullptr);
    clearPaths();
    excluded.clear();
    overview_.onMapLoaded(ctx_);
    builtExcluded_.clear();
    exclusionsStatus_.clear();
    strokes.clear();
    builtStrokes_.clear();
    redoStrokes_.clear();
    pendingTiles_.clear();
    current_ = NavBrushStroke{};
    strokesStatus_.clear();
    mapFixes = rasanet::NavMapFixes{};
    if (ctx_.map) {
        mapFixes = rasanet::navMapFixes(rasanet::findSource(ctx_.setting("rasaNetSource"), ctx_.setting("database")), ctx_.map->name);
        const std::string path = exclusionsFile(outputFolder());
        std::error_code ec;
        if (fs::is_regular_file(fs::u8path(path), ec)) loadExclusions(path, exclusionsStatus_);
        else exclusionsStatus_ = "No exclusions saved for this map (" + path + ").";
        const std::string paint = strokesFile(outputFolder());
        if (fs::is_regular_file(fs::u8path(paint), ec)) loadStrokes(paint, strokesStatus_);
        else strokesStatus_ = "No brush strokes saved for this map (" + paint + ").";
    }
    exclusionsChanged();
}

bool NavMeshWorkspace::isExcluded(size_t entityIndex) const {
    return ctx_.map && entityIndex < ctx_.map->map.entities.size() && excluded.count(ctx_.map->map.entities[entityIndex].entityId) != 0;
}

void NavMeshWorkspace::setExcluded(size_t entityIndex, bool on) {
    if (!ctx_.map || entityIndex >= ctx_.map->map.entities.size()) return;
    const uint64_t id = ctx_.map->map.entities[entityIndex].entityId;
    if (on) excluded.insert(id);
    else excluded.erase(id);
    exclusionsChanged();
}

void NavMeshWorkspace::exclusionsChanged() {
    excludedIndices_.clear();
    if (!ctx_.map) return;
    for (size_t k = 0; k < ctx_.map->map.entities.size(); ++k)
        if (excluded.count(ctx_.map->map.entities[k].entityId)) excludedIndices_.insert(k);
}

std::string NavMeshWorkspace::exclusionsFile(const std::string& folder) const {
    return ctx_.map ? utf8(fs::u8path(folder) / (tr::toLowerAscii(ctx_.map->name) + ".navexclude.json")) : std::string();
}

// { "format": "RasaEdit navmesh exclusions", "version": 1, "map": ..., "meaning": ..., "excluded": [ { "entityId": "<decimal, as a
// string: 64-bit ids do not survive a JSON number>", "classId", "className", "mesh", "position": [x, y, z] } ... ] } - the entities in
// map order.
std::string NavMeshWorkspace::exclusionsJson(const std::set<uint64_t>& ids) const {
    JsonValue root = jsonObject();
    root.members.emplace_back("format", jsonString("RasaEdit navmesh exclusions"));
    root.members.emplace_back("version", jsonInteger(1));
    root.members.emplace_back("map", jsonString(ctx_.map ? ctx_.map->name : std::string()));
    root.members.emplace_back("meaning", jsonString("These map entities' collision is in the navmesh as obstacles: never walkable, creatures path "
                                                    "around them, not over them."));
    JsonValue list = jsonArray();
    if (ctx_.map)
        for (const tr::MapEntity& e : ctx_.map->map.entities) {
            if (!ids.count(e.entityId)) continue;
            JsonValue item = jsonObject();
            item.members.emplace_back("entityId", jsonString(std::to_string(e.entityId)));
            item.members.emplace_back("classId", jsonInteger(e.classId));
            item.members.emplace_back("className", jsonString(ctx_.classInfo(e.classId).name));
            item.members.emplace_back("mesh", jsonString(ctx_.gameData ? ctx_.gameData->classMeshName(e.classId) : std::string()));
            JsonValue position = jsonArray();
            for (float v : {e.location.x, e.location.y, e.location.z}) position.items.push_back(jsonNumber(v));
            item.members.emplace_back("position", position);
            list.items.push_back(item);
        }
    root.members.emplace_back("excluded", list);
    return writeJson(root);
}

bool NavMeshWorkspace::loadExclusions(const std::string& path, std::string& message) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    std::string error;
    if (!parseJson(text, root, error)) {
        message = "Could not read " + path + ": " + error;
        return false;
    }
    const JsonValue* list = root.member("excluded");
    if (!list || !list->isArray()) {
        message = path + " has no \"excluded\" list.";
        return false;
    }
    std::set<uint64_t> ids;
    for (const JsonValue& item : list->items) {
        const JsonValue* id = item.member("entityId");
        if (id && id->isString()) {
            try { ids.insert(std::stoull(id->text)); } catch (const std::exception&) {}
        }
    }
    size_t found = 0;
    if (ctx_.map)
        for (const tr::MapEntity& e : ctx_.map->map.entities) found += ids.count(e.entityId);
    excluded = ids;
    char text2[512];
    std::snprintf(text2, sizeof text2, "Read %zu exclusions from %s%s", ids.size(), path.c_str(),
                  found == ids.size() ? "." : (" - " + std::to_string(ids.size() - found) + " name entities this map no longer has.").c_str());
    message = text2;
    return true;
}

std::string NavMeshWorkspace::strokesFile(const std::string& folder) const {
    return ctx_.map ? utf8(fs::u8path(folder) / (tr::toLowerAscii(ctx_.map->name) + ".navpaint.json")) : std::string();
}

// { "format": "RasaEdit navmesh brush strokes", "version": 1, "map", "meaning", "strokes": [ { "mode": "paint" | "erase", "radius",
// "height", "dabs": [[x, y, z], ...] } ... ] } - in the order they apply (a later stroke wins where they overlap).
std::string NavMeshWorkspace::strokesJson(const std::vector<NavBrushStroke>& list) const {
    JsonValue root = jsonObject();
    root.members.emplace_back("format", jsonString("RasaEdit navmesh brush strokes"));
    root.members.emplace_back("version", jsonInteger(1));
    root.members.emplace_back("map", jsonString(ctx_.map ? ctx_.map->name : std::string()));
    root.members.emplace_back("meaning", jsonString("Painted / erased by hand in RasaEdit's Navmesh workspace, in order: each dab is a vertical "
                                                    "cylinder (radius across, height up and down from the dab's point). Erase removes the "
                                                    "walkable surface inside it; paint makes the surfaces inside it walkable where a creature has "
                                                    "head room."));
    JsonValue items = jsonArray();
    for (const NavBrushStroke& st : list) {
        JsonValue item = jsonObject();
        item.members.emplace_back("mode", jsonString(st.erase ? "erase" : "paint"));
        item.members.emplace_back("radius", jsonNumber(st.radius));
        item.members.emplace_back("height", jsonNumber(st.height));
        JsonValue dabs = jsonArray();
        for (const tr::Vec3& d : st.dabs) {
            JsonValue p = jsonArray();
            for (float v : {d.x, d.y, d.z}) p.items.push_back(jsonNumber(v));
            dabs.items.push_back(p);
        }
        item.members.emplace_back("dabs", dabs);
        items.items.push_back(item);
    }
    root.members.emplace_back("strokes", items);
    return writeJson(root);
}

bool NavMeshWorkspace::loadStrokes(const std::string& path, std::string& message) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    std::string error;
    if (!parseJson(text, root, error)) {
        message = "Could not read " + path + ": " + error;
        return false;
    }
    const JsonValue* list = root.member("strokes");
    if (!list || !list->isArray()) {
        message = path + " has no \"strokes\" list.";
        return false;
    }
    std::vector<NavBrushStroke> read;
    for (const JsonValue& item : list->items) {
        NavBrushStroke st;
        const JsonValue* mode = item.member("mode");
        st.erase = mode && mode->isString() && mode->text == "erase";
        if (const JsonValue* v = item.member("radius")) st.radius = float(v->number());
        if (const JsonValue* v = item.member("height")) st.height = float(v->number());
        if (const JsonValue* dabs = item.member("dabs"); dabs && dabs->isArray())
            for (const JsonValue& d : dabs->items)
                if (d.isArray() && d.items.size() == 3)
                    st.dabs.push_back(tr::Vec3{float(d.items[0].number()), float(d.items[1].number()), float(d.items[2].number())});
        if (st.radius > 0 && !st.dabs.empty()) read.push_back(std::move(st));
    }
    strokes = std::move(read);
    redoStrokes_.clear();
    message = "Read " + std::to_string(strokes.size()) + " brush strokes from " + path + ".";
    return true;
}

std::set<int> NavMeshWorkspace::tilesOf(const NavBrushStroke& stroke) const {
    return input_ ? tilesTouched(navTileGrid(*input_, builtSettings_), stroke) : std::set<int>{};
}

void NavMeshWorkspace::patchTiles(const std::set<int>& tiles) {
    if (!hasResult() && !build_) return;               // nothing built yet: the next build takes the strokes
    pendingTiles_.insert(tiles.begin(), tiles.end());
    startPendingPatch();
}

void NavMeshWorkspace::startPendingPatch() {
    if (build_ || pendingTiles_.empty() || !hasResult() || !input_ || !ctx_.map) return;
    builtStrokes_ = strokes;
    build_ = std::make_unique<NavMeshBuild>(input_, builtSettings_, ctx_.map->hasTerrain ? &ctx_.map->terrain : nullptr, strokes, *result_,
                                            pendingTiles_);
    pendingTiles_.clear();
    patching_ = true;
    saveMessage_.clear();
}

void NavMeshWorkspace::addStroke(NavBrushStroke stroke) {
    if (stroke.dabs.empty()) return;
    const std::set<int> tiles = tilesOf(stroke);
    strokes.push_back(std::move(stroke));
    redoStrokes_.clear();
    patchTiles(tiles);
}

void NavMeshWorkspace::undoStroke() {
    if (strokes.empty()) return;
    const std::set<int> tiles = tilesOf(strokes.back());
    redoStrokes_.push_back(std::move(strokes.back()));
    strokes.pop_back();
    patchTiles(tiles);
}

void NavMeshWorkspace::redoStroke() {
    if (redoStrokes_.empty()) return;
    const std::set<int> tiles = tilesOf(redoStrokes_.back());
    strokes.push_back(std::move(redoStrokes_.back()));
    redoStrokes_.pop_back();
    patchTiles(tiles);
}

void NavMeshWorkspace::clearStrokes() {
    std::set<int> tiles;
    for (const NavBrushStroke& st : strokes) {
        const std::set<int> t = tilesOf(st);
        tiles.insert(t.begin(), t.end());
    }
    strokes.clear();
    redoStrokes_.clear();
    patchTiles(tiles);
}

void NavMeshWorkspace::BrushHook::dab(const tr::Vec3& point) {
    NavBrushStroke& st = w.current_;
    if (st.dabs.empty()) {
        st.erase = w.tool == 2;
        st.radius = w.brushRadius;
        st.height = w.brushHeight;
    } else {
        const tr::Vec3& last = st.dabs.back();
        const float dx = point.x - last.x, dz = point.z - last.z;
        if (dx * dx + dz * dz < (st.radius * 0.4f) * (st.radius * 0.4f) && std::fabs(point.y - last.y) < st.height * 0.5f) return;
    }
    st.dabs.push_back(point);
}

void NavMeshWorkspace::BrushHook::endStroke() {
    NavBrushStroke st = std::move(w.current_);
    w.current_ = NavBrushStroke{};
    w.addStroke(std::move(st));
}

void NavMeshWorkspace::drawEditMenu() {
    if (ImGui::MenuItem("Undo brush stroke", "Ctrl+Z", false, !strokes.empty())) undoStroke();
    if (ImGui::MenuItem("Redo brush stroke", "Ctrl+Y", false, !redoStrokes_.empty())) redoStroke();
}

void NavMeshWorkspace::handleShortcuts() {
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, ImGuiInputFlags_RouteGlobal)) undoStroke();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y, ImGuiInputFlags_RouteGlobal) ||
        ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z, ImGuiInputFlags_RouteGlobal))
        redoStroke();
}

const NavQuery* NavMeshWorkspace::serverQuery() {
    const std::string path = ctx_.scene ? ctx_.scene->navMeshPath() : std::string();
    if (path != serverQueryPath_) {
        serverQuery_.reset();
        serverQueryError_.clear();
        serverQueryPath_ = path;
        std::error_code ec;
        if (path.empty()) serverQueryError_ = "the Rasa.NET navmesh folder was not found (setting navMeshFolder)";
        else if (!fs::is_regular_file(fs::u8path(path), ec)) serverQueryError_ = "no server navmesh for this map (" + path + ")";
        else {
            try {
                serverQuery_ = std::make_unique<NavQuery>(tr::readNavMeshFile(path));
                if (!serverQuery_->valid()) serverQueryError_ = serverQuery_->error();
            } catch (const std::exception& e) {
                serverQueryError_ = std::string("could not read ") + path + ": " + e.what();
            }
        }
    }
    return serverQuery_ && serverQuery_->valid() ? serverQuery_.get() : nullptr;
}

void NavMeshWorkspace::clearPaths() {
    builtPath = PathResult{};
    serverPath = PathResult{};
    if (ctx_.scene) ctx_.scene->setNavPaths({}, {});
}

void NavMeshWorkspace::startBuild() {
    if (!ctx_.map || !ctx_.gameData || !ctx_.assets || build_) return;
    std::vector<std::string> meshes;
    meshes.reserve(ctx_.map->map.entities.size());
    for (const tr::MapEntity& e : ctx_.map->map.entities) meshes.push_back(ctx_.gameData->classMeshName(e.classId));
    // The corrections' fine tiles are numbered on Rasa.NavMesh's tile grid: its origin from the server's .nav, when there is one.
    const NavBuildSettings used = settingsForMap(settings, &mapFixes);
    tr::Vec3 origin;
    bool haveOrigin = false;
    if (settings.mapFixes && !mapFixes.fineTiles.empty() && ctx_.scene) {
        std::error_code ec;
        const std::string path = ctx_.scene->navMeshPath();
        if (!path.empty() && fs::is_regular_file(fs::u8path(path), ec)) {
            try {
                origin = tr::readNavMeshFile(path).origin;
                haveOrigin = true;
            } catch (const std::exception&) {}
        }
    }
    input_ = std::make_shared<const NavInput>(gatherNavInput(*ctx_.map, meshes, *ctx_.assets, used, excluded, &mapFixes, haveOrigin ? &origin : nullptr));
    builtSettings_ = used;
    builtExcluded_ = excluded;
    builtStrokes_ = strokes;
    pendingTiles_.clear();                              // the whole build takes every stroke
    patching_ = false;
    build_ = std::make_unique<NavMeshBuild>(input_, builtSettings_, ctx_.map->hasTerrain ? &ctx_.map->terrain : nullptr, strokes);
    saveMessage_.clear();
}

void NavMeshWorkspace::pollBuild() {
    if (!build_ || !build_->done()) return;
    if (patching_ && !build_->result().ok && result_ && result_->ok) {
        ctx_.setStatus("Brush not applied: " + build_->result().error, true);   // a failed or cancelled patch: the result stays
        build_.reset();
        patching_ = false;
        return;
    }
    patching_ = false;
    result_ = std::make_unique<NavMeshBuild::Result>(std::move(build_->result()));
    build_.reset();
    builtQuery_.reset();
    if (result_->ok) {
        builtQuery_ = std::make_unique<NavQuery>(result_->mesh);
        if (ctx_.scene) ctx_.scene->setBuiltNavMesh(&result_->mesh);
        char text[200];
        if (result_->tilesRebuilt)
            std::snprintf(text, sizeof text, "Brush applied: %zu tiles built again, %zu polygons in all (not saved yet).", result_->tilesRebuilt,
                          result_->polygons);
        else
            std::snprintf(text, sizeof text, "Navmesh built: %zu tiles, %zu polygons in %.1f s (not saved yet).", result_->tilesWithPolys,
                          result_->polygons, result_->seconds);
        ctx_.setStatus(text, false);
        if (builtPath.found) runPaths();
    } else {
        if (ctx_.scene) ctx_.scene->setBuiltNavMesh(nullptr);
        ctx_.setStatus("Navmesh build failed: " + result_->error, true);
    }
    startPendingPatch();                                // strokes finished while it ran
}

bool NavMeshWorkspace::save(const std::string& folder, std::string& message) {
    if (!hasResult() || !ctx_.map || !input_) {
        message = "Build a navmesh first.";
        return false;
    }
    if (build_ || !pendingTiles_.empty()) {
        message = "Wait for the build to finish.";
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::u8path(folder), ec);
    if (ec) {
        message = "Cannot make " + folder + ": " + ec.message();
        return false;
    }
    const std::string name = tr::toLowerAscii(ctx_.map->name);
    const std::string navPath = utf8(fs::u8path(folder) / (name + ".nav")), coverPath = utf8(fs::u8path(folder) / (name + ".cover"));
    const std::string excludePath = exclusionsFile(folder);
    const std::string json = exclusionsJson(builtExcluded_);
    const std::string paintPath = strokesFile(folder), paintJson = strokesJson(builtStrokes_);
    const std::vector<uint8_t> nav = tr::writeNavMesh(result_->mesh);
    const std::vector<uint8_t> cover = buildCoverFile(*input_, ctx_.map->hasTerrain ? &ctx_.map->terrain : nullptr, builtSettings_);
    std::string error;
    if (!ClientWorkspace::writeFileWithBackup(navPath, tr::Bytes(nav.begin(), nav.end()), error) ||
        !ClientWorkspace::writeFileWithBackup(coverPath, tr::Bytes(cover.begin(), cover.end()), error) ||
        !ClientWorkspace::writeFileWithBackup(excludePath, tr::Bytes(json.begin(), json.end()), error) ||
        !ClientWorkspace::writeFileWithBackup(paintPath, tr::Bytes(paintJson.begin(), paintJson.end()), error)) {
        message = error;
        return false;
    }
    char text[512];
    std::snprintf(text, sizeof text, "Wrote %s (%zu KB), %s (%zu KB), %s (%zu exclusions) and %s (%zu brush strokes).", navPath.c_str(),
                  nav.size() / 1024, coverPath.c_str(), cover.size() / 1024, excludePath.c_str(), builtExcluded_.size(), paintPath.c_str(),
                  builtStrokes_.size());
    message = text;
    return true;
}

void NavMeshWorkspace::runPaths() {
    const tr::Vec3 a{pathStart[0], pathStart[1], pathStart[2]}, b{pathEnd[0], pathEnd[1], pathEnd[2]};
    auto run = [&](const NavQuery* q, PathResult& out, const char* missing) {
        out = PathResult{};
        if (!q || !q->valid()) {
            out.text = missing;
            return;
        }
        if (!q->findPath(a, b, out.corners, out.complete, out.polygons)) {
            out.text = "no path: an end is not within 4 m sideways / 8 m up or down of the mesh";
            return;
        }
        out.found = true;
        for (size_t k = 1; k < out.corners.size(); ++k) {
            const float dx = out.corners[k].x - out.corners[k - 1].x, dy = out.corners[k].y - out.corners[k - 1].y, dz = out.corners[k].z - out.corners[k - 1].z;
            out.length += std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        char text[200];
        const tr::Vec3& e = out.corners.back();
        std::snprintf(text, sizeof text, "%s, %d polygons, %zu corners, %.1f m; ends at %.1f %.1f %.1f", out.complete ? "complete" : "PARTIAL (stops short)",
                      out.polygons, out.corners.size(), out.length, e.x, e.y, e.z);
        out.text = text;
    };
    run(builtQuery_.get(), builtPath, "build a navmesh first");
    if (compareServer) {
        const NavQuery* server = serverQuery();
        run(server, serverPath, server ? "" : serverQueryError_.c_str());
    } else {
        serverPath = PathResult{};
    }
    if (ctx_.scene) ctx_.scene->setNavPaths({builtPath.corners, serverPath.corners}, {kPath, markerColour::navPathCompare});
}

void NavMeshWorkspace::drawPanels() {
    // Preview hook: RASAEDIT_NAVBUILD=x,y,z,x,y,z builds the open map's navmesh once, then runs that path test and looks at its start.
    if (const char* hook = std::getenv("RASAEDIT_NAVBUILD"); hook && *hook && ctx_.map && ctx_.scene) {
        static int stage = 0;
        if (stage == 0 && !build_) {
            std::sscanf(hook, "%f,%f,%f,%f,%f,%f", &pathStart[0], &pathStart[1], &pathStart[2], &pathEnd[0], &pathEnd[1], &pathEnd[2]);
            if (const char* list = std::getenv("RASAEDIT_NAVEXCLUDE")) {     // entity indices to exclude first; the last one is selected
                std::stringstream in(list);
                std::string item;
                while (std::getline(in, item, ',')) {
                    setExcluded(size_t(std::atoll(item.c_str())), true);
                    selection_ = Selection{SelectionKind::MapEntity, size_t(std::atoll(item.c_str()))};
                }
            }
            startBuild();
            stage = 1;
        } else if (stage == 1 && !build_ && result_) {
            // RASAEDIT_NAVBRUSH=<paint|erase>,radius,height,x,y,z[,x,y,z...];...: strokes painted after the build (the tool is left on
            // the last one's).
            if (const char* brush = std::getenv("RASAEDIT_NAVBRUSH")) {
                std::stringstream list(brush);
                std::string item;
                while (std::getline(list, item, ';')) {
                    std::stringstream fields(item);
                    std::string mode, v;
                    std::getline(fields, mode, ',');
                    std::vector<float> values;
                    while (std::getline(fields, v, ',')) values.push_back(float(std::atof(v.c_str())));
                    if (values.size() < 5 || (values.size() - 2) % 3 != 0) continue;
                    NavBrushStroke st;
                    st.erase = mode == "erase";
                    st.radius = brushRadius = values[0];
                    st.height = brushHeight = values[1];
                    for (size_t k = 2; k + 2 < values.size(); k += 3) st.dabs.push_back(tr::Vec3{values[k], values[k + 1], values[k + 2]});
                    tool = st.erase ? 2 : 1;
                    addStroke(st);
                }
            }
            if (const char* compare = std::getenv("RASAEDIT_NAVCOMPARE"); compare && *compare == '1') compareServer = true;
            runPaths();
            viewport_.goTo(ctx_, tr::Vec3{pathStart[0], pathStart[1], pathStart[2]}, 30.0f);
            stage = 2;
        }
    }
    pollBuild();
    drawGamePanel(ctx_, "Game###Nav.Game");
    maps_.draw(ctx_, "Maps###Nav.Maps");
    drawBuildPanel();
    drawResultPanel();
    drawPathPanel();
    drawExclusionsPanel();
    drawBrushPanel();
    // The map from above (radar / relief, the camera's arrow; a double-click flies the 3D view there or to a map entity, which a click
    // selects - for the exclusions as in the viewport).
    OverviewLayers layers;
    layers.selection = &selection_;
    layers.selectEntities = true;
    layers.position = [this](const Selection& s, tr::Vec3& p) {
        if (s.kind != SelectionKind::MapEntity || !ctx_.map || s.index >= ctx_.map->map.entities.size()) return false;
        p = ctx_.map->map.entities[s.index].location;
        return true;
    };
    layers.showInViewport = [this](const Selection& s) { viewport_.focusOn(ctx_, s); };
    overview_.draw(ctx_, "Overview###Nav.Overview", layers);
    viewport_.brush = &brushHook_;
    viewport_.draw(ctx_, "Viewport###Nav.Viewport", selection_, true, false, nullptr);    // a click selects a map entity      // drawn last (see Workspace)
}

void NavMeshWorkspace::renderViewport(gpu::CommandBuffer* commands) {
    if (!ctx_.scene) return;
    ctx_.scene->showBuiltNavMesh = showBuilt_;
    ctx_.scene->navExcludedEntities = showExclusionMarks_ ? &excludedIndices_ : nullptr;
    viewport_.showServerNavMesh = compareServer;       // Rasa.NET's navmesh, in the comparison colours
    ctx_.scene->navMeshGround = markerColour::navMeshCompare;
    ctx_.scene->navMeshUnderground = markerColour::navMeshCompareUnderground;
    viewport_.render(ctx_, commands, selection_);
    ctx_.scene->showBuiltNavMesh = false;              // the other workspaces share the scene
    ctx_.scene->navExcludedEntities = nullptr;
    ctx_.scene->showNavMesh = false;
    ctx_.scene->navMeshGround = markerColour::navMesh;
    ctx_.scene->navMeshUnderground = markerColour::navMeshUnderground;
}

void NavMeshWorkspace::drawBuildPanel() {
    if (!ImGui::Begin("Build###Nav.Build")) { ImGui::End(); return; }
    if (!ctx_.map) {
        ImGui::TextDisabled("Select a map.");
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Builds %s's navmesh from what the client collides with: the terrain (holes cut out), the map entities' walkable "
                       "surfaces placed as the client places them, and the generated collision volumes.", ctx_.map->name.c_str());
    const char* presets[] = {"Rasa.NavMesh defaults", "Rasa.NavMesh wilderness-horizontal-v1", "Rasa.NavMesh fine grid", "Custom"};
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##preset", &preset_, presets, 4)) {
        const int threads = settings.threads;
        const bool fixes = settings.mapFixes;
        if (preset_ == 0) settings = rasaNavMeshDefaults();
        if (preset_ == 1) settings = rasaWildernessProfile();
        if (preset_ == 2) settings = rasaFineProfile();
        settings.threads = threads;
        settings.mapFixes = fixes;
        saveSettings();
    }
    ImGui::SetItemTooltip("Rasa.NavMesh's BuildSettings: its defaults (every map), the profile it offers for Concordia Wilderness "
                          "(--profile wilderness-horizontal-v1: 0.2 m cells, 256-cell tiles), or the fine grid it uses where a map's passages "
                          "break apart (0.2 m cells, short edges).");
    bool changed = false;
    ImGui::BeginDisabled(build_ != nullptr);
    changed |= ImGui::Checkbox("Rasa.NET's corrections for this map", &settings.mapFixes);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Rasa.NavMesh corrects some maps where the ordinary build leaves parts no path joins (its MapNavFixes.cs, read\n"
                          "from the Rasa.NET source): a finer grid for the map or some tiles, terrain left out over tunnel mouths, and links.");
    if (!mapFixes.error.empty()) ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "%s", mapFixes.error.c_str());
    else if (mapFixes.source.empty()) ImGui::TextDisabled("No corrections read: the Rasa.NET source was not found, or is an older one.");
    else if (!mapFixes.found) ImGui::TextDisabled("This map has none.");
    else
        ImGui::TextDisabled("%s%zu fine tiles, %zu terrain cuts, %zu links", mapFixes.fine ? "the whole map on the fine grid, " : "",
                            mapFixes.fineTiles.size(), mapFixes.terrainCuts.size(), mapFixes.offMeshLinks.size());
    const float width = ImGui::GetFontSize() * 7;
    auto real = [&](const char* label, float& v, float speed, float lo, float hi, const char* format, const char* tip) {
        ImGui::SetNextItemWidth(width);
        changed |= ImGui::DragFloat(label, &v, speed, lo, hi, format, ImGuiSliderFlags_AlwaysClamp);
        if (tip) ImGui::SetItemTooltip("%s", tip);
    };
    auto integer = [&](const char* label, int& v, int lo, int hi, const char* tip) {
        ImGui::SetNextItemWidth(width);
        changed |= ImGui::DragInt(label, &v, 0.2f, lo, hi, "%d", ImGuiSliderFlags_AlwaysClamp);
        if (tip) ImGui::SetItemTooltip("%s", tip);
    };
    ImGui::BeginDisabled(build_ != nullptr);
    ImGui::SeparatorText("Agent");
    real("Height (m)", settings.agentHeight, 0.05f, 0.1f, 10.0f, "%.2f", "Head room the creature needs.");
    real("Radius (m)", settings.agentRadius, 0.01f, 0.0f, 5.0f, "%.2f", "How far walkable surface keeps from walls and edges (Recast erodes by it).");
    real("Max climb (m)", settings.agentMaxClimb, 0.01f, 0.0f, 5.0f, "%.2f", "The highest step walked up or down.");
    real("Max slope (deg)", settings.agentMaxSlope, 0.5f, 0.0f, 89.0f, "%.1f", "Steeper triangles are not walkable.");
    ImGui::SeparatorText("Voxels");
    real("Cell size (m)", settings.cellSize, 0.01f, 0.05f, 2.0f, "%.2f", "The grid's resolution across. 0.2 m keeps lumpy floors that 0.4 m drops "
                                                                         "(Velon Hollow's escort route); builds take ~4 times longer.");
    real("Cell height (m)", settings.cellHeight, 0.01f, 0.05f, 2.0f, "%.2f", nullptr);
    integer("Tile size (cells)", settings.tileSize, 16, 1024, "Tiles are this many cells across (128 x 0.4 m = 51.2 m).");
    bool autoBorder = settings.borderSize < 0;
    if (ImGui::Checkbox("Border from the radius", &autoBorder)) {
        settings.borderSize = autoBorder ? -1 : int(std::ceil(settings.agentRadius / settings.cellSize)) + 3;
        changed = true;
    }
    if (!autoBorder) integer("Border (cells)", settings.borderSize, 0, 64, "At least 3 + radius / cell size.");
    ImGui::SeparatorText("Regions and polygons");
    integer("Region min size", settings.regionMinSize, 0, 150, "Islands smaller than this many cells squared are dropped.");
    integer("Region merge size", settings.regionMergeSize, 0, 150, "Regions smaller than this many cells squared merge into neighbours.");
    real("Edge max length (m)", settings.edgeMaxLength, 0.1f, 0.0f, 100.0f, "%.1f", nullptr);
    real("Edge max error (cells)", settings.edgeMaxError, 0.05f, 0.1f, 5.0f, "%.2f", nullptr);
    integer("Vertices per polygon", settings.vertsPerPoly, 3, 6, nullptr);
    real("Detail sample distance", settings.detailSampleDistance, 0.1f, 0.0f, 32.0f, "%.1f", "In cells; below 0.9 no height detail is sampled.");
    real("Detail max error", settings.detailSampleMaxError, 0.05f, 0.0f, 16.0f, "%.2f", "In cell heights.");
    ImGui::SeparatorText("Input");
    integer("Terrain step (samples)", settings.terrainStep, 1, 8, "Terrain triangles every this many 1 m samples (Rasa.NavMesh: 2).");
    real("Terrain max slope (deg)", settings.terrainMaxSlope, 0.5f, 0.0f, 90.0f, "%.1f", "Steeper terrain triangles are not fed at all (Rasa.NavMesh's rule).");
    changed |= ImGui::Checkbox("Cut terrain holes", &settings.cutTerrainHoles);
    ImGui::SetItemTooltip("Leave out terrain quads holding a hole sample (flag 0 clear: cave mouths, the openings over caves). Rasa.NavMesh "
                          "feeds them as ground, which lays sheets over cave maps.");
    changed |= ImGui::Checkbox("Terrain walkable mask", &settings.walkableMask);
    ImGui::SetItemTooltip("Feed terrain quads holding an unwalkable sample (the terrain's m_bWalkable flag clear, painted by the level "
                          "designers) as obstacles: solid, never walked on. Not in Rasa.NavMesh. The viewport's Layers > \"Walkable mask\" "
                          "shows the flag.");
    changed |= ImGui::Checkbox("Generated collision volumes", &settings.generatedVolumes);
    ImGui::SetItemTooltip("The .map's generated ABVs (boxes, cylinders, capsules, spheres), which the client collides with.");
    integer("Threads (0 = all)", settings.threads, 0, 256, nullptr);
    ImGui::EndDisabled();
    if (changed) {
        preset_ = presetOf(settings);
        saveSettings();
    }
    ImGui::Separator();
    if (build_) {
        const int total = std::max(1, build_->tilesTotal());
        char overlay[64];
        std::snprintf(overlay, sizeof overlay, "%d / %d tiles", build_->tilesDone(), build_->tilesTotal());
        ImGui::ProgressBar(float(build_->tilesDone()) / float(total), ImVec2(-FLT_MIN, 0), overlay);
        if (ImGui::Button("Cancel")) build_->cancel();
    } else if (ImGui::Button("Build navmesh")) {
        startBuild();
    }
    if (input_) {
        const NavInput& in = *input_;
        if (in.excludedEntities) {
            ImGui::TextDisabled("Input: %zu excluded entities - %zu cut out by %zu footprint triangles, %zu obstacle triangles (never walkable)",
                                in.excludedEntities, in.cutEntities, in.cutTriangles.size() / 9, in.obstacleTriangles);
            if (!in.excludedWithoutSolid.empty())
                ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "       %zu excluded entities have nothing solid to cut (effect pieces only, or no model)",
                                   in.excludedWithoutSolid.size());
        }
        ImGui::TextDisabled("Input: terrain %zu triangles (%zu steep quads left out, %zu hole quads cut, %zu unwalkable quads as obstacles)",
                            in.terrainTriangles, in.steepTerrainQuads, in.holeQuads, in.unwalkableQuads);
        if (in.terrainCutTriangles || !in.fineRects.empty() || !in.offMeshLinks.empty())
            ImGui::TextDisabled("       corrections: %zu terrain triangles left out, %zu fine tiles, %zu links", in.terrainCutTriangles, in.fineRects.size(),
                                in.offMeshLinks.size());
        ImGui::TextDisabled("       surfaces %zu triangles on %zu entities, %zu generated volumes (%zu triangles)", in.surfaceTriangles,
                            in.entitiesWithSurfaces, in.volumes, in.volumeTriangles);
        if (in.unnamedSurfaceBones || in.entitiesIgnored)
            ImGui::TextDisabled("       left out as the client does: %zu surfaces on bones without WSName, %zu entities flagged to ignore theirs",
                                in.unnamedSurfaceBones, in.entitiesIgnored);
    }
    ImGui::End();
}

void NavMeshWorkspace::drawResultPanel() {
    if (!ImGui::Begin("Result###Nav.Result")) { ImGui::End(); return; }
    ImGui::Checkbox("Show the built navmesh", &showBuilt_);
    ImGui::SameLine();
    ImGui::TextColored(colour(markerColour::navMesh), "ground");
    ImGui::SameLine();
    ImGui::TextColored(colour(markerColour::navMeshUnderground), "underground");
    if (ImGui::Checkbox("Compare with the server's navmesh", &compareServer)) {
        if (compareServer && ctx_.scene) ctx_.scene->loadNavMesh();
        if (builtPath.found || serverPath.found) runPaths();
    }
    ImGui::SetItemTooltip("Draws Rasa.NET's own navmesh for this map (<Rasa.NET>/navmesh/<map>.nav, or the folder in the setting\n"
                          "navMeshFolder) over the built one, and runs the path test on both.");
    if (compareServer) {
        ImGui::SameLine();
        ImGui::TextColored(colour(markerColour::navMeshCompare), "ground");
        ImGui::SameLine();
        ImGui::TextColored(colour(markerColour::navMeshCompareUnderground), "underground");
        if (ctx_.scene) ImGui::TextDisabled("Server: %s", ctx_.scene->navMeshStatus().c_str());
    }
    ImGui::SeparatorText("Built");
    if (!result_) ImGui::TextDisabled("Nothing built for this map yet.");
    else if (!result_->ok) ImGui::TextColored(ImVec4(1, 0.45f, 0.4f, 1), "Failed: %s", result_->error.c_str());
    else {
        const NavMeshBuild::Result& r = *result_;
        ImGui::Text("%zu tiles with polygons (of %zu x %zu), %zu polygons (%zu underground), %.1f s", r.tilesWithPolys, r.tilesX, r.tilesZ, r.polygons,
                    r.underground, r.seconds);
        if (r.fineTiles || r.links) ImGui::Text("Rasa.NET's corrections: %zu tiles on the fine grid, %zu links.", r.fineTiles, r.links);
        if (r.failedTiles) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "%zu tiles failed in Recast (left out).", r.failedTiles);
        ImGui::Text("%zu excluded entities, %zu brush strokes in this build.", builtExcluded_.size(), builtStrokes_.size());
        if (builtExcluded_ != excluded)
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "The exclusions changed since this build: build again to use them (Save writes the build's).");
        for (const std::string& line : r.log) ImGui::TextDisabled("%s", line.c_str());
    }
    ImGui::SeparatorText("Save");
    ImGui::TextWrapped("Writes <map>.nav and <map>.cover (Rasa.NET's navmesh and cover formats), <map>.navexclude.json (the objects the build "
                       "excluded) and <map>.navpaint.json (its brush strokes); an existing file is kept once as .rasaedit-original.");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputText("##folder", folder_, sizeof folder_, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit())
        ctx_.setSetting("navMeshOutputFolder", folder_);
    ImGui::BeginDisabled(!hasResult());
    if (ImGui::Button("Save .nav, .cover, exclusions and strokes")) {
        ctx_.setSetting("navMeshOutputFolder", folder_);
        saveError_ = !save(folder_, saveMessage_);
        ctx_.setStatus(saveMessage_, saveError_);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Open folder")) {
        std::error_code ec;
        fs::create_directories(fs::u8path(folder_), ec);
        const auto generic = fs::u8path(folder_).generic_u8string();
        SDL_OpenURL(("file:///" + std::string(generic.begin(), generic.end())).c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Default folder")) {
        std::snprintf(folder_, sizeof folder_, "%s", defaultOutputFolder().c_str());
        ctx_.setSetting("navMeshOutputFolder", "");
    }
    if (!saveMessage_.empty()) {
        if (saveError_) ImGui::TextColored(ImVec4(1, 0.45f, 0.4f, 1), "%s", saveMessage_.c_str());
        else ImGui::TextWrapped("%s", saveMessage_.c_str());
    }
    ImGui::End();
}

void NavMeshWorkspace::drawExclusionsPanel() {
    if (!ImGui::Begin("Exclusions###Nav.Exclusions")) { ImGui::End(); return; }
    if (!ctx_.map) {
        ImGui::TextDisabled("Select a map.");
        ImGui::End();
        return;
    }
    const std::vector<tr::MapEntity>& entities = ctx_.map->map.entities;
    ImGui::TextWrapped("Click a map object in the viewport, then exclude it: the plan of its solid pieces is cut out of the navmesh (with the "
                       "agent radius around it) and its collision is never walkable - creatures path around it, not over it. Saved with the "
                       "navmesh as <map>.navexclude.json.");
    const int k = selection_.kind == SelectionKind::MapEntity && selection_.index < entities.size() ? int(selection_.index) : -1;
    if (k < 0) {
        ImGui::TextDisabled("No map object selected.");
    } else {
        const tr::MapEntity& e = entities[size_t(k)];
        const std::string mesh = ctx_.gameData ? ctx_.gameData->classMeshName(e.classId) : std::string();
        ImGui::Text("%s", ctx_.classInfo(e.classId).name.c_str());
        ImGui::TextDisabled("%s, entity %llu, at %.1f %.1f %.1f", mesh.empty() ? "no mesh" : mesh.c_str(), (unsigned long long)e.entityId,
                            e.location.x, e.location.y, e.location.z);
        const bool on = isExcluded(size_t(k));
        if (ImGui::Button(on ? "Include it again" : "Exclude from the navmesh")) setExcluded(size_t(k), !on);
        auto solid = solidMeshes_.find(mesh);
        if (solid == solidMeshes_.end() && ctx_.assets) solid = solidMeshes_.emplace(mesh, hasSolidPieces(mesh, *ctx_.assets)).first;
        if (solid != solidMeshes_.end() && !solid->second)
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "%s",
                               "Nothing solid to cut: this model is only effect pieces (light, glow, refraction) or has none. Select the "
                               "object under or around it (click its edge) to cut that.");
    }
    ImGui::Checkbox("Show excluded objects", &showExclusionMarks_);
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(markerColour::navExcluded.x, markerColour::navExcluded.y, markerColour::navExcluded.z, 1), "(box outlines)");
    ImGui::SeparatorText("Excluded");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##filter", "filter", exclusionFilter_, sizeof exclusionFilter_);
    const std::string needle = tr::toLowerAscii(exclusionFilter_);
    size_t removeAt = SIZE_MAX;
    if (ImGui::BeginChild("excludedList", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 2.5f))) {
        for (size_t index : excludedIndices_) {
            const tr::MapEntity& e = entities[index];
            const std::string label = ctx_.classInfo(e.classId).name + " (" + std::to_string(e.entityId) + ")";
            if (!needle.empty() && tr::toLowerAscii(label).find(needle) == std::string::npos) continue;
            ImGui::PushID(int(index));
            if (ImGui::SmallButton("x")) removeAt = index;
            ImGui::SetItemTooltip("Include it again");
            ImGui::SameLine();
            const bool selected = selection_.kind == SelectionKind::MapEntity && selection_.index == index;
            if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_AllowDoubleClick)) {
                selection_ = Selection{SelectionKind::MapEntity, index};
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) viewport_.focusOn(ctx_, selection_);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (removeAt != SIZE_MAX) setExcluded(removeAt, false);
    ImGui::Text("%zu excluded", excluded.size());
    ImGui::SameLine();
    ImGui::BeginDisabled(excluded.empty());
    if (ImGui::SmallButton("Clear all")) {
        excluded.clear();
        exclusionsChanged();
    }
    ImGui::EndDisabled();
    if (!exclusionsStatus_.empty()) ImGui::TextDisabled("%s", exclusionsStatus_.c_str());
    ImGui::End();
}

void NavMeshWorkspace::drawBrushPanel() {
    if (!ImGui::Begin("Brush###Nav.Brush")) { ImGui::End(); return; }
    if (!ctx_.map) {
        ImGui::TextDisabled("Select a map.");
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Paint or erase the navmesh by hand: choose a tool and drag over the map in the viewport. Erase removes the walkable "
                       "surface under the brush; paint makes the surfaces under it walkable (steep slopes, ledges, the margin kept from walls) "
                       "where a creature has head room - it cannot add a floor where there is nothing to stand on.");
    ImGui::RadioButton("Select objects", &tool, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Paint", &tool, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Erase", &tool, 2);
    const float width = ImGui::GetFontSize() * 9;
    ImGui::SetNextItemWidth(width);
    ImGui::SliderFloat("Radius (m)", &brushRadius, 0.25f, 50.0f, "%.2f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("Across the ground. Ctrl + wheel in the viewport changes it too.");
    ImGui::SetNextItemWidth(width);
    ImGui::SliderFloat("Height (m)", &brushHeight, 0.25f, 20.0f, "%.2f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("How far up and down from the point under the cursor the brush reaches: keep it small to paint a floor without the "
                          "one above or below it.");
    ImGui::SeparatorText("Strokes");
    size_t painted = 0;
    for (const NavBrushStroke& st : strokes) painted += !st.erase;
    ImGui::Text("%zu strokes (%zu paint, %zu erase)", strokes.size(), painted, strokes.size() - painted);
    ImGui::BeginDisabled(strokes.empty());
    if (ImGui::Button("Undo")) undoStroke();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(redoStrokes_.empty());
    if (ImGui::Button("Redo")) redoStroke();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(strokes.empty());
    if (ImGui::Button("Clear all")) clearStrokes();
    ImGui::EndDisabled();
    if (!hasResult() && !build_)
        ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Build the navmesh to see the strokes (each stroke then rebuilds only the tiles it touches).");
    else if (build_ || !pendingTiles_.empty())
        ImGui::TextDisabled("Applying...");
    else if (!sameStrokes(strokes, builtStrokes_))
        ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "The strokes differ from the built navmesh's.");
    else
        ImGui::TextDisabled("The built navmesh has these strokes.");
    if (!strokesStatus_.empty()) ImGui::TextDisabled("%s", strokesStatus_.c_str());
    ImGui::End();
}

void NavMeshWorkspace::drawPathPanel() {
    if (!ImGui::Begin("Path test###Nav.Path")) { ImGui::End(); return; }
    ImGui::TextWrapped("A path over the built navmesh, found as Rasa.NET's NavMeshQuery.FindPath finds one.");
    auto here = [&](float* target) {
        if (!ctx_.scene) return;
        tr::Vec3 origin, direction, point;
        ctx_.scene->viewRay(0.0f, 0.0f, origin, direction);
        if (!ctx_.scene->surfacePoint(origin, direction, origin.y - 10.0f, point)) return;
        target[0] = point.x;
        target[1] = point.y;
        target[2] = point.z;
    };
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputFloat3("Start", pathStart, "%.1f");
    ImGui::SameLine();
    if (ImGui::SmallButton("view centre##start")) here(pathStart);
    ImGui::SetItemTooltip("The first surface under the viewport's centre.");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputFloat3("End", pathEnd, "%.1f");
    ImGui::SameLine();
    if (ImGui::SmallButton("view centre##end")) here(pathEnd);
    ImGui::SetItemTooltip("The first surface under the viewport's centre.");
    if (ImGui::Button("Find paths")) runPaths();
    ImGui::SameLine();
    if (ImGui::Button("Swap")) {
        for (int k = 0; k < 3; ++k) std::swap(pathStart[k], pathEnd[k]);
        runPaths();
    }
    ImGui::SameLine();
    if (ImGui::Button("Clear")) clearPaths();
    ImGui::TextColored(colour(kPath), "Path:");
    ImGui::SameLine();
    ImGui::TextWrapped("%s", builtPath.text.empty() ? "-" : builtPath.text.c_str());
    if (compareServer) {
        ImGui::TextColored(colour(markerColour::navPathCompare), "Server:");
        ImGui::SameLine();
        ImGui::TextWrapped("%s", serverPath.text.empty() ? "-" : serverPath.text.c_str());
    } else {
        ImGui::TextDisabled("Turn on \"Compare with the server's navmesh\" (Result) to run it on Rasa.NET's navmesh too.");
    }
    ImGui::TextDisabled("Paths are drawn while the built navmesh is shown.");
    ImGui::End();
}
