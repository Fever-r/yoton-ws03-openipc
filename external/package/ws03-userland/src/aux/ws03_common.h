/* SPDX-License-Identifier: MIT
 * ws03_common.h - shared helpers for the WS03 (Anyka AK3918AV130) aux tools.
 * Header-only (static functions) so each tool stays a single translation unit.
 * Clean-room: written from sysfs ABI docs + our own RE notes (AUX_RE_NOTES.md).
 */
#ifndef WS03_COMMON_H
#define WS03_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WS03_UNUSED __attribute__((unused))

/* ---- small file helpers ------------------------------------------------ */

static WS03_UNUSED int ws03_write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	size_t len = strlen(s);
	ssize_t n = write(fd, s, len);
	int e = errno;
	close(fd);
	if (n == (ssize_t)len)
		return 0;
	return n < 0 ? -e : -EIO;
}

/* Reads up to len-1 bytes, NUL-terminates, strips trailing whitespace. */
static WS03_UNUSED int ws03_read_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ssize_t n = read(fd, buf, len - 1);
	int e = errno;
	close(fd);
	if (n < 0)
		return -e;
	buf[n] = '\0';
	while (n > 0 && isspace((unsigned char)buf[n - 1]))
		buf[--n] = '\0';
	return (int)n;
}

static WS03_UNUSED long long ws03_read_ll(const char *path, long long dflt)
{
	char b[64];
	if (ws03_read_file(path, b, sizeof(b)) <= 0)
		return dflt;
	char *end;
	errno = 0;
	long long v = strtoll(b, &end, 0);
	if (errno || end == b)
		return dflt;
	return v;
}

static WS03_UNUSED long long ws03_mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static WS03_UNUSED void ws03_sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR)
		;
}

/* ---- key=value config (/etc/ws03.conf) ----------------------------------- */

/* Looks up `key` in a shell-style key=value file. Strips quotes/whitespace.
 * Returns 1 if found, 0 if not found / unreadable. */
static WS03_UNUSED int ws03_conf_get(const char *path, const char *key, char *out, size_t outlen)
{
	FILE *f = path ? fopen(path, "re") : NULL;
	if (!f)
		return 0;
	char line[256];
	size_t klen = strlen(key);
	int found = 0;
	while (fgets(line, sizeof(line), f)) {
		char *p = line;
		while (isspace((unsigned char)*p))
			p++;
		if (*p == '#' || strncmp(p, key, klen) != 0)
			continue;
		char *q = p + klen;
		while (*q == ' ' || *q == '\t')
			q++;
		if (*q != '=')
			continue;
		q++;
		while (*q == ' ' || *q == '\t')
			q++;
		size_t n = strcspn(q, "\r\n#");
		while (n > 0 && isspace((unsigned char)q[n - 1]))
			n--;
		if (n >= 2 && (q[0] == '"' || q[0] == '\'') && q[n - 1] == q[0]) {
			q++;
			n -= 2;
		}
		if (n >= outlen)
			n = outlen - 1;
		memcpy(out, q, n);
		out[n] = '\0';
		found = 1; /* last occurrence wins, like a shell */
	}
	fclose(f);
	return found;
}

static WS03_UNUSED long ws03_conf_long(const char *path, const char *key, long dflt, long lo, long hi)
{
	char b[64];
	if (!ws03_conf_get(path, key, b, sizeof(b)))
		return dflt;
	char *end;
	errno = 0;
	long v = strtol(b, &end, 0);
	if (errno || end == b)
		return dflt;
	if (v < lo)
		v = lo;
	if (v > hi)
		v = hi;
	return v;
}

/* ---- sysfs GPIO (legacy global numbering; base overridable) -------------- */

static char ws03_gpio_root[160] = "/sys/class/gpio";

static WS03_UNUSED void ws03_gpio_init_root(void)
{
	const char *e = getenv("WS03_GPIO_ROOT"); /* for host tests with a mock tree */
	if (e && *e)
		snprintf(ws03_gpio_root, sizeof(ws03_gpio_root), "%s", e);
}

static WS03_UNUSED void ws03_gpio_path(char *p, size_t n, int gpio, const char *attr)
{
	snprintf(p, n, "%s/gpio%d/%s", ws03_gpio_root, gpio, attr);
}

static WS03_UNUSED int ws03_gpio_export(int gpio)
{
	char p[224], ex[200], num[16];
	ws03_gpio_path(p, sizeof(p), gpio, "value");
	if (access(p, F_OK) == 0)
		return 0;
	snprintf(ex, sizeof(ex), "%s/export", ws03_gpio_root);
	snprintf(num, sizeof(num), "%d", gpio);
	int r = ws03_write_file(ex, num);
	if (r < 0 && r != -EBUSY)
		return r;
	for (int i = 0; i < 50; i++) { /* mdev may need a moment to fix perms */
		if (access(p, W_OK) == 0)
			return 0;
		ws03_sleep_ms(20);
	}
	return -ETIMEDOUT;
}

/* Make gpio an output without glitching it if it already is one.
 * Writing "out" to sysfs drives the pin low; "low"/"high" set the level atomically. */
static WS03_UNUSED int ws03_gpio_ensure_out(int gpio, int initial)
{
	char p[224], cur[16];
	int r = ws03_gpio_export(gpio);
	if (r < 0)
		return r;
	ws03_gpio_path(p, sizeof(p), gpio, "direction");
	if (ws03_read_file(p, cur, sizeof(cur)) > 0 && strcmp(cur, "out") == 0)
		return 0;
	return ws03_write_file(p, initial ? "high" : "low");
}

static WS03_UNUSED int ws03_gpio_ensure_in(int gpio)
{
	char p[224], cur[16];
	int r = ws03_gpio_export(gpio);
	if (r < 0)
		return r;
	ws03_gpio_path(p, sizeof(p), gpio, "direction");
	if (ws03_read_file(p, cur, sizeof(cur)) > 0 && strcmp(cur, "in") == 0)
		return 0;
	return ws03_write_file(p, "in");
}

static WS03_UNUSED int ws03_gpio_open_value(int gpio)
{
	char p[224];
	ws03_gpio_path(p, sizeof(p), gpio, "value");
	int fd = open(p, O_RDWR | O_CLOEXEC);
	return fd < 0 ? -errno : fd;
}

static WS03_UNUSED int ws03_gpio_fd_write(int fd, int v)
{
	return pwrite(fd, v ? "1" : "0", 1, 0) == 1 ? 0 : -errno;
}

static WS03_UNUSED int ws03_gpio_fd_read(int fd)
{
	char b[4];
	ssize_t n = pread(fd, b, sizeof(b), 0);
	if (n < 1)
		return -1;
	return b[0] == '1' ? 1 : (b[0] == '0' ? 0 : -1);
}

static WS03_UNUSED int ws03_gpio_read(int gpio)
{
	char p[224], b[8];
	ws03_gpio_path(p, sizeof(p), gpio, "value");
	if (ws03_read_file(p, b, sizeof(b)) <= 0)
		return -1;
	return b[0] == '1' ? 1 : (b[0] == '0' ? 0 : -1);
}

static WS03_UNUSED int ws03_gpio_write(int gpio, int v)
{
	char p[224];
	ws03_gpio_path(p, sizeof(p), gpio, "value");
	return ws03_write_file(p, v ? "1" : "0");
}

/* Write file atomically (tmp + rename). Returns 0 or -errno. */
static WS03_UNUSED int ws03_write_atomic(const char *path, const char *data)
{
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -errno;
	size_t len = strlen(data);
	ssize_t n = write(fd, data, len);
	int e = errno;
	if (n != (ssize_t)len || fsync(fd) != 0) {
		close(fd);
		unlink(tmp);
		return n < 0 ? -e : -EIO;
	}
	close(fd);
	if (rename(tmp, path) != 0) {
		e = errno;
		unlink(tmp);
		return -e;
	}
	return 0;
}

#endif /* WS03_COMMON_H */
