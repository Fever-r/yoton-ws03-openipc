#!/usr/bin/env bash
# Host test for the WS03 Wi-Fi link watchdog and the S95ws03 hooks it relies on.
# Not shipped. Drives the real scripts under busybox ash against a sandbox of
# fake /sys, /proc, route, shadow and stub commands. No camera, no network.
#
#   bash general/package/ws03-userland/tests/test_wifi_watchdog.sh
#
# Needs: bash and busybox on the host.

set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PKG=$(dirname "$HERE")
WD=$PKG/overlay/usr/lib/ws03/wifi-watchdog
S95=$PKG/overlay/etc/init.d/S95ws03
BB=$(command -v busybox) || { echo "busybox not found"; exit 2; }
REAL_PATH=$PATH

pass=0
fail=0
SB=

ok() { pass=$((pass + 1)); echo "PASS  $1"; }
bad() { fail=$((fail + 1)); echo "FAIL  $1"; }
check() { # check <name> <command...>
    local name=$1
    shift
    if "$@"; then ok "$name"; else bad "$name"; fi
}
eq() { # eq <name> <got> <want>
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi
}

# ---------------------------------------------------------------- sandbox
mkstub() { # mkstub <name> <body>: log the call, then run body
    {
        echo '#!/bin/sh'
        echo "echo \"$1\${*:+ \$*}\" >> \"\$SB/calls.log\""
        printf '%s\n' "$2"
    } > "$SB/bin/$1"
    chmod +x "$SB/bin/$1"
}
# Wrapper that logs and then runs the real applet, so a forked applet shows up.
mkfork() {
    {
        echo '#!/bin/sh'
        echo "echo \"$1\${*:+ \$*}\" >> \"\$SB/calls.log\""
        echo "PATH=$REAL_PATH exec $BB $1 \"\$@\""
    } > "$SB/bin/$1"
    chmod +x "$SB/bin/$1"
}

fresh() {
    [ -n "$SB" ] && rm -rf "$SB"
    SB=$(mktemp -d)
    export SB
    mkdir -p "$SB/bin" "$SB/sys/wlan0/statistics" "$SB/proc/100" "$SB/tmp" "$SB/etc"
    echo up > "$SB/sys/wlan0/operstate"
    echo 1000 > "$SB/sys/wlan0/statistics/rx_packets"
    echo wpa_supplicant > "$SB/proc/100/comm"
    echo 100 > "$SB/wpa.pid"
    printf 'Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\n' > "$SB/route"
    printf 'wlan0\t00000000\t010200C0\t0003\t0\t0\t0\t00000000\n' >> "$SB/route"
    printf 'wlan0\t000200C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\n' >> "$SB/route"
    printf 'root:fixture-claimed:19000:0:99999:7:::\ndaemon:*:1:0:::::\n' > "$SB/shadow"
    printf 'network={\n    ssid="x"\n    psk="y"\n}\n' > "$SB/wpa.conf"
    : > "$SB/calls.log"
    echo 0 > "$SB/ping_rc"

    mkstub arping 'read -r rc < "$SB/ping_rc"; [ -e "$SB/ping_makes_lock" ] && : > "$SB/upgrade.lock"; exit $rc'
    mkstub logger 'exit 0'
    mkstub wpa_cli 'exit 0'
    mkstub pidof '[ "$1" = udhcpc ] && echo "321 322"; [ "$1" = wpa_supplicant ] && echo 100; exit 0'
    mkstub reboot 'echo "backoff-at-reboot=$(read -r b < "$SB/backoff" 2>/dev/null; echo "$b")" >> "$SB/calls.log"; [ -f "$SB/upgrade.lock" ] && echo lock-at-reboot >> "$SB/calls.log"; exit 0'
    mkstub sync 'exit 0'
    mkstub sleep 'exit 0'
    mkstub killall 'exit 0'
    mkstub ifconfig 'exit 0'
    mkstub hostname 'exit 0'
    mkstub mount 'exit 1'
    mkstub wpa_supplicant 'exit 0'
    mkstub udhcpc 'exit 0'
    mkstub udhcpd 'exit 0'
    : > "$SB/has_ip"
    mkstub ip 'if [ "$1 $2" = "-4 addr" ] && [ -e "$SB/has_ip" ]; then echo "    inet 192.0.2.50/24"; fi; exit 0'
    # Stub S95 as seen by the watchdog: records the subcommand only.
    cat > "$SB/S95" <<'EOF'
#!/bin/sh
echo "S95 $*" >> "$SB/calls.log"
EOF
    chmod +x "$SB/S95"
    for a in rm cat sed grep head tr wc awk cut sort; do mkfork "$a"; done
    # kill is a shell builtin; a kill stub on PATH would not be used by sh.
    wdenv
}

wdenv() {
    export WS03_WIFIWD_SYSNET="$SB/sys" WS03_WIFIWD_PROC="$SB/proc" \
        WS03_WIFIWD_SHADOW="$SB/shadow" WS03_WIFIWD_UPGRADE_LOCK="$SB/upgrade.lock" \
        WS03_WIFIWD_APMODE="$SB/ap_mode" WS03_WIFIWD_PAIRING="$SB/pairing" \
        WS03_WIFIWD_APPLY_LOCK="$SB/apply.lock" WS03_WIFIWD_WPACONF="$SB/wpa.conf" \
        WS03_WIFIWD_WPAPID="$SB/wpa.pid" WS03_WIFIWD_ROUTE="$SB/route" \
        WS03_WIFIWD_RUNSTATE="$SB/state" WS03_WIFIWD_BACKOFF="$SB/backoff" \
        WS03_WIFIWD_OFF="$SB/off" WS03_WIFIWD_LOG="$SB/ws03.log" \
        WS03_WIFIWD_S95="$SB/S95" WS03_WIFIWD_REBOOT_GRACE=0
    unset WS03_WIFIWD_INTERVAL WS03_WIFIWD_T2A WS03_WIFIWD_T2B WS03_WIFIWD_T3 \
        WS03_WIFIWD_GONE WS03_WIFIWD_HEALTHY_CLEAR
}

# Run N steps. RXTICK=1 (default) bumps rx_packets before each, i.e. traffic.
RXTICK=1
steps() {
    local i rx
    for i in $(seq 1 "$1"); do
        if [ "$RXTICK" = 1 ]; then
            rx=$(cat "$SB/sys/wlan0/statistics/rx_packets")
            echo $((rx + 1)) > "$SB/sys/wlan0/statistics/rx_packets"
        fi
        PATH="$SB/bin:$REAL_PATH" "$BB" sh "$WD" step
    done
}

# Run until the first reboot call; print the step number, or 0 if none by $1.
until_reboot() {
    local i
    for i in $(seq 1 "$1"); do
        steps 1
        if grep -qE '^reboot( |$)' "$SB/calls.log"; then echo "$i"; return; fi
    done
    echo 0
}

calls() { grep -cE "^$1( |\$)" "$SB/calls.log"; }
reboots() { grep -cE '^reboot$' "$SB/calls.log"; }
break_link() { echo down > "$SB/sys/wlan0/operstate"; echo 1 > "$SB/ping_rc"; RXTICK=0; }
heal_link() { echo up > "$SB/sys/wlan0/operstate"; echo 0 > "$SB/ping_rc"; RXTICK=1; }
total_calls() { wc -l < "$SB/calls.log" | tr -d ' '; }

echo "== syntax"
check "busybox sh -n wifi-watchdog" "$BB" sh -n "$WD"
check "busybox sh -n S95ws03" "$BB" sh -n "$S95"

echo "== healthy steady state"
fresh; RXTICK=1
steps 25
eq "healthy x25: one IPv4 query per step, no other calls" "$(calls ip):$(total_calls)" 25:25
check "healthy x25: no backoff file written" test ! -e "$SB/backoff"
check "healthy x25: no log lines" test ! -s "$SB/ws03.log"

fresh; RXTICK=1
steps 3
RXTICK=0
steps 1
eq "rx stall: exactly one ARP probe" "$(calls arping)" 1
eq "rx stall: probe bound to wlan0 and gateway" "$(grep '^arping' "$SB/calls.log")" "arping -I wlan0 -c 1 -w 3 192.0.2.1"
eq "four steps: four IPv4 checks plus one ARP probe" "$(total_calls)" 5
steps 10
eq "rx stall, ping ok x10: still no escalation" "$(reboots)$(calls wpa_cli)$(calls S95)" 000
check "ping ok keeps counters at zero" grep -q '^0 0 ' "$SB/state"

fresh; heal_link; RXTICK=1; steps 3; RXTICK=0; echo 1 > "$SB/ping_rc"
steps 1
check "rx stall + ping fail counts as bad" grep -q '^1 0 ' "$SB/state"

fresh; rm -f "$SB/has_ip"; steps 1
check "IPv4 absent despite a default route: counts as bad" grep -q '^1 0 ' "$SB/state"
fresh; sed -i 's/010200C0	0003/010200C0	0002/' "$SB/route"; steps 1
check "inactive default route: counts as bad" grep -q '^1 0 ' "$SB/state"

echo "== inert conditions (50 broken steps, nothing may happen)"
inert_case() { # inert_case <name> <setup-function>
    fresh; break_link
    "$2"
    steps 50
    eq "$1: no probe or escalation calls" "$(reboots)$(calls wpa_cli)$(calls S95)$(calls arping)$(calls logger)" 00000
    check "$1: no backoff file" test ! -e "$SB/backoff"
    check "$1: counters stay zero" grep -q '^0 0 0' "$SB/state"
}
s_unclaimed() { printf 'root::19000:0:99999:7:::\n' > "$SB/shadow"; }
s_apmode() { echo WS03-Setup-EEFF > "$SB/ap_mode"; }
s_pairing() { : > "$SB/pairing"; }
s_upgrade() { : > "$SB/upgrade.lock"; }
s_optout() { : > "$SB/off"; }
s_applylive() { echo 100 > "$SB/apply.lock"; }
s_nossid() { printf 'ctrl_interface=/x\nscan_ssid=1\n' > "$SB/wpa.conf"; }
s_noshadow() { rm -f "$SB/shadow"; }
inert_case "unclaimed (empty root hash)" s_unclaimed
inert_case "unclaimed (no shadow file)" s_noshadow
inert_case "setup AP file" s_apmode
inert_case "pairing file" s_pairing
inert_case "sysupgrade lock" s_upgrade
inert_case "wifi-apply lock, live pid" s_applylive
inert_case "opt-out marker" s_optout
inert_case "no ssid in wpa_supplicant.conf" s_nossid

fresh; break_link
echo 99999 > "$SB/apply.lock"
steps 1
check "wifi-apply lock, dead pid: removed" test ! -e "$SB/apply.lock"
check "wifi-apply lock, dead pid: watchdog active again" grep -q '^1 0 ' "$SB/state"

fresh; break_link; : > "$SB/upgrade.lock"; steps 30
rm -f "$SB/upgrade.lock"
steps 1
check "upgrade lock released: counting restarts from 1" grep -q '^1 0 ' "$SB/state"

# Traffic-failure mode (link looks up, nothing arrives, gateway silent) is the
# only path that forks during a step, so it is where a lock can appear mid-step.
fresh; echo 1 > "$SB/ping_rc"; RXTICK=0
steps 1
steps 19
: > "$SB/ping_makes_lock"
steps 1
eq "lock appears during step 20: no reboot" "$(reboots)" 0
check "lock appears during step 20: no backoff file" test ! -e "$SB/backoff"
check "lock appears during step 20: counters reset" grep -q '^0 0 ' "$SB/state"
steps 5
eq "lock stays: still no reboot" "$(reboots)" 0

echo "== escalation tiers"
fresh; break_link
rm -f "$SB/proc/100/comm"; echo 99999 > "$SB/wpa.pid"
steps 1
eq "tier 1: wpa dead -> immediate wifi-rejoin" "$(grep -c '^S95 wifi-rejoin' "$SB/calls.log")" 1
check "tier 1: logged with reason" grep -q 'tier 1 rejoin: wpa_supplicant not running' "$SB/ws03.log"
check "tier 1: logger called" grep -q 'logger -t ws03-wifiwd -p daemon.warn' "$SB/calls.log"
eq "tier 1: no reconnect in same step" "$(calls wpa_cli)" 0

fresh; break_link
echo wpa_supplicant > "$SB/proc/100/comm"; echo 100 > "$SB/proc/100/comm"
steps 1
eq "wpa comm mismatch counts as dead" "$(grep -c '^S95 wifi-rejoin' "$SB/calls.log")" 1

fresh; break_link; rm -f "$SB/wpa.pid"
steps 1
eq "pidfile missing: falls back to one pidof (alive)" "$(calls pidof)" 1
eq "pidfile missing but process alive: no rejoin from tier 1" "$(grep -c '^S95' "$SB/calls.log")" 0

fresh; break_link
steps 3
eq "step 3: no wpa_cli yet" "$(calls wpa_cli)" 0
steps 1
eq "tier 2a at step 4: wpa_cli reconnect" "$(grep -c '^wpa_cli -i wlan0 reconnect' "$SB/calls.log")" 1
check "tier 2a at step 4: renews udhcpc (USR1) pids via pidof" grep -q '^pidof udhcpc' "$SB/calls.log"
eq "step 4: no rejoin yet" "$(calls S95)" 0
steps 3
eq "step 7: no rejoin yet" "$(calls S95)" 0
steps 1
eq "tier 2b at step 8: wifi-rejoin" "$(grep -c '^S95 wifi-rejoin' "$SB/calls.log")" 1
steps 11
eq "steps 9-19: no more rejoins" "$(calls S95)" 1
eq "steps 9-19: no reboot" "$(reboots)" 0

echo "== tier 3 and backoff"
fresh; break_link
eq "tier 3 fires at step 20" "$(until_reboot 40)" 20
eq "tier 3: backoff file holds 1" "$(cat "$SB/backoff")" 1
eq "tier 3: backoff written before reboot" "$(grep '^backoff-at-reboot' "$SB/calls.log" | head -n1)" "backoff-at-reboot=1"
check "tier 3: sync before reboot" bash -c "grep -nE '^(sync|reboot)( |\$)' '$SB/calls.log' | head -n2 | tr '\n' ' ' | grep -qE '^[0-9]+:sync.*[0-9]+:reboot'"
check "tier 3: logged with counters" grep -q 'tier 3 REBOOT.*bad=20 gone=0 backoff=0' "$SB/ws03.log"
check "tier 3: OTA lock held at reboot request" grep -qx lock-at-reboot "$SB/calls.log"
check "tier 3: sleeps the grace period between" grep -q '^sleep 0' "$SB/calls.log"

fresh; break_link; echo 1 > "$SB/backoff"
eq "backoff 1: tier 3 at step 40" "$(until_reboot 60)" 40
eq "backoff 1: file now 2" "$(cat "$SB/backoff")" 2

fresh; break_link; echo 2 > "$SB/backoff"
eq "backoff 2: tier 3 at step 80" "$(until_reboot 100)" 80

fresh; break_link; echo 5 > "$SB/backoff"
eq "backoff 5: capped at x6, step 120" "$(until_reboot 140)" 120
eq "backoff 5: file now 6" "$(cat "$SB/backoff")" 6

fresh; break_link; echo garbage > "$SB/backoff"
eq "garbage backoff file treated as 0" "$(until_reboot 40)" 20

fresh; break_link; rm -rf "$SB/sys/wlan0"; RXTICK=0
eq "wlan0 missing: tier 3 at step 4" "$(until_reboot 10)" 4
check "wlan0 missing: logged gone=4" grep -q 'wlan0 missing (bad=4 gone=4' "$SB/ws03.log"

fresh; break_link; rm -rf "$SB/sys/wlan0"; echo 1 > "$SB/backoff"
eq "missing interface respects persistent backoff" "$(until_reboot 12)" 8

fresh; break_link; rm -rf "$SB/sys/wlan0"
steps 3
mkdir -p "$SB/sys/wlan0/statistics"; heal_link
echo 1 > "$SB/sys/wlan0/statistics/rx_packets"
steps 1
check "wlan0 back after 3 missing: counters reset" grep -q '^0 0 ' "$SB/state"
rm -rf "$SB/sys/wlan0"; RXTICK=0
steps 3
eq "gone counter restarted: no reboot after 3 more" "$(reboots)" 0

fresh; break_link
steps 19
eq "19 bad steps: no reboot" "$(reboots)" 0
heal_link
steps 1
check "recovery resets bad counter" grep -q '^0 0 1 ' "$SB/state"
break_link
steps 19
eq "19 bad steps after recovery: still no reboot" "$(reboots)" 0
steps 1
eq "20th consecutive bad step after recovery: reboot" "$(reboots)" 1

fresh; break_link; echo 3 > "$SB/backoff"
eq "backoff 3 is also x6 (step 120)" "$(until_reboot 140)" 120

echo "== backoff clearing"
fresh; heal_link; echo 2 > "$SB/backoff"
steps 19
check "19 healthy steps: backoff file kept" test -e "$SB/backoff"
steps 1
check "20th healthy step: backoff file removed" test ! -e "$SB/backoff"

fresh; heal_link; echo 2 > "$SB/backoff"
steps 15; break_link; steps 1; heal_link
steps 19
check "healthy streak broken: still kept at 19" test -e "$SB/backoff"
steps 1
check "healthy streak broken: removed after 20 fresh" test ! -e "$SB/backoff"

fresh; heal_link
steps 30
check "healthy never creates a backoff file" test ! -e "$SB/backoff"
fresh; break_link; steps 19
check "bad steps below tier 3 never create a backoff file" test ! -e "$SB/backoff"

echo "== clean reboot"
fresh; break_link; steps 20
check "reboot holds the same exclusion lock as OTA" grep -qx lock-at-reboot "$SB/calls.log"
check "reboot returned: never force a reset" bash -c "! grep -qE '^reboot -f' '$SB/calls.log'"
check "clean reboot did not complete: release lock" test ! -e "$SB/upgrade.lock"
fresh; break_link; steps 20
eq "exactly one plain reboot" "$(grep -cE '^reboot$' "$SB/calls.log")" 1

echo "== status"
fresh; break_link; steps 2
out=$(PATH="$SB/bin:$REAL_PATH" "$BB" sh "$WD" status)
check "status prints state and counters" bash -c "echo '$out' | grep -q 'state: active' && echo '$out' | grep -q 'bad=2'"
: > "$SB/upgrade.lock"
out=$(PATH="$SB/bin:$REAL_PATH" "$BB" sh "$WD" status)
check "status names the inert reason" bash -c "echo '$out' | grep -q 'inert (upgrade)'"

echo "== S95ws03 hooks (sandboxed copy)"
s95_sandbox() {
    fresh
    mkdir -p "$SB/var/run" "$SB/s95tmp"
    # Tokens first: $SB itself lives under /tmp and must not be rewritten again.
    sed -e 's#/etc/#@ETC@/#g' -e 's#/tmp/#@TMP@/#g' -e 's#/var/run/#@RUN@/#g' \
        -e 's#/sys/#@SYS@/#g' "$S95" |
        sed -e "s#@ETC@#$SB/etc#g" -e "s#@TMP@#$SB/s95tmp#g" -e "s#@RUN@#$SB/var/run#g" \
            -e "s#@SYS@#$SB/sys#g" > "$SB/S95copy"
    cp "$SB/wpa.conf" "$SB/etc/wpa_supplicant.conf"
    export WS03_WIFI_APPLY_LOCK="$SB/applylock" WS03_AP_MODE_FILE="$SB/ap_mode" \
        WS03_PAIRING_FILE="$SB/pairing" WS03_HOSTNAME_FILE="$SB/hostname" \
        WS03_HOSTNAME_AUTO_FILE="$SB/hostname.auto" WS03_HOSTS_FILE="$SB/hosts"
    # wpa_supplicant stub records whether the apply lock exists at that moment.
    mkstub wpa_supplicant 'if [ -e "$WS03_WIFI_APPLY_LOCK" ]; then echo "lock-held pid=$(cat "$WS03_WIFI_APPLY_LOCK")" >> "$SB/calls.log"; else echo "lock-absent" >> "$SB/calls.log"; fi; exit 0'
}
runs95() { PATH="$SB/bin:$REAL_PATH" "$BB" sh "$SB/S95copy" "$@" >"$SB/s95.out" 2>&1; }

s95_sandbox
check "S95 copy parses" "$BB" sh -n "$SB/S95copy"
runs95 wifi-rejoin
check "wifi-rejoin: killall only udhcpc wpa_supplicant" grep -qx 'killall udhcpc wpa_supplicant' "$SB/calls.log"
check "wifi-rejoin: never kills udhcpd or ws03-dnsd" bash -c "! grep -E '^killall.*(udhcpd|dnsd)' '$SB/calls.log'"
check "wifi-rejoin: flushes wlan0" grep -q '^ip addr flush dev wlan0' "$SB/calls.log"
check "wifi-rejoin: wpa_supplicant gets -P pidfile" grep -q "^wpa_supplicant -B -D nl80211 -i wlan0 -c .* -P $SB/var/run/wpa_supplicant.wlan0.pid" "$SB/calls.log"
check "wifi-rejoin: udhcpc restarted" grep -q '^udhcpc -i wlan0' "$SB/calls.log"
check "wifi-rejoin: no setup AP (no udhcpd, no AP file)" bash -c "! grep -q '^udhcpd' '$SB/calls.log' && [ ! -e '$SB/ap_mode' ]"
check "wifi-rejoin: logged" grep -q 'Wi-Fi rejoin (link watchdog)' "$SB/s95tmp/ws03.log"

s95_sandbox
rm -f "$SB/etc/wpa_supplicant.conf"
runs95 wifi-rejoin
check "wifi-rejoin without a saved network: no AP fallback" bash -c "! grep -q '^udhcpd' '$SB/calls.log' && [ ! -e '$SB/ap_mode' ]"

s95_sandbox
: > "$SB/has_ip"
runs95 wifi-apply
check "wifi-apply: lock held while wpa_supplicant starts" grep -qE '^lock-held pid=[0-9]+$' "$SB/calls.log"
check "wifi-apply: lock removed on success" test ! -e "$SB/applylock"

s95_sandbox
rm -f "$SB/has_ip"
runs95 wifi-apply
check "wifi-apply failing into setup AP: AP came up" test -e "$SB/ap_mode"
check "wifi-apply failing into setup AP: lock removed" test ! -e "$SB/applylock"

s95_sandbox
rm -f "$SB/etc/wpa_supplicant.conf"
runs95 wifi-apply
check "wifi-apply with no saved network: lock removed" test ! -e "$SB/applylock"

s95_sandbox
check "usage line lists wifi-rejoin" bash -c "PATH='$SB/bin:$REAL_PATH' '$BB' sh '$SB/S95copy' bogus 2>&1 | grep -q wifi-rejoin"
check "S95 source has the -P pidfile" grep -q -- '-P /var/run/wpa_supplicant.wlan0.pid' "$S95"
check "S95 launches the watchdog with nice" grep -q 'nice -n 10 /usr/lib/ws03/wifi-watchdog run' "$S95"
check "S95 never arms the hardware watchdog" bash -c "! grep -q 'ws03-wdog' '$S95'"

echo "== S95ws03 stop(): watchdogs"
# stop() kills the Wi-Fi watchdog before stopping the other services.
s95_sandbox
sleep 30 & WDP=$!
echo "$WDP" > "$SB/var/run/ws03_wifiwd.pid"
runs95 stop
sleep 0.3
check "stop: Wi-Fi watchdog killed" bash -c "! kill -0 $WDP 2>/dev/null"
check "stop: pidfile removed" test ! -e "$SB/var/run/ws03_wifiwd.pid"
kill "$WDP" 2>/dev/null
wait 2>/dev/null

rm -rf "$SB"
echo
echo "$pass passed, $fail failed"
[ "$fail" = 0 ] && echo "ALL PASS ($pass/$pass)"
[ "$fail" = 0 ]
