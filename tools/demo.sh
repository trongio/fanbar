#!/usr/bin/env bash
# demo.sh OUTDIR: screenshots and a GIF of the extension without touching hardware.
# Starts a private D-Bus session, a headless gnome-shell with its own config/data dirs,
# fanbard on the session bus against a mock sysfs tree and a fake NVML library.
# Nothing here writes to /sys, the real GPU, or the user's GNOME settings.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
out=$(readlink -f "${1:?usage: tools/demo.sh OUTDIR}")
mkdir -p "$out"
rm -f "$out"/frame-*.png "$out/done"

if [[ ${FANBAR_DEMO_INNER:-} != 1 ]]; then
	make -C "$here" --no-print-directory build/fanbard build/fakenvml/libnvidia-ml.so.1 pack >/dev/null
	exec env FANBAR_DEMO_INNER=1 dbus-run-session -- "$0" "$out"
fi

tmp=$(mktemp -d)
shell_pid='' daemon_pid='' chip_pid=''
trap 'kill $shell_pid $daemon_pid $chip_pid 2>/dev/null || true; wait 2>/dev/null; fusermount -uz "$tmp/run/gvfs" 2>/dev/null; fusermount -uz "$tmp/run/doc" 2>/dev/null; rm -rf "$tmp" 2>/dev/null || true' EXIT
export XDG_CONFIG_HOME=$tmp/config XDG_DATA_HOME=$tmp/data XDG_CACHE_HOME=$tmp/cache
export XDG_RUNTIME_DIR=$tmp/run XDG_STATE_HOME=$tmp/state
mkdir -p "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR" "$XDG_STATE_HOME"
chmod 700 "$XDG_RUNTIME_DIR"
export FANBAR_BUS=session FANBAR_DEMO_OUT=$out FAKE_NVML_DIR=$tmp/nvml
mkdir -p "$FAKE_NVML_DIR"
echo 58 >"$FAKE_NVML_DIR/temp"

ext=$XDG_DATA_HOME/gnome-shell/extensions
mkdir -p "$ext/fanbar@trongio.github.io" "$ext/demo-helper@fanbar"
unzip -qo "$here/build/fanbar@trongio.github.io.shell-extension.zip" -d "$ext/fanbar@trongio.github.io"
glib-compile-schemas "$ext/fanbar@trongio.github.io/schemas"
cp "$here"/tools/demo-helper/* "$ext/demo-helper@fanbar/"

# Private keyfile settings backend: the user's dconf database is never opened.
export GSETTINGS_BACKEND=keyfile
mkdir -p "$XDG_CONFIG_HOME/glib-2.0/settings"
cat >"$XDG_CONFIG_HOME/glib-2.0/settings/keyfile" <<'EOF'
[org/gnome/shell]
enabled-extensions=['fanbar@trongio.github.io', 'demo-helper@fanbar']
disable-user-extensions=false
welcome-dialog-last-shown-version='99'

[org/gnome/shell/extensions/fanbar]
show-readings=true

[org/gnome/desktop/interface]
color-scheme='prefer-dark'
enable-animations=false
EOF
"$here/tools/mock-sysfs.sh" "$tmp/sys"
LD_LIBRARY_PATH=$here/build/fakenvml "$here/build/fanbard" --session \
	--sysfs-root "$tmp/sys" --state-dir "$tmp/state/fanbar" --config "$tmp/none.conf" \
	--pc-quiet-dir "$tmp/none" >"$out/daemon.log" 2>&1 &
daemon_pid=$!
"$here/tools/mock-chip.sh" "$tmp/sys" &
chip_pid=$!

export WAYLAND_DISPLAY=wayland-fanbar-demo ADW_DEBUG_COLOR_SCHEME=prefer-dark
dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR XDG_DATA_HOME \
	XDG_CONFIG_HOME XDG_CACHE_HOME FANBAR_BUS GSETTINGS_BACKEND ADW_DEBUG_COLOR_SCHEME
env -u DISPLAY gnome-shell --headless --wayland --no-x11 --virtual-monitor 1440x960 \
	--wayland-display "$WAYLAND_DISPLAY" >"$out/shell.log" 2>&1 &
shell_pid=$!

for _ in $(seq 120); do
	[[ -f $out/done ]] && break
	kill -0 $shell_pid 2>/dev/null || break
	sleep 1
done
echo "demo: $(cat "$out/done" 2>/dev/null || echo timeout)"

if ls "$out"/frame-*.png >/dev/null 2>&1 && command -v ffmpeg >/dev/null; then
	ffmpeg -loglevel error -y -framerate 0.8 -i "$out/frame-%d.png" \
		-vf "scale=iw:-1:flags=lanczos,split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse" \
		-loop 0 "$out/menu.gif"
fi
