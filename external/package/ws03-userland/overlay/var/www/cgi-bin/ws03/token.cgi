#!/bin/sh
# /cgi-bin/ws03/token.cgi   READ ONLY (GET): hands the panel page the CSRF token that every
# state change must carry. Behind the same Basic auth as the rest of the panel, and sent with
# Cache-Control: no-store, so the browser keeps it in script memory only and no other site can
# read it.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
tok=$(csrf_token) || fail "csrf token unavailable" "503 Service Unavailable"
json_hdr
printf '{"ok":true,"token":"%s"}\n' "$tok"
