// Headless smoke test of the whole editor: real ImGui frames (no window or platform backend), the
// real Editor with both workspaces, and the GPU viewport on any Vulkan driver (e.g. lavapipe).
// Settings come from RASAEDIT_SETTINGS if set (use one that names a COPY of the database: the test saves), else the SDL
// pref folder (settings.ini: gameRoot, database, map = adv_foreas_concordia_wilderness, workspace = server).
#include "Gpu.h"
#include <fstream>                   // before the defines below: the STL's streams must keep their access levels
#include <mutex>
#include <chrono>
#define _ALLOW_KEYWORD_MACROS                // MSVC STL (xkeycheck.h) otherwise rejects the two defines below
#define private public                       // the test inspects workspace internals
#define protected public
#include "TextCsv.h"
#include "Editor.h"
#include "GameConfig.h"
#include "ModelExchange.h"
#include "assetlibrary.h"
#include "geofile.h"
#include "dds.h"
#include "image.h"
#include <cmath>
#undef private
#undef protected

#include "imgui.h"
#include "imgui_internal.h"   // DockBuilderGetNode

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>
#include <cstdlib>
#include <string>

static int failures = 0;

// Viewport dumps go to RASA_SMOKE_OUT (a folder), else the temp folder.
static std::string outputPath(const char* name) {
    const char* dir = std::getenv("RASA_SMOKE_OUT");
    if (!dir || !*dir) dir = std::getenv("TEMP");
    if (!dir || !*dir) dir = "/tmp";
    return std::string(dir) + "/" + name;
}
static void check(bool ok, const char* what) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

// Dockspace IDs are computed inside a frame (as the editor does), at the root of the ID stack.
static bool dockspaceExists(const char* name) {
    ImGui::NewFrame();
    const bool exists = ImGui::DockBuilderGetNode(ImGui::GetID(name)) != nullptr;
    ImGui::EndFrame();
    return exists;
}

static void frames(Editor& editor, gpu::Device* device, int count) {
    for (int k = 0; k < count; ++k) {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        editor.processPendingActions();
        ImGui::NewFrame();
        editor.drawUi();
        ImGui::Render();
        gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
        editor.renderViewport(commands);
        gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(commands);
        gpu::WaitForFences(device, true, &fence, 1);
        gpu::ReleaseFence(device, fence);
    }
}

// Writes "<w> <h>\n" then RGBA rows; returns how many distinct colours the image has (0 on failure).
static size_t saveTexture(gpu::Device* device, gpu::Texture* texture, uint32_t w, uint32_t h, const char* path) {
    gpu::TransferBufferCreateInfo info = {};
    info.usage = gpu::TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = w * h * 4;
    gpu::TransferBuffer* download = gpu::CreateTransferBuffer(device, &info);
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TextureRegion source = {};
    source.texture = texture;
    source.w = w;
    source.h = h;
    source.d = 1;
    gpu::TextureTransferInfo destination = {};
    destination.transfer_buffer = download;
    gpu::DownloadFromTexture(copy, &source, &destination);
    gpu::EndCopyPass(copy);
    gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(commands);
    gpu::WaitForFences(device, true, &fence, 1);
    gpu::ReleaseFence(device, fence);
    const uint32_t* pixels = static_cast<const uint32_t*>(gpu::MapTransferBuffer(device, download, false));
    std::vector<uint32_t> colours(pixels, pixels + size_t(w) * h);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "%u %u\n", w, h);
        std::fwrite(pixels, 1, w * h * 4, f);
        std::fclose(f);
    } else {
        std::printf("cannot write %s\n", path);
    }
    gpu::UnmapTransferBuffer(device, download);
    gpu::ReleaseTransferBuffer(device, download);
    std::sort(colours.begin(), colours.end());
    return size_t(std::unique(colours.begin(), colours.end()) - colours.begin());
}
static void saveViewport(EditorContext& ctx, gpu::Device* device, const char* path) {
    saveTexture(device, ctx.renderer->colourTarget(), ctx.renderer->width(), ctx.renderer->height(), path);
}

// The UI workspace's "Cyrillic letters": every font gets a range of its own for them, and the original comes back byte for byte.
void cyrillicFontTests(Editor& editor, gpu::Device* device, const std::filesystem::path& folder) {
    UiWorkspace& ui = *editor.ui_;
    editor.setActive(&ui);
    frames(editor, device, 3);
    if (!ui.document()) {
        check(false, "Cyrillic letters: UI layout loaded");
        return;
    }
    std::error_code ec;
    const std::filesystem::path copy = folder / "cyrillic_ui.xml";
    std::filesystem::copy_file(ui.filePath_, copy, std::filesystem::copy_options::overwrite_existing, ec);
    ui.setFilePathForTests(copy.string());
    const std::string start = ui.document()->text();
    const float scales[] = {1.0f, 1.125f, 1.5f, 2.25f};
    const auto lineOf = [&](const tr::UiFont& f, float scale) {
        int32_t line = 0;
        for (const tr::UiFontRange& r : f.ranges) line = std::max(line, ui.sampleCanvas_.faceLineHeight(r.face, int32_t(r.pointSize), scale));
        return line;
    };
    std::map<std::string, std::vector<int32_t>> heights;            // each font's line height before
    for (const auto& [id, f] : ui.uiExport()->fonts)
        for (const float s : scales) heights[id].push_back(lineOf(f, s));
    // A Russian line drawn the game's way: how wide it comes out (and an image of it, kept in the folder).
    const auto draw = [&](const char* font, const char* file) {
        tr::XmlNode sample;
        sample.tag = "Text";
        sample.attributes = {{"fontId", font}, {"sizeW", "600"}, {"sizeH", "40"}};
        UiCanvas::Options o;
        std::vector<uint8_t> px;
        ui.sampleCanvas_.renderDetached(sample, 675, 45, 1.125f, o,
                                        "\xD0\x97\xD0\xB0\xD0\xB4\xD0\xB0\xD0\xBD\xD0\xB8\xD0\xB5 \xD0\xB2\xD1\x8B\xD0\xBF\xD0\xBE\xD0\xBB\xD0\xBD\xD0\xB5\xD0\xBD\xD0\xBE - Mission complete 0123", px);
        std::ofstream(folder / file, std::ios::binary).write(reinterpret_cast<const char*>(px.data()), std::streamsize(px.size()));
        int width = 0;
        for (size_t k = 0; k + 3 < px.size(); k += 4)
            if (px[k] > 128) width = std::max(width, int((k / 4) % 675) + 1);
        return width;
    };
    const int wideConduit = draw("Fonts.A_Conduit_14", "conduit_before.rgba"), wideEuro = draw("Fonts.Euro_12_BS", "euro_before.rgba");
    size_t changed = 0;
    check(!ui.setCyrillicFace("No Such Font", changed).empty() && changed == 0 && ui.document()->text() == start,
          "Cyrillic letters: a font this computer lacks is refused");
    check(ui.cyrillicFace().empty(), "Cyrillic letters: none set at the start");
    const std::string refusal = ui.setCyrillicFace("Arial", changed);
    std::printf("      Arial: %zu fonts changed %s\n", changed, refusal.c_str());
    check(refusal.empty() && changed == 52 && ui.cyrillicFace() == "Arial", "Cyrillic letters: Arial in every font with a fallback");
    size_t wrong = 0, taller = 0;
    for (const auto& [id, f] : ui.uiExport()->fonts) {
        const auto faceOf = [&](uint32_t c) { const tr::UiFontRange* r = f.rangeFor(c); return r ? r->face : std::string(); };
        if (faceOf(0x400) != "Arial" || faceOf(0x44F) != "Arial" || faceOf(0x52F) != "Arial") ++wrong;
        if (f.ranges.size() > 1 && (faceOf(0x3FF) != "MS UI Gothic" || faceOf(0x530) != "MS UI Gothic" || faceOf(0xAC00) != "MS UI Gothic")) ++wrong;
        for (uint32_t c = 0; c <= 65535; ++c) {                   // exactly one range for every character
            int n = 0;
            for (const tr::UiFontRange& r : f.ranges) n += r.begin <= c && c <= r.end ? 1 : 0;
            if (n != 1) {
                ++wrong;
                break;
            }
        }
        for (size_t k = 0; k < 4; ++k)
            if (lineOf(f, scales[k]) > heights[id][k]) {
                const tr::UiFontRange* own = f.rangeFor(0x410);
                if (!own || own->pointSize > 7) ++taller;           // 7 is the smallest size the game draws
                std::printf("      taller: %s at %.3f: %d -> %d\n", id.c_str(), double(scales[k]), heights[id][k], lineOf(f, scales[k]));
                break;
            }
    }
    check(wrong == 0, "Cyrillic letters: Cyrillic in Arial, everything else as before, no gap or overlap");
    check(taller <= 1, ("Cyrillic letters: lines keep their height, but for fonts already at the smallest size (" + std::to_string(taller) + " taller)").c_str());
    const int conduit = draw("Fonts.A_Conduit_14", "conduit_after.rgba"), euro = draw("Fonts.Euro_12_BS", "euro_after.rgba");
    std::printf("      sample line: Conduit 14 %d -> %d pixels, Eurostile 12 %d -> %d\n", wideConduit, conduit, wideEuro, euro);
    check(conduit > 100 && conduit < wideConduit && euro > 100 && euro < wideEuro, "Cyrillic letters: the text is drawn, and narrower");
    const std::string arial = ui.document()->text();
    ui.setCyrillicFace("Arial", changed);
    check(changed == 0 && ui.document()->text() == arial, "Cyrillic letters: setting it again changes nothing");
    check(ui.setCyrillicFace("Tahoma", changed).empty() && changed == 52 && ui.cyrillicFace() == "Tahoma", "Cyrillic letters: another font");
    ui.runEdit([&] { ui.document()->undo(); });
    check(ui.document()->text() == arial, "Cyrillic letters: one undo step");
    check(ui.saveChanges(), "Cyrillic letters: saved");
    ui.loadExport();
    check(ui.document()->text() == arial && ui.cyrillicFace() == "Arial", "Cyrillic letters: read back from the saved file");
    check(ui.setCyrillicFace("", changed).empty() && changed == 52 && ui.document()->text() == start,
          "Cyrillic letters: the game's font again, byte for byte");
    editor.context_->showCyrillicFont = true;                       // the Text workspace's button
    editor.setActive(editor.text_.get());
    frames(editor, device, 3);
    check(editor.active_ == &ui && ImGui::IsPopupOpen("Cyrillic letters", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel),
          "Cyrillic letters: the Text workspace's button opens the dialog");
    ui.revertChanges();
    ui.setFilePathForTests("");
}

// The Text workspace's new languages and CSV export / import: RUSSIAN (an id the client reserves) made, undone and redone, every text
// translated through a CSV file, saved to a patch zip and to a copy of game.zip and read back. Writes only to `folder`.
static void textLanguageTests(Editor& editor, gpu::Device* device, const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    namespace py = tr::py;
    EditorContext& ctx = *editor.context_;
    TextWorkspace& text = *editor.text_;
    editor.setActive(&text);
    frames(editor, device, 2);
    fs::create_directories(folder);
    const auto has = [&](const char* l) { return std::find(text.languages().begin(), text.languages().end(), l) != text.languages().end(); };
    const std::string ids = "generated.client.languageidentifiers", prefix = "generated.client.language.";

    // The CSV form.
    {
        const std::vector<textcsv::Row> rows = {{"a", "b;c", "d,e"}, {"say \"hi\"", "two\nlines", ""}, {" padded ", "\xD0\x96", "tab\there"}};
        bool same = textcsv::read(textcsv::write(rows, ',')) == rows && textcsv::read(textcsv::write(rows, ';')) == rows;
        check(same, "csv: quotes, line breaks and separators come back, comma and semicolon");
        bool guards = true;
        for (const char* s : {"+5 Body", "=x", "-", "@a", "1/2", "007", "'1/2", "''=x", "'90s", "plain", "", "'"})
            guards = guards && textcsv::unguard(textcsv::guard(s)) == s;
        check(guards && textcsv::guard("+5 Body") == "'+5 Body" && textcsv::guard("1/2") == "'1/2" && textcsv::guard("'90s") == "'90s",
              "csv: texts a spreadsheet would compute are guarded and come back");
        const auto fits = [](const char* a, const char* b) { return textcsv::placeholderProblem(a, b).empty(); };
        check(fits("%(amount)s of %(name)s", "%(name)s: %(amount)s") && fits("%s hits %d", "%s: %d") && fits("50% damage", "50% \xD1\x83") &&
                  fits("100%% of %s", "%s 100%%") && !fits("%(amount)s", "%(amuont)s") && !fits("%s hits %d", "%d: %s") && !fits("%s", "x") &&
                  !fits("%s", "%s 5% \xD1\x83"),
              "csv: placeholders that do not fit are found");
        bool refused = false;
        try { textcsv::read("module,id\n\xCF\xF0"); } catch (const std::exception&) { refused = true; }
        check(refused, "csv: a file that is not UTF-8 is refused");
    }

    // Every shipped language exported and imported again changes nothing.
    {
        bool still = true;
        for (const std::string& language : std::vector<std::string>(text.languages())) {
            text.setLanguage(language);
            size_t rows = 0;
            const std::string csv = text.exportCsv("", false, ',', &rows);
            const auto report = text.importCsv(csv);
            still = still && report.error.empty() && report.language == language && !report.changed && report.problems.empty() && rows > 1000 &&
                    report.unchanged + report.blank == rows && text.exportCsv("", false, ',') == csv;
            std::printf("  %s: %zu rows, %zu unchanged, %zu blank, %zu changed, %zu problems %s\n", language.c_str(), rows, report.unchanged,
                        report.blank, report.changed, report.problems.size(), report.problems.empty() ? "" : report.problems[0].c_str());
        }
        check(still && !text.hasUnsavedChanges(), "text csv: each language exported and imported again is unchanged");
    }
    text.setLanguage("english");
    const size_t englishModules = text.modules().size();

    // A new language.
    std::string error;
    check(!text.createLanguage("english", "x", error) && !text.createLanguage("Po land", "x", error) && !text.createLanguage("POLISH", "", error) &&
              !text.hasUnsavedChanges(),
          "language: a name in use, a bad name and a missing display name are refused");
    bool reserved = false;
    for (const auto& l : text.reservedLanguages()) reserved = reserved || (l.name == "RUSSIAN" && l.id == 10 && !l.displayName.empty());
    check(reserved, "language: Russian is offered as id 10");
    const auto flag = [&](const char* table, int64_t id) { return py::asInt(py::dictGet(text.currentLookup(ids, table), id), -1); };
    check(text.createLanguage("russian", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9", error) && has("russian") &&
              text.modules().size() == englishModules && flag("activelookup", 10) == 1 && flag("activelookup", 2) == 0 &&
              text.text(prefix + "russian.missiontextlanguage", 737, 1, 0) == ctx.gameData->missionText(737, 1),
          "language: Russian made with every English module, switched on");
    text.undo();
    check(!has("russian") && flag("activelookup", 10) == 0 && !text.currentLookup(prefix + "russian.missiontextlanguage"),
          "language: one undo takes it away");
    check(text.createLanguage("Polish", "Polski", error) && flag("activelookup", 11) == 1 &&
              py::asString(py::dictGet(text.currentLookup(ids, "byvalue"), 11)) == "POLISH" &&
              py::asInt(py::dictGet(text.currentLookup(ids, "invlookup"), "POLISH")) == 11,
          "language: a name the client does not know gets the next id");
    text.undo();
    check(text.createLanguage("RUSSIAN", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9", error), "language: Russian made again");
    text.undo();
    text.redo();
    check(has("russian"), "language: redo brings it back");
    text.setLanguage("russian");
    frames(editor, device, 2);

    // Every text translated in a semicolon file (as Excel writes it on a Russian system).
    size_t rowCount = 0;
    const std::string blankCsv = text.exportCsv("", true, ';', &rowCount);
    std::vector<textcsv::Row> rows = textcsv::read(blankCsv);
    bool empty = rows.size() == rowCount + 1 && rows[0].back() == "russian";
    for (size_t r = 1; r < rows.size(); ++r) {
        empty = empty && rows[r][5].empty();
        rows[r][5] = textcsv::guard("\xD0\x96 " + textcsv::unguard(rows[r][4]));
    }
    check(empty && rowCount > 40000, "text csv: a new language exports with an empty column to fill in");
    const std::string translated = textcsv::write(rows, ';');
    const auto start = std::chrono::steady_clock::now();
    const auto report = text.importCsv(translated);
    std::printf("  import of %zu rows: %.2f s, %zu changed, %zu problems %s\n", rowCount,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), report.changed, report.problems.size(),
                report.problems.empty() ? "" : report.problems[0].c_str());
    check(report.error.empty() && report.changed == rowCount && report.problems.empty() && text.exportCsv("", false, ';') == translated,
          "text csv: a whole translation imported, exported the same");
    size_t left = 1;
    text.exportCsv("", true, ',', &left);
    check(left == 0, "text csv: nothing is left to translate");
    text.undo();
    text.exportCsv("", true, ',', &left);
    check(left == rowCount, "text csv: the import is one undo step");
    text.redo();

    // Rows that cannot go in are left out, the others are taken.
    {
        int64_t withPlaceholder = -1;
        for (const auto& e : ctx.gameData->global(prefix + "english.tooltiplanguage", "lookup")->entries)
            if (py::asString(e.second.get()).find("%(amount)s") != std::string::npos) withPlaceholder = py::asInt(e.first.get());
        const auto mixed = text.importCsv("module,id,gender,part,russian,notes\nmissiontext,737,female,1,\xD0\xAF,n\nmissiontext,99999999,both,1,x,\n"
                                          "tooltip," + std::to_string(withPlaceholder) + ",,1,%(wrong)s,\nnosuch,1,,1,x,\nmissiontext,737,male,1,,\n");
        check(withPlaceholder >= 0 && mixed.changed == 1 && mixed.blank == 1 && mixed.problems.size() == 3 &&
                  text.text(prefix + "russian.missiontextlanguage", 737, 2, 0) == "\xD0\xAF" &&
                  text.text(prefix + "russian.missiontextlanguage", 737, 1, 0) != "\xD0\xAF",
              "text csv: unknown ids, modules and broken placeholders are left out and listed");
        check(!text.importCsv("module,id,gender,part,klingon\nmissiontext,737,both,1,x\n").error.empty(), "text csv: an unknown language is refused");
        text.undo();
    }

    // The Options menu switch: Korean / Japanese (public test only as shipped), Chinese (26 modules short), English stays.
    {
        const uint64_t before = text.version_;
        const auto count = [&](const char* l) {
            text.setLanguage(l);
            return text.modules().size();
        };
        check(text.languageInOptions("english") && text.languageInOptions("french") && text.languageInOptions("russian") &&
                  !text.languageInOptions("korean") && !text.languageInOptions("japanese") && !text.languageInOptions("chinese"),
              "options menu: what the client offers now");
        check(!text.setLanguageInOptions("english", false, error) && text.version_ == before, "options menu: English cannot be switched off");
        check(text.setLanguageInOptions("korean", true, error) && text.languageInOptions("korean") && flag("activelookup", 2) == 1 &&
                  flag("publictestonlylookup", 2) == 0,
              "options menu: Korean switched on, no longer for the test server only");
        const size_t chinese = count("chinese");
        const bool chineseOn = text.setLanguageInOptions("chinese", true, error) && text.languageInOptions("chinese");
        const size_t filled = count("chinese");
        check(chineseOn && filled == count("english") && chinese < filled,
              ("options menu: Chinese switched on and its missing modules added (" + std::to_string(chinese) + " -> " + std::to_string(filled) + ")").c_str());
        // No text English has may be missing (the client shows "Missing translation"), and nothing the language had may be lost.
        const auto lacking = [&](const std::string& l) {
            size_t n = 0;
            for (const std::string& m : ctx.gameData->moduleNames()) {
                if (m.rfind(prefix + "english.", 0) != 0 || m.find(".__") != std::string::npos) continue;
                const py::Object* own = text.currentLookup(prefix + l + m.substr(prefix.size() + 7));
                for (const auto& e : text.currentLookup(m)->entries) n += own && py::dictGetRef(*own, *e.first) ? 0 : 1;
            }
            return n;
        };
        check(lacking("korean") == 0 && lacking("chinese") == 0, "options menu: Korean and Chinese lack no text");
        size_t kept = 0, original = 0;
        for (const std::string& m : ctx.gameData->moduleNames())
            if (m.rfind(prefix + "korean.", 0) == 0 && m.find(".__") == std::string::npos)
                for (const auto& e : ctx.gameData->global(m, "lookup")->entries) {
                    ++original;
                    const py::Ref now = py::dictGetRef(*text.currentLookup(m), *e.first);
                    kept += now && py::repr(now.get(), 100) == py::repr(e.second.get(), 100) ? 1 : 0;
                }
        check(original > 70000 && kept == original, "options menu: Korean keeps every text it had");
        const size_t lackingBefore = (text.undo(), lacking("chinese"));
        check(!text.languageInOptions("chinese") && count("chinese") == chinese && lackingBefore > 80000, "options menu: one undo step");
        text.redo();
        check(text.setLanguageInOptions("french", false, error) && !text.languageInOptions("french") && text.setLanguageInOptions("french", true, error) &&
                  text.languageInOptions("french"),
              "options menu: French off and on again");
        text.setLanguage("chinese");
        frames(editor, device, 2);
        text.setLanguage("russian");
    }

    // Saved to a patch zip and to a copy of game.zip, read back as the client does.
    const std::string saveSetting = ctx.setting("textSave");
    for (const bool game : {false, true}) {
        const std::string copy = (folder / (game ? "game.zip" : "rasaedit_text.zip")).string();
        fs::remove(copy);
        ctx.setSetting("textSave", game ? "game" : "patch");
        text.setSavePathForTests(copy);
        const uint64_t saved = text.savedVersion_;
        const bool ok = text.saveChanges();
        text.setSavePathForTests("");
        text.savedVersion_ = saved;                      // unsaved again, for the other form
        bool back = false;
        if (ok) {
            tr::GameData reread(game ? std::vector<std::string>{copy} : std::vector<std::string>{copy, ctx.gameData->path()});
            size_t modules = 0;
            for (const std::string& name : reread.moduleNames())
                if (name.rfind(prefix + "russian.", 0) == 0) ++modules;
            size_t chineseModules = 0;
            for (const std::string& name : reread.moduleNames())
                if (name.rfind(prefix + "chinese.", 0) == 0 && name.find(".__") == std::string::npos) ++chineseModules;
            back = modules == englishModules + 1 && chineseModules == englishModules && py::asInt(py::dictGet(reread.global(ids, "activelookup"), 4)) == 1 &&
                   py::asInt(py::dictGet(reread.global(ids, "publictestonlylookup"), 2), -1) == 0 && py::asInt(py::dictGet(reread.global(ids, "activelookup"), 10)) == 1 &&
                   py::asString(py::item(py::dictGetTuple(reread.global(prefix + "russian.missiontextlanguage", "lookup"), {737, 1}), 0)) ==
                       "\xD0\x96 " + ctx.gameData->missionText(737, 1) &&
                   reread.missionText(737, 1) == ctx.gameData->missionText(737, 1);
        }
        check(ok && back, game ? "language: saved into a copy of game.zip and read back" : "language: saved to a patch zip and read back");
    }
    ctx.setSetting("textSave", saveSetting);
    text.revertChanges();
    check(!has("russian") && text.languages().size() > 1 && !text.hasUnsavedChanges(), "language: revert takes it away");
    text.setLanguage("english");
}

int main() {
    if (!SDL_Init(SDL_INIT_VIDEO)) { std::printf("SDL_Init: %s\n", SDL_GetError()); return 1; }
    gpu::Device* device = gpu::CreateDevice(gpu::SHADERFORMAT_SPIRV, false, nullptr, false);
    if (!device) { std::printf("no GPU device: %s\n", SDL_GetError()); return 1; }
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1600, 900);
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;   // as the SDL GPU backend declares
    unsigned char* pixels;
    int fw, fh;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &fw, &fh);
    {
        Editor editor(nullptr, device);
        EditorContext& ctx = *editor.context_;
        ServerWorkspace& server = *editor.server_;
        frames(editor, device, 3);
        // RASA_SMOKE_TEXTPATCH=1: an in-game check of the Text workspace's REAL save (not a test path) - writes mods/rasaedit/data/rasaedit_text.zip
        // and tabula_rasa.cfg's [Data] line in the settings' game folder. English "Luna Cavern" (uielementlanguage, a .py in the user's
        // game.zip) -> "Luna Cavern EDITOR PATCH TEST", Initiation's name (missiontext 21132, a .pyo) -> "Initiation EDITOR PATCH TEST".
        if (std::getenv("RASA_SMOKE_TEXTPATCH")) {
            TextWorkspace& text = *editor.text_;
            editor.setActive(editor.text_.get());
            frames(editor, device, 2);
            const std::string ui = "generated.client.language.english.uielementlanguage", mt = "generated.client.language.english.missiontextlanguage";
            int64_t luna = -1;
            for (const auto& e : ctx.gameData->global(ui, "lookup")->entries)
                if (tr::py::length(e.first.get()) == 2 && tr::py::asInt(tr::py::item(e.first.get(), 1)) == 1 &&
                    tr::py::asString(tr::py::item(e.second.get(), 0)) == "Luna Cavern")
                    luna = tr::py::asInt(tr::py::item(e.first.get(), 0));
            const bool edited = luna >= 0 && text.setText(ui, luna, 0, 0, "Luna Cavern EDITOR PATCH TEST") &&
                                text.setText(mt, 21132, 0, 0, "Initiation EDITOR PATCH TEST");
            const bool saved = edited && text.saveChanges();
            std::printf("text patch: Luna Cavern id %lld, edited %s, saved %s - %s\n", static_cast<long long>(luna), edited ? "yes" : "NO",
                        saved ? "yes" : "NO", ctx.statusText.c_str());
            for (const std::string& path : ctx.gameData->archivePaths()) std::printf("  archive %s\n", path.c_str());
            std::printf("  %s from %s; %s from %s; reads back \"%s\" / \"%s\"\n", ui.c_str(), ctx.gameData->moduleArchivePath(ui).c_str(),
                        mt.c_str(), ctx.gameData->moduleArchivePath(mt).c_str(), ctx.gameData->missionText(21132, 1).c_str(),
                        tr::py::asString(tr::py::item(tr::py::dictGetTuple(ctx.gameData->global(ui, "lookup"), {luna, 2}), 0)).c_str());
            gpu::WaitForIdle(device);
            editor.releaseGpuResources();
            return saved ? 0 : 1;
        }
        // RASA_SMOKE_TEXTLANG=<folder>: only the Text workspace's language and CSV tests, their files kept in the folder.
        if (const char* folder = std::getenv("RASA_SMOKE_TEXTLANG")) {
            textLanguageTests(editor, device, folder);
            cyrillicFontTests(editor, device, folder);
            gpu::WaitForIdle(device);
            editor.releaseGpuResources();
            std::printf("%d failure(s)\n", failures);
            return failures ? 1 : 0;
        }
        check(ctx.map != nullptr, "map reopened from settings");
        check(editor.active_ == editor.server_.get(), "starts in the Server workspace (from settings)");
        check(dockspaceExists("ServerDockSpace"), "server layout built");
        check(server.database_ && !server.database_->readOnly(), "server database open read-write");
        {
            // The navmesh layer (Concordia's .nav file).
            SceneView& scene = *ctx.scene;
            scene.showNavMesh = true;
            scene.loadNavMesh();
            std::printf("  navmesh: %s\n", scene.navMeshStatus().c_str());
            check(scene.navMeshStatus().find(" polygons") != std::string::npos, "navmesh: Concordia's server navmesh read");
            scene.showNavMesh = false;
        }
        {
            // Every spawnpool row of Concordia (1220), counted from the table itself (the upstream world keeps growing: 251 in
            // the 2026-10-08 world, 263 after the 2026-10-13 update).
            size_t rows = 0;
            if (server.database_) {
                const DbTable pools = server.database_->loadTable("spawnpool");
                const int map = pools.column("map_context_id");
                for (const auto& r : pools.rows) rows += r[size_t(map)].asInt() == 1220 ? 1 : 0;
            }
            std::printf("      Concordia spawn pools: %zu loaded, %zu rows\n", server.serverContent_.spawnPools.size(), rows);
            check(rows > 0 && server.serverContent_.spawnPools.size() == rows, "every Concordia spawn pool loaded");
        }
        if (const char* names[] = {"Viewport###Server.Viewport", "Overview###Server.Overview"}; true)
            for (const char* n : names) {
                ImGuiWindow* w = ImGui::FindWindowByName(n);
                std::printf("      %-28s exists %d active %d hidden %d docked %d selectedTab %s\n", n, w != nullptr, w ? w->Active : 0, w ? w->Hidden : 0,
                            w && w->DockNode ? 1 : 0,
                            w && w->DockNode ? (w->DockNode->SelectedTabId == w->TabId ? "this" : "other") : "-");
            }
        check(server.viewport_.visible_, "server viewport drawn");
        check(ctx.scene && ctx.scene->showServer, "server viewport shows the server overlay");
        // Radar regions: Concordia has sub-region radar maps; inside Ranja Cavern (map_region 33, a box at -550 208 -415) the
        // client's rule picks region 33, outside it region 0; the overview draws with the region chosen by hand too.
        if (ctx.scene) {
            std::printf("      radar regions:");
            for (int32_t id : ctx.radarRegions) std::printf(" %d", id);
            std::printf("\n");
            const ViewCamera saved = ctx.scene->camera();
            ctx.scene->camera().position = tr::Vec3{-550.0f, 205.0f, -415.0f};
            const int32_t inside = ctx.radarRegionAtCamera();
            ctx.scene->camera().position = tr::Vec3{0.0f, 400.0f, 0.0f};
            const int32_t outside = ctx.radarRegionAtCamera();
            RadarMap* cavern = ctx.radarFor(33);
            std::printf("      radar at Ranja Cavern %d, elsewhere %d; region 33 map %d of %d tiles\n", inside, outside,
                        cavern ? cavern->tilesPresent() : -1, cavern ? cavern->tilesTotal() : -1);
            check(inside == 33 && outside == 0 && cavern && cavern->tilesPresent() > 0, "radar region follows the camera (Ranja Cavern 33)");
            // The in-game switch at the cave mouth (2026-10-14 capture, Debug Tracker positions where the player stood still): the
            // name and radar say Concordia Wilderness at x -489.92 / -484.42 / -481.37 and Ranja Cavern at -478.72 / -475.07.
            struct Spot { float x, y, z; int32_t region; };
            const Spot spots[] = {{-489.92090f, 213.91177f, -405.16742f, 0}, {-484.42346f, 214.04274f, -404.67984f, 0},
                                  {-481.37015f, 214.71899f, -404.62796f, 0}, {-478.71671f, 214.82982f, -404.46054f, 33},
                                  {-475.07239f, 214.95740f, -403.85135f, 33}};
            bool allMatch = true;
            for (const Spot& spot : spots) {
                ctx.scene->camera().position = tr::Vec3{spot.x, spot.y, spot.z};
                const int32_t got = ctx.radarRegionAtCamera();
                float ground = 0;
                ctx.map->terrain.heightAtWorld(spot.x, spot.z, ground);
                std::printf("      x %.2f y %.2f: terrain %.2f -> region %d (game %d)\n", spot.x, spot.y, ground, got, spot.region);
                allMatch = allMatch && got == spot.region;
            }
            check(allMatch, "radar region switches at the cave mouth as in game");
            // Kraftwerks stations are in use state 46 (Rasa.NET), whose package (arch_hum_craftstation_on_v01.pkg) has a persistent
            // accessory beam between connection points 28 and 31.
            size_t stationBeams = 0;
            for (const std::string& line : ctx.scene->stateBeamList())
                if (line.find("vfx_beam_lightning_blue.dds cp 28 -> 31") != std::string::npos) ++stationBeams;
            check(stationBeams >= 3, ("the craft stations carry their accessory beam (" + std::to_string(stationBeams) + ")").c_str());
            server.overview_.radarChoice_ = 33;
            frames(editor, device, 2);
            server.overview_.radarChoice_ = -1;
            ctx.scene->camera() = saved;
        }
        frames(editor, device, 60);                                  // let models load
        saveViewport(ctx, device, outputPath("smoke_server.rgba").c_str());

        // Edit through the viewport hooks: select pool 0, move it, check the unsaved state through undo and redo.
        server.selection_ = Selection{SelectionKind::SpawnPool, 0};
        const tr::Vec3 before = server.serverContent_.spawnPools[0].position;
        server.beginEdit();
        server.selectedPosition()->x += 3.0f;
        server.contentChanged();
        check(server.hasUnsavedChanges(), "edit marks unsaved changes");
        server.undo();
        check(!server.hasUnsavedChanges() && server.serverContent_.spawnPools[0].position.x == before.x, "undo restores the saved state");
        server.redo();
        check(server.hasUnsavedChanges() && server.serverContent_.spawnPools[0].position.x == before.x + 3.0f, "redo reapplies the edit");

        // Requesting another map with unsaved changes must ask, not load.
        ctx.queueMap("adv_bootcamp");
        frames(editor, device, 2);
        check(editor.promptAction_ == Editor::PromptAction::OpenMap && ctx.currentMapName == "adv_foreas_concordia_wilderness",
              "map switch with unsaved changes opens the prompt instead");
        editor.promptAction_ = Editor::PromptAction::None;          // (cancel)

        { const bool saved = server.saveChanges(); if (!saved) std::printf("  save status: %s\n", ctx.statusText.c_str());
          check(saved && !server.hasUnsavedChanges(), "save succeeds and clears the unsaved state"); }
        // Migrations (Migrations.h): the save recorded its changes as a migration - its folder with the four SQL files and the EF
        // migration, and its id in __EFMigrationsHistory.
        {
            const std::vector<WorldDatabase::MigrationRecord> migrations = server.database_->migrations();
            bool files = !migrations.empty();
            if (files) {
                const std::string& name = migrations.front().name;
                const std::filesystem::path folder = std::filesystem::u8path(migrations.front().folder);
                for (const std::string& file : {name + ".up.sql", name + ".down.sql", name + ".mysql.up.sql", name + ".mysql.down.sql",
                                                "Rasa.DBL/Migrations/SqliteWorld/" + name + ".cs", "Rasa.DBL/Migrations/MySqlWorld/" + name + ".cs"})
                    files = files && std::filesystem::exists(folder / std::filesystem::u8path(file));
            }
            check(!migrations.empty() && migrations.front().applied && migrations.front().name.find("_RasaEdit_") == 14 &&
                      migrations.front().upSql.find("-- @rows 1") != std::string::npos && files,
                  "the save wrote a migration (EF history, SQL files and EF migration)");
            ImGuiWindow* w = ImGui::FindWindowByName("Migrations###Server.Migrations");
            if (w && w->DockNode) w->DockNode->SelectedTabId = w->TabId;
            server.migrationViewed_ = migrations.empty() ? std::string() : migrations.front().name;
            frames(editor, device, 2);
            check(w != nullptr, "the Migrations panel draws");
            // Roll the save back from the panel's code path, then apply it again.
            std::string error;
            const bool rolled = !migrations.empty() && server.database_->setMigrationApplied(migrations.front().name, false, error);
            if (rolled) server.reloadFromDatabase();
            const bool back = rolled && server.serverContent_.spawnPools[0].position.x == before.x;
            const bool again = rolled && server.database_->setMigrationApplied(migrations.front().name, true, error);
            if (again) server.reloadFromDatabase();
            check(back && again && server.serverContent_.spawnPools[0].position.x == before.x + 3.0f,
                  "the migration rolls back (pool back where it was) and applies again");
        }

        // FX emitter (map_emitter): add one, give it a package, draw its inspector and viewport, save, read back, delete, save.
        if (server.database_->hasTable("map_emitter")) {
            server.addServerObject(SelectionKind::Object, ObjectKind::Emitter);
            const size_t index = server.selection_.index;
            server.serverContent_.objects[index].emitter.packageId = 12534;      // smokeplume_fire.pkg
            server.serverContent_.objects[index].name = "smoke test emitter";
            server.contentChanged();
            frames(editor, device, 3);
            check(server.saveChanges(), "FX emitter saves");
            bool found = false;
            for (const PlacedObject& o : server.database_->loadMap(server.serverContent_.mapContextId).objects)
                found = found || (o.kind == ObjectKind::Emitter && o.name == "smoke test emitter" && o.emitter.packageId == 12534 && o.emitter.isOn);
            check(found, "FX emitter reads back");
            for (size_t k = 0; k < server.serverContent_.objects.size(); ++k)
                if (server.serverContent_.objects[k].kind == ObjectKind::Emitter && server.serverContent_.objects[k].name == "smoke test emitter")
                    server.selection_ = Selection{SelectionKind::Object, k};
            server.beginEdit();
            server.deleteSelected();
            check(server.saveChanges() && server.database_->loadMap(server.serverContent_.mapContextId).objects.size() == server.serverContent_.objects.size(),
                  "FX emitter deleted again");
            server.selection_ = Selection{SelectionKind::SpawnPool, 0};       // as before (a later check expects the pool selected)
        }

        // World container (world_container / world_container_item, Rasa.NET development b22b4a4d): add one, give it a cipher level and
        // two items, draw its inspector, save, read back (the id given as the table's largest + 1), delete, save.
        if (server.database_->hasTable("world_container")) {
            const size_t itemRowsBefore = server.database_->loadTable("world_container_item").rows.size();   // other maps' (ec5d1916 ships some)
            server.addServerObject(SelectionKind::Object, ObjectKind::WorldContainer);
            const size_t index = server.selection_.index;
            PlacedObject& o = server.serverContent_.objects[index];
            check(server.database_->classIsTreasureDispenser(o.classId), "a new world container gets a treasure dispenser class");
            o.name = "smoke test container";
            o.container.cipherLevel = 5;
            o.container.items = {ContainerItem{13066, 3}, ContainerItem{13096, 1}};
            server.contentChanged();
            frames(editor, device, 3);
            check(server.saveChanges(), "world container saves");
            const PlacedObject* back = nullptr;
            const WorldContent reloaded = server.database_->loadMap(server.serverContent_.mapContextId);
            for (const PlacedObject& r : reloaded.objects)
                if (r.kind == ObjectKind::WorldContainer && r.name == "smoke test container") back = &r;
            check(back && back->id > 0 && back->container.cipherLevel == 5 && back->container.items.size() == 2 && back->container.items[0].quantity == 3,
                  "world container and its items read back");
            for (size_t k = 0; k < server.serverContent_.objects.size(); ++k)
                if (server.serverContent_.objects[k].kind == ObjectKind::WorldContainer && server.serverContent_.objects[k].name == "smoke test container")
                    server.selection_ = Selection{SelectionKind::Object, k};
            frames(editor, device, 2);
            server.beginEdit();
            server.deleteSelected();
            check(server.saveChanges() && server.database_->loadMap(server.serverContent_.mapContextId).objects.size() == server.serverContent_.objects.size() &&
                      server.database_->loadTable("world_container_item").rows.size() == itemRowsBefore,
                  "world container and its items deleted again");
            server.selection_ = Selection{SelectionKind::SpawnPool, 0};
        }

        // NPC squads (Rasa.NET development ec5d1916): through the editor's own Add - a type, a path of two points, a spawn sending the
        // type along the path - draw each inspector, save, read back (ids given as the tables' largest + 1), then delete all and save.
        if (server.database_->hasTable("npc_squad_spawn")) {
            const size_t typesBefore = server.serverContent_.squadTypes.size(), spawnsBefore = server.serverContent_.squadSpawns.size();
            const int64_t largestType = server.database_->largestId("npc_squad_type");
            server.addServerObject(SelectionKind::SquadType, ObjectKind::Footlocker);
            const int64_t typeId = server.serverContent_.squadTypes.back().id;
            check(server.selection_.kind == SelectionKind::SquadType && typeId == largestType + 1 && server.serverContent_.squadTypes.back().members.size() == 1,
                  "a new squad type gets the next id and one member line");
            server.serverContent_.squadTypes.back().name = "smoke test squad";
            server.serverContent_.squadTypes.back().members.front().maxCount = 3;
            frames(editor, device, 2);
            server.addServerObject(SelectionKind::SquadPath, ObjectKind::Footlocker);
            const int64_t pathId = server.serverContent_.squadPaths.back().id;
            check(server.selection_.kind == SelectionKind::SquadPoint, "a new squad path selects its first point");
            server.addServerObject(SelectionKind::SquadPoint, ObjectKind::Footlocker);       // after the selected point
            frames(editor, device, 2);
            for (size_t k = 0; k < server.serverContent_.squadTypes.size(); ++k)
                if (server.serverContent_.squadTypes[k].id == typeId) server.selection_ = Selection{SelectionKind::SquadType, k};
            server.addServerObject(SelectionKind::SquadSpawn, ObjectKind::Footlocker);       // sends the selected type
            SquadSpawn& spawn = server.serverContent_.squadSpawns.back();
            check(spawn.typeId == typeId, "a new squad spawn sends the selected type");
            spawn.pathId = pathId;
            spawn.comment = "smoke test squad";
            server.contentChanged();
            frames(editor, device, 3);
            check(ctx.scene->serverFigurePositions(Selection{SelectionKind::SquadSpawn, server.serverContent_.squadSpawns.size() - 1}).size() == 3,
                  "the squad spawn draws its three members");
            check(server.saveChanges(), "squad type, path and spawn save");
            const WorldContent reloaded = server.database_->loadMap(server.serverContent_.mapContextId);
            int points = 0;
            for (const SquadPathPoint& q : reloaded.squadPoints) if (q.pathId == pathId) ++points;
            bool spawnBack = false;
            for (const SquadSpawn& p : reloaded.squadSpawns) spawnBack = spawnBack || (p.comment == "smoke test squad" && p.typeId == typeId && p.pathId == pathId);
            check(reloaded.squadTypes.size() == typesBefore + 1 && points == 2 && spawnBack, "squads read back (type, two points, spawn)");
            // Delete: the type and path are refused while the spawn uses them; the spawn first, then the path (with its points), then the type.
            auto select = [&](SelectionKind kind, auto& rows, int64_t id) {
                for (size_t k = 0; k < rows.size(); ++k) if (rows[k].id == id) server.selection_ = Selection{kind, k};
            };
            select(SelectionKind::SquadType, server.serverContent_.squadTypes, typeId);
            server.deleteSelected();
            check(server.serverContent_.squadTypes.size() == typesBefore + 1, "a squad type a spawn sends is not deleted");
            for (size_t k = 0; k < server.serverContent_.squadSpawns.size(); ++k)
                if (server.serverContent_.squadSpawns[k].comment == "smoke test squad") server.selection_ = Selection{SelectionKind::SquadSpawn, k};
            server.deleteSelected();
            select(SelectionKind::SquadPath, server.serverContent_.squadPaths, pathId);
            frames(editor, device, 2);
            server.deleteSelected();
            select(SelectionKind::SquadType, server.serverContent_.squadTypes, typeId);
            server.deleteSelected();
            const WorldContent after = server.saveChanges() ? server.database_->loadMap(server.serverContent_.mapContextId) : WorldContent{};
            int left = 0;
            for (const SquadPathPoint& q : after.squadPoints) if (q.pathId == pathId) ++left;
            check(after.squadTypes.size() == typesBefore && after.squadSpawns.size() == spawnsBefore && left == 0, "squads deleted again");
            server.selection_ = Selection{SelectionKind::SpawnPool, 0};
        }

        // Control point links: select a control point, draw its inspector (links listed), add a boss link, save, read back, remove it.
        if (server.database_->hasTable("control_point_link")) {
            size_t pointIndex = server.serverContent_.objects.size();
            for (size_t k = 0; k < server.serverContent_.objects.size(); ++k)
                if (server.serverContent_.objects[k].kind == ObjectKind::ControlPoint) pointIndex = k;
            check(pointIndex < server.serverContent_.objects.size() && !server.serverContent_.controlPointLinks.empty(),
                  "Concordia's control points and their links loaded");
            if (pointIndex < server.serverContent_.objects.size()) {
                const int64_t pointId = server.serverContent_.objects[pointIndex].id;
                server.selection_ = Selection{SelectionKind::Object, pointIndex};
                frames(editor, device, 2);
                const size_t before = server.serverContent_.controlPointLinks.size();
                server.beginEdit();
                server.serverContent_.controlPointLinks.push_back(ControlPointLink{pointId, 5, 22});
                server.contentChanged();
                frames(editor, device, 2);
                check(server.saveChanges() && server.database_->loadMap(server.serverContent_.mapContextId).controlPointLinks.size() == before + 1,
                      "control point link saves and reads back");
                server.beginEdit();
                server.serverContent_.controlPointLinks.pop_back();
                server.contentChanged();
                check(server.saveChanges() && server.database_->loadMap(server.serverContent_.mapContextId).controlPointLinks.size() == before,
                      "control point link removed again");
            }
            // Garrison shown (the 3D view's and the Overview's rule, SceneView::spawnPoolHidden): at each point the side not shown is
            // hidden - the starting holder's by default, Bane or AFS when chosen.
            if (ctx.scene) {
                SceneView& scene = *ctx.scene;
                auto hiddenOfKind = [&](int64_t pointId, int32_t kind) {
                    size_t hidden = 0, all = 0;
                    for (const ControlPointLink& l : server.serverContent_.controlPointLinks) {
                        if (l.controlPointId != pointId || l.kind != kind) continue;
                        for (size_t k = 0; k < server.serverContent_.spawnPools.size(); ++k)
                            if (server.serverContent_.spawnPools[k].id == l.objectId) {
                                ++all;
                                hidden += scene.spawnPoolHidden(k) ? 1 : 0;
                            }
                    }
                    return std::make_pair(hidden, all);
                };
                bool ok = true;
                size_t points = 0;
                for (const PlacedObject& o : server.serverContent_.objects) {
                    if (o.kind != ObjectKind::ControlPoint) continue;
                    ++points;
                    const int32_t held = o.controlPoint.defaultOwner == 1 ? 2 : 1;
                    for (int view = 0; view <= 2; ++view) {
                        scene.garrisonViews[o.id] = view;
                        const int32_t shown = view == 0 ? held : view;
                        const auto shownSide = hiddenOfKind(o.id, shown), otherSide = hiddenOfKind(o.id, 3 - shown);
                        ok = ok && shownSide.first == 0 && otherSide.first == otherSide.second;
                    }
                    scene.garrisonViews.erase(o.id);
                }
                check(ok && points > 0, "garrison shown: the other side's pools hidden at every control point, for each choice");
            }
            // Add with a control point selected: the new spawn pool lands beside the point (not where the view ray meets the terrain).
            if (pointIndex < server.serverContent_.objects.size()) {
                const tr::Vec3 at = server.serverContent_.objects[pointIndex].position;
                server.selection_ = Selection{SelectionKind::Object, pointIndex};
                const size_t pools = server.serverContent_.spawnPools.size();
                server.addServerObject(SelectionKind::SpawnPool, ObjectKind::ControlPoint);
                bool near = server.serverContent_.spawnPools.size() == pools + 1;
                if (near) {
                    const tr::Vec3 p = server.serverContent_.spawnPools.back().position;
                    const float dx = p.x - at.x, dy = p.y - at.y, dz = p.z - at.z;
                    near = std::sqrt(dx * dx + dy * dy + dz * dz) <= 5.0f;
                }
                server.undo();
                check(near && server.serverContent_.spawnPools.size() == pools, "a pool added with a control point selected lands beside it");
            }
            server.selection_ = Selection{SelectionKind::SpawnPool, 0};
        }

        // Creatures panel: bring its tab to the front, select McAllister, draw (the editor widgets run), edit and save.
        auto showTab = [&](const char* name) {
            ImGuiWindow* w = ImGui::FindWindowByName(name);
            if (w && w->DockNode) w->DockNode->SelectedTabId = w->TabId;
            return w != nullptr;
        };
        check(showTab("Creatures###Server.Creatures"), "creatures panel exists");
        server.creatureSelected_ = 510203;
        frames(editor, device, 3);
        CreatureDefinition* mcallister = nullptr;
        for (CreatureDefinition& d : server.creatureDefs_)
            if (d.creature.id == 510203) mcallister = &d;
        check(mcallister && server.creatureDisplayName(*mcallister) == "Major McAllister", "creature list resolves McAllister's in-game name");
        if (mcallister) {
            const int32_t level = mcallister->creature.level;
            mcallister->creature.level = level + 1;
            frames(editor, device, 2);
            check(server.creaturesChanged() && server.hasUnsavedChanges(), "creature edit marks unsaved changes");
            check(server.saveCreatures() && !server.creaturesChanged(), "creature save succeeds");
            const Creature* saved = server.database_->creature(510203);
            check(saved && saved->level == level + 1, "saved creature level reads back");
        }
        // Barks (npc_bark, Rasa.NET development b22b4a4d): McAllister's (852 in the shipped rows) with the client's text; add one, draw, save,
        // read back, take it away again.
        for (CreatureDefinition& d : server.creatureDefs_)              // (a save reloads the list)
            if (d.creature.id == 510203) mcallister = &d;
        if (server.database_->hasTable("npc_bark") && mcallister) {
            const std::vector<int32_t> barks = mcallister->barks;
            check(!barks.empty() && !ctx.gameData->barkText(barks.front()).empty(), "McAllister's barks load with the client's text");
            mcallister->barks.push_back(22);
            std::sort(mcallister->barks.begin(), mcallister->barks.end());
            frames(editor, device, 2);
            const bool saved = server.creaturesChanged() && server.saveCreatures();
            bool found = false;
            for (const CreatureDefinition& d : server.database_->creatureDefinitions())
                if (d.creature.id == 510203) found = std::find(d.barks.begin(), d.barks.end(), 22) != d.barks.end() && d.barks.size() == barks.size() + 1;
            check(saved && found, "an added bark saves and reads back");
            for (CreatureDefinition& d : server.creatureDefs_)
                if (d.creature.id == 510203) d.barks = barks;
            check(server.saveCreatures(), "the bark is taken away again");
            mcallister = nullptr;
            for (CreatureDefinition& d : server.creatureDefs_)
                if (d.creature.id == 510203) mcallister = &d;
        }

        // Class flags: add one to McAllister's class (KINGDOM_FUNGUS 35, which it does not have), draw, save, read back, remove, save.
        if (server.database_->hasTable("creature_class_flag") && mcallister) {
            const int32_t classId = mcallister->creature.classId;
            const bool had = server.classFlags_.count(classId) && server.classFlags_[classId].count(35);
            if (!had) {
                server.classFlags_[classId].insert(35);
                showTab("Creatures###Server.Creatures");
                frames(editor, device, 2);
                const bool saved = server.creaturesChanged() && server.saveCreatures();
                const auto& flags = server.database_->classFlags();
                const auto row = flags.find(classId);
                check(saved && row != flags.end() && row->second.count(35), "class flag saves and reads back");
                // The panel's flag names (GameData::moduleConstants, what drawClassFlags lists).
                bool biological = false;
                size_t names = 0;
                try {
                    const auto constants = ctx.gameData->moduleConstants("generated.client.constant.creatureflag");
                    names = constants.size();
                    for (const auto& [value, name] : constants) biological = biological || (value == 5 && name == "BIOLOGICAL");
                } catch (const std::exception&) {}
                check(biological && names >= 100, "creature flag names read from the client (5 BIOLOGICAL)");
                server.classFlags_[classId].erase(35);
                if (server.classFlags_[classId].empty()) server.classFlags_.erase(classId);
                const bool removed = server.saveCreatures() && !server.creaturesChanged();
                const auto& after = server.database_->classFlags();
                const auto again = after.find(classId);
                check(removed && (again == after.end() || !again->second.count(35)), "class flag removed again");
            }
        }

        // Battle cries: give the selected creature its own package (scope 2) and its class one (scope 1), draw, save, read back,
        // then remove both again.
        if (server.database_->hasTable("creature_battlecry")) {
            CreatureDefinition* d = nullptr;
            for (CreatureDefinition& c : server.creatureDefs_)
                if (c.creature.id == server.creatureSelected_) d = &c;
            if (d) {
                const int32_t id = d->creature.id, classId = d->creature.classId;
                const bool hadClass = server.classCries_.count(classId) != 0;
                const int32_t oldClass = hadClass ? server.classCries_[classId] : 0;
                d->hasBattlecry = true;
                d->battlecryPackage = 12;                    // Thrax soldier
                server.classCries_[classId] = 9;             // English female, cute
                frames(editor, device, 2);
                check(server.creaturesChanged() && server.saveCreatures(), "battle cry save succeeds");
                const auto defs = server.database_->creatureDefinitions();
                bool own = false;
                for (const CreatureDefinition& c : defs) own = own || (c.creature.id == id && c.hasBattlecry && c.battlecryPackage == 12);
                const auto& classes = server.database_->classBattlecries();
                const auto row = classes.find(classId);
                check(own && row != classes.end() && row->second == 9, "battle cry rows read back (own 12, class 9)");
                for (CreatureDefinition& c : server.creatureDefs_)
                    if (c.creature.id == id) c.hasBattlecry = false;
                if (hadClass) server.classCries_[classId] = oldClass;
                else server.classCries_.erase(classId);
                check(server.saveCreatures() && !server.creaturesChanged() &&
                          (server.database_->classBattlecries().count(classId) != 0) == hadClass,
                      "battle cry rows removed again");
            }
            // Every battle cry's sounds are in the archives; one decodes (loaded with SDL_mixer, not played).
            size_t sounds = 0, missing = 0;
            std::string example;
            for (int32_t package : ctx.gameData->battlecryPackages())
                for (const auto& cry : ctx.gameData->battlecryCries(package))
                    for (const auto& s : ctx.gameData->audioSetSounds(cry.audioSet)) {
                        ++sounds;
                        if (!ctx.assets->exists(s.file)) {
                            ++missing;
                            std::printf("      missing battle cry sound %s (package %d, set %d)\n", s.file.c_str(), package, cry.audioSet);
                        } else if (example.empty()) {
                            example = s.file;
                        }
                    }
            bool decodes = false;
            if (!example.empty() && MIX_Init()) {
                const tr::Bytes file = ctx.assets->read(example);
                SDL_IOStream* io = SDL_IOFromConstMem(file.data(), file.size());
                MIX_Audio* audio = io ? MIX_LoadAudio_IO(nullptr, io, true, true) : nullptr;
                SDL_AudioSpec spec{};
                decodes = audio && MIX_GetAudioFormat(audio, &spec) && spec.freq > 0;
                if (audio) MIX_DestroyAudio(audio);
                MIX_Quit();
            }
            std::printf("      battle cry sounds: %zu, %zu missing; %s decodes %d\n", sounds, missing, example.c_str(), decodes ? 1 : 0);
            check(sounds > 0 && missing == 0 && decodes, "battle cry sounds present and playable");
        }

        // Loot panel: the shipped tables pass the server's checks; a weight edit saves and reads back; a new profile (group, item,
        // binding) saves and deletes again; a rule break blocks the save.
        check(showTab("Loot###Server.Loot"), "loot panel exists");
        if (server.loot_.loaded()) {
            LootEditor& loot = server.loot_;
            const auto initial = loot.validate(*server.database_);
            for (size_t k = 0; k < initial.size() && k < 5; ++k) std::printf("      loot problem: %s\n", initial[k].c_str());
            check(initial.empty(), "shipped loot tables pass the server's checks");
            loot.selected_ = loot.profiles_.edited.rows.front()[size_t(loot.profiles_.edited.column("profile_key"))].t;
            frames(editor, device, 3);
            DbTable& items = loot.items_.edited;
            const int weightColumn = items.column("weight");
            const int64_t weight = items.rows.front()[size_t(weightColumn)].asInt();
            items.rows.front()[size_t(weightColumn)] = DbValue::integer(weight + 7);
            std::string message;
            check(loot.changed() && server.hasUnsavedChanges() && loot.save(*server.database_, message) && !loot.changed(), "loot weight edit saves");
            const DbTable reread = server.database_->loadTable("loot_item");
            check(reread.rows.front()[size_t(weightColumn)].asInt() == weight + 7, "loot weight reads back");
            // A new profile with one group, one item and a binding on this map.
            const std::string key = "smoke_test_profile";
            const size_t profileCount = loot.profiles_.saved.rows.size();
            auto row =[](const DbTable& t) { return std::vector<DbValue>(t.columns.size(), DbValue::integer(0)); };
            std::vector<DbValue> profile = row(loot.profiles_.edited);
            for (const char* c : {"profile_key", "description", "content_revision", "provenance", "evidence_notes"})
                profile[size_t(loot.profiles_.edited.column(c))] = DbValue::text(c == std::string("profile_key") ? key : "smoke");
            loot.profiles_.edited.rows.push_back(profile);
            std::vector<DbValue> group = row(loot.groups_.edited);
            group[size_t(loot.groups_.edited.column("profile_key"))] = DbValue::text(key);
            group[size_t(loot.groups_.edited.column("group_key"))] = DbValue::text("consumable");
            group[size_t(loot.groups_.edited.column("kind"))] = DbValue::integer(3);
            group[size_t(loot.groups_.edited.column("chance_basis_points"))] = DbValue::integer(5000);
            group[size_t(loot.groups_.edited.column("minimum_rolls"))] = DbValue::integer(1);
            group[size_t(loot.groups_.edited.column("maximum_rolls"))] = DbValue::integer(1);
            loot.groups_.edited.rows.push_back(group);
            std::vector<DbValue> item = row(items);
            item[size_t(items.column("profile_key"))] = DbValue::text(key);
            item[size_t(items.column("group_key"))] = DbValue::text("consumable");
            item[size_t(items.column("item_template_id"))] = DbValue::integer(44917);         // medpack, a Normal-quality consumable
            for (const char* c : {"weight", "minimum_quantity", "maximum_quantity"}) item[size_t(items.column(c))] = DbValue::integer(1);
            items.rows.push_back(item);
            const int32_t creature = server.database_->creatureList().front().id;
            std::vector<DbValue> binding = row(loot.bindings_.edited);
            binding[size_t(loot.bindings_.edited.column("map_context_id"))] = DbValue::integer(server.serverContent_.mapContextId);
            binding[size_t(loot.bindings_.edited.column("creature_id"))] = DbValue::integer(creature);
            binding[size_t(loot.bindings_.edited.column("profile_key"))] = DbValue::text(key);
            const bool alreadyBound = !loot.profileFor(server.serverContent_.mapContextId, creature).empty();
            if (!alreadyBound) loot.bindings_.edited.rows.push_back(binding);
            loot.selected_ = key;
            frames(editor, device, 3);
            const auto added = loot.validate(*server.database_);
            for (size_t k = 0; k < added.size() && k < 5; ++k) std::printf("      loot problem: %s\n", added[k].c_str());
            check(added.empty() && loot.save(*server.database_, message), "new loot profile saves");
            check(loot.profiles_.saved.rows.size() == loot.profiles_.edited.rows.size() &&
                      (alreadyBound || loot.profileFor(server.serverContent_.mapContextId, creature) == key),
                  "new loot profile and binding read back");
            // A Junk group may pick at most once: the editor refuses to save that.
            for (auto& g : loot.groups_.edited.rows)
                if (g[size_t(loot.groups_.edited.column("profile_key"))].t == key) {
                    g[size_t(loot.groups_.edited.column("kind"))] = DbValue::integer(1);
                    g[size_t(loot.groups_.edited.column("maximum_rolls"))] = DbValue::integer(2);
                }
            check(!loot.save(*server.database_, message) && loot.changed(), "loot rule break blocks the save");
            loot.revert();
            // Delete it again.
            auto drop = [&](DbTable& t) {
                t.rows.erase(std::remove_if(t.rows.begin(), t.rows.end(), [&](const std::vector<DbValue>& r) { return r[size_t(t.column("profile_key"))].t == key; }),
                             t.rows.end());
            };
            drop(loot.bindings_.edited);
            drop(items);
            drop(loot.groups_.edited);
            drop(loot.profiles_.edited);
            check(loot.save(*server.database_, message) && server.database_->loadTable("loot_profile").rows.size() == profileCount,
                  "loot profile deleted again");
        }

        // Missions panel: select the first mission, draw its tree, edit an objective comment and save.
        // Item modules: the panel loads the four tables, the shipped data has no errors, an effect line renders as the client's tooltip,
        // an effect edit saves and reads back, an effect of a missing module is refused, then everything is put back.
        if (server.database_->hasTable("module_class")) {
            check(showTab("Crafting###Server.Crafting") && server.modules_.loaded(), "crafting panel exists and loads the modules");
            size_t errors = 0;
            for (const auto& p : server.modules_.validate()) errors += p.error ? 1 : 0;
            check(errors == 0, "shipped module tables have no errors");
            server.modules_.selected_ = 100001;
            frames(editor, device, 2);
            const std::vector<size_t> rows = server.modules_.effectRows(100001);
            const std::string line = rows.empty() ? "" : server.modules_.effectLine(ctx, rows.front(), 30);
            std::printf("      module 100001 effect line at level 30: %s\n", line.c_str());
            check(!rows.empty() && !line.empty() && line.find("%(") == std::string::npos && line.find("(the effect has no tooltip") == std::string::npos,
                  "module effect line built from the client's tooltip");
            if (!rows.empty()) {
                DbTable& e = server.modules_.effects_.edited;
                auto& row = e.rows[rows.front()];
                const int c = e.column("flat_value");
                const DbValue before = row[size_t(c)];
                row[size_t(c)] = DbValue::real(before.asReal() + 2.5);
                std::string message;
                check(server.modules_.changed() && server.modules_.save(*server.database_, message), "module effect edit saves");
                const DbTable reread = server.database_->loadTable("module_effect");
                bool found = false;
                for (const auto& r : reread.rows)
                    if (r[size_t(reread.column("id"))].asInt() == server.modules_.effects_.edited.rows[rows.front()][size_t(e.column("id"))].asInt())
                        found = std::fabs(r[size_t(c)].asReal() - (before.asReal() + 2.5)) < 1e-9;
                check(found, "module effect edit reads back");
                // An effect of a missing module: refused.
                auto orphan = server.modules_.effects_.edited.rows.front();
                orphan[size_t(e.column("id"))] = DbValue::integer(999999);
                orphan[size_t(e.column("module_id"))] = DbValue::integer(987654321);
                server.modules_.effects_.edited.rows.push_back(orphan);
                check(!server.modules_.save(*server.database_, message), "an effect of a missing module is refused");
                server.modules_.effects_.edited.rows.pop_back();
                server.modules_.effects_.edited.rows[rows.front()][size_t(c)] = before;
                check(server.modules_.save(*server.database_, message) && !server.modules_.changed(), "module effect put back");
            }
        }

        // Recipes: loaded, the client's own recipes read, the shipped rows compared with them; an edit shows as a difference, saves,
        // reads back, and "reset to the client's" puts it back.
        if (server.database_->hasTable("recipe")) {
            check(server.recipes_.loaded() && server.recipes_.errors(*server.database_).empty(), "recipes load with no errors");
            std::vector<tr::ClientRecipe> client;
            try { client = ctx.gameData->clientRecipes(); } catch (const std::exception&) {}
            size_t differ = 0;
            const DbTable& t = server.recipes_.recipes_.edited;
            for (const auto& row : t.rows)
                if (!server.recipes_.differences(row[size_t(t.column("id"))].asInt(), client).empty()) ++differ;
            std::printf("      recipes: %zu here, %zu in the client, %zu not as the client\n", t.rows.size(), client.size(), differ);
            check(!client.empty(), "the client's recipes read (generated.shared.recipe)");
            if (!t.rows.empty() && !client.empty()) {
                const int64_t id = t.rows.front()[size_t(t.column("id"))].asInt();
                const tr::ClientRecipe* c = nullptr;
                for (const auto& r : client)
                    if (r.templateId == id) c = &r;
                auto& row = server.recipes_.recipes_.edited.rows.front();
                const int column = t.column("min_level");
                row[size_t(column)] = DbValue::integer(row[size_t(column)].asInt() + 3);
                check(!server.recipes_.differences(id, client).empty(), "a recipe edit shows as not the client's");
                std::string message;
                check(server.recipes_.save(*server.database_, message), "recipe edit saves");
                const DbTable reread = server.database_->loadTable("recipe");
                bool found = false;
                for (const auto& r : reread.rows)
                    if (r[size_t(reread.column("id"))].asInt() == id) found = r[size_t(reread.column("min_level"))] == server.recipes_.recipes_.edited.rows.front()[size_t(column)];
                check(found, "recipe edit reads back");
                if (c) {
                    server.recipes_.resetToClient(id, *c);
                    check(server.recipes_.differences(id, client).empty() && server.recipes_.save(*server.database_, message), "recipe reset to the client's");
                }
            }
        }

        check(showTab("Missions###Server.Missions"), "missions panel exists");
        check(server.missions_.loaded(), "mission tables loaded");
        if (server.missions_.loaded()) {
            const DbTable& missions = server.missions_.tables_.front().edited;
            server.missions_.selectedMission_ = missions.rows.front()[size_t(missions.column("mission_id"))].asInt();
            server.missions_.selectedRevision_ = missions.rows.front()[size_t(missions.column("content_revision"))].t;
            frames(editor, device, 3);
            DbTable* objectives = nullptr;
            for (auto& t : server.missions_.tables_)
                if (t.edited.name == "mission_objective_definition") objectives = &t.edited;
            if (objectives && !objectives->rows.empty()) {
                // A value that differs from the stored one (an earlier run on the same copy leaves its edit saved).
                DbValue& comment = objectives->rows.front()[size_t(objectives->column("comment"))];
                const std::string written = comment == DbValue::text("smoke test objective") ? "smoke test objective 2" : "smoke test objective";
                comment = DbValue::text(written);
                frames(editor, device, 2);
                check(server.missions_.changed() && server.hasUnsavedChanges(), "mission edit marks unsaved changes");
                std::string message;
                check(server.missions_.save(*server.database_, message) && !server.missions_.changed(), "mission save succeeds");
                const DbTable reloaded = server.database_->loadTable("mission_objective_definition");
                bool found = false;
                for (const auto& row : reloaded.rows) found = found || row[size_t(reloaded.column("comment"))].t == written;
                check(found, "saved mission row reads back");
            }
            // The server's mission checks (MissionValidation): the shipped content passes; a required mission's objective without its
            // name text is reported and its save refused (the server would not report ready); an unreadable item intent too (the
            // server would not start); both put back.
            check(!server.missions_.validation().startupFails && server.missions_.validation().inactiveMissions.empty(), "mission checks pass on the database");
            DbTable* definitions = nullptr;
            DbTable* missionActions = nullptr;
            for (auto& t : server.missions_.tables_) {
                if (t.edited.name == "mission_content_definition") definitions = &t.edited;
                if (t.edited.name == "mission_action") missionActions = &t.edited;
            }
            if (objectives && definitions && missionActions) {
                // An objective of an enabled, required mission.
                std::vector<DbValue>* target = nullptr;
                for (auto& o : objectives->rows) {
                    for (const auto& d : definitions->rows)
                        if (d[size_t(definitions->column("mission_id"))] == o[size_t(objectives->column("mission_id"))] &&
                            d[size_t(definitions->column("content_revision"))] == o[size_t(objectives->column("content_revision"))] &&
                            d[size_t(definitions->column("enabled"))].asInt() == 1 && d[size_t(definitions->column("requirement"))].asInt() == 1)
                            target = &o;
                    if (target) break;
                }
                if (target) {
                    const DbValue before = (*target)[size_t(objectives->column("client_name_text_id"))];
                    (*target)[size_t(objectives->column("client_name_text_id"))] = DbValue::integer(0);
                    server.missions_.validationDirty_ = true;
                    frames(editor, device, 2);
                    bool reported = false;
                    for (const MissionDiagnostic& d : server.missions_.validation().diagnostics)
                        reported = reported || (d.code == "missing-client-text" && d.missionId == (*target)[size_t(objectives->column("mission_id"))].asInt());
                    std::string message;
                    const bool refused = !server.missions_.save(*server.database_, message);
                    check(reported && refused && message.find("reporting ready") != std::string::npos, "missing objective text reported, save refused");
                    (*target)[size_t(objectives->column("client_name_text_id"))] = before;
                    server.missions_.validationDirty_ = true;
                }
                const int intent = missionActions->column("item_intent");
                std::vector<DbValue>* action = nullptr;
                for (auto& a : missionActions->rows)
                    if (!a[size_t(intent)].isNull() && !action) action = &a;
                if (action) {
                    const DbValue before = (*action)[size_t(intent)];
                    (*action)[size_t(intent)] = DbValue::text("{\"$kind\":\"teleport\"}");
                    server.missions_.validationDirty_ = true;
                    std::string message;
                    const bool refused = !server.missions_.save(*server.database_, message);
                    check(server.missions_.validation().startupFails && refused && message.find("would not start") != std::string::npos,
                          "unreadable item intent: save refused (the server would not start)");
                    (*action)[size_t(intent)] = before;
                    server.missions_.validationDirty_ = true;
                }
                check(!server.missions_.changed() && server.missions_.validation().diagnostics.empty(), "mission content back as saved");
                // Reference pickers: an action's target objective is among the objectives its mission lists.
                const int targetColumn = missionActions->column("target_objective_id");
                bool listed = false, tried = false;
                for (const auto& a : missionActions->rows) {
                    if (a[size_t(targetColumn)].isNull()) continue;
                    tried = true;
                    const auto choices = server.missions_.referenceChoices(ctx, *missionActions, a, MissionEditor::missionReference("target_objective_id"));
                    for (const auto& c : choices) listed = listed || c.first == a[size_t(targetColumn)].asInt();
                    break;
                }
                check(tried && listed, "reference picker lists the action's target objective");
                // The catalog's scene phase: a scripted assignment made shareable (the Solis escort, 1407, whose public encounter
                // does not allow party joining) stops the server; the save is refused; put back.
                std::vector<DbValue>* escort = nullptr;
                for (auto& d : definitions->rows)
                    if (d[size_t(definitions->column("mission_id"))].asInt() == 1407 && d[size_t(definitions->column("enabled"))].asInt() == 1) escort = &d;
                if (escort) {
                    const DbValue before = (*escort)[size_t(definitions->column("shareable"))];
                    (*escort)[size_t(definitions->column("shareable"))] = DbValue::integer(1);
                    server.missions_.validationDirty_ = true;
                    bool reported = false;
                    for (const MissionDiagnostic& d : server.missions_.validation().diagnostics)
                        reported = reported || (d.startup && d.missionId == 1407 && d.message.find("scripted assignments must be nonshareable") != std::string::npos);
                    std::string message;
                    const bool refused = !server.missions_.save(*server.database_, message);
                    check(reported && refused, "shareable scripted assignment: scene check reported, save refused");
                    (*escort)[size_t(definitions->column("shareable"))] = before;
                    server.missions_.validationDirty_ = true;
                }
                check(!server.missions_.changed() && server.missions_.validation().diagnostics.empty(), "mission content back as saved after the scene check");
                // Player flags are picked from the flags the content uses, labelled by their uses, plus the server flag.
                bool milpas = false, bootcamp = false;
                for (const auto& f : server.missions_.playerFlagChoices()) {
                    milpas = milpas || (f.first == 530002 && f.second.find("set by 1390") != std::string::npos);
                    bootcamp = bootcamp || (f.first == 0x80000001ll && f.second.find("Bootcamp complete") != std::string::npos);
                }
                check(milpas && bootcamp, "player flag choices: the content's flags with their uses and the server flag");
                // New missions and objectives start with the mission text placeholder (ID_DEFAULT_TEXT): an id empty in every language
                // and named by no client mission table - 17240 in the shipped game.zip.
                const int64_t placeholder = server.missions_.placeholderTextId(ctx);
                bool placed = false;
                if (auto* missionTable = server.missions_.table("mission_content_definition"))
                    if (auto* objectiveTable = server.missions_.table("mission_objective_definition")) {
                        const auto mission = server.missions_.newRow(*missionTable, missionTable->edited, nullptr);
                        const auto objective = server.missions_.newRow(*objectiveTable, missionTable->edited, &missionTable->edited.rows.front());
                        const auto at = [](const DbTable& t, const std::vector<DbValue>& r, const char* c) { return r[size_t(t.column(c))].asInt(); };
                        placed = at(missionTable->edited, mission, "client_name_text_id") == placeholder &&
                                 at(objectiveTable->edited, objective, "client_name_text_id") == placeholder &&
                                 at(objectiveTable->edited, objective, "client_body_text_id") == placeholder;
                    }
                check(placeholder == 17240 && ctx.gameData->missionText(17240).empty() && placed,
                      "new missions and objectives start with the ID_DEFAULT_TEXT placeholder text");
            }
        }

        // Switch to the client workspace.
        editor.setActive(editor.client_.get());
        frames(editor, device, 3);
        check(dockspaceExists("ClientDockSpace"), "client layout built");
        check(editor.client_->viewport_.visible_, "client viewport drawn");
        check(!ctx.scene->showServer, "client viewport hides the server overlay");
        check(editor.client_->visibleEntities_.size() == ctx.map->map.entities.size(), "client entity table filled");
        saveViewport(ctx, device, outputPath("smoke_client.rgba").c_str());

        // Blender exchange: the panel draws; a model goes out to glTF (in the smoke output folder) and comes back unchanged; an import
        // previewed through the asset library's overrides is what the library then reads. Nothing is written to the game folder.
        {
            namespace fs = std::filesystem;
            const std::string model = "arch_forean_eloh_obelisk_v03.geo";
            const std::string gltf = outputPath("smoke_gltf") + "/" + "obelisk.gltf";
            std::error_code ec;
            fs::remove_all(outputPath("smoke_gltf"), ec);
            check(ctx.assets->exists(model), "Blender exchange: the test model is in the archives");
            const ModelExchangeReport report = exportModelGltf(*ctx.assets, model, modelOwnAnimations(*ctx.assets, model), gltf);
            check(report.written.size() >= 3 && fs::exists(gltf), "Blender exchange: export writes .gltf, .bin and textures");
            ModelImportResult imported = importModelGltf(*ctx.assets, gltf);
            check(!imported.files.empty() && imported.files[0].name == model, "Blender exchange: the import builds the model under its own name");
            bool sameModel = false, textureChanged = false;
            if (!imported.files.empty()) {
                const tr::GeoModel a = tr::readGeo(ctx.assets->read(model)), b = tr::readGeo(imported.files[0].data);
                sameModel = a.pieces.size() == b.pieces.size() && a.bones.size() == b.bones.size();
                for (size_t k = 0; sameModel && k < a.pieces.size(); ++k)
                    sameModel = a.pieces[k].vertices.size() == b.pieces[k].vertices.size() && a.pieces[k].indices == b.pieces[k].indices;
                for (const ImportedFile& f : imported.files) textureChanged = textureChanged || tr::toLowerAscii(f.name).find(".dds") != std::string::npos;
            }
            check(sameModel, "Blender exchange: an unedited round trip keeps pieces, vertex counts, indices and bones");
            check(!textureChanged, "Blender exchange: unedited textures are not written");
            {
                // Collision: a model with a walkable-surface volume keeps it through export and import (same triangles, same points).
                const std::string withCollision = "arch_atta_obelisk_historical_v01.geo";
                const std::string cgltf = outputPath("smoke_gltf") + "/collision/" + "obelisk_historical.gltf";
                exportModelGltf(*ctx.assets, withCollision, {}, cgltf);
                const ModelImportResult back = importModelGltf(*ctx.assets, cgltf);
                bool kept = false;
                if (!back.files.empty()) {
                    const tr::GeoFile a = tr::readGeoFile(ctx.assets->read(withCollision)), b = tr::readGeoFile(back.files[0].data);
                    for (const tr::GeoFileBone& ba : a.bones)
                        for (const tr::GeoFileBone& bb : b.bones)
                            if (ba.name == bb.name && !ba.boundingVolume.empty() && !bb.boundingVolume.empty()) {
                                const auto va = tr::readBoneVolumes(ba.boundingVolume), vb = tr::readBoneVolumes(bb.boundingVolume);
                                kept = va.size() == 1 && vb.size() == 1 && va[0].kind == vb[0].kind && va[0].indices.size() == vb[0].indices.size() &&
                                       std::fabs(va[0].radius - vb[0].radius) < 1e-3f;
                            }
                }
                check(kept, "Blender exchange: a model's collision volume survives export and import");
            }
            ctx.assets->setOverride(model, imported.files[0].data);
            check(ctx.assets->read(model) == imported.files[0].data, "Blender exchange: a previewed model overrides the archive's");
            ctx.assets->clearOverrides();
            check(!ctx.assets->hasOverride(model), "Blender exchange: overrides cleared");
            frames(editor, device, 2);
            check(true, "Blender exchange: (the panel is checked in the Assets workspace)");
        }

        // Collision checks (Collision.h, the Collision panel): the shipped map has no problems; each problem kind is recognised.
        {
            ClientWorkspace& client = *editor.client_;
            client.collisionCache_.clear();
            client.checkCollision();
            check(client.collisionEntitiesWith_ > 0 && client.collisionProblems_.empty(),
                  "collision: the shipped map's entities have collision and no problems");
            ModelCollision named;
            named.read = true;
            named.usedTriangles = 12;
            ModelCollision unnamed = named;
            unnamed.usedTriangles = 0;
            unnamed.droppedTriangles = 12;
            unnamed.unnamedBones = {"collision"};
            ModelCollision boxOnly;
            boxOnly.read = true;
            boxOnly.boxes = 1;
            ModelCollision none;
            none.read = true;
            check(collisionProblem(named, 0).empty() && !collisionProblem(named, 0x2).empty() && !collisionProblem(unnamed, 0).empty() &&
                      !collisionProblem(boxOnly, 0).empty() && collisionProblem(none, 0).empty(),
                  "collision: dropped surfaces, flag bit 1 and box-only volumes are problems; plain or no collision is not");
            client.selection_ = Selection{SelectionKind::MapEntity, 0};
            frames(editor, device, 2);                   // the Collision panel and the entity panel's section draw
            check(true, "collision: panel and entity section draw");
        }

        // Map editing: move, rotate, duplicate, delete, undo; save into a COPY of the map folder (never the game's) and read back.
        {
            ClientWorkspace& client = *editor.client_;
            namespace fs = std::filesystem;
            const fs::path copyFolder = fs::path(outputPath("smoke_map")) / ctx.map->name;
            std::error_code ec;
            fs::remove_all(copyFolder.parent_path(), ec);
            fs::create_directories(copyFolder, ec);
            for (const auto& f : fs::directory_iterator(ctx.map->folder, ec))
                if (tr::toLowerAscii(f.path().extension().string()) == ".map") fs::copy_file(f.path(), copyFolder / f.path().filename(), ec);
            const std::string realFolder = ctx.map->folder;
            ctx.map->folder = copyFolder.string();
            const size_t count = ctx.map->map.entities.size();
            client.selection_ = Selection{SelectionKind::MapEntity, 0};
            const tr::Vec3 before = ctx.map->map.entities[0].location;
            client.beginEdit();
            client.selectedPosition()->x += 5.0f;
            client.contentChanged();
            *client.selectedRotation() += 1.5707963f;            // 90 degrees about the vertical
            client.contentChanged();
            client.duplicateSelected();
            check(ctx.map->map.entities.size() == count + 1 && client.hasUnsavedChanges(), "map entity moved, rotated and duplicated");
            client.deleteSelected();                              // the duplicate (selected after duplicating)
            check(ctx.map->map.entities.size() == count, "duplicate deleted");
            client.undo();
            check(ctx.map->map.entities.size() == count + 1, "undo brings the duplicate back");
            client.redo();
            frames(editor, device, 2);
            const tr::MapEntity edited = ctx.map->map.entities[0];
            const bool saved = client.saveMap();
            const fs::path written = copyFolder / (ctx.map->name + ".map");
            tr::MapFile reread;
            try { reread = tr::readMap(written.string()); } catch (const std::exception&) {}
            fs::path original = written;
            original += ".rasaedit-original";
            const bool backup = fs::exists(original, ec);
            std::printf("      map save: %d, %zu entities read back, entity 0 x %.2f -> %.2f, backup %d\n", saved ? 1 : 0, reread.entities.size(),
                        before.x, reread.entities.empty() ? 0.0f : reread.entities[0].location.x, backup ? 1 : 0);
            check(saved && !client.hasUnsavedChanges() && reread.entities.size() == count && reread.entities[0].location.x == edited.location.x &&
                      reread.entities[0].orientation.y == edited.orientation.y && backup,
                  "map saved to a copy, read back with the edits, original kept");
            // Attached lights (models' contact-point lights): every lit entity lists them with their template and point, and a click on a
            // light's marker (a box corner) selects the entity and that light.
            {
                size_t litEntities = 0, attached = 0, named = 0, picks = 0, pickedRight = 0;
                const bool markersBefore = ctx.scene->showLightMarkers;
                ctx.scene->showLightMarkers = true;
                for (size_t k = 0; k < ctx.map->map.entities.size(); ++k) {
                    const std::vector<SceneView::AttachedLight> lights = ctx.scene->entityAttachedLights(k);
                    if (lights.empty()) continue;
                    ++litEntities;
                    attached += lights.size();
                    for (const SceneView::AttachedLight& a : lights)
                        if (a.source == SceneView::AttachedLight::Source::StatePackage || (!a.templateFile.empty() && !a.contactPoint.empty())) ++named;
                    if (picks >= 20) continue;
                    const size_t j = lights.size() - 1;
                    const tr::Vec3 corner = add(lights[j].light.position, tr::Vec3{0.25f, 0.25f, 0.25f});
                    ViewCamera& cam = ctx.scene->camera();          // 2 m back from the corner along the current view
                    cam.pitch = -0.3f;
                    cam.position = subtract(corner, scaled(cam.forward(), 2.0f));
                    ctx.scene->attachedLightFocus = -1;
                    const Selection s = ctx.scene->pick(0.0f, 0.0f);
                    ++picks;
                    if (s.kind == SelectionKind::MapEntity && s.index == k && ctx.scene->attachedLightEntity == k &&
                        ctx.scene->attachedLightFocus >= 0 &&
                        ctx.scene->entityAttachedLights(k)[size_t(ctx.scene->attachedLightFocus)].light.position.x == lights[j].light.position.x)
                        ++pickedRight;
                }
                ctx.scene->showLightMarkers = markersBefore;
                std::printf("      attached lights: %zu entities, %zu lights (%zu with source), marker picks %zu / %zu\n", litEntities, attached, named,
                            pickedRight, picks);
                check(litEntities > 0 && named == attached && picks > 0 && pickedRight * 2 >= picks,
                      "attached lights listed with their source; clicking a marker selects the entity and the light");
            }
            // Lights: move light 0, duplicate it; save writes lights.xml (copied into the test folder first) and keeps the original.
            fs::copy_file(fs::path(realFolder) / "lights.xml", copyFolder / "lights.xml", ec);
            const size_t lightCount = ctx.scene->mapLights().size();
            if (lightCount > 0) {
                client.selection_ = Selection{SelectionKind::MapLight, 0};
                const tr::Vec3 lightBefore = ctx.scene->mapLights()[0].position;
                client.beginEdit();
                tr::Vec3* lp = client.selectedPosition();
                if (lp) lp->x += 4.0f;
                client.contentChanged();
                client.duplicateSelected();
                const bool duplicated = ctx.scene->mapLights().size() == lightCount + 1 && client.selection_.index == lightCount;
                const bool lightSaved = client.saveMap();
                std::vector<tr::PlacedLight> reread;
                try { reread = tr::readLights(tr::readFile((copyFolder / "lights.xml").string())); } catch (const std::exception&) {}
                const bool lightBackup = fs::exists(copyFolder / "lights.xml.rasaedit-original", ec);
                std::printf("      lights: %zu -> %zu read back, light 0 x %.2f -> %.2f, backup %d\n", lightCount, reread.size(), lightBefore.x,
                            reread.empty() ? 0.0f : reread[0].position.x, lightBackup ? 1 : 0);
                check(lp && duplicated && lightSaved && reread.size() == lightCount + 1 && std::fabs(reread[0].position.x - (lightBefore.x + 4.0f)) < 1e-3f &&
                          lightBackup,
                      "light moved, duplicated, saved to a copy and read back");
                // The light inspector's modifier editor draws for a light with tracks and for one with ID 0; adding a track to a light
                // without any gives it one that readLightModifiers reads, and undo takes it away again.
                size_t withTracks = SIZE_MAX, plain = SIZE_MAX;
                const tr::LightsDocument doc(ctx.map->lightsXml);
                for (size_t l = 0; l < doc.count(); ++l) {
                    const bool hasId = ctx.scene->mapLights()[l].id != 0;
                    if (hasId && !doc.modTracks(l).empty() && withTracks == SIZE_MAX) withTracks = l;
                    if (hasId && doc.modTracks(l).empty() && plain == SIZE_MAX) plain = l;
                }
                bool drawn = true;
                for (size_t l : {withTracks, plain}) {
                    if (l == SIZE_MAX) continue;
                    client.selection_ = Selection{SelectionKind::MapLight, l};
                    frames(editor, device, 2);
                    drawn = drawn && client.selection_.kind == SelectionKind::MapLight;
                }
                bool added = false;
                if (plain != SIZE_MAX) {
                    const uint64_t id = ctx.scene->mapLights()[plain].id;
                    const size_t before = tr::readLightModifiers(ctx.map->lightsXml).size();
                    tr::LightsDocument edit(ctx.map->lightsXml);
                    tr::LightModTrack t;
                    t.className = "IntensityModifier";
                    t.properties = {{"Enabled", "true", "bool"}, {"Intensity1", "1.0000000", "float"}, {"Intensity2", "0.2000000", "float"}};
                    t.keys = {{"0", "0"}, {"0.5", "1"}};
                    client.beginEdit();
                    if (edit.addModTrack(plain, t)) {
                        ctx.map->lightsXml = edit.bytes();
                        ctx.scene->reloadMapLights();          // as the inspector does (ClientWorkspace::lightsChanged)
                    }
                    size_t mine = 0;
                    for (const auto& m : tr::readLightModifiers(ctx.map->lightsXml)) mine += m.lightId == id ? 1 : 0;
                    added = mine == 1 && tr::readLightModifiers(ctx.map->lightsXml).size() == before + 1 && ctx.scene->mapLightModifierTracks(ctx.scene->mapLights()[plain]) == 1;
                    client.undo();
                    added = added && tr::readLightModifiers(ctx.map->lightsXml).size() == before;
                }
                check(drawn && (plain == SIZE_MAX || added), "light modifiers: the editor draws, a new track is read and plays, undo removes it");
            }
            // Sound emitters: select one (the inspector draws), move it, duplicate it, add a new one; save writes audioemitters.xml (copied
            // into the test folder first) and keeps the original; it reads back.
            fs::copy_file(fs::path(realFolder) / "audioemitters.xml", copyFolder / "audioemitters.xml", ec);
            {
                const size_t before = ctx.scene->audioEmitters().size();
                bool ok = true;
                tr::Vec3 moved{};
                if (before > 0) {
                    client.selection_ = Selection{SelectionKind::AudioEmitter, 0};
                    frames(editor, device, 2);
                    client.beginEdit();
                    tr::Vec3* ep = client.selectedPosition();
                    if (ep) ep->x += 5.0f;
                    client.contentChanged();
                    moved = ctx.scene->audioEmitters()[0].position;
                    client.duplicateSelected();
                    ok = ep && ctx.scene->audioEmitters().size() == before + 1 && client.selection_.index == before;
                }
                client.selection_ = Selection{};
                client.addEmitter();
                frames(editor, device, 2);
                const size_t now = ctx.scene->audioEmitters().size();
                ok = ok && now == before + (before > 0 ? 2 : 1) && client.selection_.kind == SelectionKind::AudioEmitter;
                const bool saved = client.saveMap();
                std::vector<tr::AudioEmitter> reread;
                try { reread = tr::readAudioEmitters(tr::readFile((copyFolder / "audioemitters.xml").string())); } catch (const std::exception&) {}
                const bool backup = fs::exists(copyFolder / "audioemitters.xml.rasaedit-original", ec);
                std::printf("      sound emitters: %zu -> %zu read back, backup %d\n", before, reread.size(), backup ? 1 : 0);
                check(ok && saved && reread.size() == now && backup && (before == 0 || std::fabs(reread[0].position.x - moved.x) < 1e-3f),
                      "sound emitter moved, duplicated, added, saved to a copy and read back");
            }
            // PVS: deleting the largest drawn entity affects rows that saw it; three of them rebuilt (merged into the shipped rows, so
            // nothing visible before is lost); the .vis saves with the map (copied into the test folder first) and reads back.
            {
                fs::path visName = fs::path(ctx.map->name + ".vis");
                for (const auto& f : fs::directory_iterator(realFolder, ec))
                    if (tr::toLowerAscii(f.path().filename().string()) == tr::toLowerAscii(visName.string())) fs::copy_file(f.path(), copyFolder / f.path().filename(), ec), visName = f.path().filename();
                ctx.scene->loadPending(1e9);
                client.pvsBuilder_ = std::make_unique<PvsBuilder>(ctx.device, *ctx.scene, *ctx.map, ctx.map->vis);
                size_t largest = SIZE_MAX;
                float largestSize = 0;
                for (size_t k = 0; k < ctx.map->map.entities.size(); ++k) {
                    if (!ctx.scene->entityHasModel(k)) continue;
                    const tr::Bounds b = PvsBuilder::entityWorldBox(ctx.map->map.entities[k]);
                    const float size = (b.max.x - b.min.x) + (b.max.y - b.min.y) + (b.max.z - b.min.z);
                    if (size > largestSize && size < 400.0f) { largestSize = size; largest = k; }
                }
                const tr::VisFile shipped = ctx.map->vis;
                bool ok = largest != SIZE_MAX;
                std::vector<uint32_t> affected;
                if (ok) {
                    client.selection_ = Selection{SelectionKind::MapEntity, largest};
                    client.deleteSelected();
                    affected = client.pvsAffectedRows();
                    ok = !affected.empty();
                }
                std::vector<uint32_t> some(affected.begin(), affected.begin() + std::min<size_t>(3, affected.size()));
                bool superset = true;
                if (ok) {
                    client.pvsViewsPerFrame_ = 100000;
                    client.pvsStartRebuild(some);
                    for (int guard = 0; guard < 100 && !client.pvsQueue_.empty(); ++guard) client.pvsStep();
                    for (uint32_t r : some)
                        for (size_t w = 0; w < shipped.rows[r].words.size(); ++w)
                            if ((shipped.rows[r].words[w] & ~ctx.map->vis.rows[r].words[w]) != 0) superset = false;
                }
                frames(editor, device, 2);
                const bool saved = ok && client.saveMap();
                tr::VisFile reread;
                try { reread = tr::readVis((copyFolder / visName).string()); } catch (const std::exception&) {}
                bool same = reread.rows.size() == ctx.map->vis.rows.size();
                for (size_t r = 0; same && r < reread.rows.size(); ++r) same = reread.rows[r].words == ctx.map->vis.rows[r].words;
                fs::path visBackup = copyFolder / visName;
                visBackup += ".rasaedit-original";
                std::printf("      pvs: deleted entity %zu (box size %.0f m), %zu rows affected, %zu rebuilt, superset %d, saved %d, read back %d\n", largest, largestSize,
                            affected.size(), some.size(), superset ? 1 : 0, saved ? 1 : 0, same ? 1 : 0);
                check(ok && superset && saved && same && fs::exists(visBackup, ec) && !client.pvsChanged_,
                      "PVS rows affected by a deletion, rebuilt merged, saved with the map and read back");
            }
            // Terrain layers: a layer copied from another map (with its clutter), two painted layers swapped, a painted layer's delete
            // refused, undo / redo; the panel and its pickers draw; saved into a COPY of the terrain archive and read back.
            if (ctx.map->terrainArchive) {
                const fs::path realArchive = ctx.map->terrainArchive->path();
                const fs::path copyArchive = copyFolder / realArchive.filename();
                fs::copy_file(realArchive, copyArchive, fs::copy_options::overwrite_existing, ec);
                ctx.map->terrainArchive = std::make_unique<tr::GlmArchive>(copyArchive.string());
                const std::vector<tr::TextureLayer> layersBefore = ctx.map->textureLayers;
                const std::vector<tr::TerrainSample> samplesBefore = ctx.map->terrain.allSamples();
                std::vector<uint64_t> use(layersBefore.size(), 0);
                for (const tr::TerrainSample& sm : samplesBefore)
                    for (int slot = 0; slot < 4; ++slot) {
                        const tr::TextureLayerInfo& b = tr::sampleLayer(sm, slot);
                        if (b.opacity > 0 && b.channelId >= 1 && b.channelId <= use.size()) ++use[b.channelId - 1];
                    }
                std::vector<size_t> painted;
                for (size_t k = 0; k < use.size(); ++k)
                    if (use[k] > 0) painted.push_back(k);
                const TerrainPalette& palette = client.terrainPalette();
                std::string fromMap;
                size_t fromLayer = 0;
                for (const TerrainMapLayers& m : palette.maps) {
                    if (tr::toLowerAscii(m.map) == tr::toLowerAscii(ctx.map->name)) continue;
                    for (size_t k = 0; k < m.layers.size() && fromMap.empty(); ++k)
                        if (!m.layers[k].tribbleSets.empty()) fromMap = m.map, fromLayer = k;
                    if (!fromMap.empty()) break;
                }
                bool ok = painted.size() >= 2 && !fromMap.empty() && palette.textures.size() > 100;
                ok = ok && client.copyTerrainLayer(fromMap, fromLayer);
                ok = ok && ctx.map->textureLayers.size() == layersBefore.size() + 1;
                const size_t a = ok ? painted[0] : 0, b = a + 1;
                ok = ok && client.moveTerrainLayer(a, +1);
                const bool refused = ok && !client.deleteTerrainLayer(b);            // layer a, now at b, is painted
                const auto slotsMatch = [&]() {
                    // Every painted slot still names a layer with the texture it had.
                    for (size_t k = 0; k < samplesBefore.size(); ++k)
                        for (int slot = 0; slot < 4; ++slot) {
                            const tr::TextureLayerInfo& was = tr::sampleLayer(samplesBefore[k], slot);
                            const tr::TerrainSample nowSample = ctx.map->terrain.sampleAtIndex(k);
                            const tr::TextureLayerInfo& now = tr::sampleLayer(nowSample, slot);
                            if (was.opacity == 0 || was.channelId == 0 || was.channelId > layersBefore.size()) continue;
                            if (now.channelId == 0 || now.channelId > ctx.map->textureLayers.size() ||
                                ctx.map->textureLayers[now.channelId - 1].textureName != layersBefore[was.channelId - 1].textureName)
                                return false;
                        }
                    return true;
                };
                const bool movedOk = ok && slotsMatch() && ctx.map->terrain.sampleAtIndex(0).word == samplesBefore[0].word;
                client.undo();
                client.undo();
                const std::vector<tr::TerrainSample> samplesUndone = ctx.map->terrain.allSamples();
                const bool undone = ctx.map->textureLayers.size() == layersBefore.size() && samplesUndone.size() == samplesBefore.size() &&
                                    std::equal(samplesBefore.begin(), samplesBefore.end(), samplesUndone.begin(),
                                               [](const tr::TerrainSample& x, const tr::TerrainSample& y) { return std::memcmp(&x, &y, sizeof x) == 0; });
                client.redo();
                client.redo();
                const bool redone = ctx.map->textureLayers.size() == layersBefore.size() + 1 && slotsMatch();
                client.selectedLayer_ = int(ctx.map->textureLayers.size()) - 1;
                client.texturePick_ = ClientWorkspace::TexturePick::LayerTexture;
                client.layerPickOpen_ = true;
                frames(editor, device, 4);                                      // panel, editor, texture and layer pickers draw
                client.texturePick_ = ClientWorkspace::TexturePick::None;
                client.layerPickOpen_ = false;
                const bool saved = ok && client.saveMap();
                bool readBack = false;
                try {
                    const tr::GlmArchive check(copyArchive.string());
                    const std::vector<tr::TextureLayer> readLayers = tr::readTextureLayers(check);
                    const std::vector<tr::TerrainSample> readSamples = tr::readTerrain(check).allSamples();
                    const std::vector<tr::TerrainSample> currentSamples = ctx.map->terrain.allSamples();
                    readBack = readLayers.size() == ctx.map->textureLayers.size() && readLayers.back().textureName == ctx.map->textureLayers.back().textureName &&
                               readSamples.size() == currentSamples.size() &&
                               std::equal(readSamples.begin(), readSamples.end(), currentSamples.begin(),
                                          [](const tr::TerrainSample& x, const tr::TerrainSample& y) { return std::memcmp(&x, &y, sizeof x) == 0; });
                    for (const std::string& set : readLayers.back().tribbleSets)
                        readBack = readBack && std::any_of(ctx.map->tribbleSets.begin(), ctx.map->tribbleSets.end(), [&](const tr::TribbleSet& t) { return t.name == set; });
                } catch (const std::exception&) {}
                fs::path archiveBackup = copyArchive;
                archiveBackup += ".rasaedit-original";
                std::printf("      terrain layers: %zu -> %zu (copied layer %zu of %s), swapped %zu / %zu, delete refused %d, undo %d, redo %d, saved %d, read back %d\n",
                            layersBefore.size(), ctx.map->textureLayers.size(), fromLayer + 1, fromMap.c_str(), a + 1, b + 1, refused ? 1 : 0, undone ? 1 : 0,
                            redone ? 1 : 0, saved ? 1 : 0, readBack ? 1 : 0);
                check(ok && movedOk && refused && undone && redone && saved && readBack && fs::exists(archiveBackup, ec) &&
                          fs::exists(realArchive, ec),
                      "terrain layers: copied with clutter, swapped, delete refused, undo / redo, saved into a copy of the archive and read back");
                // Back to the game's archive and layers (the scene keeps what it drew; the map is reloaded by later sections as needed).
                ctx.map->terrainArchive = std::make_unique<tr::GlmArchive>(realArchive.string());
                ctx.map->terrain = tr::readTerrain(*ctx.map->terrainArchive);
                ctx.map->textureLayers = tr::readTextureLayers(*ctx.map->terrainArchive);
                ctx.map->tribbleSets = tr::readTribbleSets(*ctx.map->terrainArchive);
                client.terrainLayersReset();
                ctx.scene->refreshTerrainLayers();
            }
            // Terrain painting: a stroke paints a layer in (one undo step), a stroke that changes nothing makes none, a layer move after
            // it and undo / redo keep the painting with its layer, fill + undo; saved into a COPY of the terrain archive and read back.
            if (ctx.map->terrainArchive && ctx.map->textureLayers.size() >= 3) {
                const fs::path realArchive = ctx.map->terrainArchive->path();
                const fs::path copyArchive = copyFolder / ("paint_" + realArchive.filename().string());
                fs::copy_file(realArchive, copyArchive, fs::copy_options::overwrite_existing, ec);
                ctx.map->terrainArchive = std::make_unique<tr::GlmArchive>(copyArchive.string());
                client.terrainLayersReset();
                tr::Terrain& t = ctx.map->terrain;
                const std::vector<tr::TerrainSample> original = t.allSamples();
                const auto sameAs = [&](const std::vector<tr::TerrainSample>& v) {
                    const std::vector<tr::TerrainSample> now = t.allSamples();
                    return now.size() == v.size() && std::memcmp(now.data(), v.data(), v.size() * sizeof(tr::TerrainSample)) == 0;
                };
                // A sample in the middle of the terrain; paint a layer it does not show most.
                uint32_t row = t.boundedRows() / 2, column = t.boundedColumns() / 2;
                while (column + 1 < t.boundedColumns() && !t.hasData(row, column)) ++column;
                const tr::Vec3 point{t.worldX(column), 0.0f, t.worldZ(row)};
                const std::vector<LayerRelativeOpacity> there = sampleRelativeOpacities(t.sampleAt(row, column));
                int most = there.empty() ? 1 : std::max_element(there.begin(), there.end(), [](auto& a, auto& b) { return a.relativeOpacity < b.relativeOpacity; })->layer;
                const int layer = most % int(ctx.map->textureLayers.size()) + 1;
                const auto relativeOpacityAt = [&](int l) {
                    const tr::TerrainSample s = t.sampleAt(row, column);
                    for (int k = 0; k < 4; ++k)
                        if (tr::sampleLayer(s, k).channelId == l) return int(tr::slotRelativeOpacity(s, k));
                    return 0;
                };
                const std::string paintedTexture = ctx.map->textureLayers[size_t(layer - 1)].textureName;
                const auto textureRelativeOpacity = [&]() {    // the painted texture's relative opacity at the point, whatever its layer number
                    for (size_t k = 0; k < ctx.map->textureLayers.size(); ++k)
                        if (ctx.map->textureLayers[k].textureName == paintedTexture && relativeOpacityAt(int(k) + 1) >= 254) return true;
                    return false;
                };
                client.selectedLayer_ = layer - 1;
                client.setBrushToLayer(size_t(layer - 1));
                client.paintTool = 1;
                client.paintBrush.radius = 6.0f;
                client.paintBrush.strength = 1.0f;
                client.paintBrush.hardness = 1.0f;
                const size_t undoBefore = client.undoStack_.size();
                bool ok = client.paintDab(point) && client.paintDab(tr::Vec3{point.x + 3.0f, 0.0f, point.z});
                client.paintEndStroke();
                const bool painted = ok && relativeOpacityAt(layer) >= 254 && client.undoStack_.size() == undoBefore + 1 && client.hasUnsavedChanges();
                client.paintTool = 2;                   // erasing the only layer left there changes nothing: no undo step
                client.paintBrush.radius = 1.0f;
                client.paintDab(point);
                client.paintEndStroke();
                const bool noStep = client.undoStack_.size() == undoBefore + 1 && relativeOpacityAt(layer) >= 254;
                const std::vector<tr::TerrainSample> paintedSamples = t.allSamples();
                frames(editor, device, 3);              // the panel's paint section, the region upload
                ok = ok && client.moveTerrainLayer(size_t(layer - 1), layer - 1 > 0 ? -1 : +1);
                const bool movedKeeps = ok && textureRelativeOpacity();
                client.syncBrushLayers();               // the brush follows its layer to its new number
                const int brushNow = client.paintBrush.slot0.channelId;
                const bool brushFollows = brushNow >= 1 && size_t(brushNow) <= ctx.map->textureLayers.size() &&
                                          ctx.map->textureLayers[size_t(brushNow - 1)].textureName == paintedTexture;
                client.paintTool = 3;                   // pick: the brush takes the painted spot's slots, the terrain unchanged
                const std::vector<tr::TerrainSample> beforePick = t.allSamples();
                client.paintDab(point);
                client.paintDab(tr::Vec3{point.x + 1.0f, 0.0f, point.z});   // the rest of the press paints nothing
                client.paintEndStroke();
                const tr::TerrainSample pickedFrom = t.sampleAt(row, column);
                bool picked = client.paintTool == 1 && sameAs(beforePick);
                for (int k = 0; k < 4; ++k) {
                    const tr::TextureLayerInfo& b = tr::sampleLayer(pickedFrom, k);
                    const BrushLayer& p = brushSlot(client.paintBrush, k);
                    if (b.opacity > 0 && (p.channelId != b.channelId || p.opacity != b.opacity)) picked = false;
                }
                client.paintTool = 1;
                client.undo();
                client.undo();
                const bool undone = sameAs(original) && client.undoStack_.size() == undoBefore;
                client.redo();
                const bool redone = sameAs(paintedSamples);
                client.redo();
                const bool redoneMoved = textureRelativeOpacity();
                const std::vector<tr::TerrainSample> beforeFill = t.allSamples();
                ok = ok && client.fillTerrainLayer(0);
                const bool filled = ok && relativeOpacityAt(1) >= 254;
                client.undo();
                const bool fillUndone = sameAs(beforeFill);
                frames(editor, device, 2);
                const bool saved = client.saveMap();
                bool readBack = false;
                try {
                    const tr::GlmArchive check(copyArchive.string());
                    const tr::Terrain read = tr::readTerrain(check);
                    const std::vector<tr::TerrainSample> a = read.allSamples(), b = t.allSamples();
                    readBack = a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(tr::TerrainSample)) == 0 && !sameAs(original);
                } catch (const std::exception&) {}
                std::printf("      terrain paint: layer %d at (%.0f, %.0f) painted %d, no-change stroke no step %d, kept over a layer move %d, undo %d, "
                            "redo %d / %d, fill %d undone %d, saved %d, read back %d\n",
                            layer, point.x, point.z, painted ? 1 : 0, noStep ? 1 : 0, movedKeeps ? 1 : 0, undone ? 1 : 0, redone ? 1 : 0,
                            redoneMoved ? 1 : 0, filled ? 1 : 0, fillUndone ? 1 : 0, saved ? 1 : 0, readBack ? 1 : 0);
                std::printf("      terrain brush: follows a layer move %d, pick %d\n", brushFollows ? 1 : 0, picked ? 1 : 0);
                check(brushFollows && picked, "terrain brush: its layer follows a layer move; Pick loads a sample without painting");
                check(painted && noStep && movedKeeps && undone && redone && redoneMoved && filled && fillUndone && saved && readBack,
                      "terrain paint: stroke, undo / redo across a layer move, fill, saved into a copy of the archive and read back");

                // Clutter sets (still on the copy): a new set with one model, grown by layer 1, renamed (the layer follows), a model value
                // edited, saved and read back; deleted (the layer's reference goes) and the delete undone.
                {
                    const size_t setsBefore = client.tribbleBlocks_.size();
                    tr::TribbleSet fresh;
                    fresh.name = "Smoke clutter";
                    fresh.format = 5;
                    tr::TribbleLayer grass;
                    grass.geoName = "flora_foreas_gen_grass01_v01.geo";
                    grass.density = 0.2f;
                    grass.flags = 1;
                    grass.castsShadows = 1;
                    fresh.tribbleVec.push_back(grass);
                    bool ok2 = client.addClutterSet(fresh) && client.tribbleBlocks_.size() == setsBefore + 1;
                    tr::TextureLayer first = ctx.map->textureLayers[0];
                    first.tribbleSets.push_back("Smoke clutter");
                    ok2 = ok2 && client.setTerrainLayer(0, first);
                    const size_t index = client.tribbleBlocks_.size() - 1;
                    ok2 = ok2 && client.renameClutterSet(index, "Smoke clutter 2");
                    const auto countIn = [&](size_t layer, const char* name) {
                        const std::vector<std::string>& v = ctx.map->textureLayers[layer].tribbleSets;
                        return std::count(v.begin(), v.end(), std::string(name));
                    };
                    const bool renamed = countIn(0, "Smoke clutter 2") == 1 && countIn(0, "Smoke clutter") == 0;
                    tr::TribbleSet edited = tr::parseTribbleSetBlock(client.tribbleBlocks_[index]);
                    edited.tribbleVec[0].flags = 0;                       // not swaying
                    edited.tribbleVec[0].fadeDistance = 42.0f;
                    ok2 = ok2 && client.setClutterSet(index, edited);
                    const auto parsedNow = std::find_if(ctx.map->tribbleSets.begin(), ctx.map->tribbleSets.end(),
                                                        [](const tr::TribbleSet& s) { return s.name == "Smoke clutter 2"; });
                    const bool live = parsedNow != ctx.map->tribbleSets.end() && parsedNow->tribbleVec.size() == 1 &&
                                      !tr::tribbleSwaying(parsedNow->tribbleVec[0]) && parsedNow->tribbleVec[0].fadeDistance == 42.0f;
                    frames(editor, device, 2);
                    const bool saved2 = client.saveMap();
                    bool readBack2 = false;
                    try {
                        const tr::GlmArchive check2(copyArchive.string());
                        const std::vector<tr::TribbleSet> sets = tr::readTribbleSets(check2);
                        const std::vector<tr::TextureLayer> layers = tr::readTextureLayers(check2);
                        const auto it = std::find_if(sets.begin(), sets.end(), [](const tr::TribbleSet& s) { return s.name == "Smoke clutter 2"; });
                        readBack2 = sets.size() == setsBefore + 1 && it != sets.end() && it->tribbleVec.size() == 1 &&
                                    it->tribbleVec[0].geoName == grass.geoName && it->tribbleVec[0].density == 0.2f &&
                                    it->tribbleVec[0].fadeDistance == 42.0f && !tr::tribbleSwaying(it->tribbleVec[0]) &&
                                    std::count(layers[0].tribbleSets.begin(), layers[0].tribbleSets.end(), std::string("Smoke clutter 2")) == 1;
                    } catch (const std::exception&) {}
                    const size_t undoDepth = client.undoStack_.size();
                    ok2 = ok2 && client.deleteClutterSet(index);
                    const bool deleted = client.tribbleBlocks_.size() == setsBefore &&
                                         countIn(0, "Smoke clutter 2") == 0 &&
                                         client.undoStack_.size() == undoDepth + 1;
                    client.undo();
                    const bool undone2 = client.tribbleBlocks_.size() == setsBefore + 1 &&
                                         countIn(0, "Smoke clutter 2") == 1;
                    std::printf("      clutter sets: added %d, renamed with its layer %d, edited live %d, saved %d, read back %d, deleted %d, undone %d\n",
                                ok2 ? 1 : 0, renamed ? 1 : 0, live ? 1 : 0, saved2 ? 1 : 0, readBack2 ? 1 : 0, deleted ? 1 : 0, undone2 ? 1 : 0);
                    check(ok2 && renamed && live && saved2 && readBack2 && deleted && undone2,
                          "clutter sets: add, rename (layers follow), edit a model, save into the copy and read back, delete + undo");
                }
                client.paintTool = 0;
                ctx.map->terrainArchive = std::make_unique<tr::GlmArchive>(realArchive.string());
                ctx.map->terrain = tr::readTerrain(*ctx.map->terrainArchive);
                ctx.map->textureLayers = tr::readTextureLayers(*ctx.map->terrainArchive);
                ctx.map->tribbleSets = tr::readTribbleSets(*ctx.map->terrainArchive);
                client.terrainLayersReset();
                ctx.scene->refreshTerrainLayers();
            }
            ctx.map->folder = realFolder;
        }

        // Assets workspace: "Open in Assets" from the Client workspace selects the model there and the Blender panel offers it; then
        // previews of a model (rendered by its own scene and renderer), a texture and sounds.
        {
            ctx.showAssetRequest = "arch_forean_eloh_obelisk_v03.geo";
            frames(editor, device, 3);
            AssetsWorkspace& assets = *editor.assets_;
            check(editor.active_ == &assets && dockspaceExists("AssetsDockSpace"), "Open in Assets switches to the Assets workspace");
            check(assets.selected() == "arch_forean_eloh_obelisk_v03.geo" && assets.blender_.exportModel_ == assets.selected(),
                  "the Assets browser selects the model and the Blender panel offers it for export");
            std::printf("      Assets browser: %zu files, %zu kinds, %zu indexed by the library\n", assets.names_.size(), assets.kinds_.size(),
                        ctx.assets->indexedCount());
            check(assets.names_.size() == ctx.assets->indexedCount() && assets.kinds_.size() > 10, "the Assets browser lists every file of the game, by kind");
            size_t models = 0;
            for (const auto& k : assets.kinds_) models += k.extension == ".geo" ? k.count : 0;
            check(models > 7000, "the browser's models kind counts every .geo");
            {
                // The Blender panel knows what each kind of model is and which animations the game's files tie to it.
                struct Case {
                    const char* model;
                    const char* kindStarts;
                };
                const Case cases[] = {{"avatar_hum_m_nude_caucasian_v01.geo", "Creature / avatar body"}, {"npc_hum_m_officer_v01.geo", "Avatar part"},
                                      {"ambient_m_firingrange_v01.geo", ""}, {"arch_hum_outpost_waypoint_fx.geo", "Special-FX accessory"},
                                      {"arch_forean_eloh_obelisk_v03.geo", "Animated object"}, {"arch_hum_tent_medic_01_v01.geo", ""}};
                bool ok = true;
                for (const Case& c : cases) {
                    if (!ctx.assets->exists(c.model)) continue;
                    const ModelAnimationLinks links = assets.animationLinks_.find(*ctx.assets, ctx.gameData.get(), c.model);
                    size_t animations = 0;
                    for (const auto& g : links.groups) animations += g.animations.size();
                    std::string kinds;
                    for (const std::string& k : links.kinds) kinds += (kinds.empty() ? "" : " | ") + k;
                    std::printf("      %s: %s; %zu groups, %zu animations\n", c.model, kinds.c_str(), links.groups.size(), animations);
                    bool hasKind = c.kindStarts[0] == 0;
                    for (const std::string& k : links.kinds) hasKind = hasKind || k.rfind(c.kindStarts, 0) == 0;
                    ok = ok && hasKind;
                }
                check(ok, "the animation links tell bodies, avatar parts, FX accessories and animated objects apart");
                // The preview plays a linked animation picked from its list (as a click does): the model is reloaded with it.
                assets.showAsset("ambient_m_firingrange_v01.geo");
                frames(editor, device, 20);
                AssetPreview& p = assets.preview_;
                const bool listed = p.links_ == &assets.links_ && !assets.links_.groups.empty();
                std::string reload;
                for (const auto& g : assets.links_.groups)
                    for (const auto& a : g.animations)
                        if (a.name.find("reload") != std::string::npos) reload = a.name;
                if (p.scene_ && !reload.empty()) {
                    p.playing_ = reload;
                    p.scene_->setEntityAnimation(0, reload);
                }
                frames(editor, device, 20);
                const SceneView::Model* m = p.scene_ && !p.scene_->placements_.empty() ? p.scene_->placements_[0].model : nullptr;
                check(listed && !reload.empty() && m && m->loaded && m->animation.duration > 0 && p.scene_->lightTime < 5.0f,
                      "the preview lists the linked animations and plays the one picked (the firing-range soldier's reload)");

                // An animation on its own: the models it plays on, the first shown playing it. The models' own-animation index is
                // built here at once (the workspace builds it a few milliseconds a frame).
                const auto indexStart = std::chrono::steady_clock::now();
                while (!assets.animationLinks_.modelIndexDone()) assets.animationLinks_.indexModels(*ctx.assets, 1000.0);
                std::printf("      model index: %zu models read in %.1f s\n", assets.animationLinks_.modelsRead(),
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - indexStart).count());
                auto playsOn = [&](const char* animation, const char* model) {
                    for (const ModelUse& u : assets.animationLinks_.modelsPlaying(*ctx.assets, ctx.gameData.get(), animation))
                        if (tr::toLowerAscii(u.model) == model) return true;
                    return false;
                };
                check(playsOn("m_idle_non_combat_v01.anm", "avatar_hum_m_nude_caucasian_v01.geo"), "the male idle plays on the male body (skeleton 1)");
                check(playsOn("water_foreas_pond.anm", "arch_forean_eloh_temple_basin_v02_water_v01.geo"),
                      "the pond water animation plays on the basin water (that model's anim property)");
                assets.showAsset("m_idle_non_combat_v01.anm");
                frames(editor, device, 30);
                const SceneView::Model* body = p.scene_ && !p.scene_->placements_.empty() ? p.scene_->placements_[0].model : nullptr;
                check(!p.animationModel_.empty() && body && body->loaded && body->animation.duration > 0, "an animation's preview plays it on a model");
                // A particle system on its own: it runs, and draws.
                assets.showAsset("arch_eloh_controlpoint_human_on_v01.pfx");
                frames(editor, device, 60);
                tr::Vec3 centre;
                float radius = 0;
                const bool running = p.particlesOnly_ && p.scene_ && p.scene_->standaloneParticleBounds(centre, radius) && radius > 0;
                const size_t colours = running && p.renderer_ ? saveTexture(device, p.renderer_->colourTarget(), p.renderer_->width(), p.renderer_->height(),
                                                                            outputPath("smoke_preview_particles.rgba").c_str())
                                                              : 0;
                std::printf("      particle preview: radius %.1f m, %zu colours\n", radius, colours);
                check(running && colours > 20, "a particle system previews on its own");
                // A special-FX package plays on the object whose usable state attaches it: the craft station's package (Kraftwerks state
                // 46) - its particle systems run and its persistent beam is made between the station's contact points.
                assets.showAsset("arch_hum_craftstation_on_v01.pkg");
                frames(editor, device, 90);
                const bool onStation = p.package_ && !p.packageBodies_.empty() && p.packageBodies_[0].second == "prop_hum_craftstation_v01.geo";
                size_t liveBeams = 0;
                if (p.scene_)
                    for (const std::string& line : p.scene_->stateBeamList())
                        if (line.find("live segments 0") == std::string::npos && line.find("ends found") != std::string::npos) ++liveBeams;
                const size_t systems = p.scene_ ? p.scene_->liveParticleSystems() : 0;
                std::printf("      package preview: %zu bodies, %zu particle systems, %zu live beams, %zu sound events\n", p.packageBodies_.size(),
                            systems, liveBeams, p.packageSounds_.size());
                check(onStation && systems >= 2 && liveBeams >= 1 && p.packageSounds_.size() == 1,
                      "a special-FX package previews on its object (particles, beam, sound listed)");
                // Event timing (tr::SfxPackage): the miasma's dissipate package has nothing on Start; Tick (15) fires its resolve and
                // windup systems and a 3.3 s timer whose Timer1 (53) fires the hit 3.3 s later, then ends; Stop ends what runs and
                // fires 24. Played on the effect proxy.
                assets.showAsset("creature_foreas_miasma_dissipate_effect.pkg");
                frames(editor, device, 2);
                p.packageBody_ = int(p.packageBodies_.size()) - 1;
                p.openPackageBody(ctx);
                frames(editor, device, 30);
                const size_t atStart = p.scene_ ? p.scene_->liveParticleSystems() : 99;
                if (p.scene_) p.scene_->firePackageMarker(15);
                frames(editor, device, 10);
                const size_t afterTick = p.scene_ ? p.scene_->liveParticleSystems() : 0;
                const size_t timersAfterTick = p.scene_ ? p.scene_->packageTimersRunning() : 0;
                for (int k = 0; k < 900 && p.scene_ && p.scene_->packageTimersRunning() > 0; ++k) frames(editor, device, 1);
                frames(editor, device, 2);                              // systems start on the frame after their marker
                bool timer = false;
                if (p.scene_)
                    for (const auto& [t, m] : p.scene_->packageFired()) timer = timer || m == 53;
                const size_t afterTimer = p.scene_ ? p.scene_->liveParticleSystems() : 0;
                float tickAt = -1.0f;
                if (p.scene_)
                    for (const auto& [t, m] : p.scene_->packageFired())
                        if (m == 15) tickAt = t;
                const float timerAt = p.scene_ && !p.scene_->packageFired().empty() ? p.scene_->packageFired().back().first : -1.0f;
                // The Tick bursts are over by then (spent copies are dropped); firing Tick again reuses their slots.
                size_t afterSecondTick = 0;
                if (p.scene_) {
                    p.scene_->firePackageMarker(15);
                    frames(editor, device, 10);
                    afterSecondTick = p.scene_->liveParticleSystems();
                }
                if (p.scene_) p.scene_->stopPackage();
                const bool stopped = p.scene_ && p.scene_->liveParticleSystems() == 0 && p.scene_->packageTimersRunning() == 0 &&
                                     !p.scene_->packageFired().empty() && p.scene_->packageFired().back().second == 24;
                std::printf("      package timing: %zu systems at Start, %zu after Tick (%zu timer), %zu after Timer1 (at %.2f s), %zu after Tick again\n",
                            atStart, afterTick, timersAfterTick, afterTimer, timerAt, afterSecondTick);
                // The hit (marker 53) is aimed at target 1, another body (the victim), which the preview does not play.
                check(atStart == 0 && afterTick == 2 && timersAfterTick == 1 && timer && afterTimer == 0 && afterSecondTick == 2 &&
                          std::fabs(timerAt - tickAt - 3.3f) < 0.1f && stopped,
                      "a package's events wait for their markers (Tick, Timer1, Stop)");
                // Particles towards (PFXT) need targets (one system per target, retail trigger): vfx_damage_human.pkg's blood splat
                // (connection point 38 towards 11) has none in the preview, so nothing plays.
                assets.showAsset("vfx_damage_human.pkg");
                frames(editor, device, 5);
                const size_t towardsSystems = p.scene_ ? p.scene_->liveParticleSystems() : 0;
                std::printf("      particles towards: %zu systems\n", towardsSystems);
                check(towardsSystems == 0, "a particles-towards event without targets plays nothing (vfx_damage_human.pkg's blood splat)");
            }
            {
                // Out and back: Extract writes the file as the game reads it; a texture goes out as PNG and comes back encoded like the
                // original (into the pending list - nothing reaches the game folder).
                namespace fs = std::filesystem;
                const std::string texture = "hum_m_nude_v00_df.dds";
                std::snprintf(assets.folder_, sizeof assets.folder_, "%s", outputPath("smoke_assets").c_str());
                std::error_code ec;
                fs::remove_all(outputPath("smoke_assets"), ec);
                assets.showAsset(texture);
                frames(editor, device, 2);
                const tr::Bytes original = ctx.assets->read(texture);
                tr::Bytes extracted;
                {
                    // as the Extract and Export as PNG buttons do
                    fs::create_directories(outputPath("smoke_assets"), ec);
                    std::ofstream(outputPath("smoke_assets") + "/" + texture, std::ios::binary)
                        .write(reinterpret_cast<const char*>(original.data()), std::streamsize(original.size()));
                    const tr::Bytes png = tr::writePng(tr::ddsImage(original));
                    std::ofstream(outputPath("smoke_assets") + "/hum.png", std::ios::binary).write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
                }
                {
                    std::lock_guard<std::mutex> lock(assets.dialogMutex_);
                    assets.dialogPng_ = outputPath("smoke_assets") + "/hum.png";
                }
                frames(editor, device, 2);
                bool same = assets.pending_.size() == 1 && assets.pending_[0].name == texture;
                if (same) {
                    const tr::DdsHeader a = tr::readDdsHeader(original), b = tr::readDdsHeader(assets.pending_[0].data);
                    same = a.width == b.width && a.height == b.height && a.fourCC == b.fourCC && (a.mipCount > 1) == (b.mipCount > 1);
                }
                check(same, "a texture comes back from PNG under its name, its size and DDS format kept");
                assets.pending_.clear();
                assets.log_.clear();
                check(ImGui::FindWindowByName("Blender###Assets.Blender") != nullptr && ImGui::FindWindowByName("Asset###Assets.Asset") != nullptr,
                      "the Assets workspace draws its Asset and Blender panels");
            }
            ImGuiWindow* w = ImGui::FindWindowByName("Preview###Assets.Preview");
            auto showAssets = [&]() {           // as a click on its tab (the tab bar keeps its own selection)
                if (!w || !w->DockNode) return;
                w->DockNode->SelectedTabId = w->TabId;
                if (w->DockNode->TabBar) w->DockNode->TabBar->NextSelectedTabId = w->TabId;
            };
            showAssets();
            AssetPreview& preview = editor.assets_->preview_;
            preview.select(ctx, "npc_eloh_hologram_large.geo");
            frames(editor, device, 30);
            check(preview.kind_ == AssetPreview::Kind::Model && preview.scene_ && preview.scene_->modelsLoaded() == 1 && preview.modelFitted_,
                  "model preview loads and frames the model");
            const size_t colours = preview.renderer_ ? saveTexture(device, preview.renderer_->colourTarget(), preview.renderer_->width(),
                                                                   preview.renderer_->height(), outputPath("smoke_preview_model.rgba").c_str())
                                                     : 0;
            std::printf("      model preview %ux%u, %zu colours, radius %.1f m\n", preview.renderer_ ? preview.renderer_->width() : 0,
                        preview.renderer_ ? preview.renderer_->height() : 0, colours, preview.distance_);
            check(colours > 100, "model preview draws something");
            showAssets();
            preview.select(ctx, "arch_eloh_obelisk_v02.geo");
            frames(editor, device, 30);
            check(preview.scene_ && preview.scene_->modelsLoaded() == 1 && preview.modelFitted_, "second model preview loads");
            if (preview.renderer_)
                saveTexture(device, preview.renderer_->colourTarget(), preview.renderer_->width(), preview.renderer_->height(),
                            outputPath("smoke_preview_model2.rgba").c_str());
            preview.select(ctx, "hum_m_nude_v00_df.dds");
            frames(editor, device, 2);
            check(preview.kind_ == AssetPreview::Kind::Texture && preview.texture_ && preview.textureWidth_ == 512, "texture preview decodes the DDS");
            preview.select(ctx, "MissionAccomplished.wav");
            frames(editor, device, 2);
            check(preview.kind_ == AssetPreview::Kind::Sound && preview.soundFrames_ > 0 && preview.soundSpec_.channels == 2, "WAV preview loads the sound");
            // Ogg Vorbis and MP3 through SDL_mixer's libvorbis / mpg123 decoders (no audio device is opened: nothing plays).
            for (const char* sound : {"Mis_BootCamp_deployment.ogg", "AFSOutpost.mp3"}) {
                preview.select(ctx, sound);
                frames(editor, device, 2);
                std::printf("      %s: %d Hz, %d channels, %lld frames\n", sound, preview.soundSpec_.freq, preview.soundSpec_.channels,
                            (long long)preview.soundFrames_);
                check(preview.kind_ == AssetPreview::Kind::Sound && preview.soundSpec_.freq > 0, sound);
            }
            // A Bink movie: opened from data/movies, the first frame decoded and uploaded; then the clock moved to 2 s (no audio device:
            // wall time) decodes up to frame trunc(2 x 29.97) = 59.
            preview.select(ctx, "ncsoft.bik");
            frames(editor, device, 2);
            check(preview.kind_ == AssetPreview::Kind::Movie && preview.movieShown_ == 0 && preview.movieTexture_ && preview.movie_ &&
                      preview.movie_->width() == 960 && preview.movie_->audioChannels() == 2,
                  "movie preview opens ncsoft.bik and shows its first frame");
            preview.moviePlaying_ = true;
            preview.movieWallClock_ = 2.0;
            preview.movieLastNs_ = SDL_GetTicksNS();
            preview.advanceMovie();
            preview.moviePlaying_ = false;
            std::printf("      ncsoft.bik at 2 s: frame %d, %zu audio samples waiting\n", preview.movieShown_, preview.movieAudioPending_.size());
            check(preview.movieShown_ == 59 && !preview.movieAudioPending_.empty(), "movie preview decodes to the frame the clock reached");
            preview.select(ctx, "sky_foreas_bootcamp_d11.sky");
            frames(editor, device, 2);
            check(preview.kind_ == AssetPreview::Kind::Text && preview.text_.find("SkyData") != std::string::npos, "text preview shows the .sky");
        }

        // UI workspace: the export loads, a branch draws, a canvas pick finds a widget inside it.
        {
            editor.setActive(editor.ui_.get());
            frames(editor, device, 2);
            UiWorkspace& ui = *editor.ui_;
            check(dockspaceExists("UIDockSpace"), "UI layout built");
            // The layout is the user's to edit (the Dev copy's mod loader rewrites it): no fixed counts, only that it parsed into roots and definitions.
            check(ui.uiExport() && !ui.uiExport()->widgets.children.empty() && !ui.uiExport()->textures.empty(), "UI export loaded");
            check(ui.showBranch("FrontEnd"), "UI branch FrontEnd found");
            frames(editor, device, 2);
            size_t visual = 0;
            for (const auto& d : ui.drawnWidgets()) visual += d.visual ? 1 : 0;
            check(ui.texture_ && visual > 0 && ui.canvas_.missingTextures().empty() && ui.canvas_.missingFonts().empty(), "UI branch drawn with its textures and fonts");
            const std::vector<int32_t> under = ui.canvas_.pick(640, 480);
            check(!under.empty() && under.front() == ui.branch_.front(), "UI canvas pick finds a widget of the branch");
            // Interactive mode: hovering an enabled button draws its highlighted texture; edit mode draws the exported state.
            check(ui.showBranch("FrontEnd/LogOutWindow"), "UI branch FrontEnd/LogOutWindow found");
            frames(editor, device, 2);
            const tr::XmlNode* button = nullptr;
            UiCanvas::Rect buttonRect;
            for (const auto& d : ui.drawnWidgets()) {
                const tr::XmlNode* n = ui.canvas_.node(d.path);
                if (n && UiCanvas::isButton(*n) && n->tag == "PushButton" && n->attribute("enabled") == "true" &&
                    n->attribute("HighlightedTextureDef") != n->attribute("UpTextureDef")) {
                    button = n;
                    buttonRect = d.rect;
                    break;
                }
            }
            bool hoverChanges = false, buttonFound = false;
            if (button) {
                const int32_t cx = (buttonRect.x0 + buttonRect.x1) / 2, cy = (buttonRect.y0 + buttonRect.y1) / 2;
                buttonFound = ui.canvas_.buttonAt(cx, cy) == button;
                UiCanvas::Options edit;
                std::vector<uint8_t> a, b;
                ui.canvas_.render(ui.branch_, edit, a);
                UiCanvas::Options interactive;
                interactive.interactiveButtons = true;
                interactive.hoveredButton = button;
                ui.canvas_.render(ui.branch_, interactive, b);
                hoverChanges = a != b;
            }
            check(buttonFound, "UI interactive mode finds the button under the mouse");
            check(hoverChanges, "UI interactive mode highlights the hovered button");
            // Interactive scroll bars: a thumb placed at 0.6 by its own value is found under the mouse, and the ratio read back from its
            // drawn position is 0.6 (the layout and its inverse agree); the drawing moved.
            {
                bool thumbRoundTrip = false, thumbMoved = false;
                if (ui.showBranch("InGame/HUD/ChatWindow")) {
                    frames(editor, device, 2);
                    const tr::XmlNode* bar = nullptr;
                    for (const auto& d : ui.drawnWidgets()) {
                        const tr::XmlNode* n = ui.canvas_.node(d.path);
                        if (n && n->tag == "ScrollBar" && n->hasAttribute("maxRange")) { bar = n; break; }
                    }
                    if (bar) {
                        std::map<const tr::XmlNode*, float> values{{bar, 0.6f}};
                        UiCanvas::Options plain, moved;
                        moved.scrollValues = &values;
                        std::vector<uint8_t> a, b;
                        ui.canvas_.render(ui.branch_, plain, a);
                        ui.canvas_.render(ui.branch_, moved, b);
                        thumbMoved = a != b;
                        const tr::XmlNode* thumb = nullptr;
                        for (const tr::XmlNode& c : bar->children) if (c.tag == "Thumb") thumb = &c;
                        UiCanvas::Rect r{0, 0, 0, 0};
                        if (thumb && ui.canvas_.drawnRect(thumb, r)) {
                            const float back = ui.canvas_.thumbRatioAt(*bar, r.x0, r.y0);
                            thumbRoundTrip = ui.canvas_.thumbAt(r.x0 + 1, r.y0 + 1) == thumb && ui.canvas_.parentOf(thumb) == bar && std::fabs(back - 0.6f) < 0.05f;
                        }
                    }
                }
                check(thumbMoved, "UI interactive scroll bar: a thumb value moves the thumb");
                check(thumbRoundTrip, "UI interactive scroll bar: the thumb under the mouse and its ratio read back");
                // Arrow buttons and the track step the value by one unit (scrollbar.cpp 0x008d7cd0): ScrollDownBtn +1, ScrollUpBtn -1,
                // the track towards the press; the ratio moves by 1 / ((max - min + 1) - pageSize) and stays within 0..1.
                bool arrows = false, track = false, ratios = false;
                if (ui.showBranch("InGame/HUD/ChatWindow")) {
                    frames(editor, device, 2);
                    const tr::XmlNode* bar = nullptr;
                    for (const auto& d : ui.drawnWidgets()) {
                        const tr::XmlNode* n = ui.canvas_.node(d.path);
                        if (n && n->tag == "ScrollBar" && n->hasAttribute("maxRange")) { bar = n; break; }
                    }
                    if (bar) {
                        std::map<const tr::XmlNode*, float> values{{bar, 0.6f}};
                        UiCanvas::Options moved;
                        moved.scrollValues = &values;
                        std::vector<uint8_t> a;
                        ui.canvas_.render(ui.branch_, moved, a);
                        const tr::XmlNode *up = nullptr, *down = nullptr, *thumb = nullptr;
                        for (const tr::XmlNode& c : bar->children) {
                            if (c.tag == "ScrollUpBtn") up = &c;
                            if (c.tag == "ScrollDownBtn") down = &c;
                            if (c.tag == "Thumb") thumb = &c;
                        }
                        UiCanvas::Rect ru{0, 0, 0, 0}, rd{0, 0, 0, 0}, rt{0, 0, 0, 0};
                        const tr::XmlNode* hit = nullptr;
                        int stepUp = 0, stepDown = 0, stepTrack = 0;
                        if (up && down && ui.canvas_.drawnRect(up, ru) && ui.canvas_.drawnRect(down, rd)) {
                            ui.canvas_.scrollStepAt((ru.x0 + ru.x1) / 2, (ru.y0 + ru.y1) / 2, hit, stepUp);
                            const bool upHit = hit == bar;
                            ui.canvas_.scrollStepAt((rd.x0 + rd.x1) / 2, (rd.y0 + rd.y1) / 2, hit, stepDown);
                            arrows = upHit && hit == bar && stepUp == -1 && stepDown == 1;
                        }
                        if (thumb && ui.canvas_.drawnRect(thumb, rt) && rt.y0 > ru.y1 + 1) {
                            ui.canvas_.scrollStepAt((rt.x0 + rt.x1) / 2, rt.y0 - 1, hit, stepTrack);
                            track = hit == bar && stepTrack == -1;
                        }
                        const int span = (std::atoi(bar->attribute("maxRange").c_str()) - std::atoi(bar->attribute("minRange").c_str()) + 1) -
                                         std::atoi(bar->attribute("pageSize").c_str());
                        const float next = UiCanvas::scrollRatioStepped(*bar, 0.6f, 1);
                        ratios = span > 0 && std::fabs(next - (std::lround(0.6f * float(span)) + 1) / float(span)) < 1e-4f &&
                                 UiCanvas::scrollRatioStepped(*bar, 1.0f, 1) == 1.0f && UiCanvas::scrollRatioStepped(*bar, 0.0f, -1) == 0.0f;
                        std::printf("      chat scroll bar: up %d down %d track %d, span %d, 0.6 + 1 -> %.4f\n", stepUp, stepDown, stepTrack, span, next);
                    }
                }
                check(arrows, "UI interactive scroll bar: the arrow buttons step by -1 / +1");
                check(track, "UI interactive scroll bar: a press on the track before the thumb steps back");
                check(ratios, "UI interactive scroll bar: one step moves the ratio by one value unit, clamped");
            }
            // Edit boxes: typed text is drawn in the box's font and the focused box shows its caret.
            {
                const tr::XmlNode* box = nullptr;
                std::function<void(const tr::XmlNode&)> find = [&](const tr::XmlNode& n) {
                    if (box) return;
                    if (n.tag == "EditBox" && n.hasAttribute("fontId")) { box = &n; return; }
                    for (const tr::XmlNode& c : n.children) find(c);
                };
                if (ui.canvas_.root()) find(*ui.canvas_.root());
                bool typed = false, caret = false;
                if (box) {
                    tr::XmlNode copy = *box;
                    copy.attributes.erase(std::remove_if(copy.attributes.begin(), copy.attributes.end(),
                                                         [](const auto& a) { return a.first == "anchorOffsetX" || a.first == "anchorOffsetY"; }),
                                          copy.attributes.end());
                    const int32_t w = std::atoi(copy.attribute("sizeW").c_str()) + 20, h = std::atoi(copy.attribute("sizeH").c_str()) + 20;
                    std::map<const tr::XmlNode*, std::string> texts{{&copy, "Hello 42"}};
                    UiCanvas::Options none, withText, focused;
                    withText.editTexts = &texts;
                    focused.editTexts = &texts;
                    focused.focusedEdit = &copy;
                    std::vector<uint8_t> a, b, c;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, none, "", a);
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, withText, "", b);
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, focused, "", c);
                    size_t changed = 0, caretPixels = 0;
                    for (size_t k = 0; k + 3 < a.size() && k + 3 < b.size(); k += 4) changed += a[k] != b[k] || a[k + 1] != b[k + 1] ? 1 : 0;
                    for (size_t k = 0; k + 3 < b.size() && k + 3 < c.size(); k += 4) caretPixels += b[k] != c[k] || b[k + 1] != c[k + 1] ? 1 : 0;
                    typed = changed > 20;
                    caret = caretPixels > 3;
                    std::printf("      edit box %s: text changed %zu pixels, caret %zu\n", box->attribute("uiid").c_str(), changed, caretPixels);
                }
                check(typed, "UI interactive edit box: typed text is drawn");
                check(caret, "UI interactive edit box: the focused box shows its caret");
                bool blinkOff = false;
                if (box) {                         // the caret's off phase draws the box as unfocused
                    tr::XmlNode copy = *box;
                    const int32_t w = std::atoi(copy.attribute("sizeW").c_str()) + 20, h = std::atoi(copy.attribute("sizeH").c_str()) + 20;
                    std::map<const tr::XmlNode*, std::string> texts{{&copy, "Hello 42"}};
                    UiCanvas::Options withText, off;
                    withText.editTexts = off.editTexts = &texts;
                    off.focusedEdit = &copy;
                    off.caretVisible = false;
                    std::vector<uint8_t> a, b;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, withText, "", a);
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, off, "", b);
                    blinkOff = a == b;
                }
                check(blinkOff, "UI interactive edit box: the caret's blink hides it");
                // Selection and caret position (UiCanvas::layoutEdit): a selection shows the Highlight behind its run; the caret goes to its
                // index; a press maps back to the nearest character boundary; a long text's window follows the caret.
                bool selectionDrawn = false, caretMoves = false, hits = false, scrolls = false;
                if (box) {
                    tr::XmlNode copy = *box;
                    copy.attributes.erase(std::remove_if(copy.attributes.begin(), copy.attributes.end(),
                                                         [](const auto& a) { return a.first == "anchorOffsetX" || a.first == "anchorOffsetY"; }),
                                          copy.attributes.end());
                    const int32_t w = std::atoi(copy.attribute("sizeW").c_str()) + 20, h = std::atoi(copy.attribute("sizeH").c_str()) + 20;
                    std::map<const tr::XmlNode*, std::string> texts{{&copy, "Hello 42"}};
                    UiCanvas::Options plain, selected, atStart;
                    plain.editTexts = selected.editTexts = atStart.editTexts = &texts;
                    plain.focusedEdit = selected.focusedEdit = atStart.focusedEdit = &copy;
                    selected.selectionStart = 0;
                    selected.selectionEnd = 5;
                    atStart.caretIndex = 0;
                    std::vector<uint8_t> a, b, c;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, plain, "", a);
                    const size_t far = ui.canvas_.editIndexAt(&copy, 10000), near = ui.canvas_.editIndexAt(&copy, -10000);
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, selected, "", b);
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, atStart, "", c);
                    size_t selectionPixels = 0, caretPixels = 0;
                    for (size_t k = 0; k + 3 < a.size() && k + 3 < b.size(); k += 4) selectionPixels += a[k] != b[k] || a[k + 1] != b[k + 1] ? 1 : 0;
                    for (size_t k = 0; k + 3 < a.size() && k + 3 < c.size(); k += 4) caretPixels += a[k] != c[k] || a[k + 1] != c[k + 1] ? 1 : 0;
                    selectionDrawn = selectionPixels > 20;
                    std::ofstream(outputPath("smoke_editsel.rgba"), std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
                    std::printf("      edit box selection render: %d x %d (smoke_editsel.rgba)\n", w, h);
                    caretMoves = caretPixels > 3;
                    hits = far == 8 && near == 0;
                    // A text far wider than the box: with the caret at the end the window starts past the beginning, at 0 it starts at 0.
                    std::map<const tr::XmlNode*, std::string> longText{{&copy, std::string(200, 'W')}};
                    std::map<const tr::XmlNode*, size_t> windows;
                    UiCanvas::Options atEnd = plain;
                    atEnd.editTexts = &longText;
                    atEnd.editWindows = &windows;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, atEnd, "", a);
                    const size_t firstAtEnd = windows[&copy];
                    atEnd.caretIndex = 0;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, atEnd, "", a);
                    scrolls = firstAtEnd > 0 && windows[&copy] == 0;
                    std::printf("      edit box selection %zu pixels, caret at 0 moves %zu, hits %zu / %zu, window from %zu\n", selectionPixels, caretPixels,
                                near, far, firstAtEnd);
                }
                check(selectionDrawn && caretMoves && hits && scrolls,
                      "UI interactive edit box: selection drawn, caret placed by index, presses hit characters, the window follows the caret");
            }
            // Sliders: a press on the track jumps the value there (slider.cpp FUN_008db250); the wheel steps one unit.
            {
                const tr::XmlNode* slider = nullptr;
                std::function<void(const tr::XmlNode&)> find = [&](const tr::XmlNode& n) {
                    if (slider) return;
                    if (n.tag == "Slider" && std::atoi(n.attribute("maxRange").c_str()) > std::atoi(n.attribute("minRange").c_str()))
                        for (const tr::XmlNode& c : n.children)
                            if (c.tag == "Track") { slider = &n; return; }
                    for (const tr::XmlNode& c : n.children) find(c);
                };
                if (ui.uiExport()) {
                    find(ui.uiExport()->widgets);
                    find(ui.uiExport()->templates);
                }
                bool jumped = false, wheel = false;
                if (slider) {
                    tr::XmlNode copy = *slider;
                    copy.attributes.erase(std::remove_if(copy.attributes.begin(), copy.attributes.end(),
                                                         [](const auto& a) { return a.first == "anchorOffsetX" || a.first == "anchorOffsetY"; }),
                                          copy.attributes.end());
                    const int32_t w = std::atoi(copy.attribute("sizeW").c_str()) + 20, h = std::atoi(copy.attribute("sizeH").c_str()) + 20;
                    UiCanvas::Options o;
                    std::vector<uint8_t> a;
                    ui.canvas_.renderDetached(copy, w, h, 1.0f, o, "", a);
                    const tr::XmlNode* track = nullptr;
                    for (const tr::XmlNode& c : copy.children)
                        if (c.tag == "Track") track = &c;
                    UiCanvas::Rect r{0, 0, 0, 0};
                    const tr::XmlNode* hit = nullptr;
                    float ratio = -1;
                    if (track && ui.canvas_.drawnRect(track, r) && r.width() > 4) {
                        const int32_t x = r.x0 + (r.width() * 3) / 4;
                        jumped = ui.canvas_.sliderPressAt(x, (r.y0 + r.y1) / 2, hit, ratio) && hit == &copy && std::fabs(ratio - 0.75f) < 0.15f;
                        std::printf("      slider %s: track %d..%d, press at 3/4 -> ratio %.3f\n", slider->attribute("uiid").c_str(), r.x0, r.x1, ratio);
                    }
                    const float stepped = UiCanvas::sliderRatioStepped(copy, 0.5f, 1);
                    const int span = std::atoi(copy.attribute("maxRange").c_str()) - std::atoi(copy.attribute("minRange").c_str());
                    wheel = span > 0 && std::fabs(stepped - (std::lround(0.5f * float(span)) + 1) / float(span)) < 1e-4f &&
                            ui.canvas_.wheelTargetAt((r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2) == &copy;
                }
                check(jumped, "UI interactive slider: a press on the track jumps the thumb there");
                check(wheel, "UI interactive slider: the wheel steps one value unit");
            }

            // Editing a COPY of the layout file: valid edits are written, invalid values refused, saving refused while the file has a
            // new error, and what is saved reads back.
            {
                const std::filesystem::path copy = outputPath("ui_export_edit_copy.xml");
                std::filesystem::copy_file(std::filesystem::path(ctx.gameRoot) / "data" / "xml" / "Tabula_Rasa_UI_EXPORT.xml", copy,
                                           std::filesystem::copy_options::overwrite_existing);
                ui.setFilePathForTests(copy.string());
                check(ui.document() != nullptr, "UI document loaded from the copy");
                check(ui.showBranch("FrontEnd/LogOutWindow"), "UI branch selected for editing");
                frames(editor, device, 2);
                const std::vector<int32_t> window = ui.selected_;
                ui.commitAttribute("Window", "anchorOffsetX", "5");
                check(ui.document()->node(false, window)->attribute("anchorOffsetX") == "5", "UI edit: anchorOffsetX written");
                ui.commitAttribute("Window", "childAnchor", "12");
                check(ui.document()->node(false, window)->attribute("childAnchor") == "8", "UI edit: an invalid anchor is refused");
                ui.commitAttribute("Window", "visible", "true");
                check(!ui.document()->node(false, window)->hasAttribute("visible"), "UI edit: a value at its default is left out");
                const size_t before = ui.document()->node(false, window)->children.size();
                ui.addChild("Bitmap");
                check(ui.document()->node(false, window)->children.size() == before + 1, "UI edit: a Bitmap added");
                const std::vector<int32_t> added = ui.selected_;
                ui.document()->setAttribute(false, added, "textureDef", "NoSuchTextureDef");      // bypassing the editor's check
                ui.syncWithDocument();
                check(!ui.saveChanges(), "UI save refused with a new error");
                ui.commitAttribute("Bitmap", "textureDef", "DEFAULT");
                check(ui.saveChanges(), "UI save after the error is fixed");
                tr::UiDocument reread(tr::readFile(copy.string()));
                check(reread.node(false, window) && reread.node(false, window)->attribute("anchorOffsetX") == "5" &&
                          reread.node(false, window)->children.size() == before + 1,
                      "UI saved file reads back with the edits");
                check(!ui.hasUnsavedChanges(), "UI no unsaved changes after saving");

                // Form designer: the anchor offset inverse, toolbox drops, clipboard, reparenting (one undo step).
                {
                    int32_t ox = 0, oy = 0;
                    ui.canvas_.offsetsFor(window, ui.canvas_.layout(window), ox, oy);
                    const tr::XmlNode* w = ui.document()->node(false, window);
                    check(std::to_string(ox) == w->attribute("anchorOffsetX") && std::to_string(oy) == w->attribute("anchorOffsetY"),
                          "UI designer: offsetsFor inverts the layout (centre anchors)");
                    frames(editor, device, 2);
                    const UiCanvas::Rect wr = ui.canvas_.layout(window);
                    const size_t count = w->children.size();
                    const bool dropped = ui.dropNewElement("Bitmap", wr.x0 + 20, wr.y0 + 30);
                    const std::vector<int32_t> bitmap = ui.selected_;
                    const UiCanvas::Rect br = ui.canvas_.layout(bitmap);
                    check(dropped && bitmap.size() == window.size() + 1 && br.x0 == wr.x0 + 20 && br.y0 == wr.y0 + 30,
                          "UI designer: a toolbox Bitmap lands at the drop point");
                    frames(editor, device, 2);
                    const bool button = ui.dropNewElement("PushButton", wr.x0 + 60, wr.y0 + 60);
                    const tr::XmlNode* b = ui.document()->node(false, ui.selected_);
                    check(button && b && b->tag == "PushButton" && b->child("Bitmap") && b->child("Text"), "UI designer: a toolbox PushButton comes with its parts");
                    // Multiple selection: the Bitmap is the primary; the button follows its left edge, then its size; each one undo step.
                    {
                        const std::vector<int32_t> buttonPath = ui.selected_;
                        ui.select(bitmap, false, false);
                        ui.toggleSelect(buttonPath);
                        check(ui.selection().size() == 2 && ui.selected_ == bitmap, "UI designer: Ctrl+click adds to the selection, the first stays primary");
                        const std::string beforeArrange = ui.document()->text();
                        int steps = 0;
                        const bool aligned = ui.arrangeSelection(UiWorkspace::Arrange::Lefts);
                        steps += aligned ? 1 : 0;
                        frames(editor, device, 1);
                        UiCanvas::Rect pr = ui.canvas_.layout(bitmap), qr = ui.canvas_.layout(buttonPath);
                        check(aligned && qr.x0 == pr.x0 && qr.y0 == wr.y0 + 60 && pr.x0 == wr.x0 + 20, "UI designer: align lefts follows the primary");
                        const bool sized = ui.arrangeSelection(UiWorkspace::Arrange::SameSize);
                        steps += sized ? 1 : 0;
                        frames(editor, device, 1);
                        pr = ui.canvas_.layout(bitmap);
                        qr = ui.canvas_.layout(buttonPath);
                        check(qr.width() == pr.width() && qr.height() == pr.height() && qr.x0 == pr.x0 && qr.y0 == wr.y0 + 60,
                              "UI designer: make same size keeps the top-left corner");
                        for (int k = 0; k < steps; ++k) ui.runEdit([&] { ui.document()->undo(); });
                        check(ui.document()->text() == beforeArrange && ui.selection().size() == 2, "UI designer: each arrange undoes in one step");
                    }
                    ui.select(bitmap, false, false);
                    ui.copySelection();
                    const bool pasted = ui.pasteClipboard();
                    check(pasted && ui.document()->node(false, window)->children.size() == count + 3, "UI designer: copy and paste");
                    // Move the pasted Bitmap into the window's first WidgetComposite, then undo: back in one step.
                    std::vector<int32_t> composite;
                    const tr::XmlNode* wn = ui.document()->node(false, window);
                    for (size_t k = 0; k < wn->children.size() && composite.empty(); ++k)
                        if (wn->children[k].tag == "WidgetComposite") composite = window, composite.push_back(int32_t(k));
                    const std::string before = ui.document()->text();
                    const size_t inside = composite.empty() ? 0 : ui.document()->node(false, composite)->children.size();
                    const std::vector<int32_t> pastedPath = ui.selected_;
                    const UiCanvas::Rect pastedRect = ui.canvas_.layout(pastedPath);
                    const bool moved = !composite.empty() && ui.moveSelectionInto(composite, inside, false);
                    check(moved && ui.document()->node(false, composite)->children.size() == inside + 1, "UI designer: element moved into another container");
                    ui.runEdit([&] { ui.document()->undo(); });
                    check(ui.document()->text() == before, "UI designer: the move undoes in one step");
                    // Again keeping its place on the screen: same rectangle in the new parent, still one undo step.
                    ui.select(pastedPath, false, false);
                    const bool kept = !composite.empty() && ui.moveSelectionInto(composite, inside, true);
                    const UiCanvas::Rect keptRect = ui.canvas_.layout(ui.selected_);
                    check(kept && ui.selected_.size() == composite.size() + 1 && keptRect.x0 == pastedRect.x0 && keptRect.y0 == pastedRect.y0 &&
                              keptRect.width() == pastedRect.width() && keptRect.height() == pastedRect.height(),
                          "UI designer: a move keeping its place stays where it was drawn");
                    ui.runEdit([&] { ui.document()->undo(); });
                    check(ui.document()->text() == before, "UI designer: the place-keeping move undoes in one step");
                    ui.revertChanges();
                    check(!ui.hasUnsavedChanges(), "UI designer: changes reverted");
                }

                // Definitions: value checks, rename carrying the references (one undo step), deletion refused while used, unique ids,
                // new entries with their mandatory fields, animType switching the tracks.
                {
                    using S = tr::UiSection;
                    const std::string start = ui.document()->text();
                    const tr::XmlNode* textures = ui.document()->node(S::Textures, {});
                    int32_t used = -1;
                    std::vector<UiWorkspace::Reference> refs;
                    for (size_t k = 0; textures && k < textures->children.size() && used < 0; ++k) {
                        refs = ui.findReferences(S::Textures, ui.definitionId(S::Textures, k));
                        if (refs.size() >= 2) used = int32_t(k);
                    }
                    check(used >= 0, "UI definitions: a textureDef used by widgets");
                    if (used >= 0) {
                        check(!ui.setDefinitionAttribute(S::Textures, {used}, "regionR", "wide").empty() && ui.document()->text() == start,
                              "UI definitions: a region that is not a number is refused");
                        check(!ui.setDefinitionAttribute(S::Textures, {used}, "name", "").empty(), "UI definitions: a textureDef keeps its file");
                        const std::string old = ui.definitionId(S::Textures, size_t(used));
                        const std::string renamed = ui.renameDefinition(S::Textures, size_t(used), old + "_Renamed", true);
                        check(renamed.empty() && ui.findReferences(S::Textures, old + "_Renamed").size() == refs.size() &&
                                  ui.findReferences(S::Textures, old).empty(),
                              "UI definitions: renaming carries the references");
                        ui.runEdit([&] { ui.document()->undo(); });
                        check(ui.document()->text() == start, "UI definitions: the rename undoes in one step");
                        check(!ui.removeDefinition(S::Textures, size_t(used)).empty() && ui.document()->text() == start,
                              "UI definitions: a used textureDef cannot be deleted");
                        const std::string other = ui.definitionId(S::Textures, used == 0 ? 1 : 0);
                        check(!ui.renameDefinition(S::Textures, size_t(used), other, false).empty(), "UI definitions: a duplicate id is refused");
                        // An edit that would add an error (an unused region change is fine; a file the archives lack is not).
                        check(!ui.setDefinitionAttribute(S::Textures, {used}, "name", "no_such_file_rasaedit.dds").empty(),
                              "UI definitions: a texture file the archives lack is refused");
                    }
                    const int32_t colour = ui.addDefinition(S::Colours, false);
                    check(colour >= 0 && ui.definitionId(S::Colours, size_t(colour)).rfind("NewColor", 0) == 0, "UI definitions: a new colour");
                    check(colour >= 0 && !ui.setDefinitionAttribute(S::Colours, {colour}, "R", "300").empty(), "UI definitions: a channel over 255 is refused");
                    check(colour >= 0 && ui.setDefinitionAttribute(S::Colours, {colour}, "R", "12").empty() &&
                              ui.uiExport()->colours.at(ui.definitionId(S::Colours, size_t(colour))).r == 12,
                          "UI definitions: a colour channel edit is read back");
                    int32_t font = -1;
                    const tr::XmlNode* fonts = ui.document()->node(S::Fonts, {});
                    for (size_t k = 0; fonts && k < fonts->children.size() && font < 0; ++k)
                        if (fonts->children[k].tag == "MultiFont") font = int32_t(k);
                    check(font >= 0 && !ui.renameDefinition(S::Fonts, size_t(font), "NoPrefix", false).empty(), "UI definitions: a font id needs \"Fonts.\"");
                    const int32_t anim = ui.addDefinition(S::Animations, false);
                    bool tracks = false, frame = false;
                    if (anim >= 0 && ui.setAnimationField(size_t(anim), "animType", "Bitmap").empty()) {
                        const tr::XmlNode* a = ui.document()->node(S::Animations, {anim});
                        tracks = a && a->child("uvTrack") && a->child("rotTrack") && a->child("textureTrack") && !a->child("scaleTrack") && !a->child("colorTrack");
                        int32_t uv = -1;
                        for (size_t k = 0; a && k < a->children.size(); ++k)
                            if (a->children[k].tag == "uvTrack") uv = int32_t(k);
                        frame = uv >= 0 && ui.addDefinitionChild(S::Animations, {anim, uv}).empty() &&
                                ui.document()->node(S::Animations, {anim, uv})->children.size() == 1;
                    }
                    check(tracks, "UI definitions: animType Bitmap brings the bitmap tracks");
                    check(frame, "UI definitions: a frame added to a track");
                    int32_t usedAnim = -1;
                    const tr::XmlNode* anims = ui.document()->node(S::Animations, {});
                    for (size_t k = 0; anims && k < anims->children.size() && usedAnim < 0; ++k) {
                        const tr::XmlNode* type = anims->children[k].child("animType");
                        if (type && type->text == "Widget" && !ui.findReferences(S::Animations, ui.definitionId(S::Animations, k)).empty()) usedAnim = int32_t(k);
                    }
                    check(usedAnim >= 0 && !ui.setAnimationField(size_t(usedAnim), "animType", "Bitmap").empty(),
                          "UI definitions: a Widget animation in use cannot become Bitmap");
                    // Previews: the panel draws a font's sample text and plays an animation on an element using it (its own canvas,
                    // between frames); the sample text and an animated box drawn directly.
                    if (font >= 0) {
                        ui.selectDefinition(S::Fonts, font);
                        ui.focusDefinitions_ = true;
                        frames(editor, device, 3);
                        const std::string fontId = ui.definitionId(S::Fonts, size_t(font));
                        check(ui.sampleTexture_ && ui.sampleLoaded_.rfind("font:" + fontId + "|", 0) == 0, "UI definitions: the font preview is drawn");
                        tr::XmlNode sample;
                        sample.tag = "Text";
                        sample.attributes = {{"fontId", fontId}, {"sizeW", "300"}, {"sizeH", "40"}};
                        UiCanvas::Options o;
                        std::vector<uint8_t> px;
                        ui.sampleCanvas_.renderDetached(sample, 300, 40, 1.125f, o, "Sample 123", px);
                        size_t lit = 0;
                        for (size_t k = 0; k + 3 < px.size(); k += 4) lit += px[k] > 128 ? 1 : 0;
                        check(px.size() == 300u * 40u * 4u && lit > 50, ("UI definitions: a font's sample text is drawn (" + std::to_string(lit) + " pixels)").c_str());
                    }
                    if (used >= 0) {                     // a texture definition drawn as a Bitmap of it
                        ui.selectDefinition(S::Textures, used);
                        ui.focusDefinitions_ = true;
                        frames(editor, device, 3);
                        check(ui.sampleTexture_ && ui.sampleLoaded_.rfind("tex:" + ui.definitionId(S::Textures, size_t(used)) + "|", 0) == 0,
                              "UI definitions: the texture is previewed as the game draws it");
                    }
                    if (anim >= 0 && tracks) {           // the new Bitmap animation (no Bitmap uses it) plays on a chosen texture
                        ui.selectDefinition(S::Animations, anim);
                        ui.focusDefinitions_ = true;
                        frames(editor, device, 3);
                        check(ui.sampleTexture_ && ui.sampleLoaded_.rfind("anim:", 0) == 0 && !ui.animTexture_.empty(),
                              "UI definitions: an unused Bitmap animation is previewed on a texture");
                    }
                    if (usedAnim >= 0) {
                        ui.selectDefinition(S::Animations, usedAnim);
                        ui.focusDefinitions_ = true;
                        frames(editor, device, 3);
                        const std::string first = ui.sampleLoaded_;
                        ui.animPlaying_ = false;
                        ui.animPausedAt_ = float(ui.sampleCanvas_.animationLength(ui.definitionId(S::Animations, size_t(usedAnim)))) * 0.5f + 1.0f;
                        frames(editor, device, 3);
                        check(ui.sampleTexture_ && first.rfind("anim:", 0) == 0 && ui.sampleLoaded_.rfind("anim:", 0) == 0 && ui.sampleLoaded_ != first,
                              "UI definitions: the animation preview plays (redrawn at another time)");
                        ui.animPlaying_ = true;
                    }
                    {
                        bool moved = false;
                        std::string which;
                        const tr::XmlNode* all = ui.document()->node(S::Animations, {});
                        for (size_t k = 0; all && k < all->children.size() && !moved; ++k) {
                            const tr::XmlNode* type = all->children[k].child("animType");
                            const std::string id = ui.definitionId(S::Animations, k);
                            const uint32_t length = ui.sampleCanvas_.animationLength(id);
                            if (!type || type->text != "Widget" || length == 0) continue;
                            tr::XmlNode box;
                            box.tag = "ColoredRect";
                            box.attributes = {{"childAnchor", "8"}, {"parentAnchor", "8"}, {"sizeW", "40"}, {"sizeH", "40"}, {"widgetAnimName", id}};
                            UiCanvas::Options o;
                            std::vector<uint8_t> a, b;
                            o.animTime = 0.0f;
                            ui.sampleCanvas_.renderDetached(box, 96, 96, 1.0f, o, "", a);
                            o.animTime = float(length) * 0.5f;
                            ui.sampleCanvas_.renderDetached(box, 96, 96, 1.0f, o, "", b);
                            moved = a != b;
                            which = id;
                        }
                        check(moved, ("UI definitions: a Widget animation changes its box between two times (" + which + ")").c_str());
                    }
                    ui.revertChanges();
                    check(ui.document()->text() == start, "UI definitions: changes reverted");
                }
            }
        }

        // Text workspace: the client's language modules; an edit of a mission text (both genders), its undo / redo, a search, a save
        // to a COPY of game.zip (the game's own file is only read) read back as source, and "Open in Text" from another workspace.
        {
            editor.setActive(editor.text_.get());
            TextWorkspace& text = *editor.text_;
            frames(editor, device, 2);
            const auto& languages = text.languages();
            check(std::find(languages.begin(), languages.end(), "english") != languages.end() &&
                      std::find(languages.begin(), languages.end(), "korean") != languages.end(),
                  "text: the languages of the client");
            text.setLanguage("english");
            int missionText = -1;
            for (size_t k = 0; k < text.modules().size(); ++k)
                if (text.modules()[k].label == "missiontext") missionText = int(k);
            check(missionText >= 0 && text.modules()[size_t(missionText)].gendered && text.modules()[size_t(missionText)].ids > 10000,
                  "text: missiontext is a gendered module of the language");
            if (missionText >= 0) {
                const std::string module = text.modules()[size_t(missionText)].module;
                text.setModule(missionText);
                text.setFilter("#737");
                check(text.rowCount() == 1, "text: an id search finds the entry");
                const std::string original = text.text(module, 737, 1, 0);
                const std::string edited = "Smoke test mission name \xe2\x80\x99";
                text.setText(module, 737, 0, 0, edited);
                check(text.text(module, 737, 1, 0) == edited && text.text(module, 737, 2, 0) == edited && text.hasUnsavedChanges(),
                      "text: an edit sets both genders");
                text.undo();
                check(text.text(module, 737, 1, 0) == original && text.text(module, 737, 2, 0) == text.text(module, 737, 2, 0), "text: undo restores it");
                text.redo();
                text.setFilter("smoke test mission");
                check(text.rowCount() == 1, "text: a text search finds the edited entry");
                frames(editor, device, 2);
                namespace fs = std::filesystem;
                const fs::path real = ctx.gameData->path();
                const auto realTime = fs::last_write_time(real);
                const auto realSize = fs::file_size(real);
                const std::string copy = (fs::temp_directory_path() / "rasaedit_smoke_game.zip").string();
                const std::string saveSetting = ctx.setting("textSave");
                ctx.setSetting("textSave", "game");               // the "Save to: game.zip (overwrite)" option
                text.setSavePathForTests(copy);
                const bool saved = text.saveChanges();
                text.setSavePathForTests("");
                ctx.setSetting("textSave", saveSetting);
                bool readBack = false;
                if (saved) {
                    tr::GameData reread(copy);
                    readBack = reread.missionText(737, 1) == edited && reread.missionText(737, 2) == edited &&
                               reread.moduleEntryName(module).size() > 3 &&
                               reread.moduleEntryName(module).compare(reread.moduleEntryName(module).size() - 3, 3, ".py") == 0;
                }
                check(saved && readBack && !text.hasUnsavedChanges(), "text: saved (Save to game.zip) to a copy of game.zip, read back as source");
                check(fs::last_write_time(real) == realTime && fs::file_size(real) == realSize, "text: the game's own game.zip untouched");
                text.revertChanges();
                check(text.text(module, 737, 1, 0) == original, "text: reverted");
                // "Open in Text" from the Missions panel.
                editor.setActive(editor.server_.get());
                ctx.showTextModule = module;
                ctx.showTextId = 21164;
                frames(editor, device, 2);
                check(ctx.showTextModule.empty() && text.rowCount() > 0, "text: Open in Text switches to the Text workspace");
                // A UI widget's textId opens its uielementlanguage entry (uielement.bystring index).
                editor.ui_->openTextIdInText("ID_LOGOUT");
                const tr::py::Object* index = tr::py::dictGet(ctx.gameData->global("generated.client.uielement", "bystring"), "ID_LOGOUT");
                const bool requested = ctx.showTextModule == "generated.client.language.english.uielementlanguage" && index &&
                                       ctx.showTextId == tr::py::asInt(index);
                frames(editor, device, 2);
                check(requested && text.text(ctx.showTextModule.empty() ? "generated.client.language.english.uielementlanguage" : "",
                                             tr::py::asInt(index), 1, 0) == ctx.gameData->uiText("ID_LOGOUT"),
                      "text: a UI textId opens its entry in the Text workspace");
                // Client mission texts (the Missions panel's editor, through the Text workspace's editEntries): a new name text for
                // mission 300 and a new body text for its objective 2, saved to a copy of game.zip and read back.
                {
                    namespace fs = std::filesystem;
                    const std::string conv = "generated.client.missionconversation", objectives = "generated.client.missionobjective",
                                      textModule = "generated.client.language.english.missiontextlanguage";
                    const int64_t fresh = text.newMissionTextId();
                    auto key2 = [](int64_t a, int64_t b) { return tr::py::makeTuple({tr::py::makeInt(a), tr::py::makeInt(b)}); };
                    auto none = []() { return std::make_shared<tr::py::Object>(); };
                    const tr::py::Object* oldObjective = tr::py::item(tr::py::dictGetTuple(text.currentLookup(objectives), {300, 2}), 0);
                    std::vector<tr::py::Ref> items;
                    for (size_t k = 0; k < 5; ++k) {
                        const tr::py::Object* v = tr::py::item(oldObjective, k);
                        items.push_back(k == 1 ? tr::py::makeInt(fresh + 1) : v && !tr::py::isNone(v) ? tr::py::makeInt(tr::py::asInt(v)) : none());
                    }
                    text.editEntries("smoke: new mission name",
                                     {{conv, key2(300, 1), tr::py::makeList({tr::py::makeInt(fresh)})},
                                      {objectives, key2(300, 2), tr::py::makeList({tr::py::makeTuple(items)})},
                                      {textModule, key2(fresh, 1), tr::py::makeList({tr::py::makeText("Smoke mission name")})},
                                      {textModule, key2(fresh, 2), tr::py::makeList({tr::py::makeText("Smoke mission name")})},
                                      {textModule, key2(fresh + 1, 1), tr::py::makeList({tr::py::makeText("Smoke objective body\nsecond line")})},
                                      {textModule, key2(fresh + 1, 2), tr::py::makeList({tr::py::makeText("Smoke objective body\nsecond line")})}},
                                     false);
                    const bool pending = text.missionText(fresh) == "Smoke mission name" &&
                                         tr::py::asInt(tr::py::item(tr::py::dictGetTuple(text.currentLookup(conv), {300, 1}), 0)) == fresh &&
                                         text.hasUnsavedChanges();
                    check(pending, "mission texts: a new name / body text and the client references are pending in the Text workspace");
                    editor.setActive(editor.server_.get());
                    frames(editor, device, 2);                // the Missions panel draws with the pending edits
                    // Saved as the default does: into a patch zip (here a temporary file named as the real one), read back as the game
                    // reads it - the patch first on the path, game.zip after.
                    const fs::path patchFolder = fs::temp_directory_path() / "rasaedit_smoke_patch";
                    fs::create_directories(patchFolder);
                    const std::string copy = (patchFolder / TextWorkspace::kTextPatchName).string();
                    fs::remove(copy);
                    const std::string saveSetting = ctx.setting("textSave");
                    ctx.setSetting("textSave", "patch");
                    text.setSavePathForTests(copy);
                    const bool saved = text.saveChanges();
                    text.setSavePathForTests("");
                    ctx.setSetting("textSave", saveSetting);
                    bool readBack = false, stored = false, patchOnly = false, forwards = false, fromGame = false;
                    if (saved) {
                        tr::GameData reread(std::vector<std::string>{copy, ctx.gameData->path()});
                        // Only the edited modules and the package __init__ files, each forwarding to game.zip's package.
                        tr::ZipArchive patchZip(copy);
                        patchOnly = !patchZip.entries().empty();
                        forwards = true;
                        for (const tr::ZipEntry& e : patchZip.entries()) {
                            const bool init = e.name.size() > 12 && e.name.compare(e.name.size() - 12, 12, "/__init__.py") == 0;
                            if (!init && e.name != reread.moduleEntryName(conv) && e.name != reread.moduleEntryName(objectives) &&
                                e.name != reread.moduleEntryName("generated.client.language.english.missiontextlanguage"))
                                patchOnly = false;
                            if (init) {
                                const tr::Bytes body = patchZip.read(e);
                                forwards = forwards && std::string(body.begin(), body.end()) == textpatch::forwardingInit();
                            }
                        }
                        fromGame = reread.moduleArchivePath(conv) == copy &&
                                   reread.moduleArchivePath("generated.client.language.english.uielementlanguage") == ctx.gameData->path();
                        const tr::py::Object* objective = tr::py::item(tr::py::dictGetTuple(reread.global(objectives, "lookup"), {300, 2}), 0);
                        readBack = reread.missionText(int32_t(fresh), 1) == "Smoke mission name" &&
                                   tr::py::asInt(tr::py::item(tr::py::dictGetTuple(reread.global(conv, "lookup"), {300, 1}), 0)) == fresh &&
                                   tr::py::asInt(tr::py::item(objective, 1)) == fresh + 1 &&
                                   reread.missionText(int32_t(fresh + 1), 2) == "Smoke objective body\nsecond line";
                        tr::ZipArchive zip(copy);
                        stored = true;
                        for (const tr::ZipEntry& e : zip.entries()) stored = stored && e.method == 0;
                    }
                    check(saved && readBack, "mission texts: saved to the patch zip - the client tables and texts read back over game.zip");
                    check(stored, "mission texts: every patch zip entry stored (the client's Python has no zlib)");
                    check(patchOnly && forwards, "mission texts: the patch holds only the edited modules and forwarding package __init__ files");
                    check(fromGame, "mission texts: edited modules come from the patch, the others from game.zip");
                    text.undo();
                    check(text.missionText(fresh).empty() &&
                              tr::py::asInt(tr::py::item(tr::py::dictGetTuple(text.currentLookup(conv), {300, 1}), 0)) != fresh,
                          "mission texts: one undo step takes the references and texts back");
                    text.revertChanges();
                }
            }
        }

        textLanguageTests(editor, device, std::filesystem::temp_directory_path() / "rasaedit_smoke_language");

        // Navmesh workspace: build Concordia's navmesh with Rasa.NavMesh's defaults, run the path test at Alia Das on the built and the
        // server mesh, save .nav / .cover into the output folder and read the .nav back.
        {
            NavMeshWorkspace& nav = *editor.navmesh_;
            editor.setActive(&nav);
            frames(editor, device, 3);
            // Rasa.NavMesh's per-map corrections, read from the Rasa.NET source: none for Concordia, a mixed entry for the Ojasa hive.
            {
                const std::string source = rasanet::findSource(ctx.setting("rasaNetSource"), ctx.setting("database"));
                const rasanet::NavMapFixes ojasa = rasanet::navMapFixes(source, "adv_arieki_torden_incline_ojasaattahive");
                check(!nav.mapFixes.source.empty() && nav.mapFixes.error.empty() && !nav.mapFixes.found, "navmesh corrections read; Concordia has none");
                check(ojasa.found && !ojasa.fine && ojasa.fineTiles.size() == 659 && ojasa.terrainCuts.size() == 1 && ojasa.offMeshLinks.size() == 2 &&
                          std::find(ojasa.fineTiles.begin(), ojasa.fineTiles.end(), std::make_pair(5, 19)) == ojasa.fineTiles.end(),
                      "the Ojasa hive's corrections: 659 fine tiles without (5, 19), 1 terrain cut, 2 links");
            }
            nav.settings = rasaNavMeshDefaults();
            // Exclude the 20 map objects nearest the Alia Das waypoint (they go in as obstacles).
            std::vector<std::pair<float, size_t>> near;
            for (size_t k = 0; k < ctx.map->map.entities.size(); ++k) {
                const tr::Vec3& p = ctx.map->map.entities[k].location;
                near.push_back({(p.x - 807.0f) * (p.x - 807.0f) + (p.z - 391.0f) * (p.z - 391.0f), k});
            }
            std::sort(near.begin(), near.end());
            for (size_t k = 0; k < 20 && k < near.size(); ++k) nav.setExcluded(near[k].second, true);
            check(nav.excluded.size() == 20 && nav.isExcluded(near[0].second), "20 map objects excluded");
            frames(editor, device, 2);
            nav.startBuild();
            check(nav.building(), "navmesh build starts");
            for (int k = 0; k < 6000 && nav.building(); ++k) frames(editor, device, 1);
            check(nav.hasResult() && nav.result()->polygons > 1000 && nav.result()->failedTiles == 0, "Concordia navmesh built");
            const float start[3] = {807.2f, 294.6f, 391.2f}, end[3] = {768.0f, 296.0f, 378.0f};
            std::copy(start, start + 3, nav.pathStart);
            std::copy(end, end + 3, nav.pathEnd);
            nav.runPaths();
            check(nav.builtPath.found && nav.builtPath.complete, "a path across Alia Das on the built navmesh");
            // Comparison with Rasa.NET's own navmesh (the settings' navMeshFolder): drawn and the path run on it too.
            nav.compareServer = true;
            nav.runPaths();
            frames(editor, device, 2);
            check(nav.serverPath.found && ctx.scene->navMeshStatus().find("polygons") != std::string::npos,
                  "the path test runs on the server's navmesh too");
            std::printf("      server path: %s\n", nav.serverPath.text.c_str());
            nav.compareServer = false;
            nav.runPaths();
            // A brush stroke: erase across the path's middle - only its tiles are built again, the path goes round; undo / redo.
            {
                const size_t polygons = nav.result()->polygons;
                const float length = nav.builtPath.length;
                auto settle = [&]() { for (int k = 0; k < 3000 && (nav.building() || nav.patchPending()); ++k) frames(editor, device, 1); };
                NavBrushStroke erase;
                erase.erase = true;
                erase.radius = 5.0f;
                erase.height = 3.0f;
                erase.dabs = {tr::Vec3{787.6f, 295.3f, 384.6f}};
                nav.addStroke(erase);
                settle();
                check(nav.hasResult() && nav.result()->tilesRebuilt > 0 && nav.result()->tilesRebuilt < 10 && nav.result()->polygons != polygons,
                      "an erase stroke rebuilds only its tiles");
                nav.runPaths();
                check(nav.builtPath.found && nav.builtPath.length > length + 0.5f, "the path goes round the erased circle");
                nav.undoStroke();
                settle();
                check(nav.strokes.empty() && nav.hasResult() && nav.result()->polygons == polygons, "undo puts the navmesh back");
                nav.redoStroke();
                settle();
                check(nav.strokes.size() == 1 && nav.hasResult() && nav.result()->polygons != polygons, "redo erases again");
                nav.runPaths();
            }
            frames(editor, device, 3);
            const std::string folder = outputPath("navmesh");
            std::string message;
            check(nav.save(folder, message), "navmesh saved");
            try {
                const tr::NavMesh back = tr::readNavMeshFile(folder + "/adv_foreas_concordia_wilderness.nav");
                check(back.polyCount() == nav.result()->polygons, "saved .nav reads back with every polygon");
            } catch (const std::exception&) {
                check(false, "saved .nav reads back with every polygon");
            }
            std::ifstream cover(folder + "/adv_foreas_concordia_wilderness.cover", std::ios::binary);
            unsigned char magic[2] = {};
            cover.read(reinterpret_cast<char*>(magic), 2);
            check(magic[0] == 0x1f && magic[1] == 0x8b, "saved .cover is gzip");
            check(nav.input_ && nav.input_->excludedEntities == 20 && nav.input_->obstacleTriangles > 0, "excluded objects fed as obstacles");
            const std::set<uint64_t> before = nav.excluded;
            nav.excluded.clear();
            std::string loaded;
            check(nav.loadExclusions(nav.exclusionsFile(folder), loaded) && nav.excluded == before, "navexclude.json reads back the exclusions");
            nav.exclusionsChanged();
            nav.strokes.clear();
            check(nav.loadStrokes(nav.strokesFile(folder), loaded) && nav.strokes.size() == 1 && nav.strokes[0].erase &&
                      nav.strokes[0].dabs.size() == 1 && std::fabs(nav.strokes[0].dabs[0].x - 787.6f) < 1e-3f,
                  "navpaint.json reads back the brush strokes");
            nav.clearStrokes();
            for (int k = 0; k < 3000 && (nav.building() || nav.patchPending()); ++k) frames(editor, device, 1);
        }

        // Back to server: its selection and options survive the switch.
        editor.setActive(editor.server_.get());
        frames(editor, device, 2);
        check(server.selection_.kind == SelectionKind::SpawnPool && ctx.scene->showServer, "server selection and layers kept across switches");
        // File > New Map: the dialog opens with suggested ids and a source map and draws; nothing is created (the game folder is the
        // user's). Creating a map is checked headless by viewport_test RASA_NEWMAPTEST on a copy of a game folder.
        {
            NewMapDialog& dialog = *editor.newMap_;
            dialog.open();
            frames(editor, device, 3);
            check(dialog.spec_.contextId > 0 && dialog.spec_.templateId > 0 && !dialog.spec_.sourceMap.empty() && !dialog.sourceLayers_.empty(),
                  "New Map dialog: ids suggested, a source map and its texture layers");
            NewMapSpec taken = dialog.spec_;
            taken.name = "adv_bootcamp";
            check(!validateNewMap(taken, *ctx.assets, *ctx.gameData, server.mapInfoContextIds()).empty(), "New Map refuses an existing map's name");
            taken.name = "rasaedit_smoke_unused";
            taken.contextId = 1220;
            check(!validateNewMap(taken, *ctx.assets, *ctx.gameData, server.mapInfoContextIds()).empty(), "New Map refuses a context id in use");
            // The map_info step on the database copy: a row added (a migration), read back once, the id then refused.
            std::string error;
            const int32_t id = dialog.spec_.contextId;
            const size_t before = server.mapInfoContextIds().size();
            const bool added = server.addMapInfo(id, "rasaedit_smoke_map", 7, 0, error);
            const std::vector<int32_t> after = server.mapInfoContextIds();
            check(added && after.size() == before + 1 && std::count(after.begin(), after.end(), id) == 1 &&
                      server.database_->contextIdForMap("rasaedit_smoke_map") == id,
                  ("New Map's map_info row saved and read back once" + (error.empty() ? std::string() : ": " + error)).c_str());
        }
        gpu::WaitForIdle(device);
        editor.releaseGpuResources();
    }
    ImGui::DestroyContext();
    gpu::DestroyDevice(device);
    SDL_Quit();
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
