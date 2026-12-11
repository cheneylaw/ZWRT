# SPDX-License-Identifier: GPL-2.0-only
#
# ZX279132 PVT locator: probes topcrm clock gates (safe) and can optionally
# walk the sysctrl aperture (reboots on an unbacked page).
# No AUTOLOAD on purpose: it is never loaded unless you insmod it by hand.
#
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-pvt-diag
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-pvt-diag
  SUBMENU:=Other modules
  TITLE:=ZX279132 PVT locator (topcrm gate probing)
  FILES:=$(PKG_BUILD_DIR)/zte-pvt-diag.ko
  KCONFIG:=
endef

define KernelPackage/zte-pvt-diag/description
  Locates the ZX279132 PVT block. Measured on a G7615: 0x10e00000-0x10e4f000
  reads fine, 0x10e50000 and above oops the kernel on every attempt, and
  copy_from_kernel_nofault() does NOT catch that synchronous external abort.
  So the default path is safe: probe_bits=1 sweeps every bit of the topcrm gate
  registers (0x30/0x34/0x38/0x3c/0x40/0x44/0x48), reporting which ones latch and
  which are zero-but-writable; gate_set=/gate_mask= turns a candidate bit on so
  clk_summary shows whether pvt_pclk goes from N to Y. All touched registers are
  restored on rmmod. scan=1 still walks base/span but reboots on the first
  unbacked page (the log is fsynced per page, so the culprit is recoverable).
  convert=1 runs one PVT conversion at an address already known readable.
  Deliberately not autoloaded.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,zte-pvt-diag))
