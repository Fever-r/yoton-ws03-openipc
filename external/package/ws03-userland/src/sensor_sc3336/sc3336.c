/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SmartSens SC3336 sensor driver for the Anyka AK3918AV130 ISP (ak_isp).
 * Reference board: Yoton WS03 (second sensor variant).
 *
 * One built-in mode: 2304x1296 RAW10 over 2-lane MIPI CSI-2, the sensor's
 * native output, 25 fps from the init list, up to 30 fps.
 *
 * Driver skeleton (I2C driver, DT reset/pwdn, subdev ops, the ak_isp
 * callback table) from the Anyka sc3332 camera driver:
 *
 *   sc3332 Camera Driver
 *   Copyright anyka
 *   GNU General Public License version 2.
 *
 * Structure and AV130 glue are this project's SC4336 driver (sc4336.c,
 * GPL-2.0), including its review fixes. Init register list (sc3336_regs.h),
 * the gain table behind sc3336_ae.h, the exposure split, the frame-rate
 * constants (timing clock 1250 x 1632 x 25 = 51 MHz) and the
 * chip-id check come from the Ingenic T31 driver sc3336.c (version
 * H20220303a):
 *
 *   Copyright (C) 2012 Ingenic Semiconductor Co., Ltd.
 *   GNU General Public License version 2.
 *
 * The flip bit (0x3221 bits 6:5) is that driver's; the mirror bits
 * (bits 2:1) are assumed to be as on the SC4336 Rockchip driver
 * (Copyright (C) 2020 Rockchip Electronics Co., Ltd., GPL-2.0) and are
 * [UNVERIFIED] for the SC3336.
 *
 * The frame-rate arithmetic and all AV130 callbacks are this driver's own.
 * No value comes from a vendor tuning file or a vendor module.
 */

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/v4l2-mediabus.h>
#include <linux/videodev2.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mediabus.h>
#include <media/v4l2-subdev.h>

#include "sc3336_ae.h"
#include "sc3336_i2c.h"
#include "sc3336_regs.h"

#define SC3336_VERSION		"1.0.0"

/*
 * sc3332.c: raw pin levels that hold the sensor in reset or power-down.
 * The pins are driven raw, as that driver does, not inverted through gpiod.
 */
#define SENSOR_PWDN_LEVEL	0
#define SENSOR_RESET_LEVEL	0
#define SC3336_GPIO_ABSENT	0xffff

#define SC3336_CHIP_ID		0xcc41
#define SC3336_REG_CHIP_ID	0x3107	/* 0xcc, then 0x41 at 0x3108 */
#define SC3336_REG_CTRL_MODE	0x0100
#define SC3336_MODE_STANDBY	0x00
#define SC3336_MODE_STREAMING	0x01
#define SC3336_REG_HTS		0x320c	/* 16 bit, high byte first */
#define SC3336_REG_VTS		0x320e	/* 16 bit, high byte first */
#define SC3336_REG_EXP_H	0x3e00
#define SC3336_REG_EXP_M	0x3e01
#define SC3336_REG_EXP_L	0x3e02
#define SC3336_REG_DGAIN	0x3e06
#define SC3336_REG_FINE		0x3e07
#define SC3336_REG_AGAIN	0x3e09
#define SC3336_REG_FLIP		0x3221
#define SC3336_VTS_MAX		0x7fff
#define SC3336_EXP_MARGIN	8

/*
 * Output window registers, 16 bit, high byte first: output width and
 * height. The init list leaves them at the sensor defaults, which the
 * Ingenic list relies on for 2304x1296 (its binned 1152x648 list writes
 * 0x3208/0x320a explicitly). sc3336_check_window() reads them back.
 */
#define SC3336_REG_OUT_W	0x3208
#define SC3336_REG_OUT_H	0x320a

/* Native output of the init list, and the one mode this driver offers. */
#define SC3336_OUT_W		2304
#define SC3336_OUT_H		1296

/*
 * Frame timing, from the Ingenic driver: SC3336_SUPPORT_SCLK_RES_300 is
 * 1250 * 1632 * 25 = 51,000,000, and its set_fps reads the line length
 * (0x320c/0x320d) back from the sensor and computes
 *
 *   vts = sclk / hts / fps.
 *
 * The 2304x1296 list does not write 0x320c/0x320d. For vts 1632 (the list's
 * own 0x320e/0x320f = 0x0660) to be 25 fps, the line length must read 1250;
 * that is an inference from the constant, not a measured read-back
 * [UNVERIFIED]. This driver does the same arithmetic with the 51 MHz line
 * clock and 1250 and checks at init if the sensor reports another line
 * length. A mismatch fails init because the advertised FPS and exposure
 * limits would otherwise disagree with the hardware.
 *
 *   vts = 51000000 / (1250 * fps), DIV_ROUND_CLOSEST.
 *   30 fps -> 1360, 25 -> 1632, 15 -> 2720, 2 -> 20400.
 *
 * 1360 is 64 blanking lines above the 1296 active rows. The Ingenic driver
 * advertises 30 fps as its maximum and 2 fps as its minimum
 * (SENSOR_OUTPUT_MAX_FPS / SENSOR_OUTPUT_MIN_FPS). Below 2 fps the rate is
 * rejected here in every path; 1 fps would need 40800 lines.
 */
#define SC3336_SCLK_HZ		51000000
#define SC3336_HTS_DEF		1250
#define SC3336_MIN_FPS		2
#define SC3336_MAX_FPS		30
#define SC3336_DEF_FPS		25

#define SC3336_MCLK_MHZ		24
#define SC3336_MIPI_LANES	2
/*
 * Per-lane rate named by the init list ("510Mbps", also the .clk field of
 * the Ingenic tx-isp MIPI bus). It is the table's own label, not measured
 * on the wire [UNVERIFIED]. Our SC4336 driver, inferred 560 Mbps/lane,
 * streams on this receiver; 510 is lower. ak_isp stores the value; in the
 * SC4336 case it did not program the receiver from it.
 */
#define SC3336_MIPI_MBPS	510

/*
 * ak_isp gain unit: 256 = 1x (sc3332.c). sc3336_gain_regs() takes milli-x
 * (1000 = 1x). The public driver's single gain table reaches 97.28x via
 * the 48.64x stage and 2x coarse gain. It advertises no separate dgain.
 */
#define SC3336_AGAIN_1X		256
#define SC3336_EFFECT_FRAMES	2

/* Id the callbacks report, parallel to sc3332's SENSOR_ID 0x3332. */
#define SC3336_SENSOR_ID	0x3336

/*
 * ak_isp sensor ABI (ak_isp_drv.h in the AV130 SDK): the callback table and
 * the ioctl argument layouts. Restated here: the SDK header pulls in the ISP
 * register map.
 */
struct sc3336_reg_info {
	unsigned short reg_addr;
	unsigned short value;
};

struct sc3336_init_para {
	unsigned short num;
	struct sc3336_reg_info *reg_info;
};

struct sc3336_max_exp {
	int fps;
	int max_exp;
};

enum sc3336_bus_type {
	SC3336_BUS_RAW = 0,
	SC3336_BUS_YUV,
};

struct sc3336_cb {
	int (*sensor_init_func)(void *arg,
				const struct sc3336_init_para *para);
	int (*sensor_read_reg_func)(void *arg, const int reg_addr);
	int (*sensor_write_reg_func)(void *arg, const int reg_addr, int value);
	int (*sensor_read_id_func)(void *arg);
	int (*sensor_update_a_gain_func)(void *arg, const unsigned int a_gain);
	int (*sensor_update_d_gain_func)(void *arg, const unsigned int d_gain);
	int (*sensor_updata_exp_time_func)(void *arg, unsigned int exp_time);
	int (*sensor_timer_func)(void *arg);
	int (*sensor_set_standby_in_func)(void *arg);
	int (*sensor_set_standby_out_func)(void *arg);
	int (*sensor_probe_id_func)(void *arg);
	int (*sensor_get_resolution_func)(void *arg, int *width, int *height);
	int (*sensor_get_mclk_func)(void *arg);
	int (*sensor_get_fps_func)(void *arg);
	int (*sensor_get_valid_coordinate_func)(void *arg, int *x, int *y);
	enum sc3336_bus_type (*sensor_get_bus_type_func)(void *arg);
	int (*sensor_get_parameter_func)(void *arg, int param, void *value);
	int (*sensor_set_power_on_func)(void *arg);
	int (*sensor_set_power_off_func)(void *arg);
	int (*sensor_set_fps_func)(void *arg, const int fps);
	int (*sensor_get_fast_para_func)(void *arg, void *para);
	int (*sensor_event_func)(void *arg, int evt);
	int (*sensor_fsync_func)(void *arg);
	int (*sensor_get_current_rb_rows_func)(void *arg);
	int (*sensor_get_aov_flag_func)(void *arg);
};

struct sc3336_cb_info {
	struct sc3336_cb *cb;
	void *arg;
};

#define AKSENSOR_MAGIC		'S'
#define AK_SENSOR_SET_INIT \
	_IOW(AKSENSOR_MAGIC, 1, struct sc3336_init_para)
#define AK_SENSOR_GET_MAX_EXP \
	_IOWR(AKSENSOR_MAGIC, 0x100, struct sc3336_max_exp)

#define GET_SENSOR_ID		0x300
#define GET_SENSOR_CB		0x301
#define GET_MAX_EXP_FOR_FPS	0x302
#define GET_INTERFACE		0x2000
#define GET_IO_LEVEL		0x2001
#define GET_MIPI_LANES		0x2002
#define GET_MIPI_MHZ		0x2003
#define GET_RESET_GPIO		0x2004
#define GET_PWDN_GPIO		0x2005
#define GET_DUAL_SYNC_MODE	0x200a
#define GET_MAX_FPS		0x200b
#define GET_RAW_BAYER_SEQ	0x200c
#define GET_FLIP_DROP_FRAMES	0x200d
#define GET_REAL_HEIGHT		0x200e
#define GET_PARAM_FIRST		0x2000
#define GET_PARAM_LAST		0x2012
#define SET_ISP_MISC_CB		0x3000
#define SET_FPS_DIRECT		0x3001
#define SET_MASTER		0x3002
#define SET_SLAVER		0x3003
#define SET_FLIP_MIRROR		0x3004
#define SET_INIT_FPS		0x3009

#define MIPI_INTERFACE		1
#define IO_LEVEL_1V8		2
#define RAW_SEQUE_B		1
#define FLIP_OFFSET		0
#define MIRROR_OFFSET		1

struct sc3336_priv {
	struct i2c_client *client;
	struct v4l2_subdev subdev;
	struct sc3336_cb_info cb_info;
	int gpio_reset;
	int gpio_pwdn;
	u8 reg_buf[2];
	u8 val_buf[2];
	int current_fps;
	int req_fps;		/* last rate ak_isp asked for, 0 = none */
	int current_vts;	/* 0 means timing unknown */
	unsigned int target_exp;
	int streaming;
	int flip_mirror;	/* bit 0 flip, bit 1 mirror; 0 = upright */
	bool flip_mirror_set;
	bool init_block_noted;
	spinlock_t lock;	/* serialises runtime register writes: see below */
};

/*
 * v4l2_i2c_subdev_init() stores the subdev in clientdata; recover priv with
 * container_of, as sc3332.c does.
 */
static struct sc3336_priv *to_sc3336(const struct i2c_client *client)
{
	return container_of(i2c_get_clientdata(client), struct sc3336_priv,
			    subdev);
}

static int check_id = 1;
module_param(check_id, int, 0644);
MODULE_PARM_DESC(check_id, "1: read the chip id (0x3107/0x3108 == 0xcc41) and fail on mismatch (default)");

static int sc3336_dt_gpio(struct device_node *np, const char *name,
			  int *gpio, u32 *pin, u32 *flags)
{
	struct of_phandle_args args;
	int ret;

	*gpio = -ENOENT;
	*pin = SC3336_GPIO_ABSENT;
	*flags = 0;

	ret = of_parse_phandle_with_args(np, name, "#gpio-cells", 0, &args);
	if (ret)
		return ret;
	if (!args.args_count) {
		of_node_put(args.np);
		return -EINVAL;
	}
	*pin = args.args[0];
	if (args.args_count > 1)
		*flags = args.args[1];
	of_node_put(args.np);

	if (*pin >= SC3336_GPIO_ABSENT)
		return -ENOENT;

	*gpio = of_get_named_gpio(np, name, 0);
	if (*gpio < 0)
		return *gpio;
	return 0;
}

static void sc3336_power_on(struct sc3336_priv *priv)
{
	if (priv->gpio_reset >= 0) {
		gpio_direction_output(priv->gpio_reset, !SENSOR_RESET_LEVEL);
		msleep(50);
		gpio_direction_output(priv->gpio_reset, SENSOR_RESET_LEVEL);
		msleep(50);
		gpio_direction_output(priv->gpio_reset, !SENSOR_RESET_LEVEL);
		msleep(100);
	}
	if (priv->gpio_pwdn >= 0)
		gpio_direction_output(priv->gpio_pwdn, !SENSOR_PWDN_LEVEL);
}

static void sc3336_power_off(struct sc3336_priv *priv)
{
	if (priv->gpio_pwdn >= 0)
		gpio_direction_output(priv->gpio_pwdn, SENSOR_PWDN_LEVEL);
	if (priv->gpio_reset >= 0)
		gpio_direction_output(priv->gpio_reset, SENSOR_RESET_LEVEL);
}

/* 16-bit chip id read: register address, then two data bytes. */
static int sc3336_read_id(struct i2c_client *client, struct sc3336_priv *priv,
			  u32 *id)
{
	struct i2c_msg msgs[2];
	int ret;

	priv->reg_buf[0] = SC3336_REG_CHIP_ID >> 8;
	priv->reg_buf[1] = SC3336_REG_CHIP_ID & 0xff;
	priv->val_buf[0] = 0;
	priv->val_buf[1] = 0;

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 2;
	msgs[0].buf = priv->reg_buf;

	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = 2;
	msgs[1].buf = priv->val_buf;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;

	*id = ((u32)priv->val_buf[0] << 8) | priv->val_buf[1];
	return 0;
}

/*
 * ak_isp calls the gain and exposure callbacks from interrupt context, so
 * every register access goes through ak_i2c_xfer_in_irqctx().
 */
static int sc3336_write8(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3];
	struct i2c_msg msg;
	int ret;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;
	buf[2] = val;
	msg.addr = client->addr;
	msg.flags = 0;
	msg.len = 3;
	msg.buf = buf;

	ret = ak_i2c_xfer_in_irqctx(client->adapter, &msg, 1);
	if (ret == 1)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int sc3336_read8(struct i2c_client *client, u16 reg, u8 *val)
{
	u8 addr[2];
	u8 data = 0;
	struct i2c_msg msg;
	int ret;

	addr[0] = reg >> 8;
	addr[1] = reg & 0xff;
	msg.addr = client->addr;
	msg.flags = 0;
	msg.len = 2;
	msg.buf = addr;
	ret = ak_i2c_xfer_in_irqctx(client->adapter, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	msg.flags = I2C_M_RD;
	msg.len = 1;
	msg.buf = &data;
	ret = ak_i2c_xfer_in_irqctx(client->adapter, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	*val = data;
	return 0;
}

static int sc3336_read16(struct sc3336_priv *priv, u16 reg, int *val)
{
	u8 hi = 0, lo = 0;
	int ret;

	ret = sc3336_read8(priv->client, reg, &hi);
	if (ret)
		return ret;
	ret = sc3336_read8(priv->client, reg + 1, &lo);
	if (ret)
		return ret;
	*val = (hi << 8) | lo;
	return 0;
}

static int sc3336_write16(struct sc3336_priv *priv, u16 reg, int val)
{
	int ret;

	ret = sc3336_write8(priv->client, reg, (val >> 8) & 0xff);
	if (!ret)
		ret = sc3336_write8(priv->client, reg + 1, val & 0xff);
	return ret;
}

static int sc3336_clamp_fps(int fps)
{
	return min(fps, SC3336_MAX_FPS);
}

/* Rates below SC3336_MIN_FPS are rejected in every set and query path. */
static int sc3336_fps_to_vts(int fps)
{
	if (fps < SC3336_MIN_FPS)
		return -EINVAL;
	fps = sc3336_clamp_fps(fps);
	return DIV_ROUND_CLOSEST(SC3336_SCLK_HZ, SC3336_HTS_DEF * fps);
}

static unsigned int sc3336_max_exp(int vts)
{
	if (vts <= SC3336_EXP_MARGIN)
		return SC3336_EXP_MIN;
	return min(vts - SC3336_EXP_MARGIN, SC3336_VTS_MAX);
}

/*
 * Serialisation
 * -------------
 * ak_isp calls the AE callbacks (update_a_gain, update_d_gain, update_exp)
 * from interrupt context; SET_FPS_DIRECT, SET_FLIP_MIRROR and s_stream arrive
 * from process context. Every register access in this driver goes through
 * ak_i2c_xfer_in_irqctx(), which is written to be callable from both contexts
 * and never sleeps, so a spinlock is enough and the same lock may be taken
 * from either context.
 *
 * Invariant: priv->lock serialises every multi-register transaction and every
 * update of the shadow state that transaction reads or writes (current_vts,
 * target_exp, current_fps, req_fps, flip_mirror, flip_mirror_set,
 * streaming). A sleeping call must never be made while it is held, and the
 * only call made inside it is the I2C helper above. A 16-bit register write is
 * two transfers, so without the lock an IRQ-context gain write could land
 * between the high and low byte of a VTS write (and the exposure clamp would
 * then use a half-updated current_vts).
 *
 * The compound operations (apply_fps, set_flip_mirror) call the __-prefixed
 * helpers, which assume the lock is already held, so it is never taken
 * recursively. Probe, power_on/off and the init-list replay run while the
 * sensor is not streaming (ak_isp's AE loop is stopped), so they take the lock
 * only for the shadow fields, never around the whole list: ~140 transfers with
 * interrupts disabled would stall the system for milliseconds for no gain.
 */

/*
 * Write the frame length. The cached value moves only after a successful
 * write. Either byte may have reached the sensor on failure. Keep the
 * old timing only if readback proves it is intact; a mixed/unreadable
 * value requires reinitialization.
 */
static int __sc3336_set_vts(struct sc3336_priv *priv, int vts)
{
	int actual, ret;

	ret = sc3336_write16(priv, SC3336_REG_VTS, vts);
	if (!ret) {
		priv->current_vts = vts;
		return 0;
	}
	if (sc3336_read16(priv, SC3336_REG_VTS, &actual) ||
	    actual != priv->current_vts)
		priv->current_vts = 0;
	return ret;
}

/*
 * Write an exposure, clamped to the frame of "vts" lines. The caller names
 * the frame: apply_fps passes the NEW frame length before the cache is
 * updated, so a shorter frame never runs with an exposure from the old one.
 */
static int __sc3336_write_exp(struct sc3336_priv *priv, unsigned int exp,
			      int vts)
{
	unsigned int h, m, l, max_exp;
	int ret;

	if (!vts)
		return -EIO;
	max_exp = sc3336_max_exp(vts);
	if (exp < SC3336_EXP_MIN)
		exp = SC3336_EXP_MIN;
	if (exp > max_exp)
		exp = max_exp;

	sc3336_exp_bytes(exp, &h, &m, &l);
	ret = sc3336_write8(priv->client, SC3336_REG_EXP_H, h);
	if (ret)
		return ret;
	ret = sc3336_write8(priv->client, SC3336_REG_EXP_M, m);
	if (ret)
		return ret;
	return sc3336_write8(priv->client, SC3336_REG_EXP_L, l);
}

static int sc3336_apply_fps(struct sc3336_priv *priv, int fps)
{
	unsigned long flags;
	int vts, old_vts, ret;

	vts = sc3336_fps_to_vts(fps);
	if (vts < 0)
		return vts;

	spin_lock_irqsave(&priv->lock, flags);
	old_vts = priv->current_vts;
	if (!old_vts) {
		ret = -EIO;
		goto unlock;
	}
	/* Shorter frame: constrain exposure before it can exceed the new VTS. */
	if (vts < old_vts && priv->target_exp) {
		ret = __sc3336_write_exp(priv, priv->target_exp, vts);
		if (ret)
			goto unlock;
	}
	ret = __sc3336_set_vts(priv, vts);
	if (ret)
		goto unlock;
	priv->current_fps = sc3336_clamp_fps(fps);
	priv->req_fps = priv->current_fps;
	/* The new timing is real even if this exposure write fails. */
	if (vts > old_vts && priv->target_exp)
		ret = __sc3336_write_exp(priv, priv->target_exp, vts);
unlock:
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

/*
 * Flip and mirror, register 0x3221. Flip is bits 6:5 (0x60, the Ingenic
 * sc3336 driver's vflip mask); mirror is bits 2:1 (0x06), taken from the
 * SC4336 Rockchip driver and [UNVERIFIED] for the SC3336 (FLIP_OFFSET 0,
 * MIRROR_OFFSET 1 in the SET_FLIP_MIRROR word). The init list does not
 * write 0x3221, so after its soft reset the register holds the sensor
 * default. sc3336_sen_init() writes an explicit request, including zero,
 * before stream-on and leaves the default alone if nothing was requested.
 * Other bits of 0x3221 are preserved from readback.
 *
 * ak_isp applies a user flip/mirror to this register and to its Bayer
 * order in one SET_FLIP_MIRROR call, so a 180 degree correction does not
 * swap the colour order.
 */
static int __sc3336_apply_flip_mirror(struct sc3336_priv *priv, int enable)
{
	u8 val = 0;
	int ret;

	ret = sc3336_read8(priv->client, SC3336_REG_FLIP, &val);
	if (ret)
		return ret;
	if (enable & BIT(FLIP_OFFSET))
		val |= 0x60;
	else
		val &= ~0x60;
	if (enable & BIT(MIRROR_OFFSET))
		val |= 0x06;
	else
		val &= ~0x06;
	return sc3336_write8(priv->client, SC3336_REG_FLIP, val);
}

/*
 * ak_isp sends SET_FLIP_MIRROR once before the sensor is initialised and
 * again after init. Before init the request is only recorded: the init
 * list starts with a soft reset, so an earlier write would be lost.
 */
static int sc3336_set_flip_mirror(struct sc3336_priv *priv, int enable)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&priv->lock, flags);
	if (priv->streaming)
		ret = __sc3336_apply_flip_mirror(priv, enable);
	if (!ret) {
		priv->flip_mirror = enable;
		priv->flip_mirror_set = true;
	}
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

/*
 * The 2304x1296 list does not write the output size; the sensor default is
 * what the Ingenic list streams. Read it back so a wrong geometry is
 * caught here rather than as CSI errors.
 */
static int sc3336_check_window(struct sc3336_priv *priv)
{
	int w = 0, h = 0;
	int ret;

	ret = sc3336_read16(priv, SC3336_REG_OUT_W, &w);
	if (!ret)
		ret = sc3336_read16(priv, SC3336_REG_OUT_H, &h);
	if (ret) {
		pr_err("sc3336: window read-back failed (%d)\n", ret);
		return ret;
	}
	if (w != SC3336_OUT_W || h != SC3336_OUT_H) {
		pr_err("sc3336: output window reads %dx%d, expected %dx%d\n",
		       w, h, SC3336_OUT_W, SC3336_OUT_H);
		return -ERANGE;
	}
	pr_info("sc3336: output %dx%d\n", w, h);
	return 0;
}

/* Exposure code the init list leaves in 0x3e00..0x3e02 (0 if unset). */
static unsigned int sc3336_init_exp(void)
{
	unsigned int h = 0, m = 0, l = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sc3336_init_regs); i++) {
		switch (sc3336_init_regs[i].addr) {
		case SC3336_REG_EXP_H:
			h = sc3336_init_regs[i].val;
			break;
		case SC3336_REG_EXP_M:
			m = sc3336_init_regs[i].val;
			break;
		case SC3336_REG_EXP_L:
			l = sc3336_init_regs[i].val;
			break;
		}
	}
	return ((h & 0x0f) << 12) | (m << 4) | (l >> 4);
}

/*
 * Write the init list without its stream-on entry, then check the window,
 * set the frame length, and clamp the list's exposure to that frame.
 * Stream-on follows in sc3336_sen_init().
 */
static int sc3336_write_mode(struct sc3336_priv *priv, int fps)
{
	unsigned int i;
	unsigned long flags;
	unsigned int init_exp, max_exp;
	int hts = 0, vts, ret;

	vts = sc3336_fps_to_vts(fps);
	if (vts < 0)
		return vts;

	for (i = 0; i < ARRAY_SIZE(sc3336_init_regs); i++) {
		if (sc3336_init_regs[i].addr == SC3336_REG_CTRL_MODE)
			continue;
		ret = sc3336_write8(priv->client, sc3336_init_regs[i].addr,
				    sc3336_init_regs[i].val);
		if (ret) {
			pr_err("sc3336: reg 0x%04x write failed (%d)\n",
			       sc3336_init_regs[i].addr, ret);
			return ret;
		}
	}

	ret = sc3336_check_window(priv);
	if (ret)
		return ret;

	/* The frame-rate arithmetic assumes the line length derived above. */
	ret = sc3336_read16(priv, SC3336_REG_HTS, &hts);
	if (ret)
		return ret;
	if (hts != SC3336_HTS_DEF) {
		pr_err("sc3336: line length %d, expected %d\n", hts,
		       SC3336_HTS_DEF);
		return -ERANGE;
	}

	/*
	 * The list's exposure (code 0x548 = 1352) fits today's supported
	 * rates, exactly at the limit at 30 fps. Keep the clamp explicit
	 * and track the table exposure until the first AE callback.
	 */
	init_exp = max(sc3336_init_exp(), 1U);
	max_exp = sc3336_max_exp(vts);
	spin_lock_irqsave(&priv->lock, flags);
	ret = __sc3336_set_vts(priv, vts);
	if (!ret && init_exp > max_exp)
		ret = __sc3336_write_exp(priv, init_exp, vts);
	if (!ret) {
		priv->current_fps = sc3336_clamp_fps(fps);
		priv->target_exp = min(init_exp, max_exp);
	} else {
		priv->current_vts = 0;
	}
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

/*
 * ak_isp calls this with no init list (para is not set by ak_isp 1.0.16),
 * so para is never read: the sensor always runs from the built-in list.
 */
static int sc3336_sen_init(void *arg, const struct sc3336_init_para *para)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int fps, ret;

	spin_lock_irqsave(&priv->lock, flags);
	fps = priv->req_fps ? priv->req_fps : SC3336_DEF_FPS;
	priv->streaming = 0;
	priv->current_vts = 0;
	spin_unlock_irqrestore(&priv->lock, flags);
	ret = sc3336_write_mode(priv, fps);
	if (ret)
		return ret;

	spin_lock_irqsave(&priv->lock, flags);
	if (priv->flip_mirror_set) {
		ret = __sc3336_apply_flip_mirror(priv, priv->flip_mirror);
		if (ret)
			goto unlock;
	}
	ret = sc3336_write8(priv->client, SC3336_REG_CTRL_MODE,
			    SC3336_MODE_STREAMING);
	if (!ret)
		priv->streaming = 1;
unlock:
	if (ret)
		priv->current_vts = 0;
	spin_unlock_irqrestore(&priv->lock, flags);
	if (ret)
		return ret;
	pr_info("sc3336: streaming %dx%d, vts %d (%d fps)\n",
		SC3336_OUT_W, SC3336_OUT_H, priv->current_vts,
		priv->current_fps);
	return 0;
}

static int sc3336_sen_read_reg(void *arg, const int reg_addr)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	u8 val = 0;
	int ret;

	/* read8 is two transfers (address, then data); no AE write may land between. */
	spin_lock_irqsave(&priv->lock, flags);
	ret = sc3336_read8(priv->client, reg_addr, &val);
	spin_unlock_irqrestore(&priv->lock, flags);
	if (ret)
		return ret;
	return val;
}

static int sc3336_sen_write_reg(void *arg, const int reg_addr, int value)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&priv->lock, flags);
	ret = sc3336_write8(priv->client, reg_addr, value & 0xff);
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

static int sc3336_sen_read_id(void *arg)
{
	return SC3336_SENSOR_ID;
}

static int sc3336_sen_update_a_gain(void *arg, const unsigned int a_gain)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	unsigned int milli, again, dgain, fine;
	int ret;

	/* Clamp before conversion so even a UINT_MAX request cannot wrap. */
	milli = min(a_gain, SC3336_AGAIN_1X * 98U) * 1000 / SC3336_AGAIN_1X;
	sc3336_gain_regs(milli, &again, &dgain, &fine);

	spin_lock_irqsave(&priv->lock, flags);
	ret = sc3336_write8(priv->client, SC3336_REG_AGAIN, again);
	if (!ret)
		ret = sc3336_write8(priv->client, SC3336_REG_DGAIN, dgain);
	if (!ret)
		ret = sc3336_write8(priv->client, SC3336_REG_FINE, fine);
	spin_unlock_irqrestore(&priv->lock, flags);
	if (ret)
		return ret;
	return SC3336_EFFECT_FRAMES;
}

static int sc3336_sen_update_d_gain(void *arg, const unsigned int d_gain)
{
	/* The T31 mode's combined gain table has no separate dgain range. */
	return SC3336_EFFECT_FRAMES;
}

static int sc3336_sen_update_exp(void *arg, unsigned int exp_time)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&priv->lock, flags);
	ret = __sc3336_write_exp(priv, exp_time, priv->current_vts);
	if (!ret)
		priv->target_exp = max(exp_time, 1U);
	spin_unlock_irqrestore(&priv->lock, flags);
	if (ret)
		return ret;
	return SC3336_EFFECT_FRAMES;
}

static int sc3336_sen_timer(void *arg)
{
	return 0;
}

static int sc3336_sen_standby_in(void *arg)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&priv->lock, flags);
	ret = sc3336_write8(priv->client, SC3336_REG_CTRL_MODE,
			    SC3336_MODE_STANDBY);
	if (!ret)
		priv->streaming = 0;
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

static int sc3336_sen_standby_out(void *arg)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&priv->lock, flags);
	ret = priv->current_vts ?
		sc3336_write8(priv->client, SC3336_REG_CTRL_MODE,
			      SC3336_MODE_STREAMING) : -EIO;
	if (!ret)
		priv->streaming = 1;
	spin_unlock_irqrestore(&priv->lock, flags);
	return ret;
}

static int sc3336_sen_probe_id(void *arg)
{
	struct sc3336_priv *priv = arg;
	u32 id = 0;
	int ret;

	ret = sc3336_read_id(priv->client, priv, &id);
	if (ret || id != SC3336_CHIP_ID)
		return 0;
	return SC3336_SENSOR_ID;
}

static int sc3336_sen_get_resolution(void *arg, int *width, int *height)
{
	*width = SC3336_OUT_W;
	*height = SC3336_OUT_H;
	return 0;
}

static int sc3336_sen_get_mclk(void *arg)
{
	return SC3336_MCLK_MHZ;
}

static int sc3336_sen_get_fps(void *arg)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;
	int fps;

	spin_lock_irqsave(&priv->lock, flags);
	fps = priv->current_vts ? priv->current_fps : -EIO;
	spin_unlock_irqrestore(&priv->lock, flags);
	return fps;
}

/* The sensor outputs exactly the ISP frame: no offset inside it. */
static int sc3336_sen_get_coord(void *arg, int *x, int *y)
{
	*x = 0;
	*y = 0;
	return 0;
}

static enum sc3336_bus_type sc3336_sen_get_bus(void *arg)
{
	return SC3336_BUS_RAW;
}

static int sc3336_sen_get_parameter(void *arg, int param, void *value)
{
	struct sc3336_priv *priv = arg;
	int *out = value;

	switch (param) {
	case GET_INTERFACE:
		*out = MIPI_INTERFACE;
		break;
	case GET_IO_LEVEL:
		*out = IO_LEVEL_1V8;
		break;
	case GET_MIPI_LANES:
		*out = SC3336_MIPI_LANES;
		break;
	case GET_MIPI_MHZ:
		/* The name says MHz; sc3332 reports Mbps per lane here. */
		*out = SC3336_MIPI_MBPS;
		break;
	case GET_RESET_GPIO:
		*out = priv->gpio_reset;
		break;
	case GET_PWDN_GPIO:
		*out = priv->gpio_pwdn >= 0 ? priv->gpio_pwdn : -1;
		break;
	case GET_MAX_FPS:
		*out = SC3336_MAX_FPS;
		break;
	case GET_DUAL_SYNC_MODE:
		*out = 0;
		break;
	case GET_RAW_BAYER_SEQ:
		/*
		 * SBGGR10 at the default orientation (Ingenic T31).
		 * ak_isp order: R 0, B 1, Gr 2, Gb 3.
		 */
		*out = RAW_SEQUE_B;
		break;
	case GET_FLIP_DROP_FRAMES:
		*out = 0;
		break;
	case GET_REAL_HEIGHT:
		*out = SC3336_OUT_H;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int sc3336_sen_power_on(void *arg)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;

	sc3336_power_on(priv);
	spin_lock_irqsave(&priv->lock, flags);
	priv->target_exp = 0;
	priv->streaming = 0;
	spin_unlock_irqrestore(&priv->lock, flags);
	return 0;
}

/*
 * pwdn and reset go to their asserting levels, as in sc3332.c. The sensor
 * does not answer on I2C until the next power-on, which ak_isp calls before
 * every init.
 */
static int sc3336_sen_power_off(void *arg)
{
	struct sc3336_priv *priv = arg;
	unsigned long flags;

	sc3336_power_off(priv);
	spin_lock_irqsave(&priv->lock, flags);
	priv->streaming = 0;
	priv->current_vts = 0;
	spin_unlock_irqrestore(&priv->lock, flags);
	return 0;
}

static int sc3336_sen_set_fps(void *arg, const int fps)
{
	return sc3336_apply_fps(arg, fps);
}

/* No fast-AE, AOV or frame-sync support. */
static int sc3336_sen_fast_para(void *arg, void *para)
{
	return -EINVAL;
}

static int sc3336_sen_event(void *arg, int evt)
{
	return 0;
}

static int sc3336_sen_fsync(void *arg)
{
	return 0;
}

static int sc3336_sen_rb_rows(void *arg)
{
	return 0;
}

static int sc3336_sen_aov_flag(void *arg)
{
	return 0;
}

static struct sc3336_cb sc3336_cb = {
	.sensor_init_func = sc3336_sen_init,
	.sensor_read_reg_func = sc3336_sen_read_reg,
	.sensor_write_reg_func = sc3336_sen_write_reg,
	.sensor_read_id_func = sc3336_sen_read_id,
	.sensor_update_a_gain_func = sc3336_sen_update_a_gain,
	.sensor_update_d_gain_func = sc3336_sen_update_d_gain,
	.sensor_updata_exp_time_func = sc3336_sen_update_exp,
	.sensor_timer_func = sc3336_sen_timer,
	.sensor_set_standby_in_func = sc3336_sen_standby_in,
	.sensor_set_standby_out_func = sc3336_sen_standby_out,
	.sensor_probe_id_func = sc3336_sen_probe_id,
	.sensor_get_resolution_func = sc3336_sen_get_resolution,
	.sensor_get_mclk_func = sc3336_sen_get_mclk,
	.sensor_get_fps_func = sc3336_sen_get_fps,
	.sensor_get_valid_coordinate_func = sc3336_sen_get_coord,
	.sensor_get_bus_type_func = sc3336_sen_get_bus,
	.sensor_get_parameter_func = sc3336_sen_get_parameter,
	.sensor_set_power_on_func = sc3336_sen_power_on,
	.sensor_set_power_off_func = sc3336_sen_power_off,
	.sensor_set_fps_func = sc3336_sen_set_fps,
	.sensor_get_fast_para_func = sc3336_sen_fast_para,
	.sensor_event_func = sc3336_sen_event,
	.sensor_fsync_func = sc3336_sen_fsync,
	.sensor_get_current_rb_rows_func = sc3336_sen_rb_rows,
	.sensor_get_aov_flag_func = sc3336_sen_aov_flag,
};

static long sc3336_core_ioctl(struct v4l2_subdev *sd, unsigned int cmd,
			      void *arg)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct sc3336_priv *priv = to_sc3336(client);

	switch (cmd) {
	case AK_SENSOR_SET_INIT: {
		/*
		 * Older userspace sends the init list of a vendor tuning
		 * file here. The list is never read or written: only its
		 * entry count, part of the ioctl argument itself, is logged.
		 * Returning 0 lets that userspace carry on.
		 */
		const struct sc3336_init_para *para = arg;

		if (!priv->init_block_noted) {
			pr_info("sc3336: using built-in GPL %dx%d init; ignoring userspace init block (%u entries)\n",
				SC3336_OUT_W, SC3336_OUT_H, para->num);
			priv->init_block_noted = true;
		}
		return 0;
	}
	case AK_SENSOR_GET_MAX_EXP: {
		struct sc3336_max_exp *exp = arg;
		int vts = sc3336_fps_to_vts(exp->fps);

		if (vts < 0)
			return vts;
		exp->max_exp = sc3336_max_exp(vts);
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static int sc3336_core_g_ctrl(struct v4l2_subdev *sd, struct v4l2_control *ctrl)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct sc3336_priv *priv = to_sc3336(client);
	int vts;

	/*
	 * ak_isp asks for some 0x2000-group values here rather than through
	 * the callback table; both paths give the same answer.
	 */
	if (ctrl->id >= GET_PARAM_FIRST && ctrl->id <= GET_PARAM_LAST) {
		int val = 0;
		int ret = sc3336_sen_get_parameter(priv, ctrl->id, &val);

		if (!ret)
			ctrl->value = val;
		return ret;
	}

	switch (ctrl->id) {
	case GET_SENSOR_ID:
		ctrl->value = SC3336_SENSOR_ID;
		return 0;
	case GET_SENSOR_CB:
		/* ak_isp takes the callback table address as a 32-bit value. */
		ctrl->value = (int)(unsigned long)&priv->cb_info;
		return 0;
	case GET_MAX_EXP_FOR_FPS:
		vts = sc3336_fps_to_vts(ctrl->value);
		if (vts < 0)
			return vts;
		ctrl->value = sc3336_max_exp(vts);
		return 0;
	default:
		break;
	}
	pr_err("sc3336: g_ctrl 0x%x not supported\n", ctrl->id);
	return -EINVAL;
}

static int sc3336_core_s_ctrl(struct v4l2_subdev *sd, struct v4l2_control *ctrl)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct sc3336_priv *priv = to_sc3336(client);
	unsigned long flags;

	switch (ctrl->id) {
	case SET_FPS_DIRECT:
		return sc3336_apply_fps(priv, ctrl->value);
	case SET_FLIP_MIRROR:
		return sc3336_set_flip_mirror(priv, ctrl->value);
	case SET_ISP_MISC_CB:
	case SET_MASTER:
	case SET_SLAVER:
		/* One sensor, no ISP misc callback: nothing to do. */
		return 0;
	case SET_INIT_FPS:
		/* Rate for the next init, applied by sc3336_sen_init(). */
		if (ctrl->value < SC3336_MIN_FPS)
			return -EINVAL;
		spin_lock_irqsave(&priv->lock, flags);
		priv->req_fps = sc3336_clamp_fps(ctrl->value);
		spin_unlock_irqrestore(&priv->lock, flags);
		return 0;
	default:
		break;
	}
	pr_err("sc3336: s_ctrl 0x%x not supported\n", ctrl->id);
	return -EINVAL;
}

static int sc3336_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct sc3336_priv *priv = to_sc3336(client);

	if (enable)
		return sc3336_sen_init(priv, NULL);
	return sc3336_sen_standby_in(priv);
}

/*
 * ak_isp clamps every crop request against cropcap.bounds and reads the
 * frame size from g_crop. Both report the whole sensor output.
 */
static int sc3336_cropcap(struct v4l2_subdev *sd, struct v4l2_cropcap *a)
{
	a->bounds.left = 0;
	a->bounds.top = 0;
	a->bounds.width = SC3336_OUT_W;
	a->bounds.height = SC3336_OUT_H;
	a->defrect = a->bounds;
	a->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	a->pixelaspect.numerator = 1;
	a->pixelaspect.denominator = 1;
	return 0;
}

static int sc3336_g_crop(struct v4l2_subdev *sd, struct v4l2_crop *a)
{
	a->c.left = 0;
	a->c.top = 0;
	a->c.width = SC3336_OUT_W;
	a->c.height = SC3336_OUT_H;
	a->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	return 0;
}

/* The crop is a window of the ISP input: no sensor register changes. */
static int sc3336_s_crop(struct v4l2_subdev *sd, const struct v4l2_crop *a)
{
	if (a->c.width <= 0 || a->c.height <= 0)
		return -EINVAL;
	return 0;
}

static int sc3336_g_mbus_config(struct v4l2_subdev *sd,
				struct v4l2_mbus_config *cfg)
{
	cfg->type = V4L2_MBUS_CSI2;
	cfg->flags = V4L2_MBUS_CSI2_2_LANE | V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}

static struct v4l2_subdev_core_ops sc3336_core_ops = {
	.g_ctrl = sc3336_core_g_ctrl,
	.s_ctrl = sc3336_core_s_ctrl,
	.ioctl = sc3336_core_ioctl,
};

static struct v4l2_subdev_video_ops sc3336_video_ops = {
	.s_stream = sc3336_s_stream,
	.cropcap = sc3336_cropcap,
	.g_crop = sc3336_g_crop,
	.s_crop = sc3336_s_crop,
	.g_mbus_config = sc3336_g_mbus_config,
};

static int sc3336_get_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_pad_config *cfg,
			  struct v4l2_subdev_format *format)
{
	struct v4l2_mbus_framefmt *mf = &format->format;

	if (format->pad)
		return -EINVAL;
	mf->width = SC3336_OUT_W;
	mf->height = SC3336_OUT_H;
	mf->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	mf->field = V4L2_FIELD_NONE;
	mf->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static const struct v4l2_subdev_pad_ops sc3336_pad_ops = {
	.get_fmt = sc3336_get_fmt,
};

static struct v4l2_subdev_ops sc3336_subdev_ops = {
	.core = &sc3336_core_ops,
	.video = &sc3336_video_ops,
	.pad = &sc3336_pad_ops,
};

/* /sys/sensor_sys/{sensor_id,sensor_if}, as the Anyka sensor drivers have. */
static struct kobject *sensor_sys_obj;

static ssize_t sensor_id_show(struct kobject *kobj, struct kobj_attribute *attr,
			      char *buf)
{
	return sprintf(buf, "0x%x\n", SC3336_SENSOR_ID);
}

static ssize_t sensor_if_show(struct kobject *kobj, struct kobj_attribute *attr,
			      char *buf)
{
	return sprintf(buf, "mipi2\n");
}

static struct kobj_attribute sensor_id_attr = __ATTR_RO(sensor_id);
static struct kobj_attribute sensor_if_attr = __ATTR_RO(sensor_if);

static struct attribute *sensor_sys_attrs[] = {
	&sensor_id_attr.attr,
	&sensor_if_attr.attr,
	NULL,
};

static const struct attribute_group sensor_sys_group = {
	.attrs = sensor_sys_attrs,
};

static int sensor_sys_init(void)
{
	int ret;

	if (sensor_sys_obj)
		return 0;
	sensor_sys_obj = kobject_create_and_add("sensor_sys", NULL);
	if (!sensor_sys_obj)
		return -ENOMEM;
	ret = sysfs_create_group(sensor_sys_obj, &sensor_sys_group);
	if (ret) {
		kobject_put(sensor_sys_obj);
		sensor_sys_obj = NULL;
	}
	return ret;
}

static void sensor_sys_exit(void)
{
	if (!sensor_sys_obj)
		return;
	sysfs_remove_group(sensor_sys_obj, &sensor_sys_group);
	kobject_put(sensor_sys_obj);
	sensor_sys_obj = NULL;
}

static int sc3336_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct sc3336_priv *priv;
	struct device_node *np = client->dev.of_node;
	u32 pin = SC3336_GPIO_ABSENT;
	u32 flags = 0;
	u32 chip_id = 0;
	int gpio;
	int ret;

	BUILD_BUG_ON(sizeof(struct sc3336_init_para) != 8);

	if (!np) {
		pr_err("sc3336: no of_node\n");
		return -EINVAL;
	}

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->gpio_reset = -ENOENT;
	priv->gpio_pwdn = -ENOENT;
	priv->current_fps = SC3336_DEF_FPS;
	priv->current_vts = sc3336_fps_to_vts(SC3336_DEF_FPS);
	priv->client = client;
	priv->cb_info.cb = &sc3336_cb;
	priv->cb_info.arg = priv;
	spin_lock_init(&priv->lock);

	ret = sc3336_dt_gpio(np, "reset-gpio", &gpio, &pin, &flags);
	if (!ret) {
		ret = devm_gpio_request(&client->dev, gpio, "sensor-reset");
		if (ret) {
			pr_err("sc3336: reset gpio %d request failed (%d)\n",
			       gpio, ret);
			return ret;
		}
		priv->gpio_reset = gpio;
		pr_info("sc3336: reset-gpio %d (dt pin 0x%x flags 0x%x)\n",
			gpio, pin, flags);
	} else {
		pr_info("sc3336: reset-gpio absent (%d)\n", ret);
	}

	ret = sc3336_dt_gpio(np, "pwdn-gpio", &gpio, &pin, &flags);
	if (!ret) {
		ret = devm_gpio_request(&client->dev, gpio, "sensor-pwdn");
		if (ret) {
			pr_err("sc3336: pwdn gpio %d request failed (%d)\n",
			       gpio, ret);
			return ret;
		}
		priv->gpio_pwdn = gpio;
		pr_info("sc3336: pwdn-gpio %d (dt pin 0x%x flags 0x%x)\n",
			gpio, pin, flags);
	} else {
		pr_info("sc3336: pwdn-gpio absent (dt pin 0x%x)\n", pin);
	}

	sc3336_power_on(priv);

	if (check_id) {
		ret = sc3336_read_id(client, priv, &chip_id);
		if (ret) {
			pr_err("sc3336: chip id read failed (%d)\n", ret);
			sc3336_power_off(priv);
			return ret;
		}
		pr_info("sc3336: chip id 0x%04x at i2c-%d addr 0x%02x\n",
			chip_id, client->adapter->nr, client->addr);
		if (chip_id != SC3336_CHIP_ID) {
			pr_err("sc3336: chip id 0x%04x, expected 0x%04x\n",
			       chip_id, SC3336_CHIP_ID);
			sc3336_power_off(priv);
			return -ENODEV;
		}
	} else {
		pr_info("sc3336: check_id=0, chip id not read\n");
	}

	v4l2_i2c_subdev_init(&priv->subdev, client, &sc3336_subdev_ops);
	priv->subdev.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ret = v4l2_async_register_subdev(&priv->subdev);
	if (ret) {
		pr_err("sc3336: v4l2_async_register_subdev failed (%d)\n", ret);
		sc3336_power_off(priv);
		return ret;
	}

	ret = sensor_sys_init();
	if (ret)
		pr_err("sc3336: sensor_sys_init failed (%d)\n", ret);

	pr_info("sc3336: %s: %dx%d, %d fps max, nominal timing clock %d Hz\n",
		SC3336_VERSION, SC3336_OUT_W, SC3336_OUT_H, SC3336_MAX_FPS,
		SC3336_SCLK_HZ);
	return 0;
}

static int sc3336_remove(struct i2c_client *client)
{
	struct sc3336_priv *priv = to_sc3336(client);

	/* v4l2_async_unregister_subdev() unregisters the device too. */
	v4l2_async_unregister_subdev(&priv->subdev);
	sc3336_power_off(priv);
	sensor_sys_exit();
	return 0;
}

static const struct i2c_device_id sc3336_id[] = {
	{ "sc3336", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sc3336_id);

static const struct of_device_id sc3336_of_match[] = {
	/* The AV130 board trees name the sensor node this way. */
	{ .compatible = "anyka,sensor0" },
	{ }
};
/* Shared with SC4336: match at bind time, not via OF autoload. */

static struct i2c_driver sc3336_i2c_driver = {
	.driver = {
		.name = "sc3336",
		.of_match_table = of_match_ptr(sc3336_of_match),
	},
	.probe = sc3336_probe,
	.remove = sc3336_remove,
	.id_table = sc3336_id,
};

module_i2c_driver(sc3336_i2c_driver);

MODULE_DESCRIPTION("SmartSens SC3336 sensor driver for the Anyka AK3918AV130 ISP");
MODULE_AUTHOR("Anyka Microelectronic");
MODULE_AUTHOR("Ingenic Semiconductor Co., Ltd.");
MODULE_AUTHOR("Rockchip Electronics Co., Ltd.");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(SC3336_VERSION);
