// SPDX-License-Identifier: GPL-2.0-only
/*
 * opiz13-oled: DRM driver for the OPiZ13 face board's 1.3" OLED.
 *
 * The panel is a 128x64 SH1106 on SPI1 chip select 1 of an Orange Pi Zero 2,
 * with a data/command line (PC8) and a reset line (PC14). It is powered from
 * the face board's switched 3V3 rail, which is off at boot.
 *
 * Derived from the kernel's ssd130x driver (drivers/gpu/drm/solomon,
 * v6.18.64), Copyright 2022 Red Hat Inc., Javier Martinez Canillas, itself
 * based on ssd1307fb.c, Copyright 2012 Free Electrons. Trimmed to one
 * controller and one bus, and changed to keep this board's power rule:
 *
 *   Power before bus. While the rail is off, every line into the panel is
 *   held low, so nothing feeds the unpowered rail through an input pin.
 *   On enable: rail on, wait, release reset, initialise. On disable: display
 *   off, reset and D/C low, then rail off.
 *
 * What a reader can follow here, top to bottom:
 *   1. talking to the panel: commands and data over SPI with a D/C line
 *   2. power and init: the sequence above, and the SH1106 init commands
 *   3. drawing: XRGB8888 framebuffer -> 1 bit per pixel -> 8-pixel pages
 *   4. the DRM pipeline: plane, CRTC, encoder, connector, and the fbdev
 *      emulation that gives /dev/fb0
 *   5. contrast as a backlight device (/sys/class/backlight), and the
 *      panel frame rate in sysfs (panel_clock, panel_precharge)
 *   6. SPI driver glue and device tree matching
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_rect.h>

#define DRIVER_NAME	"opiz13-oled"
#define DRIVER_DESC	"OPiZ13 face board OLED (SH1106 over SPI)"
#define DRIVER_MAJOR	1
#define DRIVER_MINOR	0

/* Panel geometry. The SH1106 has 132 columns of RAM; the glass shows 128. */
#define OLED_WIDTH		128
#define OLED_HEIGHT		64
#define OLED_COL_OFFSET		2
#define OLED_PAGE_HEIGHT	8
#define OLED_PAGES		(OLED_HEIGHT / OLED_PAGE_HEIGHT)

/* SH1106 commands (datasheet section "Commands"). */
#define SH1106_COL_LOW		0x00	/* | low nibble of the column address */
#define SH1106_COL_HIGH		0x10	/* | high nibble of the column address */
#define SH1106_START_LINE	0x40	/* | display start line 0..63 */
#define SH1106_CONTRAST		0x81	/* + 1 byte */
#define SH1106_SEG_REMAP	0xa0	/* | 1: column 131 is segment 0 */
#define SH1106_ENTIRE_OFF	0xa4	/* show RAM, not all pixels on */
#define SH1106_NORMAL		0xa6	/* not inverted */
#define SH1106_MULTIPLEX	0xa8	/* + 1 byte: rows - 1 */
#define SH1106_DCDC		0xad	/* + 1 byte: 0x8b = DC-DC on */
#define SH1106_DISPLAY_OFF	0xae
#define SH1106_DISPLAY_ON	0xaf
#define SH1106_PAGE		0xb0	/* | page 0..7 */
#define SH1106_COM_SCAN		0xc0	/* | 0x08: scan COM[N-1] -> COM0 */
#define SH1106_OFFSET		0xd3	/* + 1 byte */
#define SH1106_CLOCK		0xd5	/* + 1 byte: divide ratio, oscillator */
#define SH1106_PRECHARGE	0xd9	/* + 1 byte */
#define SH1106_COM_PINS		0xda	/* + 1 byte */
#define SH1106_VCOMH		0xdb	/* + 1 byte */

#define OLED_DEFAULT_CONTRAST	0xcf
#define OLED_MAX_CONTRAST	255
/*
 * Frame rate defaults: the values proven at bring-up, oscillator +15 %, divide
 * 1, row periods discharge 15 + pre-charge 1 clocks: about 98 Hz by the
 * datasheet estimate. Faster settings (0xf0, 0x22) looked worse on the console
 * and did not help on camera: the banding there came from a flickering room
 * lamp, not the panel.
 */
#define OLED_DEFAULT_CLOCK	0x80
#define OLED_DEFAULT_PRECHARGE	0xf1

/* Rail ramp time: the JW5026 buck's soft start plus the panel's own reset. */
#define OLED_RAIL_SETTLE_US	10000

struct oled_device {
	struct drm_device drm;
	struct spi_device *spi;

	struct drm_display_mode mode;
	struct drm_plane primary_plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	struct gpio_desc *dc;		/* low = command, high = data */
	struct gpio_desc *reset;	/* active low in the device tree */
	struct regulator *vcc;		/* the face board 3V3 rail */
	struct backlight_device *bl;

	bool rotate_180;
	u8 contrast;
	u8 clock;		/* D5h: oscillator (7:4), divide ratio - 1 (3:0) */
	u8 precharge;		/* D9h: discharge (7:4), pre-charge (3:0), DCLKs */

	struct mutex lock;	/* one transfer at a time; guards powered */
	bool powered;
};

struct oled_crtc_state {
	struct drm_crtc_state base;
	/* One page of pixels in the panel's format, ready to send. */
	u8 *page_buf;
};

struct oled_plane_state {
	struct drm_shadow_plane_state base;
	/* The framebuffer converted to 1 bit per pixel (DRM_FORMAT_R1). */
	u8 *mono;
};

static inline struct oled_device *drm_to_oled(struct drm_device *drm)
{
	return container_of(drm, struct oled_device, drm);
}

static inline struct oled_crtc_state *to_oled_crtc_state(struct drm_crtc_state *state)
{
	return container_of(state, struct oled_crtc_state, base);
}

static inline struct oled_plane_state *to_oled_plane_state(struct drm_plane_state *state)
{
	return container_of(state, struct oled_plane_state, base.base);
}

/* --- 1. Talking to the panel ---------------------------------------------- */

/*
 * One transfer: D/C, then the bytes. oled->lock makes the pair atomic, since
 * commands also come from outside the DRM pipeline (backlight, sysfs).
 */
static int __oled_write(struct oled_device *oled, int dc, const u8 *buf, size_t len)
{
	gpiod_set_value_cansleep(oled->dc, dc);
	return spi_write(oled->spi, buf, len);
}

static int oled_write_cmds(struct oled_device *oled, const u8 *cmds, size_t len)
{
	guard(mutex)(&oled->lock);
	return __oled_write(oled, 0, cmds, len);
}

static int oled_write_data(struct oled_device *oled, const u8 *data, size_t len)
{
	guard(mutex)(&oled->lock);
	return __oled_write(oled, 1, data, len);
}

/*
 * Commands from outside the DRM pipeline: sent only while the panel is
 * powered (power before bus), otherwise oled_init applies the stored value
 * on the next enable.
 */
static int oled_write_cmds_live(struct oled_device *oled, const u8 *cmds, size_t len)
{
	guard(mutex)(&oled->lock);
	if (!oled->powered)
		return 0;
	return __oled_write(oled, 0, cmds, len);
}

/* Points the RAM write address at page @page, panel column @x. */
static int oled_set_pos(struct oled_device *oled, unsigned int page, unsigned int x)
{
	unsigned int col = x + OLED_COL_OFFSET;
	const u8 cmds[] = {
		SH1106_PAGE | page,
		SH1106_COL_LOW | (col & 0x0f),
		SH1106_COL_HIGH | (col >> 4),
	};

	return oled_write_cmds(oled, cmds, sizeof(cmds));
}

/* --- 2. Power and init ---------------------------------------------------- */

static int oled_power_on(struct oled_device *oled)
{
	struct device *dev = &oled->spi->dev;
	int ret;

	guard(mutex)(&oled->lock);
	if (oled->powered)
		return 0;

	/* Rail first, with reset still held (low) and D/C low. */
	ret = regulator_enable(oled->vcc);
	if (ret) {
		dev_err(dev, "failed to switch the 3V3 rail on: %d\n", ret);
		return ret;
	}
	fsleep(OLED_RAIL_SETTLE_US);

	/* Then let the controller out of reset. */
	gpiod_set_value_cansleep(oled->reset, 0);
	fsleep(100);

	oled->powered = true;
	return 0;
}

static void oled_power_off(struct oled_device *oled)
{
	guard(mutex)(&oled->lock);
	if (!oled->powered)
		return;

	/* Bus lines low before the rail goes. */
	gpiod_set_value_cansleep(oled->reset, 1);
	gpiod_set_value_cansleep(oled->dc, 0);
	regulator_disable(oled->vcc);

	oled->powered = false;
}

/* The sequence opiz13-bench proved on the board. */
static int oled_init(struct oled_device *oled)
{
	const u8 cmds[] = {
		SH1106_DISPLAY_OFF,
		SH1106_CLOCK, oled->clock,		/* frame rate: see panel_clock */
		SH1106_MULTIPLEX, OLED_HEIGHT - 1,
		SH1106_OFFSET, 0x00,
		SH1106_START_LINE | 0,
		SH1106_SEG_REMAP | (oled->rotate_180 ? 0 : 1),
		SH1106_COM_SCAN | (oled->rotate_180 ? 0x00 : 0x08),
		SH1106_COM_PINS, 0x12,			/* alternative COM pin layout */
		SH1106_CONTRAST, oled->contrast,
		SH1106_PRECHARGE, oled->precharge,
		SH1106_VCOMH, 0x40,
		SH1106_ENTIRE_OFF,
		SH1106_NORMAL,
		SH1106_DCDC, 0x8b,			/* DC-DC on */
	};

	return oled_write_cmds(oled, cmds, sizeof(cmds));
}

/* --- 3. Drawing ----------------------------------------------------------- */

/*
 * The panel's RAM is 8 pages of 8 rows. Each data byte is one column of one
 * page, least significant bit at the top:
 *
 *   page 0: byte for column 0 = rows 0..7 of column 0, then column 1, ...
 *
 * @mono holds the converted rectangle as R1: rows of pixels, 8 pixels per
 * byte, least significant bit on the left, @pitch bytes per row.
 */
static int oled_update_rect(struct oled_device *oled, const struct drm_rect *rect,
			    const u8 *mono, unsigned int pitch, u8 *page_buf)
{
	unsigned int x = rect->x1;
	unsigned int width = drm_rect_width(rect);
	unsigned int first_page = rect->y1 / OLED_PAGE_HEIGHT;
	unsigned int pages = DIV_ROUND_UP(drm_rect_height(rect), OLED_PAGE_HEIGHT);
	unsigned int p, col, bit;
	int ret;

	for (p = 0; p < pages; p++) {
		for (col = 0; col < width; col++) {
			u8 data = 0;

			for (bit = 0; bit < OLED_PAGE_HEIGHT; bit++) {
				unsigned int row = p * OLED_PAGE_HEIGHT + bit;
				u8 byte = mono[row * pitch + col / 8];

				data |= ((byte >> (col % 8)) & 1) << bit;
			}
			page_buf[col] = data;
		}

		ret = oled_set_pos(oled, first_page + p, x);
		if (ret)
			return ret;
		ret = oled_write_data(oled, page_buf, width);
		if (ret)
			return ret;
	}

	return 0;
}

static void oled_clear(struct oled_device *oled, u8 *page_buf)
{
	unsigned int p;

	memset(page_buf, 0, OLED_WIDTH);
	for (p = 0; p < OLED_PAGES; p++) {
		if (oled_set_pos(oled, p, 0) || oled_write_data(oled, page_buf, OLED_WIDTH))
			return;
	}
}

static int oled_fb_blit_rect(struct drm_framebuffer *fb, const struct iosys_map *vmap,
			     struct drm_rect *rect, u8 *mono, u8 *page_buf,
			     struct drm_format_conv_state *fmtcnv_state)
{
	struct oled_device *oled = drm_to_oled(fb->dev);
	struct iosys_map dst;
	unsigned int pitch;
	int ret;

	/* Whole pages only: round the rectangle out to 8-row boundaries. */
	rect->y1 = round_down(rect->y1, OLED_PAGE_HEIGHT);
	rect->y2 = min_t(unsigned int, round_up(rect->y2, OLED_PAGE_HEIGHT), OLED_HEIGHT);

	pitch = DIV_ROUND_UP(drm_rect_width(rect), 8);

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		return ret;

	iosys_map_set_vaddr(&dst, mono);
	drm_fb_xrgb8888_to_mono(&dst, &pitch, vmap, fb, rect, fmtcnv_state);

	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	return oled_update_rect(oled, rect, mono, pitch, page_buf);
}

/* --- 4. DRM pipeline ------------------------------------------------------ */

static int oled_plane_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct oled_plane_state *oled_state = to_oled_plane_state(plane_state);
	struct drm_shadow_plane_state *shadow = &oled_state->base;
	struct drm_crtc_state *crtc_state = NULL;
	const struct drm_format_info *fi;
	unsigned int pitch;
	int ret;

	if (plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state, plane_state->crtc);

	ret = drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret)
		return ret;
	if (!plane_state->visible)
		return 0;

	fi = drm_format_info(DRM_FORMAT_R1);
	if (!fi)
		return -EINVAL;
	pitch = drm_format_info_min_pitch(fi, 0, OLED_WIDTH);

	/* Scratch space for the XRGB8888 -> R1 conversion. */
	if (!drm_format_conv_state_reserve(&shadow->fmtcnv_state, pitch, GFP_KERNEL))
		return -ENOMEM;

	oled_state->mono = kcalloc(pitch, OLED_HEIGHT, GFP_KERNEL);
	if (!oled_state->mono)
		return -ENOMEM;

	return 0;
}

static void oled_plane_atomic_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(plane_state);
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, plane_state->crtc);
	struct oled_crtc_state *oled_crtc_state = to_oled_crtc_state(crtc_state);
	struct oled_plane_state *oled_plane_state = to_oled_plane_state(plane_state);
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_device *drm = plane->dev;
	struct drm_rect clip, damage;
	int idx;

	if (!drm_dev_enter(drm, &idx))
		return;

	/* Only send what changed. */
	drm_atomic_helper_damage_iter_init(&iter, old_state, plane_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		clip = plane_state->dst;
		if (!drm_rect_intersect(&clip, &damage))
			continue;
		oled_fb_blit_rect(fb, &shadow->data[0], &clip, oled_plane_state->mono,
				  oled_crtc_state->page_buf, &shadow->fmtcnv_state);
	}

	drm_dev_exit(idx);
}

static void oled_plane_atomic_disable(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_device *drm = plane->dev;
	struct oled_device *oled = drm_to_oled(drm);
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int idx;

	if (!plane_state->crtc || !oled->powered)
		return;

	crtc_state = drm_atomic_get_new_crtc_state(state, plane_state->crtc);

	if (!drm_dev_enter(drm, &idx))
		return;
	oled_clear(oled, to_oled_crtc_state(crtc_state)->page_buf);
	drm_dev_exit(idx);
}

static void oled_plane_reset(struct drm_plane *plane)
{
	struct oled_plane_state *state;

	WARN_ON(plane->state);

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return;

	__drm_gem_reset_shadow_plane(plane, &state->base);
}

static struct drm_plane_state *oled_plane_duplicate_state(struct drm_plane *plane)
{
	struct oled_plane_state *old_state, *state;

	if (WARN_ON(!plane->state))
		return NULL;

	old_state = to_oled_plane_state(plane->state);
	state = kmemdup(old_state, sizeof(*state), GFP_KERNEL);
	if (!state)
		return NULL;

	/* Allocated again in atomic_check. */
	state->mono = NULL;

	__drm_gem_duplicate_shadow_plane_state(plane, &state->base);

	return &state->base.base;
}

static void oled_plane_destroy_state(struct drm_plane *plane, struct drm_plane_state *state)
{
	struct oled_plane_state *oled_state = to_oled_plane_state(state);

	kfree(oled_state->mono);
	__drm_gem_destroy_shadow_plane_state(&oled_state->base);
	kfree(oled_state);
}

static const struct drm_plane_helper_funcs oled_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = oled_plane_atomic_check,
	.atomic_update = oled_plane_atomic_update,
	.atomic_disable = oled_plane_atomic_disable,
};

static const struct drm_plane_funcs oled_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.reset = oled_plane_reset,
	.atomic_duplicate_state = oled_plane_duplicate_state,
	.atomic_destroy_state = oled_plane_destroy_state,
	.destroy = drm_plane_cleanup,
};

static enum drm_mode_status oled_crtc_mode_valid(struct drm_crtc *crtc,
						 const struct drm_display_mode *mode)
{
	if (mode->hdisplay != OLED_WIDTH && mode->vdisplay != OLED_HEIGHT)
		return MODE_ONE_SIZE;
	if (mode->hdisplay != OLED_WIDTH)
		return MODE_ONE_WIDTH;
	if (mode->vdisplay != OLED_HEIGHT)
		return MODE_ONE_HEIGHT;
	return MODE_OK;
}

static int oled_crtc_atomic_check(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct oled_crtc_state *oled_state = to_oled_crtc_state(crtc_state);
	int ret;

	ret = drm_crtc_helper_atomic_check(crtc, state);
	if (ret)
		return ret;

	oled_state->page_buf = kmalloc(OLED_WIDTH, GFP_KERNEL);
	if (!oled_state->page_buf)
		return -ENOMEM;

	return 0;
}

static void oled_crtc_reset(struct drm_crtc *crtc)
{
	struct oled_crtc_state *state;

	if (crtc->state)
		crtc->funcs->atomic_destroy_state(crtc, crtc->state);

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (state)
		__drm_atomic_helper_crtc_reset(crtc, &state->base);
}

static struct drm_crtc_state *oled_crtc_duplicate_state(struct drm_crtc *crtc)
{
	struct oled_crtc_state *old_state, *state;

	if (WARN_ON(!crtc->state))
		return NULL;

	old_state = to_oled_crtc_state(crtc->state);
	state = kmemdup(old_state, sizeof(*state), GFP_KERNEL);
	if (!state)
		return NULL;

	/* Allocated again in atomic_check. */
	state->page_buf = NULL;

	__drm_atomic_helper_crtc_duplicate_state(crtc, &state->base);

	return &state->base;
}

static void oled_crtc_destroy_state(struct drm_crtc *crtc, struct drm_crtc_state *state)
{
	struct oled_crtc_state *oled_state = to_oled_crtc_state(state);

	kfree(oled_state->page_buf);
	__drm_atomic_helper_crtc_destroy_state(state);
	kfree(oled_state);
}

/*
 * The CRTC has no timing of its own: screen updates happen in the plane's
 * atomic_update, and power in the encoder below.
 */
static const struct drm_crtc_helper_funcs oled_crtc_helper_funcs = {
	.mode_valid = oled_crtc_mode_valid,
	.atomic_check = oled_crtc_atomic_check,
};

static const struct drm_crtc_funcs oled_crtc_funcs = {
	.reset = oled_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = oled_crtc_duplicate_state,
	.atomic_destroy_state = oled_crtc_destroy_state,
};

static void oled_encoder_atomic_enable(struct drm_encoder *encoder,
				       struct drm_atomic_state *state)
{
	struct oled_device *oled = drm_to_oled(encoder->dev);
	const u8 on = SH1106_DISPLAY_ON;

	if (oled_power_on(oled))
		return;

	if (oled_init(oled) || oled_write_cmds(oled, &on, 1)) {
		dev_err(&oled->spi->dev, "panel init failed\n");
		oled_power_off(oled);
		return;
	}

	backlight_enable(oled->bl);
}

static void oled_encoder_atomic_disable(struct drm_encoder *encoder,
					struct drm_atomic_state *state)
{
	struct oled_device *oled = drm_to_oled(encoder->dev);
	const u8 off = SH1106_DISPLAY_OFF;

	backlight_disable(oled->bl);

	oled_write_cmds_live(oled, &off, 1);
	oled_power_off(oled);
}

static const struct drm_encoder_helper_funcs oled_encoder_helper_funcs = {
	.atomic_enable = oled_encoder_atomic_enable,
	.atomic_disable = oled_encoder_atomic_disable,
};

static const struct drm_encoder_funcs oled_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int oled_connector_get_modes(struct drm_connector *connector)
{
	struct oled_device *oled = drm_to_oled(connector->dev);
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &oled->mode);
	if (!mode)
		return 0;

	drm_mode_probed_add(connector, mode);
	drm_set_preferred_mode(connector, mode->hdisplay, mode->vdisplay);

	return 1;
}

static const struct drm_connector_helper_funcs oled_connector_helper_funcs = {
	.get_modes = oled_connector_get_modes,
};

static const struct drm_connector_funcs oled_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs oled_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const u32 oled_formats[] = {
	DRM_FORMAT_XRGB8888,
};

DEFINE_DRM_GEM_FOPS(oled_fops);

static const struct drm_driver oled_drm_driver = {
	DRM_GEM_SHMEM_DRIVER_OPS,
	DRM_FBDEV_SHMEM_DRIVER_OPS,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
	.driver_features = DRIVER_ATOMIC | DRIVER_GEM | DRIVER_MODESET,
	.fops = &oled_fops,
};

static int oled_init_modeset(struct oled_device *oled)
{
	struct drm_display_mode *mode = &oled->mode;
	struct device *dev = &oled->spi->dev;
	struct drm_device *drm = &oled->drm;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return dev_err_probe(dev, ret, "mode config init failed\n");

	mode->type = DRM_MODE_TYPE_DRIVER;
	mode->clock = 1;
	mode->hdisplay = mode->htotal = OLED_WIDTH;
	mode->hsync_start = mode->hsync_end = OLED_WIDTH;
	mode->vdisplay = mode->vtotal = OLED_HEIGHT;
	mode->vsync_start = mode->vsync_end = OLED_HEIGHT;
	mode->width_mm = 30;	/* 1.3" diagonal, 2:1 */
	mode->height_mm = 15;

	drm->mode_config.min_width = OLED_WIDTH;
	drm->mode_config.max_width = max_t(unsigned long, OLED_WIDTH, DRM_SHADOW_PLANE_MAX_WIDTH);
	drm->mode_config.min_height = OLED_HEIGHT;
	drm->mode_config.max_height = max_t(unsigned long, OLED_HEIGHT, DRM_SHADOW_PLANE_MAX_HEIGHT);
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &oled_mode_config_funcs;

	ret = drm_universal_plane_init(drm, &oled->primary_plane, 0, &oled_plane_funcs,
				       oled_formats, ARRAY_SIZE(oled_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "plane init failed\n");
	drm_plane_helper_add(&oled->primary_plane, &oled_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&oled->primary_plane);

	ret = drm_crtc_init_with_planes(drm, &oled->crtc, &oled->primary_plane, NULL,
					&oled_crtc_funcs, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "crtc init failed\n");
	drm_crtc_helper_add(&oled->crtc, &oled_crtc_helper_funcs);

	ret = drm_encoder_init(drm, &oled->encoder, &oled_encoder_funcs,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "encoder init failed\n");
	drm_encoder_helper_add(&oled->encoder, &oled_encoder_helper_funcs);
	oled->encoder.possible_crtcs = drm_crtc_mask(&oled->crtc);

	ret = drm_connector_init(drm, &oled->connector, &oled_connector_funcs,
				 DRM_MODE_CONNECTOR_SPI);
	if (ret)
		return dev_err_probe(dev, ret, "connector init failed\n");
	drm_connector_helper_add(&oled->connector, &oled_connector_helper_funcs);

	ret = drm_connector_attach_encoder(&oled->connector, &oled->encoder);
	if (ret)
		return dev_err_probe(dev, ret, "attach connector failed\n");

	drm_mode_config_reset(drm);
	return 0;
}

/* --- 5. Contrast as a backlight ------------------------------------------- */

static int oled_bl_update(struct backlight_device *bl)
{
	struct oled_device *oled = bl_get_data(bl);
	u8 cmds[2];

	/*
	 * Remember the setting itself: backlight_get_brightness() reads 0 while
	 * the display is blanked, and that must not become the contrast.
	 */
	oled->contrast = bl->props.brightness;
	cmds[0] = SH1106_CONTRAST;
	cmds[1] = backlight_get_brightness(bl);
	return oled_write_cmds_live(oled, cmds, sizeof(cmds));
}

static const struct backlight_ops oled_bl_ops = {
	.update_status = oled_bl_update,
};

/*
 * --- 5b. Panel timing: the frame rate ---------------------------------------
 *
 * The panel scans its 64 rows itself, one at a time. A phone camera's rolling
 * shutter shows that scan as dark bands; a faster scan makes them thinner and
 * fainter. Two settings set the speed, both live in the device's sysfs folder
 * (defaults from the device tree, applied again on every enable):
 *
 *   panel_clock      D5h: oscillator in bits 7:4 (0 = -25 %, 5 = nominal,
 *                    15 = +50 %), divide ratio - 1 in bits 3:0
 *   panel_precharge  D9h: discharge (7:4) and pre-charge (3:0) periods in
 *                    display clocks, 1-15 each; shorter rows = faster frames
 *   panel_frame_hz   read only: the estimate below
 *
 * Estimate, from the SH1106 datasheet's example (360 kHz oscillator, divide 1,
 * 54 clocks per row: 104 Hz): rows take 50 clocks plus both periods.
 */
#define OLED_FOSC_HZ	360000

static unsigned int oled_frame_hz(u8 clock, u8 precharge)
{
	static const int pct[16] = { -25, -20, -15, -10, -5, 0, 5, 10,
				     15, 20, 25, 30, 35, 40, 45, 50 };
	unsigned int fosc = OLED_FOSC_HZ * (100 + pct[clock >> 4]) / 100;
	unsigned int div = (clock & 0x0f) + 1;
	unsigned int row = 50 + (precharge >> 4) + (precharge & 0x0f);

	return fosc / (div * row * OLED_HEIGHT);
}

static ssize_t oled_timing_store(struct device *dev, const char *buf, size_t count,
				 u8 cmd, u8 *field, bool nibbles_nonzero)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));
	u8 v, cmds[2];
	int ret;

	ret = kstrtou8(buf, 0, &v);
	if (ret)
		return ret;
	/* A period of 0 clocks is invalid on the SH1106. */
	if (nibbles_nonzero && (!(v & 0x0f) || !(v >> 4)))
		return -EINVAL;

	*field = v;
	cmds[0] = cmd;
	cmds[1] = v;
	ret = oled_write_cmds_live(oled, cmds, sizeof(cmds));
	return ret ? ret : count;
}

static ssize_t panel_clock_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));

	return sysfs_emit(buf, "0x%02x\n", oled->clock);
}

static ssize_t panel_clock_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));

	return oled_timing_store(dev, buf, count, SH1106_CLOCK, &oled->clock, false);
}
static DEVICE_ATTR_RW(panel_clock);

static ssize_t panel_precharge_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));

	return sysfs_emit(buf, "0x%02x\n", oled->precharge);
}

static ssize_t panel_precharge_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));

	return oled_timing_store(dev, buf, count, SH1106_PRECHARGE, &oled->precharge, true);
}
static DEVICE_ATTR_RW(panel_precharge);

static ssize_t panel_frame_hz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct oled_device *oled = spi_get_drvdata(to_spi_device(dev));

	return sysfs_emit(buf, "%u\n", oled_frame_hz(oled->clock, oled->precharge));
}
static DEVICE_ATTR_RO(panel_frame_hz);

static struct attribute *oled_attrs[] = {
	&dev_attr_panel_clock.attr,
	&dev_attr_panel_precharge.attr,
	&dev_attr_panel_frame_hz.attr,
	NULL
};
ATTRIBUTE_GROUPS(oled);

/* --- 6. SPI driver -------------------------------------------------------- */

static int oled_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct backlight_device *bl;
	struct oled_device *oled;
	u32 rotation = 0, clock = OLED_DEFAULT_CLOCK, precharge = OLED_DEFAULT_PRECHARGE;
	int ret;

	oled = devm_drm_dev_alloc(dev, &oled_drm_driver, struct oled_device, drm);
	if (IS_ERR(oled))
		return dev_err_probe(dev, PTR_ERR(oled), "DRM device alloc failed\n");

	oled->spi = spi;
	oled->contrast = OLED_DEFAULT_CONTRAST;
	spi_set_drvdata(spi, oled);

	ret = devm_mutex_init(dev, &oled->lock);
	if (ret)
		return ret;

	/* Frame rate (see panel_clock): the fastest scan by default. */
	device_property_read_u32(dev, "opiz13,clock", &clock);
	device_property_read_u32(dev, "opiz13,precharge", &precharge);
	if (clock > 0xff || precharge > 0xff || !(precharge & 0x0f) || !(precharge >> 4))
		return dev_err_probe(dev, -EINVAL, "bad opiz13,clock or opiz13,precharge\n");
	oled->clock = clock;
	oled->precharge = precharge;

	/* Standard panel property: 0 or 180 (mounted upside down). */
	device_property_read_u32(dev, "rotation", &rotation);
	if (rotation != 0 && rotation != 180)
		return dev_err_probe(dev, -EINVAL, "rotation %u not supported\n", rotation);
	oled->rotate_180 = rotation == 180;

	/*
	 * Power before bus: both lines start low. Reset is active low in the
	 * device tree, so "asserted" (1) is a low pin.
	 */
	oled->dc = devm_gpiod_get(dev, "dc", GPIOD_OUT_LOW);
	if (IS_ERR(oled->dc))
		return dev_err_probe(dev, PTR_ERR(oled->dc), "no dc gpio\n");

	oled->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(oled->reset))
		return dev_err_probe(dev, PTR_ERR(oled->reset), "no reset gpio\n");

	oled->vcc = devm_regulator_get(dev, "vcc");
	if (IS_ERR(oled->vcc))
		return dev_err_probe(dev, PTR_ERR(oled->vcc), "no vcc supply\n");

	bl = devm_backlight_device_register(dev, dev_name(dev), dev, oled, &oled_bl_ops, NULL);
	if (IS_ERR(bl))
		return dev_err_probe(dev, PTR_ERR(bl), "backlight register failed\n");
	bl->props.brightness = oled->contrast;
	bl->props.max_brightness = OLED_MAX_CONTRAST;
	oled->bl = bl;

	ret = oled_init_modeset(oled);
	if (ret)
		return ret;

	ret = drm_dev_register(&oled->drm, 0);
	if (ret)
		return dev_err_probe(dev, ret, "DRM register failed\n");

	/* fbdev emulation: /dev/fb0 and, if enabled, the console. */
	drm_client_setup(&oled->drm, NULL);

	return 0;
}

static void oled_remove(struct spi_device *spi)
{
	struct oled_device *oled = spi_get_drvdata(spi);

	drm_dev_unplug(&oled->drm);
	drm_atomic_helper_shutdown(&oled->drm);
}

static void oled_shutdown(struct spi_device *spi)
{
	struct oled_device *oled = spi_get_drvdata(spi);

	drm_atomic_helper_shutdown(&oled->drm);
}

static const struct of_device_id oled_of_match[] = {
	{ .compatible = "opiz13,oled" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, oled_of_match);

/* The SPI core matches on this table too; keep the name in step with DT. */
static const struct spi_device_id oled_spi_id[] = {
	{ "oled" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(spi, oled_spi_id);

static struct spi_driver oled_spi_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = oled_of_match,
		.dev_groups = oled_groups,
	},
	.id_table = oled_spi_id,
	.probe = oled_probe,
	.remove = oled_remove,
	.shutdown = oled_shutdown,
};
module_spi_driver(oled_spi_driver);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_AUTHOR("alexgubanow");
MODULE_LICENSE("GPL");
