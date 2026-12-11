# SPDX-License-Identifier: GPL-2.0-only
#
# Read-only, fault-safe probe for the ZX279132 PVT aperture.
# No AUTOLOAD on purpose: it is never loaded unless you insmod it by hand.
#
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-pvt-diag
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-pvt-diag
  SUBMENU:=Other modules
  TITLE:=ZX279132 PVT aperture diagnostic (read-only)
  FILES:=$(PKG_BUILD_DIR)/zte-pvt-diag.ko
  KCONFIG:=
endef

define KernelPackage/zte-pvt-diag/description
  Fault-safe probe of the ZX279132 sysctrl window (default 0x10e00000-0x10e80000).
  Uses copy_from_kernel_nofault(), so an unbacked MMIO read returns -EFAULT
  instead of a synchronous external abort.  Dumps every readable 4 KiB page and
  appends to /root/pvt-scan.log before each access, so a bus hang is still
  attributable after the watchdog reboot.  Optional focus=/convert=1 runs one
  PVT conversion at an address you already know is readable.
  Deliberately not autoloaded.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,zte-pvt-diag))
