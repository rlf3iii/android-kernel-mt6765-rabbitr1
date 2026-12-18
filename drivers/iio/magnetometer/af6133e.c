// SPDX-License-Identifier: GPL-2.0-only
/*
 * Voltafield AF6133E 3-axis magnetometer (EXPERIMENTAL, register map unverified)
 *
 * The Samsung SM-T220 runs this chip behind the MediaTek SCP sensor hub, so no
 * kernel driver source exists in the GPL release, and no datasheet could be
 * obtained.  The register layout below is the one of the sibling AF8133J
 * (drivers/iio/magnetometer/af8133j.c), which is the same vendor's nearest
 * documented part.  It is NOT confirmed for the AF6133E.
 *
 * To avoid writing guessed values to an unknown chip, the driver only reads at
 * probe (it logs registers 0x00..0x1f so the real map can be recovered) and
 * stops there, unless the module is loaded with "experimental=1".
 *
 * Test:  dmesg | grep af6133e
 *        echo 1 > /sys/module/af6133e/parameters/experimental  (before probe:
 *        use af6133e.experimental=1 on the kernel command line or unbind/bind)
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>

#define AF6133E_REG_PCODE	0x00
#define AF6133E_PCODE		0x68	/* as read from the tablet, I2C1 0x0c */
#define AF6133E_REG_STATUS	0x02
#define AF6133E_REG_STATUS_ACQ	BIT(0)
#define AF6133E_REG_OUT		0x03	/* 3 x 16 bit little endian: X, Y, Z */
#define AF6133E_REG_STATE	0x0a
#define AF6133E_STATE_STBY	0x00
#define AF6133E_STATE_WORK	0x01
#define AF6133E_REG_RANGE	0x0b
#define AF6133E_RANGE_12G	0x34
#define AF6133E_REG_SWR		0x11
#define AF6133E_SWR_PERFORM	0x81

static bool experimental;
module_param(experimental, bool, 0444);
MODULE_PARM_DESC(experimental, "Drive the chip with the AF8133J register sequence (unverified)");

struct af6133e {
	struct regmap *regmap;
	struct mutex lock;
};

static int af6133e_measure(struct af6133e *d, __le16 buf[3])
{
	unsigned int val;
	int ret;

	ret = regmap_write(d->regmap, AF6133E_REG_STATE, AF6133E_STATE_WORK);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(d->regmap, AF6133E_REG_STATUS, val,
				       val & AF6133E_REG_STATUS_ACQ, 1000, 100000);
	if (!ret)
		ret = regmap_bulk_read(d->regmap, AF6133E_REG_OUT, buf, 6);
	regmap_write(d->regmap, AF6133E_REG_STATE, AF6133E_STATE_STBY);
	return ret;
}

static int af6133e_read_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			    int *val, int *val2, long mask)
{
	struct af6133e *d = iio_priv(indio);
	__le16 buf[3];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&d->lock);
		ret = af6133e_measure(d, buf);
		mutex_unlock(&d->lock);
		if (ret)
			return ret;
		*val = (s16)le16_to_cpu(buf[ch->scan_index]);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		/* AF8133J 12 G range: 1/1000 gauss per LSB (unverified) */
		*val = 0;
		*val2 = 1000;
		return IIO_VAL_FRACTIONAL;
	}
	return -EINVAL;
}

static const struct iio_info af6133e_info = {
	.read_raw = af6133e_read_raw,
};

#define AF6133E_CHAN(_i, _ax) {						\
	.type = IIO_MAGN,						\
	.modified = 1,							\
	.channel2 = IIO_MOD_##_ax,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.scan_index = _i,						\
}

static const struct iio_chan_spec af6133e_channels[] = {
	AF6133E_CHAN(0, X), AF6133E_CHAN(1, Y), AF6133E_CHAN(2, Z),
};

static const struct regmap_config af6133e_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x1f,
};

static int af6133e_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio;
	struct af6133e *d;
	unsigned int v, i;
	char line[3 * 32 + 1];
	int ret, n = 0;

	indio = devm_iio_device_alloc(dev, sizeof(*d));
	if (!indio)
		return -ENOMEM;
	d = iio_priv(indio);
	mutex_init(&d->lock);

	d->regmap = devm_regmap_init_i2c(client, &af6133e_regmap);
	if (IS_ERR(d->regmap))
		return PTR_ERR(d->regmap);

	for (i = 0; i < 0x20; i++) {
		ret = regmap_read(d->regmap, i, &v);
		if (ret)
			return dev_err_probe(dev, ret, "no answer at register 0x%02x\n", i);
		n += scnprintf(line + n, sizeof(line) - n, "%02x ", v);
	}
	dev_info(dev, "registers 0x00..0x1f: %s\n", line);
	if (n >= 3 && sscanf(line, "%x", &v) == 1 && v != AF6133E_PCODE)
		dev_warn(dev, "reg 0x00 = 0x%02x, expected 0x%02x\n", v, AF6133E_PCODE);

	if (!experimental) {
		dev_info(dev, "register map unverified: not driving the chip (af6133e.experimental=1 to try)\n");
		return 0;
	}

	regmap_write(d->regmap, AF6133E_REG_SWR, AF6133E_SWR_PERFORM);
	usleep_range(1000, 2000);
	regmap_write(d->regmap, AF6133E_REG_RANGE, AF6133E_RANGE_12G);

	indio->name = "af6133e";
	indio->info = &af6133e_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = af6133e_channels;
	indio->num_channels = ARRAY_SIZE(af6133e_channels);
	return devm_iio_device_register(dev, indio);
}

static const struct of_device_id af6133e_of_match[] = {
	{ .compatible = "voltafield,af6133e" },
	{ }
};
MODULE_DEVICE_TABLE(of, af6133e_of_match);

static const struct i2c_device_id af6133e_id[] = {
	{ "af6133e" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, af6133e_id);

static struct i2c_driver af6133e_driver = {
	.driver = {
		.name = "af6133e",
		.of_match_table = af6133e_of_match,
	},
	.probe = af6133e_probe,
	.id_table = af6133e_id,
};
module_i2c_driver(af6133e_driver);

MODULE_DESCRIPTION("Voltafield AF6133E magnetometer (experimental)");
MODULE_LICENSE("GPL");
