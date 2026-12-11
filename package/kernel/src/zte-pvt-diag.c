// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-pvt-diag - read-only, fault-safe probe of the ZX279132 sysctrl aperture.
 *
 * The ZX279133 PVT sensor sits at 0x10e70000.  On ZX279132 that address does
 * not answer: the hwmon driver enables the PVT clocks, reads 0x10e70020 and
 * takes a synchronous external abort, which panics the box and reboots it in a
 * loop.  Before anybody tries another address there, this module answers the
 * two questions that matter, without any risk of a panic:
 *
 *   1. which 4 KiB pages in the aperture actually answer a read, and
 *   2. what the first 64 bytes of the pages that do answer look like.
 *
 * Every probe goes through copy_from_kernel_nofault(), which has an exception
 * table entry: a synchronous external abort becomes -EFAULT instead of a
 * panic.  Nothing is written into the probe window at all.  The only writes are
 * the two documented TOPCRM clock gates (turn that off with enable_gates=0);
 * their original values are saved and restored on unload.
 *
 * Progress is appended to /root/pvt-scan.log and fsync'ed *before* each page is
 * touched, so if a page hangs the bus instead of aborting and the watchdog
 * reboots the box, the last line of that file names the page that did it.
 *
 * Optional, opt-in extras (both off by default):
 *   focus=<phys>     dump 0x100 bytes at an address you already know is readable
 *   convert=1        run one PVT temperature conversion at focus (THIS DOES
 *                    WRITE: CTRL/TRIM/CONFIG of that one page, nothing else).
 *                    Only use it after the scan proved the page answers.
 *
 * Usage:
 *   insmod zte-pvt-diag.ko
 *   cat /root/pvt-scan.log
 *   rmmod zte-pvt-diag
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/bits.h>

#if defined(__has_include)
# if __has_include(<linux/sprintf.h>)
#  include <linux/sprintf.h>
# endif
#endif

#define DIAG_LOG		"/root/pvt-scan.log"

/* Documented TOPCRM clock gates, see 100-clk-zx279133.patch. */
#define TOPCRM_PHYS		0x10e10000UL
#define PVT_PCLK_GATE_REG	0x30
#define PVT_PCLK_GATE_BIT	12
#define PVT_WCLK_GATE_REG	0x40
#define PVT_WCLK_GATE_BIT	0

/* PVT register layout, from the ZX279133 hwmon driver. */
#define PVT_CTRL		0x00
#define PVT_TRIM		0x04
#define PVT_STATUS		0x08
#define PVT_TEMP_DATA		0x10
#define PVT_VOLT_DATA		0x14
#define PVT_CONFIG		0x20
#define PVT_READY		BIT(10)
#define PVT_DATA_MASK		GENMASK(9, 0)
#define PVT_TEMP_CTRL		0x13
#define PVT_VOLT_CTRL		0x33
#define PVT_CONFIG_MASK		GENMASK(7, 4)

static unsigned long base = 0x10e00000UL;
static unsigned long span = 0x80000UL;
static bool enable_gates = true;
static unsigned long focus;
static bool convert;
static char *log_path = DIAG_LOG;

module_param(base, ulong, 0444);
module_param(span, ulong, 0444);
module_param(enable_gates, bool, 0444);
module_param(focus, ulong, 0444);
module_param(convert, bool, 0444);
module_param(log_path, charp, 0444);
MODULE_PARM_DESC(base, "start of the physical window to probe (default 0x10e00000)");
MODULE_PARM_DESC(span, "size of the window (default 0x80000)");
MODULE_PARM_DESC(enable_gates, "enabling the two documented PVT clock gates first (default 1)");
MODULE_PARM_DESC(focus, "physical address to dump in full, 0 = off (default 0)");
MODULE_PARM_DESC(convert, "run one PVT temperature conversion at focus= (default 0)");
MODULE_PARM_DESC(log_path, "scan log, default /root/pvt-scan.log; use /tmp/... for RAM only");

static struct file *diag_file;
static u32 gate_old[2];
static bool gate_touched;

static __printf(1, 2) void diag_write(const char *fmt, ...)
{
	char line[352];
	loff_t pos = 0;
	va_list args;
	int len;

	va_start(args, fmt);
	len = vsnprintf(line, sizeof(line) - 2, fmt, args);
	va_end(args);
	if (len < 0)
		return;
	if (len > (int)sizeof(line) - 2)
		len = sizeof(line) - 2;
	line[len++] = '\n';
	line[len] = '\0';

	pr_info("zte-pvt-diag: %s", line);

	if (diag_file) {
		kernel_write(diag_file, line, len, &pos);
		vfs_fsync(diag_file, 0);
	}
}

/* Fault-safe 32-bit read: returns -EFAULT instead of panicking. */
static int peek32(void __iomem *va, u32 *out)
{
	u32 v = 0;
	int ret;

	ret = copy_from_kernel_nofault(&v, (const void __force *)va, sizeof(v));
	if (ret)
		return ret;

	*out = v;
	return 0;
}

static void dump_words(const char *tag, void __iomem *va, unsigned int len)
{
	u32 w[64];
	unsigned int i, n = 0;
	int ret;

	if (len > sizeof(w))
		len = sizeof(w);

	for (i = 0; i < len / 4; i++) {
		ret = peek32(va + i * 4, &w[i]);
		if (ret) {
			diag_write("%s +0x%02x: fault (%d)", tag, i * 4, ret);
			return;
		}
		n++;
	}

	for (i = 0; i < n; i += 4)
		diag_write("%s +0x%02x: %08x %08x %08x %08x", tag, i * 4,
			   w[i], i + 1 < n ? w[i + 1] : 0,
			   i + 2 < n ? w[i + 2] : 0,
			   i + 3 < n ? w[i + 3] : 0);
}

/* Vendor a4..a0 polynomial, in the same units the ZX279133 driver uses. */
static s64 pvt_calc_temp(u32 raw)
{
	s64 v = -25761LL;

	v = v * raw + 97332000LL;
	v = v * raw - 191650000000LL;
	v = v * raw + 307620000000000LL;
	v = v * raw - 52156000000000000LL;

	return div_s64(v, 1000000000000LL);
}

/*
 * One PVT conversion.  Uses plain readl()/writel(), so only call it on an
 * address the scan already proved readable.
 */
static void pvt_convert(void __iomem *p)
{
	u32 cfg, st, raw, volt;
	int i;

	cfg = readl(p + PVT_CONFIG);
	writel(cfg | PVT_CONFIG_MASK, p + PVT_CONFIG);

	writel(0, p + PVT_CTRL);
	msleep(10);
	writel(0, p + PVT_TRIM);	/* ttrim unknown from userspace: try 0 */
	writel(PVT_TEMP_CTRL, p + PVT_CTRL);
	msleep(10);

	st = 0;
	for (i = 0; i < 200; i++) {
		st = readl(p + PVT_STATUS);
		if (st & PVT_READY)
			break;
		usleep_range(1000, 2000);
	}

	raw = readl(p + PVT_TEMP_DATA) & PVT_DATA_MASK;
	diag_write("convert: status=0x%08x ready=%d loops=%d",
		   st, !!(st & PVT_READY), i);
	diag_write("convert: raw=%u -> temp=%lld mC (trim=0, uncalibrated)",
		   raw, pvt_calc_temp(raw));

	/* Voltage channel is a cross-check that the block is really there. */
	writel(0, p + PVT_CTRL);
	msleep(10);
	writel(PVT_VOLT_CTRL, p + PVT_CTRL);
	msleep(10);
	for (i = 0; i < 200; i++) {
		st = readl(p + PVT_STATUS);
		if (st & PVT_READY)
			break;
		usleep_range(1000, 2000);
	}
	raw = readl(p + PVT_VOLT_DATA) & PVT_DATA_MASK;
	volt = (u32)div_s64((s64)raw * 79397LL + 45605000LL, 100000LL);
	diag_write("convert: volt raw=%u -> %u mV", raw, volt);
}

static int __init pvt_diag_init(void)
{
	void __iomem *win, *crm, *fwin;
	unsigned long off;
	u32 v;
	int ret, ok = 0, bad = 0;

	diag_file = filp_open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (IS_ERR(diag_file)) {
		pr_warn("zte-pvt-diag: %s unavailable (%ld), dmesg only\n",
			log_path, PTR_ERR(diag_file));
		diag_file = NULL;
	}

	diag_write("start base=0x%lx span=0x%lx gates=%d focus=0x%lx convert=%d",
		   base, span, enable_gates, focus, convert);

	if (enable_gates) {
		crm = ioremap(TOPCRM_PHYS, 0x1000);
		if (!crm) {
			diag_write("ioremap topcrm failed");
		} else {
			gate_old[0] = readl(crm + PVT_PCLK_GATE_REG);
			gate_old[1] = readl(crm + PVT_WCLK_GATE_REG);
			writel(gate_old[0] | BIT(PVT_PCLK_GATE_BIT),
			       crm + PVT_PCLK_GATE_REG);
			writel(gate_old[1] | BIT(PVT_WCLK_GATE_BIT),
			       crm + PVT_WCLK_GATE_REG);
			gate_touched = true;
			diag_write("gate 0x%02x: 0x%08x -> 0x%08x",
				   PVT_PCLK_GATE_REG, gate_old[0],
				   readl(crm + PVT_PCLK_GATE_REG));
			diag_write("gate 0x%02x: 0x%08x -> 0x%08x",
				   PVT_WCLK_GATE_REG, gate_old[1],
				   readl(crm + PVT_WCLK_GATE_REG));
			iounmap(crm);
			msleep(20);
		}
	}

	win = ioremap(base, span);
	if (!win) {
		diag_write("ioremap 0x%lx+0x%lx failed", base, span);
		goto out;
	}

	for (off = 0; off < span; off += PAGE_SIZE) {
		/* Log first, so a hang is attributable to the next page. */
		diag_write("try 0x%08lx", base + off);

		ret = peek32(win + off, &v);
		if (ret) {
			bad++;
			diag_write("  0x%08lx FAULT (%d)", base + off, ret);
			continue;
		}

		ok++;
		diag_write("  0x%08lx OK dword0=0x%08x", base + off, v);
		dump_words("  dump", win + off, 64);
	}

	diag_write("scan done: %d readable, %d fault", ok, bad);
	iounmap(win);

out:
	if (focus) {
		fwin = ioremap(focus & PAGE_MASK, PAGE_SIZE);
		if (!fwin) {
			diag_write("ioremap focus 0x%lx failed", focus);
		} else {
			void __iomem *p = fwin + (focus & ~PAGE_MASK);

			diag_write("focus 0x%lx:", focus);
			dump_words("  dump", p, 256);
			if (convert)
				pvt_convert(p);
			iounmap(fwin);
		}
	}

	return 0;
}

static void __exit pvt_diag_exit(void)
{
	if (gate_touched) {
		void __iomem *crm = ioremap(TOPCRM_PHYS, 0x1000);

		if (crm) {
			writel(gate_old[0], crm + PVT_PCLK_GATE_REG);
			writel(gate_old[1], crm + PVT_WCLK_GATE_REG);
			iounmap(crm);
		}
		gate_touched = false;
	}

	if (diag_file) {
		filp_close(diag_file, NULL);
		diag_file = NULL;
	}

	pr_info("zte-pvt-diag: unloaded\n");
}

module_init(pvt_diag_init);
module_exit(pvt_diag_exit);

MODULE_DESCRIPTION("Read-only fault-safe probe of the ZX279132 PVT aperture");
MODULE_LICENSE("GPL");
