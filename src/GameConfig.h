#pragma once
// Editing tabula_rasa.cfg: a section's entries, and registering a file under a key the game takes before the section's other keys
// (tr::configKeyOrder - [Paths] archives: the first key wins; [Data] zips: the first key comes first on Python's path).
#include <map>
#include <string>
#include <vector>

namespace gamecfg {

// A section's `key = value` lines: key, value as written (quotes kept), byte offset of the line and its length without the end of line.
struct Line {
    std::string key;
    std::string value;
    size_t at = 0;
    size_t length = 0;
};
// headerEnd: the offset just past the section's header line (npos when the section is missing).
std::vector<Line> sectionLines(const std::string& text, const std::string& section, size_t* headerEnd = nullptr);

// The key of the section's entry whose value names fileName (case-insensitive), "" if none (or no tabula_rasa.cfg).
std::string entryKey(const std::string& gameRoot, const std::string& section, const std::string& fileName);
// True when that entry exists and the game takes its key first among the section's keys.
bool entryFirst(const std::string& gameRoot, const std::string& section, const std::string& fileName);
// Makes the game take `<key> = "<value>"` first: adds the line right after the section header, or renames the existing entry's key.
// The key is baseKey, else baseKey1, baseKey2, ... - the first the game would take before every other key of the section. The first
// change keeps tabula_rasa.cfg.rasaedit-original. Returns what it did. Throws tr::FormatError.
std::string registerFirst(const std::string& gameRoot, const std::string& section, const std::string& baseKey, const std::string& value,
                          const std::string& fileName);

}  // namespace gamecfg

// Client mods' archives and data zips (the Dev client's mod loader, python_nca_internal/client_nca_internal/modloader.py, "archives
// and data zips"): mods/<mod>/archives/*.glm go in tabula_rasa.cfg [Paths], mods/<mod>/data/*.zip in [Data], under keys starting
// "AAA_Mod" that the loader owns, chosen so the game takes them before every other key, in mods/mods.cfg order (then each mod's files
// by name). The game reads both sections before any Python runs, so the loader's update shows at the next start; RasaEdit writes
// the same lines itself after writing a mod file, so the next start already loads it. Keep this in step with modloader.py.
namespace modcfg {

constexpr const char* kFolder = "mods";
constexpr const char* kKeyPrefix = "AAA_Mod";
constexpr const char* kRasaEditMod = "rasaedit";             // RasaEdit's own mod folder

// Mod folder names in load order (mods.cfg's listed ones, then the rest sorted; "-name" disabled ones left out).
std::vector<std::string> loadOrder(const std::string& gameRoot);
bool disabled(const std::string& gameRoot, const std::string& mod);
// {section, value} the mods want, in order ("Paths" for archives, "Data" for zips; values "mods/<mod>/<sub>/<file>").
std::vector<std::pair<std::string, std::string>> entries(const std::string& gameRoot);
// `count` keys the game takes, in this order, before every key of otherKeys; ok false when some other key comes first anyway.
std::vector<std::string> chooseKeys(const std::vector<std::string>& otherKeys, size_t count, bool* ok = nullptr);
// The cfg text with the owned keys of [Paths] / [Data] replaced by these entries (problems: sections where it did not work).
std::string withEntries(const std::string& text, const std::vector<std::pair<std::string, std::string>>& entries,
                        std::vector<std::string>* problems = nullptr);
// Rewrites tabula_rasa.cfg when its mod lines differ from the mods folder; "" when unchanged, else what changed. The first change
// keeps tabula_rasa.cfg.rasaedit-original. Throws tr::FormatError.
std::string sync(const std::string& gameRoot);
// The key naming `value` in [section] ("" if none) and whether the game takes it before every non-mod key.
std::string keyFor(const std::string& gameRoot, const std::string& section, const std::string& value);
// True when the game takes `key` of [section] before every key that is not a mod key.
bool beforeGameKeys(const std::string& gameRoot, const std::string& section, const std::string& key);

// RasaEdit's mod files: mods/rasaedit/archives/rasaedit_patch.glm and mods/rasaedit/data/rasaedit_text.zip (absolute paths).
std::string rasaEditArchive(const std::string& gameRoot);
std::string rasaEditTextZip(const std::string& gameRoot);
// Moves the files earlier versions wrote (data/rasaedit_patch.glm, data/rasaedit_text.zip) into the mod folder and drops their old
// tabula_rasa.cfg lines (keys other than the mods'); "" when there was nothing to move. Throws tr::FormatError.
std::string migrateOldPatches(const std::string& gameRoot);

}  // namespace modcfg

// The client text patch zip (CLAUDE.md "A separate Python patch zip works"): mods/rasaedit/data/rasaedit_text.zip (RasaEdit's mod
// folder; data/rasaedit_text.zip before 0.6.0), which tabula_rasa.cfg's [Data] puts on Python's path before game.zip. Shared by the
// Text workspace's save and viewport_test's in-game hooks.
namespace textpatch {

constexpr const char* kName = "rasaedit_text.zip";
std::string path(const std::string& gameRoot);   // modcfg::rasaEditTextZip
// The __init__.py every package level of a patch zip gets: it adds the same folder of every other zip on Python's path (game.zip,
// other mods' zips) to the package's path - Python 2.4 binds a package to the first path entry that has it, so modules the patch
// lacks still load from the others.
std::string forwardingInit();
// Writes module sources (game.zip entry stems under generated/, e.g. "generated/client/language/english/uielementlanguage" -> its
// Python source) into the patch as stored .py, merged into an existing patch (a compiled copy of a written module removed), with
// forwardingInit() for every package level. Written beside and swapped in after a read-back. Throws tr::FormatError.
void write(const std::string& patchPath, const std::map<std::string, std::string>& sources);
// Rewrites a patch's __init__.py files that earlier versions wrote (forwarding by the file name, right only beside game.zip).
void refreshInits(const std::string& patchPath);
// Brings tabula_rasa.cfg's mod lines in step (modcfg::sync); "" when nothing changed, else what was done.
std::string registerInConfig(const std::string& gameRoot);

}  // namespace textpatch