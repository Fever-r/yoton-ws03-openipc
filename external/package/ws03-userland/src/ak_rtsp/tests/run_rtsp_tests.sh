#!/bin/sh
# Host unit tests for ak_rtsp: build each tests/*.c with the OpenIPC Buildroot
# musl cross compiler and run it under qemu-arm, exactly like the firmware
# build (armv5, soft-float, musl). Nothing here touches the camera or output/.
#
#   tests/run_rtsp_tests.sh [firmware-root]
#
# firmware-root defaults to the tree this script lives in; pass it explicitly
# when the sources are checked out elsewhere. Build artifacts go to $OUT
# (default /tmp/ak_rtsp_tests.$$). Exit status 0 means every test passed.
#
# The two framebuffer/RTSP tests #include ../../rtsp.c directly, so they need
# -Wno-unused-function: every static function of a whole translation unit is
# compiled, and only a few are called. Everything else is -Wall -Wextra -Werror.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
F=${1:-$(cd "$HERE/../../../../../.." && pwd)}

ARM=${ARM:-$F/output/host/bin/arm-openipc-linux-musleabi-gcc}
DL=${DL:-$F/output/build/ws03-userland/dl}
SMOL=$DL/smolrtsp-2d879d3657638bbb55fab3ba6149c86d8a8637da
SRC=$F/general/package/ws03-userland/src/ak_rtsp
OUT=${OUT:-/tmp/ak_rtsp_tests.$$}

for p in "$ARM" "$SMOL/include" "$SRC"; do
    [ -e "$p" ] || { echo "missing: $p (set firmware-root or ARM/DL)" >&2; exit 2; }
done
mkdir -p "$OUT"

CFLAGS="-std=gnu99 -mcpu=arm926ej-s -mfloat-abi=soft -Os -Wall -Wextra -Werror -DSMOLRTSP_WITH_H264"
INC="-I$SRC -I$SMOL/include -I$DL/slice99-0.7.8 -I$DL/datatype99-1.6.5 \
     -I$DL/interface99-1.0.2 -I$DL/metalang99-1.13.5/include"
SMOLSRC="$SMOL/src/*.c $SMOL/src/types/*.c $SMOL/src/writer/*.c \
         $SMOL/src/transport/*.c $SMOL/src/nal/h264.c"

fail=0
run() { # name, extra ldflags
    name=$1; shift
    # shellcheck disable=SC2086  # word splitting of the flag lists is intended
    if ! "$ARM" $CFLAGS -Wno-unused-function $INC "$SRC/tests/$name.c" \
            "$SRC/rtsp_auth.c" "$SRC/nal_split.c" "$SRC/g711.c" $SMOLSRC \
            "$@" -static -pthread -o "$OUT/$name"; then
        echo "BUILD FAILED: $name" >&2
        fail=1
        return
    fi
    if timeout 120 qemu-arm -cpu arm926 "$OUT/$name"; then
        echo "PASS $name"
    else
        echo "FAIL $name" >&2
        fail=1
    fi
}

# Standalone tests do not need the RTSP transport or its warning exemption.
run_standalone() {
    name=$1; shift
    # shellcheck disable=SC2086  # word splitting of CFLAGS is intended
    if ! "$ARM" $CFLAGS -I"$SRC" "$SRC/tests/$name.c" "$@" -static -o "$OUT/$name"; then
        echo "BUILD FAILED: $name" >&2
        fail=1
    elif TMPDIR="$OUT" timeout 120 qemu-arm -cpu arm926 "$OUT/$name"; then
        echo "PASS $name"
    else
        echo "FAIL $name" >&2
        fail=1
    fi
}

run_standalone test_rtsp_auth "$SRC/rtsp_auth.c"
run_standalone test_night_lock_and_mains "$SRC/night_engine.c" "$SRC/ae.c" -pthread
run_standalone test_isp_window
run_standalone test_pump_sched
run_standalone test_pts_reg
run_standalone test_audio_dsp -lm
run test_fanout_idr    -Wl,--wrap=ioctl -Wl,--unresolved-symbols=ignore-all
run test_rtcp_sr_partial -Wl,--wrap=ioctl -Wl,--wrap=write \
                         -Wl,--unresolved-symbols=ignore-all

echo "artifacts: $OUT"
exit $fail
