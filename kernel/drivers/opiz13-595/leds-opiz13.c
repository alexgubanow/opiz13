// SPDX-License-Identifier: GPL-2.0-only
/*
 * leds-opiz13: the OPiZ13 face board's WS2816B-2121 status LEDs.
 *
 * The chain's data input hangs on the 74AHCT595's Q7S (bodge 2), at 5 V.
 * Q7S repeats SPI1 MOSI eight clocks late, so a WS2816B bit is sent as four
 * SPI bits at 3.2 MHz (312.5 ns each), mode 0:
 *
 *   LED bit 0 -> 1000   high 312 ns, low 938 ns
 *   LED bit 1 -> 1100   high 625 ns, low 625 ns
 *
 * Two LED bits per byte. Each LED takes 48 bits, 16 per colour, MSB first,
 * in the order G, R, B (opiz13,color-order), so 24 bytes per LED. The first
 * bytes go to the first LED; each LED keeps its 48 bits and passes the rest
 * on. A line held low for at least 280 us latches the colours: the 595's
 * gate (MR#) does that after every frame. The bytes themselves go through
 * opiz13-595, which owns the bus, the gate and the 3V3 rail.
 *
 * Chain order from the first LED (hardware/PINOUT.md): WIFI, ZBEE, BT, ETH,
 * E18, CCS811, BMP280, SD, FLASH, RAM; the chain continues on CN9. Each LED
 * is a child node with reg = its place in the chain; the frame covers
 * places 0 .. highest reg, undeclared places are sent dark.
 *
 * Each LED is an LED class device (/sys/class/leds/<label>) with the files of
 * a multicolor LED, so it reads the same as one:
 *   brightness        0-255, triggers drive this one
 *   multi_index       "red green blue" (read only)
 *   multi_intensity   "R G B", 0-255 each: the colour, white by default
 * It is a plain LED class device underneath because the Armbian kernel is
 * built without CONFIG_LEDS_CLASS_MULTICOLOR; the class core is always there.
 * A colour component c (brightness * intensity / 255) becomes a 16-bit level
 * c^2 * max_level / 255^2: a square law, close enough to how eyes see, and
 * all 16 bits of the WS2816B used at the dim end. max_level (sysfs on the
 * chain device, opiz13,max-level in DT) caps the brightest step; these LEDs
 * are very bright behind the light guides.
 *
 * LED changes may come from atomic context (triggers, timers), so they only
 * queue one work item; it renders the whole chain and sends one frame, so a
 * burst of changes costs one frame.
 *
 * What a reader can follow here, top to bottom:
 *   1. the bit encoding
 *   2. rendering and sending a frame
 *   3. LED class glue: brightness_set, the colour files, max_level
 *   4. device tree parsing and the platform driver
 */

#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/leds.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "opiz13-595.h"

#define CHAIN_MAX_LEDS		64
#define CHAIN_COLORS		3	/* R, G, B as colour 0, 1, 2 */
#define CHAIN_MAX_BRIGHTNESS	255
#define CHAIN_BYTES_PER_LED	(CHAIN_COLORS * 16 / 2)	/* 2 LED bits per byte */
#define CHAIN_DEFAULT_LEVEL	0x1000	/* of 0xffff; opiz13-bench used 0x0800 */
#define CHAIN_RESET_US		300	/* WS2816B: low >= 280 us latches */

struct chain_led {
	struct led_classdev cdev;
	unsigned int brightness;		/* last value set, 0-255 */
	unsigned int intensity[CHAIN_COLORS];	/* R, G, B, 0-255 */
	struct opiz13_chain *chain;
};

struct opiz13_chain {
	struct device *dev;
	struct opiz13_595 *sr;
	struct work_struct work;

	struct mutex lock;		/* guards the frame and max_level */
	u16 max_level;
	u8 order[CHAIN_COLORS];		/* wire position -> colour (0 R, 1 G, 2 B) */
	unsigned int len;		/* places in the frame: highest reg + 1 */
	struct chain_led **at;		/* per place, NULL if not declared */
	u8 *frame;			/* len * CHAIN_BYTES_PER_LED */
	bool stopped;			/* removed or shut down: send nothing more */
};

/* --- 1. The bit encoding --------------------------------------------------- */

/* One 16-bit level as 8 bytes: each nibble is 1000 (0) or 1100 (1), MSB first. */
static u8 *chain_encode16(u8 *p, u16 v)
{
	for (int bit = 15; bit > 0; bit -= 2) {
		u8 hi = (v >> bit) & 1 ? 0xc0 : 0x80;
		u8 lo = (v >> (bit - 1)) & 1 ? 0x0c : 0x08;

		*p++ = hi | lo;
	}
	return p;
}

/* Colour component 0-255 -> 16-bit level, square law, capped by max_level. */
static u16 chain_level(const struct opiz13_chain *chain, unsigned int c)
{
	u64 v;

	c = min(c, 255U);
	v = (u64)c * c * chain->max_level;
	return (u16)div_u64(v + 65025 / 2, 65025);	/* 255^2, rounded */
}

/* --- 2. Rendering and sending ---------------------------------------------- */

/* Builds the frame (all dark if @dark) and sends it. Caller holds the lock. */
static int chain_send(struct opiz13_chain *chain, bool dark)
{
	u8 *p = chain->frame;
	bool lit = false;
	int ret;

	for (unsigned int i = 0; i < chain->len; i++) {
		struct chain_led *led = dark ? NULL : chain->at[i];
		u16 level[CHAIN_COLORS] = { 0 };

		if (led) {
			unsigned int b = READ_ONCE(led->brightness);

			for (int c = 0; c < CHAIN_COLORS; c++) {
				unsigned int comp = DIV_ROUND_CLOSEST(b * READ_ONCE(led->intensity[c]),
								      CHAIN_MAX_BRIGHTNESS);

				level[c] = chain_level(chain, comp);
				lit |= level[c] != 0;
			}
		}
		for (int w = 0; w < CHAIN_COLORS; w++)
			p = chain_encode16(p, level[chain->order[w]]);
	}

	ret = opiz13_595_stream(chain->sr, chain->frame, p - chain->frame, lit);
	/* The gate is shut now and holds the line low: give it the latch time. */
	usleep_range(CHAIN_RESET_US, CHAIN_RESET_US + 100);
	return ret;
}

static void chain_work(struct work_struct *work)
{
	struct opiz13_chain *chain = container_of(work, struct opiz13_chain, work);
	int ret = 0;

	scoped_guard(mutex, &chain->lock) {
		if (chain->stopped)
			return;
		ret = chain_send(chain, false);
	}
	if (ret)
		dev_err_ratelimited(chain->dev, "frame not sent: %d\n", ret);
}

/* All dark, and no more frames. For remove and shutdown. */
static void chain_stop(struct opiz13_chain *chain)
{
	scoped_guard(mutex, &chain->lock) {
		if (!chain->stopped)
			chain_send(chain, true);
		chain->stopped = true;
	}
	cancel_work_sync(&chain->work);
}

static void chain_stop_action(void *data)
{
	chain_stop(data);
}

/* --- 3. LED class glue ----------------------------------------------------- */

/* May run in atomic context: note the value, queue the frame. */
static void chain_led_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct chain_led *led = container_of(cdev, struct chain_led, cdev);

	WRITE_ONCE(led->brightness, min_t(unsigned int, brightness, CHAIN_MAX_BRIGHTNESS));
	schedule_work(&led->chain->work);
}

/* The LED's own device: its drvdata is the led_classdev. */
static struct chain_led *dev_to_chain_led(struct device *dev)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);

	return container_of(cdev, struct chain_led, cdev);
}

static ssize_t multi_index_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "red green blue\n");
}
static DEVICE_ATTR_RO(multi_index);

static ssize_t multi_intensity_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct chain_led *led = dev_to_chain_led(dev);

	return sysfs_emit(buf, "%u %u %u\n", READ_ONCE(led->intensity[0]),
			  READ_ONCE(led->intensity[1]), READ_ONCE(led->intensity[2]));
}

/* "R G B", each 0-255, like the multicolor class's file. */
static ssize_t multi_intensity_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct chain_led *led = dev_to_chain_led(dev);
	unsigned int v[CHAIN_COLORS];
	char extra;

	if (sscanf(buf, "%u %u %u %c", &v[0], &v[1], &v[2], &extra) != CHAIN_COLORS)
		return -EINVAL;
	for (int c = 0; c < CHAIN_COLORS; c++) {
		if (v[c] > CHAIN_MAX_BRIGHTNESS)
			return -EINVAL;
	}
	for (int c = 0; c < CHAIN_COLORS; c++)
		WRITE_ONCE(led->intensity[c], v[c]);
	schedule_work(&led->chain->work);
	return count;
}
static DEVICE_ATTR_RW(multi_intensity);

static struct attribute *chain_led_attrs[] = {
	&dev_attr_multi_index.attr,
	&dev_attr_multi_intensity.attr,
	NULL
};
ATTRIBUTE_GROUPS(chain_led);

static ssize_t max_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct opiz13_chain *chain = dev_get_drvdata(dev);

	guard(mutex)(&chain->lock);
	return sysfs_emit(buf, "0x%04x\n", chain->max_level);
}

static ssize_t max_level_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct opiz13_chain *chain = dev_get_drvdata(dev);
	u16 v;
	int ret;

	ret = kstrtou16(buf, 0, &v);
	if (ret)
		return ret;
	scoped_guard(mutex, &chain->lock)
		chain->max_level = v;
	schedule_work(&chain->work);
	return count;
}
static DEVICE_ATTR_RW(max_level);

static struct attribute *chain_attrs[] = {
	&dev_attr_max_level.attr,
	NULL
};
ATTRIBUTE_GROUPS(chain);

/* --- 4. Device tree and the platform driver -------------------------------- */

/* "GRB" -> order[] = { G, R, B } as subled indices. */
static int chain_parse_order(struct device *dev, struct opiz13_chain *chain)
{
	const char *s = "GRB";
	unsigned int seen = 0;

	device_property_read_string(dev, "opiz13,color-order", &s);
	if (strlen(s) != CHAIN_COLORS)
		goto bad;
	for (int w = 0; w < CHAIN_COLORS; w++) {
		int c = s[w] == 'R' ? 0 : s[w] == 'G' ? 1 : s[w] == 'B' ? 2 : -1;

		if (c < 0 || seen & BIT(c))
			goto bad;
		seen |= BIT(c);
		chain->order[w] = c;
	}
	return 0;
bad:
	return dev_err_probe(dev, -EINVAL, "opiz13,color-order \"%s\": want R, G, B once each\n", s);
}

static int opiz13_chain_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct opiz13_chain *chain;
	struct chain_led *leds;
	unsigned int count, n = 0;
	u32 level, reg;
	int ret;

	chain = devm_kzalloc(dev, sizeof(*chain), GFP_KERNEL);
	if (!chain)
		return -ENOMEM;
	chain->dev = dev;
	platform_set_drvdata(pdev, chain);

	chain->sr = opiz13_595_get(dev);
	if (IS_ERR(chain->sr))
		return dev_err_probe(dev, PTR_ERR(chain->sr), "not under an opiz13,595 node\n");

	ret = chain_parse_order(dev, chain);
	if (ret)
		return ret;
	level = CHAIN_DEFAULT_LEVEL;
	device_property_read_u32(dev, "opiz13,max-level", &level);
	chain->max_level = min(level, 0xffffU);

	count = device_get_child_node_count(dev);
	if (!count || count > CHAIN_MAX_LEDS)
		return dev_err_probe(dev, -EINVAL, "%u LED nodes, want 1..%d\n", count,
				     CHAIN_MAX_LEDS);
	leds = devm_kcalloc(dev, count, sizeof(*leds), GFP_KERNEL);
	chain->at = devm_kcalloc(dev, CHAIN_MAX_LEDS, sizeof(*chain->at), GFP_KERNEL);
	if (!leds || !chain->at)
		return -ENOMEM;

	/* First pass: places. The frame must exist before any LED registers. */
	device_for_each_child_node_scoped(dev, child) {
		ret = fwnode_property_read_u32(child, "reg", &reg);
		if (ret || reg >= CHAIN_MAX_LEDS)
			return dev_err_probe(dev, -EINVAL, "%pfwP: reg missing or >= %d\n",
					     child, CHAIN_MAX_LEDS);
		if (chain->at[reg])
			return dev_err_probe(dev, -EINVAL, "%pfwP: place %u taken twice\n",
					     child, reg);
		chain->at[reg] = &leds[n++];
		chain->len = max(chain->len, reg + 1);
	}
	chain->frame = devm_kzalloc(dev, chain->len * CHAIN_BYTES_PER_LED, GFP_KERNEL);
	if (!chain->frame)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &chain->lock);
	if (ret)
		return ret;
	INIT_WORK(&chain->work, chain_work);
	/* Runs after every LED is unregistered (devm undoes in reverse). */
	ret = devm_add_action_or_reset(dev, chain_stop_action, chain);
	if (ret)
		return ret;

	/* Second pass: register each LED, white at full intensity by default. */
	device_for_each_child_node_scoped(dev, child) {
		struct led_init_data init = { .fwnode = child };
		struct chain_led *led;

		fwnode_property_read_u32(child, "reg", &reg);
		led = chain->at[reg];
		led->chain = chain;
		for (int c = 0; c < CHAIN_COLORS; c++)
			led->intensity[c] = CHAIN_MAX_BRIGHTNESS;
		led->cdev.max_brightness = CHAIN_MAX_BRIGHTNESS;
		led->cdev.brightness_set = chain_led_set;
		led->cdev.groups = chain_led_groups;

		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init);
		if (ret)
			return dev_err_probe(dev, ret, "%pfwP: register failed\n", child);
	}

	dev_info(dev, "%u LEDs over %u chain places, max level 0x%04x\n", n, chain->len,
		 chain->max_level);
	return 0;
}

/* Dark for reboot and power-off: the chain is on 5 V and would stay lit. */
static void opiz13_chain_shutdown(struct platform_device *pdev)
{
	chain_stop(platform_get_drvdata(pdev));
}

static const struct of_device_id opiz13_chain_of_match[] = {
	{ .compatible = "opiz13,ws2816-chain" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, opiz13_chain_of_match);

static struct platform_driver opiz13_chain_driver = {
	.driver = {
		.name = "leds-opiz13",
		.of_match_table = opiz13_chain_of_match,
		.dev_groups = chain_groups,
	},
	.probe = opiz13_chain_probe,
	.shutdown = opiz13_chain_shutdown,
};
module_platform_driver(opiz13_chain_driver);

MODULE_DESCRIPTION("OPiZ13 face board WS2816B status LEDs behind the 74AHCT595");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
