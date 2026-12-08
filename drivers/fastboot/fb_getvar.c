// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (C) 2016 The Android Open Source Project
 */

#include <env.h>
#include <fastboot.h>
#include <fastboot-internal.h>
#include <fb_mmc.h>
#include <fb_block.h>
#include <fb_nand.h>
#include <fb_spi_flash.h>
#include <fs.h>
#include <part.h>
#include <version.h>
#include <vsprintf.h>
#include <linux/printk.h>

static void getvar_version(char *var_parameter, char *response);
static void getvar_version_bootloader(char *var_parameter, char *response);
static void getvar_downloadsize(char *var_parameter, char *response);
static void getvar_serialno(char *var_parameter, char *response);
static void getvar_version_baseband(char *var_parameter, char *response);
static void getvar_product(char *var_parameter, char *response);
static void getvar_platform(char *var_parameter, char *response);
static void getvar_current_slot(char *var_parameter, char *response);
static void getvar_has_slot(char *var_parameter, char *response);
static void getvar_partition_type(char *part_name, char *response);
static void getvar_partition_size(char *part_name, char *response);
static void getvar_is_userspace(char *var_parameter, char *response);

static const struct getvar_entry {
	const char *variable;
	bool list;
	void (*dispatch)(char *var_parameter, char *response);
} getvar_dispatch[] = {
	{
		.variable = "version",
		.dispatch = getvar_version,
		.list = true,
	}, {
		.variable = "version-bootloader",
		.dispatch = getvar_version_bootloader,
		.list = true
	}, {
		.variable = "downloadsize",
		.dispatch = getvar_downloadsize,
		.list = true
	}, {
		.variable = "max-download-size",
		.dispatch = getvar_downloadsize,
		.list = true
	}, {
		.variable = "serialno",
		.dispatch = getvar_serialno,
		.list = true
	}, {
		.variable = "version-baseband",
		.dispatch = getvar_version_baseband,
		.list = true
	}, {
		.variable = "product",
		.dispatch = getvar_product,
		.list = true
	}, {
		.variable = "platform",
		.dispatch = getvar_platform,
		.list = true
	}, {
		.variable = "current-slot",
		.dispatch = getvar_current_slot,
		.list = true
#if IS_ENABLED(CONFIG_FASTBOOT_FLASH)
	}, {
		.variable = "has-slot",
		.dispatch = getvar_has_slot,
		.list = false
#endif
#if IS_ENABLED(CONFIG_FASTBOOT_FLASH_MMC) || IS_ENABLED(CONFIG_FASTBOOT_FLASH_BLOCK)
	}, {
		.variable = "partition-type",
		.dispatch = getvar_partition_type,
		.list = false
#endif
#if IS_ENABLED(CONFIG_FASTBOOT_FLASH)
	}, {
		.variable = "partition-size",
		.dispatch = getvar_partition_size,
		.list = false
#endif
	}, {
		.variable = "is-userspace",
		.dispatch = getvar_is_userspace,
		.list = true
	}
};

/**
 * Get partition number and size for any storage type.
 *
 * Can be used to check if partition with specified name exists.
 *
 * If error occurs, this function guarantees to fill @p response with fail
 * string. @p response can be rewritten in caller, if needed.
 *
 * @param[in] part_name Info for which partition name to look for
 * @param[in,out] response Pointer to fastboot response buffer
 * @param[out] size If not NULL, will contain partition size
 * Return: Partition number or negative value on error
 */
static int getvar_get_part_info(const char *part_name, char *response,
				u64 *size)
{
	int r;
	struct blk_desc *dev_desc;
	struct disk_partition disk_part;
	struct part_info *part_info;

	if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_BLOCK)) {
		r = fastboot_block_get_part_info(part_name, &dev_desc, &disk_part,
						 response);
		if (r >= 0 && size)
			*size = (u64)disk_part.size * disk_part.blksz;
	} else if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_MMC)) {
		r = fastboot_mmc_get_part_info(part_name, &dev_desc, &disk_part,
					       response);
		if (r >= 0 && size)
			*size = (u64)disk_part.size * disk_part.blksz;
	} else if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_NAND)) {
		r = fastboot_nand_get_part_info(part_name, &part_info, response);
		if (r >= 0 && size)
			*size = part_info->size;
	} else if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_SPI)) {
		r = fastboot_spi_flash_get_part_info(part_name, &disk_part,
						     response);
		if (r >= 0 && size)
			*size = (u64)disk_part.size * disk_part.blksz;
	} else {
		fastboot_fail("this storage is not supported in bootloader", response);
		r = -ENODEV;
	}

	return r;
}

static void getvar_version(char *var_parameter, char *response)
{
	fastboot_okay(FASTBOOT_VERSION, response);
}

static void getvar_version_bootloader(char *var_parameter, char *response)
{
	fastboot_okay(U_BOOT_VERSION, response);
}

static void getvar_downloadsize(char *var_parameter, char *response)
{
	fastboot_response("OKAY", response, "0x%08x", fastboot_buf_size);
}

static void getvar_serialno(char *var_parameter, char *response)
{
	const char *tmp = env_get("serial#");

	if (tmp)
		fastboot_okay(tmp, response);
	else
		fastboot_fail("Value not set", response);
}

static void getvar_version_baseband(char *var_parameter, char *response)
{
	fastboot_okay("N/A", response);
}

static void getvar_product(char *var_parameter, char *response)
{
	const char *board = env_get("board");

	if (board)
		fastboot_okay(board, response);
	else
		fastboot_fail("Board not set", response);
}

static void getvar_platform(char *var_parameter, char *response)
{
	const char *p = env_get("platform");

	if (p)
		fastboot_okay(p, response);
	else
		fastboot_fail("platform not set", response);
}

static void getvar_current_slot(char *var_parameter, char *response)
{
	/* A/B not implemented, for now always return "a" */
	fastboot_okay("a", response);
}

static void __maybe_unused getvar_has_slot(char *part_name, char *response)
{
	char slotted[PART_NAME_LEN];
	int len;

	if (!part_name || !part_name[0] || strlen(part_name) >= PART_NAME_LEN) {
		fastboot_fail("invalid partition name", response);
		return;
	}

	len = snprintf(slotted, sizeof(slotted), "%s_a", part_name);
	if (len < sizeof(slotted)) {
		if (getvar_get_part_info(slotted, response, NULL) >= 0)
			goto slotted;
		slotted[len - 1] = 'b';
		if (getvar_get_part_info(slotted, response, NULL) >= 0)
			goto slotted;
	}

	if (getvar_get_part_info(part_name, response, NULL) >= 0)
		fastboot_okay("no", response);
	return;

slotted:
	fastboot_okay("yes", response);
}

static void partition_type_response(struct blk_desc *desc, int part, char *response)
{
	if (fs_set_blk_dev_with_part(desc, part) < 0) {
		fastboot_okay("raw", response);
		return;
	}

	fastboot_okay(fs_get_type_name(), response);
	fs_close();
}

static void __maybe_unused getvar_partition_type(char *part_name, char *response)
{
	struct blk_desc *desc;
	struct disk_partition info;
	int part;

	if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_BLOCK))
		part = fastboot_block_get_part_info(part_name, &desc, &info, response);
	else
		part = fastboot_mmc_get_part_info(part_name, &desc, &info, response);

	if (part >= 0)
		partition_type_response(desc, part, response);
}

static void partition_size_response(u64 size, char *response)
{
	fastboot_response("OKAY", response, "0x%016llx", (unsigned long long)size);
}

static void __maybe_unused getvar_partition_size(char *part_name, char *response)
{
	u64 size;

	if (getvar_get_part_info(part_name, response, &size) >= 0)
		partition_size_response(size, response);
}

static void getvar_is_userspace(char *var_parameter, char *response)
{
	fastboot_okay("no", response);
}

static const char *getvar_override(const char *name)
{
	char key[sizeof("fastboot.") + FASTBOOT_COMMAND_LEN];

	snprintf(key, sizeof(key), "fastboot.%s", name);
	return env_get(key);
}

static struct {
	unsigned int dispatch;
	int part;
	int max_parts;
	struct blk_desc *desc;
	char pending_value[FASTBOOT_RESPONSE_LEN];
} all;

static void getvar_all_start(void)
{
	struct part_driver *drv;

	memset(&all, 0, sizeof(all));
#if defined(CONFIG_FASTBOOT_FLASH_BLOCK)
	all.desc = blk_get_dev(CONFIG_FASTBOOT_FLASH_BLOCK_INTERFACE_NAME,
			       CONFIG_FASTBOOT_FLASH_BLOCK_DEVICE_ID);
#elif defined(CONFIG_FASTBOOT_FLASH_MMC)
	all.desc = blk_get_dev("mmc", CONFIG_FASTBOOT_FLASH_MMC_DEV);
#endif
	if (all.desc) {
		drv = part_driver_lookup_type(all.desc);
		if (drv)
			all.max_parts = drv->max_entries;
	}
}

/* has-slot takes a slot family name, while size and type take the GPT name. */
static bool slot_family_name(char *name)
{
	struct disk_partition info;
	size_t len = strlen(name);

	if (len <= 2 || name[len - 2] != '_')
		return true;
	if (name[len - 1] == 'b') {
		name[len - 1] = 'a';
		if (part_get_info_by_name(all.desc, name, &info) >= 0)
			return false;
	} else if (name[len - 1] != 'a') {
		return true;
	}

	name[len - 2] = '\0';
	/* A separate unsuffixed entry will already report this family. */
	return part_get_info_by_name(all.desc, name, &info) < 0;
}

void fastboot_getvar_all(char *response)
{
	struct disk_partition info;
	char key[FASTBOOT_COMMAND_LEN];
	char value[FASTBOOT_RESPONSE_LEN];
	const char *override, *name;

	if (all.pending_value[0]) {
		fastboot_response("INFO", response, "%s", all.pending_value);
		all.pending_value[0] = '\0';
		return;
	}

	while (all.dispatch < ARRAY_SIZE(getvar_dispatch)) {
		const struct getvar_entry *var = &getvar_dispatch[all.dispatch];

		name = var->variable;
		if (var->list) {
			all.dispatch++;
		} else {
			if (all.part >= all.max_parts) {
				all.part = 0;
				all.dispatch++;
				continue;
			}
			if (part_get_info(all.desc, ++all.part, &info) || !info.name[0])
				continue;
			if (var->dispatch == getvar_has_slot &&
			    !slot_family_name((char *)info.name))
				continue;
			snprintf(key, sizeof(key), "%s:%s", name, info.name);
			name = key;
		}

		override = getvar_override(name);
		if (override)
			fastboot_okay(override, value);
		else if (var->list)
			var->dispatch(NULL, value);
		else if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_BLOCK) &&
			 var->dispatch == getvar_partition_size)
			partition_size_response((u64)info.size * info.blksz, value);
		else if (IS_ENABLED(CONFIG_FASTBOOT_FLASH_BLOCK) &&
			 var->dispatch == getvar_partition_type)
			partition_type_response(all.desc, all.part, value);
		else
			var->dispatch((char *)info.name, value);

		/* Keep a long value intact in a second INFO packet. */
		if (4 + strlen(name) + 2 + strlen(value + 4) >= FASTBOOT_RESPONSE_LEN) {
			strlcpy(all.pending_value, value + 4, sizeof(all.pending_value));
			fastboot_response("INFO", response, "%s:", name);
		} else {
			fastboot_response("INFO", response, "%s: %s", name, value + 4);
		}
		return;
	}

	fastboot_okay(NULL, response);
}

/**
 * fastboot_getvar() - Writes variable indicated by cmd_parameter to response.
 *
 * @cmd_parameter: Pointer to command parameter
 * @response: Pointer to fastboot response buffer
 *
 * Look up cmd_parameter first as an environment variable of the form
 * fastboot.<cmd_parameter>, if that exists return use its value to set
 * response.
 *
 * Otherwise lookup the name of variable and execute the appropriate
 * function to return the requested value.
 */
void fastboot_getvar(char *cmd_parameter, char *response)
{
	if (!cmd_parameter) {
		fastboot_fail("missing var", response);
	} else if (!strcmp(cmd_parameter, "all")) {
		getvar_all_start();
		fastboot_response(FASTBOOT_MULTIRESPONSE_START, response, NULL);
	} else {
		int i;
		char *var_parameter = cmd_parameter;
		const char *s;

		s = getvar_override(cmd_parameter);
		if (s) {
			fastboot_response("OKAY", response, "%s", s);
			return;
		}

		strsep(&var_parameter, ":");
		for (i = 0; i < ARRAY_SIZE(getvar_dispatch); ++i) {
			if (!strcmp(getvar_dispatch[i].variable,
				    cmd_parameter)) {
				getvar_dispatch[i].dispatch(var_parameter,
							    response);
				return;
			}
		}
		pr_warn("WARNING: unknown variable: %s\n", cmd_parameter);
		fastboot_fail("Variable not implemented", response);
	}
}
