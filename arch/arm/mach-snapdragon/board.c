// SPDX-License-Identifier: GPL-2.0+
/*
 * Common initialisation for Qualcomm Snapdragon boards.
 * U-Boot proper only, see mem_map.c and dram.c for parts shared with SPL
 *
 * Copyright (c) 2024 Linaro Ltd.
 * Author: Casey Connolly <casey.connolly@linaro.org>
 */

#define LOG_CATEGORY LOGC_BOARD
#define pr_fmt(fmt) "QCOM: " fmt

#include <asm-generic/unaligned.h>
#include <asm/io.h>
#include <asm/psci.h>
#include <blk.h>
#include <command.h>
#include <dm.h>
#include <dm/lists.h>
#include <dm/uclass-internal.h>
#include <fb_block.h>
#include <fastboot.h>
#include <generic-phy.h>
#include <reboot-mode/reboot-mode.h>
#include <dm/ofnode.h>
#include <env.h>
#include <fdtdec.h>
#include <fdt_support.h>
#include <fs.h>
#include <init.h>
#include <linux/arm-smccc.h>
#include <linux/bitops.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/psci.h>
#include <linux/sizes.h>
#include <lmb.h>
#include <malloc.h>
#include <mapmem.h>
#include <memalign.h>
#include <net-common.h>
#include <part.h>
#include <scsi.h>
#include <soc/qcom/smem.h>
#include <soc/qcom/socinfo.h>
#include <sort.h>
#include <time.h>
#include <u-boot/sha256.h>

#include "qcom-priv.h"
#include "qcom_fit_multidtb.h"


enum qcom_boot_source qcom_boot_source __section(".data") = 0;
enum qcom_memmap_source qcom_memmap_source __section(".data") = 0;
static struct qcom_factory_info g_factory_info __section(".data");

const struct qcom_factory_info *qcom_get_factory_info(void)
{
	return &g_factory_info;
}

/* Number of 512-byte blocks needed to hold the full GPT entry array (entries * entry size) */
#define GPT_PTE_SECTOR_SIZE	512
#define GPT_PTE_BLOCKS \
	DIV_ROUND_UP(CONFIG_EFI_PARTITION_ENTRIES_NUMBERS * GPT_ENTRY_SIZE, \
		     GPT_PTE_SECTOR_SIZE)

#if CONFIG_IS_ENABLED(SYSRESET_PSCI)
static void show_psci_version(void)
{
	struct arm_smccc_res res;

	if (!IS_ENABLED(CONFIG_ARM_SMCCC))
		return;

	arm_smccc_smc(ARM_PSCI_0_2_FN_PSCI_VERSION, 0, 0, 0, 0, 0, 0, 0, &res);

	/* Some older SoCs like MSM8916 don't always support PSCI */
	if ((int)res.a0 == PSCI_RET_NOT_SUPPORTED)
		return;

	debug("PSCI:  v%ld.%ld\n",
	      PSCI_VERSION_MAJOR(res.a0),
	      PSCI_VERSION_MINOR(res.a0));
}

/**
 * Most MSM8916 devices in the wild shipped without PSCI support, but the
 * upstream DTs pretend that PSCI exists. If that situation is detected here,
 * the /psci node is deleted. This is done very early to ensure the PSCI
 * firmware driver doesn't bind (which then binds a sysreset driver that won't
 * work).
 */
static void qcom_psci_fixup(void *fdt)
{
	int offset, ret;
	struct arm_smccc_res res;

	if (!IS_ENABLED(CONFIG_ARM_SMCCC))
		return;

	arm_smccc_smc(ARM_PSCI_0_2_FN_PSCI_VERSION, 0, 0, 0, 0, 0, 0, 0, &res);

	if ((int)res.a0 != PSCI_RET_NOT_SUPPORTED)
		return;

	offset = fdt_path_offset(fdt, "/psci");
	if (offset < 0)
		return;

	debug("Found /psci DT node on device with no PSCI. Deleting.\n");
	ret = fdt_del_node(fdt, offset);
	if (ret)
		log_err("Failed to delete /psci node: %d\n", ret);
}
#endif

/* We support booting U-Boot with an internal DT when running as a first-stage bootloader
 * or for supporting quirky devices where it's easier to leave the downstream DT in place
 * to improve ABL compatibility. Otherwise, we use the DT provided by ABL.
 */
int board_fdt_blob_setup(void **fdtp)
{
	struct fdt_header *external_fdt, *internal_fdt;
	bool internal_valid, external_valid;
	int ret = -ENODATA;

	internal_fdt = (struct fdt_header *)*fdtp;
	if (IS_ENABLED(CONFIG_QCOM_GENERATE_MBN)) {
		external_fdt = NULL;
		external_valid = false;
	} else {
		external_fdt = (struct fdt_header *)get_prev_bl_fdt_addr();
		external_valid = external_fdt && !fdt_check_header(external_fdt);
	}
	internal_valid = !fdt_check_header(internal_fdt);

	/*
	 * There is no point returning an error here, U-Boot can't do anything useful in this situation.
	 * Bail out while we can still print a useful error message.
	 */
	if (!internal_valid && !external_valid)
		panic("Internal FDT is invalid and no external FDT was provided! (fdt=%#llx)\n",
		      (phys_addr_t)external_fdt);

	/* Prefer internal DT / SMEM RAM partition table (dynamically updated
	 * per-board by XBL and Gunyah/TZ); fall back to previous-stage external
	 * FDT only if neither internal DT nor SMEM provides memory banks.
	 */
	if (internal_valid)
		ret = qcom_parse_memory(internal_fdt, true);

	if (ret < 0 && external_valid)
		ret = qcom_parse_memory(external_fdt, false);

	if (ret < 0)
		panic("No valid memory ranges found!\n");

	/* If we have an external FDT, it can only have come from the Android bootloader. */
	if (external_valid)
		qcom_boot_source = QCOM_BOOT_SOURCE_ANDROID;
	else
		qcom_boot_source = QCOM_BOOT_SOURCE_XBL;

	debug("ram_base = %#011lx, ram_size = %#011llx\n",
	      gd->ram_base, gd->ram_size);

	if (internal_valid) {
		debug("Using built in FDT\n");
		ret = -EEXIST;
	} else {
		debug("Using external FDT\n");
		*fdtp = external_fdt;
		ret = 0;
	}

#if CONFIG_IS_ENABLED(SYSRESET_PSCI)
	qcom_psci_fixup(*fdtp);
#endif

	return ret;
}

/*
 * Some boards still need board specific init code, they can implement that by
 * overriding this function.
 *
 * FIXME: get rid of board specific init code
 */
void __weak qcom_board_init(void)
{
}

int board_init(void)
{
#if CONFIG_IS_ENABLED(SYSRESET_PSCI)
	show_psci_version();
#endif
	/*
	 * Default cache only covers 8 blocks, too small for the GPT
	 * partition-entry array, so it's never cached and gets re-read
	 * and CRC-checked on every part_get_info() call. Raise the limit
	 * to cache it after the first read.
	 */
#if CONFIG_IS_ENABLED(BLOCK_CACHE)
	blkcache_configure(GPT_PTE_BLOCKS, 32);
#endif
#if CONFIG_IS_ENABLED(SYSINFO)
	{
		struct udevice *sdev = NULL;

		uclass_find_first_device(UCLASS_SYSINFO, &sdev);
		if (!sdev)
			device_bind_driver(gd->dm_root, "qcom_sysinfo",
					   "qcom_sysinfo", &sdev);
	}
#endif
	qcom_board_init();
	return 0;
}

/**
 * out_len includes the trailing null space
 */
static int get_cmdline_option(const char *cmdline, const char *key, char *out, int out_len)
{
	const char *p, *p_end;
	int len;

	if (out_len <= 0)
		return -EINVAL;

	out[0] = '\0';
	p = strstr(cmdline, key);
	if (!p)
		return -ENOENT;

	p += strlen(key);
	p_end = strchr(p, ' ');
	len = p_end ? (p_end - p) : strlen(p);
	if (len >= out_len)
		len = out_len - 1;

	memcpy(out, p, len);
	out[len] = '\0';

	return 0;
}

/* The bootargs are populated by the previous stage bootloader */
static const char *get_cmdline(void)
{
	ofnode node;
	static const char *cmdline = NULL;

	if (cmdline)
		return cmdline;

	node = ofnode_path("/chosen");
	if (!ofnode_valid(node))
		return NULL;

	cmdline = ofnode_read_string(node, "bootargs");

	return cmdline;
}

void qcom_set_serialno(void)
{
	const char *cmdline;
	char serial[32];

	if (env_get("serial#"))
		return;

	if (!qcom_socinfo_init())
		return;

	cmdline = get_cmdline();

	if (!cmdline) {
		log_debug("Failed to get bootargs\n");
		return;
	}

	get_cmdline_option(cmdline, "androidboot.serialno=", serial, sizeof(serial));
	if (serial[0] != '\0')
		env_set("serial#", serial);
}

/* Sets up the "board", and "soc" environment variables as well as constructing the devicetree
 * path, with a few quirks to handle non-standard dtb filenames. This is not meant to be a
 * comprehensive solution to automatically picking the DTB, but aims to be correct for the
 * majority case. For most devices it should be possible to make this algorithm work by
 * adjusting the root compatible property in the U-Boot DTS. Handling devices with multiple
 * variants that are all supported by a single U-Boot image will require implementing device-
 * specific detection.
 */
static void configure_env(void)
{
	const char *first_compat, *last_compat;
	char *tmp;
	char buf[32] = { 0 };
	/*
	 * Most DTB filenames follow the scheme: qcom/<soc>-[vendor]-<board>.dtb
	 * The vendor is skipped when it's a Qualcomm reference board, or the
	 * db845c.
	 */
	char dt_path[64] = { 0 };
	int compat_count, ret;
	ofnode root;

	root = ofnode_root();
	/* This is almost always 2, but be explicit that we want the first and last compatibles
	 * not the first and second.
	 */
	compat_count = ofnode_read_string_count(root, "compatible");
	if (compat_count < 2) {
		log_warning("%s: only one root compatible bailing!\n", __func__);
		return;
	}

	/* The most specific device compatible (e.g. "thundercomm,db845c") */
	ret = ofnode_read_string_index(root, "compatible", 0, &first_compat);
	if (ret < 0) {
		log_warning("Can't read first compatible\n");
		return;
	}

	strlcpy(buf, first_compat, sizeof(buf) - 1);
	tmp = buf;

	/* The Qualcomm reference boards (RBx, HDK, etc)  */
	if (!strncmp("qcom", buf, strlen("qcom"))) {
		char *soc;

		/*
		 * They all have the first compatible as "qcom,<soc>-<board>"
		 * (e.g. "qcom,qrb5165-rb5"). We extract just the part after
		 * the dash.
		 */
		if (!strsep(&tmp, ",")) {
			log_warning("compatible '%s' has no ','\n", buf);
			return;
		}
		soc = strsep(&tmp, "-");
		if (!soc) {
			log_warning("compatible '%s' has no '-'\n", buf);
			return;
		}

		env_set("soc", soc);
		env_set("board", tmp);
	} else {
		if (!strsep(&tmp, ",")) {
			log_warning("compatible '%s' has no ','\n", buf);
			return;
		}
		/*
		 * For thundercomm we just want the bit after the comma
		 * (e.g. "db845c"), for all other boards we replace the comma
		 * with a '-' and take both (e.g. "oneplus-enchilada")
		 */
		if (!strncmp("thundercomm", buf, strlen("thundercomm"))) {
			env_set("board", tmp);
		} else {
			*(tmp - 1) = '-';
			env_set("board", buf);
		}

		/* The last compatible is always the SoC compatible */
		ret = ofnode_read_string_index(root, "compatible",
					       compat_count - 1, &last_compat);
		if (ret < 0) {
			log_warning("Can't read second compatible\n");
			return;
		}

		/* Copy the last compat (e.g. "qcom,sdm845") into buf */
		memset(buf, 0, sizeof(buf));
		strlcpy(buf, last_compat, sizeof(buf) - 1);
		tmp = buf;

		/* strsep() is destructive, it replaces the comma with a \0 */
		if (!strsep(&tmp, ",")) {
			log_warning("second compatible '%s' has no ','\n", buf);
			return;
		}

		/* tmp now points to just the "sdm845" part of the string */
		env_set("soc", tmp);
	}

	/* Now build the full path name */
	snprintf(dt_path, sizeof(dt_path), "qcom/%s-%s.dtb",
		 env_get("soc"), env_get("board"));
	env_set("fdtfile", dt_path);

	qcom_set_serialno();
}

static void qcom_show_boot_context(void)
{
	const char *boot_source = "UNKNOWN";
	const char *memmap_source = "UNKNOWN";

	switch (qcom_boot_source) {
	case QCOM_BOOT_SOURCE_ANDROID:
		boot_source = "ABL";
		break;
	case QCOM_BOOT_SOURCE_XBL:
		boot_source = "XBL";
		break;
	}

	log_info("U-Boot loaded from %s\n", boot_source);
	env_set("boot_source", boot_source);

	switch (qcom_memmap_source) {
	case QCOM_MEMMAP_SOURCE_INTERNAL_FDT:
		memmap_source = "INTERNAL_FDT";
		break;
	case QCOM_MEMMAP_SOURCE_EXTERNAL_FDT:
		memmap_source = "EXTERNAL_FDT";
		break;
	case QCOM_MEMMAP_SOURCE_SMEM:
		memmap_source = "SMEM";
		break;
	}

	log_info("Memory map loaded from %s\n", memmap_source);
	env_set("memmap_source", memmap_source);
	env_set("fastboot.memmap-source", memmap_source);
}

#define QCOM_INACTIVE_SLOT_GUID	"77036cd4-03d5-42bb-8ed1-37e5a88baa34"
#define QCOM_PART_SLOT_ACTIVE	BIT(2)

static const char *qcom_blk_ifname(enum uclass_id uclass_id)
{
	switch (uclass_id) {
	case UCLASS_SCSI:
		return "scsi";
	case UCLASS_MMC:
		return "mmc";
	case UCLASS_NVME:
		return "nvme";
	default:
		return NULL;
	}
}

static int qcom_find_internal_part(const char *part_name,
				   struct disk_partition *out_info)
{
	struct udevice *dev;
	bool have_ufs = false;

	uclass_foreach_dev_probe(UCLASS_UFS, dev) {
		have_ufs = true;
		break;
	}

	uclass_foreach_dev_probe(UCLASS_BLK, dev) {
		struct blk_desc *desc;

		if (device_get_uclass_id(dev) != UCLASS_BLK)
			continue;

		desc = dev_get_uclass_plat(dev);
		if (!desc || desc->part_type == PART_TYPE_UNKNOWN)
			continue;

		if (have_ufs) {
			if (desc->uclass_id != UCLASS_SCSI)
				continue;
		} else if (desc->uclass_id != UCLASS_SCSI &&
			   desc->uclass_id != UCLASS_MMC) {
			continue;
		}

		if (part_get_info_by_name(desc, part_name, out_info) >= 0)
			return 0;
	}

	return -ENOENT;
}

static char qcom_detect_active_slot(void)
{
	static const char *const slot_bases[] = { "uefi", "xbl", "tz", "boot" };
	struct disk_partition info_a, info_b;
	char name_a[32], name_b[32];
	int i;

	if (qcom_boot_source == QCOM_BOOT_SOURCE_ANDROID) {
		const char *cmdline = get_cmdline();
		char slot_opt[16];

		if (cmdline &&
		    !get_cmdline_option(cmdline, "androidboot.slot_suffix=",
					slot_opt, sizeof(slot_opt))) {
			if (!strcmp(slot_opt, "_b") || !strcmp(slot_opt, "b"))
				return 'b';
			if (!strcmp(slot_opt, "_a") || !strcmp(slot_opt, "a"))
				return 'a';
		}
	}

	/* Pass 1: Check Qualcomm GPT slot_status active attribute bit (BIT(2)) */
	for (i = 0; i < ARRAY_SIZE(slot_bases); i++) {
		bool found_a, found_b, act_a, act_b;

		snprintf(name_a, sizeof(name_a), "%s_a", slot_bases[i]);
		snprintf(name_b, sizeof(name_b), "%s_b", slot_bases[i]);
		found_a = !qcom_find_internal_part(name_a, &info_a);
		found_b = !qcom_find_internal_part(name_b, &info_b);

		act_a = found_a && (info_a.type_flags & QCOM_PART_SLOT_ACTIVE);
		act_b = found_b && (info_b.type_flags & QCOM_PART_SLOT_ACTIVE);
		if (act_b && !act_a)
			return 'b';
		if (act_a && !act_b)
			return 'a';
	}

	/*
	 * Pass 2: Check Qualcomm XBL/ABL inactive-slot partition Type GUID
	 * swap (inactive slot carries 77036CD4-03D5-42BB-8ED1-37E5A88BAA34).
	 */
	if (IS_ENABLED(CONFIG_PARTITION_TYPE_GUID)) {
		for (i = 0; i < ARRAY_SIZE(slot_bases); i++) {
			bool inact_a, inact_b;

			snprintf(name_a, sizeof(name_a), "%s_a", slot_bases[i]);
			snprintf(name_b, sizeof(name_b), "%s_b", slot_bases[i]);
			if (qcom_find_internal_part(name_a, &info_a) ||
			    qcom_find_internal_part(name_b, &info_b))
				continue;

			inact_a = !strcasecmp(disk_partition_type_guid(&info_a),
					      QCOM_INACTIVE_SLOT_GUID);
			inact_b = !strcasecmp(disk_partition_type_guid(&info_b),
					      QCOM_INACTIVE_SLOT_GUID);
			if (inact_a && !inact_b)
				return 'b';
			if (inact_b && !inact_a)
				return 'a';
		}
	}

	return 'a';
}

static void qcom_detect_slot_and_root(void)
{
	static const enum uclass_id storage_order[] = {
		UCLASS_SCSI, UCLASS_MMC, UCLASS_NVME,
	};
	char slot = qcom_detect_active_slot();
	char slot_suffix[4] = { '_', slot, '\0', '\0' };
	char slot_str[2] = { slot, '\0' };
	char sys_slotted[16], root_slotted[16];
	const char *cands[4];
	int c, u;

	strlcpy(g_factory_info.slot_suffix, slot_suffix,
		sizeof(g_factory_info.slot_suffix));
	env_set("slot_suffix", slot_suffix);
	env_set("fastboot.current-slot", slot_str);
	log_info("Active boot slot: %s\n", slot_suffix);

	if (env_get("root_part"))
		return;

	snprintf(sys_slotted, sizeof(sys_slotted), "system_%c", slot);
	snprintf(root_slotted, sizeof(root_slotted), "rootfs_%c", slot);
	cands[0] = sys_slotted;
	cands[1] = "system";
	cands[2] = root_slotted;
	cands[3] = "rootfs";

	for (u = 0; u < ARRAY_SIZE(storage_order); u++) {
		const char *ifname = qcom_blk_ifname(storage_order[u]);
		struct udevice *dev;

		if (!ifname)
			continue;

		for (c = 0; c < ARRAY_SIZE(cands); c++) {
			uclass_foreach_dev_probe(UCLASS_BLK, dev) {
				struct blk_desc *desc;
				struct disk_partition info;
				char buf[16];
				int partnum;

				if (device_get_uclass_id(dev) != UCLASS_BLK)
					continue;
				desc = dev_get_uclass_plat(dev);
				if (!desc || desc->uclass_id != storage_order[u] ||
				    desc->part_type == PART_TYPE_UNKNOWN)
					continue;

				partnum = part_get_info_by_name(desc, cands[c], &info);
				if (partnum <= 0)
					continue;

				env_set("root_devtype", ifname);
				snprintf(buf, sizeof(buf), "%d", desc->devnum);
				env_set("root_devnum", buf);
				snprintf(buf, sizeof(buf), "%x", partnum);
				env_set("root_part", buf);
				strlcpy(g_factory_info.root_partlabel, cands[c],
					sizeof(g_factory_info.root_partlabel));
				env_set("root_partlabel", cands[c]);
				if (IS_ENABLED(CONFIG_PARTITION_UUIDS) &&
				    disk_partition_uuid(&info)[0]) {
					strlcpy(g_factory_info.root_partuuid,
						disk_partition_uuid(&info),
						sizeof(g_factory_info.root_partuuid));
					env_set("root_partuuid",
						g_factory_info.root_partuuid);
				}
				log_info("Root partition '%s' detected at %s %d:%x (PARTUUID=%s)\n",
					 cands[c], ifname, desc->devnum, partnum,
					 g_factory_info.root_partuuid[0] ?
					 g_factory_info.root_partuuid : "n/a");
				return;
			}
		}
	}
}

static bool qcom_parse_mac_text(const char *s, u8 out[6])
{
	u8 tmp[6];
	int nibbles = 0, hi = -1;

	if (!s)
		return false;

	for (; *s && nibbles < 12; s++) {
		int v;

		if (*s == ':' || *s == '-' || isspace((unsigned char)*s))
			continue;
		if (*s >= '0' && *s <= '9')
			v = *s - '0';
		else if (*s >= 'a' && *s <= 'f')
			v = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'F')
			v = *s - 'A' + 10;
		else
			break;

		if (hi < 0) {
			hi = v;
		} else {
			tmp[nibbles / 2] = (u8)((hi << 4) | v);
			hi = -1;
		}
		nibbles++;
	}

	if (nibbles != 12 || !is_valid_ethaddr(tmp))
		return false;

	memcpy(out, tmp, 6);
	return true;
}

static void qcom_sanitize_ascii_token_min(const char *src, loff_t len,
					  char *dst, size_t dst_sz,
					  size_t min_len)
{
	size_t w = 0;
	loff_t i;
	bool non_zero = false;

	dst[0] = '\0';
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];

		if (c == '\0' || c == '\r' || c == '\n') {
			if (w > 0)
				break;
			continue;
		}
		if (isspace(c)) {
			if (w > 0)
				break;
			continue;
		}
		if (c < 0x21 || c > 0x7e)
			return;
		if (c != '0')
			non_zero = true;
		if (w + 1 < dst_sz)
			dst[w++] = (char)c;
	}

	if (!non_zero || w < min_len) {
		dst[0] = '\0';
		return;
	}
	dst[w] = '\0';
}

static void qcom_sanitize_ascii_token(const char *src, loff_t len,
				      char *dst, size_t dst_sz)
{
	qcom_sanitize_ascii_token_min(src, len, dst, dst_sz, 4);
}

static void qcom_sanitize_ascii_line(const char *src, loff_t len,
				     char *dst, size_t dst_sz)
{
	size_t w = 0;
	loff_t i;
	bool non_zero = false;

	dst[0] = '\0';
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];

		if (c == '\0' || c == '\r' || c == '\n') {
			if (w > 0)
				break;
			continue;
		}
		if (isspace(c)) {
			if (!w)
				continue;
			c = ' ';
		} else if (c < 0x20 || c > 0x7e) {
			return;
		}
		if (c != '0' && c != ' ')
			non_zero = true;
		if (w + 1 < dst_sz)
			dst[w++] = (char)c;
	}
	while (w > 0 && dst[w - 1] == ' ')
		w--;
	if (!non_zero || w < 2) {
		dst[0] = '\0';
		return;
	}
	dst[w] = '\0';
}

static void qcom_derive_chip_mac(const char *role, u8 out[6])
{
	static const u8 ns[16] = {
		0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1,
		0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8,
	};
	const struct socinfo *info;
	size_t item_size = 0;
	struct {
		u8 ns[16];
		__le32 soc_id;
		__le32 serial_num;
		char role[8];
	} __packed seed;
	u8 digest[SHA256_SUM_LEN];

	memset(&seed, 0, sizeof(seed));
	memcpy(seed.ns, ns, sizeof(seed.ns));
	strlcpy(seed.role, role, sizeof(seed.role));

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_HW_SW_BUILD_ID, &item_size);
	if (!IS_ERR_OR_NULL(info) &&
	    offsetof(struct socinfo, serial_num) + sizeof(info->serial_num) <= item_size) {
		seed.soc_id = info->id;
		seed.serial_num = info->serial_num;
	}

	sha256_csum_wd((const unsigned char *)&seed, sizeof(seed),
		       digest, CHUNKSZ_SHA256);
	memcpy(out, digest, 6);
	/* IEEE 802 locally-administered unicast address */
	out[0] = (out[0] & 0xfe) | 0x02;
}

static int qcom_factory_read_text(struct blk_desc *desc, int partnum,
				  const char *path, char *buf, size_t buf_sz,
				  loff_t *actread)
{
	int ret;

	if (!buf || buf_sz < 2)
		return -EINVAL;
	buf[0] = '\0';
	*actread = 0;

	/* Note: fs_read() implicitly calls fs_close(), so re-bind per read */
	ret = fs_set_blk_dev_with_part(desc, partnum);
	if (ret)
		return ret;

	ret = fs_read(path, map_to_sysmem(buf), 0, buf_sz - 1, actread);
	if (ret < 0 || *actread <= 0)
		return -ENOENT;

	buf[*actread] = '\0';
	return 0;
}

static void qcom_load_factory_calibration(void)
{
	struct udevice *dev;
	struct blk_desc *fdesc = NULL;
	int fpart = -1;
	bool have_ufs = false;
	struct qcom_ddr_info ddr;
	char mac_str[20];

	uclass_foreach_dev_probe(UCLASS_UFS, dev) {
		have_ufs = true;
		break;
	}

	uclass_foreach_dev_probe(UCLASS_BLK, dev) {
		struct blk_desc *desc;
		struct disk_partition info;
		int p;

		if (device_get_uclass_id(dev) != UCLASS_BLK)
			continue;
		desc = dev_get_uclass_plat(dev);
		if (!desc || desc->part_type == PART_TYPE_UNKNOWN)
			continue;
		if (have_ufs) {
			if (desc->uclass_id != UCLASS_SCSI)
				continue;
		} else if (desc->uclass_id != UCLASS_SCSI &&
			   desc->uclass_id != UCLASS_MMC) {
			continue;
		}

		p = part_get_info_by_name(desc, "factory", &info);
		if (p > 0) {
			fdesc = desc;
			fpart = p;
			break;
		}
	}

	if (fdesc && fpart > 0 && !fs_set_blk_dev_with_part(fdesc, fpart)) {
		const size_t raw_sz = 128;
		ALLOC_CACHE_ALIGN_BUFFER(char, raw, 128);
		loff_t nread = 0;

		fs_close();
		g_factory_info.has_factory_part = true;

		if (!qcom_factory_read_text(fdesc, fpart, "/sn.txt",
					    raw, raw_sz, &nread))
			qcom_sanitize_ascii_token(raw, nread,
						  g_factory_info.board_sn,
						  sizeof(g_factory_info.board_sn));

		if (!qcom_factory_read_text(fdesc, fpart, "/phoneSN.txt",
					    raw, raw_sz, &nread))
			qcom_sanitize_ascii_token(raw, nread,
						  g_factory_info.phone_sn,
						  sizeof(g_factory_info.phone_sn));

		if (!qcom_factory_read_text(fdesc, fpart, "/lanmac.txt",
					    raw, raw_sz, &nread) &&
		    qcom_parse_mac_text(raw, g_factory_info.lan_mac))
			g_factory_info.lan_from_factory = true;

		if (!qcom_factory_read_text(fdesc, fpart, "/wifimac.txt",
					    raw, raw_sz, &nread) &&
		    qcom_parse_mac_text(raw, g_factory_info.wifi_mac))
			g_factory_info.wifi_from_factory = true;

		if (!qcom_factory_read_text(fdesc, fpart, "/btmac.txt",
					    raw, raw_sz, &nread) &&
		    qcom_parse_mac_text(raw, g_factory_info.bt_mac))
			g_factory_info.bt_from_factory = true;

		if (!qcom_factory_read_text(fdesc, fpart, "/model.txt",
					    raw, raw_sz, &nread))
			qcom_sanitize_ascii_line(raw, nread,
						 g_factory_info.board_model,
						 sizeof(g_factory_info.board_model));

		if (!qcom_factory_read_text(fdesc, fpart, "/vendor.txt",
					    raw, raw_sz, &nread))
			qcom_sanitize_ascii_line(raw, nread,
						 g_factory_info.board_vendor,
						 sizeof(g_factory_info.board_vendor));

		if (!qcom_factory_read_text(fdesc, fpart, "/board.txt",
					    raw, raw_sz, &nread) ||
		    !qcom_factory_read_text(fdesc, fpart, "/model.txt",
					    raw, raw_sz, &nread)) {
			size_t k;

			qcom_sanitize_ascii_token_min(raw, nread,
						      g_factory_info.board_variant,
						      sizeof(g_factory_info.board_variant),
						      2);
			for (k = 0; g_factory_info.board_variant[k]; k++) {
				char ch = g_factory_info.board_variant[k];

				if (ch == '/' || ch == '\\')
					g_factory_info.board_variant[k] = '-';
			}
		}
	}

	if (!g_factory_info.lan_from_factory)
		qcom_derive_chip_mac("lan0", g_factory_info.lan_mac);
	qcom_derive_chip_mac("lan1", g_factory_info.lan1_mac);
	if (!g_factory_info.wifi_from_factory)
		qcom_derive_chip_mac("wifi", g_factory_info.wifi_mac);
	if (!g_factory_info.bt_from_factory)
		qcom_derive_chip_mac("bt", g_factory_info.bt_mac);

	g_factory_info.initialized = true;

	snprintf(mac_str, sizeof(mac_str), "%pM", g_factory_info.lan_mac);
	env_set("ethaddr", mac_str);
	snprintf(mac_str, sizeof(mac_str), "%pM", g_factory_info.lan1_mac);
	env_set("eth1addr", mac_str);
	snprintf(mac_str, sizeof(mac_str), "%pM", g_factory_info.wifi_mac);
	env_set("wifiaddr", mac_str);
	snprintf(mac_str, sizeof(mac_str), "%pM", g_factory_info.bt_mac);
	env_set("btaddr", mac_str);

	if (g_factory_info.board_sn[0])
		env_set("fastboot.board-serial", g_factory_info.board_sn);
	if (g_factory_info.board_variant[0]) {
		env_set("board_variant", g_factory_info.board_variant);
		env_set("fastboot.board-variant", g_factory_info.board_variant);
	}

	log_info("Identity: SN=%s LAN=%pM(%s) WIFI=%pM(%s) BT=%pM(%s)\n",
		 g_factory_info.board_sn[0] ? g_factory_info.board_sn : "soc-default",
		 g_factory_info.lan_mac,
		 g_factory_info.lan_from_factory ? "factory" : "soc-efuse",
		 g_factory_info.wifi_mac,
		 g_factory_info.wifi_from_factory ? "factory" : "soc-efuse",
		 g_factory_info.bt_mac,
		 g_factory_info.bt_from_factory ? "factory" : "soc-efuse");

	if (!qcom_parse_smem_ddr_info(&ddr) && ddr.valid) {
		char num_buf[32];

		if (ddr.type_name)
			env_set("fastboot.ddr-type", ddr.type_name);
		if (ddr.num_channels) {
			snprintf(num_buf, sizeof(num_buf), "%u", ddr.num_channels);
			env_set("fastboot.ddr-channels", num_buf);
		}
		if (ddr.speed_mts) {
			snprintf(num_buf, sizeof(num_buf), "%u", ddr.speed_mts);
			env_set("fastboot.ddr-speed-mts", num_buf);
		}
		if (ddr.total_bytes) {
			snprintf(num_buf, sizeof(num_buf), "%llu",
				 ddr.total_bytes >> 20);
			env_set("fastboot.ddr-size-mb", num_buf);
		}
		log_info("SMEM DDR: %s %uch @ %u MT/s (%llu MiB, mfg=%#x)\n",
			 ddr.type_name ? ddr.type_name : "SDRAM",
			 ddr.num_channels, ddr.speed_mts,
			 ddr.total_bytes >> 20, ddr.manufacturer_id);
	}
}

static void qcom_export_socinfo_vars(void)
{
	const struct socinfo *info;
	size_t item_size = 0;
	u32 fmt, ver;
	char buf[64];
	char chip_id[SMEM_SOCINFO_CHIP_ID_LENGTH + 1] = { 0 };
	char fc_str[8] = { 0 };
	u32 pcode = SOCINFO_PC_UNKNOWN;

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_HW_SW_BUILD_ID, &item_size);
	if (IS_ERR_OR_NULL(info) ||
	    item_size < offsetof(struct socinfo, build_id))
		return;

	fmt = le32_to_cpu(info->fmt);
	ver = le32_to_cpu(info->ver);
	g_factory_info.soc_id = le32_to_cpu(info->id);
	g_factory_info.soc_ver = ver;

	snprintf(buf, sizeof(buf), "%u", g_factory_info.soc_id);
	env_set("soc_id", buf);
	env_set("fastboot.soc-id", buf);
	env_set_hex("soc_rev", ver);

	snprintf(buf, sizeof(buf), "%u.%u", SOCINFO_MAJOR(ver), SOCINFO_MINOR(ver));
	env_set("fastboot.soc-rev", buf);

	if (offsetof(struct socinfo, hw_plat) + sizeof(info->hw_plat) <= item_size)
		g_factory_info.hw_plat = le32_to_cpu(info->hw_plat);
	if (offsetof(struct socinfo, plat_ver) + sizeof(info->plat_ver) <= item_size)
		g_factory_info.plat_ver = le32_to_cpu(info->plat_ver);
	if (offsetof(struct socinfo, hw_plat_subtype) + sizeof(info->hw_plat_subtype) <= item_size)
		g_factory_info.board_subtype = le32_to_cpu(info->hw_plat_subtype);

	g_factory_info.board_id =
		((SOCINFO_MAJOR(g_factory_info.plat_ver) & 0xff) << 16) |
		((SOCINFO_MINOR(g_factory_info.plat_ver) & 0xff) << 8) |
		(g_factory_info.hw_plat & 0xff);

	snprintf(buf, sizeof(buf), "0x%06x", g_factory_info.board_id);
	env_set("board_id", buf);
	env_set("fastboot.board-id", buf);

	snprintf(buf, sizeof(buf), "0x%x", g_factory_info.board_subtype);
	env_set("board_subtype", buf);
	env_set("fastboot.board-subtype", buf);

	snprintf(buf, sizeof(buf), "%u", g_factory_info.hw_plat);
	env_set("fastboot.hw-platform", buf);

	if (offsetof(struct socinfo, chip_id) + sizeof(info->chip_id) <= item_size) {
		memcpy(chip_id, info->chip_id, SMEM_SOCINFO_CHIP_ID_LENGTH);
		chip_id[SMEM_SOCINFO_CHIP_ID_LENGTH] = '\0';
	}
	if (offsetof(struct socinfo, pcode) + sizeof(info->pcode) <= item_size) {
		u32 fc = le32_to_cpu(info->feature_code);

		if (fc >= SOCINFO_FC_AA && fc <= SOCINFO_FC_AH)
			snprintf(fc_str, sizeof(fc_str), "A%c", 'A' + (fc - SOCINFO_FC_AA));
		else if (fc >= SOCINFO_FC_Yn(0) && fc <= SOCINFO_FC_INT_MAX)
			snprintf(fc_str, sizeof(fc_str), "Y%X", fc - SOCINFO_FC_Yn(0));
		pcode = le32_to_cpu(info->pcode);
	}
	if (chip_id[0]) {
		bool valid_pcode = pcode > SOCINFO_PC_UNKNOWN &&
				   pcode < SOCINFO_PC_RESERVE;

		if (fc_str[0] && valid_pcode)
			snprintf(buf, sizeof(buf), "%s-%s-P%u", chip_id, fc_str, pcode);
		else if (fc_str[0])
			snprintf(buf, sizeof(buf), "%s-%s", chip_id, fc_str);
		else if (valid_pcode)
			snprintf(buf, sizeof(buf), "%s-P%u", chip_id, pcode);
		else
			strlcpy(buf, chip_id, sizeof(buf));
		env_set("fastboot.soc-sku", buf);
	}

	if (SOCINFO_MAJOR(fmt) == 0 && SOCINFO_MINOR(fmt) >= 14 &&
	    offsetof(struct socinfo, nmodem_supported) <= item_size) {
		u32 nclusters = le32_to_cpu(info->num_clusters);
		u32 cl_off = le32_to_cpu(info->ncluster_array_offset);
		u32 nparts = le32_to_cpu(info->num_subset_parts);
		u32 pt_off = le32_to_cpu(info->nsubset_parts_array_offset);

		if (nclusters > 0 && nclusters <= 8 &&
		    cl_off >= offsetof(struct socinfo, nmodem_supported) &&
		    (size_t)cl_off + (size_t)nclusters * sizeof(u32) <= item_size) {
			size_t pos = 0;
			u32 c;

			buf[0] = '\0';
			for (c = 0; c < nclusters && pos < sizeof(buf) - 12; c++) {
				u32 mask = get_unaligned_le32((const u8 *)info +
							      cl_off + c * sizeof(u32));

				pos += snprintf(buf + pos, sizeof(buf) - pos,
						"%s0x%x", c ? "," : "", mask);
			}
			env_set("fastboot.cpu-defective-mask", buf);
		}

		if (nparts > 0 && nparts <= 32 &&
		    pt_off >= offsetof(struct socinfo, nmodem_supported) &&
		    (size_t)pt_off + (size_t)nparts * sizeof(u32) <= item_size) {
			u32 part_mask = 0, p;

			for (p = 0; p < nparts; p++) {
				u32 val = get_unaligned_le32((const u8 *)info +
							     pt_off + p * sizeof(u32));

				if (val)
					part_mask |= BIT(p);
			}
			snprintf(buf, sizeof(buf), "0x%x", part_mask);
			env_set("fastboot.subset-parts-mask", buf);
		}
	}
}

static int qcom_rootfs_read_file(const char *path, void *dst, loff_t max_bytes,
				 loff_t *actread)
{
	const char *ifname = env_get("root_devtype");
	const char *devnum = env_get("root_devnum");
	const char *part = env_get("root_part");
	char dev_part[32];
	int ret;

	if (!ifname || !devnum || !part || !path)
		return -ENODEV;

	snprintf(dev_part, sizeof(dev_part), "%s:%s", devnum, part);
	if (fs_set_blk_dev(ifname, dev_part, FS_TYPE_ANY))
		return -ENOENT;
	if (!fs_exists(path))
		return -ENOENT;

	if (fs_set_blk_dev(ifname, dev_part, FS_TYPE_ANY))
		return -ENOENT;
	ret = fs_read(path, map_to_sysmem(dst), 0, max_bytes, actread);
	if (ret < 0 || *actread <= 0)
		return -EIO;

	return 0;
}

static bool qcom_rootfs_file_exists(const char *path)
{
	const char *ifname = env_get("root_devtype");
	const char *devnum = env_get("root_devnum");
	const char *part = env_get("root_part");
	char dev_part[32];

	if (!ifname || !devnum || !part || !path)
		return false;

	snprintf(dev_part, sizeof(dev_part), "%s:%s", devnum, part);
	if (fs_set_blk_dev(ifname, dev_part, FS_TYPE_ANY))
		return false;

	return fs_exists(path) != 0;
}

static void qcom_resolve_board_dtb(void)
{
	char cands[4][96];
	int n = 0, i;
	ulong fdt_addr_r;

	if (!env_get("root_part") || !g_factory_info.soc_id)
		return;

	if (g_factory_info.board_variant[0])
		snprintf(cands[n++], sizeof(cands[0]), "/boot/dtb-%s.dtb",
			 g_factory_info.board_variant);

	snprintf(cands[n++], sizeof(cands[0]),
		 "/boot/dtb-soc%u-board%06x-sub%x.dtb",
		 g_factory_info.soc_id, g_factory_info.board_id,
		 g_factory_info.board_subtype);
	snprintf(cands[n++], sizeof(cands[0]),
		 "/boot/dtb-board%06x-sub%x.dtb",
		 g_factory_info.board_id, g_factory_info.board_subtype);
	snprintf(cands[n++], sizeof(cands[0]),
		 "/boot/dtb-soc%u.dtb", g_factory_info.soc_id);

	fdt_addr_r = env_get_hex("fdt_addr_r", 0);

	for (i = 0; i < n; i++) {
		loff_t nread = 0;
		void *buf;

		if (!qcom_rootfs_file_exists(cands[i]))
			continue;

		strlcpy(g_factory_info.applied_dtb, cands[i],
			sizeof(g_factory_info.applied_dtb));
		env_set("fdt_variant_path", cands[i]);
		if (!strncmp(cands[i], "/boot/", 6))
			env_set("fdtfile", cands[i] + 6);

		if (fdt_addr_r) {
			buf = map_sysmem(fdt_addr_r, SZ_1M);
			if (!qcom_rootfs_read_file(cands[i], buf, SZ_1M, &nread) &&
			    nread > (loff_t)sizeof(struct fdt_header) &&
			    !fdt_check_header(buf)) {
				int mlen = 0, clen = 0;
				const char *mdl = fdt_getprop(buf, 0, "model", &mlen);
				const char *cmp = fdt_getprop(buf, 0, "compatible", &clen);

				env_set_hex("fdt_addr", fdt_addr_r);
				if (!g_factory_info.board_model[0] && mdl && mlen > 1)
					strlcpy(g_factory_info.board_model, mdl,
						sizeof(g_factory_info.board_model));
				if (!g_factory_info.board_vendor[0] && cmp && clen > 1) {
					const char *comma = strchr(cmp, ',');

					if (comma && comma > cmp) {
						size_t vlen = min_t(size_t,
								    (size_t)(comma - cmp),
								    sizeof(g_factory_info.board_vendor) - 1);

						memcpy(g_factory_info.board_vendor, cmp, vlen);
						g_factory_info.board_vendor[vlen] = '\0';
					}
				}
			}
		}

		log_info("Matched multi-board DTB '%s' (soc=%u board_id=0x%06x sub=0x%x)\n",
			 cands[i], g_factory_info.soc_id,
			 g_factory_info.board_id, g_factory_info.board_subtype);
		return;
	}
}

int qcom_apply_board_overlays(void *blob)
{
	char ov_cands[4][96];
	int n = 0, i, applied = 0;
	u32 avail_sz;
	void *tmp_buf;

	if (!blob || fdt_check_header(blob) || !env_get("root_part") ||
	    !g_factory_info.soc_id)
		return 0;

	avail_sz = fdt_totalsize(blob);

	/*
	 * If a board-variant replacement DTB was discovered on /boot/ while
	 * extlinux loaded the generic base DTB, swap it in-place within the
	 * existing LMB-padded FDT buffer without exceeding avail_sz.
	 */
	if (g_factory_info.applied_dtb[0]) {
		loff_t dtb_len = 0;

		tmp_buf = malloc_cache_aligned(SZ_512K);
		if (tmp_buf) {
			if (!qcom_rootfs_read_file(g_factory_info.applied_dtb,
						   tmp_buf, SZ_512K, &dtb_len) &&
			    dtb_len > (loff_t)sizeof(struct fdt_header) &&
			    !fdt_check_header(tmp_buf) &&
			    fdt_totalsize(tmp_buf) + SZ_8K <= avail_sz) {
				if (!fdt_open_into(tmp_buf, blob, avail_sz))
					log_info("Activated variant base DTB '%s'\n",
						 g_factory_info.applied_dtb);
			}
			free(tmp_buf);
		}
	}

	if (!IS_ENABLED(CONFIG_OF_LIBFDT_OVERLAY))
		return 0;

	snprintf(ov_cands[n++], sizeof(ov_cands[0]),
		 "/boot/overlays/soc%u.dtbo", g_factory_info.soc_id);
	snprintf(ov_cands[n++], sizeof(ov_cands[0]),
		 "/boot/overlays/board%06x-sub%x.dtbo",
		 g_factory_info.board_id, g_factory_info.board_subtype);
	snprintf(ov_cands[n++], sizeof(ov_cands[0]),
		 "/boot/overlays/soc%u-board%06x-sub%x.dtbo",
		 g_factory_info.soc_id, g_factory_info.board_id,
		 g_factory_info.board_subtype);
	if (g_factory_info.board_variant[0])
		snprintf(ov_cands[n++], sizeof(ov_cands[0]),
			 "/boot/overlays/variant-%s.dtbo",
			 g_factory_info.board_variant);

	tmp_buf = malloc_cache_aligned(SZ_256K);
	if (!tmp_buf)
		return -ENOMEM;

	g_factory_info.applied_dtbo[0] = '\0';
	for (i = 0; i < n; i++) {
		loff_t ov_len = 0;
		const char *base;
		size_t cur_len;

		if (!qcom_rootfs_file_exists(ov_cands[i]))
			continue;
		if (qcom_rootfs_read_file(ov_cands[i], tmp_buf, SZ_256K, &ov_len))
			continue;
		if (ov_len <= (loff_t)sizeof(struct fdt_header) ||
		    fdt_check_header(tmp_buf)) {
			log_warning("Skipping invalid DTBO '%s'\n", ov_cands[i]);
			continue;
		}
		if (fdt_overlay_apply_verbose(blob, tmp_buf)) {
			log_warning("Failed to apply board DTBO '%s'\n", ov_cands[i]);
			continue;
		}

		base = strrchr(ov_cands[i], '/');
		base = base ? base + 1 : ov_cands[i];
		cur_len = strlen(g_factory_info.applied_dtbo);
		snprintf(g_factory_info.applied_dtbo + cur_len,
			 sizeof(g_factory_info.applied_dtbo) - cur_len,
			 "%s%s", cur_len ? "," : "", base);
		log_info("Applied board-variant DTBO '%s' (%lld bytes)\n",
			 ov_cands[i], ov_len);
		applied++;
	}

	free(tmp_buf);
	return applied;
}

bool fastboot_block_is_protected(const char *part_name)
{
	static const char *const protected_parts[] = {
		"persist", "factory", "cdt", "ddr",
		"modemst1", "modemst2", "fsg", "fsc",
		"secdata", "ssd", "devinfo", "dip",
		"limits", "limits-cdsp", "spunvm",
		"connsec", "tzsc", "apdp", "msadp",
	};
	int i;

	if (!part_name)
		return false;

	for (i = 0; i < ARRAY_SIZE(protected_parts); i++) {
		if (!strcasecmp(part_name, protected_parts[i]))
			return true;
	}

	return false;
}

void __weak qcom_late_init(void)
{
}

#define KERNEL_COMP_SIZE	SZ_64M
#ifdef CONFIG_FASTBOOT_BUF_SIZE
#define FASTBOOT_BUF_SIZE CONFIG_FASTBOOT_BUF_SIZE
#else
#define FASTBOOT_BUF_SIZE 0
#endif

#define lmb_alloc(size, addr) lmb_alloc_mem(LMB_MEM_ALLOC_ANY, SZ_2M, addr, size, LMB_NONE)

/* Stolen from arch/arm/mach-apple/board.c */
static phys_addr_t qcom_resolve_tcsr_dload_addr(void);
static void qcom_clear_dload_cookie(void);

static int qcom_alloc_scratch_env(const char *name, phys_size_t size,
				  phys_addr_t *out_addr,
				  struct lmb_region *scratch, int *n_scratch)
{
	phys_addr_t addr = 0;

	if (lmb_alloc(size, &addr))
		return 1;

	scratch[*n_scratch].base = addr;
	scratch[*n_scratch].size = size;
	(*n_scratch)++;
	if (out_addr)
		*out_addr = addr;

	return env_set_hex(name, addr) ? 1 : 0;
}

int board_late_init(void)
{
	u32 status = 0, fdt_status = 0;
	phys_addr_t addr = 0, fdt_addr = 0;
	struct fdt_header *fdt_blob = (struct fdt_header *)gd->fdt_blob;
	struct lmb_region scratch[8];
	int n_scratch = 0, i, ret;

	/*
	 * Use LMB temporarily to pick non-overlapping 2 MiB-aligned scratch
	 * buffer addresses (avoiding DT reserved-memory carveouts and U-Boot),
	 * then release them from global LMB so bootm / fastboot boot / booti
	 * can reserve images->os.load at $kernel_addr_r or $fastboot_addr_r.
	 */
	status |= qcom_alloc_scratch_env("loadaddr", SZ_128M, &addr,
					 scratch, &n_scratch);
	status |= env_set_hex("kernel_addr_r", addr);
	status |= qcom_alloc_scratch_env("ramdisk_addr_r", SZ_128M, NULL,
					 scratch, &n_scratch);
	status |= qcom_alloc_scratch_env("kernel_comp_addr_r", KERNEL_COMP_SIZE,
					 NULL, scratch, &n_scratch);
	status |= env_set_hex("kernel_comp_size", KERNEL_COMP_SIZE);
	status |= qcom_alloc_scratch_env("scriptaddr", SZ_4M, NULL,
					 scratch, &n_scratch);
	status |= qcom_alloc_scratch_env("pxefile_addr_r", SZ_4M, NULL,
					 scratch, &n_scratch);

	if (IS_ENABLED(CONFIG_FASTBOOT)) {
		status |= qcom_alloc_scratch_env("fastboot_addr_r",
						 FASTBOOT_BUF_SIZE, &addr,
						 scratch, &n_scratch);
		/*
		 * Override loadaddr for memory rich soc since ${loadaddr} and
		 * ${kernel_addr_r} need to be different for the Android boot image
		 * flow. It's typically safe for ${loadaddr} to be the same address
		 * as the fastboot buffer.
		 */
		status |= env_set_hex("loadaddr", addr);
	}

	fdt_status |= qcom_alloc_scratch_env("fdt_addr_r", SZ_2M, &fdt_addr,
					     scratch, &n_scratch);

	if (IS_ENABLED(CONFIG_OF_LIBFDT_OVERLAY)) {
		status |= qcom_alloc_scratch_env("fdtoverlay_addr_r", SZ_1M,
						 NULL, scratch, &n_scratch);
	}

	for (i = 0; i < n_scratch; i++)
		lmb_free(scratch[i].base, scratch[i].size, LMB_NONE);

	if (status || fdt_status)
		log_warning("%s: Failed to set run time variables\n", __func__);

	/* By default copy U-Boots FDT, it will be used as a fallback */
	if (fdt_status)
		log_warning("%s: Failed to reserve memory for copying FDT\n",
			    __func__);
	else
		memcpy((void *)fdt_addr, (void *)gd->fdt_blob,
		       fdt32_to_cpu(fdt_blob->totalsize));

	/* Initialise SMEM if it wasn't done already and ensure it's memory is mapped */
	qcom_smem_init();

	configure_env();
	qcom_late_init();

	qcom_show_boot_context();
	qcom_export_socinfo_vars();
	qcom_clear_dload_cookie();

	if (IS_ENABLED(CONFIG_SCSI)) {
		/* Scan for SCSI devices, this is where UFS storage shows up */
		ret = scsi_scan_new(false);
		if (ret)
			debug("Failed to scan SCSI devices: %d\n", ret);
	}

	qcom_detect_slot_and_root();
	qcom_load_factory_calibration();
	qcom_resolve_board_dtb();

	/* Configure the dfu_string for capsule updates */
	qcom_configure_capsule_updates();

	/* Try FIT multi-DTB selection if enabled */
	if (IS_ENABLED(CONFIG_QCOM_FIT_MULTIDTB)) {
		if (qcom_fit_multidtb_setup())
			log_debug("FIT multi-DTB selection not available or failed\n");
	}

	return 0;
}

int board_fix_fdt(void *rw_fdt_blob)
{
	if (IS_ENABLED(CONFIG_QCOM_SNAGBOOT_SPI_NOR_FIXUP)) {
		int spi_off, parent_off;

		spi_off = fdt_path_offset(rw_fdt_blob, fdt_get_alias(rw_fdt_blob, "spi0"));
		if (spi_off >= 0) {
			parent_off = fdt_parent_offset(rw_fdt_blob, spi_off);

			fdt_status_okay(rw_fdt_blob, spi_off);

			if (parent_off >= 0)
				fdt_status_okay(rw_fdt_blob, parent_off);
		}
	}

	return 0;
}

#if IS_ENABLED(CONFIG_FASTBOOT)
int fastboot_set_reboot_flag(enum fastboot_reboot_reason reason)
{
	static const char *const boot_cmds[] = {
		[FASTBOOT_REBOOT_REASON_BOOTLOADER] = "bootonce-bootloader",
		[FASTBOOT_REBOOT_REASON_FASTBOOTD] = "boot-fastboot",
		[FASTBOOT_REBOOT_REASON_RECOVERY] = "boot-recovery",
	};
	static const char *const mode_names[] = {
		[FASTBOOT_REBOOT_REASON_BOOTLOADER] = "bootloader",
		[FASTBOOT_REBOOT_REASON_FASTBOOTD] = "fastboot",
		[FASTBOOT_REBOOT_REASON_RECOVERY] = "recovery",
	};
	struct udevice *dev;
	bool wrote_nvmem = false, wrote_bcb = false;

	if (reason >= FASTBOOT_REBOOT_REASONS_COUNT)
		return -EINVAL;

	if (IS_ENABLED(CONFIG_DM_REBOOT_MODE)) {
		uclass_foreach_dev_probe(UCLASS_REBOOT_MODE, dev) {
			struct reboot_mode_ops *ops = reboot_mode_get_ops(dev);
			const struct reboot_mode_uclass_platdata *plat =
				dev_get_uclass_plat(dev);
			u8 i;

			if (!ops || !ops->set || !plat)
				continue;
			for (i = 0; i < plat->count; i++) {
				if (!strcmp(plat->modes[i].mode_name,
					    mode_names[reason])) {
					if (!ops->set(dev, plat->modes[i].magic[0]))
						wrote_nvmem = true;
					break;
				}
			}
		}
	}

	uclass_foreach_dev_probe(UCLASS_BLK, dev) {
		struct blk_desc *desc;
		struct disk_partition info;
		ALLOC_CACHE_ALIGN_BUFFER(u8, blk_buf, 4096);
		int partnum;

		if (device_get_uclass_id(dev) != UCLASS_BLK)
			continue;
		desc = dev_get_uclass_plat(dev);
		if (!desc || desc->part_type == PART_TYPE_UNKNOWN ||
		    (desc->uclass_id != UCLASS_SCSI &&
		     desc->uclass_id != UCLASS_MMC))
			continue;

		partnum = part_get_info_by_name(desc, "misc", &info);
		if (partnum <= 0 || !info.size || !info.blksz ||
		    info.blksz > 4096)
			continue;

		if (blk_dread(desc, info.start, 1, blk_buf) != 1)
			memset(blk_buf, 0, info.blksz);
		memset(blk_buf, 0, 32);
		strlcpy((char *)blk_buf, boot_cmds[reason], 32);
		if (blk_dwrite(desc, info.start, 1, blk_buf) == 1) {
			wrote_bcb = true;
			break;
		}
	}

	return (wrote_nvmem || wrote_bcb) ? 0 : -ENOENT;
}
#endif

static phys_addr_t qcom_resolve_tcsr_dload_addr(void)
{
	const void *fdt = gd->fdt_blob;

	if (fdt && !fdt_check_header(fdt)) {
		int scm_off = fdt_node_offset_by_compatible(fdt, -1, "qcom,scm");

		if (scm_off >= 0) {
			int len = 0;
			const fdt32_t *prop = fdt_getprop(fdt, scm_off,
							  "qcom,dload-mode", &len);

			if (prop && len >= (int)(2 * sizeof(fdt32_t))) {
				u32 ph = fdt32_to_cpu(prop[0]);
				u32 reg_off = fdt32_to_cpu(prop[1]);
				int tcsr_off = fdt_node_offset_by_phandle(fdt, ph);

				if (tcsr_off >= 0) {
					fdt_addr_t base = fdtdec_get_addr_size_auto_noparent(
						fdt, tcsr_off, "reg", 0, NULL, false);

					if (base != FDT_ADDR_T_NONE)
						return (phys_addr_t)base + reg_off;
				}
			}
		}
	}

	switch (g_factory_info.soc_id) {
	case 475:
	case 497:
	case 498:
	case 515:
		return 0x01fd3000UL;
	default:
		return 0x01fd9000UL;
	}
}

/*
 * Clear TCSR_BOOT_MISC_DETECT CrashDump bits (GENMASK(5, 4)) that XBL sets on
 * boot so any pre-OS or early-kernel panic/watchdog reset performs a clean warm
 * reboot (preserving ramoops) instead of trapping headless boards in USB 900E.
 */
static void qcom_clear_dload_cookie(void)
{
	struct arm_smccc_res res;
	phys_addr_t dload_addr;

	if (current_el() != 1)
		return;

	dload_addr = qcom_resolve_tcsr_dload_addr();
	/* QCOM_SCM_SVC_IO (0x05) / IO_READ (0x01) */
	arm_smccc_smc(0x42000501UL, 0x01UL, (ulong)dload_addr,
		      0, 0, 0, 0, 0, &res);
	if (!res.a0 && (res.a1 & 0x30UL)) {
		ulong cleared = res.a1 & ~0x30UL;

		arm_smccc_smc(0x42000502UL, 0x02UL, (ulong)dload_addr, cleared,
			      0, 0, 0, 0, &res);
		dsb();
		debug("Cleared TCSR dload cookie at %#llx (%#lx -> %#lx)\n",
		      (unsigned long long)dload_addr, res.a1, cleared);
	}
}

static int do_qcom_edl(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	struct arm_smccc_res res;
	phys_addr_t dload_addr = qcom_resolve_tcsr_dload_addr();

	printf("Entering Qualcomm 9008 EDL mode (dload=%#llx)...\n",
	       (unsigned long long)dload_addr);
	if (current_el() == 1) {
		/* QCOM_SCM_SVC_IO (0x05) / IO_WRITE (0x02): TCSR_BOOT_MISC_DETECT = 0x1 */
		arm_smccc_smc(0x42000502UL, 0x02UL, (ulong)dload_addr, 0x1UL,
			      0, 0, 0, 0, &res);
		dsb();
	}

	if (IS_ENABLED(CONFIG_PHY_QCOM_EUSB2_REPEATER)) {
		struct udevice *rdev;

		if (!uclass_get_device_by_name(UCLASS_PHY, "eusb2-repeater@fd00", &rdev)) {
			struct phy rphy = { .dev = rdev, .id = 0 };

			generic_phy_power_on(&rphy);
		}
	}

	/* Qualcomm PSCI 1.1 vendor SYSTEM_RESET2 mode-edl (reset_type=0x80000000, cookie=0x1) */
	arm_smccc_smc(0xc4000012UL, 0x80000000UL, 0x1UL, 0, 0, 0, 0, 0, &res);
	arm_smccc_smc(0x84000009UL, 0, 0, 0, 0, 0, 0, 0, &res);
	return 0;
}

U_BOOT_CMD(qcom_edl, 1, 0, do_qcom_edl,
	   "Reboot Qualcomm SoC into 9008 Emergency Download (EDL) mode", "");
