// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-fan: the OPiZ13 face board's two fans as one thermal cooling device.
 *
 * Each fan is a 5 V fan switched by an AP2302B MOSFET whose gate hangs on an
 * Orange Pi GPIO: FAN1 = PC5 (header 13), FAN2 = PC11 (header 12). On or off
 * only: neither pin can do PWM. The fans run from 5 V, not from the switchable
 * 3V3 rail, so unlike the OLED there is no supply to sequence.
 *
 * Cooling states: 0 = both off, 1 = fan 1 on, 2 = both on (state n switches
 * on the first n fans in the device tree). The device tree maps the states to
 * trip points of the CPU thermal zone; the kernel's thermal governor then
 * picks the state from the CPU temperature. Nothing in this driver reads a
 * temperature.
 *
 * What a reader can follow here:
 *   1. GPIOs from the device tree, as one array ("fan-gpios")
 *   2. a thermal cooling device: three callbacks, max/get/set state
 *   3. fans off on unload, shutdown and reboot
 *
 * Userspace sees it as /sys/class/thermal/cooling_deviceN (type "opiz13-fan"):
 * cur_state shows the state, and writing it overrides the governor until the
 * next temperature change.
 */

#include <linux/bitmap.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

struct opiz13_fan {
	struct device *dev;
	struct gpio_descs *fans;
	struct mutex lock;		/* serialises state changes */
	unsigned long state;
};

static int opiz13_fan_apply(struct opiz13_fan *fan, unsigned long state)
{
	DECLARE_BITMAP(values, 32) = { 0 };
	unsigned int i;
	int ret;

	/* State n: the first n fans on, the rest off. */
	for (i = 0; i < fan->fans->ndescs; i++)
		if (i < state)
			__set_bit(i, values);

	ret = gpiod_set_array_value_cansleep(fan->fans->ndescs, fan->fans->desc,
					     fan->fans->info, values);
	if (ret)
		return ret;

	if (state != fan->state)
		dev_dbg(fan->dev, "cooling state %lu -> %lu\n", fan->state, state);
	fan->state = state;
	return 0;
}

/* --- thermal cooling device ---------------------------------------------- */

static int opiz13_fan_get_max_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	struct opiz13_fan *fan = cdev->devdata;

	*state = fan->fans->ndescs;
	return 0;
}

static int opiz13_fan_get_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	struct opiz13_fan *fan = cdev->devdata;

	mutex_lock(&fan->lock);
	*state = fan->state;
	mutex_unlock(&fan->lock);
	return 0;
}

static int opiz13_fan_set_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long state)
{
	struct opiz13_fan *fan = cdev->devdata;
	int ret;

	if (state > fan->fans->ndescs)
		return -EINVAL;

	mutex_lock(&fan->lock);
	ret = opiz13_fan_apply(fan, state);
	mutex_unlock(&fan->lock);
	return ret;
}

static const struct thermal_cooling_device_ops opiz13_fan_cooling_ops = {
	.get_max_state = opiz13_fan_get_max_state,
	.get_cur_state = opiz13_fan_get_cur_state,
	.set_cur_state = opiz13_fan_set_cur_state,
};

/* --- platform driver ------------------------------------------------------ */

/* devm action: fans off when the driver goes away, after the cooling device. */
static void opiz13_fan_off(void *data)
{
	struct opiz13_fan *fan = data;

	mutex_lock(&fan->lock);
	opiz13_fan_apply(fan, 0);
	mutex_unlock(&fan->lock);
}

static int opiz13_fan_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *cdev;
	struct opiz13_fan *fan;
	int ret;

	fan = devm_kzalloc(dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;
	fan->dev = dev;

	ret = devm_mutex_init(dev, &fan->lock);
	if (ret)
		return ret;

	/* Requested low: every fan starts off. */
	fan->fans = devm_gpiod_get_array(dev, "fan", GPIOD_OUT_LOW);
	if (IS_ERR(fan->fans))
		return dev_err_probe(dev, PTR_ERR(fan->fans), "no fan-gpios\n");
	if (fan->fans->ndescs > 32)
		return dev_err_probe(dev, -EINVAL, "too many fans\n");

	/* Registered before the cooling device, so it runs after it is gone. */
	ret = devm_add_action_or_reset(dev, opiz13_fan_off, fan);
	if (ret)
		return ret;

	cdev = devm_thermal_of_cooling_device_register(dev, dev->of_node, "opiz13-fan",
						       fan, &opiz13_fan_cooling_ops);
	if (IS_ERR(cdev))
		return dev_err_probe(dev, PTR_ERR(cdev), "cooling device register failed\n");

	platform_set_drvdata(pdev, fan);
	dev_info(dev, "%u fans, cooling states 0..%u\n", fan->fans->ndescs, fan->fans->ndescs);
	return 0;
}

/* Fans off for reboot and power-off too, not only on unload. */
static void opiz13_fan_shutdown(struct platform_device *pdev)
{
	struct opiz13_fan *fan = platform_get_drvdata(pdev);

	if (fan)
		opiz13_fan_off(fan);
}

static const struct of_device_id opiz13_fan_of_match[] = {
	{ .compatible = "opiz13,fan" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, opiz13_fan_of_match);

static struct platform_driver opiz13_fan_driver = {
	.driver = {
		.name = "opiz13-fan",
		.of_match_table = opiz13_fan_of_match,
	},
	.probe = opiz13_fan_probe,
	.shutdown = opiz13_fan_shutdown,
};
module_platform_driver(opiz13_fan_driver);

MODULE_DESCRIPTION("OPiZ13 face board fans as a thermal cooling device");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
