#!/bin/sh
# /cgi-bin/ws03/hw.cgi   READ ONLY (GET): hardware telemetry JSON
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
json_hdr
exec timeout 8 /usr/bin/ws03-hwinfo --json
