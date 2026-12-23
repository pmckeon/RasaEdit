#pragma once

#include "Gpu.h"
#include "Workspace.h"
#include "gamedata.h"

#include <SDL3/SDL_stdinc.h>

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// The Text workspace: the client's static text - the language modules of data/game.zip (generated/client/language/<language>/
// <name>language.pyo, e.g. missiontextlanguage, npcgreetinglanguage, itemtemplatelanguage). Every one holds a single
// `lookup` dict: id -> u'text', (id, gender) -> [u'text'] (gender 1 male / 2 female character), or (serverselection) id ->
// (name, region, port). A language dropdown picks the language; the Modules panel a module (or all of them, for searching);
// the Texts panel lists and searches the entries; the Entry panel edits the chosen entry's strings (both genders, or one each),
// adds and deletes entries, and lists where mission texts are used (the client's missionconversation / missionobjective /
// objectiveconversation tables). Undo / redo per change. Saving writes each edited module as Python source (tr::moduleSource,
// non-ASCII as \uXXXX) into a patch zip, mods/rasaedit/data/rasaedit_text.zip, that tabula_rasa.cfg's [Data] puts before game.zip (added on the
// first save), with forwarding package __init__.py files - or, when chosen ("Save to", setting textSave = game), into game.zip
// itself (first save keeps game.zip.rasaedit-original; compiled copies removed - Python's zip import takes a .pyo before a .py).
//
// New languages (TextLanguages.cpp): the client reserves ids for languages it has no text for (generated.client.languageidentifiers:
// RUSSIAN 10, SPANISH 8, ...). "New language" switches one on (activelookup) - or adds an id - and starts its modules as copies of the
// English ones. "Export" / "Import" exchange a language's texts with a spreadsheet as CSV (TextCsv.h).
class TextWorkspace : public Workspace {
public:
    explicit TextWorkspace(EditorContext& ctx);

    const char* name() const override { return "Text"; }
    const char* dockspaceName() const override { return "TextDockSpace"; }
    void buildDefaultLayout(ImGuiID dockspace) override;
    void drawPanels() override;
    void renderViewport(gpu::CommandBuffer*) override {}
    void onGameOpened() override;
    bool hasUnsavedChanges() const override { return version_ != savedVersion_; }
    bool saveChanges() override;
    void handleShortcuts() override;
    void drawEditMenu() override;
    void revertChanges();
    void showEntry(const std::string& module, int64_t id);     // switch to the module's language, select and scroll to the entry

    // For tests: the modules of the chosen language, choosing one, the shown rows and editing an entry's strings.
    struct ModuleInfo {
        std::string module;            // dotted, e.g. generated.client.language.english.missiontextlanguage
        std::string label;             // "missiontext"
        bool gendered = false;         // (id, gender) keys
        size_t ids = 0;                // distinct ids
    };
    const std::vector<std::string>& languages() const { return languages_; }
    void setLanguage(const std::string& language);
    const std::vector<ModuleInfo>& modules() const { return modules_; }
    void setModule(int index);         // -1 = all modules
    void setFilter(const std::string& filter);
    size_t rowCount();
    bool setText(const std::string& module, int64_t id, int gender, size_t item, const std::string& utf8);   // gender 0 = plain key
    std::string text(const std::string& module, int64_t id, int gender, size_t item) const;
    void undo();
    void redo();
    // Edits of any game.zip module's `lookup` from other panels (the Missions panel's client mission texts): one undo step (typing
    // in one field coalesces when coalesce is true and the label repeats), saved with the workspace's other changes. value nullptr
    // removes the entry. currentLookup: the module's lookup with pending edits (nullptr when the module is missing).
    struct EntryEdit {
        std::string module;
        tr::py::Ref key, value;
        std::string table = "lookup";  // the module's dict
    };
    void editEntries(const std::string& label, const std::vector<EntryEdit>& edits, bool coalesce);
    const tr::py::Object* currentLookup(const std::string& module, const std::string& table = "lookup") const;   // out of line: ui_smoke_test reaches privates by #define
    // Mission texts (missiontextlanguage): the English text (male character's) with pending edits; a new id - one past the largest id
    // of every language's module, pending edits included.
    std::string missionText(int64_t id) const;
    int64_t newMissionTextId() const;
    // Tests: save to this file instead (the patch zip, or with "Save to" game.zip a copy of game.zip; the game data is not reloaded
    // and tabula_rasa.cfg is not changed) - "" for the real save.
    void setSavePathForTests(const std::string& path) { savePathForTests_ = path; }
    bool saveToGameZip() const;          // the "Save to" choice (setting textSave)
    std::string patchZipPath() const;    // mods/rasaedit/data/rasaedit_text.zip
    // A language the client has an id for but no text: "RUSSIAN", 10, its own name for itself ("" = none known).
    struct ReservedLanguage {
        std::string name;
        int64_t id = 0;
        std::string displayName;
    };
    std::vector<ReservedLanguage> reservedLanguages() const;
    // Makes a language (one undo step): its id switched on, or a new id, and every English module copied. false + error when refused.
    bool createLanguage(const std::string& name, const std::string& displayName, std::string& error);
    // Whether the game's Options menu offers a language (active, and not for the public test server only), and switching that; on also
    // gives it the modules and texts it lacks, in English. One undo step. English stays on: the client falls back to it.
    bool languageInOptions(const std::string& language) const;
    bool setLanguageInOptions(const std::string& language, bool enabled, std::string& error);
    // The chosen language's texts (one module's label, or "" for all) as CSV: module, id, gender, part, english, <language>. The
    // language's column is empty where the text is still the English one.
    std::string exportCsv(const std::string& moduleLabel, bool untranslatedOnly, char separator, size_t* rowCountOut = nullptr) const;
    struct ImportReport {
        std::string language, error;         // error: nothing was imported
        size_t changed = 0, unchanged = 0, blank = 0;
        std::vector<std::string> problems;   // rows left out: "line 12 (missiontext #737): ..."
    };
    ImportReport importCsv(const std::string& bytes);   // one undo step; the language is the one the header names
    static constexpr const char* kTextPatchName = "rasaedit_text.zip";

private:
    struct Row {
        int module = 0;                // index into modules_
        int64_t id = 0;
        std::string preview;           // first string (gender 1), one line
        bool gendersDiffer = false;
    };
    struct Change {                    // one entry of one module: its value before and after (nullptr = absent)
        std::string module;
        tr::py::Ref key, before, after;
        std::string table = "lookup";
    };
    struct Step {
        std::vector<Change> changes;
        std::vector<std::pair<std::string, tr::py::Ref>> created;   // modules the step added (a new language's)
        struct Replaced {
            std::string module;
            tr::py::Ref before, after;                              // before: its pending edits, nullptr = as the game has it
        };
        std::vector<Replaced> replaced;                             // modules the step changed as a whole (texts filled in)
        std::string label;
    };

    void scanLanguages();              // the languages of the game data and the edits; leaves a language that is gone
    std::set<std::string> languageModuleNames(const std::string& language) const;
    void scanModules();
    void rebuildRows();
    const tr::py::Object* lookupOf(const std::string& module, const std::string& table = "lookup") const;
    tr::py::Ref copyOfModule(const std::string& module) const;
    tr::py::Object& editableTable(const std::string& module, const std::string& table);
    tr::py::Ref keyOf(const ModuleInfo& m, int64_t id, int gender) const;
    const tr::py::Object* valueOf(const ModuleInfo& m, int64_t id, int gender) const;
    void put(const std::string& module, const tr::py::Ref& key, const tr::py::Ref& value,   // nullptr removes
             const std::string& table = "lookup");
    void record(Step step, bool coalesce);
    void applyStep(const Step& step, bool forward);
    int moduleIndex(const std::string& module) const;
    void buildMissionReferences();
    void finishSave();

    void drawSaveTarget();
    void drawLanguageButtons();         // New language, Export, Import and their dialogs
    static void SDLCALL importFileCallback(void* userdata, const char* const* files, int filter);
    static void SDLCALL exportFileCallback(void* userdata, const char* const* files, int filter);
    std::string patchState() const;     // the patch zip's [Data] entry, as a line for the panel
    void drawModules();
    void drawTexts();
    void drawEntry();
    void addEntry();
    void deleteEntry();

    std::vector<std::string> languages_;
    std::string language_;
    std::vector<ModuleInfo> modules_;
    int module_ = -1;                  // -1 = all
    char filter_[128] = "";
    std::vector<Row> rows_;
    bool rowsDirty_ = true;
    int selectedModule_ = -1;
    int64_t selectedId_ = 0;
    bool scrollToSelection_ = false;
    bool sameForBoth_ = true;

    std::map<std::string, tr::py::Ref> edited_;          // module -> its globals with edits (copy of the game's)
    std::vector<Step> undo_, redo_;
    bool coalescing_ = false;                            // the text field being typed in extends the last step
    uint64_t version_ = 0, savedVersion_ = 0;
    std::multimap<int64_t, std::string> missionReferences_;   // missiontext id -> "mission 428: name text" etc.
    std::string savePathForTests_;

    // New language / export / import dialogs. The file dialogs may answer on another thread; drawLanguageButtons takes the paths.
    int newLanguage_ = 0;                // index into reservedLanguages(), past the end = another name
    char newLanguageName_[32] = "";
    char newLanguageDisplay_[64] = "";
    std::string newLanguageError_;
    bool exportAll_ = true, exportUntranslated_ = false;
    int exportSeparator_ = 0;            // 0 comma, 1 semicolon
    std::mutex fileMutex_;
    std::string importPicked_, exportPicked_;
    ImportReport importReport_;
};
