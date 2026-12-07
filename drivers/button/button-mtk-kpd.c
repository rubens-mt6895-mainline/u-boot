// SPDX-License-Identifier: GPL-2.0+
/*
 * MediaTek SoC keypad (KPD) matrix button driver for U-Boot.
 */

#include <button.h>
#include <dm.h>
#include <dm/lists.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/errno.h>

#define KPD_MEM1_OFF		0x04
#define KPD_MEM_STRIDE		0x04
#define KPD_BITS_PER_MEM	16

struct mtk_kpd_btn_priv {
	void __iomem *base;
	u32 index;
	u32 code;
};

static enum button_state_t mtk_kpd_btn_get_state(struct udevice *dev)
{
	struct mtk_kpd_btn_priv *priv = dev_get_priv(dev);
	u32 off = KPD_MEM1_OFF + KPD_MEM_STRIDE * (priv->index / KPD_BITS_PER_MEM);
	u32 bit = priv->index % KPD_BITS_PER_MEM;
	u16 val;

	val = readw(priv->base + off);
	return (val & BIT(bit)) ? BUTTON_OFF : BUTTON_ON;
}

static int mtk_kpd_btn_get_code(struct udevice *dev)
{
	struct mtk_kpd_btn_priv *priv = dev_get_priv(dev);

	return priv->code ? (int)priv->code : -ENODATA;
}

static int mtk_kpd_btn_probe(struct udevice *dev)
{
	struct button_uc_plat *uc_plat = dev_get_uclass_plat(dev);
	struct mtk_kpd_btn_priv *priv = dev_get_priv(dev);
	int ret;

	if (!uc_plat->label)
		return 0;

	priv->base = dev_remap_addr(dev->parent);
	if (!priv->base)
		return -EINVAL;

	priv->index = dev_read_u32_default(dev, "mediatek,key-index", 0);
	if (priv->index >= 72)
		return -EINVAL;
	ret = dev_read_u32(dev, "linux,code", &priv->code);

	return ret;
}

static int mtk_kpd_btn_bind(struct udevice *parent)
{
	struct udevice *dev;
	ofnode node;
	int ret;

	dev_for_each_subnode(node, parent) {
		struct button_uc_plat *uc_plat;
		const char *label = ofnode_read_string(node, "label");

		if (!label)
			return -EINVAL;

		ret = device_bind_driver_to_node(parent, "button_mtk_kpd",
						 ofnode_get_name(node),
						 node, &dev);
		if (ret)
			return ret;

		uc_plat = dev_get_uclass_plat(dev);
		uc_plat->label = label;
	}

	return 0;
}

static const struct button_ops mtk_kpd_btn_ops = {
	.get_state	= mtk_kpd_btn_get_state,
	.get_code	= mtk_kpd_btn_get_code,
};

static const struct udevice_id mtk_kpd_btn_ids[] = {
	{ .compatible = "mediatek,mt6895-kpd" },
	{ }
};

U_BOOT_DRIVER(button_mtk_kpd) = {
	.name		= "button_mtk_kpd",
	.id		= UCLASS_BUTTON,
	.of_match	= mtk_kpd_btn_ids,
	.ops		= &mtk_kpd_btn_ops,
	.priv_auto	= sizeof(struct mtk_kpd_btn_priv),
	.bind		= mtk_kpd_btn_bind,
	.probe		= mtk_kpd_btn_probe,
};
