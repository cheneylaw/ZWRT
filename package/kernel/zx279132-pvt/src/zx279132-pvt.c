// SPDX-License-Identifier: GPL-2.0-only
/*
 * zx279132-pvt - ZX279132 PVT temperature sensor via hwmon, plus probes.
 *
 * Runtime job: read the PVT at 0x00600100 and expose it as hwmon
 * "zx279132_pvt" (temp1_input, millidegrees).  The scan/probe_bits/gate_*
 * knobs below are how that address was found; they stay for later debugging
 * and are off by default.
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
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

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

	pr_info("zx279132-pvt: %s", line);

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

/* ================================================================== *
 * ZX279132 PVT -- the real thing, found 2026-12-11 at 0x00600100.
 *
 * ZX279133 puts its PVT at 0x10e70000; ZX279132 does NOT (that address
 * raises a synchronous external abort even from the vendor u-boot).  The
 * ZX279132 block lives in the low register window instead:
 *
 *   +0x00 ctrl1   +0x04 data1   <- temperature, raw = data & 0xFFF
 *   +0x08 ctrl2   +0x0c data2
 *   +0x10 ctrl3   +0x14 data3
 *   +0x18 ctrl4   +0x1c data4
 *
 * The vendor u-boot (U-Boot 2016.01-rc3, TEXT_BASE 0x88000000) drives it by
 * writing ctrl = 0x307 ((ch1 << 3) | 0x307), polling BIT(12) of data and
 * taking the low 12 bits.  Calibration comes from efuse 0x14f11044:
 * T25 = bits[11:0] (the raw code seen at 25 C), T75 = bits[23:12].
 *
 * Measured on a G7615: T25 = 0xadb (2779), raw 2828 -> 46 C, i.e. ~2.33
 * LSB/C or ~429 mC per LSB.
 * ================================================================== */
#define PVT132_BASE		0x00600100UL
#define PVT132_CTRL		0x00
#define PVT132_DATA		0x04
#define PVT132_START_CH1	0x307
#define PVT132_DONE		BIT(12)
#define PVT132_RAW_MASK		GENMASK(11, 0)
#define PVT132_T25_DEFAULT	0xadb

static bool pvt132 = true;
static unsigned long pvt132_base = PVT132_BASE;
static unsigned long pvt132_t25 = PVT132_T25_DEFAULT;
static unsigned long pvt132_mc_per_lsb = 429;
static unsigned long pvt132_ctrl = PVT132_START_CH1;
static unsigned long pvt132_delay_ms = 10;
static unsigned long pvt132_ready_bit = 12;
static unsigned long pvt132_wait_ms = 200;

module_param(pvt132, bool, 0644);
module_param(pvt132_base, ulong, 0444);
module_param(pvt132_t25, ulong, 0444);
module_param(pvt132_mc_per_lsb, ulong, 0444);
module_param(pvt132_ctrl, ulong, 0444);
module_param(pvt132_delay_ms, ulong, 0444);
module_param(pvt132_ready_bit, ulong, 0444);
module_param(pvt132_wait_ms, ulong, 0444);
MODULE_PARM_DESC(pvt132, "expose the ZX279132 PVT sensor via hwmon (default 1)");
MODULE_PARM_DESC(pvt132_base, "PVT channel-1 register base (default 0x00600100)");
MODULE_PARM_DESC(pvt132_t25, "efuse T25 raw code at 25 C (default 0xadb = 2779)");
MODULE_PARM_DESC(pvt132_mc_per_lsb, "millidegrees per raw LSB (default 429)");
MODULE_PARM_DESC(pvt132_ctrl, "value written to start a conversion (default 0x307)");
MODULE_PARM_DESC(pvt132_delay_ms, "settle delay after ctrl=0, in ms (default 10)");
MODULE_PARM_DESC(pvt132_ready_bit, "done bit in the data register (default 12)");
MODULE_PARM_DESC(pvt132_wait_ms, "conversion timeout in ms (default 200)");

static void __iomem *pvt132_page;	/* page mapping */
static void __iomem *pvt132_regs;	/* page + in-page offset */
static struct platform_device *pvt132_pdev;
static struct device *pvt132_hwmon;
static DEFINE_MUTEX(pvt132_lock);
static long pvt132_cached_mc;
static unsigned long pvt132_stamp;

/* One conversion on channel 1.  Best effort: even on timeout the raw value
 * that sits in the data register is returned, because a late-but-valid
 * conversion is still worth reporting. */
static int pvt132_sample(u32 *raw)
{
	u32 v;
	int i, loops;

	if (!pvt132_regs)
		return -ENODEV;

	/* While idle the block parks data at 0x1000: the done bit is set but
	 * the value is zero.  Holding ctrl at 0 clears the value, otherwise the
	 * very first poll after a start looks like an instant success with a
	 * raw value of 0 (which reads back as about -1167 C). */
	writel(0, pvt132_regs + PVT132_CTRL);
	for (i = 0; i < 50; i++) {
		v = readl(pvt132_regs + PVT132_DATA);
		if (!(v & BIT(pvt132_ready_bit)) || !(v & PVT132_RAW_MASK))
			break;
		usleep_range(1000, 1500);
	}

	if (pvt132_delay_ms)
		msleep(pvt132_delay_ms);

	writel((u32)pvt132_ctrl, pvt132_regs + PVT132_CTRL);

	loops = (int)pvt132_wait_ms + 1;
	for (i = 0; i < loops; i++) {
		v = readl(pvt132_regs + PVT132_DATA);
		if ((v & BIT(pvt132_ready_bit)) && (v & PVT132_RAW_MASK)) {
			*raw = v & PVT132_RAW_MASK;
			return 0;
		}
		usleep_range(1000, 1500);
	}

	v = readl(pvt132_regs + PVT132_DATA);
	*raw = v & PVT132_RAW_MASK;
	if (*raw)		/* late, but still a real conversion */
		return 0;

	pr_info_ratelimited("zx279132-pvt: conversion timeout, ctrl=0x%08x data=0x%08x\n",
			    readl(pvt132_regs + PVT132_CTRL), v);
	return -ETIMEDOUT;
}

static long pvt132_to_mc(u32 raw)
{
	long d = (long)raw - (long)pvt132_t25;

	return 25000 + d * (long)pvt132_mc_per_lsb;
}

/* Cache for half a second: a conversion costs ~10 ms. */
static int pvt132_cached(long *mc)
{
	u32 raw = 0;
	int ret = 0;

	mutex_lock(&pvt132_lock);
	if (pvt132_stamp && time_before(jiffies, pvt132_stamp + HZ / 2)) {
		*mc = pvt132_cached_mc;
		goto out;
	}

	ret = pvt132_sample(&raw);
	if (!ret) {
		pvt132_cached_mc = pvt132_to_mc(raw);
		pvt132_stamp = jiffies;
		*mc = pvt132_cached_mc;
	} else if (pvt132_stamp) {
		/* Keep reporting the last good reading rather than failing. */
		*mc = pvt132_cached_mc;
		ret = 0;
	}
out:
	mutex_unlock(&pvt132_lock);
	return ret;
}

static umode_t pvt132_is_visible(const void *data, enum hwmon_sensor_types type,
				 u32 attr, int channel)
{
	return type == hwmon_temp ? 0444 : 0;
}

static int pvt132_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	long mc;
	int ret;

	if (type != hwmon_temp || attr != hwmon_temp_input)
		return -EOPNOTSUPP;

	ret = pvt132_cached(&mc);
	if (ret)
		return ret;

	*val = mc;
	return 0;
}

static const struct hwmon_ops pvt132_hwmon_ops = {
	.is_visible = pvt132_is_visible,
	.read = pvt132_hwmon_read,
};

static const struct hwmon_channel_info * const pvt132_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_chip_info pvt132_chip_info = {
	.ops = &pvt132_hwmon_ops,
	.info = pvt132_hwmon_info,
};

/* The sensor only answers once its working clock is ungated. */
static void pvt132_clock_on(void)
{
	void __iomem *crm = ioremap(TOPCRM_PHYS, 0x1000);

	if (!crm)
		return;

	writel(readl(crm + PVT_WCLK_GATE_REG) | BIT(PVT_WCLK_GATE_BIT),
	       crm + PVT_WCLK_GATE_REG);
	iounmap(crm);
}

static void pvt132_probe(void)
{
	u32 raw = 0;
	int ret;

	if (!pvt132)
		return;

	pvt132_clock_on();

	/* Map the page and step to the in-page offset: 0x00600100 is *not*
	 * page aligned, and writing to 0x00600000 does nothing. */
	pvt132_page = ioremap(pvt132_base & PAGE_MASK, PAGE_SIZE);
	if (!pvt132_page) {
		pr_err("zx279132-pvt: ioremap 0x%lx failed\n", pvt132_base);
		return;
	}
	pvt132_regs = pvt132_page + (pvt132_base & ~PAGE_MASK);

	ret = pvt132_sample(&raw);
	if (ret || !raw)
		pr_info("zx279132-pvt: pvt@0x%lx ctrl=0x%lx raw=%u (no reading)\n",
			pvt132_base, pvt132_ctrl, raw);
	else
		pr_info("zx279132-pvt: pvt@0x%lx ctrl=0x%lx raw=%u -> %ld mC (t25=%lu, %lu mC/LSB)\n",
			pvt132_base, pvt132_ctrl, raw, pvt132_to_mc(raw),
			pvt132_t25, pvt132_mc_per_lsb);

	pvt132_pdev = platform_device_register_simple("zx279132-pvt", -1,
						     NULL, 0);
	if (IS_ERR(pvt132_pdev)) {
		pr_err("zx279132-pvt: platform_device failed (%ld)\n",
		       PTR_ERR(pvt132_pdev));
		pvt132_pdev = NULL;
		return;
	}

	pvt132_hwmon = hwmon_device_register_with_info(&pvt132_pdev->dev,
						      "zx279132_pvt", NULL,
						      &pvt132_chip_info, NULL);
	if (IS_ERR(pvt132_hwmon)) {
		pr_err("zx279132-pvt: hwmon register failed (%ld)\n",
		       PTR_ERR(pvt132_hwmon));
		pvt132_hwmon = NULL;
	}
}

static void pvt132_remove(void)
{
	if (!IS_ERR_OR_NULL(pvt132_hwmon))
		hwmon_device_unregister(pvt132_hwmon);
	pvt132_hwmon = NULL;

	if (pvt132_pdev) {
		platform_device_unregister(pvt132_pdev);
		pvt132_pdev = NULL;
	}

	mutex_lock(&pvt132_lock);
	if (pvt132_regs) {
		iounmap(pvt132_page);
		pvt132_page = NULL;
		pvt132_regs = NULL;
	}
	mutex_unlock(&pvt132_lock);
}

static int __init pvt_diag_init(void)
{
	void __iomem *win = NULL, *crm, *fwin;
	unsigned long off;
	u32 v;
	int ret, ok = 0, bad = 0;

	diag_file = filp_open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (IS_ERR(diag_file)) {
		pr_warn("zx279132-pvt: %s unavailable (%ld), dmesg only\n",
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

	pvt132_probe();

	return 0;
}

static void __exit pvt_diag_exit(void)
{
	pvt132_remove();

	if (gate_touched) {
		void __iomem *crm = ioremap(TOPCRM_PHYS, 0x1000);

		if (crm) {
			writel(gate_old[0], crm + PVT_PCLK_GATE_REG);
			writel(gate_old[1], crm + PVT_WCLK_GATE_REG);
			if (gate3_reg != 0xffffffffU) {
				writel(gate3_old, crm + gate3_reg);
				pr_info("zx279132-pvt: restored +0x%02x = 0x%08x\n",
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

	pr_info("zx279132-pvt: unloaded\n");
}

module_init(pvt_diag_init);
module_exit(pvt_diag_exit);

MODULE_DESCRIPTION("ZX279132 PVT locator: topcrm gate-bit probing + optional aperture scan");
MODULE_LICENSE("GPL");
