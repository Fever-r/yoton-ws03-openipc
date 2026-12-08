/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SC3336 2304x1296 2-lane MIPI RAW10 init list, 24 MHz MCLK, 510 Mbps/lane.
 *
 * Copyright (C) 2012 Ingenic Semiconductor Co., Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * Copied in order and unchanged from sc3336_init_regs_2304_1296_30fps_mipi[]
 * (comment "cleaned_0x02_SC3336_MIPI_24Minput_2Lane_10bit_510Mbps_2304x1296_
 * 30fps") in the Ingenic sc3336 driver, sensor_version H20220303a. The
 * SC3336_REG_END terminator is not a write and is not included. The
 * comment on each entry is its line in the source file
 * sc3336.c as fetched from OpenIPC/openingenic (1349 lines, sha256
 * 05bd38571d4dd398...), the GPL-2.0 OpenIPC/openingenic file
 * kernel/sensors/t31/sc3336/sc3336.c. No value in this file comes from a
 * vendor module or a vendor tuning file.
 *
 * The 24 MHz input clock is the AV130's fixed MCLK, so no PLL rescaling
 * applies (compare sc4336, whose table assumes 27 MHz).
 *
 * The first entry (0x0103) is a soft reset. The list writes 0x320e/0x320f
 * (frame length 0x0660 = 1632 lines, 25 fps) and leaves the line length
 * 0x320c/0x320d, the output window, and the flip register 0x3221 at the
 * sensor defaults. sc3336.c replaces the frame length after the list.
 *
 * The last entry (0x0100 = 0x01) starts streaming. sc3336.c skips it while
 * writing the list and writes it after the frame length and orientation.
 */
#ifndef SC3336_REGS_H
#define SC3336_REGS_H

#include <linux/types.h>

struct sc3336_reg {
	u16 addr;
	u8 val;
};

static const struct sc3336_reg sc3336_init_regs[] = {
	{0x0103, 0x01},	/* line 401 */
	{0x36e9, 0x80},	/* line 402 */
	{0x37f9, 0x80},	/* line 403 */
	{0x301f, 0x02},	/* line 404 */
	{0x30b8, 0x33},	/* line 405 */
	{0x320e, 0x06},	/* line 406 */
	{0x320f, 0x60},	/* line 407 */
	{0x3253, 0x10},	/* line 408 */
	{0x325f, 0x20},	/* line 409 */
	{0x3301, 0x04},	/* line 410 */
	{0x3306, 0x50},	/* line 411 */
	{0x330a, 0x00},	/* line 412 */
	{0x330b, 0xd8},	/* line 413 */
	{0x3314, 0x13},	/* line 414 */
	{0x3333, 0x10},	/* line 415 */
	{0x3334, 0x40},	/* line 416 */
	{0x335e, 0x06},	/* line 417 */
	{0x335f, 0x0a},	/* line 418 */
	{0x3364, 0x5e},	/* line 419 */
	{0x337c, 0x02},	/* line 420 */
	{0x337d, 0x0e},	/* line 421 */
	{0x3390, 0x01},	/* line 422 */
	{0x3391, 0x03},	/* line 423 */
	{0x3392, 0x07},	/* line 424 */
	{0x3393, 0x04},	/* line 425 */
	{0x3394, 0x04},	/* line 426 */
	{0x3395, 0x04},	/* line 427 */
	{0x3396, 0x08},	/* line 428 */
	{0x3397, 0x0b},	/* line 429 */
	{0x3398, 0x1f},	/* line 430 */
	{0x3399, 0x04},	/* line 431 */
	{0x339a, 0x0a},	/* line 432 */
	{0x339b, 0x3a},	/* line 433 */
	{0x339c, 0xc4},	/* line 434 */
	{0x33a2, 0x04},	/* line 435 */
	{0x33ac, 0x08},	/* line 436 */
	{0x33ad, 0x1c},	/* line 437 */
	{0x33ae, 0x10},	/* line 438 */
	{0x33af, 0x30},	/* line 439 */
	{0x33b1, 0x80},	/* line 440 */
	{0x33b3, 0x48},	/* line 441 */
	{0x33f9, 0x60},	/* line 442 */
	{0x33fb, 0x74},	/* line 443 */
	{0x33fc, 0x4b},	/* line 444 */
	{0x33fd, 0x5f},	/* line 445 */
	{0x349f, 0x03},	/* line 446 */
	{0x34a6, 0x4b},	/* line 447 */
	{0x34a7, 0x5f},	/* line 448 */
	{0x34a8, 0x20},	/* line 449 */
	{0x34a9, 0x18},	/* line 450 */
	{0x34ab, 0xe8},	/* line 451 */
	{0x34ac, 0x01},	/* line 452 */
	{0x34ad, 0x00},	/* line 453 */
	{0x34f8, 0x5f},	/* line 454 */
	{0x34f9, 0x18},	/* line 455 */
	{0x3630, 0xc0},	/* line 456 */
	{0x3631, 0x84},	/* line 457 */
	{0x3632, 0x64},	/* line 458 */
	{0x3633, 0x32},	/* line 459 */
	{0x363b, 0x03},	/* line 460 */
	{0x363c, 0x08},	/* line 461 */
	{0x3641, 0x38},	/* line 462 */
	{0x3670, 0x4e},	/* line 463 */
	{0x3674, 0xc0},	/* line 464 */
	{0x3675, 0xc0},	/* line 465 */
	{0x3676, 0xc0},	/* line 466 */
	{0x3677, 0x84},	/* line 467 */
	{0x3678, 0x8a},	/* line 468 */
	{0x3679, 0x8c},	/* line 469 */
	{0x367c, 0x48},	/* line 470 */
	{0x367d, 0x49},	/* line 471 */
	{0x367e, 0x4b},	/* line 472 */
	{0x367f, 0x5f},	/* line 473 */
	{0x3690, 0x33},	/* line 474 */
	{0x3691, 0x33},	/* line 475 */
	{0x3692, 0x44},	/* line 476 */
	{0x369c, 0x4b},	/* line 477 */
	{0x369d, 0x5f},	/* line 478 */
	{0x36b0, 0x87},	/* line 479 */
	{0x36b1, 0x90},	/* line 480 */
	{0x36b2, 0xa1},	/* line 481 */
	{0x36b3, 0xd8},	/* line 482 */
	{0x36b4, 0x49},	/* line 483 */
	{0x36b5, 0x4b},	/* line 484 */
	{0x36b6, 0x4f},	/* line 485 */
	{0x36ea, 0x11},	/* line 486 */
	{0x36eb, 0x0d},	/* line 487 */
	{0x36ec, 0x1c},	/* line 488 */
	{0x36ed, 0x26},	/* line 489 */
	{0x370f, 0x01},	/* line 490 */
	{0x3722, 0x09},	/* line 491 */
	{0x3724, 0x41},	/* line 492 */
	{0x3725, 0xc1},	/* line 493 */
	{0x3771, 0x09},	/* line 494 */
	{0x3772, 0x09},	/* line 495 */
	{0x3773, 0x05},	/* line 496 */
	{0x377a, 0x48},	/* line 497 */
	{0x377b, 0x5f},	/* line 498 */
	{0x37fa, 0x11},	/* line 499 */
	{0x37fb, 0x33},	/* line 500 */
	{0x37fc, 0x11},	/* line 501 */
	{0x37fd, 0x08},	/* line 502 */
	{0x3904, 0x04},	/* line 503 */
	{0x3905, 0x8c},	/* line 504 */
	{0x391d, 0x04},	/* line 505 */
	{0x3921, 0x20},	/* line 506 */
	{0x3926, 0x21},	/* line 507 */
	{0x3933, 0x80},	/* line 508 */
	{0x3934, 0x0a},	/* line 509 */
	{0x3935, 0x00},	/* line 510 */
	{0x3936, 0x2a},	/* line 511 */
	{0x3937, 0x6a},	/* line 512 */
	{0x3938, 0x6a},	/* line 513 */
	{0x39dc, 0x02},	/* line 514 */
	{0x3e01, 0x54},	/* line 515 */
	{0x3e02, 0x80},	/* line 516 */
	{0x3e09, 0x00},	/* line 517 */
	{0x440e, 0x02},	/* line 518 */
	{0x4509, 0x20},	/* line 519 */
	{0x5ae0, 0xfe},	/* line 520 */
	{0x5ae1, 0x40},	/* line 521 */
	{0x5ae2, 0x38},	/* line 522 */
	{0x5ae3, 0x30},	/* line 523 */
	{0x5ae4, 0x28},	/* line 524 */
	{0x5ae5, 0x38},	/* line 525 */
	{0x5ae6, 0x30},	/* line 526 */
	{0x5ae7, 0x28},	/* line 527 */
	{0x5ae8, 0x3f},	/* line 528 */
	{0x5ae9, 0x34},	/* line 529 */
	{0x5aea, 0x2c},	/* line 530 */
	{0x5aeb, 0x3f},	/* line 531 */
	{0x5aec, 0x34},	/* line 532 */
	{0x5aed, 0x2c},	/* line 533 */
	{0x36e9, 0x54},	/* line 534 */
	{0x37f9, 0x47},	/* line 535 */
	{0x0100, 0x01},	/* line 536 */
};

#endif
