# Third-party notices

**Image:** `ak3918av130_ws03_lite` (Yoton WS03 / Anyka AK3918AV130)
**Build basis:** the source tree of the `ws03-userland` package and the OpenIPC firmware base it builds on
**Generated from:** the Buildroot `legal-info` manifest of that build, corrected by the
legal and provenance audit, plus the six packages `legal-info` cannot see (they have no
source archive: `ws03-userland`, `anyka-osdrv-ak3918av130`, `initscripts`,
`skeleton-init-common`, `skeleton-init-sysv`, `urandom-scripts`).

This file is installed in the image at `/usr/share/licenses/THIRD_PARTY_NOTICES.md` and is
attached to every GitHub Release. The licence **texts** sit next to it in
`/usr/share/licenses/`.

If you believe a row here is wrong, that is a bug: please open an issue with the component
name and what you observed.

---

## 1. How to obtain the corresponding source

Every component below is built from source that is either in this project's public
repository or fetched from the pinned upstream named in its row. The release assets include:

- `legal-info/manifest.csv` — the machine-generated package list;
- `legal-info/buildroot.config` — the exact configuration;
- `legal-info/licenses/` — the licence texts Buildroot collected;
- `legal-info/sources/` — the source archives and the patches applied;
- `SOURCE_OFFER.md` — a written offer, valid at least three years, with durable URLs and
  hashes for anything too large to attach.

GPL-2.0 and GPL-3.0 components are conveyed with their complete corresponding source, the
scripts that control compilation, and the build configuration, as those licences require.

---

## 2. Packages in the image

| # | Package | Version / commit | Licence | Copyright holder | Upstream |
|---|---|---|---|---|---|
| 1 | `linux` | 4.4.302-cip94, commit `4e731eda0651a808ef324747c6942311a3bfca26` | GPL-2.0 | Linus Torvalds and kernel contributors | `https://github.com/openipc/linux` |
| 2 | `busybox` | 1.36.1 | GPL-2.0; bzip2-1.0.4 for `archival/libarchive/bz` | Erik Andersen, Rob Landley and contributors | `https://busybox.net/downloads` |
| 3 | `dropbear-openipc` | 2022.82 | MIT, BSD-2-Clause, public domain, Unlicense, WTFPL | Matt Johnston; libtommath and libtomcrypt authors | `http://sources.buildroot.net/dropbear` |
| 4 | `wpa_supplicant` | 2.10 | BSD-3-Clause | Jouni Malinen and contributors | `http://w1.fi/releases` |
| 5 | `libcurl-openipc` | 8.15.0 | curl | Daniel Stenberg and contributors | `https://curl.se/download` |
| 6 | `mbedtls-openipc` | 3.6.4 | Apache-2.0 OR GPL-2.0-or-later | Mbed TLS contributors, TrustedFirmware | `https://github.com/Mbed-TLS/mbedtls` |
| 7 | `json-c` | 0.17 | MIT | json-c contributors | `https://github.com/json-c/json-c` |
| 8 | `libnl` | 3.9.0 | LGPL-2.1-or-later | Thomas Graf and contributors | `https://github.com/thom311/libnl` |
| 9 | `libzlib` | 1.3.1 | Zlib | Jean-loup Gailly, Mark Adler | `https://www.zlib.net` |
| 10 | `wireless_tools` | 30.pre9 | GPL-2.0 | Jean Tourrilhes | `https://hewlettpackard.github.io/wireless-tools` |
| 11 | `uboot-tools` | 2021.07 | GPL-2.0-or-later | DENX and U-Boot contributors | `https://ftp.denx.de/pub/u-boot` |
| 12 | `ipctool` | commit `c78bb2b7ee2b8b9ea8d8cda0fca45210f580cc4f` | MIT | OpenIPC | `https://github.com/openipc/ipctool` |
| 13 | `atbm606x-openipc` | commit `81897066d589a3e3e00db07c2bb0f3e58aae192e` | GPL-2.0 (driver headers) and MIT (repository top level) | AltoBeam (2016); OpenIPC (2023) | `https://github.com/openipc/atbm_60xx` |
| 14 | `onvif-simple-server` | commit `c2994f84e7816a22d37e415dfb065251a5942e62` | **GPL-3.0** | roleo (2026); poeggi (analytics); rxi (`log.c`, MIT); Aaron Voisine (`ezxml`, MIT) | `https://github.com/roleoroleo/onvif_simple_server` |
| 15 | `ws03-userland` | in-tree | MIT (streamer, panel, control tools, init and claim scripts); GPL-2.0 (both sensor drivers) | the yoton-ws03-openipc contributors; the sensor files additionally carry Ingenic, Rockchip and Anyka notices | this repository |
| 16 | `smolrtsp` | commit `2d879d3657638bbb55fab3ba6149c86d8a8637da` | MIT | OpenIPC (2020–2024) | `https://github.com/OpenIPC/smolrtsp` |
| 17 | `slice99` | v0.7.8 | MIT | hirrolot (2020–2025) | `https://github.com/hirrolot/slice99` |
| 18 | `datatype99` | v1.6.5 | MIT | hirrolot (2020–2025) | `https://github.com/hirrolot/datatype99` |
| 19 | `interface99` | v1.0.2 | MIT | hirrolot (2021–2025) | `https://github.com/hirrolot/interface99` |
| 20 | `metalang99` | v1.13.5 | MIT | hirrolot (2020–2025) | `https://github.com/hirrolot/metalang99` |
| 21 | `ezxml` (inside the ONVIF tree) | bundled | MIT | Aaron Voisine (2004–2006) | inside the ONVIF package |
| 22 | Buildroot `skeleton-init-common`, `skeleton-init-sysv`, `initscripts`, `urandom-scripts` | Buildroot 2024.02.10 | GPL-2.0-or-later | Buildroot contributors | `https://github.com/buildroot/buildroot` |
| 23 | external toolchain (build-time only) | Anyka `toolchain.anyka-ak3918ev300.tgz` | not declared (`unknown`) — a documentation item, the toolchain is not in the image | mixed | an OpenIPC firmware release asset |
| 24 | `anyka-osdrv-ak3918av130` | no version; 18 prebuilt modules | **not open source — see §4** | Anyka | `https://github.com/OpenIPC/firmware` |

---

## 3. What each binary in the image is covered by

| Path in the image | Comes from | Licence |
|---|---|---|
| `/bin/busybox` and its applet links | `busybox` | GPL-2.0 |
| `/usr/sbin/dropbear` | `dropbear-openipc` | MIT / BSD-2-Clause / public domain |
| `/usr/sbin/wpa_supplicant` | `wpa_supplicant` + `libnl` | BSD-3-Clause; LGPL-2.1-or-later |
| `/usr/bin/ak_rtsp` | `ws03-userland` + `smolrtsp` + the four hirrolot libraries | MIT (all notices ship here) |
| `/usr/bin/ws03-*`, `/usr/lib/ws03/*` | `ws03-userland` | MIT |
| `/usr/sbin/onvif_simple_server` | `onvif-simple-server` | **GPL-3.0** |
| `/usr/sbin/wsd_simple_server` | `onvif-simple-server` | **GPL-3.0** |
| `/usr/bin/ipcinfo` | `ipctool` | MIT |
| `/usr/lib/libmbedcrypto.so*` | `mbedtls-openipc` | Apache-2.0 OR GPL-2.0-or-later |
| `/usr/lib/libjson-c.so*` | `json-c` | MIT |
| `/usr/lib/libz.so*` | `libzlib` | Zlib |
| the `libcurl` shared library | `libcurl-openipc` | curl |
| `/lib/modules/.../sensor_sc4336.ko`, `sensor_sc3336.ko` | `ws03-userland` | GPL-2.0 |
| `/lib/modules/.../atbm*.ko` | `atbm606x-openipc` | GPL-2.0 |
| `/lib/modules/.../ak_*.ko`, `usbcore.ko`, `usb-common.ko`, `load_anyka` | `anyka-osdrv-ak3918av130` | **not open source — see §4** |
| `/etc/sensor/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` | Anyka SDK mirror (data file) | **no licence — see §4** |
| `/etc/sensor/isp_sc4336.conf` | `ws03-userland` (calibrated derivative of the SDK file, day subfile only) | **no licence — see §4.2** |
| `/etc/sensor/isp_sc3336.conf` | `ws03-userland` (calibrated derivative of the SDK file, day subfile only) | **no licence — see §4.2** |
| `/usr/share/licenses/*` | this release | notices for the above |

`libnl` is LGPL-2.1-or-later and is linked into `wpa_supplicant`. Its source and the rebuild
recipe ship with the release; replacing the shared library in a locally built image is
supported and documented, and nothing in the published build prevents it.

---

## 4. The two components that are not open source

Stated plainly, because a notice file that hides this is worse than none.

### 4.1 `anyka-osdrv-ak3918av130` — 18 prebuilt kernel modules

- Declared by its package as `PROPRIETARY`; **no source exists** for any of the 18 modules.
- Each module's `modinfo` reports `license: GPL` with author `anyka` or
  `Anyka Microelectronic`. That is a string compiled into the binary by whoever built it;
  it is not a licence grant from the copyright holder.
- They originate in the public SDK mirror `Link-WQS/AnyCloud39AV130_SDK_V1.03`, which
  reports **`license: null`**. They are not in this project's repository; they arrive from
  the OpenIPC-hosted package inside a built image.

We therefore do not claim these modules are GPL, and we do not claim the image as a whole is
GPL-compliant. If you need a licence you can rely on, obtain written permission from Anyka
or Yoton.

### 4.2 ISP tuning profiles — one SDK file and its two calibrated derivatives

- `isp_sc2331x_mipi_2lane_av130_tri_fsync.conf`: 188,272 bytes, unmodified member of the SDK
  image `ANYKA_130L.IMG` in the same mirror. File md5 `e2f9a502…`, sha256 `3a9e369b…`; the
  containing image is `c04d0f1e…`.
- `isp_sc4336.conf` (installed on SC4336 units): 188,272 bytes, md5 `bd7a0fe8…`, sha256
  `26e48970…`. 415 bytes differ from the SDK file, all in the day subfile (black-level channel
  gains and offsets, and the auto white-balance window bounds on all 16 environment sets).
- `isp_sc3336.conf` (installed on SC3336 units): 188,272 bytes, md5 `537764f8…`, sha256
  `af1e668f…`. 69 bytes differ from the SDK file, all in the day subfile (auto white-balance
  window bounds on all 16 environment sets).
- The two derivatives are clean-room edits of the SDK file, made with this project's own
  `isp_conf_tuner.py`, which only patches named fields of the file it is given. Every other
  module, the sensor section and the whole night subfile (94,132 bytes, sha256 `0cd14f3f…`)
  are byte-identical to the SDK file in both.
- Never extracted from a camera: an audit compared this project's userland against the
  stock dump and found no files in common.
- The mirror carries no licence, so these files are disclosed rather than warranted. A future
  release may replace them with profiles calibrated from the owner's own units.

---

## 5. GPL-3.0 statement for the ONVIF servers

`onvif_simple_server` and `wsd_simple_server` are GPL-3.0. The release therefore includes,
and keeps available for at least three years:

1. the corresponding source: the upstream tarball at the pinned commit, the three board
   patches, the exact build commands, and the toolchain identification;
2. the GPLv3 text, both in the release and in this directory inside the image;
3. **installation information**: the serial RAM boot, the SD update path and `sysupgrade`,
   as they work on the shipped bootloader, so a modified build can be installed. The
   bootloader is not locked against modified firmware;
4. no additional restrictions beyond GPLv3 itself.

The copyright notices and the no-warranty statement are shown in the web panel's
**Licenses** section, which is the interactive interface GPLv3 §5(d) refers to.

---

## 6. Everything else

- **MIT components** (`ak_rtsp`, the panel and CGI, the control tools, `smolrtsp`,
  `slice99`, `datatype99`, `interface99`, `metalang99`, `ipctool`, `json-c`, `ezxml`,
  `log.c`): the copyright line and permission text are reproduced in this directory, as
  MIT requires.
- **BSD-3-Clause** (`wpa_supplicant`): notice, copyright and no-endorsement clause
  reproduced; no author's name is used to endorse this project.
- **Apache-2.0** (`mbedtls`, dual-licensed): the licence text is reproduced and the dual
  choice we rely on is stated above.
- **Zlib** and **curl**: their notice requirements are met by the texts in this directory;
  neither requires source disclosure.
- **The full licence texts** for every item above are in `/usr/share/licenses/` as
  `<component>.<licence>.txt`.

---

*Generated for the `ak3918av130_ws03_lite` image. Component list verified against
`legal-info/manifest.csv` and the per-package makefiles; the six packages `legal-info`
skips are listed by hand in §2.*
