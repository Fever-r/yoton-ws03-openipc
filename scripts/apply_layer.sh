#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# apply_layer.sh -- put this repository's WS03 layer onto a pinned OpenIPC/firmware checkout.
#
# Usage: scripts/apply_layer.sh <path-to-OpenIPC-firmware-checkout>
#
# The checkout must be a git clone of https://github.com/OpenIPC/firmware with HEAD at the
# pin in upstream.lock and no local changes. The script:
#   1. applies the upstream commit merged as OpenIPC/firmware#3000 (load mmc_block after
#      ak_mci), which landed after the pin; it is taken from the clone's own history, not
#      copied into this repository;
#   2. applies patches/firmware/*.patch in order (git apply, no commits are made);
#   3. copies external/ into the tree: the ws03-userland and onvif-simple-server packages,
#      the board configuration files, the kernel DTS patch directory and the defconfig.
# Afterwards: make BOARD=ak3918av130_ws03_lite   (in the checkout).
set -euo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=/dev/null
. "$HERE/upstream.lock"

die() { echo "apply_layer: $*" >&2; exit 1; }
[ $# -eq 1 ] || die "usage: $0 <OpenIPC-firmware-checkout>"
FW="$(cd "$1" && pwd)"
git -C "$FW" rev-parse --git-dir >/dev/null 2>&1 || die "$FW is not a git checkout"

head="$(git -C "$FW" rev-parse HEAD)"
[ "$head" = "$FIRMWARE_PIN" ] || die "HEAD is $head, expected the pin $FIRMWARE_PIN (git -C $FW checkout $FIRMWARE_PIN)"
[ -z "$(git -C "$FW" status --porcelain)" ] || die "the checkout has local changes; start from a clean checkout of the pin"
[ ! -e "$FW/general/package/ws03-userland" ] || die "the layer is already applied"

for c in $FIRMWARE_BACKPORTS; do
	if ! git -C "$FW" cat-file -e "$c^{commit}" 2>/dev/null; then
		git -C "$FW" fetch --quiet origin "$c" || die "cannot fetch upstream commit $c"
	fi
	git -C "$FW" diff --binary "$c^" "$c" | git -C "$FW" apply --whitespace=nowarn \
		|| die "upstream commit $c does not apply"
	echo "applied upstream $c"
done

for p in "$HERE"/patches/firmware/*.patch; do
	git -C "$FW" apply --whitespace=nowarn "$p" || die "$(basename "$p") does not apply"
	echo "applied $(basename "$p")"
done

rm -rf "$FW/general/package/onvif-simple-server"
cp -a "$HERE/external/package/ws03-userland" "$HERE/external/package/onvif-simple-server" \
	"$FW/general/package/"
cp -a "$HERE/external/board/ak3918ev300/." "$FW/br-ext-chip-anyka/board/ak3918ev300/"
cp -a "$HERE/external/board/configs/." "$FW/br-ext-chip-anyka/configs/"
echo "copied external/ (packages, board files, defconfig)"
echo "next: make -C $FW BOARD=$DEFCONFIG"
