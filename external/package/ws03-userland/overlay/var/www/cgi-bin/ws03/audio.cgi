#!/bin/sh
# /cgi-bin/ws03/audio.cgi?op=tone[&f=20..20000][&ms=10..5000][&vol=-20..20] | amp&state=on|off|status | status
# tone and amp on|off change state: POST + the csrf token from token.cgi, else 405/403 (see cgi.sh).
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
A=/usr/bin/ws03-audio
param op; op=$P; param f; f=$P; param ms; ms=$P; param vol; vol=$P
case "$op" in
tone)
	require_post
	[ -n "$f" ] || f=1000
	[ -n "$ms" ] || ms=500
	[ -n "$vol" ] || vol=0
	isint "$f" 20 20000 && isint "$ms" 10 5000 && isint "$vol" -20 20 || fail "bad f/ms/vol"
	run_json $A tone "$f" "$ms" --vol "$vol" ;;
amp)
	param state; case "$P" in
	on|off) require_post; run_json $A amp "$P" ;;
	status) run_json $A amp status ;;
	*) fail "state must be on|off|status" ;;
	esac ;;
status) run_json $A status ;;
*) fail "unknown op" ;;
esac
