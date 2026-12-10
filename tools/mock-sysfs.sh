#!/usr/bin/env bash
# mock-sysfs.sh DIR: build a fake /sys tree that looks like an ASUS ROG STRIX B760-I
# (nct6798: two case fans on a Smart Fan IV curve, AIO pump at 100 %, Intel coretemp).
# Used by tools/demo.sh; the daemon runs against it with --sysfs-root DIR.
set -euo pipefail
root=${1:?usage: mock-sysfs.sh DIR}
nct=$root/sys/class/hwmon/hwmon3
core=$root/sys/class/hwmon/hwmon4
mkdir -p "$nct" "$core" "$root/sys/class/dmi/id"
echo "ROG STRIX B760-I GAMING WIFI" >"$root/sys/class/dmi/id/board_name"
echo coretemp >"$core/name"
echo "Package id 0" >"$core/temp1_label"
echo 52000 >"$core/temp1_input"
echo nct6798 >"$nct/name"
echo 47000 >"$nct/temp9_input"
bios_t=(20000 45000 65000 70000 125000)
bios_p=(51 102 178 255 255)
for n in 1 2 6; do
	if ((n == 6)); then
		echo 255 >"$nct/pwm$n"
		echo 3013 >"$nct/fan${n}_input"
	else
		echo 102 >"$nct/pwm$n"
		echo $((980 + n * 31)) >"$nct/fan${n}_input"
	fi
	echo 5 >"$nct/pwm${n}_enable"
	echo 9 >"$nct/pwm${n}_temp_sel"
	for a in step_up_time step_down_time temp_tolerance; do echo 0 >"$nct/pwm${n}_$a"; done
	for k in 1 2 3 4 5; do
		if ((n == 6)); then
			t=$((k == 1 ? 0 : 100000))
			p=255
		else
			t=${bios_t[k - 1]}
			p=${bios_p[k - 1]}
		fi
		echo "$t" >"$nct/pwm${n}_auto_point${k}_temp"
		echo "$p" >"$nct/pwm${n}_auto_point${k}_pwm"
	done
done
echo 0 >"$nct/fan7_input"
