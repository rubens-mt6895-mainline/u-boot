// SPDX-License-Identifier: GPL-2.0+

#include <bootm.h>
#include <fdt_support.h>
#include <g_dnl.h>
#include <init.h>
#include <asm/armv8/mmu.h>
#include <asm/unaligned.h>
#include <linux/kernel.h>
#include <linux/sizes.h>

#define DEVINFO_PROP		"atag,devinfo"
#define DEVINFO_MAX_WORDS	400

/* Written before relocation, so these must survive the BSS clear. */
unsigned long fw_dtb_pointer __section(".data");
static struct {
	u32 len;
	u32 tag[1 + DEVINFO_MAX_WORDS];
} devinfo __section(".data");

int g_dnl_bind_fixup(struct usb_device_descriptor *desc, const char *name)
{
	bool acm = !strcmp(name, "usb_serial_acm");

	/* Give the ACM console its own identity when switching to fastboot. */
	desc->idVendor = cpu_to_le16(acm ? 0x0525 : CONFIG_USB_GADGET_VENDOR_NUM);
	desc->idProduct = cpu_to_le16(acm ? 0xa4a7 : CONFIG_USB_GADGET_PRODUCT_NUM);
	desc->bDeviceClass = acm ? USB_CLASS_MISC : USB_CLASS_PER_INTERFACE;
	desc->bDeviceSubClass = acm ? 2 : 0;
	desc->bDeviceProtocol = acm ? 1 : 0;
	g_dnl_set_product(acm ? "Rubens U-Boot Serial" : NULL);
	return 0;
}

void board_quiesce_devices(void)
{
	usb_acm_stop();
}

static size_t lk_dram_available(unsigned long addr)
{
	const struct mm_region *region;

	/* Only the two ordinary DRAM windows in MT6895's identity map. */
	for (region = mem_map; region->size; region++) {
		if ((region->attrs & PMD_ATTRINDX_MASK) != PMD_ATTRINDX(MT_NORMAL))
			continue;
		if (addr >= region->phys && addr - region->phys < region->size)
			return region->size - (addr - region->phys);
	}

	return 0;
}

int board_early_init_f(void)
{
	const void *fdt = (const void *)fw_dtb_pointer;
	const void *tag;
	size_t available;
	u32 size, words;
	int chosen, len;

	if (!fdt || !IS_ALIGNED(fw_dtb_pointer, 8))
		return 0;
	available = lk_dram_available(fw_dtb_pointer);
	if (available < sizeof(struct fdt_header) || fdt_check_header(fdt))
		return 0;

	size = fdt_totalsize(fdt);
	/* LK supplies a modern DTB subject to the arm64 Image limit of 2 MiB. */
	if (size > available || size > SZ_2M || fdt_version(fdt) < 16 ||
	    !IS_ALIGNED(fdt_off_dt_struct(fdt), 4) ||
	    !IS_ALIGNED(fdt_off_mem_rsvmap(fdt), 8) || fdt_check_full(fdt, size))
		return 0;

	chosen = fdt_path_offset(fdt, "/chosen");
	if (chosen < 0)
		return 0;
	tag = fdt_getprop(fdt, chosen, DEVINFO_PROP, &len);
	if (!tag || len < (int)sizeof(u32) || len > (int)sizeof(devinfo.tag) ||
	    !IS_ALIGNED(len, sizeof(u32)))
		return 0;

	/* LK's ATAG contains native little-endian words, including the count. */
	words = get_unaligned_le32(tag);
	if (!words || words > len / sizeof(u32) - 1)
		return 0;

	memcpy(devinfo.tag, tag, len);
	devinfo.len = len;
	return 0;
}

int ft_board_setup(void *blob, struct bd_info *bd)
{
	int chosen;

	if (!devinfo.len)
		return 0;

	chosen = fdt_find_or_add_subnode(blob, 0, "chosen");
	if (chosen < 0)
		return chosen;

	return fdt_setprop(blob, chosen, DEVINFO_PROP, devinfo.tag, devinfo.len);
}
