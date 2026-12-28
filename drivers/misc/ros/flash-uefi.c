// SPDX-License-Identifier: GPL-2.0-only
/* arm64-uefi supplies board metadata but has no addressable flash. */
#include <linux/errno.h>
#include <linux/export.h>

#include "flash-uefi.h"

int has_flash_driver(void)
{
	return 1;
}
EXPORT_SYMBOL_NS_GPL(has_flash_driver, "ROUTEROS_74");

unsigned long get_hcfg(u32 id, u32 *size)
{
	switch (id) {
	case 0x17:
		/* The reported length is part of the firmware ABI. */
		if (size)
			*size = 7;
		return (unsigned long)"arm64-uefi";
	case 0x25:
		return 0x070f0a23;
	default:
		return 0;
	}
}
EXPORT_SYMBOL_NS_GPL(get_hcfg, "ROUTEROS_74");

u32 get_flash_sector_shift(void)
{
	return 0;
}
EXPORT_SYMBOL_NS_GPL(get_flash_sector_shift, "ROUTEROS_74");

u32 get_soft_ptr(void)
{
	return 0;
}
EXPORT_SYMBOL_NS_GPL(get_soft_ptr, "ROUTEROS_74");

u32 get_soft_size(void)
{
	return 0;
}
EXPORT_SYMBOL_NS_GPL(get_soft_size, "ROUTEROS_74");

void copy_from_flash(void *dest, u32 offset, u32 count)
{
}
EXPORT_SYMBOL_NS_GPL(copy_from_flash, "ROUTEROS_74");

u32 soft_setting_size(const void *settings, u32 id)
{
	return 0;
}
EXPORT_SYMBOL_NS_GPL(soft_setting_size, "ROUTEROS_74");

const void *find_soft_setting(const void *settings, u32 id)
{
	return NULL;
}
EXPORT_SYMBOL_NS_GPL(find_soft_setting, "ROUTEROS_74");

void erase_soft_setting_from_flash(void *settings, u32 id)
{
}
EXPORT_SYMBOL_NS_GPL(erase_soft_setting_from_flash, "ROUTEROS_74");

int write_soft_setting_to_flash(u32 id, const void *data, u32 size)
{
	return -EINVAL;
}
EXPORT_SYMBOL_NS_GPL(write_soft_setting_to_flash, "ROUTEROS_74");

int program_data(const void *data, u32 len, u32 offset, int verify)
{
	return 0;
}
EXPORT_SYMBOL_NS_GPL(program_data, "ROUTEROS_74");

int program_sector(const void *data, u32 offset)
{
	return 1;
}
EXPORT_SYMBOL_NS_GPL(program_sector, "ROUTEROS_74");

int erase_sector(u32 offset)
{
	return 1;
}
EXPORT_SYMBOL_NS_GPL(erase_sector, "ROUTEROS_74");

void custom_spi_on(void)
{
}
EXPORT_SYMBOL_NS_GPL(custom_spi_on, "ROUTEROS_74");

void custom_spi_off(void)
{
}
EXPORT_SYMBOL_NS_GPL(custom_spi_off, "ROUTEROS_74");

void copy_rb_mac_address(u8 *addr)
{
}
EXPORT_SYMBOL_NS_GPL(copy_rb_mac_address, "ROUTEROS_74");
