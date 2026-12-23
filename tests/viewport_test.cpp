// Headless viewport test: renders a map with the editor's Renderer/SceneView into an offscreen
// target and writes the frame as raw RGBA. Runs on any Vulkan driver, including Mesa's lavapipe.
//   viewport_test <game root> <game.zip> <map> <out.rgba> <width> <height> <eye x y z> <target x y z>
#include "Gpu.h"
#include "Avatar.h"
#include "GameConfig.h"
#include "RasaNetMapUsables.h"
#include "SceneView.h"
#include "ParticleSim.h"
#include "PvsBuilder.h"
#include "UiCanvas.h"
#include "UiSchema.h"
#include "gamedata.h"
#include "effect.h"
#include "geofile.h"
#include "image.h"
#include "navmesh.h"
#include "NavMeshBuild.h"
#include "NewMap.h"
#include "TerrainPaint.h"
#include "TerrainPalette.h"
#include "ModelExchange.h"
#include "Json.h"
#include "MissionValidation.h"
#include "WorldDatabase.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

// An environment variable's value, or nullptr when it is unset or empty (PowerShell leaves cleared variables empty).
static const char* envValue(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

// The in-game hooks write client modules as the Text workspace saves them (CLAUDE.md "A separate Python patch zip works"): into
// mods/rasaedit/data/rasaedit_text.zip (textpatch::write), registered in tabula_rasa.cfg's [Data] on first use; game.zip is not touched.
// An existing patch is copied to <patch>.before-<what> first. Returns the patch path; `registered` says what the cfg change was ("" none).
static std::string writeTestTextPatch(const tr::GameData& data, const std::string& gameRoot, const std::vector<std::pair<std::string, tr::py::Ref>>& modules,
                                      const char* what, std::string& registered) {
    namespace fs = std::filesystem;
    modcfg::migrateOldPatches(gameRoot);
    const std::string patch = textpatch::path(gameRoot);
    std::map<std::string, std::string> sources;
    for (const auto& [module, globals] : modules) {
        const std::string entry = data.moduleEntryName(module);
        sources[entry.substr(0, entry.rfind('.'))] = tr::py::moduleSource(*globals);
    }
    std::error_code ec;
    if (fs::exists(fs::u8path(patch), ec)) {
        fs::path keep = fs::u8path(patch);
        keep += std::string(".before-") + what;
        fs::copy_file(fs::u8path(patch), keep, fs::copy_options::overwrite_existing, ec);
        if (ec) throw std::runtime_error("cannot keep " + keep.string() + ": " + ec.message());
    }
    textpatch::write(patch, sources);
    registered = textpatch::registerInConfig(gameRoot);
    return patch;
}

int main(int argc, char** argv) {
    // RASA_SCENEREAD=<scene|experience>,<file> (no other arguments needed): each line of the file is one document, read as the
    // server's deserialiser would (missionSceneReadError); prints "ok" or "FAIL <why>" per line - the mirror of the mission check
    // harness's --read (tools/missioncheck/scene_fuzz.py compares the two).
    if (const char* spec = envValue("RASA_SCENEREAD")) {
        const std::string text = spec;
        const size_t comma = text.find(',');
        const bool experience = text.substr(0, comma) == "experience";
        std::ifstream in(std::filesystem::u8path(text.substr(comma + 1)), std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            JsonValue document;
            std::string error;
            if (!parseJson(line, document, error)) { std::printf("FAIL not JSON: %s\n", error.c_str()); continue; }
            const std::string why = missionSceneReadError(document, experience);
            if (why.empty()) std::puts("ok");
            else std::printf("FAIL %s\n", why.c_str());
        }
        return 0;
    }
    if (argc < 13) { std::puts("usage: viewport_test root game.zip map out.rgba w h ex ey ez tx ty tz"); return 1; }
    if (!SDL_Init(SDL_INIT_VIDEO)) { std::printf("SDL_Init: %s\n", SDL_GetError()); return 1; }
    gpu::Device* device = gpu::CreateDevice(gpu::SHADERFORMAT_SPIRV, false, "vulkan", false);
    if (!device) { std::printf("gpu::CreateDevice: %s\n", SDL_GetError()); return 1; }
    std::printf("GPU driver: %s, BC1 textures %s\n", gpu::GetDeviceDriver(device),
                gpu::TextureSupportsFormat(device, gpu::TEXTUREFORMAT_BC1_RGBA_UNORM, gpu::TEXTURETYPE_2D, gpu::TEXTUREUSAGE_SAMPLER) ? "supported" : "not supported");
    const uint32_t width = uint32_t(std::atoi(argv[5])), height = uint32_t(std::atoi(argv[6]));
    std::setvbuf(stdout, nullptr, _IONBF, 0);          // keep the output if something goes wrong
    try {
        std::unique_ptr<Renderer> rendererOwner = createRenderer(device);
        Renderer& renderer = *rendererOwner;
        renderer.setDeferred(false);                        // as the editor draws
        renderer.resize(width, height);
        tr::AssetLibrary assets(argv[1]);
        // Every [Data] zip in the client's import order (a text patch, mods/rasaedit/data/rasaedit_text.zip, over game.zip), as the editor reads them -
        // when the asset library's game.zip is the one named; otherwise that zip alone.
        auto gameDataPaths = [&]() {
            namespace fs = std::filesystem;
            std::vector<std::string> paths = assets.gameDataPaths();
            std::error_code ec;
            for (const std::string& path : paths)
                if (fs::equivalent(fs::u8path(path), fs::u8path(argv[2]), ec)) return paths;
            return std::vector<std::string>{argv[2]};
        };
        tr::GameData data(gameDataPaths());
        // RASA_NEWMAPTEST=<name>[,<source map>] (CHANGES THE GAME FOLDER - run it on a copy holding tabula_rasa.cfg, data/game.zip and
        // the source map's folder): creates a new map as File > New Map does (createNewMap: 512 x 384 m, heights 0 - 256; from the
        // 16-bit PNG RASA_NEWMAPPNG, black 20 m / white 120 m, else flat 50 m), writes its client tables into the text patch, then reads
        // everything back with a fresh asset library and game data and checks the ids, the folder name and the terrain's heights.
        if (const char* spec = envValue("RASA_NEWMAPTEST")) {
            std::string name = spec, source = "adv_bootcamp";
            if (const size_t comma = name.find(','); comma != std::string::npos) source = name.substr(comma + 1), name = name.substr(0, comma);
            NewMapSpec m;
            m.name = name;
            m.description = "RasaEdit test map";
            const NewMapIds ids = suggestNewMapIds(data, {});
            m.contextId = ids.contextId;
            m.templateId = ids.templateId;
            m.sizeX = 512;
            m.sizeZ = 384;
            m.maxHeight = 256.0f;
            m.flatHeight = 50.0f;
            if (const char* png = envValue("RASA_NEWMAPPNG")) m.heightMapPng = png, m.heightLow = 20.0f, m.heightHigh = 120.0f;
            m.sourceMap = source;
            m.groundLayer = 1;
            int failures = 0;
            auto check = [&](bool ok, const std::string& what) {
                std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
                failures += ok ? 0 : 1;
            };
            try {
                const NewMapResult r = createNewMap(m, assets, data, {});
                std::printf("new map: %s, context %d, template %d, %zu patches, %zu samples\n", r.folder.c_str(), m.contextId, m.templateId,
                            r.patches, r.samples);
                textpatch::write(textpatch::path(argv[1]), r.moduleSources);
                const std::string registered = textpatch::registerInConfig(argv[1]);
                std::printf("text patch: %s %s\n", textpatch::path(argv[1]).c_str(), registered.c_str());
                tr::AssetLibrary fresh(argv[1]);
                tr::GameData freshData(fresh.gameDataPaths());
                const tr::py::Object* context = tr::py::dictGet(freshData.global("generated.client.gamecontext", "lookup"), m.contextId);
                check(context && tr::py::asInt(tr::py::item(context, 3)) == m.templateId && tr::py::asInt(tr::py::item(context, 1)) == 4,
                      "gamecontext[" + std::to_string(m.contextId) + "] = " + tr::py::repr(context));
                const tr::py::Object* templ = tr::py::dictGet(freshData.global("generated.client.maptemplate", "lookup"), m.templateId);
                check(templ && tr::py::asString(templ) == name, "maptemplate[" + std::to_string(m.templateId) + "] = " + tr::py::repr(templ));
                check(!fresh.mapFolder(name).empty(), "the asset library lists the map folder");
                const tr::MapBundle bundle = tr::loadMap(fresh, name);
                check(bundle.map.templateVersion == m.mapVersion && bundle.map.entities.empty() && bundle.map.majorVersion == 2 &&
                          bundle.map.minorVersion == 45,
                      ".map 2.45, template version " + std::to_string(bundle.map.templateVersion) + ", " +
                          std::to_string(bundle.map.regions.size()) + " region(s)");
                check(bundle.hasTerrain && bundle.terrain.header.version == 1 && bundle.terrain.header.patchesX == 5 &&
                          bundle.terrain.header.patchesZ == 4 && bundle.terrain.boundedColumns() == 513 && bundle.terrain.boundedRows() == 385,
                      "terrain: 5 x 4 patches, 513 x 385 samples in the bounds");
                const tr::Terrain expected = buildNewTerrain(m);
                double worst = 0;
                for (uint32_t row = 0; row <= 384; row += 32)
                    for (uint32_t column = 0; column <= 512; column += 32) {
                        const float want = expected.worldHeightAt(row, column), got = bundle.terrain.worldHeightAt(row, column);
                        worst = std::max(worst, double(std::fabs(want - got)));
                    }
                check(worst < 1e-4, "heights read back as built (worst " + std::to_string(worst) + " m)");
                const tr::TerrainSample& middle = bundle.terrain.sampleAt(192, 256);
                std::printf("middle sample: height %.3f m, exists %d walkable %d tribbles %d, layer %d opacity %d\n",
                            bundle.terrain.worldHeightAt(192, 256), int(tr::terrainExists(middle.word)), int(tr::terrainWalkable(middle.word)),
                            int(tr::terrainTribbles(middle.word)), int(middle.layer0.channelId), int(middle.layer0.opacity));
                check(tr::terrainExists(middle.word) && tr::terrainWalkable(middle.word) && middle.layer0.channelId == 1,
                      "samples exist, walkable, ground layer 1");
                check(bundle.textureLayers.size() > 0 && bundle.lightsXml.size() > 0 && bundle.audioEmittersXml.size() > 0,
                      std::to_string(bundle.textureLayers.size()) + " texture layers, lights.xml and audioemitters.xml");
                check(validateNewMap(m, fresh, freshData, {}) != "", "creating the same map again is refused: " + validateNewMap(m, fresh, freshData, {}));
            } catch (const std::exception& e) {
                check(false, std::string("new map: ") + e.what());
            }
            std::printf("%d failure(s)\n", failures);
            return failures ? 1 : 0;
        }
        // RASA_UIRENDER=<uiid>/<uiid>/...[;<another branch>...] (or "*" for every root widget): draws those branches of
        // data\xml\Tabula_Rasa_UI_EXPORT.xml in turn with UiCanvas into <out.rgba> and exits; prints what could not be resolved.
        // RASA_UIHIDDEN=1 draws hidden widgets too, RASA_UIMOUSE=<x>,<y> puts the mouse there (logical), RASA_UISCREEN=<w>x<h> draws for that screen
        // (the output is then w x h, else the export's 1280 x 960), RASA_UIBACKGROUND=<raw rgba file of that size> draws over it.
        // RASA_UIVALIDATE=<xml file>: lists every validation issue of that UI export (errors, then warnings unless RASA_UIWARNINGS is
        // unset) with the element's uiid path, its root widget / template and its tag.
        if (const char* file = envValue("RASA_UIVALIDATE")) {
            const tr::UiDocument doc(tr::readFile(file));
            const auto issues = uischema::validate(doc.ui(), &assets, &data);
            const bool warnings = envValue("RASA_UIWARNINGS") != nullptr;
            size_t errors = 0;
            for (const auto& i : issues) errors += i.error ? 1 : 0;
            std::printf("%s: %zu errors, %zu warnings\n", file, errors, issues.size() - errors);
            for (int pass = 0; pass < 2; ++pass)
                for (const auto& i : issues) {
                    if (i.error != (pass == 0) || (!i.error && !warnings)) continue;
                    std::string where, root, tag;
                    if (!i.section.empty()) where = "Definitions/" + i.section;
                    else {
                        const tr::XmlNode* n = i.templates ? &doc.ui().templates : &doc.ui().widgets;
                        where = i.templates ? "TemplateWidgets" : "Widgets";
                        for (size_t k = 0; k < i.path.size() && n; ++k) {
                            const int32_t idx = i.path[k];
                            n = idx >= 0 && size_t(idx) < n->children.size() ? &n->children[size_t(idx)] : nullptr;
                            if (!n) break;
                            const std::string id = n->attribute("uiid");
                            where += "/" + (id.empty() ? n->tag + "[" + std::to_string(idx) + "]" : id);
                            if (k == 0) root = (id.empty() ? n->tag : id);
                            tag = n->tag;
                        }
                    }
                    std::printf("%s | %s | %s | <%s> | %s\n", i.error ? "ERROR" : "warning", root.c_str(), where.c_str(), tag.c_str(), i.message.c_str());
                }
            return 0;
        }
        // RASA_UIDOCTEST=1: validates the UI export, then edits it with tr::UiDocument (attribute set / add / remove, element insert /
        // duplicate / move / remove), checks each result parses and reads back, undoes everything and checks the text is the original.
        if (envValue("RASA_UIDOCTEST")) {
            const tr::Bytes xml = tr::readFile((std::filesystem::path(argv[1]) / "data" / "xml" / "Tabula_Rasa_UI_EXPORT.xml").string());
            auto t0 = std::chrono::steady_clock::now();
            tr::UiDocument doc(xml);
            std::printf("UI document: %zu bytes, parsed in %.0f ms\n", doc.text().size(),
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            t0 = std::chrono::steady_clock::now();
            const auto issues = uischema::validate(doc.ui(), &assets, &data);
            size_t errors = 0;
            for (const auto& i : issues) errors += i.error ? 1 : 0;
            std::printf("validation: %zu errors, %zu warnings in %.0f ms\n", errors, issues.size() - errors,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            size_t shown = 0;
            for (int pass = 0; pass < 2; ++pass)
                for (const auto& i : issues)
                    if (i.error == (pass == 0) && shown++ < 25)
                    std::printf("  %s %s%s %s: %s\n", i.error ? "ERROR" : "warn ", i.section.c_str(), i.templates ? "T" : "",
                                [&] { std::string s; for (int32_t k : i.path) s += "/" + std::to_string(k); return s; }().c_str(), i.message.c_str());
            int failures = 0;
            auto check = [&](bool ok, const char* what) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); failures += ok ? 0 : 1; };
            const std::string original = doc.text();
            // FrontEnd/LogOutWindow (root 1, its LogOutWindow child).
            std::vector<int32_t> window;
            for (size_t k = 0; k < doc.ui().widgets.children.size(); ++k)
                if (doc.ui().widgets.children[k].attribute("uiid") == "FrontEnd")
                    for (size_t j = 0; j < doc.ui().widgets.children[k].children.size(); ++j)
                        if (doc.ui().widgets.children[k].children[j].attribute("uiid") == "LogOutWindow") window = {int32_t(k), int32_t(j)};
            check(!window.empty(), "LogOutWindow found");
            doc.setAttribute(false, window, "anchorOffsetX", "17");
            check(doc.node(false, window)->attribute("anchorOffsetX") == "17", "attribute changed");
            doc.setAttribute(false, window, "colorG", "128");
            const auto& attrs = doc.node(false, window)->attributes;
            size_t g = 0, s0 = 0;
            for (size_t k = 0; k < attrs.size(); ++k) { if (attrs[k].first == "colorG") g = k; if (attrs[k].first == "sizeW") s0 = k; }
            check(doc.node(false, window)->attribute("colorG") == "128" && g > s0, "new attribute placed in the export's order");
            doc.setAttribute(false, window, "uiid", "Logout\"<&>");
            check(doc.node(false, window)->attribute("uiid") == "Logout\"<&>", "special characters escaped and read back");
            doc.removeAttribute(false, window, "colorG");
            check(!doc.node(false, window)->hasAttribute("colorG"), "attribute removed");
            tr::XmlNode bitmap;
            bitmap.tag = "Bitmap";
            bitmap.attributes = {{"uiid", "NewBitmap"}, {"sizeW", "32"}, {"sizeH", "32"}, {"textureDef", "DEFAULT"}};
            const size_t before = doc.node(false, window)->children.size();
            const auto added = doc.insertElement(false, window, 1, bitmap);
            check(doc.node(false, window)->children.size() == before + 1 && doc.node(false, added)->attribute("uiid") == "NewBitmap", "element inserted");
            const auto copy = doc.duplicateElement(false, added);
            check(doc.node(false, copy)->attribute("uiid") == "NewBitmap" && doc.node(false, window)->children.size() == before + 2, "element duplicated");
            const auto moved = doc.moveElement(false, copy, 1);
            check(moved.back() == copy.back() + 1 && doc.node(false, moved)->attribute("uiid") == "NewBitmap", "element moved down");
            doc.removeElement(false, moved);
            check(doc.node(false, window)->children.size() == before + 1, "element removed");
            // Into a self-closing element: the first Bitmap without children.
            std::vector<int32_t> leaf = window;
            leaf.push_back(int32_t(before));
            for (size_t k = 0; k < doc.node(false, window)->children.size(); ++k)
                if (doc.node(false, window)->children[k].selfClosing) { leaf.back() = int32_t(k); break; }
            const auto nested = doc.insertElement(false, leaf, 0, bitmap);
            check(!doc.node(false, leaf)->selfClosing && doc.node(false, nested), "child inserted into a self-closing element");
            const auto after = uischema::validate(doc.ui(), &assets, &data);
            size_t afterErrors = 0;
            for (const auto& i : after) afterErrors += i.error ? 1 : 0;
            check(afterErrors > errors, "validation flags a Bitmap inside a Bitmap");
            while (doc.canUndo()) doc.undo();
            check(doc.text() == original, "undo restores the original text byte for byte");
            while (doc.canRedo()) doc.redo();
            check(doc.node(false, nested) != nullptr, "redo replays the edits");
            std::printf("%d failure(s)\n", failures);
            return failures == 0 ? 0 : 1;
        }
        if (const char* uiPaths = envValue("RASA_UIRENDER")) {
            const tr::Bytes xml = tr::readFile((std::filesystem::path(argv[1]) / "data" / "xml" / "Tabula_Rasa_UI_EXPORT.xml").string());
            const tr::UiExport ui = tr::readUiExport(xml);
            std::printf("UI export: %d x %d, %zu colours, %zu fonts, %zu texture defs, %zu root widgets\n", ui.logicalWidth, ui.logicalHeight, ui.colours.size(),
                        ui.fonts.size(), ui.textures.size(), ui.widgets.children.size());
            UiCanvas canvas;
            canvas.setSources(&ui, &assets, &data, argv[1]);
            UiCanvas::Options options;
            options.showHidden = envValue("RASA_UIHIDDEN") != nullptr;
            canvas.setTemplates(envValue("RASA_UITEMPLATES") != nullptr);    // paths from Definitions/TemplateWidgets
            if (const char* state = envValue("RASA_UIBUTTONS")) {        // up / highlighted / down / disabled / pressed
                const std::string s = state;
                options.buttonState = s == "up" ? 1 : s == "highlighted" ? 2 : s == "down" ? 3 : s == "disabled" ? 4 : s == "pressed" ? 5 : 0;
            }
            options.toggledOn = envValue("RASA_UITOGGLED") != nullptr;
            if (const char* progress = envValue("RASA_UIPROGRESS")) options.progress = std::strtof(progress, nullptr);   // 0..1
            if (const char* scroll = envValue("RASA_UISCROLL")) options.scroll = std::strtof(scroll, nullptr);           // 0..1
            if (const char* animTime = envValue("RASA_UIANIM")) options.animTime = std::strtof(animTime, nullptr);       // ms
            if (const char* mouse = envValue("RASA_UIMOUSE")) {           // logical x,y: the window wires glow around it
                options.mouseHighlight = std::sscanf(mouse, "%f,%f", &options.mouseX, &options.mouseY) == 2;
            }
            if (const char* uiScreen = envValue("RASA_UISCREEN")) std::sscanf(uiScreen, "%dx%d", &options.screenWidth, &options.screenHeight);
            std::vector<uint8_t> rgba, background;
            if (const char* bg = envValue("RASA_UIBACKGROUND")) {
                const tr::Bytes b = tr::readFile(bg);
                background.assign(b.begin(), b.end());
                options.backgroundRgba = &background;
            }
            std::stringstream branches(uiPaths);
            std::string uiPath;
            while (std::getline(branches, uiPath, ';')) {
                std::vector<int32_t> path;
                if (uiPath != "*") {
                    std::stringstream parts(uiPath);
                    std::string part;
                    const tr::XmlNode* n = canvas.root();
                    while (std::getline(parts, part, '/')) {
                        int32_t found = -1;
                        for (size_t k = 0; k < n->children.size() && found < 0; ++k)
                            if (n->children[k].attribute("uiid") == part) found = int32_t(k);
                        if (found < 0) { std::printf("UI widget %s not found\n", part.c_str()); return 1; }
                        path.push_back(found);
                        n = &n->children[size_t(found)];
                    }
                }
                const auto t0 = std::chrono::steady_clock::now();
                const auto drawn = canvas.render(path, options, rgba);
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                size_t visual = 0;
                for (const auto& d : drawn) visual += d.visual ? 1 : 0;
                const UiCanvas::Rect r = canvas.layout(path);
                std::printf("UI branch %s at (%d %d)-(%d %d): %zu widgets laid out, %zu drawn something, %.1f ms\n", uiPath.c_str(), r.x0, r.y0, r.x1, r.y1,
                            drawn.size(), visual, ms);
                background = rgba;                    // the next branch draws over this one
                options.backgroundRgba = &background;
            }
            for (const auto& t : canvas.missingTextures()) std::printf("UI missing texture %s\n", t.c_str());
            for (const auto& f : canvas.missingFonts()) std::printf("UI missing font face %s\n", f.c_str());
            for (const auto& t : canvas.missingTextIds()) std::printf("UI unknown text id %s\n", t.c_str());
            std::FILE* out = std::fopen(argv[4], "wb");
            if (out) {
                std::fwrite(rgba.data(), 1, rgba.size(), out);
                std::fclose(out);
            }
            return 0;
        }
        tr::MapBundle map = tr::loadMap(assets, argv[3]);
        // RASA_GLTFIMPORT with RASA_GLTFPREVIEW=1: the import's files override the archives' before the scene is built (the scene
        // reads each entity's model properties - its animation - when it is created); the comparison below is then skipped.
        if (envValue("RASA_GLTFIMPORT") && envValue("RASA_GLTFPREVIEW")) {
            try {
                ModelImportOptions options;
                if (const char* src = envValue("RASA_GLTFSOURCE")) options.source = src;
                if (const char* name = envValue("RASA_GLTFMODELNAME")) options.modelName = name;
                options.renameChangedTextures = envValue("RASA_GLTFRENAME") != nullptr;   // changed textures as <model>_<texture>
                const ModelImportResult result = importModelGltf(assets, envValue("RASA_GLTFIMPORT"), options);
                for (const ImportedFile& f : result.files) assets.setOverride(f.name, f.data);
                for (const std::string& w : result.warnings) std::printf("gltf import warning: %s\n", w.c_str());
                std::printf("gltf preview: %zu file(s) override the archives (%s)\n", result.files.size(),
                            result.files.empty() ? "" : result.files[0].name.c_str());
            } catch (const std::exception& e) {
                std::printf("gltf import FAILED: %s\n", e.what());
            }
        }
        // RASA_MAPPFXADD=<entity index>,<file.pfx>,<cpID>: a .map particle attach added to that entity (no shipped map has a working one -
        // see SceneView::mapParticlesFor), to see Placement::mapParticles drawn.
        if (const char* add = envValue("RASA_MAPPFXADD")) {
            const std::string spec = add;
            const size_t a = spec.find(','), b = spec.rfind(',');
            const size_t index = size_t(std::strtoul(spec.substr(0, a).c_str(), nullptr, 10));
            const std::string file = spec.substr(a + 1, b - a - 1);
            tr::MapParticle particle;
            particle.connectionPoint = int32_t(std::strtol(spec.substr(b + 1).c_str(), nullptr, 10));
            for (const auto& [id, name] : data.stringsWithExtension(".pfx"))
                if (tr::toLowerAscii(name) == tr::toLowerAscii(file)) particle.assetId = id;
            if (index < map.map.entities.size() && particle.assetId != 0) {
                map.map.entities[index].particles.push_back(particle);
                std::printf("map particle added: entity %zu (%s) %s string %d cp %d\n", index, data.classMeshName(map.map.entities[index].classId).c_str(),
                            file.c_str(), particle.assetId, particle.connectionPoint);
            } else {
                std::printf("map particle NOT added (entity %zu, %s not in the string table?)\n", index, file.c_str());
            }
        }
        SceneView scene(renderer, assets, map, [&](int32_t id) { return data.classMeshName(id); },
                        [&](int32_t id) { return !data.className(id).empty(); }, [&](int32_t id) { return data.classCullingLayer(id); },
                        envValue("RASA_TERRAINSTEP") ? uint32_t(std::atoi(envValue("RASA_TERRAINSTEP"))) : 0u);   // 0 = automatic
        {
            std::vector<std::pair<int32_t, std::string>> regionSkies;
            for (const tr::MapRegion& r : map.map.regions)
                if (r.sky > 0) regionSkies.emplace_back(r.regionId, data.stringById(r.sky));
            if (envValue("RASA_LISTHUES")) {             // distinct per-entity map hues (hue1 / hue2 RGBA bytes)
                std::map<std::string, int> counts;
                for (const tr::MapEntity& e : map.map.entities) {
                    char key[64];
                    std::snprintf(key, sizeof key, "%3u %3u %3u %3u / %3u %3u %3u %3u", e.hue1.red, e.hue1.green, e.hue1.blue, e.hue1.alpha,
                                  e.hue2.red, e.hue2.green, e.hue2.blue, e.hue2.alpha);
                    ++counts[key];
                }
                for (const auto& c : counts) std::printf("map hue %s: %d entities\n", c.first.c_str(), c.second);
            }
            if (envValue("RASA_LISTREGIONS"))
                for (const tr::MapRegion& r : map.map.regions) {
                    const auto name = [&](int32_t id) -> std::string {
                        if (id <= 0) return "";
                        try { return data.stringById(id); } catch (const std::exception&) { return "?"; }
                    };
                    std::string display;
                    if (r.displayName > 0) {
                        try { display = data.regionDisplayName(r.displayName); } catch (const std::exception& e) { display = std::string("? ") + e.what(); }
                    }
                    std::printf("region %d priority %d flags 0x%x env '%s' sky '%s' name %d '%s'\n", r.regionId, r.priority, unsigned(r.enabledFlags),
                                name(r.environmentMap).c_str(), name(r.sky).c_str(), r.displayName, display.c_str());
                }
            scene.setRegionSkies(regionSkies);
            std::vector<std::pair<int32_t, std::string>> regionEnvironmentMaps;
            for (const tr::MapRegion& r : map.map.regions)
                regionEnvironmentMaps.emplace_back(r.regionId, r.environmentMap > 0 ? data.stringById(r.environmentMap) : std::string());
            scene.setRegionEnvironmentMaps(regionEnvironmentMaps);
            scene.setClassHues([&](int32_t classId, tr::HueColour& hue1, tr::HueColour& hue2) { return data.classHue(classId, hue1, hue2); });
            // RASA_ALLCAST=1: every body casts shadows (the editor's rule before the vizsetting flag).
            if (!envValue("RASA_ALLCAST")) scene.setClassShadowCasting([&](int32_t classId) { return data.classCastsShadow(classId); });
            scene.setUsableStatePackages([&](int32_t classId, int32_t stateId) { return data.usableStatePackage(classId, stateId); });
            scene.setStringLookup([&](int32_t stringId) { return data.stringById(stringId); });
            scene.setUsableStateAnimations([&](int32_t classId, int32_t stateId) { return data.usableStateAnimation(classId, stateId); });
            // RASA_TIME=<fraction of the day>, RASA_SKY=<index>, RASA_NOSKY=1 / RASA_NOFOG=1 for lighting checks.
            if (const char* t = envValue("RASA_TIME")) scene.timeOfDay = float(std::atof(t));
            if (const char* k = envValue("RASA_SKY")) { scene.skyIndex = size_t(std::atoi(k)); scene.skyByRegion = false; }
            if (envValue("RASA_NOSKY")) scene.skyLighting = false;
            if (envValue("RASA_NOSKYDOME")) scene.showSkyDome = false;
            if (envValue("RASA_NOFOG")) scene.showFog = false;
            if (envValue("RASA_NOSUN")) scene.showSun = false;
            if (envValue("RASA_NOSHADOWS")) scene.showShadows = false;
            if (const char* g = envValue("RASA_LIGHTGAMMA")) scene.lightColourGamma = float(std::atof(g));
            if (envValue("RASA_NOLIGHTS")) scene.showMapLights = false;
            if (envValue("RASA_NOLOCALSHADOWS")) scene.localShadows = false;
            if (envValue("RASA_NOTERRAINCASTERS")) scene.localShadowTerrain = false;
            if (envValue("RASA_NOCOOKIES")) scene.spotCookies = false;
            if (const char* only = envValue("RASA_ONLYLIGHT")) scene.onlyLight = std::atoi(only);
            // The game's placed-light shadow limits: client.cfg, or RASA_SHADOWMAX / RASA_SHADOWDISTANCE (the settings' 0..100 values).
            scene.shadowMaxSimultaneous = clientConfigValue(argv[1], "Client.Graphics.ShadowMaxSimultaneous", 100.0f) / 100.0f;
            scene.shadowDistance = clientConfigValue(argv[1], "Client.Graphics.ShadowDistance", 100.0f) / 100.0f;
            scene.viewDistanceOption = clientConfigValue(argv[1], "Client.Graphics.ViewDistance", 100.0f) / 100.0f;
            if (const char* v = envValue("RASA_SHADOWMAX")) scene.shadowMaxSimultaneous = float(std::atof(v)) / 100.0f;
            if (const char* v = envValue("RASA_SHADOWDISTANCE")) scene.shadowDistance = float(std::atof(v)) / 100.0f;
            if (const char* v = envValue("RASA_RQSSHADOWDISTANCE")) scene.rqsShadowDistance = std::atoi(v) != 0;
            if (envValue("RASA_NOSHADOWCACHE")) scene.cacheShadowMaps = false;
            if (envValue("RASA_SHOWLIGHT")) scene.showLightBuffer = true;
            if (envValue("RASA_NOENV")) scene.environmentMaps = false;
            if (const char* lt = envValue("RASA_LIGHTTIME")) scene.lightTime = float(std::atof(lt));   // light modifier time, s
            // RASA_PKGON=<entity>,<package>,<seconds>: play a special-FX package on a map entity (as the Assets preview does) and draw the
            // frame that many seconds after its start - e.g. its AOPC fade and TRN2 overlays.
            if (const char* v = envValue("RASA_PKGON")) {
                const std::string spec = v;
                const size_t a = spec.find(','), b = spec.rfind(',');
                if (a != std::string::npos && b > a) {
                    scene.previewTimedEffects = true;
                    scene.setEntityPackage(size_t(std::atoi(spec.c_str())), spec.substr(a + 1, b - a - 1));
                    // RASA_PKGFIRE=<marker>: also fire that marker at the start (15 = Tick: what a BombEffect's DoExplosion sends).
                    if (const char* f = envValue("RASA_PKGFIRE")) scene.firePackageMarker(uint32_t(std::atoi(f)));
                    scene.lightTime += float(std::atof(spec.c_str() + b + 1));
                }
            }
            // RASA_LIGHTSTEPS=<seconds>: advance the clock frame by frame as the app does (advanceLights at 30 Hz) instead of setting it.
            if (const char* ls = envValue("RASA_LIGHTSTEPS")) for (int k = 0; k < int(std::atof(ls) * 30.0f); ++k) scene.advanceLights(1.0f / 30.0f);
            if (envValue("RASA_NOLIGHTMODS")) scene.animateLights = false;
            if (envValue("RASA_SHOWNORMALS")) scene.debugView = 2;                  // like the game's /dl_shownormals
            if (envValue("RASA_SHOWSPEC")) scene.debugView = 3;
            if (envValue("RASA_SHOWSPECPOWER")) scene.debugView = 5;                // like the game's /dl_showspecpower
            if (envValue("RASA_SHOWDIFFUSE")) scene.debugView = 4;                  // like the game's /dl_showdiffuse                     // like the game's /dl_showspecintensity     // like the game's /dl_showlight
            if (const char* a = envValue("RASA_AMBIENT")) scene.ambientScale = float(std::atof(a));
            if (envValue("RASA_NOMAPS")) scene.materialMaps = false;                // normal / gloss maps off   // scales the sky hemi light
            std::printf("map lights: %zu%s%s\n", scene.mapLights().size(), scene.mapLightsError().empty() ? "" : " - ", scene.mapLightsError().c_str());
            for (size_t k = 0; k < scene.skies().size(); ++k) {
                const SceneView::SkyChoice& c = scene.skies()[k];
                std::string regions;
                for (int32_t r : c.regions) regions += (regions.empty() ? "" : " ") + std::to_string(r);
                std::printf("sky %zu%s: %s (regions: %s)%s%s\n", k, k == scene.skyIndex ? " *" : "", c.name.c_str(), regions.c_str(),
                            c.loaded ? "" : " - not usable: ", c.error.c_str());
            }
            const SceneLighting l = scene.lighting();
            std::printf("time %.3f: hemi top %.2f %.2f %.2f bottom %.2f %.2f %.2f, sun %.2f %.2f %.2f towards %.2f %.2f %.2f, fog %s from %.0f m density %.4f, view far %.1f m (terrain vis %.0f / %.0f), %d placed lights in use\n",
                        scene.timeOfDay, l.hemiTop.x, l.hemiTop.y, l.hemiTop.z, l.hemiBottom.x, l.hemiBottom.y, l.hemiBottom.z, l.sunFront.x,
                        l.sunFront.y, l.sunFront.z, l.towardsLight.x, l.towardsLight.y, l.towardsLight.z, l.fog ? "on" : "off", l.fogStart, l.fogDensity, l.viewFar,
                        map.map.terrainVis.maxDistance, map.map.terrainVis.fadeDistance, l.localCount);
        }
        // RASA_GEOINFO=<model.geo>: per piece its vertex elements, vertex colour range (ARGB bytes) and material parameters.
        if (const char* geoName = envValue("RASA_GEOINFO")) {
            const tr::GeoModel geo = tr::readGeo(assets.read(geoName));
            for (const tr::GeoBone& b : geo.bones) {
                // det of the inverse bind's 3 x 3 (rows X, Y, Z): < 0 = the stored matrix mirrors
                const tr::Vec3 &x = b.inverseBindX, &y = b.inverseBindY, &z = b.inverseBindZ;
                const float det = x.x * (y.y * z.z - y.z * z.y) - x.y * (y.x * z.z - y.z * z.x) + x.z * (y.x * z.y - y.y * z.x);
                std::printf("bone %s parent %d: t (%.3f %.3f %.3f) r (%.3f %.3f %.3f %.3f) s (%.4f %.4f %.4f)%s ibT (%.3f %.3f %.3f) ibX (%.4f %.4f %.4f) "
                            "ibY (%.4f %.4f %.4f) ibZ (%.4f %.4f %.4f) det %.4f\n",
                            b.name.c_str(), b.parent, b.translation.x, b.translation.y, b.translation.z, b.rotation.x, b.rotation.y,
                            b.rotation.z, b.rotation.w, b.scale.x, b.scale.y, b.scale.z, b.hasInverseBind ? " inverse bind" : "",
                            b.inverseBindT.x, b.inverseBindT.y, b.inverseBindT.z, x.x, x.y, x.z, y.x, y.y, y.z, z.x, z.y, z.z, det);
            }
            for (const tr::GeoContactPoint& c : geo.contactPoints) {
                std::printf("contact point %u bone %d at (%.3f %.3f %.3f) rotation (%.3f %.3f %.3f %.3f):", c.id, c.bone, c.position.x, c.position.y, c.position.z,
                            c.rotation.x, c.rotation.y, c.rotation.z, c.rotation.w);
                for (const tr::GeoParameter& kv : c.values) std::printf(" %s=%s", kv.key.c_str(), kv.value.c_str());
                std::printf("\n");
            }
            for (size_t k = 0; k < geo.pieces.size(); ++k) {
                const tr::GeoPiece& piece = geo.pieces[k];
                uint32_t lo[4] = {255, 255, 255, 255}, hi[4] = {0, 0, 0, 0};
                tr::Vec3 pmin{1e30f, 1e30f, 1e30f}, pmax{-1e30f, -1e30f, -1e30f};
                for (const tr::GeoVertex& v : piece.vertices) {
                    pmin = tr::Vec3{std::min(pmin.x, v.position.x), std::min(pmin.y, v.position.y), std::min(pmin.z, v.position.z)};
                    pmax = tr::Vec3{std::max(pmax.x, v.position.x), std::max(pmax.y, v.position.y), std::max(pmax.z, v.position.z)};
                }
                for (const tr::GeoVertex& v : piece.vertices)
                    for (int c = 0; c < 4; ++c) {
                        const uint32_t byte = (v.colour >> (24 - 8 * c)) & 0xFF;
                        lo[c] = std::min(lo[c], byte);
                        hi[c] = std::max(hi[c], byte);
                    }
                std::printf("piece %zu %s (%zu vertices): colour A %u-%u R %u-%u G %u-%u B %u-%u; elements", k, piece.effectName.c_str(),
                            piece.vertices.size(), lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], lo[3], hi[3]);
                for (const tr::VertexElement& e : piece.layout) std::printf(" usage%u.%u type%u", e.usage, e.usageIndex, e.type);
                std::printf("\n    bone %s, stored positions (%.2f %.2f %.2f) - (%.2f %.2f %.2f)\n", piece.boneName.c_str(), pmin.x, pmin.y, pmin.z,
                            pmax.x, pmax.y, pmax.z);
                // RASA_GEOVERTS=<piece>: every vertex of that piece (position, normal, uv, uv1, ARGB colour).
                if (const char* dump = envValue("RASA_GEOVERTS"); dump && size_t(std::atoi(dump)) == k)
                    for (const tr::GeoVertex& v : piece.vertices)
                        std::printf("    v %.3f %.3f %.3f n %.3f %.3f %.3f uv %.3f %.3f uv1 %.3f %.3f c %08x\n", v.position.x, v.position.y, v.position.z,
                                    v.normal.x, v.normal.y, v.normal.z, v.uv.x, v.uv.y, v.uv1.x, v.uv1.y, v.colour);
                // Winding: Direct3D's default cull (CCW) keeps triangles that are clockwise on screen, whose face normal
                // in this left-handed space is cross(b - a, c - a). Count those facing away from the piece's centre and
                // those agreeing with the stored vertex normals.
                const tr::Vec3 centre = scaled(add(pmin, pmax), 0.5f);
                size_t outward = 0, agree = 0, triangles = 0;
                for (size_t t = 0; t + 2 < piece.indices.size(); t += 3) {
                    const uint32_t i0 = piece.indices[t], i1 = piece.indices[t + 1], i2 = piece.indices[t + 2];
                    if (i0 >= piece.vertices.size() || i1 >= piece.vertices.size() || i2 >= piece.vertices.size()) continue;
                    const tr::Vec3& a = piece.vertices[i0].position;
                    const tr::Vec3& b = piece.vertices[i1].position;
                    const tr::Vec3& c = piece.vertices[i2].position;
                    const tr::Vec3 n = cross(subtract(b, a), subtract(c, a));
                    const tr::Vec3 mid = scaled(add(add(a, b), c), 1.0f / 3.0f);
                    const tr::Vec3 stored = add(add(piece.vertices[i0].normal, piece.vertices[i1].normal), piece.vertices[i2].normal);
                    ++triangles;
                    if (dot(n, subtract(mid, centre)) > 0) ++outward;
                    if (dot(n, stored) > 0) ++agree;
                }
                std::printf("    triangles %zu: %zu face away from the centre, %zu agree with the vertex normals\n", triangles, outward, agree);
                for (const tr::GeoParameter& p : piece.parameters) std::printf("    %s = %s\n", p.key.c_str(), p.value.c_str());
            }
        }
        // RASA_FXSCAN=1: every effect a model names (its highest SP_ variant): which (render mode, transform mode) techniques it has -
        // F forward (0), S shadow (1), D deferred (5); static / skinned.
        if (envValue("RASA_FXSCAN")) {
            std::set<std::string> effects;
            for (const std::string& name : assets.namesWithExtension(".fxc")) {
                std::string base = name;
                for (const char* suffix : {"SP_3.fxc", "SP_2b.fxc", "SP_2a.fxc", "SP_2.fxc", "SP_1.fxc"})
                    if (base.size() > std::strlen(suffix) && tr::toLowerAscii(base).rfind(tr::toLowerAscii(suffix)) == base.size() - std::strlen(suffix)) {
                        base = base.substr(0, base.size() - std::strlen(suffix));
                        break;
                    }
                effects.insert(base);
            }
            for (const std::string& e : effects) {
                const std::string file = tr::compiledEffectName(e + ".fx", [&](const std::string& n) { return assets.exists(n); });
                if (file.empty()) continue;
                const tr::EffectInfo info = tr::readEffectInfo(assets.read(file));
                auto has = [&](int rm, int tm) { return info.hasTechnique(rm, tm) ? 'y' : '-'; };
                std::printf("fx %-48s %-14s valid %d  F %c%c  S %c%c  D %c%c  phase %-12s (%zu techniques)\n", e.c_str(), file.substr(e.size()).c_str(),
                            int(info.valid), has(0, 0), has(0, 1), has(1, 0), has(1, 1), has(5, 0), has(5, 1),
                            info.defaultPhase.empty() ? "-" : info.defaultPhase.c_str(), info.techniques.size());
            }
            // RASA_FXSCAN=pieces: every shipped model piece the engine's technique rule leaves undrawn - a deferred-phase (Opaque) piece
            // without a deferred technique for its transform mode, a forward-phase piece without a forward one - by effect and phase.
            if (std::string(envValue("RASA_FXSCAN")) == "pieces") {
                std::map<std::string, tr::EffectInfo> infos;
                std::map<std::string, size_t> hidden;
                std::map<std::string, std::string> example;
                for (const std::string& name : assets.namesWithExtension(".geo")) {
                    tr::GeoModel geo;
                    try { geo = tr::readGeo(assets.read(name)); } catch (const std::exception&) { continue; }
                    for (const tr::GeoPiece& piece : geo.pieces) {
                        const std::string effect = tr::toLowerAscii(piece.effectName);
                        if (!infos.count(effect)) {
                            const std::string file = tr::compiledEffectName(effect, [&](const std::string& n) { return assets.exists(n); });
                            infos[effect] = file.empty() ? tr::EffectInfo{} : tr::readEffectInfo(assets.read(file));
                        }
                        const tr::EffectInfo& info = infos[effect];
                        if (!info.valid) continue;
                        std::string phase;
                        for (const tr::GeoParameter& gp : piece.parameters)
                            if (gp.key == "Phase") phase = tr::toLowerAscii(gp.value);
                        if (phase.empty()) phase = tr::toLowerAscii(info.defaultPhase);
                        const int tm = piece.skinned ? 1 : 0;
                        const bool deferredPhase = phase.empty() || phase == "opaque";
                        if (deferredPhase ? info.hasTechnique(5, tm) : info.hasTechnique(0, tm)) continue;
                        const std::string key = effect + (tm ? " skinned" : " static") + " phase " + (phase.empty() ? "opaque" : phase);
                        if (!hidden[key]++) example[key] = name;
                    }
                }
                for (const auto& [key, count] : hidden) std::printf("hidden %-70s %5zu  e.g. %s\n", key.c_str(), count, example[key].c_str());
            }
        }
        // RASA_PKGSCAN=1: parse every special-FX package; counts of accessory / particle / light events and failures.
        if (envValue("RASA_PKGSCAN")) {
            size_t packages = 0, failed = 0, accessories = 0, particles = 0, lights = 0, beams = 0, opacities = 0, sounds = 0, shakes = 0, hues = 0;
            std::map<uint32_t, size_t> tags;                     // every event chunk's tag (decoded or not)
            std::map<uint32_t, std::string> tagExample;
            std::map<uint32_t, std::map<uint32_t, size_t>> markers;   // tag -> first byte (the marker) -> events
            size_t tracers = 0, towards = 0, projectiles = 0, transporters = 0;
            std::map<uint32_t, size_t> tracerTargets, towardsTargets;   // tracers by target; towards by source x 100 + target
            std::map<uint32_t, size_t> timerFires;
            size_t timersAtOnce = 0;   // tag -> first byte (the marker) -> events
            size_t targetBeams = 0;
            std::map<uint32_t, size_t> targetBeamVersions;   // BEAM: version x 10 + chain
            for (const std::string& name : assets.namesWithExtension(".pkg")) {
                ++packages;
                try {
                    const tr::SfxPackage p = tr::readSfxPackage(assets.read(name));
                    for (size_t k = 0; k < p.events.size(); ++k) ++markers[p.events[k]][p.eventMarkers[k]];
                    for (uint32_t t : p.events) {
                        ++tags[t];
                        if (!tagExample.count(t)) tagExample[t] = name;
                    }
                    accessories += p.accessories.size();
                    // RASA_PKGSCAN=accyflags: each accessory event's version, bodyScale (v7) and minRelevance (v8).
                    if (std::string(envValue("RASA_PKGSCAN")) == "accyflags")
                        for (const tr::SfxAccessory& a : p.accessories)
                            std::printf("accy v%u bodyScale %d minRelevance %g loop %d %s %s\n", a.version, int(a.bodyScale), a.minRelevance,
                                        int(!a.loopAnimation.empty()), name.c_str(), a.mesh.c_str());
                    tracers += p.tracers.size();
                    towards += p.towards.size();
                    projectiles += p.projectiles.size();
                    for (const tr::SfxTracer& t : p.tracers) ++tracerTargets[t.target];
                    for (const tr::SfxParticleTowards& t : p.towards) ++towardsTargets[t.location * 100 + t.sourceAccessory];
                    particles += p.particles.size();
                    lights += p.lights.size();
                    beams += p.beams.size();
                    targetBeams += p.targetBeams.size();
                    for (const tr::SfxTargetBeam& t : p.targetBeams) ++targetBeamVersions[t.beam.version * 10 + (t.chain ? 1 : 0)];
                    opacities += p.opacities.size();
                    transporters += p.transporters.size();
                    sounds += p.sounds.size();
                    shakes += p.cameraShakes.size();
                    hues += p.hueBodies.size();
                    for (const tr::SfxScreenFilter& f : p.screenFilters)
                        std::printf("screen filter package %s: marker %u type %u technique %u variant %u %u ms (+0x10 %u, %.2f) %s %s keys %zu %zu %zu %zu\n",
                                    name.c_str(), f.marker, f.type, f.technique, f.variant, f.durationMs, f.value10, f.value20, f.overlay.c_str(),
                                    f.distort.c_str(), f.intensity.keys.size(), f.alpha.keys.size(), f.distortion.keys.size(), f.overlayAlpha.keys.size());
                    for (const tr::SfxHueBody& h : p.hueBodies)
                        std::printf("hue body package %s: marker %u target %u %u ms colour %u %u %u\n", name.c_str(), h.marker, h.target, h.durationMs, h.r, h.g, h.b);
                    // RASA_PKGSCAN=transporters: packages with a TRN2 / TRNS overlay or an AOPC opacity event.
                    if (std::string(envValue("RASA_PKGSCAN")) == "transporters" && (!p.transporters.empty() || !p.opacities.empty())) {
                        std::printf("overlay package %s:", name.c_str());
                        for (const tr::SfxTransporter& t : p.transporters)
                            std::printf(" [%s v%u marker %u %u ms %s / %s / %s proj %u / %u / %u cp %u]", t.two ? "TRN2" : "TRNS", t.version, t.marker,
                                        t.durationMs, t.diffuse.texture.c_str(), t.detail.texture.c_str(), t.decal.texture.c_str(),
                                        t.diffuse.projection, t.detail.projection, t.decal.projection, t.connectionPoint);
                        // RASA_PKGCURVES=1: each TRN2 overlay's colour curves (loop flag and keys).
                        if (envValue("RASA_PKGCURVES"))
                            for (const tr::SfxTransporter& t : p.transporters) {
                                const tr::SfxCurve* curves[4] = {&t.colourR, &t.colourG, &t.colourB, &t.colourA};
                                for (int c = 0; c < 4; ++c) {
                                    std::printf("\n    marker %u colour %c loop %d:", t.marker, "RGBA"[c], int(curves[c]->loop));
                                    for (const auto& k : curves[c]->keys) std::printf(" %.3f:%.3f", k.first, k.second);
                                }
                            }
                        for (const tr::SfxOpacity& o : p.opacities) {
                            std::printf(" [AOPC marker %u target %u %u ms selector %u loop %d keys", o.marker, o.target, o.durationMs, o.unknown10, int(o.loop));
                            for (const auto& k : o.keys) std::printf(" %.2f:%.2f", k.first, k.second);
                            std::printf("]");
                        }
                        std::printf("\n");
                    }
                    // RASA_PKGSCAN=projectiles: every PROJ with its fields (tr::SfxProjectile).
                    if (std::string(envValue("RASA_PKGSCAN")) == "projectiles")
                        for (const tr::SfxProjectile& j : p.projectiles)
                            std::printf("projectile %s: v%u marker %u mesh %s particle %s velocity %.2f launch cp %u target cp %u location %u "
                                        "zombie %d ms anim %s loop %s accessory cp %u anim pkg %s loop pkg %s gravity %.3f arrival %s\n",
                                        name.c_str(), j.version, j.marker, j.projectile.c_str(), j.particle.c_str(), j.velocity, j.launchCp,
                                        j.targetCp, j.location, j.zombieDurationMs, j.animation.c_str(), j.loopAnimation.c_str(), j.accessoryCp,
                                        j.animationPackage.c_str(), j.loopAnimationPackage.c_str(), j.gravity, j.arrivalPackage.c_str());
                    // RASA_PKGSCAN=bodyparticles: every PFX / PFXP / PFXS (tr::SfxParticle / SfxParticleAtBody).
                    if (std::string(envValue("RASA_PKGSCAN")) == "bodyparticles") {
                        for (const tr::SfxParticle& q : p.plainParticles)
                            std::printf("PFX %s: %s v%u marker %u location %u cp %u accessory %u end cp %u orientation %u hue %d\n", name.c_str(),
                                        q.file.c_str(), q.version, q.marker, q.location, q.startContactPoint, q.accessory, q.endContactPoint,
                                        q.orientation, q.hue ? 1 : 0);
                        for (const tr::SfxParticleAtBody& q : p.bodyParticles)
                            std::printf("%s %s: %s v%u marker %u location %u hue %d\n", q.surface ? "PFXS" : "PFXP", name.c_str(), q.file.c_str(),
                                        q.version, q.marker, q.location, q.hue ? 1 : 0);
                    }
                    // RASA_PKGSCAN=accessories: every ACCY with its connection point, target mode and accessory selector.
                    if (std::string(envValue("RASA_PKGSCAN")) == "accessories")
                        for (const tr::SfxAccessory& a : p.accessories)
                            std::printf("accessory %s: %s v%u marker %u cp %u target %u accessory %u follow %d phases [%s | %s] [%s | %s] [%s | %s]\n",
                                        name.c_str(), a.mesh.c_str(), a.version, a.marker, a.contactPoint, a.target, a.accessory, a.follow ? 1 : 0,
                                        a.animation.c_str(), a.phaseAsset0.c_str(), a.loopAnimation.c_str(), a.phaseAsset1.c_str(),
                                        a.endAnimation.c_str(), a.phaseAsset2.c_str());
                    // RASA_PKGSCAN=shakes: every CAM! with its marker, target mode and near / far distances and magnitudes.
                    if (std::string(envValue("RASA_PKGSCAN")) == "shakes")
                        for (const tr::SfxCameraShake& c : p.cameraShakes)
                            std::printf("shake %s marker %u target %u near %.2f / %.3f far %.2f / %.3f\n", name.c_str(), c.marker, c.target,
                                        c.nearDist, c.nearMag, c.farDist, c.farMag);
                    // RASA_PKGSCAN=sounds: every SND with its audio set, connection point and selector.
                    if (std::string(envValue("RASA_PKGSCAN")) == "sounds")
                        for (const tr::SfxSound& s : p.sounds)
                            std::printf("sound %s: set %u marker %u target %u cp %u selector %u fade %d %.0f ms\n", name.c_str(), s.audioSet,
                                        s.marker, s.target, s.connectionPoint, s.selector, s.fadeOnStop ? 1 : 0, s.fadeMs);
                    // RASA_PKGSCAN=tracers: packages with an accessory tracer or a particles-towards event, with their assets.
                    if (std::string(envValue("RASA_PKGSCAN")) == "tracers") {
                        for (const tr::SfxTracer& t : p.tracers)
                            std::printf("tracer package %s: %s target %u points %u -> %u, %u ms, + 0x28 %u, marker %u\n", name.c_str(), t.asset.c_str(),
                                        t.target, t.contactPoint1, t.contactPoint2, t.durationMs, t.value28, t.marker);
                        for (const tr::SfxParticleTowards& t : p.towards)
                            if (t.location == 0 && t.sourceAccessory == 0)
                                std::printf("towards package %s: %s points %u -> %u, marker %u\n", name.c_str(), t.file.c_str(), t.startContactPoint,
                                            t.endContactPoint, t.marker);
                    }
                    // RASA_PKGSCAN=timers: packages with a TIME event, with the markers and files of their particle attaches.
                    if (std::string(envValue("RASA_PKGSCAN")) == "timers" && !p.timers.empty()) {
                        std::printf("timer package %s: timers", name.c_str());
                        for (const tr::SfxTimer& t : p.timers) std::printf(" [%u -> %u, %.2f-%.2f s, %.1f s]", t.marker, t.fires, t.minDelay, t.maxDelay, t.duration);
                        for (const tr::SfxParticleAttach& a : p.particles)
                            std::printf("; pfx %u %s%s", a.marker, a.file.c_str(), assets.exists(a.file) ? "" : " (missing)");
                        std::printf("\n");
                    }
                    for (const tr::SfxTimer& t : p.timers) {
                        ++timerFires[t.fires];
                        if (t.fireAtOnce) ++timersAtOnce;
                    }
                } catch (const std::exception& e) {
                    if (++failed <= 5) std::printf("pkg %s: %s\n", name.c_str(), e.what());
                }
            }
            for (const auto& [t, n] : tags) {
                const char tagName[5] = {char(t & 0xff), char((t >> 8) & 0xff), char((t >> 16) & 0xff), char(t >> 24), 0};
                std::printf("pkg event %s: %zu (e.g. %s); markers", tagName, n, tagExample[t].c_str());
                for (const auto& [m, c] : markers[t]) std::printf(" %u x%zu", m, c);
                std::printf("\n");
            }
            std::printf("pkg scan: %zu packages, %zu failed; %zu accessories, %zu particle attaches, %zu lights, %zu beams, %zu opacities, %zu "
                        "transporter overlays, %zu sounds, %zu camera shakes, %zu hue bodies\n",
                        packages, failed, accessories, particles, lights, beams, opacities, transporters, sounds, shakes, hues);
            std::printf("pkg BEAM events: %zu (version x10 + chain:", targetBeams);
            for (const auto& [v, n] : targetBeamVersions) std::printf(" %u x%zu", v, n);
            std::printf(")\n");
            std::printf("pkg parsed: %zu tracers (targets", tracers);
            for (const auto& [t, n] : tracerTargets) std::printf(" %u x%zu", t, n);
            std::printf("), %zu particles-towards (source,target", towards);
            for (const auto& [t, n] : towardsTargets) std::printf(" %u,%u x%zu", t / 100, t % 100, n);
            std::printf("), %zu projectiles\n", projectiles);
            std::printf("pkg timers: %zu fire at once; fire markers", timersAtOnce);
            for (const auto& [m, c] : timerFires) std::printf(" %u x%zu", m, c);
            std::printf("\n");
        }
        // RASA_STATEPKGSCAN=1: the usable state packages (usabledata.specialFX with previous state 97, the steady states the world view
        // shows) - per event type how many wait for marker 0 (fired when the state starts), for a marker a TIME event of the same package
        // fires, or for another (animation markers, scripts); and the persistent ones among them (lights / beams of duration 0).
        if (envValue("RASA_STATEPKGSCAN")) {
            const tr::py::Object* table = data.global("generated.client.usabledata", "specialFX");
            std::map<std::string, std::map<std::string, size_t>> counts;
            std::set<std::string> seen;
            std::map<std::string, std::vector<std::string>> examples;
            size_t packages = 0;
            for (const auto& e : table ? table->entries : decltype(table->entries){}) {
                const tr::py::Object* key = e.first.get();
                if (!tr::py::isInt(e.second.get()) || tr::py::length(key) != 3 || tr::py::asInt(tr::py::item(key, 2)) != 97) continue;
                std::string name;
                try { name = data.stringById(int32_t(tr::py::asInt(e.second.get()))); } catch (const std::exception&) { continue; }
                if (!seen.insert(tr::toLowerAscii(name)).second || !assets.exists(name)) continue;
                ++packages;
                try {
                    const tr::SfxPackage p = tr::readSfxPackage(assets.read(name));
                    std::set<uint32_t> timerFires;
                    for (const tr::SfxTimer& t : p.timers) timerFires.insert(t.fires);
                    auto kind = [&](uint32_t m) { return m == 0 ? "start" : timerFires.count(m) ? "timer" : "other"; };
                    auto note = [&](const std::string& type, uint32_t m) {
                        ++counts[type][kind(m)];
                        if (std::string(kind(m)) != "start" && examples[type + " " + kind(m)].size() < 3)
                            examples[type + " " + kind(m)].push_back(name + " (" + tr::animMarkerTypeName(int(m)) + ")");
                    };
                    for (const auto& a : p.accessories) note("accessory", a.marker);
                    for (const auto& a : p.particles) {
                        note("particles", a.marker);
                        if (a.accessory) note("particles on accessory " + std::to_string(a.accessory), a.marker);
                    }
                    for (const auto& l : p.lights) {
                        note(l.durationMs ? "light (timed)" : "light (persistent)", l.marker);
                        if (l.accessory) note("light on accessory " + std::to_string(l.accessory), l.marker);
                    }
                    for (const auto& b : p.beams) note(b.durationMs ? "beam (timed)" : "beam (persistent)", b.marker);
                    for (const auto& t : p.timers) note("timer", t.marker);
                } catch (const std::exception&) {
                }
            }
            std::printf("state package scan: %zu packages\n", packages);
            for (const auto& [type, byKind] : counts) {
                std::printf("  %s:", type.c_str());
                for (const auto& [k, n] : byKind) std::printf(" %s %zu", k.c_str(), n);
                std::printf("\n");
            }
            for (const auto& [what, list] : examples) {
                std::printf("  e.g. %s:", what.c_str());
                for (const std::string& x : list) std::printf(" %s", x.c_str());
                std::printf("\n");
            }
        }
        // RASA_PFXSCAN=1: how often the particle features the simulator lacks are used - groups by primitive, sorted groups (by sort
        // order), zBias values, groups with emit-from-particle (PEMT) / bounce (BONC) operators - with a few example files each.
        if (envValue("RASA_PFXSCAN")) {
            size_t files = 0, groups = 0;
            std::map<std::string, size_t> counts;
            std::map<std::string, std::vector<std::string>> examples;
            auto note = [&](const std::string& what, const std::string& file) {
                ++counts[what];
                auto& list = examples[what];
                if ((list.size() < 4 || std::string(envValue("RASA_PFXSCAN")) == "all") && std::find(list.begin(), list.end(), file) == list.end()) list.push_back(file);
            };
            std::function<void(const tr::ParticleOperator&, std::set<std::string>&)> walk = [&](const tr::ParticleOperator& op,
                                                                                               std::set<std::string>& kinds) {
                if (op.kind == tr::ParticleOperatorKind::EmitFromParticle) kinds.insert(op.enabled ? "PEMT" : "PEMT (disabled)");
                if (op.kind == tr::ParticleOperatorKind::Bounce) kinds.insert(op.enabled ? "BONC" : "BONC (disabled)");
                if (op.kind == tr::ParticleOperatorKind::Vortex) kinds.insert("VORT");
                std::function<void(const tr::ParticleGenerator&)> gens = [&](const tr::ParticleGenerator& g) {
                    if (g.kind == tr::ParticleGeneratorKind::Geo) kinds.insert("GEOG");
                    for (const tr::ParticleGenerator& c : g.children) gens(c);
                };
                for (const tr::ParticleGenerator* g : {&op.emitter.rate, &op.emitter.point, &op.emitter.velocity, &op.generator}) gens(*g);
                for (const tr::ParticleOperator& c : op.children) walk(c, kinds);
            };
            for (const std::string& name : assets.namesWithExtension(".pfx")) {
                ++files;
                try {
                    const tr::ParticleSystem system = tr::readParticleSystem(assets.read(name));
                    for (const tr::ParticleGroup& g : system.groups) {
                        ++groups;
                        static const char* kPrimitives[] = {"point", "line", "sprite", "aligned sprite", "oriented sprite"};
                        note(std::string("primitive ") + (g.primitive < 5 ? kPrimitives[g.primitive] : "other"), name);
                        if (g.sorted) note("sorted, order " + std::to_string(g.sortOrder), name);
                        if (g.zBias) note("zBias " + std::to_string(g.zBias), name);
                        note(std::string("enabled ") + (g.enabled ? "yes" : "no") + ", fogEnabled " + std::to_string(g.fogEnabled) + ", v" + std::to_string(g.version), name);
                        if (!g.enabled) note("stored disabled", name);
                        std::set<std::string> kinds;
                        walk(g.op, kinds);
                        for (const std::string& k : kinds) note("group with " + k, name);
                        if (kinds.count("PEMT")) note(std::string("PEMT in ") + (&g == &system.groups.front() ? "the first group" : "a later group"), name);
                    }
                } catch (const std::exception& e) {
                    note("FAILED", name);
                }
            }
            std::printf("pfx scan: %zu files, %zu groups\n", files, groups);
            for (const auto& [what, n] : counts) {
                std::printf("  %-28s %5zu  e.g.", what.c_str(), n);
                for (const std::string& f : examples[what]) std::printf(" %s", f.c_str());
                std::printf("\n");
            }
        }
        // RASA_PFXDURATIONS=1: every .pfx's duration (ParticleInstance::duration, the engine's FUN_00584690 rule): never ending (100000) or
        // finite - those stop being Enabled after it and are deleted once their particles are gone; how long a finite one lasts (stepping
        // at 30 Hz until not alive, 60 s at most).
        if (envValue("RASA_PFXDURATIONS")) {
            size_t endless = 0, finite = 0, zero = 0, failed = 0, gone = 0;
            std::map<int, size_t> byDuration;   // whole seconds
            for (const std::string& file : assets.namesWithExtension(".pfx")) {
                try {
                    const tr::ParticleSystem system = tr::readParticleSystem(assets.read(file));
                    ParticleInstance instance(system, identityMatrix(), 1u);
                    const float d = instance.duration();
                    if (d >= 100000.0f) { ++endless; continue; }
                    if (d <= 0.0f) ++zero; else ++finite;
                    ++byDuration[int(d)];
                    float t = 0;
                    while (t < 60.0f && instance.update(1.0f / 30.0f)) t += 1.0f / 30.0f;
                    if (t < 60.0f) ++gone;
                    if (std::string(envValue("RASA_PFXDURATIONS")) == "all") std::printf("  pfx %s duration %.2f s, gone after %.2f s\n", file.c_str(), d, t);
                } catch (const std::exception&) {
                    ++failed;
                }
            }
            std::printf("pfx durations: %zu endless, %zu finite, %zu zero, %zu unreadable; %zu of the finite / zero gone within 60 s\n", endless,
                        finite, zero, failed, gone);
            for (const auto& [s, n] : byDuration) std::printf("  %d s: %zu\n", s, n);
        }
        // RASA_PFXRUN=<file.pfx>[,seconds]: run one particle system on its own (identity frame, 30 steps a second) and print each
        // group's particle count and extent every half second - checks emit-from-particle (a group fed by the previous one), bounce
        // and terminate-outside domains.
        if (const char* spec = envValue("RASA_PFXRUN")) {
            std::string file = spec;
            float seconds = 3.0f;
            if (const size_t comma = file.find(','); comma != std::string::npos) {
                seconds = std::strtof(file.c_str() + comma + 1, nullptr);
                file = file.substr(0, comma);
            }
            try {
                const tr::ParticleSystem system = tr::readParticleSystem(assets.read(file));
                // RASA_PFXTREE=1: the operator trees first (kind, enabled, emitter rate / domain details).
                if (envValue("RASA_PFXTREE")) {
                    auto tag = [](uint32_t t) { return std::string{char(t >> 24), char(t >> 16), char(t >> 8), char(t)}; };
                    std::function<std::string(const tr::ParticleGenerator&)> gen = [&](const tr::ParticleGenerator& g) {
                        std::string out = tag(g.tag);
                        if (g.kind == tr::ParticleGeneratorKind::Constant) out += "(" + std::to_string(g.value.x) + ")";
                        if (g.kind == tr::ParticleGeneratorKind::Uniform) out += "(" + std::to_string(g.minimum) + ".." + std::to_string(g.maximum) + ")";
                        if (g.kind == tr::ParticleGeneratorKind::Keys)
                            for (const tr::ParticleKey& k : g.keys) out += " [" + std::to_string(k.time) + ":" + std::to_string(k.value.x) + "]";
                        if (!g.children.empty()) {
                            out += "{";
                            for (const tr::ParticleGenerator& c : g.children) out += gen(c) + " ";
                            out += "}";
                        }
                        return out;
                    };
                    std::function<void(const tr::ParticleOperator&, int)> tree = [&](const tr::ParticleOperator& op, int depth) {
                        std::printf("%*s%s%s", depth * 2, "", tag(op.tag).c_str(), op.enabled ? "" : " (off)");
                        if (op.kind == tr::ParticleOperatorKind::Emit || op.kind == tr::ParticleOperatorKind::EmitFromParticle)
                            std::printf(" rate %s lifetime %s size %s growth %s velocity %s stretch %s colour %s", gen(op.emitter.rate).c_str(),
                                        gen(op.emitter.lifetime).c_str(), gen(op.emitter.size).c_str(), gen(op.emitter.growth).c_str(),
                                        gen(op.emitter.velocity).c_str(), gen(op.emitter.stretch).c_str(), gen(op.emitter.colour).c_str());
                        if (op.kind == tr::ParticleOperatorKind::Sequence)
                            for (const tr::ParticleStage& st : op.stages) std::printf(" [%.2f -> %d]", st.time, st.child);
                        if (op.kind == tr::ParticleOperatorKind::ApplyAfter) std::printf(" after %.2f", op.time);
                        if (op.kind == tr::ParticleOperatorKind::TargetColour || op.kind == tr::ParticleOperatorKind::TargetAlpha)
                            std::printf(" target %.3f %.3f %.3f %.3f rate %.3f", op.target.x, op.target.y, op.target.z, op.target.w, op.time);
                        if (op.kind == tr::ParticleOperatorKind::Vortex || op.kind == tr::ParticleOperatorKind::Gravity ||
                            op.kind == tr::ParticleOperatorKind::Accelerate)
                            std::printf(" vector %.2f %.2f %.2f axis %.2f %.2f %.2f coefficient %.4f", op.vector.x, op.vector.y, op.vector.z,
                                        op.axis.x, op.axis.y, op.axis.z, op.coefficient);
                        if (op.kind == tr::ParticleOperatorKind::Emit) std::printf(" point %s", gen(op.emitter.point).c_str());
                        if (op.kind == tr::ParticleOperatorKind::Bounce || op.kind == tr::ParticleOperatorKind::TerminateOutside)
                            std::printf(" friction %.3f resilience %.3f cutoff %.3f domain %d centre %.2f %.2f %.2f dim %.2f %.2f %.2f rot %.1f %.1f %.1f "
                                        "normal %.2f %.2f %.2f dist %.2f radius %.2f invert %d", op.friction, op.resilience, op.cutoff, int(op.domain.kind),
                                        op.domain.centre.x, op.domain.centre.y, op.domain.centre.z, op.domain.dimension.x, op.domain.dimension.y,
                                        op.domain.dimension.z, op.domain.rotation.x, op.domain.rotation.y, op.domain.rotation.z, op.domain.normal.x,
                                        op.domain.normal.y, op.domain.normal.z, op.domain.distance, op.domain.radius, int(op.domain.invert));
                        std::printf("\n");
                        for (const tr::ParticleOperator& c : op.children) tree(c, depth + 1);
                    };
                    for (const tr::ParticleGroup& g : system.groups) {
                        std::printf("group %s (stored enabled %d, frame %d, max %u, zBias %u%s)\n", g.name.c_str(), int(g.enabled), g.referenceFrame, g.maxParticles, g.zBias,
                                    g.sorted ? g.sortOrder ? ", sorted 1" : ", sorted 0" : "");
                        tree(g.op, 1);
                    }
                }
                ParticleInstance instance(system, identityMatrix(), 12345u);
                std::map<std::string, std::vector<std::vector<tr::Vec3>>> geoPoints;
                instance.setGeoPoints([&](const std::string& geo) -> const std::vector<std::vector<tr::Vec3>>* {
                    auto it = geoPoints.find(geo);
                    if (it == geoPoints.end()) {
                        std::vector<std::vector<tr::Vec3>> pieces;
                        try {
                            for (const tr::GeoPiece& piece : tr::readGeo(assets.read(geo)).pieces) {
                                pieces.emplace_back();
                                for (const tr::GeoVertex& v : piece.vertices) pieces.back().push_back(v.position);
                            }
                        } catch (const std::exception&) {
                        }
                        std::printf("  GEOG %s: %zu pieces\n", geo.c_str(), pieces.size());
                        it = geoPoints.emplace(geo, std::move(pieces)).first;
                    }
                    return &it->second;
                });
                const float dt = 1.0f / 30.0f;
                for (int step = 1; step <= int(seconds * 30.0f + 0.5f); ++step) {
                    instance.update(dt);
                    if (step % 15) continue;
                    std::printf("%5.1f s:", step * dt);
                    for (size_t g = 0; g < system.groups.size(); ++g) {
                        std::vector<MeshVertex> quads;
                        instance.buildQuads(g, tr::Vec3{1, 0, 0}, tr::Vec3{0, 1, 0}, quads);
                        float lo = 1e30f, hi = -1e30f;
                        for (const MeshVertex& v : quads) {
                            lo = std::min(lo, v.positionY);
                            hi = std::max(hi, v.positionY);
                        }
                        std::printf("  %s %zu", system.groups[g].name.c_str(), quads.size() / 6);
                        if (!quads.empty()) {
                            float edge = 0, alpha = 0;
                            for (size_t q = 0; q + 6 <= quads.size(); q += 6) {
                                const MeshVertex &a = quads[q], &b = quads[q + 1];
                                edge += std::sqrt((a.positionX - b.positionX) * (a.positionX - b.positionX) +
                                                  (a.positionY - b.positionY) * (a.positionY - b.positionY) +
                                                  (a.positionZ - b.positionZ) * (a.positionZ - b.positionZ));
                                alpha += float(a.colour >> 24);
                            }
                            const float n = float(quads.size() / 6);
                            std::printf(" (y %.2f..%.2f, edge %.2f m, alpha %.0f, colour %08x)", lo, hi, edge / n, alpha / n, quads[0].colour);
                        }
                    }
                    std::printf("\n");
                }
            } catch (const std::exception& e) {
                std::printf("pfx run: %s\n", e.what());
            }
        }
        // RASA_TEXTWRITETEST=<folder>: every language module written as Python source (tr::moduleSource) and read back
        // (tr::evaluateSource) must give the same values; the sources are left in the folder (for a check with Python itself). Then
        // game.zip is rewritten with english missiontextlanguage as source (its .pyo removed, one text changed): the copy must hold
        // every other entry byte for byte and give the changed module.
        if (const char* folder = envValue("RASA_TEXTWRITETEST")) {
            size_t modules = 0, same = 0, entries = 0;
            for (const std::string& name : data.moduleNames()) {
                if (name.find(".language.") == std::string::npos) continue;
                ++modules;
                const tr::py::Object& globals = data.module(name);
                const std::string source = tr::py::moduleSource(globals);
                const tr::py::Ref back = tr::evaluateSource(tr::Bytes(source.begin(), source.end()), name);
                bool equal = tr::py::moduleSource(*back) == source;
                for (const auto& g : globals.entries) {
                    const std::string key = tr::py::asString(g.first.get());
                    if (key.compare(0, 2, "__") == 0) continue;
                    const tr::py::Object* other = tr::py::dictGet(back.get(), key);
                    equal = equal && other && tr::py::sourceLiteral(*other) == tr::py::sourceLiteral(*g.second);
                }
                same += equal ? 1 : 0;
                if (const tr::py::Object* lookup = tr::py::dictGet(&globals, "lookup")) entries += tr::py::length(lookup);
                if (!equal) std::printf("text write test: %s differs after the round trip\n", name.c_str());
                std::ofstream(std::string(folder) + "/" + name + ".py", std::ios::binary) << source;
            }
            std::printf("text write test: %zu language modules, %zu read back equal, %zu entries\n", modules, same, entries);
            try {
                const std::string module = "generated.client.language.english.missiontextlanguage";
                const std::string entry = data.moduleEntryName(module);
                tr::py::Ref edited = tr::py::deepCopy(std::shared_ptr<tr::py::Object>(&const_cast<tr::py::Object&>(data.module(module)), [](tr::py::Object*) {}));
                tr::py::Object* lookup = const_cast<tr::py::Object*>(tr::py::dictGet(edited.get(), "lookup"));
                const tr::py::Ref key = tr::py::makeTuple({tr::py::makeInt(1), tr::py::makeInt(1)});
                tr::py::dictPut(*lookup, key, tr::py::makeList({tr::py::makeText("Edited \xe2\x80\x99text\xc3\xa9 \xe6\xbc\xa2")}));
                const std::string source = tr::py::moduleSource(*edited);
                const std::string zipPath = std::string(folder) + "/game_test.zip";
                tr::ZipArchive original(data.path());
                const std::string sourceEntry = entry.substr(0, entry.size() - 4) + ".py";
                tr::writeZip(original, zipPath, {{sourceEntry, tr::Bytes(source.begin(), source.end())}}, {entry});
                tr::ZipArchive copy(zipPath);
                size_t identical = 0, compared = 0;
                for (const tr::ZipEntry& e : copy.entries()) {
                    if (e.name == sourceEntry) continue;
                    for (const tr::ZipEntry& o : original.entries())
                        if (o.name == e.name) {
                            ++compared;
                            identical += copy.readStored(e) == original.readStored(o) && copy.read(e) == original.read(o) ? 1 : 0;
                        }
                }
                tr::GameData reread(zipPath);
                const tr::py::Object* text = tr::py::item(tr::py::dictGetTuple(reread.global(module, "lookup"), {1, 1}), 0);
                std::printf("text write test: zip %zu -> %zu entries, %zu of %zu others identical, module from %s, text 1/1 \"%s\", %zu entries\n",
                            original.entries().size(), copy.entries().size(), identical, compared, reread.moduleEntryName(module).c_str(),
                            tr::py::asString(text).c_str(), tr::py::length(reread.global(module, "lookup")));
            } catch (const std::exception& e) {
                std::printf("text write test: FAILED: %s\n", e.what());
            }
        }
        // RASA_INGAMEMISSIONTEXT=<mission id>,...: an in-game check of the client mission tables written by the editor - for each mission
        // its name / log / opening texts (missionconversation types 1-3) and every objective's name (missionobjective slot 0) are pointed at
        // NEW missiontextlanguage entries "RASAEDIT TEST <what>: <the original text>" (English, both genders); the three tables and the
        // English missiontext go IN THE GAME FOLDER into the text patch as the Text workspace saves it (writeTestTextPatch: stored .py source,
        // game.zip untouched; an existing patch kept as <patch>.before-missiontext).
        if (const char* spec = envValue("RASA_INGAMEMISSIONTEXT")) {
            namespace fs = std::filesystem;
            try {
                std::vector<int64_t> missions;
                for (const char* p = spec; *p;) {
                    missions.push_back(std::strtoll(p, nullptr, 10));
                    while (*p && *p != ',') ++p;
                    if (*p == ',') ++p;
                }
                const std::string conv = "generated.client.missionconversation", objectives = "generated.client.missionobjective",
                                  textModule = "generated.client.language.english.missiontextlanguage";
                auto copyOf = [&](const std::string& module) {
                    return tr::py::deepCopy(std::shared_ptr<tr::py::Object>(&const_cast<tr::py::Object&>(data.module(module)), [](tr::py::Object*) {}));
                };
                tr::py::Ref convGlobals = copyOf(conv), objGlobals = copyOf(objectives), textGlobals = copyOf(textModule);
                tr::py::Object& convLookup = *const_cast<tr::py::Object*>(tr::py::dictGet(convGlobals.get(), "lookup"));
                tr::py::Object& objLookup = *const_cast<tr::py::Object*>(tr::py::dictGet(objGlobals.get(), "lookup"));
                tr::py::Object& textLookup = *const_cast<tr::py::Object*>(tr::py::dictGet(textGlobals.get(), "lookup"));
                int64_t next = 0;
                for (const std::string& module : data.moduleNames())
                    if (module.size() > 20 && module.compare(module.size() - 20, 20, ".missiontextlanguage") == 0)
                        for (const auto& e : data.global(module, "lookup")->entries) next = std::max(next, tr::py::asInt(tr::py::item(e.first.get(), 0)));
                ++next;
                auto key2 = [](int64_t a, int64_t b) { return tr::py::makeTuple({tr::py::makeInt(a), tr::py::makeInt(b)}); };
                auto newText = [&](const std::string& what, int64_t oldId) {
                    const tr::py::Object* old = tr::py::dictGetTuple(&textLookup, {oldId, 1});
                    const std::string text = "RASAEDIT TEST " + what + ": " + (old ? tr::py::asString(tr::py::item(old, 0)) : std::string());
                    const int64_t id = next++;
                    for (int64_t g : {1, 2}) tr::py::dictPut(textLookup, key2(id, g), tr::py::makeList({tr::py::makeText(text)}));
                    return id;
                };
                size_t changed = 0;
                for (int64_t m : missions) {
                    static const char* kTypes[] = {"", "name", "log", "offer"};
                    for (int64_t type = 1; type <= 3; ++type)
                        if (const tr::py::Object* e = tr::py::dictGetTuple(&convLookup, {m, type})) {
                            const int64_t id = newText(std::string("mission ") + kTypes[type], tr::py::asInt(tr::py::item(e, 0)));
                            tr::py::dictPut(convLookup, key2(m, type), tr::py::makeList({tr::py::makeInt(id)}));
                            ++changed;
                        }
                    std::vector<std::pair<tr::py::Ref, tr::py::Ref>> objectiveEdits;
                    for (const auto& e : objLookup.entries)
                        if (tr::py::asInt(tr::py::item(e.first.get(), 0)) == m) {
                            const tr::py::Object* tuple = tr::py::item(e.second.get(), 0);
                            const tr::py::Object* name = tr::py::item(tuple, 0);
                            if (!name || tr::py::isNone(name)) continue;
                            std::vector<tr::py::Ref> items;
                            for (size_t k = 0; k < tr::py::length(tuple); ++k) items.push_back(tuple->items[k]);
                            items[0] = tr::py::makeInt(newText("objective", tr::py::asInt(name)));
                            objectiveEdits.emplace_back(e.first, tr::py::makeList({tr::py::makeTuple(items)}));
                        }
                    for (const auto& [k, v] : objectiveEdits) {
                        tr::py::dictPut(objLookup, k, v);
                        ++changed;
                    }
                }
                std::string registered;
                const std::string patch = writeTestTextPatch(data, argv[1], {{conv, convGlobals}, {objectives, objGlobals}, {textModule, textGlobals}},
                                                             "missiontext", registered);
                tr::GameData check(std::vector<std::string>{patch, data.path()});
                size_t found = 0;
                for (int64_t m : missions)
                    if (const tr::py::Object* e = tr::py::dictGetTuple(check.global(conv, "lookup"), {m, 1}))
                        found += check.missionText(int32_t(tr::py::asInt(tr::py::item(e, 0))), 1).rfind("RASAEDIT TEST", 0) == 0;
                tr::ZipArchive written(patch);
                bool stored = true;
                for (const tr::ZipEntry& e : written.entries()) stored = stored && e.method == 0;
                std::printf("in-game mission text: %zu references changed for %zu mission(s); %zu mission names read back as test texts; all "
                            "entries stored %s; new text ids up to %lld; written to %s%s%s\n", changed, missions.size(), found,
                            stored ? "yes" : "NO", static_cast<long long>(next - 1), patch.c_str(), registered.empty() ? "" : "; ", registered.c_str());
            } catch (const std::exception& e) {
                std::printf("in-game mission text FAILED: %s\n", e.what());
            }
            return 0;
        }
        // RASA_GLMTEST=<out.glm>: write an archive of a few game files (a texture, a model, an animation, a text file, an empty file),
        // open it with GlmArchive and compare every entry; then rewrite one shipped archive's every entry and compare again.
        if (const char* out = envValue("RASA_GLMTEST")) {
            try {
                std::vector<tr::GlmSource> sources;
                for (const char* name : {"npc_hum_m_officer_v01_df.dds", "prop_hum_lamp_v02.geo", "m_idle_non_combat_v01.anm",
                                         "sky_foreas_bootcamp_d11.sky"})
                    sources.push_back(tr::GlmSource{name, assets.read(name), true, 0});
                sources.push_back(tr::GlmSource{"Empty_File.txt", {}, true, 0});
                sources.push_back(tr::GlmSource{"stored.bin", assets.read("prop_hum_lamp_v02.geo"), false, 1234567890});
                const std::vector<tr::GlmSource> expected = sources;
                tr::writeGlmArchive(out, sources);
                tr::GlmArchive glm(out);
                size_t matching = 0, compressed = 0;
                bool ordered = true, aligned = true;
                for (size_t k = 0; k < glm.entries().size(); ++k) {
                    const tr::GlmEntry& e = glm.entries()[k];
                    if (k && tr::toLowerAscii(glm.entries()[k - 1].name) >= tr::toLowerAscii(e.name)) ordered = false;
                    if (e.offset % 1024) aligned = false;
                    if (e.flags) ++compressed;
                    for (const tr::GlmSource& s : expected)
                        if (s.name == e.name && glm.read(e) == s.data && (s.timestamp == 0 || s.timestamp == e.timestamp)) ++matching;
                }
                const tr::GlmEntry* stored = glm.find("STORED.BIN");
                std::printf("glm write test: %zu entries, %zu read back equal, %zu compressed, %s, %s, stored entry %s\n", glm.entries().size(), matching,
                            compressed, ordered ? "sorted" : "NOT sorted", aligned ? "1 KiB aligned" : "NOT aligned",
                            stored && stored->flags == 0 ? "kept stored" : "WRONG");
                bool duplicateRefused = false;
                try {
                    tr::buildGlmArchive({tr::GlmSource{"a.txt", {1}, true, 0}, tr::GlmSource{"A.TXT", {2}, true, 0}});
                } catch (const tr::FormatError&) {
                    duplicateRefused = true;
                }
                // A whole shipped archive rewritten: every entry read back the same.
                const std::string source = assets.root() + "/data/sky.glm";
                tr::GlmArchive original(source);
                std::vector<tr::GlmSource> all;
                for (const tr::GlmEntry& e : original.entries()) all.push_back(tr::GlmSource{e.name, original.read(e), e.flags != 0, e.timestamp});
                const std::string copy = std::string(out) + ".sky.glm";
                tr::writeGlmArchive(copy, all);
                tr::GlmArchive rewritten(copy);
                size_t same = 0;
                for (const tr::GlmEntry& e : original.entries())
                    if (const tr::GlmEntry* r = rewritten.find(e.name); r && rewritten.read(*r) == original.read(e)) ++same;
                std::printf("glm rewrite test: sky.glm %zu entries, %zu equal after rewriting; duplicate names %s\n", original.entries().size(), same,
                            duplicateRefused ? "refused" : "NOT refused");
            } catch (const std::exception& e) {
                std::printf("glm write test FAILED: %s\n", e.what());
            }
        }
        // RASA_CATSCAN=1: parse every asset catalogue (tr::readCatalog); the load list's first record, duplicates, direct assets in it.
        if (envValue("RASA_CATSCAN")) {
            size_t files = 0, failed = 0, loadFirst = 0, directInLoad = 0, records = 0, assetsListed = 0;
            for (const std::string& name : assets.namesWithExtension(".cat")) {
                ++files;
                try {
                    const tr::Catalog c = tr::readCatalog(assets.read(name));
                    records += c.records.size();
                    if (!c.records.empty() && c.records.front().owner.empty()) {
                        ++loadFirst;
                        const std::set<std::string> load(c.records.front().assets.begin(), c.records.front().assets.end());
                        bool all = true;
                        for (const tr::CatalogAsset& a : c.direct) all = all && load.count(a.name) != 0;
                        directInLoad += all ? 1 : 0;
                    }
                    for (const tr::CatalogRecord& r : c.records) assetsListed += r.assets.size();
                } catch (const std::exception& e) {
                    if (++failed <= 5) std::printf("cat %s: %s\n", name.c_str(), e.what());
                }
            }
            std::printf("catalogues: %zu files, %zu failed, %zu with the load list first, %zu with every direct asset in it, %zu records, %zu "
                        "assets listed\n", files, failed, loadFirst, directInLoad, records, assetsListed);
            return 0;
        }
        // RASA_NAVSCAN=<folder>: read every server navmesh (<map>.nav, tr::readNavMesh); tiles, polygons, vertices, detail triangles,
        // off-mesh connections, polygons per flag / area, and files not read to their last byte. RASA_NAVSCAN_FILE=<name> prints that
        // file's per-tile counts (for a check against DotRecast's own reader).
        // RASA_NAVROUNDTRIP=<folder>: reads every <map>.nav and writes it back with tr::writeNavMesh; the bytes must be the same.
        if (const char* navFolder = envValue("RASA_NAVROUNDTRIP")) {
            size_t files = 0, same = 0;
            for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::u8path(navFolder))) {
                if (entry.path().extension() != ".nav") continue;
                ++files;
                std::ifstream in(entry.path(), std::ios::binary);
                const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const auto name = entry.path().filename().u8string();
                try {
                    const std::vector<uint8_t> written = tr::writeNavMesh(tr::readNavMesh(bytes));
                    if (written == bytes) ++same;
                    else {
                        size_t at = 0;
                        while (at < written.size() && at < bytes.size() && written[at] == bytes[at]) ++at;
                        std::printf("nav round trip %s: differs at byte %zu (%zu written, %zu read)\n", std::string(name.begin(), name.end()).c_str(), at,
                                    written.size(), bytes.size());
                    }
                } catch (const std::exception& e) {
                    std::printf("nav round trip %s: %s\n", std::string(name.begin(), name.end()).c_str(), e.what());
                }
            }
            std::printf("nav round trip: %zu / %zu files byte-identical\n", same, files);
            return 0;
        }
        if (const char* navFolder = envValue("RASA_NAVSCAN")) {
            size_t files = 0, failed = 0, inexact = 0, tiles = 0, polys = 0, verts = 0, detailTris = 0, offMesh = 0, offMeshPolys = 0;
            std::map<int, size_t> byFlags, byArea;
            const char* detailFile = envValue("RASA_NAVSCAN_FILE");
            std::vector<std::filesystem::path> paths;
            for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::u8path(navFolder)))
                if (entry.path().extension() == ".nav") paths.push_back(entry.path());
            std::sort(paths.begin(), paths.end());
            auto pathText = [](const std::filesystem::path& p) { const auto s = p.u8string(); return std::string(s.begin(), s.end()); };
            for (const auto& path : paths) {
                ++files;
                try {
                    const tr::NavMesh mesh = tr::readNavMeshFile(pathText(path));
                    if (mesh.trailingBytes) {
                        ++inexact;
                        std::printf("nav %s: %zu bytes after the last tile\n", pathText(path.filename()).c_str(), mesh.trailingBytes);
                    }
                    tiles += mesh.tiles.size();
                    for (const tr::NavTile& t : mesh.tiles) {
                        polys += t.polys.size();
                        verts += t.verts.size();
                        detailTris += t.detailTris.size() / 4;
                        offMesh += t.offMeshConnections.size();
                        for (const tr::NavPoly& p : t.polys) {
                            ++byFlags[p.flags];
                            ++byArea[p.area()];
                            offMeshPolys += p.type() != 0 ? 1 : 0;
                        }
                    }
                    if (detailFile && pathText(path.filename()) == detailFile) {
                        std::printf("%s: origin %.3f %.3f %.3f, tile %.2f x %.2f, max tiles %d, max polys %d, %d verts per poly\n", detailFile,
                                    mesh.origin.x, mesh.origin.y, mesh.origin.z, mesh.tileWidth, mesh.tileHeight, mesh.maxTiles, mesh.maxPolys,
                                    mesh.maxVertsPerPoly);
                        for (const tr::NavTile& t : mesh.tiles) {
                            double sum = 0;
                            for (const tr::Vec3& v : t.verts) sum += v.x + v.y + v.z;
                            std::printf("  tile %d,%d layer %d: %zu polys, %zu verts (sum %.3f), %zu detail meshes, %zu detail verts, %zu detail tris\n",
                                        t.x, t.y, t.layer, t.polys.size(), t.verts.size(), sum, t.detailMeshes.size(), t.detailVerts.size(),
                                        t.detailTris.size() / 4);
                        }
                    }
                } catch (const std::exception& e) {
                    ++failed;
                    std::printf("nav %s: %s\n", pathText(path.filename()).c_str(), e.what());
                }
            }
            std::printf("navmeshes: %zu files, %zu failed, %zu not read to the end; %zu tiles, %zu polygons, %zu vertices, %zu detail "
                        "triangles, %zu off-mesh connections (%zu off-mesh polygons)\n", files, failed, inexact, tiles, polys, verts, detailTris,
                        offMesh, offMeshPolys);
            for (const auto& f : byFlags) std::printf("  flags 0x%x: %zu polygons\n", f.first, f.second);
            for (const auto& a : byArea) std::printf("  area %d: %zu polygons\n", a.first, a.second);
            return 0;
        }
        // RASA_MKRSCAN=1: parse every animation marker file; markers per type, files whose markers lie past their animation's end.
        if (envValue("RASA_MKRSCAN")) {
            size_t files = 0, failed = 0, markers = 0, withAnim = 0, inside = 0, rewritten = 0;
            std::map<int, size_t> byType;
            for (const std::string& name : assets.namesWithExtension(".mkr")) {
                ++files;
                try {
                    const tr::Bytes data = assets.read(name);
                    const tr::AnimationMarkers m = tr::readAnimationMarkers(data);
                    if (tr::writeAnimationMarkers(m, tr::Bytes(data.begin(), data.begin() + 8)) == data) ++rewritten;
                    else if (++failed <= 5) std::printf("mkr %s: rewrite differs\n", name.c_str());
                    markers += m.markers.size();
                    // RASA_MKRLIST=<prefix>: lists the files with markers whose names start with it.
                    if (envValue("RASA_MKRLIST") && name.rfind(envValue("RASA_MKRLIST"), 0) == 0 && !m.markers.empty())
                        std::printf("mkr %s: %zu markers\n", name.c_str(), m.markers.size());
                    for (const tr::AnimMarker& k : m.markers) ++byType[k.type];
                    const std::string anim = name.substr(0, name.size() - 4) + ".anm";
                    if (assets.exists(anim)) {
                        ++withAnim;
                        const tr::Animation a = tr::readAnimation(assets.read(anim));
                        bool all = true;
                        for (const tr::AnimMarker& k : m.markers) all = all && k.timeMs <= uint32_t(a.duration * 1000.0f + 50.0f);
                        if (all) ++inside;
                    }
                } catch (const std::exception& e) {
                    if (++failed <= 5) std::printf("mkr %s: %s\n", name.c_str(), e.what());
                }
            }
            std::printf("mkr scan: %zu files, %zu failed, %zu markers; %zu with an .anm, %zu of them with every marker inside it; %zu rewritten "
                        "byte-identical\n", files, failed, markers, withAnim, inside, rewritten);
            for (const auto& [type, count] : byType) std::printf("  %2d %-20s %zu\n", type, tr::animMarkerTypeName(type), count);
        }
        // RASA_CONSTANTS=<module>: a game data module's integer constants (GameData::moduleConstants).
        if (const char* module = envValue("RASA_CONSTANTS")) {
            try {
                const auto constants = data.moduleConstants(module);
                std::printf("%s: %zu constants\n", module, constants.size());
                for (size_t k = 0; k < constants.size() && k < 8; ++k) std::printf("  %d %s\n", constants[k].first, constants[k].second.c_str());
            } catch (const std::exception& e) {
                std::printf("%s: %s\n", module, e.what());
            }
        }
        // RASA_PKGINFO=<name.pkg>: one special-FX package's events (accessories, particle attaches with target / contact point, lights).
        if (const char* pkg = envValue("RASA_PKGINFO")) {
            try {
                const tr::SfxPackage p = tr::readSfxPackage(assets.read(pkg));
                for (const tr::SfxAccessory& a : p.accessories)
                    std::printf("pkg %s accessory mesh %s anim %s package %s marker %u target %u cp %u accessory %u follow %d loop %s end %s\n", pkg,
                                a.mesh.c_str(), a.animation.c_str(), a.package.c_str(), a.marker, a.target, a.contactPoint, a.accessory, int(a.follow),
                                a.loopAnimation.c_str(), a.endAnimation.c_str());
                for (const tr::SfxParticleAttach& a : p.particles)
                    std::printf("pkg %s particles %s target %u contact point %u (v%u, marker %u, unknown2 %u, flag %d)\n", pkg, a.file.c_str(), a.target,
                                a.contactPoint, a.version, a.marker, a.accessory, int(a.flag));
                for (const tr::SfxTracer& t : p.tracers)
                    std::printf("pkg %s tracer %s target %u points %u -> %u, %u ms, + 0x28 %u (v%u, marker %u)\n", pkg, t.asset.c_str(), t.target,
                                t.contactPoint1, t.contactPoint2, t.durationMs, t.value28, t.version, t.marker);
                for (const tr::SfxParticleTowards& t : p.towards)
                    std::printf("pkg %s towards %s from %u:%u to %u:%u (v%u, marker %u, flag %d)\n", pkg, t.file.c_str(), t.location,
                                t.startContactPoint, t.sourceAccessory, t.endContactPoint, t.version, t.marker, int(t.hue));
                std::printf("pkg %s: %zu lights\n", pkg, p.lights.size());
                for (const tr::SfxLight& l : p.lights) {
                    std::printf("  light duration %u ms target %u contact point %u spot %d shadows %d priority %.2f\n", l.durationMs,
                                l.target, l.contactPoint, int(l.spot), int(l.castsShadows), l.priority);
                    static const char* names[9] = {"colourR", "colourG", "colourB", "colourA", "range", "falloff", "intensity", "penumbra", "cone"};
                    for (int k = 0; k < 9; ++k) {
                        const tr::SfxCurve& c = tr::sfxLightCurve(l, k);
                        std::printf("    %-10s loop %d:", names[k], int(c.loop));
                        for (const auto& key : c.keys) std::printf(" (%.3f s, %.3f)", key.first, key.second);
                        std::printf("\n");
                    }
                }
            } catch (const std::exception& e) {
                std::printf("pkg %s: %s\n", pkg, e.what());
            }
        }
        // RASA_CFGKEYTEST=<folder>: the archives in the order the game takes them (tr::configKeyOrder: the first wins), then
        // registerPatchArchive on that folder, a test game root holding tabula_rasa.cfg and a mods/ tree (GameConfig.h modcfg: moves an
        // old data/rasaedit_patch.glm / rasaedit_text.zip into mods/rasaedit, then writes the mods' [Paths] / [Data] lines). Prints what
        // it did, RasaEdit's patch key and whether the game takes it before its own archives - compare the cfg with the client mod
        // loader's (modloader.py SyncArchives) on a copy of the same folder: they must be byte-identical.
        if (const char* folder = envValue("RASA_CFGKEYTEST")) {
            for (size_t k = 0; k < assets.archives().size(); ++k)
                std::printf("cfg order %zu: %s\n", k, assets.archives()[k].configKey.c_str());
            std::printf("cfg test: %s\n", registerPatchArchive(folder).c_str());
            std::printf("cfg test: second run: %s\n", registerPatchArchive(folder).c_str());
            std::printf("cfg test: patch key %s, before the game's %s\n", patchArchiveKey(folder).c_str(), patchArchiveWins(folder) ? "yes" : "no");
        }        // RASA_WSSURVEY=1: per bone volume kind, whether the model's property group with id = that bone's index names a WSName (the
        // client's WalkableSurfaceManager::AddWalkableSurfaces, FUN_00925590 / FUN_00940840, looks it up that way), and which property
        // groups name a WSName on a bone without a volume.
        if (envValue("RASA_WSSURVEY")) {
            std::map<std::string, size_t> counts;
            std::map<std::string, std::string> windings;
            size_t windingSamples = 0, totalOut = 0, totalTris = 0;
            double slopeBins[4] = {0, 0, 0, 0};
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                tr::GeoFile file;
                try { file = tr::readGeoFile(assets.read(name)); } catch (const std::exception&) { continue; }
                auto wsName = [&](int32_t bone) -> const tr::GeoParameter* {
                    for (const tr::GeoPropertyGroup& g : file.properties)
                        if (g.id == bone)
                            for (const tr::GeoParameter& p : g.pairs)
                                if (p.key == "WSName") return &p;
                    return nullptr;
                };
                for (size_t b = 0; b < file.bones.size(); ++b) {
                    const tr::GeoFileBone& bone = file.bones[b];
                    std::string kinds;
                    try {
                        for (const tr::GeoBoneVolume& v : tr::readBoneVolumes(bone.boundingVolume)) kinds += tr::tagName(v.kind) + " ";
                    } catch (const std::exception&) { kinds = "unreadable "; }
                    const tr::GeoParameter* ws = wsName(int32_t(b));
                    if (kinds.empty() && !ws) continue;
                    const std::string key = (kinds.empty() ? std::string("no volume ") : kinds) + (ws ? "with WSName" : "without WSName");
                    if (++counts[key] <= 3 || name.find(envValue("RASA_WSSURVEY")) != std::string::npos)
                        std::printf("ws %s: bone %zu %s: %s%s\n", name.c_str(), b, bone.name.c_str(), key.c_str(),
                                    ws ? (" = " + ws->value).c_str() : "");
                    // Winding of closed-ish surfaces: triangles whose (b - a) x (c - a) points away from the surface's centre.
                    try {
                        for (const tr::GeoBoneVolume& v : tr::readBoneVolumes(bone.boundingVolume)) {
                            if (v.kind != tr::fourcc("BVWS") || v.vertices.empty()) continue;
                            tr::Vec3 c{};
                            for (const tr::Vec3& p : v.vertices) c = tr::Vec3{c.x + p.x, c.y + p.y, c.z + p.z};
                            const float n = float(v.vertices.size());
                            c = tr::Vec3{c.x / n, c.y / n, c.z / n};
                            size_t out = 0, tris = v.indices.size() / 3, up = 0;
                            for (size_t t = 0; t < tris; ++t) {
                                const tr::Vec3 &a = v.vertices[v.indices[3 * t]], &bb = v.vertices[v.indices[3 * t + 1]],
                                               &cc = v.vertices[v.indices[3 * t + 2]];
                                const tr::Vec3 e1{bb.x - a.x, bb.y - a.y, bb.z - a.z}, e2{cc.x - a.x, cc.y - a.y, cc.z - a.z};
                                const tr::Vec3 nn{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                                const tr::Vec3 m{(a.x + bb.x + cc.x) / 3 - c.x, (a.y + bb.y + cc.y) / 3 - c.y, (a.z + bb.z + cc.z) / 3 - c.z};
                                out += nn.x * m.x + nn.y * m.y + nn.z * m.z > 0;
                                up += nn.y > 0;
                                const float len = std::sqrt(nn.x * nn.x + nn.y * nn.y + nn.z * nn.z);
                                if (len > 0) {
                                    const float ny = nn.y / len;
                                    const size_t bin = ny > 0.7f ? 0 : ny > 0.3f ? 1 : ny > -0.3f ? 2 : 3;
                                    slopeBins[bin] += 1;
                                }
                            }
                            windings[name.find(envValue("RASA_WSSURVEY")) != std::string::npos ? name : std::string("(all shipped)")] +=
                                std::to_string(out) + "/" + std::to_string(tris) + " out, " + std::to_string(up) + " up; ";
                            if (++windingSamples <= 8)
                                std::printf("ws winding %s: %zu of %zu triangles face away from the centre, %zu face up\n", name.c_str(), out, tris, up);
                            totalOut += out;
                            totalTris += tris;
                        }
                    } catch (const std::exception&) {}
                }
                for (const tr::GeoPropertyGroup& g : file.properties)
                    for (const tr::GeoParameter& p : g.pairs)
                        if (p.key == "WSName" && (g.id < 0 || size_t(g.id) >= file.bones.size())) ++counts["WSName on a missing bone"];
            }
            for (const auto& c : counts) std::printf("ws survey: %s: %zu\n", c.first.c_str(), c.second);
            std::printf("ws winding: %zu of %zu surface triangles face away from their surface centre\n", totalOut, totalTris);
            std::printf("ws slopes: normal y > 0.7 (floor) %.0f, 0.3..0.7 %.0f, -0.3..0.3 (wall) %.0f, below %.0f\n", slopeBins[0], slopeBins[1],
                        slopeBins[2], slopeBins[3]);
            for (const auto& w : windings)
                if (w.first != "(all shipped)") std::printf("ws winding %s: %s\n", w.first.c_str(), w.second.c_str());
        }
        // RASA_GEOROUNDTRIP=1: every .geo read with tr::readGeoFile and written back must be byte-identical, and decodeGeoFile must
        // give what readGeo gives (piece / vertex / bone counts).
        if (envValue("RASA_GEOROUNDTRIP")) {
            size_t models = 0, identical = 0, failed = 0;
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                ++models;
                try {
                    const tr::Bytes original = assets.read(name);
                    const tr::GeoFile file = tr::readGeoFile(original);
                    const tr::Bytes written = tr::writeGeoFile(file);
                    if (written == original) {
                        ++identical;
                    } else {
                        size_t at = 0;
                        while (at < written.size() && at < original.size() && written[at] == original[at]) ++at;
                        std::printf("geo round trip DIFFERS: %s (sizes %zu / %zu, first difference at %zu)\n", name.c_str(), original.size(),
                                    written.size(), at);
                    }
                } catch (const std::exception& e) {
                    ++failed;
                    std::printf("geo round trip FAILED: %s: %s\n", name.c_str(), e.what());
                }
            }
            std::printf("geo round trip: %zu of %zu models byte-identical, %zu not read\n", identical, models, failed);
            // Bone collision volumes: decoded and written back byte-identical; which definition the BVOL radius follows.
            {
                size_t bones = 0, same = 0;
                std::map<std::string, size_t> radiusRule;
                for (const std::string& name : assets.namesWithExtension(".geo")) {
                    tr::GeoFile file;
                    try { file = tr::readGeoFile(assets.read(name)); } catch (const std::exception&) { continue; }
                    for (const tr::GeoFileBone& b : file.bones) {
                        if (b.boundingVolume.empty()) continue;
                        ++bones;
                        try {
                            const std::vector<tr::GeoBoneVolume> volumes = tr::readBoneVolumes(b.boundingVolume);
                            if (tr::writeBoneVolumes(volumes) == b.boundingVolume) ++same;
                            else std::printf("bone volume DIFFERS: %s bone %s\n", name.c_str(), b.name.c_str());
                            for (const tr::GeoBoneVolume& v : volumes) {
                                const std::string kind = tr::tagName(v.kind);
                                auto close = [&](float x) { return std::fabs(x - v.radius) <= 1e-3f * std::max(1.0f, v.radius); };
                                std::vector<std::pair<const char*, float>> candidates;
                                if (kind == "BVWS" && !v.vertices.empty()) {
                                    tr::Vec3 lo = v.vertices[0], hi = v.vertices[0];
                                    float origin = 0;
                                    for (const tr::Vec3& p : v.vertices) {
                                        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
                                        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
                                        origin = std::max(origin, std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z));
                                    }
                                    const tr::Vec3 c{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
                                    float fromCentre = 0;
                                    for (const tr::Vec3& p : v.vertices) {
                                        const float dx = p.x - c.x, dy = p.y - c.y, dz = p.z - c.z;
                                        fromCentre = std::max(fromCentre, std::sqrt(dx * dx + dy * dy + dz * dz));
                                    }
                                    const float dx = hi.x - lo.x, dy = hi.y - lo.y, dz = hi.z - lo.z;
                                    candidates = {{"farthest from the origin", origin}, {"farthest from the box centre", fromCentre},
                                                  {"half the box diagonal", 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz)}};
                                } else if (kind == "BVBX") {
                                    const tr::Vec3& h = v.halfExtents;
                                    const float half = std::sqrt(h.x * h.x + h.y * h.y + h.z * h.z);
                                    const float c = std::sqrt(v.centre.x * v.centre.x + v.centre.y * v.centre.y + v.centre.z * v.centre.z);
                                    candidates = {{"half diagonal", half}, {"centre distance + half diagonal", c + half}};
                                } else if (kind == "BVSP") {
                                    candidates = {{"sphere radius", v.sphereRadius}};
                                }
                                std::string rule = "none";
                                for (const auto& cand : candidates)
                                    if (close(cand.second)) {
                                        rule = cand.first;
                                        break;
                                    }
                                ++radiusRule[kind + ": " + rule];
                            }
                        } catch (const std::exception& e) {
                            std::printf("bone volume FAILED: %s bone %s: %s\n", name.c_str(), b.name.c_str(), e.what());
                        }
                    }
                }
                std::printf("bone volumes: %zu of %zu bones byte-identical\n", same, bones);
                for (const auto& r : radiusRule) std::printf("  radius %s: %zu\n", r.first.c_str(), r.second);
            }
            // Animations: read / write byte-identical, and every bone / material track's keys decoded and encoded again in the
            // same key chunk kind reproduce the stored bytes (the half / int16 / float encoders).
            size_t anims = 0, animIdentical = 0, animFailed = 0, tracks = 0, tracksReencoded = 0;
            float maxKeyError = 0;
            for (const std::string& name : assets.namesWithExtension(".anm")) {
                ++anims;
                try {
                    const tr::Bytes original = assets.read(name);
                    tr::AnimFile file = tr::readAnimFile(original);
                    if (tr::writeAnimFile(file) == original) ++animIdentical;
                    else std::printf("anm round trip DIFFERS: %s\n", name.c_str());
                    for (tr::AnimFileTrack& t : file.tracks) {
                        if (t.target != tr::fourcc("SKEL") && t.target != tr::fourcc("EFCT")) continue;
                        ++tracks;
                        tr::AnimFileTrack again = t;
                        if (t.target == tr::fourcc("SKEL")) tr::encodeAnimKeys(again, t.keyTag, tr::decodeAnimKeys(t));
                        else tr::encodeMaterialKeys(again, tr::decodeMaterialKeys(t));
                        if (again.keyData == t.keyData) {
                            ++tracksReencoded;
                        } else if (t.target == tr::fourcc("SKEL")) {
                            // Rotations are normalised on decoding, so int16 rotations may come back one step off: measure it.
                            const std::vector<tr::AnimKey> a = tr::decodeAnimKeys(t), b = tr::decodeAnimKeys(again);
                            for (size_t k = 0; k < a.size(); ++k) {
                                const float d[] = {a[k].rotation.x - b[k].rotation.x, a[k].rotation.y - b[k].rotation.y, a[k].rotation.z - b[k].rotation.z,
                                                   a[k].rotation.w - b[k].rotation.w, a[k].translation.x - b[k].translation.x, a[k].translation.y - b[k].translation.y,
                                                   a[k].translation.z - b[k].translation.z, a[k].scale.x - b[k].scale.x, a[k].time - b[k].time};
                                for (float x : d) maxKeyError = std::max(maxKeyError, std::fabs(x));
                            }
                        } else {
                            std::printf("anm material keys re-encode DIFFER: %s track %s\n", name.c_str(), t.name.c_str());
                        }
                    }
                } catch (const std::exception& e) {
                    ++animFailed;
                    std::printf("anm round trip FAILED: %s: %s\n", name.c_str(), e.what());
                }
            }
            std::printf("anm round trip: %zu of %zu animations byte-identical, %zu not read; keys re-encoded identically in %zu of %zu tracks, "
                        "largest decoded difference in the others %.6f\n",
                        animIdentical, anims, animFailed, tracksReencoded, tracks, maxKeyError);
        }
        // RASA_BLENDERSCHEMA=<file.json>: writes the Blender add-on's schema (every effect's parameters, connection points, ...).
        if (const char* where = envValue("RASA_BLENDERSCHEMA")) {
            const auto t0 = std::chrono::steady_clock::now();
            std::string error;
            BlenderSchemaStats stats;
            const bool ok = writeBlenderSchema(assets, where, error, &stats);
            std::printf("blender schema: %s - %zu models, %zu pieces, %zu effects, %.1f s%s%s\n", ok ? "written" : "FAILED", stats.models,
                        stats.pieces, stats.effects, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                        error.empty() ? "" : ": ", error.c_str());
        }
        // RASA_GLTFEXPORT=<model.geo>[,<anim.anm>...] with RASA_GLTFOUT=<file.gltf>: exports the model (and the animations; none
        // named = the model's own) with ModelExchange.
        if (const char* what = envValue("RASA_GLTFEXPORT")) {
            std::vector<std::string> parts;
            std::stringstream list(what);
            for (std::string part; std::getline(list, part, ',');)
                if (!part.empty()) parts.push_back(part);
            const char* out = envValue("RASA_GLTFOUT");
            if (!parts.empty() && out) {
                std::vector<std::string> anims(parts.begin() + 1, parts.end());
                if (anims.empty()) anims = modelOwnAnimations(assets, parts[0]);
                try {
                    const auto start = std::chrono::steady_clock::now();
                    const ModelExchangeReport report = exportModelGltf(assets, parts[0], anims, out);
                    std::printf("gltf export: %s with %zu animation(s) -> %zu files in %.2f s\n", parts[0].c_str(), anims.size(), report.written.size(),
                                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
                    for (const std::string& w : report.warnings) std::printf("gltf export warning: %s\n", w.c_str());
                } catch (const std::exception& e) {
                    std::printf("gltf export FAILED: %s\n", e.what());
                }
            }
        }
        // RASA_TANGENTCHECK=<n>: for the first n shipped pieces with tangent frames (TANGENT0 / TANGENT1), computeTangentFrames from
        // their positions, normals and UV set 0 against the stored vectors (mean dot product; 1 = same direction, -1 = opposite).
        if (const char* count = envValue("RASA_TANGENTCHECK")) {
            const size_t wanted = size_t(std::max(1, std::atoi(count)));
            size_t pieces = 0;
            double sumT = 0, sumB = 0, n = 0;
            size_t flippedB = 0, sameB = 0;
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                if (pieces >= wanted) break;
                tr::GeoModel geo;
                try { geo = tr::readGeo(assets.read(name)); } catch (const std::exception&) { continue; }
                for (const tr::GeoPiece& piece : geo.pieces) {
                    bool hasT = false;
                    for (const tr::VertexElement& e : piece.layout) hasT = hasT || (e.usage == 6 && e.usageIndex == 0);
                    if (!hasT || piece.vertices.empty() || pieces >= wanted) continue;
                    ++pieces;
                    std::vector<tr::Vec3> p, nn, t, b;
                    std::vector<tr::Vec2> uv;
                    for (const tr::GeoVertex& v : piece.vertices) {
                        p.push_back(v.position);
                        nn.push_back(v.normal);
                        uv.push_back(v.uv);
                    }
                    computeTangentFrames(p, nn, uv, piece.indices, t, b);
                    double pt = 0, pb = 0;
                    for (size_t k = 0; k < piece.vertices.size(); ++k) {
                        const tr::GeoVertex& v = piece.vertices[k];
                        auto unit = [](tr::Vec3 a) { const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); return l > 0 ? tr::Vec3{a.x / l, a.y / l, a.z / l} : a; };
                        const tr::Vec3 st = unit(v.tangent), sb = unit(v.binormal);
                        pt += st.x * t[k].x + st.y * t[k].y + st.z * t[k].z;
                        pb += sb.x * b[k].x + sb.y * b[k].y + sb.z * b[k].z;
                    }
                    pt /= double(piece.vertices.size());
                    pb /= double(piece.vertices.size());
                    sumT += pt;
                    sumB += pb;
                    n += 1;
                    if (pb < 0) ++flippedB; else ++sameB;
                }
            }
            std::printf("tangent check: %zu pieces, mean dot tangent %.3f, binormal %.3f (pieces with the binormal mostly opposite: %zu, same: %zu)\n", pieces,
                        n ? sumT / n : 0.0, n ? sumB / n : 0.0, flippedB, sameB);
        }
        // RASA_GLTFIMPORT=<file.gltf|.glb>: imports with ModelExchange (RASA_GLTFSOURCE names the source model for a file without one),
        // lists the files it would write and compares the model with its source: per piece of the same index, vertex count, the largest
        // distance from each source vertex to the nearest imported vertex, UVs, normals, skin bones by name; bones; contact points;
        // and each animation's keys against the source .anm (bind-adjusted where a component was left out).
        if (const char* importPath = envValue("RASA_GLTFPREVIEW") ? nullptr : envValue("RASA_GLTFIMPORT")) {
            try {
                ModelImportOptions options;
                if (const char* src = envValue("RASA_GLTFSOURCE")) options.source = src;
                // RASA_GLTFMODELNAME: write the model under this name (e.g. an existing map entity's model, to see a new model in
                // place); RASA_GLTFPREVIEW=1: the imported files override the archives' for this run (AssetLibrary::setOverride).
                if (const char* name = envValue("RASA_GLTFMODELNAME")) options.modelName = name;
                options.renameChangedTextures = envValue("RASA_GLTFRENAME") != nullptr;
                const auto start = std::chrono::steady_clock::now();
                const ModelImportResult result = importModelGltf(assets, importPath, options);
                std::printf("gltf import: %zu file(s) in %.2f s\n", result.files.size(),
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
                for (const ImportedFile& f : result.files) std::printf("  %s (%zu bytes): %s\n", f.name.c_str(), f.data.size(), f.note.c_str());
                for (const std::string& w : result.warnings) std::printf("gltf import warning: %s\n", w.c_str());
                // RASA_GLTFPATCH=1: the imported files into the game's patch archive (mods/rasaedit/archives/rasaedit_patch.glm), registered in
                // tabula_rasa.cfg - what the Blender panel's two buttons do. Changes the game folder.
                // RASA_GLTFPATCHONLY=<.ext,.ext>: only the imported files with those extensions (e.g. just the edited .mkr / .anm,
                // leaving the rebuilt model out of the archive).
                std::vector<ImportedFile> toPatch;
                for (const ImportedFile& f : result.files) {
                    const char* only = envValue("RASA_GLTFPATCHONLY");
                    if (!only) {
                        toPatch.push_back(f);
                        continue;
                    }
                    std::stringstream list(only);
                    for (std::string ext; std::getline(list, ext, ',');)
                        if (!ext.empty() && f.name.size() >= ext.size() &&
                            tr::toLowerAscii(f.name.substr(f.name.size() - ext.size())) == tr::toLowerAscii(ext)) {
                            toPatch.push_back(f);
                            break;
                        }
                }
                if (envValue("RASA_GLTFPATCH") && !toPatch.empty()) {
                    for (const ImportedFile& f : toPatch) std::printf("patch archive: adding %s\n", f.name.c_str());
                    std::printf("patch archive: %s\n", addToPatchArchive(argv[1], toPatch, &assets).c_str());
                    std::printf("tabula_rasa.cfg: %s\n", registerPatchArchive(argv[1]).c_str());
                    // The library re-mounted the archive: reads in this process see the new files.
                    size_t same = 0;
                    for (const ImportedFile& f : toPatch) {
                        tr::Bytes back;
                        same += assets.tryRead(f.name, back) && back == f.data ? 1 : 0;
                    }
                    std::printf("patch archive: %zu of %zu files read back equal in this session\n", same, toPatch.size());
                }
                if (const char* dump = envValue("RASA_GLTFIMPORTDIR"))
                    for (const ImportedFile& f : result.files) {
                        std::ofstream o(std::filesystem::path(dump) / f.name, std::ios::binary);
                        o.write(reinterpret_cast<const char*>(f.data.data()), std::streamsize(f.data.size()));
                    }
                if (!result.files.empty()) {
                    const tr::GeoModel built = tr::readGeo(result.files[0].data);
                    tr::Bytes sourceData;
                    const std::string sourceName = result.files[0].name;
                    if (assets.tryRead(sourceName, sourceData)) {
                        const tr::GeoModel original = tr::readGeo(sourceData);
                        std::printf("compare: pieces %zu / %zu, bones %zu / %zu, contact points %zu / %zu\n", original.pieces.size(), built.pieces.size(),
                                    original.bones.size(), built.bones.size(), original.contactPoints.size(), built.contactPoints.size());
                        size_t sameBones = 0;
                        for (size_t b = 0; b < std::min(original.bones.size(), built.bones.size()); ++b) {
                            const tr::GeoBone &x = original.bones[b], &y = built.bones[b];
                            if (x.name == y.name && x.parent == y.parent && std::memcmp(&x.rotation, &y.rotation, sizeof x.rotation) == 0 &&
                                std::memcmp(&x.translation, &y.translation, sizeof x.translation) == 0)
                                ++sameBones;
                        }
                        std::printf("compare: %zu bones identical (name, parent, bind)\n", sameBones);
                        for (size_t k = 0; k < std::min(original.pieces.size(), built.pieces.size()); ++k) {
                            const tr::GeoPiece &a = original.pieces[k], &b = built.pieces[k];
                            float worst = 0, worstUv = 0, worstNormal = 0;
                            size_t skinMismatch = 0;
                            const bool sameOrder = a.vertices.size() == b.vertices.size();   // RasaEdit's own export keeps the order
                            for (size_t vi = 0; vi < a.vertices.size(); ++vi) {
                                const tr::GeoVertex& va = a.vertices[vi];
                                float best = 1e30f;
                                const tr::GeoVertex* nearest = sameOrder ? &b.vertices[vi] : nullptr;
                                if (sameOrder) {
                                    const float dx = va.position.x - nearest->position.x, dy = va.position.y - nearest->position.y, dz = va.position.z - nearest->position.z;
                                    // Billboard centres (POSITION1) count too.
                                    const float cx = va.position1.x - nearest->position1.x, cy = va.position1.y - nearest->position1.y,
                                                cz = va.position1.z - nearest->position1.z;
                                    best = dx * dx + dy * dy + dz * dz + cx * cx + cy * cy + cz * cz;
                                }
                                static const std::vector<tr::GeoVertex> none;
                                const std::vector<tr::GeoVertex>& candidates = sameOrder ? none : b.vertices;
                                for (const tr::GeoVertex& vb : candidates) {
                                    const float dx = va.position.x - vb.position.x, dy = va.position.y - vb.position.y, dz = va.position.z - vb.position.z;
                                    // Vertices at one position (seams, hard edges) are told apart by their UVs and normals.
                                    const float nd = 1.0f - (va.normal.x * vb.normal.x + va.normal.y * vb.normal.y + va.normal.z * vb.normal.z);
                                    const float d = dx * dx + dy * dy + dz * dz + 1e-7f * (nd + std::fabs(va.uv.x - vb.uv.x) + std::fabs(va.uv.y - vb.uv.y));
                                    if (d < best) { best = d; nearest = &vb; }
                                }
                                if (!nearest) continue;
                                worst = std::max(worst, std::sqrt(std::max(0.0f, best)));
                                worstUv = std::max(worstUv, std::max(std::fabs(va.uv.x - nearest->uv.x), std::fabs(va.uv.y - nearest->uv.y)));
                                const float dot = va.normal.x * nearest->normal.x + va.normal.y * nearest->normal.y + va.normal.z * nearest->normal.z;
                                const float la = std::sqrt(va.normal.x * va.normal.x + va.normal.y * va.normal.y + va.normal.z * va.normal.z);
                                worstNormal = std::max(worstNormal, la > 0 ? 1.0f - dot / la : 0.0f);
                                if (a.skinned && b.skinned) {
                                    const uint32_t ia = tr::blendIndex(va, 0), ib = tr::blendIndex(*nearest, 0);
                                    const std::string na = ia < a.skinBones.size() ? a.skinBones[ia] : "", nb = ib < b.skinBones.size() ? b.skinBones[ib] : "";
                                    if (tr::toLowerAscii(na) != tr::toLowerAscii(nb) && tr::blendWeight(va, 0) > 0.6f) {
                                        if (++skinMismatch <= 2) {
                                            auto describe = [](const tr::GeoPiece& p, const tr::GeoVertex& v) {
                                                std::string s;
                                                for (uint32_t i = 0; i < 3; ++i) {
                                                    const uint32_t slot = tr::blendIndex(v, i);
                                                    s += (slot < p.skinBones.size() ? p.skinBones[slot] : "?") + "=" + std::to_string(tr::blendWeight(v, i)) + " ";
                                                }
                                                return s;
                                            };
                                            std::printf("    skin differs at (%.3f %.3f %.3f): source %s/ imported %s\n", va.position.x, va.position.y, va.position.z,
                                                        describe(a, va).c_str(), describe(b, *nearest).c_str());
                                        }
                                    }
                                }
                            }
                            std::printf("  piece %zu %-28s %-40s verts %zu / %zu, tris %zu / %zu, max dist %.5f, uv %.5f, normal 1-cos %.5f, main bone differs %zu\n", k,
                                        a.pieceName.c_str(), a.effectName.c_str(), a.vertices.size(), b.vertices.size(), a.indices.size() / 3, b.indices.size() / 3,
                                        worst, worstUv, worstNormal, skinMismatch);
                        }
                        float worstCp = 0;
                        for (const tr::GeoContactPoint& ca : original.contactPoints)
                            for (const tr::GeoContactPoint& cb : built.contactPoints)
                                if (ca.id == cb.id) {
                                    const float dx = ca.position.x - cb.position.x, dy = ca.position.y - cb.position.y, dz = ca.position.z - cb.position.z;
                                    worstCp = std::max(worstCp, std::sqrt(dx * dx + dy * dy + dz * dz));
                                }
                        std::printf("compare: contact points largest position difference %.5f m\n", worstCp);
                        // Collision volumes per bone: kind, counts, the largest distance from a source point to the nearest built one.
                        {
                            const tr::GeoFile fa = tr::readGeoFile(sourceData), fb = tr::readGeoFile(result.files[0].data);
                            size_t withA = 0, withB = 0, same = 0;
                            float worst = 0, worstRadius = 0;
                            for (const tr::GeoFileBone& ba : fa.bones) {
                                if (!ba.boundingVolume.empty()) ++withA;
                                for (const tr::GeoFileBone& bb : fb.bones) {
                                    if (tr::toLowerAscii(ba.name) != tr::toLowerAscii(bb.name)) continue;
                                    if (ba.boundingVolume.empty() || bb.boundingVolume.empty()) continue;
                                    if (ba.boundingVolume == bb.boundingVolume) ++same;
                                    const auto va = tr::readBoneVolumes(ba.boundingVolume), vb = tr::readBoneVolumes(bb.boundingVolume);
                                    if (va.size() != vb.size() || va.empty()) continue;
                                    worstRadius = std::max(worstRadius, std::fabs(va[0].radius - vb[0].radius));
                                    if (va[0].kind != vb[0].kind) std::printf("  collision of %s changed kind %s -> %s\n", ba.name.c_str(),
                                                                              tr::tagName(va[0].kind).c_str(), tr::tagName(vb[0].kind).c_str());
                                    for (const tr::Vec3& p : va[0].vertices) {
                                        float best = 1e30f;
                                        for (const tr::Vec3& q : vb[0].vertices)
                                            best = std::min(best, (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z));
                                        worst = std::max(worst, std::sqrt(best));
                                    }
                                    const float dc = std::fabs(va[0].centre.x - vb[0].centre.x) + std::fabs(va[0].centre.y - vb[0].centre.y) +
                                                     std::fabs(va[0].centre.z - vb[0].centre.z) + std::fabs(va[0].halfExtents.x - vb[0].halfExtents.x) +
                                                     std::fabs(va[0].halfExtents.y - vb[0].halfExtents.y) + std::fabs(va[0].halfExtents.z - vb[0].halfExtents.z);
                                    worst = std::max(worst, dc);
                                    if (va[0].kind == tr::fourcc("BVWS"))
                                        std::printf("  collision %s: surface %zu / %zu vertices, %zu / %zu triangles\n", ba.name.c_str(), va[0].vertices.size(),
                                                    vb[0].vertices.size(), va[0].indices.size() / 3, vb[0].indices.size() / 3);
                                }
                            }
                            for (const tr::GeoFileBone& bb : fb.bones) {
                                withB += bb.boundingVolume.empty() ? 0 : 1;
                                for (const tr::GeoBoneVolume& v : tr::readBoneVolumes(bb.boundingVolume))
                                    std::printf("  imported collision on %s: %s centre (%.4f %.4f %.4f) half (%.4f %.4f %.4f) sphere %.4f, %zu vertices, "
                                                "%zu triangles\n", bb.name.c_str(), tr::tagName(v.kind).c_str(), v.centre.x, v.centre.y, v.centre.z,
                                                v.halfExtents.x, v.halfExtents.y, v.halfExtents.z, v.sphereRadius, v.vertices.size(), v.indices.size() / 3);
                            }
                            std::printf("compare: collision on %zu / %zu bones, %zu byte-identical, largest point difference %.5f m, radius %.5f\n", withA, withB, same,
                                        worst, worstRadius);
                        }
                    }
                    for (size_t f = 1; f < result.files.size(); ++f) {
                        if (tr::toLowerAscii(result.files[f].name).find(".anm") == std::string::npos) continue;
                        tr::Bytes origAnim;
                        if (!assets.tryRead(result.files[f].name, origAnim)) continue;
                        const tr::Animation a = tr::readAnimation(origAnim), b = tr::readAnimation(result.files[f].data);
                        float worstT = 0, worstR = 0;
                        for (const tr::AnimTrack& ta : a.tracks) {
                            const tr::AnimTrack* tb = tr::findTrack(b, ta.name);
                            if (!tb) continue;
                            const tr::GeoBone* bone = nullptr;
                            for (const tr::GeoBone& x : built.bones)
                                if (tr::toLowerAscii(x.name) == tr::toLowerAscii(ta.name)) bone = &x;
                            for (const tr::AnimKey& ka : ta.keys) {
                                const tr::AnimKey kb = tr::sampleTrack(*tb, ka.time);
                                const tr::Vec3 tA = ta.hasTranslation ? ka.translation : (bone ? bone->translation : ka.translation);
                                const tr::Vec3 tB = tb->hasTranslation ? kb.translation : (bone ? bone->translation : kb.translation);
                                const tr::Quat rA = ta.hasRotation ? ka.rotation : (bone ? bone->rotation : ka.rotation);
                                const tr::Quat rB = tb->hasRotation ? kb.rotation : (bone ? bone->rotation : kb.rotation);
                                worstT = std::max(worstT, std::max(std::fabs(tA.x - tB.x), std::max(std::fabs(tA.y - tB.y), std::fabs(tA.z - tB.z))));
                                const float dot = std::min(1.0f, std::fabs(rA.x * rB.x + rA.y * rB.y + rA.z * rB.z + rA.w * rB.w));
                                worstR = std::max(worstR, 2.0f * std::acos(dot) * 57.29578f);
                            }
                        }
                        std::printf("compare animation %s: tracks %zu / %zu, material tracks %zu / %zu, duration %.3f / %.3f s, largest translation %.5f, rotation %.3f deg\n",
                                    result.files[f].name.c_str(), a.tracks.size(), b.tracks.size(), a.materialTracks.size(), b.materialTracks.size(), a.duration,
                                    b.duration, worstT, worstR);
                    }
                }
            } catch (const std::exception& e) {
                std::printf("gltf import FAILED: %s\n", e.what());
            }
        }
        // RASA_IMAGETEST=<n>: the first n shipped DXT1 / DXT3 / DXT5 / uncompressed .dds textures: PNG written and read back must
        // be identical; re-encoded as DDS in their own format, decoded again, the error against the original's decode (PSNR).
        if (const char* count = envValue("RASA_IMAGETEST")) {
            const size_t wanted = size_t(std::max(1, std::atoi(count)));
            size_t tested = 0, pngSame = 0;
            double worst = 1e9, total = 0;
            std::map<std::string, size_t> formats;
            for (const std::string& name : assets.namesWithExtension(".dds")) {
                if (tested >= wanted) break;
                try {
                    const tr::Bytes dds = assets.read(name);
                    const tr::DdsHeader header = tr::readDdsHeader(dds);
                    if (header.depth > 1 || header.width < 4 || header.height < 4) continue;
                    const tr::RgbaImage image = tr::ddsImage(dds);
                    const tr::RgbaImage png = tr::readPng(tr::writePng(image));
                    bool same = png.width == image.width && png.height == image.height;
                    for (size_t k = 0; same && k < image.pixels.size(); ++k)
                        same = std::memcmp(&png.pixels[k], &image.pixels[k], 4) == 0;
                    if (same) ++pngSame;
                    const tr::DdsEncoding encoding = tr::ddsEncodingLike(header);
                    const tr::RgbaImage again = tr::ddsImage(tr::encodeDds(image, encoding));
                    double sum = 0;
                    for (size_t k = 0; k < image.pixels.size(); ++k) {
                        const int d[4] = {image.pixels[k].red - again.pixels[k].red, image.pixels[k].green - again.pixels[k].green,
                                          image.pixels[k].blue - again.pixels[k].blue, image.pixels[k].alpha - again.pixels[k].alpha};
                        for (int x : d) sum += double(x) * x;
                    }
                    const double mse = sum / (4.0 * double(image.pixels.size()));
                    const double psnr = mse <= 0 ? 99.0 : 10 * std::log10(255.0 * 255.0 / mse);
                    worst = std::min(worst, psnr);
                    total += psnr;
                    ++formats[tr::ddsEncodingName(encoding)];
                    ++tested;
                    if (psnr < 30) std::printf("image test: %s (%s %ux%u) re-encoded PSNR %.1f dB\n", name.c_str(), tr::ddsEncodingName(encoding),
                                               header.width, header.height, psnr);
                } catch (const std::exception& e) {
                    std::printf("image test: %s: %s\n", name.c_str(), e.what());
                }
            }
            std::printf("image test: %zu textures, PNG identical in %zu; DDS re-encode PSNR mean %.1f dB, worst %.1f dB (", tested, pngSame,
                        tested ? total / double(tested) : 0.0, worst);
            for (const auto& f : formats) std::printf(" %s %zu", f.first.c_str(), f.second);
            std::printf(" )\n");
        }
        // RASA_GEOSCAN=1: every model's pieces whose vertex colours are all zero (colour and alpha), with names.
        if (envValue("RASA_GEOSCAN")) {
            std::map<std::string, size_t> byName;
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                tr::GeoModel geo;
                try {
                    geo = tr::readGeo(assets.read(name));
                } catch (const std::exception&) {
                    continue;
                }
                for (const tr::GeoPiece& piece : geo.pieces) {
                    if (piece.vertices.empty()) continue;
                    bool hasColour = false, allZero = true;
                    for (const tr::VertexElement& e : piece.layout) hasColour = hasColour || (e.usage == 10 && e.usageIndex == 0);
                    for (const tr::GeoVertex& v : piece.vertices) allZero = allZero && v.colour == 0;
                    if (!hasColour || !allZero) continue;
                    ++byName[tr::toLowerAscii(piece.boneName) + " | " + piece.effectName];
                    std::printf("zero-colour piece: %s bone '%s' group '%s' %s (%zu vertices)\n", name.c_str(), piece.boneName.c_str(),
                                piece.swapGroup.c_str(), piece.effectName.c_str(), piece.vertices.size());
                }
            }
            for (const auto& n : byName) std::printf("zero-colour summary: %4zu  %s\n", n.second, n.first.c_str());
        }
        // RASA_ALPHATESTSCAN=1: alpha-tested pieces (AlphaTestEnable true) by effect: how many have a vertex alpha below 255 (the game's
        // cut-out multiplies it in for some effects).
        if (envValue("RASA_ALPHATESTSCAN")) {
            std::map<std::string, std::pair<size_t, size_t>> byEffect;
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                tr::GeoModel geo;
                try {
                    geo = tr::readGeo(assets.read(name));
                } catch (const std::exception&) {
                    continue;
                }
                for (const tr::GeoPiece& piece : geo.pieces) {
                    bool test = false;
                    for (const tr::GeoParameter& gp : piece.parameters) test = test || (gp.key == "AlphaTestEnable" && gp.value == "true");
                    if (!test) continue;
                    uint32_t low = 255;
                    for (const tr::GeoVertex& v : piece.vertices) low = std::min(low, v.colour >> 24);
                    auto& c = byEffect[piece.effectName];
                    ++c.first;
                    if (low < 255) {
                        ++c.second;
                        std::printf("alpha-test piece with vertex alpha %u: %s (%s)\n", low, name.c_str(), piece.effectName.c_str());
                    }
                }
            }
            for (const auto& e : byEffect) std::printf("alpha-test summary: %-50s %4zu pieces, %4zu with vertex alpha < 255\n", e.first.c_str(), e.second.first, e.second.second);
        }
        // RASA_NEAR=x,z,radius: map entities within the radius (horizontal), with model, position and scale.
        if (const char* near = envValue("RASA_NEAR")) {
            float x = 0, z = 0, radius = 20;
            std::sscanf(near, "%f,%f,%f", &x, &z, &radius);
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                const tr::MapEntity& e = map.map.entities[k];
                const float dx = e.location.x - x, dz = e.location.z - z;
                if (dx * dx + dz * dz > radius * radius) continue;
                std::printf("near %zu %s at %.1f %.1f %.1f scale %.2f orientation %.3f %.3f %.3f %.3f flags 0x%x\n", k, data.classMeshName(e.classId).c_str(), e.location.x,
                            e.location.y, e.location.z, e.scale, e.orientation.x, e.orientation.y, e.orientation.z, e.orientation.w,
                            unsigned(e.flags));
                // The map's generated collision for it (gamemap.py _LoadGeneratedABVs1 -> body.GenerateCollisionBody(shape, extents)).
                for (const tr::MapGeneratedAbv& a : map.map.generatedAbvs)
                    if (a.entityId == e.entityId)
                        std::printf("     generated ABV shape %u extents %.3f %.3f %.3f\n", unsigned(a.shape), a.extents.x, a.extents.y, a.extents.z);
            }
        }
        // RASA_FLAGSURVEY=1: the map entities' .map flags (gamemap.py passes them to World::AddToWorld, FUN_00543940: bit 0 -> no
        // collision-manager body, bit 1 -> no walkable surfaces) against whether their model has a walkable surface (BVWS) - per flags
        // value, how many entities, with example meshes.
        if (envValue("RASA_FLAGSURVEY")) {
            std::map<std::string, bool> hasSurface;
            auto surfaceOf = [&](const std::string& mesh) {
                auto it = hasSurface.find(mesh);
                if (it != hasSurface.end()) return it->second;
                bool found = false;
                try {
                    for (const tr::GeoFileBone& b : tr::readGeoFile(assets.read(mesh)).bones)
                        for (const tr::GeoBoneVolume& v : tr::readBoneVolumes(b.boundingVolume)) found = found || v.kind == tr::fourcc("BVWS");
                } catch (const std::exception&) {}
                return hasSurface[mesh] = found;
            };
            std::map<std::pair<int32_t, bool>, std::pair<size_t, std::set<std::string>>> counts;
            std::map<uint64_t, size_t> abvs;
            for (const tr::MapGeneratedAbv& a : map.map.generatedAbvs) ++abvs[a.entityId];
            std::map<std::string, size_t> abvMeshes;
            for (const tr::MapEntity& e : map.map.entities)
                if (abvs.count(e.entityId)) ++abvMeshes[data.classMeshName(e.classId)];
            std::printf("flags: %zu generated ABVs on %zu entities\n", map.map.generatedAbvs.size(), abvs.size());
            for (const auto& m : abvMeshes) std::printf("flags abv mesh %4zu %s%s\n", m.second, m.first.c_str(), surfaceOf(m.first) ? " (has BVWS)" : "");
            for (const tr::MapEntity& e : map.map.entities) {
                const std::string mesh = data.classMeshName(e.classId);
                if (mesh.empty()) continue;
                auto& c = counts[{e.flags, surfaceOf(mesh)}];
                ++c.first;
                if (c.second.size() < 4) c.second.insert(mesh);
            }
            for (const auto& c : counts) {
                std::printf("flags 0x%x %s: %zu entities, e.g.", unsigned(c.first.first), c.first.second ? "with BVWS" : "no BVWS", c.second.first);
                for (const std::string& m : c.second.second) std::printf(" %s", m.c_str());
                std::printf("\n");
            }
        }
        // RASA_FADEDUMP=<multiplier>: per map entity the game's distance fade (tabula_rasa.exe FUN_00856c00, see CLAUDE.md
        // "Distance fade") from the eye in argv 7-9 with the given view multiplier and Far CullLayer Scalar 1: index, culling layer,
        // bounding-sphere centre distance, scaled radius, alpha (1 opaque, 0 culled), world position.
        if (const char* fade = envValue("RASA_FADEDUMP")) {
            const float multiplier = std::max(float(std::atof(fade)), 1.0f);
            const tr::Vec3 eye{float(std::atof(argv[7])), float(std::atof(argv[8])), float(std::atof(argv[9]))};
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                const tr::MapEntity& e = map.map.entities[k];
                const int layer = e.cullLayer != 0 ? e.cullLayer : data.classCullingLayer(e.classId);
                const float f = 1.0f;
                const float layerDistance = layer == 2 ? 100 + 200 * f : layer == 3 ? 100 : layer == 4 ? 10 : layer == 5 ? 25 : layer == 7 ? 50
                                          : layer == 8 ? 100 + 50 * f : layer == 9 ? 100 + 100 * f : layer == 10 ? 100 + 150 * f : layer == 11 ? 75 : 0;
                const tr::Vec3 c{(e.bounds.min.x + e.bounds.max.x) * 0.5f, (e.bounds.min.y + e.bounds.max.y) * 0.5f, (e.bounds.min.z + e.bounds.max.z) * 0.5f};
                const Mat4 world = placementMatrix(e.location, e.orientation, e.scale);
                const tr::Vec3 centre = transformPoint(world, c);
                const float radius = length(subtract(e.bounds.max, e.bounds.min)) * 0.5f * e.scale;
                const float d = length(subtract(centre, eye));
                float alpha = 1.0f;
                if (layer == 6) alpha = 0.0f;
                else if (layerDistance > 0) {
                    const float maxDistance = std::min(layerDistance * multiplier, 250.0f);
                    const float start = 0.9f * maxDistance;
                    if (d > start) alpha = std::clamp(1.0f - (d - radius - start) / (maxDistance - start), 0.0f, 1.0f);
                }
                std::printf("fade %zu layer %d d %.3f r %.3f alpha %.3f at %.2f %.2f %.2f\n", k, layer, d, radius, alpha, e.location.x, e.location.y,
                            e.location.z);
            }
        }
        // RASA_SHADOWFLAGS=<radius>: map entities within the radius of the eye (argv 7-9; 0 = all) by their class's vizsetting
        // castsShadowFlag (GameData::classCastsShadow), with the meshes of each kind and how many entities use them.
        if (const char* flags = envValue("RASA_SHADOWFLAGS")) {
            const float radius = float(std::atof(flags));
            const tr::Vec3 eye{float(std::atof(argv[7])), float(std::atof(argv[8])), float(std::atof(argv[9]))};
            std::map<std::string, int> meshes[2];
            std::map<std::string, tr::Vec3> where[2];
            int counts[2] = {0, 0};
            for (const tr::MapEntity& e : map.map.entities) {
                if (radius > 0 && length(subtract(e.location, eye)) > radius) continue;
                const int k = data.classCastsShadow(e.classId) ? 1 : 0;
                ++counts[k];
                ++meshes[k][data.classMeshName(e.classId)];
                where[k].emplace(data.classMeshName(e.classId), e.location);
            }
            for (int k = 1; k >= 0; --k) {
                std::printf("shadow flags: %s %d entities\n", k ? "casts" : "does not cast", counts[k]);
                for (const auto& [mesh, n] : meshes[k]) {
                    const tr::Vec3 at = where[k][mesh];
                    std::printf("  %4d %s (e.g. %.1f %.1f %.1f)\n", n, mesh.c_str(), at.x, at.y, at.z);
                }
            }
        }
        // RASA_FINDFEATURES=1: map entities whose models use material features worth checking in game - TR texture transforms
        // with an offset in the third row, TR environment reflection (MatSpecular.z > 0), modifier blending, decals on UV
        // set 2, TRHair, Pal*Dec* decal maps. One line per (feature, model) with the nearest-to-first entity position and the entity count.
        if (envValue("RASA_FINDFEATURES")) {
            std::map<std::string, tr::GeoModel> geos;
            std::map<std::string, std::pair<size_t, tr::Vec3>> found;      // "feature | model | detail" -> count, first position
            for (const tr::MapEntity& e : map.map.entities) {
                const std::string mesh = tr::toLowerAscii(data.classMeshName(e.classId));
                if (mesh.empty() || mesh == "default.geo") continue;
                auto it = geos.find(mesh);
                if (it == geos.end()) {
                    tr::GeoModel geo;
                    try { geo = tr::readGeo(assets.read(mesh)); } catch (const std::exception&) {}
                    it = geos.emplace(mesh, std::move(geo)).first;
                }
                for (const tr::GeoPiece& piece : it->second.pieces) {
                    const std::string effect = tr::toLowerAscii(piece.effectName);
                    const bool palDecal = effect.rfind("paldiff", 0) == 0 && effect.find("dec") != std::string::npos;
                    if ((effect.rfind("tr", 0) != 0 && !palDecal) || effect.find("additive") != std::string::npos) continue;
                    std::string phase;
                    for (const tr::GeoParameter& gp : piece.parameters)
                        if (gp.key == "Phase") phase = tr::toLowerAscii(gp.value);
                    if (phase == "additive" || phase == "translucent") continue;
                    std::vector<std::string> features;
                    for (const tr::GeoParameter& gp : piece.parameters) {
                        if (gp.key.rfind("TexCoordTransform", 0) == 0) {
                            float m[16] = {};
                            std::istringstream values(gp.value);
                            for (float& x : m) values >> x;
                            if (m[8] != 0 || m[9] != 0) features.push_back("offset transform " + gp.key + " = " + gp.value);
                        }
                        if (gp.key == "MatSpecular" && effect.find("env") != std::string::npos) {
                            float s[4] = {};
                            std::istringstream values(gp.value);
                            for (float& x : s) values >> x;
                            if (s[2] > 0.2f) features.push_back("environment reflection, MatSpecular " + gp.value);
                        }
                        if (gp.key == "DecalTexCoord" && gp.value == "2") features.push_back("decal on UV set 2");
                    }
                    if (effect.find("diffmapdiffmap") != std::string::npos) features.push_back("modifier blend (second diffuse by vertex alpha)");
                    if (effect.rfind("trhair", 0) == 0) features.push_back("hair cut-out");
                    if (palDecal)
                        for (const tr::GeoParameter& gp : piece.parameters)
                            if (gp.key == "DecalTexture" && !gp.value.empty()) features.push_back("Pal decal " + gp.value);
                    for (const std::string& f : features) {
                        auto& slot = found[f.substr(0, f.find(',') == std::string::npos ? f.size() : f.size()) + " | " + mesh + " | " + piece.effectName];
                        if (slot.first++ == 0) slot.second = e.location;
                    }
                }
            }
            for (const auto& f : found)
                std::printf("feature %s | %zu entities, e.g. at %.1f %.1f %.1f\n", f.first.c_str(), f.second.first, f.second.second.x, f.second.second.y,
                            f.second.second.z);
        }
        // RASA_STATICBONESCAN=1: models with static pieces whose bone's world transform (the bind chain) differs from its local
        // transform by more than 1 cm at the piece's centre - the pieces whose placement changed when static pieces moved to
        // the bone world (2026-10-14).
        if (envValue("RASA_STATICBONESCAN")) {
            size_t models = 0, pieces = 0;
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                tr::GeoModel geo;
                try { geo = tr::readGeo(assets.read(name)); } catch (const std::exception&) { continue; }
                auto local = [](const tr::GeoBone& bone) {
                    Mat4 m = rotationMatrix(bone.rotation);
                    const tr::Vec3 bs = bone.scale;
                    m.row0 = {m.row0.x * bs.x, m.row0.y * bs.y, m.row0.z * bs.z, bone.translation.x};
                    m.row1 = {m.row1.x * bs.x, m.row1.y * bs.y, m.row1.z * bs.z, bone.translation.y};
                    m.row2 = {m.row2.x * bs.x, m.row2.y * bs.y, m.row2.z * bs.z, bone.translation.z};
                    return m;
                };
                std::vector<Mat4> world(geo.bones.size());
                for (size_t b = 0; b < geo.bones.size(); ++b) {
                    const int p = geo.bones[b].parent;
                    world[b] = p >= 0 && size_t(p) < b ? multiply(world[size_t(p)], local(geo.bones[b])) : local(geo.bones[b]);
                }
                size_t changed = 0;
                for (const tr::GeoPiece& piece : geo.pieces) {
                    if (piece.skinned || piece.boneName.empty()) continue;
                    for (size_t b = 0; b < geo.bones.size(); ++b) {
                        if (geo.bones[b].name != piece.boneName) continue;
                        tr::Vec3 c{0, 0, 0};
                        for (const tr::GeoVertex& v : piece.vertices) c = tr::Vec3{c.x + v.position.x, c.y + v.position.y, c.z + v.position.z};
                        const float n = piece.vertices.empty() ? 1.0f : float(piece.vertices.size());
                        c = tr::Vec3{c.x / n, c.y / n, c.z / n};
                        const tr::Vec3 a = transformPoint(world[b], c), l = transformPoint(local(geo.bones[b]), c);
                        const float dx = a.x - l.x, dy = a.y - l.y, dz = a.z - l.z;
                        if (dx * dx + dy * dy + dz * dz > 1e-4f) ++changed;
                        break;
                    }
                }
                if (changed) {
                    ++models;
                    pieces += changed;
                    std::printf("static bone scan: %s: %zu piece(s) move\n", name.c_str(), changed);
                }
            }
            std::printf("static bone scan: %zu models, %zu pieces\n", models, pieces);
        }
        // RASA_PARAMSCAN=<effect prefix>: value counts of every material parameter of pieces whose effect starts with the
        // prefix (lower case, e.g. "trdiff"), over every model; texture names are summarised as "<texture>".
        // RASA_TRIBBLESCAN=1: every map's clutter models (tribbleset.tab, TribbleLayer): formats, the Swaying flag, sway rate / amplitude,
        // casts-shadows, and the effects / stored gSwayRate / gSwayAmplitude of their meshes' pieces.
        if (envValue("RASA_TRIBBLESCAN")) {
            std::map<std::string, size_t> counts;
            std::map<std::string, std::string> meshInfo;
            for (const std::string& map : assets.mapNames()) {
                std::vector<tr::TribbleSet> sets;
                try {
                    tr::GlmArchive glm(assets.terrainArchivePath(map));
                    sets = tr::readTribbleSets(glm);
                } catch (const std::exception&) {
                    continue;
                }
                for (const tr::TribbleSet& set : sets)
                    for (const tr::TribbleLayer& t : set.tribbleVec) {
                        ++counts["format " + std::to_string(set.format)];
                        char key[160];
                        std::snprintf(key, sizeof key, "swaying %d, rate %g, amplitude %g, casts shadows %d", tr::tribbleSwaying(t) ? 1 : 0, t.swayRate,
                                      t.swayAmplitude, int(t.castsShadows));
                        ++counts[key];
                        if (!meshInfo.count(t.geoName)) {
                            std::string info;
                            try {
                                const tr::GeoModel geo = tr::readGeo(assets.read(t.geoName));
                                for (const tr::GeoPiece& piece : geo.pieces) {
                                    std::string rate = "-", amplitude = "-";
                                    for (const tr::GeoParameter& gp : piece.parameters) {
                                        if (gp.key == "gSwayRate") rate = gp.value;
                                        if (gp.key == "gSwayAmplitude") amplitude = gp.value;
                                    }
                                    info += " [" + piece.effectName + " rate " + rate + " amp " + amplitude + "]";
                                }
                            } catch (const std::exception&) {
                                info = " (not read)";
                            }
                            meshInfo[t.geoName] = info;
                        }
                        ++counts["mesh:" + std::string(tr::tribbleSwaying(t) ? "swaying " : "still ") + meshInfo[t.geoName]];
                        // RASA_TRIBBLESCAN=<map>: that map's models one by one.
                        if (std::string(envValue("RASA_TRIBBLESCAN")) == map)
                            std::printf("  %s / %s: swaying %d rate %g amplitude %g casts shadows %d fade %g density %g\n", set.name.c_str(),
                                        t.geoName.c_str(), tr::tribbleSwaying(t) ? 1 : 0, t.swayRate, t.swayAmplitude, int(t.castsShadows),
                                        t.fadeDistance, t.density);
                    }
            }
            for (const auto& c : counts) std::printf("[%zu] %s\n", c.second, c.first.c_str());
            return 0;
        }
        if (const char* prefix = envValue("RASA_PARAMSCAN")) {
            std::map<std::string, std::map<std::string, size_t>> counts;     // "effect | key" -> value -> pieces
            for (const std::string& name : assets.namesWithExtension(".geo")) {
                tr::GeoModel geo;
                try {
                    geo = tr::readGeo(assets.read(name));
                } catch (const std::exception&) {
                    continue;
                }
                for (const tr::GeoPiece& piece : geo.pieces) {
                    const std::string effect = tr::toLowerAscii(piece.effectName);
                    if (effect.rfind(prefix, 0) != 0) continue;
                    for (const tr::GeoParameter& gp : piece.parameters) {
                        const bool isTexture = gp.key.size() > 7 && gp.key.compare(gp.key.size() - 7, 7, "Texture") == 0;
                        ++counts[effect + " | " + gp.key][isTexture ? (gp.value.empty() ? "<none>" : "<texture>") : gp.value];
                        // RASA_PARAMFIND=<key>=<value> (with RASA_PARAMSCAN): also name the models whose pieces set it.
                        if (const char* find = envValue("RASA_PARAMFIND"))
                            if (gp.key + "=" + gp.value == find) std::printf("  %s: %s\n", name.c_str(), piece.pieceName.c_str());
                    }
                }
            }
            for (const auto& c : counts) {
                std::vector<std::pair<size_t, std::string>> values;
                for (const auto& v : c.second) values.emplace_back(v.second, v.first);
                std::sort(values.rbegin(), values.rend());
                std::printf("%s:", c.first.c_str());
                for (size_t k = 0; k < values.size() && k < 6; ++k) std::printf("  [%zu] %s", values[k].first, values[k].second.c_str());
                if (values.size() > 6) std::printf("  (+%zu more)", values.size() - 6);
                std::printf("\n");
            }
        }
        // RASA_LISTPARTICLES=1: the map entities whose models carry particle systems, with their positions.
        if (envValue("RASA_LISTPARTICLES")) {
            std::map<std::string, std::vector<tr::ParticleAttachment>> byMesh;
            for (const tr::MapEntity& e : map.map.entities) {
                const std::string mesh = data.classMeshName(e.classId);
                if (mesh.empty() || byMesh.count(mesh)) continue;
                try {
                    byMesh[mesh] = tr::particleAttachments(tr::readGeo(assets.read(mesh)));
                } catch (const std::exception&) {
                    byMesh[mesh] = {};
                }
            }
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                const tr::MapEntity& e = map.map.entities[k];
                const auto found = byMesh.find(data.classMeshName(e.classId));
                if (found == byMesh.end()) continue;
                for (const tr::ParticleAttachment& a : found->second)
                    std::printf("particles: entity %zu %s at %.1f %.1f %.1f: cp %u %s\n", k, found->first.c_str(), e.location.x, e.location.y,
                                e.location.z, a.contactPoint, a.file.c_str());
            }
        }
        // Optional server content: set RASA_DB to a Rasa.NET World database.
        std::unique_ptr<WorldDatabase> database;
        WorldContent content;
        if (const char* dbPath = envValue("RASA_DB")) {
            const char* base = SDL_GetBasePath();
            database = std::make_unique<WorldDatabase>(dbPath, defaultMySqlPluginDir(base ? base : ""));
            // RASA_MIGRATIONFOLDER=<folder>: where the saves write their migrations (default: rasaedit_viewport_migrations in the temp folder).
            if (const char* folder = std::getenv("RASA_MIGRATIONFOLDER"); folder && *folder) {
                database->setMigrationFolder(folder);
            } else {
                const auto temp = (std::filesystem::temp_directory_path() / "rasaedit_viewport_migrations").u8string();
                database->setMigrationFolder(std::string(temp.begin(), temp.end()));
            }
            content = database->loadMap(database->contextIdForMap(map.name));
            scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                   [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            {
                // The map's own usables in the states Rasa.NET sends them (its MapUsables table; RASA_RASANET=<source folder> overrides
                // finding it beside the database), as EditorContext sets them.
                const char* source = envValue("RASA_RASANET");
                const std::string root = rasanet::findSource(source ? source : "", dbPath);
                const rasanet::MapUsableStates states = rasanet::mapUsableStates(root, uint32_t(content.mapContextId));
                scene.setMapUsableStates(states.states);
                std::printf("map usables with a server state: %zu (from %s)%s%s\n", states.states.size(), states.source.empty() ? "nowhere" : states.source.c_str(),
                            states.error.empty() ? "" : " - ", states.error.c_str());
            }
            // The client's map-screen markers, as the Server workspace sets them (drawn with the server layer).
            try {
                const int32_t templateId = int32_t(tr::py::asInt(
                    tr::py::item(tr::py::dictGet(data.global("generated.client.gamecontext", "lookup"), content.mapContextId), 3), -1));
                std::vector<SceneView::ClientMapMarker> drawn;
                for (const tr::MapScreenMarker& m : data.factionedMapMarkers(templateId))
                    drawn.push_back(SceneView::ClientMapMarker{m.entityId, m.type, tr::Vec3{m.x, m.y, m.z}});
                std::printf("client map-screen markers: %zu\n", drawn.size());
                scene.setClientMapMarkers(std::move(drawn));
            } catch (const std::exception& e) {
                std::printf("client map-screen markers: %s\n", e.what());
            }
            // RASA_SAVETEST=1 (use a COPY of the database): edit the arrival points - move the first, add one to its pool, delete
            // the last - save, reload and check the rows; then restore and save again.
            if (envValue("RASA_SAVETEST") && content.arrivals.size() >= 2) {
                const WorldContent original = content;
                WorldContent edited = content;
                edited.arrivals.front().position.x += 1.5f;
                edited.arrivals.front().comment += " (moved)";
                SpawnArrival added = edited.arrivals.front();
                added.id = 0;
                added.kind = 2;
                added.entityId = 1234567;
                added.comment = "save test";
                edited.arrivals.push_back(added);
                const int64_t deletedId = edited.arrivals[edited.arrivals.size() - 2].id;
                edited.arrivals.erase(edited.arrivals.end() - 2);
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                bool moved = false, addedFound = false, deletedGone = true;
                for (const SpawnArrival& r : reloaded.arrivals) {
                    if (r.id == original.arrivals.front().id) moved = std::fabs(r.position.x - edited.arrivals.front().position.x) < 1e-3f &&
                                                                    r.comment == edited.arrivals.front().comment;
                    if (r.comment == "save test" && r.kind == 2 && r.entityId == 1234567 && r.poolId == added.poolId) addedFound = true;
                    if (r.id == deletedId) deletedGone = false;
                }
                std::printf("save test: saved %d (%d added, %d changed, %d deleted%s%s), moved %d, added %d, deleted %d, %zu -> %zu arrivals\n", saved,
                            summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(), moved, addedFound,
                            deletedGone, original.arrivals.size(), reloaded.arrivals.size());
                // Undo: delete the added row, restore the moved and deleted ones.
                WorldContent restore = reloaded;
                restore.arrivals.erase(std::remove_if(restore.arrivals.begin(), restore.arrivals.end(),
                                                      [](const SpawnArrival& r) { return r.comment == "save test"; }),
                                       restore.arrivals.end());
                for (SpawnArrival& r : restore.arrivals)
                    if (r.id == original.arrivals.front().id) r = original.arrivals.front();
                for (const SpawnArrival& r : original.arrivals)
                    if (r.id == deletedId) { SpawnArrival back = r; back.id = 0; restore.arrivals.push_back(back); }
                const bool restored = database->save(reloaded, restore, summary, error);
                std::printf("save test restore: %d (%d added, %d changed, %d deleted)\n", restored, summary.inserted, summary.updated, summary.deleted);
                content = database->loadMap(content.mapContextId);
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with patrols / poses (Rasa.NET upstream tables; Bootcamp pool 400009): insert a step after the first
            // (the later steps renumber up), move the first, drop the facing of the last, change the first pose and delete
            // another; save, reload, compare the patrol and pose lists exactly, then restore the original rows.
            if (envValue("RASA_SAVETEST") && !content.patrolSteps.empty()) {
                const WorldContent original = content;
                WorldContent edited = content;
                const int64_t pool = edited.patrolSteps.front().poolId;
                const int32_t first = edited.patrolSteps.front().step;
                for (PatrolStep& s : edited.patrolSteps)
                    if (s.poolId == pool && s.step > first) ++s.step;
                PatrolStep inserted = edited.patrolSteps.front();
                inserted.step = first + 1;
                inserted.position.z += 2.0f;
                inserted.hasFacing = false;
                inserted.pauseMs = 1234;
                edited.patrolSteps.insert(edited.patrolSteps.begin() + 1, inserted);
                edited.patrolSteps.front().position.x += 0.75f;
                edited.patrolSteps.back().hasFacing = false;
                if (!edited.poses.empty()) edited.poses.front().pose = 6;
                if (edited.poses.size() >= 2) edited.poses.pop_back();
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                auto samePatrols = [](const std::vector<PatrolStep>& a, const std::vector<PatrolStep>& b) {
                    if (a.size() != b.size()) return false;
                    for (size_t k = 0; k < a.size(); ++k)
                        if (a[k].poolId != b[k].poolId || a[k].step != b[k].step || std::fabs(a[k].position.x - b[k].position.x) > 1e-3f ||
                            std::fabs(a[k].position.z - b[k].position.z) > 1e-3f || a[k].hasFacing != b[k].hasFacing ||
                            (a[k].hasFacing && std::fabs(a[k].facing - b[k].facing) > 1e-4f) || a[k].pauseMs != b[k].pauseMs)
                            return false;
                    return true;
                };
                auto samePoses = [](const std::vector<PoolPose>& a, const std::vector<PoolPose>& b) {
                    if (a.size() != b.size()) return false;
                    for (size_t k = 0; k < a.size(); ++k)
                        if (a[k].poolId != b[k].poolId || a[k].pose != b[k].pose) return false;
                    return true;
                };
                std::printf("patrol save test: saved %d (%d added, %d changed, %d deleted%s%s), patrol %s (%zu -> %zu steps), poses %s (%zu -> %zu)\n",
                            saved, summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(),
                            samePatrols(edited.patrolSteps, reloaded.patrolSteps) ? "matches" : "DIFFERS", original.patrolSteps.size(),
                            reloaded.patrolSteps.size(), samePoses(edited.poses, reloaded.poses) ? "match" : "DIFFER", original.poses.size(),
                            reloaded.poses.size());
                const bool restored = database->save(reloaded, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                std::printf("patrol save test restore: %d (%d added, %d changed, %d deleted), %s\n", restored, summary.inserted, summary.updated,
                            summary.deleted, samePatrols(original.patrolSteps, back.patrolSteps) && samePoses(original.poses, back.poses) ? "original back" : "NOT RESTORED");
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with the upstream object tables: move the first ambient NPC, add a world usable and a world destructible
            // with every column set, change the first wormhole lock and add one; save, reload and compare, then restore.
            if (envValue("RASA_SAVETEST") && database->hasTable("world_usable") && database->hasTable("wormhole_lock")) {
                const WorldContent original = content;
                WorldContent edited = content;
                for (PlacedObject& o : edited.objects)
                    if (o.kind == ObjectKind::AmbientNpc) { o.position.x += 0.5f; o.rotation += 0.25f; o.name += " (moved)"; break; }
                PlacedObject usable;
                usable.kind = ObjectKind::WorldUsable;
                usable.classId = 3895;
                usable.position = tr::Vec3{1, 2, 3};
                usable.rotation = 0.5f;
                usable.name = "save test usable";
                usable.usable = UsableSettings{1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 2.5f, 3};
                edited.objects.push_back(usable);
                PlacedObject destructible;
                destructible.kind = ObjectKind::WorldDestructible;
                destructible.classId = 3896;
                destructible.position = tr::Vec3{4, 5, 6};
                destructible.name = "save test destructible";
                destructible.destructible = DestructibleSettings{100, 22, 3, 1, database->hasColumn("world_destructible", "sealed")};
                edited.objects.push_back(destructible);
                const bool emitters = database->hasTable("map_emitter");
                if (emitters) {
                    PlacedObject emitter;
                    emitter.kind = ObjectKind::Emitter;
                    emitter.classId = kEmitterClassId;
                    emitter.position = tr::Vec3{7, 8, 9};
                    emitter.rotation = 1.25f;
                    emitter.name = "save test emitter";
                    emitter.emitter = EmitterSettings{4242, false};
                    edited.objects.push_back(emitter);
                }
                if (!edited.wormholeLocks.empty()) edited.wormholeLocks.front().value += 1;
                WormholeLock lock;
                lock.fromTeleporterId = 0;
                lock.toTeleporterId = 4242;
                lock.kind = 2;
                lock.value = 30;
                edited.wormholeLocks.push_back(lock);           // comment NULL
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                bool ambientOk = true, usableOk = false, destructibleOk = false, lockOk = false, lockEdited = edited.wormholeLocks.size() < 2;
                bool emitterOk = !emitters;
                for (const PlacedObject& o : edited.objects)
                    if (o.kind == ObjectKind::AmbientNpc && o.id != 0) {
                        bool found = false;
                        for (const PlacedObject& r : reloaded.objects)
                            if (r.kind == o.kind && r.id == o.id)
                                found = std::fabs(r.position.x - o.position.x) < 1e-3f && std::fabs(r.rotation - o.rotation) < 1e-4f && r.name == o.name;
                        ambientOk = ambientOk && found;
                    }
                for (const PlacedObject& r : reloaded.objects) {
                    if (r.kind == ObjectKind::WorldUsable && r.name == "save test usable") {
                        const UsableSettings& u = r.usable;
                        usableOk = r.classId == 3895 && u.state == 1 && u.usable == 1 && u.itemTemplateId == 2 && u.itemClassId == 3 && u.itemCount == 4 &&
                                   u.resetSeconds == 5 && u.intervalMinSeconds == 6 && u.intervalMaxSeconds == 7 && u.damageMin == 8 && u.damageMax == 9 &&
                                   std::fabs(u.radius - 2.5f) < 1e-4f && u.actionArg == 3;
                    }
                    if (r.kind == ObjectKind::Emitter && r.name == "save test emitter")
                        emitterOk = r.classId == kEmitterClassId && r.emitter.packageId == 4242 && !r.emitter.isOn && std::fabs(r.rotation - 1.25f) < 1e-4f &&
                                    std::fabs(r.position.z - 9.0f) < 1e-4f;
                    if (r.kind == ObjectKind::WorldDestructible && r.name == "save test destructible")
                        destructibleOk = r.classId == 3896 && r.destructible.hitPoints == 100 && r.destructible.creatureId == 22 &&
                                         r.destructible.creatureCount == 3 && r.destructible.side == 1;
                }
                for (const WormholeLock& r : reloaded.wormholeLocks) {
                    if (r.toTeleporterId == 4242 && r.kind == 2 && r.value == 30 && !r.hasComment) lockOk = true;
                    if (!edited.wormholeLocks.empty() && r.id == edited.wormholeLocks.front().id) lockEdited = r.value == edited.wormholeLocks.front().value;
                }
                std::printf("object save test: saved %d (%d added, %d changed, %d deleted%s%s), ambient %s, usable %s, destructible %s, lock added %s, "
                            "lock changed %s, emitter %s\n", saved, summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(),
                            ambientOk ? "ok" : "FAILED", usableOk ? "ok" : "FAILED", destructibleOk ? "ok" : "FAILED", lockOk ? "ok" : "FAILED",
                            lockEdited ? "ok" : "FAILED", emitterOk ? "ok" : "FAILED");
                // Restore: the original lists (new rows deleted by id, edited rows written back).
                const bool restored = database->save(reloaded, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                std::printf("object save test restore: %d (%d added, %d changed, %d deleted), %zu objects / %zu locks (originally %zu / %zu)\n", restored,
                            summary.inserted, summary.updated, summary.deleted, back.objects.size(), back.wormholeLocks.size(), original.objects.size(),
                            original.wormholeLocks.size());
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with the NPC squad tables (Rasa.NET development ec5d1916): add a type (column, 2 m, two member lines), a
            // back-and-forth path of three points and a spawn walking it; change an existing type's spacing and members and an existing
            // point's pause when the world has them; save, reload and compare; check the spawn's formation figures; then delete the
            // new path's middle point, save and compare; and restore everything.
            if (envValue("RASA_SAVETEST") && database->hasTable("npc_squad_spawn") && database->creatureList().size() >= 2) {
                const WorldContent original = content;
                WorldContent edited = content;
                auto next = [&](const char* table, auto& rows) {
                    int64_t largest = database->largestId(table);
                    for (const auto& r : rows) largest = std::max(largest, r.id);
                    return largest + 1;
                };
                const int32_t c1 = database->creatureList()[0].id, c2 = database->creatureList()[1].id;
                SquadType type;
                type.id = next("npc_squad_type", edited.squadTypes);
                type.name = "save test squad";
                type.formation = 1;
                type.spacing = 2.0;
                type.engageRange = 25.0;
                if (database->hasColumn("npc_squad_type", "tether")) {
                    type.tether = 12.5;
                    type.leaderBystander = true;
                }
                type.members = {SquadMember{1, c1, 1, 1}, SquadMember{2, c2, 2, 3}};
                SquadPath path;
                path.id = next("npc_squad_path", edited.squadPaths);
                path.name = "save test path";
                path.mode = 1;
                const tr::Vec3 base = edited.spawnPools.empty() ? tr::Vec3{0, 0, 0} : edited.spawnPools.front().position;
                for (int32_t k = 1; k <= 3; ++k) {
                    SquadPathPoint q;
                    q.pathId = path.id;
                    q.step = k;
                    q.position = tr::Vec3{base.x + 10.0f * k, base.y, base.z};
                    q.pauseMs = 500 * k;
                    q.run = k == 2;
                    q.engageRange = k == 3 ? 40.0 : 0.0;
                    edited.squadPoints.push_back(q);
                }
                SquadSpawn spawn;
                spawn.id = next("npc_squad_spawn", edited.squadSpawns);
                spawn.typeId = type.id;
                spawn.pathId = path.id;
                spawn.position = base;
                spawn.rotation = 0.0f;                                  // faces -z: the column goes back along +z
                spawn.respawnSeconds = 300;
                spawn.arrival = 1;
                spawn.enabled = false;
                spawn.comment = "save test spawn";
                const bool hadTypes = !edited.squadTypes.empty(), hadPoints = !edited.squadPoints.empty() && edited.squadPoints.front().pathId != path.id;
                if (hadTypes) {
                    edited.squadTypes.front().spacing += 0.5;
                    edited.squadTypes.front().members.push_back(SquadMember{200, c2, 0, 1});
                }
                if (hadPoints) edited.squadPoints.front().pauseMs += 250;
                edited.squadTypes.push_back(type);
                edited.squadPaths.push_back(path);
                edited.squadSpawns.push_back(spawn);
                std::stable_sort(edited.squadPoints.begin(), edited.squadPoints.end(),
                                 [](const SquadPathPoint& a, const SquadPathPoint& b) { return a.pathId != b.pathId ? a.pathId < b.pathId : a.step < b.step; });
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                WorldContent reloaded = database->loadMap(content.mapContextId);
                auto typeOf = [](const WorldContent& c, int64_t id) -> const SquadType* {
                    for (const SquadType& t : c.squadTypes) if (t.id == id) return &t;
                    return nullptr;
                };
                const SquadType* rt = typeOf(reloaded, type.id);
                const bool typeOk = rt && rt->name == type.name && rt->formation == 1 && rt->spacing == 2.0 && rt->engageRange == 25.0 &&
                                    rt->members.size() == 2 && rt->members[1].creatureId == c2 && rt->members[1].minCount == 2 && rt->members[1].maxCount == 3;
                bool editedTypeOk = !hadTypes;
                if (hadTypes) {
                    const SquadType* e = typeOf(reloaded, edited.squadTypes.front().id);
                    editedTypeOk = e && e->spacing == edited.squadTypes.front().spacing && e->members.size() == edited.squadTypes.front().members.size() &&
                                   e->members.back().slot == 200;
                }
                const bool runColumn = database->hasColumn("npc_squad_path_point", "run"), arrivalColumn = database->hasColumn("npc_squad_spawn", "arrival");
                int pointsOk = 0;
                bool editedPointOk = !hadPoints;
                for (const SquadPathPoint& q : reloaded.squadPoints) {
                    if (q.pathId == path.id && q.pauseMs == 500 * q.step && std::fabs(q.position.x - (base.x + 10.0f * q.step)) < 1e-3f &&
                        (!runColumn || q.run == (q.step == 2)) && (!runColumn || q.engageRange == (q.step == 3 ? 40.0 : 0.0)))
                        ++pointsOk;
                    if (hadPoints && q.pathId == edited.squadPoints.front().pathId && q.step == edited.squadPoints.front().step)
                        editedPointOk = q.pauseMs == edited.squadPoints.front().pauseMs;
                }
                bool pathOk = false, spawnOk = false;
                size_t spawnIndex = 0;
                for (const SquadPath& r : reloaded.squadPaths) pathOk = pathOk || (r.id == path.id && r.name == path.name && r.mode == 1);
                for (size_t k = 0; k < reloaded.squadSpawns.size(); ++k) {
                    const SquadSpawn& r = reloaded.squadSpawns[k];
                    if (r.id != spawn.id) continue;
                    spawnIndex = k;
                    spawnOk = r.typeId == type.id && r.pathId == path.id && r.respawnSeconds == 300 && !r.enabled && r.comment == spawn.comment &&
                              (!arrivalColumn || r.arrival == 1);
                }
                // Figures: 1 + 3 (each line's max), a column 2 m apart going back along +z (rotation 0 faces -z).
                content = reloaded;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
                const std::vector<tr::Vec3> figures = scene.serverFigurePositions(Selection{SelectionKind::SquadSpawn, spawnIndex});
                bool figuresOk = figures.size() == 4;
                for (size_t n = 0; figuresOk && n < figures.size(); ++n)
                    figuresOk = std::fabs(figures[n].x - base.x) < 1e-3f && std::fabs(figures[n].z - (base.z + 2.0f * float(n))) < 1e-3f;
                std::printf("squad save test: saved %d (%d added, %d changed, %d deleted%s%s), type %s, edited type %s, path %s, points %d/3, "
                            "edited point %s, spawn %s, figures %zu %s\n", saved, summary.inserted, summary.updated, summary.deleted,
                            error.empty() ? "" : ": ", error.c_str(), typeOk ? "ok" : "FAILED", editedTypeOk ? "ok" : "FAILED", pathOk ? "ok" : "FAILED",
                            pointsOk, editedPointOk ? "ok" : "FAILED", spawnOk ? "ok" : "FAILED", figures.size(), figuresOk ? "ok" : "FAILED");
                // The middle point out.
                WorldContent edited2 = reloaded;
                edited2.squadPoints.erase(std::remove_if(edited2.squadPoints.begin(), edited2.squadPoints.end(),
                                                         [&](const SquadPathPoint& q) { return q.pathId == path.id && q.step == 2; }),
                                          edited2.squadPoints.end());
                const bool saved2 = database->save(reloaded, edited2, summary, error);
                const WorldContent reloaded2 = database->loadMap(content.mapContextId);
                std::vector<int32_t> steps;
                for (const SquadPathPoint& q : reloaded2.squadPoints) if (q.pathId == path.id) steps.push_back(q.step);
                std::printf("squad save test, point deleted: saved %d (%d deleted), steps left %s\n", saved2, summary.deleted,
                            steps == std::vector<int32_t>{1, 3} ? "1, 3 ok" : "FAILED");
                const bool restored = database->save(reloaded2, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                bool sameBack = back.squadTypes.size() == original.squadTypes.size() && back.squadPaths.size() == original.squadPaths.size() &&
                                back.squadPoints.size() == original.squadPoints.size() && back.squadSpawns.size() == original.squadSpawns.size();
                if (sameBack && hadTypes) sameBack = back.squadTypes.front().spacing == original.squadTypes.front().spacing &&
                                                     back.squadTypes.front().members.size() == original.squadTypes.front().members.size();
                if (sameBack && hadPoints) sameBack = back.squadPoints.front().pauseMs == original.squadPoints.front().pauseMs;
                std::printf("squad save test restore: %d (%d added, %d changed, %d deleted), %s\n", restored, summary.inserted, summary.updated,
                            summary.deleted, sameBack ? "as before" : "DIFFERS");
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with the tables of Rasa.NET development b22b4a4d (spawnpool_draw, local_teleporter_link, world_container /
            // world_container_item): change or add a pool's draw count, drop the first local link and repoint the second, add a container
            // with two items; save, reload and compare; then change the container (an item's quantity, one item removed, a loot profile);
            // save, reload, compare; and restore everything.
            if (envValue("RASA_SAVETEST") && database->hasTable("world_container") && database->hasTable("spawnpool_draw") &&
                database->hasTable("local_teleporter_link")) {
                const WorldContent original = content;
                WorldContent edited = content;
                bool drawChanged = false;
                if (!edited.draws.empty()) {
                    edited.draws.front().count += 1;
                    drawChanged = true;
                } else {
                    for (const SpawnPool& p : edited.spawnPools)
                        if (p.id > 0) { edited.draws.push_back(PoolDraw{p.id, 4}); drawChanged = true; break; }
                }
                if (edited.localTeleporterLinks.size() >= 2) {
                    const int64_t to = edited.localTeleporterLinks.front().toTeleporterId;
                    edited.localTeleporterLinks.erase(edited.localTeleporterLinks.begin());
                    if (edited.localTeleporterLinks.front().fromTeleporterId != to) edited.localTeleporterLinks.front().toTeleporterId = to;
                }
                PlacedObject container;
                container.kind = ObjectKind::WorldContainer;
                container.classId = database->treasureDispenserClasses().empty() ? 7861 : *database->treasureDispenserClasses().begin();
                container.mapContextId = content.mapContextId;
                container.position = tr::Vec3{11, 12, 13};
                container.rotation = 0.75f;
                container.name = "save test container";
                container.container.cipherLevel = 12;
                container.container.resetSeconds = 600;
                container.container.items = {ContainerItem{13066, 2}, ContainerItem{13096, 1}};
                edited.objects.push_back(container);
                // The id the editor gives: the TABLE's largest + 1 (other maps' containers count; ec5d1916 ships some).
                int64_t tableLargest = 0;
                {
                    const DbTable containers = database->loadTable("world_container");
                    const int idColumn = containers.column("id");
                    for (const auto& row : containers.rows)
                        if (idColumn >= 0 && !row[size_t(idColumn)].isNull()) tableLargest = std::max(tableLargest, row[size_t(idColumn)].asInt());
                }
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                WorldContent reloaded = database->loadMap(content.mapContextId);
                const auto sameDraws = [](std::vector<PoolDraw> a, std::vector<PoolDraw> b) {
                    const auto by = [](const PoolDraw& x, const PoolDraw& y) { return x.poolId < y.poolId; };
                    std::sort(a.begin(), a.end(), by);
                    std::sort(b.begin(), b.end(), by);
                    if (a.size() != b.size()) return false;
                    for (size_t k = 0; k < a.size(); ++k)
                        if (a[k].poolId != b[k].poolId || a[k].count != b[k].count) return false;
                    return true;
                };
                const auto sameLinks = [](std::vector<LocalTeleporterLink> a, std::vector<LocalTeleporterLink> b) {
                    const auto by = [](const LocalTeleporterLink& x, const LocalTeleporterLink& y) { return x.fromTeleporterId < y.fromTeleporterId; };
                    std::sort(a.begin(), a.end(), by);
                    std::sort(b.begin(), b.end(), by);
                    if (a.size() != b.size()) return false;
                    for (size_t k = 0; k < a.size(); ++k)
                        if (a[k].fromTeleporterId != b[k].fromTeleporterId || a[k].toTeleporterId != b[k].toTeleporterId) return false;
                    return true;
                };
                const auto findContainer = [](const WorldContent& w) -> const PlacedObject* {
                    for (const PlacedObject& o : w.objects)
                        if (o.kind == ObjectKind::WorldContainer && o.name == "save test container") return &o;
                    return nullptr;
                };
                const int64_t largest = tableLargest;
                const PlacedObject* r = findContainer(reloaded);
                const bool containerOk = r && r->classId == container.classId && r->container.cipherLevel == 12 && r->container.resetSeconds == 600 &&
                                         r->container.lootProfileKey.empty() && r->container.items.size() == 2 && r->container.items[0].itemTemplateId == 13066 &&
                                         r->container.items[0].quantity == 2 && r->container.items[1].itemTemplateId == 13096 && std::fabs(r->rotation - 0.75f) < 1e-4f &&
                                         std::fabs(r->position.z - 13.0f) < 1e-4f && r->id > 0;
                std::printf("b22b4a4d save test: saved %d (%d added, %d changed, %d deleted%s%s), draws %s%s, local links %s (%zu -> %zu), container %s (id %lld)\n",
                            saved, summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(),
                            sameDraws(edited.draws, reloaded.draws) ? "match" : "DIFFER", drawChanged ? "" : " (none to change)",
                            sameLinks(edited.localTeleporterLinks, reloaded.localTeleporterLinks) ? "match" : "DIFFER", original.localTeleporterLinks.size(),
                            reloaded.localTeleporterLinks.size(), containerOk ? "ok" : "FAILED", r ? static_cast<long long>(r->id) : -1LL);
                // Second save: the container changed (quantity, an item removed, a loot profile when the world has one).
                WorldContent second = reloaded;
                std::string profile;
                if (database->hasTable("loot_profile")) {
                    const DbTable profiles = database->loadTable("loot_profile");
                    if (!profiles.rows.empty() && profiles.column("profile_key") >= 0) profile = profiles.rows.front()[size_t(profiles.column("profile_key"))].t;
                }
                for (PlacedObject& o : second.objects)
                    if (o.kind == ObjectKind::WorldContainer && o.name == "save test container") {
                        o.container.items.front().quantity = 7;
                        o.container.items.pop_back();
                        o.container.lootProfileKey = profile;
                    }
                const bool saved2 = database->save(reloaded, second, summary, error);
                const WorldContent reloaded2 = database->loadMap(content.mapContextId);
                const PlacedObject* r2 = findContainer(reloaded2);
                const bool changedOk = r2 && r && r2->id == r->id && r2->container.items.size() == 1 && r2->container.items[0].quantity == 7 &&
                                       r2->container.lootProfileKey == profile;
                std::printf("b22b4a4d save test 2: saved %d (%d changed%s%s), container change %s (profile \"%s\"), id given %s (largest before %lld)\n", saved2,
                            summary.updated, error.empty() ? "" : ": ", error.c_str(), changedOk ? "ok" : "FAILED", profile.c_str(),
                            r && r->id == largest + 1 ? "largest + 1" : "NOT largest + 1", static_cast<long long>(largest));
                const bool restored = database->save(reloaded2, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                size_t containerItems = 0;
                if (database->hasTable("world_container_item")) {
                    const DbTable items = database->loadTable("world_container_item");
                    containerItems = items.rows.size();
                }
                std::printf("b22b4a4d save test restore: %d (%d deleted%s%s), draws %s, local links %s, container %s, world_container_item rows %zu\n", restored,
                            summary.deleted, error.empty() ? "" : ": ", error.c_str(), sameDraws(original.draws, back.draws) ? "original back" : "NOT RESTORED",
                            sameLinks(original.localTeleporterLinks, back.localTeleporterLinks) ? "original back" : "NOT RESTORED",
                            findContainer(back) ? "STILL THERE" : "gone", containerItems);
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_MARKERS=1: the client's map-screen markers of this map (uimapmarker.factionedmarkers) and their map_marker bindings, with
            // the distance from the marker to the bound object recomputed against the stored match_distance.
            if (envValue("RASA_MARKERS")) {
                const int32_t mapTemplateId = int32_t(tr::py::asInt(
                    tr::py::item(tr::py::dictGet(data.global("generated.client.gamecontext", "lookup"), content.mapContextId), 3), -1));   // gamecontext [3]
                const std::vector<tr::MapScreenMarker> markers = data.factionedMapMarkers(mapTemplateId);
                size_t bound = 0, agree = 0;
                for (const tr::MapScreenMarker& m : markers) {
                    std::string binding = "unbound";
                    for (const MapMarkerBinding& b : content.mapMarkers) {
                        if (b.markerEntityId != m.entityId) continue;
                        ++bound;
                        tr::Vec3 p{};
                        bool found = false;
                        if (b.objectKind == 1)
                            for (const Teleporter& t : content.teleporters)
                                if (t.id == b.objectId) p = t.position, found = true;
                        if (b.objectKind == 2)
                            for (const PlacedObject& o : content.objects)
                                if (o.kind == ObjectKind::Kraftwerk && o.id == b.objectId) p = o.position, found = true;
                        const double d = std::sqrt(double(p.x - m.x) * (p.x - m.x) + double(p.y - m.y) * (p.y - m.y) + double(p.z - m.z) * (p.z - m.z));
                        if (found && std::fabs(d - b.matchDistance) < 0.02) ++agree;
                        char line[160];
                        std::snprintf(line, sizeof line, "kind %d id %lld, stored %.2f m, recomputed %.2f m", b.objectKind, static_cast<long long>(b.objectId),
                                      b.matchDistance, found ? d : -1.0);
                        binding = line;
                    }
                    std::printf("marker %lld type %d %s (%.1f %.1f %.1f): %s\n", static_cast<long long>(m.entityId), m.type, m.name.c_str(), m.x, m.y, m.z,
                                binding.c_str());
                }
                std::printf("markers: %zu client, %zu bound, %zu bindings in map_marker, %zu distances agree\n", markers.size(), bound,
                            content.mapMarkers.size(), agree);
            }
            // RASA_SAVETEST with map markers (maps with bindings): unbind the first, rebind the second to another object with a new
            // distance and comment, save, reload, compare, restore.
            if (envValue("RASA_SAVETEST") && database->hasTable("map_marker") && content.mapMarkers.size() >= 2) {
                const WorldContent original = content;
                WorldContent edited = content;
                const MapMarkerBinding dropped = edited.mapMarkers.front();
                edited.mapMarkers.erase(edited.mapMarkers.begin());
                MapMarkerBinding& changed = edited.mapMarkers.front();
                changed.objectId = 4242;
                changed.matchDistance = 7.25;
                changed.hasComment = true;
                changed.comment = "save test marker";
                const MapMarkerBinding expect = changed;
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                bool ok = reloaded.mapMarkers.size() == edited.mapMarkers.size();
                for (const MapMarkerBinding& m : reloaded.mapMarkers) {
                    if (m.markerEntityId == dropped.markerEntityId) ok = false;
                    if (m.markerEntityId == expect.markerEntityId)
                        ok = ok && m.objectId == 4242 && std::fabs(m.matchDistance - 7.25) < 1e-9 && m.hasComment && m.comment == "save test marker";
                }
                const bool restored = database->save(reloaded, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                std::printf("map marker save test: saved %d%s%s, %s; restored %d, %zu bindings (originally %zu)\n", saved, error.empty() ? "" : ": ",
                            error.c_str(), ok ? "bindings match" : "FAILED", restored, back.mapMarkers.size(), original.mapMarkers.size());
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with control point links (maps with control points): drop the first link, add a boss link, save, reload,
            // compare as sets, then restore.
            if (envValue("RASA_SAVETEST") && database->hasTable("control_point_link") && !content.controlPointLinks.empty()) {
                const WorldContent original = content;
                WorldContent edited = content;
                const ControlPointLink dropped = edited.controlPointLinks.front();
                edited.controlPointLinks.erase(edited.controlPointLinks.begin());
                const ControlPointLink added{dropped.controlPointId, 5, 999001};
                edited.controlPointLinks.push_back(added);
                WorldDatabase::SaveSummary summary;
                std::string error;
                const bool saved = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                const auto has = [](const std::vector<ControlPointLink>& list, const ControlPointLink& l) {
                    for (const ControlPointLink& x : list)
                        if (x.controlPointId == l.controlPointId && x.kind == l.kind && x.objectId == l.objectId) return true;
                    return false;
                };
                const bool ok = reloaded.controlPointLinks.size() == edited.controlPointLinks.size() && has(reloaded.controlPointLinks, added) &&
                                !has(reloaded.controlPointLinks, dropped);
                const bool restored = database->save(reloaded, original, summary, error);
                const WorldContent back = database->loadMap(content.mapContextId);
                std::printf("control point link save test: saved %d%s%s, %s; restored %d, %zu links (originally %zu)\n", saved, error.empty() ? "" : ": ",
                            error.c_str(), ok ? "links match" : "FAILED", restored, back.controlPointLinks.size(), original.controlPointLinks.size());
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST with control points (worlds with marker_entity_id / default_owner): flip the first point's owner and add a
            // point (id = largest + 1), save, reload; link the new point, save; then restore, which deletes the new point and its link.
            const auto firstPoint = std::find_if(content.objects.begin(), content.objects.end(), [](const PlacedObject& o) { return o.kind == ObjectKind::ControlPoint; });
            if (envValue("RASA_SAVETEST") && database->hasColumn("control_point", "marker_entity_id") && database->hasColumn("control_point", "default_owner") &&
                firstPoint != content.objects.end()) {
                const WorldContent original = content;
                const auto largestId = [&] {
                    const DbTable t = database->loadTable("control_point");
                    int64_t m = 0;
                    for (const auto& r : t.rows) m = std::max<int64_t>(m, r[size_t(t.column("id"))].asInt());
                    return m;
                };
                const int64_t before = largestId();
                WorldContent edited = content;
                PlacedObject& flippedPoint = *std::find_if(edited.objects.begin(), edited.objects.end(), [](const PlacedObject& o) { return o.kind == ObjectKind::ControlPoint; });
                flippedPoint.controlPoint.defaultOwner = flippedPoint.controlPoint.defaultOwner == 1 ? 0 : 1;
                const PlacedObject first = flippedPoint;               // a copy: the push_back below may move the vector
                PlacedObject added = first;
                added.id = 0;
                added.name = "save test point";
                added.position.x += 3.0f;
                added.controlPoint.markerEntityId = 0;
                edited.objects.push_back(added);
                WorldDatabase::SaveSummary summary;
                std::string error;
                bool ok = database->save(original, edited, summary, error);
                const WorldContent reloaded = database->loadMap(content.mapContextId);
                const PlacedObject* newPoint = nullptr;
                const PlacedObject* flipped = nullptr;
                for (const PlacedObject& o : reloaded.objects) {
                    if (o.kind == ObjectKind::ControlPoint && o.name == "save test point") newPoint = &o;
                    if (o.kind == ObjectKind::ControlPoint && o.id == first.id) flipped = &o;
                }
                ok = ok && newPoint && newPoint->id == before + 1 && newPoint->classId == added.classId && newPoint->controlPoint.markerEntityId == 0 &&
                     newPoint->controlPoint.defaultOwner == added.controlPoint.defaultOwner && flipped &&
                     flipped->controlPoint.defaultOwner == first.controlPoint.defaultOwner;
                const int64_t newId = newPoint ? newPoint->id : 0;
                WorldContent linked = reloaded;
                if (newId) linked.controlPointLinks.push_back(ControlPointLink{newId, 5, 999002});
                ok = database->save(reloaded, linked, summary, error) && ok;
                const WorldContent withLink = database->loadMap(content.mapContextId);
                bool linkSaved = false;
                for (const ControlPointLink& l : withLink.controlPointLinks) linkSaved = linkSaved || (l.controlPointId == newId && l.objectId == 999002);
                const bool restored = database->save(withLink, original, summary, error);
                const DbTable links = database->loadTable("control_point_link");
                bool linkGone = true;
                for (const auto& r : links.rows) linkGone = linkGone && r[size_t(links.column("control_point_id"))].asInt() != newId;
                const bool pointGone = largestId() == before;
                const WorldContent back = database->loadMap(content.mapContextId);
                const PlacedObject* firstBack = nullptr;
                for (const PlacedObject& o : back.objects)
                    if (o.kind == ObjectKind::ControlPoint && o.id == first.id) firstBack = &o;
                const bool ownerBack = firstBack && firstBack->controlPoint.defaultOwner == firstPoint->controlPoint.defaultOwner;
                std::printf("control point save test: %s (new id %lld after %lld, owner flipped and read back, link %s); restored %d: point %s, its links %s, "
                            "owner %s%s%s\n",
                            ok ? "saved" : "FAILED", static_cast<long long>(newId), static_cast<long long>(before), linkSaved ? "saved" : "NOT saved", restored,
                            pointGone ? "deleted" : "STILL THERE", linkGone ? "deleted" : "STILL THERE", ownerBack ? "back" : "NOT back",
                            error.empty() ? "" : ": ", error.c_str());
                content = back;
                scene.setServerContent(&content, database.get(), [&](int32_t id) { return data.classMeshName(id); },
                                       [&](const Creature& c) { return resolveAvatar(data, *database, c); });
            }
            // RASA_SAVETEST also round-trips the creature definitions: change the first creature with stats and appearance (level,
            // stat row removed, a slot recoloured), add a new creature, save, reload and check (the copy keeps the changes).
            if (envValue("RASA_SAVETEST")) {
                const std::vector<CreatureDefinition> before = database->creatureDefinitions();
                std::vector<CreatureDefinition> edited = before;
                CreatureDefinition* target = nullptr;
                for (CreatureDefinition& d : edited)
                    if (d.hasStat && !d.appearance.empty()) { target = &d; break; }
                if (target) {
                    const int32_t id = target->creature.id;
                    target->creature.level += 1;
                    target->creature.action8 = database->creatureActions().empty() ? 0 : database->creatureActions().front().id;
                    target->hasStat = false;
                    target->appearance.front().colour = 0xff112233;
                    const bool barkTable = database->hasTable("npc_bark");
                    if (barkTable) target->barks = {22, 94};                   // npc_bark (development b22b4a4d)
                    const bool scaleTable = database->hasTable("creature_scale");     // creature_scale (development ec5d1916)
                    if (scaleTable) {
                        target->hasScale = true;
                        target->scale = 1.75;
                    }
                    // creature_tint (development f9130175): the target gets its own hue (hue2 NULL), the new creature a no-tint row, and
                    // another creature's existing row is removed.
                    const bool tintTable = database->hasTable("creature_tint");
                    int32_t untintedId = 0;
                    if (tintTable) {
                        target->hasTint = true;
                        target->tintHasHue = true;
                        target->tintHue = 0xff3366ccu;
                        target->tintHasHue2 = false;
                        for (CreatureDefinition& d : edited)
                            if (d.hasTint && &d != target) { untintedId = d.creature.id; d.hasTint = false; break; }
                    }
                    const int32_t expectLevel = target->creature.level, expectAction8 = target->creature.action8;
                    CreatureDefinition added = *target;
                    added.creature.id = edited.back().creature.id + 1;
                    added.creature.comment = "save test creature";
                    added.hasStat = true;
                    added.stat = CreatureStat{1, 2, 3, 4, 5};
                    if (barkTable) added.barks = {852};
                    added.hasScale = false;
                    if (tintTable) added.tintHasHue = false;                  // a row with no tint
                    edited.push_back(added);
                    WorldDatabase::SaveSummary summary;
                    std::string error;
                    const bool saved = database->saveCreatures(before, edited, summary, error);
                    const Creature* c = database->creature(id);
                    const Creature* n = database->creature(added.creature.id);
                    const CreatureStat* ns = database->creatureStat(added.creature.id);
                    const bool ok = c && c->level == expectLevel && c->action8 == expectAction8 && !database->creatureStat(id) &&
                                    !database->appearance(id).empty() && database->appearance(id).front().colour == 0xff112233u && n &&
                                    n->comment == "save test creature" && ns && ns->armor == 5 &&
                                    database->appearance(added.creature.id).size() == added.appearance.size();
                    bool barksOk = !barkTable;
                    if (barkTable) {
                        bool targetOk = false, addedOk = false;
                        for (const CreatureDefinition& d : database->creatureDefinitions()) {
                            if (d.creature.id == id) targetOk = d.barks == std::vector<int32_t>{22, 94};
                            if (d.creature.id == added.creature.id) addedOk = d.barks == std::vector<int32_t>{852};
                        }
                        barksOk = targetOk && addedOk;
                        std::printf("creature save test: barks %s\n", barksOk ? "match" : "DIFFER");
                    }
                    if (tintTable) {
                        bool targetOk = false, addedOk = false, removedOk = untintedId == 0;
                        for (const CreatureDefinition& d : database->creatureDefinitions()) {
                            if (d.creature.id == id) targetOk = d.hasTint && d.tintHasHue && d.tintHue == 0xff3366ccu && !d.tintHasHue2;
                            if (d.creature.id == added.creature.id) addedOk = d.hasTint && !d.tintHasHue && !d.tintHasHue2;
                            if (untintedId != 0 && d.creature.id == untintedId) removedOk = !d.hasTint;
                        }
                        const bool drawn = c && c->hasTint && c->tintHasHue && c->tintHue == 0xff3366ccu;
                        std::printf("creature save test: tint %s (own hue %d, no-tint row %d, row %d removed %d, creature row %d)\n",
                                    targetOk && addedOk && removedOk && drawn ? "matches" : "DIFFERS", targetOk, addedOk, untintedId, removedOk, drawn);
                    }
                    if (scaleTable)
                        std::printf("creature save test: scale %s\n",
                                    c && std::fabs(c->scale - 1.75f) < 1e-5f && n && n->scale == 1.0f ? "matches" : "DIFFERS");
                    std::printf("creature save test: saved %d (%d added, %d changed, %d deleted%s%s), checks %s\n", saved, summary.inserted,
                                summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(), ok ? "passed" : "FAILED");
                }
                // Generic tables (missions): edit, delete and add rows of two tables, save, reload and compare row for row.
                {
                    const DbTable objectives = database->loadTable("mission_objective_definition");
                    const DbTable triggers = database->loadTable("mission_trigger");
                    DbTable objectives2 = objectives, triggers2 = triggers;
                    const int comment = objectives2.column("comment"), objectiveId = objectives2.column("objective_id");
                    objectives2.rows.front()[size_t(comment)] = DbValue::text("generic save test");
                    std::vector<DbValue> added = objectives2.rows.front();
                    added[size_t(objectiveId)] = DbValue::integer(9999);
                    objectives2.rows.push_back(added);
                    triggers2.rows.erase(triggers2.rows.begin());
                    WorldDatabase::SaveSummary summary;
                    std::string error;
                    const bool saved = database->saveTables({{&objectives, &objectives2}, {&triggers, &triggers2}}, summary, error);
                    const DbTable objectives3 = database->loadTable("mission_objective_definition");
                    const DbTable triggers3 = database->loadTable("mission_trigger");
                    auto sameRows = [](const DbTable& a, const DbTable& b) {
                        if (a.rows.size() != b.rows.size()) return false;
                        for (const auto& row : a.rows)
                            if (std::find(b.rows.begin(), b.rows.end(), row) == b.rows.end()) return false;
                        return true;
                    };
                    std::printf("generic table save test: saved %d (%d added, %d changed, %d deleted%s%s), objectives %s, triggers %s; key %zu columns\n",
                                saved, summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(),
                                sameRows(objectives2, objectives3) ? "match" : "DIFFER", sameRows(triggers2, triggers3) ? "match" : "DIFFER",
                                objectives.key.size());
                    // Restore (the test can then run again on the same database - a MySQL server is not a fresh copy each time).
                    if (saved) {
                        const bool restored = database->saveTables({{&objectives3, &objectives}, {&triggers3, &triggers}}, summary, error);
                        std::printf("generic table save test restore: %d, %s\n", restored,
                                    sameRows(objectives, database->loadTable("mission_objective_definition")) &&
                                            sameRows(triggers, database->loadTable("mission_trigger"))
                                        ? "original back"
                                        : "FAILED");
                    }
                }
                // Foreign keys (PRAGMA foreign_keys = ON in WorldDatabase): deleting a mission that still has a mission_area row
                // (ON DELETE RESTRICT) must fail and leave the mission in place.
                {
                    const DbTable missions = database->loadTable("mission_content_definition");
                    const DbTable areas = database->loadTable("mission_area");
                    if (!areas.rows.empty()) {
                        const int64_t mission = areas.rows.front()[size_t(areas.column("mission_id"))].asInt();
                        const std::string revision = areas.rows.front()[size_t(areas.column("content_revision"))].t;
                        DbTable missions2 = missions;
                        const int idColumn = missions2.column("mission_id"), revisionColumn = missions2.column("content_revision");
                        missions2.rows.erase(std::remove_if(missions2.rows.begin(), missions2.rows.end(),
                                                            [&](const std::vector<DbValue>& r) {
                                                                return r[size_t(idColumn)].asInt() == mission && r[size_t(revisionColumn)].t == revision;
                                                            }),
                                             missions2.rows.end());
                        WorldDatabase::SaveSummary summary;
                        std::string error;
                        const bool saved = database->saveTables({{&missions, &missions2}}, summary, error);
                        const DbTable missions3 = database->loadTable("mission_content_definition");
                        std::printf("foreign key test: deleting mission %lld/%s with an area %s (%s); missions %zu -> %zu\n", static_cast<long long>(mission),
                                    revision.c_str(), saved ? "SAVED (not enforced)" : "refused", error.c_str(), missions.rows.size(), missions3.rows.size());
                    }
                }
                // NPC / vendor rows: a vendor gets a flat price, loses its first stock item and gains one, a greeting and a package.
                std::vector<CreatureDefinition> before2 = database->creatureDefinitions();
                std::vector<CreatureDefinition> edited2 = before2;
                for (CreatureDefinition& d : edited2) {
                    if (!d.hasVendor || d.vendorItems.size() < 2 || d.hasVendorPrice) continue;
                    const int32_t id = d.creature.id;
                    std::vector<int32_t> stock(d.vendorItems.begin() + 1, d.vendorItems.end());
                    stock.push_back(13066);
                    d.vendorItems = stock;
                    d.hasVendorPrice = true;
                    d.vendorPrice = 77;
                    d.hasGreeting = true;
                    d.greetingId = 120;
                    d.greetingImportant = database->hasColumn("npc_greeting", "important");
                    d.hasNpcPackage = true;
                    d.npcPackageId = 113;
                    d.npcPackageComment = "save test package";
                    WorldDatabase::SaveSummary summary;
                    std::string error;
                    const bool saved = database->saveCreatures(before2, edited2, summary, error);
                    bool ok = false;
                    for (const CreatureDefinition& r : database->creatureDefinitions())
                        if (r.creature.id == id)
                            ok = r.hasVendorPrice && r.vendorPrice == 77 && r.vendorItems == stock && r.hasGreeting && r.greetingId == 120 &&
                                 r.greetingImportant == database->hasColumn("npc_greeting", "important") &&
                                 r.hasNpcPackage && r.npcPackageId == 113 && r.npcPackageComment == "save test package";
                    std::printf("vendor save test (creature %d): saved %d (%d added, %d changed, %d deleted%s%s), checks %s; greeting 120 = \"%s\"\n", id,
                                saved, summary.inserted, summary.updated, summary.deleted, error.empty() ? "" : ": ", error.c_str(),
                                ok ? "passed" : "FAILED", data.npcGreeting(120).c_str());
                    break;
                }
            }
            // RASA_MIGRATIONTEST=<an untouched copy of the database> (after RASA_SAVETEST, whose saves each wrote a migration): rolls every
            // applied migration back, newest first, and compares every table (__EFMigrationsHistory aside) with the copy; then applies them
            // again, oldest first, and compares with the state the saves left.
            if (const char* base = std::getenv("RASA_MIGRATIONTEST"); base && *base) {
                const auto fingerprint = [](const WorldDatabase& db) {
                    std::map<std::string, std::vector<std::string>> tables;
                    for (const auto& [name, count] : db.tableCounts()) {
                        if (name == "rasaedit_migration" || name == "__EFMigrationsHistory" || name == "sqlite_sequence") continue;
                        std::vector<std::string>& rows = tables[name];
                        for (const auto& row : db.loadTable(name).rows) {
                            std::string text;
                            for (const DbValue& v : row) {
                                char real[40];
                                std::snprintf(real, sizeof real, "%.17g", v.r);
                                text += v.type == DbValue::Type::Null ? "N" : v.type == DbValue::Type::Int ? "i" + std::to_string(v.i)
                                        : v.type == DbValue::Type::Real ? std::string("r") + real : "t" + v.t;
                                text += '\x1f';
                            }
                            rows.push_back(std::move(text));
                        }
                        std::sort(rows.begin(), rows.end());
                    }
                    return tables;
                };
                const auto differing = [](const std::map<std::string, std::vector<std::string>>& a, const std::map<std::string, std::vector<std::string>>& b) {
                    std::string out;
                    for (const auto& [name, rows] : a) {
                        const auto it = b.find(name);
                        if (it == b.end() || it->second != rows) out += (out.empty() ? "" : ", ") + name;
                    }
                    return out.empty() ? std::string("none") : out;
                };
                try {
                    WorldDatabase original(base);
                    const auto before = fingerprint(original);
                    const auto after = fingerprint(*database);
                    std::vector<WorldDatabase::MigrationRecord> list = database->migrations();     // newest first
                    int rolled = 0, applied = 0;
                    std::string error;
                    for (const auto& m : list)
                        if (m.applied) {
                            if (!database->setMigrationApplied(m.name, false, error)) {
                                std::printf("migration test: roll back of %s FAILED: %s\n", m.name.c_str(), error.c_str());
                                break;
                            }
                            ++rolled;
                        }
                    const std::string backDiff = differing(before, fingerprint(*database));
                    int stillRecorded = 0;
                    for (const auto& m : database->migrations()) stillRecorded += m.applied ? 1 : 0;
                    std::printf("migration test: %zu migrations, %d rolled back; tables differing from the untouched copy: %s; RasaEdit ids left "
                                "in __EFMigrationsHistory: %d\n", list.size(), rolled, backDiff.c_str(), stillRecorded);
                    for (auto it = list.rbegin(); it != list.rend(); ++it)
                        if (it->applied) {
                            if (!database->setMigrationApplied(it->name, true, error)) {
                                std::printf("migration test: re-apply of %s FAILED: %s\n", it->name.c_str(), error.c_str());
                                break;
                            }
                            ++applied;
                        }
                    std::printf("migration test: %d applied again; tables differing from the saved state: %s\n", applied,
                                differing(after, fingerprint(*database)).c_str());
                    // A rollback refused when the data moved on: the oldest migration with an UPDATE, rolled back while the later ones
                    // (RASA_SAVETEST's restores put the same rows back) are applied - its Down finds the rows changed since.
                    const std::vector<WorldDatabase::MigrationRecord> now = database->migrations();
                    for (auto it = now.rbegin(); it != now.rend(); ++it)
                        if (it->applied && it->upSql.find("UPDATE ") != std::string::npos) {
                            const auto& m = *it;
                            const bool ok = database->setMigrationApplied(m.name, false, error);
                            std::printf("migration test: rolling back the older %s under newer ones: %s\n", m.name.c_str(),
                                        ok ? "done (no newer change of its rows)" : ("refused - " + error.substr(0, 160)).c_str());
                            if (ok) database->setMigrationApplied(m.name, true, error);
                            break;
                        }
                } catch (const std::exception& e) {
                    std::printf("migration test FAILED: %s\n", e.what());
                }
            }
            // Avatar assembly of the first few spawned creatures that wear swap-set items.
            int listed = 0;
            for (const SpawnPool& pool : content.spawnPools) {
                const Creature* c = database->creature(pool.slot1.creatureId);
                if (!c || listed >= 4) continue;
                const AvatarLook look = resolveAvatar(data, *database, *c);
                if (look.parts.empty()) continue;
                ++listed;
                std::printf("avatar %d %s: base %s, skin %08x, pose %s\n", c->id, c->comment.c_str(), look.baseMesh.c_str(), look.skinColour,
                            look.poseAnimation.empty() ? "(bind)" : look.poseAnimation.c_str());
                for (const AvatarPart& part : look.parts)
                    std::printf("    slot %d -> swap set %u (%s) from %s, colour %08x\n", part.slotId, part.swapsetId,
                                data.swapsetName(int32_t(part.swapsetId)).c_str(), part.mesh.c_str(), part.colour);
                for (const AvatarAccessory& a : look.accessories)
                    std::printf("    accessory %s on connection point %d (%s)\n", a.mesh.c_str(), a.connectionPoint,
                                tr::connectionPointIdName(uint32_t(a.connectionPoint)).c_str());
            }
            std::printf("server content: %zu spawn pools, %zu teleporters, %zu objects, %zu links\n", content.spawnPools.size(),
                        content.teleporters.size(), content.objects.size(), content.mapLinks.size());
        }
        scene.loadPending(1e9);
        {
            size_t layer6 = 0;
            for (size_t k = 0; k < map.map.entities.size(); ++k) layer6 += scene.entityCullingLayer(k) == 6 ? 1 : 0;
            std::printf("entities on culling layer 6 (never drawn): %zu\n", layer6);
            size_t noCast = 0;
            for (size_t k = 0; k < map.map.entities.size(); ++k) noCast += scene.entityCastsShadow(k) ? 0 : 1;
            std::printf("entities whose class casts no shadow (vizsetting castsShadowFlag 0): %zu\n", noCast);
        }
        std::printf("models: %zu loaded, %zu failed, %zu total; textures %zu\n", scene.modelsLoaded(), scene.modelsFailed(), scene.modelsTotal(), scene.texturesLoaded());
        // RASA_BOUNDSCHECK=1: per map entity with a loaded model, how far the .map's stored bounds (StaticBodySetBounds) reach past the
        // model's solid geometry and past its pieces' BBOX union (the game's body box), and whether they take in the entity's attached
        // lights (positions, or the range spheres) - summary for entities with and without lights, then lit examples by mesh.
        if (envValue("RASA_BOUNDSCHECK")) {
            struct Stat { size_t n = 0, pastGeo = 0, pastPieces = 0, holdsLights = 0, holdsRanges = 0; };
            Stat lit, unlit;
            std::set<std::string> shown;
            std::set<std::string> shownUnlit, shownPsysMiss;
            std::map<std::string, std::pair<size_t, float>> unlitNoPsys;   // mesh -> (entities larger than the pieces, largest overshoot)
            size_t unlitByPsys[2][2] = {};          // [has particle mounts][box > 0.5 m past the pieces]
            auto mesh0 = [&](const tr::MapEntity& e) { return data.classMeshName(e.classId); };
            // A .pfx's own bounds: the PSYS's BBOX chunk (the last BBOX in the file; trformats' reader skips it). Header: tag, size,
            // version, 0; version 2 starts with an isEmpty byte, then min, max (as the .geo BBOX).
            std::map<std::string, std::optional<tr::Bounds>> psysBox;
            auto pfxBounds = [&](const std::string& file) -> std::optional<tr::Bounds> {
                auto it = psysBox.find(file);
                if (it != psysBox.end()) return it->second;
                std::optional<tr::Bounds> out;
                try {
                    const tr::Bytes b = assets.read(file);
                    for (size_t at = b.size() >= 4 ? b.size() - 4 : 0; at-- > 0;) {
                        const bool tag = (b[at] == 'B' && b[at + 1] == 'B' && b[at + 2] == 'O' && b[at + 3] == 'X') ||
                                         (b[at] == 'X' && b[at + 1] == 'O' && b[at + 2] == 'B' && b[at + 3] == 'B');
                        if (!tag || at + 16 > b.size()) continue;
                        uint32_t version;
                        std::memcpy(&version, &b[at + 8], 4);
                        size_t q = at + 16 + (version == 2 ? 1 : 0);
                        if (q + 24 > b.size()) break;
                        float f[6];
                        std::memcpy(f, &b[q], 24);
                        out = tr::Bounds{tr::Vec3{f[0], f[1], f[2]}, tr::Vec3{f[3], f[4], f[5]}};
                        break;
                    }
                } catch (const std::exception&) {}
                psysBox[file] = out;
                return out;
            };
            size_t psysFits = 0, psysTotal = 0;
            auto beyond = [](const tr::Bounds& outer, const tr::Bounds& inner) {   // largest distance outer reaches past inner on any side
                return std::max({inner.min.x - outer.min.x, inner.min.y - outer.min.y, inner.min.z - outer.min.z,
                                 outer.max.x - inner.max.x, outer.max.y - inner.max.y, outer.max.z - inner.max.z});
            };
            auto inside = [](const tr::Bounds& b, const tr::Vec3& p, float pad) {
                return p.x >= b.min.x - pad && p.y >= b.min.y - pad && p.z >= b.min.z - pad && p.x <= b.max.x + pad && p.y <= b.max.y + pad && p.z <= b.max.z + pad;
            };
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                const tr::MapEntity& e = map.map.entities[k];
                tr::Bounds geo, pieces;
                if (!e.hasBounds || !scene.entityModelBounds(k, geo)) continue;
                const bool hasPieces = scene.entityPieceBounds(k, pieces);
                const std::vector<SceneView::AttachedLight> lights = scene.entityAttachedLights(k);
                Stat& st = lights.empty() ? unlit : lit;
                ++st.n;
                const float pastGeo = beyond(e.bounds, geo), pastPieces = hasPieces ? beyond(e.bounds, pieces) : 0.0f;
                if (pastGeo > 0.5f) ++st.pastGeo;
                if (pastPieces > 0.5f) ++st.pastPieces;
                // Lights into the entity's own space (inverse of placementMatrix: rotation transposed, divided by the scale).
                const Mat4 r = rotationMatrix(e.orientation);
                const float sc = e.scale != 0 ? e.scale : 1.0f;
                bool allPos = true, allRange = true;
                std::string lightText;
                for (const SceneView::AttachedLight& a : lights) {
                    const tr::Vec3 d = subtract(a.light.position, e.location);
                    const tr::Vec3 local{(r.row0.x * d.x + r.row1.x * d.y + r.row2.x * d.z) / sc, (r.row0.y * d.x + r.row1.y * d.y + r.row2.y * d.z) / sc,
                                         (r.row0.z * d.x + r.row1.z * d.y + r.row2.z * d.z) / sc};
                    if (!inside(e.bounds, local, 0.05f)) allPos = false;
                    const float rr = a.light.range / sc;
                    if (!inside(e.bounds, tr::Vec3{local.x - rr, local.y - rr, local.z - rr}, 0.05f) ||
                        !inside(e.bounds, tr::Vec3{local.x + rr, local.y + rr, local.z + rr}, 0.05f)) allRange = false;
                    char t[96];
                    std::snprintf(t, sizeof t, " [%.1f %.1f %.1f r%.1f]", local.x, local.y, local.z, rr);
                    lightText += t;
                }
                if (lights.empty() && hasPieces) {          // unlit: does the model carry particle systems, and is the box larger?
                    const auto mounts = scene.entityParticleMounts(k);
                    const bool big = pastPieces > 0.5f;
                    ++unlitByPsys[mounts.empty() ? 0 : 1][big ? 1 : 0];
                    if (big && !mounts.empty()) {             // pieces + every system's BBOX at its contact point (model space)
                        tr::Bounds u = pieces;
                        bool all = true;
                        for (const auto& [file, local] : mounts) {
                            std::optional<tr::Bounds> pb = pfxBounds(file);
                            if (!pb) { all = false; continue; }
                            if (pb->min.x > pb->max.x) {        // empty BBOX (min +FLT_MAX, max -FLT_MAX): a 1 m cube in world units
                                const float h = 1.0f / (e.scale != 0 ? e.scale : 1.0f);
                                pb = tr::Bounds{tr::Vec3{-h, -h, -h}, tr::Vec3{h, h, h}};
                                const tr::Vec3 c{local.row0.w, local.row1.w, local.row2.w};
                                for (int ax = 0; ax < 8; ++ax) {
                                    const tr::Vec3 v{c.x + ((ax & 1) ? h : -h), c.y + ((ax & 2) ? h : -h), c.z + ((ax & 4) ? h : -h)};
                                    u.min = tr::Vec3{std::min(u.min.x, v.x), std::min(u.min.y, v.y), std::min(u.min.z, v.z)};
                                    u.max = tr::Vec3{std::max(u.max.x, v.x), std::max(u.max.y, v.y), std::max(u.max.z, v.z)};
                                }
                                continue;
                            }
                            for (int c = 0; c < 8; ++c) {
                                const tr::Vec3 v = transformPoint(local, tr::Vec3{(c & 1) ? pb->max.x : pb->min.x, (c & 2) ? pb->max.y : pb->min.y,
                                                                                  (c & 4) ? pb->max.z : pb->min.z});
                                u.min = tr::Vec3{std::min(u.min.x, v.x), std::min(u.min.y, v.y), std::min(u.min.z, v.z)};
                                u.max = tr::Vec3{std::max(u.max.x, v.x), std::max(u.max.y, v.y), std::max(u.max.z, v.z)};
                            }
                        }
                        ++psysTotal;
                        const float off = std::max({std::fabs(u.min.x - e.bounds.min.x), std::fabs(u.min.y - e.bounds.min.y), std::fabs(u.min.z - e.bounds.min.z),
                                                    std::fabs(u.max.x - e.bounds.max.x), std::fabs(u.max.y - e.bounds.max.y), std::fabs(u.max.z - e.bounds.max.z)});
                        if (all && off < 0.2f) ++psysFits;
                        else if (shownPsysMiss.insert(mesh0(e)).second)
                            std::printf("psys miss: %s off %.2f%s  map (%.1f %.1f %.1f)-(%.1f %.1f %.1f) union (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n",
                                        mesh0(e).c_str(), off, all ? "" : " (a .pfx without BBOX)", e.bounds.min.x, e.bounds.min.y, e.bounds.min.z,
                                        e.bounds.max.x, e.bounds.max.y, e.bounds.max.z, u.min.x, u.min.y, u.min.z, u.max.x, u.max.y, u.max.z);
                    }
                    if (big && mounts.empty()) {
                        auto& [count, most] = unlitNoPsys[mesh0(e)];
                        ++count;
                        most = std::max(most, pastPieces);
                    }
                    if (big && shownUnlit.insert(mesh0(e)).second && shownUnlit.size() <= 60) {
                        std::string mountText;
                        for (const auto& [file, local] : mounts) {
                            char t[160];
                            std::snprintf(t, sizeof t, " [%s at %.1f %.1f %.1f]", file.c_str(), local.row0.w, local.row1.w, local.row2.w);
                            mountText += t;
                        }
                        std::printf("unlit: %s (entity %zu, scale %.2f) past pieces %.1f m\n   map    (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n"
                                    "   pieces (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n   solid  (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n   psys%s\n",
                                    mesh0(e).c_str(), k, e.scale, pastPieces, e.bounds.min.x, e.bounds.min.y, e.bounds.min.z, e.bounds.max.x,
                                    e.bounds.max.y, e.bounds.max.z, pieces.min.x, pieces.min.y, pieces.min.z, pieces.max.x, pieces.max.y,
                                    pieces.max.z, geo.min.x, geo.min.y, geo.min.z, geo.max.x, geo.max.y, geo.max.z,
                                    mountText.empty() ? " none" : mountText.c_str());
                    }
                }
                if (!lights.empty() && allPos) ++st.holdsLights;
                if (!lights.empty() && allRange) ++st.holdsRanges;
                const std::string mesh = data.classMeshName(e.classId);
                if (!lights.empty() && shown.insert(mesh).second && shown.size() <= 25)
                    std::printf("bounds: %s\n   map    (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n   solid  (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n"
                                "   pieces (%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n   lights%s\n",
                                mesh.c_str(), e.bounds.min.x, e.bounds.min.y, e.bounds.min.z, e.bounds.max.x, e.bounds.max.y, e.bounds.max.z,
                                geo.min.x, geo.min.y, geo.min.z, geo.max.x, geo.max.y, geo.max.z, pieces.min.x, pieces.min.y, pieces.min.z,
                                pieces.max.x, pieces.max.y, pieces.max.z, lightText.c_str());
            }
            for (const auto& [mesh, cm] : unlitNoPsys) std::printf("unlit no psys: %4zu  %6.1f m  %s\n", cm.first, cm.second, mesh.c_str());
            std::printf("bounds psys: %zu of %zu larger boxes = pieces + the systems' BBOX within 0.2 m\n", psysFits, psysTotal);
            std::printf("bounds unlit: no particle systems %zu fit / %zu larger; with particle systems %zu fit / %zu larger\n",
                        unlitByPsys[0][0], unlitByPsys[0][1], unlitByPsys[1][0], unlitByPsys[1][1]);
            for (const auto& [name, st] : {std::pair<const char*, Stat>{"with lights", lit}, {"without lights", unlit}})
                std::printf("bounds summary %s: %zu entities; map box > 0.5 m past solid geometry %zu, past the pieces' BBOX %zu; holds the light "
                            "positions %zu, holds the range spheres %zu\n", name, st.n, st.pastGeo, st.pastPieces, st.holdsLights, st.holdsRanges);
        }
        ViewCamera& cam = scene.camera();
        cam.position = tr::Vec3{float(std::atof(argv[7])), float(std::atof(argv[8])), float(std::atof(argv[9]))};
        const tr::Vec3 to = subtract(tr::Vec3{float(std::atof(argv[10])), float(std::atof(argv[11])), float(std::atof(argv[12]))}, cam.position);
        cam.yaw = std::atan2(to.x, to.z);
        cam.pitch = std::atan2(to.y, std::sqrt(to.x * to.x + to.z * to.z));
        if (const char* fov = envValue("RASA_FOV")) cam.fovY = float(std::atof(fov)) * 3.14159265f / 180.0f;   // vertical, degrees
        if (argc > 13) scene.showPlaceholders = false;
        // With RASA_FADEDUMP: the scene's own fade (SceneView::entityDistanceAlpha, from the model's pieces once loaded) for every entity
        // not fully opaque at the camera.
        if (envValue("RASA_FADEDUMP"))
            for (size_t k = 0; k < map.map.entities.size(); ++k)
                if (const float a = scene.entityFadeAlpha(k); a < 0.999f) std::printf("scenefade %zu alpha %.3f\n", k, a);
        if (!scene.skies().empty()) {
            const SceneLighting active = scene.lighting();
            std::printf("sky at the camera: %s%s; hemi top %.2f %.2f %.2f, sun %.2f %.2f %.2f\n", scene.skies()[std::min(scene.activeSkyIndex(), scene.skies().size() - 1)].name.c_str(),
                        scene.skyFromRegion() ? " (by region)" : "", active.hemiTop.x, active.hemiTop.y, active.hemiTop.z, active.sunFront.x, active.sunFront.y, active.sunFront.z);
        }
        // RASA_LISTLIGHTS=1: the placed lights chosen for the frame (position, range, colour x intensity, kind from localSpot.w).
        if (envValue("RASA_LISTLIGHTS")) {
            const SceneLighting active = scene.lighting();
            for (int i = 0; i < active.localCount; ++i)
                std::printf("light %d at %.1f %.1f %.1f range %.1f colour %.3f %.3f %.3f fade from %.1f kind %s globe %.0f spot %.3f %.3f %.3f %.4f inner %.4f\n", i, active.localPosition[i].x,
                            active.localPosition[i].y, active.localPosition[i].z, active.localPosition[i].w, active.localColour[i].x, active.localColour[i].y,
                            active.localColour[i].z, active.localColour[i].w, active.localSpot[i].w == -2.0f ? "point" : active.localSpot[i].w == -3.0f ? "plane" : "spot",
                            active.localSpotInner[i].y, active.localSpot[i].x, active.localSpot[i].y, active.localSpot[i].z, active.localSpot[i].w, active.localSpotInner[i].x);
            for (int i = 0; i < active.localCount; ++i) {          // the light's frame (localRotation): its x / y / z axes in world space
                const Vec4f& q = active.localRotation[i];
                const Mat4 r = rotationMatrix(tr::Quat{q.x, q.y, q.z, q.w});
                std::printf("light %d frame x %.4f %.4f %.4f y %.4f %.4f %.4f z %.4f %.4f %.4f\n", i, r.row0.x, r.row1.x, r.row2.x, r.row0.y, r.row1.y,
                            r.row2.y, r.row0.z, r.row1.z, r.row2.z);
            }
            for (int i = 0; i < active.localCount; ++i) {
                const Vec4f& b = active.localShadowBase[i];
                if (b.x > 0.5f)
                    std::printf("light %d shadow: %.0f view(s) from %.0f (shadow light %.0f)%s%s\n", i, b.y, b.x - 1.0f, b.z,
                                active.localSpot[i].w == -2.0f ? ", point (cube)" : active.localSpot[i].w == -3.0f ? ", plane (orthographic)" : "",
                                b.w > 0.5f ? ", not static: characters cast" : "");
                if (active.localSpot[i].w > -1.5f && active.localSpotInner[i].w > 0.5f) std::printf("light %d cookie %.0f\n", i, active.localSpotInner[i].w);
            }
            std::printf("characters in placed-light shadow maps: %d\n", scene.lastActorShadowCasters);
            std::printf("shadow maps drawn in the last frame: %d\n", scene.lastShadowMapsDrawn);
            std::printf("shadow limits: ShadowMaxSimultaneous %.2f, ShadowDistance %.2f\n", scene.shadowMaxSimultaneous, scene.shadowDistance);
            for (const SceneView::ShadowCandidateInfo& c : scene.lastShadowCandidates)
                std::printf("shadow candidate %.2f at %.1f %.1f %.1f range %.1f%s\n", c.value, c.position.x, c.position.y, c.position.z, c.range,
                            c.kept ? "" : "  (dropped)");
            std::printf("globe errors: %s\n", scene.globeErrors().c_str());
        }
        std::printf("environment cube at the camera: %s\n", scene.activeEnvironmentMap().c_str());
        for (const auto& e : scene.environmentMapErrors()) std::printf("environment cube %s failed: %s\n", e.first.c_str(), e.second.c_str());
        // Particle systems: see RASA_PARTICLELOAD below; then run on screen for RASA_PARTICLES seconds (default 0.5);
        // RASA_NOPARTICLES=1 leaves them out.
        if (envValue("RASA_NOPARTICLES")) scene.showParticles = false;
        if (envValue("RASA_NOBEAMS")) scene.showBeams = false;            // no accessory beams
        if (envValue("RASA_NOSTATEFX")) scene.showStateEffects = false;   // no use-state particles / lights of server objects
        if (envValue("RASA_NOTERRAIN")) scene.showTerrain = false;
        if (envValue("RASA_WALKABLEMASK")) scene.showWalkableMask = true;    // the terrain's walkable mask tinted magenta
        scene.terrainBuildsPerFrame = SIZE_MAX;      // a single frame: every chunk at its distance's detail
        if (envValue("RASA_TWOSIDED")) renderer.cullBackFaces = false;
        if (envValue("RASA_NOENTITIES")) scene.showEntities = false;
        const float particleSeconds = envValue("RASA_PARTICLES") ? float(std::atof(envValue("RASA_PARTICLES"))) : 0.5f;
        // Terrain clutter: every cell around the camera at once, models loaded before the frame (RASA_NOCLUTTER=1: none).
        if (envValue("RASA_NOCLUTTER")) scene.showClutter = false;
        if (envValue("RASA_NOGAMEDISTANCES")) scene.gameDistances = false;   // draw every entity within the editor's draw distance
        if (envValue("RASA_NOMODELBOUNDS")) scene.modelBounds = false;       // .map 2.44 entities keep the 1 m stand-in box (the old culling)
        // RASA_NOSERVER=1: hide the server layer (markers, creatures) while RASA_DB still supplies the regions (sky, environment map).
        if (envValue("RASA_NOSERVER")) { scene.showServer = false; scene.showMissionAreas = false; }
        // RASA_PVSTEST=<rows>: the PVS builder (PvsBuilder.h) against the shipped .vis - every leaf scouted for camera points (a leaf the
        // game found none for has no row data), then <rows> computed rows (spread over the leaves with shipped data, or the leaves in
        // RASA_PVSLEAVES=a,b,...) compared bit for bit with the shipped ones.
        // RASA_INGAMEPVS=x,z,r: rebuilds the .vis rows of the leaves within r metres of (x, z) (heights 100..160) as the PVS panel's
        // "Rebuild" with "Merge into the existing rows" (built row OR the stored one; leaves without a camera point keep their row) and
        // writes the map folder's .vis IN THE GAME FOLDER (first change keeps .rasaedit-original) - an in-game check of a rebuilt .vis.
        if (const char* pvsSpec = envValue("RASA_INGAMEPVS")) {
            namespace fs = std::filesystem;
            float x = 0, z = 0, r = 10;
            std::sscanf(pvsSpec, "%f,%f,%f", &x, &z, &r);
            PvsBuilder builder(device, scene, map, map.vis);
            tr::Bounds box;
            box.min = tr::Vec3{x - r, 100.0f, z - r};
            box.max = tr::Vec3{x + r, 160.0f, z + r};
            tr::VisFile vis = map.vis;
            size_t rebuilt = 0, added = 0, noCamera = 0;
            const std::vector<uint32_t> leaves = builder.leavesOverlapping(box);
            for (uint32_t leaf : leaves) {
                std::vector<uint32_t> row = builder.computeRow(leaf);
                if (row.empty()) {
                    ++noCamera;
                    continue;
                }
                const bool had = leaf < vis.rows.size() && tr::pvsHasData(vis.rows[leaf]);
                for (size_t w = 0; w < row.size(); ++w) {
                    const uint32_t old = had && w < vis.rows[leaf].words.size() ? vis.rows[leaf].words[w] : 0;
                    for (uint32_t bits = row[w] & ~old; bits; bits &= bits - 1) ++added;
                    row[w] |= old;
                }
                tr::setPvsRow(vis, leaf, row, uint64_t(std::time(nullptr)));
                ++rebuilt;
            }
            const tr::Bytes out = tr::writeVis(vis);
            const tr::VisFile back = tr::readVis(out);
            size_t same = 0;
            for (uint32_t leaf : leaves)
                same += leaf < back.rows.size() && back.rows[leaf].words == vis.rows[leaf].words;
            const fs::path path = fs::u8path(map.folder) / (map.name + ".vis");
            fs::path backup = path;
            backup += ".rasaedit-original";
            std::error_code ec;
            if (!fs::exists(backup, ec)) fs::copy_file(path, backup, ec);
            fs::path temp = path;
            temp += ".tmp";
            std::ofstream(temp, std::ios::binary).write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
            fs::rename(temp, path);
            std::printf("in-game pvs: %zu leaves in the box, %zu rows rebuilt and merged (%zu bits added), %zu without a camera point kept; "
                        "%zu of %zu rows read back equal; wrote %s\n", leaves.size(), rebuilt, added, noCamera, same, leaves.size(), path.string().c_str());
            return 0;
        }
        if (const char* pvsTest = envValue("RASA_PVSTEST")) {
            PvsBuilder builder(device, scene, map, map.vis);
            if (const char* th = envValue("RASA_PVSTHRESHOLD")) builder.pixelThreshold = uint32_t(std::atoi(th));
            const uint32_t leaves = builder.leafCount();
            if (!envValue("RASA_PVSNOSCOUT")) {
                size_t both = 0, noneBoth = 0, shippedOnly = 0, builtOnly = 0, cameraSum = 0;
                const auto t0 = std::chrono::steady_clock::now();
                for (uint32_t leaf = 0; leaf < leaves; ++leaf) {
                    const size_t n = builder.cameras(leaf).size();
                    cameraSum += n;
                    const bool shipped = leaf < map.vis.rows.size() && tr::pvsHasData(map.vis.rows[leaf]);
                    if (shipped && n) ++both;
                    else if (!shipped && !n) ++noneBoth;
                    else if (shipped) ++shippedOnly;
                    else ++builtOnly;
                }
                const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                std::printf("PVS scout: %u leaves in %.1f s, %zu camera points; cameras and shipped data %zu, neither %zu, shipped data but no camera %zu, "
                            "cameras but no shipped data %zu\n", leaves, s, cameraSum, both, noneBoth, shippedOnly, builtOnly);
            }
            std::vector<uint32_t> sample;
            if (const char* list = envValue("RASA_PVSLEAVES")) {
                for (const char* q = list; *q;) {
                    sample.push_back(uint32_t(std::strtoul(q, nullptr, 10)));
                    while (*q && *q != ',') ++q;
                    if (*q == ',') ++q;
                }
            } else {
                std::vector<uint32_t> withData;
                for (uint32_t leaf = 0; leaf < leaves && leaf < map.vis.rows.size(); ++leaf)
                    if (tr::pvsHasData(map.vis.rows[leaf])) withData.push_back(leaf);
                const size_t want = std::min<size_t>(size_t(std::atoi(pvsTest)), withData.size());
                for (size_t k = 0; k < want; ++k) sample.push_back(withData[k * withData.size() / std::max<size_t>(want, 1)]);
            }
            size_t totalShipped = 0, totalBuilt = 0, totalBoth = 0;
            for (uint32_t leaf : sample) {
                const std::vector<uint32_t> row = builder.computeRow(leaf);
                size_t shipped = 0, built = 0, common = 0;
                const bool hasShipped = leaf < map.vis.rows.size() && tr::pvsHasData(map.vis.rows[leaf]);
                for (uint32_t other = 0; other < leaves; ++other) {
                    const bool s = hasShipped && tr::pvsLeafVisible(map.vis.rows[leaf], other);
                    const bool b = !row.empty() && ((row[other >> 5] >> (other & 0x1F)) & 0x1) != 0;
                    shipped += s; built += b; common += s && b;
                }
                totalShipped += shipped; totalBuilt += built; totalBoth += common;
                const int32_t node = builder.leafNode(leaf);
                const tr::Bounds& box = map.vis.nodes[size_t(node)].bounds;
                std::printf("PVS leaf %u (%.0f %.0f %.0f .. %.0f %.0f %.0f): %u views, scout %.2f s, views %.2f s; shipped %zu, built %zu, both %zu, "
                            "shipped only %zu, built only %zu\n", leaf, box.min.x, box.min.y, box.min.z, box.max.x, box.max.y, box.max.z, builder.lastViews,
                            builder.lastScoutSeconds, builder.lastViewSeconds, shipped, built, common, shipped - common, built - common);
            }
            if (!sample.empty())
                std::printf("PVS rows: %zu leaves; shipped bits %zu, built %zu, both %zu - recall %.3f, precision %.3f\n", sample.size(), totalShipped, totalBuilt,
                            totalBoth, totalShipped ? double(totalBoth) / double(totalShipped) : 0.0, totalBuilt ? double(totalBoth) / double(totalBuilt) : 0.0);
            return 0;
        }
        if (const char* flora = envValue("RASA_FLORA")) scene.clutterDensity = float(std::atof(flora));   // density factor
        else {
            scene.clutterCellsPerFrame = 1000;
            scene.updateClutterCells();
            scene.loadPending(1e9);
            std::printf("terrain clutter: %zu instances around the camera\n", scene.clutterInstances());
            // RASA_LISTCLUTTER=<metres>: every clutter instance within that distance (horizontally) of the camera.
            if (const char* within = envValue("RASA_LISTCLUTTER")) {
                const float r = float(std::atof(within));
                const tr::Terrain& t = map.terrain;
                const uint32_t cellsX = tr::tribbleCellsX(t), cellsZ = tr::tribbleCellsZ(t);
                for (uint32_t cell = 0; cell < cellsX * cellsZ; ++cell) {
                    const float cx0 = t.header.bounds.min.x + float(cell % cellsX) * 32.0f * t.header.spacing;
                    const float cz0 = t.header.bounds.min.z + float(cell / cellsX) * 32.0f * t.header.spacing;
                    const tr::Vec3& c = scene.camera().position;
                    if (c.x < cx0 - r - 1 || c.x > cx0 + 33 + r || c.z < cz0 - r - 1 || c.z > cz0 + 33 + r) continue;
                    for (const tr::TribbleInstance& in : tr::placeTribbleCell(t, map.textureLayers, map.tribbleSets, cell)) {
                        const float dx = in.position.x - c.x, dz = in.position.z - c.z;
                        if (dx * dx + dz * dz > r * r) continue;
                        std::printf("clutter cell %u %s: %.2f %.2f %.2f scale %.2f set %s layer %u entry %u rank %u of %u\n", cell, map.tribbleSets[in.set].tribbleVec[in.model].geoName.c_str(),
                                    in.position.x, in.position.y, in.position.z, in.scale, map.tribbleSets[in.set].name.c_str(), in.layer, in.model, in.rank, in.containerSize);
                    }
                }
            }
        }
        // RASA_SKYFADEFROM=x,y,z with RASA_SKYFADEAT=<s>: the camera starts at the point (outside a region), the sky is settled there,
        // then the camera goes to the frame's position and the sky clock runs for <s> seconds: the render shows the cross-fade at that time.
        if (const char* from = envValue("RASA_SKYFADEFROM")) {
            float fx = 0, fy = 0, fz = 0;
            std::sscanf(from, "%f,%f,%f", &fx, &fy, &fz);
            const tr::Vec3 target = scene.camera().position;
            scene.camera().position = tr::Vec3{fx, fy, fz};
            for (int k = 0; k < 30; ++k) scene.advanceLights(0.1f);
            scene.camera().position = target;
            const float seconds = envValue("RASA_SKYFADEAT") ? float(std::atof(envValue("RASA_SKYFADEAT"))) : 0.0f;
            // RASA_SKYFADEIN=x,y,z: the point the region test uses while the clock runs (the render camera is restored after).
            tr::Vec3 inside = target;
            if (const char* in = envValue("RASA_SKYFADEIN")) std::sscanf(in, "%f,%f,%f", &inside.x, &inside.y, &inside.z);
            scene.camera().position = inside;
            for (int k = 0; k < int(seconds * 10.0f + 0.5f); ++k) scene.advanceLights(0.1f);
            scene.camera().position = target;
            std::printf("sky fade at +%.1f s:", seconds);
            for (const SceneView::SkyWeight& w : scene.skyWeights())
                std::printf(" %s x%.2f", scene.skies()[w.index].name.c_str(), w.weight);
            std::printf("\n");
        }
        // Map entities' systems run as in the game (SceneView::advanceParticles): made when the models have loaded, first a loading screen of
        // RASA_PARTICLELOAD seconds (default 10, about the measured map load) with nothing drawn - they step every 5 s -, then RASA_PARTICLES
        // seconds on screen (1/30 s steps for the bodies the frame queued here draws).
        const float loadSeconds = envValue("RASA_PARTICLELOAD") ? float(std::atof(envValue("RASA_PARTICLELOAD"))) : 10.0f;
        scene.advanceParticles(0.0f);
        for (float t = 0; t < loadSeconds; t += 1.0f / 30.0f) scene.advanceParticles(1.0f / 30.0f);
        scene.queueDraws(Selection{});
        for (float t = 0; t < particleSeconds; t += 1.0f / 30.0f) scene.advanceParticles(1.0f / 30.0f);
        std::printf("particle systems running: %zu, %zu particles\n", scene.liveParticleSystems(), scene.liveParticles());
        if (envValue("RASA_LISTBEAMS"))
            for (const std::string& line : scene.stateBeamList()) std::printf("  beam %s\n", line.c_str());
        if (envValue("RASA_LISTLIVEPFX"))
            for (const std::string& line : scene.liveParticleList()) std::printf("  live %s\n", line.c_str());
        // RASA_PLAYERSTEP=<seconds>: runs the world clock that long (1/30 s steps: lights, package timers and animation markers,
        // particles) and lists every object's state package with the markers fired after its start.
        if (const char* step = envValue("RASA_PLAYERSTEP")) {
            const int steps = int(std::atof(step) * 30.0f);
            for (int k = 0; k < steps; ++k) {
                scene.advanceLights(1.0f / 30.0f);
                scene.advanceParticles(1.0f / 30.0f);
            }
            const std::vector<std::string> lines = scene.debugPackagePlayers();
            std::printf("state packages after %s s: %zu objects, %zu particle systems running\n", step, lines.size(), scene.liveParticleSystems());
            for (const std::string& line : lines) std::printf("  %s\n", line.c_str());
        }
        if (const char* pool = envValue("RASA_POOLFIGURES")) {   // <spawn pool index in the map's content>: its figures
            const std::vector<std::string> lines = scene.debugServerFigures(Selection{SelectionKind::SpawnPool, size_t(std::atoi(pool))});
            std::printf("spawn pool %s: %zu figures\n", pool, lines.size());
            for (const std::string& line : lines) std::printf("%s\n", line.c_str());
        }
        if (const char* pose = envValue("RASA_POSEDUMP")) {     // x,z: the idle pose of the nearest posed server placement
            float x = 0, z = 0;
            std::sscanf(pose, "%f,%f", &x, &z);
            for (const std::string& line : scene.debugServerPose(x, z)) std::printf("%s\n", line.c_str());
        }
        if (envValue("RASA_LISTSERVEREFFECTS"))       // server objects whose models bring their own lights / particle systems
            for (const std::string& line : scene.debugServerBodyEffects()) std::printf("%s\n", line.c_str());
        if (envValue("RASA_ACCESSORIES"))            // RASA_ACCESSORIES=1: the accessories drawn on server placements (teleporter columns)
            for (const std::string& line : scene.debugServerAccessories()) std::printf("%s\n", line.c_str());
        for (const auto& e : scene.textureErrors()) std::printf("texture error: %s: %s\n", e.first.c_str(), e.second.c_str());
        // RASA_SELECT=<map entity index>: draw that entity highlighted, as the editor shows a selection.
        Selection highlighted{};
        if (const char* group = envValue("RASA_HIDEGROUP")) scene.hiddenGroup = group;   // skip model pieces of one GPCE group
        if (const char* only = envValue("RASA_ONLY")) scene.onlyEntity = std::atoi(only);   // draw one map entity alone
        if (const char* range = envValue("RASA_ENTITYRANGE")) std::sscanf(range, "%d,%d", &scene.entityFirst, &scene.entityLast);   // bisecting
        if (const char* sel = envValue("RASA_SELECT")) highlighted = Selection{SelectionKind::MapEntity, size_t(std::atoi(sel))};
        // RASA_SURFACE=1: where Add would put a new object - the view centre's ray on the ground alone and on the nearest surface.
        if (envValue("RASA_SURFACE")) {
            tr::Vec3 origin, direction, ground, surface;
            scene.viewRay(0, 0, origin, direction);
            const bool g = scene.groundPoint(origin, direction, origin.y - 10.0f, ground);
            const bool s = scene.surfacePoint(origin, direction, origin.y - 10.0f, surface);
            std::printf("view centre: ground %s (%.2f %.2f %.2f), surface %s (%.2f %.2f %.2f)\n", g ? "hit" : "none", ground.x, ground.y, ground.z,
                        s ? "hit" : "none", surface.x, surface.y, surface.z);
        }
        // RASA_INGAMEPREP=x,z: writes the editor's unverified outputs INTO THE GAME FOLDER for an in-game check near (x, z), each file
        // through the editor's own code and keeping <file>.rasaedit-original on its first change: lights.xml - a copy of a point light
        // made red (range 10, intensity 4) with an added IntensityModifier blinking it once a second; audioemitters.xml - a new emitter
        // playing an alarm audio set; the .map - a copy of an obelisk entity (new id) 6 m east; the text patch (writeTestTextPatch, game.zip
        // untouched) - the English region name "Luna Cavern" changed to "Luna Cavern RASAEDIT TEST" (uielementlanguage as source).
        if (const char* prep = envValue("RASA_INGAMEPREP")) {
            namespace fs = std::filesystem;
            float px = 0, pz = 0;
            std::sscanf(prep, "%f,%f", &px, &pz);
            auto ground = [&](float x, float z) { return scene.surfaceHeightBelow(x, z, 200.0f, 125.0f); };
            auto writeBackedUp = [](const fs::path& path, const tr::Bytes& bytes) {
                fs::path backup = path;
                backup += ".rasaedit-original";
                std::error_code ec;
                if (!fs::exists(backup, ec)) fs::copy_file(path, backup, ec);
                if (ec) throw std::runtime_error("cannot back up " + path.string() + ": " + ec.message());
                fs::path temp = path;
                temp += ".tmp";
                std::ofstream(temp, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
                fs::rename(temp, path);
            };
            const fs::path folder = fs::u8path(map.folder);
            try {
                // Lights: copy the first point light that has no modifiers, red, at the spot, blinking.
                tr::LightsDocument lights(map.lightsXml);
                uint64_t largestId = 0;
                for (size_t l = 0; l < lights.count(); ++l) largestId = std::max<uint64_t>(largestId, std::strtoull(lights.property(l, "ID").c_str(), nullptr, 10));
                size_t source = SIZE_MAX;
                for (size_t l = 0; l < lights.count() && source == SIZE_MAX; ++l)
                    if (lights.property(l, "LightType") == "Point" && lights.modTracks(l).empty() && lights.property(l, "ID") != "0") source = l;
                if (source == SIZE_MAX) throw std::runtime_error("no point light without modifiers to copy");
                const size_t light = lights.duplicate(source, largestId + 1, "RasaEdit test light");
                const float lightPos[3] = {px - 2.0f, ground(px - 2.0f, pz + 1.0f) + 2.5f, pz + 1.0f};
                lights.setProperty(light, "Position", tr::LightsDocument::formatVector(lightPos, 3));
                const std::string colour = lights.property(light, "Color");
                const size_t parts = size_t(std::count(colour.begin(), colour.end(), ',')) + 1;
                const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                lights.setProperty(light, "Color", tr::LightsDocument::formatVector(red, parts));
                lights.setProperty(light, "Range", tr::LightsDocument::formatNumber(10.0f));
                lights.setProperty(light, "Intensity", tr::LightsDocument::formatNumber(4.0f));
                lights.setProperty(light, "Enabled", "true");
                tr::LightModTrack blink;
                blink.className = "IntensityModifier";
                blink.properties = {{"Enabled", "true", "bool"}, {"Intensity1", tr::LightsDocument::formatNumber(0.0f), "float"},
                                    {"Intensity2", tr::LightsDocument::formatNumber(4.0f), "float"}};
                blink.keys = {{"0", "0"}, {"0.5", "1"}, {"1", "0"}};
                const bool tracked = lights.addModTrack(light, blink);
                const tr::Bytes lightsOut = lights.bytes();
                const auto readBack = tr::readLights(lightsOut);
                writeBackedUp(folder / "lights.xml", lightsOut);
                std::printf("in-game prep: lights.xml - light %zu (copy of %zu, ID %llu) red at %.2f %.2f %.2f, blink track %s; %zu lights read back\n",
                            light, source, (unsigned long long)(largestId + 1), lightPos[0], lightPos[1], lightPos[2], tracked ? "added" : "NOT added",
                            readBack.size());

                // Sound emitter: an alarm audio set (the first whose name says alarm), 8 / 25 m.
                int64_t alarm = -1;
                std::string alarmName;
                if (const tr::py::Object* sets = data.global("generated.client.audiosetdata", "audioSet"))
                    for (const auto& e : sets->entries) {
                        const std::string name = tr::py::asString(tr::py::item(e.second.get(), 0));
                        std::string lowered = name;
                        for (char& c : lowered) c = char(std::tolower(static_cast<unsigned char>(c)));
                        if (lowered.find("alarm") != std::string::npos) {
                            alarm = tr::py::asInt(e.first.get());
                            alarmName = name;
                            break;
                        }
                    }
                if (alarm < 0) throw std::runtime_error("no alarm audio set");
                tr::LightsDocument emitters = tr::audioEmittersDocument(map.audioEmittersXml);
                uint64_t largestUid = 0;
                for (size_t k = 0; k < emitters.count(); ++k) largestUid = std::max<uint64_t>(largestUid, std::strtoull(emitters.property(k, "UID").c_str(), nullptr, 10));
                const float soundPos[3] = {px, ground(px, pz) + 1.0f, pz};
                const size_t emitter = emitters.addElement("AudioEmitterProperties", {{"Name", "RasaEdit test alarm", "string"},
                                                           {"UID", std::to_string(largestUid + 1), "string"},
                                                           {"AudioSetID", std::to_string(alarm), "uint"},
                                                           {"Position", tr::LightsDocument::formatVector(soundPos, 3), "string"},
                                                           {"MinDistance", tr::LightsDocument::formatNumber(8.0f), "float"},
                                                           {"MaxDistance", tr::LightsDocument::formatNumber(25.0f), "float"},
                                                           {"Volume", tr::LightsDocument::formatNumber(1.0f), "float"},
                                                           {"FadeInTime", tr::LightsDocument::formatNumber(0.0f), "float"},
                                                           {"FadeOutTime", tr::LightsDocument::formatNumber(0.0f), "float"},
                                                           {"MinDelay", tr::LightsDocument::formatNumber(0.0f), "float"},
                                                           {"MaxDelay", tr::LightsDocument::formatNumber(0.0f), "float"}});
                if (emitter == size_t(-1)) throw std::runtime_error("audioemitters.xml has no section");
                const tr::Bytes emittersOut = emitters.bytes();
                const size_t emittersBack = tr::readAudioEmitters(emittersOut).size();
                writeBackedUp(folder / "audioemitters.xml", emittersOut);
                std::printf("in-game prep: audioemitters.xml - emitter %zu UID %llu audio set %lld \"%s\" at %.2f %.2f %.2f; %zu emitters read back\n", emitter,
                            (unsigned long long)(largestUid + 1), (long long)alarm, alarmName.c_str(), soundPos[0], soundPos[1], soundPos[2], emittersBack);

                // Map entity: a copy of an obelisk 6 m east of the spot.
                tr::MapFile edited = map.map;
                uint64_t largestEntity = 0;
                const tr::MapEntity* obelisk = nullptr;
                for (const tr::MapEntity& e : edited.entities) {
                    largestEntity = std::max(largestEntity, e.entityId);
                    if (!obelisk && data.classMeshName(e.classId) == "arch_forean_eloh_obelisk_v03.geo") obelisk = &e;
                }
                if (!obelisk) throw std::runtime_error("no obelisk on this map");
                tr::MapEntity copy = *obelisk;
                copy.entityId = largestEntity + 1;
                copy.location = tr::Vec3{px + 6.0f, ground(px + 6.0f, pz), pz};
                edited.entities.push_back(copy);
                const tr::Bytes mapOut = tr::writeMap(edited);
                const size_t entitiesBack = tr::readMap(mapOut).entities.size();
                writeBackedUp(folder / (map.name + ".map"), mapOut);
                std::printf("in-game prep: %s.map - obelisk copy, entity id %llu at %.2f %.2f %.2f; %zu entities read back (was %zu)\n", map.name.c_str(),
                            (unsigned long long)copy.entityId, copy.location.x, copy.location.y, copy.location.z, entitiesBack, map.map.entities.size());

                // Text: the region name, through the Text workspace's save (source module, compiled copies removed).
                const std::string module = "generated.client.language.english.uielementlanguage";
                const std::string entry = data.moduleEntryName(module);
                tr::py::Ref editedModule = tr::py::deepCopy(std::shared_ptr<tr::py::Object>(&const_cast<tr::py::Object&>(data.module(module)), [](tr::py::Object*) {}));
                tr::py::Object* lookup = const_cast<tr::py::Object*>(tr::py::dictGet(editedModule.get(), "lookup"));
                size_t changed = 0;
                for (auto& e : lookup->entries) {
                    tr::py::Object* value = e.second.get();
                    if (value && tr::py::asString(tr::py::item(value, 0)) == "Luna Cavern") {
                        e.second = tr::py::makeList({tr::py::makeText("Luna Cavern RASAEDIT TEST")});
                        ++changed;
                    }
                }
                if (!changed) throw std::runtime_error("no \"Luna Cavern\" text in " + module);
                std::string registered;
                const std::string patch = writeTestTextPatch(data, argv[1], {{module, editedModule}}, "prep", registered);
                tr::GameData check(std::vector<std::string>{patch, data.path()});
                const tr::py::Object* checkLookup = check.global(module, "lookup");
                size_t found = 0;
                for (const auto& e : checkLookup->entries) found += tr::py::asString(tr::py::item(e.second.get(), 0)) == "Luna Cavern RASAEDIT TEST";
                std::printf("in-game prep: %s - %zu \"Luna Cavern\" text(s) changed (module %s, from %s), %zu read back%s%s\n", patch.c_str(),
                            changed, module.c_str(), entry.c_str(), found, registered.empty() ? "" : "; ", registered.c_str());
            } catch (const std::exception& e) {
                std::printf("in-game prep FAILED: %s\n", e.what());
            }
            return 0;
        }
        // RASA_COLLDUMP=<out.txt>,<radius>: the collision of the map entities within <radius> m of the eye, in world space, for a
        // preview of a collision layer. Lines: "T <status> x y z x y z x y z e<entity index>" per walkable-surface triangle (status ok = BVWS on a bone
        // with WSName, dropped = no WSName on that bone or the entity's map flag bit 1), "B x y z ... (8 corners)" per box volume, "S x
        // y z r" per sphere volume, "A x y z ... (8 corners)" per generated ABV (shape and extents as stored, drawn as a box of those
        // half extents - meaning NOT traced). Volume coordinates are in the bone's bind frame: the skeleton's bind chain (as the client).
        if (const char* spec = envValue("RASA_COLLDUMP")) {
            std::string outPath = spec;
            float radius = 40.0f;
            if (const size_t comma = outPath.rfind(','); comma != std::string::npos) {
                radius = float(std::atof(outPath.c_str() + comma + 1));
                outPath.resize(comma);
            }
            const tr::Vec3 eye{float(std::atof(argv[7])), float(std::atof(argv[8])), float(std::atof(argv[9]))};
            FILE* out = std::fopen(outPath.c_str(), "w");
            struct Placed { tr::Vec3 pos; tr::Quat rot; float scale; };
            auto rotate = [](const tr::Quat& q, const tr::Vec3& v) {
                const tr::Vec3 u{q.x, q.y, q.z};
                const tr::Vec3 t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
                return tr::Vec3{v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
                                v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
            };
            auto toWorld = [&](const Placed& p, const tr::Vec3& v) {
                const tr::Vec3 r = rotate(p.rot, tr::Vec3{v.x * p.scale, v.y * p.scale, v.z * p.scale});
                return tr::Vec3{r.x + p.pos.x, r.y + p.pos.y, r.z + p.pos.z};
            };
            std::map<std::string, std::shared_ptr<tr::GeoFile>> cache;
            size_t ok = 0, dropped = 0, boxes = 0, spheres = 0, entities = 0;
            for (const tr::MapEntity& e : map.map.entities) {
                const float dx = e.location.x - eye.x, dy = e.location.y - eye.y, dz = e.location.z - eye.z;
                if (dx * dx + dy * dy + dz * dz > radius * radius) continue;
                const Placed placed{e.location, e.orientation, e.scale};
                for (const tr::MapGeneratedAbv& abv : map.map.generatedAbvs)
                    if (abv.entityId == e.entityId) {
                        std::fprintf(out, "A");
                        for (int c = 0; c < 8; ++c) {
                            const tr::Vec3 w = toWorld(placed, tr::Vec3{(c & 1 ? 1 : -1) * abv.extents.x, (c & 2 ? 1 : -1) * abv.extents.y,
                                                                         (c & 4 ? 1 : -1) * abv.extents.z});
                            std::fprintf(out, " %.3f %.3f %.3f", w.x, w.y, w.z);
                        }
                        std::fprintf(out, "\n");
                    }
                const std::string mesh = data.classMeshName(e.classId);
                if (mesh.empty() || mesh == "default.geo") continue;
                auto& file = cache[mesh];
                if (!file) {
                    try { file = std::make_shared<tr::GeoFile>(tr::readGeoFile(assets.read(mesh))); } catch (const std::exception&) { file = std::make_shared<tr::GeoFile>(); }
                }
                bool any = false;
                for (size_t b = 0; b < file->bones.size(); ++b) {
                    const tr::GeoFileBone& bone = file->bones[b];
                    if (bone.boundingVolume.empty()) continue;
                    bool named = false;
                    for (const tr::GeoPropertyGroup& g : file->properties)
                        if (g.id == int32_t(b))
                            for (const tr::GeoParameter& p : g.pairs) named = named || p.key == "WSName";
                    const size_t boneIndex = b;
                    auto chain = [&](tr::Vec3 p) {
                        for (size_t at = boneIndex, guard = 0; at < file->bones.size() && guard < 256; ++guard) {
                            const tr::GeoFileBone& fb = file->bones[at];
                            p = tr::Vec3{p.x * fb.scale.x, p.y * fb.scale.y, p.z * fb.scale.z};
                            p = rotate(fb.rotation, p);
                            p = tr::Vec3{p.x + fb.translation.x, p.y + fb.translation.y, p.z + fb.translation.z};
                            if (fb.parent < 0 || size_t(fb.parent) == at) break;
                            at = size_t(fb.parent);
                        }
                        return p;
                    };
                    std::vector<tr::GeoBoneVolume> volumes;
                    try { volumes = tr::readBoneVolumes(bone.boundingVolume); } catch (const std::exception&) {}
                    for (const tr::GeoBoneVolume& v : volumes) {
                        any = true;
                        if (v.kind == tr::fourcc("BVWS")) {
                            const bool good = named && !(e.flags & 0x2);
                            {
                                // "V e<entity> <mesh> <stored vertices> <distinct positions> <triangles>": duplicated vertices split crease normals
                                std::set<std::tuple<float, float, float>> distinct;
                                for (const tr::Vec3& p : v.vertices) distinct.insert({p.x, p.y, p.z});
                                std::fprintf(out, "V e%zu %s %zu %zu %zu\n", size_t(&e - map.map.entities.data()), mesh.c_str(), v.vertices.size(),
                                             distinct.size(), v.indices.size() / 3);
                            }
                            for (size_t t = 0; t + 2 < v.indices.size(); t += 3) {
                                std::fprintf(out, "T %s", good ? "ok" : "dropped");
                                for (int k = 0; k < 3; ++k) {
                                    const tr::Vec3 w = toWorld(placed, chain(v.vertices[v.indices[t + k]]));
                                    std::fprintf(out, " %.3f %.3f %.3f", w.x, w.y, w.z);
                                }
                                std::fprintf(out, " e%zu\n", size_t(&e - map.map.entities.data()));   // the map entity's index
                                (good ? ok : dropped) += 1;
                            }
                        } else if (v.kind == tr::fourcc("BVBX")) {
                            std::fprintf(out, "B");
                            for (int c = 0; c < 8; ++c) {
                                const tr::Vec3 local{v.centre.x + (c & 1 ? 1 : -1) * v.halfExtents.x, v.centre.y + (c & 2 ? 1 : -1) * v.halfExtents.y,
                                                     v.centre.z + (c & 4 ? 1 : -1) * v.halfExtents.z};
                                const tr::Vec3 w = toWorld(placed, chain(local));
                                std::fprintf(out, " %.3f %.3f %.3f", w.x, w.y, w.z);
                            }
                            std::fprintf(out, "\n");
                            ++boxes;
                        } else if (v.kind == tr::fourcc("BVSP")) {
                            const tr::Vec3 w = toWorld(placed, chain(v.centre));
                            std::fprintf(out, "S %.3f %.3f %.3f %.3f\n", w.x, w.y, w.z, v.sphereRadius * e.scale);
                            ++spheres;
                        }
                    }
                }
                entities += any;
            }
            std::fclose(out);
            std::printf("collision dump: %zu entities with volumes, %zu surface triangles used, %zu dropped, %zu boxes, %zu spheres -> %s\n",
                        entities, ok, dropped, boxes, spheres, outPath.c_str());
        }
        // RASA_NAVBUILD=<out folder>: builds this map's navmesh and cover from the client's collision (NavMeshBuild, the Navmesh
        // workspace's code; RASA_NAVPROFILE=wilderness for Rasa.NavMesh's wilderness profile, RASA_NAVCELL=<m> overrides the cell size),
        // writes <map>.nav / <map>.cover there, reads the .nav back, checks every tile survives Detour's C layout and back, and compares
        // with the server's navmesh (RASA_NAVMESH=<folder>, else Rasa.NET's). RASA_NAVPATH=x,y,z,x,y,z;... runs the server's path query
        // on both meshes. RASA_NAVEXCLUDE=<mesh.geo>,... excludes every entity of those models (obstacles, never walkable).
        if (const char* navOut = envValue("RASA_NAVBUILD")) {
            NavBuildSettings settings = envValue("RASA_NAVPROFILE") ? rasaWildernessProfile() : rasaNavMeshDefaults();
            if (const char* cell = envValue("RASA_NAVCELL")) settings.cellSize = float(std::atof(cell));
            if (envValue("RASA_NAVWALKMASK")) settings.walkableMask = true;     // the terrain's walkable mask as obstacles
            std::vector<std::string> meshes;
            for (const tr::MapEntity& e : map.map.entities) meshes.push_back(data.classMeshName(e.classId));
            const auto started = std::chrono::steady_clock::now();
            std::set<uint64_t> excludedIds;              // RASA_NAVEXCLUDE=<mesh.geo>,...: exclude every entity of those models
            if (const char* names = envValue("RASA_NAVEXCLUDE")) {
                std::stringstream list(names);
                std::string name;
                while (std::getline(list, name, ','))
                    for (size_t k = 0; k < meshes.size(); ++k)
                        if (meshes[k] == name) excludedIds.insert(map.map.entities[k].entityId);
                std::printf("nav build: %zu entities excluded\n", excludedIds.size());
            }
            // Rasa.NavMesh's corrections for the map (MapNavFixes.cs of the Rasa.NET source, RASA_RASANET); RASA_NAVNOFIXES=1 leaves them out.
            const std::string netSource = rasanet::findSource(envValue("RASA_RASANET") ? envValue("RASA_RASANET") : "", envValue("RASA_DB") ? envValue("RASA_DB") : "");
            const rasanet::NavMapFixes fixes = rasanet::navMapFixes(netSource, map.name);
            settings.mapFixes = !envValue("RASA_NAVNOFIXES");
            if (envValue("RASA_NAVKEEPHOLES")) settings.cutTerrainHoles = false;    // terrain holes fed as ground, as Rasa.NavMesh does
            if (envValue("RASA_NAVNOVOLUMES")) settings.generatedVolumes = false;   // the .map's generated ABVs left out, as Rasa.NavMesh does
            settings = settingsForMap(settings, &fixes);
            tr::Vec3 origin;
            bool haveOrigin = false;
            if (const std::string file = rasanet::navMeshFile(rasanet::navMeshFolder("", netSource), map.name);
                !file.empty() && std::filesystem::exists(std::filesystem::u8path(file))) {
                origin = tr::readNavMeshFile(file).origin;
                haveOrigin = true;
            }
            std::printf("nav fixes: %s %s%s, %zu fine tiles, %zu terrain cuts, %zu links%s\n", fixes.found ? "found" : "none", fixes.error.c_str(),
                        fixes.fine ? ", whole map fine" : "", fixes.fineTiles.size(), fixes.terrainCuts.size(), fixes.offMeshLinks.size(),
                        settings.mapFixes ? "" : " (not applied)");
            auto input = std::make_shared<NavInput>(gatherNavInput(map, meshes, assets, settings, excludedIds, &fixes, haveOrigin ? &origin : nullptr));
            if (haveOrigin)
                std::printf("nav fixes: grid origin server %.3f %.3f, here %.3f %.3f; %zu terrain triangles left out\n", origin.x, origin.z,
                            input->bounds.min.x, input->bounds.min.z, input->terrainCutTriangles);
            std::printf("nav build input: terrain %zu tris (%zu steep quads, %zu hole quads, %zu unwalkable quads), surfaces %zu tris on %zu entities (%zu ignored by "
                        "flag, %zu bones without WSName), %zu generated volumes %zu tris; %.1f s\n", input->terrainTriangles, input->steepTerrainQuads,
                        input->holeQuads, input->unwalkableQuads, input->surfaceTriangles, input->entitiesWithSurfaces, input->entitiesIgnored, input->unnamedSurfaceBones,
                        input->volumes, input->volumeTriangles, std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
            NavMeshBuild build(input, settings, map.hasTerrain ? &map.terrain : nullptr);
            while (!build.done()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            NavMeshBuild::Result& r = build.result();
            for (const std::string& line : r.log) std::printf("nav build: %s\n", line.c_str());
            std::printf("nav build: %s%s; %zu x %zu tiles, %zu with polygons, %zu polygons, %zu underground, %zu failed tiles, %.1f s\n",
                        r.ok ? "ok" : "FAILED: ", r.error.c_str(), r.tilesX, r.tilesZ, r.tilesWithPolys, r.polygons, r.underground, r.failedTiles, r.seconds);
            std::printf("nav build: %zu fine tiles, %zu links\n", r.fineTiles, r.links);
            // RASA_NAVBRUSH=<paint|erase>,radius,height,x,y,z[,x,y,z...];... : brush strokes (the Navmesh workspace's), applied as a patch of
            // the build above (only the tiles they touch) and as a whole build with them; the two must write the same .nav. The patch
            // then replaces the result (files and paths below use it). Prints polygons centred inside each stroke's dabs before / after.
            if (const char* brush = envValue("RASA_NAVBRUSH"); brush && r.ok) {
                std::vector<NavBrushStroke> strokes;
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
                    st.radius = values[0];
                    st.height = values[1];
                    for (size_t k = 2; k + 2 < values.size(); k += 3) st.dabs.push_back(tr::Vec3{values[k], values[k + 1], values[k + 2]});
                    strokes.push_back(st);
                }
                auto inside = [&](const tr::NavMesh& mesh, const NavBrushStroke& st) {
                    size_t n = 0;
                    for (const tr::NavTile& t : mesh.tiles)
                        for (const tr::NavPoly& p : t.polys) {
                            if (p.vertCount == 0) continue;
                            float cx = 0, cy = 0, cz = 0;
                            for (int k = 0; k < p.vertCount; ++k) cx += t.verts[p.verts[k]].x, cy += t.verts[p.verts[k]].y, cz += t.verts[p.verts[k]].z;
                            cx /= p.vertCount, cy /= p.vertCount, cz /= p.vertCount;
                            for (const tr::Vec3& d : st.dabs)
                                if ((cx - d.x) * (cx - d.x) + (cz - d.z) * (cz - d.z) < st.radius * st.radius && std::fabs(cy - d.y) <= st.height) {
                                    ++n;
                                    break;
                                }
                        }
                    return n;
                };
                std::set<int> tiles;
                const NavTileGrid grid = navTileGrid(*input, settings);
                for (const NavBrushStroke& st : strokes) {
                    const std::set<int> t = tilesTouched(grid, st);
                    tiles.insert(t.begin(), t.end());
                }
                const auto patchStarted = std::chrono::steady_clock::now();
                NavMeshBuild patch(input, settings, map.hasTerrain ? &map.terrain : nullptr, strokes, r, tiles);
                while (!patch.done()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const double patchSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - patchStarted).count();
                NavMeshBuild whole(input, settings, map.hasTerrain ? &map.terrain : nullptr, strokes);
                while (!whole.done()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                NavMeshBuild::Result& p = patch.result();
                std::printf("nav brush: %zu strokes, patch %s%s: %zu tiles rebuilt in %.2f s, %zu polygons (was %zu); whole build with them %zu polygons; "
                            ".nav %s\n", strokes.size(), p.ok ? "ok" : "FAILED ", p.error.c_str(), p.tilesRebuilt, patchSeconds, p.polygons, r.polygons,
                            whole.result().polygons,
                            p.ok && whole.result().ok && tr::writeNavMesh(p.mesh) == tr::writeNavMesh(whole.result().mesh) ? "IDENTICAL" : "DIFFERS");
                for (size_t k = 0; k < strokes.size(); ++k)
                    std::printf("nav brush: stroke %zu (%s, r %.2f): polygons centred inside before %zu, after %zu\n", k, strokes[k].erase ? "erase" : "paint",
                                strokes[k].radius, inside(r.mesh, strokes[k]), inside(p.mesh, strokes[k]));
                if (p.ok) r = std::move(p);
            }
            if (r.ok) {
                namespace fs = std::filesystem;
                fs::create_directories(fs::u8path(navOut));
                const std::vector<uint8_t> nav = tr::writeNavMesh(r.mesh), cover = buildCoverFile(*input, map.hasTerrain ? &map.terrain : nullptr, settings);
                const fs::path navPath = fs::u8path(navOut) / (tr::toLowerAscii(map.name) + ".nav"), coverPath = fs::u8path(navOut) / (tr::toLowerAscii(map.name) + ".cover");
                std::ofstream(navPath, std::ios::binary).write(reinterpret_cast<const char*>(nav.data()), std::streamsize(nav.size()));
                std::ofstream(coverPath, std::ios::binary).write(reinterpret_cast<const char*>(cover.data()), std::streamsize(cover.size()));
                const tr::NavMesh back = tr::readNavMesh(nav);
                std::printf("nav build: wrote %zu KB .nav (read back: %zu tiles, %zu polygons, %s), %zu KB .cover\n", nav.size() / 1024, back.tiles.size(),
                            back.polyCount(), tr::writeNavMesh(back) == nav ? "rewrites identically" : "REWRITE DIFFERS", cover.size() / 1024);
                NavQuery built(r.mesh);
                std::printf("nav build: Detour %s%s\n", built.valid() ? "took every tile" : "FAILED: ", built.error().c_str());
                if (!input->cutTriangles.empty()) {     // polygons whose centre lies on an excluded entity's footprint (should be none)
                    size_t onFootprint = 0;
                    for (const tr::NavTile& t : r.mesh.tiles)
                        for (const tr::NavPoly& p : t.polys) {
                            if (p.vertCount == 0) continue;
                            float cx = 0, cy = 0, cz = 0;
                            for (int k = 0; k < p.vertCount; ++k) cx += t.verts[p.verts[k]].x, cy += t.verts[p.verts[k]].y, cz += t.verts[p.verts[k]].z;
                            cx /= p.vertCount, cy /= p.vertCount, cz /= p.vertCount;
                            for (size_t c = 0; c * 9 < input->cutTriangles.size(); ++c) {
                                const float* v = &input->cutTriangles[c * 9];
                                if (cy < input->cutRanges[c * 2] - settings.agentMaxClimb || cy > input->cutRanges[c * 2 + 1] + settings.agentMaxClimb) continue;
                                auto side = [&](int a, int b) { return (v[b * 3] - v[a * 3]) * (cz - v[a * 3 + 2]) - (v[b * 3 + 2] - v[a * 3 + 2]) * (cx - v[a * 3]); };
                                const float s0 = side(0, 1), s1 = side(1, 2), s2 = side(2, 0);
                                if ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0)) { ++onFootprint; if (envValue("RASA_NAVCUTLIST")) { std::printf("  on footprint: centre %.2f %.2f %.2f, cut range %.2f..%.2f, vertices", cx, cy, cz, input->cutRanges[c * 2], input->cutRanges[c * 2 + 1]); for (int k = 0; k < p.vertCount; ++k) std::printf(" (%.2f %.2f %.2f)", t.verts[p.verts[k]].x, t.verts[p.verts[k]].y, t.verts[p.verts[k]].z); std::printf("\n"); } break; }
                            }
                        }
                    std::printf("nav build: %zu excluded entities cut by %zu footprint triangles (%zu with nothing solid); %zu polygons centred on a footprint\n",
                                input->cutEntities, input->cutTriangles.size() / 9, input->excludedWithoutSolid.size(), onFootprint);
                }
                std::string serverPath;
                if (const char* folder = envValue("RASA_NAVMESH"); folder && std::string(folder) != "1") { const auto u = (fs::u8path(folder) / (tr::toLowerAscii(map.name) + ".nav")).u8string(); serverPath.assign(u.begin(), u.end()); }
                else if (const std::string folder = rasanet::navMeshFolder("", rasanet::findSource(envValue("RASA_RASANET") ? envValue("RASA_RASANET") : "", envValue("RASA_DB") ? envValue("RASA_DB") : "")); !folder.empty())
                    serverPath = rasanet::navMeshFile(folder, map.name);
                std::unique_ptr<NavQuery> server;
                if (!serverPath.empty() && fs::exists(fs::u8path(serverPath))) {
                    const tr::NavMesh mesh = tr::readNavMeshFile(serverPath);
                    size_t under = 0;
                    for (const tr::NavTile& t : mesh.tiles)
                        for (const tr::NavPoly& p : t.polys) under += (p.flags & 0x02) != 0;
                    std::printf("server navmesh %s: %zu tiles, %zu polygons, %zu underground, tile %.1f m\n", serverPath.c_str(), mesh.tiles.size(),
                                mesh.polyCount(), under, mesh.tileWidth);
                    server = std::make_unique<NavQuery>(mesh);
                    if (!server->valid()) std::printf("server navmesh: Detour FAILED: %s\n", server->error().c_str());
                }
                if (const char* paths = envValue("RASA_NAVPATH")) {
                    std::stringstream list(paths);
                    std::string item;
                    while (std::getline(list, item, ';')) {
                        float v[6] = {};
                        if (std::sscanf(item.c_str(), "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) continue;
                        const tr::Vec3 a{v[0], v[1], v[2]}, b{v[3], v[4], v[5]};
                        auto run = [&](const char* what, const NavQuery* q) {
                            if (!q || !q->valid()) return;
                            std::vector<tr::Vec3> corners;
                            bool complete = false;
                            int polys = 0;
                            if (!q->findPath(a, b, corners, complete, polys)) {
                                std::printf("  %s: no path (an end off the mesh)\n", what);
                                return;
                            }
                            float length = 0;
                            for (size_t k = 1; k < corners.size(); ++k) {
                                const float dx = corners[k].x - corners[k - 1].x, dy = corners[k].y - corners[k - 1].y, dz = corners[k].z - corners[k - 1].z;
                                length += std::sqrt(dx * dx + dy * dy + dz * dz);
                            }
                            std::printf("  %s: %s path, %d polygons, %zu corners, %.1f m, ends at %.1f %.1f %.1f\n", what, complete ? "complete" : "PARTIAL", polys,
                                        corners.size(), length, corners.back().x, corners.back().y, corners.back().z);
                        };
                        std::printf("nav path %s:\n", item.c_str());
                        run("built ", &built);
                        run("server", server.get());
                    }
                }
            }
            return 0;
        }
        // RASA_NAVINPUTCHECK=1: compares the collision Rasa.NavMesh feeds Recast (Rasa.ClientData GeoMesh / MapGeometry: every BVWS and
        // BVBX of every bone, placed by that bone's OWN local transform, then the entity) with what the client collides with (BVWS on a
        // bone with WSName, placed by the bind chain, entity flag bit 1 clear). Lists the map entities where they differ, nearest the
        // eye first: "frame" = the largest distance between the two placements of one vertex.
        if (envValue("RASA_NAVINPUTCHECK")) {
            const tr::Vec3 eye{float(std::atof(argv[7])), float(std::atof(argv[8])), float(std::atof(argv[9]))};
            auto rotate = [](const tr::Quat& q, const tr::Vec3& v) {
                const tr::Vec3 u{q.x, q.y, q.z};
                const tr::Vec3 t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
                return tr::Vec3{v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
                                v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
            };
            struct Row { float distance; size_t entity; std::string mesh, what; };
            std::vector<Row> rows;
            std::map<std::string, std::shared_ptr<tr::GeoFile>> cache;
            size_t checked = 0;
            for (size_t ei = 0; ei < map.map.entities.size(); ++ei) {
                const tr::MapEntity& e = map.map.entities[ei];
                const std::string mesh = data.classMeshName(e.classId);
                if (mesh.empty() || mesh == "default.geo") continue;
                auto& file = cache[mesh];
                if (!file) {
                    try { file = std::make_shared<tr::GeoFile>(tr::readGeoFile(assets.read(mesh))); } catch (const std::exception&) { file = std::make_shared<tr::GeoFile>(); }
                }
                std::string what;
                float frame = 0;
                for (size_t b = 0; b < file->bones.size(); ++b) {
                    const tr::GeoFileBone& bone = file->bones[b];
                    if (bone.boundingVolume.empty()) continue;
                    bool named = false;
                    for (const tr::GeoPropertyGroup& g : file->properties)
                        if (g.id == int32_t(b))
                            for (const tr::GeoParameter& p : g.pairs) named = named || p.key == "WSName";
                    auto local = [&](tr::Vec3 p) {
                        p = tr::Vec3{p.x * bone.scale.x, p.y * bone.scale.y, p.z * bone.scale.z};
                        p = rotate(bone.rotation, p);
                        return tr::Vec3{p.x + bone.translation.x, p.y + bone.translation.y, p.z + bone.translation.z};
                    };
                    auto chain = [&](tr::Vec3 p) {
                        for (size_t at = b, guard = 0; at < file->bones.size() && guard < 256; ++guard) {
                            const tr::GeoFileBone& fb = file->bones[at];
                            p = tr::Vec3{p.x * fb.scale.x, p.y * fb.scale.y, p.z * fb.scale.z};
                            p = rotate(fb.rotation, p);
                            p = tr::Vec3{p.x + fb.translation.x, p.y + fb.translation.y, p.z + fb.translation.z};
                            if (fb.parent < 0 || size_t(fb.parent) == at) break;
                            at = size_t(fb.parent);
                        }
                        return p;
                    };
                    std::vector<tr::GeoBoneVolume> volumes;
                    try { volumes = tr::readBoneVolumes(bone.boundingVolume); } catch (const std::exception&) {}
                    for (const tr::GeoBoneVolume& v : volumes) {
                        if (v.kind == tr::fourcc("BVWS")) {
                            if (!named) what += "surface on a bone without WSName (server uses it, client drops it); ";
                            for (const tr::Vec3& p : v.vertices) {
                                const tr::Vec3 a = local(p), c = chain(p);
                                const float d = std::sqrt((a.x - c.x) * (a.x - c.x) + (a.y - c.y) * (a.y - c.y) + (a.z - c.z) * (a.z - c.z)) * e.scale;
                                frame = std::max(frame, d);
                            }
                        } else if (v.kind == tr::fourcc("BVBX")) {
                            what += "box volume (server walls it, client does not collide with static boxes); ";
                        } else if (v.kind == tr::fourcc("BVSP")) {
                            what += "sphere volume (server ignores it); ";
                        }
                    }
                }
                ++checked;
                if (frame > 0.05f) what += "surface placed " + std::to_string(frame) + " m away from the client's place; ";
                if ((e.flags & 0x2) && !what.empty()) what += "map flag bit 1 (client drops the surfaces); ";
                if (what.empty()) continue;
                const float dx = e.location.x - eye.x, dy = e.location.y - eye.y, dz = e.location.z - eye.z;
                rows.push_back(Row{std::sqrt(dx * dx + dy * dy + dz * dz), ei, mesh, what});
            }
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.distance < b.distance; });
            std::printf("nav input check: %zu entities checked, %zu differ\n", checked, rows.size());
            for (const Row& r : rows) {
                const tr::MapEntity& e = map.map.entities[r.entity];
                std::printf("  %7.1f m  e%zu (%.1f %.1f %.1f) scale %.2f %s: %s\n", r.distance, r.entity, e.location.x, e.location.y, e.location.z,
                            e.scale, r.mesh.c_str(), r.what.c_str());
            }
            return 0;
        }
        // RASA_INGAMEREVERT=1: removes RASA_INGAMEPREP's test light, emitter (by name) and entity (the largest id) from the map folder's
        // files in the game folder (written without new backups) and puts its test region name back in the text patch.
        if (envValue("RASA_INGAMEREVERT")) {
            namespace fs = std::filesystem;
            auto writeFile = [](const fs::path& path, const tr::Bytes& bytes) {
                fs::path temp = path;
                temp += ".tmp";
                std::ofstream(temp, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
                fs::rename(temp, path);
            };
            const fs::path folder = fs::u8path(map.folder);
            tr::LightsDocument lights(map.lightsXml);
            for (size_t l = lights.count(); l-- > 0;)
                if (lights.property(l, "Name") == "RasaEdit test light") lights.remove(l), std::printf("in-game revert: light %zu removed\n", l);
            writeFile(folder / "lights.xml", lights.bytes());
            tr::LightsDocument emitters = tr::audioEmittersDocument(map.audioEmittersXml);
            for (size_t k = emitters.count(); k-- > 0;)
                if (emitters.property(k, "Name") == "RasaEdit test alarm") emitters.remove(k), std::printf("in-game revert: emitter %zu removed\n", k);
            writeFile(folder / "audioemitters.xml", emitters.bytes());
            tr::MapFile edited = map.map;
            size_t newest = 0;
            for (size_t k = 1; k < edited.entities.size(); ++k)
                if (edited.entities[k].entityId > edited.entities[newest].entityId) newest = k;
            std::printf("in-game revert: entity %llu (%s) removed\n", (unsigned long long)edited.entities[newest].entityId,
                        data.classMeshName(edited.entities[newest].classId).c_str());
            edited.entities.erase(edited.entities.begin() + std::ptrdiff_t(newest));
            writeFile(folder / (map.name + ".map"), tr::writeMap(edited));
            // The region name: the English uielementlanguage as the game reads it (the text patch first) with every "Luna Cavern RASAEDIT
            // TEST" put back to "Luna Cavern", written into the patch the same way (its other edits kept; game.zip untouched).
            try {
                const std::string module = "generated.client.language.english.uielementlanguage";
                tr::py::Ref restored = tr::py::deepCopy(std::shared_ptr<tr::py::Object>(&const_cast<tr::py::Object&>(data.module(module)), [](tr::py::Object*) {}));
                tr::py::Object* lookup = const_cast<tr::py::Object*>(tr::py::dictGet(restored.get(), "lookup"));
                size_t changed = 0;
                for (auto& e : lookup->entries)
                    if (e.second && tr::py::asString(tr::py::item(e.second.get(), 0)) == "Luna Cavern RASAEDIT TEST") {
                        e.second = tr::py::makeList({tr::py::makeText("Luna Cavern")});
                        ++changed;
                    }
                if (changed == 0) {
                    std::printf("in-game revert: no test region name in %s\n", data.moduleArchivePath(module).c_str());
                } else {
                    std::string registered;
                    const std::string patch = writeTestTextPatch(data, argv[1], {{module, restored}}, "revert", registered);
                    std::printf("in-game revert: %zu region name(s) put back in %s\n", changed, patch.c_str());
                }
            } catch (const std::exception& e) {
                std::printf("in-game revert: region name FAILED: %s\n", e.what());
            }
            return 0;
        }
        // RASA_INGAMEFIX=<floor y>: puts RASA_INGAMEPREP's test light / emitter / entity (found by name, name, the largest entity id) on
        // the first surface below <floor y> + 3 m (in a cave the surface below 200 m is the ceiling).
        if (const char* fix = envValue("RASA_INGAMEFIX")) {
            namespace fs = std::filesystem;
            const float from = float(std::atof(fix)) + 3.0f;
            auto ground = [&](float x, float z) { return scene.surfaceHeightBelow(x, z, from, from - 3.0f); };
            auto writeFile = [](const fs::path& path, const tr::Bytes& bytes) {
                fs::path temp = path;
                temp += ".tmp";
                std::ofstream(temp, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
                fs::rename(temp, path);
            };
            const fs::path folder = fs::u8path(map.folder);
            tr::LightsDocument lights(map.lightsXml);
            for (size_t l = 0; l < lights.count(); ++l)
                if (lights.property(l, "Name") == "RasaEdit test light") {
                    float p[3] = {0, 0, 0};
                    std::sscanf(lights.property(l, "Position").c_str(), "%f, %f, %f", &p[0], &p[1], &p[2]);
                    p[1] = ground(p[0], p[2]) + 2.5f;
                    lights.setProperty(l, "Position", tr::LightsDocument::formatVector(p, 3));
                    std::printf("in-game fix: light at %.2f %.2f %.2f\n", p[0], p[1], p[2]);
                }
            writeFile(folder / "lights.xml", lights.bytes());
            tr::LightsDocument emitters = tr::audioEmittersDocument(map.audioEmittersXml);
            for (size_t k = 0; k < emitters.count(); ++k)
                if (emitters.property(k, "Name") == "RasaEdit test alarm") {
                    float p[3] = {0, 0, 0};
                    std::sscanf(emitters.property(k, "Position").c_str(), "%f, %f, %f", &p[0], &p[1], &p[2]);
                    p[1] = ground(p[0], p[2]) + 1.0f;
                    emitters.setProperty(k, "Position", tr::LightsDocument::formatVector(p, 3));
                    std::printf("in-game fix: emitter at %.2f %.2f %.2f\n", p[0], p[1], p[2]);
                }
            writeFile(folder / "audioemitters.xml", emitters.bytes());
            tr::MapFile edited = map.map;
            tr::MapEntity* newest = nullptr;
            for (tr::MapEntity& e : edited.entities)
                if (!newest || e.entityId > newest->entityId) newest = &e;
            if (const char* xz = envValue("RASA_INGAMEFIXXZ")) std::sscanf(xz, "%f,%f", &newest->location.x, &newest->location.z);
            newest->location.y = ground(newest->location.x, newest->location.z);
            writeFile(folder / (map.name + ".map"), tr::writeMap(edited));
            std::printf("in-game fix: entity %llu (%s) at %.2f %.2f %.2f\n", (unsigned long long)newest->entityId, data.classMeshName(newest->classId).c_str(),
                        newest->location.x, newest->location.y, newest->location.z);
            return 0;
        }
        // RASA_NAVPROBE=<file.nav>|x,z[;x,z...]: at each point, the heights of every navmesh detail triangle straight above / below it
        // (with its polygon's area: 0 ground, 1 underground) and the raw terrain height.
        if (const char* spec = envValue("RASA_NAVPROBE")) {
            const std::string s = spec;
            const size_t bar = s.find('|');
            const tr::NavMesh nav = tr::readNavMeshFile(s.substr(0, bar));
            std::vector<tr::Vec3> tri;
            for (const char* p = s.c_str() + bar + 1; p && *p;) {
                float x = 0, z = 0;
                if (std::sscanf(p, "%f,%f", &x, &z) != 2) break;
                float terrain = 0;
                const bool hasTerrain = map.hasTerrain && map.terrain.heightAtWorld(x, z, terrain);
                std::printf("navprobe (%.2f %.2f): terrain %s%.2f; navmesh", x, z, hasTerrain ? "" : "none ", terrain);
                std::vector<std::pair<float, int>> hits;
                for (const tr::NavTile& t : nav.tiles) {
                    if (x < t.bounds.min.x || x > t.bounds.max.x || z < t.bounds.min.z || z > t.bounds.max.z) continue;
                    for (size_t pi = 0; pi < t.polys.size(); ++pi) {
                        tri.clear();
                        tr::navPolyTriangles(t, pi, tri);
                        for (size_t k = 0; k + 2 < tri.size(); k += 3) {
                            const tr::Vec3 &a = tri[k], &b = tri[k + 1], &c = tri[k + 2];
                            const float d = (b.z - c.z) * (a.x - c.x) + (c.x - b.x) * (a.z - c.z);
                            if (std::fabs(d) < 1e-9f) continue;
                            const float u = ((b.z - c.z) * (x - c.x) + (c.x - b.x) * (z - c.z)) / d;
                            const float v = ((c.z - a.z) * (x - c.x) + (a.x - c.x) * (z - c.z)) / d;
                            if (u < -1e-4f || v < -1e-4f || u + v > 1 + 1e-4f) continue;
                            hits.push_back({u * a.y + v * b.y + (1 - u - v) * c.y, t.polys[pi].area()});
                        }
                    }
                }
                std::sort(hits.begin(), hits.end());
                hits.erase(std::unique(hits.begin(), hits.end(), [](auto& l, auto& r) { return std::fabs(l.first - r.first) < 0.01f; }), hits.end());
                if (hits.empty()) std::printf(" none");
                for (auto& h : hits) std::printf(" %.2f%s", h.first, h.second ? "(u)" : "");
                std::printf("\n");
                p = std::strchr(p, ';');
                if (p) ++p;
            }
        }
        // RASA_SNAPAT=x,y,z[;x,y,z...]: what Snap to ground gives there (first surface below y + 2 m) and the raw terrain height.
        if (const char* spec = envValue("RASA_SNAPAT")) {
            for (const char* p = spec; p && *p;) {
                float x = 0, y = 0, z = 0;
                if (std::sscanf(p, "%f,%f,%f", &x, &y, &z) != 3) break;
                float terrain = 0, solid = 0;
                const bool hasTerrain = map.hasTerrain && map.terrain.heightAtWorld(x, z, terrain);
                const bool isSolid = scene.solidTerrainHeight(x, z, solid);
                std::printf("snap at (%.2f %.2f %.2f): %.2f   terrain %s%.2f%s\n", x, y, z, scene.surfaceHeightBelow(x, z, y + 2.0f, y),
                            hasTerrain ? "" : "none ", terrain, hasTerrain && !isSolid ? " (hole)" : "");
                p = std::strchr(p, ';');
                if (p) ++p;
            }
        }
        // RASA_SOUNDMARKERS=1: the map's sound emitters as marker boxes; RASA_SELECTSOUND=<emitter index> selects one (its distances
        // drawn) and frames it, overriding the camera.
        scene.showSoundMarkers = envValue("RASA_SOUNDMARKERS") != nullptr;
        scene.showCollision = envValue("RASA_COLLISION") != nullptr;   // the collision layer (SceneView::showCollision)
        scene.collisionBuildsPerFrame = 100000;
        // RASA_NAVMESH=1 (the folder found as the editor finds it) or =<folder>: the server navmesh layer (SceneView::showNavMesh).
        if (const char* nav = envValue("RASA_NAVMESH")) {
            const char* source = envValue("RASA_RASANET");
            const char* db = envValue("RASA_DB");
            const std::string folder = std::string(nav) == "1" ? rasanet::navMeshFolder("", rasanet::findSource(source ? source : "", db ? db : "")) : nav;
            scene.setNavMeshFile(rasanet::navMeshFile(folder, map.name));
            scene.showNavMesh = true;
            scene.loadNavMesh();
            std::printf("navmesh: %s\n", scene.navMeshStatus().c_str());
        }
        if (const char* sound = envValue("RASA_SELECTSOUND")) {
            highlighted = Selection{SelectionKind::AudioEmitter, size_t(std::atoi(sound))};
            scene.focusOn(highlighted);
            if (highlighted.index < scene.audioEmitters().size()) {
                const tr::AudioEmitter& e = scene.audioEmitters()[highlighted.index];
                std::printf("sound emitter %zu: %s, audio set %u, at %.1f %.1f %.1f, distances %.1f / %.1f\n", highlighted.index, e.name.c_str(), e.audioSetId,
                            e.position.x, e.position.y, e.position.z, e.minDistance, e.maxDistance);
            }
        }
        // RASA_GARRISONS=<0|1|2>: the garrison shown at every control point (SceneView::garrisonViews: holder / Bane / AFS);
        // RASA_SELECTPOINT=<control point id>: draw with that point selected (its link lines shown).
        if (const char* g = envValue("RASA_GARRISONS"))
            for (const PlacedObject& o : content.objects)
                if (o.kind == ObjectKind::ControlPoint) scene.garrisonViews[o.id] = std::atoi(g);
        if (const char* point = envValue("RASA_SELECTPOINT"))
            for (size_t k = 0; k < content.objects.size(); ++k)
                if (content.objects[k].kind == ObjectKind::ControlPoint && content.objects[k].id == std::atoll(point))
                    highlighted = Selection{SelectionKind::Object, k};
        // RASA_LIGHTMARKERS=1: the map's lights as marker boxes; RASA_SELECTLIGHT=<light index> highlights one (its reach drawn)
        // and checks that a click on its box's top near edge picks it; RASA_SELECTLIGHT=all checks every light that way from a
        // camera 5 m away (other geometry may be in front - use RASA_NOENTITIES / RASA_NOTERRAIN) and restores the camera.
        scene.showLightMarkers = envValue("RASA_LIGHTMARKERS") != nullptr;
        auto pickLight = [&](size_t index) {
            const tr::PlacedLight light = scene.displayedMapLight(index);
            const ViewCamera& cam = scene.camera();
            const tr::Vec3 top = add(light.position, tr::Vec3{0, 0.25f, 0});
            tr::Vec3 toward = subtract(cam.position, top);
            toward.y = 0;
            const float m = std::max(std::fabs(toward.x), std::fabs(toward.z));
            const tr::Vec3 nearEdge = m > 1e-4f ? add(top, scaled(toward, 0.25f / m)) : top;
            const tr::Vec3 v = subtract(nearEdge, cam.position);
            const float depth = dot(v, cam.forward());
            const float aspect = float(width) / float(height), tanHalf = std::tan(cam.fovY * 0.5f);
            const Selection hit = scene.pick(dot(v, cam.right()) / depth / (tanHalf * aspect), dot(v, cam.up()) / depth / tanHalf);
            return sameSelection(hit, Selection{SelectionKind::MapLight, index});
        };
        if (const char* sel = envValue("RASA_SELECTLIGHT")) {
            if (std::strcmp(sel, "all") == 0) {
                const ViewCamera saved = scene.camera();
                size_t ok = 0;
                for (size_t k = 0; k < scene.mapLights().size(); ++k) {
                    ViewCamera& cam = scene.camera();
                    const tr::Vec3 p = scene.displayedMapLight(k).position;
                    cam.position = add(p, tr::Vec3{3.0f, 2.0f, 3.6f});
                    const tr::Vec3 f = normalized(subtract(p, cam.position));
                    cam.yaw = std::atan2(f.x, f.z);
                    cam.pitch = std::asin(f.y);
                    if (pickLight(k)) ++ok;
                    else std::printf("light %zu (%s): MISSED\n", k, scene.mapLights()[k].name.c_str());
                }
                scene.camera() = saved;
                std::printf("light markers: %zu of %zu picked at their box edge\n", ok, scene.mapLights().size());
            } else {
                const size_t index = size_t(std::atoi(sel));
                highlighted = Selection{SelectionKind::MapLight, index};
                if (scene.showLightMarkers && index < scene.mapLights().size())
                    std::printf("light %zu (%s): pick at its box edge %s\n", index, scene.mapLights()[index].name.c_str(),
                                pickLight(index) ? "OK" : "MISSED (or something is in front)");
            }
        }
        // RASA_SKINTIMING=1: time 20 frames of queueDraws with the animation clock advancing (object animations re-skinned each
        // frame) against the same with the clock stopped (SceneView::animate off).
        // RASA_SKINDUMP=<entity index>: per skinned piece of the entity's model, its palette (GSKN bone list) as world skin
        // matrices (3 rows of 4, like the game's gWorldMatrixArray) at RASA_LIGHTTIME - for comparison with an apitrace capture.
        if (const char* dumpEntity = envValue("RASA_SKINDUMP")) {
            const size_t index = size_t(std::atoi(dumpEntity));
            const auto matrices = scene.debugWorldSkinMatrices(index, scene.lightTime);
            if (index < map.map.entities.size() && !matrices.empty()) {
                const tr::GeoModel geo = tr::readGeo(assets.read(data.classMeshName(map.map.entities[index].classId)));
                for (const tr::GeoPiece& piece : geo.pieces) {
                    if (!piece.skinned) continue;
                    std::printf("skin dump: piece %s (%zu vertices), %zu palette bones\n", piece.pieceName.c_str(), piece.vertices.size(), piece.skinBones.size());
                    for (size_t b = 0; b < piece.skinBones.size(); ++b)
                        for (const auto& [name, m] : matrices)
                            if (name == piece.skinBones[b])
                                std::printf("  %2zu %-24s %8.3f %8.3f %8.3f %8.3f | %8.3f %8.3f %8.3f %8.3f | %8.3f %8.3f %8.3f %8.3f\n", b, name.c_str(),
                                            m.row0.x, m.row0.y, m.row0.z, m.row0.w, m.row1.x, m.row1.y, m.row1.z, m.row1.w, m.row2.x, m.row2.y, m.row2.z,
                                            m.row2.w);
                }
            }
        }
        // RASA_MISSIONCHECK=1 (with RASA_DB): the server's mission content checks (MissionValidation.h) on the database - counts and
        // every diagnostic, one per line ("mission revision code: message"), for comparison with the Game server's own validator.
        if (envValue("RASA_MISSIONCHECK") && database) {
            std::vector<DbTable> loaded;
            for (const char* name : {"mission_content_definition", "mission_channel_policy", "mission_repeat_policy", "mission_prerequisite",
                                     "mission_objective_definition", "mission_objective_transition", "mission_trigger", "mission_action", "mission_indicator",
                                     "mission_reward_definition", "mission_reward_item", "mission_spawn_group", "mission_spawn", "mission_scenario",
                                     "mission_scenario_step", "mission_area", "mission_scene_binding"})
                if (database->hasTable(name)) loaded.push_back(database->loadTable(name));
            std::map<std::string, const DbTable*> byName;
            for (const DbTable& t : loaded) byName[t.name] = &t;
            const MissionReferences references = MissionReferences::load(*database);
            const auto start = std::chrono::steady_clock::now();
            const MissionValidationResult v = validateMissionContent(byName, references);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            std::printf("mission check: %zu enabled, %zu left out, %zu diagnostics, start-up %s, readiness %s (%.1f ms)\n", v.enabledMissions,
                        v.inactiveMissions.size(), v.diagnostics.size(), v.startupFails ? "FAILS" : "ok", v.blocksReadiness ? "BLOCKED" : "ok", ms);
            for (const MissionDiagnostic& d : v.diagnostics)
                // A diagnostic without a mission prints no id (as the harness); the loader's not-operational ones apart from the validator's.
                std::printf("  %s %s %s o%lld t%lld g%lld a%lld s%lld p%lld %s: %s\n", d.notOperational ? "not operational" : "mission",
                            d.missionId < 0 ? "" : std::to_string(d.missionId).c_str(), d.revision.c_str(),
                            static_cast<long long>(d.objectiveId), static_cast<long long>(d.transitionId), static_cast<long long>(d.triggerId),
                            static_cast<long long>(d.actionId), static_cast<long long>(d.scenarioId), static_cast<long long>(d.stepId), d.code.c_str(),
                            d.message.c_str());
        }
        // RASA_INGAMENEWMISSION=<giver creature>,<receiver creature> (with RASA_DB): an in-game check of a brand-new mission made with the
        // editor's own code - the World database's mission tables (WorldDatabase::saveTables, as the Missions panel saves) get a new
        // mission (the next id after the database's largest that the client's mission tables do not use, revision "rasaedit_test",
        // optional): one objective "talk to the receiver" (a conversation trigger on the receiver's NPC package, player flag 1) whose
        // transition grants a small reward; given by the giver, handed in to the receiver. The client's tables (missionconversation types
        // 1-4 and 6, missionobjective, objectiveconversation (mission, 1, package, 1, completion)) and new English missiontextlanguage texts
        // go into the text patch as the Text workspace saves them (writeTestTextPatch: stored .py source, game.zip untouched). Then the
        // editor's server checks run on the saved content. Writes IN PLACE: the database is copied to <db>.before-newmission and an existing
        // patch to <patch>.before-newmission first.
        if (const char* spec = envValue("RASA_INGAMENEWMISSION"); spec && database) {
            namespace fs = std::filesystem;
            try {
                const int64_t giver = std::strtoll(spec, nullptr, 10);
                const char* comma = std::strchr(spec, ',');
                const int64_t receiver = comma ? std::strtoll(comma + 1, nullptr, 10) : giver;
                const DbTable packages = database->loadTable("npc_package");
                int64_t package = -1;
                for (const auto& row : packages.rows)
                    if (row[packages.column("id")].asInt() == receiver) package = row[packages.column("package_id")].asInt();
                if (package < 0) throw std::runtime_error("the receiver has no npc_package row");
                const std::string conv = "generated.client.missionconversation", objectives = "generated.client.missionobjective",
                                  objConv = "generated.client.objectiveconversation",
                                  textModule = "generated.client.language.english.missiontextlanguage";

                // The new mission id: after the database's largest, unused by the client's tables.
                std::vector<DbTable> before;
                const char* tableNames[] = {"mission_content_definition", "mission_objective_definition", "mission_objective_transition",
                                            "mission_trigger", "mission_reward_definition", "mission_action"};   // parents first
                for (const char* name : tableNames) before.push_back(database->loadTable(name));
                int64_t mission = 0;
                for (const auto& row : before[0].rows) mission = std::max(mission, row[before[0].column("mission_id")].asInt());
                auto clientUses = [&](int64_t m) {
                    for (const std::string& module : {conv, objectives, objConv})
                        for (const auto& e : data.global(module, "lookup")->entries)
                            if (tr::py::asInt(tr::py::item(e.first.get(), 0)) == m) return true;
                    return false;
                };
                do ++mission; while (clientUses(mission));
                const std::string revision = "rasaedit_test";

                // Client texts: new missiontextlanguage ids after every language's largest.
                auto copyOf = [&](const std::string& module) {
                    return tr::py::deepCopy(std::shared_ptr<tr::py::Object>(&const_cast<tr::py::Object&>(data.module(module)), [](tr::py::Object*) {}));
                };
                tr::py::Ref convGlobals = copyOf(conv), objGlobals = copyOf(objectives), objConvGlobals = copyOf(objConv),
                            textGlobals = copyOf(textModule);
                auto lookupOf = [](tr::py::Ref& globals) -> tr::py::Object& {
                    return *const_cast<tr::py::Object*>(tr::py::dictGet(globals.get(), "lookup"));
                };
                int64_t next = 0;
                for (const std::string& module : data.moduleNames())
                    if (module.size() > 20 && module.compare(module.size() - 20, 20, ".missiontextlanguage") == 0)
                        for (const auto& e : data.global(module, "lookup")->entries) next = std::max(next, tr::py::asInt(tr::py::item(e.first.get(), 0)));
                ++next;
                const int64_t firstText = next;
                auto newText = [&](const std::string& text) {
                    const int64_t id = next++;
                    for (int64_t g : {1, 2})
                        tr::py::dictPut(lookupOf(textGlobals), tr::py::makeTuple({tr::py::makeInt(id), tr::py::makeInt(g)}),
                                        tr::py::makeList({tr::py::makeText(text)}));
                    return id;
                };
                const std::string receiverName = data.creatureName(int32_t(database->creature(int32_t(receiver))->nameId));
                const std::string giverName = data.creatureName(int32_t(database->creature(int32_t(giver))->nameId));
                const int64_t nameText = newText("RasaEdit Test: A Word with " + receiverName);
                const int64_t logText = newText("Speak with " + receiverName + ".");
                const int64_t offerText = newText("This mission was made in RasaEdit, not shipped with the game. " + receiverName +
                                                  " is expecting you - go and have a word.\n\nThis second paragraph checks that long mission "
                                                  "text wraps in the game's window as it does in the editor.");
                const int64_t finishText = newText("So RasaEdit sent you. Good work, recruit - the test mission is complete.");
                const int64_t reminderText = newText(receiverName + " is still waiting for you.");
                const int64_t objectiveName = newText("Talk to " + receiverName);
                const int64_t objectiveBody = newText("Find " + receiverName + " and speak with him. (" + giverName + " gave you this test.)");
                const int64_t completionText = newText("RasaEdit test: you found me. That completes your objective - talk to me again "
                                                       "to hand the mission in.");
                auto key = [](std::initializer_list<int64_t> parts) {
                    std::vector<tr::py::Ref> items;
                    for (int64_t p : parts) items.push_back(tr::py::makeInt(p));
                    return tr::py::makeTuple(items);
                };
                for (const auto& [type, text] : std::vector<std::pair<int64_t, int64_t>>{{1, nameText}, {2, logText}, {3, offerText},
                                                                                        {4, finishText}, {6, reminderText}})
                    tr::py::dictPut(lookupOf(convGlobals), key({mission, type}), tr::py::makeList({tr::py::makeInt(text)}));
                tr::py::dictPut(lookupOf(objGlobals), key({mission, 1}),
                                tr::py::makeList({tr::py::makeTuple({tr::py::makeInt(objectiveName), tr::py::makeInt(objectiveBody),
                                                                     std::make_shared<tr::py::Object>(), std::make_shared<tr::py::Object>(), std::make_shared<tr::py::Object>()})}));
                tr::py::dictPut(lookupOf(objConvGlobals), key({mission, 1, package, 1, 1}), tr::py::makeList({tr::py::makeInt(completionText)}));

                // World database rows, each table's columns set by name (nullable columns left NULL).
                std::vector<DbTable> after = before;
                auto add = [&](DbTable& t, const std::vector<std::pair<const char*, int64_t>>& values, const char* comment) {
                    std::vector<DbValue> row(t.columns.size());
                    row[t.column("mission_id")] = DbValue::integer(mission);
                    row[t.column("content_revision")] = DbValue::text(revision);
                    if (t.column("comment") >= 0) row[t.column("comment")] = DbValue::text(comment);
                    for (const auto& [column, value] : values) {
                        if (t.column(column) < 0) throw std::runtime_error(t.name + " has no column " + column);
                        row[t.column(column)] = DbValue::integer(value);
                    }
                    for (size_t c = 0; c < row.size(); ++c)
                        if (row[c].isNull() && !t.nullable[c]) throw std::runtime_error(t.name + "." + t.columns[c] + " left empty");
                    t.rows.push_back(std::move(row));
                };
                add(after[0], {{"abandonment_policy", 1}, {"category_id", 1}, {"client_name_text_id", nameText}, {"enabled", 1},
                               {"giver_id", giver}, {"group_type", 1}, {"level", 1}, {"radio_completeable", 0}, {"receiver_id", receiver},
                               {"requirement", 2}, {"shareable", 0}}, "RasaEdit in-game test mission");
                add(after[1], {{"objective_id", 1}, {"requirement", 1}, {"client_name_text_id", objectiveName},
                               {"client_body_text_id", objectiveBody}, {"ordinal", 0}, {"initial_state", 1}, {"is_required", 1}},
                    "Talk to the receiver");
                add(after[2], {{"objective_id", 1}, {"transition_id", 1}, {"requirement", 1}, {"sequence", 1}, {"from_state", 1}, {"to_state", 2}},
                    "Objective 1 transition 1");
                add(after[3], {{"objective_id", 1}, {"transition_id", 1}, {"trigger_id", 1}, {"requirement", 1}, {"kind", 1}, {"sequence", 1},
                               {"npc_package_id", package}, {"player_flag_id", 1}}, "Talk to the receiver");
                add(after[5], {{"objective_id", 1}, {"transition_id", 1}, {"action_id", 1}, {"kind", 4}, {"requirement", 1}, {"reward_id", 1},
                               {"sequence", 1}}, "Grant the reward");
                add(after[4], {{"reward_id", 1}, {"requirement", 1}, {"experience", 100}, {"credits", 50}, {"prestige", 0}, {"selection_count", 0}},
                    "RasaEdit test reward");

                // The editor's server checks on the new content, before anything is written.
                std::vector<DbTable> checked;
                for (const char* name : {"mission_channel_policy", "mission_repeat_policy", "mission_prerequisite", "mission_indicator",
                                         "mission_reward_item", "mission_spawn_group", "mission_spawn", "mission_scenario", "mission_scenario_step",
                                         "mission_area", "mission_scene_binding"})
                    if (database->hasTable(name)) checked.push_back(database->loadTable(name));
                std::map<std::string, const DbTable*> byName;
                for (const DbTable& t : checked) byName[t.name] = &t;
                for (const DbTable& t : after) byName[t.name] = &t;
                const MissionValidationResult v = validateMissionContent(byName, MissionReferences::load(*database));
                size_t own = 0;
                for (const MissionDiagnostic& d : v.diagnostics)
                    if (d.missionId == mission) {
                        ++own;
                        std::printf("  new mission %s: %s\n", d.code.c_str(), d.message.c_str());
                    }
                std::printf("new mission %lld: server checks - %zu enabled, %zu diagnostics of its own, start-up %s, readiness %s\n",
                            static_cast<long long>(mission), v.enabledMissions, own, v.startupFails ? "FAILS" : "ok", v.blocksReadiness ? "BLOCKED" : "ok");
                if (own || v.startupFails) throw std::runtime_error("the new mission does not pass the server's checks; nothing written");

                // Keep a copy, then write the database and the text patch.
                std::error_code ec;
                const fs::path dbPath = fs::u8path(database->path());
                fs::path dbKeep = dbPath;
                dbKeep += ".before-newmission";
                fs::copy_file(dbPath, dbKeep, fs::copy_options::overwrite_existing, ec);
                if (ec) throw std::runtime_error("cannot keep " + dbKeep.string() + ": " + ec.message());

                std::vector<std::pair<const DbTable*, const DbTable*>> pairs;
                for (size_t k = 0; k < before.size(); ++k) pairs.emplace_back(&before[k], &after[k]);
                WorldDatabase::SaveSummary summary;
                std::string error;
                if (!database->saveTables(pairs, summary, error)) throw std::runtime_error("database save failed: " + error);

                std::string registered;
                const std::string patch = writeTestTextPatch(
                    data, argv[1], {{conv, convGlobals}, {objectives, objGlobals}, {objConv, objConvGlobals}, {textModule, textGlobals}}, "newmission",
                    registered);
                tr::GameData check(std::vector<std::string>{patch, data.path()});
                const tr::py::Object* nameEntry = tr::py::dictGetTuple(check.global(conv, "lookup"), {mission, 1});
                const std::string readName = nameEntry ? check.missionText(int32_t(tr::py::asInt(tr::py::item(nameEntry, 0))), 1) : std::string();
                const bool conversationBack = tr::py::dictGetTuple(check.global(objConv, "lookup"), {mission, 1, package, 1, 1}) != nullptr;
                tr::ZipArchive written(patch);
                bool stored = true;
                for (const tr::ZipEntry& e : written.entries()) stored = stored && e.method == 0;

                // Read the database back and check again, as the server will at start-up.
                WorldDatabase reread(database->path());
                std::vector<DbTable> reloaded;
                size_t rows = 0;
                for (const char* name : tableNames) {
                    reloaded.push_back(reread.loadTable(name));
                    for (const auto& row : reloaded.back().rows) rows += row[reloaded.back().column("mission_id")].asInt() == mission;
                }
                for (const DbTable& t : reloaded) byName[t.name] = &t;
                const MissionValidationResult again = validateMissionContent(byName, MissionReferences::load(reread));
                std::printf("new mission %lld (%s), giver %s (%lld), receiver %s (%lld, package %lld): %zu rows in the database, %d inserted; "
                            "client name read back \"%s\", objective conversation %s, all entries stored %s, texts %lld-%lld; after reload %zu "
                            "enabled, start-up %s, readiness %s; kept %s; texts in %s%s%s\n",
                            static_cast<long long>(mission), revision.c_str(), giverName.c_str(), static_cast<long long>(giver), receiverName.c_str(),
                            static_cast<long long>(receiver), static_cast<long long>(package), rows, summary.inserted, readName.c_str(),
                            conversationBack ? "yes" : "MISSING", stored ? "yes" : "NO", static_cast<long long>(firstText),
                            static_cast<long long>(next - 1), again.enabledMissions, again.startupFails ? "FAILS" : "ok",
                            again.blocksReadiness ? "BLOCKED" : "ok", dbKeep.string().c_str(), patch.c_str(), registered.empty() ? "" : "; ", registered.c_str());
            } catch (const std::exception& e) {
                std::printf("in-game new mission FAILED: %s\n", e.what());
            }
            return 0;
        }
        // RASA_SKYFADETEST=1 (Concordia with RASA_DB): walk into Ranja Cavern at the mouth (the in-game positions where the region
        // switched) and print the sky weights and hemisphere light every 0.5 s - the 4 s cross-fade (SceneView::skyTransitions).
        if (envValue("RASA_SKYFADETEST")) {
            const ViewCamera saved = scene.camera();
            auto hemi = [&] {
                const SceneLighting l = scene.lighting();
                return 0.3f * l.hemiTop.x + 0.59f * l.hemiTop.y + 0.11f * l.hemiTop.z;
            };
            auto weights = [&] {
                std::string out;
                for (const SceneView::SkyWeight& w : scene.skyWeights())
                    out += std::string(out.empty() ? "" : " + ") + scene.skies()[w.index].name + " x" + std::to_string(w.weight).substr(0, 4);
                return out;
            };
            scene.camera().position = tr::Vec3{-489.92090f, 213.91177f, -405.16742f};
            for (int k = 0; k < 3; ++k) scene.advanceLights(0.1f);
            std::printf("sky fade test: outside, hemi top %.3f, %s\n", hemi(), weights().c_str());
            scene.camera().position = tr::Vec3{-475.07239f, 214.95740f, -403.85135f};
            for (int k = 0; k <= 10; ++k) {
                scene.advanceLights(k == 0 ? 0.0f : 0.5f);
                std::printf("  inside %.1f s: hemi top %.3f, %s\n", 0.5f * k, hemi(), weights().c_str());
            }
            // Walk out, and back in half way through that fade: the outdoor sky (fading in, at 0.5) fades out from where it is, the
            // cave sky (fading out) is dropped and fades in again from 0 - as FUN_00822ac0 / FUN_008238d0 do.
            scene.camera().position = tr::Vec3{-489.92090f, 213.91177f, -405.16742f};
            scene.advanceLights(0.0f);
            for (int k = 0; k < 4; ++k) scene.advanceLights(0.5f);
            std::printf("  out again, 2 s: %s\n", weights().c_str());
            scene.camera().position = tr::Vec3{-475.07239f, 214.95740f, -403.85135f};
            scene.advanceLights(0.0f);
            std::printf("  back in: %s\n", weights().c_str());
            scene.advanceLights(1.0f);
            std::printf("  1 s later: %s\n", weights().c_str());
            scene.camera() = saved;
        }
        // RASA_PROFILE=<frames>: the editor's per-frame work at this camera (Editor: loadPending(0.010); ViewportPanel::render:
        // advanceParticles, advanceLights, queueDraws, record + submit) for that many 60 Hz frames, the camera turning 0.5 degrees
        // per frame as when looking around; per section the mean and worst time and the frames that took over twice the median.
        // RASA_MAPROUNDTRIP=1: every map under <game root>/data/maps read and written back (tr::writeMap) must be byte-identical.
        if (envValue("RASA_MAPROUNDTRIP")) {
            size_t maps = 0, identical = 0;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                for (const auto& file : std::filesystem::directory_iterator(dir.path(), ec)) {
                    if (tr::toLowerAscii(file.path().extension().string()) != ".map") continue;
                    ++maps;
                    try {
                        const tr::Bytes original = tr::readFile(file.path().string());
                        const tr::Bytes written = tr::writeMap(tr::readMap(original));
                        if (written == original) ++identical;
                        else {
                            size_t at = 0;
                            while (at < written.size() && at < original.size() && written[at] == original[at]) ++at;
                            std::printf("map round trip DIFFERS: %s (sizes %zu / %zu, first difference at %zu)\n", file.path().filename().string().c_str(),
                                        original.size(), written.size(), at);
                        }
                    } catch (const std::exception& e) {
                        std::printf("map round trip FAILED: %s: %s\n", file.path().filename().string().c_str(), e.what());
                    }
                }
            }
            std::printf("map round trip: %zu of %zu maps byte-identical\n", identical, maps);
        }
        // RASA_TERRAINROUNDTRIP=1: every map folder's t*_terrain.glm read (readTerrain, readTextureLayers) and written back - the .thd,
        // the patches and the texlayers.tab from the parsed data, every other entry as read, original timestamps - must give the
        // archive byte for byte (buildGlmArchive).
        if (envValue("RASA_TERRAINROUNDTRIP")) {
            size_t archives = 0, identical = 0, patches = 0, absent = 0;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                for (const auto& file : std::filesystem::directory_iterator(dir.path(), ec)) {
                    const std::string fileName = tr::toLowerAscii(file.path().filename().string());
                    if (fileName.size() != 21 || fileName[0] != 't' || fileName.substr(9) != "_terrain.glm") continue;
                    ++archives;
                    try {
                        const tr::Bytes original = tr::readFile(file.path().string());
                        tr::GlmArchive glm(file.path().string());
                        const tr::Terrain terrain = tr::readTerrain(glm);
                        const std::vector<tr::TextureLayer> layers = tr::readTextureLayers(glm);
                        const uint32_t layerVersion = tr::readTextureLayersVersion(glm);
                        std::vector<tr::GlmSource> files = tr::terrainArchiveFiles(terrain);
                        for (const uint8_t p : terrain.patchPresent) (p ? patches : absent) += 1;
                        std::set<std::string> written;
                        for (const tr::GlmSource& f : files) written.insert(tr::toLowerAscii(f.name));
                        size_t entryDiffs = 0;
                        for (const tr::GlmEntry& e : glm.entries()) {
                            const std::string lower = tr::toLowerAscii(e.name);
                            const bool layerFile = lower == tr::toLowerAscii(terrain.prefix) + "_texlayers.tab";
                            if (written.count(lower)) {
                                for (tr::GlmSource& f : files)
                                    if (tr::toLowerAscii(f.name) == lower) {
                                        f.timestamp = e.timestamp;
                                        if (f.data != glm.read(e)) ++entryDiffs;
                                    }
                            } else {
                                tr::GlmSource f{e.name, layerFile ? tr::writeTextureLayers(layers, layerVersion) : glm.read(e), e.flags != 0,
                                                e.timestamp};
                                if (layerFile && f.data != glm.read(e)) ++entryDiffs;
                                files.push_back(std::move(f));
                            }
                        }
                        if (files.size() != glm.entries().size()) ++entryDiffs;
                        const tr::Bytes rebuilt = tr::buildGlmArchive(std::move(files));
                        if (rebuilt == original && entryDiffs == 0) ++identical;
                        else {
                            size_t at = 0;
                            while (at < rebuilt.size() && at < original.size() && rebuilt[at] == original[at]) ++at;
                            std::printf("terrain round trip DIFFERS: %s (%zu entries differ, sizes %zu / %zu, first byte difference at %zu)\n",
                                        file.path().string().c_str(), entryDiffs, original.size(), rebuilt.size(), at);
                        }
                    } catch (const std::exception& e) {
                        std::printf("terrain round trip FAILED: %s: %s\n", file.path().string().c_str(), e.what());
                    }
                }
            }
            std::printf("terrain round trip: %zu of %zu archives byte-identical (%zu patches, %zu absent)\n", identical, archives, patches, absent);
        }
        // RASA_PAINTTEST=<map> (or 1 = adv_bootcamp): the terrain brush's arithmetic (TerrainPaint.h) on the map's own samples, read from
        // its archive (nothing written). Every existing sample (every 3rd) is painted with a layer it has and one it lacks at amounts 1 /
        // 0.5 / 0.1 and erased at 0.5 / 1; the game's relative opacities of the result (tr::slotRelativeOpacity) must follow: painted layer c + a (1 - c),
        // the sample's total relative opacity kept, amount 1 = that layer alone, erase 1 = the layer gone where others are painted. Then dabs on a
        // copy of the terrain: only samples within the radius change, the reported rectangle holds them, palette compaction keeps samples.
        if (const char* test = envValue("RASA_PAINTTEST")) {
            const std::string target = std::string(test) == "1" ? "adv_bootcamp" : std::string(test);
            tr::GlmArchive glm(assets.terrainArchivePath(target));
            tr::Terrain terrain = tr::readTerrain(glm);
            const size_t layerCount = tr::readTextureLayers(glm).size();
            const auto relativeOpacityOf = [](const tr::TerrainSample& s, int layer) {
                int c = 0;
                for (int k = 0; k < 4; ++k)
                    if (tr::sampleLayer(s, k).channelId == layer) { c = tr::slotRelativeOpacity(s, k); break; }
                return c;
            };
            const auto totalOf = [](const tr::TerrainSample& s) {
                int t = 0;
                std::set<int> seen;
                for (int k = 0; k < 4; ++k) {
                    const int layer = tr::sampleLayer(s, k).channelId;
                    if (layer && seen.insert(layer).second) t += tr::slotRelativeOpacity(s, k);
                }
                return t;
            };
            size_t tested = 0, paintBad = 0, totalBad = 0, fullBad = 0, eraseBad = 0, flagsBad = 0, brushBad = 0;
            int worstPaint = 0, worstTotal = 0;
            uint32_t rng = 12345;
            const uint32_t rows = terrain.boundedRows(), columns = terrain.boundedColumns();
            for (uint32_t row = 0; row < rows; row += 3)
                for (uint32_t column = 0; column < columns; column += 3) {
                    if (!terrain.hasData(row, column)) continue;
                    const tr::TerrainSample s = terrain.sampleAt(row, column);
                    const std::vector<LayerRelativeOpacity> cov = sampleRelativeOpacities(s);
                    rng = rng * 1664525u + 1013904223u;
                    const int other = int(1 + (rng >> 8) % std::max<size_t>(layerCount, 1));
                    std::vector<int> layers{other};
                    if (!cov.empty()) layers.push_back(cov[(rng >> 20) % cov.size()].layer);
                    const int before = totalOf(s);
                    for (int layer : layers)
                        for (float a : {1.0f, 0.5f, 0.1f}) {
                            ++tested;
                            const tr::TerrainSample p = paintTerrainSample(s, layer, a, false);
                            if (p.word != s.word || p.gameLayer1 != s.gameLayer1 || p.gameLayer2 != s.gameLayer2) ++flagsBad;
                            const float c = relativeOpacityOf(s, layer) / 255.0f;
                            const int expected = int(std::lround((c + a * (1.0f - c)) * 255.0f)), got = relativeOpacityOf(p, layer);
                            const int after = totalOf(p);
                            const int expectedTotal = before >= 254 ? 255 : int(std::lround(before / 255.0f * (1.0f - a) * 255.0f + a * 255.0f));
                            worstPaint = std::max(worstPaint, std::abs(got - expected));
                            worstTotal = std::max(worstTotal, std::abs(after - expectedTotal));
                            if (std::abs(got - expected) > 3 && ++paintBad <= 6) {
                                std::printf("  paint %d x %.1f: expected %d, got %d;", layer, a, expected, got);
                                for (int k = 0; k < 4; ++k) std::printf(" (%d %d)", tr::sampleLayer(s, k).channelId, tr::sampleLayer(s, k).opacity);
                                std::printf(" ->");
                                for (int k = 0; k < 4; ++k) std::printf(" (%d %d)", tr::sampleLayer(p, k).channelId, tr::sampleLayer(p, k).opacity);
                                std::puts("");
                            }
                            if (std::abs(after - expectedTotal) > 4) ++totalBad;
                            if (a == 1.0f && (got < 254 || after - got > 1)) ++fullBad;
                        }
                    if (!cov.empty() && cov.size() > 1) {
                        const int layer = cov[0].layer;
                        ++tested;
                        const tr::TerrainSample e1 = paintTerrainSample(s, layer, 1.0f, true);
                        if (relativeOpacityOf(e1, layer) > 1 || std::abs(totalOf(e1) - before) > 4) ++eraseBad;
                        const tr::TerrainSample e5 = paintTerrainSample(s, layer, 0.5f, true);
                        const int expected = int(std::lround(relativeOpacityOf(s, layer) * 0.5f));
                        if (std::abs(relativeOpacityOf(e5, layer) - expected) > 3 || std::abs(totalOf(e5) - before) > 4) ++eraseBad;
                    }
                    // A brush sample of two or three layers (the lowest at 255, the others random): amount 1 = that sample exactly; 0.5 =
                    // halfway for every layer when the sample and the brush hold four layers at most between them; erase 1 = the brush's
                    // layers gone where the sample has others.
                    if (layerCount >= 3) {
                        TerrainBrush multi;
                        const int n = 2 + int((rng >> 4) % 2);
                        std::vector<int> picked;
                        for (int k = 0; k < n; ++k) {
                            int l = int(1 + (rng >> (6 + 3 * k)) % layerCount);
                            while (std::find(picked.begin(), picked.end(), l) != picked.end()) l = l % int(layerCount) + 1;
                            picked.push_back(l);
                        }
                        const int lowest = *std::min_element(picked.begin(), picked.end());
                        for (int k = 0; k < n; ++k)
                            brushSlot(multi, k) = BrushLayer{picked[size_t(k)], uint8_t(picked[size_t(k)] == lowest ? 255 : 40 + (rng >> (12 + 2 * k)) % 200)};
                        const std::vector<LayerRelativeOpacity> want = brushRelativeOpacities(multi);
                        ++tested;
                        const tr::TerrainSample p1 = paintTerrainSample(s, want, 1.0f, false);
                        int sum = 0;
                        bool bad = false;
                        for (const LayerRelativeOpacity& w : want) {
                            const int got = relativeOpacityOf(p1, w.layer), expected = int(std::lround(w.relativeOpacity * 255.0f));
                            sum += got;
                            if (std::abs(got - expected) > 3) bad = true;
                        }
                        if (bad || std::abs(totalOf(p1) - sum) > 1 || p1.word != s.word) ++brushBad;
                        std::set<int> both;
                        for (const LayerRelativeOpacity& c : cov) both.insert(c.layer);
                        for (const LayerRelativeOpacity& w : want) both.insert(w.layer);
                        if (both.size() <= 4) {
                            ++tested;
                            const tr::TerrainSample p5 = paintTerrainSample(s, want, 0.5f, false);
                            for (int l : both) {
                                float t = 0;
                                for (const LayerRelativeOpacity& w : want)
                                    if (w.layer == l) t = w.relativeOpacity;
                                const float c = relativeOpacityOf(s, l) / 255.0f;
                                if (std::abs(relativeOpacityOf(p5, l) - int(std::lround((c + 0.5f * (t - c)) * 255.0f))) > 4) {
                                    ++brushBad;
                                    break;
                                }
                            }
                        }
                        bool others = false;
                        for (const LayerRelativeOpacity& c : cov)
                            if (std::find(picked.begin(), picked.end(), c.layer) == picked.end()) others = true;
                        if (others) {
                            ++tested;
                            const tr::TerrainSample e = paintTerrainSample(s, want, 1.0f, true);
                            bool left = false;
                            for (int l : picked)
                                if (relativeOpacityOf(e, l) > 1) left = true;
                            if (left || std::abs(totalOf(e) - before) > 4) ++brushBad;
                        }
                    }
                }
            std::printf("paint test %s: %zu cases; painted relative opacity off by > 3/255: %zu (worst %d), total relative opacity off by > 4/255: %zu (worst %d), "
                        "amount 1 not alone: %zu, erase wrong: %zu, flags / height changed: %zu, multi-layer brush wrong: %zu\n",
                        target.c_str(), tested, paintBad, worstPaint, totalBad, worstTotal, fullBad, eraseBad, flagsBad, brushBad);
            // Dabs on a copy.
            tr::Terrain copy = terrain;
            TerrainBrush brush;
            brush.slot0 = BrushLayer{int(std::min<size_t>(layerCount, 3)), 255};
            brush.radius = 9.5f;
            brush.strength = 0.8f;
            brush.hardness = 0.3f;
            const float cx = copy.worldX(columns / 2) + 0.3f, cz = copy.worldZ(rows / 2) - 0.2f;
            std::set<size_t> touched;
            const TerrainSampleRect rect = paintTerrainDab(copy, brush, cx, cz, [&](size_t n) { touched.insert(n); });
            size_t changed = 0, outside = 0, outsideRect = 0;
            for (uint32_t row = 0; row < copy.rows; ++row)
                for (uint32_t column = 0; column < copy.columns; ++column) {
                    const tr::TerrainSample a = terrain.sampleAt(row, column), b = copy.sampleAt(row, column);
                    if (std::memcmp(&a, &b, sizeof a) == 0) continue;
                    ++changed;
                    const float dx = copy.worldX(column) - cx, dz = copy.worldZ(row) - cz;
                    if (dx * dx + dz * dz >= brush.radius * brush.radius) ++outside;
                    if (row < rect.row0 || row > rect.row1 || column < rect.col0 || column > rect.col1) ++outsideRect;
                }
            const std::vector<tr::TerrainSample> beforeCompact = copy.allSamples();
            size_t paletteBefore = 0, paletteAfter = 0;
            for (size_t n : touched) paletteBefore += copy.patches[n].palette.size();
            for (size_t n : touched) compactTerrainPatchPalette(copy.patches[n]);
            for (size_t n : touched) paletteAfter += copy.patches[n].palette.size();
            const std::vector<tr::TerrainSample> afterCompact = copy.allSamples();
            const bool compactSame = beforeCompact.size() == afterCompact.size() &&
                                     std::memcmp(beforeCompact.data(), afterCompact.data(), beforeCompact.size() * sizeof(tr::TerrainSample)) == 0;
            std::printf("paint dab: %zu samples changed in %zu patch(es), %zu outside the radius, %zu outside the rectangle; palette %zu -> %zu "
                        "entries, samples %s\n",
                        changed, touched.size(), outside, outsideRect, paletteBefore, paletteAfter, compactSame ? "unchanged" : "CHANGED");
            const bool pass = paintBad == 0 && totalBad == 0 && fullBad == 0 && eraseBad == 0 && flagsBad == 0 && brushBad == 0 && changed > 200 &&
                              outside == 0 && outsideRect == 0 && compactSame;
            std::printf("paint test %s\n", pass ? "PASS" : "FAIL");
            return pass ? 0 : 1;
        }
        // RASA_TERRAINLAYERTEST=<map>[,<source map>] (or 1): (1) every map's texlayers.tab and tribbleset.tab parsed and written back
        // (parseTextureLayers / writeTextureLayers, parseTribbleSetBlocks / writeTribbleSetBlocks) must equal the files; (2) on <map>
        // (default adv_bootcamp): a layer copied from <source map> (default adv_foreas_concordia_wilderness; its first layer with clutter
        // sets) with its clutter, two painted layers swapped and an unpainted one deleted (samples renumbered), written to a scratch
        // archive in the temp folder (never the game's) and read back: every painted sample slot must still name the same layer.
        if (const char* test = envValue("RASA_TERRAINLAYERTEST")) {
            std::string target = "adv_bootcamp", source = "adv_foreas_concordia_wilderness";
            const std::string arg = test;
            if (arg != "1") {
                const size_t comma = arg.find(',');
                target = arg.substr(0, comma);
                if (comma != std::string::npos) source = arg.substr(comma + 1);
            }
            const TerrainPalette palette = scanTerrainPalette(assets, assets.mapNames());
            size_t layerFiles = 0, layerSame = 0, setFiles = 0, setSame = 0, setBlocks = 0, setBlocksSame = 0;
            for (const TerrainMapLayers& m : palette.maps) {
                tr::GlmArchive glm(assets.terrainArchivePath(m.map));
                for (const tr::GlmEntry& e : glm.entries()) {
                    const std::string lower = tr::toLowerAscii(e.name);
                    if (lower.size() > 14 && lower.compare(lower.size() - 14, 14, "_texlayers.tab") == 0) {
                        ++layerFiles;
                        const tr::Bytes data = glm.read(e);
                        uint32_t version = 0;
                        const std::vector<tr::TextureLayer> layers = tr::parseTextureLayers(data, &version);
                        if (tr::writeTextureLayers(layers, version) == data) ++layerSame;
                        else std::printf("  texlayers.tab DIFFERS on %s\n", m.map.c_str());
                    } else if (lower.size() > 15 && lower.compare(lower.size() - 15, 15, "_tribbleset.tab") == 0) {
                        ++setFiles;
                        const tr::Bytes data = glm.read(e);
                        uint32_t version = 0;
                        const std::vector<tr::TribbleSetBlock> sets = tr::parseTribbleSetBlocks(data, &version);
                        if (tr::writeTribbleSetBlocks(sets, version) == data && tr::parseTribbleSets(data).size() == sets.size()) ++setSame;
                        else std::printf("  tribbleset.tab DIFFERS on %s\n", m.map.c_str());
                        // Each set read and written again from its parsed form (writeTribbleSetBlock, as an edited set is saved).
                        for (const tr::TribbleSetBlock& b : sets) {
                            ++setBlocks;
                            if (tr::writeTribbleSetBlock(tr::parseTribbleSetBlock(b)).raw == b.raw) ++setBlocksSame;
                            else std::printf("  clutter set \"%s\" on %s rewrites differently\n", b.name.c_str(), m.map.c_str());
                        }
                    }
                }
            }
            std::printf("terrain layer files: texlayers.tab %zu / %zu, tribbleset.tab %zu / %zu written back byte-identical; palette %zu maps, "
                        "%zu textures, %zu errors\n",
                        layerSame, layerFiles, setSame, setFiles, palette.maps.size(), palette.textures.size(), palette.errors.size());
            for (const std::string& e : palette.errors) std::printf("  palette error: %s\n", e.c_str());
            std::printf("clutter sets rewritten from their parsed form: %zu / %zu byte-identical\n", setBlocksSame, setBlocks);

            const auto mapIndex = [&](const std::string& name) {
                for (size_t k = 0; k < palette.maps.size(); ++k)
                    if (tr::toLowerAscii(palette.maps[k].map) == tr::toLowerAscii(name)) return int(k);
                return -1;
            };
            const int ti = mapIndex(target), si = mapIndex(source);
            if (ti < 0 || si < 0) std::printf("terrain layer edit test: map not found\n");
            else {
                tr::GlmArchive glm(assets.terrainArchivePath(target));
                tr::Terrain terrain = tr::readTerrain(glm);
                std::vector<tr::TextureLayer> layers = palette.maps[size_t(ti)].layers;
                std::vector<tr::TribbleSetBlock> sets = palette.maps[size_t(ti)].tribbleSets;
                const std::vector<tr::TextureLayer> before = layers;
                const tr::Terrain beforeTerrain = terrain;
                std::vector<uint64_t> use(layers.size(), 0);
                for (const tr::TerrainSample& sm : terrain.allSamples())
                    for (int slot = 0; slot < 4; ++slot) {
                        const tr::TextureLayerInfo& b = tr::sampleLayer(sm, slot);
                        if (b.opacity > 0 && b.channelId >= 1 && b.channelId <= use.size()) ++use[b.channelId - 1];
                    }
                const TerrainMapLayers& from = palette.maps[size_t(si)];
                size_t fromLayer = 0;
                while (fromLayer < from.layers.size() && from.layers[fromLayer].tribbleSets.empty()) ++fromLayer;
                if (fromLayer == from.layers.size()) fromLayer = 0;
                std::vector<std::string> notes;
                layers.push_back(copyLayerClutter(from.layers[fromLayer], from.tribbleSets, from.map, sets, notes));
                for (const std::string& n : notes) std::printf("  %s\n", n.c_str());
                std::vector<size_t> origin(layers.size());                   // new position -> position in `before` (SIZE_MAX: added)
                for (size_t k = 0; k < origin.size(); ++k) origin[k] = k < before.size() ? k : SIZE_MAX;
                std::vector<size_t> painted;
                for (size_t k = 0; k < use.size(); ++k)
                    if (use[k] > 0) painted.push_back(k);
                if (painted.size() >= 2) {
                    const size_t a = painted[0], b = painted[1];
                    std::vector<uint8_t> map(layers.size() + 1);
                    for (size_t k = 0; k < map.size(); ++k) map[k] = uint8_t(k);
                    map[a + 1] = uint8_t(b + 1), map[b + 1] = uint8_t(a + 1);
                    tr::remapTerrainLayers(terrain, map);
                    std::swap(layers[a], layers[b]);
                    std::swap(origin[a], origin[b]);
                }
                size_t deleted = SIZE_MAX;
                for (size_t k = 0; k < use.size() && deleted == SIZE_MAX; ++k)
                    if (use[k] == 0) deleted = k;
                if (deleted != SIZE_MAX) {
                    std::vector<uint8_t> del(layers.size() + 1);
                    for (size_t k = 0; k < del.size(); ++k) del[k] = k == deleted + 1 ? 0 : k > deleted + 1 ? uint8_t(k - 1) : uint8_t(k);
                    tr::remapTerrainLayers(terrain, del);
                    layers.erase(layers.begin() + std::ptrdiff_t(deleted));
                    origin.erase(origin.begin() + std::ptrdiff_t(deleted));
                }
                const uint32_t version = textureLayersVersionFor(layers, palette.maps[size_t(ti)].layersVersion);
                const std::string out = (std::filesystem::temp_directory_path() / "rasaedit_terrainlayer_test.glm").string();
                tr::writeGlmArchive(out, terrainArchiveWithLayers(glm, terrain, true, layers, version, sets, 1));
                size_t slotsChecked = 0, slotsWrong = 0;
                bool setsOk = false, countOk = false, addedOk = false;
                {
                    tr::GlmArchive check(out);
                    const std::vector<tr::TextureLayer> readLayers = tr::readTextureLayers(check);
                    const std::vector<tr::TribbleSet> readSets = tr::readTribbleSets(check);
                    const tr::Terrain readTerrain = tr::readTerrain(check);
                    for (size_t k = 0; k < readTerrain.sampleCount(); ++k)
                        for (int slot = 0; slot < 4; ++slot) {
                            const tr::TerrainSample wasSample = beforeTerrain.sampleAtIndex(k), nowSample = readTerrain.sampleAtIndex(k);
                            const tr::TextureLayerInfo& was = tr::sampleLayer(wasSample, slot);
                            const tr::TextureLayerInfo& now = tr::sampleLayer(nowSample, slot);
                            if (was.opacity == 0 || was.channelId == 0 || was.channelId > before.size()) continue;
                            ++slotsChecked;
                            if (now.channelId == 0 || now.channelId > readLayers.size() || now.opacity != was.opacity ||
                                origin[now.channelId - 1] != size_t(was.channelId - 1) ||
                                readLayers[now.channelId - 1].textureName != before[was.channelId - 1].textureName)
                                ++slotsWrong;
                        }
                    setsOk = readSets.size() == sets.size();
                    for (const std::string& name : readLayers.back().tribbleSets)
                        setsOk = setsOk && std::any_of(readSets.begin(), readSets.end(), [&](const tr::TribbleSet& t) { return t.name == name; });
                    countOk = readLayers.size() == layers.size();
                    addedOk = readLayers.back().textureName == from.layers[fromLayer].textureName;
                }
                const bool ok = slotsWrong == 0 && slotsChecked > 0 && setsOk && countOk && addedOk;
                const std::string swapped = painted.size() >= 2 ? std::to_string(painted[0] + 1) + " / " + std::to_string(painted[1] + 1) : "none";
                const std::string removed = deleted != SIZE_MAX ? std::to_string(deleted + 1) : "none";
                std::printf("terrain layer edit test %s: %s %zu -> %zu layers (added \"%s\" from %s, swapped %s, deleted %s), %zu painted sample "
                            "slots checked, %zu wrong, %zu clutter sets (%s), version %u\n",
                            ok ? "PASS" : "FAIL", target.c_str(), before.size(), layers.size(), from.layers[fromLayer].name.c_str(), source.c_str(),
                            swapped.c_str(), removed.c_str(), slotsChecked, slotsWrong, sets.size(), setsOk ? "named sets present" : "MISSING", version);
                std::error_code ec;
                std::filesystem::remove(out, ec);
            }
        }
        // RASA_MAPPFXSCAN=1: the .map's particle attaches (gamemap.py StaticBodyAttachParticle) over every map - how many, how their cpID
        // resolves on the entity's model: as a contact point's own id (what FUN_00625300 compares), as a connection point id, or -1.
        if (envValue("RASA_MAPPFXSCAN")) {
            size_t entities = 0, attaches = 0, rootAttaches = 0, byId = 0, byConnection = 0, missing = 0, noModel = 0, badAsset = 0;
            std::map<std::string, size_t> files;
            std::map<std::string, tr::GeoModel> geos;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                for (const auto& file : std::filesystem::directory_iterator(dir.path(), ec)) {
                    if (tr::toLowerAscii(file.path().extension().string()) != ".map") continue;
                    tr::MapFile mapFile;
                    try { mapFile = tr::readMap(tr::readFile(file.path().string())); } catch (const std::exception&) { continue; }
                    size_t mapAttaches = 0;
                    for (const tr::MapEntity& e : mapFile.entities) {
                        if (e.particles.empty()) continue;
                        ++entities;
                        std::string mesh;
                        try { mesh = data.classMeshName(e.classId); } catch (const std::exception&) {}
                        const tr::GeoModel* geo = nullptr;
                        if (!mesh.empty()) {
                            auto it = geos.find(mesh);
                            if (it == geos.end()) {
                                tr::GeoModel g;
                                try { g = tr::readGeo(assets.read(mesh)); } catch (const std::exception&) {}
                                it = geos.emplace(mesh, std::move(g)).first;
                            }
                            geo = &it->second;
                        }
                        for (const tr::MapParticle& p : e.particles) {
                            ++attaches;
                            ++mapAttaches;
                            std::string name;
                            try { name = data.stringById(p.assetId); } catch (const std::exception&) { ++badAsset; continue; }
                            ++files["'" + name + "' (string " + std::to_string(p.assetId) + ", cp " + std::to_string(p.connectionPoint) + ", type " +
                                    std::to_string(p.type) + ")"];
                            if (p.connectionPoint == -1) { ++rootAttaches; continue; }
                            if (!geo || geo->contactPoints.empty()) { ++noModel; continue; }
                            bool id = false, connection = false;
                            for (const tr::GeoContactPoint& cp : geo->contactPoints) {
                                if (int64_t(cp.id) == int64_t(p.connectionPoint)) id = true;
                                const tr::ConnectionPointName c = tr::parseConnectionPointName(cp);
                                if (c.valid && c.usage == 1 && int64_t(c.id) == int64_t(p.connectionPoint)) connection = true;
                            }
                            if (id) ++byId;
                            if (connection) ++byConnection;
                            if (!id) {
                                ++missing;
                                std::printf("map particle cp %d not an id on %s (%s, entity %llu, %s)\n", p.connectionPoint, mesh.c_str(), name.c_str(),
                                            (unsigned long long)e.entityId, file.path().filename().string().c_str());
                            }
                        }
                    }
                    if (mapAttaches) std::printf("map particles: %s %zu\n", file.path().filename().string().c_str(), mapAttaches);
                }
            }
            std::printf("map particles: %zu attaches on %zu entities; cpID -1 %zu, a contact point id %zu, a usage-1 connection point %zu, "
                        "no id match %zu, no model / points %zu, unknown asset %zu; %zu files\n", attaches, entities, rootAttaches, byId, byConnection,
                        missing, noModel, badAsset, files.size());
            for (const auto& [name, count] : files) std::printf("  %s %zu\n", name.c_str(), count);
        }
        // RASA_LIGHTSEDITTEST=1: for every map's lights.xml - tr::LightsDocument finds as many lights as readLights; moving light 0,
        // duplicating it (with its modifiers) and removing the copy read back as expected; an untouched document is byte-identical.
        if (envValue("RASA_LIGHTSEDITTEST")) {
            size_t files = 0, passed = 0, modTracksTotal = 0;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                const auto path = dir.path() / "lights.xml";
                if (!std::filesystem::exists(path, ec)) continue;
                ++files;
                try {
                    const tr::Bytes xml = tr::readFile(path.string());
                    tr::LightsDocument doc(xml);
                    const auto lights = tr::readLights(xml);
                    bool ok = doc.bytes() == xml && doc.count() == lights.size();
                    if (ok && doc.count() > 0) {
                        const size_t modsBefore = tr::readLightModifiers(xml).size();
                        const float p[3] = {lights[0].position.x + 3.0f, lights[0].position.y, lights[0].position.z - 2.0f};
                        doc.setProperty(0, "Position", tr::LightsDocument::formatVector(p, 3));
                        const auto moved = tr::readLights(doc.bytes());
                        ok = moved.size() == lights.size() && std::fabs(moved[0].position.x - p[0]) < 1e-4f && std::fabs(moved[0].position.z - p[2]) < 1e-4f;
                        const size_t copy = doc.duplicate(0, 999999999999ull, "RasaEdit copy");
                        const auto duplicated = tr::readLights(doc.bytes());
                        const auto modsCopy = tr::readLightModifiers(doc.bytes());
                        size_t copyMods = 0, origMods = 0;
                        for (const auto& m : modsCopy) {
                            if (m.lightId == 999999999999ull) ++copyMods;
                            if (m.lightId == lights[0].id && lights[0].id != 0) ++origMods;
                        }
                        ok = ok && copy == lights.size() && duplicated.size() == lights.size() + 1 && duplicated.back().name == "RasaEdit copy" &&
                             duplicated.back().id == 999999999999ull && copyMods == origMods && modsCopy.size() == modsBefore + copyMods;
                        doc.remove(copy);
                        const auto removed = tr::readLights(doc.bytes());
                        ok = ok && removed.size() == lights.size() && tr::readLightModifiers(doc.bytes()).size() == modsBefore;
                    }
                    // Modifier tracks: writing every light's tracks back unchanged is byte-identical; a key edit, an added track (on a
                    // light without one: a new <Mod>, made with its ID) and its removal read back through readLightModifiers.
                    if (ok) {
                        tr::LightsDocument mods(xml);
                        size_t tracks = 0;
                        for (size_t l = 0; l < mods.count(); ++l) {
                            const std::vector<tr::LightModTrack> t = mods.modTracks(l);
                            for (size_t k = 0; k < t.size(); ++k) mods.setModTrack(l, k, t[k]);
                            tracks += t.size();
                        }
                        ok = mods.bytes() == xml;
                        if (!ok) std::printf("  modifier tracks of %s not written back unchanged\n", dir.path().filename().string().c_str());
                        modTracksTotal += tracks;
                        size_t withTrack = SIZE_MAX, without = SIZE_MAX;
                        for (size_t l = 0; l < mods.count(); ++l) {
                            const bool hasId = std::strtoull(mods.property(l, "ID").c_str(), nullptr, 10) != 0;
                            if (hasId && !mods.modTracks(l).empty() && withTrack == SIZE_MAX) withTrack = l;
                            if (hasId && mods.modTracks(l).empty() && without == SIZE_MAX) without = l;
                        }
                        if (ok && withTrack != SIZE_MAX) {
                            tr::LightModTrack t = mods.modTracks(withTrack)[0];
                            t.keys[0].second = "0.123";
                            mods.setModTrack(withTrack, 0, t);
                            const uint64_t id = std::strtoull(mods.property(withTrack, "ID").c_str(), nullptr, 10);
                            bool found = false;
                            for (const auto& m : tr::readLightModifiers(mods.bytes()))
                                if (m.lightId == id && !m.tracks.empty() && !m.tracks[0].keys.empty()) found = std::fabs(m.tracks[0].keys[0].second - 0.123f) < 1e-6f;
                            ok = found;
                            if (!ok) std::printf("  key edit on %s not read back\n", dir.path().filename().string().c_str());
                        }
                        if (ok && without != SIZE_MAX) {
                            const size_t before = tr::readLightModifiers(mods.bytes()).size();
                            tr::LightModTrack t;
                            t.className = "IntensityModifier";
                            t.properties = {{"Enabled", "true", "bool"}, {"Intensity1", "0.5000000", "float"}, {"Intensity2", "1.0000000", "float"}};
                            t.keys = {{"0", "0"}, {"1", "1"}};
                            const tr::Bytes beforeAdd = mods.bytes();
                            ok = mods.addModTrack(without, t) && tr::readLightModifiers(mods.bytes()).size() == before + 1 && mods.modTracks(without).size() == 1 &&
                                 tr::readLights(mods.bytes()).size() == lights.size();
                            ok = ok && mods.removeModTrack(without, 0) && mods.bytes() == beforeAdd;
                            if (!ok) std::printf("  add / remove of a track on %s failed\n", dir.path().filename().string().c_str());
                        }
                    }
                    if (ok) ++passed;
                    else std::printf("lights edit test FAILED: %s\n", dir.path().filename().string().c_str());
                } catch (const std::exception& e) {
                    std::printf("lights edit test ERROR: %s: %s\n", dir.path().filename().string().c_str(), e.what());
                }
            }
            std::printf("lights edit test: %zu of %zu lights.xml files passed (%zu modifier tracks written back unchanged)\n", passed, files, modTracksTotal);
        }
        // RASA_VISROUNDTRIP=1: every map's .vis - written back unchanged it is byte-identical; with every computed row encoded again by
        // setPvsRow (zlib level 1, as the game's SetPVS) it is still byte-identical (damaged rows kept as stored).
        if (envValue("RASA_VISROUNDTRIP")) {
            size_t files = 0, same = 0, reencoded = 0, rowsTotal = 0;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                const auto path = dir.path() / (dir.path().filename().string() + ".vis");
                if (!std::filesystem::exists(path, ec)) continue;
                ++files;
                try {
                    const tr::Bytes data = tr::readFile(path.string());
                    tr::VisFile vis = tr::readVis(data);
                    const bool unchanged = tr::writeVis(vis) == data;
                    same += unchanged ? 1 : 0;
                    for (uint32_t k = 0; k < vis.rows.size(); ++k)
                        if (!vis.rows[k].stored.empty() && !vis.rows[k].damaged) {
                            const std::vector<uint32_t> words = vis.rows[k].words;
                            tr::setPvsRow(vis, k, words, vis.rows[k].timestamp);
                            ++rowsTotal;
                        }
                    const bool again = tr::writeVis(vis) == data;
                    reencoded += again ? 1 : 0;
                    if (!unchanged || !again) std::printf("vis round trip FAILED: %s (unchanged %d, rows re-encoded %d)\n", path.filename().string().c_str(), unchanged, again);
                } catch (const std::exception& e) {
                    std::printf("vis round trip ERROR: %s: %s\n", path.filename().string().c_str(), e.what());
                }
            }
            std::printf("vis round trip: %zu of %zu files byte-identical, %zu identical with all %zu computed rows re-encoded\n", same, files, reencoded, rowsTotal);
        }
        // RASA_AUDIOEDITTEST=1: every map's audioemitters.xml - the document finds as many emitters as readAudioEmitters and writes
        // back byte-identical untouched; moving emitter 0, duplicating it (new UID) and removing the copy read back; adding one to an
        // empty file (<AudioEmitters />) and removing it gives the file back.
        if (envValue("RASA_AUDIOEDITTEST")) {
            size_t files = 0, passed = 0, emittersTotal = 0;
            std::error_code ec;
            for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path(argv[1]) / "data" / "maps", ec)) {
                const auto path = dir.path() / "audioemitters.xml";
                if (!std::filesystem::exists(path, ec)) continue;
                ++files;
                try {
                    const tr::Bytes xml = tr::readFile(path.string());
                    tr::LightsDocument doc = tr::audioEmittersDocument(xml);
                    const auto emitters = tr::readAudioEmitters(xml);
                    emittersTotal += emitters.size();
                    bool ok = doc.bytes() == xml && doc.count() == emitters.size();
                    if (ok && doc.count() > 0) {
                        const float p[3] = {emitters[0].position.x + 3.0f, emitters[0].position.y, emitters[0].position.z};
                        doc.setProperty(0, "Position", tr::LightsDocument::formatVector(p, 3));
                        const size_t copy = doc.duplicate(0, 999999999999ull, "RasaEdit copy");
                        const auto after = tr::readAudioEmitters(doc.bytes());
                        ok = after.size() == emitters.size() + 1 && std::fabs(after[0].position.x - p[0]) < 1e-4f && after.back().uid == "999999999999" &&
                             after.back().name == "RasaEdit copy" && after.back().audioSetId == emitters[0].audioSetId;
                        doc.remove(copy);
                        ok = ok && tr::readAudioEmitters(doc.bytes()).size() == emitters.size();
                    }
                    if (ok && emitters.empty()) {
                        tr::LightsDocument add = tr::audioEmittersDocument(xml);
                        const size_t i = add.addElement("AudioEmitterProperties", {{"Name", "New", "string"}, {"UID", "1", "string"}, {"AudioSetID", "30", "uint"},
                                                                                    {"Position", "1.0000000, 2.0000000, 3.0000000", "string"}});
                        const auto one = tr::readAudioEmitters(add.bytes());
                        ok = i == 0 && one.size() == 1 && one[0].audioSetId == 30 && one[0].position.z == 3.0f;
                        add.remove(0);
                        // the section stays open (<AudioEmitters> </AudioEmitters>): an equal list, not equal bytes
                        ok = ok && tr::readAudioEmitters(add.bytes()).empty();
                    }
                    if (ok) ++passed;
                    else std::printf("audio emitter edit test FAILED: %s\n", dir.path().filename().string().c_str());
                } catch (const std::exception& e) {
                    std::printf("audio emitter edit test ERROR: %s: %s\n", dir.path().filename().string().c_str(), e.what());
                }
            }
            std::printf("audio emitter edit test: %zu of %zu files passed (%zu emitters)\n", passed, files, emittersTotal);
        }
        if (const char* frames = envValue("RASA_PROFILE")) {
            const int count = std::max(1, std::atoi(frames));
            struct Times { double load, particles, lights, queue, record, gpu, total; };
            double sections[7] = {};
            std::vector<Times> times;
            auto now = [] { return std::chrono::steady_clock::now(); };
            auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            for (int f = 0; f < count; ++f) {
                Times t{};
                const auto t0 = now();
                scene.loadPending(0.010);
                const auto t1 = now();
                scene.advanceParticles(1.0f / 60.0f);
                const auto t2 = now();
                scene.advanceLights(1.0f / 60.0f);
                const auto t3 = now();
                scene.queueDraws(highlighted);
                const auto t4 = now();
                for (int k = 0; k < 7; ++k) sections[k] += scene.queueSectionMs(k);
                gpu::CommandBuffer* cb = gpu::AcquireCommandBuffer(device);
                renderer.record(cb);
                const auto t5 = now();
                gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(cb);
                if (fence) {
                    gpu::WaitForFences(device, true, &fence, 1);
                    gpu::ReleaseFence(device, fence);
                }
                const auto t6 = now();
                t = Times{ms(t0, t1), ms(t1, t2), ms(t2, t3), ms(t3, t4), ms(t4, t5), ms(t5, t6), ms(t0, t6)};
                times.push_back(t);
                scene.camera().yaw += 0.5f * 3.14159265f / 180.0f;
            }
            std::vector<double> totals;
            for (const Times& t : times) totals.push_back(t.total);
            std::vector<double> sorted = totals;
            std::sort(sorted.begin(), sorted.end());
            const double median = sorted[sorted.size() / 2];
            auto report = [&](const char* name, double Times::*field) {
                double sum = 0, worst = 0;
                for (const Times& t : times) { sum += t.*field; worst = std::max(worst, t.*field); }
                std::printf("profile %-9s mean %7.2f ms  worst %7.2f ms\n", name, sum / double(times.size()), worst);
            };
            report("load", &Times::load);
            report("particles", &Times::particles);
            report("lights", &Times::lights);
            report("queue", &Times::queue);
            report("record", &Times::record);
            report("gpu", &Times::gpu);
            report("total", &Times::total);
            std::printf("profile queue sections (mean ms): terrain+setup %.2f (terrain %.2f)  entities %.2f  clutter %.2f  particles %.2f  sky %.2f  server %.2f;"
                        " entities drawn %zu, clutter drawn %zu, draws queued %zu\n", sections[0] / count, sections[6] / count, sections[1] / count, sections[2] / count,
                        sections[3] / count, sections[4] / count, sections[5] / count, scene.drawnEntities(), scene.drawnClutter(), renderer.queuedDraws());
            std::printf("profile median frame %.2f ms; spikes (> 2x median):\n", median);
            for (size_t f = 0; f < times.size(); ++f)
                if (times[f].total > 2.0 * median)
                    std::printf("  frame %3zu total %7.2f  load %6.2f particles %6.2f lights %6.2f queue %6.2f record %6.2f gpu %6.2f\n", f,
                                times[f].total, times[f].load, times[f].particles, times[f].lights, times[f].queue, times[f].record, times[f].gpu);
        }
        // RASA_SHADOWCACHETEST=x,y,z: kept placed-light shadow maps follow edits. Renders this view twice (the second from the kept maps),
        // moves the map entity nearest to (x, y, z) 0.8 m east (refreshEntity), renders with the cache and again with every map redrawn:
        // the last two must be equal and differ from the first.
        if (const char* at = envValue("RASA_SHADOWCACHETEST")) {
            tr::Vec3 p{};
            std::sscanf(at, "%f,%f,%f", &p.x, &p.y, &p.z);
            auto frame = [&] {
                scene.queueDraws(highlighted);
                gpu::TransferBufferCreateInfo ti = {};
                ti.usage = gpu::TRANSFERBUFFERUSAGE_DOWNLOAD;
                ti.size = width * height * 4;
                gpu::TransferBuffer* dl = gpu::CreateTransferBuffer(device, &ti);
                gpu::CommandBuffer* cb = gpu::AcquireCommandBuffer(device);
                renderer.record(cb);
                gpu::CopyPass* copy = gpu::BeginCopyPass(cb);
                gpu::TextureRegion src = {};
                src.texture = renderer.colourTarget();
                src.w = width;
                src.h = height;
                src.d = 1;
                gpu::TextureTransferInfo dst = {};
                dst.transfer_buffer = dl;
                dst.pixels_per_row = width;
                dst.rows_per_layer = height;
                gpu::DownloadFromTexture(copy, &src, &dst);
                gpu::EndCopyPass(copy);
                gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(cb);
                gpu::WaitForFences(device, true, &fence, 1);
                gpu::ReleaseFence(device, fence);
                const uint8_t* px = static_cast<const uint8_t*>(gpu::MapTransferBuffer(device, dl, false));
                std::vector<uint8_t> image(px, px + size_t(width) * height * 4);
                gpu::UnmapTransferBuffer(device, dl);
                gpu::ReleaseTransferBuffer(device, dl);
                return std::make_pair(image, scene.lastShadowMapsDrawn);
            };
            auto differing = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                size_t n = 0;
                for (size_t k = 0; k + 3 < a.size(); k += 4)
                    if (std::abs(int(a[k]) - int(b[k])) > 2 || std::abs(int(a[k + 1]) - int(b[k + 1])) > 2 || std::abs(int(a[k + 2]) - int(b[k + 2])) > 2) ++n;
                return n;
            };
            size_t nearest = 0;
            float best = 1e30f;
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                if (data.className(map.map.entities[k].classId).rfind("ABV", 0) == 0) continue;     // invisible collision boxes
                const tr::Vec3& l = map.map.entities[k].location;
                const float d = (l.x - p.x) * (l.x - p.x) + (l.y - p.y) * (l.y - p.y) + (l.z - p.z) * (l.z - p.z);
                if (d < best) { best = d; nearest = k; }
            }
            const auto a = frame();
            const auto a2 = frame();
            tr::MapBundle& editable = const_cast<tr::MapBundle&>(map);     // as the Client workspace edits the bundle the scene shows
            editable.map.entities[nearest].location.x += 0.8f;
            scene.refreshEntity(nearest);
            const auto b = frame();
            scene.cacheShadowMaps = false;
            const auto c = frame();
            scene.cacheShadowMaps = true;
            editable.map.entities[nearest].location.x -= 0.8f;
            scene.refreshEntity(nearest);
            std::printf("shadow cache test: entity %zu (%s); maps drawn %d / %d (kept) / %d (after the edit) / %d (no cache)\n", nearest,
                        data.className(map.map.entities[nearest].classId).c_str(), a.second, a2.second, b.second, c.second);
            std::printf("shadow cache test: kept vs first %zu px, edited vs first %zu px, edited cached vs redrawn %zu px -> %s\n",
                        differing(a.first, a2.first), differing(a.first, b.first), differing(b.first, c.first),
                        differing(a.first, a2.first) == 0 && differing(b.first, c.first) == 0 && differing(a.first, b.first) > 0 ? "PASS" : "FAIL");
        }
        if (envValue("RASA_SKINTIMING")) {
            for (int pass = 0; pass < 3; ++pass) {        // on, off, on: the first pass also pays one-time costs
                scene.animate = pass != 1;
                const auto start = std::chrono::steady_clock::now();
                for (int f = 0; f < 20; ++f) {
                    scene.advanceLights(1.0f / 30.0f);
                    scene.queueDraws(highlighted);
                }
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 20.0;
                std::printf("skin timing: %s %.2f ms per frame\n", pass != 1 ? "playing" : "stopped", ms);
            }
            scene.animate = true;
        }
        scene.queueDraws(highlighted);
        std::printf("draws queued: %zu (entities drawn %zu, fading forward pieces %zu), particle vertices %zu\n", renderer.queuedDraws(), scene.drawnEntities(), scene.fadingForwardPieces(), renderer.queuedParticleVertices());
        // RASA_SHAPEDUMP=1: every map entity's culling sphere as the last frame used it (SceneView::entityCullSphere; "-" = not built yet).
        if (envValue("RASA_SHAPEDUMP"))
            for (size_t k = 0; k < map.map.entities.size(); ++k) {
                tr::Vec3 c;
                float r;
                if (scene.entityCullSphere(k, c, r)) std::printf("shape %zu %.3f %.3f %.3f r %.3f\n", k, c.x, c.y, c.z, r);
                else std::printf("shape %zu -\n", k);
            }
        std::printf("clutter drawn: %zu\n", scene.drawnClutter());
        std::printf("terrain chunks: %zu, %zu at full detail\n", scene.terrainChunkCount(), scene.terrainChunksAtFullDetail());
        {
            tr::Vec3 rayOrigin, rayDirection, ground;
            scene.viewRay(0.0f, 0.0f, rayOrigin, rayDirection);
            if (scene.groundPoint(rayOrigin, rayDirection, 0.0f, ground))
            {
                std::printf("ground under the view centre: %.2f, %.2f, %.2f (terrain height there %.2f)\n", ground.x, ground.y, ground.z,
                            scene.groundHeight(ground.x, ground.z, -9999.0f));
                // The sample there: layers (texlayers.tab name) with stored opacity and the client's relative opacity.
                const tr::Terrain& t = map.terrain;
                const long column = std::lround((ground.x - t.worldX(0)) / t.header.spacing);
                const long row = std::lround((ground.z - t.worldZ(0)) / t.header.spacing);
                if (map.hasTerrain && column >= 0 && row >= 0 && column < long(t.columns) && row < long(t.rows)) {
                    const tr::TerrainSample& s = t.sampleAt(uint32_t(row), uint32_t(column));
                    std::printf("terrain sample (row %ld, column %ld), category %d:", row, column, int(tr::surfaceCategory(s.word)));
                    for (int k = 0; k < 4; ++k) {
                        const tr::TextureLayerInfo& b = tr::sampleLayer(s, k);
                        const int entry = tr::textureLayerOf(b);
                        std::printf(" [%d %s opacity %d relative opacity %d]", int(b.channelId),
                                    entry >= 0 && size_t(entry) < map.textureLayers.size() ? map.textureLayers[entry].name.c_str() : "-", int(b.opacity),
                                    int(tr::slotRelativeOpacity(s, k)));
                    }
                    std::printf("\n");
                }
            }
        }
        const Selection hit = scene.pick(0.0f, 0.0f);    // centre of the view
        const int picked = hit.kind == SelectionKind::MapEntity ? int(hit.index) : -1;
        if (hit.kind != SelectionKind::MapEntity && hit.kind != SelectionKind::None)
            std::printf("pick at centre: server object kind %d index %zu\n", int(hit.kind), hit.index);
        else if (picked >= 0)
            std::printf("pick at centre: entity %d, class %d (%s) at %.1f, %.1f, %.1f\n", picked, map.map.entities[size_t(picked)].classId,
                        data.className(map.map.entities[size_t(picked)].classId).c_str(), map.map.entities[size_t(picked)].location.x,
                        map.map.entities[size_t(picked)].location.y, map.map.entities[size_t(picked)].location.z);
        else
            std::puts("pick at centre: nothing");

        gpu::TransferBufferCreateInfo info = {};
        info.usage = gpu::TRANSFERBUFFERUSAGE_DOWNLOAD;
        info.size = width * height * 4;
        gpu::TransferBuffer* download = gpu::CreateTransferBuffer(device, &info);
        gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
        renderer.record(commands);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TextureRegion source = {};
        source.texture = renderer.colourTarget();
        source.w = width;
        source.h = height;
        source.d = 1;
        gpu::TextureTransferInfo destination = {};
        destination.transfer_buffer = download;
        destination.pixels_per_row = width;
        destination.rows_per_layer = height;
        gpu::DownloadFromTexture(copy, &source, &destination);
        gpu::EndCopyPass(copy);
        gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(commands);
        gpu::WaitForFences(device, true, &fence, 1);
        gpu::ReleaseFence(device, fence);
        const void* pixels = gpu::MapTransferBuffer(device, download, false);
        FILE* f = std::fopen(argv[4], "wb");
        std::fwrite(pixels, 1, width * height * 4, f);
        std::fclose(f);
        gpu::UnmapTransferBuffer(device, download);
        gpu::ReleaseTransferBuffer(device, download);

        // Focus check: from a camera looking 30 degrees up (the old failure case), "show in viewport" must not put
        // the camera under the terrain. Targets below the terrain surface (caves, interiors) are counted apart.
        {
            size_t tried = 0, underground = 0, caveTargets = 0, listed = 0;
            auto check = [&](const Selection& s) {
                tr::Vec3 target;
                float distance = 0, targetGround = 0;
                if (!scene.focusTarget(s, target, distance)) return;
                if (!map.hasTerrain || !map.terrain.heightAtWorld(target.x, target.z, targetGround)) return;
                if (target.y < targetGround - 3.0f) { ++caveTargets; return; }
                cam.yaw = 0.7f;
                cam.pitch = 0.5f;
                scene.focusOn(s);
                ++tried;
                float h = 0;
                if (map.terrain.heightAtWorld(cam.position.x, cam.position.z, h) && cam.position.y < h + 0.5f) {
                    ++underground;
                    if (listed++ < 5)
                        std::printf("  under: kind %d #%zu target %.1f %.1f %.1f (ground %.1f), camera %.1f %.1f %.1f (ground %.1f), distance %.1f\n",
                                    int(s.kind), s.index, target.x, target.y, target.z, targetGround, cam.position.x, cam.position.y,
                                    cam.position.z, h, distance);
                }
            };
            for (size_t k = 0; k < map.map.entities.size(); ++k) check(Selection{SelectionKind::MapEntity, k});
            for (size_t k = 0; k < content.spawnPools.size(); ++k) check(Selection{SelectionKind::SpawnPool, k});
            std::printf("focus check: %zu targets, camera under the terrain for %zu (%zu targets below the surface skipped)\n",
                        tried, underground, caveTargets);
        }
        gpu::WaitForIdle(device);
    } catch (const std::exception& e) {
        std::printf("error: %s\n", e.what());               // report instead of aborting (a Debug Error dialog)
        gpu::DestroyDevice(device);
        SDL_Quit();
        return 2;
    }
    gpu::DestroyDevice(device);
    SDL_Quit();
    std::puts("done");
    return 0;
}
