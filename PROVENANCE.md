# Provenance

Every component of v1.0.0 is one of three things: this project's own work, a public pinned
source fetched at build time, or a vendor file that cannot be opened. This file records which is
which, what was derived from whose code, and what each licence requires. If a claim here is
wrong, that is a bug: please open an issue.

**Release model (Path A).** This repository is a thin layer on a pinned `OpenIPC/firmware`
commit (`upstream.lock`). Third-party and vendor components are fetched, not stored here. No
vendor binary is in this repository's history. Images are published as GitHub Release assets
with a source and legal bundle. The two non-open items that end up inside an image are named
in §6 and are not described as open source.

---

## 1. Method

Each row was checked against, in this order: the licence and copyright headers in the file
itself (`SPDX-License-Identifier`, `Copyright`, `MODULE_LICENSE`); the pinned upstream source
named in the row; and the Buildroot `legal-info` manifest of the v1.0.0 build, cross-checked
against a licence audit that read the licences out of the extracted sources rather than trusting
package metadata. Two traps that audit found:

- a package's declared licence can be wrong: the ONVIF server was declared MIT and is GPL-3.0
  (corrected in this layer);
- a `MODULE_LICENSE("GPL")` string inside a binary is the module's own claim, not a grant from
  its copyright holder.

---

## 2. Components this project wrote

Paths are relative to `external/package/ws03-userland/` unless stated.

| Component | Path | Licence | Notes |
|---|---|---|---|
| Streaming userland (`ak_rtsp`) | `src/ak_rtsp/` | MIT | derivative of FluxAlchemist's MIT `ak_rtsp`; both copyright lines in `src/ak_rtsp/LICENSE` (§3) |
| Userspace ioctl ABI header | `src/ak_rtsp/ak_ioctls.h` | MIT | same lineage; the header states what is Linux UAPI, what is Anyka's private ABI, and what was measured |
| Web panel, CGI, control front end | `src/webui/`, `overlay/var/www/` | MIT | original work |
| PTZ, LED/button/PWM, audio, hardware-info tools | `src/aux/`, `src/audio/` | MIT | original work |
| Init scripts, claim flow, setup pages | `overlay/etc/`, `overlay/usr/` | MIT | original work |
| SC4336 sensor driver | `src/sensor_sc4336/` | GPL-2.0 | §4 |
| SC3336 sensor driver | `src/sensor_sc3336/` | GPL-2.0 | §4 |
| ISP profiles for SC4336 and SC3336 | `files/etc/sensor/isp_sc4336.conf`, `isp_sc3336.conf` | not licensable by us | calibrated edits of an unlicensed SDK file (§6.2) |
| Board profile, kernel config fragments | `external/board/` | MIT | original work |
| WS03 device tree patch | `external/board/ak3918ev300/ws03-kernel-patches/` | GPL-2.0 | a Linux kernel patch; later merged upstream as `openipc/linux#338` |
| Patch series | `patches/firmware/` | MIT (our changes to OpenIPC's MIT tree) | |
| ONVIF board patches | `external/package/onvif-simple-server/0*.patch` | GPL-3.0 | modifications of a GPL-3.0 program |
| Flasher, agent kit, docs | `tools/`, `agent-kit/`, `docs/` | MIT | original work |

---

## 3. The streamer's lineage: MIT, from FluxAlchemist

The starting point was FluxAlchemist's MIT `ak_rtsp` for the same SoC
([`LSC_AK3918AV130_cam_custom_firmware`](https://github.com/FluxAlchemist/LSC_AK3918AV130_cam_custom_firmware)).
`ak_ioctls.h` and the shape of `rtsp.c`, `vi.c`, `venc.c`, `isp.c` and `main.c` descend from it,
heavily rewritten since. The original notice is kept with FluxAlchemist's copyright line, and this
project's changes are MIT too, so both notices travel with the code. Added here, and what each
addition rests on:

| Area | Basis |
|---|---|
| ISP/VI/VENC/AE/WB/audio request numbers | the original header, plus this project's traces and driver cross-checks |
| AV130 payload layouts (AWB statistics, run-info, encoder create variants) | measured on the device, cross-checked against the vendor driver and the public SDK interface definitions |
| Day/night policy, IR-cut and IR-LED control, per-sensor IR fingerprints | ours |
| RTCP, fan-out ring, on-demand keyframes, audio clock | ours, on smolrtsp |
| HTTP Basic authentication against the live shadow entry | ours; `crypt()` from the C library |

The MIT notices are installed in the image under `/usr/share/licenses/` and attached to each release.

---

## 4. The sensor drivers: GPL-2.0, from GPL sources

| Piece | Origin | Licence |
|---|---|---|
| I²C driver skeleton, DT reset/powerdown, subdev ops, ISP callback table | Anyka `sc3332` camera driver (`Copyright anyka`) | GPL-2.0 |
| SC4336 init register list, HTS pair, mode reference | `OpenIPC/openingenic`, `kernel/sensors/t31/sc4336/sc4336.c` (blob `3ff90e46`), Ingenic Semiconductor | GPL-2.0 |
| SC4336 gain/exposure split, flip/mirror bits | Rockchip `drivers/media/i2c/sc4336.c` | GPL-2.0 |
| SC3336 init list, gain table, exposure split, frame-rate constants, chip-id check | `OpenIPC/openingenic`, `kernel/sensors/t31/sc3336/sc3336.c` (version `H20220303a`) | GPL-2.0 |
| AV130 glue, 2304×1296 crop, line-rate model | ours | GPL-2.0 |

The register values were **not** taken from a SmartSens datasheet. They come from the GPL
drivers above. Some registers remain unexplained by any public datasheet; they are carried
because the GPL driver carries them, and the file headers say so. Both modules are built from
this source against the image's own kernel; no prebuilt sensor module is installed.

---

## 5. Third-party components: fetched, not stored here

The authoritative list for v1.0.0, with every package's version, licence, copyright holder and
upstream, is [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). It is the same file the image
installs at `/usr/share/licenses/THIRD_PARTY_NOTICES.md`. Licence metadata this layer corrects
(patch `0003` and the ONVIF package):

| Package | Was | Is |
|---|---|---|
| `onvif-simple-server` `c2994f84` | MIT | **GPL-3.0** (its `LICENSE` is the GPLv3 text) |
| `mbedtls-openipc` 3.6.4 | Apache-2.0, pointing at a file that does not exist | **Apache-2.0 OR GPL-2.0-or-later**, `LICENSE` |
| `atbm606x-openipc` `81897066` | single licence | **GPL-2.0, MIT** (driver headers / repository top level) |
| `ipctool` | moving ref `HEAD` | pinned `c78bb2b7ee2b8b9ea8d8cda0fca45210f580cc4f` |
| `linux` (custom tarball) | no licence file saved | `COPYING` saved |

Notes: `onvif_simple_server` and `wsd_simple_server` link dynamically to mbedtls, zlib, json-c
and libc, all GPLv3-compatible. `ak_rtsp` compiles in smolrtsp and the four hirrolot libraries
(MIT; notices ship). `libnl` (LGPL-2.1-or-later) is linked into `wpa_supplicant`; its source ships
and nothing prevents replacing it. `legal-info` cannot see six packages that have no source
archive. `THIRD_PARTY_NOTICES.md` lists them by hand.

---

## 6. The two non-open components inside a built image

### 6.1 `anyka-osdrv-ak3918av130`: 18 prebuilt kernel modules

| | |
|---|---|
| What | 18 `.ko` modules (ISP, VI, MIPI/CSI, encoder, SD controller, USB host, and their helpers) plus the `load_anyka` loader |
| Where from | the upstream OpenIPC package tree at the pin; not in this repository or its history |
| Declared package licence | `PROPRIETARY` |
| What the binaries claim | `modinfo` reports `license: GPL` or `GPL v2`, author `anyka` |
| Source | none |
| Claimed origin | the public mirror `Link-WQS/AnyCloud39AV130_SDK_V1.03`, which reports `license: null` |

A self-declared `MODULE_LICENSE("GPL")` is not a licence from the copyright holder, and the
package that ships the modules says `PROPRIETARY`. So we do not claim they are GPL, we do not
claim the image is GPL-compliant as an aggregate, and we do not publish them as a standalone
download. They are in the image because the hardware gives no video without them. What would
change this: written redistribution permission from Anyka or Yoton, or a build that omits the
package and lets the owner supply the modules from their own unit.

### 6.2 ISP tuning profiles

| File | Bytes | Relationship to the SDK file | md5 / sha256 (prefix) |
|---|---|---|---|
| `isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` | 188,272 | unmodified member of the SDK image `ANYKA_130L.IMG` (image sha256 `c04d0f1e…`) | `e2f9a502…` / `3a9e369b…` |
| `isp_sc4336.conf` | 188,272 | 415 bytes changed, day subfile only (black level, AWB window bounds) | `bd7a0fe8…` / `26e48970…` |
| `isp_sc3336.conf` | 188,272 | 69 bytes changed, day subfile only (AWB window bounds) | `537764f8…` / `af1e668f…` |

The two derivatives were made with this project's own tuner, which patches named fields of the
file it is given. Their night subfiles are byte-identical to the SDK file (sha256 `0cd14f3f…`).
None of the three was extracted from a camera. A comparison of this userland against a stock
camera dump found no files in common. The SDK mirror has no licence, and the default for an
unlicensed work is all rights reserved, so these files are disclosed, not warranted. A possible
future path is profiles that owners calibrate from their own units.

---

## 7. Release checklist (v1.0.0)

- [x] GPL-2.0 and GPL-3.0 sources: kernel tarball and applied patches, BusyBox, ATBM driver,
      U-Boot tools, ONVIF server with our three patches. Listed with sha256 and upstream in
      `legal-info/SOURCES.md`, patches and `series` files in `legal-info/sources/`, and covered by
      the written offer in `SOURCE_OFFER.md`.
- [x] Scripts that control compilation: this repository (the layer, the patch series, the
      defconfig), `legal-info/buildroot.config`, `linux.config`, `busybox.config`.
- [x] Sensor modules built from source in this repository.
- [x] GPLv3 installation information: `docs/FLASH_MAP.md` §6. The bootloader is not locked.
- [x] Licence texts and notices inside the image (`/usr/share/licenses/`) and a **Licenses**
      page in the web panel.
- [x] No camera logs, backups, per-unit CRC32s, serials or credentials in any asset.
- [x] The release notes disclose §6 and do not claim GPL compliance for the aggregate.
- [ ] The 281 MB of source archives attached to the release as one tarball
      (`legal-info-sources-v1.0.0.tar`) at publication time.

## 8. Re-checking

```bash
grep -c 'Permission is hereby granted' external/package/ws03-userland/src/ak_rtsp/LICENSE
grep -c 'FluxAlchemist'               external/package/ws03-userland/src/ak_rtsp/LICENSE
grep -n 'LICENSE =' external/package/onvif-simple-server/onvif-simple-server.mk   # GPL-3.0
grep -n 'MODULE_LICENSE' external/package/ws03-userland/src/sensor_sc*/*.c
find . -name '*.ko' -o -name '*.so' -o -name '*.bin' | grep -v '^./build/'       # nothing
```
