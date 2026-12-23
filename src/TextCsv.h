#pragma once

#include <cstddef>
#include <string>
#include <vector>

// CSV files of translations (Text workspace, "Export" / "Import"): UTF-8 with a byte order mark (Excel needs it to read non-Latin
// letters), fields quoted when they hold a separator, a quote or a line break. Reading takes comma, semicolon or tab separated files -
// Excel writes semicolons where the system's decimal separator is a comma (Russian, German, French ...).
namespace textcsv {

using Row = std::vector<std::string>;

std::string write(const std::vector<Row>& rows, char separator);
// Parses a file's bytes; `lines` gets the line each row starts on. Throws std::runtime_error with a message for the user (not UTF-8, a
// quote never closed, ...).
std::vector<Row> read(const std::string& bytes, std::vector<size_t>* lines = nullptr);

// Spreadsheets turn "+5", "=x", "@name" or "1/2" into formulas, errors and dates. Such texts are written with a leading apostrophe,
// which unguard() takes off again (a text that itself has apostrophes before such a value gets one more, so both ways are exact).
std::string guard(const std::string& text);
std::string unguard(const std::string& text);

// The client fills texts with Python's % operator ("%(amount)s", "%s", "%d", "%%"): a translation whose placeholders do not fit raises
// an exception in game. "" when `text` can stand in for `reference`, else what is wrong. Named placeholders may be left out or moved.
std::string placeholderProblem(const std::string& reference, const std::string& text);

}  // namespace textcsv
