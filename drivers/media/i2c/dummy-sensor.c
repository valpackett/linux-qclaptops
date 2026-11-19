// SPDX-License-Identifier: GPL-2.0
/*
 * Dummy camera sensor driver.
 *
 * Probes successfully on a CCI I2C bus without performing any I2C transfer and
 * just brings up the power resources described in firmware: regulators, clocks,
 * pinctrl states and the reset GPIO.  This is useful to put a camera bus into
 * the state a real sensor would leave it in, and to experiment with reset
 * polarity at runtime.
 */

#include <linux/clk.h>
#include <linux/clk/clk-conf.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define DUMMY_SENSOR_RESET_DELAY_MS	100

struct dummy_sensor {
	struct device *dev;
	struct clk_bulk_data *clks;
	int num_clks;
	struct clk **assigned_clks;
	int num_assigned_clks;
	struct regulator_bulk_data *supplies;
	int num_supplies;
	struct pinctrl *pinctrl;
	struct pinctrl_state *active_state;
	struct pinctrl_state *sleep_state;
	struct gpio_desc *reset_gpio;
	struct mutex lock; /* protects reset_gpio accesses */
	bool reset_high;
};

static bool dummy_sensor_is_supply(const char *name)
{
	static const char suffix[] = "-supply";
	size_t len = strlen(name);

	return len > sizeof(suffix) - 1 &&
	       !strcmp(name + len - (sizeof(suffix) - 1), suffix);
}

static int dummy_sensor_get_supplies(struct dummy_sensor *sensor)
{
	struct device *dev = sensor->dev;
	struct device_node *np = dev->of_node;
	struct regulator_bulk_data *supplies;
	struct property *prop;
	int count = 0, i = 0, ret;

	if (!np)
		return 0;

	for_each_property_of_node(np, prop) {
		if (dummy_sensor_is_supply(prop->name))
			count++;
	}

	if (!count)
		return 0;

	supplies = devm_kcalloc(dev, count, sizeof(*supplies), GFP_KERNEL);
	if (!supplies)
		return -ENOMEM;

	for_each_property_of_node(np, prop) {
		int len;

		if (!dummy_sensor_is_supply(prop->name))
			continue;

		len = strlen(prop->name) - strlen("-supply");
		supplies[i].supply = devm_kasprintf(dev, GFP_KERNEL, "%.*s",
						    len, prop->name);
		if (!supplies[i].supply)
			return -ENOMEM;
		i++;
	}

	ret = devm_regulator_bulk_get(dev, count, supplies);
	if (ret)
		return ret;

	sensor->supplies = supplies;
	sensor->num_supplies = count;

	return 0;
}

static void dummy_sensor_put_clk(void *data)
{
	clk_put(data);
}

static int dummy_sensor_get_clocks(struct dummy_sensor *sensor)
{
	struct device *dev = sensor->dev;
	struct device_node *np = dev->of_node;
	struct of_phandle_args clkspec;
	struct clk **clks;
	struct clk *clk;
	int count, i, ret;

	ret = devm_clk_bulk_get_all(dev, &sensor->clks);
	if (ret < 0)
		return ret;
	sensor->num_clks = ret;

	if (!np)
		return 0;

	/* Clocks that are only referenced through assigned-clocks. */
	count = of_count_phandle_with_args(np, "assigned-clocks",
					   "#clock-cells");
	if (count <= 0)
		return 0;

	clks = devm_kcalloc(dev, count, sizeof(*clks), GFP_KERNEL);
	if (!clks)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		ret = of_parse_phandle_with_args(np, "assigned-clocks",
						 "#clock-cells", i, &clkspec);
		if (ret)
			return ret;

		clk = of_clk_get_from_provider(&clkspec);
		of_node_put(clkspec.np);
		if (IS_ERR(clk))
			return PTR_ERR(clk);

		clks[i] = clk;

		ret = devm_add_action_or_reset(dev, dummy_sensor_put_clk, clk);
		if (ret)
			return ret;
	}

	sensor->assigned_clks = clks;
	sensor->num_assigned_clks = count;

	return 0;
}

static int dummy_sensor_get_pinctrl(struct dummy_sensor *sensor)
{
	sensor->pinctrl = devm_pinctrl_get(sensor->dev);
	if (IS_ERR(sensor->pinctrl)) {
		if (PTR_ERR(sensor->pinctrl) == -ENODEV) {
			sensor->pinctrl = NULL;
			return 0;
		}
		return PTR_ERR(sensor->pinctrl);
	}

	sensor->active_state = pinctrl_lookup_state(sensor->pinctrl,
						    PINCTRL_STATE_DEFAULT);
	if (IS_ERR(sensor->active_state))
		sensor->active_state = NULL;

	sensor->sleep_state = pinctrl_lookup_state(sensor->pinctrl,
						   PINCTRL_STATE_SLEEP);
	if (IS_ERR(sensor->sleep_state))
		sensor->sleep_state = NULL;

	return 0;
}

static int dummy_sensor_power_on(struct dummy_sensor *sensor)
{
	int i, ret;

	if (sensor->num_supplies) {
		ret = regulator_bulk_enable(sensor->num_supplies,
					    sensor->supplies);
		if (ret)
			return ret;
		usleep_range(10000, 11000);
	}

	if (sensor->active_state) {
		ret = pinctrl_select_state(sensor->pinctrl,
					   sensor->active_state);
		if (ret)
			goto err_supplies;
	}

	ret = clk_bulk_prepare_enable(sensor->num_clks, sensor->clks);
	if (ret)
		goto err_pinctrl;

	for (i = 0; i < sensor->num_assigned_clks; i++) {
		ret = clk_prepare_enable(sensor->assigned_clks[i]);
		if (ret)
			goto err_assigned_clks;
	}

	if (sensor->reset_gpio) {
		gpiod_set_raw_value_cansleep(sensor->reset_gpio, 1);
		msleep(DUMMY_SENSOR_RESET_DELAY_MS);
		gpiod_set_raw_value_cansleep(sensor->reset_gpio, 0);
		sensor->reset_high = false;
	}

	return 0;

err_assigned_clks:
	while (--i >= 0)
		clk_disable_unprepare(sensor->assigned_clks[i]);
	clk_bulk_disable_unprepare(sensor->num_clks, sensor->clks);
err_pinctrl:
	if (sensor->sleep_state)
		pinctrl_select_state(sensor->pinctrl, sensor->sleep_state);
err_supplies:
	if (sensor->num_supplies)
		regulator_bulk_disable(sensor->num_supplies,
				       sensor->supplies);

	return ret;
}

static void dummy_sensor_power_off(struct dummy_sensor *sensor)
{
	int i;

	for (i = sensor->num_assigned_clks - 1; i >= 0; i--)
		clk_disable_unprepare(sensor->assigned_clks[i]);

	clk_bulk_disable_unprepare(sensor->num_clks, sensor->clks);

	if (sensor->sleep_state)
		pinctrl_select_state(sensor->pinctrl, sensor->sleep_state);

	if (sensor->num_supplies)
		regulator_bulk_disable(sensor->num_supplies,
				       sensor->supplies);
}

static struct dummy_sensor *dummy_sensor_from_dev(struct device *dev)
{
	return i2c_get_clientdata(to_i2c_client(dev));
}

static ssize_t reset_polarity_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct dummy_sensor *sensor = dummy_sensor_from_dev(dev);

	return sysfs_emit(buf, "%u\n", sensor->reset_high);
}

static ssize_t reset_polarity_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct dummy_sensor *sensor = dummy_sensor_from_dev(dev);
	bool high;
	int ret;

	ret = kstrtobool(buf, &high);
	if (ret)
		return ret;

	mutex_lock(&sensor->lock);
	if (sensor->reset_gpio) {
		/*
		 * Pulse the opposite level first so that the line always sees
		 * an edge, then hold the newly selected level.
		 */
		gpiod_set_raw_value_cansleep(sensor->reset_gpio, !high);
		msleep(DUMMY_SENSOR_RESET_DELAY_MS);
		gpiod_set_raw_value_cansleep(sensor->reset_gpio, high);
	}
	sensor->reset_high = high;
	mutex_unlock(&sensor->lock);

	return count;
}
static DEVICE_ATTR_RW(reset_polarity);

static struct attribute *dummy_sensor_attrs[] = {
	&dev_attr_reset_polarity.attr,
	NULL
};
ATTRIBUTE_GROUPS(dummy_sensor);

static int dummy_sensor_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct dummy_sensor *sensor;
	int ret;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;
	mutex_init(&sensor->lock);
	i2c_set_clientdata(client, sensor);

	ret = dummy_sensor_get_supplies(sensor);
	if (ret)
		return ret;

	ret = dummy_sensor_get_clocks(sensor);
	if (ret)
		return ret;

	ret = of_clk_set_defaults(dev->of_node, false);
	if (ret)
		return ret;

	ret = dummy_sensor_get_pinctrl(sensor);
	if (ret)
		return ret;

	sensor->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_LOW);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->reset_gpio),
				     "failed to get reset GPIO\n");

	ret = dummy_sensor_power_on(sensor);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on\n");

	dev_info(dev, "dummy camera sensor ready\n");

	return 0;
}

static void dummy_sensor_remove(struct i2c_client *client)
{
	struct dummy_sensor *sensor = i2c_get_clientdata(client);

	dummy_sensor_power_off(sensor);
	i2c_set_clientdata(client, NULL);
}

static const struct of_device_id dummy_sensor_of_match[] = {
	{ .compatible = "dummy,camera-sensor" },
	{ }
};
MODULE_DEVICE_TABLE(of, dummy_sensor_of_match);

static struct i2c_driver dummy_sensor_driver = {
	.driver = {
		.name = "dummy-sensor",
		.of_match_table = dummy_sensor_of_match,
		.dev_groups = dummy_sensor_groups,
	},
	.probe = dummy_sensor_probe,
	.remove = dummy_sensor_remove,
};
module_i2c_driver(dummy_sensor_driver);

MODULE_AUTHOR("Val Packett <val@packett.cool>");
MODULE_DESCRIPTION("Dummy camera sensor power sequencing driver");
MODULE_LICENSE("GPL");
