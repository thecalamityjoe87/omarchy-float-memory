import QtQuick
import Quickshell
import Quickshell.Io
import qs.Commons as Commons

// Float Memory service. The window handling itself happens inside Hyprland, in
// the add-on built from hypr-plugin/float-memory.cpp: that is what lets a window
// open at its remembered spot instead of opening and then jumping there. This
// service only builds that add-on for the running Hyprland when needed and
// loads it, once per shell start, and unloads it when the plugin is disabled
// or removed. It runs nothing in the background in between.
Item {
  id: root

  property var shell: null
  property var manifest: null

  readonly property string loader: Qt.resolvedUrl("tools/load.sh").toString().replace(/^file:\/\//, "")
  property string lastLine: ""

  Commons.Translations { id: strings; directory: Qt.resolvedUrl("i18n") }

  function notify(key) {
    Quickshell.execDetached(["omarchy-notification-send", "-u", "normal", "-g", "\u{F05B2}",
      strings.t("title"), strings.t(key)])
  }

  Process {
    id: load
    command: [root.loader, "load"]
    running: true
    stdout: SplitParser {
      onRead: function(line) {
        root.lastLine = line
        console.log(line)
      }
    }
    stderr: SplitParser {
      onRead: function(line) { console.warn("float-memory:", line) }
    }
    onExited: function(exitCode) {
      if (exitCode === 2) root.notify("error.tools")
      else if (exitCode === 3) root.notify("error.restart")
      else if (exitCode === 4) root.notify("error.build")
      else if (exitCode !== 0) root.notify("error.load")
    }
  }

  Component.onDestruction: Quickshell.execDetached([root.loader, "unload"])
}
