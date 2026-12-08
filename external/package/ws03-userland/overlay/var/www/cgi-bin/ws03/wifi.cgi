#!/bin/sh
# /cgi-bin/ws03/wifi.cgi   Change the saved Wi-Fi config (station mode only).
# First boot and the 8 s reset do not use this page: they read the SD card.
#
#   op=state         -> JSON: {mode: sta|ap|none, ssid, ip}; ap = setup AP up
#   op=scan          -> JSON list of scanned SSIDs (needs an already-joined station)
#   op=save&ssid=&psk=&csrf= -> write /etc/wpa_supplicant.conf on flash and rejoin now (ssid/psk
#                         are URL-encoded; spaces and punctuation are fine; empty psk = open
#                         network). POST only, plus the token from token.cgi.
#
# All input is whitelisted by cgi.sh (param/param_enc). Nothing is eval'd or put in a command line
# except as one argv word; the SSID is stored as hex and the PSK as the 64-hex wpa_passphrase result.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh

CONF=/etc/wpa_supplicant.conf
AP_MODE_MARK=${WS03_AP_MODE_FILE:-/tmp/ws03_ap_mode}
PAIRING_FILE=${WS03_PAIRING_FILE:-/etc/ws03_pairing}

# Headers are sent once, by json_hdr on a success path or by fail() on a refusal; validate first.
param op
op=$P

case "$op" in
  state)
    mode=none; ssid=""; ip=""
    if [ -s "$AP_MODE_MARK" ]; then
      # Setup AP: wpa_supplicant is running here too, so test the marker first.
      mode=ap
      ssid=$(sed -n '1p' "$AP_MODE_MARK" 2>/dev/null)
      ip=$(ip addr show wlan0 2>/dev/null | awk '/inet /{print $2}' | cut -d/ -f1 | head -1)
    elif pidof wpa_supplicant >/dev/null 2>&1; then
      if ip addr show wlan0 2>/dev/null | grep -q 'inet '; then
        mode=sta
        ip=$(ip addr show wlan0 2>/dev/null | awk '/inet /{print $2}' | cut -d/ -f1 | head -1)
      fi
      if [ -s "$CONF" ]; then
        raw=$(sed -n 's/^[[:space:]]*ssid=\(.*[^[:space:]]\)[[:space:]]*$/\1/p' "$CONF" | head -1)
        case "$raw" in
          \"*\") ssid=${raw#\"}; ssid=${ssid%\"} ;;
          ''|*[!0-9A-Fa-f]*) ssid=$raw ;;
          *) ssid=$(printf '%b' "$(printf '%s' "$raw" | sed 's/[0-9A-Fa-f][0-9A-Fa-f]/\\x&/g')") ;;
        esac
      fi
    fi
    json_hdr
    printf '{"ok":true,"mode":"%s","ssid":"%s","ip":"%s"}\n' "$mode" "$(json_esc "$ssid")" "$ip"
    exit 0
    ;;
  scan)
    wpa_cli -p /var/run/wpa_supplicant -i wlan0 scan >/dev/null 2>&1
    sleep 2
    json_hdr
    printf '{"ok":true,"ssids":['
    TAB=$(printf '\t')
    # scan_results columns: bssid, frequency, signal, flags, ssid
    wpa_cli -p /var/run/wpa_supplicant -i wlan0 scan_results 2>/dev/null | tail -n +2 | {
      first=1
      while IFS=$TAB read -r bssid freq sig flags ssid; do
        [ -z "$ssid" ] && continue
        [ $first = 1 ] || printf ','
        first=0
        printf '{"bssid":"%s","ssid":"%s"}' "$(json_esc "$bssid")" "$(json_esc "$ssid")"
      done
    }
    printf ']}\n'
    exit 0
    ;;
  save)
    require_post            # writes /etc/wpa_supplicant.conf: POST + token only (see cgi.sh)
    param_enc ssid; ssid=$P
    param_enc psk; psk=$P  # empty -> open network
    [ -n "$ssid" ] || fail "ssid required"
    [ "$(printf '%s' "$ssid" | wc -c)" -le 32 ] || fail "ssid too long (32 bytes max)"
    # od -v: without it repeated 16-byte lines collapse to '*'. The result must be 2..64 even-length hex.
    ssid_hex=$(printf '%s' "$ssid" | od -v -An -tx1 | tr -d ' \n')
    case "$ssid_hex" in ''|*[!0-9a-f]*) fail "internal: ssid encoding failed" ;; esac
    [ ${#ssid_hex} -ge 2 ] && [ ${#ssid_hex} -le 64 ] && [ $(( ${#ssid_hex} % 2 )) -eq 0 ] || fail "internal: ssid encoding failed"
    if [ -n "$psk" ]; then
      case "$psk" in *[!\ -~]*) fail "password must be printable ASCII" ;; esac
      [ ${#psk} -ge 8 ] && [ ${#psk} -le 63 ] || fail "password must be 8-63 characters"
      psk_hex=$(wpa_passphrase "$ssid" "$psk" 2>/dev/null | sed -n 's/^[[:space:]]*psk=\([0-9a-f]\{64\}\)$/\1/p' | head -1)
      [ -n "$psk_hex" ] || fail "could not derive the key"
      key_line="psk=$psk_hex"
    else
      key_line="key_mgmt=NONE"
    fi
    umask 077
    cat > "$CONF.new" <<WIFIEOF
ctrl_interface=/var/run/wpa_supplicant
network={
    ssid=$ssid_hex
    scan_ssid=1
    $key_line
}
WIFIEOF
    chmod 600 "$CONF.new"
    mv "$CONF.new" "$CONF"
    sync
    # A saved network ends pairing mode: the next boot joins it, not the AP.
    rm -f "$PAIRING_FILE" 2>/dev/null || true
    # OpenIPC's own S40network reads wlandev/wlanssid/wlanpass through
    # fw_printenv, so mirror the saved network into the environment as well as
    # into the file. On this board that environment is /etc/ws03.env, a plain
    # file (see /etc/fw_env.config), never flash. Non-fatal: an image without
    # fw_setenv still joins from /etc/wpa_supplicant.conf.
    if command -v fw_setenv >/dev/null 2>&1; then
      fw_setenv wlanssid "$ssid" 2>/dev/null
      fw_setenv wlanpass "$psk" 2>/dev/null
    fi
    # Reply first, then rejoin in the background (the link drops for a few seconds).
    ( sleep 1; /etc/init.d/S95ws03 wifi-apply ) >/dev/null 2>&1 </dev/null &
    json_hdr
    printf '{"ok":true,"ssid":"%s"}\n' "$(json_esc "$ssid")"
    exit 0
    ;;
  *)
    fail "unknown op: $op"
    ;;
esac
