// SPDX-License-Identifier: GPL-2.0+
/*
 * MediaTek MT6895 PMIF SPMI PMIC key button driver for U-Boot.
 */

#include <button.h>
#include <dm.h>
#include <dm/lists.h>
#include <time.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>

#define PMIF_INIT_DONE		0x0000
#define PMIF_SWINF_2_ACC	0x0880
#define PMIF_SWINF_2_RDATA	0x0894
#define PMIF_SWINF_2_VLD_CLR	0x08a4
#define PMIF_SWINF_2_STA	0x08a8

#define SWINF_IDLE		0x00
#define SWINF_WFVLDCLR		0x06
#define GET_SWINF(x)		(((x) >> 1) & 0x7)
#define PMIF_CMD_EXT_REG_LONG	3
#define PMIF_TIMEOUT_US		2000

struct mtk_pmif_btn_priv {
	void __iomem *base;
	u32 sid;
	u32 reg;
	u32 bit;
	u32 code;
};

static int mtk_pmif_spmi_read8(void __iomem *base, u32 sid, u32 addr, u8 *out)
{
	ulong t0;
	u32 init_done, cmd;

	init_done = readl(base + PMIF_INIT_DONE);
	if (!init_done || init_done == 0xffffffffU)
		return -ENODEV;

	t0 = timer_get_us();
	while (GET_SWINF(readl(base + PMIF_SWINF_2_STA)) != SWINF_IDLE) {
		if (timer_get_us() - t0 > PMIF_TIMEOUT_US)
			return -ETIMEDOUT;
		udelay(2);
	}

	cmd = ((u32)PMIF_CMD_EXT_REG_LONG << 30) | ((sid & 0xf) << 24) |
	      (addr & 0xffff);
	writel(cmd, base + PMIF_SWINF_2_ACC);

	t0 = timer_get_us();
	while (GET_SWINF(readl(base + PMIF_SWINF_2_STA)) != SWINF_WFVLDCLR) {
		if (timer_get_us() - t0 > PMIF_TIMEOUT_US)
			return -ETIMEDOUT;
		udelay(2);
	}

	*out = readl(base + PMIF_SWINF_2_RDATA) & 0xff;
	writel(1, base + PMIF_SWINF_2_VLD_CLR);
	return 0;
}

static enum button_state_t mtk_pmif_btn_get_state(struct udevice *dev)
{
	struct mtk_pmif_btn_priv *priv = dev_get_priv(dev);
	u8 val = 0xff;

	if (mtk_pmif_spmi_read8(priv->base, priv->sid, priv->reg, &val))
		return BUTTON_OFF;

	return (val & BIT(priv->bit)) ? BUTTON_OFF : BUTTON_ON;
}

static int mtk_pmif_btn_get_code(struct udevice *dev)
{
	struct mtk_pmif_btn_priv *priv = dev_get_priv(dev);

	return priv->code ? (int)priv->code : -ENODATA;
}

static int mtk_pmif_btn_probe(struct udevice *dev)
{
	struct button_uc_plat *uc_plat = dev_get_uclass_plat(dev);
	struct mtk_pmif_btn_priv *priv = dev_get_priv(dev);
	int ret;

	if (!uc_plat->label)
		return 0;

	priv->base = dev_remap_addr(dev->parent);
	if (!priv->base)
		return -EINVAL;

	priv->sid = dev_read_u32_default(dev, "mediatek,spmi-sid", 4);
	ret = dev_read_u32(dev, "mediatek,pmic-reg", &priv->reg);
	ret = ret ?: dev_read_u32(dev, "mediatek,bit", &priv->bit);
	ret = ret ?: dev_read_u32(dev, "linux,code", &priv->code);
	if (ret)
		return ret;
	if (priv->sid >= 16 || priv->reg > 0xffff || priv->bit >= 8)
		return -EINVAL;

	return 0;
}

static int mtk_pmif_btn_bind(struct udevice *parent)
{
	struct udevice *dev;
	ofnode node;
	int ret;

	dev_for_each_subnode(node, parent) {
		struct button_uc_plat *uc_plat;
		const char *label = ofnode_read_string(node, "label");

		if (!label)
			return -EINVAL;

		ret = device_bind_driver_to_node(parent, "button_mtk_pmif",
						 ofnode_get_name(node),
						 node, &dev);
		if (ret)
			return ret;

		uc_plat = dev_get_uclass_plat(dev);
		uc_plat->label = label;
	}

	return 0;
}

static const struct button_ops mtk_pmif_btn_ops = {
	.get_state	= mtk_pmif_btn_get_state,
	.get_code	= mtk_pmif_btn_get_code,
};

static const struct udevice_id mtk_pmif_btn_ids[] = {
	{ .compatible = "mediatek,mt6895-pmif-keys" },
	{ }
};

U_BOOT_DRIVER(button_mtk_pmif) = {
	.name		= "button_mtk_pmif",
	.id		= UCLASS_BUTTON,
	.of_match	= mtk_pmif_btn_ids,
	.ops		= &mtk_pmif_btn_ops,
	.priv_auto	= sizeof(struct mtk_pmif_btn_priv),
	.bind		= mtk_pmif_btn_bind,
	.probe		= mtk_pmif_btn_probe,
};
