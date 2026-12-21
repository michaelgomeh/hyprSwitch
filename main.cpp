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

#include "matching.hpp"

using namespace Render::GL;

inline HANDLE PHANDLE = nullptr;

namespace {

    // ---- look & feel: edit and rebuild ---------------------------------------------------------
    constexpr const char* FONT          = "Sans";
    constexpr float       CARD_W        = 280.F;
    constexpr float       CARD_H        = 96.F;
    constexpr float       GAP           = 16.F;
    constexpr int         ROUNDING      = 14;
    const CHyprColor      COL_DIM       = CHyprColor(0.F, 0.F, 0.F, 0.60F);
    const CHyprColor      COL_CARD      = CHyprColor(0.11F, 0.11F, 0.14F, 0.96F);
    const CHyprColor      COL_CARD_TOP  = CHyprColor(0.20F, 0.22F, 0.30F, 0.98F); // the card Enter would pick
    const CHyprColor      COL_TEXT      = CHyprColor(0.93F, 0.93F, 0.95F, 1.F);
    const CHyprColor      COL_ACCENT    = CHyprColor(1.F, 0.78F, 0.25F, 1.F);
    const CHyprColor      COL_SUBTLE    = CHyprColor(0.62F, 0.63F, 0.70F, 1.F);
    // ---------------------------------------------------------------------------------------------

    struct SEntry {
        PHLWINDOWREF           window;
        std::string            address; // "0x..." as understood by `focuswindow address:`
        std::string            title;
        std::string            place; // "workspace 3" / "hidden (special:foo)"
        HyprSwitch::SCandidate cand;
    };

    struct SState {
        bool                              active = false;
        std::string                       typed;
        std::vector<SEntry>               entries;
        std::vector<HyprSwitch::SMatch>   matches;
        PHLMONITORREF                     monitor;
        std::map<std::string, SP<Render::ITexture>> texCache;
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
        if (HyprSwitch::countMatched(g_state->matches) == 0) { // dead end: ignore the key
            g_state->typed = before;
            refilter();
            return;
        }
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

    class COverlayElement : public IPassElement {
      public:
        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (!g_state->active)
                return {};
            const auto mon = ctx.m_data.pMonitor.lock();
            if (!mon || mon != g_state->monitor.lock())
                return {};

            const float  S    = mon->m_scale;
            const float  monW = mon->m_size.x / S;
            const float  monH = mon->m_size.y / S;

            const auto   vis = visible();
            const size_t n   = vis.size();
            if (n == 0)
                return {};

            // grid geometry (logical px), shrunk uniformly if it would not fit
            size_t cols = std::max<size_t>(1, std::min<size_t>(n, (size_t)((monW * 0.9F + GAP) / (CARD_W + GAP))));
            size_t rows = (n + cols - 1) / cols;
            float  k    = 1.F;
            const float gridW = cols * CARD_W + (cols - 1) * GAP;
            const float gridH = rows * CARD_H + (rows - 1) * GAP + 56.F; // + prompt line
            k                 = std::clamp(std::min(monW * 0.92F / gridW, monH * 0.9F / gridH), 0.45F, 1.F);

            const float cw = CARD_W * k, ch = CARD_H * k, gap = GAP * k;
            const float W = cols * cw + (cols - 1) * gap;
            const float H = rows * ch + (rows - 1) * gap + 56.F * k;
            const float x0 = (monW - W) / 2.F, y0 = (monH - H) / 2.F;

            auto        px = [&](float x, float y, float w, float h) { return CBox{x * S, y * S, w * S, h * S}.round(); };

            // dim the whole monitor
            g_pHyprOpenGL->renderRect(ctx, CBox{0, 0, mon->m_size.x, mon->m_size.y}, COL_DIM, {});

            // prompt: "> typed" or a hint
            {
                const bool hint = g_state->typed.empty();
                const auto pt   = (int)std::round(20 * k * S);
                const auto tex  = hint ? text("type to filter  ·  enter picks the first  ·  esc cancels", COL_SUBTLE, pt) : text("› " + g_state->typed, COL_ACCENT, pt);
                if (tex)
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{(monW - tex->m_size.x / S) / 2.F * S, y0 * S, tex->m_size.x, tex->m_size.y}.round(), {.a = 1.F});
            }

            for (size_t slot = 0; slot < n; ++slot) {
                const auto& e = g_state->entries[vis[slot]];
                const auto& m = g_state->matches[vis[slot]];
                const size_t c = slot % cols, r = slot / cols;
                // centre a short last row
                const size_t inRow = std::min(cols, n - r * cols);
                const float  rowOffset = (cols - inRow) * (cw + gap) / 2.F;
                const float  cx = x0 + rowOffset + c * (cw + gap), cy = y0 + 56.F * k + r * (ch + gap);

                g_pHyprOpenGL->renderRect(ctx, px(cx, cy, cw, ch), slot == 0 ? COL_CARD_TOP : COL_CARD, {.round = (int)std::round(ROUNDING * k * S)});

                const float pad = 14.F * k;
                const int   maxW = (int)std::round((cw - 2 * pad) * S);

                // app name, with the typed part highlighted
                const auto  namePt = (int)std::round(24 * k * S);
                float       nx     = (cx + pad) * S;
                const float ny     = (cy + 10.F * k) * S;
                std::string pre = e.cand.name, hit, post;
                if (!g_state->typed.empty() && m.hitLength > 0 && m.hitStart + m.hitLength <= e.cand.name.size()) {
                    pre  = e.cand.name.substr(0, m.hitStart);
                    hit  = e.cand.name.substr(m.hitStart, m.hitLength);
                    post = e.cand.name.substr(m.hitStart + m.hitLength);
                }
                for (auto& [part, col] : {std::pair{pre, COL_TEXT}, std::pair{hit, COL_ACCENT}, std::pair{post, COL_TEXT}}) {
                    if (const auto tex = text(part, col, namePt, maxW)) {
                        g_pHyprOpenGL->renderTexture(ctx, tex, CBox{nx, ny, tex->m_size.x, tex->m_size.y}.round(), {.a = 1.F});
                        nx += tex->m_size.x;
                    }
                }

                if (const auto tex = text(e.title, COL_SUBTLE, (int)std::round(13 * k * S), maxW))
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{(cx + pad) * S, (cy + 46.F * k) * S, tex->m_size.x, tex->m_size.y}.round(), {.a = 1.F});
                if (const auto tex = text(e.place, COL_SUBTLE, (int)std::round(11 * k * S), maxW))
                    g_pHyprOpenGL->renderTexture(ctx, tex, CBox{(cx + pad) * S, (cy + ch - 24.F * k) * S, tex->m_size.x, tex->m_size.y}.round(), {.a = 0.8F});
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
            return mon ? std::optional<CBox>{CBox{0, 0, mon->m_size.x / mon->m_scale, mon->m_size.y / mon->m_scale}} : std::nullopt;
        }
    };

    // ---- input -----------------------------------------------------------------------------------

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
                refilter();
                damage();
            }
        } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (const auto vis = visible(); !vis.empty())
                select(g_state->entries[vis.front()]);
        } else {
            char buf[8] = {};
            if (xkb_keysym_to_utf8(sym, buf, sizeof(buf)) == 2 /* one byte + NUL */ && std::isalnum((unsigned char)buf[0]))
                typeChar((char)std::tolower((unsigned char)buf[0]));
        }
        return true; // modal: nothing reaches the windows underneath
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
