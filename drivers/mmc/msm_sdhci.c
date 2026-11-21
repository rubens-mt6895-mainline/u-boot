// SPDX-License-Identifier: GPL-2.0+
/*
 * Qualcomm SDHCI driver - SD/eMMC controller
 *
 * (C) Copyright 2015 Mateusz Kulikowski <mateusz.kulikowski@gmail.com>
 *
 * Based on Linux driver
 */

#include <clk.h>
#include <div64.h>
#include <dm.h>
#include <malloc.h>
#include <reset.h>
#include <sdhci.h>
#include <wait_bit.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <power/regulator.h>

/* Non-standard registers needed for SDHCI startup */
#define SDCC_MCI_POWER   0x0
#define SDCC_MCI_POWER_SW_RST BIT(7)

/* This is undocumented register */
#define SDCC_MCI_VERSION		0x50
#define SDCC_V5_VERSION			0x318

#define SDCC_VERSION_MAJOR_SHIFT	28
#define SDCC_VERSION_MAJOR_MASK		(0xf << SDCC_VERSION_MAJOR_SHIFT)
#define SDCC_VERSION_MINOR_MASK		0xff

#define SDCC_MCI_STATUS2 0x6C
#define SDCC_MCI_STATUS2_MCI_ACT 0x1
#define SDCC_MCI_HC_MODE 0x78

#define CORE_VENDOR_SPEC_POR_VAL 0xa9c
#define CORE_CLK_PWRSAVE	BIT(1)
#define CORE_IO_PAD_PWR_SWITCH_EN	BIT(15)
#define CORE_IO_PAD_PWR_SWITCH		BIT(16)

#define MAX_PHASES		16
#define CORE_DLL_LOCK		BIT(7)
#define CORE_DLL_EN		BIT(16)
#define CORE_CDR_EN		BIT(17)
#define CORE_CK_OUT_EN		BIT(18)
#define CORE_CDR_EXT_EN		BIT(19)
#define CDR_SELEXT_SHIFT	20
#define CDR_SELEXT_MASK		(0xf << CDR_SELEXT_SHIFT)
#define CMUX_SHIFT_PHASE_SHIFT	24
#define CMUX_SHIFT_PHASE_MASK	(7 << CMUX_SHIFT_PHASE_SHIFT)
#define CORE_DLL_PDN		BIT(29)
#define CORE_DLL_RST		BIT(30)

#define CORE_FLL_CYCLE_CNT	BIT(18)
#define CORE_DLL_CLOCK_DISABLE	BIT(21)

#define DLL_USR_CTL_POR_VAL	0x10800
#define ENABLE_DLL_LOCK_STATUS	BIT(26)
#define FINE_TUNE_MODE_EN	BIT(27)
#define BIAS_OK_SIGNAL		BIT(29)

#define DLL_CONFIG_3_LOW_FREQ_VAL	0x08
#define DLL_CONFIG_3_HIGH_FREQ_VAL	0x10

#define MHZ(X) ((X) * 1000000UL)

struct msm_sdhc_plat {
	struct mmc_config cfg;
	struct mmc mmc;
};

struct msm_sdhc {
	struct sdhci_host host;
	void *base;
	struct clk_bulk clks;
	struct udevice *vqmmc;
	ulong xo_clk_rate;
	bool use_14lpp_dll_reset;
	bool uses_tassadar_dll;
};

struct msm_sdhc_variant_info {
	bool mci_removed;

	u32 core_dll_config;
	u32 core_dll_status;
	u32 core_vendor_spec;
	u32 core_vendor_spec_capabilities0;
	u32 core_dll_config_2;
	u32 core_dll_config_3;
	u32 core_dll_usr_ctl;
};

static int msm_sdc_clk_init(struct udevice *dev)
{
	struct msm_sdhc *prv = dev_get_priv(dev);
	const struct msm_sdhc_variant_info *var_info;
	ofnode node = dev_ofnode(dev);
	ulong clk_rate;
	int ret, i = 0, n_clks;
	const char *clk_name;

	var_info = (void *)dev_get_driver_data(dev);

	if (ofnode_read_u32(node, "max-frequency", (uint *)(&clk_rate)))
		clk_rate = 100000000;
	if (clk_rate > 100000000)
		clk_rate = 100000000;

	ret = clk_get_bulk(dev, &prv->clks);
	if (ret) {
		log_warning("Couldn't get mmc clocks: %d\n", ret);
		return ret;
	}

	ret = clk_enable_bulk(&prv->clks);
	if (ret) {
		log_warning("Couldn't enable mmc clocks: %d\n", ret);
		return ret;
	}

	/* If clock-names is unspecified, then the first clock is the core clock */
	if (!ofnode_get_property(node, "clock-names", &n_clks)) {
		if (!clk_set_rate(&prv->clks.clks[0], clk_rate)) {
			log_warning("Couldn't set core clock rate: %d\n", ret);
			return -EINVAL;
		}
	}

	/* Find the index of the "core" clock */
	while (i < n_clks) {
		ofnode_read_string_index(node, "clock-names", i, &clk_name);
		if (!strcmp(clk_name, "core"))
			break;
		i++;
	}

	if (i >= prv->clks.count) {
		log_warning("Couldn't find core clock (index %d but only have %d clocks)\n", i,
		       prv->clks.count);
		return -EINVAL;
	}

	/* The clock is already enabled by the clk_bulk above */
	clk_rate = clk_set_rate(&prv->clks.clks[i], clk_rate);
	/* If we get a rate of 0 then something has probably gone wrong. */
	if (clk_rate == 0 || IS_ERR((void *)clk_rate)) {
		log_warning("Couldn't set MMC core clock rate: %dE\n", clk_rate ? (int)PTR_ERR((void *)clk_rate) : 0);
		return -EINVAL;
	}

	/* This is the base clock sdhci core will use to configure the SDCLK */
	prv->host.max_clk = clk_rate;

	/* Optional xo clock for 14lpp DLL reset calculation */
	for (i = 0; i < prv->clks.count; i++) {
		if (ofnode_read_string_index(node, "clock-names", i, &clk_name))
			continue;
		if (!strcmp(clk_name, "xo")) {
			prv->xo_clk_rate = clk_get_rate(&prv->clks.clks[i]);
			break;
		}
	}
	if (!prv->xo_clk_rate)
		prv->xo_clk_rate = 19200000;

	writel_relaxed(CORE_VENDOR_SPEC_POR_VAL,
		       prv->host.ioaddr + var_info->core_vendor_spec);

	return 0;
}

static int msm_sdc_mci_init(struct msm_sdhc *prv)
{
	/* Reset the core and Enable SDHC mode */
	writel(readl(prv->base + SDCC_MCI_POWER) | SDCC_MCI_POWER_SW_RST,
	       prv->base + SDCC_MCI_POWER);

	/* Wait for reset to be written to register */
	if (wait_for_bit_le32(prv->base + SDCC_MCI_STATUS2,
			      SDCC_MCI_STATUS2_MCI_ACT, false, 10, false)) {
		printf("msm_sdhci: reset request failed\n");
		return -EIO;
	}

	/* SW reset can take upto 10HCLK + 15MCLK cycles. (min 40us) */
	if (wait_for_bit_le32(prv->base + SDCC_MCI_POWER,
			      SDCC_MCI_POWER_SW_RST, false, 2, false)) {
		printf("msm_sdhci: stuck in reset\n");
		return -ETIMEDOUT;
	}

	/* Enable host-controller mode */
	writel(1, prv->base + SDCC_MCI_HC_MODE);

	return 0;
}

static int msm_dll_poll_ck_out_en(struct sdhci_host *host,
				  const struct msm_sdhc_variant_info *var_info,
				  u8 poll)
{
	u32 wait_cnt = 50;
	u8 ck_out_en;

	ck_out_en = !!(readl(host->ioaddr + var_info->core_dll_config) &
		       CORE_CK_OUT_EN);
	while (ck_out_en != poll) {
		if (--wait_cnt == 0) {
			log_err("msm_sdhci: CK_OUT_EN bit is not %d\n", poll);
			return -ETIMEDOUT;
		}
		udelay(1);
		ck_out_en = !!(readl(host->ioaddr + var_info->core_dll_config) &
			       CORE_CK_OUT_EN);
	}

	return 0;
}

static void msm_cm_dll_set_freq(struct sdhci_host *host,
				const struct msm_sdhc_variant_info *var_info,
				u32 clock)
{
	u32 mclk_freq = 0, config;

	if (clock <= 112000000)
		mclk_freq = 0;
	else if (clock <= 125000000)
		mclk_freq = 1;
	else if (clock <= 137000000)
		mclk_freq = 2;
	else if (clock <= 150000000)
		mclk_freq = 3;
	else if (clock <= 162000000)
		mclk_freq = 4;
	else if (clock <= 175000000)
		mclk_freq = 5;
	else if (clock <= 187000000)
		mclk_freq = 6;
	else if (clock <= 200000000)
		mclk_freq = 7;

	config = readl(host->ioaddr + var_info->core_dll_config);
	config &= ~CMUX_SHIFT_PHASE_MASK;
	config |= mclk_freq << CMUX_SHIFT_PHASE_SHIFT;
	writel(config, host->ioaddr + var_info->core_dll_config);
}

static int msm_init_cm_dll(struct sdhci_host *host, u32 clock)
{
	struct udevice *dev = mmc_to_dev(host->mmc);
	struct msm_sdhc *prv = dev_get_priv(dev);
	const struct msm_sdhc_variant_info *var_info = (void *)dev_get_driver_data(dev);
	int wait_cnt = 50;
	u32 config;

	config = readl(host->ioaddr + var_info->core_vendor_spec);
	config &= ~CORE_CLK_PWRSAVE;
	writel(config, host->ioaddr + var_info->core_vendor_spec);

	if (prv->use_14lpp_dll_reset && var_info->core_dll_config_2) {
		config = readl(host->ioaddr + var_info->core_dll_config);
		config &= ~CORE_CK_OUT_EN;
		writel(config, host->ioaddr + var_info->core_dll_config);

		config = readl(host->ioaddr + var_info->core_dll_config_2);
		config |= CORE_DLL_CLOCK_DISABLE;
		writel(config, host->ioaddr + var_info->core_dll_config_2);
	}

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_DLL_RST;
	writel(config, host->ioaddr + var_info->core_dll_config);

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_DLL_PDN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	msm_cm_dll_set_freq(host, var_info, clock);

	if (prv->use_14lpp_dll_reset && var_info->core_dll_config_2 &&
	    prv->xo_clk_rate) {
		u32 mclk_freq;

		config = readl(host->ioaddr + var_info->core_dll_config_2);
		if (config & CORE_FLL_CYCLE_CNT)
			mclk_freq = DIV_ROUND_CLOSEST_ULL((u64)clock * 8,
							  prv->xo_clk_rate);
		else
			mclk_freq = DIV_ROUND_CLOSEST_ULL((u64)clock * 4,
							  prv->xo_clk_rate);

		config &= ~(0xff << 10);
		config |= mclk_freq << 10;
		writel(config, host->ioaddr + var_info->core_dll_config_2);
		udelay(5);
	}

	config = readl(host->ioaddr + var_info->core_dll_config);
	config &= ~CORE_DLL_RST;
	writel(config, host->ioaddr + var_info->core_dll_config);

	config = readl(host->ioaddr + var_info->core_dll_config);
	config &= ~CORE_DLL_PDN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	if (prv->use_14lpp_dll_reset && var_info->core_dll_config_2) {
		msm_cm_dll_set_freq(host, var_info, clock);
		config = readl(host->ioaddr + var_info->core_dll_config_2);
		config &= ~CORE_DLL_CLOCK_DISABLE;
		writel(config, host->ioaddr + var_info->core_dll_config_2);
	}

	if (prv->uses_tassadar_dll && var_info->core_dll_usr_ctl &&
	    var_info->core_dll_config_3) {
		config = DLL_USR_CTL_POR_VAL | FINE_TUNE_MODE_EN |
			 ENABLE_DLL_LOCK_STATUS | BIAS_OK_SIGNAL;
		writel(config, host->ioaddr + var_info->core_dll_usr_ctl);

		config = readl(host->ioaddr + var_info->core_dll_config_3);
		config &= ~0xff;
		if (clock < 150000000)
			config |= DLL_CONFIG_3_LOW_FREQ_VAL;
		else
			config |= DLL_CONFIG_3_HIGH_FREQ_VAL;
		writel(config, host->ioaddr + var_info->core_dll_config_3);
	}

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_DLL_EN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_CK_OUT_EN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	while (!(readl(host->ioaddr + var_info->core_dll_status) &
		 CORE_DLL_LOCK)) {
		if (--wait_cnt == 0) {
			log_err("msm_sdhci: DLL failed to LOCK\n");
			return -ETIMEDOUT;
		}
		udelay(1);
	}

	return 0;
}

static int msm_config_cm_dll_phase(struct sdhci_host *host, u8 phase)
{
	static const u8 grey_coded_phase_table[] = {
		0x0, 0x1, 0x3, 0x2, 0x6, 0x7, 0x5, 0x4,
		0xc, 0xd, 0xf, 0xe, 0xa, 0xb, 0x9, 0x8
	};
	struct udevice *dev = mmc_to_dev(host->mmc);
	const struct msm_sdhc_variant_info *var_info = (void *)dev_get_driver_data(dev);
	u32 config;
	int rc;

	if (phase >= MAX_PHASES)
		return -EINVAL;

	config = readl(host->ioaddr + var_info->core_dll_config);
	config &= ~(CORE_CDR_EN | CORE_CK_OUT_EN);
	config |= (CORE_CDR_EXT_EN | CORE_DLL_EN);
	writel(config, host->ioaddr + var_info->core_dll_config);

	rc = msm_dll_poll_ck_out_en(host, var_info, 0);
	if (rc)
		return rc;

	config = readl(host->ioaddr + var_info->core_dll_config);
	config &= ~CDR_SELEXT_MASK;
	config |= grey_coded_phase_table[phase] << CDR_SELEXT_SHIFT;
	writel(config, host->ioaddr + var_info->core_dll_config);

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_CK_OUT_EN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	rc = msm_dll_poll_ck_out_en(host, var_info, 1);
	if (rc)
		return rc;

	config = readl(host->ioaddr + var_info->core_dll_config);
	config |= CORE_CDR_EN;
	config &= ~CORE_CDR_EXT_EN;
	writel(config, host->ioaddr + var_info->core_dll_config);

	return 0;
}

static int msm_find_most_appropriate_phase(u8 *phase_table, u8 total_phases)
{
	u8 ranges[MAX_PHASES][MAX_PHASES] = { {0}, {0} };
	u8 phases_per_row[MAX_PHASES] = { 0 };
	int row_index = 0, col_index = 0, selected_row_index = 0, curr_max = 0;
	int i, cnt, phase_0_raw_index = 0, phase_15_raw_index = 0;
	bool phase_0_found = false, phase_15_found = false;

	if (!total_phases || total_phases > MAX_PHASES)
		return -EINVAL;

	for (cnt = 0; cnt < total_phases; cnt++) {
		ranges[row_index][col_index] = phase_table[cnt];
		phases_per_row[row_index] += 1;
		col_index++;

		if ((cnt + 1) == total_phases)
			continue;
		else if ((phase_table[cnt] + 1) != phase_table[cnt + 1]) {
			row_index++;
			col_index = 0;
		}
	}

	if (row_index >= MAX_PHASES)
		return -EINVAL;

	if (!ranges[0][0]) {
		phase_0_found = true;
		phase_0_raw_index = 0;
		for (cnt = 1; cnt <= row_index; cnt++) {
			for (i = 0; i < phases_per_row[cnt]; i++) {
				if (ranges[cnt][i] == 15) {
					phase_15_found = true;
					phase_15_raw_index = cnt;
					break;
				}
			}
		}
	}

	if (phase_0_found && phase_15_found) {
		u8 phases_0 = phases_per_row[phase_0_raw_index];
		u8 phases_15 = phases_per_row[phase_15_raw_index];

		if (phases_0 + phases_15 >= MAX_PHASES)
			return -EINVAL;

		i = phases_15;
		for (cnt = 0; cnt < phases_0; cnt++) {
			ranges[phase_15_raw_index][i] = ranges[phase_0_raw_index][cnt];
			if (++i >= MAX_PHASES)
				break;
		}

		phases_per_row[phase_0_raw_index] = 0;
		phases_per_row[phase_15_raw_index] = phases_15 + phases_0;
	}

	for (cnt = 0; cnt <= row_index; cnt++) {
		if (phases_per_row[cnt] > curr_max) {
			curr_max = phases_per_row[cnt];
			selected_row_index = cnt;
		}
	}

	i = (curr_max * 3) / 4;
	if (i)
		i--;

	return ranges[selected_row_index][i] < MAX_PHASES ?
	       ranges[selected_row_index][i] : -EINVAL;
}

static int msm_sdhci_execute_tuning(struct mmc *mmc, u8 opcode)
{
	struct sdhci_host *host = mmc->priv;
	int tuning_seq_cnt = 10;
	u8 phase, tuned_phases[MAX_PHASES], tuned_phase_cnt = 0;
	u32 clock = host->max_clk ? host->max_clk : mmc->clock;
	int rc;

retry:
	rc = msm_init_cm_dll(host, clock);
	if (rc)
		return rc;

	phase = 0;
	do {
		rc = msm_config_cm_dll_phase(host, phase);
		if (rc)
			return rc;

		rc = mmc_send_tuning(mmc, opcode);
		if (!rc)
			tuned_phases[tuned_phase_cnt++] = phase;
	} while (++phase < MAX_PHASES);

	if (tuned_phase_cnt) {
		if (tuned_phase_cnt == MAX_PHASES && --tuning_seq_cnt) {
			tuned_phase_cnt = 0;
			goto retry;
		}

		rc = msm_find_most_appropriate_phase(tuned_phases, tuned_phase_cnt);
		if (rc < 0)
			return rc;

		phase = rc;
		rc = msm_config_cm_dll_phase(host, phase);
		if (rc)
			return rc;
		log_debug("msm_sdhci: tuned phase %d\n", phase);
		return 0;
	}

	if (--tuning_seq_cnt)
		goto retry;

	log_err("msm_sdhci: tuning failed\n");
	return -EIO;
}

static int msm_sdhci_config_dll(struct sdhci_host *host, u32 clock, bool enable)
{
	struct udevice *dev = mmc_to_dev(host->mmc);
	const struct msm_sdhc_variant_info *var_info = (void *)dev_get_driver_data(dev);
	u32 config;

	if (enable && clock < MHZ(100)) {
		/*
		 * DLL is not required for clock <= 100MHz
		 * Thus, make sure DLL is disabled when not required
		 */
		config = readl(host->ioaddr + var_info->core_dll_config);
		config &= ~(CORE_CDR_EN | CORE_CK_OUT_EN | CORE_DLL_EN);
		config |= CORE_DLL_RST;
		writel(config, host->ioaddr + var_info->core_dll_config);

		config = readl(host->ioaddr + var_info->core_dll_config);
		config |= CORE_DLL_PDN;
		writel(config, host->ioaddr + var_info->core_dll_config);
	}

	return 0;
}

static void msm_sdhci_set_control_reg(struct sdhci_host *host)
{
	struct udevice *dev = mmc_to_dev(host->mmc);
	const struct msm_sdhc_variant_info *var_info = (void *)dev_get_driver_data(dev);
	u32 config;

	sdhci_set_control_reg(host);

	if (host->mmc->signal_voltage == MMC_SIGNAL_VOLTAGE_180) {
		config = readl(host->ioaddr + var_info->core_vendor_spec);
		config |= CORE_IO_PAD_PWR_SWITCH_EN | CORE_IO_PAD_PWR_SWITCH;
		writel(config, host->ioaddr + var_info->core_vendor_spec);
	}
}

struct sdhci_ops msm_sdhci_ops = {
	.config_dll = &msm_sdhci_config_dll,
	.set_control_reg = &msm_sdhci_set_control_reg,
	.platform_execute_tuning = &msm_sdhci_execute_tuning,
};

static int msm_sdc_probe(struct udevice *dev)
{
	struct mmc_uclass_priv *upriv = dev_get_uclass_priv(dev);
	struct msm_sdhc_plat *plat = dev_get_plat(dev);
	struct msm_sdhc *prv = dev_get_priv(dev);
	const struct msm_sdhc_variant_info *var_info;
	struct sdhci_host *host = &prv->host;
	u32 core_version, core_minor, core_major;
	struct reset_ctl bcr_rst;
	u32 caps;
	int ret;

	ret = reset_get_by_index(dev, 0, &bcr_rst);
	if (!ret) {
		reset_assert(&bcr_rst);
		udelay(200);
		reset_deassert(&bcr_rst);
		udelay(200);
	}

	host->quirks = SDHCI_QUIRK_WAIT_SEND_CMD | SDHCI_QUIRK_BROKEN_R1B;

	host->max_clk = 0;

	/* Init clocks */
	ret = msm_sdc_clk_init(dev);
	if (ret)
		return ret;

	var_info = (void *)dev_get_driver_data(dev);
	/* Get the vqmmc regulator and enable it if available */
	device_get_supply_regulator(dev, "vqmmc-supply", &prv->vqmmc);
	if (prv->vqmmc) {
		int uv = regulator_get_value(prv->vqmmc);

		ret = regulator_set_enable_if_allowed(prv->vqmmc, true);
		if (ret) {
			printf("Failed to enable the VQMMC regulator\n");
			return ret;
		}
		if (uv > 0 && uv <= 1950000) {
			u32 vs = readl(host->ioaddr + var_info->core_vendor_spec);

			vs |= CORE_IO_PAD_PWR_SWITCH_EN | CORE_IO_PAD_PWR_SWITCH;
			writel(vs, host->ioaddr + var_info->core_vendor_spec);
		}
	}

	if (!var_info->mci_removed) {
		ret = msm_sdc_mci_init(prv);
		if (ret)
			return ret;
	}

	if (!var_info->mci_removed)
		core_version = readl(prv->base + SDCC_MCI_VERSION);
	else
		core_version = readl(host->ioaddr + SDCC_V5_VERSION);

	core_major = (core_version & SDCC_VERSION_MAJOR_MASK);
	core_major >>= SDCC_VERSION_MAJOR_SHIFT;

	core_minor = core_version & SDCC_VERSION_MINOR_MASK;

	prv->use_14lpp_dll_reset = (core_major == 1 && core_minor >= 0x42);
	prv->uses_tassadar_dll = (core_major == 1 && core_minor >= 0x71);

	log_debug("SDCC version %d.%d\n", core_major, core_minor);

	/*
	 * Support for some capabilities is not advertised by newer
	 * controller versions and must be explicitly enabled.
	 */
	if (core_major >= 1 && core_minor != 0x11 && core_minor != 0x12) {
		caps = readl(host->ioaddr + SDHCI_CAPABILITIES);
		caps |= SDHCI_CAN_VDD_300 | SDHCI_CAN_DO_8BIT;
		writel(caps, host->ioaddr + var_info->core_vendor_spec_capabilities0);
	}

	ret = mmc_of_parse(dev, &plat->cfg);
	if (ret)
		return ret;

	host->mmc = &plat->mmc;
	host->mmc->dev = dev;
	host->ops = &msm_sdhci_ops;
	ret = sdhci_setup_cfg(&plat->cfg, host, 0, 0);
	if (ret)
		return ret;
	plat->cfg.b_max = min_t(uint, plat->cfg.b_max, 1024);
	host->mmc->priv = &prv->host;
	upriv->mmc = host->mmc;

	return sdhci_probe(dev);
}

static int msm_sdc_remove(struct udevice *dev)
{
	struct msm_sdhc *priv = dev_get_priv(dev);
	const struct msm_sdhc_variant_info *var_info;

	var_info = (void *)dev_get_driver_data(dev);

	/* Disable host-controller mode */
	if (!var_info->mci_removed && priv->base)
		writel(0, priv->base + SDCC_MCI_HC_MODE);

	clk_release_bulk(&priv->clks);

	return 0;
}

static int msm_of_to_plat(struct udevice *dev)
{
	struct msm_sdhc *priv = dev_get_priv(dev);
	const struct msm_sdhc_variant_info *var_info;
	struct sdhci_host *host = &priv->host;
	int ret;

	var_info = (void*)dev_get_driver_data(dev);

	host->name = strdup(dev->name);
	host->ioaddr = dev_read_addr_ptr(dev);
	ret = dev_read_u32(dev, "bus-width", &host->bus_width);
	if (ret)
		host->bus_width = 4;
	ret = dev_read_u32(dev, "index", &host->index);
	if (ret)
		host->index = 0;
	priv->base = dev_read_addr_index_ptr(dev, 1);

	if (!host->ioaddr)
		return -EINVAL;

	if (!var_info->mci_removed && !priv->base) {
		printf("msm_sdhci: MCI base address not found\n");
		return -EINVAL;
	}

	return 0;
}

static int msm_sdc_bind(struct udevice *dev)
{
	struct msm_sdhc_plat *plat = dev_get_plat(dev);

	return sdhci_bind(dev, &plat->mmc, &plat->cfg);
}

static const struct msm_sdhc_variant_info msm_sdhc_mci_var = {
	.mci_removed = false,

	.core_dll_config = 0x100,
	.core_dll_status = 0x108,
	.core_vendor_spec = 0x10c,
	.core_vendor_spec_capabilities0 = 0x11c,
};

static const struct msm_sdhc_variant_info msm_sdhc_v5_var = {
	.mci_removed = true,

	.core_dll_config = 0x200,
	.core_dll_status = 0x208,
	.core_vendor_spec = 0x20c,
	.core_vendor_spec_capabilities0 = 0x21c,
	.core_dll_config_2 = 0x254,
	.core_dll_config_3 = 0x258,
	.core_dll_usr_ctl = 0x388,
};

static const struct udevice_id msm_mmc_ids[] = {
	{ .compatible = "qcom,sdhci-msm-v4", .data = (ulong)&msm_sdhc_mci_var },
	{ .compatible = "qcom,sdhci-msm-v5", .data = (ulong)&msm_sdhc_v5_var },
	{ }
};

U_BOOT_DRIVER(msm_sdc_drv) = {
	.name		= "msm_sdc",
	.id		= UCLASS_MMC,
	.of_match	= msm_mmc_ids,
	.of_to_plat = msm_of_to_plat,
	.ops		= &sdhci_ops,
	.bind		= msm_sdc_bind,
	.probe		= msm_sdc_probe,
	.remove		= msm_sdc_remove,
	.priv_auto	= sizeof(struct msm_sdhc),
	.plat_auto	= sizeof(struct msm_sdhc_plat),
};
