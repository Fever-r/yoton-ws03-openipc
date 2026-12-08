#!/bin/sh
# Stamp WS03 identity onto os-release. SOC_MODEL stays ak3918av130 so
# sysupgrade's SoC check (hostname field 2 vs $model) still matches.
# Runs from late-post-build-hooks.list, after rootfs_script.sh wrote the file.
set -eu
TARGET_DIR="${1:?target dir required}"
FILE="${TARGET_DIR}/usr/lib/os-release"
chmod 0600 "${TARGET_DIR}/etc/onvif.conf"
if [ ! -f "${FILE}" ]; then
	echo "ws03-userland: ${FILE} missing" >&2
	exit 1
fi
grep -q '^BOARD_ID=' "${FILE}" || printf '%s\n' \
	'BOARD_ID=ws03' \
	'BOARD_NAME="Yoton WS03"' \
	'BOARD_SOC=ak3918av130' >> "${FILE}"

# OpenIPC's scripts read wlandev, sensor, and the like with fw_printenv. The
# WS03 has no U-Boot environment to read (see overlay/etc/fw_env.config), so
# the starting value lives in a 4 KiB environment image next to it. wlandev
# is the name /etc/wireless/usb knows for this board's ATBM606x radio, the
# same value OpenIPC/builder's ak3918av130_lite_yoton-ws03 profile sets.
ENVTXT="$(mktemp)"
printf 'wlandev=atbm606x-generic-usb\n' > "${ENVTXT}"
MKENV="${HOST_DIR:-/nonexistent}/bin/mkenvimage"
[ -x "${MKENV}" ] || MKENV="$(command -v mkenvimage)"
"${MKENV}" -s 4096 -o "${TARGET_DIR}/etc/ws03.env" "${ENVTXT}"
rm -f "${ENVTXT}"
chmod 0644 "${TARGET_DIR}/etc/ws03.env"
