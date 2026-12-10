/* SPDX-License-Identifier: MIT */
/* Tiny sysfs helpers: one open/read/close per value, no stdio buffering. */
#pragma once

#include <stdbool.h>

bool fb_read_long(const char *path, long *out);
bool fb_write_long(const char *path, long v);
/* First line, trimmed; NULL if missing. g_free() the result. */
char *fb_read_line(const char *path);
bool fb_exists(const char *path);
