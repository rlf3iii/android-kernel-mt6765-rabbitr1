// SPDX-License-Identifier: GPL-2.0
/*
 * gta7_memlog: bring-up console that copies the kernel log, from
 * parse_early_param() on, into the pmsg zone of the ramoops area named on the
 * command line (ramoops.mem_address= / mem_size= / pmsg_size=, last one wins,
 * as for the ramoops driver itself). The zone is written in persistent_ram
 * format, so any kernel with ramoops at the same place (the stock 4.19
 * log-reader) shows it as /sys/fs/pstore/pmsg-ramoops-0 after a reset, even
 * when this kernel died long before its own ramoops driver came up.
 * Enabled by "gta7memlog" on the command line. Keeps the FIRST part of the
 * log (initcall_debug lines are left out); the ramoops console zone keeps the
 * last part.
 * gta7_memlog.autoreboot=<s>: restart <s> seconds after late init, so a
 * kernel that is alive but unreachable still hands its log back. Cancel with
 * echo 0 > /sys/module/gta7_memlog/parameters/autoreboot
 */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <asm/early_ioremap.h>

#define PRZ_SIG 0x43474244	/* "DBGC", PERSISTENT_RAM_SIG */

struct prz_hdr {
	u32 sig;
	u32 start;
	u32 size;
	u8 data[];
};

static struct prz_hdr *zone;
static phys_addr_t zone_phys;
static size_t zone_size;
static u32 zone_cap, zone_pos;
static DEFINE_RAW_SPINLOCK(zone_lock);

static void memlog_put(const char *s, unsigned int n)
{
	unsigned long flags;

	if (!zone)
		return;
	raw_spin_lock_irqsave(&zone_lock, flags);
	if (n > zone_cap - zone_pos)
		n = zone_cap - zone_pos;
	if (n) {
		memcpy(zone->data + zone_pos, s, n);
		zone_pos += n;
	}
	/* Always re-assert the header: ramoops may have zapped it at probe. */
	zone->start = zone_pos;
	zone->size = zone_pos;
	zone->sig = PRZ_SIG;
	raw_spin_unlock_irqrestore(&zone_lock, flags);
}

static void memlog_write(struct console *con, const char *s, unsigned int n)
{
	unsigned int head = min(n, 48U);

	if (strnstr(s, "] calling  ", head) || strnstr(s, "] initcall ", head)) {
		memlog_put(s, 0);
		return;
	}
	memlog_put(s, n);
}

static struct console memlog_console = {
	.name	= "gta7mem",
	.write	= memlog_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME,
	.index	= -1,
};

static bool __init last_param(const char *name, unsigned long long *val)
{
	const char *p = boot_command_line;
	size_t len = strlen(name);
	bool found = false;

	while ((p = strstr(p, name)) != NULL) {
		if (p == boot_command_line || p[-1] == ' ') {
			*val = simple_strtoull(p + len, NULL, 0);
			found = true;
		}
		p += len;
	}
	return found;
}

static int __init gta7_memlog_setup(char *arg)
{
	unsigned long long addr = 0, size = 0, pmsg = 0;
	static char banner[160] __initdata;
	int n;

	if (zone)
		return 0;
	if (!last_param("ramoops.mem_address=", &addr) ||
	    !last_param("ramoops.mem_size=", &size) ||
	    !last_param("ramoops.pmsg_size=", &pmsg))
		return 0;
	if (!addr || (addr & ~PAGE_MASK) || (pmsg & ~PAGE_MASK) ||
	    pmsg < SZ_4K || pmsg > SZ_256K || pmsg >= size)
		return 0;

	memblock_reserve(addr, size);
	zone_phys = addr + size - pmsg;	/* pmsg is the last ramoops zone */
	zone_size = pmsg;
	zone = early_memremap(zone_phys, zone_size);
	if (!zone)
		return 0;
	zone_cap = zone_size - sizeof(*zone);
	zone_pos = 0;

	n = scnprintf(banner, sizeof(banner),
		      "GTA7MEMLOG v1 ramoops=0x%llx+0x%llx zone=0x%llx+0x%llx\n",
		      addr, size, (unsigned long long)zone_phys, pmsg);
	memlog_put(banner, n);
	memlog_put("GTA7MEMLOG cmdline: ", 20);
	memlog_put(boot_command_line, strlen(boot_command_line));
	memlog_put("\n", 1);

	register_console(&memlog_console);
	return 0;
}
early_param("gta7memlog", gta7_memlog_setup);

/* Swap the early fixmap mapping for a normal one once the mm is up. */
static int __init gta7_memlog_remap(void)
{
	struct prz_hdr *new, *old;
	unsigned long flags;

	if (!zone)
		return 0;
	new = memremap(zone_phys, zone_size, MEMREMAP_WB);
	if (!new) {
		pr_warn("gta7_memlog: memremap failed, keeping early mapping\n");
		return 0;
	}
	raw_spin_lock_irqsave(&zone_lock, flags);
	old = zone;
	zone = new;
	raw_spin_unlock_irqrestore(&zone_lock, flags);
	early_memunmap(old, zone_size);
	pr_info("gta7_memlog: logging to %pa (%u of %u bytes used)\n",
		&zone_phys, zone_pos, zone_cap);
	return 0;
}
core_initcall(gta7_memlog_remap);

/* What LK left in /chosen about its framebuffer (for a correct simple-framebuffer node). */
static int __init gta7_memlog_chosen(void)
{
	static const char * const u32props[] = {
		"atag,videolfb-fb_base_h", "atag,videolfb-fb_base_l",
		"atag,videolfb-vramSize", "atag,videolfb-islcmfound",
		"atag,videolfb-islcm_inited", "atag,videolfb-fps",
	};
	struct device_node *np = of_find_node_by_path("/chosen");
	const char *s;
	u32 v;
	int i;

	if (!np)
		return 0;
	for (i = 0; i < ARRAY_SIZE(u32props); i++)
		if (!of_property_read_u32(np, u32props[i], &v))
			pr_info("gta7_memlog: chosen %s = 0x%x\n", u32props[i], v);
	if (!of_property_read_string(np, "atag,videolfb-lcmname", &s))
		pr_info("gta7_memlog: chosen atag,videolfb-lcmname = %s\n", s);
	of_node_put(np);
	return 0;
}
core_initcall(gta7_memlog_chosen);

static unsigned int autoreboot;
module_param(autoreboot, uint, 0644);

static void gta7_autoreboot_fn(struct work_struct *work)
{
	if (!autoreboot) {
		pr_info("gta7_memlog: auto reboot cancelled\n");
		return;
	}
	pr_emerg("GTA7MEMLOG: auto reboot after %u s (set autoreboot=0 to cancel)\n",
		 autoreboot);
	emergency_restart();
}
static DECLARE_DELAYED_WORK(gta7_autoreboot_work, gta7_autoreboot_fn);

static int __init gta7_autoreboot_init(void)
{
	if (autoreboot) {
		pr_info("gta7_memlog: auto reboot in %u s\n", autoreboot);
		schedule_delayed_work(&gta7_autoreboot_work, autoreboot * HZ);
	}
	return 0;
}
late_initcall(gta7_autoreboot_init);
