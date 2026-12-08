# Building v1.0.0 from source

## What you need

A Linux host (or WSL2) with the usual Buildroot host tools (`make`, `gcc`, `g++`, `patch`,
`bzip2`, `unzip`, `rsync`, `bc`, `cpio`, `wget`, `python3`, `git`), several GB of free disk, and a
network connection for the first build. Buildroot downloads its sources and OpenIPC's external
toolchain itself. Every download is checked against a hash (`BR2_DOWNLOAD_FORCE_CHECK_HASHES=y`).

## The pins

| What | Pin | Where it is set |
|---|---|---|
| `OpenIPC/firmware` | `ac5c5723a5de8a4a926024e39031c86b80e9cc53` | `upstream.lock` |
| upstream fix applied on top | `321c3308a16fe4be50cda5dfef1f0c7ae8b5c262`, "load mmc_block after ak_mci" (OpenIPC/firmware#3000) | `upstream.lock`, applied from the clone's own history |
| `openipc/linux` | `4e731eda0651a808ef324747c6942311a3bfca26` | `external/board/configs/ak3918av130_ws03_lite_defconfig` |
| Buildroot | 2024.02.10 | the OpenIPC tree at the pin |

## Steps

```bash
make apply      # = git clone https://github.com/OpenIPC/firmware build/firmware
                #   git -C build/firmware checkout --detach <pin>
                #   scripts/apply_layer.sh build/firmware
make image      # = make -C build/firmware BOARD=ak3918av130_ws03_lite
```

The images land in `build/firmware/output/images/`: `uImage.ak3918av130` and
`rootfs.squashfs.ak3918av130`. `make legal-info` writes Buildroot's licence and source bundle
to `build/firmware/output/legal-info/`.

## What the layer does to the pinned tree

`scripts/apply_layer.sh` refuses unless the checkout is clean and exactly at the pin, then:

1. applies upstream commit `321c3308a` (OpenIPC/firmware#3000; it landed after the pin);
2. applies `patches/firmware/`:
   - `0001` — `load_anyka` asks the board for a sensor module the package does not ship
     (proposed upstream as OpenIPC/firmware#3059, open). Delete it when the pin moves past the merge;
   - `0002` — registers the `ws03-userland` package, its overlay and post-build hook, one
     rootfs exclusion, and BusyBox `fsync`;
   - `0003` — hash files for every download, `ipctool` pinned to a commit, corrected licence
     metadata for `mbedtls-openipc` and `atbm606x-openipc`, and the kernel's licence file;
3. copies `external/`:
   - `external/package/ws03-userland/` → `general/package/ws03-userland/` (the streamer, panel,
     tools, init and claim scripts, both GPL-2.0 sensor drivers, the ISP profiles, licence texts);
   - `external/package/onvif-simple-server/` replaces `general/package/onvif-simple-server/`
     (GPL-3.0 server at a pinned commit, three board patches, corrected `GPL-3.0` metadata);
   - `external/board/ak3918ev300/` → the WS03 kernel config fragments and
     `ws03-kernel-patches/` (the WS03 device tree);
   - `external/board/configs/ak3918av130_ws03_lite_defconfig` → the board profile.

The WS03 device tree was later merged into `openipc/linux` as #338, the SC4336 driver as #357,
and the SD-card module order into `OpenIPC/firmware` as #3000. v1.0.0's kernel pin predates
#338, so the device-tree patch is still carried here. It goes away when the kernel pin moves to
a revision that has it. That move is a new build and needs a new hardware test.

## How the layer was checked

The project built v1.0.0 from a private working branch. Before this repository was published,
the layer was applied with `scripts/apply_layer.sh` to a clean checkout of the pin, and the
result was compared file by file with that branch's tree. Every file matched except:

- `general/package/anyka-osdrv-ak3918av130/post-build-hook.sh`: upstream's #3000 wording of
  one comment and one error message. The module list it writes is identical, and the script is
  not installed in the image;
- 2 files under `ws03-userland/` whose **comments only** were edited: an example MAC address in
  an `S95ws03` comment (now a non-hex placeholder) and two internal commit ids in a unit-test
  comment (`src/ak_rtsp/tests/test_audio_dsp.c`). Line counts are unchanged, so no `__LINE__`
  value moves. Init-script comments are stripped from the image at build time and the unit
  tests are not installed, so **no installed file differs**: the image's
  `/usr/share/licenses/THIRD_PARTY_NOTICES.md` is byte-identical to the copy in
  `external/package/ws03-userland/overlay/`.

`[UNVERIFIED]`: a complete `make image` from a fresh clone on a separate machine has not been run
yet. Build timestamps and paths make byte-identical images unlikely in any case. Compare
behaviour, and the package list in `legal-info/manifest.csv`, rather than image hashes.
