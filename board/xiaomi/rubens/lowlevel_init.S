/* SPDX-License-Identifier: GPL-2.0+ */

#include <linux/linkage.h>

/* LK enters the arm64 Image with the physical FDT address in x0. */
ENTRY(save_boot_params)
	adrp	x8, fw_dtb_pointer
	str	x0, [x8, :lo12:fw_dtb_pointer]
	b	save_boot_params_ret
ENDPROC(save_boot_params)
