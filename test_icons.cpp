#include "icons.hpp"
#include <cassert>
#include <cstdio>
using namespace HyprSwitch;

static void touch(const fs::path& p, const std::string& content = "x") {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << content;
}

int main() {
    const fs::path t = fs::temp_directory_path() / "hyprswitch_icon_test";
    fs::remove_all(t);
    // firefox: id matches class, icon in hicolor 48x48 png
    touch(t / "apps/org.mozilla.firefox.desktop", "[Desktop Entry]\nName=Firefox\nExec=/usr/bin/firefox %u\nIcon=firefox\n[Desktop Action x]\nIcon=nope\n");
    touch(t / "hicolor/48x48/apps/firefox.png");
    // chrome pwa: file id equals the opaque class, icon only as png
    touch(t / "apps/chrome-abcdefghijklmnopabcdefghijklmnop-Default.desktop", "[Desktop Entry]\nExec=google-chrome --app-id=abc\nIcon=chrome-abcdefghijklmnopabcdefghijklmnop-Default\n");
    touch(t / "hicolor/128x128/apps/chrome-abcdefghijklmnopabcdefghijklmnop-Default.png");
    // kitty: WM class differs from file id; scalable beats png
    touch(t / "apps/kitty.desktop", "[Desktop Entry]\nExec=env FOO=1 kitty\nStartupWMClass=kitty-wm\nIcon=kitty\n");
    touch(t / "hicolor/scalable/apps/kitty.svg");
    touch(t / "hicolor/256x256/apps/kitty.png");
    // absolute icon path
    touch(t / "apps/abs.desktop", "[Desktop Entry]\nExec=abs\nIcon=" + (t / "pix/abs.png").string() + "\n");
    touch(t / "pix/abs.png");
    // theme without a desktop entry: class is the icon name; breeze layout; pixmaps fallback
    touch(t / "breeze/apps/48/spotify.svg");
    touch(t / "pixmaps/legacy.png");

    CIconResolver r({t / "apps"}, {t / "hicolor", t / "breeze"}, {t / "pixmaps"});
    assert(r.iconFor("firefox") == (t / "hicolor/48x48/apps/firefox.png").string());
    assert(r.iconFor("Firefox") == (t / "hicolor/48x48/apps/firefox.png").string()); // case-insensitive
    assert(r.iconFor("chrome-abcdefghijklmnopabcdefghijklmnop-Default") == (t / "hicolor/128x128/apps/chrome-abcdefghijklmnopabcdefghijklmnop-Default.png").string());
    assert(r.iconFor("kitty-wm") == (t / "hicolor/scalable/apps/kitty.svg").string()); // via StartupWMClass
    assert(r.iconFor("kitty") == (t / "hicolor/scalable/apps/kitty.svg").string());    // via file id
    assert(r.iconFor("abs") == (t / "pix/abs.png").string());
    assert(r.iconFor("spotify") == (t / "breeze/apps/48/spotify.svg").string());
    assert(r.iconFor("legacy") == (t / "pixmaps/legacy.png").string());
    assert(r.iconFor("nothing-here").empty());
    assert(r.iconFor("").empty());
    assert(firstExecWord("env A=1 \"/opt/x/bin/app\" --flag") == "app");
    fs::remove_all(t);
    puts("ok");
}
