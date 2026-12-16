// float-memory: Hyprland add-on that remembers where each app's floating window
// was and puts it back when the app opens one again.
//
// Running inside Hyprland, it sets the saved size and position while the
// window is being mapped, before its first frame and before the open
// animation, so the window appears in place instead of opening elsewhere and
// jumping. It is built and loaded by the Float Memory Omarchy plugin
// (Service.qml + tools/load.sh); it has no dependency on the shell itself.
//
// Rules:
//  - For each app (window class) only its first floating window is remembered,
//    so dialogs it opens later do not overwrite the main window's spot.
//  - A window is restored when it opens (or is made floating) and no other
//    floating window of that app is open. One closed maximized opens
//    maximized, and un-maximizing puts it back on its remembered spot.
//  - It stays on the monitor it opened on; a spot saved on another monitor is
//    scaled across, and everything is clamped to the area clear of bars.
//  - Skipped: windows without a class, Quickshell surfaces, portal and other
//    dialogs, child (transient) windows, special workspaces, fullscreen.
//
// Maximize: a floating window asked to maximize (title bar button, double
// click, Super+Alt+F) is not put in Hyprland's maximized mode, which is a
// fullscreen mode: it covers floating windows, so Omarchy unmaximizes it as
// soon as another window opens on the workspace. Instead it stays a plain
// floating window and is sized to the work area (the same box Hyprland's
// maximize uses), so a new window simply opens on top of it. Asking again
// puts it back where it was. Dragging or resizing it with the mouse ends the
// maximized state; an app moving its own window is put back.
// This hooks CFullscreenController::setFullscreenMode; everything else
// (tiled windows, real fullscreen) goes through unchanged.
//
// Title bar clicks: when a panel or the desktop has the keyboard, Hyprland goes
// on treating the last window as the focused one, and the title bar add-on
// takes the click on its bar without focusing it again. So a click on that
// window's title bar hands the keyboard back to it.
//
// State: ~/.local/state/float-memory/positions.json. On first run, positions
// saved by the older hypr-float-memory script (~/.local/state/omarchy/
// float-positions.json, same format) are read in.
// `hyprctl floatmemory` prints what is remembered.
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/plugins/HookSystem.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowBackend.hpp>
#include <hyprland/src/desktop/view/window/WindowMetadata.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/view/View.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_set>

namespace {

    constexpr auto SAMPLE_EVERY = std::chrono::seconds(2);
    // Some apps move their window just after it opens (Chromium with
    // --force-device-scale-factor does), after the restore already ran, and
    // Chrome shrinks itself back to its own remembered size a second or more
    // after, once its session is restored. For a while after a restore, put
    // such a window back, its size a few times at most so an app that insists
    // on its own size is not fought forever.
    constexpr auto SETTLE_CHECK    = std::chrono::milliseconds(50);
    constexpr auto SETTLE_FOR      = std::chrono::milliseconds(4000);
    constexpr int  SETTLE_RESIZES  = 3;

    struct SEntry {
        std::string monitor;
        int         mw = 0, mh = 0, x = 0, y = 0, w = 0, h = 0;
        bool        max = false; // closed maximized; x/y/w/h stay the spot from before
        int         zw = 0, zh = 0; // its maximized size, sent before its first frame
        bool        operator==(const SEntry&) const = default;
    };

    std::map<std::string, SEntry>       s_saved;
    std::map<std::string, PHLWINDOWREF> s_owner; // class -> window whose spot is kept
    bool                                s_dirty = false;

    struct SSettle {
        PHLWINDOWREF                          window;
        CBox                                  box;
        std::chrono::steady_clock::time_point until;
        int                                   resizes = 0;
    };
    std::vector<SSettle>                s_settling;

    // Floating windows maximized by filling the work area. `before` is the
    // spot to go back to, `area` the box it was given. Only a mouse drag or
    // resize ends it (or maximizing again); an app nudging its own window is
    // put back, as Hyprland's maximize would.
    struct SZoom {
        PHLWINDOWREF window;
        CBox         before, area;
    };
    std::vector<SZoom>                  s_zoomed;

    CFunctionHook*                      s_fsHook = nullptr;

    SP<CEventLoopTimer>                 s_timer, s_settleTimer;
    CHyprSignalListener                 s_open, s_openLate, s_floating, s_fullscreen, s_close, s_exit, s_drag, s_button;
    UP<SEventLoopDoLaterLock>           s_refocus;
    SP<IPC::Socket1::SCommand>          s_cmd;

    std::string                         stateDir() {
        const char* state = std::getenv("XDG_STATE_HOME");
        const char* home  = std::getenv("HOME");
        return state && *state ? std::string(state) : std::string(home ? home : "") + "/.local/state";
    }

    std::string statePath() {
        return stateDir() + "/float-memory/positions.json";
    }

    std::string legacyStatePath() {
        return stateDir() + "/omarchy/float-positions.json";
    }

    // ---- tiny JSON for {"class": {"monitor": "...", "x": 1, ...}, ...} ----

    struct SReader {
        const std::string& s;
        size_t             i = 0;

        void               ws() {
            while (i < s.size() && std::isspace((unsigned char)s[i]))
                i++;
        }
        bool eat(char c) {
            ws();
            if (i < s.size() && s[i] == c) {
                i++;
                return true;
            }
            return false;
        }
        std::optional<std::string> str() {
            if (!eat('"'))
                return std::nullopt;
            std::string out;
            while (i < s.size() && s[i] != '"') {
                char c = s[i++];
                if (c == '\\' && i < s.size()) {
                    char e = s[i++];
                    switch (e) {
                        case 'n': out += '\n'; break;
                        case 't': out += '\t'; break;
                        case 'u':
                            // Class names are ASCII in practice; keep \u escapes verbatim.
                            out += "\\u";
                            break;
                        default: out += e;
                    }
                } else
                    out += c;
            }
            if (i >= s.size())
                return std::nullopt;
            i++;
            return out;
        }
        std::optional<double> num() {
            ws();
            size_t start = i;
            while (i < s.size() && (std::isdigit((unsigned char)s[i]) || s[i] == '-' || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+'))
                i++;
            if (start == i)
                return std::nullopt;
            return std::strtod(s.substr(start, i - start).c_str(), nullptr);
        }
    };

    std::string quote(const std::string& in) {
        std::string out = "\"";
        for (char c : in) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        return out + "\"";
    }

    void load() {
        std::ifstream f(statePath());
        if (!f) {
            f.open(legacyStatePath());
            if (!f)
                return;
            s_dirty = true; // write it out under the new path
        }
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string text = ss.str();
        SReader           r{text};
        if (!r.eat('{'))
            return;
        if (r.eat('}'))
            return;
        do {
            auto cls = r.str();
            if (!cls || !r.eat(':') || !r.eat('{'))
                return;
            SEntry e;
            if (!r.eat('}')) {
                do {
                    auto key = r.str();
                    if (!key || !r.eat(':'))
                        return;
                    if (*key == "monitor") {
                        auto v = r.str();
                        if (!v)
                            return;
                        e.monitor = *v;
                    } else {
                        auto v = r.num();
                        if (!v)
                            return;
                        int n = (int)std::lround(*v);
                        if (*key == "mw")
                            e.mw = n;
                        else if (*key == "mh")
                            e.mh = n;
                        else if (*key == "x")
                            e.x = n;
                        else if (*key == "y")
                            e.y = n;
                        else if (*key == "w")
                            e.w = n;
                        else if (*key == "h")
                            e.h = n;
                        else if (*key == "max")
                            e.max = n != 0;
                        else if (*key == "zw")
                            e.zw = n;
                        else if (*key == "zh")
                            e.zh = n;
                    }
                } while (r.eat(','));
                if (!r.eat('}'))
                    return;
            }
            if (e.w > 0 && e.h > 0)
                s_saved[*cls] = e;
        } while (r.eat(','));
    }

    std::string dump() {
        std::string out = "{";
        bool        first = true;
        for (const auto& [cls, e] : s_saved) {
            out += std::format("{}\n {}: {{\n  \"h\": {},\n  \"max\": {},\n  \"mh\": {},\n  \"monitor\": {},\n  \"mw\": {},\n  \"w\": {},\n  \"x\": {},\n  \"y\": {},\n  \"zh\": {},\n  \"zw\": {}\n }}",
                               first ? "" : ",", quote(cls), e.h, e.max ? 1 : 0, e.mh, quote(e.monitor), e.mw, e.w, e.x, e.y, e.zh, e.zw);
            first = false;
        }
        return out + "\n}\n";
    }

    void flush() {
        if (!s_dirty)
            return;
        s_dirty         = false;
        const auto path = statePath();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        const auto tmp = path + ".tmp";
        {
            std::ofstream f(tmp, std::ios::trunc);
            if (!f)
                return;
            f << dump();
        }
        std::filesystem::rename(tmp, path, ec);
    }

    // ---- which windows count ----

    bool skippedClass(const std::string& cls) {
        static const std::unordered_set<std::string> SKIP = {"", "org.quickshell", "hyprland-dialog", "folio-preview"};
        if (SKIP.contains(cls))
            return true;
        std::string lower = cls;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return std::tolower(c); });
        return lower.contains("portal");
    }

    std::string classOf(const PHLWINDOW& w) {
        return w->metadata().appID();
    }

    // A floating, normal top-level app window on a regular workspace, which
    // may be maximized or fullscreen.
    bool eligibleAnyMode(const PHLWINDOW& w) {
        if (!w || !w->mapped() || !w->isFloating() || !w->layoutTarget())
            return false;
        if (!w->m_workspace || w->m_workspace->type() != Workspace::eWorkspaceType::NORMAL || !w->m_workspace->m_monitor)
            return false;
        const auto TRAITS = w->backend().traits();
        if (TRAITS.overrideRedirect || TRAITS.modal || w->backend().parent())
            return false;
        return !skippedClass(classOf(w));
    }

    // The same, and neither maximized nor fullscreen.
    bool eligible(const PHLWINDOW& w) {
        return eligibleAnyMode(w) && !Fullscreen::controller()->isFullscreen(w);
    }

    bool maximized(const PHLWINDOW& w) {
        return Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_MAXIMIZED;
    }

    // ---- maximizing by filling the work area ----

    bool sameBox(const CBox& a, const CBox& b) {
        return std::abs(a.x - b.x) <= 2 && std::abs(a.y - b.y) <= 2 && std::abs(a.w - b.w) <= 2 && std::abs(a.h - b.h) <= 2;
    }

    // Forget windows that are gone or no longer plain floating windows. A
    // window in real fullscreen keeps its entry: it comes back to the filled
    // box after.
    void pruneZoomed() {
        std::erase_if(s_zoomed, [](const SZoom& z) {
            const auto W = z.window.lock();
            return !W || !eligibleAnyMode(W);
        });
    }

    SZoom* zoomOf(const PHLWINDOW& w) {
        pruneZoomed();
        for (auto& z : s_zoomed) {
            if (z.window.lock() == w)
                return &z;
        }
        return nullptr;
    }

    // The work area, less what the window's decorations (the titlebar) take
    // outside its box, so the titlebar stays clear of the bar too.
    CBox workArea(const PHLWINDOW& w) {
        const CBox  AREA = w->m_workspace->space()->workArea(true);
        const auto  D    = g_pDecorationPositioner->getWindowDecorationReserved(w);
        return CBox{AREA.x + D.topLeft.x, AREA.y + D.topLeft.y, std::max(100.0, AREA.w - D.topLeft.x - D.bottomRight.x),
                    std::max(80.0, AREA.h - D.topLeft.y - D.bottomRight.y)};
    }

    void setSavedMax(const PHLWINDOW& w, bool max);

    bool otherFloatingOfClass(const PHLWINDOW& w, const std::string& cls) {
        for (const auto& o : Desktop::windowState()->windows()) {
            if (o && o != w && o->mapped() && o->isFloating() && classOf(o) == cls)
                return true;
        }
        return false;
    }

    PHLMONITOR monitorNamed(const std::string& name) {
        for (const auto& m : State::monitorState()->monitors()) {
            if (m && m->m_name == name)
                return m;
        }
        return nullptr;
    }

    // ---- remembering ----

    bool settling(const PHLWINDOW& w) {
        return std::ranges::any_of(s_settling, [&](const SSettle& s) { return s.window.lock() == w; });
    }

    void record(const PHLWINDOW& w) {
        // Not while it may still be pushed off its restored spot.
        if (!eligibleAnyMode(w) || settling(w))
            return;
        const auto CLS   = classOf(w);
        auto&      owner = s_owner[CLS];
        if (!owner || !owner->mapped())
            owner = w;
        if (owner.lock() != w)
            return;

        // Maximized by filling the work area: the same, and its spot is the
        // one it had before.
        if (zoomOf(w)) {
            auto it = s_saved.find(CLS);
            if (it != s_saved.end() && !it->second.max) {
                it->second.max = true;
                s_dirty        = true;
            }
            return;
        }

        // Maximized: note it, and keep the spot it had before. Real fullscreen
        // is left out: it is not a state to reopen in.
        if (Fullscreen::controller()->isFullscreen(w)) {
            auto it = s_saved.find(CLS);
            if (maximized(w) && it != s_saved.end() && !it->second.max) {
                it->second.max = true;
                s_dirty        = true;
            }
            return;
        }

        const auto MON = w->m_workspace->m_monitor.lock();
        const auto BOX = w->layoutTarget()->position();
        const auto MB  = MON->logicalBox();
        if (BOX.w < 1 || BOX.h < 1)
            return;

        SEntry e{
            .monitor = MON->m_name,
            .mw      = (int)std::lround(MB.w),
            .mh      = (int)std::lround(MB.h),
            .x       = (int)std::lround(BOX.x - MB.x),
            .y       = (int)std::lround(BOX.y - MB.y),
            .w       = (int)std::lround(BOX.w),
            .h       = (int)std::lround(BOX.h),
            .max     = false,
        };
        auto it = s_saved.find(CLS);
        if (it != s_saved.end())
            e.zw = it->second.zw, e.zh = it->second.zh;
        if (it == s_saved.end() || it->second != e) {
            s_saved[CLS] = e;
            s_dirty      = true;
        }
    }

    void setSavedMax(const PHLWINDOW& w, bool max) {
        const auto CLS = classOf(w);
        if (!s_owner.contains(CLS) || s_owner[CLS].lock() != w)
            return;
        if (auto it = s_saved.find(CLS); it != s_saved.end() && it->second.max != max) {
            it->second.max = max;
            s_dirty        = true;
        }
    }

    void setSavedZoomSize(const PHLWINDOW& w, const CBox& area) {
        const auto CLS = classOf(w);
        if (auto it = s_saved.find(CLS); it != s_saved.end() && s_owner[CLS].lock() == w) {
            const int ZW = (int)std::lround(area.w), ZH = (int)std::lround(area.h);
            if (it->second.zw != ZW || it->second.zh != ZH) {
                it->second.zw = ZW, it->second.zh = ZH;
                s_dirty = true;
            }
        }
    }

    // Maximizes w. `before` is where it goes back to: given on reopen (the
    // saved spot), else where it is now, which is then remembered. `area`
    // overrides the filled box (on reopen, built from the saved size).
    void zoom(const PHLWINDOW& w, std::optional<CBox> before = std::nullopt, std::optional<CBox> area = std::nullopt) {
        if (!before)
            record(w); // its spot, before it is covered by the maximized box
        std::erase_if(s_settling, [&](const SSettle& s) { return !s.window || s.window.lock() == w; });
        std::erase_if(s_zoomed, [&](const SZoom& z) { return !z.window || z.window.lock() == w; });
        const auto AREA = area.value_or(workArea(w));
        s_zoomed.push_back({.window = w, .before = before.value_or(w->layoutTarget()->position()), .area = AREA});
        w->layoutTarget()->setPositionGlobal(AREA);
        setSavedMax(w, true);
        setSavedZoomSize(w, AREA);
        // Some apps move their window just after (see SETTLE_FOR).
        s_settling.push_back({.window = w, .box = AREA, .until = std::chrono::steady_clock::now() + SETTLE_FOR});
        s_settleTimer->updateTimeout(SETTLE_CHECK);
    }

    void unzoom(const PHLWINDOW& w) {
        const auto Z = zoomOf(w);
        if (!Z)
            return;
        const CBox BEFORE = Z->before;
        std::erase_if(s_zoomed, [&](const SZoom& z) { return z.window.lock() == w; });
        w->layoutTarget()->setPositionGlobal(BEFORE);
        setSavedMax(w, false);
    }

    // The hook on CFullscreenController::setFullscreenMode.
    using FSetFullscreenMode = void (*)(Fullscreen::CFullscreenController*, PHLWINDOW, std::optional<Fullscreen::eFullscreenMode>,
                                        std::optional<Fullscreen::eFullscreenMode>, std::optional<bool>, Fullscreen::eFullscreenMutationContext);

    void hkSetFullscreenMode(Fullscreen::CFullscreenController* self, PHLWINDOW w, std::optional<Fullscreen::eFullscreenMode> internal,
                             std::optional<Fullscreen::eFullscreenMode> client, std::optional<bool> layoutAware, Fullscreen::eFullscreenMutationContext context) {
        // Only plain compositor requests for a window's own mode: client
        // requests and group transfers keep Hyprland's handling.
        if (w && internal && !client && context == Fullscreen::FULLSCREEN_MUTATION_NORMAL && eligible(w)) {
            // Maximize asked of a window that is not in a fullscreen mode:
            // fill the work area, or, already filled, go back (a toggle, as
            // Omarchy's button and double click and Super+Alt+F are).
            if (*internal == Fullscreen::FSMODE_MAXIMIZED) {
                if (zoomOf(w))
                    unzoom(w);
                else
                    zoom(w);
                return;
            }
            if (*internal == Fullscreen::FSMODE_NONE && zoomOf(w)) {
                unzoom(w);
                return;
            }
        }
        ((FSetFullscreenMode)s_fsHook->m_original)(self, w, internal, client, layoutAware, context);
    }

    // A maximized window an app moved or resized on its own goes back to the
    // filled box, unless the user is dragging it or it is in real fullscreen.
    // The filled box is measured again each time: decorations can come or go
    // after the window opened (a titlebar attached late), and the bar can
    // change size. Runs every sample, and every 50 ms while one settles.
    void holdZoomed() {
        pruneZoomed();
        const auto DT      = g_layoutManager->dragController()->target();
        const auto DRAGGED = DT ? DT->window() : nullptr;
        for (auto& z : s_zoomed) {
            const auto W = z.window.lock();
            if (!W || Fullscreen::controller()->isFullscreen(W) || (DRAGGED && DRAGGED == W))
                continue;
            const auto AREA = workArea(W);
            if (!sameBox(AREA, z.area)) {
                z.area = AREA;
                setSavedZoomSize(W, AREA);
            }
            if (!sameBox(W->layoutTarget()->position(), z.area))
                W->layoutTarget()->setPositionGlobal(z.area);
        }
    }

    // Whether the keyboard is with a layer (a panel, the desktop) or nobody,
    // rather than with a window or one of its popups.
    bool keyboardOffWindows() {
        const auto SURF = Desktop::focusState()->surface();
        if (!SURF)
            return true;
        const auto WL   = Desktop::View::CWLSurface::fromResource(SURF);
        const auto VIEW = WL ? WL->view() : nullptr;
        return VIEW && VIEW->type() == Desktop::View::VIEW_TYPE_LAYER_SURFACE;
    }

    // See "Title bar clicks" at the top. Only the strip above the window that
    // its decorations reserve counts, and only where nothing lies over it.
    void onButton(const IPointer::SButtonEvent& e) {
        constexpr uint32_t LEFT_BUTTON = 0x110; // BTN_LEFT
        if (e.button != LEFT_BUTTON || e.state != WL_POINTER_BUTTON_STATE_PRESSED)
            return;
        const auto W = Desktop::focusState()->window();
        if (!W || !W->mapped() || !keyboardOffWindows())
            return;

        const auto POS = Pointer::mgr()->position();
        const auto BOX = W->getWindowMainSurfaceBox();
        const auto TOP = g_pDecorationPositioner->getWindowDecorationReserved(W).topLeft.y;
        if (POS.y >= BOX.y || POS.y < BOX.y - TOP || POS.x < BOX.x || POS.x >= BOX.x + BOX.w)
            return;

        const auto HIT = Desktop::viewState()->hitTest();
        if (HIT.windowAt(POS, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING) != W)
            return;
        if (const auto MON = Desktop::focusState()->monitor()) {
            for (const int LAYER : {2, 3}) { // top, overlay
                Vector2D local;
                PHLLS    found;
                if (HIT.layerSurfaceAt(POS, &MON->m_layerSurfaceLayers[LAYER], &local, &found))
                    return;
            }
        }

        // After the click itself is dealt with: it may close the window.
        s_refocus = g_pEventLoopManager->doLaterLock([ref = PHLWINDOWREF{W}] {
            const auto W = ref.lock();
            if (W && W->mapped() && Desktop::focusState()->window() == W && keyboardOffWindows())
                Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_CLICK_DOWN);
        });
    }

    // A mouse drag or resize of a maximized window ends its maximized state;
    // it keeps the size it has.
    void onDragMotion() {
        const auto& DC = g_layoutManager->dragController();
        if (!DC->dragThresholdReached())
            return;
        const auto TARGET  = DC->target();
        const auto DRAGGED = TARGET ? TARGET->window() : nullptr;
        if (!DRAGGED)
            return;
        std::erase_if(s_zoomed, [&](const SZoom& z) {
            const auto W = z.window.lock();
            if (!W || W != DRAGGED)
                return false;
            setSavedMax(W, false);
            return true;
        });
    }

    // After a reload nothing is known to be maximized: windows saved as
    // maximized that still fill the work area are taken up again, going back
    // to their saved spot when un-maximized.
    void adoptZoomed() {
        for (const auto& w : Desktop::windowState()->windows()) {
            if (!eligible(w))
                continue;
            const auto IT = s_saved.find(classOf(w));
            if (IT == s_saved.end() || !IT->second.max)
                continue;
            const auto& e    = IT->second;
            const auto  AREA = workArea(w);
            const auto  POS  = w->layoutTarget()->position();
            if (!sameBox(POS, AREA) && !(std::abs(POS.w - e.zw) <= 2 && std::abs(POS.h - e.zh) <= 2))
                continue;
            const auto  MB = w->m_workspace->m_monitor->logicalBox();
            s_zoomed.push_back({.window = w, .before = CBox{MB.x + e.x, MB.y + e.y, (double)e.w, (double)e.h}, .area = AREA});
            s_owner[classOf(w)] = w;
        }
    }

    // The hook on CWindow::commitWindow. On a window's first commit Hyprland
    // tells a floating window to pick its own size. An app then draws its
    // own default size first, and some (Chrome) go back to it after being
    // resized to their spot. Ask for the remembered size right away instead:
    // the maximized size, or the spot's size.
    using FCommitWindow = void (*)(Desktop::View::CWindow*, bool);
    CFunctionHook* s_commitHook = nullptr;

    void hkCommitWindow(Desktop::View::CWindow* self, bool initialCommit) {
        ((FCommitWindow)s_commitHook->m_original)(self, initialCommit);
        if (!initialCommit || !self || !self->backend().valid() || self->backend().parent())
            return;
        const auto W = self->m_self.lock();
        if (!W)
            return;
        // Its workspace and float rules are not settled yet. Hyprland itself
        // sends a tiled size when its layout predicts one; then it will tile,
        // and is left alone.
        if (!self->m_ruleApplicator->static_.floating.value_or(false)) {
            const auto PRED = g_layoutManager->predictSizeForNewTiledTarget();
            if (PRED && PRED->x > 0 && PRED->y > 0)
                return;
        }
        const auto CLS = classOf(W);
        if (skippedClass(CLS))
            return;
        const auto IT = s_saved.find(CLS);
        if (IT == s_saved.end() || otherFloatingOfClass(W, CLS))
            return;
        // No monitor is chosen yet either: it opens on the focused one.
        auto MON = self->m_monitor.lock();
        if (!MON)
            MON = Desktop::focusState()->monitor();
        if (!MON || !MON->m_activeWorkspace)
            return;
        const auto& e  = IT->second;
        const auto  WA = MON->m_activeWorkspace->space()->workArea(true);
        Vector2D    size;
        if (e.max) {
            size = {(double)e.zw, (double)e.zh};
            if (size.x < 1 || size.y < 1)
                size = WA.size();
        } else
            size = {std::min<double>(e.w, WA.w), std::min<double>(e.h, WA.h)};
        self->backend().configure(CBox{{}, size}, MON);
    }

    void sampleAll() {
        holdZoomed();
        // Forget owners whose window is gone, so another window of that app can own it.
        std::erase_if(s_owner, [](const auto& kv) { return !kv.second || !kv.second->mapped(); });
        for (const auto& w : Desktop::windowState()->windows())
            record(w);
        flush();
    }

    // ---- restoring ----

    // Puts w on its app's saved spot. On open (reopen = true) it is skipped
    // when another window of the app is already floating, and a window closed
    // maximized is maximized again.
    void restore(const PHLWINDOW& w, bool reopen = true) {
        if (!eligible(w))
            return;
        const auto CLS = classOf(w);
        const auto IT  = s_saved.find(CLS);
        if (IT == s_saved.end() || (reopen && otherFloatingOfClass(w, CLS)))
            return;
        const auto& e = IT->second;

        // Stay on the monitor the window opened on: the one being worked on.
        const auto MON = w->m_workspace->m_monitor.lock();
        const auto MB  = MON->logicalBox();
        // Only the area clear of bars counts, and the titlebar must fit too.
        const auto U   = MON->logicalBoxMinusReserved();
        const auto D   = g_pDecorationPositioner->getWindowDecorationReserved(w);
        const double UX = U.x - MB.x + D.topLeft.x, UY = U.y - MB.y + D.topLeft.y;
        const double UW = std::max(1.0, U.w - D.topLeft.x - D.bottomRight.x), UH = std::max(1.0, U.h - D.topLeft.y - D.bottomRight.y);

        const double W = std::max(100.0, std::min<double>(e.w, UW));
        const double H = std::max(80.0, std::min<double>(e.h, UH));
        double       x = e.x, y = e.y;

        if (e.monitor != MON->m_name) {
            // Saved on another monitor: keep the same place proportionally.
            double sx = 0, sy = 0, sw = e.mw > 0 ? e.mw : UW, sh = e.mh > 0 ? e.mh : UH;
            if (const auto SRC = monitorNamed(e.monitor); SRC) {
                const auto SB = SRC->logicalBox(), SU = SRC->logicalBoxMinusReserved();
                sx = SU.x - SB.x, sy = SU.y - SB.y, sw = SU.w, sh = SU.h;
            }
            const double FX = (e.x - sx) / std::max(1.0, sw - e.w);
            const double FY = (e.y - sy) / std::max(1.0, sh - e.h);
            x               = UX + std::round(FX * (UW - W));
            y               = UY + std::round(FY * (UH - H));
        }
        x = std::clamp(x, UX, std::max(UX, UX + UW - W));
        y = std::clamp(y, UY, std::max(UY, UY + UH - H));

        const CBox BOX{MB.x + x, MB.y + y, W, H};
        s_owner[CLS] = w;

        // Reopened maximized: straight to the maximized box, with the saved
        // spot to go back to. Not via the spot: the app would draw that size
        // first and then grow. The box comes from the saved maximized size:
        // decorations are not final yet while the window opens (Omarchy's
        // rules drop the titlebar of self-framed browsers only after), so
        // they cannot be measured now. Borders are taken as even, and the
        // titlebar as on top.
        if (reopen && e.max) {
            std::optional<CBox> area;
            const auto          WA = w->m_workspace->space()->workArea(true);
            if (e.zw > 0 && e.zh > 0 && e.zw <= WA.w && e.zh <= WA.h) {
                const double SIDE = (WA.w - e.zw) / 2.0;
                area              = CBox{WA.x + SIDE, WA.y + (WA.h - e.zh) - SIDE, (double)e.zw, (double)e.zh};
            }
            zoom(w, BOX, area);
            return;
        }

        w->layoutTarget()->setPositionGlobal(BOX);
        std::erase_if(s_settling, [&](const SSettle& s) { return !s.window || s.window.lock() == w; });

        s_settling.push_back({.window = w, .box = BOX, .until = std::chrono::steady_clock::now() + SETTLE_FOR});
        s_settleTimer->updateTimeout(SETTLE_CHECK);
    }

    // Put windows that moved off their restored spot back, unless the user is
    // dragging them or they stopped being a plain floating window.
    void settle() {
        const auto NOW = std::chrono::steady_clock::now();
        holdZoomed();
        std::erase_if(s_settling, [&](SSettle& s) {
            const auto W = s.window.lock();
            if (!W || NOW >= s.until || !eligible(W))
                return true;
            if (zoomOf(W))
                return false; // held by holdZoomed above
            const auto TARGET = W->layoutTarget();
            const auto DT     = g_layoutManager->dragController()->target();
            if (DT && DT->window() == W)
                return true; // the user took it
            const auto BOX     = TARGET->position();
            const bool MOVED   = std::abs(BOX.x - s.box.x) > 1 || std::abs(BOX.y - s.box.y) > 1;
            const bool RESIZED = std::abs(BOX.w - s.box.w) > 1 || std::abs(BOX.h - s.box.h) > 1;
            if (RESIZED && s.resizes < SETTLE_RESIZES) {
                s.resizes++;
                TARGET->setPositionGlobal(s.box);
            } else if (MOVED)
                TARGET->setPositionGlobal(CBox{s.box.x, s.box.y, BOX.w, BOX.h});
            return false;
        });
        if (!s_settling.empty())
            s_settleTimer->updateTimeout(SETTLE_CHECK);
    }

    // ---- hyprctl floatmemory ----

    IPC::Socket1::SResponse floatmemoryCmd(const IPC::Socket1::SRequest&) {
        std::string out = std::format("state: {}\n", statePath());
        for (const auto& [cls, e] : s_saved) {
            const auto OWNER = s_owner.contains(cls) && s_owner[cls] ? std::format(" (tracking 0x{:x})", (uintptr_t)s_owner[cls].get()) : "";
            out += std::format("{}: {}x{} at {},{} on {}{}{}\n", cls, e.w, e.h, e.x, e.y, e.monitor, e.max ? " maximized" : "", OWNER);
        }
        return IPC::Socket1::SResponse(out);
    }
}

// tools/load.sh passes the build id (Hyprland commit + source hash) so it can
// tell which build is loaded, and find its file to unload it.
#ifndef FLOAT_MEMORY_BUILD
#define FLOAT_MEMORY_BUILD "dev"
#endif

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("float-memory: built for a different Hyprland version; rebuild it");

    load();

    auto& ev = Event::bus()->m_events.window;
    // Fires inside the map, after the layout placed the window (and Omarchy's
    // size/move rules ran), before the open animation and the first frame.
    s_open = ev.open.listen([](PHLWINDOW w) {
        restore(w);
    });
    // By now the window's rules and decorations are final: a window opened
    // maximized gets the box they call for, if it differs.
    s_openLate = ev.openLate.listen([](PHLWINDOW w) {
        for (auto& z : s_zoomed) {
            if (z.window.lock() != w)
                continue;
            const auto AREA = workArea(w);
            if (!sameBox(AREA, z.area)) {
                z.area = AREA;
                w->layoutTarget()->setPositionGlobal(AREA);
                setSavedZoomSize(w, AREA);
                for (auto& st : s_settling) {
                    if (st.window.lock() == w)
                        st.box = AREA;
                }
            }
            return;
        }
    });
    // A window made floating later (Super+T) goes back to its app's spot too.
    s_floating = ev.floating.listen([](PHLWINDOW w) {
        if (w && w->isFloating())
            restore(w);
    });
    // Catch the last spot before it goes, then let the next window own it.
    s_close = ev.close.listen([](PHLWINDOW w) {
        record(w);
        const auto CLS = w ? classOf(w) : "";
        if (s_owner.contains(CLS) && s_owner[CLS].lock() == w)
            s_owner.erase(CLS);
        flush();
    });
    // Un-maximized: Hyprland would center it; go back to the remembered spot,
    // which is the one from before it was maximized.
    s_fullscreen = ev.fullscreen.listen([](PHLWINDOW w) {
        if (!w || !eligible(w))
            return;
        // Back from real fullscreen to a filled work area: keep it filled.
        for (const auto& z : s_zoomed) {
            if (z.window.lock() == w) {
                const auto AREA = workArea(w);
                for (auto& zz : s_zoomed) {
                    if (zz.window.lock() == w)
                        zz.area = AREA;
                }
                w->layoutTarget()->setPositionGlobal(AREA);
                return;
            }
        }
        const auto CLS = classOf(w);
        if (!s_owner.contains(CLS) || s_owner[CLS].lock() != w)
            return;
        if (auto it = s_saved.find(CLS); it != s_saved.end()) {
            if (it->second.max) {
                it->second.max = false;
                s_dirty        = true;
            }
            restore(w, false);
        }
    });
    s_exit = Event::bus()->m_events.exit.listen([] { sampleAll(); });
    s_drag = g_layoutManager->dragController()->m_events.motion.listen([] { onDragMotion(); });
    s_button = Event::bus()->m_events.input.mouse.button.listen([](const IPointer::SButtonEvent& e, Event::SCallbackInfo&) { onButton(e); });

    adoptZoomed();

    s_timer = makeShared<CEventLoopTimer>(SAMPLE_EVERY, [](SP<CEventLoopTimer> self, void*) {
        sampleAll();
        self->updateTimeout(SAMPLE_EVERY);
    }, nullptr);
    g_pEventLoopManager->addTimer(s_timer);

    // Disarmed until a restore arms it.
    s_settleTimer = makeShared<CEventLoopTimer>(std::nullopt, [](SP<CEventLoopTimer>, void*) { settle(); }, nullptr);
    g_pEventLoopManager->addTimer(s_settleTimer);

    for (const auto& fn : HyprlandAPI::findFunctionsByName(handle, "setFullscreenMode")) {
        if (!fn.demangled.contains("CFullscreenController::setFullscreenMode"))
            continue;
        s_fsHook = HyprlandAPI::createFunctionHook(handle, fn.address, (void*)&hkSetFullscreenMode);
        break;
    }
    for (const auto& fn : HyprlandAPI::findFunctionsByName(handle, "commitWindow")) {
        if (!fn.demangled.contains("CWindow::commitWindow"))
            continue;
        s_commitHook = HyprlandAPI::createFunctionHook(handle, fn.address, (void*)&hkCommitWindow);
        break;
    }
    if (s_commitHook && !s_commitHook->hook())
        s_commitHook = nullptr;

    if (!s_fsHook || !s_fsHook->hook())
        HyprlandAPI::addNotification(handle, "[float-memory] could not hook maximize; floating windows maximize the usual way", CHyprColor{1.0, 0.6, 0.2, 1.0}, 6000);

    s_cmd = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "floatmemory", .handler = floatmemoryCmd});

    return {"float-memory", "Remember floating window size and position per app", "thecalamityjoe87", "1.2.2+" FLOAT_MEMORY_BUILD};
}

APICALL EXPORT void PLUGIN_EXIT() {
    sampleAll();
    if (s_timer) {
        g_pEventLoopManager->removeTimer(s_timer);
        s_timer.reset();
    }
    if (s_settleTimer) {
        g_pEventLoopManager->removeTimer(s_settleTimer);
        s_settleTimer.reset();
    }
    s_settling.clear();
    s_zoomed.clear();
    s_fsHook     = nullptr; // Hyprland removes a plugin's hooks when it unloads
    s_commitHook = nullptr;
    s_open.reset();
    s_openLate.reset();
    s_floating.reset();
    s_fullscreen.reset();
    s_close.reset();
    s_exit.reset();
    s_drag.reset();
    s_button.reset();
    s_refocus.reset();
}
