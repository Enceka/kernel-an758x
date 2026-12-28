/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ROS_FLASH_UEFI_H
#define ROS_FLASH_UEFI_H

#include <linux/types.h>

int has_flash_driver(void);
unsigned long get_hcfg(u32 id, u32 *size);
u32 get_flash_sector_shift(void);
u32 get_soft_ptr(void);
u32 get_soft_size(void);
void copy_from_flash(void *dest, u32 offset, u32 count);
u32 soft_setting_size(const void *settings, u32 id);
const void *find_soft_setting(const void *settings, u32 id);
void erase_soft_setting_from_flash(void *settings, u32 id);
int write_soft_setting_to_flash(u32 id, const void *data, u32 size);
int program_data(const void *data, u32 len, u32 offset, int verify);
int program_sector(const void *data, u32 offset);
int erase_sector(u32 offset);
void custom_spi_on(void);
void custom_spi_off(void);
void copy_rb_mac_address(u8 *addr);

#endif
