// DevEnv.cpp - see DevEnv.h.
#include "DevEnv.h"

#if OPENRASA_DEVTOOLS
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

std::filesystem::path executableFolder() {
#ifdef _WIN32
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::filesystem::path(path).parent_path();
#else
    char path[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n <= 0) return {};
    return std::filesystem::path(std::string(path, size_t(n))).parent_path();
#endif
}

// OpenRasa.dev beside the executable, else in the working directory: NAME=VALUE lines (a bare NAME is 1), '#' comments.
std::map<std::string, std::string> readDevFile() {
    std::map<std::string, std::string> values;
    std::error_code ec;
    std::filesystem::path file = executableFolder() / "OpenRasa.dev";
    if (!std::filesystem::exists(file, ec)) file = std::filesystem::current_path(ec) / "OpenRasa.dev";
    std::ifstream in(file);
    std::string line;
    auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    while (std::getline(in, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        const size_t eq = line.find('=');
        const std::string name = trim(eq == std::string::npos ? line : line.substr(0, eq));
        if (name.empty()) continue;
        values[name] = eq == std::string::npos ? std::string("1") : trim(line.substr(eq + 1));
    }
    return values;
}

}  // namespace

const char* devEnv(const char* name) {
    if (!name) return nullptr;
    if (const char* v = std::getenv(name)) return v;   // the environment first (set by a test script, or by the program itself)
    static const std::map<std::string, std::string> file = readDevFile();
    const auto it = file.find(name);
    return it == file.end() ? nullptr : it->second.c_str();
}
#endif
