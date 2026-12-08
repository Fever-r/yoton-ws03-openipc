#!/bin/sh
# Host tests for ws03_wdog.c. Never opens a real watchdog: the test build
# replaces the device and the clock. Exit 0 only if everything passes.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../ws03_wdog.c"
fw=$(cd "$here/../../../../../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
rc=0

echo "== host build (logic test, -Wall -Wextra -Werror)"
cc -std=gnu99 -Wall -Wextra -Werror -o "$out/test_wdog" "$here/test_wdog.c" || exit 1
"$out/test_wdog" || rc=1

echo "== source never write()s the device"
if grep -nE '(^|[^a-z_])write[[:space:]]*\(' "$src" | grep -v '^[0-9]*:[[:space:]]*\*' | grep -v '/\*'; then
    echo "FAIL: write() call found"; rc=1
else
    echo "ok   no write() call in ws03_wdog.c"
fi

echo "== host build of the shipped program"
cc -std=gnu99 -Wall -Wextra -Werror -o "$out/wdog_host" "$src" || rc=1

cross="$fw/output/host/bin/arm-openipc-linux-musleabi-gcc"
if [ -x "$cross" ]; then
    echo "== cross build (exact .mk flags)"
    "$cross" -mcpu=arm926ej-s -Os -Wall -Wextra -Werror -ffile-prefix-map=.=. \
        -o "$out/ws03-wdog" "$src" || rc=1
    file "$out/ws03-wdog"; ls -l "$out/ws03-wdog" | sed 's/ [^ ]*$//'
    echo "== cross build of the test (ARM static, run under qemu-arm binfmt)"
    "$cross" -std=gnu99 -mcpu=arm926ej-s -Os -Wall -Wextra -Werror -static \
        -o "$out/test_wdog_arm" "$here/test_wdog.c" || rc=1
    if "$out/test_wdog_arm" >"$out/arm.log" 2>&1; then
        tail -1 "$out/arm.log"
    else
        cat "$out/arm.log"; echo "FAIL: ARM test run"; rc=1
    fi
else
    echo "SKIP cross build: $cross not found"
fi

echo "== shipped binary: bad args exit 2, missing device exit 1"
"$out/wdog_host" -T 5 -d /nonexistent/fake 2>/dev/null; [ $? -eq 2 ] && echo "ok   exit 2" || { echo "FAIL"; rc=1; }
"$out/wdog_host" -d /nonexistent/fake 2>/dev/null; [ $? -eq 1 ] && echo "ok   missing device -> exit 1" || { echo "FAIL"; rc=1; }

[ $rc -eq 0 ] && echo "ALL PASS" || echo "FAILURES"
exit $rc
