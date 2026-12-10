#!/usr/bin/env bash
# mock-chip.sh ROOT: pretend to be the nct6798 for tools/demo.sh. Twice a second, for each
# channel in Smart Fan IV mode, evaluate its curve at the chip temperature and update
# pwmN and fanN_input like real hardware would. Demo tooling only.
set -uo pipefail
nct=${1:?usage: mock-chip.sh ROOT}/sys/class/hwmon/hwmon3
tick() {
	temp=$(<"$nct/temp9_input")
	for n in 1 2; do
		[[ $(<"$nct/pwm${n}_enable") == 5 ]] || continue
		pwm=$(<"$nct/pwm${n}_auto_point1_pwm")
		for k in 1 2 3; do
			t0=$(<"$nct/pwm${n}_auto_point${k}_temp") t1=$(<"$nct/pwm${n}_auto_point$((k + 1))_temp")
			p0=$(<"$nct/pwm${n}_auto_point${k}_pwm") p1=$(<"$nct/pwm${n}_auto_point$((k + 1))_pwm")
			if ((temp >= t1)); then
				pwm=$p1
			elif ((temp > t0)); then
				pwm=$((p0 + (p1 - p0) * (temp - t0) / (t1 - t0)))
			fi
		done
		echo "$pwm" >"$nct/pwm$n"
		echo $((300 + pwm * 7 + n * 23)) >"$nct/fan${n}_input"
	done
	for n in 1 2; do # manual mode (critical override, fixed via software)
		[[ $(<"$nct/pwm${n}_enable") == 1 ]] && echo $((300 + $(<"$nct/pwm$n") * 7 + n * 23)) >"$nct/fan${n}_input"
	done
}
# a file may be caught mid-write by the daemon: a failed tick is simply retried
while sleep 0.5; do (tick) 2>/dev/null; done
