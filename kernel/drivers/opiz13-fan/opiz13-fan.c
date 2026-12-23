// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-fan: the OPiZ13 face board fans, each with its own temperature curve.
 *
 * Each fan is a 2-pin 5 V fan on a low-side AP2302B MOSFET. Each fan node in
 * the device tree picks one of two ways to drive the gate:
 *
 *   pwms = <...>   hardware PWM (opiz13-pwm, the H616 PWM block) at the
 *                  period in the pwms cell. The boards are bodged so the gates
 *                  hang on PH0 (pwm3) and PH1 (pwm4), the debug header's UART0
 *                  pins (bringup/BODGES.md step 9). The overlay runs them at
 *                  5 Hz: these 2-pin fans stall at kHz rates, since chopping
 *                  their supply fast keeps restarting their own driver chip.
 *   gpios = <...>  software PWM on a plain GPIO, as the board was built:
 *                  FAN1 = PC5 (header 13), FAN2 = PC11 (header 12), neither
 *                  with a PWM function. An hrtimer flips the GPIO at the end
 *                  of every on and off phase (the pattern of the kernel's
 *                  pwm-gpio driver); 50 Hz by default, about 100 timer
 *                  interrupts a second per fan. The motor buzzes at that rate,
 *                  which is why the boards moved to the hardware way.
 *
 * Every second a work item reads a thermal zone (cpu-thermal by default) and
 * sets each fan's duty from its curve:
 *
 *   speed (0-255)
 *     255 |                      ________
 *         |                    /
 *     160 |            ______/
 *         |          /
 *     100 |   ______/
 *       0 |__/
 *         +---------------------------------- temperature
 *            45   50     55     62      70
 *
 * Points between are interpolated linearly; below the first point the speed is
 * the first point's, above the last the last point's. Falling temperatures use
 * the curve a few degrees late (hysteresis), so a fan does not start and stop
 * around one point. A fan starting from standstill gets one second at full
 * speed first, so it starts even at a low duty.
 *
 * Userspace sees a standard hwmon device (sensors, /sys/class/hwmon/hwmonN):
 *   temp1_input, temp1_label     the source temperature
 *   pwmN                         current duty 0-255 (writable in manual mode)
 *   pwmN_enable                  0 full speed, 1 manual, 2 curve (default)
 *   pwmN_freq                    PWM frequency in Hz, live. Software: 5-500
 *                                (default from opiz13,pwm-period-us). Hardware:
 *                                5-100000 (default from the pwms period cell)
 *   pwmN_auto_pointM_temp/_pwm   the curve, M = 1..5, editable live
 *
 * What a reader can follow here, top to bottom:
 *   1. PWM: hardware through the PWM API, or software with an hrtimer and a GPIO
 *   2. the curve: interpolation, hysteresis, spin-up
 *   3. the control loop: a delayed work item and a thermal zone
 *   4. hwmon: standard attributes plus the curve points
 *   5. device tree parsing and the platform driver
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/hwmon-sysfs.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/pwm.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#define FAN_MAX			2
#define CURVE_POINTS		5
#define PWM_MAX			255

#define DEFAULT_PERIOD_US	20000	/* 50 Hz */
#define DEFAULT_HYST_MC		3000	/* 3 C */
#define MIN_PHASE_NS		200000	/* shortest on or off phase: 200 us */
#define FREQ_MIN		5	/* pwmN_freq limits, Hz: periods of 200 ms to 2 ms */
#define FREQ_MAX		500
#define FREQ_HW_MAX		100000	/* hardware PWM: still 240 duty steps at 24 MHz */
#define DEFAULT_HW_PERIOD_NS	200000000	/* 5 Hz, if the pwms cell gives none */
#define KICK_TIME		HZ	/* full speed for 1 s when starting */
#define UPDATE_INTERVAL		HZ

enum fan_mode {
	MODE_FULL = 0,		/* hwmon convention: 0 = no control, full speed */
	MODE_MANUAL = 1,
	MODE_CURVE = 2,
};

struct curve_point {
	int temp;		/* millidegrees C */
	u8 pwm;			/* 0-255 */
};

struct opiz13_fan;

struct fan_channel {
	struct opiz13_fan *parent;
	bool present;
	struct pwm_device *pwm;		/* hardware PWM, or NULL: */
	struct gpio_desc *gpio;		/* software PWM on this GPIO */

	/* Software PWM. Touched from the hrtimer, so under a spinlock. */
	struct hrtimer timer;
	spinlock_t pwm_lock;
	bool level;
	ktime_t on_time, off_time;
	u64 period_ns;			/* PWM period; changed under parent->lock */

	/* Control. Under parent->lock. */
	u8 duty;			/* applied now */
	enum fan_mode mode;
	u8 manual;			/* pwmN in manual mode */
	struct curve_point curve[CURVE_POINTS];
	int t_eval;			/* temperature the curve is read at */
	unsigned long kick_until;	/* jiffies; 0 = no kick running */
};

struct opiz13_fan {
	struct device *dev;
	struct mutex lock;
	struct delayed_work work;
	struct thermal_zone_device *tz;
	const char *tz_name;
	u64 period_ns;
	int hyst;
	int temp;			/* last source temperature */
	bool temp_ok;
	unsigned int count;
	struct fan_channel ch[FAN_MAX];
};

/* --- 1. Software PWM ------------------------------------------------------ */

static enum hrtimer_restart fan_pwm_timer(struct hrtimer *t)
{
	struct fan_channel *ch = container_of(t, struct fan_channel, timer);
	ktime_t next;

	guard(spinlock_irqsave)(&ch->pwm_lock);

	ch->level = !ch->level;
	gpiod_set_value(ch->gpio, ch->level);
	next = ch->level ? ch->on_time : ch->off_time;
	hrtimer_forward(t, hrtimer_get_expires(t), next);
	return HRTIMER_RESTART;
}

/*
 * Applies a duty of 0-255. 0 and 255 are plain GPIO levels with the timer
 * stopped; anything between runs the timer, with both phases kept at least
 * MIN_PHASE_NS long. Process context only (it may wait for the timer).
 */
static void fan_set_duty(struct fan_channel *ch, u8 duty)
{
	u64 period = ch->period_ns;
	u64 on = div_u64(period * duty, PWM_MAX);

	/*
	 * Hardware: the PWM block does it all. Stays enabled at 0 %, so the
	 * output is a defined low rather than whatever a stopped channel shows.
	 */
	if (ch->pwm) {
		struct pwm_state st;
		int ret;

		pwm_init_state(ch->pwm, &st);
		st.period = period;
		st.duty_cycle = on;
		st.polarity = PWM_POLARITY_NORMAL;
		st.enabled = true;
		ret = pwm_apply_might_sleep(ch->pwm, &st);
		if (ret)
			dev_err_ratelimited(ch->parent->dev, "PWM apply failed: %d\n", ret);
		ch->duty = duty;
		return;
	}

	if (duty && on < MIN_PHASE_NS)
		on = MIN_PHASE_NS;
	if (duty < PWM_MAX && period - on < MIN_PHASE_NS)
		on = period - MIN_PHASE_NS;

	hrtimer_cancel(&ch->timer);

	scoped_guard(spinlock_irqsave, &ch->pwm_lock) {
		ch->on_time = ns_to_ktime(on);
		ch->off_time = ns_to_ktime(period - on);
		ch->level = duty > 0;
		gpiod_set_value(ch->gpio, ch->level);
	}
	ch->duty = duty;

	if (duty > 0 && duty < PWM_MAX)
		hrtimer_start(&ch->timer, ch->on_time, HRTIMER_MODE_REL);
}

/* --- 2. The curve ---------------------------------------------------------- */

static u8 curve_lookup(const struct curve_point *c, int temp)
{
	int i;

	if (temp <= c[0].temp)
		return c[0].pwm;

	for (i = 1; i < CURVE_POINTS; i++) {
		if (temp <= c[i].temp) {
			int dt = c[i].temp - c[i - 1].temp;
			int dp = c[i].pwm - c[i - 1].pwm;

			if (dt <= 0)
				return c[i].pwm;
			return c[i - 1].pwm + dp * (temp - c[i - 1].temp) / dt;
		}
	}
	return c[CURVE_POINTS - 1].pwm;
}

/*
 * Rising: read the curve at the temperature. Falling: let the reading lag by
 * up to the hysteresis, so the fan slows down a few degrees later than it
 * sped up.
 */
static u8 fan_curve_target(struct fan_channel *ch, int temp)
{
	int hyst = ch->parent->hyst;

	ch->t_eval = max(temp, min(ch->t_eval, temp + hyst));
	return curve_lookup(ch->curve, ch->t_eval);
}

/* Sets the fan's speed for its mode; parent->lock held. */
static void fan_update(struct fan_channel *ch)
{
	struct opiz13_fan *fan = ch->parent;
	u8 target;

	switch (ch->mode) {
	case MODE_FULL:
		target = PWM_MAX;
		break;
	case MODE_MANUAL:
		target = ch->manual;
		break;
	default:
		/* No temperature: run full rather than guess. */
		target = fan->temp_ok ? fan_curve_target(ch, fan->temp) : PWM_MAX;
		break;
	}

	/* Spin-up: from standstill to a partial speed, run full for a moment. */
	if (ch->kick_until && time_before(jiffies, ch->kick_until) && target)
		return;
	ch->kick_until = 0;
	if (ch->duty == 0 && target > 0 && target < PWM_MAX) {
		ch->kick_until = jiffies + KICK_TIME;
		target = PWM_MAX;
	}

	if (target != ch->duty)
		fan_set_duty(ch, target);
}

/* --- 3. Control loop --------------------------------------------------------- */

static void fan_read_temp(struct opiz13_fan *fan)
{
	int temp, ret;

	if (!fan->tz) {
		fan->tz = thermal_zone_get_zone_by_name(fan->tz_name);
		if (IS_ERR(fan->tz)) {
			fan->tz = NULL;
			fan->temp_ok = false;
			return;
		}
	}

	ret = thermal_zone_get_temp(fan->tz, &temp);
	if (ret) {
		if (fan->temp_ok)
			dev_warn(fan->dev, "can't read %s (%d): fans to full speed\n",
				 fan->tz_name, ret);
		fan->temp_ok = false;
		return;
	}
	fan->temp = temp;
	fan->temp_ok = true;
}

static void fan_work(struct work_struct *work)
{
	struct opiz13_fan *fan = container_of(to_delayed_work(work), struct opiz13_fan, work);
	unsigned int i;

	scoped_guard(mutex, &fan->lock) {
		fan_read_temp(fan);
		for (i = 0; i < fan->count; i++)
			fan_update(&fan->ch[i]);
	}

	schedule_delayed_work(&fan->work, UPDATE_INTERVAL);
}

/* --- 4. hwmon ------------------------------------------------------------------ */

static umode_t fan_is_visible(const void *data, enum hwmon_sensor_types type,
			      u32 attr, int channel)
{
	const struct opiz13_fan *fan = data;

	switch (type) {
	case hwmon_temp:
		return 0444;
	case hwmon_pwm:
		return channel < fan->count ? 0644 : 0;
	default:
		return 0;
	}
}

static int fan_read(struct device *dev, enum hwmon_sensor_types type, u32 attr,
		    int channel, long *val)
{
	struct opiz13_fan *fan = dev_get_drvdata(dev);

	guard(mutex)(&fan->lock);

	if (type == hwmon_temp && attr == hwmon_temp_input) {
		if (!fan->temp_ok)
			return -ENODATA;
		*val = fan->temp;
		return 0;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_input) {
		*val = fan->ch[channel].duty;
		return 0;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_enable) {
		*val = fan->ch[channel].mode;
		return 0;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_freq) {
		*val = div64_u64(NSEC_PER_SEC, fan->ch[channel].period_ns);
		return 0;
	}
	return -EOPNOTSUPP;
}

static int fan_read_string(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, const char **str)
{
	struct opiz13_fan *fan = dev_get_drvdata(dev);

	*str = fan->tz_name;
	return 0;
}

static int fan_write(struct device *dev, enum hwmon_sensor_types type, u32 attr,
		     int channel, long val)
{
	struct opiz13_fan *fan = dev_get_drvdata(dev);
	struct fan_channel *ch = &fan->ch[channel];

	guard(mutex)(&fan->lock);

	if (attr == hwmon_pwm_enable) {
		if (val < MODE_FULL || val > MODE_CURVE)
			return -EINVAL;
		ch->mode = val;
		if (ch->mode == MODE_MANUAL)
			ch->manual = ch->duty;	/* switch over without a jump */
		fan_update(ch);
		return 0;
	}
	if (attr == hwmon_pwm_input) {
		if (val < 0 || val > PWM_MAX)
			return -EINVAL;
		if (ch->mode != MODE_MANUAL)
			return -EBUSY;	/* set pwmN_enable to 1 first */
		ch->manual = val;
		fan_update(ch);
		return 0;
	}
	if (attr == hwmon_pwm_freq) {
		if (val < FREQ_MIN || val > (ch->pwm ? FREQ_HW_MAX : FREQ_MAX))
			return -EINVAL;
		ch->period_ns = div64_u64(NSEC_PER_SEC, val);
		fan_set_duty(ch, ch->duty);	/* restart at the new period */
		return 0;
	}
	return -EOPNOTSUPP;
}

static const struct hwmon_ops fan_hwmon_ops = {
	.is_visible = fan_is_visible,
	.read = fan_read,
	.read_string = fan_read_string,
	.write = fan_write,
};

static const struct hwmon_channel_info * const fan_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE | HWMON_PWM_FREQ,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE | HWMON_PWM_FREQ),
	NULL
};

static const struct hwmon_chip_info fan_chip_info = {
	.ops = &fan_hwmon_ops,
	.info = fan_hwmon_info,
};

/* Curve points: pwmN_auto_pointM_temp (millidegrees) and _pwm (0-255). */

static ssize_t point_temp_show(struct device *dev, struct device_attribute *da, char *buf)
{
	struct sensor_device_attribute_2 *a = to_sensor_dev_attr_2(da);
	struct opiz13_fan *fan = dev_get_drvdata(dev);

	guard(mutex)(&fan->lock);
	return sysfs_emit(buf, "%d\n", fan->ch[a->nr].curve[a->index].temp);
}

static ssize_t point_temp_store(struct device *dev, struct device_attribute *da,
				const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *a = to_sensor_dev_attr_2(da);
	struct opiz13_fan *fan = dev_get_drvdata(dev);
	struct curve_point *c = fan->ch[a->nr].curve;
	int i = a->index;
	long val;

	if (kstrtol(buf, 10, &val))
		return -EINVAL;

	guard(mutex)(&fan->lock);
	/* Points stay in order: between the neighbours' temperatures. */
	if ((i > 0 && val < c[i - 1].temp) || (i < CURVE_POINTS - 1 && val > c[i + 1].temp))
		return -EINVAL;
	c[i].temp = val;
	fan_update(&fan->ch[a->nr]);
	return count;
}

static ssize_t point_pwm_show(struct device *dev, struct device_attribute *da, char *buf)
{
	struct sensor_device_attribute_2 *a = to_sensor_dev_attr_2(da);
	struct opiz13_fan *fan = dev_get_drvdata(dev);

	guard(mutex)(&fan->lock);
	return sysfs_emit(buf, "%u\n", fan->ch[a->nr].curve[a->index].pwm);
}

static ssize_t point_pwm_store(struct device *dev, struct device_attribute *da,
			       const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *a = to_sensor_dev_attr_2(da);
	struct opiz13_fan *fan = dev_get_drvdata(dev);
	u8 val;

	if (kstrtou8(buf, 10, &val))
		return -EINVAL;

	guard(mutex)(&fan->lock);
	fan->ch[a->nr].curve[a->index].pwm = val;
	fan_update(&fan->ch[a->nr]);
	return count;
}

#define CURVE_POINT_ATTRS(ch, pt)							\
	static SENSOR_DEVICE_ATTR_2_RW(pwm##ch##_auto_point##pt##_temp, point_temp,	\
				       (ch) - 1, (pt) - 1);				\
	static SENSOR_DEVICE_ATTR_2_RW(pwm##ch##_auto_point##pt##_pwm, point_pwm,	\
				       (ch) - 1, (pt) - 1)

CURVE_POINT_ATTRS(1, 1); CURVE_POINT_ATTRS(1, 2); CURVE_POINT_ATTRS(1, 3);
CURVE_POINT_ATTRS(1, 4); CURVE_POINT_ATTRS(1, 5);
CURVE_POINT_ATTRS(2, 1); CURVE_POINT_ATTRS(2, 2); CURVE_POINT_ATTRS(2, 3);
CURVE_POINT_ATTRS(2, 4); CURVE_POINT_ATTRS(2, 5);

#define CURVE_POINT_REFS(ch, pt)						\
	&sensor_dev_attr_pwm##ch##_auto_point##pt##_temp.dev_attr.attr,		\
	&sensor_dev_attr_pwm##ch##_auto_point##pt##_pwm.dev_attr.attr

static struct attribute *fan_curve_attrs[] = {
	CURVE_POINT_REFS(1, 1), CURVE_POINT_REFS(1, 2), CURVE_POINT_REFS(1, 3),
	CURVE_POINT_REFS(1, 4), CURVE_POINT_REFS(1, 5),
	CURVE_POINT_REFS(2, 1), CURVE_POINT_REFS(2, 2), CURVE_POINT_REFS(2, 3),
	CURVE_POINT_REFS(2, 4), CURVE_POINT_REFS(2, 5),
	NULL
};

static umode_t fan_curve_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct opiz13_fan *fan = dev_get_drvdata(dev);

	/* Two attributes per point, CURVE_POINTS points per fan. */
	return n / (2 * CURVE_POINTS) < fan->count ? attr->mode : 0;
}

static const struct attribute_group fan_curve_group = {
	.attrs = fan_curve_attrs,
	.is_visible = fan_curve_visible,
};
__ATTRIBUTE_GROUPS(fan_curve);

/* --- 5. Device tree and platform driver ------------------------------------- */

/*
 * opiz13,curve = <temp pwm>, ... in millidegrees and 0-255, 2 to 5 points in
 * rising temperature order. Fewer than 5: the last point repeats.
 */
static int fan_parse_curve(struct device *dev, struct fwnode_handle *node,
			   struct fan_channel *ch)
{
	u32 raw[CURVE_POINTS * 2];
	int n, i;

	n = fwnode_property_count_u32(node, "opiz13,curve");
	if (n < 4 || n > CURVE_POINTS * 2 || n % 2)
		return dev_err_probe(dev, -EINVAL, "opiz13,curve needs 2 to %d <temp pwm> pairs\n",
				     CURVE_POINTS);
	fwnode_property_read_u32_array(node, "opiz13,curve", raw, n);

	for (i = 0; i < CURVE_POINTS; i++) {
		int j = min(i, n / 2 - 1);

		ch->curve[i].temp = raw[2 * j];
		ch->curve[i].pwm = min_t(u32, raw[2 * j + 1], PWM_MAX);
		if (i > 0 && ch->curve[i].temp < ch->curve[i - 1].temp)
			return dev_err_probe(dev, -EINVAL, "curve temperatures must rise\n");
	}
	return 0;
}

static void fan_stop(void *data)
{
	struct opiz13_fan *fan = data;
	unsigned int i;

	cancel_delayed_work_sync(&fan->work);
	guard(mutex)(&fan->lock);
	for (i = 0; i < fan->count; i++)
		fan_set_duty(&fan->ch[i], 0);
}

static int opiz13_fan_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fwnode_handle *child;
	struct device *hwmon;
	struct opiz13_fan *fan;
	u32 period_us = DEFAULT_PERIOD_US;
	u32 hyst = DEFAULT_HYST_MC;
	int ret;

	fan = devm_kzalloc(dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;
	fan->dev = dev;
	platform_set_drvdata(pdev, fan);

	ret = devm_mutex_init(dev, &fan->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&fan->work, fan_work);

	fan->tz_name = "cpu-thermal";
	device_property_read_string(dev, "opiz13,thermal-zone", &fan->tz_name);
	device_property_read_u32(dev, "opiz13,pwm-period-us", &period_us);
	device_property_read_u32(dev, "opiz13,hysteresis-millicelsius", &hyst);
	if (period_us < 2000 || period_us > 200000)
		return dev_err_probe(dev, -EINVAL, "pwm period %u us out of 2000..200000\n", period_us);
	fan->period_ns = (u64)period_us * NSEC_PER_USEC;
	fan->hyst = hyst;

	/*
	 * Each fan's number comes from its reg, never from node order: U-Boot
	 * applies overlays with libfdt, which adds every new child node in front
	 * of the ones already there, so an overlay's fan@0, fan@1 come out
	 * reversed in the live tree.
	 */
	device_for_each_child_node(dev, child) {
		struct fan_channel *ch;
		u32 idx;

		ret = fwnode_property_read_u32(child, "reg", &idx);
		if (ret) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret, "%pfwP: no reg\n", child);
		}
		if (idx >= FAN_MAX) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, -EINVAL, "%pfwP: reg %u, max %d\n", child, idx,
					     FAN_MAX - 1);
		}
		ch = &fan->ch[idx];
		if (ch->present) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, -EINVAL, "fan %u defined twice\n", idx);
		}
		ch->present = true;
		ch->parent = fan;
		ch->period_ns = fan->period_ns;
		ch->mode = MODE_CURVE;
		ch->t_eval = INT_MIN / 2;
		spin_lock_init(&ch->pwm_lock);

		if (fwnode_property_present(child, "pwms")) {
			/* Hardware PWM; may wait for opiz13-pwm to probe. */
			ch->pwm = devm_fwnode_pwm_get(dev, child, NULL);
			if (IS_ERR(ch->pwm)) {
				ret = PTR_ERR(ch->pwm);
				ch->pwm = NULL;
				fwnode_handle_put(child);
				return dev_err_probe(dev, ret, "fan %u: no PWM\n", idx);
			}
			/* The period from the pwms cell (not the hardware's current one). */
			struct pwm_args args;

			pwm_get_args(ch->pwm, &args);
			ch->period_ns = args.period ?: DEFAULT_HW_PERIOD_NS;
			fan_set_duty(ch, 0);	/* defined low from now on */
		} else {
			/* Requested low: every fan starts off. */
			ch->gpio = devm_fwnode_gpiod_get(dev, child, NULL, GPIOD_OUT_LOW,
							 "opiz13-fan");
			if (IS_ERR(ch->gpio)) {
				ret = PTR_ERR(ch->gpio);
				ch->gpio = NULL;
				fwnode_handle_put(child);
				return dev_err_probe(dev, ret, "fan %u: neither pwms nor gpios\n",
						     idx);
			}
			/* The timer flips it from interrupt context. */
			if (gpiod_cansleep(ch->gpio)) {
				fwnode_handle_put(child);
				return dev_err_probe(dev, -EINVAL, "fan %u: GPIO can sleep\n", idx);
			}
			hrtimer_setup(&ch->timer, fan_pwm_timer, CLOCK_MONOTONIC,
				      HRTIMER_MODE_REL);
		}

		ret = fan_parse_curve(dev, child, ch);
		if (ret) {
			fwnode_handle_put(child);
			return ret;
		}
		fan->count++;
	}
	if (!fan->count)
		return dev_err_probe(dev, -EINVAL, "no fan child nodes\n");
	/* hwmon numbers channels 0..count-1: no gaps. */
	for (unsigned int i = 0; i < fan->count; i++)
		if (!fan->ch[i].present)
			return dev_err_probe(dev, -EINVAL, "fan %u missing (reg must run 0..%u)\n",
					     i, fan->count - 1);

	/* Stops the loop and the fans; runs after the hwmon device is gone. */
	ret = devm_add_action_or_reset(dev, fan_stop, fan);
	if (ret)
		return ret;

	hwmon = devm_hwmon_device_register_with_info(dev, "opiz13_fan", fan, &fan_chip_info,
						     fan_curve_groups);
	if (IS_ERR(hwmon))
		return dev_err_probe(dev, PTR_ERR(hwmon), "hwmon register failed\n");

	schedule_delayed_work(&fan->work, 0);
	for (unsigned int i = 0; i < fan->count; i++)
		dev_info(dev, "fan %u: %s PWM at %llu Hz, curve on %s\n", i,
			 fan->ch[i].pwm ? "hardware" : "software",
			 div64_u64(NSEC_PER_SEC, fan->ch[i].period_ns), fan->tz_name);
	return 0;
}

/* Fans off for reboot and power-off too. */
static void opiz13_fan_shutdown(struct platform_device *pdev)
{
	fan_stop(platform_get_drvdata(pdev));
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

MODULE_DESCRIPTION("OPiZ13 face board fans: software PWM and temperature curves");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
