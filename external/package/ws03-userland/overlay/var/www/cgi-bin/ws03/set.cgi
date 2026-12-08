#!/bin/sh
# /cgi-bin/ws03/set.cgi?k=<key>&v=<value>[&save=1]   (value validation is done again by ws03ctl)
# Always changes state: POST + the csrf token from token.cgi, else 405/403 (see cgi.sh).
# v is URL-decoded (param_enc), then restricted to the shapes the NV baseline needs:
# digits, letters, "_", ".", ":" (20:00) and a leading "-" (-75.160). The decoded text is
# passed as ONE quoted argv word, never as a shell word, and ws03ctl re-checks the key/value pair.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
require_post
param k; k=$P
param_enc v; v=$P
param save; s=$P
[ -n "$k" ] && [ -n "$v" ] || fail "k and v required"
case "$v" in *[!A-Za-z0-9_.:-]*) fail "bad characters in v" ;; esac
[ ${#v} -le 40 ] || fail "v too long"
if [ "$s" = 1 ]; then run_json /usr/bin/ws03ctl set "$k" "$v" --save; fi
run_json /usr/bin/ws03ctl set "$k" "$v"
