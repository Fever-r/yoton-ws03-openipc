# Flash guide — Yoton WS03, release v1.0.0

This is the guided route. It takes about an hour the first time, most of it plugging things
in carefully. If you use an AI assistant, give it this file and [`AGENTS.md`](AGENTS.md); it
will walk you through the same steps and check every number you paste back.

> **The short version.** Verify the download, back up the whole flash chip and keep that file
> off the SD card, test-boot the new system in RAM, then flash. Every step before the flash
> writes nothing to the camera's flash.

In v1.0.0 you type the bootloader lines yourself, from [`docs/FLASH_MAP.md`](../docs/FLASH_MAP.md).
`ws03-flasher` checks your files and card before each step. Its own camera phases are a
preview and are not used in this guide.

---

## 0. What you need

| Item | Notes |
|---|---|
| The camera | Yoton WS03, board `GV-AK130-PTZ-MAIN-V2.5` |
| A computer | Windows 10/11, macOS 12+, or a recent Linux |
| A USB-to-serial adapter | **3.3 V logic**; CH340, CP2102, FT232 or PL2303 |
| A microSD card | FAT32, MBR, **dedicated to this job**; it will be erased |
| Something to reach four pads | fine soldering iron and flux, or a 1.27 mm pogo clip |
| A multimeter | optional, recommended for the wiring check |
| The camera's own power supply | never power it from the adapter |

## 1. Risk, step by step

| Step | Risk | What it means |
|---|---|---|
| Download, install, wiring, `check-env` | none | nothing on the camera is written |
| Backup | none | reads the chip; writes one file to the card |
| RAM test boot | low | boots from the card into RAM; a power cycle returns to the old system |
| Flash | **high** | writes the flash chip; a power cut here needs the restore in `docs/FLASH_MAP.md` §5 |
| Setup | none | the camera's own settings |

Nothing in this guide writes the bootloader region (`0x0`–`0x3FFFF`). If that region is ever
damaged, only an external 3.3 V SPI programmer recovers the camera.

## 2. Download and verify the release

From the v1.0.0 GitHub Release, download into one folder: `uImage.ak3918av130`,
`rootfs.squashfs.ak3918av130`, `ov13_oipc.img`, `ov13_oipcrd.gz`, `ov13_ws03.dtb`,
`manifest.json`, `SHA256SUMS.txt`, and the `ws03-flasher` binary for your system. Then:

```bash
sha256sum -c SHA256SUMS.txt                 # Linux; every line must say OK
shasum -a 256 -c SHA256SUMS.txt             # macOS
ws03-flasher --version                      # ws03-flasher 1.0.0
ws03-flasher selftest                       # verdict: PASS
```

On Windows, compare `certutil -hashfile <file> SHA256` with each line of `SHA256SUMS.txt`.

## 3. Connect the serial adapter

| Adapter pin | Camera pad | Why |
|---|---|---|
| GND | GND | common ground |
| TXD | RXD | the adapter talks, the camera listens |
| RXD | TXD | the camera talks, the adapter listens |
| **VCC** | **leave unconnected** | the camera has its own supply |

Set the adapter to **3.3 V**. Open a terminal program at 115200 8N1 (`AGENTS.md` §5 names one
per system), power the camera, and you should see it boot.

## 4. Catch the bootloader prompt

Power-cycle the camera and press `Ctrl-C` repeatedly while it starts. The vendor bootloader
may ask for a password, which this project does not publish. When you see `=>`, you are at the
prompt. Type only the lines this guide gives you.

## 5. Prepare the card for the backup

Format the card FAT32 (`AGENTS.md` §5), leave it empty, and insert it in the camera.

## 6. Back up the camera

Type the §2 lines of `docs/FLASH_MAP.md` one at a time. Both `crc32` results must match. Then
power the camera off, move the card to the computer, copy `ws03_backup_full.bin` to two places
that are not the card, and check it: 8,388,608 bytes, and the CRC32 your computer computes (the
command is in `FLASH_MAP.md` §2) equals the one the bootloader printed.

**Do not continue without this file.** It is the only way back to the original firmware.

## 7. Test-boot the new system in RAM

Once your two backup copies are verified, delete the backup from the card and copy all five
image files from the release onto it (`uImage.ak3918av130`, `rootfs.squashfs.ak3918av130`,
`ov13_oipc.img`, `ov13_oipcrd.gz`, `ov13_ws03.dtb`). On the computer:

```bash
ws03-flasher check-env --manifest <release>/manifest.json --sd-dir <card> --json
```

The RAM-test files must pass (`card.image.ov13_*`). Move the card to the camera, catch the
prompt, and type the §3 lines of `docs/FLASH_MAP.md`. Each `crc32` must match the table.

Expected: the new system boots from RAM and prints `sc4336: chip id 0xdc42` or
`sc3336: chip id 0xcc41`. Any other chip id: stop, this variant is not supported. Power-cycle
afterwards: the camera returns to its old firmware, unchanged.

## 8. Flash

Risk: **high**. You should have, right now:

- [ ] two verified copies of the backup, off the card;
- [ ] a RAM test that showed a supported sensor;
- [ ] `check-env` passing for the card holding `uImage.ak3918av130` and `rootfs.squashfs.ak3918av130`;
- [ ] the camera on its own power supply, and nothing that could be unplugged by accident.

Catch the prompt, then type the §4 lines of `docs/FLASH_MAP.md` **one at a time**, checking
every `crc32` against the table before the next line. The last line is `reset`; the camera
reboots into v1.0.0.

If a read-back CRC32 is wrong, follow `FLASH_MAP.md` §4 exactly: one retry of that region,
then restore (§5). Never continue to the next region after a mismatch.

## 9. Set the camera up

The camera starts **unclaimed**: no root password, so the stream, ONVIF and the panel stay off,
and only the one-time setup page is served. Dropbear runs without `-B`, so SSH is not a way to
claim it (the exact refusal on an unclaimed unit is `[UNTESTED]` on hardware). Finish in one
of three ways:

- **Setup hotspot:** with no saved Wi-Fi the camera raises `WS03-Setup-<last 4 of its MAC>`.
  Join it from a phone; the setup page opens. After you submit, the camera plays a "tap me"
  chime: give its reset button a **short press (under 3 s)** to prove you are holding it. Only
  then is the password set.
- **SD card:** a `ws03wifi.conf` Wi-Fi file in the root of the card is copied into flash on the
  next boot (the file stays on the card).
- **Serial console:** log in on the console and set the root password.

Then open the panel at the camera's address, or point a player at
`rtsp://<camera>:554/` (main) and `rtsp://<camera>:554/sub`, user `root`.

The reset button: a short press (under 3 s) confirms a waiting setup claim; release at
**3–5 s** to reboot and keep everything; release at **5–7 s** for a factory and network reset
(Wi-Fi and credentials wiped, setup mode on the next boot); hold **7 s or more** to cancel.

## 10. If something goes wrong

- **A CRC32 is wrong before any `sf update`:** nothing was written. Re-copy the file and retry.
- **The flash stopped part-way, or the camera does not boot afterwards:** catch the prompt and
  restore with `docs/FLASH_MAP.md` §5 from your backup.
- **The prompt never appears again:** the bootloader region is damaged; only an external 3.3 V
  SPI programmer recovers it. Nothing in this guide writes there.
- **You are tired:** stop and unplug. Every step can be repeated tomorrow; the backup is on your
  computer.

## 11. If you need help

Open an issue with the release version, `ws03-flasher --version`, the output of `check-env
--json`, the sensor line from the boot, and which CRC32 did not match. Do not include the
bootloader password, your Wi-Fi name, network addresses or a full MAC address.
