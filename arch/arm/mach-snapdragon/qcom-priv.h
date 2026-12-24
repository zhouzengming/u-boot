// SPDX-License-Identifier: GPL-2.0

#ifndef __QCOM_PRIV_H__
#define __QCOM_PRIV_H__

#include <linux/types.h>
#include <stdbool.h>

struct mm_region;

struct qcom_factory_info {
	bool initialized;
	bool has_factory_part;
	u32 soc_id;
	u32 soc_ver;
	u32 hw_plat;
	u32 plat_ver;
	u32 board_id;
	u32 board_subtype;
	char board_variant[32];
	char board_model[96];
	char board_vendor[64];
	char applied_dtb[96];
	char applied_dtbo[128];
	char board_sn[64];
	char phone_sn[64];
	char slot_suffix[4];
	char root_partlabel[36];
	char root_partuuid[40];
	u8 lan_mac[6];
	u8 lan1_mac[6];
	u8 wifi_mac[6];
	u8 bt_mac[6];
	bool lan_from_factory;
	bool wifi_from_factory;
	bool bt_from_factory;
};

struct qcom_ddr_info {
	bool valid;
	u8 manufacturer_id;
	u8 device_type;
	u8 num_channels;
	u8 hbb;
	u32 max_freq_khz;
	u32 speed_mts;
	u64 total_bytes;
	const char *type_name;
};

const struct qcom_factory_info *qcom_get_factory_info(void);
int qcom_parse_smem_ddr_info(struct qcom_ddr_info *out);
int qcom_apply_board_overlays(void *blob);

/**
 * enum qcom_boot_source - Track where we got loaded from.
 * Used for capsule update logic.
 *
 * @QCOM_BOOT_SOURCE_ANDROID: chainloaded (typically from ABL)
 * @QCOM_BOOT_SOURCE_XBL: flashed to the XBL or UEFI partition
 */
enum qcom_boot_source {
	QCOM_BOOT_SOURCE_ANDROID = 1,
	QCOM_BOOT_SOURCE_XBL,
};

extern enum qcom_boot_source qcom_boot_source;

/*
 * enum qcom_memmap_source - Track where we got the memory map from.
 * used for debugging and validation.
 */
enum qcom_memmap_source {
	QCOM_MEMMAP_SOURCE_INTERNAL_FDT = 1,
	QCOM_MEMMAP_SOURCE_EXTERNAL_FDT,
	QCOM_MEMMAP_SOURCE_SMEM,
};

/* Set by qcom_parse_memory() */
extern enum qcom_memmap_source qcom_memmap_source;

#if IS_ENABLED(CONFIG_EFI_HAVE_CAPSULE_SUPPORT)
void qcom_configure_capsule_updates(void);
#else
static inline void qcom_configure_capsule_updates(void) {}
#endif /* EFI_HAVE_CAPSULE_SUPPORT */

int qcom_parse_memory(const void *fdt, bool fdt_is_internal);

struct mm_region *qcom_spl_mem_map(void);

#endif /* __QCOM_PRIV_H__ */
