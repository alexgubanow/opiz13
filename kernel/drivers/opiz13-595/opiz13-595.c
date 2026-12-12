// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-595: the OPiZ13 face board's 74AHCT595 as a gpiochip, and the path
 * to the WS2816B LED chain behind its Q7S.
 *
 * The 595 sits on SPI1 chip select 0 of an Orange Pi Zero 2. CS0 is not
 * routed to any pin, so two plain GPIOs do the work a chip select would:
 *
 *   gate  PC6 (header 11) -> 595 MR#, 10k to GND: low holds the shift register
 *         cleared, so OLED traffic on CS1 (same clock and data lines) never
 *         gets in, and Q7S stays low.
 *   latch PC15 (header 16) -> 595 STCP: copies the shift register to Q0-Q7.
 *
 * Outputs (hardware/PINOUT.md): Q1 E18 power, Q3 BMP280 power, Q4 CCS811
 * power; Q0, Q5-Q7 unused; Q2 cut (bodge 1). The module supplies are switched
 * from the face board's 3V3 rail. Q7S feeds the LED chain (bodge 2).
 *
 * One write, whatever it carries, is one SPI message under the bus lock:
 *
 *   gate high -> [LED frame bytes] + state byte -> latch pulse -> gate low
 *
 * The state byte goes last: while it shifts in, Q7S sends out the frame's
 * last byte (the "flush" byte opiz13-bench sends as 0x00), and afterwards it
 * is the byte that gets latched. An outputs-only write is just the state
 * byte; Q7S then shifts out zeros from the cleared register, which the LEDs
 * ignore. A frame must be one contiguous transfer: each frame byte starts
 * with a high SPI bit, so a pause between transfers would stretch a pulse.
 *
 * Power before bus: SPI1's clock and data also run into the OLED, which is
 * on the 3V3 rail. So the driver only shifts while it holds the rail, and
 * holds it while any output is set or any LED is lit. The 595 itself is on
 * 5 V (bodge 1) and keeps its outputs while the rail is off; they are only
 * unknown after a cold power-up, so the first time anyone switches the rail
 * on, the driver writes its state (all off) at once.
 * Dropping the rail waits RAIL_LINGER_MS, so a blinking LED trigger does
 * not cycle the rail on every blink.
 *
 * Derived from the kernel's gpio-74x164 driver (drivers/gpio, v6.18),
 * Copyright (C) 2010 Gabor Juhos, Miguel Gaio: same gpiochip shape, plus
 * the gate, the latch, the rail and the stream for the LED chain.
 *
 * What a reader can follow here, top to bottom:
 *   1. shifting: one message, bus locked, gate and latch around it
 *   2. the rail: held while needed, released late, first-power sync
 *   3. the gpiochip: Q0-Q7 as output-only lines
 *   4. the stream API for leds-opiz13
 *   5. probe, teardown, SPI driver glue
 */

#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "opiz13-595.h"

#define SR_NGPIO		8
#define RAIL_LINGER_MS		3000

struct opiz13_595 {
	struct spi_device *spi;
	struct gpio_chip gc;
	struct gpio_desc *gate;		/* MR#: high lets the register shift */
	struct gpio_desc *latch;	/* STCP */
	struct regulator *vcc;		/* the face board 3V3 rail */
	struct notifier_block rail_nb;
	struct work_struct sync_work;	/* first rail-on by someone else */
	struct delayed_work rail_off;	/* releases the rail RAIL_LINGER_MS late */

	struct mutex lock;		/* guards everything below */
	u8 state;			/* bit n = Qn */
	bool leds_lit;			/* last stream lit an LED */
	bool powered;			/* we hold the rail */
	bool synced;			/* the latched outputs equal state */
	u8 *buf;			/* frame + state byte, kmalloc (DMA-safe) */
	size_t buf_len;
};

static struct spi_driver opiz13_595_driver;

/* --- 1. Shifting ---------------------------------------------------------- */

/* Sends @data then the state byte, latches. Caller holds sr->lock and the rail. */
static int sr_shift(struct opiz13_595 *sr, const u8 *data, size_t len)
{
	struct spi_controller *ctlr = sr->spi->controller;
	struct spi_transfer xfer = {
		.len = len + 1,
		.speed_hz = OPIZ13_595_SPI_HZ,
		.bits_per_word = 8,
	};
	struct spi_message msg;
	int ret;

	if (len + 1 > sr->buf_len) {
		u8 *buf = krealloc(sr->buf, len + 1, GFP_KERNEL);

		if (!buf)
			return -ENOMEM;
		sr->buf = buf;
		sr->buf_len = len + 1;
	}
	if (len)
		memcpy(sr->buf, data, len);
	sr->buf[len] = sr->state;
	xfer.tx_buf = sr->buf;
	spi_message_init_with_transfers(&msg, &xfer, 1);

	/*
	 * The bus lock waits for any OLED transfer in flight (spi_sync holds
	 * the same mutex) and keeps the next one out until the gate is shut.
	 */
	spi_bus_lock(ctlr);
	gpiod_set_value_cansleep(sr->gate, 1);
	ret = spi_sync_locked(sr->spi, &msg);
	if (!ret) {
		gpiod_set_value_cansleep(sr->latch, 1);
		gpiod_set_value_cansleep(sr->latch, 0);
	}
	gpiod_set_value_cansleep(sr->gate, 0);	/* clears the register: Q7S low */
	spi_bus_unlock(ctlr);

	if (!ret)
		sr->synced = true;
	return ret;
}

/* --- 2. The rail ---------------------------------------------------------- */

static int sr_rail_get(struct opiz13_595 *sr)
{
	int ret;

	cancel_delayed_work(&sr->rail_off);
	if (sr->powered)
		return 0;
	ret = regulator_enable(sr->vcc);	/* waits out the buck's soft start */
	if (ret)
		return ret;
	sr->powered = true;
	return 0;
}

static void sr_rail_put_now(struct opiz13_595 *sr)
{
	if (!sr->powered)
		return;
	regulator_disable(sr->vcc);
	sr->powered = false;
}

static void sr_rail_off_work(struct work_struct *work)
{
	struct opiz13_595 *sr = container_of(to_delayed_work(work), struct opiz13_595,
					     rail_off);

	guard(mutex)(&sr->lock);
	if (!sr->state && !sr->leds_lit)
		sr_rail_put_now(sr);
}

/*
 * Applies the current state (and @data, if any) to the hardware. Takes the
 * rail if anything needs it; a dark, all-off write with the rail already
 * gone is skipped: it was sent dark before the rail went. Caller holds the lock.
 */
static int sr_apply(struct opiz13_595 *sr, const u8 *data, size_t len)
{
	bool need = sr->state || sr->leds_lit;
	int ret;

	if (!need && !sr->powered && sr->synced)
		return 0;
	ret = sr_rail_get(sr);
	if (ret)
		return ret;
	ret = sr_shift(sr, data, len);
	if (!sr->state && !sr->leds_lit)
		schedule_delayed_work(&sr->rail_off, msecs_to_jiffies(RAIL_LINGER_MS));
	return ret;
}

/*
 * Someone (the OLED driver) switched the rail on while the outputs are
 * still unknown from power-up: write the state (all off) straight away.
 */
static void sr_sync_work(struct work_struct *work)
{
	struct opiz13_595 *sr = container_of(work, struct opiz13_595, sync_work);

	guard(mutex)(&sr->lock);
	if (sr->synced || regulator_is_enabled(sr->vcc) <= 0)
		return;
	if (sr_apply(sr, NULL, 0))
		dev_warn(&sr->spi->dev, "could not clear the outputs at rail-on\n");
}

/* Runs under the regulator's lock: only queue the work. */
static int sr_rail_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct opiz13_595 *sr = container_of(nb, struct opiz13_595, rail_nb);

	if (event & REGULATOR_EVENT_ENABLE)
		schedule_work(&sr->sync_work);
	return NOTIFY_OK;
}

/* --- 3. The gpiochip ------------------------------------------------------ */

static int sr_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	return GPIO_LINE_DIRECTION_OUT;
}

static int sr_get(struct gpio_chip *gc, unsigned int offset)
{
	struct opiz13_595 *sr = gpiochip_get_data(gc);

	guard(mutex)(&sr->lock);
	return !!(sr->state & BIT(offset));
}

static int sr_set_multiple(struct gpio_chip *gc, unsigned long *mask, unsigned long *bits)
{
	struct opiz13_595 *sr = gpiochip_get_data(gc);
	u8 old, new;
	int ret;

	guard(mutex)(&sr->lock);
	old = sr->state;
	new = (old & ~*mask) | (*bits & *mask);
	if (new == old && sr->synced)
		return 0;
	sr->state = new;
	ret = sr_apply(sr, NULL, 0);
	if (ret)
		sr->state = old;
	return ret;
}

static int sr_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	unsigned long mask = BIT(offset), bits = value ? BIT(offset) : 0;

	return sr_set_multiple(gc, &mask, &bits);
}

static int sr_direction_output(struct gpio_chip *gc, unsigned int offset, int value)
{
	return sr_set(gc, offset, value);
}

/*
 * outputs (read only): the latched state, bit n = Qn, e.g. 0x18 = BMP280 and
 * CCS811 powered. Lets a monitor see the module power without requesting
 * the lines, which belong to whoever switches them.
 */
static ssize_t outputs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct opiz13_595 *sr = dev_get_drvdata(dev);

	guard(mutex)(&sr->lock);
	return sysfs_emit(buf, "0x%02x\n", sr->state);
}
static DEVICE_ATTR_RO(outputs);

static struct attribute *sr_attrs[] = {
	&dev_attr_outputs.attr,
	NULL
};
ATTRIBUTE_GROUPS(sr);

/* --- 4. The stream for leds-opiz13 ---------------------------------------- */

struct opiz13_595 *opiz13_595_get(struct device *child)
{
	struct device *parent = child->parent;

	if (!parent || parent->driver != &opiz13_595_driver.driver)
		return ERR_PTR(-ENODEV);
	return spi_get_drvdata(to_spi_device(parent));
}
EXPORT_SYMBOL_GPL(opiz13_595_get);

int opiz13_595_stream(struct opiz13_595 *sr, const u8 *data, size_t len, bool lit)
{
	guard(mutex)(&sr->lock);
	sr->leds_lit = lit;
	return sr_apply(sr, data, len);
}
EXPORT_SYMBOL_GPL(opiz13_595_stream);

/* --- 5. Probe, teardown, glue --------------------------------------------- */

/* All outputs off, rail released. Children (the LED chain) are gone by now. */
static void sr_all_off(struct opiz13_595 *sr)
{
	cancel_work_sync(&sr->sync_work);
	cancel_delayed_work_sync(&sr->rail_off);

	guard(mutex)(&sr->lock);
	sr->leds_lit = false;
	if (sr->state || (sr->powered && !sr->synced)) {
		sr->state = 0;
		if (!sr_rail_get(sr))
			sr_shift(sr, NULL, 0);
	}
	sr_rail_put_now(sr);
}

static void sr_teardown(void *data)
{
	sr_all_off(data);
}

static void sr_release(void *data)
{
	struct opiz13_595 *sr = data;

	/* After the notifier is gone: nothing can queue sync_work again. */
	cancel_work_sync(&sr->sync_work);
	cancel_delayed_work_sync(&sr->rail_off);
	kfree(sr->buf);
}

static int opiz13_595_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct opiz13_595 *sr;
	int ret;

	sr = devm_kzalloc(dev, sizeof(*sr), GFP_KERNEL);
	if (!sr)
		return -ENOMEM;
	sr->spi = spi;
	spi_set_drvdata(spi, sr);

	/* The LED timing needs this exact rate, whatever the DT says. */
	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	spi->max_speed_hz = OPIZ13_595_SPI_HZ;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "SPI setup failed\n");

	/* Both start low: gate shut, latch idle. The 10k on MR# held it so far. */
	sr->gate = devm_gpiod_get(dev, "gate", GPIOD_OUT_LOW);
	if (IS_ERR(sr->gate))
		return dev_err_probe(dev, PTR_ERR(sr->gate), "no gate GPIO (MR#)\n");
	sr->latch = devm_gpiod_get(dev, "latch", GPIOD_OUT_LOW);
	if (IS_ERR(sr->latch))
		return dev_err_probe(dev, PTR_ERR(sr->latch), "no latch GPIO\n");

	sr->vcc = devm_regulator_get(dev, "vcc");
	if (IS_ERR(sr->vcc))
		return dev_err_probe(dev, PTR_ERR(sr->vcc), "no vcc supply (3V3 rail)\n");

	ret = devm_mutex_init(dev, &sr->lock);
	if (ret)
		return ret;
	INIT_WORK(&sr->sync_work, sr_sync_work);
	INIT_DELAYED_WORK(&sr->rail_off, sr_rail_off_work);

	/*
	 * devm undoes in reverse: LED chain, gpiochip, all off, notifier,
	 * release. Registered in that order backwards.
	 */
	ret = devm_add_action_or_reset(dev, sr_release, sr);
	if (ret)
		return ret;
	sr->rail_nb.notifier_call = sr_rail_event;
	ret = devm_regulator_register_notifier(sr->vcc, &sr->rail_nb);
	if (ret)
		return dev_err_probe(dev, ret, "rail notifier failed\n");
	ret = devm_add_action_or_reset(dev, sr_teardown, sr);
	if (ret)
		return ret;

	sr->gc.label = "opiz13-595";
	sr->gc.parent = dev;
	sr->gc.owner = THIS_MODULE;
	sr->gc.base = -1;
	sr->gc.ngpio = SR_NGPIO;
	sr->gc.can_sleep = true;
	sr->gc.get_direction = sr_get_direction;
	sr->gc.direction_output = sr_direction_output;
	sr->gc.get = sr_get;
	sr->gc.set = sr_set;
	sr->gc.set_multiple = sr_set_multiple;
	ret = devm_gpiochip_add_data(dev, &sr->gc, sr);	/* line names from gpio-line-names */
	if (ret)
		return dev_err_probe(dev, ret, "gpiochip add failed\n");

	/* The rail may be up already (the OLED came first): clear the outputs. */
	if (regulator_is_enabled(sr->vcc) > 0)
		schedule_work(&sr->sync_work);

	/* The LED chain node under us. */
	ret = devm_of_platform_populate(dev);
	if (ret)
		return dev_err_probe(dev, ret, "child devices failed\n");

	dev_info(dev, "74AHCT595: %u outputs, LED stream at %u Hz\n", SR_NGPIO,
		 OPIZ13_595_SPI_HZ);
	return 0;
}

/* Modules off for reboot and power-off; the LED chain shut down first. */
static void opiz13_595_shutdown(struct spi_device *spi)
{
	sr_all_off(spi_get_drvdata(spi));
}

static const struct of_device_id opiz13_595_of_match[] = {
	{ .compatible = "opiz13,595" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, opiz13_595_of_match);

static const struct spi_device_id opiz13_595_spi_id[] = {
	{ "595" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(spi, opiz13_595_spi_id);

static struct spi_driver opiz13_595_driver = {
	.driver = {
		.name = "opiz13-595",
		.of_match_table = opiz13_595_of_match,
		.dev_groups = sr_groups,
	},
	.id_table = opiz13_595_spi_id,
	.probe = opiz13_595_probe,
	.shutdown = opiz13_595_shutdown,
};
module_spi_driver(opiz13_595_driver);

MODULE_DESCRIPTION("OPiZ13 face board 74AHCT595: gpiochip and LED chain path");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
