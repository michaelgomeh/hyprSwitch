// hyprSwitch - a keyboard window switcher modal for Hyprland.
// Press the bound key, see a grid of every open window, type the start of an app name to narrow it down.
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <lua.hpp> // C linkage for the Lua API
#include <xkbcommon/xkbcommon.h>

#include <cmath>
#include <format>
#include <map>

#include <cairo/cairo.h>
#include <librsvg/rsvg.h>

#include "icons.hpp"
#include "matching.hpp"

using namespace Render::GL;

inline HANDLE PHANDLE = nullptr;

namespace {

    // ---- look & feel: Shizuku palette (matches dotfiles/vicinae/shizuku.toml), edit and rebuild --------
    constexpr const char* FONT           = "JetBrains Mono";
    constexpr float       CARD_W         = 280.F; // logical px
    constexpr float       CARD_H         = 84.F;
    constexpr float       ICON_SIZE      = 36.F;
    constexpr float       ICON_GAP       = 12.F;
    constexpr size_t      MAX_NAME_CHARS = 16;
    constexpr float       GAP            = 4.F;
    constexpr float       PANEL_PAD      = 8.F;
    constexpr float       SEARCH_H       = 48.F;
    constexpr int         PANEL_ROUNDING = 10;
    constexpr int         CARD_ROUNDING  = 6;
    constexpr int         MAX_COLS       = 3;
    constexpr float       NAME_PT        = 15.F;
    constexpr float       NAME_BIG_PT    = 26.F; // the first letter: the key to press
    constexpr float       TITLE_PT       = 10.5F;
    constexpr float       PLACE_PT       = 9.F;
    constexpr float       SEARCH_PT      = 14.F;

    inline CHyprColor     rgb(int hex, float a = 1.F) {
        return CHyprColor(((hex >> 16) & 0xff) / 255.F, ((hex >> 8) & 0xff) / 255.F, (hex & 0xff) / 255.F, a);
    }
    const CHyprColor     COL_PANEL       = rgb(0x181616, 0.94F); // background
    const CHyprColor     COL_BORDER      = rgb(0x625e5a, 0.55F); // border
    const CHyprColor     COL_SELECT      = rgb(0x282727);        // list.item.selection / secondary_background
    const CHyprColor     COL_TEXT        = rgb(0xc5c9c5);        // foreground
    const CHyprColor     COL_ACCENT      = rgb(0xe46876);        // accent
    const CHyprColor     COL_SUBTLE      = rgb(0xa6a69c);        // text.muted
    const CHyprColor     COL_PLACEHOLDER = rgb(0x625e5a);        // text.placeholder
    // ---------------------------------------------------------------------------------------------

    struct SEntry {
        PHLWINDOWREF           window;
        std::string            address; // "0x..." as understood by `focuswindow address:`
        std::string            title;
        std::string            place; // "workspace 3" / "hidden (special:foo)"
        std::string            iconPath;
        HyprSwitch::SCandidate cand;
    };

    struct SState {
        bool                              active = false;
        std::string                       typed;
        size_t                            sel  = 0; // index among the visible cards: the one Enter opens
        size_t                            cols = 1; // grid columns as last drawn, for arrow-key movement
        std::vector<SEntry>               entries;
        std::vector<HyprSwitch::SMatch>   matches;
        PHLMONITORREF                     monitor;
        std::map<std::string, SP<Render::ITexture>> texCache;
        std::unique_ptr<HyprSwitch::CIconResolver>  icons;
    };

    UP<SState> g_state;

    std::string placeOf(const PHLWINDOW& w) {
        if (!w->m_workspace)
            return "no workspace";
        if (w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL)
            return std::format("hidden ({})", w->m_workspace->addressableName());
        return std::format("workspace {}", w->m_workspace->addressableName());
    }

    void rebuildEntries() {
        g_state->entries.clear();
        const auto& windows = Desktop::windowState()->windows();
        // windows() is bottom-to-top; show the most recently raised first
        for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
            const auto& w = *it;
            if (!w || !w->mapped())
                continue;
            SEntry e;
            e.window  = w;
            e.address = std::format("0x{:x}", (uintptr_t)w.get());
            e.title   = w->metadata().title();
            e.place   = placeOf(w);
            e.cand    = HyprSwitch::makeCandidate(w->metadata().appID(), e.title);
            if (!g_state->icons)
                g_state->icons = std::make_unique<HyprSwitch::CIconResolver>(HyprSwitch::defaultAppDirs(), HyprSwitch::defaultThemeRoots(), std::vector<HyprSwitch::fs::path>{"/usr/share/pixmaps"});
            e.iconPath = g_state->icons->iconFor(w->metadata().appID());
            if (e.iconPath.empty())
                e.iconPath = g_state->icons->iconFor(w->metadata().initialAppID());
            g_state->entries.emplace_back(std::move(e));
        }
    }

    void refilter() {
        std::vector<HyprSwitch::SCandidate> cands;
        cands.reserve(g_state->entries.size());
        for (auto& e : g_state->entries)
            cands.push_back(e.cand);
        g_state->matches = HyprSwitch::filter(cands, g_state->typed);
    }

    void damage() {
        if (auto mon = g_state->monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void close() {
        if (!g_state->active)
            return;
        damage();
        g_state->active = false;
        g_state->typed.clear();
        g_state->entries.clear();
        g_state->matches.clear();
        g_state->texCache.clear();
    }

    void open() {
        const auto mon = Desktop::focusState()->monitor();
        if (!mon)
            return;
        g_state->monitor = mon;
        g_state->typed.clear();
        g_state->sel = 0;
        g_state->texCache.clear();
        rebuildEntries();
        if (g_state->entries.empty())
            return;
        refilter();
        g_state->active = true;
        damage();
    }

    void select(const SEntry& e) {
        const std::string address = e.address; // close() clears the entries
        close();
        // Lua configs (the 0.57 default) evaluate `dispatch` as Lua; hyprlang configs take the classic form.
        const auto lua = HyprlandAPI::invokeHyprctlCommand("dispatch", std::format("hl.dsp.focus({{ window = 'address:{}' }})", address));
        if (!lua.starts_with("ok"))
            HyprlandAPI::invokeHyprctlCommand("dispatch", "focuswindow address:" + address);
    }

    // Indexes of the entries that currently match, in display order.
    std::vector<size_t> visible() {
        std::vector<size_t> out;
        for (size_t i = 0; i < g_state->matches.size(); ++i)
            if (g_state->matches[i].matched)
                out.push_back(i);
        return out;
    }

    void typeChar(char c) {
        const auto before = g_state->typed;
        g_state->typed += c;
        refilter();
        if (HyprSwitch::countMatched(g_state->matches) == 0) { // dead end: ignore the key...
            g_state->typed = before;
            refilter();
            // ...unless it is a digit and there is a card with that number (see the badges on duplicate names)
            if (c >= '1' && c <= '9') {
                const auto vis = visible();
                if ((size_t)(c - '1') < vis.size())
                    select(g_state->entries[vis[c - '1']]);
            }
            return;
        }
        g_state->sel = 0;
        const auto vis = visible();
        if (vis.size() == 1) { // only one left: that's the one
            select(g_state->entries[vis.front()]);
            return;
        }
        damage();
    }

    // ---- rendering -------------------------------------------------------------------------------

    SP<Render::ITexture> text(const std::string& s, const CHyprColor& col, int pt, int maxWidth = 0) {
        if (s.empty())
            return nullptr;
        const auto key = std::format("{}|{:x}|{}|{}", s, (uint64_t)col.getAsHex(), pt, maxWidth);
        if (auto it = g_state->texCache.find(key); it != g_state->texCache.end())
            return it->second;
        auto tex                = g_pHyprRenderer->renderText(s, col, pt, false, FONT, maxWidth);
        g_state->texCache[key] = tex;
        return tex;
    }

    // Renders an icon file (svg or png) into a square texture of `px` pixels. nullptr if it cannot be read.
    SP<Render::ITexture> iconTexture(const std::string& path, int px) {
        if (path.empty() || px < 8)
            return nullptr;
        const auto key = std::format("icon|{}|{}", path, px);
        if (auto it = g_state->texCache.find(key); it != g_state->texCache.end())
            return it->second;

        SP<Render::ITexture> tex;
        auto*                surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
        auto*                cr   = cairo_create(surf);
        bool                 ok   = false;

        if (path.ends_with(".svg")) {
            GError*     err = nullptr;
            RsvgHandle* h   = rsvg_handle_new_from_file(path.c_str(), &err);
            if (h) {
                const RsvgRectangle vp{0, 0, (double)px, (double)px};
                ok = rsvg_handle_render_document(h, cr, &vp, &err);
                g_object_unref(h);
            }
            if (err)
                g_error_free(err);
        } else {
            auto* img = cairo_image_surface_create_from_png(path.c_str());
            if (cairo_surface_status(img) == CAIRO_STATUS_SUCCESS) {
                const double w = cairo_image_surface_get_width(img), h = cairo_image_surface_get_height(img);
                const double sc = std::min(px / w, px / h);
                cairo_translate(cr, (px - w * sc) / 2, (px - h * sc) / 2);
                cairo_scale(cr, sc, sc);
                cairo_set_source_surface(cr, img, 0, 0);
                cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
                cairo_paint(cr);
                ok = true;
            }
            cairo_surface_destroy(img);
        }

        cairo_surface_flush(surf);
        if (ok)
            tex = g_pHyprRenderer->createTexture(surf);
        cairo_destroy(cr);
        cairo_surface_destroy(surf);
        g_state->texCache[key] = tex; // cache failures too
        return tex;
    }

    class COverlayElement : public IPassElement {
      public:
        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (!g_state->active)
                return {};
            const auto mon = ctx.m_data.pMonitor.lock();
            if (!mon || mon != g_state->monitor.lock())
                return {};

            const float  S    = mon->m_scale;
            // m_size is already in logical pixels; only the final boxes are multiplied by the scale
            const float  monW = mon->m_size.x;
            const float  monH = mon->m_size.y;

            const auto   vis = visible();
            const size_t n   = vis.size();
            if (n == 0)
                return {};

            // Popup geometry (logical px). Width is fixed by how many windows exist, so the panel does not
            // jump sideways while you narrow the list; height follows the visible rows.
            const size_t total   = g_state->entries.size();
            const size_t maxCols = std::max<size_t>(1, (size_t)((monW * 0.7F - 2 * PANEL_PAD + GAP) / (CARD_W + GAP)));
            const size_t cols    = std::min<size_t>(total, std::min<size_t>(maxCols, MAX_COLS));
            const size_t rows    = (n + cols - 1) / cols;
            g_state->cols        = cols;
            g_state->sel         = std::min(g_state->sel, n - 1);
            // duplicate names (two kitty windows...) get number badges: press 1-9 to open that card
            bool dupes = false;
            for (size_t i = 0; i < n && !dupes; ++i)
                for (size_t j = i + 1; j < n; ++j)
                    dupes |= g_state->entries[vis[i]].cand.name == g_state->entries[vis[j]].cand.name;

            const float  baseW = cols * CARD_W + (cols - 1) * GAP + 2 * PANEL_PAD;
            const float  baseH = SEARCH_H + rows * CARD_H + (rows - 1) * GAP + 2 * PANEL_PAD;
            // the top edge stays where the full list would be centred, so the panel does not jump while filtering
            const size_t fullRows = (total + cols - 1) / cols;
            const float  fullH    = SEARCH_H + fullRows * CARD_H + (fullRows - 1) * GAP + 2 * PANEL_PAD;
            const float  k     = std::clamp(std::min(monW * 0.94F / baseW, monH * 0.86F / baseH), 0.45F, 1.F);

            const float  cw = CARD_W * k, ch = CARD_H * k, gap = GAP * k, pad = PANEL_PAD * k, sh = SEARCH_H * k;
            const float  PW = baseW * k, PH = baseH * k;
            const float  px0 = (monW - PW) / 2.F;
            const float  py0 = std::max(0.F, (monH - fullH * k) / 2.F);

            auto         box = [&](float x, float y, float w, float h) { return CBox{x * S, y * S, w * S, h * S}.round(); };
            auto         put = [&](SP<Render::ITexture> tex, float x, float y, float a = 1.F) {
                if (tex)
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{x * S, y * S, (double)tex->m_size.x, (double)tex->m_size.y}.round(), {.a = a});
            };

            // panel with a hairline border (a slightly larger rect behind it)
            const int panelRound = (int)std::round(PANEL_ROUNDING * k * S);
            g_pHyprOpenGL->renderRect(ctx, box(px0 - 1, py0 - 1, PW + 2, PH + 2), COL_BORDER, {.round = panelRound + 1});
            g_pHyprOpenGL->renderRect(ctx, box(px0, py0, PW, PH), COL_PANEL, {.round = panelRound});

            // search row
            {
                const bool hint = g_state->typed.empty();
                const auto pt   = (int)std::round(SEARCH_PT * k * S);
                const auto tex  = hint ? text("Switch to window…", COL_PLACEHOLDER, pt) : text(g_state->typed, COL_TEXT, pt);
                const float ty  = py0 + (sh - (tex ? tex->m_size.y / S : 0.F)) / 2.F;
                put(tex, (px0 + pad + 4.F * k) * 1.F, ty);
                // divider under the search row
                g_pHyprOpenGL->renderRect(ctx, box(px0, py0 + sh, PW, 1.F), COL_BORDER, {});
            }

            for (size_t slot = 0; slot < n; ++slot) {
                const auto&  e = g_state->entries[vis[slot]];
                const auto&  m = g_state->matches[vis[slot]];
                const size_t c = slot % cols, r = slot / cols;
                // centre a short last row
                const size_t inRow     = std::min(cols, n - r * cols);
                const float  rowOffset = (cols - inRow) * (cw + gap) / 2.F;
                const float  cx = px0 + pad + rowOffset + c * (cw + gap), cy = py0 + sh + pad + r * (ch + gap);

                if (slot == g_state->sel) // the card Enter opens, like vicinae's selected row
                    g_pHyprOpenGL->renderRect(ctx, box(cx, cy, cw, ch), COL_SELECT, {.round = (int)std::round(CARD_ROUNDING * k * S)});

                const float ip = 12.F * k;

                // icon (or an empty rounded square, so the grid stays aligned for apps without one)
                const float iconPx = ICON_SIZE * k;
                const float iconX = cx + ip, iconY = cy + (ch - iconPx) / 2.F;
                if (const auto tex = iconTexture(e.iconPath, (int)std::round(iconPx * S)))
                    put(tex, iconX, iconY);
                else
                    g_pHyprOpenGL->renderRect(ctx, box(iconX, iconY, iconPx, iconPx), COL_BORDER, {.round = (int)std::round(CARD_ROUNDING * k * S)});

                const float tx   = iconX + iconPx + ICON_GAP * k;
                const int   maxW = (int)std::round((cx + cw - ip - tx) * S);

                // name: the first letter big and in the accent colour (that's the key to press), typed part in accent
                std::string name = e.cand.name;
                size_t      hitS = m.hitStart, hitL = g_state->typed.empty() ? 0 : m.hitLength;
                if (name.size() > MAX_NAME_CHARS) {
                    name = name.substr(0, MAX_NAME_CHARS - 1) + "…";
                    if (hitS + hitL > MAX_NAME_CHARS - 1)
                        hitL = 0;
                }
                struct SSeg {
                    std::string text;
                    bool        big;
                    bool        accent;
                };
                std::vector<SSeg> segs;
                for (size_t i = 0; i < name.size(); ++i) {
                    const bool big = i == 0, accent = big || (i >= hitS && i < hitS + hitL);
                    if (!segs.empty() && !big && !segs.back().big && segs.back().accent == accent)
                        segs.back().text += name[i];
                    else
                        segs.push_back({std::string(1, name[i]), big, accent});
                }

                const auto  smallPt  = (int)std::round(NAME_PT * k * S);
                const auto  bigPt    = (int)std::round(NAME_BIG_PT * k * S);
                const float BASELINE = 0.77F; // fraction of a text texture's height above its baseline (JetBrains Mono)
                const auto  bigTex   = text("W", COL_TEXT, bigPt);
                const float baselineY = (cy + 6.F * k) * S + (bigTex ? bigTex->m_size.y * BASELINE : 0.F);
                float       nx        = tx * S;
                for (auto& seg : segs) {
                    const auto tex = text(seg.text, seg.accent ? COL_ACCENT : COL_TEXT, seg.big ? bigPt : smallPt);
                    if (!tex)
                        continue;
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{nx, baselineY - tex->m_size.y * BASELINE, (double)tex->m_size.x, (double)tex->m_size.y}.round(), {.a = 1.F});
                    nx += tex->m_size.x;
                }

                const float nameBottom = (baselineY / S) + 0.23F * (bigTex ? bigTex->m_size.y / S : 0.F);
                put(text(e.title, COL_SUBTLE, (int)std::round(TITLE_PT * k * S), maxW), tx, nameBottom + 1.F * k);
                put(text(e.place, COL_PLACEHOLDER, (int)std::round(PLACE_PT * k * S), maxW), tx, cy + ch - 20.F * k);
                if (dupes && slot < 9) { // number badge, top right
                    if (const auto tex = text(std::to_string(slot + 1), COL_ACCENT, (int)std::round(NAME_PT * k * S)))
                        put(tex, cx + cw - ip - tex->m_size.x / S, cy + 8.F * k);
                }
            }
            return {};
        }

        bool needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        const char* passName() override {
            return "COverlayElement";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }
        std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            const auto mon = ctx.m_data.pMonitor.lock();
            return mon ? std::optional<CBox>{CBox{0, 0, mon->m_size.x, mon->m_size.y}} : std::nullopt; // logical, monitor-local
        }
    };

    // ---- input -----------------------------------------------------------------------------------

    // Tab / Shift+Tab / arrows move the selection (the card Enter opens). Wraps around.
    void moveSelection(xkb_keysym_t sym) {
        const size_t n = visible().size();
        if (n == 0)
            return;
        const long cols = (long)std::max<size_t>(1, g_state->cols);
        long       d    = 0;
        switch (sym) {
            case XKB_KEY_Tab:
            case XKB_KEY_Right:
            case XKB_KEY_KP_Right: d = 1; break;
            case XKB_KEY_ISO_Left_Tab:
            case XKB_KEY_Left:
            case XKB_KEY_KP_Left: d = -1; break;
            case XKB_KEY_Down:
            case XKB_KEY_KP_Down: d = cols; break;
            case XKB_KEY_Up:
            case XKB_KEY_KP_Up: d = -cols; break;
            default: return;
        }
        long next = (long)std::min(g_state->sel, n - 1) + d;
        if (std::abs(d) > 1 && (next < 0 || next >= (long)n)) // vertical: stay put at the edge instead of wrapping oddly
            next = (long)std::min(g_state->sel, n - 1);
        g_state->sel = (size_t)(((next % (long)n) + (long)n) % (long)n);
        damage();
    }

    bool onKey(const IKeyboard::SKeyEvent& ev) {
        if (!g_state->active)
            return false;
        if (ev.state != WL_KEYBOARD_KEY_STATE_PRESSED)
            return false; // let releases through so Hyprland's own key tracking stays sane
        if (g_pInputManager->m_keyboards.empty())
            return false;

        const auto sym = xkb_state_key_get_one_sym(g_pInputManager->m_keyboards.front()->m_xkbState, ev.keycode + 8);

        // modifiers on their own must keep working
        if (sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R)
            return false;
        if (sym == XKB_KEY_ISO_Level3_Shift || sym == XKB_KEY_Mode_switch)
            return false;

        if (sym == XKB_KEY_Escape) {
            close();
        } else if (sym == XKB_KEY_BackSpace) {
            if (!g_state->typed.empty()) {
                g_state->typed.pop_back();
                g_state->sel = 0;
                refilter();
                damage();
            }
        } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (const auto vis = visible(); !vis.empty())
                select(g_state->entries[vis[std::min(g_state->sel, vis.size() - 1)]]);
        } else if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Up || sym == XKB_KEY_Down || sym == XKB_KEY_KP_Left ||
                   sym == XKB_KEY_KP_Right || sym == XKB_KEY_KP_Up || sym == XKB_KEY_KP_Down) {
            moveSelection(sym);
        } else {
            char buf[8] = {};
            if (xkb_keysym_to_utf8(sym, buf, sizeof(buf)) == 2 /* one byte + NUL */ && std::isalnum((unsigned char)buf[0]))
                typeChar((char)std::tolower((unsigned char)buf[0]));
        }
        return true; // modal: nothing reaches the windows underneath
    }

    // hl.plugin.hyprswitch.move("next"|"prev"|"left"|"right"|"up"|"down") and .confirm(): same as the keys. For scripting and tests.
    int moveLua(lua_State* L) {
        const char* s = lua_tostring(L, 1);
        if (!s || !g_state->active)
            return 0;
        const std::string d = s;
        moveSelection(d == "next" ? XKB_KEY_Tab : d == "prev" ? XKB_KEY_ISO_Left_Tab : d == "left" ? XKB_KEY_Left : d == "right" ? XKB_KEY_Right : d == "up" ? XKB_KEY_Up : XKB_KEY_Down);
        return 0;
    }

    int confirmLua(lua_State*) {
        if (const auto vis = visible(); g_state->active && !vis.empty())
            select(g_state->entries[vis[std::min(g_state->sel, vis.size() - 1)]]);
        return 0;
    }

    SDispatchResult toggleDispatch(std::string) {
        if (g_state->active)
            close();
        else
            open();
        return {};
    }

    int toggleLua(lua_State*) {
        toggleDispatch("");
        return 0;
    }

    // hl.plugin.hyprswitch.type("wh"): feed characters as if typed. For scripting and tests.
    int typeLua(lua_State* L) {
        if (!g_state->active)
            return 0;
        const char* s = lua_tostring(L, 1);
        if (!s)
            return 0;
        for (; *s && g_state->active; ++s)
            if (std::isalnum((unsigned char)*s))
                typeChar((char)std::tolower((unsigned char)*s));
        return 0;
    }
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    if (std::string(__hyprland_api_get_hash()) != std::string(__hyprland_api_get_client_hash())) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprSwitch] version mismatch between headers and running Hyprland", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hyprSwitch] version mismatch");
    }

    g_state = makeUnique<SState>();

    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprswitch", toggleDispatch);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "toggle", toggleLua);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "type", typeLua);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "move", moveLua);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "confirm", confirmLua);

    static auto keyListener = Event::bus()->m_events.input.keyboard.key.listen([](IKeyboard::SKeyEvent ev, Event::SCallbackInfo& info) { info.cancelled = onKey(ev); });

    static auto clickListener = Event::bus()->m_events.input.mouse.button.listen([](IPointer::SButtonEvent ev, Event::SCallbackInfo& info) {
        if (!g_state->active)
            return;
        info.cancelled = true; // modal: a click dismisses it
        if (ev.state == WL_POINTER_BUTTON_STATE_PRESSED)
            close();
    });

    static auto renderListener = Event::bus()->m_events.render.stage.listen([](Event::SRenderStageEvent ev) {
        if (ev.stage != RENDER_LAST_MOMENT || !ev.context || !g_state->active)
            return;
        Render::IHyprRenderer::addPassElement(ev.context->get(), makeUnique<COverlayElement>());
    });

    return {"hyprSwitch", "Keyboard window switcher modal", "hyprSwitch", "0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (g_state)
        close();
}
