#!/bin/sh
# /cgi-bin/ws03/led.cgi?op=set&which=a|b|both&state=on|off|toggle | stealth&v=0|1 | status
# set and stealth change state: POST + the csrf token from token.cgi, else 405/403 (see cgi.sh).
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
L=/usr/bin/ws03-led
param op; case "$P" in
set)
	require_post
	param which; w=$P; param state; st=$P
	case "$w" in a|b|both) ;; *) fail "which must be a|b|both" ;; esac
	case "$st" in on|off|toggle) ;; *) fail "state must be on|off|toggle" ;; esac
	run_json $L "$w" "$st" ;;
stealth)
	require_post
	param v; case "$P" in 0) run_json $L stealth 0 ;; 1) run_json $L stealth 1 ;; *) fail "v must be 0|1" ;; esac ;;
status) run_json $L status ;;
*) fail "unknown op" ;;
esac
