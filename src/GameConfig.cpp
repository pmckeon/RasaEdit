#include "GameConfig.h"

#include "assetlibrary.h"
#include "gamedata.h"
#include "trformats.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace gamecfg {

namespace {

std::string lower(const std::string& s) { return tr::toLowerAscii(s); }

fs::path configPath(const std::string& gameRoot) { return fs::u8path(gameRoot) / "tabula_rasa.cfg"; }

std::string readText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool names(const Line& l, const std::string& fileName) { return lower(l.value).find(lower(fileName)) != std::string::npos; }

// A key the game takes before every other key of the section (tr::configKeyOrder): baseKey, else baseKey1, 2, ...
std::string winningKey(const std::vector<Line>& others, const std::string& baseKey) {
    std::vector<std::string> keys;
    for (const Line& l : others) keys.push_back(l.key);
    for (int n = 0; n < 100000; ++n) {
        const std::string candidate = n ? baseKey + std::to_string(n) : baseKey;
        std::vector<std::string> with = keys;
        with.push_back(candidate);
        if (tr::configKeyOrder(with).front() == candidate) return candidate;
    }
    throw tr::FormatError("no key found that the game would take first");
}

}  // namespace

std::vector<Line> sectionLines(const std::string& text, const std::string& section, size_t* headerEnd) {
    std::vector<Line> lines;
    if (headerEnd) *headerEnd = std::string::npos;
    const std::string header = "[" + lower(section) + "]";
    bool inside = false;
    for (size_t p = 0; p < text.size();) {
        size_t end = text.find('\n', p);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(p, end - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = line;
        t.erase(0, std::min(t.size(), t.find_first_not_of(" \t")));
        if (!t.empty() && t[0] == '[') {
            inside = lower(t).rfind(header, 0) == 0;
            if (inside && headerEnd) *headerEnd = end < text.size() ? end + 1 : end;
        } else if (inside && !t.empty() && t[0] != ';' && t[0] != '#') {
            const size_t eq = t.find('=');
            if (eq != std::string::npos) {
                Line l;
                l.key = t.substr(0, eq);
                l.key.erase(l.key.find_last_not_of(" \t") + 1);
                l.value = t.substr(eq + 1);
                l.at = p;
                l.length = line.size();
                lines.push_back(l);
            }
        }
        p = end + 1;
    }
    return lines;
}

std::string entryKey(const std::string& gameRoot, const std::string& section, const std::string& fileName) {
    for (const Line& l : sectionLines(readText(configPath(gameRoot)), section))
        if (names(l, fileName)) return l.key;
    return {};
}

bool entryFirst(const std::string& gameRoot, const std::string& section, const std::string& fileName) {
    std::vector<std::string> keys;
    std::string key;
    for (const Line& l : sectionLines(readText(configPath(gameRoot)), section)) {
        keys.push_back(l.key);
        if (names(l, fileName)) key = l.key;
    }
    return !key.empty() && lower(tr::configKeyOrder(keys).front()) == lower(key);
}

std::string registerFirst(const std::string& gameRoot, const std::string& section, const std::string& baseKey, const std::string& value,
                          const std::string& fileName) {
    if (entryFirst(gameRoot, section, fileName))
        return "tabula_rasa.cfg already names " + fileName + " (" + entryKey(gameRoot, section, fileName) + ", taken first)";
    const fs::path cfg = configPath(gameRoot);
    std::error_code ec;
    if (!fs::exists(cfg, ec)) throw tr::FormatError("no tabula_rasa.cfg in " + gameRoot);
    std::string text = readText(cfg);
    const std::string eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    size_t headerEnd = std::string::npos;
    const std::vector<Line> lines = sectionLines(text, section, &headerEnd);
    if (headerEnd == std::string::npos) throw tr::FormatError("tabula_rasa.cfg has no [" + section + "] section");
    std::vector<Line> others;
    const Line* existing = nullptr;
    for (const Line& l : lines) {
        if (names(l, fileName)) existing = &l;
        else others.push_back(l);
    }
    // The game takes a section's keys in its hash-table order (tr::configKeyOrder) - not alphabetical order - so the key is chosen to
    // come first among the keys the file has.
    const std::string key = winningKey(others, baseKey);
    const std::string newLine = key + " = \"" + value + "\"";
    std::string what;
    if (existing) {
        what = "renamed " + existing->key + " to " + key + " (the old key was not taken first)";
        text.replace(existing->at, existing->length, newLine);
    } else {
        std::string line = newLine + eol;
        if (headerEnd == text.size() && !text.empty() && text.back() != '\n') line = eol + line;
        text.insert(headerEnd, line);
        what = "added " + newLine + " to [" + section + "]";
    }
    const fs::path backup = cfg.string() + ".rasaedit-original";
    if (!fs::exists(backup, ec)) fs::copy_file(cfg, backup, ec);
    const fs::path temp = cfg.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary);
        out.write(text.data(), std::streamsize(text.size()));
        if (!out) throw tr::FormatError("cannot write " + temp.string());
    }
    fs::rename(temp, cfg, ec);
    if (ec) throw tr::FormatError("cannot replace " + cfg.string() + ": " + ec.message());
    return what + " in " + cfg.string() + " (backup " + backup.filename().string() + ")";
}

}  // namespace gamecfg

namespace modcfg {

namespace {

using gamecfg::Line;
using gamecfg::configPath;
using gamecfg::lower;
using gamecfg::readText;
using gamecfg::sectionLines;

std::string utf8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

bool owned(const std::string& key) { return lower(key).rfind(lower(kKeyPrefix), 0) == 0; }

std::vector<std::string> fileLines(const fs::path& path) {
    std::vector<std::string> lines;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// mods.cfg: listed (in order) and disabled names, as modloader.py reads it.
void readModsCfg(const std::string& gameRoot, std::vector<std::string>& listed, std::vector<std::string>& off) {
    for (std::string line : fileLines(fs::u8path(gameRoot) / kFolder / "mods.cfg")) {
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        if (line[0] == '-') off.push_back(trim(line.substr(1)));
        else listed.push_back(line);
    }
}

bool contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// The cfg's lines (end of line dropped) and the section [name]'s header index and end (lines.size() when last); false if missing.
bool sectionSpan(const std::vector<std::string>& lines, const std::string& name, size_t& header, size_t& end) {
    bool found = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = trim(lines[i]);
        if (t.empty() || t[0] != '[') continue;
        if (found) {
            end = i;
            return true;
        }
        if (lower(t).rfind("[" + lower(name) + "]", 0) == 0) {
            found = true;
            header = i;
        }
    }
    end = lines.size();
    return found;
}

std::string lineKey(const std::string& line) {
    const std::string t = trim(line);
    if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[' || t.find('=') == std::string::npos) return {};
    return trim(t.substr(0, t.find('=')));
}

std::vector<std::string> splitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string t = text;
    for (size_t p = t.find("\r\n"); p != std::string::npos; p = t.find("\r\n", p)) t.erase(p, 1);
    size_t start = 0;
    for (;;) {
        const size_t nl = t.find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(t.substr(start));
            break;
        }
        lines.push_back(t.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

}  // namespace

std::vector<std::string> loadOrder(const std::string& gameRoot) {
    std::vector<std::string> present, listed, off, order;
    std::error_code ec;
    const fs::path folder = fs::u8path(gameRoot) / kFolder;
    if (!fs::is_directory(folder, ec)) return order;
    for (const auto& e : fs::directory_iterator(folder, ec))
        if (e.is_directory(ec)) present.push_back(utf8(e.path().filename()));
    std::sort(present.begin(), present.end());               // byte order, as Python 2's list.sort on str
    readModsCfg(gameRoot, listed, off);
    for (const std::string& n : listed)
        if (contains(present, n) && !contains(order, n) && !contains(off, n)) order.push_back(n);
    for (const std::string& n : present)
        if (!contains(order, n) && !contains(off, n)) order.push_back(n);
    return order;
}

bool disabled(const std::string& gameRoot, const std::string& mod) {
    std::vector<std::string> listed, off;
    readModsCfg(gameRoot, listed, off);
    return contains(off, mod);
}

std::vector<std::pair<std::string, std::string>> entries(const std::string& gameRoot) {
    std::vector<std::pair<std::string, std::string>> paths, data;
    std::error_code ec;
    for (const std::string& mod : loadOrder(gameRoot)) {
        for (int kind = 0; kind < 2; ++kind) {
            const char* sub = kind ? "data" : "archives";
            const std::string ext = kind ? ".zip" : ".glm";
            const fs::path folder = fs::u8path(gameRoot) / kFolder / fs::u8path(mod) / sub;
            if (!fs::is_directory(folder, ec)) continue;
            std::vector<std::string> files;
            for (const auto& e : fs::directory_iterator(folder, ec)) {
                const std::string name = utf8(e.path().filename());
                if (e.is_regular_file(ec) && name.size() > ext.size() && lower(name.substr(name.size() - ext.size())) == ext &&
                    name.find('"') == std::string::npos)
                    files.push_back(name);
            }
            std::stable_sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) { return lower(a) < lower(b); });
            for (const std::string& f : files)
                (kind ? data : paths).emplace_back(kind ? "Data" : "Paths", std::string(kFolder) + "/" + mod + "/" + sub + "/" + f);
        }
    }
    paths.insert(paths.end(), data.begin(), data.end());
    return paths;
}

std::vector<std::string> chooseKeys(const std::vector<std::string>& otherKeys, size_t count, bool* ok) {
    const std::vector<std::string> unique = tr::configKeyOrder(otherKeys);
    std::vector<std::string> keys;
    char buffer[64];
    for (size_t i = 0; i < count; ++i) {
        for (int n = 0;; ++n) {
            if (n) std::snprintf(buffer, sizeof buffer, "%s%03zu_%d", kKeyPrefix, i, n);
            else std::snprintf(buffer, sizeof buffer, "%s%03zu", kKeyPrefix, i);
            bool taken = false;
            for (const std::string& u : unique) taken = taken || lower(u) == lower(buffer);
            if (!taken && tr::configKeyBucket(buffer, unique.size() + count) == 0) break;
        }
        keys.push_back(buffer);
    }
    if (ok) {
        std::vector<std::string> all = unique;
        all.insert(all.end(), keys.begin(), keys.end());
        const std::vector<std::string> order = tr::configKeyOrder(all);
        *ok = true;
        for (size_t i = 0; i < count; ++i) *ok = *ok && lower(order[i]) == lower(keys[i]);
    }
    return keys;
}

std::string withEntries(const std::string& text, const std::vector<std::pair<std::string, std::string>>& wanted,
                        std::vector<std::string>* problems) {
    const std::string eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::vector<std::string> lines = splitLines(text);
    for (const char* section : {"Paths", "Data"}) {
        std::vector<std::string> values;
        for (const auto& [s, v] : wanted)
            if (s == section) values.push_back(v);
        size_t header = 0, end = 0;
        if (!sectionSpan(lines, section, header, end)) {
            if (values.empty()) continue;
            const std::string h = std::string("[") + section + "]";
            if (!lines.empty() && lines.back().empty()) lines.insert(lines.end() - 1, h);
            else lines.push_back(h);
            sectionSpan(lines, section, header, end);
        }
        std::vector<std::string> kept, others;
        for (size_t i = header + 1; i < end; ++i) {
            const std::string key = lineKey(lines[i]);
            if (!key.empty() && owned(key)) continue;
            kept.push_back(lines[i]);
            if (!key.empty()) others.push_back(key);
        }
        bool ok = true;
        const std::vector<std::string> keys = chooseKeys(others, values.size(), &ok);
        if (!ok && problems) problems->push_back(std::string("[") + section + "]: another key is taken before the mods' keys");
        std::vector<std::string> rebuilt(lines.begin(), lines.begin() + std::ptrdiff_t(header) + 1);
        for (size_t i = 0; i < values.size(); ++i) rebuilt.push_back(keys[i] + " = \"" + values[i] + "\"");
        rebuilt.insert(rebuilt.end(), kept.begin(), kept.end());
        rebuilt.insert(rebuilt.end(), lines.begin() + std::ptrdiff_t(end), lines.end());
        lines = std::move(rebuilt);
    }
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) out += eol;
        out += lines[i];
    }
    return out;
}

namespace {

void writeCfg(const fs::path& cfg, const std::string& text) {
    std::error_code ec;
    const fs::path backup = cfg.string() + ".rasaedit-original";
    if (!fs::exists(backup, ec)) fs::copy_file(cfg, backup, ec);
    const fs::path temp = cfg.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary);
        out.write(text.data(), std::streamsize(text.size()));
        if (!out) throw tr::FormatError("cannot write " + temp.string());
    }
    fs::rename(temp, cfg, ec);
    if (ec) throw tr::FormatError("cannot replace " + cfg.string() + ": " + ec.message());
}

}  // namespace

std::string sync(const std::string& gameRoot) {
    const fs::path cfg = configPath(gameRoot);
    std::error_code ec;
    if (!fs::exists(cfg, ec)) throw tr::FormatError("no tabula_rasa.cfg in " + gameRoot);
    const std::string text = readText(cfg);
    std::vector<std::string> problems;
    const auto wanted = entries(gameRoot);
    const std::string updated = withEntries(text, wanted, &problems);
    std::string note;
    for (const std::string& p : problems) note += "; " + p;
    if (updated == text) return note.empty() ? std::string() : note.substr(2);
    writeCfg(cfg, updated);
    return "tabula_rasa.cfg: " + std::to_string(wanted.size()) + " mod archive / data line(s) written (the game reads them at its next start)" + note;
}

std::string keyFor(const std::string& gameRoot, const std::string& section, const std::string& value) {
    for (const Line& l : sectionLines(readText(configPath(gameRoot)), section)) {
        std::string v = trim(l.value);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        std::replace(v.begin(), v.end(), '\\', '/');
        if (lower(v) == lower(value)) return l.key;
    }
    return {};
}

bool beforeGameKeys(const std::string& gameRoot, const std::string& section, const std::string& key) {
    std::vector<std::string> keys;
    for (const Line& l : sectionLines(readText(configPath(gameRoot)), section)) keys.push_back(l.key);
    for (const std::string& k : tr::configKeyOrder(keys)) {
        if (lower(k) == lower(key)) return true;
        if (!owned(k)) return false;
    }
    return false;
}

std::string rasaEditArchive(const std::string& gameRoot) {
    return (fs::u8path(gameRoot) / kFolder / kRasaEditMod / "archives" / "rasaedit_patch.glm").string();
}

std::string rasaEditTextZip(const std::string& gameRoot) {
    return (fs::u8path(gameRoot) / kFolder / kRasaEditMod / "data" / "rasaedit_text.zip").string();
}

std::string migrateOldPatches(const std::string& gameRoot) {
    std::string done;
    std::error_code ec;
    const fs::path root = fs::u8path(gameRoot);
    struct Old {
        const char* name;
        const char* section;
        std::string target;
    };
    const Old olds[] = {{"rasaedit_patch.glm", "Paths", rasaEditArchive(gameRoot)}, {"rasaedit_text.zip", "Data", rasaEditTextZip(gameRoot)}};
    const fs::path cfg = configPath(gameRoot);
    std::string text = readText(cfg);
    bool cfgChanged = false;
    for (const Old& old : olds) {
        const fs::path from = root / "data" / old.name;
        const fs::path to = fs::u8path(old.target);
        if (fs::exists(from, ec)) {
            if (fs::exists(to, ec))
                throw tr::FormatError("both " + from.string() + " and " + to.string() + " exist - remove the one not wanted");
            fs::create_directories(to.parent_path(), ec);
            fs::rename(from, to, ec);
            if (ec) throw tr::FormatError("cannot move " + from.string() + " to " + to.string() + " (is the game running?): " + ec.message());
            done += "; moved data/" + std::string(old.name) + " to " + to.string();
            if (std::string(old.section) == "Data") textpatch::refreshInits(to.string());
        }
        // Its old line (a key of RasaEdit's, e.g. AAA_RasaEdit39 / AAA_RasaEditText, naming data/<name>).
        for (const Line& l : sectionLines(text, old.section)) {
            std::string v = lower(l.value);
            std::replace(v.begin(), v.end(), '\\', '/');
            if (owned(l.key) || v.find("data/" + std::string(old.name)) == std::string::npos) continue;
            size_t length = l.length;
            if (l.at + length < text.size() && text[l.at + length] == '\r') ++length;
            if (l.at + length < text.size() && text[l.at + length] == '\n') ++length;
            text.erase(l.at, length);
            cfgChanged = true;
            done += "; removed " + l.key + " from [" + old.section + "]";
            break;
        }
    }
    if (cfgChanged) writeCfg(cfg, text);
    return done.empty() ? done : done.substr(2);
}

}  // namespace modcfg

namespace textpatch {

std::string path(const std::string& gameRoot) { return modcfg::rasaEditTextZip(gameRoot); }

std::string forwardingInit() {
    return "# Added by RasaEdit: this package also loads from the same folder of every other zip on Python's path (data/game.zip,\n"
           "# other mods' data zips) - Python 2.4 binds a package to the first path entry that has it.\n"
           "def _forward():\n"
           "    import sys\n"
           "    p = __path__[0].replace('\\\\', '/')\n"
           "    i = p.lower().rfind('.zip/')\n"
           "    if i < 0:\n"
           "        return\n"
           "    own = p[:i + 4].lower()\n"
           "    sub = p[i + 4:]\n"
           "    for z in sys.path:\n"
           "        n = z.replace('\\\\', '/')\n"
           "        if n.lower().endswith('.zip') and n.lower() != own and n + sub not in __path__:\n"
           "            __path__.append(n + sub)\n"
           "_forward()\n"
           "del _forward\n";
}

namespace {

// The __init__.py earlier versions wrote: __path__[0].replace('rasaedit_text.zip', 'game.zip') - right only beside game.zip.
bool oldForwarding(const tr::Bytes& data) {
    const std::string text(data.begin(), data.end());
    return text.find("__path__.append(__path__[0].replace(") != std::string::npos;
}

}  // namespace

void refreshInits(const std::string& patchPath) {
    std::map<std::string, tr::Bytes> replace;
    const std::string forward = forwardingInit();
    {
        tr::ZipArchive zip(patchPath);
        for (const tr::ZipEntry& z : zip.entries())
            if (tr::toLowerAscii(z.name).size() >= 12 && tr::toLowerAscii(z.name).compare(z.name.size() - 12, 12, "/__init__.py") == 0 &&
                oldForwarding(zip.read(z)))
                replace[z.name] = tr::Bytes(forward.begin(), forward.end());
        if (replace.empty()) return;
        fs::path temp = fs::path(patchPath);
        temp += ".rasaedit-new";
        tr::writeZip(zip, temp.string(), replace, {});
    }
    fs::path temp = fs::path(patchPath);
    temp += ".rasaedit-new";
    { tr::ZipArchive check(temp.string()); }
    std::error_code ec;
    fs::rename(temp, fs::path(patchPath), ec);
    if (ec) throw tr::FormatError("cannot replace " + patchPath + ": " + ec.message());
}

void write(const std::string& patchPath, const std::map<std::string, std::string>& sources) {
    const fs::path patch = fs::path(patchPath);
    const std::string forward = forwardingInit();
    std::map<std::string, tr::Bytes> replace;
    for (const auto& [stem, source] : sources) {
        if (tr::toLowerAscii(stem).rfind("generated/", 0) != 0) throw tr::FormatError(stem + " is not under generated/");
        replace[stem + ".py"] = tr::Bytes(source.begin(), source.end());
        for (size_t slash = stem.find('/'); slash != std::string::npos; slash = stem.find('/', slash + 1))
            replace[stem.substr(0, slash) + "/__init__.py"] = tr::Bytes(forward.begin(), forward.end());
    }
    std::error_code ec;
    fs::create_directories(patch.parent_path(), ec);
    fs::path temp = patch;
    temp += ".rasaedit-new";
    if (fs::exists(patch, ec)) {
        tr::ZipArchive existing(patch.string());
        std::vector<std::string> remove;                      // a compiled copy in the patch would be taken first
        for (const tr::ZipEntry& z : existing.entries())      // earlier versions' forwarding files
            if (!replace.count(z.name) && tr::toLowerAscii(z.name).size() >= 12 &&
                tr::toLowerAscii(z.name).compare(z.name.size() - 12, 12, "/__init__.py") == 0 && oldForwarding(existing.read(z)))
                replace[z.name] = tr::Bytes(forward.begin(), forward.end());
        for (const auto& [stem, source] : sources)
            for (const tr::ZipEntry& z : existing.entries()) {
                const std::string name = tr::toLowerAscii(z.name);
                if (name == tr::toLowerAscii(stem + ".pyo") || name == tr::toLowerAscii(stem + ".pyc")) remove.push_back(z.name);
            }
        tr::writeZip(existing, temp.string(), replace, remove);
    } else {
        tr::writeZip(temp.string(), replace);
    }
    { tr::ZipArchive check(temp.string()); }                // reads back (a broken write throws here, before the swap)
    fs::rename(temp, patch, ec);
    if (ec) throw tr::FormatError("cannot replace " + patch.string() + " (is the game running?): " + ec.message());
}

std::string registerInConfig(const std::string& gameRoot) { return modcfg::sync(gameRoot); }

}  // namespace textpatch