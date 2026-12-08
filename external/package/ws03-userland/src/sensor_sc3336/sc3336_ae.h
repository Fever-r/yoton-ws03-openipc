/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SC3336 gain and exposure splits.
 *
 * Copyright (C) 2012 Ingenic Semiconductor Co., Ltd.
 *
 * The register values come from sc3336_gain_lut[] in the Ingenic sc3336
 * driver (OpenIPC/openingenic kernel/sensors/t31/sc3336/sc3336.c lines 72-284,
 * 210 entries, 1.00x .. 97.28x). That table lists, per index, the analog
 * gain register 0x3e09, the coarse digital gain 0x3e06 and the fine digital
 * gain 0x3e07. Reading it, the combined gain is
 *
 *	stage(0x3e09) * 2^(0x3e06) * fine(0x3e07) / 128
 *
 * with the seven stages below. Fine is in steps of four, 0x80..0xc0 in
 * the first stage and 0x80..0xfc in all subsequent stages. Choose the
 * greatest table setting not above the request. The stage ratios come
 * from the table's "real gain" comments.
 *
 * Gain unit here is milli-x: 1000 = 1x. The caller converts from the
 * ak_isp unit (256 = 1x).
 *
 * sc3336_exp_bytes() is the integration-time split of sc3336_set_expo() in
 * that file (lines 849-870): bits 15..12 in 0x3e00, 11..4 in 0x3e01, the low
 * four bits in the upper nibble of 0x3e02. The T31 driver compares this
 * code directly against VTS minus eight.
 *
 * No kernel headers, so a host test can include this file.
 */
#ifndef SC3336_AE_H
#define SC3336_AE_H

#define SC3336_GAIN_MIN		1000
#define SC3336_GAIN_MAX		97280	/* last table entry, index 0xd1 */
#define SC3336_EXP_MIN		1

static const unsigned short sc3336_stage_milli[] = {
	1000, 1520, 3040, 6080, 12160, 24320, 48640
};
static const unsigned char sc3336_stage_reg[] = {
	0x00, 0x40, 0x48, 0x49, 0x4b, 0x4f, 0x5f
};
#define SC3336_NSTAGES	7

static inline void sc3336_gain_regs(unsigned int milli,
				    unsigned int *again,
				    unsigned int *dgain,
				    unsigned int *fine)
{
	unsigned int s = 0, i, f;

	if (milli < SC3336_GAIN_MIN)
		milli = SC3336_GAIN_MIN;
	if (milli >= SC3336_GAIN_MAX) {
		*again = sc3336_stage_reg[SC3336_NSTAGES - 1];
		*dgain = 0x01;
		*fine = 0x80;
		return;
	}
	for (i = 0; i < SC3336_NSTAGES; i++)
		if (milli >= sc3336_stage_milli[i])
			s = i;
	f = (milli * 128 / sc3336_stage_milli[s]) & ~3U;
	if (f > (s ? 0xfcU : 0xc0U))
		f = s ? 0xfc : 0xc0;
	*again = sc3336_stage_reg[s];
	*dgain = 0x00;
	*fine = f;
}

static inline void sc3336_exp_bytes(unsigned int exp,
				    unsigned int *h,
				    unsigned int *m,
				    unsigned int *l)
{
	*h = (exp >> 12) & 0x0f;
	*m = (exp >> 4) & 0xff;
	*l = (exp & 0x0f) << 4;
}

#endif
