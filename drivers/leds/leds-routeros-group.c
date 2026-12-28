// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS /system/leds virtual groups and ordered panel outputs. */
#include <linux/device.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>

struct group_output {
	struct led_trigger trigger;
	struct led_group *group;
	unsigned int users;
	char name[16];
};

struct led_group {
	struct led_classdev led;
	struct group_output outputs[8];
	struct mutex lock;
	unsigned int level;
	char name[12];
};

static struct led_group groups[4];
static struct device *group_device;

/* Scale a bar across populated outputs, including sparse assignments. */
static void group_update(struct led_group *group)
{
	unsigned int i, count = 0, index = 0, lit;

	for (i = 0; i < ARRAY_SIZE(group->outputs); i++)
		count += !!group->outputs[i].users;
	lit = DIV_ROUND_UP(group->level * count, LED_FULL);
	for (i = 0; i < ARRAY_SIZE(group->outputs); i++) {
		struct group_output *out = &group->outputs[i];

		if (out->users)
			led_trigger_event(&out->trigger,
					  index++ < lit ? LED_FULL : LED_OFF);
	}
}

static int group_set(struct led_classdev *led, enum led_brightness value)
{
	struct led_group *group = container_of(led, struct led_group, led);

	mutex_lock(&group->lock);
	group->level = value;
	group_update(group);
	mutex_unlock(&group->lock);
	return 0;
}

static struct group_output *led_output(struct led_classdev *led)
{
	return container_of(led->trigger, struct group_output, trigger);
}

static int output_activate(struct led_classdev *led)
{
	struct group_output *out = led_output(led);

	/* Groups are sources only. Never feed an output back into a group. */
	if (led->brightness_set_blocking == group_set)
		return -EINVAL;
	mutex_lock(&out->group->lock);
	out->users++;
	group_update(out->group);
	mutex_unlock(&out->group->lock);
	return 0;
}

static void output_deactivate(struct led_classdev *led)
{
	struct group_output *out = led_output(led);

	mutex_lock(&out->group->lock);
	out->users--;
	group_update(out->group);
	mutex_unlock(&out->group->lock);
}

static void routeros_group_cleanup(void)
{
	/* Unregister child LEDs before dropping their parent's reference. */
	devres_release_group(group_device, groups);
	root_device_unregister(group_device);
}

static int __init routeros_group_init(void)
{
	unsigned int i, j;
	int ret;

	group_device = root_device_register("routeros-leds");
	if (IS_ERR(group_device))
		return PTR_ERR(group_device);
	if (!devres_open_group(group_device, groups, GFP_KERNEL)) {
		root_device_unregister(group_device);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(groups); i++) {
		struct led_group *group = &groups[i];

		mutex_init(&group->lock);
		snprintf(group->name, sizeof(group->name), "group%u", i);
		group->led.name = group->name;
		group->led.max_brightness = LED_FULL;
		group->led.brightness_set_blocking = group_set;
		for (j = 0; j < ARRAY_SIZE(group->outputs); j++) {
			struct group_output *out = &group->outputs[j];

			out->group = group;
			snprintf(out->name, sizeof(out->name),
				 "group%u.%u", i, j);
			out->trigger.name = out->name;
			out->trigger.activate = output_activate;
			out->trigger.deactivate = output_deactivate;
			ret = devm_led_trigger_register(group_device,
							&out->trigger);
			if (ret)
				goto fail;
		}
		ret = devm_led_classdev_register(group_device, &group->led);
		if (ret)
			goto fail;
	}
	devres_close_group(group_device, groups);
	return 0;
fail:
	routeros_group_cleanup();
	return ret;
}
module_init(routeros_group_init);
module_exit(routeros_group_cleanup);

MODULE_AUTHOR("Enceka <enceka@yeah.net>");
MODULE_DESCRIPTION("RouterOS LED groups");
MODULE_LICENSE("GPL");
