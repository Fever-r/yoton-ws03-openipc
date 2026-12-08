# ws03-flasher 1.0.0

A deterministic, unit-agnostic, guarded flasher for the Yoton WS03 camera (Anyka AK3918AV130,
8 MiB SPI NOR, vendor U-Boot 2019.10). One Python file, standard library only; `pyserial` is
imported lazily, only when a real serial port is opened. Design: [`docs/FLASHER_SPEC.md`](../../docs/FLASHER_SPEC.md).

MIT licensed. Copyright (c) 2026 Fever-r and the yoton-ws03-openipc contributors.

## Status in 1.0.0 — read this first

| Part | Status |
|---|---|
| `selftest`, the guard, the manifest validator, every refusal path | verified: 29 selftest checks and 132 unit tests pass with no hardware |
| `check-env` against the real v1.0.0 `manifest.json` and images | verified on the host: all checks pass, exit 0 |
| `discover` (read-only identity at an idle U-Boot or Linux prompt) | implemented, mock-verified only, **`UNTESTED` on hardware** |
| `--catch-autoboot` (catch U-Boot after a manual power-on, one password attempt) | implemented, mock-verified only, **`UNTESTED` on hardware** |
| `backup` camera stage, then `backup --verify-file` host stage | implemented, mock-verified only, **`UNTESTED` on hardware** |
| `discover --target` / `--scan` (opt-in LAN probe) | implemented, mock-verified only, **`UNTESTED` on hardware** |
| `ramtest`, `flash`, `verify` on a real camera | **preview, `UNTESTED` on hardware.** Exercised only against the built-in U-Boot simulator |

**Network use.** `discover --target <ip>` or `discover --scan <ipv4 net, /24 or smaller>` is the
only code path in this tool that opens a network connection (an RTSP `DESCRIBE` on port 554,
plus an `ip neigh` lookup on Linux). It runs only when you pass one of those two options.
Every other phase, `selftest` and the whole test suite make no network connection. Network
discovery can name a unit but never grants a camera phase: those need the serial console.

Gaps that earlier previews listed, and what changed. They are **implemented and verified
against the simulator only; none has run on a real camera**:

1. **Identity at an idle prompt.** `discover` now identifies a camera sitting quietly at a
   U-Boot prompt (binding to a CRC32 of the immutable first 0x50000 bytes of flash) or at a
   Linux prompt (board id + wireless MAC), using only a short read-only command allow-list.
2. **Autoboot catch.** `--catch-autoboot` is opt-in. You power the camera on by hand; the tool
   sends Ctrl-C only after it sees the autoboot countdown, answers a bootloader password
   prompt at most once, and only at a prompt reached by that catch. A missed window, a login
   prompt or a rejected password stops the run with no camera command sent.
3. **Backup host copy.** `backup` now stops after the camera writes and re-checks the card
   copy (exactly 8 MiB, CRC32, SHA-256 where U-Boot offers `hash sha256`). Move the card to
   your computer and run `backup --verify-file <the card copy>`, which hashes it twice and
   keeps the host copy. `flash` needs that second stage.

Wording matters: the U-Boot `bdinfo` text, the `Hit any key` banner, `help hash` /
`hash sha256`, and the `Read: OK` / `total 8 MiB` strings are modelled on a simulator, not
captured from a WS03. If a real camera words them differently, the phase refuses; it does not
guess.

**Track 1, the manual U-Boot procedure in [`docs/FLASH_MAP.md`](../../docs/FLASH_MAP.md), is the
documented install route.** Use this tool for `check-env` (card and manifest proof),
`selftest`, and as an optional preview of the camera phases.

## Get it

- **Binaries:** each GitHub Release carries `ws03-flasher-linux-x86_64`,
  `ws03-flasher-macos-arm64` and `ws03-flasher-windows-x86_64.exe`, built by
  `.github/workflows/release-flasher.yml` on the tag, each one self-tested in CI, with
  `SHA256SUMS-flasher.txt`.
- **Source:** `python3 ws03_flasher.py …` (Python 3.9+), or `pipx install ./tools/ws03-flasher`
  for a `ws03-flasher` command. `pip`/`pipx` also installs `pyserial`.
- **Build a binary yourself:** `tools/ws03-flasher/build_binary.sh` (needs `pyinstaller` and
  `pyserial` in your Python environment).

## Command line

The phase is the first argument. `--phase <phase>` is accepted as an alias for scripts.

```bash
ws03-flasher selftest                                    # the whole decision machine, no hardware
ws03-flasher check-env --manifest manifest.json --sd-dir /path/to/card --json
ws03-flasher discover  --port /dev/ttyUSB0 --json      # idle prompt, read-only identity
ws03-flasher discover  --port /dev/ttyUSB0 --catch-autoboot --json   # power the camera on by hand
ws03-flasher discover  --target 192.0.2.10 --json      # opt-in network probe (see Status)
ws03-flasher backup    --manifest manifest.json --sd-dir /path/to/card --port /dev/ttyUSB0 --json
ws03-flasher backup    --manifest manifest.json --backup-dir ./backups \
                       --verify-file /path/to/card/<backup name>.bin --json   # host stage
ws03-flasher ramtest   --manifest manifest.json --sd-dir /path/to/card --port /dev/ttyUSB0 --json
ws03-flasher flash     --manifest manifest.json --sd-dir /path/to/card --port /dev/ttyUSB0 \
                       --accept-manifest <manifest sha256> \
                       --confirm-backup-sha256 <first 16 hex of the backup sha256> --json
ws03-flasher verify    --manifest manifest.json --port /dev/ttyUSB0 --json
ws03-flasher --version
```

From source, replace `ws03-flasher` with `python3 -I ws03_flasher.py`. `-I` isolates the
interpreter: the tool is one file and needs no `PYTHONPATH` or working directory.

| Option | Meaning |
|---|---|
| `--manifest` | the release `manifest.json` |
| `--sd-dir` | the card's directory on this computer (FAT32) |
| `--port` | the serial device: `/dev/ttyUSB0`, `/dev/cu.usbserial-…`, `COM5` |
| `--catch-autoboot` | opt-in: wait up to 60 s for a manual power-on, catch U-Boot, answer one password prompt |
| `--target` / `--scan` | `discover` only, mutually exclusive: probe one IPv4 host, or an IPv4 network of /24 or smaller, over RTSP (port 554). The only option that uses the network |
| `--verify-file` | `backup` host stage: the backup file copied from the camera's card; hashed twice and kept in `--backup-dir` |
| `--backup-dir` | where verified backups are kept (default: next to the state file) |
| `--state-file` | the per-unit state file (default: the OS per-user state directory) |
| `--accept-manifest` | the manifest's full sha256, which `check-env` prints |
| `--confirm-backup-sha256` | the first 16 hex characters of the verified backup's sha256, which `backup` prints |
| `--state-max-age-s` | how old a `ramtest` marker may be (default 86400; 0 disables) |
| `--json` | exactly one JSON object on stdout; progress goes to stderr |
| `--report` | also write the JSON report to this file |

Exit codes: `0` pass, `2` usage, `3` refused (a gate did not pass, nothing was sent), `4`
hardware or hash failure, `5` declined, `6` I/O.

## Phases

| Phase | Touches the camera | What it does |
|---|---|---|
| `check-env` | no | host, serial backend, ports, card, manifest and every image's size and sha256 |
| `discover` | read-only | reads the unit identity at an idle prompt (or, with `--target`/`--scan`, over RTSP) and prints the unit id; sends nothing else |
| `backup` | read-only | camera stage: full 8 MiB read, CRC32 (and SHA-256 if offered), written to the card and read back |
| `backup --verify-file` | no | host stage: the card copy is hashed twice, compared with the camera's proof, and kept |
| `ramtest` | read-only | boots the release in RAM (`bootm <kernel> - <dtb>`), records sensor + camera + manifest |
| `flash` | **writes** | kernel at `0x50000`, rootfs at `0x250000`, overlay erase at `0x750000`, cold boot |
| `verify` | read-only | reads the flashed regions back and compares their CRC32 with the manifest |
| `selftest` | no | every guard and every refusal against fixtures |

There is no `restore` phase and no `--include-bootloader` anywhere: restoring a backup is the
manual procedure in `docs/FLASH_MAP.md`, which never writes below `0x40000`, and the bootloader
region is recoverable only with an external 3.3 V SPI programmer.

## What is not configurable, on purpose

There is no flag that weakens a gate:

- a closed U-Boot grammar; `saveenv`, `setenv`, `sf write`, `mtd`, `gvsdupdate`, `exit`,
  `usb`, `tftp`, `go`, `boot` and vendor updater names are refused in every phase, before
  anything reaches the port;
- `sf update` / `sf erase` exist only in `flash`, only for a region of the accepted manifest,
  and never below `0x50000` (bootloader + factory device tree);
- `flash` refuses without a verified 8 388 608-byte backup of **this** unit, re-hashed from
  disk at flash time, whose `0x0`–`0x40000` region matches the live camera;
- `flash` refuses without a `ramtest` marker for **this** camera, **this** manifest and **this**
  sensor (`0xdc42` SC4336 or `0xcc41` SC3336);
- `flash` refuses without `--confirm-backup-sha256`, which only `backup` can print, and
  without `--accept-manifest` naming the manifest's exact sha256;
- the two 8 MiB RAM buffers are placed from the bottom of DRAM and only after `bdinfo` has
  reported `relocaddr`, `irq_sp` and `sp start`, all inside the DRAM bank; both windows must
  end at least 1 MiB below the lowest of the three, otherwise the phase refuses;
- before a unit is identified only a read-only allow-list (`version`, `bdinfo`, `sf probe`,
  a 0x50000-byte flash read and its `crc32`) can reach the console; the bootloader password
  is never retried and never written to a log;
- a vendor auto-updater file (`akv130L*`) or a restore slice from another unit is refused on
  the card;
- the bootloader password is read interactively, never from argv, and is redacted from every
  log, JSON field and error message.

A bad read-back after `sf update` reloads the payload from the card and re-checksums it before
retrying. Two bad read-backs stop the run with no second region touched.

## Manifest

`ws03-flasher-manifest/1`, attached to every release and covered by its `SHA256SUMS.txt`.
It is the only place a release-specific number lives, and it is rejected as a whole if any
field is inconsistent: sizes and hex lengths, SHA-256, CRC32, the 8 MiB geometry, the sensor
list, region order and overlap, the `0x50000` floor, exactly three RAM-test images. Unknown
keys (`release`, `layout`, `min_flash_size`) are informational.

## Tests

```bash
python3 -I -B ws03_flasher.py selftest
python3 -I -B -m unittest discover -s tests -v
```

The suite drives a stateful U-Boot simulator (RAM, an 8 MiB flash model, real files in a
temporary card directory) and asserts every refusal path, the exact command sequence of every
phase, the retry ordering, buffer placement below U-Boot, password redaction and the JSON
shape. No hardware is needed. The suite and `selftest` open no network connection (the
network probe is replaced by a stub in the tests), and nothing outside temporary directories
is written.
