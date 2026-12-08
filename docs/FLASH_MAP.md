# Flash map and manual procedures — Yoton WS03, v1.0.0

The WS03 has one 8 MiB SPI NOR chip (ZB25VQ64 class, 4 KiB erase). This page is the
authoritative layout, the manual flash and restore procedures (Track 1), and the
**installation information** GPLv3 §6 asks for: how to install a modified build on the
shipped, unlocked bootloader.

## 1. Layout

The partition table is baked into the kernel's appended device tree (`mtdparts=` in its
`bootargs`); the vendor U-Boot's own environment is not used and is never written.

| Offset | End | Size | Name | Flags | Written by |
|---|---|---|---|---|---|
| `0x000000` | `0x03FFFF` | 256 KiB | `boot` | read-only | **never** (vendor U-Boot 2019.10) |
| `0x040000` | `0x04FFFF` | 64 KiB | `dtb` | read-only | never by a flash; a restore writes back your own bytes |
| `0x050000` | `0x24FFFF` | 2048 KiB | `kernel` | | flash: `uImage.ak3918av130` |
| `0x250000` | `0x74FFFF` | 5120 KiB | `rootfs` | | flash: `rootfs.squashfs.ak3918av130` |
| `0x750000` | `0x7FFFFF` | 704 KiB | `rootfs_data` | | flash: erased; then the camera's JFFS2 overlay (settings, Wi-Fi, password) |

v1.0.0 images, from the release `manifest.json` (re-check against the files you downloaded;
`sha256sum -c SHA256SUMS.txt` must pass first):

| File | Bytes | Hex length | CRC32 (U-Boot `crc32`) | Flash offset | RAM load |
|---|---|---|---|---|---|
| `uImage.ak3918av130` | 1,689,944 | `0x19c958` | `5ad78591` | `0x50000` | `0x80008000` |
| `rootfs.squashfs.ak3918av130` | 4,055,040 | `0x3de000` | `e8972dc0` | `0x250000` | `0x80500000` |
| `ov13_oipc.img` (RAM test kernel) | 1,689,932 | `0x19c94c` | `dd5942ea` | — | `0x80007FC0` |
| `ov13_oipcrd.gz` (RAM test initrd) | 5,033,373 | `0x4ccd9d` | `a0dff511` | — | `0x80C00000` |
| `ov13_ws03.dtb` (RAM test device tree) | 52,980 | `0xcef4` | `1b798ddb` | — | `0x81300000` |

Hard rules:

- **Never write `0x000000`–`0x03FFFF`.** The bootloader lives there. If it is damaged, only an
  external 3.3 V SPI programmer with the chip off the board recovers the camera; an in-circuit
  clip is not a supported route on this board (it back-powers the camera).
- **Never `saveenv`.** Every `setenv` you type is one-shot on purpose.
- **Never put files named `akv130Lall.bin`, `akv130Lsd.bin` or `akv130Lota.bin` on the card.**
  The vendor bootloader treats them as a signed update and acts on them by itself.
- Use a FAT32 card, MBR partition table, holding only the files of the step you are doing.

## 2. Before anything: your own full backup

At the U-Boot prompt (serial console, 115200 8N1; press `Ctrl-C` while the camera powers up.
The vendor U-Boot may ask for a password, which this project does not publish):

```
mmc rescan
sf probe 0
sf read 0x80008000 0x0 0x800000
crc32 0x80008000 0x800000
fatwrite mmc 0:1 0x80008000 ws03_backup_full.bin 0x800000
fatload mmc 0:1 0x80008000 ws03_backup_full.bin
crc32 0x80008000 0x800000
```

Both `crc32` lines must print the same value. Copy `ws03_backup_full.bin` to your computer
and keep two copies off the card. It must be exactly 8,388,608 bytes, and the CRC32 your
computer computes must equal the one U-Boot printed (for example
`python3 -c "import zlib,sys;print('%08x'%zlib.crc32(open(sys.argv[1],'rb').read()))" ws03_backup_full.bin`).
This file is unique to your camera; never use another camera's backup.

## 3. RAM test — boots v1.0.0 without writing flash

Copy `ov13_oipc.img`, `ov13_oipcrd.gz` and `ov13_ws03.dtb` to the card, then at `=>`:

```
mmc rescan
fatload mmc 0:1 0x80007FC0 ov13_oipc.img
crc32 0x80007FC0 0x19c94c
fatload mmc 0:1 0x80C00000 ov13_oipcrd.gz
crc32 0x80C00000 0x4ccd9d
fatload mmc 0:1 0x81300000 ov13_ws03.dtb
crc32 0x81300000 0xcef4
bootm 0x80007FC0 - 0x81300000
```

The three CRC32 values must be `dd5942ea`, `a0dff511` and `1b798ddb`. The RAM image maps the
whole flash read-only (`mtdparts=spi-nor:8M(all)ro`) and runs from memory. A power cycle
returns to whatever is in flash. Look for a sensor line such as `sc4336: chip id 0xdc42` or
`sc3336: chip id 0xcc41`. Any other chip id: stop, this camera variant is not supported.

## 4. Flash v1.0.0 (Track 1)

Risk: **high**, this writes flash. Only after §2 and §3. Copy `uImage.ak3918av130` and
`rootfs.squashfs.ak3918av130` to the card. At `=>`, one line at a time, checking each CRC32
before the next line:

```
mmc rescan
sf probe 0
fatload mmc 0:1 0x80008000 uImage.ak3918av130
crc32 0x80008000 0x19c958
sf update 0x80008000 0x50000 0x19c958
sf read 0x80008000 0x50000 0x19c958
crc32 0x80008000 0x19c958
fatload mmc 0:1 0x80500000 rootfs.squashfs.ak3918av130
crc32 0x80500000 0x3de000
sf update 0x80500000 0x250000 0x3de000
sf read 0x80500000 0x250000 0x3de000
crc32 0x80500000 0x3de000
sf erase 0x750000 0xb0000
reset
```

Expected CRC32: `5ad78591` for both kernel lines, `e8972dc0` for both rootfs lines. If a
read-back CRC32 is wrong, `fatload` the same file again and repeat that region's `sf update`
once; if it is still wrong, stop and restore (§5). Do not continue to the next region. If you
build your own image, take every length and CRC32 from your own files, never from this table.

This is the command shape the project used to move units from the vendor firmware to OpenIPC
(both sensor variants). The v1.0.0 lengths and CRC32s above come from the release files.

## 5. Restore your backup

Writes `0x40000`–`0x7FFFFF` from your own backup and never touches the bootloader region:

```
mmc rescan
sf probe 0
fatload mmc 0:1 0x80800000 ws03_backup_full.bin
crc32 0x80800000 0x800000
sf update 0x80840000 0x40000 0x7c0000
sf read 0x80840000 0x40000 0x7c0000
crc32 0x80840000 0x7c0000
reset
```

The first `crc32` must equal the value recorded in §2. The last one must equal the CRC32 of
bytes `0x40000`–`0x7FFFFF` of your backup file, which you can compute on your computer first:
`python3 -c "import zlib,sys;d=open(sys.argv[1],'rb').read();print('%08x'%zlib.crc32(d[0x40000:]))" ws03_backup_full.bin`.

`[UNTESTED as written]`: the project's recorded restore drill wrote a pre-cut slice from
`0x50000` (`0x7b0000` bytes). This form writes from `0x40000` so it also covers the factory
device-tree block; that block is never changed by a flash, so its sectors compare equal and
`sf update` skips them.

## 6. Installing a modified build (GPLv3 §6 installation information)

The WS03's bootloader is not locked: it boots any legacy uImage you load, and nothing checks a
signature. To run your own build of this source:

1. **Without writing flash:** build the RAM-test set (kernel with an appended device tree that
   carries a read-only partition map and `rdinit=/init`, a gzip cpio initrd, and the device tree)
   and boot it exactly as in §3, with your own lengths.
2. **On flash, from U-Boot:** write your `uImage.ak3918av130` and `rootfs.squashfs.ak3918av130`
   as in §4, with your own lengths and CRC32s.
3. **On a camera already running this firmware:** copy both images to `/tmp` on the camera and run
   `sysupgrade -z -f --kernel=/tmp/uImage.ak3918av130 --rootfs=/tmp/rootfs.squashfs.ak3918av130`.
   That is the command the project used for the previous-release → v1.0.0 update on both test
   units. The settings overlay was kept.

No key, token or vendor tool is needed for any of the three.
