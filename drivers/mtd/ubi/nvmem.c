// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Read-only NVMEM provider for UBI volumes (backported to Linux 5.6).
 */

#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include "ubi.h"

static LIST_HEAD(nvmem_devices);
static DEFINE_MUTEX(devices_mutex);

struct ubi_nvmem {
	struct nvmem_device *nvmem;
	struct device *vol_dev;
	struct device_node *of_node;
	int ubi_num;
	int vol_id;
	int usable_leb_size;
	struct list_head list;
};

static int ubi_nvmem_reg_read(void *priv, unsigned int from,
			      void *val, size_t bytes)
{
	size_t to_read, bytes_left = bytes;
	struct ubi_nvmem *unv = priv;
	struct ubi_volume_desc *desc;
	uint32_t offs, lnum;
	int err = 0;

	desc = ubi_open_volume(unv->ubi_num, unv->vol_id, UBI_READONLY);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	offs = from % unv->usable_leb_size;
	lnum = from / unv->usable_leb_size;
	while (bytes_left) {
		to_read = unv->usable_leb_size - offs;
		if (to_read > bytes_left)
			to_read = bytes_left;

		err = ubi_read(desc, lnum, val, offs, to_read);
		if (err)
			break;

		lnum += 1;
		offs = 0;
		bytes_left -= to_read;
		val += to_read;
	}
	ubi_close_volume(desc);

	return err;
}

static struct device_node *ubi_nvmem_find_vol_node(int ubi_num,
						   const char *name)
{
	struct ubi_device *ubi;
	struct device_node *mtd_np, *vols_np, *child;
	struct device_node *match = NULL;

	ubi = ubi_get_device(ubi_num);
	if (!ubi)
		return NULL;

	mtd_np = mtd_get_of_node(ubi->mtd);
	if (mtd_np) {
		vols_np = of_get_child_by_name(mtd_np, "volumes");
		if (vols_np) {
			for_each_child_of_node(vols_np, child) {
				const char *volname;

				if (!of_property_read_string(child, "volname",
							     &volname) &&
				    !strcmp(volname, name)) {
					match = child;
					break;
				}
			}
			of_node_put(vols_np);
		}
	}

	ubi_put_device(ubi);
	return match;
}

static int ubi_nvmem_add(struct ubi_volume_info *vi)
{
	struct nvmem_config config = {};
	struct device_node *vol_np;
	struct ubi_device *ubi;
	struct ubi_volume *vol;
	struct device *vol_dev;
	struct ubi_nvmem *unv;

	vol_np = ubi_nvmem_find_vol_node(vi->ubi_num, vi->name);
	if (!vol_np)
		return 0;

	if (!of_get_next_available_child(vol_np, NULL)) {
		of_node_put(vol_np);
		return 0;
	}

	if (WARN_ON_ONCE(vi->usable_leb_size <= 0) ||
	    WARN_ON_ONCE(vi->size <= 0)) {
		of_node_put(vol_np);
		return -EINVAL;
	}

	ubi = ubi_get_device(vi->ubi_num);
	if (!ubi) {
		of_node_put(vol_np);
		return -ENODEV;
	}

	if (vi->vol_id < 0 || vi->vol_id >= ubi->vtbl_slots ||
	    !ubi->volumes[vi->vol_id]) {
		ubi_put_device(ubi);
		of_node_put(vol_np);
		return -ENODEV;
	}

	vol = ubi->volumes[vi->vol_id];
	vol_dev = &vol->dev;

	unv = kzalloc(sizeof(*unv), GFP_KERNEL);
	if (!unv) {
		ubi_put_device(ubi);
		of_node_put(vol_np);
		return -ENOMEM;
	}

	if (!vol_dev->of_node)
		vol_dev->of_node = vol_np;

	config.id = -1;
	config.dev = vol_dev;
	config.name = dev_name(vol_dev);
	config.owner = THIS_MODULE;
	config.priv = unv;
	config.reg_read = ubi_nvmem_reg_read;
	config.size = vi->usable_leb_size * vi->size;
	config.word_size = 1;
	config.stride = 1;
	config.read_only = true;
	config.root_only = true;

	unv->ubi_num = vi->ubi_num;
	unv->vol_id = vi->vol_id;
	unv->usable_leb_size = vi->usable_leb_size;
	unv->vol_dev = vol_dev;
	unv->of_node = vol_np;
	unv->nvmem = nvmem_register(&config);
	if (IS_ERR(unv->nvmem)) {
		int ret = PTR_ERR(unv->nvmem);

		dev_err(vol_dev, "failed to register UBI NVMEM device: %d\n",
			ret);
		if (vol_dev->of_node == vol_np)
			vol_dev->of_node = NULL;
		ubi_put_device(ubi);
		of_node_put(vol_np);
		kfree(unv);
		return ret;
	}

	mutex_lock(&devices_mutex);
	list_add_tail(&unv->list, &nvmem_devices);
	mutex_unlock(&devices_mutex);

	dev_info(vol_dev, "registered UBI NVMEM provider for volume '%s' (%d bytes)\n",
		 vi->name, config.size);
	ubi_put_device(ubi);
	return 0;
}

static void ubi_nvmem_remove(struct ubi_volume_info *vi)
{
	struct ubi_nvmem *unv_c, *unv = NULL;

	mutex_lock(&devices_mutex);
	list_for_each_entry(unv_c, &nvmem_devices, list) {
		if (unv_c->ubi_num == vi->ubi_num &&
		    unv_c->vol_id == vi->vol_id) {
			unv = unv_c;
			break;
		}
	}

	if (!unv) {
		mutex_unlock(&devices_mutex);
		return;
	}

	list_del(&unv->list);
	mutex_unlock(&devices_mutex);

	nvmem_unregister(unv->nvmem);
	if (unv->vol_dev->of_node == unv->of_node)
		unv->vol_dev->of_node = NULL;
	of_node_put(unv->of_node);
	kfree(unv);
}

static int nvmem_notify(struct notifier_block *nb, unsigned long l,
			void *ns_ptr)
{
	struct ubi_notification *nt = ns_ptr;

	switch (l) {
	case UBI_VOLUME_RESIZED:
		ubi_nvmem_remove(&nt->vi);
		/* fall through */
	case UBI_VOLUME_ADDED:
		ubi_nvmem_add(&nt->vi);
		break;
	case UBI_VOLUME_REMOVED:
		ubi_nvmem_remove(&nt->vi);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block nvmem_notifier = {
	.notifier_call = nvmem_notify,
};

static int __init ubi_nvmem_init(void)
{
	return ubi_register_volume_notifier(&nvmem_notifier, 0);
}
late_initcall(ubi_nvmem_init);
