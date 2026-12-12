// SPDX-License-Identifier: GPL-2.0+

#include <android_bootloader_message.h>
#include <android_image.h>
#include <bootm.h>
#include <event.h>
#include <fdt_support.h>
#include <fdtdec.h>
#include <g_dnl.h>
#include <init.h>
#include <memalign.h>
#include <part.h>
#include <asm/armv8/mmu.h>
#include <asm/unaligned.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <u-boot/crc.h>

#define DEVINFO_PROP		"atag,devinfo"
#define DEVINFO_MAX_WORDS	400

/* Written before relocation, so these must survive the BSS clear. */
unsigned long fw_dtb_pointer __section(".data");
static char lk_slot __section(".data");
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

static ulong lk_initrd_addr(const void *fdt, int chosen, const char *name)
{
	const fdt32_t *cells;
	int len;

	cells = fdt_getprop(fdt, chosen, name, &len);
	if (!cells || (len != 4 && len != 8))
		return 0;

	return fdtdec_get_number(cells, len / sizeof(*cells));
}

/* LK appends androidboot.slot_suffix to the original Android initrd. */
static char lk_boot_slot(const void *fdt, int chosen)
{
	static const char key[] = "androidboot.slot_suffix=";
	const size_t key_len = sizeof(key) - 1;
	const size_t trailer_size = BOOTCONFIG_TRAILER_SIZE;
	ulong start = lk_initrd_addr(fdt, chosen, "linux,initrd-start");
	ulong end = lk_initrd_addr(fdt, chosen, "linux,initrd-end");
	const u8 *trailer, *data, *line, *nl;
	u32 size, sum = 0;
	char slot = 0;

	if (end <= start || end - start > lk_dram_available(start) ||
	    end - start < trailer_size)
		return 0;

	trailer = (const u8 *)(end - trailer_size);
	if (memcmp((const void *)(end - BOOTCONFIG_MAGIC_SIZE),
		   BOOTCONFIG_MAGIC, BOOTCONFIG_MAGIC_SIZE))
		return 0;
	size = get_unaligned_le32(trailer);
	if (size > SZ_32K || size > end - start - trailer_size)
		return 0;
	data = trailer - size;
	for (u32 i = 0; i < size; i++)
		sum += data[i];
	if (sum != get_unaligned_le32(trailer + BOOTCONFIG_SIZE_SIZE))
		return 0;

	for (line = data; line < trailer; line = nl + 1) {
		size_t len;

		nl = memchr(line, '\n', trailer - line);
		if (!nl)
			nl = trailer;
		len = nl - line;
		if (len >= key_len && !memcmp(line, key, key_len)) {
			if (slot || len != key_len + 2 || line[key_len] != '_')
				return 0;
			slot = line[key_len + 1];
			if (slot != 'a' && slot != 'b')
				return 0;
		}
		if (nl == trailer)
			break;
	}

	return slot;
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
	lk_slot = lk_boot_slot(fdt, chosen);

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

static u32 boot_control_crc(const struct bootloader_control *ctrl)
{
	return cpu_to_le32(crc32(0, (const u8 *)ctrl,
				 offsetof(struct bootloader_control, crc32_le)));
}

static int rubens_mark_boot_successful(char slot)
{
	/* The 32-byte control record shares a 4 KiB UFS block with the BCB. */
	ALLOC_CACHE_ALIGN_BUFFER(struct bootloader_message_ab, msg, 1);
	struct bootloader_control *ctrl = (void *)msg->slot_suffix;
	struct slot_metadata *info;
	struct disk_partition misc;
	struct blk_desc *dev;

	if (slot != 'a' && slot != 'b')
		return -ENODATA;
	dev = blk_get_dev("scsi", 2);
	if (!dev || dev->lun != 2 || dev->blksz != sizeof(*msg) ||
	    dev->part_type != PART_TYPE_EFI)
		return -ENODEV;
	if (part_get_info_by_name(dev, "misc", &misc) < 0 ||
	    !misc.start || !misc.size || misc.start >= dev->lba ||
	    misc.size > dev->lba - misc.start)
		return -EINVAL;
	if (blk_dread(dev, misc.start, 1, msg) != 1)
		return -EIO;

	if (le32_to_cpu(ctrl->magic) != BOOT_CTRL_MAGIC ||
	    ctrl->version != BOOT_CTRL_VERSION || ctrl->nb_slot != 2 ||
	    ctrl->crc32_le != boot_control_crc(ctrl) ||
	    ctrl->slot_suffix[0] != '_' || ctrl->slot_suffix[1] != slot ||
	    ctrl->slot_suffix[2])
		return -EINVAL;

	info = &ctrl->slot_info[slot - 'a'];
	if (!info->priority || info->verity_corrupted)
		return -EINVAL;
	if (info->successful_boot && info->tries_remaining)
		return 0;

	info->successful_boot = 1;
	/* Keep the slot bootable even on the last attempt, as in Android. */
	info->tries_remaining = 1;
	ctrl->crc32_le = boot_control_crc(ctrl);
	if (blk_dwrite(dev, misc.start, 1, msg) != 1)
		return -EIO;
	printf("Rubens: marked slot _%c successful\n", slot);

	return 0;
}

/* Reaching the U-Boot menu is the success criterion for this boot slot. */
static int rubens_boot_success(void)
{
	int ret = rubens_mark_boot_successful(lk_slot);

	if (ret)
		printf("Rubens: cannot mark boot successful (%d)\n", ret);

	/* Keep the menu available for recovery even if misc is unreadable. */
	return 0;
}
EVENT_SPY_SIMPLE(EVT_MAIN_LOOP, rubens_boot_success);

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
