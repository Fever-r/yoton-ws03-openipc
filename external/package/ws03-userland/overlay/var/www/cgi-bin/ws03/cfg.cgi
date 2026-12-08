#!/bin/sh
# /cgi-bin/ws03/cfg.cgi?op=apply|reset   (reset clears saved settings and restarts ak_rtsp)
# Both change state: POST + the csrf token from token.cgi, else 405/403 (see cgi.sh).
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
param op; case "$P" in
apply) require_post; run_json /usr/bin/ws03ctl apply ;;
reset) require_post; TMO=40; run_json /usr/bin/ws03ctl reset ;;
*) fail "op must be apply|reset" ;;
esac
