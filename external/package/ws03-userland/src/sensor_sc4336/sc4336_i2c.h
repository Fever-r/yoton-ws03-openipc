/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ak_i2c_xfer_in_irqctx is exported by package ak_i2c, not by vmlinux.
 * Declaration only. The provider is recorded in ak_i2c.symvers.
 */
#ifndef SC4336_I2C_H
#define SC4336_I2C_H

struct i2c_adapter;
struct i2c_msg;

int ak_i2c_xfer_in_irqctx(struct i2c_adapter *adap, struct i2c_msg *msgs,
			  int num);

#endif
