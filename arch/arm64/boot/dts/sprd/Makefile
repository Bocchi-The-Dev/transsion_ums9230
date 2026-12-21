# SPDX-License-Identifier: GPL-2.0

DTC_FLAGS_ums9230-base := -@

ifeq ($(BSP_BUILD_DT_OVERLAY),y)
ifeq ($(BSP_BUILD_ANDROID_OS),y)
ifeq ($(BSP_BUILD_FAMILY),qogirl6)
dtb-$(CONFIG_ARCH_SPRD) += \
	ums9230-base.dtb \
	ums9230-x6525-overlay.dtbo \
	ums9230-x6528-overlay.dtbo \
	ums9230-x6528b-overlay.dtbo \
	ums9230-m5a-overlay.dtbo
endif
endif
else
dtb-$(CONFIG_ARCH_SPRD) += \
	sc9836-openphone.dtb \
	sp9860g-1h10.dtb \
	sp9863a-1h10.dtb \
	ums512-1h10.dtb \
	ums9620-2h10.dtb \
	ums9230-base.dtb \
	ums9230-x6525-overlay.dtbo \
	ums9230-x6528-overlay.dtbo \
	ums9230-x6528b-overlay.dtbo \
	ums9230-m5a-overlay.dtbo
endif
