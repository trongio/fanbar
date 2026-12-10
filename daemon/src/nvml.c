/* SPDX-License-Identifier: MIT */
#include "nvml.h"

#include <dlfcn.h>
#include <glib.h>

typedef int nvmlReturn_t; /* 0 = NVML_SUCCESS */
typedef void *nvmlDevice_t;

#define MAX_GPUS 8

static struct {
	void *lib;
	nvmlReturn_t (*init)(void);
	nvmlReturn_t (*shutdown)(void);
	nvmlReturn_t (*count)(unsigned *);
	nvmlReturn_t (*handle)(unsigned, nvmlDevice_t *);
	nvmlReturn_t (*name)(nvmlDevice_t, char *, unsigned);
	nvmlReturn_t (*temp)(nvmlDevice_t, int, unsigned *);
	nvmlReturn_t (*num_fans)(nvmlDevice_t, unsigned *);
	nvmlReturn_t (*fan_get)(nvmlDevice_t, unsigned, unsigned *);
	nvmlReturn_t (*fan_set)(nvmlDevice_t, unsigned, unsigned);
	nvmlReturn_t (*fan_default)(nvmlDevice_t, unsigned);
	nvmlReturn_t (*minmax)(nvmlDevice_t, unsigned *, unsigned *);
	int ngpu;
	nvmlDevice_t dev[MAX_GPUS];
} nv;

#define SYM(field, sym)                                    \
	do {                                               \
		*(void **)&nv.field = dlsym(nv.lib, sym);  \
	} while (0)

bool fb_nvml_open(void)
{
	if (nv.lib)
		return true;
	nv.lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!nv.lib)
		return false;
	SYM(init, "nvmlInit_v2");
	SYM(shutdown, "nvmlShutdown");
	SYM(count, "nvmlDeviceGetCount_v2");
	SYM(handle, "nvmlDeviceGetHandleByIndex_v2");
	SYM(name, "nvmlDeviceGetName");
	SYM(temp, "nvmlDeviceGetTemperature");
	SYM(num_fans, "nvmlDeviceGetNumFans");
	SYM(fan_get, "nvmlDeviceGetFanSpeed_v2");
	SYM(fan_set, "nvmlDeviceSetFanSpeed_v2");
	SYM(fan_default, "nvmlDeviceSetDefaultFanSpeed_v2");
	SYM(minmax, "nvmlDeviceGetMinMaxFanSpeed");
	if (!nv.init || !nv.shutdown || !nv.count || !nv.handle || !nv.temp || !nv.num_fans ||
	    !nv.fan_get || !nv.fan_set || !nv.fan_default || nv.init() != 0) {
		dlclose(nv.lib);
		nv.lib = NULL;
		return false;
	}
	unsigned n = 0;
	if (nv.count(&n) != 0)
		n = 0;
	nv.ngpu = 0;
	for (unsigned i = 0; i < n && nv.ngpu < MAX_GPUS; i++)
		if (nv.handle(i, &nv.dev[nv.ngpu]) == 0)
			nv.ngpu++;
	return true;
}

void fb_nvml_close(void)
{
	if (!nv.lib)
		return;
	nv.shutdown();
	dlclose(nv.lib);
	nv.lib = NULL;
	nv.ngpu = 0;
}

static bool ok(int gpu) { return nv.lib && gpu >= 0 && gpu < nv.ngpu; }

int fb_nvml_gpu_count(void) { return nv.lib ? nv.ngpu : 0; }

bool fb_nvml_gpu_name(int gpu, char *buf, size_t n)
{
	return ok(gpu) && nv.name && nv.name(nv.dev[gpu], buf, (unsigned)n) == 0;
}

int fb_nvml_fan_count(int gpu)
{
	unsigned n = 0;
	if (!ok(gpu) || nv.num_fans(nv.dev[gpu], &n) != 0)
		return 0;
	return (int)MIN(n, 8u);
}

bool fb_nvml_minmax(int gpu, int *min_pct, int *max_pct)
{
	unsigned lo, hi;
	if (!ok(gpu) || !nv.minmax || nv.minmax(nv.dev[gpu], &lo, &hi) != 0)
		return false;
	*min_pct = (int)lo;
	*max_pct = (int)hi;
	return true;
}

bool fb_nvml_temp(int gpu, int *celsius)
{
	unsigned t;
	if (!ok(gpu) || nv.temp(nv.dev[gpu], 0 /* NVML_TEMPERATURE_GPU */, &t) != 0)
		return false;
	*celsius = (int)t;
	return true;
}

bool fb_nvml_fan_get(int gpu, int fan, int *pct)
{
	unsigned v;
	if (!ok(gpu) || nv.fan_get(nv.dev[gpu], (unsigned)fan, &v) != 0)
		return false;
	*pct = (int)v;
	return true;
}

bool fb_nvml_fan_set(int gpu, int fan, int pct)
{
	return ok(gpu) && nv.fan_set(nv.dev[gpu], (unsigned)fan, (unsigned)CLAMP(pct, 0, 100)) == 0;
}

bool fb_nvml_fan_auto(int gpu, int fan)
{
	return ok(gpu) && nv.fan_default(nv.dev[gpu], (unsigned)fan) == 0;
}
