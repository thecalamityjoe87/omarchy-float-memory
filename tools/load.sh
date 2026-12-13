#!/usr/bin/env bash
# Build (if needed) and load the float-memory Hyprland add-on, or unload it.
#
#   load.sh load     build for the running Hyprland and load it (default)
#   load.sh unload   unload it
#   load.sh status   print what is loaded
#
# Builds are cached in ~/.local/share/float-memory/, named after the running
# Hyprland commit and a hash of the source. A Hyprland update or a plugin
# update therefore gets a fresh build under a new file name, which also avoids
# Hyprland reusing a previously loaded file of the same name.
#
# Exit codes: 0 ok, 2 missing build tools, 3 Hyprland updated but not yet
# restarted (headers and running compositor differ), 4 build failed, 5 load failed.
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
src="$here/hypr-plugin/float-memory.cpp"
out_dir="${XDG_DATA_HOME:-$HOME/.local/share}/float-memory"
action="${1:-load}"

log() { printf 'float-memory: %s\n' "$*"; }

running_json=$(hyprctl version -j 2>/dev/null) || { log "Hyprland is not running"; exit 5; }
hypr_commit=$(jq -r '.commit // empty' <<<"$running_json")
hypr_version=$(jq -r '.version // empty' <<<"$running_json")
[[ -n $hypr_commit ]] || { log "could not read the Hyprland version"; exit 5; }

src_hash=$(sha256sum "$src" | cut -c1-12)
build_id="${hypr_commit:0:12}-$src_hash"
so="$out_dir/float-memory-$build_id.so"

# The build id of the float-memory add-on currently loaded, if any.
loaded_build() {
  hyprctl plugin list -j 2>/dev/null |
    jq -r '.[]? | select(.name == "float-memory") | .version | sub("^[^+]*\\+"; "")' | head -n1
}

unload_loaded() {
  local id
  id=$(loaded_build)
  [[ -n $id ]] || return 0
  local path="$out_dir/float-memory-$id.so"
  if hyprctl plugin unload "$path" >/dev/null 2>&1; then
    log "unloaded $id"
  else
    log "could not unload $id (loaded from somewhere else?)"
  fi
}

case "$action" in
  status)
    id=$(loaded_build)
    if [[ -n $id ]]; then
      log "loaded: $id"
      [[ $id == "$build_id" ]] || log "current build would be: $build_id"
    else
      log "not loaded"
    fi
    exit 0
    ;;
  unload)
    unload_loaded
    exit 0
    ;;
  load) ;;
  *)
    log "usage: load.sh [load|unload|status]"
    exit 1
    ;;
esac

# One loader at a time (a shell restart can overlap the previous one's exit).
lock_dir="${XDG_RUNTIME_DIR:-/tmp}/float-memory"
mkdir -p -m 700 "$lock_dir"
exec 9>"$lock_dir/lock"
flock -w 120 9 || { log "another load is still running"; exit 5; }

current=$(loaded_build)
if [[ $current == "$build_id" ]]; then
  log "already loaded ($build_id)"
  exit 0
fi

if [[ ! -f $so ]]; then
  for tool in g++ pkg-config; do
    command -v "$tool" >/dev/null || { log "missing $tool (install base-devel)"; exit 2; }
  done
  pkg-config --exists hyprland pixman-1 libdrm || { log "missing Hyprland headers (pkg-config hyprland)"; exit 2; }

  header_version=$(pkg-config --modversion hyprland)
  if [[ $header_version != "$hypr_version" ]]; then
    log "Hyprland $header_version is installed but $hypr_version is running; log out and back in"
    exit 3
  fi

  mkdir -p "$out_dir"
  tmp="$out_dir/.build-$build_id.so"
  log "building for Hyprland $hypr_version ($build_id)"
  # shellcheck disable=SC2046  # pkg-config prints several flags
  if ! nice -n 10 g++ -shared -fPIC -std=c++2b -O2 \
      -DFLOAT_MEMORY_BUILD="\"$build_id\"" \
      $(pkg-config --cflags pixman-1 libdrm hyprland) \
      "$src" -o "$tmp"; then
    rm -f "$tmp"
    log "build failed"
    exit 4
  fi
  mv -f "$tmp" "$so"
fi

# Swap out an older build (Hyprland or plugin update) before loading this one.
[[ -n $current ]] && unload_loaded

result=$(hyprctl plugin load "$so" 2>&1)
if [[ $(loaded_build) != "$build_id" ]]; then
  log "load failed: $result"
  exit 5
fi
log "loaded $build_id"

# Drop builds for other Hyprland versions or older sources.
find "$out_dir" -maxdepth 1 -name 'float-memory-*.so' ! -name "float-memory-$build_id.so" -delete 2>/dev/null
exit 0
