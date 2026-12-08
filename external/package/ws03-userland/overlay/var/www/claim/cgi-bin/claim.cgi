#!/bin/sh
# /cgi-bin/claim.cgi - the one-time setup door of an unclaimed WS03 camera.
#
# Served ONLY while root has no password hash in /etc/shadow: S85ws03httpd
# serves /var/www/claim with no access rules in that state and /var/www with
# basic auth once a hash exists. This file refuses every op that could change
# anything once the camera has an owner.
#
# Owner check (tap-to-confirm): a valid POST does NOT claim the camera. It parks
# the request in $PENDING (tmpfs, mode 600) and the camera plays a "tap me"
# chime; the claim happens only when someone gives the reset button a short
# press (< 3 s) within $TTL seconds (ws03-buttond -> /usr/lib/ws03/claim-commit).
# So a stranger on the open setup AP, or on the LAN, can fill the form but can
# never finish it without touching the camera. Low-security by design: it
# proves "has a hand on this camera right now", nothing more.
#
#   GET  ?op=token   -> 32 hex chars, the CSRF token (text/plain, no-store).
#   GET  ?op=info    -> JSON: mac4, hostname, ap_mode/ap_ssid, has_wifi, ttl.
#   GET  ?op=scan    -> JSON: networks seen just before the setup AP came up
#                       (S95ws03 start_ap caches them; the radio cannot scan
#                       while it is the AP). Empty list when there is no cache.
#   GET  ?op=state   -> JSON: none | pending (+ seconds left, mine true/false)
#                       | done (+ hostname, wifi_saved). Answers after the claim
#                       too, so the page can see the tap land.
#   POST ?op=set     -> body: csrf=<token>&p1=<password>&p2=<password>
#                              [&name=<camera name>]
#                              [&ssid=<network>&psk=<key>]
#                              [&tz=<POSIX TZ>&tzname=<IANA name>]
#                              [&mount=upright|ceiling]
#                       Validates everything, parks it, answers
#                       {"ok":true,"pending":true,"ttl":N}. A second device
#                       cannot replace a live request from another address
#                       (409) until it expires.
#
# The password travels in the POST body, not the query string, so it does not
# end up in httpd's request log or in browser history. The root password is
# held as hex in a short-lived 0600 tmpfs file; WSSE needs the original.
#
# Every path can be redirected with an environment variable so the host tests
# never touch the real /etc: WS03_SHADOW, WS03_HOSTNAME_FILE, WS03_WPA_CONF,
# WS03_AP_MODE_FILE, WS03_CLAIM_PENDING, WS03_CLAIM_DONE, WS03_SCAN_FILE,
# WS03_AUDIO_BIN, WS03_MAC4, WS03_UPTIME.
. "${WS03_LIB:-/usr/lib/ws03}/cgi.sh"
. "${WS03_LIB:-/usr/lib/ws03}/claim-common.sh"

MAXBODY=1536
TTL=120

HOSTNAME_FILE=${WS03_HOSTNAME_FILE:-/etc/hostname}
WPA_CONF=${WS03_WPA_CONF:-/etc/wpa_supplicant.conf}
AP_MODE_FILE=${WS03_AP_MODE_FILE:-/tmp/ws03_ap_mode}
PENDING=${WS03_CLAIM_PENDING:-/tmp/ws03_claim_pending}
DONE=${WS03_CLAIM_DONE:-/tmp/ws03_claim_done}
SCAN_FILE=${WS03_SCAN_FILE:-/tmp/ws03_scan.txt}
AUDIO=${WS03_AUDIO_BIN:-/usr/bin/ws03-audio}

has_ssid() { [ -s "$1" ] && grep -q '^[[:space:]]*ssid=' "$1"; }

# Whole seconds since boot (monotonic: no RTC, NTP may jump the wall clock).
now_s() {
	if [ -n "${WS03_UPTIME:-}" ]; then printf '%s' "$WS03_UPTIME"; return 0; fi
	sed 's/\..*//' /proc/uptime 2>/dev/null
}

# Last 4 hex chars of wlan0's MAC, lowercase (fallback 0000).
mac4() {
	case "${WS03_MAC4:-}" in
		[A-Fa-f0-9][A-Fa-f0-9][A-Fa-f0-9][A-Fa-f0-9])
			printf '%s' "$WS03_MAC4" | tr 'A-F' 'a-f'
			return 0
			;;
	esac
	m=$(sed 's/[^0-9A-Fa-f]//g' /sys/class/net/wlan0/address 2>/dev/null | tr 'A-F' 'a-f')
	case "$m" in ''|*[!0-9a-f]*) printf '0000'; return 0 ;; esac
	[ ${#m} -ge 4 ] || { printf '0000'; return 0; }
	printf '%s' "${m#"${m%????}"}"
}

cur_hostname() {
	sed 's/[[:space:]]//g' "$HOSTNAME_FILE" 2>/dev/null | sed -n '1p' | sed 's/[^A-Za-z0-9._-]//g'
}

# pending_get <key>: one field of the parked request (written only by this CGI).
pending_get() { sed -n "s/^$1=//p" "$PENDING" 2>/dev/null | head -n 1; }

# Seconds left. The button daemon reaps expired files under the claim lock.
pending_left() {
	[ -f "$PENDING" ] || return 1
	t0=$(pending_get t)
	n=$(now_s)
	case "$t0$n" in ''|*[!0-9]*) return 1 ;; esac
	left=$((TTL - (n - t0)))
	if [ "$left" -le 0 ] || [ "$left" -gt "$TTL" ]; then return 1; fi
	printf '%s' "$left"
}

op=$(printf '%s' "${QUERY_STRING:-}" | tr '&' '\n' | sed -n 's/^op=//p' | head -n 1)
case "$op" in
	token|info|scan|state|set) ;;
	*) fail "unknown op" ;;
esac

# state answers before the owner check: the page polls it across the tap.
if [ "$op" = state ]; then
	[ "${REQUEST_METHOD:-GET}" = POST ] && fail "state requires GET" "405 Method Not Allowed"
	json_hdr
	if [ -f "$DONE" ]; then
		# Written by claim-commit; already JSON-safe (hostname whitelist, booleans).
		sed -n '1p' "$DONE"
	elif ws03_claimed; then
		printf '{"ok":true,"state":"done"}\n'
	elif left=$(pending_left); then
		mine=false
		[ "$(pending_get ip)" = "${REMOTE_ADDR:-}" ] && mine=true
		printf '{"ok":true,"state":"pending","left":%s,"mine":%s}\n' "$left" "$mine"
	else
		printf '{"ok":true,"state":"none"}\n'
	fi
	exit 0
fi

if ws03_claimed; then
	fail "this camera already has a password; use the panel or the serial console" "403 Forbidden"
fi

case "$op" in
token)
	# BusyBox httpd passes CGI output through verbatim, so the headers are ours.
	t=$(csrf_token) || fail "token unavailable" "500 Internal Server Error"
	printf 'Content-Type: text/plain\r\nCache-Control: no-store\r\n\r\n%s\n' "$t"
	exit 0
	;;
info)
	[ "${REQUEST_METHOD:-GET}" = POST ] && fail "info requires GET" "405 Method Not Allowed"
	_m=$(mac4)
	_h=$(cur_hostname)
	[ -n "$_h" ] || _h="ws03-$_m"
	_ap=false
	_ssid=""
	if [ -f "$AP_MODE_FILE" ]; then
		_ap=true
		_ssid=$(sed -n '1p' "$AP_MODE_FILE" 2>/dev/null | sed 's/[^A-Za-z0-9._ -]//g')
	fi
	_wifi=false
	has_ssid "$WPA_CONF" && _wifi=true
	json_hdr
	printf '{"ok":true,"mac4":"%s","hostname":"%s","ap_mode":%s,"ap_ssid":"%s","has_wifi":%s,"ttl":%s}\n' \
		"$_m" "$(json_esc "$_h")" "$_ap" "$(json_esc "$_ssid")" "$_wifi" "$TTL"
	exit 0
	;;
scan)
	[ "${REQUEST_METHOD:-GET}" = POST ] && fail "scan requires GET" "405 Method Not Allowed"
	json_hdr
	# wpa_cli scan_results: bssid TAB freq TAB signal TAB flags TAB ssid. One entry
	# per SSID (strongest signal wins), hidden networks dropped, JSON-escaped in
	# awk (backslash, quote; control characters removed). The page sorts.
	# js() escapes character by character: BusyBox awk's gsub() drops the
	# backslash of a "\\\"" replacement, so gsub-based escaping emitted a bare
	# quote and broke the JSON (host test under BusyBox awk).
	printf '{"ok":true,"networks":['
	if [ -s "$SCAN_FILE" ]; then
		awk -F '\t' '
			function js(s,  o, i, c) {
				o = ""
				for (i = 1; i <= length(s); i++) {
					c = substr(s, i, 1)
					if (c == "\\" || c == "\"") o = o "\\" c
					else if (c >= " ") o = o c
				}
				return o
			}
			NF >= 5 && $1 ~ /^[0-9a-fA-F:]+$/ {
				s = $5; for (i = 6; i <= NF; i++) s = s "\t" $i
				if (s == "" || s ~ /^(\\x00)+$/) next
				sig = $3 + 0
				sec = ($4 ~ /WPA|WEP|SAE|RSN/) ? "true" : "false"
				if (!(s in best) || sig > best[s]) { best[s] = sig; secure[s] = sec }
			}
			END {
				n = 0
				for (s in best) {
					printf "%s{\"ssid\":\"%s\",\"signal\":%d,\"secure\":%s}", (n++ ? "," : ""), js(s), best[s], secure[s]
					if (n >= 40) break
				}
			}' "$SCAN_FILE" 2>/dev/null
	fi
	printf ']}\n'
	exit 0
	;;
esac

# ---- op=set: validate, then park for the button tap ----------------------------------------
[ "${REQUEST_METHOD:-}" = POST ] || fail "setup requires POST" "405 Method Not Allowed"
n=${CONTENT_LENGTH:-0}
case "$n" in ''|*[!0-9]*) fail "bad Content-Length" ;; esac
[ "$n" -ge 1 ] && [ "$n" -le "$MAXBODY" ] || fail "bad Content-Length"
BODY=$(head -c "$n" 2>/dev/null)
[ -n "$BODY" ] || fail "empty body"

# body_field <name>: URL-decoded value of one form field, or nothing. The value
# must pass the same whitelist cgi.sh's param_enc uses (so spaces arrive as "+"
# or %20 and a backslash can never reach printf %b), and the only escapes
# printf %b can see are the \xHH this function itself built.
body_field() {
	v=$(printf '%s' "$BODY" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1)
	case "$v" in *[!A-Za-z0-9_.~%+*!\'\(\)-]*) return 1 ;; esac
	case "$v" in *%[01][0-9A-Fa-f]*|*%7[Ff]*) return 1 ;; esac
	case "$(printf '%s' "$v" | sed 's/%[0-9A-Fa-f][0-9A-Fa-f]//g')" in *%*) return 1 ;; esac
	printf '%s' "$v" | sed 's/+/ /g; s/%\([0-9A-Fa-f][0-9A-Fa-f]\)/\\x\1/g'
}

got=$(body_field csrf) || fail "bad characters in csrf" "403 Forbidden"
want=$(csrf_token) || fail "token unavailable" "403 Forbidden"
[ -n "$got" ] && [ "$got" = "$want" ] || fail "missing or bad csrf token" "403 Forbidden"

raw=$(body_field p1) || fail "bad characters in the password"
pw1=$(printf '%b' "$raw")
raw=$(body_field p2) || fail "bad characters in the password"
pw2=$(printf '%b' "$raw")
[ "$pw1" = "$pw2" ] || fail "the two passwords differ"
ws03_valid_password "$pw1" || fail "the password must be 8-63 printable ASCII characters"

raw=$(body_field name) || fail "bad characters in the camera name"
name=$(printf '%b' "$raw")
if [ -n "$name" ]; then
	[ ${#name} -le 32 ] || fail "the camera name must be 1-32 characters"
	case "$name" in
		[!A-Za-z0-9]*) fail "the camera name must start with a letter or digit" ;;
		*[!A-Za-z0-9_-]*) fail "the camera name may use only letters, digits, - and _" ;;
	esac
fi

# Optional Wi-Fi block, encoded exactly as wifi.cgi does (hex SSID, 64-hex PSK).
raw=$(body_field ssid) || fail "bad characters in the Wi-Fi network name"
ssid=$(printf '%b' "$raw")
raw=$(body_field psk) || fail "bad characters in the Wi-Fi password"
psk=$(printf '%b' "$raw")
key_line=""
ssid_hex=""
psk_hex=""
if [ -n "$ssid" ]; then
	[ "$(printf '%s' "$ssid" | wc -c)" -le 32 ] || fail "the Wi-Fi name must be 32 bytes or less"
	ssid_hex=$(printf '%s' "$ssid" | od -v -An -tx1 | tr -d ' \n')
	case "$ssid_hex" in ''|*[!0-9a-f]*) fail "internal: ssid encoding failed" ;; esac
	[ ${#ssid_hex} -ge 2 ] && [ ${#ssid_hex} -le 64 ] && [ $(( ${#ssid_hex} % 2 )) -eq 0 ] \
		|| fail "internal: ssid encoding failed"
	if [ -n "$psk" ]; then
		case "$psk" in *[!\ -~]*) fail "the Wi-Fi password must be printable ASCII" ;; esac
		[ ${#psk} -ge 8 ] && [ ${#psk} -le 63 ] || fail "the Wi-Fi password must be 8-63 characters"
		k=$(wpa_passphrase "$ssid" "$psk" 2>/dev/null | sed -n 's/^[[:space:]]*psk=\([0-9a-f]\{64\}\)$/\1/p' | head -1)
		[ -n "$k" ] || fail "could not derive the Wi-Fi key" "500 Internal Server Error"
		key_line="psk=$k"
		psk_hex=$(printf '%s' "$psk" | od -v -An -tx1 | tr -d ' \n')
	else
		key_line="key_mgmt=NONE"
	fi
elif [ -n "$psk" ]; then
	fail "enter the Wi-Fi name as well as its password"
fi

# Optional timezone: a POSIX TZ string for /etc/TZ (musl reads it; this image
# has no zoneinfo), plus the IANA name it came from, for display only.
raw=$(body_field tz) || fail "bad characters in the timezone"
tz=$(printf '%b' "$raw")
if [ -n "$tz" ]; then
	[ ${#tz} -le 64 ] || fail "the timezone is too long"
	case "$tz" in
		[A-Za-z\<]*) ;;
		*) fail "the timezone is not a POSIX TZ string" ;;
	esac
	case "$tz" in *[!A-Za-z0-9\<\>+,./:-]*) fail "the timezone is not a POSIX TZ string" ;; esac
fi
raw=$(body_field tzname) || fail "bad characters in the timezone name"
tzname=$(printf '%b' "$raw")
[ ${#tzname} -le 48 ] || fail "the timezone name is too long"
case "$tzname" in *[!A-Za-z0-9_+/-]*) fail "bad characters in the timezone name" ;; esac
[ -n "$tz" ] || tzname=""

raw=$(body_field mount) || fail "bad mounting value"
mount=$(printf '%b' "$raw")
case "$mount" in ''|upright|ceiling) ;; *) fail "mounting must be upright or ceiling" ;; esac

grep -q '^root:' "$WS03_SHADOW" 2>/dev/null || fail "root entry missing" "500 Internal Server Error"
pw_hex=$(printf '%s' "$pw1" | od -v -An -tx1 | tr -d ' \n')
[ "${#pw_hex}" -eq $(( ${#pw1} * 2 )) ] || fail "password encoding failed" "500 Internal Server Error"
unset pw1 pw2 raw BODY

# Park it: one field per line, every value already whitelisted or hex, so
# claim-commit reads it with sed and never sources it.
umask 077
exec 9>"$WS03_CLAIM_LOCK"
flock -xn 9 || fail "another claim is completing; retry" "409 Conflict"
ws03_claimed && fail "this camera already has a password" "403 Forbidden"
if left=$(pending_left) && [ "$(pending_get ip)" != "${REMOTE_ADDR:-}" ]; then
	fail "another device is already setting up this camera; try again in ${left} s" "409 Conflict"
fi
ptmp=$(mktemp "$PENDING.XXXXXX") || fail "could not park the request" "500 Internal Server Error"
{
	printf 'ip=%s\n' "$(printf '%s' "${REMOTE_ADDR:-}" | sed 's/[^0-9A-Fa-f.:]//g')"
	printf 't=%s\n' "$(now_s)"
	printf 'pw_hex=%s\n' "$pw_hex"
	printf 'name=%s\n' "$name"
	printf 'ssid_hex=%s\n' "$ssid_hex"
	printf 'key=%s\n' "$key_line"
	printf 'psk_hex=%s\n' "$psk_hex"
	printf 'tz=%s\n' "$tz"
	printf 'tzname=%s\n' "$tzname"
	printf 'mount=%s\n' "$mount"
} > "$ptmp" || { rm -f "$ptmp"; fail "could not park the request" "500 Internal Server Error"; }
chmod 600 "$ptmp"
mv -f "$ptmp" "$PENDING" || { rm -f "$ptmp"; fail "could not park the request" "500 Internal Server Error"; }
rm -f "$DONE"
exec 9>&-

json_hdr
printf '{"ok":true,"pending":true,"ttl":%s}\n' "$TTL"
# "Tap me": three short beeps from the camera itself, after the reply.
[ -x "$AUDIO" ] && ( "$AUDIO" chime 1000:90 1000:90 1000:90 --gap 110 ) >/dev/null 2>&1 </dev/null &
exit 0
