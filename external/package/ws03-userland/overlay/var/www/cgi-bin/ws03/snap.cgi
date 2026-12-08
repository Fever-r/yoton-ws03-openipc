#!/bin/sh
# /cgi-bin/ws03/snap.cgi   READ ONLY (GET): the live preview frame (<img src>, and the ONVIF
# snapshot URI). It writes only a temp JPEG that is deleted on exit; nothing on the camera changes,
# so it is not behind the POST+token rule. "Save snapshot to SD" is sd.cgi?op=snap and is.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
f=/tmp/ws03snap.$$.jpg
trap 'rm -f "$f"' EXIT
if /usr/bin/ws03-ctrl -t 4000 SNAP "$f" >/dev/null 2>&1 && [ -s "$f" ]; then
	printf 'Content-Type: image/jpeg\r\nCache-Control: no-store\r\nContent-Length: %s\r\n\r\n' "$(wc -c < "$f")"
	cat "$f"
else
	fail "snapshot unavailable" "503 Service Unavailable"
fi
