/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * opiz13-595: what the 74AHCT595 driver offers the LED chain behind its Q7S.
 *
 * The 595 driver owns the hardware path (SPI1 CS0, MR#, the latch, the 3V3
 * rail). A child device of the 595 (leds-opiz13) finds its parent with
 * opiz13_595_get() and streams its frames through it.
 */
#ifndef OPIZ13_595_H
#define OPIZ13_595_H

#include <linux/types.h>

struct device;
struct opiz13_595;

/*
 * Every byte goes out at this rate: the LED encoding depends on it (4 SPI
 * bits per LED bit, 312.5 ns each, verified on board 1 with opiz13-bench).
 */
#define OPIZ13_595_SPI_HZ	3200000

/* The 595 that @child hangs under in the device tree, or ERR_PTR(-ENODEV). */
struct opiz13_595 *opiz13_595_get(struct device *child);

/*
 * Shifts @len bytes through the 595 to Q7S, flushed by the 595's own state
 * byte, then re-latches the outputs. @lit says whether the stream lights any
 * LED: while something is lit, the 595 holds the 3V3 rail on (power before
 * bus). A stream with @lit false may be skipped when the rail is off, since
 * the chain was already sent dark before the rail went. Can sleep.
 */
int opiz13_595_stream(struct opiz13_595 *sr, const u8 *data, size_t len, bool lit);

#endif /* OPIZ13_595_H */
