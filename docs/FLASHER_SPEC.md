# `ws03-flasher` — design specification

**Status:** design specification for `ws03-flasher`, as of release v1.0.0. All five design
questions are closed (§13). What version 1.0.0 implements, and what is still design only,
is in §14; read that before relying on any camera phase.
**Target:** replace the unit-specific flash drivers in the private tree with one
deterministic, unit-agnostic, guarded tool that a non-technical owner can run with an AI
assistant reading the prompts.

---

## 1. Why this exists

The project's earlier flash scripts worked. They were written one release at a time, each
bound to the unit that happened to be on the bench, and every one of them carries that unit's address,
hostname, serial, backup hash and frozen image tuples. On 2026-12-04 a second, fresh unit
was flashed with one of them and produced fourteen distinct points of friction, several of
which are latent data-loss or brick risks rather than inconveniences. A public release
cannot ship a tool shaped like that: it would ask a stranger to edit Python before they can
use it, and it would happily write the wrong image to the wrong camera.

This specification turns those fourteen points into requirements, then into one CLI.

### Defects this design closes

| # | Observed defect | Requirement |
|---|---|---|
| F1 | The console helper refuses every `sf` command by design, with no documented route, so the first flash attempt was refused after the operator had already staged everything | R3, R9 — the flasher **is** the only writer, and it says so in one line of `check-env` |
| F2 | The driver hard-codes one unit's address, hostname and serial; its post-flash LAN check polls that unit, so a different unit gets a false PASS or a five-minute FAIL | R1, R2, R12 |
| F3 | The backup gate checks a *different* unit's backup file hash, never the target's own | R5 |
| F4 | The write retry re-runs `sf update` from a RAM window that the preceding `sf read` has already overwritten, so the retry cannot repair a bad write; a card size mismatch only records FAIL and continues | R8 |
| F5 | The phase-gate marker lives in a session-scoped temporary file, attests the build rather than the unit, and was reused from an earlier run on a different unit | R11 |
| F6 | The first-from-vendor drill script is hard-wired to one release's sizes and CRCs and needs one unit's config slice on the card | R5, R6, R14 |
| F7 | No single verified end-to-end procedure existed; the written draft described a route that did not work | R12, R15 |
| F8 | The SD bundle carried another unit's config slice, and the checksum file listed it | R5, R14 |
| F9 | No sensor pre-check before flashing; a unit with an unsupported sensor was flashed and came up with video stopped | R6 |
| F10 | The recovery procedure's expected CRC is unit-specific, so a correct unit looked wrong | R13 |
| F11 | The only backup was on the SD card; the console password took two attempts; the console printed no address; the address was found by scanning the LAN; the console-reported MAC disagreed with the LAN-observed one | R5, R10, R16 |
| F12 | The SD card carried 135 files of earlier test history | R14 |
| F13 | An in-circuit SPI clip is a dead end on this board (back-power; the programmer tool has no entry for this chip) | R15 |

Naming: requirements are R1–R17 and are referenced from the phase descriptions.

---

## 2. Goals and non-goals

**Goals**

1. One tool, no per-unit editing, no per-release code change.
2. It refuses to write unless it can prove: the right camera, the right sensor, a verified
   full-chip backup that exists on the host, and a passed no-write boot test of the exact
   image it is about to write.
3. Every phase produces machine-readable JSON so an AI agent can drive it and a human can
   read the summary.
4. Every failure leaves the camera recoverable, and the tool says how.

**Non-goals**

- Support for any board other than the WS03 (`GV-AK130-PTZ-MAIN-V2.5`). The tool must
  *refuse* other boards, not try to support them.
- Flashing U-Boot. The tool never writes the bootloader region. Restoring it needs an
  external programmer, and the tool says so instead of pretending.
- Vendor firmware updates. The vendor's signed-update filenames are treated as hazards.
- Being a general SPI tool. It speaks one U-Boot dialect on one chip family.

---

## 3. Invariants

These are asserted in code and in `selftest`, not just documented.

| ID | Invariant |
|---|---|
| R1 | No compiled-in address, hostname, serial, MAC, credential or backup hash. The unit is discovered; the release is a manifest. |
| R2 | Unit identity is derived at runtime and is stable across runs: a hash of the wireless interface MAC, else the SoC serial, else the flash chip UID — in that order, and the source is recorded. |
| R3 | Exactly one process may write flash. The tool refuses to start a second instance for the same unit (`flock` on a per-unit lock file). |
| R4 | Before any write: a full 8 MiB (`0x0`–`0x800000`) read, hashed twice. |
| R5 | `flash` refuses unless a backup record exists whose file is present on the host, is exactly 8 388 608 bytes, and matches the recorded SHA-256 **and** CRC32 at flash time. |
| R6 | `flash` refuses unless the sensor fingerprint gate passed: chip id `0xdc42` (SC4336) or `0xcc41` (SC3336). Anything else, including `0x9c41`, stops with a named reason. |
| R7 | `flash` refuses unless the exact manifest is accepted by hash, and every file on the card matches the manifest's size. |
| R8 | Every write attempt reloads its payload from the card and re-verifies it immediately before the write. Read-back verification uses a RAM buffer that is never the payload buffer. |
| R9 | The U-Boot whitelist is a closed grammar. No `saveenv`, `setenv`, `sf write`, `env save`, `mw`, `cp`, `erase` (except the one overlay erase), `gvsdupdate`, or any command at all outside the list. Any hex operand below `0x50000` in a write or erase is refused, whatever the manifest says. |
| R10 | Secrets never appear in argv, logs, JSON, or the serial stream. The bootloader password is typed once, echoed-off where the console supports it, and redacted from every capture. |
| R11 | Phase gating lives in a per-unit state file, not in a temporary marker. A record from another unit, another manifest, or an earlier session without a matching backup hash does not satisfy a gate. |
| R12 | Every phase is idempotent and re-entrant: re-running `check-env` or `verify` is free; re-running `backup` makes a new backup; re-running `flash` after a success requires `--force` and says why that is a bad idea. |
| R13 | No unit-specific expected value is ever compared. The tool compares a unit against itself (backup vs. read-back, image vs. manifest). |
| R14 | The tool owns the SD card's content: it lists what is on the card, requires a dedicated card (or an empty directory), refuses to stage beside unknown files, and never stages a config slice from another unit. |
| R15 | Recovery is a first-class phase, documented and tested, and never requires a clip-on programmer. |
| R16 | Discovery never assumes an address. It uses the serial console first, then an explicit `--target`, then a bounded scan of the local subnet that the operator names. |
| R17 | The tool never claims a device is verifiably ours unless a signed or hashed identity check says so: the MAC it reports is read from the device, and if two sources disagree it reports the disagreement instead of picking one. |

---

## 4. Shape

```
ws03-flasher <phase> [options] [--json]          (--phase <phase> is an alias)
  check-env     host readiness, serial port, card, image set, permissions   (no device)
  discover      find the unit and fingerprint it                            (read-only)
  backup        full 8 MiB read, two hashes, host copy required             (no write)
  ramtest       boot our kernel in RAM, prove it, power-cycle back          (no write)
  flash         write kernel + rootfs, erase the overlay area               (WRITES)
  verify        confirm the flashed boot and the running system             (read-only)
  restore       write a verified backup back, region by region              (WRITES)
  status        print the state file and the next allowed phase             (no device)
  selftest      run the whole decision machine against fixtures             (no device)
```

`check-env` is also the discovery entry point in practice: it reports which serial ports
exist, which one looks like the camera's adapter, whether the card is FAT32, and whether the
release manifest is internally consistent. `discover` exists separately because it is the
only phase that opens the console, and an agent may want to run `check-env` before plugging
anything in.

Exit codes are part of the contract:

| Code | Meaning |
|---|---|
| 0 | phase completed, all checks passed |
| 2 | usage error (bad flags, unknown phase) |
| 3 | precondition refused (a gate did not pass; nothing was sent) |
| 4 | hardware or gate failure (wrong sensor, wrong chip, bad hash, console lost) |
| 5 | operator declined at a confirmation prompt |
| 6 | I/O error (serial, card, file) |

`--json` writes exactly one JSON object to stdout and nothing else; human-readable progress
goes to stderr. Without `--json`, the human summary goes to stdout and is still accompanied
by a `--report <path>` file if asked. This split is what lets an agent parse reliably while
a person watches.

---

## 5. Output contract

One object per phase, stable field names, no prose in the values.

```json
{
  "schema": "ws03-flasher/1",
  "phase": "backup",
  "started_at": "2026-01-01T00:00:00Z",
  "finished_at": "2026-01-01T00:02:41Z",
  "ok": true,
  "unit": {
    "id": "<unit-id>",
    "id_source": "wlan0-mac",
    "board": "GV-AK130-PTZ-MAIN-V2.5",
    "soc": "AK3918AV130",
    "sensor": {"name": "sc4336", "chip_id": "0xdc42", "source": "driver-log", "supported": true},
    "flash": {"chip": "ZB25VQ64", "size": 8388608, "erase": 4096},
    "firmware": {"kind": "vendor", "version": "<string>"}
  },
  "checks": [
    {"id": "uboot.prompt", "ok": true, "detail": "reached in 4.2 s"},
    {"id": "flash.size", "ok": true, "detail": "8388608"},
    {"id": "backup.length", "ok": true, "detail": "8388608"}
  ],
  "artifacts": [
    {"kind": "backup", "name": "full8m.bin", "path": "<path>", "size": 8388608,
     "sha256": "<hex>", "crc32": "<hex>", "where": "card+host"}
  ],
  "next": {"phase": "ramtest", "command": "ws03-flasher ramtest --manifest ..."},
  "errors": []
}
```

Rules:

- `next` is `null` when the phase is terminal or a gate failed; on failure it carries the
  corrective action instead (`{"fix": "..."}`).
- `checks[]` is complete enough to explain a refusal without reading a log.
- No field ever contains a credential, a bootloader password, a full MAC, or a private path
  outside the operator's own data directory.

---

## 6. State, and why it is per unit

```
<data-dir>/ws03-flasher/
  state/<unit-id>.json
  backups/<unit-id>/<timestamp>_full8m.bin
  logs/<unit-id>/<timestamp>_<phase>.log
  manifests/<sha256>.json
```

`<data-dir>` comes from the platform's per-user data directory, is printed by `check-env`,
and is never a temporary directory or a fixed path in the source tree.

The state file is a small JSON document:

```json
{
  "schema": "ws03-flasher-state/1",
  "unit": {"id": "<unit-id>", "first_seen": "...", "firmware": "vendor"},
  "fingerprint": {"sensor": "sc4336", "chip_id": "0xdc42", "at": "..."},
  "backup": {"path": "...", "size": 8388608, "sha256": "<hex>", "crc32": "<hex>",
             "verified_host": true, "at": "..."},
  "ramtest": {"ok": true, "manifest": "<sha256>", "at": "..."},
  "flash": {"ok": true, "manifest": "<sha256>", "at": "...", "regions": ["kernel", "rootfs", "overlay"]},
  "verify": {"ok": true, "at": "..."}
}
```

Gates read this file and nothing else. R11 means: a `ramtest` record only satisfies `flash`
if its `manifest` equals the manifest being flashed **and** its unit id equals the discovered
unit id. That single rule kills F5 (reused session marker) and F2 (another unit's result).

---

## 7. Discovery (F2, F11, R1, R2, R16, R17)

Order, first success wins, every attempt recorded:

1. **Serial console.** Enumerate ports; prefer adapters whose USB IDs are common 3.3 V TTL
   bridges; open at 115200 8N1; send a newline; look for a prompt (`=>`, `#`, `$`, or a
   login banner). If the unit is at the bootloader prompt, ask it `bdinfo` and `sf probe 0`
   (read-only) to learn the DRAM layout and the chip. If it is booted, run the identity
   commands below over the console.
2. **Explicit target.** `--target <address>` (the operator's own), probed over HTTP for the
   claim endpoint's info document and/or over SSH if credentials are present.
3. **Bounded scan.** Only with `--scan <cidr>` naming the operator's own subnet. The tool
   looks for the claim endpoint's info document, which returns a short unit tag, the
   hostname and whether the device is claimed. It does not sweep aggressively, it does not
   use a fixed address, and it stops at the first match.

Identity is then established from, in order: the wireless interface MAC (read from the
device), the SoC serial, the flash chip unique ID. `unit.id` is a truncated hash of that
value, and `id_source` says which. `check-env` and `verify` report every source they could
read, and if two disagree — as happened on 2026-12-04, where the console-reported MAC and
the LAN-observed MAC were different interfaces — the phase **fails with a disagreement
report** rather than choosing one (R17). The report names both sources so the operator can
say which interface is which.

Nothing in this design needs to know a firmware version, a release name, or an address in
advance.

---

## 8. Phases in detail

### 8.1 `check-env`

No device access. Checks and reports:

- Python version, platform, whether the serial backend is importable;
- serial ports present, with the adapter's USB ID, and whether the current user can open
  them (the tool prints the exact group-add command, it does not run `sudo`);
- the card: mount point, filesystem (must be FAT32), free space, existing top-level entries,
  and whether it looks dedicated (R14);
- the release manifest: schema, hashes of every image, size limits, offset sanity, sensor
  list, chip list;
- the state directory, and the next permitted phase for each known unit;
- a one-line, plain-language `next` instruction.

`ok` is false if any hard prerequisite fails. This is the phase an agent runs first, and its
JSON is the thing to paste into an issue.

### 8.2 `backup` (F3, F11, R4, R5)

Two-stage, and the second stage is mandatory before `flash`.

1. Power-cycle into the bootloader (the tool drives the console; the operator is told when
   to press the key).
2. `bdinfo`; choose the payload buffer and the read-back buffer from the reported DRAM
   window, with an explicit margin, and refuse if the two buffers would overlap or exceed
   the top of DRAM.
3. `sf probe 0`; assert chip, 8 MiB total, 4 KiB erase. Refuse otherwise.
4. `sf read <buf> 0x0 0x800000`; `crc32 <buf> 0x800000`; record.
5. `fatwrite mmc 0:1 <buf> <name> 0x800000`; then `fatload` the file back, `crc32` it again,
   and require the same value. This is the *card* proof.
6. Stage 2 (host): the operator copies the file off the card and runs
   `backup --verify-file <path>`. The tool computes size, SHA-256 and CRC32 and
   requires the CRC32 to equal the value recorded in step 4. Only then does it write
   `backup.verified_host = true`.

`flash` re-runs the stage-2 verification itself at flash time (R5), so a backup deleted or
edited later cannot be used.

The backup file is named after the unit id and the timestamp; it is never given a vendor
update filename, and a file that matches one of the vendor signed-update names anywhere on
the card is a hard stop (R14).

### 8.3 `ramtest` (F9, R6, R13)

Boots the release **without writing flash**:

1. Stage the three RAM-test files (kernel image, initrd, device tree) on the card; the
   manifest gives size, CRC32 and load address for each.
2. `fatload` each; `crc32` each; assert against the manifest.
3. `bootm <kernel> - <dtb>` with the initrd at its address.
4. Wait for the release's own boot marker, then over the network (the RAM boot gets an
   address by DHCP — the tool reads it from the console, it does not assume one):
   assert the sensor module that loaded matches the fingerprint gate, the chip id log line
   matches, the flash is mapped read-only (`mtd` flags `0x0`), and a short stream starts.
5. Power-cycle back to a normal boot. Record `ramtest.ok` with the manifest hash.

The sensor gate (R6) is satisfied here, from the driver's own chip-id line, not from a
name table. If the unit's sensor is unknown, this phase fails before anything is written and
the message says exactly which chip ids are supported.

### 8.4 `flash` (F4, R5–R9)

Preconditions, all re-checked at entry, each with its own error:

1. unit discovered and fingerprint gate passed for this unit id;
2. backup record present, file present, size/SHA-256/CRC32 re-verified now;
3. `ramtest` passed for this unit and **this** manifest;
4. manifest accepted by hash (`--accept-manifest`), every image on the card matches its
   manifest size;
5. bootloader at the prompt, chip identity re-asserted;
6. operator typed the confirmation token printed by `backup` (the first 16 hex characters of the
   backup SHA-256), or the agent passed `--confirm-backup-sha256 <16 hex>` on the human's behalf
   after showing it to them.

Write order, one region at a time, each with its own check and its own retry:

```
for region in (kernel at 0x50000, rootfs at 0x250000):
    attempt 1..2:
        fatload <payload_buf> <file>        # from the card, every attempt  (R8)
        crc32   <payload_buf> <len>         # must equal the manifest
        sf update <payload_buf> <offset> <len>
        sf read   <readback_buf> <offset> <len>   # different buffer  (R8)
        crc32   <readback_buf> <len>        # must equal the manifest
        if ok: break
    if not ok after 2: STOP, do not continue to the next region
sf erase 0x750000 0xb0000                  # overlay only
reset
```

Notes that matter:

- `sf update` (not `sf write`) is the only write primitive: it skips identical sectors and
  is what the working runs used.
- The payload buffer is re-filled from the card on **every** attempt. The earlier driver
  reused a buffer that the read-back had overwritten, so its retry was writing garbage
  (F4). The read-back buffer is a separate, higher address.
- A size mismatch on the card is fatal, not a recorded failure (F4).
- After `reset`, the tool waits for the release's boot marker and for the device to appear
  unclaimed. It does **not** poll a fixed address (F2): it waits for the newly discovered
  unit, identified by the same unit id, to answer.
- Any error after the first write leaves the camera in a state the `restore` phase can fix,
  and the tool prints that exact command.

### 8.5 `verify`

Read-only. Re-discovers the unit (it may have a new address), then asserts: the partition
table matches the manifest's layout, the root filesystem is the flashed one, the overlay is
mounted and freshly initialised, the sensor module matches, the streams start at the
documented rates, ONVIF answers, and the panel requires the credential. Emits the same JSON
shape plus a `results` object with the measurements.

### 8.6 `restore` (F13, R15)

Writes a verified backup back, **excluding the bootloader region**:

- always `0x40000`–`0x7FFFFF` (device tree, kernel, rootfs, overlay area) in one
  `sf update`, after the same double-hash gate. There is no option to include the
  bootloader region (§13 Q3): `0x00000`–`0x3FFFF` is never written by this tool, and its
  recovery is documented as an external 3.3 V SPI programmer only — an in-circuit clip is
  not a supported route on this board (F13);
- The tool never uses one unit's backup for another: the unit id must match, or the operator
  must pass `--i-understand-this-is-a-different-unit` **and** the backup must not contain a
  config region from the running unit. In practice this flag should never be used; it exists
  so the refusal is explicit rather than accidental.

### 8.7 `selftest`

Runs the entire decision machine with no hardware: a scripted console that speaks the
U-Boot dialect, fixture manifests, fake card directories, and injected faults (short read,
crc mismatch, size mismatch, sensor `0x9c41`, backup deleted between `backup` and `flash`,
interrupted write, wrong chip). Every refusal path must be exercised, and the test asserts
the exact refusal reason. This is what makes the guarantees believable.

---

## 9. The bootloader whitelist (R9)

The console layer accepts only lines matching these shapes; everything else is refused
before it reaches the port.

```
^mmc rescan$
^fatls mmc 0:1$
^fatload mmc 0:1 0x[0-9A-Fa-f]+ [A-Za-z0-9_.-]+$
^fatwrite mmc 0:1 0x[0-9A-Fa-f]+ [A-Za-z0-9_.-]+ 0x[0-9A-Fa-f]+$
^crc32 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$
^bdinfo$
^sf probe 0$
^sf read 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$
^sf update 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$
^sf erase 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$
^bootm 0x[0-9A-Fa-f]+ - 0x[0-9A-Fa-f]+$
^reset$
```

Plus semantic checks that a regex cannot express:

- `sf update` and `sf erase` are accepted **only** in the `flash` and `restore` phases;
- every hex operand that denotes an address range is parsed; a write whose start is below
  `0x50000`, or whose end exceeds `0x800000`, is refused;
- the offset and length of every write must equal a region in the accepted manifest — a
  valid-looking line with the wrong length is refused;
- `sf erase` is accepted only for the overlay region in `flash`, and for manifest regions in
  `restore`;
- the following are refused by name, in every phase, with a message that says why:
  `saveenv`, `env save`, `setenv`, `sf write`, `mw`, `cp`, `nand`, `mtd`, `gvsdupdate`,
  `boot`, `go`, `exit`, `poweroff`, `usb`, `tftp`, `dhcp`, and any vendor update filename.

The whitelist is data, not control flow: adding a command is a reviewable one-line diff.

---

## 10. Secrets (R10)

- The bootloader password is read interactively, never from argv, never from an environment
  variable that could be dumped, and never written to a file by the tool.
- If the console supports echo-off, the tool turns it off before typing; otherwise it types
  the value and redacts it from the captured transcript immediately.
- Redaction is applied to every log, JSON field and error message: the password, any
  password-like `key=value`, SHA-512 crypt strings, and full MAC addresses. The redactor is
  the same class used for the release scrub gate, and `selftest` asserts it.
- The tool never asks for, stores or uses a device root password. It does not need one:
  every privileged operation goes through the console or through an SSH key the operator
  already has.

---

## 11. Failure handling

| Situation | Behaviour |
|---|---|
| console not answering | 3 attempts with escalating prompts, then exit 4, with the four common causes printed (wrong port, wrong baud, TX/RX swapped, no common ground) |
| chip is not the expected family or size | refuse before any read; name the chip |
| backup read length wrong | refuse; retry the read once from scratch |
| card write failed / file short | refuse; the phase is failed, nothing else is staged |
| host copy hash mismatch | refuse to set `verified_host`; the old record is not reused |
| ramtest boot marker missing | dump the console tail into the report, exit 4, nothing written |
| write read-back mismatch twice | stop; do not proceed to the next region; print the restore command |
| power loss mid-write | on restart, `status` reports the interrupted phase and offers `restore` first, `flash` second |
| unit id changed between phases | refuse; a unit that changes identity is either a different camera or a hardware problem |
| second instance | refuse (R3) |
| manifest not accepted | refuse, print its hash and the exact command that accepts it |

---

## 12. Testing and acceptance

Definition of done:

1. `selftest` covers every requirement above and every fault in §11; it runs in CI with no
   hardware and no network.
2. A full dry run against a recorded console transcript reproduces byte-identical command
   sequences for `backup`, `ramtest` and `flash`.
3. One end-to-end run on each sensor variant, from a factory-fresh unit, produces: backup on
   the host with matching hashes, `ramtest` PASS, `flash` PASS, `verify` PASS.
4. A deliberately corrupted payload is caught before the write; a deliberately corrupted
   read-back causes a retry and then a clean stop with no partial second region.
5. `restore` from the backup returns the unit to its pre-flash behaviour.
6. The JSON of every phase validates against the published schema.
7. An agent following only `agent-kit/AGENTS.md` can complete the flow without being told
   anything that is not in the kit.

---

## 13. Decisions (closed 2026-12-06)

| # | Question | Decision |
|---|---|---|
| 1 | Python single-file + one serial dependency, or a compiled single binary per OS? | **Both.** Each release ships PyInstaller single-file binaries for Linux, macOS and Windows, built and self-tested by `.github/workflows/release-flasher.yml` on the tag, **and** the Python source `tools/ws03-flasher/ws03_flasher.py` |
| 2 | Does `bootm` need the initrd address form, or does `bootm <k> - <dtb>` suffice? | **Keep `bootm <kernel_addr> - <dtb_addr>`.** The initrd location is carried by the device tree; this form booted the RAM test on the stock U-Boot 2019.10 of both sensor variants |
| 3 | Should `restore --include-bootloader` ship at all? | **No.** `restore` writes `0x40000`–`0x7FFFFF` only; `0x00000`–`0x3FFFF` is never written by the tool, and bootloader recovery is documented as an external 3.3 V SPI programmer only |
| 4 | Bounded subnet scan, or serial-only plus `--target`? | **Allowed, opt-in.** Discovery is serial first, then `--target <address>`, then `--scan <cidr>` only when the operator names their own subnet (§7) |
| 5 | Where does the release manifest's trust anchor live? | **The GitHub Release's `SHA256SUMS.txt`**, which covers the images and `manifest.json`. `flash` additionally requires `--accept-manifest <sha256>` naming that exact manifest. No signing keys are added |

Also decided: the tool keeps its self-contained mechanical guards (closed U-Boot grammar,
`0x50000` write floor, verified 8 MiB backup gate, sensor chip-id gate `0xdc42`/`0xcc41`,
separate read-back buffer, card hygiene, interactive confirmation). No manifest signing
scheme, network gateway or agent-harness hook is part of the design.

## 14. What version 1.0.0 implements

| Item | 1.0.0 |
|---|---|
| Phases `check-env`, `discover`, `backup`, `ramtest`, `flash`, `verify`, `selftest` | implemented; every camera phase is mock-verified only, `UNTESTED` on hardware |
| Phases `restore`, `status` | **not implemented** — design only. Restore is the manual procedure in `docs/FLASH_MAP.md` §5 |
| `backup --verify-file` (§8.2 step 6, two-stage host copy) | implemented: the camera stage writes the backup to the card and hashes it with U-Boot `hash sha256`; the host stage `backup --verify-file <path>` checks the copy on the computer. Mock-verified only, `UNTESTED` on hardware |
| Discovery: serial console | implemented with a read-only identity allowlist: at an idle U-Boot prompt `version`, `bdinfo`, `sf probe 0`, a read of `0x0`–`0x4FFFF` into RAM and its `crc32` bind the unit (`nor-prefix:<crc32>`); at a Linux prompt `/etc/os-release` and the `wlan0` address. Mock-verified only, `UNTESTED` on hardware |
| Discovery: `--target`, `--scan <cidr>` | implemented, opt-in (Q4): an RTSP `DESCRIBE` on port 554 plus the host's `ip neigh`, IPv4 networks of /24 or smaller. The only code path that opens a network connection. Mock-verified only, `UNTESTED` on hardware |
| Autoboot interrupt and bootloader-password entry | implemented, opt-in (`--catch-autoboot`): Ctrl-C is sent only after the autoboot banner, and a password is typed only at a prompt that this catch reached, one attempt. Mock-verified only, `UNTESTED` on hardware |
| Closed U-Boot grammar, `0x50000` floor, manifest regions only, overlay-only erase | implemented and covered by `selftest` |
| Backup gate (size, SHA-256, CRC32, boot-region CRC32 re-verified at flash time) | implemented |
| Sensor gate from the driver's chip-id line | implemented |
| Separate read-back buffer, payload reloaded from the card on every attempt, stop after two | implemented |
| RAM buffers placed from the bottom of DRAM, ending at least 1 MiB below the lowest of `relocaddr`, `irq_sp` and `sp start` that `bdinfo` reports; refuse if any of the three is absent or outside the bank | implemented; the WS03's own `bdinfo` text has not been captured, so the parser follows the mainline U-Boot 2019.10 ARM layout `[UNVERIFIED on hardware]` |
| Per-unit state file, one-writer lock, manifest acceptance by sha256, 16-hex backup confirmation token | implemented (`--accept-manifest`, `--confirm-backup-sha256`) |
| Password redaction from every output | implemented |
| PyInstaller binaries per OS | workflow in place; built on the release tag |

Status: `selftest` (29 checks) and the unit tests (132) pass with no hardware, and
`check-env` accepts the real v1.0.0 manifest and images. **No camera phase has run on a
camera.** The earlier identity, autoboot and backup gaps are implemented against the
built-in simulator only; the design refuses or fails before any write when a real console
does not match, which is also untested on a camera. Until the camera phases have
run on a camera and §12 items 3–5 are met on both sensor variants, flash with the manual procedure
in `docs/FLASH_MAP.md`.
