# fanbar

Control every fan in your PC from the GNOME top bar.

A fan icon sits in the top bar. Its menu has **Auto**, **Quiet**, **Balanced**, **Performance**, **Custom curves** and a **Fixed speed** slider. An **Edit curves** window lets you shape a curve for each fan.

By default fanbar only *sets* fans and never reads their speeds. Turn on **Show fan speeds and temperatures** in the extension's settings to get live RPM, duty and temperature for every fan in the menu (refreshed every 2 s, only while the menu is open).

<p align="center">
  <img src="docs/img/menu-set-only.png" alt="Default menu: set only" width="295">
  <img src="docs/img/menu.gif" alt="Switching profiles with readings turned on" width="350">
  <img src="docs/img/prefs.png" alt="Curve editor" width="440">
</p>

<p align="center"><img src="docs/img/panel.png" alt="Top bar with the optional speed and temperature label" width="420"></p>

## Why it is light

- **One tiny daemon drives every fan.** `fanbard` (C, about 70 KB) wakes once every 2 s, reads only the CPU and GPU temperatures (about 1 µs of NVML time), and applies each fan's curve with smoothing, hysteresis and ramp limits. It never reads fan speeds in the loop: those are read only while the menu is open. No Python and no shell loops run anywhere in the control path.
- **Chip curves are opt-in.** Nuvoton NCT67xx chips can run a curve by themselves (Smart Fan IV), with no loop at all. Some boards' chips stop following any curve once Linux has written to them, and then keep the fans at whatever speed they last had (seen on the ASUS ROG STRIX B760-I). So fanbar drives motherboard fans itself by default; set `hardware_curves=true` in `/etc/fanbar/fanbar.conf` if your chip does follow its curve.
- **The extension does nothing while you don't look.** With the menu closed and no panel label, it has no timers, only D-Bus signals that fire when the profile changes or a critical temperature is hit. Readings are off by default; when turned on they are fetched every 2 s only while the menu is open (or the label is turned on).

## Supported hardware

| What | How | Notes |
| --- | --- | --- |
| Nuvoton NCT6775 to NCT6799 (driver `nct6775`) | software curve | Auto follows the BIOS's own curve; `hardware_curves=true` hands curves to the chip instead |
| ITE IT87xx (driver `it87`) | software curve | manual PWM mode |
| NVIDIA GPUs (driver with NVML, 470+) | software curve via NVML | needs root, which the daemon has; min speed is the card's own floor |
| AMD GPUs (`amdgpu` `pwm1`) | software curve | follows junction temperature |
| any other hwmon fan | shown, read only | |

Fans are named from a small per-board map (currently the ASUS ROG STRIX B760-I), then from the driver's labels; you can rename any fan. Developed and tested on GNOME Shell 46 (Ubuntu 24.04, Wayland); the extension declares 45 to 48.

## Install

Requirements: GNOME Shell 45 or newer, `make`, a C compiler, `pkg-config` and the GLib headers (`sudo apt install build-essential pkg-config libglib2.0-dev` on Ubuntu/Debian). NVIDIA control needs the proprietary driver (it ships `libnvidia-ml.so.1`).

```sh
git clone https://github.com/trongio/fanbar.git
cd fanbar
sudo ./install.sh
```

The installer builds the daemon as your user, installs it with its systemd unit, D-Bus policy and polkit action, starts it, prints the fans it found, and installs the extension for you. Then:

1. Log out and back in (Wayland loads new extensions only in a new session).
2. `gnome-extensions enable fanbar@trongio.github.io`

The person sitting at the machine can change fans without a password (polkit `allow_active`). Remote or inactive sessions are asked for an admin password.

### Uninstall

```sh
sudo ./install.sh uninstall   # fans go back to BIOS / driver control
sudo ./install.sh purge       # also delete saved BIOS values and config
```

## Safety

- **Pumps are never touched.** A header is treated as a pump when its name says so, or when the BIOS runs it flat out (full-speed mode, manual 100 %, a curve that is 100 % everywhere, or 2500+ rpm at 100 %). Pump control is opt-in per header in `/etc/fanbar/fanbar.conf`, and even then the floor is at least 60 %.
- **Never below a safe minimum.** Each fan has a floor: the BIOS's own lowest curve point (20 % on most boards), the GPU's NVML minimum, or a value you set. A fan only stops if you mark it `stop_safe=true`.
- **Critical temperature wins.** At 90 °C CPU or 85 °C GPU (configurable) every controllable fan goes to 100 %, whatever the profile, including Auto. It takes three readings in a row (4 to 6 s), so a one-off sensor spike does not set it off, and it is released 5 °C lower.
- **Original settings are saved and restored.** On first run the daemon stores the chip's BIOS settings in `/var/lib/fanbar/original.ini`. **Auto** restores them. When the daemon stops or crashes, `ExecStopPost` restores them and hands GPU fans back to the driver. A systemd watchdog restarts a hung daemon.
- **The daemon trusts nothing it receives.** Only known fan ids, curves of 2 to 8 points with rising temperatures and non-decreasing speeds, 0 to 120 °C, 0 to 100 %, and labels of printable text. Unknown drivers are read-only.
- **Others reprogramming the chip are undone.** Every 30 s the daemon checks that the chip still holds its curve (BIOS after resume, other tools) and puts it back. It also re-applies after resume from suspend.

## Configuration

`/etc/fanbar/fanbar.conf` (restart with `sudo systemctl restart fanbard` after editing):

```ini
[general]
cpu_critical=90
gpu_critical=85
interval_ms=2000
hysteresis=3
ramp_up=15
ramp_down=5
control_gpu=true

[fan nct6798/pwm1]
min_percent=25

# opt in to pump control (floor stays at least 60 %)
[fan nct6798/pwm6]
allow_control=true
```

List what the daemon sees (read only, works without root): `/usr/local/libexec/fanbard --list`.

## Coexisting with other fan tools

- **Boot scripts that program Smart Fan IV** (for example a `pc-quiet.sh` that keeps BIOS backups in `/var/lib/pc-quiet/pwmN.bak`): fanbar imports those backups, so Auto means the real BIOS curve, and starts in Quiet on such machines. If the script or the BIOS reprograms the chip again at boot or resume, fanbar takes the fans back within 30 s.
- **`nvidia-settings` / other GPU fan tools**: don't run them at the same time. fanbar resets GPU fans to driver auto when you pick Auto or stop the daemon.
- **fancontrol (lm-sensors)**: disable it (`sudo systemctl disable --now fancontrol`), both would write the same PWM files.

## How it fits together

```
GNOME Shell (your user)                     system
┌────────────────────────┐   D-Bus    ┌─────────────────────────────┐
│ fanbar extension       │──────────▶│ fanbard (root, systemd)      │
│  menu, icon, prefs     │◀──────────│  polkit check on every write │
└────────────────────────┘  signals   │  hwmon sysfs ──▶ chip curve  │
                                      │  NVML ──▶ GPU fans (2 s loop)│
                                      └─────────────────────────────┘
```

Details, D-Bus API and the reasoning behind each choice: [docs/DESIGN.md](docs/DESIGN.md).

## Development

```sh
make            # daemon, release flags (LTO, PIE, FORTIFY, full RELRO)
make check      # 22 unit + integration tests on a mock hwmon tree and a fake NVML library
npm ci && make lint   # ESLint for the extension
make pack       # extension zip for extensions.gnome.org
tools/demo.sh out/    # headless GNOME Shell + mock hardware: screenshots and GIF
```

Tests and the demo never touch real hardware: the daemon takes `--sysfs-root`, `--state-dir` and `--session`, and the fake NVML library is loaded through `LD_LIBRARY_PATH`.

## License

MIT, see [LICENSE](LICENSE).
