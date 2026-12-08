/*
 * ws03-ctrl: tiny client for the ak_rtsp line-based control socket (127.0.0.1:8091).
 *
 *   ws03-ctrl [-p port] [-t timeout_ms] <LIST | METRICS | GET key | SET key val |
 *                                               SNAP path | NIGHT sub>
 *
 * - Sends the arguments joined by single spaces as one line (CR/LF/control bytes rejected).
 * - Ignores async "LOG ..." lines from the server.
 * - LIST, METRICS and NIGHT status are multi-line (NV baseline Phase C): print every reply
 *   line up to (not including) the terminating "." line. Every other command prints its
 *   first non-LOG reply line only.
 * - Exit: 0 reply OK/data, 1 reply starts with ERR, 2 connect failed, 3 timeout,
 *         4 incomplete/closed early, 64 usage error.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 1 = ready, 0 = timeout, -1 = error */
static int wait_fd(int fd, short ev, long deadline)
{
	for (;;) {
		long left = deadline - now_ms();
		struct pollfd p = { fd, ev, 0 };
		int r;
		if (left <= 0)
			return 0;
		r = poll(&p, 1, (int)left);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			return -1;
		if (r == 0)
			return 0;
		return 1;
	}
}

static int send_all(int fd, const char *s, size_t n, long deadline){
	while (n) {
		ssize_t w;
		int r = wait_fd(fd, POLLOUT, deadline);
		if (r <= 0)
			return -1;
		w = send(fd, s, n, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -1;
		}
		s += w;
		n -= (size_t)w;
	}
	return 0;
}

/*
 * Commands whose reply the streamer terminates with a "." line: LIST, METRICS and
 * NIGHT status. Everything else answers with a single line and must not be read
 * to a terminator that will never come.
 */
static int is_multiline_cmd(const char *l)
{
	const char *s;

	if (!strncasecmp(l, "LIST", 4) && (l[4] == '\n' || l[4] == ' '))
		return 1;
	if (!strncasecmp(l, "METRICS", 7) && (l[7] == '\n' || l[7] == ' '))
		return 1;
	if (!strncasecmp(l, "NIGHT ", 6)) {
		for (s = l + 6; *s == ' '; s++)
			;
		if (!strncasecmp(s, "status", 6) && (s[6] == '\n' || s[6] == '\0'))
			return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	int port = 8091, i, fd, is_multiline, rc = 0;
	long tmo = 3000, deadline;
	char line[512], buf[8192];
	size_t ll = 0, bl = 0;
	struct sockaddr_in sa;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) {
			port = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
			tmo = atol(argv[++i]);
		} else {
			break;
		}
	}
	if (i >= argc || port < 1 || port > 65535 || tmo < 1) {
		fprintf(stderr, "usage: ws03-ctrl [-p port] [-t ms] LIST|METRICS|GET k|SET k v|SNAP path|NIGHT sub\n");
		return 64;
	}
	for (; i < argc; i++) {
		const unsigned char *p;
		size_t n = strlen(argv[i]);
		if (ll + n + 2 >= sizeof(line)) {
			fprintf(stderr, "ws03-ctrl: command too long\n");
			return 64;
		}
		for (p = (const unsigned char *)argv[i]; *p; p++) {
			if (*p < 0x20 || *p > 0x7e) {
				fprintf(stderr, "ws03-ctrl: control/non-ASCII byte rejected\n");
				return 64;
			}
		}
		if (ll)
			line[ll++] = ' ';
		memcpy(line + ll, argv[i], n);
		ll += n;
	}
	line[ll++] = '\n';
	line[ll] = 0;
	is_multiline = is_multiline_cmd(line);

	signal(SIGPIPE, SIG_IGN);
	deadline = now_ms() + tmo;
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return 2;
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((unsigned short)port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = 0;
		socklen_t el = sizeof(e);
		if (errno != EINPROGRESS || wait_fd(fd, POLLOUT, deadline) <= 0 ||
		    getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) < 0 || e) {
			fprintf(stderr, "ws03-ctrl: connect 127.0.0.1:%d failed\n", port);
			return 2;
		}
	}
	if (send_all(fd, line, ll, deadline) < 0) {
		fprintf(stderr, "ws03-ctrl: send failed/timeout\n");
		return 3;
	}

	for (;;) {
		char *nl;
		ssize_t r;
		int w;
		while ((nl = memchr(buf, '\n', bl)) != NULL) {
			size_t len = (size_t)(nl - buf);
			if (len && buf[len - 1] == '\r')
				len--;
			buf[len] = 0;
			if (strncmp(buf, "LOG ", 4) != 0 && strcmp(buf, "LOG") != 0) {
				if (is_multiline) {
					if (!strcmp(buf, ".")) {
						close(fd);
						return rc;
					}
					puts(buf);
					if (!strncmp(buf, "ERR", 3))
						rc = 1;
				} else {
					puts(buf);
					close(fd);
					return strncmp(buf, "ERR", 3) ? 0 : 1;
				}
			}
			bl -= (size_t)(nl - buf) + 1;
			memmove(buf, nl + 1, bl);
		}
		if (bl >= sizeof(buf) - 1)
			bl = 0; /* overlong junk line: drop */
		w = wait_fd(fd, POLLIN, deadline);
		if (w == 0) {
			fprintf(stderr, "ws03-ctrl: timeout\n");
			return 3;
		}
		if (w < 0)
			return 4;
		r = recv(fd, buf + bl, sizeof(buf) - 1 - bl, 0);
		if (r < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (r <= 0) {
			fprintf(stderr, "ws03-ctrl: connection closed early\n");
			return 4;
		}
		bl += (size_t)r;
	}
}
