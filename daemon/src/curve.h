/* SPDX-License-Identifier: MIT */
/* Pure fan curve math: no I/O, fully unit tested. */
#pragma once

#include <glib.h>
#include <stdbool.h>

#define FB_MAX_POINTS 8
#define FB_MIN_POINTS 2
#define FB_TEMP_MIN 0
#define FB_TEMP_MAX 120

typedef struct {
	int temp; /* degrees C */
	int pct;  /* 0..100 */
} FbPoint;

typedef struct {
	int n;
	FbPoint p[FB_MAX_POINTS];
} FbCurve;

/* Software-curve runtime state for one fan (hysteresis + ramp limiting). */
typedef struct {
	bool init;
	double eff_temp; /* temperature the current level was computed from */
	int pct;         /* last applied percentage */
} FbSoftState;

#define FB_CURVE_ERROR (fb_curve_error_quark())
GQuark fb_curve_error_quark(void);

/* Linear interpolation; flat beyond the first and last point. */
int fb_curve_eval(const FbCurve *c, double temp);

/* 2..8 points, temps strictly increasing in 0..120, pct 0..100 and non-decreasing. */
bool fb_curve_validate(const FbCurve *c, GError **err);

/* "40:35,60:50,75:75,85:100" <-> FbCurve. Parse also validates. */
bool fb_curve_parse(const char *s, FbCurve *out, GError **err);
char *fb_curve_to_string(const FbCurve *c);

/* Resample to exactly k points spread evenly over the curve's temperature range
 * (fits any curve into a chip with a fixed number of hardware points). */
void fb_curve_resample(const FbCurve *in, int k, FbCurve *out);

/* Raise every point to the fan's floor and keep the curve non-decreasing. */
void fb_curve_floor(FbCurve *c, int min_pct, bool stop_safe);

/* Never below min_pct, except exactly 0 for a stop-safe fan; never above 100.
 * A fan that is not stop-safe never gets 0, even with min_pct 0. */
int fb_clamp_pct(int pct, int min_pct, bool stop_safe);

/* One software-curve step. Rising temperature applies at once; falling
 * temperature only counts once it has dropped more than hyst degrees.
 * The output moves at most ramp_up / ramp_down percent per call. */
int fb_soft_step(FbSoftState *st, const FbCurve *c, double temp, int hyst,
		 int ramp_up, int ramp_down, int min_pct, bool stop_safe);

static inline int fb_pct_to_pwm(int pct) { return (pct * 255 + 50) / 100; }
static inline int fb_pwm_to_pct(int pwm) { return (pwm * 100 + 127) / 255; }
