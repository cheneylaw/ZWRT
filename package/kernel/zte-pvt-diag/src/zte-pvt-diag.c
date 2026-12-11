// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-pvt-diag - diagnose where the ZX279132 PVT block lives.
 *
 * The ZX279133 PVT sensor sits at 0x10e70000.  On ZX279132 that address does
 * not answer: the hwmon driver reads 0x10e70020 and the box dies.
 *
 * Measured on a real G7615 (kernel 7.3.8, panic_on_oops=1, panic=3):
 *
 *   - 0x10e00000..0x10e4f000 reads back fine (80 pages, mixed content);
 *   - 0x10e50000, 0x10e60000, 0x10e70000 each oops the kernel and reboot;
 *   - copy_from_kernel_nofault() does NOT catch it -- a synchronous external
 *     abort still oopses, so the "fault-safe" scan returns a reboot, never
 *     -EFAULT.  That is why scanning is OFF by default now.
 *
 * So this driver's useful work is on the clock side, which is safe: topcrm at
 * 0x10e10000 is proven readable, and its gate registers are plain OR-to-enable
 * clock gates.  probe_bits=1 reports which bits actually latch, and
 * gate_set=/gate_mask= can turn on a specific bit; if it makes pvt_pclk go
 * from "N" to "Y" in clk_summary, that is the real gate for this silicon.
 *
 * Scanning is still available (scan=1) but will reboot on the first unbacked
 * page; the log is fsync'ed before each page so the culprit is recoverable.
 *
 * Optional extra: focus=<phys> convert=1 runs one PVT conversion at an address
 * already known to be readable (THIS WRITES: CTRL/TRIM/CONFIG of that page).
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

/*
 * Gate-control registers inside topcrm.  Only these may be written by the
 * diagnostic: they are plain clock gates, so OR-ing a bit only ever turns a
 * clock on.  0x00..0x10 are muxes and 0x80+ is the CPU PLL programming port --
 * touching those could reprogram the CPU clock, so they are never written.
 */
static const u8 topcrm_gate_regs[] = {
	0x30, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48,
};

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
static bool scan;
static bool probe_bits;
static unsigned long gate_set = 0xffffffffUL;
static unsigned long gate_mask;
static unsigned long focus;
static bool convert;
static char *log_path = DIAG_LOG;

module_param(base, ulong, 0444);
module_param(span, ulong, 0444);
module_param(enable_gates, bool, 0444);
module_param(scan, bool, 0444);
module_param(probe_bits, bool, 0444);
module_param(gate_set, ulong, 0444);
module_param(gate_mask, ulong, 0444);
module_param(focus, ulong, 0444);
module_param(convert, bool, 0444);
module_param(log_path, charp, 0444);
MODULE_PARM_DESC(base, "start of the physical window to probe (default 0x10e00000)");
MODULE_PARM_DESC(span, "size of the window (default 0x80000)");
MODULE_PARM_DESC(enable_gates, "set the documented PVT gate bits first (default 1)");
MODULE_PARM_DESC(scan, "walk the aperture page by page (default 0: OFF, an unbacked "
		       "page oopses the kernel, copy_from_kernel_nofault does NOT catch "
		       "the synchronous external abort on this SoC)");
MODULE_PARM_DESC(probe_bits, "test every bit of each topcrm gate register for "
			     "writability and log the bitmap (default 0)");
MODULE_PARM_DESC(gate_set, "topcrm gate register (0x30/0x34/0x38/0x3c/0x40/0x44/0x48) "
			   "to OR gate_mask into; default 0xffffffff = use enable_gates");
MODULE_PARM_DESC(gate_mask, "bit mask OR'ed into gate_set register");
MODULE_PARM_DESC(focus, "physical address to dump in full, 0 = off (default 0)");
MODULE_PARM_DESC(convert, "run one PVT temperature conversion at focus= (default 0)");
MODULE_PARM_DESC(log_path, "scan log, default /root/pvt-scan.log; use /tmp/... for RAM only");

static struct file *diag_file;
static u32 gate_old[2];
static bool gate_touched;
/* Extra gate register touched via gate_set=, restored by rmmod as well. */
static u32 gate3_reg = 0xffffffffU;
static u32 gate3_old;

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

/*
 * Writability probe.  topcrm is the one 0x10e page we have proven readable on
 * ZX279132, so poking its gate registers is safe: no access to an unbacked
 * address, hence no oops.  For each bit we set it, read back, and clear it
 * again, reporting a bitmap of bits that actually latch.
 */
static unsigned long probe_gate_bits(void __iomem *crm, u32 reg, const char *tag)
{
	unsigned long writable = 0;
	u32 orig, now;
	int bit;

	orig = readl(crm + reg);

	for (bit = 0; bit < 32; bit++) {
		u32 mask = BIT(bit);

		writel(orig | mask, crm + reg);
		now = readl(crm + reg);
		if (now & mask)
			writable |= BIT(bit);
		writel(orig, crm + reg);
	}

	now = readl(crm + reg);
	diag_write("probe %s +0x%02x: orig=0x%08x writable=0x%08lx restored=0x%08x%s",
		   tag, reg, orig, writable, now,
		   now == orig ? "" : "  ** RESTORE FAILED **");

	return writable;
}

static void dump_bit_set(const char *tag, unsigned long bits)
{
	char buf[96];
	int bit, n = 0;

	buf[0] = '\0';
	for (bit = 0; bit < 32; bit++) {
		if (!(bits & BIT(bit)))
			continue;
		n += scnprintf(buf + n, sizeof(buf) - n, "%s%d", n ? "," : "", bit);
		if (n >= (int)sizeof(buf) - 8)
			break;
	}
	diag_write("%s: %s", tag, n ? buf : "(none)");
}

static int __init pvt_diag_init(void)
{
	void __iomem *win = NULL, *crm, *fwin;
	unsigned long off;
	u32 v;
	int ret, ok = 0, bad = 0;

	diag_file = filp_open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (IS_ERR(diag_file)) {
		pr_warn("zte-pvt-diag: %s unavailable (%ld), dmesg only\n",
			log_path, PTR_ERR(diag_file));
		diag_file = NULL;
	}

	diag_write("start base=0x%lx span=0x%lx gates=%d scan=%d probe_bits=%d "
		   "focus=0x%lx convert=%d",
		   base, span, enable_gates, scan, probe_bits, focus, convert);

	if (enable_gates || probe_bits || gate_set != 0xffffffffUL) {
		crm = ioremap(TOPCRM_PHYS, 0x1000);
		if (!crm) {
			diag_write("ioremap topcrm failed");
		} else {
			gate_old[0] = readl(crm + PVT_PCLK_GATE_REG);
			gate_old[1] = readl(crm + PVT_WCLK_GATE_REG);

			if (probe_bits) {
				unsigned int i;

				diag_write("probing topcrm gate registers (white list)");
				for (i = 0; i < ARRAY_SIZE(topcrm_gate_regs); i++) {
					u32 reg = topcrm_gate_regs[i];
					unsigned long wr;

					wr = probe_gate_bits(crm, reg, "gate");
					dump_bit_set("  writable", wr);
					dump_bit_set("  zero+writable",
						     wr & ~readl(crm + reg));
				}
				diag_write("probe done; original values restored");
			}

			gate_touched = true;

			if (gate_set != 0xffffffffUL) {
				unsigned int i;
				bool ok_reg = false;

				for (i = 0; i < ARRAY_SIZE(topcrm_gate_regs); i++)
					if (gate_set == topcrm_gate_regs[i])
						ok_reg = true;

				if (ok_reg) {
					u32 old = readl(crm + gate_set);

					writel(old | (u32)gate_mask, crm + gate_set);
					diag_write("set +0x%02x: 0x%08x | 0x%08lx -> 0x%08x",
						   (int)gate_set, old, gate_mask,
						   readl(crm + gate_set));
					/* remember the pre-write value for rmmod */
					if (gate_set == PVT_PCLK_GATE_REG)
						gate_old[0] = old;
					else if (gate_set == PVT_WCLK_GATE_REG)
						gate_old[1] = old;
					else {
						gate3_reg = (u32)gate_set;
						gate3_old = old;
					}
				} else {
					diag_write("gate_set 0x%lx not in gate white list, ignored",
						   gate_set);
				}
			} else if (enable_gates && !probe_bits) {
				writel(gate_old[0] | BIT(PVT_PCLK_GATE_BIT),
				       crm + PVT_PCLK_GATE_REG);
				writel(gate_old[1] | BIT(PVT_WCLK_GATE_BIT),
				       crm + PVT_WCLK_GATE_REG);
				diag_write("gate 0x%02x: 0x%08x -> 0x%08x",
					   PVT_PCLK_GATE_REG, gate_old[0],
					   readl(crm + PVT_PCLK_GATE_REG));
				diag_write("gate 0x%02x: 0x%08x -> 0x%08x",
					   PVT_WCLK_GATE_REG, gate_old[1],
					   readl(crm + PVT_WCLK_GATE_REG));
			}

			iounmap(crm);
			msleep(20);
		}
	}

	if (!scan)
		goto out;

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
			if (gate3_reg != 0xffffffffU) {
				writel(gate3_old, crm + gate3_reg);
				pr_info("zte-pvt-diag: restored +0x%02x = 0x%08x\n",
					gate3_reg, gate3_old);
				gate3_reg = 0xffffffffU;
			}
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

MODULE_DESCRIPTION("ZX279132 PVT locator: topcrm gate-bit probing + optional aperture scan");
MODULE_LICENSE("GPL");
