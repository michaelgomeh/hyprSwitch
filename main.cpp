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
#include <linux/input-event-codes.h> // BTN_LEFT
#include <xkbcommon/xkbcommon.h>

#include <cmath>
#include <format>
#include <algorithm>
#include <map>
#include <set>

#include <cairo/cairo.h>
#include <librsvg/rsvg.h>

#include "icons.hpp"
#include "matching.hpp"

using namespace Render::GL;

inline HANDLE PHANDLE = nullptr;

// CInputManager::m_cursorImageOverridden is private, but it is what stops Hyprland from putting the cursor of the window
// underneath back on every pointer move. Explicit instantiation is allowed to name a private member, so this reaches it
// without `#define private public`.
template <typename Tag, auto Member>
struct SMemberRobber {
    friend constexpr auto robbed(Tag) {
        return Member;
    }
};
struct SCursorOverrideTag {
    friend constexpr auto robbed(SCursorOverrideTag);
};
template struct SMemberRobber<SCursorOverrideTag, &CInputManager::m_cursorImageOverridden>;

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
    constexpr float       LOGO_H         = 48.F;
    constexpr float       LOGO_PT        = 18.F;
    constexpr float       ROW_HEAD_H     = 30.F; // workspace row header
    constexpr float       ROW_GAP        = 6.F;
    constexpr float       EMPTY_H        = 44.F; // body of a workspace row without windows (drop zone)
    constexpr float       NEWBTN_H       = 36.F;
    constexpr float       CLOSE_SZ       = 22.F;
    constexpr float       HEAD_PT        = 11.F;
    constexpr float       DRAG_PX        = 6.F; // pointer travel before a press becomes a drag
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

    struct SRect {
        float x = 0, y = 0, w = 0, h = 0;
        bool  has(float px, float py) const {
            return px >= x && px < x + w && py >= y && py < y + h;
        }
    };

    struct SEntry {
        PHLWINDOWREF           window;
        std::string            address; // "0x..." as understood by `focuswindow address:`
        std::string            title;
        std::string            wsKey; // workspace addressable name: "3", "name:foo", "special:bar"
        std::string            iconPath;
        HyprSwitch::SCandidate cand;
    };

    // one workspace row: its windows (indexes into entries) that match what was typed
    struct SRow {
        std::string         key, label;
        bool                active = false;
        std::vector<size_t> vis;
    };

    struct SCardGeo {
        size_t slot = 0, entry = 0, row = 0, gridRow = 0, col = 0;
        SRect  r, close;
    };
    struct SRowGeo {
        SRect  head, body;
        size_t cardBegin = 0, cardEnd = 0;
    };
    struct SLayout {
        float                 k = 1.F;
        SRect                 panel, logo, search, newBtn;
        std::vector<SRowGeo>  rows;
        std::vector<SCardGeo> cards;
    };

    enum class EHit {
        None, // outside the panel
        Panel,
        Card,
        Close,
        RowHead,
        RowBody,
        New,
    };
    struct SHit {
        EHit   kind = EHit::None;
        size_t idx  = 0; // Card/Close: index into lay.cards; RowHead/RowBody: row index
        bool   operator==(const SHit&) const = default;
    };

    struct SState {
        bool                              active = false;
        std::string                       typed;
        size_t                            sel = 0; // index among the visible cards (display order): the one Enter opens
        std::vector<SEntry>               entries;
        std::vector<HyprSwitch::SMatch>   matches;
        std::vector<SRow>                 rows;
        std::vector<size_t>               flat;      // visible entries in display order
        std::vector<size_t>               allCounts; // windows per row with nothing typed (keeps the panel height steady while filtering)
        std::vector<std::string>          pending;   // workspaces made with "New workspace" that hold no window yet
        std::set<std::string>             closing;   // windows asked to close, hidden until the popup closes
        std::string                       activeKey;
        PHLMONITORREF                     monitor;
        SLayout                           lay;
        SHit                              hover, press;
        bool                              pressing = false, dragging = false;
        size_t                            dragEntry = 0;
        float                             mx = 0, my = 0, pressX = 0, pressY = 0; // pointer, monitor-local logical px
        std::map<std::string, SP<Render::ITexture>> texCache;
        std::unique_ptr<HyprSwitch::CIconResolver>  icons;
    };

    UP<SState> g_state;

    bool isNum(const std::string& s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
    }

    // numbered workspaces first (by number), then named ones, then special ones
    bool keyLess(const std::string& a, const std::string& b) {
        const auto rank = [](const std::string& s) { return isNum(s) ? 0 : s.starts_with("special:") ? 2 : 1; };
        if (rank(a) != rank(b))
            return rank(a) < rank(b);
        if (isNum(a))
            return a.size() != b.size() ? a.size() < b.size() : a < b;
        return a < b;
    }

    std::string labelFor(const std::string& key) {
        if (key.starts_with("special:"))
            return "Hidden · " + key.substr(8);
        if (key.starts_with("name:"))
            return "Workspace " + key.substr(5);
        return "Workspace " + key;
    }

    // how a workspace is written in a Lua dispatcher: 3 or 'name:foo'
    std::string luaWs(const std::string& key) {
        return isNum(key) ? key : "'" + key + "'";
    }

    std::string workspaceKey(const PHLWORKSPACE& ws) {
        return ws ? ws->addressableName() : std::string("?");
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
            if (g_state->closing.contains(e.address))
                continue;
            e.title = w->metadata().title();
            e.wsKey = workspaceKey(w->m_workspace);
            e.cand  = HyprSwitch::makeCandidate(w->metadata().appID(), e.title);
            if (!g_state->icons)
                g_state->icons = std::make_unique<HyprSwitch::CIconResolver>(HyprSwitch::defaultAppDirs(), HyprSwitch::defaultThemeRoots(), std::vector<HyprSwitch::fs::path>{"/usr/share/pixmaps"});
            e.iconPath = g_state->icons->iconFor(w->metadata().appID());
            if (e.iconPath.empty())
                e.iconPath = g_state->icons->iconFor(w->metadata().initialAppID());
            g_state->entries.emplace_back(std::move(e));
        }
    }

    // groups the matching entries by workspace; needs matches to be in step with entries
    void buildRows() {
        auto&                                                          st = *g_state;
        std::map<std::string, size_t, bool (*)(const std::string&, const std::string&)> counts(keyLess);
        for (auto& e : st.entries)
            counts[e.wsKey]++;
        if (!st.activeKey.empty())
            counts[st.activeKey];
        for (auto& p : st.pending)
            counts[p];

        st.allCounts.clear();
        st.rows.clear();
        st.flat.clear();
        const bool filtering = !st.typed.empty();
        for (auto& [key, cnt] : counts) {
            st.allCounts.push_back(cnt);
            SRow r;
            r.key    = key;
            r.label  = labelFor(key);
            r.active = key == st.activeKey;
            for (size_t i = 0; i < st.entries.size(); ++i)
                if (st.entries[i].wsKey == key && i < st.matches.size() && st.matches[i].matched)
                    r.vis.push_back(i);
            if (filtering && r.vis.empty())
                continue; // while typing only workspaces with a hit stay
            for (auto i : r.vis)
                st.flat.push_back(i);
            st.rows.push_back(std::move(r));
        }
    }

    void refilter() {
        std::vector<HyprSwitch::SCandidate> cands;
        cands.reserve(g_state->entries.size());
        for (auto& e : g_state->entries)
            cands.push_back(e.cand);
        g_state->matches = HyprSwitch::filter(cands, g_state->typed);
        buildRows();
    }

    void reload() {
        rebuildEntries();
        refilter();
    }

    void damage() {
        if (auto mon = g_state->monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void close() {
        if (!g_state->active)
            return;
        damage();
        (*g_pInputManager).*robbed(SCursorOverrideTag{}) = false;
        g_pHyprRenderer->setCursorFromName("left_ptr", true); // the next pointer move gives it back to the window underneath
        g_state->active   = false;
        g_state->pressing = g_state->dragging = false;
        g_state->hover = g_state->press = {};
        g_state->typed.clear();
        g_state->entries.clear();
        g_state->matches.clear();
        g_state->rows.clear();
        g_state->flat.clear();
        g_state->pending.clear();
        g_state->closing.clear();
        g_state->texCache.clear();
    }

    void updateMouse();
    void updateCursor();

    void open() {
        const auto mon = Desktop::focusState()->monitor();
        if (!mon)
            return;
        g_state->monitor = mon;
        g_state->typed.clear();
        g_state->sel       = 0;
        g_state->pressing  = g_state->dragging = false;
        g_state->hover     = g_state->press = {};
        g_state->activeKey = mon->m_activeWorkspace ? workspaceKey(mon->m_activeWorkspace) : std::string();
        g_state->texCache.clear();
        reload();
        g_state->active = true;
        updateMouse();
        updateCursor();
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

    // Entries that currently match, in display order (workspace by workspace).
    const std::vector<size_t>& visible() {
        return g_state->flat;
    }

    // ---- layout (logical px, monitor-local). Used by drawing and by mouse hit-testing alike ----------

    void computeLayout() {
        auto& st = *g_state;
        auto& L  = st.lay;
        L        = {};
        const auto mon = st.monitor.lock();
        if (!mon)
            return;
        const float  monW = mon->m_size.x, monH = mon->m_size.y;
        const size_t total   = st.entries.size();
        const size_t maxCols = std::max<size_t>(1, (size_t)((monW * 0.7F - 2 * PANEL_PAD + GAP) / (CARD_W + GAP)));
        // width is fixed by how many windows exist, so the panel does not jump sideways while you narrow the list
        const size_t cols     = std::max<size_t>(1, std::min({total, maxCols, (size_t)MAX_COLS}));
        const auto   gridRows = [&](size_t n) { return (n + cols - 1) / cols; };
        const auto   rowH     = [&](size_t n) {
            const size_t g = gridRows(n);
            return ROW_HEAD_H + (g ? g * CARD_H + (g - 1) * GAP : EMPTY_H) + ROW_GAP;
        };
        float rowsH = 0, fullRowsH = 0;
        for (auto& r : st.rows)
            rowsH += rowH(r.vis.size());
        for (auto c : st.allCounts)
            fullRowsH += rowH(c);
        const float fixedH = LOGO_H + SEARCH_H + PANEL_PAD + NEWBTN_H + PANEL_PAD;
        const float baseW  = cols * CARD_W + (cols - 1) * GAP + 2 * PANEL_PAD;
        const float baseH  = fixedH + rowsH, fullH = fixedH + fullRowsH;
        const float k      = std::clamp(std::min(monW * 0.94F / baseW, monH * 0.86F / baseH), 0.45F, 1.F);

        const float cw = CARD_W * k, ch = CARD_H * k, gap = GAP * k, pad = PANEL_PAD * k;
        const float PW = baseW * k, PH = baseH * k;
        const float px0 = (monW - PW) / 2.F;
        const float py0 = std::max(0.F, (monH - fullH * k) / 2.F); // top edge stays where the full list would be centred

        L.k      = k;
        L.panel  = {px0, py0, PW, PH};
        L.logo   = {px0, py0, PW, LOGO_H * k};
        L.search = {px0, py0 + LOGO_H * k, PW, SEARCH_H * k};

        float  y        = py0 + (LOGO_H + SEARCH_H) * k + pad;
        size_t slot     = 0;
        size_t gridBase = 0;
        for (size_t ri = 0; ri < st.rows.size(); ++ri) {
            const auto& row = st.rows[ri];
            SRowGeo     rg;
            const float y0 = y;
            rg.head        = {px0 + pad, y, PW - 2 * pad, ROW_HEAD_H * k};
            y += ROW_HEAD_H * k;
            rg.cardBegin = L.cards.size();
            const size_t n = row.vis.size(), g = gridRows(n);
            for (size_t j = 0; j < n; ++j) {
                SCardGeo c;
                c.slot    = slot++;
                c.entry   = row.vis[j];
                c.row     = ri;
                c.col     = j % cols;
                c.gridRow = gridBase + j / cols;
                const float cx = px0 + pad + c.col * (cw + gap), cy = y + (j / cols) * (ch + gap);
                c.r       = {cx, cy, cw, ch};
                const float cs = CLOSE_SZ * k;
                c.close   = {cx + cw - cs - 6.F * k, cy + 6.F * k, cs, cs};
                L.cards.push_back(c);
            }
            rg.cardEnd = L.cards.size();
            gridBase += g;
            y += g ? g * ch + (g - 1) * gap : EMPTY_H * k;
            rg.body = {px0 + pad, y0, PW - 2 * pad, y - y0};
            y += ROW_GAP * k;
            L.rows.push_back(rg);
        }
        L.newBtn = {px0 + pad, y, PW - 2 * pad, NEWBTN_H * k};
    }

    SHit hitTest(float x, float y) {
        const auto& L = g_state->lay;
        for (size_t i = 0; i < L.cards.size(); ++i)
            if (L.cards[i].close.has(x, y))
                return {EHit::Close, i};
        for (size_t i = 0; i < L.cards.size(); ++i)
            if (L.cards[i].r.has(x, y))
                return {EHit::Card, i};
        if (L.newBtn.has(x, y))
            return {EHit::New, 0};
        for (size_t i = 0; i < L.rows.size(); ++i) {
            if (L.rows[i].head.has(x, y))
                return {EHit::RowHead, i};
            if (L.rows[i].body.has(x, y))
                return {EHit::RowBody, i};
        }
        return {L.panel.has(x, y) ? EHit::Panel : EHit::None, 0};
    }

    // reads the pointer, recomputes the layout and what is under the pointer
    void updateMouse() {
        const auto mon = g_state->monitor.lock();
        if (!mon)
            return;
        const auto p = g_pInputManager->getMouseCoordsInternal();
        g_state->mx  = p.x - mon->m_position.x;
        g_state->my  = p.y - mon->m_position.y;
        computeLayout();
        g_state->hover = hitTest(g_state->mx, g_state->my);
    }

    // the workspace row a hit belongs to
    std::optional<size_t> rowOf(const SHit& h) {
        switch (h.kind) {
            case EHit::RowHead:
            case EHit::RowBody: return h.idx;
            case EHit::Card:
            case EHit::Close: return g_state->lay.cards[h.idx].row;
            default: return std::nullopt;
        }
    }

    // While the popup is up the pointer belongs to it: an arrow, a hand over things you can click, a closed hand while dragging.
    // Without this the cursor keeps the shape of whatever window is underneath (resize edge, text caret...).
    void updateCursor() {
        const auto& st   = *g_state;
        (*g_pInputManager).*robbed(SCursorOverrideTag{}) = true; // keep Hyprland from restyling it for the window underneath
        const bool  hand = st.hover.kind == EHit::Card || st.hover.kind == EHit::Close || st.hover.kind == EHit::RowHead || st.hover.kind == EHit::New;
        g_pHyprRenderer->setCursorFromName(st.dragging ? "grabbing" : hand ? "pointer" : "left_ptr", true);
    }

    // ---- actions on windows and workspaces -----------------------------------------------------------

    void closeEntry(size_t entry) {
        if (entry >= g_state->entries.size())
            return;
        const std::string address = g_state->entries[entry].address;
        HyprlandAPI::invokeHyprctlCommand("dispatch", std::format("hl.dsp.window.close({{ window = 'address:{}' }})", address));
        g_state->closing.insert(address); // the window may take a moment to go; hide it now
        reload();
        updateMouse();
        damage();
    }

    void moveEntry(size_t entry, const std::string& key) {
        if (entry >= g_state->entries.size() || g_state->entries[entry].wsKey == key)
            return;
        const std::string address = g_state->entries[entry].address;
        HyprlandAPI::invokeHyprctlCommand("dispatch", std::format("hl.dsp.window.move({{ workspace = {}, follow = false, window = 'address:{}' }})", luaWs(key), address));
        std::erase(g_state->pending, key); // it exists now
        reload();
        updateMouse();
        damage();
    }

    void newWorkspace() {
        long next = 1;
        for (auto& r : g_state->rows)
            if (isNum(r.key))
                next = std::max(next, std::stol(r.key) + 1);
        for (auto& p : g_state->pending)
            if (isNum(p))
                next = std::max(next, std::stol(p) + 1);
        g_state->pending.push_back(std::to_string(next));
        buildRows();
        updateMouse();
        damage();
    }

    void switchWorkspace(const std::string& key) {
        close();
        HyprlandAPI::invokeHyprctlCommand("dispatch", std::format("hl.dsp.focus({{ workspace = {} }})", luaWs(key)));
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

            auto&       st = *g_state;
            const float S  = mon->m_scale; // layout is in logical px; only the final boxes are multiplied by the scale
            computeLayout();
            const auto& L = st.lay;
            const float k = L.k;

            const auto  vis = visible();
            const size_t n  = vis.size();
            if (n > 0)
                st.sel = std::min(st.sel, n - 1);
            // duplicate names (two kitty windows...) get number badges: press 1-9 to open that card
            bool dupes = false;
            for (size_t i = 0; i < n && !dupes; ++i)
                for (size_t j = i + 1; j < n; ++j)
                    dupes |= st.entries[vis[i]].cand.name == st.entries[vis[j]].cand.name;

            auto box = [&](const SRect& r) { return CBox{r.x * S, r.y * S, r.w * S, r.h * S}.round(); };
            auto boxf = [&](float x, float y, float w, float h) { return CBox{x * S, y * S, w * S, h * S}.round(); };
            auto put = [&](SP<Render::ITexture> tex, float x, float y, float a = 1.F) {
                if (tex)
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{x * S, y * S, (double)tex->m_size.x, (double)tex->m_size.y}.round(), {.a = a});
            };
            auto px       = [&](float pt) { return (int)std::round(pt * k * S); };
            const int cardRound = (int)std::round(CARD_ROUNDING * k * S);

            // panel with a hairline border (a slightly larger rect behind it)
            const int panelRound = (int)std::round(PANEL_ROUNDING * k * S);
            g_pHyprOpenGL->renderRect(ctx, boxf(L.panel.x - 1, L.panel.y - 1, L.panel.w + 2, L.panel.h + 2), COL_BORDER, {.round = panelRound + 1});
            g_pHyprOpenGL->renderRect(ctx, box(L.panel), COL_PANEL, {.round = panelRound});

            // logo: a text wordmark, centred above the search field
            {
                const auto a   = text("hypr", COL_TEXT, px(LOGO_PT));
                const auto b   = text("Switch", COL_ACCENT, px(LOGO_PT));
                const float wa = a ? a->m_size.x / S : 0.F, wb = b ? b->m_size.x / S : 0.F;
                const float hh = a ? a->m_size.y / S : 0.F;
                const float x0 = L.logo.x + (L.logo.w - wa - wb) / 2.F, ty = L.logo.y + (L.logo.h - hh) / 2.F + 2.F * k;
                put(a, x0, ty);
                put(b, x0 + wa, ty);
            }

            // search row
            {
                const bool  hint = st.typed.empty();
                const auto  tex  = hint ? text("Switch to window…", COL_PLACEHOLDER, px(SEARCH_PT)) : text(st.typed, COL_TEXT, px(SEARCH_PT));
                const float ty   = L.search.y + (L.search.h - (tex ? tex->m_size.y / S : 0.F)) / 2.F;
                put(tex, L.search.x + PANEL_PAD * k + 4.F * k, ty);
                g_pHyprOpenGL->renderRect(ctx, boxf(L.search.x, L.search.y, L.search.w, 1.F), COL_BORDER, {}); // divider above
                g_pHyprOpenGL->renderRect(ctx, boxf(L.search.x, L.search.y + L.search.h, L.search.w, 1.F), COL_BORDER, {}); // and below
            }

            // while a window is dragged, the row it would land in
            std::optional<size_t> dropRow;
            if (st.dragging)
                if (const auto r = rowOf(st.hover); r && st.rows[*r].key != st.entries[st.dragEntry].wsKey)
                    dropRow = r;

            for (size_t ri = 0; ri < L.rows.size(); ++ri) {
                const auto& row = st.rows[ri];
                const auto& rg  = L.rows[ri];

                if (dropRow == ri) {
                    g_pHyprOpenGL->renderRect(ctx, boxf(rg.body.x - 2, rg.body.y - 1, rg.body.w + 4, rg.body.h + 2), COL_ACCENT, {.round = cardRound + 1});
                    g_pHyprOpenGL->renderRect(ctx, box(rg.body), COL_PANEL, {.round = cardRound});
                } else if (!st.dragging && st.hover.kind == EHit::RowHead && st.hover.idx == ri) {
                    g_pHyprOpenGL->renderRect(ctx, box(rg.head), COL_SELECT, {.round = cardRound});
                }

                // header: workspace name, "active" on the right
                {
                    const auto  tex = text(row.label, row.active ? COL_ACCENT : COL_SUBTLE, px(HEAD_PT));
                    const float ty  = rg.head.y + (rg.head.h - (tex ? tex->m_size.y / S : 0.F)) / 2.F;
                    put(tex, rg.head.x + 6.F * k, ty);
                    if (row.active)
                        if (const auto at = text("active", COL_PLACEHOLDER, px(PLACE_PT)))
                            put(at, rg.head.x + rg.head.w - at->m_size.x / S - 6.F * k, rg.head.y + (rg.head.h - at->m_size.y / S) / 2.F);
                }

                if (rg.cardBegin == rg.cardEnd) { // nothing in this workspace: a drop zone
                    const auto  tex = text(st.typed.empty() ? "empty: drag a window here" : "no matches", COL_PLACEHOLDER, px(PLACE_PT));
                    const float by  = rg.body.y + ROW_HEAD_H * k;
                    if (tex)
                        put(tex, rg.body.x + (rg.body.w - tex->m_size.x / S) / 2.F, by + (rg.body.h - ROW_HEAD_H * k - tex->m_size.y / S) / 2.F);
                    continue;
                }

                for (size_t ci = rg.cardBegin; ci < rg.cardEnd; ++ci) {
                    const auto& cg   = L.cards[ci];
                    const auto& e    = st.entries[cg.entry];
                    const auto& m    = st.matches[cg.entry];
                    const float cx = cg.r.x, cy = cg.r.y, cw = cg.r.w, ch = cg.r.h;
                    const float alpha = st.dragging && cg.entry == st.dragEntry ? 0.35F : 1.F; // the card being dragged is dimmed in place

                    if (cg.slot == st.sel) // the card Enter opens, like vicinae's selected row
                        g_pHyprOpenGL->renderRect(ctx, box(cg.r), COL_SELECT, {.round = cardRound});

                    const float ip = 12.F * k;

                    // icon (or an empty rounded square, so the grid stays aligned for apps without one)
                    const float iconPx = ICON_SIZE * k;
                    const float iconX = cx + ip, iconY = cy + (ch - iconPx) / 2.F;
                    if (const auto tex = iconTexture(e.iconPath, (int)std::round(iconPx * S)))
                        put(tex, iconX, iconY, alpha);
                    else
                        g_pHyprOpenGL->renderRect(ctx, boxf(iconX, iconY, iconPx, iconPx), COL_BORDER, {.round = cardRound});

                    const float tx   = iconX + iconPx + ICON_GAP * k;
                    const int   maxW = (int)std::round((cg.close.x - 4.F * k - tx) * S);

                    // name: the first letter big and in the accent colour (that's the key to press), typed part in accent
                    std::string name = e.cand.name;
                    size_t      hitS = m.hitStart, hitL = st.typed.empty() ? 0 : m.hitLength;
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

                    const auto  smallPt  = px(NAME_PT);
                    const auto  bigPt    = px(NAME_BIG_PT);
                    const float BASELINE = 0.77F; // fraction of a text texture's height above its baseline (JetBrains Mono)
                    const auto  bigTex   = text("W", COL_TEXT, bigPt);
                    const float baselineY = (cy + 6.F * k) * S + (bigTex ? bigTex->m_size.y * BASELINE : 0.F);
                    float       nx        = tx * S;
                    for (auto& seg : segs) {
                        const auto tex = text(seg.text, seg.accent ? COL_ACCENT : COL_TEXT, seg.big ? bigPt : smallPt);
                        if (!tex)
                            continue;
                        g_pHyprOpenGL->renderTexture(ctx, tex, CBox{nx, baselineY - tex->m_size.y * BASELINE, (double)tex->m_size.x, (double)tex->m_size.y}.round(), {.a = alpha});
                        nx += tex->m_size.x;
                    }

                    const float nameBottom = (baselineY / S) + 0.23F * (bigTex ? bigTex->m_size.y / S : 0.F);
                    put(text(e.title, COL_SUBTLE, px(TITLE_PT), maxW), tx, nameBottom + 1.F * k, alpha);

                    // close button, top right: lights up under the pointer
                    const bool overClose = st.hover.kind == EHit::Close && st.hover.idx == ci;
                    if (overClose)
                        g_pHyprOpenGL->renderRect(ctx, box(cg.close), COL_BORDER, {.round = cardRound});
                    if (const auto tex = text("×", overClose ? COL_ACCENT : COL_SUBTLE, px(NAME_PT)))
                        put(tex, cg.close.x + (cg.close.w - tex->m_size.x / S) / 2.F, cg.close.y + (cg.close.h - tex->m_size.y / S) / 2.F, alpha);

                    if (dupes && cg.slot < 9) { // number badge, left of the close button
                        if (const auto tex = text(std::to_string(cg.slot + 1), COL_ACCENT, px(NAME_PT)))
                            put(tex, cg.close.x - 4.F * k - tex->m_size.x / S, cy + 8.F * k, alpha);
                    }
                }
            }

            // "+ New workspace"
            {
                const bool hot = st.hover.kind == EHit::New;
                g_pHyprOpenGL->renderRect(ctx, boxf(L.newBtn.x - 1, L.newBtn.y - 1, L.newBtn.w + 2, L.newBtn.h + 2), COL_BORDER, {.round = cardRound + 1});
                g_pHyprOpenGL->renderRect(ctx, box(L.newBtn), hot ? COL_SELECT : COL_PANEL, {.round = cardRound});
                if (const auto tex = text("+  New workspace", hot ? COL_ACCENT : COL_SUBTLE, px(HEAD_PT)))
                    put(tex, L.newBtn.x + (L.newBtn.w - tex->m_size.x / S) / 2.F, L.newBtn.y + (L.newBtn.h - tex->m_size.y / S) / 2.F);
            }

            // the card being dragged follows the pointer
            if (st.dragging && st.dragEntry < st.entries.size()) {
                const auto& e  = st.entries[st.dragEntry];
                const float gw = CARD_W * k * 0.8F, gh = CARD_H * k * 0.6F;
                const float gx = st.mx - gw / 2.F, gy = st.my - gh / 2.F;
                g_pHyprOpenGL->renderRect(ctx, boxf(gx - 1, gy - 1, gw + 2, gh + 2), COL_ACCENT, {.round = cardRound + 1});
                g_pHyprOpenGL->renderRect(ctx, boxf(gx, gy, gw, gh), COL_SELECT, {.round = cardRound});
                const float ip = 10.F * k, iconPx = ICON_SIZE * k * 0.8F;
                if (const auto tex = iconTexture(e.iconPath, (int)std::round(iconPx * S)))
                    put(tex, gx + ip, gy + (gh - iconPx) / 2.F);
                if (const auto tex = text(e.cand.name, COL_TEXT, px(NAME_PT), (int)std::round((gw - 2 * ip - iconPx - ICON_GAP * k) * S)))
                    put(tex, gx + ip + iconPx + ICON_GAP * k, gy + (gh - tex->m_size.y / S) / 2.F);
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

    // Tab / Shift+Tab / arrows move the selection (the card Enter opens). Left/right and Tab wrap around the
    // whole list; up/down move one grid row, across workspace rows too, and stay put at the edge.
    void moveSelection(xkb_keysym_t sym) {
        const size_t n = visible().size();
        if (n == 0)
            return;
        computeLayout();
        const auto& cards = g_state->lay.cards;
        const size_t cur  = std::min(g_state->sel, n - 1);
        switch (sym) {
            case XKB_KEY_Tab:
            case XKB_KEY_Right:
            case XKB_KEY_KP_Right: g_state->sel = (cur + 1) % n; break;
            case XKB_KEY_ISO_Left_Tab:
            case XKB_KEY_Left:
            case XKB_KEY_KP_Left: g_state->sel = (cur + n - 1) % n; break;
            case XKB_KEY_Down:
            case XKB_KEY_KP_Down:
            case XKB_KEY_Up:
            case XKB_KEY_KP_Up: {
                const bool   down = sym == XKB_KEY_Down || sym == XKB_KEY_KP_Down;
                const auto&  c    = cards[cur]; // cards are in slot order
                if (!down && c.gridRow == 0)
                    return;
                const size_t want = down ? c.gridRow + 1 : c.gridRow - 1;
                const SCardGeo* best = nullptr;
                for (auto& o : cards)
                    if (o.gridRow == want && (!best || (o.col <= c.col && o.col > best->col) || (best->col > c.col && o.col < best->col)))
                        best = &o;
                if (!best)
                    return; // nothing in that direction (the rows there may be empty workspaces)
                g_state->sel = best->slot;
                break;
            }
            default: return;
        }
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

    // hl.plugin.hyprswitch.newworkspace(), .moveselected("2"): same as the button and a drag. For scripting and tests.
    int newWorkspaceLua(lua_State*) {
        if (g_state->active)
            newWorkspace();
        return 0;
    }

    int moveSelectedLua(lua_State* L) {
        const char* s = lua_tostring(L, 1);
        const auto& vis = visible();
        if (s && g_state->active && !vis.empty())
            moveEntry(vis[std::min(g_state->sel, vis.size() - 1)], s);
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
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "newworkspace", newWorkspaceLua);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprswitch", "moveselected", moveSelectedLua);

    static auto keyListener = Event::bus()->m_events.input.keyboard.key.listen([](IKeyboard::SKeyEvent ev, Event::SCallbackInfo& info) { info.cancelled = onKey(ev); });

    // hovering a card selects it, like the arrow keys; a press on a card starts a click or a drag
    static auto moveListener = Event::bus()->m_events.input.mouse.move.listen([](Vector2D, Event::SCallbackInfo& info) {
        if (!g_state->active)
            return;
        info.cancelled = true; // modal: no focus-follows-mouse and no resize cursor on the borders of the windows underneath
        auto& st     = *g_state;
        const auto before = st.hover;
        updateMouse();
        bool changed = st.hover != before;
        if (st.pressing && !st.dragging && st.press.kind == EHit::Card && std::hypot(st.mx - st.pressX, st.my - st.pressY) > DRAG_PX) {
            st.dragging  = true;
            st.dragEntry = st.lay.cards[st.press.idx].entry;
            changed      = true;
        }
        if (st.dragging)
            changed = true; // the ghost card follows
        else if (st.hover.kind == EHit::Card || st.hover.kind == EHit::Close) {
            const size_t slot = st.lay.cards[st.hover.idx].slot;
            if (slot != st.sel) {
                st.sel  = slot;
                changed = true;
            }
        }
        updateCursor(); // Hyprland resets the cursor to the window's own on every move
        if (changed)
            damage();
    });

    // modal: every click is ours. Click a card to open it, x to close it, a row header to switch there, drag a card onto a row
    // to move it, "+ New workspace" to add a row, click outside the panel to dismiss.
    static auto clickListener = Event::bus()->m_events.input.mouse.button.listen([](IPointer::SButtonEvent ev, Event::SCallbackInfo& info) {
        if (!g_state->active)
            return;
        info.cancelled = true;
        auto& st       = *g_state;
        updateMouse();
        updateCursor();
        const bool left = ev.button == BTN_LEFT;

        if (ev.state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (st.hover.kind == EHit::None) {
                close();
                return;
            }
            if (!left)
                return;
            st.pressing = true;
            st.dragging = false;
            st.press    = st.hover;
            st.pressX   = st.mx;
            st.pressY   = st.my;
            return;
        }

        // released
        if (!st.pressing)
            return;
        const SHit press = st.press, hit = st.hover;
        const bool dragged = st.dragging;
        st.pressing = st.dragging = false;
        st.press    = {};
        if (!left)
            return;

        if (dragged) {
            const auto r = rowOf(hit);
            if (r && st.dragEntry < st.entries.size())
                moveEntry(st.dragEntry, st.rows[*r].key); // reloads and repaints
            else
                damage();
            return;
        }
        if (!(hit == press))
            return damage(); // pressed on one thing, released on another: not a click
        switch (press.kind) {
            case EHit::Card: select(st.entries[st.lay.cards[press.idx].entry]); break;
            case EHit::Close: closeEntry(st.lay.cards[press.idx].entry); break;
            case EHit::RowHead: switchWorkspace(st.rows[press.idx].key); break;
            case EHit::New: newWorkspace(); break;
            default: break;
        }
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
