/* SPDX-License-Identifier: MIT */
/* Unit tests (curve math, hysteresis, config validation, pump protection) and
 * integration tests against a mock hwmon tree in a temp dir: never real hardware. */
#include "config.h"
#include "curve.h"
#include "engine.h"
#include "sysfs.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

/* ---------- helpers ---------- */

static FbCurve C(const char *s)
{
	FbCurve c;
	g_assert_true(fb_curve_parse(s, &c, NULL));
	return c;
}

static void wf(const char *root, const char *rel, const char *val)
{
	g_autofree char *p = g_build_filename(root, rel, NULL);
	g_autofree char *d = g_path_get_dirname(p);
	g_assert_cmpint(g_mkdir_with_parents(d, 0755), ==, 0);
	g_autofree char *v = g_strdup_printf("%s\n", val);
	g_assert_true(g_file_set_contents(p, v, -1, NULL));
}

static void wl(const char *root, const char *rel, long v)
{
	char b[32];
	snprintf(b, sizeof b, "%ld", v);
	wf(root, rel, b);
}

static long rl(const char *root, const char *rel)
{
	g_autofree char *p = g_build_filename(root, rel, NULL);
	long v = -999;
	g_assert_true(fb_read_long(p, &v));
	return v;
}

#define NCT "sys/class/hwmon/hwmon3/"
#define CORE "sys/class/hwmon/hwmon4/"

/* The owner's board as it looks with BIOS settings: two case fans on a Smart Fan IV
 * curve, an AIO pump flat at 100 %, an empty fan7 header. */
static char *mock_tree(void)
{
	char *root = g_dir_make_tmp("fanbar-test-XXXXXX", NULL);
	g_assert_nonnull(root);
	wf(root, "sys/class/dmi/id/board_name", "ROG STRIX B760-I GAMING WIFI");
	wf(root, CORE "name", "coretemp");
	wf(root, CORE "temp1_label", "Package id 0");
	wl(root, CORE "temp1_input", 50000);
	wf(root, NCT "name", "nct6798");
	wl(root, NCT "temp9_input", 50000);
	static const int bios_t[5] = { 20000, 45000, 65000, 70000, 125000 };
	static const int bios_p[5] = { 51, 102, 178, 255, 255 };
	int chans[3] = { 1, 2, 6 };
	for (int c = 0; c < 3; c++) {
		int n = chans[c];
		char rel[96];
		bool pump = n == 6;
		snprintf(rel, sizeof rel, NCT "pwm%d", n);
		wl(root, rel, pump ? 255 : 102);
		snprintf(rel, sizeof rel, NCT "pwm%d_enable", n);
		wl(root, rel, 5);
		snprintf(rel, sizeof rel, NCT "pwm%d_temp_sel", n);
		wl(root, rel, 9);
		snprintf(rel, sizeof rel, NCT "pwm%d_step_up_time", n);
		wl(root, rel, 0);
		snprintf(rel, sizeof rel, NCT "pwm%d_step_down_time", n);
		wl(root, rel, 0);
		snprintf(rel, sizeof rel, NCT "pwm%d_temp_tolerance", n);
		wl(root, rel, 0);
		snprintf(rel, sizeof rel, NCT "fan%d_input", n);
		wl(root, rel, pump ? 3000 : 1000);
		for (int k = 1; k <= 5; k++) {
			snprintf(rel, sizeof rel, NCT "pwm%d_auto_point%d_temp", n, k);
			wl(root, rel, pump ? (k == 1 ? 0 : 100000) : bios_t[k - 1]);
			snprintf(rel, sizeof rel, NCT "pwm%d_auto_point%d_pwm", n, k);
			wl(root, rel, pump ? 255 : bios_p[k - 1]);
		}
	}
	wl(root, NCT "fan7_input", 0);
	return root;
}

static void rm_rf(const char *path)
{
	GDir *d = g_dir_open(path, 0, NULL);
	if (d) {
		const char *n;
		while ((n = g_dir_read_name(d))) {
			g_autofree char *c = g_build_filename(path, n, NULL);
			if (g_file_test(c, G_FILE_TEST_IS_DIR) && !g_file_test(c, G_FILE_TEST_IS_SYMLINK))
				rm_rf(c);
			else
				g_unlink(c);
		}
		g_dir_close(d);
	}
	g_rmdir(path);
}

typedef struct {
	char *root, *state, *conf, *pcq;
	FbEngine *e;
} Fx;

static void fx_open(Fx *x)
{
	FbOptions o = { .sysfs_root = x->root, .state_dir = x->state, .config_path = x->conf,
			.pcquiet_dir = x->pcq, .use_nvml = false };
	GError *err = NULL;
	x->e = fb_engine_new(&o, &err);
	g_assert_no_error(err);
	g_assert_nonnull(x->e);
}

static void fx_init(Fx *x)
{
	memset(x, 0, sizeof *x);
	x->root = mock_tree();
	x->state = g_build_filename(x->root, "var/lib/fanbar", NULL);
	x->conf = g_build_filename(x->root, "etc/fanbar.conf", NULL);
}

/* Opt-in hardware mode: the chip runs the curves itself. */
#define HW_CONF "[general]\nhardware_curves=true\n"
static void fx_init_hw(Fx *x)
{
	fx_init(x);
	wf(x->root, "etc/fanbar.conf", HW_CONF);
}

static void fx_done(Fx *x)
{
	fb_engine_free(x->e);
	rm_rf(x->root);
	g_free(x->root);
	g_free(x->state);
	g_free(x->conf);
	g_free(x->pcq);
}

static void points_eq(const char *root, int ch, const int *t, const int *p, int n)
{
	for (int k = 1; k <= n; k++) {
		char rel[96];
		snprintf(rel, sizeof rel, NCT "pwm%d_auto_point%d_temp", ch, k);
		g_assert_cmpint(rl(root, rel), ==, t[k - 1]);
		snprintf(rel, sizeof rel, NCT "pwm%d_auto_point%d_pwm", ch, k);
		g_assert_cmpint(rl(root, rel), ==, p[k - 1]);
	}
}

static const int BIOS_T[5] = { 20000, 45000, 65000, 70000, 125000 };
static const int BIOS_P[5] = { 51, 102, 178, 255, 255 };
static const int PUMP_T[5] = { 0, 100000, 100000, 100000, 100000 };
static const int PUMP_P[5] = { 255, 255, 255, 255, 255 };

/* ---------- curve math ---------- */

static void test_curve_eval(void)
{
	FbCurve c = C("40:30,60:50,80:100");
	g_assert_cmpint(fb_curve_eval(&c, 20), ==, 30);
	g_assert_cmpint(fb_curve_eval(&c, 40), ==, 30);
	g_assert_cmpint(fb_curve_eval(&c, 50), ==, 40);
	g_assert_cmpint(fb_curve_eval(&c, 70), ==, 75);
	g_assert_cmpint(fb_curve_eval(&c, 80), ==, 100);
	g_assert_cmpint(fb_curve_eval(&c, 120), ==, 100);
	g_assert_cmpint(fb_curve_eval(&c, 45.5), ==, 36);
}

static void test_curve_validate(void)
{
	FbCurve c;
	GError *err = NULL;
	g_assert_false(fb_curve_parse("40:30", &c, &err)); /* one point */
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("40:30,40:50", &c, &err)); /* same temp */
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("40:60,60:50", &c, &err)); /* speed drops */
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("40:30,60:101", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("-5:30,60:50", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("40:30,130:50", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("1:1,2:2,3:3,4:4,5:5,6:6,7:7,8:8,9:9", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("40:30;60:50", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("abc", &c, &err));
	g_clear_error(&err);
	g_assert_false(fb_curve_parse("", &c, &err));
	g_clear_error(&err);
	g_assert_true(fb_curve_parse(" 40:30, 60:50 ,80:100", &c, &err));
	g_autofree char *s = fb_curve_to_string(&c);
	g_assert_cmpstr(s, ==, "40:30,60:50,80:100");
}

static void test_curve_resample(void)
{
	FbCurve in = C("30:20,90:80"), out;
	fb_curve_resample(&in, 4, &out);
	g_assert_cmpint(out.n, ==, 4);
	g_assert_cmpint(out.p[0].temp, ==, 30);
	g_assert_cmpint(out.p[1].temp, ==, 50);
	g_assert_cmpint(out.p[1].pct, ==, 40);
	g_assert_cmpint(out.p[3].temp, ==, 90);
	g_assert_cmpint(out.p[3].pct, ==, 80);
	g_assert_true(fb_curve_validate(&out, NULL));
	/* narrow curves still produce strictly increasing temperatures */
	FbCurve narrow = C("50:40,52:60");
	fb_curve_resample(&narrow, 4, &out);
	g_assert_true(fb_curve_validate(&out, NULL));
}

static void test_clamp(void)
{
	g_assert_cmpint(fb_clamp_pct(10, 20, false), ==, 20);
	g_assert_cmpint(fb_clamp_pct(0, 20, false), ==, 20);
	g_assert_cmpint(fb_clamp_pct(0, 0, false), ==, 1); /* never stop a non-stop-safe fan */
	g_assert_cmpint(fb_clamp_pct(0, 20, true), ==, 0);
	g_assert_cmpint(fb_clamp_pct(10, 20, true), ==, 20);
	g_assert_cmpint(fb_clamp_pct(150, 20, false), ==, 100);
	g_assert_cmpint(fb_clamp_pct(55, 20, false), ==, 55);
	FbCurve c = C("30:0,50:10,70:100");
	fb_curve_floor(&c, 25, false);
	g_assert_cmpint(c.p[0].pct, ==, 25);
	g_assert_cmpint(c.p[1].pct, ==, 25);
	g_assert_true(fb_curve_validate(&c, NULL));
}

static void test_hysteresis(void)
{
	FbCurve c = C("40:20,80:100"); /* 2 % per degree */
	FbSoftState s = { 0 };
	g_assert_cmpint(fb_soft_step(&s, &c, 60, 3, 100, 100, 20, false), ==, 60);
	g_assert_cmpint(fb_soft_step(&s, &c, 62, 3, 100, 100, 20, false), ==, 64); /* up at once */
	g_assert_cmpint(fb_soft_step(&s, &c, 60, 3, 100, 100, 20, false), ==, 64); /* within 3 C */
	g_assert_cmpint(fb_soft_step(&s, &c, 59.5, 3, 100, 100, 20, false), ==, 64);
	g_assert_cmpint(fb_soft_step(&s, &c, 58, 3, 100, 100, 20, false), ==, 62); /* 58+3=61 */
	g_assert_cmpint(fb_soft_step(&s, &c, 63, 3, 100, 100, 20, false), ==, 66);
}

static void test_ramp(void)
{
	FbCurve c = C("40:20,80:100");
	FbSoftState s = { 0 };
	g_assert_cmpint(fb_soft_step(&s, &c, 40, 0, 15, 5, 20, false), ==, 20);
	g_assert_cmpint(fb_soft_step(&s, &c, 90, 0, 15, 5, 20, false), ==, 35);
	g_assert_cmpint(fb_soft_step(&s, &c, 90, 0, 15, 5, 20, false), ==, 50);
	for (int i = 0; i < 5; i++)
		fb_soft_step(&s, &c, 90, 0, 15, 5, 20, false);
	g_assert_cmpint(s.pct, ==, 100);
	g_assert_cmpint(fb_soft_step(&s, &c, 40, 0, 15, 5, 20, false), ==, 95);
	for (int i = 0; i < 40; i++)
		fb_soft_step(&s, &c, 40, 0, 15, 5, 20, false);
	g_assert_cmpint(s.pct, ==, 20); /* never below the floor */
}

static void test_stop_safe_ramp(void)
{
	FbCurve c = C("40:0,80:100");
	FbSoftState s = { 0 };
	fb_soft_step(&s, &c, 60, 0, 100, 10, 20, true);
	g_assert_cmpint(s.pct, ==, 50);
	int seen_floor = 0;
	for (int i = 0; i < 10; i++) {
		fb_soft_step(&s, &c, 30, 0, 100, 10, 20, true);
		g_assert_true(s.pct == 0 || s.pct >= 20);
		if (s.pct == 20)
			seen_floor = 1;
	}
	g_assert_true(seen_floor);
	g_assert_cmpint(s.pct, ==, 0);
	/* the same curve on a fan that is not stop-safe never reaches 0 */
	FbSoftState t = { 0 };
	for (int i = 0; i < 20; i++)
		fb_soft_step(&t, &c, 30, 0, 100, 10, 20, false);
	g_assert_cmpint(t.pct, ==, 20);
}

static void test_pwm_conv(void)
{
	g_assert_cmpint(fb_pct_to_pwm(0), ==, 0);
	g_assert_cmpint(fb_pct_to_pwm(100), ==, 255);
	g_assert_cmpint(fb_pct_to_pwm(35), ==, 89);
	g_assert_cmpint(fb_pwm_to_pct(255), ==, 100);
	g_assert_cmpint(fb_pwm_to_pct(51), ==, 20);
	for (int p = 0; p <= 100; p++)
		g_assert_cmpint(fb_pwm_to_pct(fb_pct_to_pwm(p)), ==, p);
}

/* ---------- config ---------- */

static void test_config_validation(void)
{
	g_autofree char *dir = g_dir_make_tmp("fanbar-conf-XXXXXX", NULL);
	g_autofree char *path = g_build_filename(dir, "fanbar.conf", NULL);
	FbConfig c;
	GError *err = NULL;

	fb_config_init_defaults(&c);
	g_assert_true(fb_config_load(&c, path, &err)); /* missing file = defaults */
	g_assert_cmpint(c.cpu_crit, ==, 90);
	g_assert_cmpint(c.gpu_crit, ==, 85);

	g_file_set_contents(path, "[general]\ncpu_critical=120\n", -1, NULL);
	g_assert_false(fb_config_load(&c, path, &err));
	g_assert_nonnull(strstr(err->message, "cpu_critical"));
	g_clear_error(&err);
	g_assert_cmpint(c.cpu_crit, ==, 90); /* a bad file changes nothing */

	g_file_set_contents(path, "[general]\ninterval_ms=fast\n", -1, NULL);
	g_assert_false(fb_config_load(&c, path, &err));
	g_clear_error(&err);

	g_file_set_contents(path, "[fan bad id!]\nmin_percent=30\n", -1, NULL);
	g_assert_false(fb_config_load(&c, path, &err));
	g_clear_error(&err);

	g_file_set_contents(path, "[fan nct6798/pwm1]\nmin_percent=130\n", -1, NULL);
	g_assert_false(fb_config_load(&c, path, &err));
	g_clear_error(&err);

	g_file_set_contents(path,
			    "[general]\ncpu_critical=85\ngpu_critical=80\n"
			    "[fan nct6798/pwm6]\nallow_control=true\nmin_percent=40\n",
			    -1, NULL);
	g_assert_true(fb_config_load(&c, path, &err));
	g_assert_no_error(err);
	g_assert_cmpint(c.cpu_crit, ==, 85);
	const FbFanCfg *f = fb_config_fan(&c, "nct6798/pwm6");
	g_assert_cmpint(f->allow_control, ==, 1);
	g_assert_cmpint(f->min_pct, ==, 40);
	g_assert_cmpint(fb_config_fan(&c, "nope")->min_pct, ==, -1);
	fb_config_clear(&c);
	g_unlink(path);
	g_rmdir(dir);
}

static void test_ids_labels(void)
{
	g_assert_true(fb_valid_fan_id("nct6798/pwm1"));
	g_assert_true(fb_valid_fan_id("amdgpu-0000:03:00.0/pwm1"));
	g_assert_false(fb_valid_fan_id(""));
	g_assert_false(fb_valid_fan_id("a b"));
	g_assert_false(fb_valid_fan_id("x]\n[general"));
	g_assert_true(fb_valid_label("Front fans"));
	g_assert_true(fb_valid_label("Ventilateur arrière"));
	g_assert_false(fb_valid_label(""));
	g_assert_false(fb_valid_label("a\nb"));
	g_assert_false(fb_valid_label("12345678901234567890123456789012345678901"));
}

static void test_pump_detection(void)
{
	FbOriginal normal = { .enable = 5, .pwm = 102, .npoints = 5,
			      .point_pwm = { 51, 102, 178, 255, 255 }, .rpm = 1000 };
	FbOriginal flat = { .enable = 5, .pwm = 255, .npoints = 5,
			    .point_pwm = { 255, 255, 255, 255, 255 }, .rpm = 3000 };
	FbOriginal manual_full = { .enable = 1, .pwm = 255, .rpm = 1200 };
	FbOriginal full_mode = { .enable = 0, .pwm = 255, .rpm = 1200 };
	FbOriginal fast = { .enable = 2, .pwm = 255, .rpm = 3000 };
	FbOriginal manual_half = { .enable = 1, .pwm = 128, .rpm = 800 };
	g_assert_false(fb_is_pump_like("Case fan 1", &normal));
	g_assert_true(fb_is_pump_like("Case fan 1", &flat));
	g_assert_true(fb_is_pump_like(NULL, &manual_full));
	g_assert_true(fb_is_pump_like(NULL, &full_mode));
	g_assert_true(fb_is_pump_like(NULL, &fast));
	g_assert_false(fb_is_pump_like(NULL, &manual_half));
	g_assert_true(fb_is_pump_like("AIO_PUMP", &normal));
	g_assert_true(fb_is_pump_like("W_Pump+", NULL));
	g_assert_false(fb_is_pump_like(NULL, NULL));

	FbFanCfg optin = { -1, -1, 1, -1 }, low = { 10, -1, 1, -1 };
	g_assert_cmpint(fb_effective_min(&optin, FB_CLASS_CHIP, true, 100, 0), ==, 100);
	g_assert_cmpint(fb_effective_min(&low, FB_CLASS_CHIP, true, 100, 0), ==, FB_PUMP_MIN_PCT);
	g_assert_cmpint(fb_effective_min(NULL, FB_CLASS_CHIP, false, 20, 0), ==, 20);
	g_assert_cmpint(fb_effective_min(NULL, FB_CLASS_CHIP, false, 35, 0), ==, 35);
	g_assert_cmpint(fb_effective_min(NULL, FB_CLASS_GPU, false, -1, 30), ==, 30);
	g_assert_cmpint(fb_effective_min(&low, FB_CLASS_CHIP, false, 35, 0), ==, 10);
}

/* ---------- integration (mock hwmon tree) ---------- */

static void test_discovery_and_protection(void)
{
	Fx x;
	fx_init(&x);
	fx_open(&x);
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(json, "\"id\":\"nct6798/pwm1\",\"label\":\"Case fan 1\""));
	g_assert_nonnull(strstr(json, "\"id\":\"nct6798/pwm6\",\"label\":\"AIO pump\""));
	g_assert_null(strstr(json, "fan7")); /* empty header hidden */
	g_assert_cmpint(fb_engine_fan_count(x.e), ==, 3);
	char *pump = strstr(json, "\"id\":\"nct6798/pwm6\"");
	g_assert_nonnull(strstr(pump, "\"protected\":true,\"controllable\":false"));
	/* original settings saved on first run */
	g_autofree char *orig = g_build_filename(x.state, "original.ini", NULL);
	g_assert_true(g_file_test(orig, G_FILE_TEST_EXISTS));
	GError *err = NULL;
	g_assert_false(fb_engine_set_curve(x.e, "nct6798/pwm6", "20:60,60:100", &err));
	g_clear_error(&err);
	g_assert_false(fb_engine_set_curve(x.e, "nope/pwm1", "20:60,60:100", &err));
	g_clear_error(&err);
	fx_done(&x);
}

static void test_profiles_hardware_curve(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;

	g_assert_true(fb_engine_set_profile(x.e, "quiet", &err));
	/* quiet = 40:35,55:57,70:78,85:100 written into the chip's first 4 points */
	int qt[5] = { 40000, 55000, 70000, 85000, 125000 };
	int qp[5] = { 89, 145, 199, 255, 255 };
	points_eq(x.root, 1, qt, qp, 5);
	points_eq(x.root, 2, qt, qp, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm1_step_down_time"), ==, 300);
	points_eq(x.root, 6, PUMP_T, PUMP_P, 5); /* pump untouched */

	g_assert_true(fb_engine_set_fixed(x.e, 5, &err)); /* below the 20 % floor */
	int fp[4] = { 51, 51, 51, 51 };
	for (int k = 1; k <= 4; k++) {
		char rel[96];
		snprintf(rel, sizeof rel, NCT "pwm1_auto_point%d_pwm", k);
		g_assert_cmpint(rl(x.root, rel), ==, fp[k - 1]);
	}
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point5_temp"), ==, 125000); /* crit kept */

	g_assert_true(fb_engine_set_fixed(x.e, 70, &err));
	g_assert_cmpint(rl(x.root, NCT "pwm2_auto_point1_pwm"), ==, 179);

	g_assert_false(fb_engine_set_fixed(x.e, 101, &err));
	g_clear_error(&err);
	g_assert_false(fb_engine_set_profile(x.e, "turbo", &err));
	g_clear_error(&err);

	g_assert_true(fb_engine_set_profile(x.e, "auto", &err));
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	points_eq(x.root, 2, BIOS_T, BIOS_P, 5);
	points_eq(x.root, 6, PUMP_T, PUMP_P, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm1_step_down_time"), ==, 0);
	fx_done(&x);
}

static void test_custom_curve_and_labels(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;
	g_assert_false(fb_engine_set_curve(x.e, "nct6798/pwm1", "40:60,60:50", &err));
	g_clear_error(&err);
	g_assert_true(fb_engine_set_curve(x.e, "nct6798/pwm1", "30:10,50:40,70:70,90:100", &err));
	g_assert_true(fb_engine_set_profile(x.e, "custom", &err));
	/* 10 % is below the BIOS floor of 20 %: raised */
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 51);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point2_temp"), ==, 50000);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point2_pwm"), ==, 102);
	/* fan without a custom curve falls back to balanced (35:40,...) */
	g_assert_cmpint(rl(x.root, NCT "pwm2_auto_point1_temp"), ==, 35000);
	g_assert_cmpint(rl(x.root, NCT "pwm2_auto_point1_pwm"), ==, 102);

	g_assert_true(fb_engine_set_label(x.e, "nct6798/pwm1", "Front intake", &err));
	g_assert_false(fb_engine_set_label(x.e, "nct6798/pwm1", "bad\nlabel", &err));
	g_clear_error(&err);
	fb_engine_free(x.e);
	x.e = NULL;
	/* state survives a restart */
	fx_open(&x);
	g_assert_cmpint(fb_engine_profile(x.e), ==, FB_PROFILE_CUSTOM);
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(json, "\"label\":\"Front intake\""));
	g_assert_nonnull(strstr(json, "\"custom_curve\":\"30:10,50:40,70:70,90:100\""));
	fx_done(&x);
}

static void hot_ticks(Fx *x, long mc, int n)
{
	wl(x->root, CORE "temp1_input", mc);
	for (int i = 0; i < n; i++)
		fb_engine_tick(x->e);
}

/* Hardware mode: the override is a flat 100 % curve, never manual mode (the owner's
 * NCT6798 stays at the manual duty forever after a trip through manual mode). */
static void test_critical_override(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;
	g_assert_true(fb_engine_set_fixed(x.e, 30, &err));
	fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);

	/* one or two hot readings are a sensor spike, not a hot CPU */
	hot_ticks(&x, 95000, 2);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 77);
	hot_ticks(&x, 50000, 1);
	hot_ticks(&x, 95000, 2);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 77);
	hot_ticks(&x, 95000, 1); /* third in a row */
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);
	for (int k = 1; k <= 4; k++) {
		char rel[96];
		snprintf(rel, sizeof rel, NCT "pwm1_auto_point%d_pwm", k);
		g_assert_cmpint(rl(x.root, rel), ==, 255);
		snprintf(rel, sizeof rel, NCT "pwm2_auto_point%d_pwm", k);
		g_assert_cmpint(rl(x.root, rel), ==, 255);
	}
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point5_temp"), ==, 125000);
	points_eq(x.root, 6, PUMP_T, PUMP_P, 5);
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(json, "\"critical\":true"));

	hot_ticks(&x, 87000, 1); /* below 90 but within the 5 C release band */
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 255);

	hot_ticks(&x, 84000, 1);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 77);

	/* even in Auto, a critical temperature forces 100 % */
	g_assert_true(fb_engine_set_profile(x.e, "auto", &err));
	hot_ticks(&x, 91000, 3);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 255);
	hot_ticks(&x, 60000, 1);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	fx_done(&x);
}

static void test_drift_reapply(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;
	g_assert_true(fb_engine_set_profile(x.e, "balanced", &err));
	wl(x.root, NCT "pwm1_auto_point1_pwm", 20); /* someone else reprograms the chip */
	for (int i = 0; i < 15; i++)
		fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), ==, 102);
	fx_done(&x);
}

static void test_restore_all(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;
	g_assert_true(fb_engine_set_profile(x.e, "performance", &err));
	g_assert_cmpint(rl(x.root, NCT "pwm1_auto_point1_pwm"), !=, 51);
	fb_engine_restore(x.e); /* what SIGTERM and ExecStopPost do */
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	points_eq(x.root, 2, BIOS_T, BIOS_P, 5);
	/* a second process (fanbard --restore) with the same state dir does the same */
	g_assert_true(fb_engine_set_profile(x.e, "performance", &err));
	fb_engine_free(x.e);
	x.e = NULL;
	fx_open(&x);
	fb_engine_restore(x.e);
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	fx_done(&x);
}

static void test_pcquiet_import(void)
{
	Fx x;
	fx_init_hw(&x);
	/* the chip currently runs pc-quiet's curve; its backups hold the BIOS values,
	 * recorded under an older hwmon index */
	int pq_t[5] = { 40000, 55000, 70000, 85000, 125000 };
	int pq_p[5] = { 89, 144, 199, 255, 255 };
	for (int k = 1; k <= 5; k++) {
		char rel[96];
		snprintf(rel, sizeof rel, NCT "pwm1_auto_point%d_temp", k);
		wl(x.root, rel, pq_t[k - 1]);
		snprintf(rel, sizeof rel, NCT "pwm1_auto_point%d_pwm", k);
		wl(x.root, rel, pq_p[k - 1]);
	}
	x.pcq = g_build_filename(x.root, "var/lib/pc-quiet", NULL);
	GString *bak = g_string_new(NULL);
	for (int k = 1; k <= 5; k++)
		g_string_append_printf(bak, "/sys/class/hwmon/hwmon6/pwm1_auto_point%d_temp %d\n", k,
				       BIOS_T[k - 1]);
	for (int k = 1; k <= 5; k++)
		g_string_append_printf(bak, "/sys/class/hwmon/hwmon6/pwm1_auto_point%d_pwm %d\n", k,
				       BIOS_P[k - 1]);
	g_string_append(bak, "/sys/class/hwmon/hwmon6/pwm1_step_up_time 0\n"
			     "/sys/class/hwmon/hwmon6/pwm1_enable 5\n");
	g_autofree char *bakp = g_build_filename(x.pcq, "pwm1.bak", NULL);
	g_mkdir_with_parents(x.pcq, 0755);
	g_file_set_contents(bakp, bak->str, -1, NULL);
	g_string_free(bak, TRUE);

	fx_open(&x);
	/* first run on a pc-quiet machine starts in Quiet, not louder BIOS Auto */
	g_assert_cmpint(fb_engine_profile(x.e), ==, FB_PROFILE_QUIET);
	GError *err = NULL;
	g_assert_true(fb_engine_set_profile(x.e, "auto", &err));
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5); /* the real BIOS curve, not pc-quiet's */
	fx_done(&x);
}

static void test_pump_opt_in(void)
{
	Fx x;
	fx_init_hw(&x);
	wf(x.root, "etc/fanbar.conf", HW_CONF "[fan nct6798/pwm6]\nallow_control=true\n");
	fx_open(&x);
	g_autofree char *json = fb_engine_json(x.e);
	char *pump = strstr(json, "\"id\":\"nct6798/pwm6\"");
	g_assert_nonnull(strstr(pump, "\"protected\":true,\"controllable\":true"));
	GError *err = NULL;
	g_assert_true(fb_engine_set_fixed(x.e, 10, &err));
	/* opted-in pump: floor is its BIOS minimum (100 %), never below 60 % */
	g_assert_cmpint(rl(x.root, NCT "pwm6_auto_point1_pwm"), ==, 255);
	fx_done(&x);
}

static void test_software_channels(void)
{
	Fx x;
	fx_init(&x);
	/* a chip without hardware curves (it87 in manual-capable mode) and an AMD GPU */
	wf(x.root, "sys/class/hwmon/hwmon7/name", "it8686");
	wl(x.root, "sys/class/hwmon/hwmon7/pwm1", 128);
	wl(x.root, "sys/class/hwmon/hwmon7/pwm1_enable", 2);
	wl(x.root, "sys/class/hwmon/hwmon7/fan1_input", 900);
	wf(x.root, "sys/class/hwmon/hwmon8/name", "amdgpu");
	wl(x.root, "sys/class/hwmon/hwmon8/pwm1", 80);
	wl(x.root, "sys/class/hwmon/hwmon8/pwm1_enable", 2);
	wl(x.root, "sys/class/hwmon/hwmon8/fan1_input", 1100);
	wf(x.root, "sys/class/hwmon/hwmon8/temp2_label", "junction");
	wl(x.root, "sys/class/hwmon/hwmon8/temp2_input", 70000);
	/* an unknown driver is shown but never written */
	wf(x.root, "sys/class/hwmon/hwmon9/name", "mystery");
	wl(x.root, "sys/class/hwmon/hwmon9/pwm1", 99);
	wl(x.root, "sys/class/hwmon/hwmon9/pwm1_enable", 2);
	wl(x.root, "sys/class/hwmon/hwmon9/fan1_input", 700);
	fx_open(&x);
	GError *err = NULL;
	g_assert_true(fb_engine_set_profile(x.e, "balanced", &err));
	/* CPU 50 C on balanced chip curve 35:40,55:60 -> 55 % */
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon7/pwm1_enable"), ==, 1);
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon7/pwm1"), ==, fb_pct_to_pwm(55));
	/* GPU junction 70 C on balanced GPU curve 70:70 -> 70 % */
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon8/pwm1_enable"), ==, 1);
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon8/pwm1"), ==, fb_pct_to_pwm(70));
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon9/pwm1"), ==, 99);
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon9/pwm1_enable"), ==, 2);

	/* CPU jumps to 80 C: chip fans follow a smoothed CPU temperature (8 s time
	 * constant, 2 s ticks: 50 + 0.2 * 30 = 56 C -> 61 %) ... */
	wl(x.root, CORE "temp1_input", 80000);
	fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon7/pwm1"), ==, fb_pct_to_pwm(61));
	/* ... and get there within about half a minute, 15 % per tick at most */
	for (int i = 0; i < 15; i++)
		fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon7/pwm1"), >=, fb_pct_to_pwm(95));
	/* GPU critical (85 C) forces 100 % after three readings in a row */
	wl(x.root, "sys/class/hwmon/hwmon8/temp2_input", 86000);
	fb_engine_tick(x.e);
	fb_engine_tick(x.e);
	g_autofree char *j2 = fb_engine_json(x.e);
	g_assert_nonnull(strstr(strstr(j2, "\"id\":\"amdgpu/pwm1\""), "\"forced\":false"));
	fb_engine_tick(x.e);
	g_autofree char *j3 = fb_engine_json(x.e);
	g_assert_nonnull(strstr(strstr(j3, "\"id\":\"amdgpu/pwm1\""), "\"forced\":true"));
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon8/pwm1"), ==, 255);

	g_assert_true(fb_engine_set_profile(x.e, "auto", &err));
	g_assert_cmpint(rl(x.root, "sys/class/hwmon/hwmon7/pwm1_enable"), ==, 2);
	fx_done(&x);
}

/* Default mode on the owner's board: the NCT6798 does not follow Smart Fan IV curves
 * once Linux has touched it, so the daemon drives the case fans in manual mode and
 * Auto follows the saved BIOS curve in software. */
static void test_chip_software_default(void)
{
	Fx x;
	fx_init(&x);
	fx_open(&x);
	GError *err = NULL;
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(strstr(json, "\"id\":\"nct6798/pwm1\""), "\"mode\":\"software\""));
	g_assert_cmpint(fb_engine_profile(x.e), ==, FB_PROFILE_AUTO);

	/* Auto: BIOS curve 20:20,45:40,65:70,70:100 at 50 C, chip points untouched */
	FbCurve bios = C("20:20,45:40,65:70,70:100");
	fb_engine_apply(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 1);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), ==, fb_pct_to_pwm(fb_curve_eval(&bios, 50)));
	g_assert_cmpint(rl(x.root, NCT "pwm2"), ==, fb_pct_to_pwm(fb_curve_eval(&bios, 50)));
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm6_enable"), ==, 5); /* pump untouched */
	g_assert_cmpint(rl(x.root, NCT "pwm6"), ==, 255);
	points_eq(x.root, 6, PUMP_T, PUMP_P, 5);

	/* Auto keeps following the temperature (smoothed, 15 % per tick at most) */
	wl(x.root, CORE "temp1_input", 66000);
	for (int i = 0; i < 20; i++)
		fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), >=, fb_pct_to_pwm(fb_curve_eval(&bios, 64)));
	wl(x.root, CORE "temp1_input", 50000);
	for (int i = 0; i < 40; i++)
		fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), <=, fb_pct_to_pwm(fb_curve_eval(&bios, 54)));

	/* a profile: quiet 40:35,55:57,70:78,85:100 at 50 C (smoothing settled) */
	g_assert_true(fb_engine_set_profile(x.e, "quiet", &err));
	FbCurve quiet = C("40:35,55:57,70:78,85:100");
	long q = rl(x.root, NCT "pwm1");
	g_assert_cmpint(q, >=, fb_pct_to_pwm(fb_curve_eval(&quiet, 50)));
	g_assert_cmpint(q, <=, fb_pct_to_pwm(fb_curve_eval(&quiet, 52)));
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5); /* the chip's curve is never rewritten */

	/* critical: manual 100 %, then back to the curve */
	hot_ticks(&x, 95000, 3);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), ==, 255);
	g_assert_cmpint(rl(x.root, NCT "pwm2"), ==, 255);
	g_assert_cmpint(rl(x.root, NCT "pwm6_enable"), ==, 5);
	hot_ticks(&x, 50000, 1);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), <, 255);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 1);

	/* someone puts the header back on the chip's curve (BIOS on resume): retaken */
	wl(x.root, NCT "pwm1_enable", 5);
	wl(x.root, NCT "pwm1", 255);
	for (int i = 0; i < 15; i++)
		fb_engine_tick(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 1);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), <, 255);

	/* daemon stop: BIOS settings back, with the duty the BIOS curve asks for now */
	wl(x.root, CORE "temp1_input", 60000);
	g_free(fb_engine_json(x.e)); /* reads the current temperature */
	fb_engine_restore(x.e);
	g_assert_cmpint(rl(x.root, NCT "pwm1_enable"), ==, 5);
	points_eq(x.root, 1, BIOS_T, BIOS_P, 5);
	g_assert_cmpint(rl(x.root, NCT "pwm1"), ==, fb_pct_to_pwm(fb_curve_eval(&bios, 60)));
	g_assert_cmpint(rl(x.root, NCT "pwm6"), ==, 255);
	fx_done(&x);
}

/* The loop never reads fan speeds and publishes only state changes. */
static void test_loop_publishes_state_only(void)
{
	Fx x;
	fx_init_hw(&x);
	fx_open(&x);
	GError *err = NULL;
	g_assert_true(fb_engine_set_profile(x.e, "quiet", &err));
	g_free(fb_engine_json(x.e));
	g_assert_false(fb_engine_tick(x.e));
	wl(x.root, NCT "fan1_input", 1800); /* readings change: nothing to publish */
	wl(x.root, NCT "temp9_input", 70000);
	wl(x.root, CORE "temp1_input", 75000);
	g_assert_false(fb_engine_tick(x.e));
	/* the speed sensor can even vanish: the loop does not read it */
	g_autofree char *rp = g_build_filename(x.root, NCT "fan1_input", NULL);
	g_unlink(rp);
	g_assert_false(fb_engine_tick(x.e));
	wl(x.root, CORE "temp1_input", 95000); /* critical (third reading): a state change */
	g_assert_false(fb_engine_tick(x.e));
	g_assert_false(fb_engine_tick(x.e));
	g_assert_true(fb_engine_tick(x.e));
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(json, "\"critical\":true"));
	g_assert_false(fb_engine_tick(x.e));
	fx_done(&x);
}

/* Needs the fake NVML library (make check sets LD_LIBRARY_PATH and FAKE_NVML_DIR). */
static void test_nvml(void)
{
	const char *dir = g_getenv("FAKE_NVML_DIR");
	if (!dir) {
		g_test_skip("FAKE_NVML_DIR not set");
		return;
	}
	g_autofree char *tf = g_build_filename(dir, "temp", NULL);
	g_autofree char *f0 = g_build_filename(dir, "fan0", NULL);
	g_autofree char *f1 = g_build_filename(dir, "fan1", NULL);
	g_file_set_contents(tf, "70", -1, NULL);
	Fx x;
	fx_init(&x);
	FbOptions o = { .sysfs_root = x.root, .state_dir = x.state, .config_path = x.conf,
			.use_nvml = true };
	GError *err = NULL;
	x.e = fb_engine_new(&o, &err);
	g_assert_no_error(err);
	g_autofree char *json = fb_engine_json(x.e);
	g_assert_nonnull(strstr(json, "\"id\":\"nvidia0/fan0\",\"label\":\"RTX 3090 fan 1\""));
	g_assert_nonnull(strstr(json, "\"id\":\"nvidia0/fan1\""));

	fb_engine_apply(x.e); /* auto: hand both fans to the driver */
	g_autofree char *v = NULL;
	g_file_get_contents(f0, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "auto");
	g_clear_pointer(&v, g_free);

	g_assert_true(fb_engine_set_profile(x.e, "balanced", &err)); /* GPU 70:70 */
	g_file_get_contents(f1, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "70");
	g_clear_pointer(&v, g_free);

	g_assert_true(fb_engine_set_fixed(x.e, 10, &err)); /* below the card's 30 % floor */
	g_file_get_contents(f0, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "30");
	g_clear_pointer(&v, g_free);

	g_file_set_contents(tf, "88", -1, NULL); /* over gpu_critical (85), three readings */
	for (int i = 0; i < 3; i++)
		fb_engine_tick(x.e);
	g_file_get_contents(f0, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "100");
	g_clear_pointer(&v, g_free);

	g_file_set_contents(tf, "60", -1, NULL);
	fb_engine_tick(x.e);
	g_file_get_contents(f0, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "30");
	g_clear_pointer(&v, g_free);

	fb_engine_restore(x.e); /* daemon stop: driver auto again */
	g_file_get_contents(f1, &v, NULL, NULL);
	g_assert_cmpstr(v, ==, "auto");
	fx_done(&x);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);
	g_log_set_handler(NULL, G_LOG_LEVEL_MESSAGE | G_LOG_LEVEL_INFO, g_log_default_handler,
			  NULL);
	g_test_add_func("/curve/eval", test_curve_eval);
	g_test_add_func("/curve/validate", test_curve_validate);
	g_test_add_func("/curve/resample", test_curve_resample);
	g_test_add_func("/curve/clamp", test_clamp);
	g_test_add_func("/curve/hysteresis", test_hysteresis);
	g_test_add_func("/curve/ramp", test_ramp);
	g_test_add_func("/curve/stop-safe", test_stop_safe_ramp);
	g_test_add_func("/curve/pwm", test_pwm_conv);
	g_test_add_func("/config/validation", test_config_validation);
	g_test_add_func("/config/ids-labels", test_ids_labels);
	g_test_add_func("/safety/pump-detection", test_pump_detection);
	g_test_add_func("/engine/discovery", test_discovery_and_protection);
	g_test_add_func("/engine/profiles", test_profiles_hardware_curve);
	g_test_add_func("/engine/custom", test_custom_curve_and_labels);
	g_test_add_func("/engine/critical", test_critical_override);
	g_test_add_func("/engine/drift", test_drift_reapply);
	g_test_add_func("/engine/restore", test_restore_all);
	g_test_add_func("/engine/pc-quiet-import", test_pcquiet_import);
	g_test_add_func("/engine/pump-opt-in", test_pump_opt_in);
	g_test_add_func("/engine/software", test_software_channels);
	g_test_add_func("/engine/chip-software", test_chip_software_default);
	g_test_add_func("/engine/nvml", test_nvml);
	g_test_add_func("/engine/state-only", test_loop_publishes_state_only);
	return g_test_run();
}
