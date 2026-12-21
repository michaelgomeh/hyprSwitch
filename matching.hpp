#pragma once
// Pure string logic for hyprSwitch: no Hyprland dependencies, so it can be unit-tested on its own.
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace HyprSwitch {

    inline std::string lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }

    // Split on anything that is not a letter or digit, lowercase, drop empties.
    inline std::vector<std::string> tokenize(const std::string& s) {
        std::vector<std::string> out;
        std::string              cur;
        for (unsigned char c : s) {
            if (std::isalnum(c))
                cur += std::tolower(c);
            else if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        }
        if (!cur.empty())
            out.push_back(cur);
        return out;
    }

    // Tokens that say nothing about which app a window belongs to.
    inline bool isNoiseToken(const std::string& t) {
        static const char* NOISE[] = {"com", "org", "net", "io", "www", "app", "default", "desktop"};
        for (auto* n : NOISE)
            if (t == n)
                return true;
        return false;
    }

    inline bool allNoise(const std::string& segment) {
        const auto toks = tokenize(segment);
        return std::all_of(toks.begin(), toks.end(), [](const std::string& t) { return isNoiseToken(t); });
    }

    // Chrome/Chromium installed web apps without a URL in the class look like
    // "chrome-hnpfjngllnobngcgfapefoaidbinmjnm-Default": useless as a name, so the title is used instead.
    inline bool isOpaqueChromeAppID(const std::string& appID) {
        const std::string l = lower(appID);
        if (l.rfind("chrome-", 0) != 0 && l.rfind("chromium-", 0) != 0 && l.rfind("brave-", 0) != 0 && l.rfind("msedge-", 0) != 0)
            return false;
        size_t run = 0; // 32 consecutive a-p characters is a Chrome extension/app id
        for (unsigned char c : l) {
            run = (c >= 'a' && c <= 'p') ? run + 1 : 0;
            if (run >= 32)
                return true;
        }
        return false;
    }

    // Human name for a window class:
    //   "org.mozilla.firefox"               -> "firefox"
    //   "chrome-web.whatsapp.com__-Default" -> "whatsapp"   (Chrome PWA)
    //   "google-chrome"                     -> "google-chrome"
    // Falls back to `fallback` (the title) when the class is empty.
    inline std::string displayName(const std::string& appID, const std::string& fallback) {
        const bool        useTitle = appID.empty() || isOpaqueChromeAppID(appID);
        const std::string raw      = useTitle ? fallback : appID;
        std::string       best;
        size_t            start = 0;
        while (start <= raw.size()) {
            const auto        dot     = raw.find('.', start);
            const std::string segment = raw.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (!segment.empty() && !allNoise(segment))
                best = segment;
            if (dot == std::string::npos)
                break;
            start = dot + 1;
        }
        if (useTitle)
            best = raw; // titles keep their dots/spaces; only classes get unpacked
        best = lower(best);
        // "google-chrome" reads better (and types better) as "chrome"
        if (!useTitle && best.size() > 7 && best.rfind("google-", 0) == 0)
            best = best.substr(7);
        return best.empty() ? "window" : best;
    }

    struct SMatch {
        bool   matched   = false;
        bool   viaTitle  = false; // matched on the title because no class matched anywhere
        size_t hitStart  = 0;     // highlighted span inside the display name (class matches only)
        size_t hitLength = 0;
    };

    struct SCandidate {
        std::string              name;        // display name, lowercase
        std::vector<std::string> classTokens; // lowercase, noise removed
        std::vector<std::string> titleTokens; // lowercase
    };

    inline SCandidate makeCandidate(const std::string& appID, const std::string& title) {
        SCandidate c;
        c.name = displayName(appID, title);
        // match on the name the user sees, so "wh" finds whatsapp but "c" does not drag in a chrome-hosted PWA
        for (auto& t : tokenize(c.name))
            if (!isNoiseToken(t))
                c.classTokens.push_back(t);
        if (c.classTokens.empty())
            c.classTokens = tokenize(c.name);
        c.titleTokens = tokenize(title);
        return c;
    }

    inline bool startsWith(const std::string& s, const std::string& prefix) {
        return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
    }

    inline SMatch matchClass(const SCandidate& c, const std::string& typed) {
        SMatch m;
        for (auto& t : c.classTokens) {
            if (!startsWith(t, typed))
                continue;
            m.matched   = true;
            m.hitLength = typed.size();
            // find where this token sits in the display name so we can highlight it
            size_t pos = 0;
            while ((pos = c.name.find(t, pos)) != std::string::npos) {
                const bool atBoundary = pos == 0 || !std::isalnum((unsigned char)c.name[pos - 1]);
                if (atBoundary) {
                    m.hitStart = pos;
                    return m;
                }
                ++pos;
            }
            m.hitLength = 0; // token not visible in the display name; match without highlight
            return m;
        }
        return m;
    }

    inline bool matchTitle(const SCandidate& c, const std::string& typed) {
        for (auto& t : c.titleTokens)
            if (startsWith(t, typed))
                return true;
        return false;
    }

    // Filters candidates by what was typed. Returns, per candidate, its match (matched=false when filtered out).
    // Class matches win; the title is only consulted when no window matches by class at all.
    inline std::vector<SMatch> filter(const std::vector<SCandidate>& cands, const std::string& typed) {
        std::vector<SMatch> out(cands.size());
        if (typed.empty()) {
            for (auto& m : out)
                m.matched = true;
            return out;
        }
        bool any = false;
        for (size_t i = 0; i < cands.size(); ++i) {
            out[i] = matchClass(cands[i], typed);
            any |= out[i].matched;
        }
        if (any)
            return out;
        for (size_t i = 0; i < cands.size(); ++i)
            if (matchTitle(cands[i], typed)) {
                out[i].matched  = true;
                out[i].viaTitle = true;
            }
        return out;
    }

    inline size_t countMatched(const std::vector<SMatch>& m) {
        return (size_t)std::count_if(m.begin(), m.end(), [](const SMatch& x) { return x.matched; });
    }
}
