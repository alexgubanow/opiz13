// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-tone: the OPiZ13 face board buzzers as standard Linux beepers.
 *
 * Each buzzer is a passive 5 V buzzer behind an S8050 transistor: the GPIO
 * switches the transistor, and the buzzer only sounds while it is toggled. The
 * header pins have no hardware PWM, so an hrtimer toggles the line at twice the
 * tone frequency (2.7 kHz = 5400 timer interrupts a second, while it sounds).
 *
 * Every buzzer is an input device with EV_SND, like the PC speaker (pcspkr)
 * and pwm-beeper:
 *   SND_TONE <Hz>   start a tone (0 stops it)
 *   SND_BELL 1/0    the console bell, at BELL_HZ
 * so the console bell (printf '\a'), the kernel's keyboard handler and any
 * program writing EV_SND events to /dev/input/eventN work unchanged. Two
 * buzzers make two voices: opiz13-chime (daemon/tools) plays tunes on both.
 *
 * Device tree: compatible "opiz13,tone", one child node per buzzer with reg
 * (0 = buzzer 1) and gpios. Numbered by reg, not node order: U-Boot reverses
 * overlay child nodes (see opiz13-fan).
 *
 * The upstream answer key is pwm-beeper, which needs a PWM channel these pins
 * don't have, and gpio-beeper, which only switches a buzzer on and off: right
 * for an active buzzer, silent on a passive one.
 */

#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/input.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>

#define BUZZER_MAX	2
#define TONE_MIN_HZ	20
#define TONE_MAX_HZ	10000	/* 20000 interrupts a second at most */
#define BELL_HZ		2000

struct opiz13_buzzer {
	struct gpio_desc *gpio;
	struct input_dev *input;
	struct hrtimer timer;
	spinlock_t lock;	/* everything below; taken from the timer too */
	u64 half_ns;		/* half a period; 0 = stop at the next edge */
	bool running;		/* the timer is queued or running */
	bool level;
	unsigned int index;
};

struct opiz13_tone {
	struct opiz13_buzzer bz[BUZZER_MAX];
	unsigned int count;
};

/*
 * One edge. Stops, with the line low, once half_ns is 0, so a tone always ends
 * with the transistor off.
 */
static enum hrtimer_restart tone_timer(struct hrtimer *t)
{
	struct opiz13_buzzer *bz = container_of(t, struct opiz13_buzzer, timer);

	guard(spinlock_irqsave)(&bz->lock);

	if (!bz->half_ns) {
		bz->level = false;
		gpiod_set_value(bz->gpio, 0);
		bz->running = false;
		return HRTIMER_NORESTART;
	}
	bz->level = !bz->level;
	gpiod_set_value(bz->gpio, bz->level);
	hrtimer_forward(t, hrtimer_get_expires(t), ns_to_ktime(bz->half_ns));
	return HRTIMER_RESTART;
}

/* Starts, changes or stops the tone. Any context: input events come in atomic. */
static void buzzer_set(struct opiz13_buzzer *bz, unsigned int hz)
{
	guard(spinlock_irqsave)(&bz->lock);

	bz->half_ns = hz ? div_u64(NSEC_PER_SEC, 2 * hz) : 0;

	if (hz && !bz->running) {
		bz->running = true;
		bz->level = true;
		gpiod_set_value(bz->gpio, 1);
		hrtimer_start(&bz->timer, ns_to_ktime(bz->half_ns), HRTIMER_MODE_REL);
		return;
	}
	/*
	 * Stop now if the timer is only queued. If its callback is running (on
	 * another CPU, waiting for this lock) it sees half_ns == 0 and stops
	 * itself, line low.
	 */
	if (!hz && bz->running && hrtimer_try_to_cancel(&bz->timer) == 1) {
		bz->level = false;
		gpiod_set_value(bz->gpio, 0);
		bz->running = false;
	}
}

static int tone_event(struct input_dev *input, unsigned int type, unsigned int code, int value)
{
	struct opiz13_buzzer *bz = input_get_drvdata(input);
	unsigned int hz;

	if (type != EV_SND)
		return -EINVAL;

	switch (code) {
	case SND_BELL:
		hz = value ? BELL_HZ : 0;
		break;
	case SND_TONE:
		if (value < 0)
			return -EINVAL;
		hz = value ? clamp(value, TONE_MIN_HZ, TONE_MAX_HZ) : 0;
		break;
	default:
		return -EINVAL;
	}
	buzzer_set(bz, hz);
	return 0;
}

/* The last reader closed the device: no tone left hanging. */
static void tone_close(struct input_dev *input)
{
	buzzer_set(input_get_drvdata(input), 0);
}

/* Process context: waits for a running edge, then leaves the line low. */
static void buzzer_off(struct opiz13_buzzer *bz)
{
	scoped_guard(spinlock_irqsave, &bz->lock)
		bz->half_ns = 0;
	hrtimer_cancel(&bz->timer);
	scoped_guard(spinlock_irqsave, &bz->lock) {
		bz->running = false;
		bz->level = false;
		gpiod_set_value(bz->gpio, 0);
	}
}

static void tone_stop(void *data)
{
	struct opiz13_tone *tone = data;

	for (unsigned int i = 0; i < tone->count; i++)
		buzzer_off(&tone->bz[i]);
}

/* The GPIO and the timer. The input device comes later (opiz13_tone_probe). */
static int buzzer_probe(struct device *dev, struct fwnode_handle *child, struct opiz13_buzzer *bz)
{
	/* Requested low: transistor off, silent. */
	bz->gpio = devm_fwnode_gpiod_get(dev, child, NULL, GPIOD_OUT_LOW, "opiz13-tone");
	if (IS_ERR(bz->gpio)) {
		int ret = PTR_ERR(bz->gpio);

		bz->gpio = NULL;
		return dev_err_probe(dev, ret, "buzzer %u: no gpios\n", bz->index + 1);
	}
	/* The timer toggles it from interrupt context. */
	if (gpiod_cansleep(bz->gpio))
		return dev_err_probe(dev, -EINVAL, "buzzer %u: GPIO can sleep\n", bz->index + 1);

	spin_lock_init(&bz->lock);
	hrtimer_setup(&bz->timer, tone_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	return 0;
}

static int buzzer_input(struct device *dev, struct opiz13_buzzer *bz)
{
	struct input_dev *input;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = bz->index ? "OPiZ13 buzzer 2" : "OPiZ13 buzzer 1";
	input->phys = bz->index ? "opiz13-tone/buzzer2" : "opiz13-tone/buzzer1";
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x0001;
	input->id.product = 0x0013;
	input->id.version = 0x0100;
	input->dev.parent = dev;
	input_set_capability(input, EV_SND, SND_TONE);
	input_set_capability(input, EV_SND, SND_BELL);
	input->event = tone_event;
	input->close = tone_close;
	input_set_drvdata(input, bz);
	bz->input = input;
	return input_register_device(input);
}

static int opiz13_tone_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fwnode_handle *child;
	struct opiz13_tone *tone;
	int ret;

	tone = devm_kzalloc(dev, sizeof(*tone), GFP_KERNEL);
	if (!tone)
		return -ENOMEM;
	platform_set_drvdata(pdev, tone);

	device_for_each_child_node(dev, child) {
		struct opiz13_buzzer *bz;
		u32 idx;

		ret = fwnode_property_read_u32(child, "reg", &idx);
		if (ret) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret, "%pfwP: no reg\n", child);
		}
		if (idx >= BUZZER_MAX) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, -EINVAL, "%pfwP: reg %u, max %d\n", child, idx,
					     BUZZER_MAX - 1);
		}
		bz = &tone->bz[idx];
		if (bz->gpio) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, -EINVAL, "buzzer %u defined twice\n", idx + 1);
		}
		bz->index = idx;
		ret = buzzer_probe(dev, child, bz);
		if (ret) {
			fwnode_handle_put(child);
			return ret;
		}
		tone->count++;
	}
	if (!tone->count)
		return dev_err_probe(dev, -EINVAL, "no buzzer child nodes\n");
	for (unsigned int i = 0; i < tone->count; i++)
		if (!tone->bz[i].gpio)
			return dev_err_probe(dev, -EINVAL, "buzzer %u missing (reg must run 0..%u)\n",
					     i + 1, tone->count - 1);

	/*
	 * devm unwinds in reverse, so the order here is the teardown order
	 * backwards: the input devices go first (no new events), then this
	 * stops the timers, then the GPIOs are released.
	 */
	ret = devm_add_action_or_reset(dev, tone_stop, tone);
	if (ret)
		return ret;

	for (unsigned int i = 0; i < tone->count; i++) {
		ret = buzzer_input(dev, &tone->bz[i]);
		if (ret)
			return dev_err_probe(dev, ret, "buzzer %u: input register failed\n", i + 1);
	}

	dev_info(dev, "%u buzzers, %d-%d Hz\n", tone->count, TONE_MIN_HZ, TONE_MAX_HZ);
	return 0;
}

/* Silent for reboot and power-off too. */
static void opiz13_tone_shutdown(struct platform_device *pdev)
{
	tone_stop(platform_get_drvdata(pdev));
}

static const struct of_device_id opiz13_tone_of_match[] = {
	{ .compatible = "opiz13,tone" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, opiz13_tone_of_match);

static struct platform_driver opiz13_tone_driver = {
	.driver = {
		.name = "opiz13-tone",
		.of_match_table = opiz13_tone_of_match,
	},
	.probe = opiz13_tone_probe,
	.shutdown = opiz13_tone_shutdown,
};
module_platform_driver(opiz13_tone_driver);

MODULE_DESCRIPTION("OPiZ13 face board buzzers as EV_SND beepers");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
