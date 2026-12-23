// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-pwm: the Allwinner H616 PWM controller as a Linux PWM chip.
 *
 * Mainline 6.18 has no driver for this block (pwm-sun4i covers the older
 * one), so the fans' hardware PWM needs its own. On the Orange Pi Zero 2 the
 * only PWM pins that reach a header are PH0 (pwm3) and PH1 (pwm4), on the
 * 3-pin debug header where UART0 normally lives; the face board's fans are
 * wired there (bringup/BODGES.md step 9), so this driver drives them with
 * exact hardware timing instead of opiz13-fan's software PWM. They run at
 * 5 Hz: these 2-pin fans stall at kHz rates (the step has the details).
 *
 * The block, at 0x0300a000 (H616 user manual, PWM chapter):
 *
 *   6 channels in 3 pairs (0/1, 2/3, 4/5). Each pair shares a clock:
 *     PCCR(pair) 0x20 + 4 * pair
 *       [8:7] source: 0 = OSC24M, 1 = APB1     [4] gate (clock on)
 *       [5 + ch % 2] bypass (clock straight out) [3:0] DIV_M: divide by 2^M
 *   PER 0x40: bit n enables channel n.
 *   Per channel:
 *     PCR(ch) 0x60 + 0x20 * ch: [7:0] PRESCAL_K: divide by K + 1,
 *                              [8] active state: 1 = active high
 *     PPR(ch) 0x64 + 0x20 * ch: [31:16] period in cycles - 1,
 *                              [15:0] active cycles (the duty)
 *
 * This driver keeps it simple: every pair runs from OSC24M (the "mod" clock
 * in the device tree) with DIV_M = 0, so channels in a pair never disturb
 * each other, and each channel picks its own K so the period fits 16 bits:
 *
 *   cycles = period * 24 MHz / K, K = 1..256
 *   (25 kHz: K = 1, 960 cycles; the fans' 5 Hz: K = 74, 64864 cycles)
 *
 * That covers about 1.4 Hz to 12 MHz, with duty steps of one cycle. Periods
 * are rounded down and duty cycles too, as the PWM API asks.
 *
 * Reference for the register layout: Richard Genoud's (Bootlin) H616 PWM
 * series for mainline, v7 (pwm-sun8i), which this was checked against; that
 * driver also offers the clock outputs and bypass this one leaves out.
 *
 * What a reader can follow here, top to bottom:
 *   1. registers
 *   2. apply: state -> K, period, duty -> registers
 *   3. get_state: registers -> state
 *   4. probe: clocks, reset, chip
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <linux/time64.h>

#define H616_PWM_CHANNELS	6

/* --- 1. Registers ----------------------------------------------------------- */

#define PWM_PCCR(pair)		(0x20 + 4 * (pair))
#define  PCCR_SRC		GENMASK(8, 7)	/* 0 = OSC24M */
#define  PCCR_BYPASS(ch)	BIT(5 + ((ch) & 1))
#define  PCCR_GATE		BIT(4)
#define  PCCR_DIV_M		GENMASK(3, 0)
#define PWM_PER			0x40
#define PWM_PCR(ch)		(0x60 + 0x20 * (ch))
#define  PCR_PRESCAL_K		GENMASK(7, 0)
#define  PCR_ACT_HIGH		BIT(8)
#define PWM_PPR(ch)		(0x64 + 0x20 * (ch))
#define  PPR_ENTIRE		GENMASK(31, 16)	/* period - 1 */
#define  PPR_ACT		GENMASK(15, 0)

#define K_MAX			256
#define CYCLES_MAX		0xffff		/* so 100 % duty still fits PPR_ACT */

struct h616_pwm {
	void __iomem *base;
	struct clk *mod;
	spinlock_t lock;	/* PCCR and PER are shared between channels */
};

static struct h616_pwm *to_h616(struct pwm_chip *chip)
{
	return pwmchip_get_drvdata(chip);
}

/* --- 2. apply ------------------------------------------------------------------ */

static void h616_disable(struct h616_pwm *p, unsigned int ch)
{
	u32 per;

	guard(spinlock_irqsave)(&p->lock);
	per = readl(p->base + PWM_PER) & ~BIT(ch);
	writel(per, p->base + PWM_PER);
	/* Last one of the pair off: stop its clock too. */
	if (!(per & (BIT(ch & ~1) | BIT(ch | 1)))) {
		u32 pccr = readl(p->base + PWM_PCCR(ch / 2)) & ~PCCR_GATE;

		writel(pccr, p->base + PWM_PCCR(ch / 2));
	}
}

static int h616_apply(struct pwm_chip *chip, struct pwm_device *pwm,
		      const struct pwm_state *state)
{
	struct h616_pwm *p = to_h616(chip);
	unsigned int ch = pwm->hwpwm;
	u64 rate = clk_get_rate(p->mod);
	u64 ticks, cycles, act, k;
	u32 pccr, pcr;

	if (!state->enabled) {
		h616_disable(p, ch);
		return 0;
	}

	/* Period in clock ticks, rounded down; too long is clamped to the longest. */
	ticks = mul_u64_u64_div_u64(state->period, rate, NSEC_PER_SEC);
	if (ticks < 2)
		return -EINVAL;
	k = clamp_t(u64, DIV_ROUND_UP_ULL(ticks, CYCLES_MAX), 1, K_MAX);
	cycles = min_t(u64, div64_u64(ticks, k), CYCLES_MAX);
	act = min_t(u64, mul_u64_u64_div_u64(state->duty_cycle, rate, NSEC_PER_SEC * k),
		    cycles);

	pcr = FIELD_PREP(PCR_PRESCAL_K, k - 1);
	if (state->polarity == PWM_POLARITY_NORMAL)
		pcr |= PCR_ACT_HIGH;

	guard(spinlock_irqsave)(&p->lock);

	/* The pair's clock: OSC24M, undivided, gated on, this channel not bypassed. */
	pccr = readl(p->base + PWM_PCCR(ch / 2));
	pccr &= ~(PCCR_SRC | PCCR_DIV_M | PCCR_BYPASS(ch));
	pccr |= PCCR_GATE;
	writel(pccr, p->base + PWM_PCCR(ch / 2));

	writel(pcr, p->base + PWM_PCR(ch));
	writel(FIELD_PREP(PPR_ENTIRE, cycles - 1) | FIELD_PREP(PPR_ACT, act),
	       p->base + PWM_PPR(ch));
	writel(readl(p->base + PWM_PER) | BIT(ch), p->base + PWM_PER);
	return 0;
}

/* --- 3. get_state ------------------------------------------------------------------ */

static int h616_get_state(struct pwm_chip *chip, struct pwm_device *pwm,
			  struct pwm_state *state)
{
	struct h616_pwm *p = to_h616(chip);
	unsigned int ch = pwm->hwpwm;
	u64 rate = clk_get_rate(p->mod);
	u32 pccr, per, pcr, ppr;
	u64 k, cycles, act;

	scoped_guard(spinlock_irqsave, &p->lock) {
		pccr = readl(p->base + PWM_PCCR(ch / 2));
		per = readl(p->base + PWM_PER);
		pcr = readl(p->base + PWM_PCR(ch));
		ppr = readl(p->base + PWM_PPR(ch));
	}

	state->enabled = (per & BIT(ch)) && (pccr & PCCR_GATE);
	state->polarity = pcr & PCR_ACT_HIGH ? PWM_POLARITY_NORMAL : PWM_POLARITY_INVERSED;
	if (!rate) {
		state->period = 0;
		state->duty_cycle = 0;
		return 0;
	}

	/* Rounded up, so applying what we read gives the same registers back. */
	k = (u64)(FIELD_GET(PCR_PRESCAL_K, pcr) + 1) << FIELD_GET(PCCR_DIV_M, pccr);
	cycles = FIELD_GET(PPR_ENTIRE, ppr) + 1;
	act = min_t(u64, FIELD_GET(PPR_ACT, ppr), cycles);
	state->period = DIV64_U64_ROUND_UP(cycles * k * NSEC_PER_SEC, rate);
	state->duty_cycle = DIV64_U64_ROUND_UP(act * k * NSEC_PER_SEC, rate);
	return 0;
}

static const struct pwm_ops h616_pwm_ops = {
	.apply = h616_apply,
	.get_state = h616_get_state,
};

/* --- 4. Probe ------------------------------------------------------------------------ */

static int h616_pwm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reset_control *rst;
	struct pwm_chip *chip;
	struct h616_pwm *p;
	struct clk *bus;
	int ret;

	chip = devm_pwmchip_alloc(dev, H616_PWM_CHANNELS, sizeof(*p));
	if (IS_ERR(chip))
		return PTR_ERR(chip);
	p = to_h616(chip);
	spin_lock_init(&p->lock);

	p->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);

	bus = devm_clk_get_enabled(dev, "bus");
	if (IS_ERR(bus))
		return dev_err_probe(dev, PTR_ERR(bus), "no bus clock\n");
	p->mod = devm_clk_get_enabled(dev, "mod");
	if (IS_ERR(p->mod))
		return dev_err_probe(dev, PTR_ERR(p->mod), "no mod clock (OSC24M)\n");
	if (clk_get_rate(p->mod) != 24000000)
		dev_warn(dev, "mod clock at %lu Hz; PCCR source is OSC24M\n",
			 clk_get_rate(p->mod));

	/* Shared: the AC300 Ethernet PHY's clock comes from this block too. */
	rst = devm_reset_control_get_shared_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "no reset\n");

	chip->ops = &h616_pwm_ops;
	ret = devm_pwmchip_add(dev, chip);
	if (ret)
		return dev_err_probe(dev, ret, "pwmchip add failed\n");

	dev_info(dev, "H616 PWM: %d channels from %lu Hz\n", H616_PWM_CHANNELS,
		 clk_get_rate(p->mod));
	return 0;
}

static const struct of_device_id h616_pwm_of_match[] = {
	{ .compatible = "opiz13,h616-pwm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, h616_pwm_of_match);

static struct platform_driver h616_pwm_driver = {
	.driver = {
		.name = "opiz13-pwm",
		.of_match_table = h616_pwm_of_match,
	},
	.probe = h616_pwm_probe,
};
module_platform_driver(h616_pwm_driver);

MODULE_DESCRIPTION("Allwinner H616 PWM controller (OPiZ13 fans)");
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
