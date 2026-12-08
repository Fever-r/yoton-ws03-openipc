# yoton-ws03-openipc

Open firmware for the **Yoton WS03** pan/tilt camera (Anyka **AK3918AV130**, board
`GV-AK130-PTZ-MAIN-V2.5`), built on [OpenIPC](https://openipc.org).

This repository is a thin layer on a pinned upstream OpenIPC build (**Path A**): the WS03 board
profile, a streaming userland, a web panel, two GPL-2.0 sensor drivers, a small patch series,
and a guarded flasher. It is not a fork. The OpenIPC kernel and Buildroot trees do the work,
and the Anyka driver package is **pulled from [OpenIPC/firmware](https://github.com/OpenIPC/firmware),
not stored here**. This repository's history contains no vendor binary. Ready-to-flash images
are published as GitHub Release assets, each with its source and legal bundle.

**Current release: v1.0.0.** The camera reports it as `VERSION=-gb179ce829` in `/etc/os-release`.

---

## Supported hardware

| | |
|---|---|
| Camera | Yoton WS03, board `GV-AK130-PTZ-MAIN-V2.5` |
| SoC | Anyka AK3918AV130 (ARM926EJ-S) |
| RAM | 64 MB, of which 31 MB is reserved for ISP/VI/VENC |
| Flash | 8 MB SPI NOR (ZB25VQ64 class), 4 KiB erase |
| Sensor | SmartSens **SC4336** (chip id `0xdc42`) or **SC3336** (chip id `0xcc41`), MIPI 2-lane, I²C `0x30` |
| Wi-Fi | AltoBeam ATBM6132, USB `007a:6162` |
| Console | 3.3 V TTL UART, 115200 8N1, four 1.27 mm pads (VCC / TXD / RXD / GND) |
| Also | IR-cut filter, IR LEDs, pan/tilt steppers, reset button, status LEDs, microphone, speaker |

**One image runs on both sensors.** At boot the board hook asks which sensor is fitted and
loads exactly one GPL-2.0 sensor module, which re-checks the chip id. The streamer then loads
that sensor's own ISP profile.

Not supported: other Anyka boards, 4 MB-flash variants, and any sensor other than the two
above. ONVIF reports pan/tilt only: the WS03 has no optical zoom, focus or WDR.

---

## Features in v1.0.0

- **Live streaming (RTSP).** `rtsp://<camera>:554/` is 2304×1296 H.264; `rtsp://<camera>:554/sub`
  is the 640×360 sub-stream. Audio is G.711 or PCM on one capture clock with video, with RTCP sender reports.
- **Frame rates follow the mains setting.** `mains.hz=60` (default): **30 fps day, 24 fps
  night**. `mains.hz=50`: **25 fps day and night**.
- **Automatic day/night ("Option 1").** The camera goes to night when the total sensor + ISP
  gain reaches `night.total_gain_max` (default 32768, i.e. 128×), or when exposure is pinned
  and the picture is still starved (`night.starve_lum`, default 20). It returns to day only
  when 90 % of the scene reads as non-IR colour. The colour check uses a per-sensor IR
  fingerprint, so a dark room under the camera's own IR does not flap back to day. Manual day,
  night and night-without-IR modes are kept.
- **Per-sensor colour profiles.** `/etc/sensor/isp_sc4336.conf` on SC4336 units and
  `/etc/sensor/isp_sc3336.conf` on SC3336 units. They are clean-room calibrated edits of the
  public Anyka SDK profile, day subfile only. The unmodified SDK file remains the last fallback.
  See the disclosure below.
- **ONVIF** via [roleoroleo/onvif_simple_server](https://github.com/roleoroleo/onvif_simple_server)
  (GPL-3.0) at `http://<camera>:8000/onvif/device_service`: Media1/Media2, PTZ with eight
  presets, Imaging controls, WS-Discovery. Continuous PTZ moves stop after five seconds.
- **Web panel** on port 80 (live view, picture, day/night, IR, PTZ, Wi-Fi, device info), with
  a **Licenses** page that shows every licence shipped in `/usr/share/licenses/`.
- **One credential.** The panel, RTSP (HTTP Basic) and ONVIF all use `root` and its password,
  checked against the live `/etc/shadow`.
- **Setup without an app:** a `WS03-Setup-<MAC4>` hotspot with a captive setup page and a
  physical-presence check (submit, then a short press of the reset button after the chime). The
  alternatives are a `ws03wifi.conf` file on the SD card, or the serial console.
- **Reset button (`ws03-buttond`):** a short press (under 3 s) confirms a waiting setup claim;
  release at **3–5 s** to reboot and keep everything; release at **5–7 s** for a factory and
  network reset (Wi-Fi and credentials wiped, setup mode on the next boot); hold **7 s or more**
  to cancel.
- **Cleaner microphone audio, tuned per sensor.** A speech band-pass (4th-order 300 Hz
  high-pass and 3 kHz low-pass) rejects the frame-rate hum. Narrow notches remove the fixed
  electrical tones, and a soft expander lowers hiss between words. Each sensor module gets its
  own notch set and expander threshold, because its tones and noise floor differ
  (`audio.profile`, read-only). The microphone gain ioctls are fixed: the driver's read and
  write directions were swapped.
- **Steady sub-stream timing.** The sub-stream (`/sub`) reads the ISP's shared capture time
  after the frame ends. When a long kernel interrupts-off section delays the frame-start
  interrupt, two `/sub` frames would carry the same stamp, and a player shows a
  one-frame freeze and then a skip. The streamer now keeps `/sub` timestamps on the learned
  frame period: it absorbs a displaced stamp, but never hides a real dropped frame. The
  encoder's own counter (`venc.ch1_ts_gaps`) still reports every raw displacement. The pump
  serves `/sub` first, and SSH logins run at a lower priority (`nice 10`).
- **Self-recovery.** On a claimed camera, a Wi-Fi link watchdog
  (`/usr/lib/ws03/wifi-watchdog`) restarts the supplicant, reconnects or rejoins a wedged
  station link, and as a last resort reboots cleanly (`/etc/ws03_wifiwd.off` disables it).
  The kernel restarts 10 s after a panic, and kernel messages carry timestamps.
- **No cloud, no vendor app, no telemetry.**

---

## Verification status of v1.0.0 (stated exactly)

Verified on hardware, on two units (one SC4336, one SC3336), updated over SSH from the
previous internal build to this exact image and then checked independently after the reboot:

| Check | SC3336 unit | SC4336 unit |
|---|---|---|
| Pre-update checks (identity, backup, partitions, updater) | 53/53 | 54/54 |
| Update, checked by the project's driver | 81/81 (118 s) | 82/82 (121 s) |
| Post-update verify (streams, ION memory, ISP and audio profiles, night policy, watchdogs, counters, settings, SSH host key) | 131/131 | 230/230 (60 Hz and a 50 Hz spot check) |
| Decoded frame rate, main and sub, at 60 Hz | 30.0 fps | 30.01 fps (50 Hz: 25 fps) |
| Sub-stream timing under 7 concurrent SSH logins, 3 × 30 s | 0 timestamp gaps; the encoder counted 11 displaced stamps, all absorbed | 0 gaps; 21 displaced stamps absorbed |

Saved settings, Wi-Fi, SSH host keys and the ONVIF non-identity files were byte-identical
before and after each update. The bootloader and device-tree partitions were never written.
The ONVIF SOAP checks were not re-run on this build (last run on an earlier internal build).

**24-hour soak: `[PENDING: 24 h ov13c dual-unit soak completion]`.** A read-only 24 h soak of
both updated units started on 2026-12-08 and ends on 2026-12-09. Its first sample passed on
both units: 30 fps on both streams, 0 timestamp gaps, 0 RTP loss, and the expected version,
audio profile, process priorities, Wi-Fi watchdog and memory split. Final numbers will
replace this paragraph.

`ws03-flasher`: its `selftest` and unit tests pass, and `check-env` accepts this release. Its
camera phases have **not** run on a camera yet (see below).

---

## Two ways to install

### Track 1 — manual, from the bootloader (the verified route)

For people with a 3.3 V serial adapter. [`docs/FLASH_MAP.md`](docs/FLASH_MAP.md) has the
layout, your own full backup, a RAM test boot that writes nothing, the flash lines with every
length and CRC32, and the restore. Release assets:

- `uImage.ak3918av130`, `rootfs.squashfs.ak3918av130`: the flash images;
- `ov13_oipc.img`, `ov13_oipcrd.gz`, `ov13_ws03.dtb`: the RAM-test set;
- `manifest.json`, `SHA256SUMS.txt` (covers all of the above and the manifest);
- `THIRD_PARTY_NOTICES.md`, `SOURCE_OFFER.md`, `RELEASE_NOTES_v1.0.0.md`, `legal-info/`.

**Nothing here includes a full-chip image or any unit's backup. Take your own first.**

### Track 2 — guided, with an AI assistant and `ws03-flasher`

[`agent-kit/`](agent-kit) lets an AI coding assistant guide a non-specialist through Track 1
one step at a time. The assistant never types at the bootloader; it checks every number you
paste back. [`tools/ws03-flasher`](tools/ws03-flasher) (binaries for Linux, macOS and Windows
on each release, plus the Python source) proves the download and the card before each step:

```bash
ws03-flasher selftest
ws03-flasher check-env --manifest manifest.json --sd-dir /path/to/card --json
```

The flasher's camera phases (`discover`, `backup`, `ramtest`, `flash`, `verify`) are a
**preview in 1.0.0**: implemented and exercised against a built-in U-Boot simulator, but
**untested on hardware** (status table in
[`tools/ws03-flasher/README.md`](tools/ws03-flasher/README.md)). It is designed to refuse before
writing whenever the console does not match what it expects; that, too, is untested on a
camera. Design and safety model: [`docs/FLASHER_SPEC.md`](docs/FLASHER_SPEC.md).

---

## Security notes: read before you put it on a network

- **No TLS anywhere.** RTSP, ONVIF and the panel are plaintext, and the root password crosses
  the LAN on every request. Use a network you control (a camera VLAN or isolated access point).
  Never port-forward these services.
- **One credential, Basic authentication.** No per-user accounts.
- **SSH only after a claim.** Dropbear starts without `-B`, so an unclaimed camera, whose root
  password is empty, does not accept a blank SSH login. The exact refusal text is `[UNTESTED]` on hardware.
- **The control API is local.** The streamer's control socket listens on loopback only.
- **ONVIF keeps a copy of the credential** (WS-UsernameToken needs it) in a root-only file,
  cleared on factory reset. After changing the password outside the panel, run
  `openipc-claim --sync-onvif` on the camera.
- **Updates are manual.** No OTA channel and no signed-update parser, so no remote-update attack
  surface, but also no automatic fixes. Watch the releases.

---

## Honest disclosure: the parts that are not open source

The kernel, Buildroot, the sensor drivers, the streamer, the panel, the claim flow and the
flasher are built from source in this repository or fetched from a pinned public source. Two
things in a built image are not:

1. **The Anyka multimedia modules.** 18 prebuilt kernel modules (ISP, video input, MIPI,
   encoder, SD controller, USB host) from the upstream OpenIPC package
   `anyka-osdrv-ak3918av130`. The hardware gives no video without them. The package declares
   them `PROPRIETARY`, the modules themselves claim `license: GPL`, no source exists, and their
   origin (the public `AnyCloud39AV130_SDK_V1.03` mirror) carries no licence. They are not in
   this repository. They reach you only inside a built image, and we do not claim the image as
   a whole is GPL-compliant.
2. **The ISP tuning files.** `isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` is an unmodified
   file from that same public SDK. `isp_sc4336.conf` and `isp_sc3336.conf` are this project's
   calibrated edits of it (415 and 69 bytes changed, day subfile only). None of them was
   extracted from a camera. The SDK mirror has no licence, so these files are disclosed, not
   warranted.

Per-component detail: [`PROVENANCE.md`](PROVENANCE.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

---

## Build from source

```bash
make apply        # clone OpenIPC/firmware at the pin in upstream.lock, apply this layer
make image        # make BOARD=ak3918av130_ws03_lite inside build/firmware
make legal-info   # Buildroot's licence and source bundle
make check        # flasher selftest and unit tests
```

See [`docs/BUILD.md`](docs/BUILD.md) for what the layer changes, how it was proven to reproduce
the v1.0.0 source tree, and what is still `[UNVERIFIED]`.

---

## Acknowledgements

- **[OpenIPC](https://openipc.org)** and its maintainers: the kernel port, the Buildroot
  framework, `ipctool`, and review of the parts that went upstream (the WS03 device tree, the
  SC4336 driver, the SD-card module order).
- **[FluxAlchemist](https://github.com/FluxAlchemist)**: the original MIT `ak_rtsp` for the
  AK3918AV130 that this streamer grew from. The MIT notice travels with the source.
- **[roleoroleo](https://github.com/roleoroleo)**: `onvif_simple_server`.
- **[hirrolot](https://github.com/hirrolot)** and the smolrtsp authors: smolrtsp and the
  datatype99 / interface99 / metalang99 / slice99 libraries.
- The Ingenic, Rockchip and Anyka GPL sensor drivers (via `OpenIPC/openingenic`) that the two
  sensor drivers' register data comes from.
- **[Link-WQS](https://github.com/Link-WQS/AnyCloud39AV130_SDK_V1.03)**: the public AV130 SDK
  mirror. It carries no licence, so credit is not permission (see the disclosure above).

## Licence

- this project's userland, panel, tools, scripts and docs: **MIT** ([`LICENSE`](LICENSE));
- the two sensor drivers and the kernel DTS patch: **GPL-2.0**;
- the ONVIF board patches: **GPL-3.0**, like the server they modify;
- vendor modules and ISP files: not ours to license (see the disclosure);
- every other component keeps its own licence: [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## Contributing

Issues and pull requests are welcome, especially from WS03 owners with another board
revision or sensor. Please attach `ws03-flasher check-env --json` output (it contains no
credentials) instead of a photo of a terminal, and never post a password, network name or full
MAC address.
