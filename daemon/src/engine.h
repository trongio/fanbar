/* SPDX-License-Identifier: MIT */
/* The fan engine: discovery, original-settings backup, profile application,
 * the control loop tick and the safety overrides. Talks to hardware only through
 * sysfs paths under a configurable root (tests use a temp directory) and NVML. */
#pragma once

#include "config.h"

#include <glib.h>
#include <stdbool.h>

typedef struct {
	const char *sysfs_root;  /* "" for the real system, a temp dir in tests */
	const char *state_dir;   /* /var/lib/fanbar */
	const char *config_path; /* /etc/fanbar/fanbar.conf */
	const char *pcquiet_dir; /* /var/lib/pc-quiet: BIOS backups to import, may be NULL */
	bool use_nvml;
	bool lenient_config; /* bad config = warn and use defaults (--restore, --list) */
} FbOptions;

typedef struct FbEngine FbEngine;

FbEngine *fb_engine_new(const FbOptions *opt, GError **err);
void fb_engine_free(FbEngine *e);

/* Program the current profile into the hardware. */
void fb_engine_apply(FbEngine *e);
/* One control-loop step: reads only the temperatures that drive decisions. Returns
 * true when state changed (profile, critical override) and should be published. */
bool fb_engine_tick(FbEngine *e);
/* Put every fan back to its original settings (BIOS curve / driver auto). */
void fb_engine_restore(FbEngine *e);
/* Re-scan hardware (after resume or a module reload) and re-apply. */
void fb_engine_rescan(FbEngine *e);

bool fb_engine_set_profile(FbEngine *e, const char *name, GError **err);
bool fb_engine_set_fixed(FbEngine *e, int pct, GError **err);
/* points NULL or "" resets the fan to the Balanced curve. */
bool fb_engine_set_curve(FbEngine *e, const char *fan_id, const char *points, GError **err);
/* label NULL or "" restores the detected name. */
bool fb_engine_set_label(FbEngine *e, const char *fan_id, const char *label, GError **err);

FbProfile fb_engine_profile(FbEngine *e);
int fb_engine_interval_ms(FbEngine *e);
int fb_engine_fan_count(FbEngine *e);
/* Full state as JSON (see docs/DESIGN.md for the schema). g_free() it. */
char *fb_engine_json(FbEngine *e);
/* Human readable list for --list. */
char *fb_engine_describe(FbEngine *e);
