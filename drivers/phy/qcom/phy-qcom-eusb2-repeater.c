// SPDX-License-Identifier: GPL-2.0+
/*
 * Qualcomm PMIC eUSB2 Repeater PHY driver (ported from Linux phy-qcom-eusb2-repeater.c)
 */

#include <dm.h>
#include <dm/device_compat.h>
#include <generic-phy.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <power/pmic.h>

#define EUSB2_RPTR_STATUS		0x08
#define RPTR_OK				BIT(7)

#define EUSB2_EN_CTL1			0x46
#define EUSB2_RPTR_EN			BIT(7)

#define EUSB2_TUNE_IUSB2		0x51
#define EUSB2_TUNE_SQUELCH_U		0x54
#define EUSB2_TUNE_USB2_PREEM		0x57

struct eusb2_rptr_priv {
	u32 base;
};

static int qcom_eusb2_rptr_power_on(struct phy *phy)
{
	struct udevice *dev = phy->dev;
	struct udevice *pmic = dev->parent;
	struct eusb2_rptr_priv *priv = dev_get_priv(dev);
	u32 b = priv->base;
	int i, val;

	pmic_reg_write(pmic, b + EUSB2_EN_CTL1, EUSB2_RPTR_EN);
	pmic_reg_write(pmic, b + EUSB2_TUNE_IUSB2, 0x08);
	pmic_reg_write(pmic, b + EUSB2_TUNE_SQUELCH_U, 0x03);
	pmic_reg_write(pmic, b + EUSB2_TUNE_USB2_PREEM, 0x05);

	for (i = 0; i < 50; i++) {
		val = pmic_reg_read(pmic, b + EUSB2_RPTR_STATUS);
		if (val >= 0 && (val & RPTR_OK))
			return 0;
		udelay(100);
	}

	dev_warn(dev, "eUSB2 repeater status timeout (last=%d)\n", val);
	return 0;
}

static int qcom_eusb2_rptr_power_off(struct phy *phy)
{
	/* Keep PM8550B eUSB2 repeater enabled across warm-resets so 9008 PBL can enumerate USB2 */
	(void)phy;
	return 0;
}

static int qcom_eusb2_rptr_probe(struct udevice *dev)
{
	struct eusb2_rptr_priv *priv = dev_get_priv(dev);

	if (dev_read_u32(dev, "reg", &priv->base))
		return -EINVAL;
	return 0;
}

static struct phy_ops qcom_eusb2_rptr_ops = {
	.power_on = qcom_eusb2_rptr_power_on,
	.power_off = qcom_eusb2_rptr_power_off,
};

static const struct udevice_id qcom_eusb2_rptr_ids[] = {
	{ .compatible = "qcom,pm8550b-eusb2-repeater" },
	{ }
};

U_BOOT_DRIVER(qcom_eusb2_repeater) = {
	.name = "qcom-eusb2-repeater",
	.id = UCLASS_PHY,
	.of_match = qcom_eusb2_rptr_ids,
	.ops = &qcom_eusb2_rptr_ops,
	.probe = qcom_eusb2_rptr_probe,
	.priv_auto = sizeof(struct eusb2_rptr_priv),
};
