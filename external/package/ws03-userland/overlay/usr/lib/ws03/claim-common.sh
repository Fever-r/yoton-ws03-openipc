#!/bin/sh
# Both claim doors serialize shadow/ONVIF writes on this tmpfs lock.
WS03_CLAIM_LOCK=${WS03_CLAIM_LOCK:-/var/run/ws03-claim.lock}
WS03_SHADOW=${WS03_SHADOW:-/etc/shadow}
WS03_ONVIF_CONF=${WS03_ONVIF_CONF:-/etc/onvif.conf}

ws03_root_field() { awk -F: '$1 == "root" && NF >= 3 { print $2; exit }' "$WS03_SHADOW" 2>/dev/null; }
ws03_claimed() { [ -n "$(ws03_root_field)" ]; }

ws03_onvif_ready() (
	h=$(ws03_root_field)
	case "$h" in ''|'!'*|'*'*) exit 1 ;; esac
	[ "$(stat -c %a "$WS03_ONVIF_CONF" 2>/dev/null)" = 600 ] || exit 1
	# The marker is the shadow field at sync time, not a second auth source.
	# A standalone passwd/lock must not leave an old ONVIF password active.
	awk -v h="$h" '
		/^# ws03-shadow=/ { markers++; matched = (substr($0, 15) == h) }
		tolower($0) ~ /^user=/ { users++; user = substr($0, 6) }
		tolower($0) ~ /^password=/ { passwords++; pw = substr($0, 10) }
		END { exit !(markers == 1 && matched && users == 1 && user == "root" &&
			passwords == 1 && pw != "" && pw != "\"\"") }' "$WS03_ONVIF_CONF"
)

ws03_valid_password() {
	[ "${#1}" -ge 8 ] && [ "${#1}" -le 63 ] || return 1
	case "$1" in *[!\ -~]*) return 1 ;; esac
}

# Read data only, preserve backslashes/quotes/equals literally. The upstream
# INI parser removes one pair of enclosing quotes, not escape sequences.
ws03_onvif_credentials() (
	umask 077
	tmp=$(mktemp "$WS03_ONVIF_CONF.XXXXXX") || exit 1
	trap 'rm -f "$tmp"' EXIT
	awk 'tolower($0) !~ /^(user|password)=/ && $0 !~ /^# ws03-shadow=/' "$WS03_ONVIF_CONF" >"$tmp" || exit 1
	if [ "$#" = 2 ]; then
		ws03_valid_password "$1" || exit 1
		printf 'user=root\npassword="%s"\n# ws03-shadow=%s\n' "$1" "$2" >>"$tmp" || exit 1
	else
		printf 'user=\npassword=\n' >>"$tmp" || exit 1
	fi
	fsync "$tmp" && mv -f "$tmp" "$WS03_ONVIF_CONF" && sync
)

ws03_commit_password() (
	ws03_valid_password "$1" && ! ws03_claimed || exit 1
	hash=$(printf '%s\n' "$1" | mkpasswd -m sha512 -P 0) || exit 1
	case "$hash" in \$6\$?*) ;; *) exit 1 ;; esac
	case "$hash" in *[!A-Za-z0-9./\$]*) exit 1 ;; esac
	umask 077
	tmp=$(mktemp "$WS03_SHADOW.XXXXXX") || exit 1
	trap 'rm -f "$tmp"' EXIT
	awk -F: -v OFS=: -v h="$hash" '
		$1 == "root" { if (NF < 3 || $2 != "" || found++) exit 1; $2 = h }
		{ print }
		END { if (found != 1) exit 1 }' "$WS03_SHADOW" >"$tmp" || exit 1
	fsync "$tmp" || exit 1
	# Stage ONVIF first. Until the shadow rename succeeds neither server can
	# start. On a clean failure, remove the staged credential as well.
	ws03_onvif_credentials "$1" "$hash" || exit 1
	mv -f "$tmp" "$WS03_SHADOW" || { ws03_onvif_credentials; exit 1; }
	sync
)

ws03_start_claimed_services() {
	"${WS03_HTTPD_INIT:-/etc/init.d/S85ws03httpd}" restart >/dev/null 2>&1 || :
	"${WS03_INIT:-/etc/init.d/S95ws03}" start >/dev/null 2>&1 || :
	"${WS03_ONVIF_INIT:-/etc/init.d/S96onvifserver}" restart >/dev/null 2>&1 || :
}
