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
// State: ~/.local/state/float-memory/positions.json. On first run, positions
// saved by the older hypr-float-memory script (~/.local/state/omarchy/
// float-positions.json, same format) are read in.
// `hyprctl floatmemory` prints what is remembered.
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowBackend.hpp>
#include <hyprland/src/desktop/view/window/WindowMetadata.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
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
    // --force-device-scale-factor does), after the restore already ran. For a
    // short while after a restore, put such a window back.
    constexpr auto SETTLE_CHECK = std::chrono::milliseconds(50);
    constexpr auto SETTLE_FOR   = std::chrono::milliseconds(1500);

    struct SEntry {
        std::string monitor;
        int         mw = 0, mh = 0, x = 0, y = 0, w = 0, h = 0;
        bool        max = false; // closed maximized; x/y/w/h stay the spot from before
        bool        operator==(const SEntry&) const = default;
    };

    std::map<std::string, SEntry>       s_saved;
    std::map<std::string, PHLWINDOWREF> s_owner; // class -> window whose spot is kept
    bool                                s_dirty = false;

    struct SSettle {
        PHLWINDOWREF                          window;
        CBox                                  box;
        std::chrono::steady_clock::time_point until;
    };
    std::vector<SSettle>                s_settling;

    SP<CEventLoopTimer>                 s_timer, s_settleTimer;
    CHyprSignalListener                 s_open, s_floating, s_fullscreen, s_close, s_exit;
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
            out += std::format("{}\n {}: {{\n  \"h\": {},\n  \"max\": {},\n  \"mh\": {},\n  \"monitor\": {},\n  \"mw\": {},\n  \"w\": {},\n  \"x\": {},\n  \"y\": {}\n }}",
                               first ? "" : ",", quote(cls), e.h, e.max ? 1 : 0, e.mh, quote(e.monitor), e.mw, e.w, e.x, e.y);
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
        if (it == s_saved.end() || it->second != e) {
            s_saved[CLS] = e;
            s_dirty      = true;
        }
    }

    void sampleAll() {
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
        w->layoutTarget()->setPositionGlobal(BOX);
        s_owner[CLS] = w;

        std::erase_if(s_settling, [&](const SSettle& s) { return !s.window || s.window.lock() == w; });

        // Its spot underneath is set first, so un-maximizing goes back to it.
        if (reopen && e.max) {
            Fullscreen::controller()->setFullscreenMode(w, Fullscreen::FSMODE_MAXIMIZED);
            return;
        }

        s_settling.push_back({.window = w, .box = BOX, .until = std::chrono::steady_clock::now() + SETTLE_FOR});
        s_settleTimer->updateTimeout(SETTLE_CHECK);
    }

    // Put windows that moved off their restored spot back, unless the user is
    // dragging them or they stopped being a plain floating window.
    void settle() {
        const auto NOW = std::chrono::steady_clock::now();
        std::erase_if(s_settling, [&](const SSettle& s) {
            const auto W = s.window.lock();
            if (!W || NOW >= s.until || !eligible(W))
                return true;
            const auto TARGET = W->layoutTarget();
            if (g_layoutManager->dragController()->target() == TARGET)
                return true;
            const auto BOX = TARGET->position();
            if (std::abs(BOX.x - s.box.x) > 1 || std::abs(BOX.y - s.box.y) > 1)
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
            out += std::format("{}: {}x{} at {},{} on {}{}\n", cls, e.w, e.h, e.x, e.y, e.monitor, OWNER);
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

    s_timer = makeShared<CEventLoopTimer>(SAMPLE_EVERY, [](SP<CEventLoopTimer> self, void*) {
        sampleAll();
        self->updateTimeout(SAMPLE_EVERY);
    }, nullptr);
    g_pEventLoopManager->addTimer(s_timer);

    // Disarmed until a restore arms it.
    s_settleTimer = makeShared<CEventLoopTimer>(std::nullopt, [](SP<CEventLoopTimer>, void*) { settle(); }, nullptr);
    g_pEventLoopManager->addTimer(s_settleTimer);

    s_cmd = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "floatmemory", .handler = floatmemoryCmd});

    return {"float-memory", "Remember floating window size and position per app", "thecalamityjoe87", "1.1.0+" FLOAT_MEMORY_BUILD};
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
    s_open.reset();
    s_floating.reset();
    s_fullscreen.reset();
    s_close.reset();
    s_exit.reset();
}
