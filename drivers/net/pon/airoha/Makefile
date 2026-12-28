# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_AIROHA_PON_FRONTENDS) += airoha-pon-frontend-core.o
obj-$(CONFIG_AIROHA_EN7572) += airoha-en7572.o
obj-$(CONFIG_AIROHA_PAGED_BOSA) += airoha-paged-bosa.o
airoha-paged-bosa-y := airoha-paged-bosa-main.o \
	airoha-paged-bosa-gn28l95.o \
	airoha-paged-bosa-ux3363.o

obj-$(CONFIG_AIROHA_XPON) += airoha-xpon.o
airoha-xpon-y := airoha-xpon-main.o airoha-xpon-identity.o \
	airoha-xpon-xgpon.o airoha-xpon-mode.o \
	airoha-xpon-netlink.o airoha-xpon-ploam.o airoha-xpon-crypto.o \
	airoha-xpon-control.o airoha-xpon-diagnostics.o airoha-xpon-epon.o \
	airoha-xpon-omci.o airoha-xpon-oam.o \
	airoha-xpon-leds.o
