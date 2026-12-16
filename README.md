# Float Memory

Floating windows reopen where you left them. For each app, Float Memory remembers
the size and position of its floating window and puts it back the next time that
app opens one.

Unlike scripts that watch Hyprland's event socket and move a window after it has
appeared, Float Memory applies the remembered geometry **inside Hyprland, while
the window is being mapped**, before its first frame and before the open
animation. The window simply appears in the right place, with no jump.

## How it behaves

- One remembered spot per app (window class), taken from the app's first
  floating window, so dialogs it opens later don't overwrite the main window's spot.
- A window is restored when it opens, or is made floating (Super + T), and no
  other floating window of that app is already open.
- Maximizing a floating window (titlebar button, double click, Super + Alt + F)
  fills the screen but keeps it an ordinary floating window, so opening another
  window no longer un-maximizes it: the new one simply opens on top. Maximizing
  again puts it back where it was. It sits below the bar with its titlebar
  showing. Dragging or resizing it with the mouse ends the maximized state; an
  app moving its own window is put back. An app reopened maximized is asked for
  its maximized size before it draws, so it opens full size instead of growing. Hyprland's own maximize is a fullscreen mode that covers floating
  windows, which is why Omarchy un-maximizes it whenever a window opens.
- A window closed maximized opens maximized again, and un-maximizing it puts it
  back on its remembered spot instead of the center.
- A window is asked for its remembered size before it first draws, so it does
  not open at its own default size and then jump.
- Apps that move or resize their own window just after it opens (Chromium run
  with `--force-device-scale-factor` moves it; Chrome shrinks back to its own
  remembered size once its session is restored) are put back on their spot
  for a few seconds, unless you drag the window yourself.
- It stays on the monitor it opened on. A spot saved on another monitor is
  scaled across proportionally, and the window and its titlebar are kept clear
  of the bar.
- Left alone: child dialogs and modals, file pickers and portal dialogs,
  Quickshell surfaces, windows on special workspaces (minimized, drop-down
  console), and fullscreen windows (maximized ones are remembered).
- Clicking the title bar of the last window you used gives it the keyboard back
  when a panel or the desktop has it. Hyprland alone only does that for a click
  inside the window.
- Positions are saved when a window closes and checked every 2 seconds while it
  is open, so a crash or logout loses at most a couple of seconds.

Works on tiled workspaces for windows that float, and on Omarchy's floating
workspaces, where it overrides the default centered spot for apps it knows.

## Install

```bash
omarchy plugin add https://github.com/thecalamityjoe87/omarchy-float-memory --enable
```

On first start the plugin compiles its small Hyprland add-on for the Hyprland
version you are running (a few seconds to half a minute) and loads it. After that
it just loads the cached build.

## Requirements

- Omarchy 4.6 or newer, with Hyprland 0.57 (tested on Omarchy 4.6.1, Hyprland
  0.57.2). The add-on uses Hyprland's internal plugin API, which can change
  between Hyprland releases; if a future release breaks the build you get a
  "failed to build" notification and windows simply open in their default spot
  until the plugin is updated.
- `g++`, `pkg-config` and the Hyprland headers, to build the add-on on your
  machine. The headers come with the `hyprland` package; the compiler with
  `base-devel`:

  ```bash
  sudo pacman -S --needed base-devel
  ```

- `jq` (installed on Omarchy by default).

## What it runs on your system

Be aware of this before installing:

- **It compiles and loads native code into Hyprland.** `tools/load.sh` builds
  `hypr-plugin/float-memory.cpp` with `g++` into
  `~/.local/share/float-memory/float-memory-<hyprland-commit>-<source-hash>.so`
  and loads it with `hyprctl plugin load`. No prebuilt binaries are shipped, and
  nothing is downloaded. Like any Hyprland plugin, it runs inside the compositor.
- It hooks two Hyprland functions: `CFullscreenController::setFullscreenMode`,
  to turn maximize requests for floating windows into the fill-the-screen
  maximize above, and `CWindow::commitWindow`, to send a reopening window its
  remembered size before its first frame. Everything else is passed through unchanged. If the hook
  cannot be installed you get a notification and maximize works as usual.
- No `sudo`, no systemd units, and no changes to your Hyprland or Omarchy config.
- It writes only `~/.local/state/float-memory/positions.json` (remembered spots),
  the build cache above, and a lock file in `$XDG_RUNTIME_DIR/float-memory/`.

## Usage

There is nothing to configure: move and resize floating windows as usual.

```bash
hyprctl floatmemory                                                   # what is remembered
~/.config/omarchy/plugins/thecalamityjoe87.float-memory/tools/load.sh status
```

To forget one app's spot, remove its entry from
`~/.local/state/float-memory/positions.json` (or delete the file) and turn the
plugin off and on again.

## After a Hyprland update

Nothing to do. The update takes effect when you next log in, and the plugin then
builds a fresh add-on for the new version and removes the old build. Until you
log out, the running Hyprland keeps the old add-on; if the shell is restarted in
between, you get a notification asking you to log out and back in.

## Disable or remove

```bash
omarchy plugin disable thecalamityjoe87.float-memory   # unloads the add-on
omarchy plugin remove thecalamityjoe87.float-memory
rm -rf ~/.local/share/float-memory ~/.local/state/float-memory
```

## Migrating from the hypr-float-memory script

If `~/.local/state/omarchy/float-positions.json` exists from that script, its
positions are read in on first start. Stop and remove the script's service so the
two don't fight:

```bash
systemctl --user disable --now hypr-float-memory.service
```

## Troubleshooting

| Problem | Fix |
|---|---|
| Windows open in the default spot | `load.sh status` should say `loaded`. If not, run `load.sh load` to see why. |
| "Install base-devel" notification | `sudo pacman -S --needed base-devel`, then `omarchy restart shell`. |
| "Log out and back in" notification | Hyprland was updated but is still running the old version. |
| An app's dialogs open in the main window's spot | Please open an issue with the output of `hyprctl clients` for that dialog. |

## License

MIT
