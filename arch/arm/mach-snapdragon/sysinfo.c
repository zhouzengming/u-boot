// SPDX-License-Identifier: GPL-2.0+
/*
 * Qualcomm SMEM socinfo-backed UCLASS_SYSINFO driver for SMBIOS population.
 */

#define LOG_CATEGORY UCLASS_SYSINFO

#include <dm.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <soc/qcom/smem.h>
#include <soc/qcom/socinfo.h>
#include <sysinfo.h>
#include <u-boot/sha256.h>
#include <vsprintf.h>

#include "qcom-priv.h"

/* Fixed namespace UUID for deterministic Qualcomm SoC hardware UUIDv5 */
static const u8 qcom_hw_uuid_ns[16] = {
	0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1,
	0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8,
};

struct qcom_sysinfo_priv {
	bool has_uuid;
	u8 uuid[16];
	char serial[16];
	char board_serial[64];
	char asset_tag[64];
	char soc_ver[32];
	char board_ver[32];
	char sku[64];
};

static void qcom_format_feature_code(u32 fc, char *out, size_t sz)
{
	out[0] = '\0';

	if (fc >= SOCINFO_FC_AA && fc <= SOCINFO_FC_AH)
		snprintf(out, sz, "A%c", 'A' + (fc - SOCINFO_FC_AA));
	else if (fc >= SOCINFO_FC_Yn(0) && fc <= SOCINFO_FC_INT_MAX)
		snprintf(out, sz, "Y%X", fc - SOCINFO_FC_Yn(0));
}

static int qcom_sysinfo_detect(struct udevice *dev)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);
	const struct socinfo *info;
	size_t item_size = 0;
	u32 soc_id, ver, serial_num = 0;
	char chip_id[SMEM_SOCINFO_CHIP_ID_LENGTH + 1] = { 0 };
	char fc_str[8] = { 0 };
	u32 pcode = SOCINFO_PC_UNKNOWN;

	memset(priv, 0, sizeof(*priv));

	qcom_smem_init();

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_HW_SW_BUILD_ID, &item_size);
	if (IS_ERR_OR_NULL(info) ||
	    item_size < offsetof(struct socinfo, build_id))
		return 0;

	soc_id = le32_to_cpu(info->id);
	ver = le32_to_cpu(info->ver);
	snprintf(priv->soc_ver, sizeof(priv->soc_ver), "SoC rev %u.%u",
		 SOCINFO_MAJOR(ver), SOCINFO_MINOR(ver));

	if (offsetof(struct socinfo, plat_ver) + sizeof(info->plat_ver) <= item_size) {
		u32 pver = le32_to_cpu(info->plat_ver);

		snprintf(priv->board_ver, sizeof(priv->board_ver), "%u.%u",
			 SOCINFO_MAJOR(pver), SOCINFO_MINOR(pver));
	}

	if (offsetof(struct socinfo, serial_num) + sizeof(info->serial_num) <= item_size)
		serial_num = le32_to_cpu(info->serial_num);

	if (serial_num) {
		struct {
			u8 ns[16];
			__le32 id;
			__le32 chip_family;
			__le32 raw_device_family;
			__le32 raw_device_num;
			__le32 serial_num;
		} __packed seed;
		u8 digest[SHA256_SUM_LEN];

		snprintf(priv->serial, sizeof(priv->serial), "%08x", serial_num);

		memset(&seed, 0, sizeof(seed));
		memcpy(seed.ns, qcom_hw_uuid_ns, sizeof(seed.ns));
		seed.id = info->id;
		seed.serial_num = info->serial_num;
		if (offsetof(struct socinfo, raw_device_num) +
		    sizeof(info->raw_device_num) <= item_size) {
			seed.chip_family = info->chip_family;
			seed.raw_device_family = info->raw_device_family;
			seed.raw_device_num = info->raw_device_num;
		}

		sha256_csum_wd((const unsigned char *)&seed, sizeof(seed),
			       digest, CHUNKSZ_SHA256);
		memcpy(priv->uuid, digest, sizeof(priv->uuid));
		/*
		 * SMBIOS 2.6+ Type 1 UUID uses little-endian encoding for the
		 * first 3 fields (time_low, time_mid, time_hi_and_version), so
		 * the version nibble resides in byte 7 and RFC-4122 variant in
		 * byte 8.
		 */
		priv->uuid[7] = (priv->uuid[7] & 0x0f) | 0x50;
		priv->uuid[8] = (priv->uuid[8] & 0x3f) | 0x80;
		priv->has_uuid = true;
	}

	if (offsetof(struct socinfo, chip_id) + sizeof(info->chip_id) <= item_size) {
		memcpy(chip_id, info->chip_id, SMEM_SOCINFO_CHIP_ID_LENGTH);
		chip_id[SMEM_SOCINFO_CHIP_ID_LENGTH] = '\0';
	}
	if (!chip_id[0] && soc_id)
		snprintf(chip_id, sizeof(chip_id), "SOC%u", soc_id);

	if (offsetof(struct socinfo, pcode) + sizeof(info->pcode) <= item_size) {
		qcom_format_feature_code(le32_to_cpu(info->feature_code),
					 fc_str, sizeof(fc_str));
		pcode = le32_to_cpu(info->pcode);
	}

	if (chip_id[0]) {
		bool valid_pcode = pcode > SOCINFO_PC_UNKNOWN &&
				   pcode < SOCINFO_PC_RESERVE;

		if (fc_str[0] && valid_pcode)
			snprintf(priv->sku, sizeof(priv->sku), "%s-%s-P%u",
				 chip_id, fc_str, pcode);
		else if (fc_str[0])
			snprintf(priv->sku, sizeof(priv->sku), "%s-%s",
				 chip_id, fc_str);
		else if (valid_pcode)
			snprintf(priv->sku, sizeof(priv->sku), "%s-P%u",
				 chip_id, pcode);
		else
			strlcpy(priv->sku, chip_id, sizeof(priv->sku));
	}

	{
		const struct qcom_factory_info *fi = qcom_get_factory_info();

		if (fi && fi->board_sn[0])
			strlcpy(priv->board_serial, fi->board_sn,
				sizeof(priv->board_serial));
		else
			strlcpy(priv->board_serial, priv->serial,
				sizeof(priv->board_serial));

		if (fi && fi->phone_sn[0])
			strlcpy(priv->asset_tag, fi->phone_sn,
				sizeof(priv->asset_tag));
	}

	return 0;
}

static int qcom_sysinfo_get_str(struct udevice *dev, int id,
				size_t size, char *val)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);
	const struct qcom_factory_info *fi = qcom_get_factory_info();
	const char *str = NULL;

	switch (id) {
	case SYSID_SM_SYSTEM_VERSION:
		str = priv->soc_ver;
		break;
	case SYSID_SM_SYSTEM_SERIAL:
		str = priv->serial[0] ? priv->serial :
		      ((fi && fi->board_sn[0]) ? fi->board_sn : priv->board_serial);
		break;
	case SYSID_SM_BASEBOARD_SERIAL:
	case SYSID_SM_ENCLOSURE_SERIAL:
		if (fi && fi->board_sn[0])
			str = fi->board_sn;
		else
			str = priv->board_serial[0] ? priv->board_serial : priv->serial;
		break;
	case SYSID_SM_BASEBOARD_ASSET_TAG:
	case SYSID_SM_ENCLOSURE_ASSET_TAG:
		str = (fi && fi->phone_sn[0]) ? fi->phone_sn : priv->asset_tag;
		break;
	case SYSID_SM_SYSTEM_SKU:
		str = priv->sku;
		break;
	case SYSID_SM_SYSTEM_FAMILY:
		str = "Qualcomm Snapdragon";
		break;
	case SYSID_SM_BASEBOARD_VERSION:
		str = priv->board_ver;
		break;
	default:
		return -ENOSYS;
	}

	if (!str || !*str)
		return -ENOSYS;

	strlcpy(val, str, size);
	return 0;
}

static int qcom_sysinfo_get_data(struct udevice *dev, int id,
				 void **buf, size_t *size)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);

	if (id == SYSID_SM_SYSTEM_UUID && priv->has_uuid) {
		*buf = priv->uuid;
		*size = sizeof(priv->uuid);
		return 0;
	}

	return -ENOSYS;
}

static const struct sysinfo_ops qcom_sysinfo_ops = {
	.detect = qcom_sysinfo_detect,
	.get_str = qcom_sysinfo_get_str,
	.get_data = qcom_sysinfo_get_data,
};

U_BOOT_DRIVER(qcom_sysinfo) = {
	.name = "qcom_sysinfo",
	.id = UCLASS_SYSINFO,
	.ops = &qcom_sysinfo_ops,
	.priv_auto = sizeof(struct qcom_sysinfo_priv),
};
