/* SPDX-License-Identifier: MIT */
#include "engine.h"

#include "nvml.h"
#include "sysfs.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_IDX 16
#define VERIFY_EVERY 15 /* ticks between drift checks (~30 s) */
#define CRIT_SAMPLES 3  /* consecutive hot readings before the 100 % override */
#define CPU_TAU_S 8.0   /* smoothing time constant of the CPU temperature for curves */
#define PUMP_RPM 2500

typedef enum {
	K_HW_CURVE,  /* chip runs our curve itself (nct67xx Smart Fan IV, opt-in) */
	K_HW_MANUAL, /* hwmon pwm driven by the daemon's software curve */
	K_NVML,      /* NVIDIA fan driven by the daemon's software curve */
	K_MONITOR,   /* read-only: tach without pwm, unknown driver, or GPU control off */
} Kind;

typedef struct {
	char *id, *label, *chip;
	Kind kind;
	FbClass cls;
	bool pump, controllable, stop_safe;
	int min_pct;
	/* hwmon */
	char *dir, *temp_path, *rpm_path;
	int idx, npoints, crit_temp;
	/* nvml */
	int gpu, gfan;
	/* runtime */
	int rpm, pct;
	double temp;
	bool hot, forced, touched, manual_set;
	int hot_count;  /* consecutive readings at or above the critical limit */
	FbSoftState soft;
	FbCurve bios;   /* BIOS Smart Fan curve, followed in software by Auto (n = 0: none) */
	FbCurve hw;     /* points we expect in the chip (k = npoints - 1) */
	int hw_enable;  /* enable value we expect, 0 = do not verify */
	int last_pct;   /* last software value written, -1 none */
} Fan;

struct FbEngine {
	char *root, *state_dir, *config_path, *pcquiet_dir;
	bool use_nvml, nvml;
	FbConfig cfg;
	FbState st;
	GPtrArray *fans;
	GKeyFile *orig;
	char *orig_path, *state_path, *board, *cpu_temp_path;
	double cpu_temp, cpu_ctl; /* raw, and smoothed for chip fan curves */
	bool cpu_hot, cpu_ctl_init;
	int cpu_hot_count;
	bool imported_pcquiet;
	unsigned ticks, last_rescan_tick;
	bool need_rescan;
	FbProfile pub_profile;
	bool pub_hot, published;
	int pub_forced;
};

/* Small per-board label map. Unknown boards fall back to driver labels. */
static const struct {
	const char *board, *chip;
	int idx;
	const char *label;
	bool pump;
} board_map[] = {
	{ "ROG STRIX B760-I", "nct6798", 1, "Case fan 1", false },
	{ "ROG STRIX B760-I", "nct6798", 2, "Case fan 2", false },
	{ "ROG STRIX B760-I", "nct6798", 6, "AIO pump", true },
};

/* ---------- helpers ---------- */

static char *P(const char *dir, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static char *P(const char *dir, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	g_autofree char *leaf = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	return g_build_filename(dir, leaf, NULL);
}

static long rd(const char *dir, long dflt, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
static long rd(const char *dir, long dflt, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	g_autofree char *leaf = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_autofree char *p = g_build_filename(dir, leaf, NULL);
	long v;
	return fb_read_long(p, &v) ? v : dflt;
}

static bool wr(const char *dir, long v, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
static bool wr(const char *dir, long v, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	g_autofree char *leaf = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_autofree char *p = g_build_filename(dir, leaf, NULL);
	if (fb_write_long(p, v))
		return true;
	g_warning("write %s=%ld failed: %s", p, v, g_strerror(errno));
	return false;
}

static void fan_free(gpointer p)
{
	Fan *f = p;
	g_free(f->id);
	g_free(f->label);
	g_free(f->chip);
	g_free(f->dir);
	g_free(f->temp_path);
	g_free(f->rpm_path);
	g_free(f);
}

static int hwmon_cmp(gconstpointer a, gconstpointer b)
{
	const char *x = *(const char *const *)a, *y = *(const char *const *)b;
	long nx = strtol(x + strspn(x, "hwmon"), NULL, 10);
	long ny = strtol(y + strspn(y, "hwmon"), NULL, 10);
	return nx < ny ? -1 : nx > ny;
}

static Fan *find_fan(FbEngine *e, const char *id)
{
	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		if (strcmp(f->id, id) == 0)
			return f;
	}
	return NULL;
}

static const char *fan_label(FbEngine *e, Fan *f)
{
	const char *l = g_hash_table_lookup(e->st.labels, f->id);
	return l ? l : f->label;
}

/* ---------- originals (BIOS settings) ---------- */

static void save_orig(FbEngine *e)
{
	GError *err = NULL;
	if (!g_key_file_save_to_file(e->orig, e->orig_path, &err)) {
		g_warning("cannot save %s: %s", e->orig_path, err->message);
		g_error_free(err);
	}
}

/* Import pc-quiet.sh backups ("<sysfs path> <value>" per line): they hold the BIOS
 * values from before pc-quiet changed the curve. Paths may name an old hwmon index,
 * so only the attribute name is used. */
static bool import_pcquiet(FbEngine *e, const char *group, int idx)
{
	if (!e->pcquiet_dir)
		return false;
	g_autofree char *file = P(e->pcquiet_dir, "pwm%d.bak", idx);
	g_autofree char *text = NULL;
	if (!g_file_get_contents(file, &text, NULL, NULL))
		return false;
	g_autofree char *prefix = g_strdup_printf("pwm%d_", idx);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	int n = 0;
	for (int i = 0; lines[i]; i++) {
		g_auto(GStrv) kv = g_strsplit(g_strstrip(lines[i]), " ", 2);
		if (!kv[0] || !kv[1])
			continue;
		g_autofree char *base = g_path_get_basename(kv[0]);
		if (!g_str_has_prefix(base, prefix))
			continue;
		const char *attr = base + strlen(prefix);
		char *end;
		long v = strtol(kv[1], &end, 10);
		if (end == kv[1])
			continue;
		int k;
		char what[8];
		if (sscanf(attr, "auto_point%d_%4s", &k, what) == 2 && k >= 1 && k <= MAX_IDX) {
			g_autofree char *key = g_strdup_printf("point%d_%s", k, what);
			g_key_file_set_int64(e->orig, group, key, v);
		} else if (!strcmp(attr, "enable") || !strcmp(attr, "step_up_time") ||
			   !strcmp(attr, "step_down_time") || !strcmp(attr, "temp_tolerance")) {
			g_key_file_set_int64(e->orig, group, attr, v);
		} else {
			continue;
		}
		n++;
	}
	if (n > 0) {
		g_key_file_set_string(e->orig, group, "source", "pc-quiet");
		e->imported_pcquiet = true;
		g_message("%s: imported BIOS settings from %s", group, file);
	}
	return n > 0;
}

static void backup_hwmon(FbEngine *e, const char *id, const char *dir, const char *chip, int idx,
			 int npoints)
{
	if (g_key_file_has_group(e->orig, id))
		return; /* keep the very first values forever */
	bool imported = g_str_has_prefix(chip, "nct6") && import_pcquiet(e, id, idx);
	const char *keys[] = { "enable", "step_up_time", "step_down_time", "temp_tolerance" };
	for (unsigned i = 0; i < G_N_ELEMENTS(keys); i++) {
		if (imported && g_key_file_has_key(e->orig, id, keys[i], NULL))
			continue;
		long v = rd(dir, LONG_MIN, "pwm%d_%s", idx, keys[i]);
		if (v != LONG_MIN)
			g_key_file_set_int64(e->orig, id, keys[i], v);
	}
	long v = rd(dir, LONG_MIN, "pwm%d", idx);
	if (v != LONG_MIN)
		g_key_file_set_int64(e->orig, id, "pwm", v);
	for (int k = 1; k <= npoints; k++) {
		char key[32];
		snprintf(key, sizeof key, "point%d_temp", k);
		if (!g_key_file_has_key(e->orig, id, key, NULL)) {
			long t = rd(dir, LONG_MIN, "pwm%d_auto_point%d_temp", idx, k);
			if (t != LONG_MIN)
				g_key_file_set_int64(e->orig, id, key, t);
		}
		snprintf(key, sizeof key, "point%d_pwm", k);
		if (!g_key_file_has_key(e->orig, id, key, NULL)) {
			long p = rd(dir, LONG_MIN, "pwm%d_auto_point%d_pwm", idx, k);
			if (p != LONG_MIN)
				g_key_file_set_int64(e->orig, id, key, p);
		}
	}
	long rpm = rd(dir, -1, "fan%d_input", idx);
	g_key_file_set_int64(e->orig, id, "rpm", rpm);
	save_orig(e);
	g_message("%s: saved original settings", id);
}

static long orig_get(FbEngine *e, const char *id, const char *key, long dflt)
{
	GError *err = NULL;
	gint64 v = g_key_file_get_int64(e->orig, id, key, &err);
	if (err) {
		g_error_free(err);
		return dflt;
	}
	return (long)v;
}

static FbOriginal orig_snapshot(FbEngine *e, const char *id, int npoints)
{
	FbOriginal o = { .enable = (int)orig_get(e, id, "enable", -1),
			 .pwm = (int)orig_get(e, id, "pwm", -1),
			 .rpm = (int)orig_get(e, id, "rpm", -1) };
	for (int k = 1; k <= npoints && k <= 16; k++) {
		char key[32];
		snprintf(key, sizeof key, "point%d_pwm", k);
		long v = orig_get(e, id, key, -1);
		if (v < 0)
			break;
		o.point_pwm[o.npoints++] = (int)v;
	}
	return o;
}

/* The BIOS curve from the saved original points, without the last (critical) point. */
static void bios_curve(FbEngine *e, Fan *f)
{
	FbCurve c = { 0 };
	for (int k = 1; k < f->npoints && c.n < FB_MAX_POINTS; k++) {
		char kt[32], kp[32];
		snprintf(kt, sizeof kt, "point%d_temp", k);
		snprintf(kp, sizeof kp, "point%d_pwm", k);
		long t = orig_get(e, f->id, kt, -1), p = orig_get(e, f->id, kp, -1);
		if (t < 0 || p < 0)
			break;
		c.p[c.n++] = (FbPoint){ (int)(t / 1000), fb_pwm_to_pct((int)p) };
	}
	if (!fb_curve_validate(&c, NULL))
		c.n = 0; /* pumps (flat 100 %) and odd BIOS tables: Auto restores instead */
	f->bios = c;
}

/* ---------- discovery ---------- */

static char *find_temp_by_label(const char *dir, const char *const *labels)
{
	for (int l = 0; labels[l]; l++) {
		for (int i = 1; i <= 32; i++) {
			g_autofree char *lp = P(dir, "temp%d_label", i);
			g_autofree char *lab = fb_read_line(lp);
			if (lab && strcmp(lab, labels[l]) == 0)
				return P(dir, "temp%d_input", i);
		}
	}
	return NULL;
}

static bool driver_controllable(const char *name)
{
	return g_str_has_prefix(name, "nct6") || g_str_has_prefix(name, "it8") ||
	       !strcmp(name, "amdgpu");
}

static void add_hwmon_channel(FbEngine *e, const char *dir, const char *name, const char *key,
			      int idx)
{
	Fan *f = g_new0(Fan, 1);
	f->id = g_strdup_printf("%s/pwm%d", key, idx);
	f->chip = g_strdup(name);
	f->dir = g_strdup(dir);
	f->idx = idx;
	f->cls = strcmp(name, "amdgpu") == 0 ? FB_CLASS_GPU : FB_CLASS_CHIP;
	f->last_pct = -1;
	g_autofree char *rpm = P(dir, "fan%d_input", idx);
	if (fb_exists(rpm))
		f->rpm_path = g_steal_pointer(&rpm);
	while (f->npoints < MAX_IDX) {
		g_autofree char *pp = P(dir, "pwm%d_auto_point%d_pwm", idx, f->npoints + 1);
		if (!fb_exists(pp))
			break;
		f->npoints++;
	}
	g_autofree char *en = P(dir, "pwm%d_enable", idx);
	bool has_enable = fb_exists(en);

	bool map_pump = false;
	for (unsigned i = 0; i < G_N_ELEMENTS(board_map); i++) {
		if (e->board && strstr(e->board, board_map[i].board) &&
		    !strcmp(name, board_map[i].chip) && board_map[i].idx == idx) {
			f->label = g_strdup(board_map[i].label);
			map_pump = board_map[i].pump;
		}
	}
	if (!f->label) {
		g_autofree char *lp = P(dir, "fan%d_label", idx);
		f->label = fb_read_line(lp);
		if (f->label && !*f->label)
			g_clear_pointer(&f->label, g_free);
	}
	if (!f->label) {
		if (f->cls == FB_CLASS_GPU) {
			f->label = g_strdup("Radeon GPU fan");
		} else {
			g_autofree char *up = g_ascii_strup(name, -1);
			f->label = g_strdup_printf("%s fan %d", up, idx);
		}
	}

	if (!driver_controllable(name) || !has_enable) {
		f->kind = K_MONITOR;
	} else {
		backup_hwmon(e, f->id, dir, name, idx, f->npoints);
		FbOriginal o = orig_snapshot(e, f->id, f->npoints);
		const FbFanCfg *fc = fb_config_fan(&e->cfg, f->id);
		f->pump = map_pump || fb_is_pump_like(f->label, &o) || fc->protect == 1;
		/* The BIOS ran this header on a Smart Fan IV curve. Some chips (the owner's
		 * NCT6798 on an ASUS B760-I) stop following any curve once Linux has touched
		 * them, so by default the daemon drives the fan and follows the curve itself. */
		bool sf4 = g_str_has_prefix(name, "nct6") && f->npoints >= 3 && o.enable == 5;
		f->kind = sf4 && e->cfg.hw_curves ? K_HW_CURVE : K_HW_MANUAL;
		int bios_min = -1;
		if (sf4) {
			for (int k = 0; k < o.npoints; k++)
				if (bios_min < 0 || fb_pwm_to_pct(o.point_pwm[k]) < bios_min)
					bios_min = fb_pwm_to_pct(o.point_pwm[k]);
			bios_curve(e, f);
		}
		f->controllable = !f->pump || fc->allow_control == 1;
		f->stop_safe = fc->stop_safe == 1 && !f->pump;
		f->min_pct = fb_effective_min(fc, f->cls, f->pump, bios_min, 0);
		if (f->npoints > 0)
			f->crit_temp = (int)(rd(dir, 125000, "pwm%d_auto_point%d_temp", idx,
						f->npoints) / 1000);
	}

	if (f->cls == FB_CLASS_GPU) {
		static const char *const gl[] = { "junction", "edge", NULL };
		f->temp_path = find_temp_by_label(dir, gl);
		if (!f->temp_path)
			f->temp_path = P(dir, "temp1_input");
	} else if (f->kind != K_MONITOR) {
		long sel = rd(dir, -1, "pwm%d_temp_sel", idx);
		g_autofree char *tp = P(dir, "temp%ld_input", sel);
		if (sel >= 1 && sel <= 32 && fb_exists(tp))
			f->temp_path = g_steal_pointer(&tp);
	}
	g_ptr_array_add(e->fans, f);
}

static void add_tach_only(FbEngine *e, const char *dir, const char *name, const char *key,
			  int idx)
{
	g_autofree char *rp = P(dir, "fan%d_input", idx);
	long rpm;
	if (!fb_read_long(rp, &rpm) || rpm <= 0)
		return; /* nothing plugged in */
	Fan *f = g_new0(Fan, 1);
	f->id = g_strdup_printf("%s/fan%d", key, idx);
	f->chip = g_strdup(name);
	g_autofree char *up = g_ascii_strup(name, -1);
	f->label = g_strdup_printf("%s fan %d", up, idx);
	f->kind = K_MONITOR;
	f->dir = g_strdup(dir);
	f->idx = idx;
	f->rpm_path = g_steal_pointer(&rp);
	f->last_pct = -1;
	g_ptr_array_add(e->fans, f);
}

static void discover_hwmon(FbEngine *e)
{
	g_autofree char *base = g_build_filename(e->root, "sys/class/hwmon", NULL);
	GDir *d = g_dir_open(base, 0, NULL);
	if (!d)
		return;
	g_autoptr(GPtrArray) ents = g_ptr_array_new_with_free_func(g_free);
	const char *n;
	while ((n = g_dir_read_name(d)))
		if (g_str_has_prefix(n, "hwmon"))
			g_ptr_array_add(ents, g_strdup(n));
	g_dir_close(d);
	g_ptr_array_sort(ents, hwmon_cmp);

	/* chips that share a driver name get the device name appended to their id */
	g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GPtrArray) chipnames = g_ptr_array_new_with_free_func(g_free);
	for (guint i = 0; i < ents->len; i++) {
		g_autofree char *dir = g_build_filename(base, ents->pdata[i], NULL);
		g_autofree char *np = g_build_filename(dir, "name", NULL);
		char *name = fb_read_line(np);
		if (!name)
			name = g_strdup("unknown");
		g_ptr_array_add(chipnames, name);
		int c = GPOINTER_TO_INT(g_hash_table_lookup(names, name));
		g_hash_table_replace(names, g_strdup(name), GINT_TO_POINTER(c + 1));
	}

	for (guint i = 0; i < ents->len; i++) {
		g_autofree char *dir = g_build_filename(base, ents->pdata[i], NULL);
		const char *name = chipnames->pdata[i];
		if (!fb_valid_fan_id(name))
			continue;
		g_autofree char *key = NULL;
		if (GPOINTER_TO_INT(g_hash_table_lookup(names, name)) > 1) {
			g_autofree char *dev = g_build_filename(dir, "device", NULL);
			g_autofree char *real = realpath(dev, NULL);
			g_autofree char *db = real ? g_path_get_basename(real)
						   : g_strdup(ents->pdata[i]);
			key = g_strdup_printf("%s-%s", name, db);
			if (!fb_valid_fan_id(key)) {
				g_free(key);
				key = g_strdup_printf("%s-%s", name, (char *)ents->pdata[i]);
			}
		} else {
			key = g_strdup(name);
		}

		if (!e->cpu_temp_path) {
			static const char *const intel[] = { "Package id 0", NULL };
			static const char *const amd[] = { "Tdie", "Tctl", NULL };
			if (!strcmp(name, "coretemp"))
				e->cpu_temp_path = find_temp_by_label(dir, intel);
			else if (!strcmp(name, "k10temp") || !strcmp(name, "zenpower"))
				e->cpu_temp_path = find_temp_by_label(dir, amd);
		}

		for (int idx = 1; idx <= MAX_IDX; idx++) {
			g_autofree char *pp = P(dir, "pwm%d", idx);
			if (fb_exists(pp))
				add_hwmon_channel(e, dir, name, key, idx);
			else
				add_tach_only(e, dir, name, key, idx);
		}
	}
}

static void discover_nvml(FbEngine *e)
{
	if (!e->use_nvml)
		return;
	if (!e->nvml)
		e->nvml = fb_nvml_open();
	if (!e->nvml)
		return;
	for (int g = 0; g < fb_nvml_gpu_count(); g++) {
		char name[96] = "NVIDIA GPU";
		fb_nvml_gpu_name(g, name, sizeof name);
		const char *shortn = name;
		if (g_str_has_prefix(shortn, "NVIDIA "))
			shortn += 7;
		if (g_str_has_prefix(shortn, "GeForce "))
			shortn += 8;
		int lo = 0, hi = 100;
		fb_nvml_minmax(g, &lo, &hi);
		int nf = fb_nvml_fan_count(g);
		for (int j = 0; j < nf; j++) {
			Fan *f = g_new0(Fan, 1);
			f->id = g_strdup_printf("nvidia%d/fan%d", g, j);
			f->chip = g_strdup(name);
			f->label = nf > 1 ? g_strdup_printf("%s fan %d", shortn, j + 1)
					  : g_strdup_printf("%s fan", shortn);
			f->kind = e->cfg.control_gpu ? K_NVML : K_MONITOR;
			f->cls = FB_CLASS_GPU;
			f->gpu = g;
			f->gfan = j;
			f->last_pct = -1;
			f->rpm = -1;
			const FbFanCfg *fc = fb_config_fan(&e->cfg, f->id);
			f->controllable = f->kind == K_NVML && fc->protect != 1;
			f->stop_safe = false; /* NVML never accepts 0 below the card's floor anyway */
			f->min_pct = fb_effective_min(fc, FB_CLASS_GPU, false, -1, lo);
			g_ptr_array_add(e->fans, f);
		}
	}
}

static void discover(FbEngine *e)
{
	g_clear_pointer(&e->cpu_temp_path, g_free);
	g_ptr_array_set_size(e->fans, 0);
	discover_hwmon(e);
	discover_nvml(e);
	if (!e->cpu_temp_path) {
		for (guint i = 0; i < e->fans->len && !e->cpu_temp_path; i++) {
			Fan *f = e->fans->pdata[i];
			if (f->cls == FB_CLASS_CHIP && f->temp_path)
				e->cpu_temp_path = g_strdup(f->temp_path);
		}
	}
	if (!e->cpu_temp_path)
		e->cpu_temp_path =
			g_build_filename(e->root, "sys/class/thermal/thermal_zone0/temp", NULL);
}

/* ---------- hardware writes ---------- */

static bool write_points(Fan *f, const int *temps_mc, const int *pwms, int n)
{
	/* Raise temperatures from the top and lower them from the bottom so points stay
	 * ordered at every step, whatever the chip held before. */
	for (int k = n; k >= 1; k--) {
		g_autofree char *p = P(f->dir, "pwm%d_auto_point%d_temp", f->idx, k);
		fb_write_long(p, temps_mc[k - 1]);
	}
	bool ok = true;
	for (int k = 1; k <= n; k++) {
		ok &= wr(f->dir, temps_mc[k - 1], "pwm%d_auto_point%d_temp", f->idx, k);
		ok &= wr(f->dir, pwms[k - 1], "pwm%d_auto_point%d_pwm", f->idx, k);
	}
	return ok;
}

static bool restore_fan(FbEngine *e, Fan *f)
{
	bool ok = true;
	f->forced = false;
	f->soft.init = false;
	f->last_pct = -1;
	f->manual_set = false;
	f->hw_enable = 0;
	if (f->kind == K_NVML) {
		ok = fb_nvml_fan_auto(f->gpu, f->gfan);
		f->touched = false;
		return ok;
	}
	if (f->kind != K_HW_CURVE && f->kind != K_HW_MANUAL)
		return true;
	if (!g_key_file_has_group(e->orig, f->id))
		return false;
	int temps[MAX_IDX], pwms[MAX_IDX], n = 0;
	for (int k = 1; k <= f->npoints; k++) {
		char kt[32], kp[32];
		snprintf(kt, sizeof kt, "point%d_temp", k);
		snprintf(kp, sizeof kp, "point%d_pwm", k);
		long t = orig_get(e, f->id, kt, -1), p = orig_get(e, f->id, kp, -1);
		if (t < 0 || p < 0)
			break;
		temps[n] = (int)t;
		pwms[n] = (int)p;
		n++;
	}
	if (n > 0)
		ok &= write_points(f, temps, pwms, n);
	const char *opt[] = { "step_up_time", "step_down_time", "temp_tolerance" };
	for (unsigned i = 0; i < G_N_ELEMENTS(opt); i++) {
		long v = orig_get(e, f->id, opt[i], -1);
		if (v >= 0) {
			g_autofree char *p = P(f->dir, "pwm%d_%s", f->idx, opt[i]);
			fb_write_long(p, v); /* best effort: some chips refuse these */
		}
	}
	if (f->kind == K_HW_MANUAL && f->bios.n > 0) {
		/* a chip that no longer follows its curve keeps the last duty it had: leave
		 * the one the BIOS curve asks for now rather than whatever we last set */
		g_autofree char *p = P(f->dir, "pwm%d", f->idx);
		fb_write_long(p, fb_pct_to_pwm(fb_curve_eval(&f->bios, e->cpu_temp)));
	}
	long en = orig_get(e, f->id, "enable", -1);
	long pwm = orig_get(e, f->id, "pwm", -1);
	if (en >= 0)
		ok &= wr(f->dir, en, "pwm%d_enable", f->idx);
	if (en == 1 && pwm >= 0)
		ok &= wr(f->dir, pwm, "pwm%d", f->idx);
	if (f->kind == K_HW_CURVE && n > 1) {
		/* remember what the chip should hold, so drift (pc-quiet, BIOS) is undone */
		f->hw.n = MIN(n - 1, FB_MAX_POINTS);
		for (int k = 0; k < f->hw.n; k++)
			f->hw.p[k] = (FbPoint){ temps[k] / 1000, pwms[k] };
		f->hw_enable = (int)en;
	}
	f->touched = false;
	if (!ok)
		e->need_rescan = true;
	return ok;
}

static void fan_curve(FbEngine *e, Fan *f, FbCurve *c)
{
	switch (e->st.profile) {
	case FB_PROFILE_FIXED:
		*c = (FbCurve){ 2, { { 0, e->st.fixed_pct }, { 100, e->st.fixed_pct } } };
		break;
	case FB_PROFILE_AUTO:
		if (f->bios.n > 0) {
			*c = f->bios;
			break;
		}
		fb_profile_curve(FB_PROFILE_BALANCED, f->cls, c);
		break;
	case FB_PROFILE_CUSTOM: {
		const FbCurve *u = g_hash_table_lookup(e->st.curves, f->id);
		if (u) {
			*c = *u;
			break;
		}
		fb_profile_curve(FB_PROFILE_BALANCED, f->cls, c);
		break;
	}
	default:
		if (!fb_profile_curve(e->st.profile, f->cls, c))
			fb_profile_curve(FB_PROFILE_BALANCED, f->cls, c);
	}
	fb_curve_floor(c, f->min_pct, f->stop_safe);
}

static bool apply_hw_curve(FbEngine *e, Fan *f)
{
	FbCurve c, r;
	fan_curve(e, f, &c);
	int k = MIN(f->npoints - 1, FB_MAX_POINTS); /* last point = chip's critical point */
	fb_curve_resample(&c, k, &r);
	int temps[FB_MAX_POINTS], pwms[FB_MAX_POINTS];
	for (int i = 0; i < r.n; i++) {
		int t = MIN(r.p[i].temp, f->crit_temp - (r.n - i));
		if (i > 0 && t <= temps[i - 1] / 1000)
			t = temps[i - 1] / 1000 + 1;
		r.p[i].temp = t;
		temps[i] = t * 1000;
		pwms[i] = fb_pct_to_pwm(r.p[i].pct);
		r.p[i].pct = pwms[i];
	}
	bool ok = write_points(f, temps, pwms, r.n);
	/* gentler ramps, like pc-quiet: only ever slower than what the chip had */
	struct { const char *a; long v; } soft[] = {
		{ "step_up_time", 100 }, { "step_down_time", 300 },
		{ "temp_tolerance", e->cfg.hysteresis * 1000L } };
	for (unsigned i = 0; i < G_N_ELEMENTS(soft); i++) {
		g_autofree char *p = P(f->dir, "pwm%d_%s", f->idx, soft[i].a);
		long cur;
		if (fb_read_long(p, &cur) && cur < soft[i].v)
			fb_write_long(p, soft[i].v);
	}
	if (rd(f->dir, -1, "pwm%d_enable", f->idx) != 5)
		ok &= wr(f->dir, 5, "pwm%d_enable", f->idx);
	f->hw = r;
	f->hw_enable = 5;
	f->touched = true;
	if (!ok)
		e->need_rescan = true;
	return ok;
}

static bool write_soft(FbEngine *e, Fan *f, int pct)
{
	bool ok = true;
	if (f->kind == K_NVML) {
		if (pct != f->last_pct)
			ok = fb_nvml_fan_set(f->gpu, f->gfan, pct);
	} else {
		if (!f->manual_set) {
			ok = wr(f->dir, 1, "pwm%d_enable", f->idx);
			f->manual_set = ok;
		}
		if (ok && pct != f->last_pct)
			ok = wr(f->dir, fb_pct_to_pwm(pct), "pwm%d", f->idx);
		if (!ok)
			e->need_rescan = true;
	}
	if (ok) {
		f->last_pct = pct;
		f->touched = true;
	}
	return ok;
}

static void force_full(FbEngine *e, Fan *f)
{
	f->forced = true;
	f->soft.init = false;
	if (f->kind == K_NVML || f->kind == K_HW_MANUAL) {
		f->last_pct = -1;
		write_soft(e, f, 100);
	} else if (f->kind == K_HW_CURVE) {
		/* a flat 100 % curve, not manual mode: some chips never leave the manual
		 * duty again after a trip through manual mode */
		for (int k = 1; k < f->npoints && k <= FB_MAX_POINTS; k++)
			wr(f->dir, 255, "pwm%d_auto_point%d_pwm", f->idx, k);
		if (rd(f->dir, -1, "pwm%d_enable", f->idx) != 5)
			wr(f->dir, 5, "pwm%d_enable", f->idx);
		f->hw_enable = 0;
		f->touched = true;
	}
	g_message("%s: critical temperature, forcing 100%%", f->id);
}

static double fan_control_temp(FbEngine *e, Fan *f)
{
	return f->cls == FB_CLASS_CHIP && f->kind != K_HW_CURVE ? e->cpu_ctl : f->temp;
}

/* Auto on a header the BIOS ran on a curve: the daemon follows that curve itself. */
static bool soft_auto(const Fan *f)
{
	return f->kind == K_HW_MANUAL && f->bios.n > 0;
}

static void soft_step(FbEngine *e, Fan *f)
{
	FbCurve c;
	fan_curve(e, f, &c);
	int pct = fb_soft_step(&f->soft, &c, fan_control_temp(e, f), e->cfg.hysteresis,
			       e->cfg.ramp_up, e->cfg.ramp_down, f->min_pct, f->stop_safe);
	write_soft(e, f, pct);
}

static void apply_fan(FbEngine *e, Fan *f)
{
	if (!f->controllable)
		return;
	if (f->forced) {
		force_full(e, f);
		return;
	}
	if (e->st.profile == FB_PROFILE_AUTO && !soft_auto(f)) {
		restore_fan(e, f);
		return;
	}
	if (f->kind == K_HW_CURVE) {
		apply_hw_curve(e, f);
	} else if (f->kind == K_HW_MANUAL || f->kind == K_NVML) {
		f->soft.init = false;
		soft_step(e, f);
	}
}

/* Has someone else (BIOS after resume, pc-quiet's resume hook) reprogrammed the chip? */
static bool hw_drifted(Fan *f)
{
	if (f->hw_enable == 0)
		return false;
	if (rd(f->dir, -1, "pwm%d_enable", f->idx) != f->hw_enable)
		return true;
	for (int k = 0; k < f->hw.n; k++) {
		long t = rd(f->dir, -1, "pwm%d_auto_point%d_temp", f->idx, k + 1);
		long p = rd(f->dir, -1, "pwm%d_auto_point%d_pwm", f->idx, k + 1);
		if (t / 1000 != f->hw.p[k].temp || p != f->hw.p[k].pct)
			return true;
	}
	return false;
}

/* ---------- sensors ---------- */

static bool read_temp(const char *path, double *out)
{
	long v;
	if (!path || !fb_read_long(path, &v))
		return false;
	*out = v / 1000.0;
	return true;
}

/* full = false is the control loop: only the temperatures that drive a decision
 * (CPU, and each GPU that has a software-driven fan). No fan speeds, no duty, no
 * readings for fans the chip drives itself. full = true is for GetState / --list. */
static void read_sensors(FbEngine *e, bool full)
{
	read_temp(e->cpu_temp_path, &e->cpu_temp);
	double gpu_temp[8] = { 0 };
	bool gpu_read[8] = { false };
	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		bool needed = f->controllable && f->cls == FB_CLASS_GPU;
		if (!full && !needed) {
			if (f->kind == K_HW_MANUAL)
				f->temp = e->cpu_temp;
			continue;
		}
		if (!f->dir) { /* NVML fan (controlled or monitor-only) */
			int g = CLAMP(f->gpu, 0, 7);
			if (!gpu_read[g]) {
				int t;
				gpu_read[g] = true;
				if (fb_nvml_temp(g, &t))
					gpu_temp[g] = t;
			}
			f->temp = gpu_temp[g];
			int pct;
			if (full && fb_nvml_fan_get(f->gpu, f->gfan, &pct))
				f->pct = pct;
			continue;
		}
		if (!read_temp(f->temp_path, &f->temp))
			f->temp = e->cpu_temp;
		if (!full)
			continue;
		long v;
		if (f->rpm_path && fb_read_long(f->rpm_path, &v))
			f->rpm = (int)v;
		if (f->kind != K_MONITOR && (v = rd(f->dir, -1, "pwm%d", f->idx)) >= 0)
			f->pct = fb_pwm_to_pct((int)v);
	}
}

/* Hot after CRIT_SAMPLES readings in a row at or above the limit (CPU sensors spike
 * for a single reading all the time); cool again once below limit - release. */
static bool update_hot(bool hot, int *count, double temp, int crit, int release)
{
	*count = temp >= crit ? MIN(*count + 1, CRIT_SAMPLES) : 0;
	if (*count >= CRIT_SAMPLES)
		return true;
	return hot && temp > crit - release;
}

/* Exponential smoothing of the CPU temperature that chip fan curves follow. */
static void smooth_cpu(FbEngine *e)
{
	double a = e->cfg.interval_ms / (e->cfg.interval_ms + CPU_TAU_S * 1000.0);
	if (!e->cpu_ctl_init)
		e->cpu_ctl = e->cpu_temp;
	else
		e->cpu_ctl += a * (e->cpu_temp - e->cpu_ctl);
	e->cpu_ctl_init = true;
}

/* Has someone else (BIOS after resume, pc-quiet) taken a software fan out of manual mode? */
static bool manual_drifted(Fan *f)
{
	return f->kind == K_HW_MANUAL && f->manual_set && rd(f->dir, -1, "pwm%d_enable", f->idx) != 1;
}

/* ---------- public API ---------- */

FbEngine *fb_engine_new(const FbOptions *opt, GError **err)
{
	char *bp = NULL;
	bool first_run;
	FbEngine *e = g_new0(FbEngine, 1);
	e->root = g_strdup(opt->sysfs_root ? opt->sysfs_root : "/");
	e->state_dir = g_strdup(opt->state_dir);
	e->config_path = g_strdup(opt->config_path);
	e->pcquiet_dir = g_strdup(opt->pcquiet_dir);
	e->use_nvml = opt->use_nvml;
	e->fans = g_ptr_array_new_with_free_func(fan_free);
	e->orig = g_key_file_new();
	fb_config_init_defaults(&e->cfg);
	fb_state_init(&e->st);

	GError *ce = NULL;
	if (!fb_config_load(&e->cfg, e->config_path, &ce)) {
		if (!opt->lenient_config) {
			g_propagate_error(err, ce);
			goto fail;
		}
		/* restoring BIOS settings must work even with a broken config file */
		g_warning("%s; using defaults", ce->message);
		g_error_free(ce);
	}
	if (g_mkdir_with_parents(e->state_dir, 0755) != 0) {
		g_set_error(err, G_FILE_ERROR, g_file_error_from_errno(errno), "%s: %s",
			    e->state_dir, g_strerror(errno));
		goto fail;
	}
	e->orig_path = g_build_filename(e->state_dir, "original.ini", NULL);
	e->state_path = g_build_filename(e->state_dir, "state.ini", NULL);
	GError *le = NULL;
	if (!g_key_file_load_from_file(e->orig, e->orig_path, G_KEY_FILE_KEEP_COMMENTS, &le)) {
		if (!g_error_matches(le, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
			g_propagate_prefixed_error(err, le, "%s: ", e->orig_path);
			goto fail;
		}
		g_error_free(le);
		g_key_file_set_comment(e->orig, NULL, NULL,
				       " Original fan settings saved by fanbar on first run.\n"
				       " 'Auto' and uninstall restore these. Do not edit.",
				       NULL);
	}
	first_run = !fb_exists(e->state_path);
	if (!fb_state_load(&e->st, e->state_path, err))
		goto fail;
	bp = g_build_filename(e->root, "sys/class/dmi/id/board_name", NULL);
	e->board = fb_read_line(bp);
	g_free(bp);

	discover(e);
	if (first_run && e->imported_pcquiet) {
		/* the machine already ran pc-quiet's curve: keep it as quiet as it was */
		e->st.profile = FB_PROFILE_QUIET;
	}
	if (first_run)
		fb_state_save(&e->st, e->state_path, NULL);
	read_sensors(e, true);
	smooth_cpu(e);
	return e;
fail:
	fb_engine_free(e);
	return NULL;
}

void fb_engine_free(FbEngine *e)
{
	if (!e)
		return;
	g_ptr_array_unref(e->fans);
	g_key_file_unref(e->orig);
	fb_config_clear(&e->cfg);
	fb_state_clear(&e->st);
	if (e->nvml)
		fb_nvml_close();
	g_free(e->root);
	g_free(e->state_dir);
	g_free(e->config_path);
	g_free(e->pcquiet_dir);
	g_free(e->orig_path);
	g_free(e->state_path);
	g_free(e->board);
	g_free(e->cpu_temp_path);
	g_free(e);
}

void fb_engine_apply(FbEngine *e)
{
	read_sensors(e, false);
	for (guint i = 0; i < e->fans->len; i++)
		apply_fan(e, e->fans->pdata[i]);
}

void fb_engine_restore(FbEngine *e)
{
	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		if (f->controllable || f->touched)
			restore_fan(e, f);
	}
}

void fb_engine_rescan(FbEngine *e)
{
	g_message("rescanning fans");
	discover(e);
	e->need_rescan = false;
	e->last_rescan_tick = e->ticks;
	fb_engine_apply(e);
}

static int forced_count(FbEngine *e)
{
	int n = 0;
	for (guint i = 0; i < e->fans->len; i++)
		n += ((Fan *)e->fans->pdata[i])->forced;
	return n;
}

/* The loop publishes state changes only (profile, critical override), never readings:
 * readings are read on demand by GetState. */
static bool state_changed(FbEngine *e)
{
	return !e->published || e->pub_profile != e->st.profile || e->pub_hot != e->cpu_hot ||
	       e->pub_forced != forced_count(e);
}

bool fb_engine_tick(FbEngine *e)
{
	e->ticks++;
	if (e->need_rescan && e->ticks - e->last_rescan_tick >= 5)
		fb_engine_rescan(e);
	read_sensors(e, false);
	smooth_cpu(e);
	e->cpu_hot = update_hot(e->cpu_hot, &e->cpu_hot_count, e->cpu_temp, e->cfg.cpu_crit,
				e->cfg.crit_release);
	bool verify = e->ticks % VERIFY_EVERY == 0;

	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		if (!f->controllable)
			continue;
		bool hot = f->cls == FB_CLASS_CHIP ? e->cpu_hot
						   : update_hot(f->hot, &f->hot_count, f->temp,
								e->cfg.gpu_crit, e->cfg.crit_release);
		f->hot = hot;
		if (verify && f->kind == K_HW_MANUAL && f->manual_set) {
			if (manual_drifted(f)) {
				g_message("%s: taken out of manual mode behind our back, taking it back",
					  f->id);
				f->manual_set = false;
				if (f->forced)
					force_full(e, f);
			}
			f->last_pct = -1; /* rewrite the duty now and then, in case it was changed */
		}
		if (hot && !f->forced) {
			force_full(e, f);
		} else if (!hot && f->forced) {
			f->forced = false;
			g_message("%s: temperature back to normal", f->id);
			apply_fan(e, f);
		} else if (f->forced) {
			continue;
		} else if ((f->kind == K_HW_MANUAL || f->kind == K_NVML) &&
			   (e->st.profile != FB_PROFILE_AUTO || soft_auto(f))) {
			soft_step(e, f);
		} else if (f->kind == K_HW_CURVE && verify && hw_drifted(f)) {
			g_message("%s: chip settings changed behind our back, re-applying", f->id);
			apply_fan(e, f);
		}
	}
	return state_changed(e);
}

bool fb_engine_set_profile(FbEngine *e, const char *name, GError **err)
{
	FbProfile p;
	if (!fb_profile_from_name(name, &p)) {
		g_set_error(err, FB_CONFIG_ERROR, 10, "unknown profile \"%s\"", name ? name : "");
		return false;
	}
	e->st.profile = p;
	if (!fb_state_save(&e->st, e->state_path, err))
		return false;
	g_message("profile: %s", fb_profile_name(p));
	fb_engine_apply(e);
	return true;
}

bool fb_engine_set_fixed(FbEngine *e, int pct, GError **err)
{
	if (pct < 0 || pct > 100) {
		g_set_error(err, FB_CONFIG_ERROR, 11, "fixed speed %d outside 0..100", pct);
		return false;
	}
	e->st.fixed_pct = pct;
	e->st.profile = FB_PROFILE_FIXED;
	if (!fb_state_save(&e->st, e->state_path, err))
		return false;
	g_message("profile: fixed %d%%", pct);
	fb_engine_apply(e);
	return true;
}

static Fan *controllable_fan(FbEngine *e, const char *id, GError **err)
{
	Fan *f = fb_valid_fan_id(id) ? find_fan(e, id) : NULL;
	if (!f) {
		g_set_error(err, FB_CONFIG_ERROR, 12, "no such fan \"%s\"", id ? id : "");
		return NULL;
	}
	return f;
}

bool fb_engine_set_curve(FbEngine *e, const char *id, const char *points, GError **err)
{
	Fan *f = controllable_fan(e, id, err);
	if (!f)
		return false;
	if (!f->controllable) {
		g_set_error(err, FB_CONFIG_ERROR, 13, "%s is protected or read-only", id);
		return false;
	}
	if (!points || !*points) {
		g_hash_table_remove(e->st.curves, id);
	} else {
		FbCurve c;
		if (!fb_curve_parse(points, &c, err))
			return false;
		g_hash_table_replace(e->st.curves, g_strdup(id), g_memdup2(&c, sizeof c));
	}
	if (!fb_state_save(&e->st, e->state_path, err))
		return false;
	if (e->st.profile == FB_PROFILE_CUSTOM)
		apply_fan(e, f);
	return true;
}

bool fb_engine_set_label(FbEngine *e, const char *id, const char *label, GError **err)
{
	Fan *f = controllable_fan(e, id, err);
	if (!f)
		return false;
	if (!label || !*label || strcmp(label, f->label) == 0) {
		g_hash_table_remove(e->st.labels, id);
	} else {
		if (!fb_valid_label(label)) {
			g_set_error(err, FB_CONFIG_ERROR, 14, "label must be 1..40 printable characters");
			return false;
		}
		g_hash_table_replace(e->st.labels, g_strdup(id), g_strdup(label));
	}
	return fb_state_save(&e->st, e->state_path, err);
}

FbProfile fb_engine_profile(FbEngine *e) { return e->st.profile; }
int fb_engine_interval_ms(FbEngine *e) { return e->cfg.interval_ms; }
int fb_engine_fan_count(FbEngine *e) { return (int)e->fans->len; }

static void json_str(GString *s, const char *v)
{
	g_string_append_c(s, '"');
	for (const char *p = v ? v : ""; *p; p++) {
		unsigned char ch = (unsigned char)*p;
		if (ch == '"' || ch == '\\')
			g_string_append_printf(s, "\\%c", ch);
		else if (ch < 0x20)
			g_string_append_printf(s, "\\u%04x", ch);
		else
			g_string_append_c(s, (char)ch);
	}
	g_string_append_c(s, '"');
}

static const char *kind_name(Kind k)
{
	switch (k) {
	case K_HW_CURVE: return "hardware";
	case K_HW_MANUAL:
	case K_NVML: return "software";
	default: return "monitor";
	}
}

char *fb_engine_json(FbEngine *e)
{
	read_sensors(e, true);
	GString *s = g_string_sized_new(2048);
	g_string_append_printf(s,
			       "{\"version\":1,\"profile\":\"%s\",\"fixed\":%d,\"cpu_temp\":%.1f,"
			       "\"cpu_critical\":%d,\"gpu_critical\":%d,\"critical\":%s,\"fans\":[",
			       fb_profile_name(e->st.profile), e->st.fixed_pct, e->cpu_temp,
			       e->cfg.cpu_crit, e->cfg.gpu_crit, e->cpu_hot ? "true" : "false");
	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		if (i)
			g_string_append_c(s, ',');
		g_string_append(s, "{\"id\":");
		json_str(s, f->id);
		g_string_append(s, ",\"label\":");
		json_str(s, fan_label(e, f));
		g_string_append(s, ",\"detected\":");
		json_str(s, f->label);
		g_string_append(s, ",\"chip\":");
		json_str(s, f->chip);
		g_string_append_printf(s,
				       ",\"class\":\"%s\",\"mode\":\"%s\",\"protected\":%s,"
				       "\"controllable\":%s,\"forced\":%s,\"min\":%d,\"stop_safe\":%s,"
				       "\"temp\":%.1f,\"percent\":%d",
				       f->cls == FB_CLASS_GPU ? "gpu" : "chip", kind_name(f->kind),
				       f->pump ? "true" : "false", f->controllable ? "true" : "false",
				       f->forced ? "true" : "false", f->min_pct,
				       f->stop_safe ? "true" : "false", fan_control_temp(e, f), f->pct);
		if (f->rpm >= 0 && (f->rpm_path || f->kind != K_NVML))
			g_string_append_printf(s, ",\"rpm\":%d", f->rpm);
		else
			g_string_append(s, ",\"rpm\":null");
		if (f->controllable) {
			FbCurve c, cu;
			fan_curve(e, f, &c);
			const FbCurve *u = g_hash_table_lookup(e->st.curves, f->id);
			if (u)
				cu = *u;
			else
				fb_profile_curve(FB_PROFILE_BALANCED, f->cls, &cu);
			g_autofree char *cs = fb_curve_to_string(&c);
			g_autofree char *us = fb_curve_to_string(&cu);
			g_string_append_printf(s, ",\"curve\":\"%s\",\"custom_curve\":\"%s\"", cs, us);
		}
		g_string_append_c(s, '}');
	}
	g_string_append(s, "]}");
	e->pub_profile = e->st.profile;
	e->pub_hot = e->cpu_hot;
	e->pub_forced = forced_count(e);
	e->published = true;
	return g_string_free(s, FALSE);
}

char *fb_engine_describe(FbEngine *e)
{
	GString *s = g_string_new(NULL);
	g_string_append_printf(s, "board: %s\ncpu temp: %.1f C (%s)\nprofile: %s\n",
			       e->board ? e->board : "?", e->cpu_temp,
			       e->cpu_temp_path ? e->cpu_temp_path : "-",
			       fb_profile_name(e->st.profile));
	for (guint i = 0; i < e->fans->len; i++) {
		Fan *f = e->fans->pdata[i];
		g_string_append_printf(s, "%-22s %-18s %-8s %5d rpm %3d%% %5.1f C  min %d%%%s%s\n",
				       f->id, fan_label(e, f), kind_name(f->kind), f->rpm, f->pct,
				       fan_control_temp(e, f), f->min_pct,
				       f->pump ? "  PUMP (protected)" : "",
				       !f->controllable && !f->pump ? "  read-only" : "");
	}
	return g_string_free(s, FALSE);
}
