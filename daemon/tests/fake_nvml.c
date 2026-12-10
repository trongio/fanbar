/* SPDX-License-Identifier: MIT */
/* A stand-in libnvidia-ml.so.1 for tests and demos: one "RTX 3090" with two fans.
 * State lives in files under $FAKE_NVML_DIR so tests can inspect and drive it:
 *   temp        GPU temperature in C (read)
 *   fan0, fan1  last speed set, or "auto" (written)
 * Load it with LD_LIBRARY_PATH; it never talks to a real GPU. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *nvmlDevice_t;
static unsigned pct[2] = { 30, 30 };

static void put(int fan, const char *v)
{
	const char *dir = getenv("FAKE_NVML_DIR");
	if (!dir)
		return;
	char path[512];
	snprintf(path, sizeof path, "%s/fan%d", dir, fan);
	FILE *f = fopen(path, "w");
	if (f) {
		fputs(v, f);
		fclose(f);
	}
}

int nvmlInit_v2(void) { return 0; }
int nvmlShutdown(void) { return 0; }
int nvmlDeviceGetCount_v2(unsigned *n) { *n = 1; return 0; }

int nvmlDeviceGetHandleByIndex_v2(unsigned i, nvmlDevice_t *d)
{
	if (i != 0)
		return 2;
	*d = (nvmlDevice_t)1;
	return 0;
}

int nvmlDeviceGetName(nvmlDevice_t d, char *buf, unsigned n)
{
	snprintf(buf, n, "NVIDIA GeForce RTX 3090");
	return 0;
}

int nvmlDeviceGetTemperature(nvmlDevice_t d, int sensor, unsigned *t)
{
	*t = 55;
	const char *dir = getenv("FAKE_NVML_DIR");
	if (dir) {
		char path[512];
		snprintf(path, sizeof path, "%s/temp", dir);
		FILE *f = fopen(path, "r");
		if (f) {
			if (fscanf(f, "%u", t) != 1)
				*t = 55;
			fclose(f);
		}
	}
	return 0;
}

int nvmlDeviceGetNumFans(nvmlDevice_t d, unsigned *n) { *n = 2; return 0; }

int nvmlDeviceGetFanSpeed_v2(nvmlDevice_t d, unsigned fan, unsigned *speed)
{
	if (fan > 1)
		return 2;
	*speed = pct[fan];
	return 0;
}

int nvmlDeviceSetFanSpeed_v2(nvmlDevice_t d, unsigned fan, unsigned speed)
{
	if (fan > 1 || speed < 30 || speed > 100)
		return 2; /* NVML_ERROR_INVALID_ARGUMENT, like the real card below 30 % */
	pct[fan] = speed;
	char v[16];
	snprintf(v, sizeof v, "%u", speed);
	put((int)fan, v);
	return 0;
}

int nvmlDeviceSetDefaultFanSpeed_v2(nvmlDevice_t d, unsigned fan)
{
	if (fan > 1)
		return 2;
	pct[fan] = 30;
	put((int)fan, "auto");
	return 0;
}

int nvmlDeviceGetMinMaxFanSpeed(nvmlDevice_t d, unsigned *lo, unsigned *hi)
{
	*lo = 30;
	*hi = 100;
	return 0;
}
