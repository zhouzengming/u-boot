// SPDX-License-Identifier: GPL-2.0+
/*
 * Memory layout parsing for Qualcomm.
 */

#define LOG_CATEGORY LOGC_BOARD
#define pr_fmt(fmt) "QCOM-DRAM: " fmt

#include <asm-generic/unaligned.h>
#include <dm.h>
#include <linux/err.h>
#include <log.h>
#include <sort.h>
#include <soc/qcom/smem.h>

#include "qcom-priv.h"
#include "rampart.h"

static struct {
	phys_addr_t start;
	phys_size_t size;
} prevbl_ddr_banks[CONFIG_NR_DRAM_BANKS] __section(".data") = { 0 };

int dram_init(void)
{
	/*
	 * gd->ram_base / ram_size have been setup already
	 * in qcom_parse_memory().
	 */
	return 0;
}

static int ddr_bank_cmp(const void *v1, const void *v2)
{
	const struct {
		phys_addr_t start;
		phys_size_t size;
	} *res1 = v1, *res2 = v2;

	if (!res1->size)
		return 1;
	if (!res2->size)
		return -1;

	if (res1->start < res2->start)
		return -1;
	if (res1->start > res2->start)
		return 1;
	return 0;
}

/* This has to be done post-relocation since gd->bd isn't preserved */
static void qcom_configure_dram(void)
{
	int i;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		gd->dram[i].start = prevbl_ddr_banks[i].start;
		gd->dram[i].size = prevbl_ddr_banks[i].size;
		debug("Bank[%d]: start = %#011llx, size = %#011llx\n",
		      i, gd->dram[i].start, gd->dram[i].size);
		if (!prevbl_ddr_banks[i].size)
			break;
	}
}

int dram_init_banksize(void)
{
	qcom_configure_dram();

	return 0;
}

#define entry_field(v, e, field) (v == 0 ? ((struct ram_partition_entry_v0 *)(e))->field : \
				 (v == 1 ? ((struct ram_partition_entry_v1 *)(e))->field : \
				  ((struct ram_partition_entry_v3 *)(e))->field))
#define entry_start(v, e) entry_field(v, e, start_address)
#define entry_length(v, e) (v > 1 ? ((struct ram_partition_entry_v3 *)(e))->available_length : \
                            entry_field(v, e, length))
#define entry_category(v, e) entry_field(v, e, partition_category)
#define entry_domain(v, e) entry_field(v, e, partition_domain)
#define entry_type(v, e) entry_field(v, e, partition_type)

/* Parse memory map from SMEM, return the number of entries */
static int qcom_parse_memory_smem(phys_addr_t *ram_end)
{
	size_t size;
	int i, j = 0, ret;
	struct usable_ram_partition_table_header *header;
	u32 ver, num_parts;
	void *entry;
	u32 entry_size; // Size of each RAM partition entry (version dependent)

	ret = qcom_smem_init();
	if (ret) {
		debug("Failed to initialize SMEM: %d.\n", ret);
		return ret;
	}

	header = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_USABLE_RAM_PARTITION_TABLE, &size);
	if (IS_ERR_OR_NULL(header)) {
		debug("Failed to find SMEM partition.\n");
		return header ? PTR_ERR(header) : -ENODEV;
	}

	ver = header->version;
	num_parts = min_t(u32, header->num_partitions, RAM_NUM_PART_ENTRIES);
	debug("SMEM RAM partition table version %u. %u entries\n", ver, num_parts);

	switch (ver) {
	case 0:
		entry_size = sizeof(struct ram_partition_entry_v0);
		entry = ((struct usable_ram_partition_table_v0 *)header)->entries;
		break;
	case 1:
		entry_size = sizeof(struct ram_partition_entry_v1);
		entry = ((struct usable_ram_partition_table_v1 *)header)->entries;
		break;
	default:
		pr_warn("Unknown SMEM ram partition table version!\n");
	case 2:
	case 3:
		entry_size = sizeof(struct ram_partition_entry_v3);
		entry = ((struct usable_ram_partition_table_v3 *)header)->entries;
		break;
	}

	debug("SMEM RAM partition entry size: %u bytes\n", entry_size);

	/* Check validy of RAM */
	for (i = 0; i < num_parts && j < CONFIG_NR_DRAM_BANKS; i++, entry += entry_size) {
		debug("Entry %d: [%#010llx - %#010llx]\n", i, entry_start(ver, entry),
		      (u64)entry_start(ver, entry) + entry_length(ver, entry));
		debug("          cat: %#04x type: %#04x domain: %#04x\n", entry_category(ver, entry),
		      entry_type(ver, entry), entry_domain(ver, entry));


		if (entry_category(ver, entry) != RAM_PARTITION_SDRAM ||
		    entry_type(ver, entry) != RAM_PARTITION_SYS_MEMORY)
			continue;
		if (!entry_length(ver, entry)) {
			if (!entry_start(ver, entry))
				break;
			continue;
		}

		prevbl_ddr_banks[j].start = entry_start(ver, entry);
		prevbl_ddr_banks[j].size = entry_length(ver, entry);
		*ram_end = max(*ram_end, prevbl_ddr_banks[j].start + prevbl_ddr_banks[j].size);
		j++;
	}

	if (j == CONFIG_NR_DRAM_BANKS)
		pr_err("SMEM: More than CONFIG_NR_DRAM_BANKS (%u) entries!", CONFIG_NR_DRAM_BANKS);

	return j;
}

static void qcom_parse_memory_dt(const fdt64_t *fdt, int *banks, phys_addr_t *ram_end)
{
	int offset;
	const fdt64_t *memory;
	int memsize, raw_banks;
	int i, j;

	*banks = 0;
	*ram_end = 0;

	offset = fdt_node_offset_by_prop_value(fdt, -1, "device_type", "memory", sizeof("memory"));
	if (offset < 0)
		offset = fdt_path_offset(fdt, "/memory");
	if (offset < 0)
		return;

	memory = fdt_getprop(fdt, offset, "reg", &memsize);
	if (!memory)
		return;

	raw_banks = min(memsize / (2 * sizeof(u64)), (ulong)CONFIG_NR_DRAM_BANKS);

	if (memsize / sizeof(u64) > CONFIG_NR_DRAM_BANKS * 2)
		log_err("Provided more than the max of %d memory banks\n", CONFIG_NR_DRAM_BANKS);

	for (i = 0, j = 0; i < raw_banks * 2; i += 2) {
		phys_addr_t st = get_unaligned_be64(&memory[i]);
		phys_size_t sz = get_unaligned_be64(&memory[i + 1]);
		if (!sz)
			continue;
		prevbl_ddr_banks[j].start = st;
		prevbl_ddr_banks[j].size = sz;
		*ram_end = max(*ram_end, st + sz);
		j++;
	}
	*banks = j;
}

/**
 * The generic memory parsing code in U-Boot lacks a few things that we
 * need on Qualcomm:
 *
 * 1. It sets gd->ram_size and gd->ram_base to represent a single memory block
 * 2. setup_dest_addr() later relocates U-Boot to ram_base + ram_size, the end
 *    of that first memory block.
 *
 * This results in all memory beyond U-Boot being unusable in Linux when booting
 * with EFI.
 *
 * Since the ranges in the memory node may be out of order, the only way for us
 * to correctly determine the relocation address for U-Boot is to parse all
 * memory regions and find the highest valid address.
 *
 * We can't use fdtdec_setup_memory_banksize() since it stores the result in
 * gd->bd, which is not yet allocated.
 *
 * @fdt: FDT blob to parse /memory node from
 * @fdt_is_internal: is the FDT one embedded into U-Boot or was it provided by a prior
 *		     bootloader stage? This determined if we should try to rely on SMEM
 *		     (internal FDT) or error. We currently assume that if we are passed
 *		     an external FDT then it already has the memory map populated.
 *
 * Return: 0 on success or -ENODATA if /memory node is missing or incomplete
 */
int qcom_parse_memory(const void *fdt, bool fdt_is_internal)
{
	phys_addr_t ram_end = 0;
	int banks;

	/*
	 * Prefer XBL's authoritative SMEM usable RAM partition table (item 402)
	 * regardless of whether U-Boot uses an embedded FDT or was chainloaded
	 * by ABL with an external FDT carrying a static /memory node.
	 * Fall back to FDT /memory only when SMEM is unavailable.
	 */
	banks = qcom_parse_memory_smem(&ram_end);
	if (banks > 0 && prevbl_ddr_banks[0].size) {
		qcom_memmap_source = QCOM_MEMMAP_SOURCE_SMEM;
	} else {
		qcom_memmap_source = fdt_is_internal ?
				     QCOM_MEMMAP_SOURCE_INTERNAL_FDT :
				     QCOM_MEMMAP_SOURCE_EXTERNAL_FDT;
		qcom_parse_memory_dt(fdt, &banks, &ram_end);
		if (!prevbl_ddr_banks[0].size && fdt_is_internal)
			panic("Couldn't find a valid memory map!\n");
	}

	if (!prevbl_ddr_banks[0].size)
		return -ENODATA;

	/* Sort our RAM banks -_- */
	qsort(prevbl_ddr_banks, banks, sizeof(prevbl_ddr_banks[0]), ddr_bank_cmp);

	gd->ram_base = prevbl_ddr_banks[0].start;
	gd->ram_size = ram_end - gd->ram_base;

	return 0;
}

#define SMEM_DDR_INFO_ID		603
#define MAX_DDR_FREQ_NUM_V3		13
#define MAX_DDR_FREQ_NUM_V5		14
#define MAX_DDR_CHAN_NUM		8
#define MAX_DDR_RANK_NUM		2
#define MAX_DDR_SHUB_ENTRIES		8

enum qcom_smem_ddr_type {
	QCOM_DDR_TYPE_NODDR = 0,
	QCOM_DDR_TYPE_LPDDR1 = 1,
	QCOM_DDR_TYPE_LPDDR2 = 2,
	QCOM_DDR_TYPE_PCDDR2 = 3,
	QCOM_DDR_TYPE_PCDDR3 = 4,
	QCOM_DDR_TYPE_LPDDR3 = 5,
	QCOM_DDR_TYPE_LPDDR4 = 6,
	QCOM_DDR_TYPE_LPDDR4X = 7,
	QCOM_DDR_TYPE_LPDDR5 = 8,
	QCOM_DDR_TYPE_LPDDR5X = 9,
};

/* Note: SMEM DDR detail structures use natural LP64 C alignment (not __packed) */
struct qcom_ddr_part_details {
	__le16 revision_id1;
	__le16 revision_id2;
	__le16 width;
	__le16 density;
};

struct qcom_ddr_freq_table {
	__le32 freq_khz;
	u8 enabled;
};

struct qcom_ddr_freq_plan_v3 {
	struct qcom_ddr_freq_table ddr_freq[MAX_DDR_FREQ_NUM_V3];
	u8 num_ddr_freqs;
	phys_addr_t clk_period_address;
};

struct qcom_ddr_details_v3 {
	u8 manufacturer_id;
	u8 device_type;
	struct qcom_ddr_part_details ddr_params[MAX_DDR_CHAN_NUM];
	struct qcom_ddr_freq_plan_v3 ddr_freq_tbl;
	u8 num_channels;
};

struct qcom_ddr_freq_plan_v3_14 {
	struct qcom_ddr_freq_table ddr_freq[MAX_DDR_FREQ_NUM_V3 + 1];
	u8 num_ddr_freqs;
	phys_addr_t clk_period_address;
};

struct qcom_ddr_details_v3_14 {
	u8 manufacturer_id;
	u8 device_type;
	struct qcom_ddr_part_details ddr_params[MAX_DDR_CHAN_NUM];
	struct qcom_ddr_freq_plan_v3_14 ddr_freq_tbl;
	u8 num_channels;
};

struct qcom_ddr_details_v4 {
	u8 manufacturer_id;
	u8 device_type;
	struct qcom_ddr_part_details ddr_params[MAX_DDR_CHAN_NUM];
	struct qcom_ddr_freq_plan_v3 ddr_freq_tbl;
	u8 num_channels;
	u8 num_ranks[MAX_DDR_CHAN_NUM];
	u8 highest_bank_addr_bit[MAX_DDR_CHAN_NUM][MAX_DDR_RANK_NUM];
};

struct qcom_shub_freq_table {
	u8 enable;
	__le32 freq_khz;
};

struct qcom_shub_freq_plan_entry {
	u8 num_shub_freqs;
	struct qcom_shub_freq_table shub_freq[MAX_DDR_SHUB_ENTRIES];
};

struct qcom_ddr_xbl2quantum_smem_data {
	phys_addr_t ssr_cookie_addr;
	__le32 reserved[10];
};

struct qcom_ddr_freq_plan_v5 {
	struct qcom_ddr_freq_table ddr_freq[MAX_DDR_FREQ_NUM_V5];
	u8 num_ddr_freqs;
	phys_addr_t clk_period_address;
	__le32 max_nom_ddr_freq;
};

struct qcom_ddr_region_v5 {
	__le64 start_address;
	__le64 size;
	__le64 mem_controller_address;
	__le32 granule_size;
	u8 ddr_rank;
	u8 segments_start_index;
	__le64 segments_start_offset;
};

struct qcom_ddr_regions_v5 {
	__le32 ddr_region_num;
	__le64 ddr_rank0_size;
	__le64 ddr_rank1_size;
	__le64 ddr_cs0_start_addr;
	__le64 ddr_cs1_start_addr;
	__le32 highest_bank_addr_bit;
};

struct qcom_ddr_details_v5 {
	u8 manufacturer_id;
	u8 device_type;
	struct qcom_ddr_part_details ddr_params[MAX_DDR_CHAN_NUM];
	struct qcom_ddr_freq_plan_v5 ddr_freq_tbl;
	u8 num_channels;
	u8 sct_or_pad;
	struct qcom_ddr_regions_v5 ddr_regions;
};

struct qcom_ddr_misc_info_v6 {
	__le32 dsf_version;
	__le32 reserved[10];
};

static const char *qcom_ddr_type_to_str(u8 dtype)
{
	switch (dtype) {
	case QCOM_DDR_TYPE_LPDDR4:
		return "LPDDR4";
	case QCOM_DDR_TYPE_LPDDR4X:
		return "LPDDR4X";
	case QCOM_DDR_TYPE_LPDDR5:
		return "LPDDR5";
	case QCOM_DDR_TYPE_LPDDR5X:
		return "LPDDR5X";
	case QCOM_DDR_TYPE_LPDDR3:
		return "LPDDR3";
	default:
		return NULL;
	}
}

static u64 qcom_smem_total_physical_sdram(void)
{
	struct {
		u64 start;
		u64 end;
	} spans[RAM_NUM_PART_ENTRIES];
	struct usable_ram_partition_table_header *hdr;
	u32 ver, num_parts, entry_size, n = 0, i, j;
	size_t size = 0;
	void *entry;
	u64 total = 0;

	hdr = qcom_smem_get(QCOM_SMEM_HOST_ANY,
			    SMEM_USABLE_RAM_PARTITION_TABLE, &size);
	if (IS_ERR_OR_NULL(hdr) || size < sizeof(*hdr))
		return 0;

	ver = hdr->version;
	num_parts = min_t(u32, hdr->num_partitions, RAM_NUM_PART_ENTRIES);
	switch (ver) {
	case 0:
		entry_size = sizeof(struct ram_partition_entry_v0);
		entry = ((struct usable_ram_partition_table_v0 *)hdr)->entries;
		break;
	case 1:
		entry_size = sizeof(struct ram_partition_entry_v1);
		entry = ((struct usable_ram_partition_table_v1 *)hdr)->entries;
		break;
	default:
		entry_size = sizeof(struct ram_partition_entry_v3);
		entry = ((struct usable_ram_partition_table_v3 *)hdr)->entries;
		break;
	}

	for (i = 0; i < num_parts; i++, entry += entry_size) {
		u64 st = entry_start(ver, entry);
		u64 raw_len = entry_field(ver, entry, length);

		if (entry_category(ver, entry) != RAM_PARTITION_SDRAM || !raw_len)
			continue;
		spans[n].start = st;
		spans[n].end = st + raw_len;
		n++;
	}

	for (i = 0; i < n; i++) {
		for (j = i + 1; j < n; j++) {
			if (spans[j].start < spans[i].start) {
				u64 ts = spans[i].start, te = spans[i].end;

				spans[i].start = spans[j].start;
				spans[i].end = spans[j].end;
				spans[j].start = ts;
				spans[j].end = te;
			}
		}
	}

	if (n > 0) {
		u64 cur_s = spans[0].start, cur_e = spans[0].end;

		for (i = 1; i < n; i++) {
			if (spans[i].start <= cur_e) {
				if (spans[i].end > cur_e)
					cur_e = spans[i].end;
			} else {
				total += cur_e - cur_s;
				cur_s = spans[i].start;
				cur_e = spans[i].end;
			}
		}
		total += cur_e - cur_s;
	}

	return total;
}

int qcom_parse_smem_ddr_info(struct qcom_ddr_info *out)
{
	const struct qcom_ddr_freq_table *ftbl = NULL;
	u32 max_entries = 0, max_khz = 0, i;
	size_t actual_size = 0;
	const void *data;
	u64 rank_bytes = 0;

	if (!out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	qcom_smem_init();
	out->total_bytes = qcom_smem_total_physical_sdram();

	data = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_DDR_INFO_ID, &actual_size);
	if (IS_ERR_OR_NULL(data) || actual_size < sizeof(struct qcom_ddr_details_v3))
		return out->total_bytes ? 0 : -ENODATA;

	if (actual_size == sizeof(struct qcom_ddr_details_v3)) {
		const struct qcom_ddr_details_v3 *d = data;

		out->manufacturer_id = d->manufacturer_id;
		out->device_type = d->device_type;
		out->num_channels = d->num_channels;
		ftbl = d->ddr_freq_tbl.ddr_freq;
		max_entries = MAX_DDR_FREQ_NUM_V3;
	} else if (actual_size == sizeof(struct qcom_ddr_details_v3_14)) {
		const struct qcom_ddr_details_v3_14 *d = data;

		out->manufacturer_id = d->manufacturer_id;
		out->device_type = d->device_type;
		out->num_channels = d->num_channels;
		ftbl = d->ddr_freq_tbl.ddr_freq;
		max_entries = MAX_DDR_FREQ_NUM_V3 + 1;
	} else if (actual_size == sizeof(struct qcom_ddr_details_v4)) {
		const struct qcom_ddr_details_v4 *d = data;

		out->manufacturer_id = d->manufacturer_id;
		out->device_type = d->device_type;
		out->num_channels = d->num_channels;
		out->hbb = d->highest_bank_addr_bit[0][0];
		ftbl = d->ddr_freq_tbl.ddr_freq;
		max_entries = MAX_DDR_FREQ_NUM_V3;
	} else if (actual_size >= sizeof(struct qcom_ddr_details_v5) +
				  4 * sizeof(struct qcom_ddr_region_v5)) {
		const struct qcom_ddr_details_v5 *d = data;
		u64 r0 = le64_to_cpu(d->ddr_regions.ddr_rank0_size);
		u64 r1 = le64_to_cpu(d->ddr_regions.ddr_rank1_size);

		out->manufacturer_id = d->manufacturer_id;
		out->device_type = d->device_type;
		out->num_channels = d->num_channels;
		out->hbb = (u8)le32_to_cpu(d->ddr_regions.highest_bank_addr_bit);
		ftbl = d->ddr_freq_tbl.ddr_freq;
		max_entries = MAX_DDR_FREQ_NUM_V5;
		if (r0 + r1 > 0 && r0 + r1 <= 1024 * 1024ULL)
			rank_bytes = (r0 + r1) << 20;
	} else {
		return out->total_bytes ? 0 : -EINVAL;
	}

	for (i = 0; i < max_entries; i++) {
		u32 khz = le32_to_cpu(ftbl[i].freq_khz);

		if (khz && ftbl[i].enabled && khz > max_khz)
			max_khz = khz;
	}

	if (!out->total_bytes && rank_bytes)
		out->total_bytes = rank_bytes;

	out->max_freq_khz = max_khz;
	if (max_khz)
		out->speed_mts = DIV_ROUND_CLOSEST(max_khz * 2, 1000);
	out->type_name = qcom_ddr_type_to_str(out->device_type);
	out->valid = (out->type_name != NULL) || (max_khz > 0) || (out->total_bytes > 0);
	return 0;
}
