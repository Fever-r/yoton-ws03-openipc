# sensor_sc4336 — GPL-2.0 SmartSens SC4336 driver for the Anyka AK3918AV130

Version 1.0.0. A sensor module for the AV130 ISP (`ak_isp` 1.0.16), reference board Yoton WS03.
Every register value it writes is in this source tree. It reads nothing from a vendor tuning file
and contains nothing from a vendor module. PLAN stage 9-E.

## What it does

One built-in mode: **2304x1296 RAW10 (SBGGR10), 2-lane MIPI CSI-2**, up to 30 fps.

1. `ak_isp` powers the sensor (reset pulse) and starts the stream.
2. The driver writes the GPL init list in `sc4336_regs.h` in order, except its final stream-on.
3. It reads back the output window the list leaves at the sensor defaults (x 0..2567, y 0..1447,
   output 2560x1440, ISP offsets 4,4) and narrows it by 128 columns and 72 rows on each side:
   x 128..2439, y 72..1375, output 2304x1296. The 4-pixel ISP offsets are kept. Both cuts are even,
   so the Bayer order stays BGGR. The new size is read back and checked.
4. It writes the frame length for the requested rate (25 fps if none was asked for), applies
   flip/mirror, then starts streaming.

`AK_SENSOR_SET_INIT` (`0x40085301`): older userspace (the earlier `ak_rtsp`, and possibly Majestic)
sends a tuning file's sensor list here. The driver logs once,
`sc4336: using built-in GPL 2304x1296 init; ignoring userspace init block (N entries)`, and returns 0
so the caller carries on. The list's pointer is never followed and no entry is written. The
`sensor_init_func` callback likewise ignores its `para` argument (`ak_isp` 1.0.16 does not set it).

## Timing

The init list programs the PLL for a 126 MHz pixel clock from a 27 MHz MCLK (openingenic
`sc4336.c:30`, `:979`). `ak_isp` drives MCLK at a fixed 24 MHz, so the pixel clock here is
126 x 24 / 27 = **112 MHz**. This was measured on the WS03 in two ways (VTS 3750 gave 10.67 fps;
VTS 2500 gave 16.0 fps). The line length the list leaves (HTS, `0x320c/0x320d`) reads back 2800.

    vts = 112000000 / (2800 * fps), rounded to nearest
    30 fps -> 1333, 26 -> 1538, 25 -> 1600, 15 -> 2667, 10 -> 4000
    max exposure = vts - 8 lines

`GET_MAX_FPS` = 30. The list's own 1500-line frame runs at 26.7 fps, so 26 was only a policy
clamp, not a measured silicon limit. At 30 fps the frame length is 1333 lines: 37 blanking lines
above the 1296 active rows. `sc4336_set_vts()` clamps only to `[1, 0x7fff]`. There is no
`vts_min`, so 1333 is accepted. The arithmetic ceiling at this pixel clock and HTS, with VTS at
least 1296, is 30.86 fps. Whether the sensor accepts a 1333-line frame is a hardware question.
`GET_MIPI_MHZ` = 560, which is 112 MHz x 10 bit / 2 lanes. That per-lane rate is inferred, not
measured on the wire. `ak_isp` stores the value and does not program the receiver from it.

The driver warns at init if HTS does not read back 2800.

## Flip, mirror, and the 180° `isp_sc2331x` picture

Register `0x3221` is the flip/mirror register. The Rockchip driver (GPL-2.0) defines bit field
`0x60` as flip and `0x06` as mirror. The openingenic init list writes `0x66`, which is both
fields: a 180° sensor orientation relative to a cleared register. That write is not left as the
runtime orientation. `ak_isp` sends `SET_FLIP_MIRROR` once before init (recorded only, because the
list soft-resets) and again after init. `sc4336_apply_flip_mirror()` then sets or clears those two
fields from the request (`FLIP_OFFSET` 0, `MIRROR_OFFSET` 1) and preserves every other bit it read
back.

On 2026-11-29 the public SDK file `isp_sc2331x_mipi_2lane_av130_tri_fsync.conf` produced a picture
rotated 180° relative to stock (the lamp that is bottom-left on stock was top-right). This driver
ignored that file's sensor section, so the output window and the init-list `0x66` write were the
same as on the stock ISP file. The rotation is the donor ISP block's flip/mirror, not a sensor
window change and not a register value copied out of that file.

The clean correction is not a raw write of `0x3221`. On the camera, `ws03ctl set isp.flip 1` and
`ws03ctl set isp.mirror 1` call `ak_rtsp`'s `isp_set_flip_mirror()`. That sends ioctl `0x40044979`
with `{flip, mirror}`. `ak_isp` applies the pair to this register (`SET_FLIP_MIRROR`) and to the
ISP Bayer order in the same call, so a 180° correction does not swap the colour order
(magenta/green). Setting only one of the two is a single-axis flip, which is the wrong correction
for this donor.

## Provenance (all GPL-2.0)

| Part | Source | Licence |
|---|---|---|
| Init list (`sc4336_regs.h`, 130 writes, line numbers kept), HTS register pair, 27 MHz/126 MHz design clock | OpenIPC/openingenic `kernel/sensors/t31/sc4336/sc4336.c`, git blob `3ff90e46`, commit `9da64f3d`, Copyright (C) 2012 Ingenic Semiconductor Co., Ltd. | GPL version 2 (file header; no "or later") |
| Gain split, exposure byte split (`sc4336_ae.h`), flip/mirror bits, exposure margin 8 | rockchip-linux/kernel `drivers/media/i2c/sc4336.c`, Copyright (C) 2020 Rockchip Electronics Co., Ltd. | GPL-2.0 (SPDX) |
| Driver skeleton: I2C/DT probe, reset/pwdn handling, subdev ops, `ak_isp` callback table and ioctl layout, gain-unit conversion | Anyka `sc3332.c` camera driver (AV130 SDK), Copyright anyka | GPL version 2 |
| 2304x1296 window arithmetic, 112 MHz frame-rate arithmetic, `SET_INIT` handling | this driver | GPL-2.0 |

The window registers (`0x3200`-`0x320b`) are named in none of the three sources. Their layout was
established by read-back on the WS03 sensor. The register values written there come from the
arithmetic above, not from any table.

## Build

```
B=<openipc>/output
make -C src/ws03_sensor/sc4336 KSRC=$B/build/linux-custom CROSS=$B/host/bin/arm-openipc-linux-musleabi-
```

`ak_i2c.symvers` tells modpost that `ak_i2c_xfer_in_irqctx` comes from the `ak_i2c` package module.
`CONFIG_MODVERSIONS` is off, so its CRC is 0. In the OpenIPC image the `ws03-userland` package builds
this module against the image's own kernel and installs it as
`/lib/modules/<kver>/anyka/sensor_sc4336.ko`.

## Load

```
insmod ak_isp.ko mipi0_frame_length_monitor=0   # board script does this
insmod sensor_sc4336.ko check_id=1
```

`check_id` (default 1) is the only parameter. With 1 the probe reads `0x3107/0x3108` and fails
unless it gets `0xdc42`.

## Checks

- `checkpatch.pl --strict --file --no-tree`: 0 errors, 0 warnings, 0 checks on `sc4336.c`,
  `sc4336_regs.h`, `sc4336_ae.h` and `sc4336_i2c.h` (Linux 4.4.302-cip94 tree).
- Builds with no warnings, including with `W=1`.
- History: the stage 9-E GPL test builds (0.8.0-gpl1, modes 0/1/2) are recorded in
  the project's private test notes. This version is the notes' mode 1
  (openingenic + crop) made the only mode, with the 112 MHz timing.
