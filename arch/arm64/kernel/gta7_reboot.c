// SPDX-License-Identifier: GPL-2.0
/*
 * gta7_reboot: tell Samsung's bootloader (LK) which partition to boot next.
 *
 * Samsung's LK on the Galaxy Tab A7 Lite (sec_check_reboot_mode, found by
 * reading firmware lk.img T220XXSAEYE4) looks, after a warm reset, for a magic
 * word 0x1234567N in the "linux" part of MediaTek's ram_console, which lives in
 * on-chip SRAM and so survives the reset:
 *
 *	slot = sram_base + readl(sram_base + 0x2c) + 0x3d8
 *
 * (sram_base is the first cell of /chosen/ram_console, 0x0010dc00 here; the
 * area starts with the signature "DBGC".) If the word is there, LK stores N as
 * REBOOT_MODE in the param partition and clears the word; without it LK simply
 * repeats the stored mode. That is why a tablet once sent to recovery kept
 * booting recovery from this kernel: nothing ever wrote the word again.
 *
 * N: 0 = normal (boot partition), 1 = download (Odin), 4 = recovery partition.
 *
 *	reboot(RESTART2, "boot" | "normal")   -> boot partition
 *	reboot(RESTART2, "recovery")          -> recovery partition
 *	reboot(RESTART2, "download")          -> Download mode
 *	plain reboot / panic / watchdog        -> whatever was booted last
 *
 * /sys/module/gta7_reboot/parameters/next (boot|recovery|download|keep) sets
 * what a plain reboot does, for userspace whose reboot command takes no
 * argument:  echo boot > /sys/module/gta7_reboot/parameters/next; reboot
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#define SEC_RC_SIG		0x43474244	/* "DBGC" */
#define SEC_RC_OFF_LINUX	0x2c
#define SEC_REBOOT_SLOT		0x3d8
#define SEC_REBOOT_MAGIC	0x12345670

static void __iomem *gta7_slot;
static char gta7_next[16] = "keep";
static u32 gta7_slot_orig;

static int gta7_mode_of(const char *cmd)
{
	if (!cmd || !*cmd)
		return -1;
	if (sysfs_streq(cmd, "boot") || sysfs_streq(cmd, "normal"))
		return 0;
	if (sysfs_streq(cmd, "download"))
		return 1;
	if (sysfs_streq(cmd, "recovery"))
		return 4;
	return -1;
}

/*
 * Arm the word as soon as "next" names a mode, not only in the restart
 * handler: a watchdog reset or an early panic of a test kernel then also
 * lands in that mode ("gta7_reboot.next=boot" on a test image = fall back to
 * the boot partition whatever happens). "keep" puts the bootloader's own
 * value back.
 */
static void gta7_arm(void)
{
	int mode = gta7_mode_of(gta7_next);

	if (!gta7_slot)
		return;
	writel(mode >= 0 ? (SEC_REBOOT_MAGIC | mode) : gta7_slot_orig, gta7_slot);
}

static int gta7_next_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_copystring(val, kp);

	if (!ret)
		gta7_arm();
	return ret;
}

static const struct kernel_param_ops gta7_next_ops = {
	.set = gta7_next_set,
	.get = param_get_string,
};
static struct kparam_string gta7_next_kps = {
	.string = gta7_next,
	.maxlen = sizeof(gta7_next),
};
module_param_cb(next, &gta7_next_ops, &gta7_next_kps, 0644);

static int gta7_restart(struct sys_off_data *data)
{
	int mode = gta7_mode_of(data->cmd);

	if (mode < 0)
		mode = gta7_mode_of(gta7_next);
	if (mode >= 0 && gta7_slot)
		writel(SEC_REBOOT_MAGIC | mode, gta7_slot);
	return NOTIFY_DONE;
}

static int __init gta7_reboot_init(void)
{
	struct device_node *chosen;
	void __iomem *base;
	const u8 *prop;
	u32 cells[2], off;
	int len;

	if (!of_machine_is_compatible("samsung,gta7litewifi"))
		return 0;
	/* LK writes this property as raw little-endian words: base, size, ... */
	chosen = of_find_node_by_path("/chosen");
	prop = chosen ? of_get_property(chosen, "ram_console", &len) : NULL;
	if (!prop || len < 8) {
		pr_warn("gta7_reboot: no /chosen/ram_console from the bootloader\n");
		of_node_put(chosen);
		return 0;
	}
	cells[0] = get_unaligned_le32(prop);
	cells[1] = get_unaligned_le32(prop + 4);
	of_node_put(chosen);
	if (cells[1] < 0x40 || cells[1] > 0x10000)
		return 0;
	base = ioremap(cells[0], cells[1]);
	if (!base)
		return 0;
	off = readl(base + SEC_RC_OFF_LINUX);
	if (readl(base) != SEC_RC_SIG || off > cells[1] || cells[1] - off < SEC_REBOOT_SLOT + 4) {
		pr_warn("gta7_reboot: ram_console at %#x not as expected (sig %#x, off %#x)\n",
			cells[0], readl(base), off);
		iounmap(base);
		return 0;
	}
	gta7_slot = base + off + SEC_REBOOT_SLOT;
	gta7_slot_orig = readl(gta7_slot);
	gta7_arm();
	/* before the watchdog's restart handler (default priority) */
	register_sys_off_handler(SYS_OFF_MODE_RESTART, SYS_OFF_PRIO_HIGH,
				 gta7_restart, NULL);
	pr_info("gta7_reboot: reboot-mode word at %#x\n",
		cells[0] + off + SEC_REBOOT_SLOT);
	return 0;
}
device_initcall(gta7_reboot_init);
