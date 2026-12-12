# SPDX-License-Identifier: GPL-2.0-only
#
# ZX279132 PVT: the sensor really exists, at 0x00600100 (not ZX279133's
# 0x10e70000).  This package exposes it through hwmon and keeps the old
# diagnostic paths (topcrm gate probing, optional aperture scan) available.
#
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zx279132-pvt
PKG_RELEASE:=5
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zx279132-pvt
  SUBMENU:=Other modules
  TITLE:=ZX279132 PVT temperature sensor (hwmon) + diagnostics
  FILES:=$(PKG_BUILD_DIR)/zx279132-pvt.ko
  AUTOLOAD:=$(call AutoLoad,50,zx279132-pvt)
  KCONFIG:=
endef

define KernelPackage/zx279132-pvt/description
  ZX279132 temperature sensor, located 2026-12-11 at 0x00600100: channel 1
  control at +0x00, data at +0x04 (raw = data & 0xFFF, BIT(12) = done),
  started by writing 0x307, calibrated with efuse 0x14f11044 (T25/T75).
  Registered as hwmon, so /sys/class/hwmon/*/temp1_input reports the CPU
  temperature in millidegrees.

  Diagnostic extras (off by default): probe_bits=1 sweeps every bit of the
  topcrm gate registers; gate_set=/gate_mask= turns one candidate bit on;
  scan=1 walks base/span but oopses on the first unbacked page, because
  copy_from_kernel_nofault() does not catch the synchronous external abort
  on this SoC.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,zx279132-pvt))
