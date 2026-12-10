/* SPDX-License-Identifier: MIT */
#include "sysfs.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static ssize_t read_small(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t r;
	do
		r = read(fd, buf, n - 1);
	while (r < 0 && errno == EINTR);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = '\0';
	return r;
}

bool fb_read_long(const char *path, long *out)
{
	char buf[64];
	if (read_small(path, buf, sizeof buf) <= 0)
		return false;
	char *end;
	errno = 0;
	long v = strtol(buf, &end, 10);
	if (errno || end == buf)
		return false;
	*out = v;
	return true;
}

bool fb_write_long(const char *path, long v)
{
	char buf[32];
	int len = snprintf(buf, sizeof buf, "%ld\n", v);
	int fd = open(path, O_WRONLY | O_CLOEXEC | O_TRUNC);
	if (fd < 0)
		return false;
	ssize_t w;
	do
		w = write(fd, buf, (size_t)len);
	while (w < 0 && errno == EINTR);
	int saved = errno;
	close(fd);
	errno = saved;
	return w == len;
}

char *fb_read_line(const char *path)
{
	char buf[256];
	if (read_small(path, buf, sizeof buf) < 0)
		return NULL;
	buf[strcspn(buf, "\n")] = '\0';
	return g_strstrip(g_strdup(buf));
}

bool fb_exists(const char *path)
{
	return access(path, F_OK) == 0;
}
