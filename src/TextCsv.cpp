#include "TextCsv.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <stdexcept>

namespace textcsv {

namespace {

const char* kBom = "\xEF\xBB\xBF";

bool isDigit(char c) { return c >= '0' && c <= '9'; }

// The offset of the first byte that is not valid UTF-8, or npos.
size_t invalidUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return i;
        for (size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return i;
        i += n;
    }
    return std::string::npos;
}

// Whether a spreadsheet would read the text as a formula, a number or a date.
bool looksComputed(const std::string& s) {
    if (s.empty()) return false;
    if (std::strchr("=+-@", s[0])) return true;
    bool digit = false;
    for (const char c : s) {
        if (isDigit(c)) digit = true;
        else if (!std::strchr("., /:-%", c)) return false;
    }
    return digit;
}

struct Placeholders {
    std::set<std::string> named;               // "amount:s"
    std::vector<char> positional;              // conversions in order
    bool stray = false;                        // a % that is neither %% nor a placeholder
};

Placeholders placeholdersOf(const std::string& s) {
    Placeholders p;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') continue;
        if (i + 1 < s.size() && s[i + 1] == '%') {
            ++i;
            continue;
        }
        size_t k = i + 1;
        std::string name;
        bool named = false;
        if (k < s.size() && s[k] == '(') {
            const size_t end = s.find(')', k);
            if (end == std::string::npos) {
                p.stray = true;
                continue;
            }
            name = s.substr(k + 1, end - k - 1);
            named = true;
            k = end + 1;
        }
        // Flags, width and precision. The space flag is not taken: "50% damage" is a plain per cent sign.
        while (k < s.size() && std::strchr("#0-+", s[k])) ++k;
        while (k < s.size() && (isDigit(s[k]) || s[k] == '.' || s[k] == '*')) ++k;
        if (k >= s.size() || !std::strchr("diouxXeEfFgGcrs", s[k])) {
            p.stray = true;
            continue;
        }
        if (named) p.named.insert(name + ":" + s[k]);
        else p.positional.push_back(s[k]);
        i = k;
    }
    return p;
}

}  // namespace

std::string write(const std::vector<Row>& rows, char separator) {
    std::string out = kBom;
    for (const Row& row : rows) {
        for (size_t k = 0; k < row.size(); ++k) {
            if (k) out += separator;
            const std::string& field = row[k];
            const bool quote = field.find_first_of("\"\r\n,;\t") != std::string::npos ||
                               (!field.empty() && (field.front() == ' ' || field.back() == ' '));
            if (!quote) {
                out += field;
                continue;
            }
            out += '"';
            for (const char c : field) {
                if (c == '"') out += '"';
                out += c;
            }
            out += '"';
        }
        out += "\r\n";
    }
    return out;
}

std::vector<Row> read(const std::string& bytes, std::vector<size_t>* lines) {
    if (bytes.compare(0, 2, "\xFF\xFE") == 0 || bytes.compare(0, 2, "\xFE\xFF") == 0)
        throw std::runtime_error("the file is UTF-16 text - save it as \"CSV UTF-8\"");
    const size_t bad = invalidUtf8(bytes);
    if (bad != std::string::npos)
        throw std::runtime_error("line " + std::to_string(1 + std::count(bytes.begin(), bytes.begin() + std::ptrdiff_t(bad), '\n')) +
                                 " is not UTF-8 text - in Excel, save as \"CSV UTF-8\", not plain \"CSV\"");
    const size_t begin = bytes.compare(0, 3, kBom) == 0 ? 3 : 0;

    // The separator is the one the header line holds most of.
    char separator = ',';
    {
        const std::string header = bytes.substr(begin, bytes.find_first_of("\r\n", begin) - begin);
        std::ptrdiff_t most = 0;
        for (const char c : {',', ';', '\t'}) {
            const std::ptrdiff_t n = std::count(header.begin(), header.end(), c);
            if (n > most) {
                most = n;
                separator = c;
            }
        }
    }

    std::vector<Row> rows;
    Row row;
    std::string field;
    size_t line = 1, rowLine = 1, quoteLine = 0;
    bool quoted = false, started = false;       // started: the row has a character or a separator
    const auto endRow = [&] {
        if (started) {
            row.push_back(field);
            rows.push_back(row);
            if (lines) lines->push_back(rowLine);
        }
        row.clear();
        field.clear();
        started = false;
    };
    for (size_t i = begin; i < bytes.size(); ++i) {
        const char c = bytes[i];
        if (c == '\n') ++line;
        if (quoted) {
            if (c != '"') field += c;
            else if (i + 1 < bytes.size() && bytes[i + 1] == '"') {
                field += '"';
                ++i;
            } else quoted = false;
            continue;
        }
        if (c == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') continue;
        if (c == '\n' || c == '\r') {
            endRow();
            continue;
        }
        if (!started) rowLine = line;
        started = true;
        if (c == separator) {
            row.push_back(field);
            field.clear();
        } else if (c == '"' && field.empty()) {
            quoted = true;
            quoteLine = line;
        } else field += c;
    }
    if (quoted) throw std::runtime_error("the quotation mark opened on line " + std::to_string(quoteLine) + " is never closed");
    endRow();
    return rows;
}

std::string guard(const std::string& text) {
    const size_t first = text.find_first_not_of('\'');
    return first != std::string::npos && looksComputed(text.substr(first)) ? "'" + text : text;
}

std::string unguard(const std::string& text) {
    const size_t first = text.find_first_not_of('\'');
    return first != std::string::npos && first > 0 && looksComputed(text.substr(first)) ? text.substr(1) : text;
}

std::string placeholderProblem(const std::string& reference, const std::string& text) {
    const Placeholders want = placeholdersOf(reference), have = placeholdersOf(text);
    for (const std::string& name : have.named)
        if (!want.named.count(name)) {
            const size_t colon = name.rfind(':');
            return "has the placeholder %(" + name.substr(0, colon) + ")" + name.substr(colon + 1) + ", which the English text does not";
        }
    if (have.positional != want.positional) {
        const auto list = [](const std::vector<char>& v) {
            std::string s;
            for (const char c : v) s += (s.empty() ? "%" : " %") + std::string(1, c);
            return s.empty() ? std::string("none") : s;
        };
        return "has the placeholders " + list(have.positional) + ", the English text " + list(want.positional) + " (keep them all, in that order)";
    }
    if (have.stray && !want.stray && !(want.named.empty() && want.positional.empty()))
        return "has a lone % - write %% for a per cent sign in a text with placeholders";
    return {};
}

}  // namespace textcsv
