#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# build_binary.sh -- build a single-file ws03-flasher binary for the current OS with PyInstaller.
# Usage: tools/ws03-flasher/build_binary.sh [output-name]
# Needs: python3 >= 3.9, pip packages pyinstaller and pyserial (CI installs them; locally use a
# virtual environment). Runs the selftest on the source first and on the binary afterwards, so
# a binary that does not pass its own decision-machine test is never produced silently.
set -euo pipefail
cd "$(dirname "$0")"
PY=${PYTHON:-python3}
NAME=${1:-ws03-flasher}

"$PY" -I -B ws03_flasher.py selftest >/dev/null
"$PY" -m PyInstaller --onefile --clean --noconfirm --name "$NAME" \
	--hidden-import serial --hidden-import serial.tools.list_ports \
	--distpath dist --workpath build ws03_flasher.py
BIN=dist/$NAME
[ -x "$BIN" ] || BIN=dist/$NAME.exe
"$BIN" --version
"$BIN" selftest >/dev/null
echo "built and self-tested: $BIN"
