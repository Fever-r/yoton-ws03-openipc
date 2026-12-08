#!/bin/sh
# /cgi-bin/ws03/ptz.cgi?op=cont&x=-1|0|1&y=-1|0|1[&s=hz][&t=ms]
#   op=move&x=<int>&y=<int>[&s=hz] | goto&x=&y= | stop | home | status
#   op=preset&a=save|goto|del|list[&n=0..7][&name=word]
# cont/move/goto/stop/home and preset save|goto|del move the camera: POST + csrf token, else
# 405/403 (see cgi.sh). status and preset list stay GET.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
M=/usr/bin/ws03-motor
param op; op=$P; param x; x=$P; param y; y=$P; param s; s=$P; param t; t=$P
[ -z "$s" ] || isint "$s" 1 5000 || fail "s must be 1..5000"
case "$op" in
cont)
	require_post
	case "$x" in -1|0|1) ;; *) fail "x must be -1|0|1" ;; esac
	case "$y" in -1|0|1) ;; *) fail "y must be -1|0|1" ;; esac
	[ -n "$t" ] || t=3000
	isint "$t" 1 60000 || fail "t must be 1..60000"
	if [ -n "$s" ]; then run_json $M cont -x "$x" -y "$y" -s "$s" -t "$t"; fi
	run_json $M cont -x "$x" -y "$y" -t "$t" ;;
move|goto)
	require_post
	isint "$x" -99999 99999 && isint "$y" -99999 99999 || fail "x,y must be integers"
	if [ -n "$s" ] && [ "$op" = move ]; then run_json $M move -x "$x" -y "$y" -s "$s"; fi
	run_json $M "$op" -x "$x" -y "$y" ;;
stop|home)
	require_post; run_json $M "$op" ;;
status) run_json $M "$op" ;;
preset)
	param a; a=$P; param n; n=$P; param name; nm=$P
	case "$a" in
	list) run_json $M preset list ;;
	save|goto|del)
		require_post
		isint "$n" 0 7 || fail "n must be 0..7"
		if [ "$a" = save ] && [ -n "$nm" ]; then run_json $M preset save "$n" "$nm"; fi
		run_json $M preset "$a" "$n" ;;
	*) fail "a must be save|goto|del|list" ;;
	esac ;;
*) fail "unknown op" ;;
esac
