/* SPDX-License-Identifier: MIT */
#include "curve.h"

#include <math.h>
#include <stdlib.h>

G_DEFINE_QUARK(fanbar-curve-error, fb_curve_error)

int fb_curve_eval(const FbCurve *c, double temp)
{
	if (c->n <= 0)
		return 100;
	if (temp <= c->p[0].temp)
		return c->p[0].pct;
	for (int i = 1; i < c->n; i++) {
		const FbPoint *a = &c->p[i - 1], *b = &c->p[i];
		if (temp <= b->temp) {
			double f = (temp - a->temp) / (double)(b->temp - a->temp);
			return (int)lround(a->pct + f * (b->pct - a->pct));
		}
	}
	return c->p[c->n - 1].pct;
}

bool fb_curve_validate(const FbCurve *c, GError **err)
{
	if (c->n < FB_MIN_POINTS || c->n > FB_MAX_POINTS) {
		g_set_error(err, FB_CURVE_ERROR, 1, "curve needs %d..%d points, got %d",
			    FB_MIN_POINTS, FB_MAX_POINTS, c->n);
		return false;
	}
	for (int i = 0; i < c->n; i++) {
		const FbPoint *p = &c->p[i];
		if (p->temp < FB_TEMP_MIN || p->temp > FB_TEMP_MAX) {
			g_set_error(err, FB_CURVE_ERROR, 2, "point %d: temperature %d outside %d..%d C",
				    i + 1, p->temp, FB_TEMP_MIN, FB_TEMP_MAX);
			return false;
		}
		if (p->pct < 0 || p->pct > 100) {
			g_set_error(err, FB_CURVE_ERROR, 3, "point %d: speed %d outside 0..100 %%",
				    i + 1, p->pct);
			return false;
		}
		if (i > 0 && p->temp <= c->p[i - 1].temp) {
			g_set_error(err, FB_CURVE_ERROR, 4, "point %d: temperatures must increase", i + 1);
			return false;
		}
		if (i > 0 && p->pct < c->p[i - 1].pct) {
			g_set_error(err, FB_CURVE_ERROR, 5,
				    "point %d: speed must not drop as it gets hotter", i + 1);
			return false;
		}
	}
	return true;
}

bool fb_curve_parse(const char *s, FbCurve *out, GError **err)
{
	FbCurve c = { 0 };
	if (!s) {
		g_set_error(err, FB_CURVE_ERROR, 6, "empty curve");
		return false;
	}
	const char *q = s;
	for (;;) {
		while (*q == ' ' || *q == ',')
			q++;
		if (!*q)
			break;
		if (c.n >= FB_MAX_POINTS) {
			g_set_error(err, FB_CURVE_ERROR, 1, "too many points (max %d)", FB_MAX_POINTS);
			return false;
		}
		char *end;
		long t = strtol(q, &end, 10);
		if (end == q || *end != ':') {
			g_set_error(err, FB_CURVE_ERROR, 6, "expected TEMP:PERCENT near \"%.16s\"", q);
			return false;
		}
		q = end + 1;
		long v = strtol(q, &end, 10);
		if (end == q || (*end && *end != ',' && *end != ' ')) {
			g_set_error(err, FB_CURVE_ERROR, 6, "expected TEMP:PERCENT near \"%.16s\"", q);
			return false;
		}
		if (t < -1000 || t > 1000 || v < -1000 || v > 1000) {
			g_set_error(err, FB_CURVE_ERROR, 2, "value out of range");
			return false;
		}
		c.p[c.n].temp = (int)t;
		c.p[c.n].pct = (int)v;
		c.n++;
		q = end;
	}
	if (!fb_curve_validate(&c, err))
		return false;
	*out = c;
	return true;
}

char *fb_curve_to_string(const FbCurve *c)
{
	GString *s = g_string_new(NULL);
	for (int i = 0; i < c->n; i++)
		g_string_append_printf(s, "%s%d:%d", i ? "," : "", c->p[i].temp, c->p[i].pct);
	return g_string_free(s, FALSE);
}

void fb_curve_resample(const FbCurve *in, int k, FbCurve *out)
{
	FbCurve r = { 0 };
	if (k > FB_MAX_POINTS)
		k = FB_MAX_POINTS;
	if (in->n == k || k < 2 || in->n < 1) {
		*out = *in;
		return;
	}
	int t0 = in->p[0].temp, t1 = in->p[in->n - 1].temp;
	r.n = k;
	for (int i = 0; i < k; i++) {
		int t = t0 + (int)lround((double)i * (t1 - t0) / (k - 1));
		if (i > 0 && t <= r.p[i - 1].temp) /* keep strictly increasing */
			t = r.p[i - 1].temp + 1;
		r.p[i].temp = t;
		r.p[i].pct = fb_curve_eval(in, t);
		if (i > 0 && r.p[i].pct < r.p[i - 1].pct)
			r.p[i].pct = r.p[i - 1].pct;
	}
	*out = r;
}

void fb_curve_floor(FbCurve *c, int min_pct, bool stop_safe)
{
	for (int i = 0; i < c->n; i++)
		c->p[i].pct = fb_clamp_pct(c->p[i].pct, min_pct, stop_safe);
	for (int i = 1; i < c->n; i++)
		if (c->p[i].pct < c->p[i - 1].pct)
			c->p[i].pct = c->p[i - 1].pct;
}

int fb_clamp_pct(int pct, int min_pct, bool stop_safe)
{
	min_pct = CLAMP(min_pct, 1, 100);
	if (pct >= 100)
		return 100;
	if (pct <= 0 && stop_safe)
		return 0;
	return MAX(pct, min_pct);
}

int fb_soft_step(FbSoftState *st, const FbCurve *c, double temp, int hyst,
		 int ramp_up, int ramp_down, int min_pct, bool stop_safe)
{
	if (!st->init) {
		st->init = true;
		st->eff_temp = temp;
		st->pct = fb_clamp_pct(fb_curve_eval(c, temp), min_pct, stop_safe);
		return st->pct;
	}
	if (temp >= st->eff_temp)
		st->eff_temp = temp;
	else if (temp < st->eff_temp - hyst)
		st->eff_temp = temp + hyst;

	int target = fb_clamp_pct(fb_curve_eval(c, st->eff_temp), min_pct, stop_safe);
	int cur = st->pct;
	if (target > cur) {
		cur = MIN(target, cur + MAX(ramp_up, 1));
	} else if (target < cur) {
		cur = MAX(target, cur - MAX(ramp_down, 1));
		/* a stop-safe fan ramps down to its floor first, then stops */
		if (target == 0 && cur < CLAMP(min_pct, 1, 100))
			cur = st->pct > CLAMP(min_pct, 1, 100) ? CLAMP(min_pct, 1, 100) : 0;
	}
	st->pct = fb_clamp_pct(cur, min_pct, stop_safe);
	return st->pct;
}
