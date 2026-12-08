#!/bin/sh
# /cgi-bin/ws03/night.cgi?op=status | on|off|toggle|auto|ircut|light|learn[&save=1]
# status is READ ONLY (GET): the live NV telemetry block, the same keys as the panel's card.
# on/off/toggle/auto/ircut/light/learn change state and must be POST with the csrf token from
# token.cgi, else 405/403 (see cgi.sh). There is no automatic IR-cut test here: "learn" only
# samples the IR-colour fingerprint while the camera is already in night mode with the IR on.
# learn&save=1 also persists both learned values (night.ir_fp_rg / night.ir_fp_bg) to /etc/ws03.conf.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
param op; op=$P
case "$op" in
status) run_json /usr/bin/ws03ctl night status ;;
on|off|toggle|auto|ircut|light)
	require_post
	run_json /usr/bin/ws03ctl night "$op" ;;
learn)
	require_post
	param save; s=$P
	TMO=10
	if [ "$s" = 1 ]; then run_json /usr/bin/ws03ctl night learn --save; fi
	run_json /usr/bin/ws03ctl night learn ;;
*) fail "op must be status|on|off|toggle|auto|ircut|light|learn" ;;
esac
