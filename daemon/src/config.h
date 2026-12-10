/* SPDX-License-Identifier: MIT */
/* Admin config (/etc/fanbar/fanbar.conf), user state (/var/lib/fanbar/state.ini),
 * built-in profiles and the safety rules (pump protection, floors). No hardware I/O. */
#pragma once

#include "curve.h"

#include <glib.h>
#include <stdbool.h>

#define FB_PUMP_MIN_PCT 60 /* floor for a pump the admin opted in to control */
#define FB_DEFAULT_MIN_PCT 20
#define FB_GPU_DEFAULT_MIN_PCT 30

typedef enum {
	FB_CLASS_CHIP, /* motherboard header, follows the CPU */
	FB_CLASS_GPU,  /* graphics card fan, follows its GPU */
} FbClass;

typedef enum {
	FB_PROFILE_AUTO,
	FB_PROFILE_QUIET,
	FB_PROFILE_BALANCED,
	FB_PROFILE_PERFORMANCE,
	FB_PROFILE_FIXED,
	FB_PROFILE_CUSTOM,
	FB_PROFILE_COUNT
} FbProfile;

/* Per-fan admin settings ([fan <id>] groups). Unset values are -1. */
typedef struct {
	int min_pct;        /* -1 = default */
	int stop_safe;      /* -1 = default (false) */
	int allow_control;  /* opt-in for protected (pump) headers; -1 = false */
	int protect;        /* force protection on (1) for any header; -1 = auto */
} FbFanCfg;

typedef struct {
	int cpu_crit;     /* C: chip fans forced to 100% at or above */
	int gpu_crit;     /* C: GPU fans forced to 100% at or above */
	int crit_release; /* C below the limit before the override is released */
	int interval_ms;  /* control loop period */
	int hysteresis;   /* C, software curves */
	int ramp_up;      /* % per tick, software curves */
	int ramp_down;    /* % per tick, software curves */
	bool control_gpu; /* manage GPU fans at all */
	bool hw_curves;   /* let nct67xx chips run curves themselves (Smart Fan IV) */
	GHashTable *fans; /* id -> FbFanCfg* */
} FbConfig;

/* What the user picked in the menu; persisted by the daemon. */
typedef struct {
	FbProfile profile;
	int fixed_pct;
	GHashTable *curves; /* fan id -> FbCurve* (custom profile) */
	GHashTable *labels; /* fan id -> char* user rename */
} FbState;

#define FB_CONFIG_ERROR (fb_config_error_quark())
GQuark fb_config_error_quark(void);

const char *fb_profile_name(FbProfile p);
bool fb_profile_from_name(const char *name, FbProfile *out);
/* Built-in curve for a profile and fan class (quiet/balanced/performance). */
bool fb_profile_curve(FbProfile p, FbClass cls, FbCurve *out);

void fb_config_init_defaults(FbConfig *c);
void fb_config_clear(FbConfig *c);
/* Missing file = defaults. Every value is range checked; bad files are rejected whole. */
bool fb_config_load(FbConfig *c, const char *path, GError **err);
bool fb_config_validate(const FbConfig *c, GError **err);
const FbFanCfg *fb_config_fan(const FbConfig *c, const char *id);

void fb_state_init(FbState *s);
void fb_state_clear(FbState *s);
bool fb_state_load(FbState *s, const char *path, GError **err);
bool fb_state_save(const FbState *s, const char *path, GError **err);

/* Fan ids come from discovery but are also used as keyfile groups and arrive over
 * D-Bus: only [A-Za-z0-9._:/-], 1..64 chars. */
bool fb_valid_fan_id(const char *id);
/* Labels: printable UTF-8, 1..40 chars, no control characters. */
bool fb_valid_label(const char *label);

/* Snapshot of a header's original (BIOS) configuration, used for pump detection. */
typedef struct {
	int enable;        /* pwmN_enable, -1 unknown */
	int pwm;           /* pwmN, -1 unknown */
	int npoints;       /* auto points recorded */
	int point_pwm[16]; /* auto_pointK_pwm */
	int rpm;           /* fan speed when first seen, -1 unknown */
} FbOriginal;

/* A header is treated as a pump (protected) when its label says so, or when the
 * BIOS runs it flat out: full-speed mode, manual 100 %, or a Smart Fan curve
 * whose every point is 100 %, or it spins pump-fast (>= 2500 rpm) at 100 %. */
bool fb_is_pump_like(const char *label, const FbOriginal *orig);

/* Effective floor for a fan: config override, else class default, never below
 * the BIOS's own lowest curve point (if known), pumps never below FB_PUMP_MIN_PCT. */
int fb_effective_min(const FbFanCfg *cfg, FbClass cls, bool is_pump, int bios_min_pct,
		     int hw_min_pct);
