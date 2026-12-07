// SPDX-License-Identifier: GPL-2.0+
/*
 * (C) Copyright 2023 Dzmitry Sankouski <dsankouski@gmail.com>
 */

#include <stdlib.h>
#include <dm.h>
#include <fdtdec.h>
#include <input.h>
#include <keyboard.h>
#include <button.h>
#include <dm/device-internal.h>
#include <log.h>
#include <asm/io.h>
#include <asm/gpio.h>
#include <linux/delay.h>
#include <linux/input.h>

/**
 * struct button_kbd_priv - driver private data
 *
 * @input: input configuration
 * @button_size: number of buttons found
 * @old_state: a pointer to old button states array. Used to determine button state change.
 */
struct button_kbd_priv {
	struct input_config *input;
	u32 button_size;
	struct udevice **buttons;
	int *old_state;
};

static int button_kbd_start(struct udevice *dev)
{
	struct button_kbd_priv *priv = dev_get_priv(dev);
	int count = 0, idx = 0;
	struct udevice *btn;

	free(priv->buttons);
	free(priv->old_state);
	priv->buttons = NULL;
	priv->old_state = NULL;
	priv->button_size = 0;

	uclass_foreach_dev_probe(UCLASS_BUTTON, btn) {
		struct button_uc_plat *uc_plat = dev_get_uclass_plat(btn);

		if (!uc_plat->label)
			continue;
		if (dev_get_flags(btn) & DM_FLAG_ACTIVATED)
			count++;
	}

	if (!count)
		return 0;

	priv->buttons = calloc(count, sizeof(*priv->buttons));
	priv->old_state = calloc(count, sizeof(*priv->old_state));
	if (!priv->buttons || !priv->old_state) {
		free(priv->buttons);
		free(priv->old_state);
		priv->buttons = NULL;
		priv->old_state = NULL;
		return -ENOMEM;
	}

	uclass_foreach_dev_probe(UCLASS_BUTTON, btn) {
		struct button_uc_plat *uc_plat = dev_get_uclass_plat(btn);

		if (!uc_plat->label || !(dev_get_flags(btn) & DM_FLAG_ACTIVATED))
			continue;
		if (idx < count)
			priv->buttons[idx++] = btn;
	}

	priv->button_size = idx;
	return 0;
}

int button_read_keys(struct input_config *input)
{
	struct button_kbd_priv *priv = dev_get_priv(input->dev);
	int i, queued = 0;

	if (!priv->buttons || !priv->old_state)
		return 0;

	for (i = 0; i < priv->button_size; i++) {
		struct udevice *btn = priv->buttons[i];
		int code = button_get_code(btn);
		int state;

		if (code <= 0)
			continue;

		state = button_get_state(btn);
		if (state != BUTTON_OFF && state != BUTTON_ON)
			continue;

		if (state != priv->old_state[i]) {
			priv->old_state[i] = state;
			input_add_keycode(input, code, state == BUTTON_OFF);
			queued++;
		}
	}
	return queued;
}

static const struct keyboard_ops button_kbd_ops = {
	.start	= button_kbd_start,
};

static int button_kbd_probe(struct udevice *dev)
{
	struct button_kbd_priv *priv = dev_get_priv(dev);
	struct keyboard_priv *uc_priv = dev_get_uclass_priv(dev);
	struct stdio_dev *sdev = &uc_priv->sdev;
	struct input_config *input = &uc_priv->input;
	int ret = 0;

	input_init(input, false);
	input_add_tables(input, false);

	/* Register the device. */
	priv->input = input;
	input->dev = dev;
	input->read_keys = button_read_keys;
	strcpy(sdev->name, "button-kbd");
	ret = input_stdio_register(sdev);
	if (ret) {
		debug("%s: input_stdio_register() failed\n", __func__);
		return ret;
	}

	return 0;
}

U_BOOT_DRIVER(button_kbd) = {
	.name		= "button_kbd",
	.id		= UCLASS_KEYBOARD,
	.ops		= &button_kbd_ops,
	.priv_auto	= sizeof(struct button_kbd_priv),
	.probe		= button_kbd_probe,
};

U_BOOT_DRVINFO(button_kbd) = {
	.name = "button_kbd"
};
