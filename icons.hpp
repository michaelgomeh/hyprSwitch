#pragma once
// Finds the icon file for a window's app id by reading .desktop entries and the icon themes.
// No Hyprland dependencies, so it can be unit-tested against a fake tree.
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace HyprSwitch {

    namespace fs = std::filesystem;

    struct SDesktopEntry {
        std::string id;       // file name without ".desktop", lowercase
        std::string icon;     // Icon= value (name or absolute path)
        std::string wmClass;  // StartupWMClass=, lowercase
        std::string execBase; // basename of the first Exec= word, lowercase
    };

    inline std::string lowerAscii(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }

    inline std::string trim(const std::string& s) {
        const auto a = s.find_first_not_of(" \t\r");
        const auto b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    inline std::string firstExecWord(const std::string& exec) {
        std::istringstream in(exec);
        std::string        w;
        while (in >> w) {
            if (w == "env" || w.find('=') != std::string::npos) // skip `env` and VAR=value prefixes
                continue;
            if (!w.empty() && w.front() == '"')
                w.erase(0, 1);
            if (!w.empty() && w.back() == '"')
                w.pop_back();
            return fs::path(w).filename().string();
        }
        return "";
    }

    inline bool parseDesktopFile(const fs::path& path, SDesktopEntry& out) {
        std::ifstream f(path);
        if (!f)
            return false;
        out    = {};
        out.id = lowerAscii(path.stem().string());
        std::string line;
        bool        inMain = false;
        while (std::getline(f, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#')
                continue;
            if (line[0] == '[') {
                inMain = line == "[Desktop Entry]";
                continue;
            }
            if (!inMain)
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const auto key = line.substr(0, eq), val = trim(line.substr(eq + 1));
            if (key == "Icon")
                out.icon = val;
            else if (key == "StartupWMClass")
                out.wmClass = lowerAscii(val);
            else if (key == "Exec")
                out.execBase = lowerAscii(firstExecWord(val));
        }
        return !out.icon.empty();
    }

    class CIconResolver {
      public:
        CIconResolver(std::vector<fs::path> appDirs, std::vector<fs::path> themeRoots, std::vector<fs::path> pixmapDirs) : m_themeRoots(std::move(themeRoots)), m_pixmaps(std::move(pixmapDirs)) {
            for (auto& dir : appDirs) {
                std::error_code ec;
                if (!fs::is_directory(dir, ec))
                    continue;
                for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
                    if (it->path().extension() != ".desktop")
                        continue;
                    SDesktopEntry e;
                    if (parseDesktopFile(it->path(), e))
                        m_entries.push_back(std::move(e));
                }
            }
        }

        // Absolute path of the best icon for a window class, or "" when none is found.
        std::string iconFor(const std::string& appID) {
            const auto key = lowerAscii(appID);
            if (key.empty())
                return "";
            if (auto it = m_cache.find(key); it != m_cache.end())
                return it->second;
            std::string path;
            if (const auto* e = findEntry(key))
                path = resolveIcon(e->icon);
            if (path.empty())
                path = resolveIcon(key); // many apps simply name their icon after their class
            return m_cache[key] = path;
        }

      private:
        std::vector<SDesktopEntry>        m_entries;
        std::vector<fs::path>             m_themeRoots;
        std::vector<fs::path>             m_pixmaps;
        std::map<std::string, std::string> m_cache;

        // Most specific match first: exact file id, then WM class, then the executable name, then the last id segment.
        const SDesktopEntry* findEntry(const std::string& key) const {
            for (auto& e : m_entries)
                if (e.id == key)
                    return &e;
            for (auto& e : m_entries)
                if (!e.wmClass.empty() && e.wmClass == key)
                    return &e;
            for (auto& e : m_entries)
                if (!e.execBase.empty() && e.execBase == key)
                    return &e;
            for (auto& e : m_entries) {
                const auto dot = e.id.find_last_of('.');
                if (dot != std::string::npos && e.id.substr(dot + 1) == key)
                    return &e;
            }
            return nullptr;
        }

        static bool isFile(const fs::path& p) {
            std::error_code ec;
            return fs::is_regular_file(p, ec);
        }

        std::string resolveIcon(const std::string& name) const {
            if (name.empty())
                return "";
            if (name[0] == '/')
                return isFile(name) ? name : "";
            // size directories, best first: vector art, then 64/48 px, then larger, then small
            static const char* SIZES[] = {"scalable", "64x64", "48x48", "128x128", "256x256", "512x512", "96x96", "72x72", "32x32", "24x24", "22x22", "16x16"};
            static const char* BREEZE[] = {"64", "48", "32", "22"}; // breeze: <theme>/apps/<size>/
            for (auto& root : m_themeRoots) {
                for (auto* s : SIZES)
                    for (auto* ext : {".svg", ".png"})
                        if (auto p = root / s / "apps" / (name + ext); isFile(p))
                            return p.string();
                for (auto* s : BREEZE)
                    for (auto* ext : {".svg", ".png"})
                        if (auto p = root / "apps" / s / (name + ext); isFile(p))
                            return p.string();
            }
            for (auto& dir : m_pixmaps)
                for (auto* ext : {".svg", ".png"})
                    if (auto p = dir / (name + ext); isFile(p))
                        return p.string();
            return "";
        }
    };

    // XDG-conformant defaults for the current user.
    inline std::vector<fs::path> defaultAppDirs() {
        std::vector<fs::path> out;
        const char*           home = std::getenv("HOME");
        const char*           dh   = std::getenv("XDG_DATA_HOME");
        const char*           dd   = std::getenv("XDG_DATA_DIRS");
        out.push_back(dh && *dh ? fs::path(dh) / "applications" : fs::path(home ? home : "") / ".local/share/applications");
        std::stringstream ss(dd && *dd ? dd : "/usr/local/share:/usr/share");
        std::string       d;
        while (std::getline(ss, d, ':'))
            if (!d.empty())
                out.push_back(fs::path(d) / "applications");
        out.push_back("/var/lib/flatpak/exports/share/applications");
        out.push_back(fs::path(home ? home : "") / ".local/share/flatpak/exports/share/applications");
        return out;
    }

    inline std::vector<fs::path> defaultThemeRoots() {
        std::vector<fs::path> bases;
        const char*           home = std::getenv("HOME");
        const char*           dh   = std::getenv("XDG_DATA_HOME");
        bases.push_back(dh && *dh ? fs::path(dh) / "icons" : fs::path(home ? home : "") / ".local/share/icons");
        bases.push_back(fs::path(home ? home : "") / ".icons");
        bases.push_back("/usr/share/icons");
        std::vector<fs::path> roots;
        for (auto& base : bases) { // hicolor first everywhere, then every other installed theme
            roots.push_back(base / "hicolor");
            std::error_code ec;
            std::vector<fs::path> others;
            for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec))
                if (it->is_directory(ec) && it->path().filename() != "hicolor" && fs::exists(it->path() / "index.theme", ec))
                    others.push_back(it->path());
            std::sort(others.begin(), others.end());
            roots.insert(roots.end(), others.begin(), others.end());
        }
        return roots;
    }
}
