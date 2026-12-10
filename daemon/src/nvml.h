/* SPDX-License-Identifier: MIT */
/* NVIDIA fans through NVML, loaded with dlopen at runtime: no build dependency,
 * and the daemon runs fine on machines without an NVIDIA driver. */
#pragma once

#include <stdbool.h>
#include <stddef.h>

bool fb_nvml_open(void);
void fb_nvml_close(void);
int fb_nvml_gpu_count(void);
bool fb_nvml_gpu_name(int gpu, char *buf, size_t n);
int fb_nvml_fan_count(int gpu);
bool fb_nvml_minmax(int gpu, int *min_pct, int *max_pct);
bool fb_nvml_temp(int gpu, int *celsius);
bool fb_nvml_fan_get(int gpu, int fan, int *pct);
bool fb_nvml_fan_set(int gpu, int fan, int pct);
/* Hand the fan back to the driver's automatic control. */
bool fb_nvml_fan_auto(int gpu, int fan);
