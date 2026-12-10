# fanbar design

## Goals

1. One click in the top bar changes how every fan in the PC behaves.
2. Cost close to nothing while it runs: no Python, no shell loops, no polling the extension does on its own.
3. Never make the machine less safe than the BIOS default.

## Components

| Part | Runs as | Language | Job |
| --- | --- | --- | --- |
| `fanbard` | root, systemd service | C11 + GLib/GIO | discovers fans, saves BIOS settings, programs chip curves, drives GPU fans, enforces safety, serves D-Bus |
| extension | the logged-in user, inside gnome-shell | GJS (ES modules) | top-bar icon and menu, talks to the daemon |
| prefs | the user, separate gjs process | GJS + libadwaita | curve editor, fan names, panel label settings |

### Why C and GIO for the daemon

The daemon must be small, start early, and have no runtime to install. GLib/GIO is present on every GNOME system and already provides the D-Bus server, main loop, key files and timers, so the binary is about 70 KB with about 6 MB RSS. NVML is loaded with `dlopen`, so the same binary runs on machines without NVIDIA drivers and needs no NVIDIA headers to build. libsystemd is not linked: `sd_notify` is a single datagram, implemented in 20 lines.

## Fan kinds

`fanbard` classifies each PWM channel it finds under `/sys/class/hwmon`:

| Kind | When | Control |
| --- | --- | --- |
| hardware (opt-in) | `hardware_curves=true`, `nct6775` driver chip, channel has 3+ `pwmN_auto_pointK_*` points, BIOS left it in Smart Fan IV (`pwmN_enable=5`) | curve written into the chip's points; the chip runs it with zero CPU |
| software | every other `nct6775` channel, `it87`, `amdgpu`, NVML GPU fans | daemon evaluates the curve every tick (2 s) and writes PWM (manual mode, `pwmN_enable=1`) or NVML speed |
| monitor | unknown hwmon drivers, tach-only headers with a spinning fan, GPU fans when `control_gpu=false` | read only |

Empty headers (0 rpm, no PWM) are hidden.

### Why chip curves are opt-in

On the owner's ASUS ROG STRIX B760-I the NCT6798 stopped running its Smart Fan IV curve: with `pwmN_enable=5`, valid points and a live temperature source, the duty stayed at the last value written in manual mode (255 after a critical override, 100 after a manual test) for minutes while the source moved between 34 and 72 °C, and pointing `pwmN_temp_sel` at another sensor did not move it either. The BIOS shipped step times of 0, which the Linux driver can no longer write (it clamps to one 400 ms unit), so that change is the main suspect, but it was not proven. A curve in a chip that does not run it leaves the fans at a fixed speed whatever the temperature, so channels the BIOS ran on Smart Fan IV are driven in software by default. Their BIOS curve (points 1..n-1 of the saved original, without the critical point) becomes the **Auto** curve, followed by the daemon.

### Hardware curves (opt-in)

Smart Fan IV chips have a fixed number of points (5 on the NCT6798). The last point is the chip's critical point and is never changed. A profile curve is resampled to the remaining points (4), floored to the fan's minimum, and written in an order that keeps the points sorted at every step (temperatures raised from the top, lowered from the bottom). Step-up/step-down times and temperature tolerance are only ever raised, for gentler ramps.

**Fixed speed** on a hardware channel is a flat curve at that speed. The chip's critical point stays in place, so the chip's own failsafe still works even in Fixed mode.

### Software curves

Each tick (`interval_ms`, default 2000; whole seconds use `g_timeout_add_seconds` so the kernel can batch the wakeup with others):

1. Read the control temperature (CPU package for motherboard fans, GPU for GPU fans).
2. Hysteresis: rising temperature counts at once, falling temperature only once it is more than `hysteresis` (3 °C) below the value the current speed was computed from.
3. Evaluate the curve (linear interpolation, flat outside the end points), clamp to the fan's floor.
4. Ramp limit: move at most `ramp_up` (15 %) or `ramp_down` (5 %) per tick.
5. Write only if the value changed.

## Profiles

| Profile | Motherboard fans (CPU °C : %) | GPU fans (GPU °C : %) |
| --- | --- | --- |
| Auto | BIOS settings restored | driver automatic |
| Quiet | 40:35, 55:57, 70:78, 85:100 | 50:30, 65:45, 75:65, 83:100 |
| Balanced | 35:40, 55:60, 70:80, 80:100 | 45:35, 60:50, 70:70, 80:100 |
| Performance | 30:55, 50:75, 62:90, 72:100 | 40:50, 55:70, 65:90, 75:100 |
| Custom curves | per fan, from prefs (Balanced if unset) | per fan |
| Fixed | flat at the slider value | flat at the slider value |

Every curve reaches 100 % at or below 85 °C. Quiet equals the linear 35 % at 40 °C to 100 % at 85 °C curve that `pc-quiet.sh` installs, so moving from that script changes nothing audible.

## Safety rules

### Pump protection

A header is *protected* when any of these is true:

- the per-board map says it is a pump, or its label contains "pump";
- its original (BIOS) state runs it flat out: `pwmN_enable=0` (full speed), manual mode at PWM >= 250, or every Smart Fan point at PWM >= 250;
- it spun at 2500 rpm or more at PWM >= 250 when first seen;
- the admin set `protect=true`.

The decision uses the snapshot saved on first run, so it does not change later. A protected header is never written, not even by the critical override. `allow_control=true` opts in; its floor is then the BIOS minimum and never below 60 %.

### Floors

`min = config min_percent` if set, otherwise `max(class default, BIOS lowest curve point)`; then `max(min, NVML minimum)`; pumps `max(min, 60)`. Class defaults: 20 % motherboard, 30 % GPU. A computed 0 % becomes the floor unless the fan is `stop_safe=true`; a fan that is not stop-safe never receives 0.

### Critical temperature

`cpu_critical` (90 °C) applies to motherboard fans, `gpu_critical` (85 °C) to GPU fans. After three readings in a row at or above it (CPU package sensors spike for a single 2 s reading all the time), each controllable fan is switched to 100 % regardless of profile, Auto included. Software channels get PWM 255; hardware channels get a flat 255 curve and stay in Smart Fan IV mode, never manual mode, because a chip like the one above may never leave the manual duty again. The override ends once the temperature is `critical_release` (5 °C) below the limit, and the profile is re-applied.

### Smoothing

Motherboard fan curves follow the CPU package temperature through an exponential filter with an 8 s time constant (factor 0.2 per 2 s tick), so the fans do not chase single-reading spikes; a sustained rise reaches them within about 15 s, and the ramp limit (15 % per tick up, 5 % down) still applies. The critical override uses the raw temperature. GPU temperatures are smooth already and are used as read.

### Drift

Every 15 ticks (about 30 s) the daemon checks that each software-driven header is still in manual mode (`pwmN_enable=1`) and rewrites its duty; if the BIOS (after resume) or a boot script put it back on the chip's curve, it is taken back. Hardware channels are checked against the points last written.

### Original settings

On first run the daemon saves, per channel: `pwmN_enable`, `pwmN`, every auto point, step times, tolerance, and the fan speed, into `/var/lib/fanbar/original.ini`. It is written once and never overwritten. If `/var/lib/pc-quiet/pwmN.bak` exists for an NCT chip, those values are imported first: they hold the BIOS values from before that script changed the curve (paths in them may name an old hwmon index, so only attribute names are used). On such a machine the first profile is Quiet instead of Auto.

Restore order: points (sorted write), step times and tolerance (best effort), then `pwmN_enable`, then `pwmN` if the original mode was manual. GPU fans: `nvmlDeviceSetDefaultFanSpeed_v2`.

### Failure handling

| Event | Result |
| --- | --- |
| daemon stopped (`systemctl stop`, shutdown) | SIGTERM handler restores; `ExecStopPost=fanbard --restore` restores again |
| daemon crashes | `ExecStopPost` restores, `Restart=on-failure` starts it again and re-applies the profile |
| daemon hangs | `WatchdogSec=10`, the tick pets it every 2 s; systemd kills, restores, restarts |
| chip reprogrammed by BIOS after resume or by another tool | logind `PrepareForSleep(false)` triggers a rescan after 3 s; a drift check every 15 ticks (30 s) compares the chip's points with what fanbar expects and re-applies |
| hwmon index changes (module reload) | a failed write marks the fan list stale; the daemon rescans within about 10 s |
| invalid config file | daemon refuses to start, so BIOS settings stay in place; the error is in the journal. `--restore` ignores a broken config so it always works |

## Privilege boundary

The extension never writes to hardware. It calls the daemon on the **system bus**:

- bus name `io.github.trongio.Fanbar`, object `/io/github/trongio/Fanbar`, interface `io.github.trongio.Fanbar1`;
- D-Bus policy: only root may own the name, anyone may call it;
- every method except `GetState` is checked with polkit (`CheckAuthorization` on `org.freedesktop.PolicyKit1`, subject = caller's bus name) against action `io.github.trongio.fanbar.control`: `allow_active=yes`, `allow_inactive=auth_admin`, `allow_any=auth_admin`;
- arguments are validated in the daemon: fan ids must exist and match `[A-Za-z0-9._:/-]{1,64}`, curves 2..8 points in 0..120 °C and 0..100 % with rising temperature and non-decreasing speed, labels 1..40 printable characters, fixed speed 0..100.

The unit runs with `ProtectSystem=strict`, `ProtectHome=yes`, `PrivateTmp`, `NoNewPrivileges` and a state directory under `/var/lib/fanbar`. `/sys` stays writable, as it must.

### D-Bus API

| Member | Signature | Notes |
| --- | --- | --- |
| `GetState()` | `-> s` | JSON, see below; no polkit |
| `SetProfile(s profile)` | | `auto`, `quiet`, `balanced`, `performance`, `custom`, `fixed` |
| `SetFixed(u percent)` | | also switches to `fixed` |
| `SetCurve(s fan_id, s points)` | | `"40:35,55:57,70:78,85:100"`; empty resets to Balanced |
| `SetLabel(s fan_id, s label)` | | empty restores the detected name |
| signal `ProfileChanged(s)` | | |
| signal `StateChanged(s json)` | | same JSON as `GetState`, only on state changes (profile, critical override on/off); never for readings |
| property `Version` | `s` | |

State JSON:

```json
{"version":1,"profile":"quiet","fixed":50,"cpu_temp":52.0,"cpu_critical":90,"gpu_critical":85,
 "critical":false,"fans":[
  {"id":"nct6798/pwm1","label":"Case fan 1","detected":"Case fan 1","chip":"nct6798",
   "class":"chip","mode":"hardware","protected":false,"controllable":true,"forced":false,
   "min":20,"stop_safe":false,"temp":47.0,"percent":40,"rpm":1011,
   "curve":"40:35,55:57,70:78,85:100","custom_curve":"35:40,55:60,70:80,80:100"}]}
```

Fan ids are `<hwmon name>/pwmN` (or `<name>-<device>/pwmN` when two chips share a driver name) and `nvidia<i>/fan<j>`.

## Extension cost model

- Closed menu, no label: two signal subscriptions (`ProfileChanged`, `StateChanged`, both rare) and a bus name watch. No timers.
- Menu open with **Show readings** on (setting `show-readings`, off by default), or panel label enabled: calls `GetState` every 2 s. Only then does the daemon read fan speeds and duty. With readings off and no label, the daemon never reads a fan speed.

## What the control loop reads

Fan speeds are never needed to *set* fans, so the 2 s loop reads only what drives a decision:

- the CPU package temperature (critical override, motherboard curves);
- each GPU's temperature, only if that GPU has a fan fanbar controls (one NVML call, about 1 µs).

It does not read RPM, duty, or the temperature of fans the chip drives itself. Measured on an RTX 3090: reading the two GPU fan speeds cost about 0.8 ms of CPU per tick, the temperature read costs about 1 µs. Readings are taken only inside `GetState`, which the extension calls only while its menu or label is visible.
- The fixed-speed slider sends one `SetFixed` 350 ms after it stops moving.

## Testing

- `make check` builds the engine with ASan/UBSan and runs 23 tests: curve math, validation, resampling, clamping, hysteresis, ramp limits, stop-safe behaviour, config parsing and rejection, pump detection, floors, and integration tests that build a mock hwmon tree (the owner's NCT6798 layout, an IT8686, an AMD GPU, an unknown driver) in a temp dir: discovery, profile writes, pump untouched, fixed speed floors, custom curves, persistence across restarts, critical override with release band (also in Auto), drift re-apply, restore, pc-quiet import, pump opt-in, software channels with smoothing and ramp limits, software control of the NCT6798 by default (Auto follows the BIOS curve, critical override, retaking a header put back on the chip's curve, restore with a sane duty), and that the loop never reads fan speeds or publishes readings.
- A fake `libnvidia-ml.so.1` (`daemon/tests/fake_nvml.c`) stands in for an RTX 3090 with two fans, loaded through `LD_LIBRARY_PATH`, for the NVML test and the demo.
- `tools/demo.sh` runs a throwaway headless GNOME Shell on a private D-Bus session with keyfile settings, the daemon on the session bus against the mock tree and fake NVML, and a helper extension that clicks through the menu and saves the screenshots used in the README.
