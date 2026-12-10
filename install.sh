#!/usr/bin/env bash
# fanbar installer.
#
#   sudo ./install.sh             build (as you), install daemon + polkit + D-Bus policy +
#                                 systemd unit, start it, and install the GNOME extension
#                                 for the user who ran sudo
#   sudo ./install.sh uninstall   stop the daemon (fans go back to BIOS / driver auto),
#                                 remove everything except the saved BIOS settings
#   sudo ./install.sh purge       uninstall and also delete /var/lib/fanbar and /etc/fanbar
set -euo pipefail

UUID=fanbar@trongio.github.io
BIN=/usr/local/libexec/fanbard
UNIT=/etc/systemd/system/fanbard.service
DBUS_CONF=/usr/share/dbus-1/system.d/io.github.trongio.Fanbar.conf
POLKIT=/usr/share/polkit-1/actions/io.github.trongio.fanbar.policy
CONF=/etc/fanbar/fanbar.conf
STATE=/var/lib/fanbar

cd "$(dirname "$(readlink -f "$0")")"

log() { printf '\033[1m[fanbar]\033[0m %s\n' "$*"; }
die() {
	printf '[fanbar] error: %s\n' "$*" >&2
	exit 1
}

[[ $EUID -eq 0 ]] || die "run with sudo: sudo ./install.sh ${1:-}"

as_user() {
	if [[ -n ${SUDO_USER:-} && $SUDO_USER != root ]]; then
		sudo -u "$SUDO_USER" -H -- "$@"
	else
		"$@"
	fi
}

user_home() {
	[[ -n ${SUDO_USER:-} && $SUDO_USER != root ]] || return 1
	getent passwd "$SUDO_USER" | cut -d: -f6
}

install_extension() {
	local home dest
	home=$(user_home) || {
		log "not run through sudo: install the extension yourself with 'make install-extension'"
		return 0
	}
	as_user make --no-print-directory pack >/dev/null
	dest=$home/.local/share/gnome-shell/extensions/$UUID
	as_user rm -rf "$dest"
	as_user mkdir -p "$dest"
	as_user unzip -qo "build/$UUID.shell-extension.zip" -d "$dest"
	if [[ -d $dest/schemas ]] && ! [[ -f $dest/schemas/gschemas.compiled ]]; then
		as_user glib-compile-schemas "$dest/schemas"
	fi
	log "extension installed in $dest"
}

do_install() {
	command -v pkg-config >/dev/null || die "pkg-config missing (sudo apt install pkg-config)"
	pkg-config --exists gio-2.0 || die "GLib headers missing (sudo apt install libglib2.0-dev)"
	log "building the daemon as ${SUDO_USER:-root}"
	as_user make --no-print-directory -j4 build/fanbard

	log "installing files"
	install -Dm755 build/fanbard "$BIN"
	install -Dm644 data/fanbard.service "$UNIT"
	install -Dm644 data/io.github.trongio.Fanbar.conf "$DBUS_CONF"
	install -Dm644 data/io.github.trongio.fanbar.policy "$POLKIT"
	if [[ -f $CONF ]]; then
		log "keeping existing $CONF"
	else
		install -Dm644 data/fanbar.conf "$CONF"
	fi
	# Super I/O drivers must load at boot for the chip's fans to show up.
	local mods=()
	for m in nct6775 it87; do
		lsmod | grep -q "^$m " && mods+=("$m")
	done
	((${#mods[@]})) && printf '%s\n' "${mods[@]}" >/etc/modules-load.d/fanbar.conf

	systemctl daemon-reload
	systemctl reload dbus.service 2>/dev/null || systemctl reload dbus-broker.service 2>/dev/null || true
	systemctl enable fanbard.service >/dev/null
	systemctl restart fanbard.service
	sleep 1
	if systemctl is-active --quiet fanbard.service; then
		log "daemon running"
	else
		journalctl -u fanbard.service -n 30 --no-pager || true
		die "daemon failed to start (log above). Fans are on BIOS / driver settings."
	fi
	"$BIN" --list || true

	install_extension

	if systemctl is-enabled --quiet pc-quiet.service 2>/dev/null; then
		cat <<'EOF'

[fanbar] pc-quiet.service is enabled. fanbar imported its BIOS backups (so "Auto" is the
         real BIOS curve) and starts in the Quiet profile, which matches pc-quiet's curve.
         pc-quiet still reprograms the fan chip at boot and after resume; fanbar notices
         and puts the selected profile back within 30 s. RGB handling is unaffected.
EOF
	fi
	cat <<EOF

Next steps (as your user, not root):
  1. Log out and back in (Wayland needs a new session to load a new extension).
  2. gnome-extensions enable $UUID
  The fan icon appears in the top bar. Uninstall: sudo ./install.sh uninstall
EOF
}

do_uninstall() {
	if systemctl list-unit-files fanbard.service >/dev/null 2>&1; then
		systemctl disable --now fanbard.service 2>/dev/null || true # ExecStopPost restores
	fi
	[[ -x $BIN ]] && "$BIN" --restore 2>/dev/null || true
	rm -f "$UNIT" "$DBUS_CONF" "$POLKIT" "$BIN" /etc/modules-load.d/fanbar.conf
	systemctl daemon-reload
	systemctl reload dbus.service 2>/dev/null || true
	local home
	if home=$(user_home); then
		as_user gnome-extensions disable "$UUID" 2>/dev/null || true
		rm -rf "$home/.local/share/gnome-shell/extensions/$UUID"
	fi
	log "removed; fans are back on BIOS / driver settings"
	log "kept $STATE (original BIOS values) and $CONF; 'sudo ./install.sh purge' deletes them"
}

case ${1:-install} in
install) do_install ;;
uninstall) do_uninstall ;;
purge)
	do_uninstall
	rm -rf "$STATE" /etc/fanbar
	log "purged state and config"
	;;
*) die "usage: sudo ./install.sh [install|uninstall|purge]" ;;
esac
