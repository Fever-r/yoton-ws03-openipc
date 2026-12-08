# ws03-userland

Userland for the Yoton WS03 (Anyka AK3918AV130, 8 MB NOR, 64 MB RAM). One
package for the streamer, its control CLI, the web panel, the auxiliary tools,
and the sensor modules the streamer needs. ONVIF uses the separate
`onvif-simple-server` package (GPL-3.0) and a WS03 configuration; no test daemon
ships.

## Provenance

Everything here is built from source in this directory, except the ISP tuning
files below. None of them was lifted out of a camera image.

| Piece | Origin | Licence |
|---|---|---|
| `src/ak_rtsp/` | this project's night/day, IR-cut, transport, auth and control work, on FluxAlchemist's MIT `ak_rtsp` (see `src/ak_rtsp/LICENSE` for the exact lineage) | MIT |
| `src/webui/`, `src/aux/`, `src/audio/` | this project | MIT |
| smolrtsp + slice99/datatype99/interface99/metalang99 | pinned public tarballs, sha256 in `ws03-userland.mk`, fetched into `$(WS03_USERLAND_DL_DIR)` | MIT |
| `src/sensor_sc4336/` | this project's AV130 glue and crop arithmetic; init list and HTS from the GPL-2.0 Ingenic/Rockchip `sc4336` driver via `OpenIPC/openingenic` (`kernel/sensors/t31/sc4336/sc4336.c`, blob `3ff90e46`); driver skeleton from Anyka's GPL-2.0 `sc3332` driver. Not taken from a datasheet and not taken from a camera | GPL-2.0 |
| `src/sensor_sc3336/` | this project's AV130 glue, reusing the SC4336 driver's structure; init list, gain table, exposure split, timing constants and chip-id check from the GPL-2.0 Ingenic `sc3336` driver via `OpenIPC/openingenic` (version `H20220303a`); skeleton from Anyka's `sc3332`. Not taken from a camera | GPL-2.0 |
| `files/etc/sensor/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` | the public Anyka `AnyCloud39AV130_SDK_V1.03` image `ANYKA_130L.IMG` — image sha256 `c04d0f1e..00ed`, member `/etc/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` sha256 `3a9e369b..`, md5 `e2f9a502..`, unmodified. That mirror declares no licence (see `/usr/share/licenses/THIRD_PARTY_NOTICES.md` §4.2) | no licence — disclosed, not warranted |
| `files/etc/sensor/isp_sc4336.conf` | clean-room calibrated derivative of that same public-SDK file, for SC4336 units: day subfile only, 415 bytes edited (BLC 0x00 and AWB 0x13 window bounds) with this project's `isp_conf_tuner.py`; md5 `bd7a0fe8..`, sha256 `26e48970..`; the whole night subfile is byte-identical to the SDK file; never extracted from a camera (see `THIRD_PARTY_NOTICES.md` §4.2) | no licence — disclosed, not warranted |
| `files/etc/sensor/isp_sc3336.conf` | clean-room calibrated derivative of that same public-SDK file, for SC3336 units: day subfile only, 69 bytes edited (AWB 0x13 window bounds) with this project's `isp_conf_tuner.py`; md5 `537764f8..`, sha256 `af1e668f..`; the whole night subfile is byte-identical to the SDK file; never extracted from a camera (see `THIRD_PARTY_NOTICES.md` §4.2) | no licence — disclosed, not warranted |

Both sensor modules are built here, from this source, against the image's own
kernel tree, so the installed modules match the running kernel's version and
load by `modprobe`. No prebuilt sensor module from any source is installed.

The ISP files are vendor-SDK tuning profiles for the SC2331X and two calibrated
derivatives of that file, not camera dumps: `ak_rtsp` reads
`/etc/sensor/isp_sc4336.conf` on an SC4336 unit, `/etc/sensor/isp_sc3336.conf` on
an SC3336 unit, and the unmodified SDK file as the last fallback, when no live
`/tmp/sensor_isp.conf` override exists, so a flash boot has video with nothing
staged on an SD card. The SC4336 sensor module is GPL-2.0. Its register list
comes from the Ingenic driver named above, which is itself GPL-2.0 and carries
Rockchip's SC4336 work; the 2304x1296 crop and the line-rate model are this
project's and live in `sc4336.c`, not in a table copied from a vendor driver.
Some registers in that list remain unexplained by any public datasheet; they are
carried because the GPL driver carries them, and `sc4336.c` says which ones
matter to this board.

Some WS03 units carry an SC3336 instead (chip id `0xcc41`, ipcinfo `sc3336`);
`src/sensor_sc3336/` drives it the same way, and `anyka-board.sh` loads exactly
one of the two modules for the detected sensor.

`ak_saradc.ko` and `ak_pwm_char.ko` are **not** shipped (no open source for
either); `ws03-io` reports the missing character devices instead.

## First boot: unclaimed

The camera ships with an empty root password hash. While it is empty,
`S85ws03httpd` serves only `/var/www/claim` (one setup page and one CGI); the
panel, RTSP and ONVIF start as soon as a password exists.

This package also ships `overlay/etc/init.d/S50dropbear`, a copy of the shared
script with `-B` removed. `-B` is dropbear's "accept an empty password" switch,
and an unclaimed camera's root password *is* empty, so with the stock script any
LAN host on the setup network could log in as root before the owner claims it.
Without `-B`, unclaimed SSH refuses the login: **SSH is not a claim door.** Claim
through the setup page (tap-to-confirm chime on the `WS03-Setup-<MAC4>`
hotspot, or on the home network after an SD-card Wi-Fi import) or the serial
console. Claimed SSH is
unchanged — a claimed camera has a password hash, and `-B` was irrelevant then.
The exact refusal text on an unclaimed unit and `ssh <host> 'id'` on a claimed
one are `[UNTESTED]` on hardware.

- RTSP: `rtsp://<host>:554/` and `rtsp://<host>:554/sub`; Basic auth as
  `root` uses the current `/etc/shadow` on each protected request. To opt out
  on a trusted LAN only, set `rtsp.auth=off` in `/etc/ws03.conf` and restart the
  streamer, or use `--no-auth`. There is no TLS on either RTSP or ONVIF HTTP.
- ONVIF: `http://<host>:8000/onvif/device_service`; use `root` and the same
  password. BusyBox's OpenIPC `/onvif/` CGI patch preserves the standard
  URLs; port 8000 uses its own document root and WSD uses `wlan0`.
  The pinned `roleoroleo/onvif_simple_server` revision
  `c2994f84e7816a22d37e415dfb065251a5942e62` (GPL-3.0) provides Media1/2, PTZ
  configurations and Imaging. WS03 implements pan/tilt (no optical zoom),
  eight presets and Imaging picture controls (no focus or WDR). PTZ
  continuous movement is bounded to five seconds per command.
- WS-UsernameToken digest requires the original password, so `/etc/onvif.conf`
  is root-only (`0600`), starts with blank credentials, and is cleared on
  factory reset. For a previously claimed upgrade or after `passwd root`,
  run `/usr/sbin/openipc-claim --sync-onvif` interactively as root. It verifies
  the new password before activating ONVIF. Until then stale credentials
  are refused; RTSP already uses the new hash.

## Recovery and speech cleanup

- The link watchdog samples claimed Wi-Fi stations every 30 s. It checks the
  supplicant, link state, IPv4 and default route; when the interface receives
  nothing, it checks the gateway by ARP. It first tries to restore the link,
  then requests a clean reboot under the same exclusion lock as OTA. It
  does not act in setup AP mode, during Wi-Fi reconfiguration, or during
  an upgrade. `/etc/ws03_wifiwd.off` disables it. The hardware watchdog is
  not armed: the Anyka driver does not preserve a longer timeout when fed by
  the upgrade script.
- Audio clean-up defaults to the speech bandpass (`audio.voice_filter 1`:
  4th-order 300 Hz high-pass, 3 kHz low-pass) plus a soft expander whose
  threshold and floor come from the active sensor's audio profile: gate 218
  with a -18 dB floor on SC3336, gate 420 with a -30 dB floor on SC4336
  (signed 16-bit sample units, before digital gain). The expander attenuates
  quiet periods rather than muting them, and cannot tell noise from speech at
  the same frequency and level. `audio.notch` (on by default) removes the fixed
  electrical tones measured on each module: 2547 and 238.6 Hz on SC3336;
  2493.05, 2520.05, 240, 414.47 and 473.68 Hz on SC4336, each centred between
  its day and night position so a 30/24 fps switch needs no re-tune.
  `audio.mic_gain` (0-7, default 2) sets the analog microphone gain, and
  `ws03ctl get audio.profile` names the row in use. Use `0` on `voice_filter`,
  `notch` or `gate_level` to bypass that stage; without `--save` a setting
  changes only the running streamer. If a viewer or recorder runs its own noise
  reduction, set `audio.gate_level 0`: the expander's changing noise level
  confuses noise-profile estimators.

This file is not installed into the image; it is documentation for whoever
reads the package.
