# shared helpers for /var/www/cgi-bin/ws03/*.cgi (sourced; BusyBox ash). Inputs are NEVER eval'd or
# passed to a shell: every parameter must match a strict whitelist and is passed as a single argv word.
PATH=/usr/bin:/usr/sbin:/bin:/sbin

json_hdr() { printf 'Content-Type: application/json\r\nCache-Control: no-store\r\n\r\n'; }

fail() { # message [status]
	printf 'Status: %s\r\nContent-Type: application/json\r\nCache-Control: no-store\r\n\r\n' "${2:-400 Bad Request}"
	printf '{"ok":false,"err":"%s"}\n' "$1"
	exit 0
}

# ---- CSRF guard for state changes -----------------------------------------------------------
# Reads (status, scan, state, the live snapshot) stay GET. Every state-changing CGI must also be
# POST and must carry the token this panel issued: GET/HEAD -> 405, missing or wrong token -> 403,
# both before any side effect. A page on another site cannot read the token (token.cgi answers only
# an authenticated same-origin GET, with Cache-Control: no-store), so a browser holding cached
# Basic credentials still cannot make the panel save Wi-Fi, move the motors or apply settings from
# a cross-site URL or form.
# The token is 32 hex chars in /tmp/ws03csrf (mode 0600, root only, regenerated each boot). It is
# not derived from any password and is never logged.
CSRF_FILE=${WS03_CSRF_FILE:-/tmp/ws03csrf}

# Variables in this block are _csrf_* prefixed: the callers already use t, s, iv, ssid, ...
csrf_new() { # print 16 random bytes as hex, or fail
	_csrf_t=$(head -c 16 /dev/urandom 2>/dev/null | od -An -tx1 | tr -d ' \n')
	[ ${#_csrf_t} -eq 32 ] || _csrf_t=$(sed 's/-//g' /proc/sys/kernel/random/uuid 2>/dev/null | tr -d ' \n')
	case "$_csrf_t" in ''|*[!0-9a-f]*) return 1 ;; esac
	[ ${#_csrf_t} -eq 32 ] || return 1
	printf '%s' "$_csrf_t"
}

csrf_token() { # print the panel token, creating it (mode 0600) on first use
	_csrf_t=$(cat "$CSRF_FILE" 2>/dev/null)
	case "$_csrf_t" in
		''|*[!0-9a-f]*) ;;
		*) [ ${#_csrf_t} -eq 32 ] && { printf '%s' "$_csrf_t"; return 0; } ;;
	esac
	_csrf_t=$(csrf_new) || return 1
	# O_EXCL-style create: umask 077 + noclobber, so two racing requests cannot half-write it
	# and whatever is already there is never truncated.
	( umask 077; set -C; printf '%s\n' "$_csrf_t" > "$CSRF_FILE" ) 2>/dev/null || _csrf_t=$(cat "$CSRF_FILE" 2>/dev/null)
	[ ${#_csrf_t} -eq 32 ] || return 1
	printf '%s' "$_csrf_t"
}

require_post() { # guard for every state-changing op: POST + this panel's token, else 405/403
	[ "${REQUEST_METHOD:-}" = POST ] || fail "state change requires POST with a csrf token" "405 Method Not Allowed"
	_csrf_got=$(printf '%s' "$QUERY_STRING" | tr '&' '\n' | sed -n 's/^csrf=//p' | head -n 1)
	case "$_csrf_got" in ''|*[!0-9a-f]*) fail "missing or bad csrf token" "403 Forbidden" ;; esac
	_csrf_want=$(csrf_token) || fail "csrf token unavailable" "403 Forbidden"
	[ "$_csrf_got" = "$_csrf_want" ] || fail "missing or bad csrf token" "403 Forbidden"
}

# param <name>: sets $P to the first occurrence's value (no URL-decoding; only [A-Za-z0-9_.-] allowed,
# max 40 chars, else 400). Called directly (not in $(...)) so that fail() really ends the CGI.
param() {
	P=$(printf '%s' "$QUERY_STRING" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1)
	case "$P" in *[!A-Za-z0-9_.-]*) fail "bad characters in $1" ;; esac
	[ ${#P} -le 40 ] || fail "$1 too long"
}

# param_enc <name>: like param, for a URL-encoded value (encodeURIComponent output, <= 200 chars
# encoded). Sets $P to the decoded text. Whitelist first, then every %XX is turned into \xXX and
# expanded by printf %b in a single pass (no backslash can be in the input), so the decoded text is
# only ever data. Control characters (%00-%1F, %7F) are refused. Never eval'd or put in a command line.
param_enc() {
	P=$(printf '%s' "$QUERY_STRING" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1)
	case "$P" in *[!A-Za-z0-9_.~%+*!\'\(\)-]*) fail "bad characters in $1" ;; esac
	[ ${#P} -le 200 ] || fail "$1 too long"
	case "$P" in *%[01][0-9A-Fa-f]*|*%7[Ff]*) fail "control characters in $1" ;; esac
	case "$(printf '%s' "$P" | sed 's/%[0-9A-Fa-f][0-9A-Fa-f]//g')" in *%*) fail "bad escape in $1" ;; esac
	P=$(printf '%s' "$P" | sed 's/+/ /g; s/%\([0-9A-Fa-f][0-9A-Fa-f]\)/\\x\1/g')
	P=$(printf '%b' "$P")
}

# json_esc <text>: print text escaped for use inside a JSON string (control chars dropped)
json_esc() {
	printf '%s' "$1" | tr '\n\r\t' '   ' | tr -d '\001-\037' | sed 's/\\/\\\\/g; s/"/\\"/g'
}

isint() { # value min max
	case "$1" in ''|-|*[!0-9-]*|*?-*) return 1 ;; esac
	[ ${#1} -le 9 ] || return 1
	[ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

# reply_rc <rc> <output>: JSON result with sanitized output text
reply_rc() {
	json_hdr
	txt=$(json_esc "$(printf '%s' "$2" | tr '\n\r\t' '   ' | cut -c1-300)")
	if [ "$1" = 0 ]; then
		printf '{"ok":true,"out":"%s"}\n' "$txt"
	else
		printf '{"ok":false,"rc":%s,"out":"%s"}\n' "$1" "$txt"
	fi
	exit 0
}

# run_json <cmd...>: run with a timeout, report as JSON
run_json() {
	o=$(timeout "${TMO:-8}" "$@" 2>&1)
	reply_rc $? "$o"
}
