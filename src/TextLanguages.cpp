// The Text workspace's new languages and its CSV export / import (TextWorkspace.h, TextCsv.h).
//
// What the client needs for a language (client/clientlanguagemanager.py SetLanguage, client/ui/optionswindow.py): an id in
// generated.client.languageidentifiers whose activelookup is 1 (the Options menu lists those; an inactive one falls back to English)
// and the package generated/client/language/<name in lower case>/ with every module English has - a missing module or id is an
// exception or a missing-translation message. Not needed: a [Paths.<Language>] section in tabula_rasa.cfg (GameClient::Initialize reads
// it for every language but English; FUN_00478ac0 leaves the list as it is when there is none), a keyboard (keymapping.languageKeyboard
// has the reserved ids; others get QWERTY), anything on the server.
#include "TextWorkspace.h"

#include "TextCsv.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace py = tr::py;

namespace {

const char* kIdentifiers = "generated.client.languageidentifiers";
const char* kDisplayNames = "generated.client.language.languageidentifierslanguage";
const char* kLanguages = "generated.client.language.";

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return s;
}

std::string upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = char(c - 32);
    return s;
}

// An 8-bit string, as the client's own language names are (they become module names and option values).
py::Ref makeBytes(const std::string& s) {
    py::Ref o = std::make_shared<py::Object>();
    o->kind = py::Kind::String;
    o->text = s;
    return o;
}

std::vector<std::string> stringsOf(const py::Object* value) {
    std::vector<std::string> out;
    if (!value) return out;
    if (value->kind == py::Kind::String) out.push_back(value->text);
    else if (value->kind == py::Kind::List || value->kind == py::Kind::Tuple)
        for (const py::Ref& item : value->items)
            if (item->kind == py::Kind::String) out.push_back(item->text);
    return out;
}

// A copy of `value` with its strings replaced by `texts` (as many as it has).
py::Ref withStrings(const py::Object& value, const std::vector<std::string>& texts) {
    if (value.kind == py::Kind::String) return py::makeText(texts.at(0));
    std::vector<py::Ref> items;
    size_t k = 0;
    for (const py::Ref& i : value.items) items.push_back(i->kind == py::Kind::String ? py::makeText(texts.at(k++)) : i);
    return value.kind == py::Kind::List ? py::makeList(items) : py::makeTuple(items);
}

// Line ends as \n: spreadsheets do not keep the game's \r\n inside a cell.
std::string plainLines(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 >= s.size() || s[i + 1] != '\n') out += '\n';
        } else out += s[i];
    }
    return out;
}

// `s` (plain lines) with the line ends `like` has.
std::string linesLike(const std::string& s, const std::string& like) {
    const bool crlf = like.find("\r\n") != std::string::npos, cr = !crlf && like.find('\r') != std::string::npos;
    if (!crlf && !cr) return s;
    std::string out;
    for (const char c : s) {
        if (c == '\n') out += crlf ? "\r\n" : "\r";
        else out += c;
    }
    return out;
}

bool isGendered(const py::Object& lookup) { return !lookup.entries.empty() && lookup.entries[0].first->kind == py::Kind::Tuple; }

const py::Object* valueIn(const py::Object* lookup, bool gendered, int64_t id, int gender) {
    if (!lookup) return nullptr;
    return gendered ? py::dictGetTuple(lookup, {id, gender}) : py::dictGet(lookup, id);
}

}  // namespace

// ------------------------------------------------------------------------------------------
// New languages
// ------------------------------------------------------------------------------------------
std::vector<TextWorkspace::ReservedLanguage> TextWorkspace::reservedLanguages() const {
    std::vector<ReservedLanguage> out;
    const py::Object* names = lookupOf(kIdentifiers, "byvalue");
    if (!names) return out;
    const py::Object* display = lookupOf(kDisplayNames);
    for (const auto& e : names->entries) {
        ReservedLanguage l;
        l.name = py::asString(e.second.get());
        l.id = py::asInt(e.first.get());
        if (std::find(languages_.begin(), languages_.end(), lower(l.name)) != languages_.end()) continue;
        l.displayName = py::asString(py::dictGet(display, l.id));
        if (l.displayName.compare(0, 5, "TODO:") == 0) l.displayName.clear();   // the client's own, for Portuguese
        if (l.displayName.empty() && l.name == "RUSSIAN") l.displayName = "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9";
        if (l.displayName.empty() && l.name == "PORTUGUESE") l.displayName = "Portugu\xC3\xAAs";
        out.push_back(l);
    }
    std::sort(out.begin(), out.end(), [](const ReservedLanguage& a, const ReservedLanguage& b) { return a.name < b.name; });
    return out;
}

bool TextWorkspace::createLanguage(const std::string& requested, const std::string& displayName, std::string& error) {
    error.clear();
    if (!ctx_.gameData) {
        error = "Open a game folder first.";
        return false;
    }
    const std::string name = upper(requested), folder = lower(requested);
    // The name becomes a Python package and an option value.
    if (name.empty() || name.size() > 24 || !std::all_of(name.begin(), name.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
        error = "The name is letters A - Z only, e.g. Polish.";
        return false;
    }
    if (std::find(languages_.begin(), languages_.end(), folder) != languages_.end()) {
        error = "The client already has " + folder + ".";
        return false;
    }
    if (displayName.empty()) {
        error = "Enter the language's own name for itself.";
        return false;
    }
    const py::Object* byValue = lookupOf(kIdentifiers, "byvalue");
    const std::set<std::string> english = languageModuleNames("english");
    if (!byValue || english.empty()) {
        error = "The game data has no language list or no English text.";
        return false;
    }
    int64_t id = 0, largest = 0;
    for (const auto& e : byValue->entries) {
        largest = std::max(largest, py::asInt(e.first.get()));
        if (py::asString(e.second.get()) == name) id = py::asInt(e.first.get());
    }
    try {
        Step step;
        step.label = "new language " + folder;
        const std::string englishPrefix = std::string(kLanguages) + "english.";
        for (const std::string& module : english) {
            const std::string label = module.substr(englishPrefix.size());
            if (label.compare(0, 2, "__") == 0) continue;       // the package's __init__: written by the save
            const std::string made = std::string(kLanguages) + folder + "." + label;
            step.created.emplace_back(made, copyOfModule(module));
        }
        for (const auto& m : step.created) edited_[m.first] = m.second;
        const auto set = [&](const char* module, const char* table, const py::Ref& key, const py::Ref& value) {
            const py::Object* dict = lookupOf(module, table);
            if (!dict) return;                                  // a table this client version lacks
            step.changes.push_back(Change{module, key, py::dictGetRef(*dict, *key), value, table});
            put(module, key, value, table);
        };
        if (!id) {
            id = largest + 1;
            set(kIdentifiers, "byvalue", py::makeInt(id), makeBytes(name));
            set(kIdentifiers, "bystring", makeBytes(name), py::makeInt(id));
            set(kIdentifiers, "invlookup", makeBytes(name), py::makeInt(id));
            set(kIdentifiers, "displayfamilynamefirstlookup", makeBytes(name), py::makeInt(0));
        }
        set(kIdentifiers, "activelookup", py::makeInt(id), py::makeInt(1));
        set(kIdentifiers, "publictestonlylookup", py::makeInt(id), py::makeInt(0));
        set(kDisplayNames, "lookup", py::makeInt(id), py::makeText(displayName));
        const size_t modules = step.created.size();
        coalescing_ = false;
        record(std::move(step), false);
        scanLanguages();
        setLanguage(folder);
        ctx_.setStatus("Added " + folder + " (id " + std::to_string(id) + "): " + std::to_string(modules) +
                       " modules with the English text - translate them here or with Export / Import, then save", false);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool TextWorkspace::languageInOptions(const std::string& language) const {
    const int64_t id = py::asInt(py::dictGet(lookupOf(kIdentifiers, "bystring"), upper(language)));
    // client/ui/optionswindow.py: active, and publictestonly ones (Korean and Japanese as shipped) only with Client.Info.IsPTS.
    return id && py::asInt(py::dictGet(lookupOf(kIdentifiers, "activelookup"), id)) != 0 &&
           py::asInt(py::dictGet(lookupOf(kIdentifiers, "publictestonlylookup"), id)) == 0;
}

bool TextWorkspace::setLanguageInOptions(const std::string& language, bool enabled, std::string& error) {
    error.clear();
    if (languageInOptions(language) == enabled) return true;
    if (language == "english") {
        error = "English stays on: the client falls back to it.";
        return false;
    }
    const int64_t id = ctx_.gameData ? py::asInt(py::dictGet(lookupOf(kIdentifiers, "bystring"), upper(language))) : 0;
    if (!id) {
        error = "The client has no id for " + language + ".";
        return false;
    }
    try {
        Step step;
        step.label = std::string(enabled ? "enable " : "disable ") + language;
        size_t filled = 0;
        if (enabled) {
            // The client loads every module of a language when it is chosen; a missing one is an exception, a missing id shows "Missing
            // translation". Korean and Japanese lack 64 / 70 ids. Chinese is a placeholder: 16 modules of a few English texts marked as
            // Chinese, most without the character gender in their keys, which the client does not find - those become the English ones.
            const std::string englishPrefix = std::string(kLanguages) + "english.";
            const std::set<std::string> has = languageModuleNames(language);
            for (const std::string& module : languageModuleNames("english")) {
                const std::string label = module.substr(englishPrefix.size());
                const std::string own = std::string(kLanguages) + language + "." + label;
                if (label.compare(0, 2, "__") == 0) continue;
                if (!has.count(own)) {
                    step.created.emplace_back(own, copyOfModule(module));
                    continue;
                }
                const py::Object *source = lookupOf(module), *target = lookupOf(own);
                if (!source || !target || source->kind != py::Kind::Dict || target->kind != py::Kind::Dict || source->entries.empty()) continue;
                // Filled in a copy of the module, which the step puts in place whole.
                const bool otherKeys = !target->entries.empty() && isGendered(*source) != isGendered(*target);
                size_t gaps = 0;
                for (const auto& e : source->entries) gaps += otherKeys || !py::dictGetRef(*target, *e.first) ? 1 : 0;
                if (!gaps) continue;
                filled += gaps;
                const py::Ref copy = copyOfModule(own);
                if (otherKeys) py::dictPut(*copy, py::makeText("lookup"), py::makeDict());
                py::Object& lookup = *const_cast<py::Object*>(py::dictGet(copy.get(), "lookup"));
                for (const auto& e : source->entries)
                    if (!py::dictGetRef(lookup, *e.first)) py::dictPut(lookup, e.first, py::deepCopy(e.second));
                const auto edited = edited_.find(own);
                step.replaced.push_back({own, edited == edited_.end() ? nullptr : edited->second, copy});
            }
        }
        for (const auto& m : step.created) edited_[m.first] = m.second;
        for (const auto& m : step.replaced) edited_[m.module] = m.after;
        const auto set = [&](const char* table, int64_t value) {
            const py::Object* dict = lookupOf(kIdentifiers, table);
            const py::Ref key = py::makeInt(id), after = py::makeInt(value);
            if (!dict || py::asInt(py::dictGet(dict, id), -1) == value) return;
            step.changes.push_back(Change{kIdentifiers, key, py::dictGetRef(*dict, *key), after, table});
            put(kIdentifiers, key, after, table);
        };
        set("activelookup", enabled ? 1 : 0);
        if (enabled) set("publictestonlylookup", 0);
        const size_t added = step.created.size();
        coalescing_ = false;
        record(std::move(step), false);
        if (added) scanLanguages();
        scanModules();
        ctx_.setStatus(language + (enabled ? " is offered in the game's Options menu" : " is no longer offered in the game's Options menu") +
                       (added || filled ? "; the texts it lacked are the English ones (" + std::to_string(added) + " modules, " + std::to_string(filled) +
                                              " single texts)" : std::string()) + " - not saved yet", false);
        rowsDirty_ = true;
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

// ------------------------------------------------------------------------------------------
// Export / import
// ------------------------------------------------------------------------------------------
std::string TextWorkspace::exportCsv(const std::string& moduleLabel, bool untranslatedOnly, char separator, size_t* rowCountOut) const {
    const bool translation = language_ != "english";
    std::vector<textcsv::Row> rows;
    rows.push_back({"module", "id", "gender", "part", "english"});
    if (translation) rows.back().push_back(language_);

    // The modules of English and the language, by name.
    std::set<std::string> labels;
    for (const std::string& language : {std::string("english"), language_}) {
        const size_t prefix = std::strlen(kLanguages) + language.size() + 1;
        for (const std::string& module : languageModuleNames(language)) {
            std::string label = module.substr(prefix);
            if (label.size() > 8 && label.compare(label.size() - 8, 8, "language") == 0) label.resize(label.size() - 8);
            else continue;
            if (moduleLabel.empty() || label == moduleLabel) labels.insert(label);
        }
    }
    for (const std::string& label : labels) {
        const py::Object* english = lookupOf(std::string(kLanguages) + "english." + label + "language");
        const py::Object* target = translation ? lookupOf(std::string(kLanguages) + language_ + "." + label + "language") : english;
        const bool gendered = (english && isGendered(*english)) || (target && isGendered(*target));
        std::set<int64_t> ids;
        for (const py::Object* lookup : {english, target})
            if (lookup)
                for (const auto& e : lookup->entries) ids.insert(gendered ? py::asInt(py::item(e.first.get(), 0)) : py::asInt(e.first.get()));
        for (const int64_t id : ids) {
            const auto add = [&](int gender, const char* genderName) {
                const std::vector<std::string> from = stringsOf(valueIn(english, gendered, id, gender));
                const std::vector<std::string> to = stringsOf(valueIn(target, gendered, id, gender));
                for (size_t k = 0; k < std::max(from.size(), to.size()); ++k) {
                    const std::string a = k < from.size() ? plainLines(from[k]) : std::string();
                    std::string b = k < to.size() ? plainLines(to[k]) : std::string();
                    if (a.empty() && b.empty()) continue;
                    if (translation && b == a) b.clear();
                    if (translation && untranslatedOnly && !b.empty()) continue;
                    rows.push_back({label, std::to_string(id), genderName, std::to_string(k + 1), textcsv::guard(a)});
                    if (translation) rows.back().push_back(textcsv::guard(b));
                }
            };
            if (!gendered) add(0, "");
            else if (stringsOf(valueIn(english, true, id, 1)) == stringsOf(valueIn(english, true, id, 2)) &&
                     stringsOf(valueIn(target, true, id, 1)) == stringsOf(valueIn(target, true, id, 2))) add(1, "both");
            else {
                add(1, "male");
                add(2, "female");
            }
        }
    }
    if (rowCountOut) *rowCountOut = rows.size() - 1;
    return textcsv::write(rows, separator);
}

TextWorkspace::ImportReport TextWorkspace::importCsv(const std::string& bytes) {
    ImportReport report;
    if (!ctx_.gameData) {
        report.error = "Open a game folder first.";
        return report;
    }
    Step step;
    // Takes back what a failed import has changed.
    const auto undoAll = [&] {
        for (auto it = step.changes.rbegin(); it != step.changes.rend(); ++it) put(it->module, it->key, it->before, it->table);
        for (const auto& m : step.created) edited_.erase(m.first);
    };
    try {
        std::vector<size_t> lines;
        const std::vector<textcsv::Row> rows = textcsv::read(bytes, &lines);
        if (rows.empty()) throw std::runtime_error("the file is empty");

        // Columns by their heading, so a translator may add or reorder some; the text column is headed with its language.
        int moduleColumn = -1, idColumn = -1, genderColumn = -1, partColumn = -1, englishColumn = -1, textColumn = -1;
        std::string unknown;
        for (size_t c = 0; c < rows[0].size(); ++c) {
            std::string h = lower(rows[0][c]);
            while (!h.empty() && h.back() == ' ') h.pop_back();
            if (h == "module") moduleColumn = int(c);
            else if (h == "id") idColumn = int(c);
            else if (h == "gender") genderColumn = int(c);
            else if (h == "part") partColumn = int(c);
            else if (h == "english") englishColumn = int(c);
            else if (std::find(languages_.begin(), languages_.end(), h) != languages_.end()) {
                if (textColumn >= 0) throw std::runtime_error("the file has columns for two languages (" + report.language + " and " + h + ") - keep one");
                textColumn = int(c);
                report.language = h;
            } else if (!h.empty()) unknown += (unknown.empty() ? "" : ", ") + h;
        }
        if (moduleColumn < 0 || idColumn < 0 || genderColumn < 0 || partColumn < 0)
            throw std::runtime_error("the first line needs the headings module, id, gender and part, as an export has them");
        if (textColumn < 0 && !unknown.empty())
            throw std::runtime_error("no column is headed with a language the client has (found: " + unknown + ") - make a new language first");
        if (textColumn < 0) {
            if (englishColumn < 0) throw std::runtime_error("no column is headed with a language");
            textColumn = englishColumn;
            report.language = "english";
        }

        const std::string prefix = std::string(kLanguages) + report.language + ".";
        for (size_t r = 1; r < rows.size(); ++r) {
            const auto cell = [&](int c) { return c >= 0 && size_t(c) < rows[r].size() ? rows[r][size_t(c)] : std::string(); };
            const std::string label = lower(cell(moduleColumn)), idText = cell(idColumn), gender = lower(cell(genderColumn)), partText = cell(partColumn);
            const auto problem = [&](const std::string& what) {
                report.problems.push_back("line " + std::to_string(lines[r]) + " (" + label + " #" + idText + "): " + what);
            };
            if (std::all_of(rows[r].begin(), rows[r].end(), [](const std::string& s) { return s.empty(); })) continue;
            const std::string text = plainLines(textcsv::unguard(cell(textColumn)));
            if (text.empty()) {
                ++report.blank;
                continue;
            }
            const auto number = [](const std::string& s) {
                return !s.empty() && s.size() < 16 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }) ? std::stoll(s) : -1;
            };
            const int64_t id = number(idText), part = partText.empty() ? 1 : number(partText);
            if (id < 0 || part < 1) {
                problem("the id or part is not a number");
                continue;
            }
            const std::string module = prefix + label + "language", englishModule = std::string(kLanguages) + "english." + label + "language";
            const py::Object* english = lookupOf(englishModule);
            const py::Object* target = lookupOf(module);
            if (!target && !english) {
                problem("the client has no such module");
                continue;
            }
            const bool gendered = target ? isGendered(*target) : isGendered(*english);
            std::vector<int> genders{0};
            if (gendered) {
                if (gender == "male") genders = {1};
                else if (gender == "female") genders = {2};
                else if (gender == "both" || gender.empty()) genders = {1, 2};
                else {
                    problem("the gender is both, male or female, not \"" + gender + "\"");
                    continue;
                }
            }
            bool changed = false, known = false;
            std::string wrong;
            for (const int g : genders) {
                const py::Object* source = valueIn(english, gendered, id, g);
                const py::Object* current = valueIn(lookupOf(module), gendered, id, g);
                const py::Object* shape = current ? current : source;    // an entry the language lacks starts as the English one
                std::vector<std::string> texts = stringsOf(shape);
                if (size_t(part) > texts.size()) continue;
                known = true;
                const std::vector<std::string> originals = stringsOf(source ? source : current);
                std::string& slot = texts[size_t(part) - 1];
                if (current && plainLines(slot) == text) continue;
                if (size_t(part) <= originals.size()) wrong = textcsv::placeholderProblem(originals[size_t(part) - 1], text);
                if (!wrong.empty()) break;
                slot = linesLike(text, slot);
                const py::Ref value = withStrings(*shape, texts);
                if (!target) {                                           // a module the language lacks (Chinese has 16 of 42)
                    step.created.emplace_back(module, copyOfModule(englishModule));
                    edited_[module] = step.created.back().second;
                    target = lookupOf(module);
                }
                const py::Ref key = gendered ? py::makeTuple({py::makeInt(id), py::makeInt(g)}) : py::makeInt(id);
                step.changes.push_back(Change{module, key, py::dictGetRef(*lookupOf(module), *key), value});
                put(module, key, value);
                changed = true;
            }
            if (!wrong.empty()) problem(wrong);
            else if (!known) problem("the client has no such text");
            else if (changed) ++report.changed;
            else ++report.unchanged;
        }
        step.label = "import";
        coalescing_ = false;
        const bool any = !step.changes.empty(), modulesMade = !step.created.empty();
        record(std::move(step), false);
        if (modulesMade) scanLanguages();
        setLanguage(report.language);
        if (any) scanModules();
        rowsDirty_ = true;
        ctx_.setStatus("Imported " + std::to_string(report.changed) + " " + report.language + " text(s), " + std::to_string(report.unchanged) +
                       " unchanged, " + std::to_string(report.blank) + " blank" +
                       (report.problems.empty() ? "" : ", " + std::to_string(report.problems.size()) + " left out") + " - not saved yet",
                       !report.problems.empty());
    } catch (const std::exception& e) {
        undoAll();
        report = ImportReport{};
        report.error = e.what();
        ctx_.setStatus("Import failed: " + report.error, true);
    }
    return report;
}

// ------------------------------------------------------------------------------------------
// Dialogs
// ------------------------------------------------------------------------------------------
void SDLCALL TextWorkspace::importFileCallback(void* userdata, const char* const* files, int) {
    if (!files || !files[0]) return;
    auto* self = static_cast<TextWorkspace*>(userdata);
    std::lock_guard<std::mutex> lock(self->fileMutex_);
    self->importPicked_ = files[0];
}

void SDLCALL TextWorkspace::exportFileCallback(void* userdata, const char* const* files, int) {
    if (!files || !files[0]) return;
    auto* self = static_cast<TextWorkspace*>(userdata);
    std::lock_guard<std::mutex> lock(self->fileMutex_);
    self->exportPicked_ = files[0];
}

void TextWorkspace::drawLanguageButtons() {
    static const SDL_DialogFileFilter filters[] = {{"CSV spreadsheet", "csv"}, {"All files", "*"}};
    std::string importPath, exportPath;
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        importPath.swap(importPicked_);
        exportPath.swap(exportPicked_);
    }
    if (!exportPath.empty()) {
        // Windows' own dialog adds no extension.
        const size_t slash = exportPath.find_last_of("/\\"), dot = exportPath.rfind('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) exportPath += ".csv";
        size_t rows = 0;
        const std::string csv = exportCsv(exportAll_ || module_ < 0 ? std::string() : modules_[size_t(module_)].label, exportUntranslated_,
                                          exportSeparator_ == 1 ? ';' : ',', &rows);
        if (SDL_SaveFile(exportPath.c_str(), csv.data(), csv.size()))
            ctx_.setStatus("Exported " + std::to_string(rows) + " " + language_ + " text(s) to " + exportPath, false);
        else ctx_.setStatus(std::string("Export failed (is the file open in a spreadsheet?): ") + SDL_GetError(), true);
    }
    if (!importPath.empty()) {
        size_t size = 0;
        if (void* data = SDL_LoadFile(importPath.c_str(), &size)) {
            const std::string bytes(static_cast<const char*>(data), size);
            SDL_free(data);
            importReport_ = importCsv(bytes);
        } else {
            importReport_ = ImportReport{};
            importReport_.error = std::string("cannot read the file: ") + SDL_GetError();
        }
        ImGui::OpenPopup("Import texts");
    }

    // Preview hook: RASAEDIT_TEXT_DIALOG=new|export|cyrillic|<file.csv> opens that dialog (a file is imported) once.
    static bool previewed = false;
    const char* preview = previewed ? nullptr : SDL_getenv("RASAEDIT_TEXT_DIALOG");
    const std::string dialog = preview ? preview : "";
    previewed = true;
    if (!dialog.empty() && dialog != "new" && dialog != "export" && dialog != "cyrillic") {
        std::lock_guard<std::mutex> lock(fileMutex_);
        importPicked_ = dialog;
    }
    if (ImGui::Button("New language...") || dialog == "new") {
        newLanguage_ = 0;
        const auto reserved = reservedLanguages();
        for (size_t k = 0; k < reserved.size(); ++k)
            if (reserved[k].name == "RUSSIAN") newLanguage_ = int(k);
        SDL_snprintf(newLanguageDisplay_, sizeof newLanguageDisplay_, "%s", reserved.empty() ? "" : reserved[size_t(newLanguage_)].displayName.c_str());
        newLanguageName_[0] = 0;
        newLanguageError_.clear();
        ImGui::OpenPopup("New language");
    }
    ImGui::SetItemTooltip("Add a language to the client, starting with the English text");
    ImGui::SameLine();
    if (ImGui::Button("Export...") || dialog == "export") ImGui::OpenPopup("Export texts");
    ImGui::SetItemTooltip("Write the %s texts to a CSV file for a spreadsheet or translation tool", language_.c_str());
    ImGui::SameLine();
    if (ImGui::Button("Import..."))
        SDL_ShowOpenFileDialog(importFileCallback, this, ctx_.window, filters, 2, nullptr, false);
    ImGui::SetItemTooltip("Take the texts of an exported CSV file back in (one undo step; nothing is written to the game until you save)");
    ImGui::SameLine();
    if (ImGui::Button("Cyrillic letters...") || dialog == "cyrillic") ctx_.showCyrillicFont = true;
    ImGui::SetItemTooltip("Choose the font the game draws Russian (and other Cyrillic) letters with (opens in the UI workspace)");

    if (ImGui::BeginPopupModal("New language", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto reserved = reservedLanguages();
        const bool other = newLanguage_ >= int(reserved.size());
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        if (ImGui::BeginCombo("Language", other ? "Another..." : lower(reserved[size_t(newLanguage_)].name).c_str())) {
            for (size_t k = 0; k <= reserved.size(); ++k) {
                const bool last = k == reserved.size();
                if (ImGui::Selectable(last ? "Another..." : lower(reserved[k].name).c_str(), int(k) == newLanguage_)) {
                    newLanguage_ = int(k);
                    SDL_snprintf(newLanguageDisplay_, sizeof newLanguageDisplay_, "%s", last ? "" : reserved[k].displayName.c_str());
                }
                if (!last) ImGui::SetItemTooltip("The client already has an id for it (%lld), but no text", static_cast<long long>(reserved[k].id));
            }
            ImGui::EndCombo();
        }
        if (other) {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
            ImGui::InputTextWithHint("Name in English", "e.g. Polish", newLanguageName_, sizeof newLanguageName_);
        }
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        ImGui::InputTextWithHint("Its own name", "e.g. Polski", newLanguageDisplay_, sizeof newLanguageDisplay_);
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
        ImGui::TextDisabled("Every text starts as the English one, and the language appears in the game's Options menu. The game's own fonts have "
                            "Latin letters only; for Russian and other Cyrillic text choose a font with \"Cyrillic letters...\".");
        if (!newLanguageError_.empty()) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", newLanguageError_.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Create") &&
            createLanguage(other ? newLanguageName_ : reserved[size_t(newLanguage_)].name, newLanguageDisplay_, newLanguageError_))
            ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Export texts", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const bool translation = language_ != "english";
        ImGui::Text("Language: %s", language_.c_str());
        if (ImGui::RadioButton("All modules", exportAll_ || module_ < 0)) exportAll_ = true;
        ImGui::BeginDisabled(module_ < 0);
        if (ImGui::RadioButton(module_ < 0 ? "Only one module (choose it in Modules)" : ("Only " + modules_[size_t(module_)].label).c_str(),
                               !exportAll_ && module_ >= 0))
            exportAll_ = false;
        ImGui::EndDisabled();
        if (translation) ImGui::Checkbox("Only texts that are still English", &exportUntranslated_);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        ImGui::Combo("Separator", &exportSeparator_, "Comma\0Semicolon\0");
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
        ImGui::TextDisabled("Semicolon for Excel on a Russian, German or French system; otherwise comma. Import takes both.");
        if (translation)
            ImGui::TextDisabled("Fill in the %s column and leave the others as they are. An empty cell means not translated yet. Keep "
                                "%%s, %%(name)s and similar in the text. Save as CSV UTF-8.", language_.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Export...")) {
            SDL_ShowSaveFileDialog(exportFileCallback, this, ctx_.window, filters, 2, ("tabula_rasa_" + language_ + ".csv").c_str());
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 42, 0));
    if (ImGui::BeginPopupModal("Import texts", nullptr, ImGuiWindowFlags_NoResize)) {
        if (!importReport_.error.empty()) ImGui::TextWrapped("Nothing was imported: %s.", importReport_.error.c_str());
        else {
            ImGui::Text("%s: %zu text(s) changed, %zu already the same, %zu left empty.", importReport_.language.c_str(), importReport_.changed,
                        importReport_.unchanged, importReport_.blank);
            ImGui::TextDisabled("Not saved yet: Ctrl+S writes the change, Ctrl+Z takes it back.");
            if (!importReport_.problems.empty()) {
                ImGui::Spacing();
                ImGui::Text("%zu row(s) were left out:", importReport_.problems.size());
                if (ImGui::BeginChild("problems", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 14), ImGuiChildFlags_Borders,
                                      ImGuiWindowFlags_HorizontalScrollbar)) {
                    ImGuiListClipper clipper;
                    clipper.Begin(int(importReport_.problems.size()));
                    while (clipper.Step())
                        for (int k = clipper.DisplayStart; k < clipper.DisplayEnd; ++k) ImGui::TextUnformatted(importReport_.problems[size_t(k)].c_str());
                }
                ImGui::EndChild();
                if (ImGui::Button("Copy the list")) {
                    std::string all;
                    for (const std::string& p : importReport_.problems) all += p + "\n";
                    ImGui::SetClipboardText(all.c_str());
                }
                ImGui::SameLine();
            }
        }
        if (ImGui::Button("Close")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}
