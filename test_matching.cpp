#include "matching.hpp"
#include <cassert>
#include <cstdio>
using namespace HyprSwitch;

static std::vector<SCandidate> set() {
    return {makeCandidate("google-chrome", "Inbox - Gmail"), makeCandidate("chrome-web.whatsapp.com__-Default", "WhatsApp"), makeCandidate("org.mozilla.firefox", "Claude"),
            makeCandidate("kitty", "claude code"), makeCandidate("Code", "main.cpp"), makeCandidate("chromium", "New Tab")};
}
int main() {
    auto s = set();
    assert(displayName("org.mozilla.firefox", "") == "firefox");
    assert(displayName("", "My Title") == "my title");
    assert(displayName("chrome-web.whatsapp.com__-Default", "") == "whatsapp");
    assert(displayName("google-chrome", "") == "chrome");
    assert(displayName("chrome-hnpfjngllnobngcgfapefoaidbinmjnm-Default", "WhatsApp Web") == "whatsapp web");
    { auto w = filter({makeCandidate("chrome-hnpfjngllnobngcgfapefoaidbinmjnm-Default", "WhatsApp Web"), makeCandidate("google-chrome", "x")}, "wh");
      assert(w[0].matched && !w[1].matched); }
    assert(displayName("com.github.wez.wezterm", "") == "wezterm");
    assert(countMatched(filter(s, "")) == s.size());
    // "c": google-chrome, code, chromium; NOT the whatsapp PWA, firefox or kitty
    auto c = filter(s, "c");
    assert(c[0].matched && !c[1].matched && !c[2].matched && !c[3].matched && c[4].matched && c[5].matched);
    assert(c[0].hitLength == 1 && c[0].hitStart == 0); // "[c]hrome" (google- is dropped)
    // "wh": only the whatsapp PWA by class token
    auto w = filter(s, "wh");
    assert(countMatched(w) == 1 && w[1].matched);
    // "ch" narrows to chrome-ish windows; "chromi" to chromium only
    assert(countMatched(filter(s, "chromi")) == 1 && filter(s, "chromi")[5].matched);
    // title fallback only when no class matches: "inbox" -> google-chrome via title
    auto t = filter(s, "inbox");
    assert(countMatched(t) == 1 && t[0].viaTitle);
    // nothing
    assert(countMatched(filter(s, "zzz")) == 0);
    puts("ok");
}
