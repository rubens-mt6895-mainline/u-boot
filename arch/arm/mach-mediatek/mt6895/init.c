// SPDX-License-Identifier: GPL-2.0+

#include <cpu_func.h>
#include <cyclic.h>
#include <env.h>
#include <fdtdec.h>
#include <init.h>
#include <scsi.h>
#include <stdio.h>
#include <time.h>
#include <ufs.h>
#include <video.h>
#include <asm/armv8/mmu.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/system.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/sizes.h>

#define RUBENS_RAM_START	0x51000000UL
#define RUBENS_RAM_TOP		0x70000000UL
#define MT6895_WDT_MODE		0x1c007000UL
#define MT6895_WDT_LENGTH	(MT6895_WDT_MODE + 0x04)
#define MT6895_WDT_RESTART	(MT6895_WDT_MODE + 0x08)
#define MT6895_WDT_STATUS	(MT6895_WDT_MODE + 0x0c)
#define MT6895_WDT_RELOAD_KEY	0x1971

DECLARE_GLOBAL_DATA_PTR;

/*
 * Map only LK-safe windows: mapping the full 8 GiB bank as MT_NORMAL exposes
 * minirdump (0x48170000), BL31 (0x48200000), and TEE (0x70000000+) to
 * speculative cache fills once MMU + D-cache turn on.
 */
static struct mm_region mt6895_mem_map[] = {
	{
		/* SoC MMIO (GIC, UART0, MTU3, UFS) */
		.virt = 0x00000000UL,
		.phys = 0x00000000UL,
		.size = 0x20000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE |
			 PTE_BLOCK_PXN | PTE_BLOCK_UXN,
	},
	{
		/* Clean low DRAM (LK kernel load address 0x40080000 + FDT) */
		.virt = 0x40000000UL,
		.phys = 0x40000000UL,
		.size = 0x08080000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) | PTE_BLOCK_OUTER_SHARE,
	},
	{
		/* Clean middle DRAM (496 MiB for U-Boot relocation, heap, buffers) */
		.virt = RUBENS_RAM_START,
		.phys = RUBENS_RAM_START,
		.size = RUBENS_RAM_TOP - RUBENS_RAM_START,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) | PTE_BLOCK_OUTER_SHARE,
	},
	{
		/* rubens-earlylog ring (slot 0+1) */
		.virt = 0x48180000UL,
		.phys = 0x48180000UL,
		.size = 0x00040000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL_NC) |
			 PTE_BLOCK_NON_SHARE |
			 PTE_BLOCK_PXN | PTE_BLOCK_UXN,
	},
	{
		/* LK framebuffer reservation (3 x 1440x3200x4 + padding = 0x34c0000) */
		.virt = 0xfcb3f000UL,
		.phys = 0xfcb3f000UL,
		.size = 0x034c0000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL_NC) |
			 PTE_BLOCK_NON_SHARE |
			 PTE_BLOCK_PXN | PTE_BLOCK_UXN,
	},
	{
		/* List terminator */
	}
};

struct mm_region *mem_map = mt6895_mem_map;

u64 get_page_table_size(void)
{
	return SZ_256K;
}

int dram_init(void)
{
	return fdtdec_setup_mem_size_base();
}

phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	return min(gd->ram_top, (phys_addr_t)RUBENS_RAM_TOP);
}

int dram_init_banksize(void)
{
	/* Keep allocations inside LK's free window, including LMB and EFI. */
	gd->bd->bi_dram[0].start = RUBENS_RAM_START;
	gd->bd->bi_dram[0].size = gd->ram_top - RUBENS_RAM_START;

	return 0;
}

static struct cyclic_info rubens_wdt_cyc;

static void rubens_wdt_kick(struct cyclic_info *c)
{
	/* LK reloads TOPRGU unconditionally. RESTART does not enable it. */
	writel(MT6895_WDT_RELOAD_KEY, MT6895_WDT_RESTART);
}

int mach_cpu_init(void)
{
	/* Cover relocation and heap initialization before cyclic is available. */
	rubens_wdt_kick(NULL);
	return 0;
}

int board_early_init_r(void)
{
	rubens_wdt_kick(NULL);
	cyclic_register(&rubens_wdt_cyc, rubens_wdt_kick, 1000000, "mtk_wdt");

	return 0;
}

static u32 rubens_disp_frames;
static int rubens_disp_err;

/* udelay() runs the cyclic video callback, which can start another frame. */
static int rubens_wait_dsi_idle(void)
{
	ulong t0 = timer_get_us();

	while (readl(0x1401700cUL) & BIT(31)) {
		if (timer_get_us() - t0 > 50000)
			return -ETIMEDOUT;
		__udelay(50);
	}
	return 0;
}

static int rubens_wait_dsi_te(void)
{
	ulong t0 = timer_get_us();
	u32 v = readl(0x1401700cUL);

	writel(v & ~BIT(2), 0x1401700cUL);
	while (!(readl(0x1401700cUL) & BIT(2))) {
		if (timer_get_us() - t0 > 50000)
			return -ETIMEDOUT;
		__udelay(50);
	}
	return 0;
}

int board_video_sync(struct udevice *vid)
{
	u32 mm = readl(0x1c001e6cUL);
	u32 d0 = readl(0x1c001e64UL);
	u32 d1 = readl(0x1c001e68UL);
	int ret;

	if ((mm >> 30) != 3 || (d0 >> 30) != 3 || (d1 >> 30) != 3) {
		rubens_disp_err = -ENODEV;
		return 0;
	}
	if ((readl(0x14017014UL) & 3) || !(readl(0x1400402cUL) & BIT(0))) {
		rubens_disp_err = -EINVAL;
		return 0;
	}

	if (!rubens_disp_frames && !rubens_disp_err) {
		/* Clear the 128px notch band above simplefb@fcbf3000 to black. */
		memset((void *)0xfcb3f000UL, 0, 0xb4000UL);
		flush_dcache_range(0xfcb3f000UL, 0xfcbf3000UL);
	}

	/* Force opaque XRGB (0x00rrggbb) by disabling pixel alpha on OVL1_2L L0 */
	clrbits_le32(0x14004030UL, BIT(8));
	clrbits_le32(0x14404030UL, BIT(8));

	/* Ensure DSI start state */
	setbits_le32(0x14017190UL, BIT(1) | BIT(2));
	clrbits_le32(0x14017014UL, 0x3);
	writel(0x55, 0x14017100UL);
	setbits_le32(0x14017104UL, BIT(0));

	ret = rubens_wait_dsi_idle();
	if (ret) {
		rubens_disp_err = -10;
		return ret;
	}

	ret = rubens_wait_dsi_te();
	if (ret) {
		rubens_disp_err = -11;
		return ret;
	}

	if (!readl(0x14001030UL)) {
		writel(0x004e7ff5, 0x14001030UL);
		writel(0x00000202, 0x14001034UL);
		writel(0x0, 0x1400102cUL);
	}
	if (!readl(0x14401030UL)) {
		writel(0x00067ff5, 0x14401030UL);
		writel(0x00000020, 0x14401034UL);
		writel(0x0, 0x1440102cUL);
	}

	/* Arm side then primary mutex */
	writel(0, 0x14401008UL);
	writel(1, 0x14401020UL);
	writel(0, 0x14001008UL);
	writel(1, 0x14001020UL);

	/* Queue DCS 0x2C RAMWR and pulse START */
	clrbits_le32(0x14017010UL, BIT(24));
	setbits_le32(0x1401706cUL, BIT(16));
	writel(0x002c3909, 0x14017d00UL);
	writel(0x00008001, 0x14017060UL);
	clrbits_le32(0x14017000UL, BIT(0));
	setbits_le32(0x14017000UL, BIT(0));

	ret = rubens_wait_dsi_idle();
	clrbits_le32(0x1401706cUL, BIT(16));
	if (ret) {
		rubens_disp_err = -12;
		return ret;
	}

	rubens_disp_frames++;
	rubens_disp_err = 0;
	return 0;
}

int board_late_init(void)
{
	char state[64];
	int ret;

	rubens_wdt_kick(NULL);
	snprintf(state, sizeof(state), "mode=%08x length=%08x status=%08x",
		 readl(MT6895_WDT_MODE), readl(MT6895_WDT_LENGTH),
		 readl(MT6895_WDT_STATUS));
	env_set("fastboot.toprgu-at-boot", state);

	ret = ufs_probe_dev(0);
	if (!ret)
		scsi_scan(false);

	rubens_wdt_kick(NULL);
	return 0;
}

int print_cpuinfo(void)
{
	puts("CPU:   MediaTek MT6895\n");

	return 0;
}

void reset_cpu(void)
{
	psci_system_reset();
}
