#!/bin/sh
# /cgi-bin/ws03/metrics.cgi   READ ONLY (GET), behind the panel's Basic auth, NOT behind POST+token:
# it reads counters and exports them, it changes nothing. Prometheus text exposition (0.0.4) from
# ak_rtsp's METRICS command. If the streamer's control socket is not reachable, 503 plain text.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
out=$(timeout 6 /usr/bin/ws03ctl metrics 2>&1)
rc=$?
if [ "$rc" != 0 ] || [ -z "$out" ]; then
	printf 'Status: 503 Service Unavailable\r\n'
	printf 'Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n'
	printf 'Cache-Control: no-store\r\n\r\n'
	printf '# metrics unavailable: ak_rtsp control socket not reachable (rc=%s)\n' "$rc"
	exit 0
fi
printf 'Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n'
printf 'Cache-Control: no-store\r\n\r\n'
printf '%s\n' "$out"
