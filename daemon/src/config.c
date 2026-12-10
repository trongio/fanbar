/* SPDX-License-Identifier: MIT */
#include "config.h"

#include <errno.h>
#include <string.h>

G_DEFINE_QUARK(fanbar-config-error, fb_config_error)

static const char *const profile_names[FB_PROFILE_COUNT] = {
	"auto", "quiet", "balanced", "performance", "fixed", "custom",
};

/* Built-in curves. Four points each so they map 1:1 onto Smart Fan IV chips.
 * Quiet matches the linear 35 % @ 40 C -> 100 % @ 85 C curve of pc-quiet.sh. */
static const FbCurve builtin[3][2] = {
	/* quiet */
	{ { 4, { { 40, 35 }, { 55, 57 }, { 70, 78 }, { 85, 100 } } },
	  { 4, { { 50, 30 }, { 65, 45 }, { 75, 65 }, { 83, 100 } } } },
	/* balanced */
	{ { 4, { { 35, 40 }, { 55, 60 }, { 70, 80 }, { 80, 100 } } },
	  { 4, { { 45, 35 }, { 60, 50 }, { 70, 70 }, { 80, 100 } } } },
	/* performance */
	{ { 4, { { 30, 55 }, { 50, 75 }, { 62, 90 }, { 72, 100 } } },
	  { 4, { { 40, 50 }, { 55, 70 }, { 65, 90 }, { 75, 100 } } } },
};

const char *fb_profile_name(FbProfile p)
{
	return p < FB_PROFILE_COUNT ? profile_names[p] : "auto";
}

bool fb_profile_from_name(const char *name, FbProfile *out)
{
	if (!name)
		return false;
	for (int i = 0; i < FB_PROFILE_COUNT; i++) {
		if (strcmp(name, profile_names[i]) == 0) {
			*out = (FbProfile)i;
			return true;
		}
	}
	return false;
}

bool fb_profile_curve(FbProfile p, FbClass cls, FbCurve *out)
{
	int idx;
	switch (p) {
	case FB_PROFILE_QUIET: idx = 0; break;
	case FB_PROFILE_BALANCED: idx = 1; break;
	case FB_PROFILE_PERFORMANCE: idx = 2; break;
	default: return false;
	}
	*out = builtin[idx][cls == FB_CLASS_GPU ? 1 : 0];
	return true;
}

void fb_config_init_defaults(FbConfig *c)
{
	c->cpu_crit = 90;
	c->gpu_crit = 85;
	c->crit_release = 5;
	c->interval_ms = 2000;
	c->hysteresis = 3;
	c->ramp_up = 15;
	c->ramp_down = 5;
	c->control_gpu = true;
	c->hw_curves = false;
	c->fans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

void fb_config_clear(FbConfig *c)
{
	g_clear_pointer(&c->fans, g_hash_table_unref);
}

static bool range(const char *what, int v, int lo, int hi, GError **err)
{
	if (v < lo || v > hi) {
		g_set_error(err, FB_CONFIG_ERROR, 1, "%s=%d is outside %d..%d", what, v, lo, hi);
		return false;
	}
	return true;
}

bool fb_config_validate(const FbConfig *c, GError **err)
{
	if (!range("cpu_critical", c->cpu_crit, 60, 105, err) ||
	    !range("gpu_critical", c->gpu_crit, 60, 100, err) ||
	    !range("critical_release", c->crit_release, 1, 20, err) ||
	    !range("interval_ms", c->interval_ms, 500, 10000, err) ||
	    !range("hysteresis", c->hysteresis, 0, 10, err) ||
	    !range("ramp_up", c->ramp_up, 1, 100, err) ||
	    !range("ramp_down", c->ramp_down, 1, 100, err))
		return false;
	GHashTableIter it;
	gpointer k, v;
	g_hash_table_iter_init(&it, c->fans);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		const FbFanCfg *f = v;
		if (f->min_pct != -1 && !range("min_percent", f->min_pct, 0, 100, err)) {
			g_prefix_error(err, "[fan %s] ", (const char *)k);
			return false;
		}
	}
	return true;
}

static bool kf_int(GKeyFile *kf, const char *grp, const char *key, int *out, GError **err)
{
	GError *e = NULL;
	if (!g_key_file_has_key(kf, grp, key, NULL))
		return true;
	int v = g_key_file_get_integer(kf, grp, key, &e);
	if (e) {
		g_propagate_prefixed_error(err, e, "[%s] %s: ", grp, key);
		return false;
	}
	*out = v;
	return true;
}

static bool kf_bool(GKeyFile *kf, const char *grp, const char *key, int *out, GError **err)
{
	GError *e = NULL;
	if (!g_key_file_has_key(kf, grp, key, NULL))
		return true;
	gboolean v = g_key_file_get_boolean(kf, grp, key, &e);
	if (e) {
		g_propagate_prefixed_error(err, e, "[%s] %s: ", grp, key);
		return false;
	}
	*out = v ? 1 : 0;
	return true;
}

bool fb_config_load(FbConfig *c, const char *path, GError **err)
{
	g_autoptr(GKeyFile) kf = g_key_file_new();
	GError *e = NULL;
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, &e)) {
		if (g_error_matches(e, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
			g_error_free(e);
			return fb_config_validate(c, err);
		}
		g_propagate_error(err, e);
		return false;
	}
	FbConfig n = *c;
	int gpu = c->control_gpu, hw = c->hw_curves;
	n.fans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	bool ok = kf_int(kf, "general", "cpu_critical", &n.cpu_crit, err) &&
		  kf_int(kf, "general", "gpu_critical", &n.gpu_crit, err) &&
		  kf_int(kf, "general", "critical_release", &n.crit_release, err) &&
		  kf_int(kf, "general", "interval_ms", &n.interval_ms, err) &&
		  kf_int(kf, "general", "hysteresis", &n.hysteresis, err) &&
		  kf_int(kf, "general", "ramp_up", &n.ramp_up, err) &&
		  kf_int(kf, "general", "ramp_down", &n.ramp_down, err) &&
		  kf_bool(kf, "general", "control_gpu", &gpu, err) &&
		  kf_bool(kf, "general", "hardware_curves", &hw, err);
	n.control_gpu = gpu;
	n.hw_curves = hw;

	g_auto(GStrv) groups = g_key_file_get_groups(kf, NULL);
	for (int i = 0; ok && groups[i]; i++) {
		if (!g_str_has_prefix(groups[i], "fan "))
			continue;
		const char *id = groups[i] + 4;
		if (!fb_valid_fan_id(id)) {
			g_set_error(err, FB_CONFIG_ERROR, 2, "[%s]: invalid fan id", groups[i]);
			ok = false;
			break;
		}
		FbFanCfg *f = g_new(FbFanCfg, 1);
		*f = (FbFanCfg){ -1, -1, -1, -1 };
		ok = kf_int(kf, groups[i], "min_percent", &f->min_pct, err) &&
		     kf_bool(kf, groups[i], "stop_safe", &f->stop_safe, err) &&
		     kf_bool(kf, groups[i], "allow_control", &f->allow_control, err) &&
		     kf_bool(kf, groups[i], "protect", &f->protect, err);
		g_hash_table_replace(n.fans, g_strdup(id), f);
	}
	if (ok)
		ok = fb_config_validate(&n, err);
	if (!ok) {
		g_hash_table_unref(n.fans);
		g_prefix_error(err, "%s: ", path);
		return false;
	}
	g_hash_table_unref(c->fans);
	*c = n;
	return true;
}

const FbFanCfg *fb_config_fan(const FbConfig *c, const char *id)
{
	static const FbFanCfg none = { -1, -1, -1, -1 };
	const FbFanCfg *f = c->fans ? g_hash_table_lookup(c->fans, id) : NULL;
	return f ? f : &none;
}

static void curve_free(gpointer p) { g_free(p); }

void fb_state_init(FbState *s)
{
	s->profile = FB_PROFILE_AUTO;
	s->fixed_pct = 50;
	s->curves = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, curve_free);
	s->labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

void fb_state_clear(FbState *s)
{
	g_clear_pointer(&s->curves, g_hash_table_unref);
	g_clear_pointer(&s->labels, g_hash_table_unref);
}

bool fb_state_load(FbState *s, const char *path, GError **err)
{
	g_autoptr(GKeyFile) kf = g_key_file_new();
	GError *e = NULL;
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, &e)) {
		if (g_error_matches(e, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
			g_error_free(e);
			return true;
		}
		g_propagate_error(err, e);
		return false;
	}
	/* State is written by us, but stay defensive: skip anything invalid. */
	g_autofree char *prof = g_key_file_get_string(kf, "state", "profile", NULL);
	FbProfile p;
	if (prof && fb_profile_from_name(prof, &p))
		s->profile = p;
	GError *ie = NULL;
	int fixed = g_key_file_get_integer(kf, "state", "fixed", &ie);
	if (!ie && fixed >= 0 && fixed <= 100)
		s->fixed_pct = fixed;
	g_clear_error(&ie);

	g_auto(GStrv) keys = g_key_file_get_keys(kf, "curves", NULL, NULL);
	for (int i = 0; keys && keys[i]; i++) {
		g_autofree char *v = g_key_file_get_string(kf, "curves", keys[i], NULL);
		FbCurve c;
		if (fb_valid_fan_id(keys[i]) && fb_curve_parse(v, &c, NULL))
			g_hash_table_replace(s->curves, g_strdup(keys[i]), g_memdup2(&c, sizeof c));
	}
	g_auto(GStrv) lkeys = g_key_file_get_keys(kf, "labels", NULL, NULL);
	for (int i = 0; lkeys && lkeys[i]; i++) {
		char *v = g_key_file_get_string(kf, "labels", lkeys[i], NULL);
		if (fb_valid_fan_id(lkeys[i]) && v && fb_valid_label(v))
			g_hash_table_replace(s->labels, g_strdup(lkeys[i]), v);
		else
			g_free(v);
	}
	return true;
}

bool fb_state_save(const FbState *s, const char *path, GError **err)
{
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_set_string(kf, "state", "profile", fb_profile_name(s->profile));
	g_key_file_set_integer(kf, "state", "fixed", s->fixed_pct);
	GHashTableIter it;
	gpointer k, v;
	g_hash_table_iter_init(&it, s->curves);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		g_autofree char *str = fb_curve_to_string(v);
		g_key_file_set_string(kf, "curves", k, str);
	}
	g_hash_table_iter_init(&it, s->labels);
	while (g_hash_table_iter_next(&it, &k, &v))
		g_key_file_set_string(kf, "labels", k, v);
	return g_key_file_save_to_file(kf, path, err); /* atomic: temp file + rename */
}

bool fb_valid_fan_id(const char *id)
{
	if (!id)
		return false;
	size_t n = strlen(id);
	if (n == 0 || n > 64)
		return false;
	for (size_t i = 0; i < n; i++) {
		char ch = id[i];
		if (!g_ascii_isalnum(ch) && !strchr("._:/-", ch))
			return false;
	}
	return true;
}

bool fb_valid_label(const char *label)
{
	if (!label || !g_utf8_validate(label, -1, NULL))
		return false;
	glong n = g_utf8_strlen(label, -1);
	if (n < 1 || n > 40)
		return false;
	for (const char *p = label; *p; p = g_utf8_next_char(p)) {
		gunichar ch = g_utf8_get_char(p);
		if (g_unichar_iscntrl(ch) || ch == '[' || ch == ']' || ch == '=')
			return false;
	}
	return true;
}

bool fb_is_pump_like(const char *label, const FbOriginal *o)
{
	if (label) {
		g_autofree char *low = g_utf8_strdown(label, -1);
		if (strstr(low, "pump"))
			return true;
	}
	if (!o)
		return false;
	if (o->enable == 0) /* nct67xx / most hwmon: 0 = full speed, no control */
		return true;
	if (o->enable == 1 && o->pwm >= 250)
		return true;
	if (o->npoints > 0) {
		bool all_full = true;
		for (int i = 0; i < o->npoints && i < 16; i++)
			if (o->point_pwm[i] < 250)
				all_full = false;
		if (all_full)
			return true;
	}
	if (o->rpm >= 2500 && o->pwm >= 250)
		return true;
	return false;
}

int fb_effective_min(const FbFanCfg *cfg, FbClass cls, bool is_pump, int bios_min_pct,
		     int hw_min_pct)
{
	int m = cls == FB_CLASS_GPU ? FB_GPU_DEFAULT_MIN_PCT : FB_DEFAULT_MIN_PCT;
	if (cfg && cfg->min_pct >= 0)
		m = cfg->min_pct;
	else if (bios_min_pct > m)
		m = bios_min_pct; /* never quieter than the board vendor allowed */
	if (hw_min_pct > m)
		m = hw_min_pct; /* e.g. NVML reports 30 % on many cards */
	if (is_pump && m < FB_PUMP_MIN_PCT)
		m = FB_PUMP_MIN_PCT;
	return CLAMP(m, 0, 100);
}
