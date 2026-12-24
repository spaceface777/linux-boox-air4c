// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOOX Note Air 4C: E Ink panel behind an FPGA timing controller (TCON).
 *
 * The TCON takes a plain DSI video stream and drives the E Ink waveforms by
 * itself. It is controlled over I2C and keeps the image without video.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_graph.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/suspend.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_of.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#define REG_FULL_REFRESH	0x01	/* 7: a gentle one, needs video. 0: flashes */
#define REG_FAST_WAVEFORM	0x02	/* 4: the vendor's "4T" one, 3 after power-on */
#define REG_DISPLAY_MODE	0x06	/* 1: refresh on its own when the image changes */
#define REG_UI_MODE		0x07
#define  UI_MODE_16_SHADES	0x15	/* draw the changes in 16 shades */
#define  UI_MODE_SYNC		0x20	/* the panel already shows this picture */
#define REG_DEBOUNCE		0x10	/* 4 after power-on */
#define REG_PM_STATE		0x20	/* 0 or 1: asleep */

#define OFF_DELAY_MS		500	/* from the end of the video to standby */
#define CLEAN_UP_MS		100	/* from "asleep" to power-off */
#define REST_MS			200	/* from power-off to power-on */
#define ON_MIN_MS		5000	/* from power-on to standby */
#define ON_MIN_SUSPEND_MS	1000	/* the same if the system wants to sleep */
#define UNUSED_MS		10000	/* started after a wake-up that needs no screen */

struct air4c {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct i2c_client *client;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *done, *program, *standby, *reset, *power, *core, *panel_reset;
	struct pinctrl *pinctrl;
	struct pinctrl_state *receiver;
	enum drm_panel_orientation orientation;

	struct mutex lock;	/* the state below */
	bool powered;
	bool wanted;	/* the screen is on or about to be */
	bool video;
	bool quality;
	bool forgot;	/* the TCON lost the picture together with its power */
	unsigned long on_since;
	ktime_t off_since;
	unsigned long off_at;	/* before this, suspend has to wait */
	struct delayed_work off_work;
	struct work_struct on_work;
	wait_queue_head_t loaded;
};

static struct air4c *to_air4c(struct drm_panel *panel)
{
	return container_of(panel, struct air4c, panel);
}

static irqreturn_t air4c_loaded(int irq, void *data)
{
	struct air4c *p = data;

	wake_up(&p->loaded);
	return IRQ_HANDLED;
}

/* Soon after power-on, the TCON may still miss an order. Repeat until it sticks. */
static int air4c_set(struct air4c *p, u8 reg, u8 val)
{
	int i, ret;

	for (i = 0; i < 50; i++) {
		ret = i2c_smbus_write_byte_data(p->client, reg, val);
		if (!ret && i2c_smbus_read_byte_data(p->client, reg) == val)
			return 0;
		fsleep(1000);
	}
	return ret ?: -EIO;
}

/*
 * The image stays. The vendor's driver also cuts the power right after the TCON
 * has fallen asleep.
 */
static void air4c_power_off(struct air4c *p)
{
	int state;

	gpiod_set_value_cansleep(p->standby, 1);
	msleep(60);
	if (read_poll_timeout(i2c_smbus_read_byte_data, state,
			      state == 0 || state == 1, 10000, 500000, false,
			      p->client, REG_PM_STATE))
		dev_warn(&p->client->dev, "TCON may not be asleep: %d\n", state);
	msleep(CLEAN_UP_MS);

	gpiod_set_value_cansleep(p->reset, 1);
	fsleep(1000);
	gpiod_set_value_cansleep(p->core, 0);
	fsleep(1000);
	gpiod_set_value_cansleep(p->power, 0);
	fsleep(1000);
	regulator_bulk_disable(ARRAY_SIZE(p->supplies), p->supplies);
	p->powered = false;
	p->off_since = ktime_get_boottime();
}

static int air4c_power_on(struct air4c *p)
{
	s64 off_ms = ktime_ms_delta(ktime_get_boottime(), p->off_since);
	int ret;

	if (off_ms < REST_MS)
		msleep(REST_MS - off_ms);
	ret = regulator_bulk_enable(ARRAY_SIZE(p->supplies), p->supplies);
	if (ret)
		return ret;
	p->powered = true;
	p->forgot = true;
	p->on_since = jiffies;

	fsleep(1000);
	gpiod_direction_output(p->reset, 1);
	gpiod_direction_output(p->program, 0);
	gpiod_direction_output(p->standby, 0);
	gpiod_direction_output(p->power, 1);
	fsleep(1000);
	gpiod_direction_output(p->core, 1);
	fsleep(4000);
	gpiod_set_value_cansleep(p->reset, 0);

	/* The FPGA loads its image from its own flash, in about 65 ms. */
	if (!wait_event_timeout(p->loaded, gpiod_get_value(p->done) == 1, 5 * HZ)) {
		air4c_power_off(p);
		return -ETIMEDOUT;
	}
	fsleep(1000);
	return 0;
}

/*
 * Switching off runs in the background, so that the screen can come back at
 * once. Going to standby again within 0.6 s crashed the TCON in the vendor's
 * driver, and there is no need to do it often.
 */
static void air4c_off_later(struct air4c *p, unsigned int ms)
{
	unsigned long at = jiffies + msecs_to_jiffies(ms);
	unsigned long min = p->on_since + msecs_to_jiffies(ON_MIN_SUSPEND_MS);

	p->off_at = time_after(at, min) ? at : min;
	min = p->on_since + msecs_to_jiffies(ON_MIN_MS);
	if (time_before(at, min))
		at = min;
	mod_delayed_work(system_freezable_wq, &p->off_work, at - jiffies);
}

static int air4c_prepare(struct drm_panel *panel)
{
	struct air4c *p = to_air4c(panel);
	int ret;

	guard(mutex)(&p->lock);
	p->wanted = true;
	cancel_delayed_work(&p->off_work);
	if (!p->powered) {
		ret = air4c_power_on(p);
		if (ret)
			goto err;
	}
	/* The vendor's "Speed" mode */
	ret = air4c_set(p, REG_FAST_WAVEFORM, 4) ?: air4c_set(p, REG_DEBOUNCE, 10);
	if (ret)
		goto err;

	/* The receiver reset pin may only be driven once the FPGA runs. */
	ret = pinctrl_select_state(p->pinctrl, p->receiver);
	if (ret)
		goto err;
	ret = gpiod_direction_output(p->panel_reset, 0);
	if (ret)
		goto err;
	fsleep(1000);
	gpiod_set_value_cansleep(p->panel_reset, 1);
	fsleep(1000);
	gpiod_set_value_cansleep(p->panel_reset, 0);
	fsleep(1000);

	ret = mipi_dsi_dcs_exit_sleep_mode(p->dsi);
	if (ret < 0) {
		gpiod_set_value_cansleep(p->panel_reset, 1);
		goto err;
	}
	fsleep(10000);
	return 0;
err:
	/* DRM skips unprepare when prepare fails. */
	p->wanted = false;
	if (p->powered)
		air4c_off_later(p, OFF_DELAY_MS);
	dev_err(panel->dev, "TCON did not start: %d\n", ret);
	return ret;
}

/*
 * The TCON only draws what changes. After power-on it does not know what the
 * panel shows, so tell it once that picture has arrived.
 */
static int air4c_sync(struct air4c *p, struct drm_crtc *crtc)
{
	int ret;

	ret = drm_crtc_wait_one_vblank(crtc) ?: drm_crtc_wait_one_vblank(crtc);
	if (ret || !p->forgot)
		return ret;
	ret = air4c_set(p, REG_UI_MODE, UI_MODE_SYNC) ?:
	      drm_crtc_wait_one_vblank(crtc);
	if (!ret)
		p->forgot = false;
	return ret;
}

/*
 * Drawing must be off until the TCON knows the picture, or about one time in a
 * hundred it does not draw until the next power-off. If telling it fails twice,
 * take that risk: without drawing, the screen would certainly stay as it is.
 */
static void air4c_first_picture(struct drm_panel *panel, struct drm_crtc *crtc)
{
	struct air4c *p = to_air4c(panel);
	int ret;

	guard(mutex)(&p->lock);
	if (!p->wanted)
		return;
	ret = air4c_sync(p, crtc);
	if (ret)	/* The picture stays the same until this returns. */
		ret = air4c_sync(p, crtc);
	if (ret)
		dev_err(panel->dev, "TCON does not know the picture: %d\n", ret);
	ret = air4c_set(p, REG_DISPLAY_MODE, !p->quality);
	if (ret) {
		dev_err(panel->dev, "TCON does not draw: %d\n", ret);
		return;
	}
	p->video = true;
}

/* Sleep-in needs running video, so it is sent here and not in unprepare. */
static int air4c_disable(struct drm_panel *panel)
{
	struct air4c *p = to_air4c(panel);

	guard(mutex)(&p->lock);
	p->video = false;
	i2c_smbus_write_byte_data(p->client, REG_DISPLAY_MODE, 0);
	mipi_dsi_dcs_enter_sleep_mode(p->dsi);
	msleep(150);
	return 0;
}

static int air4c_unprepare(struct drm_panel *panel)
{
	struct air4c *p = to_air4c(panel);

	guard(mutex)(&p->lock);
	p->wanted = false;
	gpiod_set_value_cansleep(p->panel_reset, 1);
	air4c_off_later(p, OFF_DELAY_MS);
	return 0;
}

static void air4c_off_work(struct work_struct *work)
{
	struct air4c *p = container_of(work, struct air4c, off_work.work);

	guard(mutex)(&p->lock);
	if (p->powered && !p->wanted)
		air4c_power_off(p);
}

static void air4c_on_work(struct work_struct *work)
{
	struct air4c *p = container_of(work, struct air4c, on_work);

	guard(mutex)(&p->lock);
	if (p->powered || air4c_power_on(p))
		return;		/* prepare tries again, and reports errors */
	air4c_off_later(p, UNUSED_MS);
	/* The system need not wait for that. */
	p->off_at = p->on_since + msecs_to_jiffies(ON_MIN_SUSPEND_MS);
}

static const struct drm_display_mode air4c_mode = {
	.clock = 184119,
	.hdisplay = 2480, .hsync_start = 2520, .hsync_end = 2540, .htotal = 2580,
	.vdisplay = 1860, .vsync_start = 1870, .vsync_end = 1872, .vtotal = 1878,
	.width_mm = 207,
	.height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int air4c_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	drm_connector_set_panel_orientation(connector, to_air4c(panel)->orientation);
	return drm_connector_helper_get_modes_fixed(connector, &air4c_mode);
}

static enum drm_panel_orientation air4c_get_orientation(struct drm_panel *panel)
{
	return to_air4c(panel)->orientation;
}

static const struct drm_panel_funcs air4c_funcs = {
	.prepare = air4c_prepare,
	.first_picture = air4c_first_picture,
	.disable = air4c_disable,
	.unprepare = air4c_unprepare,
	.get_modes = air4c_get_modes,
	.get_orientation = air4c_get_orientation,
};

/* Any write starts one full refresh, which clears ghosting. It needs a new
 * picture within the last second, or the video has stopped. */
static ssize_t refresh_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct air4c *p = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&p->lock);
	if (!p->video)
		return -EHOSTDOWN;
	ret = i2c_smbus_write_byte_data(p->client, REG_FULL_REFRESH, 7);
	return ret ?: count;
}
static DEVICE_ATTR_WO(refresh);

/*
 * 1: draw what has changed in 16 shades. It is slow and needs another 1 after
 * every change. 0: back to following the video in the fast mode.
 */
static ssize_t quality_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct air4c *p = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;
	guard(mutex)(&p->lock);
	p->quality = on;
	if (!p->video)
		return on ? -EHOSTDOWN : count;
	ret = i2c_smbus_write_byte_data(p->client, REG_DISPLAY_MODE, !on);
	if (!ret && on)
		ret = i2c_smbus_write_byte_data(p->client, REG_UI_MODE, UI_MODE_16_SHADES);
	return ret ?: count;
}
static DEVICE_ATTR_WO(quality);

static struct attribute *air4c_attrs[] = {
	&dev_attr_refresh.attr,
	&dev_attr_quality.attr,
	NULL,
};
ATTRIBUTE_GROUPS(air4c);

/* Switch off before the system sleeps, unless the user changes their mind. */
static int air4c_suspend(struct device *dev)
{
	struct air4c *p = dev_get_drvdata(dev);

	cancel_work_sync(&p->on_work);
	cancel_delayed_work_sync(&p->off_work);
	guard(mutex)(&p->lock);
	if (!p->powered || p->wanted)
		return 0;
	while (time_before(jiffies, p->off_at)) {
		if (pm_wakeup_pending()) {
			air4c_off_later(p, OFF_DELAY_MS);
			return -EBUSY;
		}
		msleep(20);
	}
	air4c_power_off(p);
	return 0;
}

/* Start loading the FPGA now, while the other devices wake up. */
static int air4c_resume(struct device *dev)
{
	struct air4c *p = dev_get_drvdata(dev);

	queue_work(system_dfl_wq, &p->on_work);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(air4c_pm, air4c_suspend, air4c_resume);

static int air4c_probe(struct i2c_client *client)
{
	const struct mipi_dsi_device_info info = { .type = "air4c-tcon" };
	struct device *dev = &client->dev;
	struct mipi_dsi_host *host;
	struct device_node *np;
	struct air4c *p;
	int ret;

	np = of_graph_get_remote_node(dev->of_node, 0, 0);
	if (!np)
		return -ENODEV;
	host = of_find_mipi_dsi_host_by_node(np);
	of_node_put(np);
	if (!host)
		return -EPROBE_DEFER;

	p = devm_drm_panel_alloc(dev, struct air4c, panel, &air4c_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(p))
		return PTR_ERR(p);
	p->client = client;
	p->panel.prepare_prev_first = true;
	p->panel.self_refresh_off = true;
	mutex_init(&p->lock);
	init_waitqueue_head(&p->loaded);
	INIT_DELAYED_WORK(&p->off_work, air4c_off_work);
	INIT_WORK(&p->on_work, air4c_on_work);
	i2c_set_clientdata(client, p);

	ret = drm_of_get_panel_orientation(dev->of_node, &p->orientation);
	if (ret)
		return ret;

	p->supplies[0].supply = "vdd1v8";
	p->supplies[1].supply = "vdd1v2";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(p->supplies), p->supplies);
	if (ret)
		return ret;

	p->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(p->pinctrl))
		return PTR_ERR(p->pinctrl);
	p->receiver = pinctrl_lookup_state(p->pinctrl, "receiver");
	if (IS_ERR(p->receiver))
		return PTR_ERR(p->receiver);

	/* Leave the pins as the bootloader set them until power-on. */
	p->done = devm_gpiod_get(dev, "done", GPIOD_IN);
	p->program = devm_gpiod_get(dev, "program", GPIOD_ASIS);
	p->standby = devm_gpiod_get(dev, "standby", GPIOD_ASIS);
	p->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	p->power = devm_gpiod_get(dev, "power", GPIOD_ASIS);
	p->core = devm_gpiod_get(dev, "core", GPIOD_ASIS);
	p->panel_reset = devm_gpiod_get(dev, "panel-reset", GPIOD_ASIS);
	if (IS_ERR(p->done) || IS_ERR(p->program) || IS_ERR(p->standby) ||
	    IS_ERR(p->reset) || IS_ERR(p->power) || IS_ERR(p->core) ||
	    IS_ERR(p->panel_reset))
		return dev_err_probe(dev, -EPROBE_DEFER, "GPIOs not ready\n");
	ret = devm_request_irq(dev, gpiod_to_irq(p->done), air4c_loaded,
			       IRQF_TRIGGER_RISING, "air4c-tcon", p);
	if (ret)
		return ret;

	p->dsi = devm_mipi_dsi_device_register_full(dev, host, &info);
	if (IS_ERR(p->dsi))
		return PTR_ERR(p->dsi);
	p->dsi->lanes = 4;
	p->dsi->format = MIPI_DSI_FMT_RGB888;
	p->dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ret = devm_drm_panel_add(dev, &p->panel);
	if (ret)
		return ret;
	return devm_mipi_dsi_attach(dev, p->dsi);
}

static const struct of_device_id air4c_of_match[] = {
	{ .compatible = "onyx,note-air-4c-tcon" },
	{}
};
MODULE_DEVICE_TABLE(of, air4c_of_match);

static struct i2c_driver air4c_driver = {
	.driver = {
		.name = "air4c-tcon",
		.of_match_table = air4c_of_match,
		.dev_groups = air4c_groups,
		.suppress_bind_attrs = true,
		.pm = pm_sleep_ptr(&air4c_pm),
	},
	.probe = air4c_probe,
};
module_i2c_driver(air4c_driver);

MODULE_DESCRIPTION("BOOX Note Air 4C E Ink panel");
MODULE_LICENSE("GPL");
