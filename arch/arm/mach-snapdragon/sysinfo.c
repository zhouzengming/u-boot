// SPDX-License-Identifier: GPL-2.0+
/*
 * Qualcomm SMEM socinfo & DDR-backed UCLASS_SYSINFO driver for SMBIOS population.
 */

#define LOG_CATEGORY UCLASS_SYSINFO

#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/system.h>
#include <asm-generic/unaligned.h>
#include <dm.h>
#include <dm/ofnode.h>
#include <fdt_support.h>
#include <linux/bitops.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/libfdt.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <smbios_def.h>
#include <soc/qcom/smem.h>
#include <soc/qcom/socinfo.h>
#include <sysinfo.h>
#include <u-boot/sha256.h>
#include <vsprintf.h>

#include "qcom-priv.h"

DECLARE_GLOBAL_DATA_PTR;

/* Fixed namespace UUID for deterministic Qualcomm SoC hardware UUIDv5 */
static const u8 qcom_hw_uuid_ns[16] = {
	0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1,
	0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8,
};

struct qcom_sysinfo_priv {
	bool has_uuid;
	u8 uuid[16];
	u64 proc_id;
	u64 mem_size_bytes;
	u16 mem_handles[SYSINFO_MEM_HANDLE_MAX];
	int chassis_type;
	int cpu_family2;
	int cpu_total_cores;
	int cpu_enabled_cores;
	int cpu_max_mhz;
	int cpu_ext_clk_mhz;
	int mem_type;
	int mem_speed_mts;
	int mem_data_width;
	int mem_mfg_id;
	char sys_vendor[64];
	char sys_product[96];
	char serial[16];
	char board_serial[64];
	char asset_tag[64];
	char soc_ver[32];
	char board_ver[32];
	char sku[64];
	char cpu_version[64];
	char mem_vendor[32];
	char mem_part[48];
};

static void qcom_format_feature_code(u32 fc, char *out, size_t sz)
{
	out[0] = '\0';

	if (fc >= SOCINFO_FC_AA && fc <= SOCINFO_FC_AH)
		snprintf(out, sz, "A%c", 'A' + (fc - SOCINFO_FC_AA));
	else if (fc >= SOCINFO_FC_Yn(0) && fc <= SOCINFO_FC_INT_MAX)
		snprintf(out, sz, "Y%X", fc - SOCINFO_FC_Yn(0));
}

static const char *qcom_soc_marketing_name(u32 soc_id)
{
	switch (soc_id) {
	case 475:
		return "SC7280";
	case 497:
		return "QCM6490";
	case 498:
		return "QCS6490";
	case 519:
		return "SM8550";
	case 536:
		return "QCM8550";
	case 600:
	case 601:
	case 603:
		return "QCS8550";
	default:
		return NULL;
	}
}

static const char *qcom_ddr_jedec_vendor(u8 mfg_id, char *buf, size_t sz)
{
	switch (mfg_id) {
	case 0x01:
		return "Samsung";
	case 0x03:
	case 0xff:
		return "Micron";
	case 0x06:
		return "SK Hynix";
	case 0x13:
		return "CXMT";
	case 0x1b:
		return "Nanya";
	case 0xef:
		return "Winbond";
	default:
		if (mfg_id) {
			snprintf(buf, sz, "JEDEC 0x%02x", mfg_id);
			return buf;
		}
		return "On-Board";
	}
}

static int qcom_ddr_jep106_mfg_id(u8 mfg_id)
{
	/*
	 * Convert LPDDR Mode Register 5 (MR5) vendor byte into SMBIOS Type 17
	 * 16-bit JEP-106 Manufacturer ID (LSB = bank count + odd parity,
	 * MSB = JEP-106 ID with odd parity).
	 */
	switch (mfg_id) {
	case 0x01:
		return 0xce80; /* Bank 1, 0xCE: Samsung */
	case 0x03:
	case 0xff:
		return 0x2c80; /* Bank 1, 0x2C: Micron */
	case 0x06:
		return 0xad80; /* Bank 1, 0xAD: SK Hynix */
	case 0x1b:
		return 0x0b83; /* Bank 4, 0x0B: Nanya */
	case 0xef:
		return 0xef82; /* Bank 3, 0xEF: Winbond */
	default:
		return 0;
	}
}

static u64 qcom_detect_cpufreq_hw_max_hz(u32 bi_tcxo_hz)
{
	static const struct {
		const char *compat;
		u32 lut_off;
		u32 row_sz;
	} match[] = {
		{ "qcom,cpufreq-epss", 0x100, 4 },
		{ "qcom,shikra-epss", 0x100, 4 },
		{ "qcom,cpufreq-hw", 0x110, 32 },
	};
	u64 max_hz = 0;
	size_t m;

	if (!bi_tcxo_hz)
		bi_tcxo_hz = 19200000U;

	for (m = 0; m < ARRAY_SIZE(match); m++) {
		ofnode np = ofnode_by_compatible(ofnode_null(), match[m].compat);
		int dom;

		if (!ofnode_valid(np) || !ofnode_is_enabled(np))
			continue;

		for (dom = 0; dom < 4; dom++) {
			fdt_addr_t base;
			fdt_size_t sz = 0;
			u32 prev_freq = 0, i;

			base = ofnode_get_addr_size_index(np, dom, &sz);
			if (base == FDT_ADDR_T_NONE || base >= 0x80000000ULL ||
			    sz < match[m].lut_off + 4)
				break;

			if (!(readl((void *)(uintptr_t)base) & 0x1))
				continue;

			for (i = 0; i < 40; i++) {
				u32 off = match[m].lut_off + i * match[m].row_sz;
				u32 data, src, lval, freq_khz;
				u64 hz;

				if (off + 4 > sz)
					break;
				data = readl((void *)(uintptr_t)(base + off));
				src = (data >> 30) & 0x3;
				lval = data & 0xff;
				if (!src || !lval)
					continue;
				freq_khz = (u32)(((u64)bi_tcxo_hz * lval) / 1000ULL);
				hz = (u64)bi_tcxo_hz * lval;
				if (hz > max_hz)
					max_hz = hz;
				if (i > 0 && freq_khz == prev_freq)
					break;
				prev_freq = freq_khz;
			}
		}
		if (max_hz)
			break;
	}

	return max_hz;
}

static int qcom_parse_dt_chassis_type(void)
{
	const char *ct = ofnode_read_string(ofnode_root(), "chassis-type");

	if (!ct || !*ct)
		return SMBIOS_ENCLOSURE_DESKTOP;
	if (!strcmp(ct, "embedded"))
		return 0x22; /* SMBIOS Embedded PC */
	if (!strcmp(ct, "desktop"))
		return SMBIOS_ENCLOSURE_DESKTOP;
	if (!strcmp(ct, "laptop") || !strcmp(ct, "convertible"))
		return 0x0a; /* Notebook */
	if (!strcmp(ct, "tablet"))
		return 0x1e; /* Tablet */
	if (!strcmp(ct, "handset"))
		return 0x08; /* Portable */
	if (!strcmp(ct, "server"))
		return 0x11; /* Main Server Chassis */
	return SMBIOS_ENCLOSURE_DESKTOP;
}

static void qcom_detect_cpu_topology_and_freq(struct qcom_sysinfo_priv *priv,
					      const struct socinfo *info,
					      size_t item_size)
{
	const void *fdt = gd->fdt_blob;
	int cpus_off, cpu_off, len;
	int total_cores = 0, defective_cores = 0;
	u32 bi_tcxo_hz = 19200000U;
	u64 max_hz = 0;
	bool is_armv9 = false;
	ofnode xo_np;

#ifdef CONFIG_ARM64
	asm volatile("mrs %0, midr_el1" : "=r"(priv->proc_id));
#endif

	xo_np = ofnode_path("/clocks/xo-board");
	if (!ofnode_valid(xo_np))
		xo_np = ofnode_path("/clocks/xo_board");
	if (ofnode_valid(xo_np)) {
		u32 xo_hz = 0;

		if (!ofnode_read_u32(xo_np, "clock-frequency", &xo_hz) &&
		    xo_hz >= 1000000U) {
			bi_tcxo_hz = xo_hz;
			while (bi_tcxo_hz > 25000000U)
				bi_tcxo_hz /= 2U;
			priv->cpu_ext_clk_mhz =
				(int)((bi_tcxo_hz + 500000U) / 1000000U);
		}
	}

	if (fdt && !fdt_check_header(fdt)) {
		cpus_off = fdt_path_offset(fdt, "/cpus");
		if (cpus_off >= 0) {
			fdt_for_each_subnode(cpu_off, fdt, cpus_off) {
				const char *dtype;
				const char *compat;
				const fdt32_t *opp_ph;

				dtype = fdt_getprop(fdt, cpu_off, "device_type", NULL);
				if (!dtype || strcmp(dtype, "cpu"))
					continue;
				total_cores++;

				compat = fdt_getprop(fdt, cpu_off, "compatible", &len);
				if (compat && len > 0) {
					if (strstr(compat, "cortex-x3") ||
					    strstr(compat, "cortex-x4") ||
					    strstr(compat, "cortex-a715") ||
					    strstr(compat, "cortex-a720") ||
					    strstr(compat, "cortex-a510") ||
					    strstr(compat, "armv9"))
						is_armv9 = true;
				}

				opp_ph = fdt_getprop(fdt, cpu_off,
						     "operating-points-v2", &len);
				if (opp_ph && len >= (int)sizeof(fdt32_t)) {
					int tbl_off = fdt_node_offset_by_phandle(
						fdt, fdt32_to_cpu(*opp_ph));
					int opp_off;

					if (tbl_off >= 0) {
						fdt_for_each_subnode(opp_off, fdt, tbl_off) {
							const fdt64_t *hz_p;
							int hlen = 0;

							hz_p = fdt_getprop(fdt, opp_off,
									   "opp-hz", &hlen);
							if (hz_p && hlen >= (int)sizeof(u64)) {
								u64 hz = get_unaligned_be64(hz_p);

								if (hz > max_hz)
									max_hz = hz;
							}
						}
					}
				}
			}
		}
	}

	if (info && item_size >= offsetof(struct socinfo, nmodem_supported)) {
		u32 fmt = le32_to_cpu(info->fmt);

		if (SOCINFO_MAJOR(fmt) == 0 && SOCINFO_MINOR(fmt) >= 14) {
			u32 nclusters = le32_to_cpu(info->num_clusters);
			u32 cl_off = le32_to_cpu(info->ncluster_array_offset);

			if (nclusters > 0 && nclusters <= 8 &&
			    cl_off >= offsetof(struct socinfo, nmodem_supported) &&
			    (size_t)cl_off + (size_t)nclusters * sizeof(u32) <= item_size) {
				u32 c;

				for (c = 0; c < nclusters; c++) {
					u32 mask = get_unaligned_le32(
						(const u8 *)info + cl_off + c * sizeof(u32));

					defective_cores += hweight32(mask);
				}
			}
		}
	}

	if (!max_hz)
		max_hz = qcom_detect_cpufreq_hw_max_hz(bi_tcxo_hz);

	if (total_cores <= 0)
		total_cores = 1;
	priv->cpu_total_cores = total_cores;
	priv->cpu_enabled_cores = max(1, total_cores - defective_cores);
	priv->cpu_family2 = is_armv9 ? 0x0102 : SMBIOS_PROCESSOR_FAMILY_ARMV8;
	if (max_hz >= 1000000ULL)
		priv->cpu_max_mhz = (int)((max_hz + 500000ULL) / 1000000ULL);
}

static u64 qcom_round_jedec_dram_bytes(u64 raw_bytes)
{
	static const u64 jedec_gib[] = { 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64 };
	size_t i;

	if (!raw_bytes)
		return 0;
	for (i = 0; i < ARRAY_SIZE(jedec_gib); i++) {
		u64 target = jedec_gib[i] << 30;

		if (raw_bytes <= target &&
		    target - raw_bytes <= (target / 8 + SZ_256M))
			return target;
	}
	return ALIGN(raw_bytes, (u64)SZ_512M);
}

static void qcom_detect_smbios_memory(struct qcom_sysinfo_priv *priv)
{
	struct qcom_ddr_info ddr;
	char vbuf[32] = { 0 };
	int i;

	if (!qcom_parse_smem_ddr_info(&ddr) && ddr.valid) {
		priv->mem_size_bytes = ddr.total_bytes;
		priv->mem_speed_mts = (int)ddr.speed_mts;
		priv->mem_mfg_id = qcom_ddr_jep106_mfg_id(ddr.manufacturer_id);
		if (ddr.num_channels)
			priv->mem_data_width = (int)ddr.num_channels * 16;
		if (ddr.type_name) {
			if (!strncmp(ddr.type_name, "LPDDR5", 6))
				priv->mem_type = SMBIOS_MD_TYPE_LPDDR5;
			else if (!strncmp(ddr.type_name, "LPDDR4", 6))
				priv->mem_type = SMBIOS_MD_TYPE_LPDDR4;
			else if (!strncmp(ddr.type_name, "LPDDR3", 6))
				priv->mem_type = SMBIOS_MD_TYPE_LPDDR3;
		}
		strlcpy(priv->mem_vendor,
			qcom_ddr_jedec_vendor(ddr.manufacturer_id, vbuf, sizeof(vbuf)),
			sizeof(priv->mem_vendor));
		if (ddr.type_name && ddr.speed_mts)
			snprintf(priv->mem_part, sizeof(priv->mem_part), "%s-%u",
				 ddr.type_name, ddr.speed_mts);
		else if (ddr.type_name)
			strlcpy(priv->mem_part, ddr.type_name, sizeof(priv->mem_part));
	}

	if (!priv->mem_size_bytes) {
		u64 sum = 0;

		for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
			if (!gd->dram[i].size)
				break;
			sum += gd->dram[i].size;
		}
		if (!sum)
			sum = (u64)gd->ram_size;
		priv->mem_size_bytes = qcom_round_jedec_dram_bytes(sum);
	}
	if (!priv->mem_type)
		priv->mem_type = SMBIOS_MD_TYPE_DRAM;
	if (!priv->mem_vendor[0])
		strlcpy(priv->mem_vendor, "On-Board", sizeof(priv->mem_vendor));
}

static void qcom_detect_board_identity(struct qcom_sysinfo_priv *priv,
				       const char *soc_name)
{
	const struct qcom_factory_info *fi = qcom_get_factory_info();
	const char *dt_model = ofnode_read_string(ofnode_root(), "model");
	const char *dt_compat = ofnode_read_string(ofnode_root(), "compatible");

	if (fi && fi->board_model[0])
		strlcpy(priv->sys_product, fi->board_model, sizeof(priv->sys_product));
	else if (fi && fi->board_variant[0] && soc_name)
		snprintf(priv->sys_product, sizeof(priv->sys_product), "%s (%s)",
			 fi->board_variant, soc_name);
	else if (dt_model && *dt_model)
		strlcpy(priv->sys_product, dt_model, sizeof(priv->sys_product));
	else if (soc_name)
		snprintf(priv->sys_product, sizeof(priv->sys_product),
			 "Qualcomm %s Reference Board", soc_name);

	if (fi && fi->board_vendor[0]) {
		strlcpy(priv->sys_vendor, fi->board_vendor, sizeof(priv->sys_vendor));
	} else if (dt_compat && strchr(dt_compat, ',')) {
		const char *comma = strchr(dt_compat, ',');
		size_t vlen = min_t(size_t, (size_t)(comma - dt_compat),
				    sizeof(priv->sys_vendor) - 1);
		size_t k;

		memcpy(priv->sys_vendor, dt_compat, vlen);
		priv->sys_vendor[vlen] = '\0';
		if (!strcasecmp(priv->sys_vendor, "faiot")) {
			strlcpy(priv->sys_vendor, "FAIOT", sizeof(priv->sys_vendor));
		} else if (!strcasecmp(priv->sys_vendor, "aidlux")) {
			strlcpy(priv->sys_vendor, "AidLux", sizeof(priv->sys_vendor));
		} else if (!strcasecmp(priv->sys_vendor, "qcom")) {
			strlcpy(priv->sys_vendor, "Qualcomm", sizeof(priv->sys_vendor));
		} else {
			for (k = 0; k < 1 && priv->sys_vendor[k]; k++)
				priv->sys_vendor[k] = (char)toupper(
					(unsigned char)priv->sys_vendor[k]);
		}
	} else {
		strlcpy(priv->sys_vendor, "Qualcomm", sizeof(priv->sys_vendor));
	}
}

static int qcom_sysinfo_detect(struct udevice *dev)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);
	const struct socinfo *info;
	size_t item_size = 0;
	u32 soc_id = 0, ver, serial_num = 0;
	char chip_id[SMEM_SOCINFO_CHIP_ID_LENGTH + 1] = { 0 };
	char fc_str[8] = { 0 };
	const char *soc_mkt = NULL;
	u32 pcode = SOCINFO_PC_UNKNOWN;

	memset(priv, 0, sizeof(*priv));
	priv->chassis_type = qcom_parse_dt_chassis_type();

	qcom_smem_init();

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_HW_SW_BUILD_ID, &item_size);
	if (!IS_ERR_OR_NULL(info) &&
	    item_size >= offsetof(struct socinfo, build_id)) {
		soc_id = le32_to_cpu(info->id);
		ver = le32_to_cpu(info->ver);
		soc_mkt = qcom_soc_marketing_name(soc_id);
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
	}

	if (soc_mkt && chip_id[0] && strcasecmp(soc_mkt, chip_id))
		snprintf(priv->cpu_version, sizeof(priv->cpu_version),
			 "Qualcomm %s (%s)", soc_mkt, chip_id);
	else if (soc_mkt)
		snprintf(priv->cpu_version, sizeof(priv->cpu_version),
			 "Qualcomm %s", soc_mkt);
	else if (chip_id[0])
		snprintf(priv->cpu_version, sizeof(priv->cpu_version),
			 "Qualcomm %s", chip_id);
	else
		strlcpy(priv->cpu_version, "Qualcomm Snapdragon SoC",
			sizeof(priv->cpu_version));

	qcom_detect_board_identity(priv, soc_mkt ? soc_mkt : chip_id);
	qcom_detect_cpu_topology_and_freq(priv,
					  IS_ERR_OR_NULL(info) ? NULL : info,
					  item_size);
	qcom_detect_smbios_memory(priv);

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

static int qcom_sysinfo_get_int(struct udevice *dev, int id, int *val)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);

	switch (id) {
	case SYSID_SM_SYSTEM_WAKEUP:
		*val = SMBIOS_WAKEUP_TYPE_POWER_SWITCH;
		return 0;
	case SYSID_SM_BASEBOARD_TYPE:
		*val = SMBIOS_BOARD_TYPE_MOTHERBOARD;
		return 0;
	case SYSID_SM_BASEBOARD_FEATURE:
		*val = SMBIOS_BOARD_FEAT_HOST_BOARD;
		return 0;
	case SYSID_SM_ENCLOSURE_TYPE:
		*val = priv->chassis_type;
		return 0;
	case SYSID_SM_ENCLOSURE_BOOTUP:
	case SYSID_SM_ENCLOSURE_POW:
	case SYSID_SM_ENCLOSURE_THERMAL:
		*val = SMBIOS_STATE_SAFE;
		return 0;
	case SYSID_SM_ENCLOSURE_SECURITY:
		*val = SMBIOS_SECURITY_NONE;
		return 0;
	case SYSID_SM_PROCESSOR_TYPE:
		*val = SMBIOS_PROCESSOR_TYPE_CENTRAL;
		return 0;
	case SYSID_SM_PROCESSOR_FAMILY:
		*val = SMBIOS_PROCESSOR_FAMILY_EXT;
		return 0;
	case SYSID_SM_PROCESSOR_FAMILY2:
		*val = priv->cpu_family2;
		return 0;
	case SYSID_SM_PROCESSOR_STATUS:
		/* Bit 6: CPU Socket Populated (1), Bits 2:0: CPU Enabled (1) */
		*val = 0x40 | SMBIOS_PROCESSOR_STATUS_ENABLED;
		return 0;
	case SYSID_SM_PROCESSOR_UPGRADE:
		*val = SMBIOS_PROCESSOR_UPGRADE_NONE;
		return 0;
	case SYSID_SM_PROCESSOR_EXT_CLOCK:
		if (!priv->cpu_ext_clk_mhz)
			return -ENOSYS;
		*val = priv->cpu_ext_clk_mhz;
		return 0;
	case SYSID_SM_PROCESSOR_MAX_SPEED:
	case SYSID_SM_PROCESSOR_CUR_SPEED:
		if (!priv->cpu_max_mhz)
			return -ENOSYS;
		*val = priv->cpu_max_mhz;
		return 0;
	case SYSID_SM_PROCESSOR_CORE_CNT:
	case SYSID_SM_PROCESSOR_CORE_CNT2:
		*val = priv->cpu_total_cores;
		return 0;
	case SYSID_SM_PROCESSOR_CORE_EN:
	case SYSID_SM_PROCESSOR_CORE_EN2:
	case SYSID_SM_PROCESSOR_THREAD_CNT:
	case SYSID_SM_PROCESSOR_THREAD_CNT2:
	case SYSID_SM_PROCESSOR_THREAD_EN:
		*val = priv->cpu_enabled_cores;
		return 0;
	case SYSID_SM_PROCESSOR_CHARA:
		*val = SMBIOS_PROCESSOR_64BIT |
		       SMBIOS_PROCESSOR_MULTICORE |
		       SMBIOS_PROCESSOR_EXEC_PROT |
		       SMBIOS_PROCESSOR_ENH_VIRT |
		       SMBIOS_PROCESSOR_POW_CON |
		       SMBIOS_PROCESSOR_ARM64_SOCID;
		return 0;
	case SYSID_SM_MEM_TYPE:
		*val = priv->mem_type;
		return 0;
	case SYSID_SM_MEM_TYPE_DETAIL:
		*val = SMBIOS_MD_TD_SYNC | SMBIOS_MD_TD_UNRGSTD;
		return 0;
	case SYSID_SM_MEM_SPEED_MTS:
		if (!priv->mem_speed_mts)
			return -ENOSYS;
		*val = priv->mem_speed_mts;
		return 0;
	case SYSID_SM_MEM_DATA_WIDTH:
		if (!priv->mem_data_width)
			return -ENOSYS;
		*val = priv->mem_data_width;
		return 0;
	case SYSID_SM_MEM_FORM_FACTOR:
		*val = SMBIOS_MD_FF_CHIP;
		return 0;
	case SYSID_SM_MEM_TECH:
		*val = SMBIOS_MD_TECH_DRAM;
		return 0;
	case SYSID_SM_MEM_MANUFACTURER_ID:
		if (!priv->mem_mfg_id)
			return -ENOSYS;
		*val = priv->mem_mfg_id;
		return 0;
	default:
		return -ENOSYS;
	}
}

static int qcom_sysinfo_get_str(struct udevice *dev, int id,
				size_t size, char *val)
{
	struct qcom_sysinfo_priv *priv = dev_get_priv(dev);
	const struct qcom_factory_info *fi = qcom_get_factory_info();
	const char *str = NULL;

	switch (id) {
	case SYSID_SM_SYSTEM_MANUFACTURER:
	case SYSID_SM_BASEBOARD_MANUFACTURER:
	case SYSID_SM_ENCLOSURE_MANUFACTURER:
		str = priv->sys_vendor;
		break;
	case SYSID_SM_SYSTEM_PRODUCT:
	case SYSID_SM_BASEBOARD_PRODUCT:
		str = priv->sys_product;
		break;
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
	case SYSID_SM_ENCLOSURE_SKU:
	case SYSID_SM_PROCESSOR_PN:
		str = priv->sku;
		break;
	case SYSID_SM_SYSTEM_FAMILY:
		str = "Qualcomm Snapdragon";
		break;
	case SYSID_SM_BASEBOARD_VERSION:
	case SYSID_SM_ENCLOSURE_VERSION:
		str = priv->board_ver;
		break;
	case SYSID_SM_PROCESSOR_SOCKET:
		str = "SoC";
		break;
	case SYSID_SM_PROCESSOR_MANUFACT:
		str = "Qualcomm Technologies, Inc.";
		break;
	case SYSID_SM_PROCESSOR_VERSION:
		str = priv->cpu_version;
		break;
	case SYSID_SM_PROCESSOR_SN:
		str = priv->serial;
		break;
	case SYSID_SM_MEM_LOCATOR:
		str = "On-Board DRAM";
		break;
	case SYSID_SM_MEM_BANK_LOCATOR:
		str = "SoC Package";
		break;
	case SYSID_SM_MEM_MANUFACTURER:
		str = priv->mem_vendor;
		break;
	case SYSID_SM_MEM_PART_NUMBER:
		str = priv->mem_part;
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

	switch (id) {
	case SYSID_SM_SYSTEM_UUID:
		if (!priv->has_uuid)
			return -ENOSYS;
		*buf = priv->uuid;
		*size = sizeof(priv->uuid);
		return 0;
	case SYSID_SM_PROCESSOR_ID:
		if (!priv->proc_id)
			return -ENOSYS;
		*buf = &priv->proc_id;
		*size = sizeof(priv->proc_id);
		return 0;
	case SYSID_SM_MEMARRAY_HANDLE:
		*buf = priv->mem_handles;
		*size = sizeof(priv->mem_handles);
		return 0;
	case SYSID_SM_MEM_SIZE_BYTES:
		if (!priv->mem_size_bytes)
			return -ENOSYS;
		*buf = &priv->mem_size_bytes;
		*size = sizeof(priv->mem_size_bytes);
		return 0;
	default:
		return -ENOSYS;
	}
}

static const struct sysinfo_ops qcom_sysinfo_ops = {
	.detect = qcom_sysinfo_detect,
	.get_int = qcom_sysinfo_get_int,
	.get_str = qcom_sysinfo_get_str,
	.get_data = qcom_sysinfo_get_data,
};

U_BOOT_DRIVER(qcom_sysinfo) = {
	.name = "qcom_sysinfo",
	.id = UCLASS_SYSINFO,
	.ops = &qcom_sysinfo_ops,
	.priv_auto = sizeof(struct qcom_sysinfo_priv),
};
