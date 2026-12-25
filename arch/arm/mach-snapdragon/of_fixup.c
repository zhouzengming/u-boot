// SPDX-License-Identifier: GPL-2.0+
/*
 * OF_LIVE devicetree fixup.
 *
 * This file implements runtime fixups for Qualcomm DT to improve
 * compatibility with U-Boot. This includes adjusting the USB nodes
 * to only use USB high-speed if SSPHY driver is not available.
 *
 * We use OF_LIVE for this rather than early FDT fixup for a couple
 * of reasons: it has a much nicer API, is most likely more efficient,
 * and our changes are only applied to U-Boot. This allows us to use a
 * DT designed for Linux, run U-Boot with a modified version, and then
 * boot Linux with the original FDT.
 *
 * Copyright (c) 2024 Linaro Ltd.
 *   Author: Casey Connolly <casey.connolly@linaro.org>
 */

#define pr_fmt(fmt) "of_fixup: " fmt

#include <asm-generic/unaligned.h>
#include <dt-bindings/input/linux-event-codes.h>
#include <dm/of_access.h>
#include <dm/of.h>
#include <dm/device.h>
#include <dm/lists.h>
#include <env.h>
#include <event.h>
#include <fdt_support.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linker_lists.h>
#include <soc/qcom/smem.h>
#include <soc/qcom/socinfo.h>
#include <stdlib.h>
#include <string.h>
#include <tee/optee.h>
#include <time.h>

#include "qcom-priv.h"

/**
 * find_ssphy_node() - Find the super-speed PHY node referenced by DWC3
 * @dwc3: DWC3 device node
 *
 * Returns: Pointer to SS-PHY node if found, NULL otherwise
 */
static struct device_node *find_ssphy_node(struct device_node *dwc3)
{
	const __be32 *phandles;
	const char *phy_name;
	int len, i, ret;

	phandles = of_get_property(dwc3, "phys", &len);
	if (!phandles)
		return NULL;

	len /= sizeof(*phandles);

	/* Iterate through PHY phandles to find the SS-PHY */
	for (i = 0; i < len; i++) {
		ret = of_property_read_string_index(dwc3, "phy-names", i, &phy_name);
		if (ret)
			continue;

		/* Check if this is the super-speed PHY */
		if (!strncmp("usb3-phy", phy_name, strlen("usb3-phy")) ||
		    !strncmp("usb3_phy", phy_name, strlen("usb3_phy"))) {
			return of_find_node_by_phandle(NULL, be32_to_cpu(phandles[i]));
		}
	}

	return NULL;
}

/**
 * has_driver_for_node() - Check if any PHY driver can bind to this node
 * @np: Device node to check
 *
 * Returns: true if a PHY driver with matching compatible string exists, false otherwise
 */
static bool has_driver_for_node(struct device_node *np)
{
	struct driver *driver = ll_entry_start(struct driver, driver);
	const int n_ents = ll_entry_count(struct driver, driver);
	const char *compat_list, *compat;
	int compat_length, i;
	struct driver *entry;

	if (!np)
		return false;

	/* Get compatible strings from the node */
	compat_list = of_get_property(np, "compatible", &compat_length);
	if (!compat_list)
		return false;

	/* Check each compatible string against PHY drivers only */
	for (i = 0; i < compat_length; i += strlen(compat) + 1) {
		compat = compat_list + i;

		/* Iterate through all registered drivers */
		for (entry = driver; entry != driver + n_ents; entry++) {
			const struct udevice_id *of_match = entry->of_match;

			/* Skip non-PHY drivers to improve performance */
			if (entry->id != UCLASS_PHY)
				continue;

			if (!of_match)
				continue;

			while (of_match->compatible) {
				if (!strcmp(of_match->compatible, compat)) {
					debug("Found PHY driver '%s' for SS-PHY compatible '%s'\n",
					      entry->name, compat);
					return true;
				}
				of_match++;
			}
		}
	}

	return false;
}

static int fixup_qcom_dwc3(struct device_node *root, struct device_node *glue_np, bool flat)
{
	struct device_node *dwc3, *ssphy_np;
	int ret, len, hsphy_idx = 1;
	const __be32 *phandles;
	const char *second_phy_name;

	/* New DT flattens the glue and controller into a single node. */
	if (flat) {
		dwc3 = glue_np;
		debug("%s uses flat DT\n", glue_np->name);
	} else {
		/* Find the DWC3 node itself */
		dwc3 = of_find_compatible_node(glue_np, NULL, "snps,dwc3");
		if (!dwc3) {
			log_err("Failed to find dwc3 node\n");
			return -ENOENT;
		}
	}

	debug("Checking USB configuration for %s\n", dwc3->name);

	phandles = of_get_property(dwc3, "phys", &len);
	len /= sizeof(*phandles);
	if (len == 1) {
		debug("Only one phy, not a superspeed controller\n");
		return 0;
	}

	/* Figure out if the superspeed phy is present */
	ret = of_property_read_string_index(dwc3, "phy-names", 1, &second_phy_name);
	if (ret == -ENODATA) {
		debug("Only one phy, not a super-speed controller\n");
		return 0;
	} else if (ret) {
		log_err("Failed to read second phy name: %d\n", ret);
		return ret;
	}

	/* Find the super-speed PHY node and check if a driver is available */
	ssphy_np = find_ssphy_node(dwc3);
	if (ssphy_np && has_driver_for_node(ssphy_np)) {
		debug("Skipping USB fixup for %s (SS-PHY driver available)\n",
		      dwc3->name);
		return 0;
	}

	/* No driver available - apply the fixup */
	debug("Applying USB high-speed fixup to %s\n", dwc3->name);

	/* Tell the glue driver to configure the wrapper for high-speed only operation */
	ret = of_write_prop(dwc3, "qcom,select-utmi-as-pipe-clk", 0, NULL);
	if (ret) {
		log_err("Failed to add property 'qcom,select-utmi-as-pipe-clk': %d\n", ret);
		return ret;
	}

	/*
	 * Determine which phy is the superspeed phy by checking the name of the second phy
	 * since it is typically the superspeed one.
	 */
	if (!strncmp("usb3-phy", second_phy_name, strlen("usb3-phy")))
		hsphy_idx = 0;

	/* Overwrite the "phys" property to only contain the high-speed phy */
	ret = of_write_prop(dwc3, "phys", sizeof(*phandles), phandles + hsphy_idx);
	if (ret) {
		log_err("Failed to overwrite 'phys' property: %d\n", ret);
		return ret;
	}

	/* Overwrite "phy-names" to only contain a single entry */
	ret = of_write_prop(dwc3, "phy-names", strlen("usb2-phy") + 1, "usb2-phy");
	if (ret) {
		log_err("Failed to overwrite 'phy-names' property: %d\n", ret);
		return ret;
	}

	ret = of_write_prop(dwc3, "maximum-speed", strlen("high-speed") + 1, "high-speed");
	if (ret) {
		log_err("Failed to set 'maximum-speed' property: %d\n", ret);
		return ret;
	}

	return 0;
}

static void fixup_usb_nodes(struct device_node *root)
{
	struct device_node *glue_np = root, *tmp;
	int ret;
	bool flat;

	while (true) {
		flat = false;
		/* First check for the old DT format with glue node then the new flattened format */
		tmp = of_find_compatible_node(glue_np, NULL, "qcom,dwc3");
		if (!tmp) {
			tmp = of_find_compatible_node(glue_np, NULL, "qcom,snps-dwc3");
			flat = !!tmp;
		}
		if (!tmp)
			break;
		glue_np = tmp;

		if (!of_device_is_available(glue_np))
			continue;
		ret = fixup_qcom_dwc3(root, glue_np, flat);
		if (ret)
			log_warning("Failed to fixup node %s: %d\n", glue_np->name, ret);
	}
}

static void add_optee_node(struct device_node *root)
{
	struct device_node *fw = NULL, *optee = NULL;
	int ret;

	fw = of_find_node_by_path("/firmware");
	if (!fw) {
		log_err("Failed to find /firmware node\n");
		return;
	}

	ret = of_add_subnode(fw, "optee", strlen("optee") + 1, &optee);
	if (ret) {
		log_err("Failed to add 'optee' subnode: %d\n", ret);
		return;
	}

	ret = of_write_prop(optee, "compatible", strlen("linaro,optee-tz") + 1,
			    "linaro,optee-tz");
	if (ret) {
		log_err("Failed to add optee 'compatible' property: %d\n", ret);
		return;
	}

	ret = of_write_prop(optee, "method", strlen("smc") + 1, "smc");
	if (ret) {
		log_err("Failed to add optee 'method' property: %d\n", ret);
		return;
	}
}

#define time_call(func, ...) \
	do { \
		u64 start = timer_get_us(); \
		func(__VA_ARGS__); \
		debug(#func " took %lluus\n", timer_get_us() - start); \
	} while (0)

static int qcom_of_fixup_nodes(void * __maybe_unused ctx, struct event *event)
{
	struct device_node *root = event->data.of_live_built.root;

	time_call(fixup_usb_nodes, root);

	if (CONFIG_IS_ENABLED(OPTEE) && is_optee_smc_api())
		time_call(add_optee_node, root);

	return 0;
}

EVENT_SPY_FULL(EVT_OF_LIVE_BUILT, qcom_of_fixup_nodes);

static int qcom_fdt_read_cpu_mpidr(const void *blob, int cpu_off, int addr_cells, u64 *mpidr)
{
	const void *reg;
	int len;

	reg = fdt_getprop(blob, cpu_off, "reg", &len);
	if (!reg)
		return -ENOENT;

	if (addr_cells == 2 && len >= 8)
		*mpidr = get_unaligned_be64(reg) & 0xffffffULL;
	else if (addr_cells == 1 && len >= 4)
		*mpidr = fdt32_to_cpu(*(const fdt32_t *)reg) & 0xffffffULL;
	else
		return -EINVAL;

	return 0;
}

static bool qcom_phandle_in_list(u32 ph, const u32 *list, int count)
{
	int i;

	if (!ph)
		return false;
	for (i = 0; i < count; i++) {
		if (list[i] == ph)
			return true;
	}
	return false;
}

static bool qcom_name_in_disabled_cpus(const char *tz_name,
				       char names[][16], int count)
{
	int i;

	if (!tz_name)
		return false;
	for (i = 0; i < count; i++) {
		size_t nlen = strlen(names[i]);

		if (nlen && !strncmp(tz_name, names[i], nlen) &&
		    tz_name[nlen] == '-')
			return true;
	}
	return false;
}

static bool qcom_name_in_disabled_clusters(const char *tz_name,
					   const u32 *clusters, int count)
{
	int i;

	if (!tz_name)
		return false;
	for (i = 0; i < count; i++) {
		char c1[24], c2[24];

		snprintf(c1, sizeof(c1), "cpuss%u-thermal", clusters[i]);
		snprintf(c2, sizeof(c2), "cpuss-%u-thermal", clusters[i]);
		if (!strcmp(tz_name, c1) || !strcmp(tz_name, c2))
			return true;
	}
	return false;
}

static bool qcom_node_matches_compat_substr(const void *blob, int node_off,
					    const char *const *substrs);

static void qcom_prune_disabled_cpu_topology(void *blob,
					     const u32 *dis_ph, int dis_cnt,
					     char dis_names[][16])
{
	static const char *const pmu_compats[] = {
		"-pmu", "arm,armv8-pmuv3", NULL,
	};
	int cmap_off, cl_off, core_off, tz_root, tz_off;
	int node_off, part_off;
	u32 empty_ppi_ph[16];
	int empty_ppi_cnt = 0;
	u32 empty_clusters[16];
	int empty_cluster_cnt = 0;

	if (dis_cnt <= 0)
		return;

	/* Remove fused-off cores from /cpus/cpu-map so Linux topology stays clean */
restart_cpumap:
	cmap_off = fdt_path_offset(blob, "/cpus/cpu-map");
	if (cmap_off >= 0) {
		fdt_for_each_subnode(cl_off, blob, cmap_off) {
			const char *cl_name = fdt_get_name(blob, cl_off, NULL);
			bool has_cores = false;

			if (!cl_name || strncmp(cl_name, "cluster", 7))
				continue;

			fdt_for_each_subnode(core_off, blob, cl_off) {
				const fdt32_t *cpup;
				int plen = 0;

				cpup = fdt_getprop(blob, core_off, "cpu", &plen);
				if (cpup && plen >= (int)sizeof(fdt32_t) &&
				    qcom_phandle_in_list(fdt32_to_cpu(*cpup),
							 dis_ph, dis_cnt)) {
					if (!fdt_del_node(blob, core_off))
						goto restart_cpumap;
				} else {
					has_cores = true;
				}
			}

			if (!has_cores && !fdt_del_node(blob, cl_off))
				goto restart_cpumap;
		}
	}

	/*
	 * Compact remaining /cpus/cpu-map cluster* and core* node names to
	 * contiguous 0-indexed sequences (cluster0..N, core0..M). Linux's
	 * parse_cluster() iterates core0, core1, ... and breaks at the first
	 * gap, which would otherwise leave higher logical CPUs with capacity 0
	 * on harvested Partial Goods SKUs (e.g. 6-core QCS8550).
	 */
restart_renumber_cpumap:
	cmap_off = fdt_path_offset(blob, "/cpus/cpu-map");
	if (cmap_off >= 0) {
		int cl_idx = 0;

		fdt_for_each_subnode(cl_off, blob, cmap_off) {
			const char *cl_name = fdt_get_name(blob, cl_off, NULL);
			char exp_cl[20];
			int core_idx = 0;

			if (!cl_name || strncmp(cl_name, "cluster", 7))
				continue;

			snprintf(exp_cl, sizeof(exp_cl), "cluster%d", cl_idx++);
			if (strcmp(cl_name, exp_cl)) {
				if (!fdt_set_name(blob, cl_off, exp_cl))
					goto restart_renumber_cpumap;
			}

			fdt_for_each_subnode(core_off, blob, cl_off) {
				const char *core_name = fdt_get_name(blob, core_off, NULL);
				char exp_core[20];

				if (!core_name || strncmp(core_name, "core", 4))
					continue;

				snprintf(exp_core, sizeof(exp_core), "core%d", core_idx++);
				if (strcmp(core_name, exp_core)) {
					if (!fdt_set_name(blob, core_off, exp_core))
						goto restart_renumber_cpumap;
				}
			}
		}
	}

	/*
	 * Prune disabled CPU phandles from GICv3 ppi-partitions/interrupt-partition-*
	 * affinity arrays so Linux gic_populate_ppi_partitions() never triggers
	 * WARN_ON(cpu < 0) or WARN_ON(n <= 0) on harvested 6-core/4-core chips.
	 */
restart_ppi:
	for (node_off = fdt_next_node(blob, -1, NULL);
	     node_off >= 0;
	     node_off = fdt_next_node(blob, node_off, NULL)) {
		const char *nname = fdt_get_name(blob, node_off, NULL);

		if (!nname || strcmp(nname, "ppi-partitions"))
			continue;

		fdt_for_each_subnode(part_off, blob, node_off) {
			const fdt32_t *aff;
			fdt32_t kept[32];
			int plen = 0, total, kept_cnt = 0, i;

			aff = fdt_getprop(blob, part_off, "affinity", &plen);
			if (!aff || plen < (int)sizeof(fdt32_t))
				continue;

			total = plen / (int)sizeof(fdt32_t);
			for (i = 0; i < total; i++) {
				u32 ph = fdt32_to_cpu(aff[i]);

				if (!qcom_phandle_in_list(ph, dis_ph, dis_cnt) &&
				    kept_cnt < (int)ARRAY_SIZE(kept))
					kept[kept_cnt++] = aff[i];
			}

			if (kept_cnt == total)
				continue;

			if (kept_cnt > 0) {
				if (!fdt_setprop(blob, part_off, "affinity", kept,
						 kept_cnt * sizeof(fdt32_t)))
					goto restart_ppi;
			} else {
				const char *pname = fdt_get_name(blob, part_off, NULL);
				u32 pph = fdt_get_phandle(blob, part_off);

				if (pph && empty_ppi_cnt < (int)ARRAY_SIZE(empty_ppi_ph))
					empty_ppi_ph[empty_ppi_cnt++] = pph;
				if (pname && !strncmp(pname, "interrupt-partition-", 20) &&
				    pname[20] >= '0' && pname[20] <= '9' &&
				    empty_cluster_cnt < (int)ARRAY_SIZE(empty_clusters)) {
					empty_clusters[empty_cluster_cnt++] =
						(u32)simple_strtoul(pname + 20, NULL, 10);
				}
				log_info("Removing empty GICv3 PPI partition '%s'\n",
					 pname);
				if (!fdt_del_node(blob, part_off))
					goto restart_ppi;
			}
		}
	}

	/* Disable per-cluster ARM PMU nodes whose entire PPI partition was fused off */
	if (empty_ppi_cnt > 0) {
restart_pmu:
		for (node_off = fdt_next_node(blob, -1, NULL);
		     node_off >= 0;
		     node_off = fdt_next_node(blob, node_off, NULL)) {
			const char *st;
			const fdt32_t *irqs;
			int ilen = 0, ncells, i;
			bool dead_cluster = false;

			if (!qcom_node_matches_compat_substr(blob, node_off, pmu_compats))
				continue;
			st = fdt_getprop(blob, node_off, "status", NULL);
			if (st && !strcmp(st, "disabled"))
				continue;

			irqs = fdt_getprop(blob, node_off, "interrupts", &ilen);
			ncells = ilen / (int)sizeof(fdt32_t);
			for (i = 3; i < ncells; i += 4) {
				if (qcom_phandle_in_list(fdt32_to_cpu(irqs[i]),
							 empty_ppi_ph, empty_ppi_cnt)) {
					dead_cluster = true;
					break;
				}
			}

			if (dead_cluster) {
				log_info("Disabling PMU node '%s' for fused-off CPU cluster\n",
					 fdt_get_name(blob, node_off, NULL));
				if (!fdt_status_disabled(blob, node_off))
					goto restart_pmu;
			}
		}
	}

	/* Disable per-core and per-cluster thermal zones dedicated to fused-off CPUs */
restart_tz:
	tz_root = fdt_path_offset(blob, "/thermal-zones");
	if (tz_root >= 0) {
		fdt_for_each_subnode(tz_off, blob, tz_root) {
			const char *tz_name = fdt_get_name(blob, tz_off, NULL);
			const char *st = fdt_getprop(blob, tz_off, "status", NULL);

			if (st && !strcmp(st, "disabled"))
				continue;
			if (qcom_name_in_disabled_cpus(tz_name, dis_names, dis_cnt) ||
			    qcom_name_in_disabled_clusters(tz_name, empty_clusters,
							   empty_cluster_cnt)) {
				log_info("Disabling thermal zone '%s' for fused-off CPU/cluster\n",
					 tz_name);
				if (!fdt_status_disabled(blob, tz_off))
					goto restart_tz;
			}
		}
	}
}

static bool qcom_node_matches_compat_substr(const void *blob, int node_off,
					    const char *const *substrs)
{
	const char *compat;
	int clen = 0, pos = 0;

	compat = fdt_getprop(blob, node_off, "compatible", &clen);
	if (!compat || clen <= 0)
		return false;

	while (pos < clen) {
		const char *s = compat + pos;
		size_t slen = strnlen(s, clen - pos);
		int k;

		for (k = 0; substrs[k]; k++) {
			if (strstr(s, substrs[k]))
				return true;
		}
		pos += slen + 1;
	}
	return false;
}

static void qcom_disable_nodes_by_compat_substr(void *blob, const char *part_label,
						const char *const *substrs)
{
	int off;

restart:
	for (off = fdt_next_node(blob, -1, NULL);
	     off >= 0;
	     off = fdt_next_node(blob, off, NULL)) {
		const char *st;

		if (!qcom_node_matches_compat_substr(blob, off, substrs))
			continue;
		st = fdt_getprop(blob, off, "status", NULL);
		if (st && !strcmp(st, "disabled"))
			continue;
		log_info("Disabling fused-off %s DT node '%s'\n",
			 part_label, fdt_get_name(blob, off, NULL));
		if (!fdt_status_disabled(blob, off))
			goto restart;
	}
}

static bool qcom_fdt_node_effective_disabled(const void *blob, int node_off)
{
	int cur = node_off;
	int guard = 0;

	while (cur >= 0 && guard++ < 16) {
		const char *st = fdt_getprop(blob, cur, "status", NULL);

		if (st && (!strcmp(st, "disabled") || !strncmp(st, "fail", 4)))
			return true;
		if (cur == 0)
			break;
		cur = fdt_parent_offset(blob, cur);
	}
	return false;
}

/*
 * Remove sound-card DAI-link subnodes whose codec phandle (or ancestor bus,
 * such as &mdss_dp0 under disabled &mdss, or &lt9611) was disabled, preventing
 * qcom_snd_parse_of() from stalling forever in -EPROBE_DEFER on displayless SKUs.
 */
static void qcom_prune_disabled_sound_dai_links(void *blob)
{
	static const char *const snd_compats[] = { "-sndcard", NULL };
	int snd_off, link_off;

restart_snd:
	for (snd_off = fdt_next_node(blob, -1, NULL);
	     snd_off >= 0;
	     snd_off = fdt_next_node(blob, snd_off, NULL)) {
		const char *st;

		if (!qcom_node_matches_compat_substr(blob, snd_off, snd_compats))
			continue;
		st = fdt_getprop(blob, snd_off, "status", NULL);
		if (st && !strcmp(st, "disabled"))
			continue;

		fdt_for_each_subnode(link_off, blob, snd_off) {
			int codec_sub, dlen = 0, ncells, idx = 0;
			const fdt32_t *dais;

			codec_sub = fdt_subnode_offset(blob, link_off, "codec");
			if (codec_sub < 0)
				continue;

			dais = fdt_getprop(blob, codec_sub, "sound-dai", &dlen);
			if (!dais || dlen < (int)sizeof(fdt32_t))
				continue;

			ncells = dlen / (int)sizeof(fdt32_t);
			while (idx < ncells) {
				u32 ph = fdt32_to_cpu(dais[idx]);
				int target_off = fdt_node_offset_by_phandle(blob, ph);
				const fdt32_t *sc;
				int sclen = 0, dai_cells = 0;

				if (target_off < 0 ||
				    qcom_fdt_node_effective_disabled(blob, target_off)) {
					log_info("Pruning sound DAI link '%s' (codec disabled)\n",
						 fdt_get_name(blob, link_off, NULL));
					if (!fdt_del_node(blob, link_off))
						goto restart_snd;
					break;
				}

				sc = fdt_getprop(blob, target_off, "#sound-dai-cells", &sclen);
				if (sc && sclen >= (int)sizeof(fdt32_t))
					dai_cells = (int)fdt32_to_cpu(*sc);
				if (dai_cells < 0 || dai_cells > 8)
					break;
				idx += 1 + dai_cells;
			}
		}
	}
}

static void qcom_disable_thermal_zones_by_prefix(void *blob,
						 const char *part_label,
						 const char *const *prefixes)
{
	int tz_root, tz_off;

restart:
	tz_root = fdt_path_offset(blob, "/thermal-zones");
	if (tz_root < 0)
		return;

	fdt_for_each_subnode(tz_off, blob, tz_root) {
		const char *tz_name = fdt_get_name(blob, tz_off, NULL);
		const char *st = fdt_getprop(blob, tz_off, "status", NULL);
		int k;

		if (!tz_name || (st && !strcmp(st, "disabled")))
			continue;
		for (k = 0; prefixes[k]; k++) {
			if (!strncmp(tz_name, prefixes[k], strlen(prefixes[k]))) {
				log_info("Disabling fused-off %s thermal zone '%s'\n",
					 part_label, tz_name);
				if (!fdt_status_disabled(blob, tz_off))
					goto restart;
				break;
			}
		}
	}
}

/*
 * Remove thermal-zone cooling-maps subnodes whose cooling-device phandle targets
 * a disabled CPU or harvested subsystem (e.g. GPU/NPU), preventing dangling
 * cooling-device errors in Linux thermal_of.
 */
static void qcom_prune_disabled_thermal_cooling_maps(void *blob)
{
	int tz_root, tz_off, cmaps_off, map_off;

restart_tz:
	tz_root = fdt_path_offset(blob, "/thermal-zones");
	if (tz_root < 0)
		return;

	fdt_for_each_subnode(tz_off, blob, tz_root) {
		const char *st = fdt_getprop(blob, tz_off, "status", NULL);
		bool has_maps = false;

		if (st && !strcmp(st, "disabled"))
			continue;
		cmaps_off = fdt_subnode_offset(blob, tz_off, "cooling-maps");
		if (cmaps_off < 0)
			continue;

		fdt_for_each_subnode(map_off, blob, cmaps_off) {
			const fdt32_t *cdev;
			int clen = 0, target_off;

			cdev = fdt_getprop(blob, map_off, "cooling-device", &clen);
			if (!cdev || clen < (int)sizeof(fdt32_t)) {
				has_maps = true;
				continue;
			}

			target_off = fdt_node_offset_by_phandle(blob,
								fdt32_to_cpu(cdev[0]));
			if (target_off < 0 ||
			    qcom_fdt_node_effective_disabled(blob, target_off)) {
				log_info("Pruning thermal cooling-map '%s/%s' (cooling-device disabled)\n",
					 fdt_get_name(blob, tz_off, NULL),
					 fdt_get_name(blob, map_off, NULL));
				if (!fdt_del_node(blob, map_off))
					goto restart_tz;
			} else {
				has_maps = true;
			}
		}

		if (!has_maps && !fdt_del_node(blob, cmaps_off))
			goto restart_tz;
	}
}

static void qcom_of_fixup_subset_parts(void *blob, const struct socinfo *info,
				       size_t item_size)
{
	static const char *const gpu_compats[] = {
		"qcom,adreno", "-gpucc", NULL,
	};
	static const char *const gpu_tz_prefixes[] = {
		"gpuss-", "gpu-", "gpu0", "gpu1", NULL,
	};
	static const char *const video_compats[] = {
		"-iris", "-venus", "-videocc", NULL,
	};
	static const char *const video_tz_prefixes[] = {
		"video-", "video0", "video1", NULL,
	};
	static const char *const cam_compats[] = {
		"-camss", "-camcc", "-cci", "lontium,lt6911", NULL,
	};
	static const char *const cam_tz_prefixes[] = {
		"camera", NULL,
	};
	static const char *const disp_compats[] = {
		"-mdss", "-dispcc", "lontium,lt9611", NULL,
	};
	static const char *const disp_tz_prefixes[] = {
		"mdss", "disp", NULL,
	};
	static const char *const audio_compats[] = {
		"-adsp-pas", "-lpass", "-sndcard", "qcom,wcd938", NULL,
	};
	static const char *const modem_compats[] = {
		"-mpss-pas", "-mss-pil", NULL,
	};
	static const char *const modem_tz_prefixes[] = {
		"modem", "mss", NULL,
	};
	static const char *const wlan_compats[] = {
		"pci17cb,110", "-wpss-pas", "qcom,wcn7850", "qcom,wcn6855", NULL,
	};
	static const char *const wlan_tz_prefixes[] = {
		"wlan", "wpss", NULL,
	};
	static const char *const cdsp_compats[] = {
		"-cdsp-pas", "-nsp", NULL,
	};
	static const char *const cdsp_tz_prefixes[] = {
		"cdsp", "nsp", NULL,
	};
	static const char *const sensors_compats[] = {
		"-slpi-pas", NULL,
	};
	static const char *const spss_compats[] = {
		"-spss", NULL,
	};
	static const char *const eva_compats[] = {
		"-eva", "-cvp", NULL,
	};
	u32 soc_id = le32_to_cpu(info->id) & 0xffff;
	u32 nparts = le32_to_cpu(info->num_subset_parts);
	u32 pt_off = le32_to_cpu(info->nsubset_parts_array_offset);
	u32 defect_mask = 0;
	u32 p;

	/* Headless Kalama/KalamaP compute-only SoC IDs omit MDSS/Display silicon */
	if (soc_id == 600 || soc_id == 601)
		defect_mask |= BIT(SOCINFO_PART_DISPLAY);

	if (nparts && nparts <= 32 &&
	    pt_off >= offsetof(struct socinfo, nmodem_supported) &&
	    (size_t)pt_off + (size_t)nparts * sizeof(u32) <= item_size) {
		for (p = 1; p < nparts; p++) {
			u32 defective = get_unaligned_le32((const u8 *)info +
							   pt_off + p * sizeof(u32));

			if (defective)
				defect_mask |= BIT(p);
		}
	}

	if (!defect_mask)
		return;

	for (p = 1; p < 32; p++) {
		if (!(defect_mask & BIT(p)))
			continue;

		switch (p) {
		case SOCINFO_PART_GPU:
			qcom_disable_nodes_by_compat_substr(blob, "GPU", gpu_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "GPU", gpu_tz_prefixes);
			break;
		case SOCINFO_PART_VIDEO:
			qcom_disable_nodes_by_compat_substr(blob, "VIDEO", video_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "VIDEO", video_tz_prefixes);
			break;
		case SOCINFO_PART_CAMERA:
			qcom_disable_nodes_by_compat_substr(blob, "CAMERA", cam_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "CAMERA", cam_tz_prefixes);
			break;
		case SOCINFO_PART_DISPLAY:
		case SOCINFO_PART_DISPLAY1:
			qcom_disable_nodes_by_compat_substr(blob, "DISPLAY", disp_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "DISPLAY", disp_tz_prefixes);
			break;
		case SOCINFO_PART_AUDIO:
			qcom_disable_nodes_by_compat_substr(blob, "AUDIO", audio_compats);
			break;
		case SOCINFO_PART_MODEM:
			qcom_disable_nodes_by_compat_substr(blob, "MODEM", modem_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "MODEM", modem_tz_prefixes);
			break;
		case SOCINFO_PART_WLAN:
			qcom_disable_nodes_by_compat_substr(blob, "WLAN", wlan_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "WLAN", wlan_tz_prefixes);
			break;
		case SOCINFO_PART_COMP:
		case SOCINFO_PART_NPU:
		case SOCINFO_PART_COMP1:
		case SOCINFO_PART_NSP:
			qcom_disable_nodes_by_compat_substr(blob, "CDSP/NSP", cdsp_compats);
			qcom_disable_thermal_zones_by_prefix(blob, "CDSP/NSP", cdsp_tz_prefixes);
			break;
		case SOCINFO_PART_SENSORS:
			qcom_disable_nodes_by_compat_substr(blob, "SENSORS", sensors_compats);
			break;
		case SOCINFO_PART_SPSS:
			qcom_disable_nodes_by_compat_substr(blob, "SPSS", spss_compats);
			break;
		case SOCINFO_PART_EVA:
			qcom_disable_nodes_by_compat_substr(blob, "EVA", eva_compats);
			break;
		default:
			break;
		}
	}

	if (defect_mask & (BIT(SOCINFO_PART_DISPLAY) | BIT(SOCINFO_PART_DISPLAY1)))
		qcom_prune_disabled_sound_dai_links(blob);
	qcom_prune_disabled_thermal_cooling_maps(blob);
}

/*
 * Disable fused-off CPU cores and harvested SoC subsystems in the target kernel
 * FDT according to Qualcomm SMEM socinfo (SMEM_HW_SW_BUILD_ID v14+) Partial Goods
 * masks populated by XBL from QFPROM fuses.
 */
static void qcom_of_fixup_partial_goods(void *blob)
{
	const struct socinfo *info;
	size_t item_size = 0;
	u32 fmt, num_clusters, cluster_off;
	bool has_defective_cpus = false;
	bool dynamiq = true;
	u64 boot_mpidr = 0;
	int cpus_off, cpu_off, addr_cells;
	u32 dis_phandles[32];
	char dis_names[32][16];
	int dis_cnt = 0;
	u32 c;

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_HW_SW_BUILD_ID, &item_size);
	if (IS_ERR_OR_NULL(info) ||
	    item_size < offsetof(struct socinfo, nmodem_supported))
		return;

	fmt = le32_to_cpu(info->fmt);
	if (SOCINFO_MAJOR(fmt) != 0 || SOCINFO_MINOR(fmt) < 14)
		return;

	qcom_of_fixup_subset_parts(blob, info, item_size);

	num_clusters = le32_to_cpu(info->num_clusters);
	cluster_off = le32_to_cpu(info->ncluster_array_offset);
	if (!num_clusters || num_clusters > 16 ||
	    cluster_off < offsetof(struct socinfo, nmodem_supported) ||
	    (size_t)cluster_off + (size_t)num_clusters * sizeof(u32) > item_size)
		return;

	for (c = 0; c < num_clusters; c++) {
		u32 mask = get_unaligned_le32((const u8 *)info + cluster_off + c * sizeof(u32));

		if (mask) {
			has_defective_cpus = true;
			break;
		}
	}
	if (!has_defective_cpus)
		return;

	asm volatile("mrs %0, mpidr_el1" : "=r"(boot_mpidr));
	boot_mpidr &= 0xffffffULL;

	cpus_off = fdt_path_offset(blob, "/cpus");
	if (cpus_off < 0)
		return;

	addr_cells = fdt_address_cells(blob, cpus_off);
	if (addr_cells != 1 && addr_cells != 2)
		return;

	/* Detect ARMv8.2+ DynamIQ (Aff2=cluster, Aff1=core, Aff0=0) vs legacy Aff1/Aff0 */
	if (num_clusters > 1) {
		fdt_for_each_subnode(cpu_off, blob, cpus_off) {
			const char *dtype = fdt_getprop(blob, cpu_off, "device_type", NULL);
			u64 mpidr;

			if (!dtype || strcmp(dtype, "cpu"))
				continue;
			if (!qcom_fdt_read_cpu_mpidr(blob, cpu_off, addr_cells, &mpidr) &&
			    (mpidr & 0xffULL) != 0) {
				dynamiq = false;
				break;
			}
		}
	}

restart_scan:
	cpus_off = fdt_path_offset(blob, "/cpus");
	if (cpus_off < 0)
		return;

	fdt_for_each_subnode(cpu_off, blob, cpus_off) {
		const char *dtype = fdt_getprop(blob, cpu_off, "device_type", NULL);
		const char *st;
		u64 mpidr;
		u32 cluster_idx, core_idx, mask;

		if (!dtype || strcmp(dtype, "cpu"))
			continue;

		st = fdt_getprop(blob, cpu_off, "status", NULL);
		if (st && (!strcmp(st, "disabled") || !strncmp(st, "fail", 4)))
			continue;

		if (qcom_fdt_read_cpu_mpidr(blob, cpu_off, addr_cells, &mpidr))
			continue;
		if (mpidr == boot_mpidr)
			continue;

		if (dynamiq) {
			cluster_idx = (mpidr >> 16) & 0xff;
			core_idx = (mpidr >> 8) & 0xff;
		} else {
			cluster_idx = (mpidr >> 8) & 0xff;
			core_idx = mpidr & 0xff;
		}

		if (cluster_idx >= num_clusters || core_idx >= 32)
			continue;

		mask = get_unaligned_le32((const u8 *)info + cluster_off +
					  cluster_idx * sizeof(u32));
		if (mask & BIT(core_idx)) {
			u32 ph = fdt_get_phandle(blob, cpu_off);
			char cpu_name[32];

			strlcpy(cpu_name, fdt_get_name(blob, cpu_off, NULL) ?: "",
				sizeof(cpu_name));
			if (dis_cnt < (int)ARRAY_SIZE(dis_phandles)) {
				dis_phandles[dis_cnt] = ph;
				snprintf(dis_names[dis_cnt], sizeof(dis_names[0]),
					 "cpu%u", core_idx);
				dis_cnt++;
			}
			log_info("Disabling fused-off CPU %s (MPIDR %#llx, cluster %u core %u)\n",
				 cpu_name, mpidr, cluster_idx, core_idx);
			/*
			 * IEEE 1275 / Linux of_get_next_cpu_node() treats status="disabled"
			 * on /cpus/cpu@* as hotplug-capable and only skips status="fail".
			 * Mark defective Partial Goods cores "fail" so Linux assigns
			 * contiguous logical CPU IDs without sparse cpu_possible_mask holes.
			 */
			if (!fdt_setprop_string(blob, cpu_off, "status", "fail"))
				goto restart_scan;
		}
	}

	qcom_prune_disabled_cpu_topology(blob, dis_phandles, dis_cnt, dis_names);
	qcom_prune_disabled_thermal_cooling_maps(blob);
}

static bool qcom_fdt_read_reg64(const void *blob, int node_off, int addr_cells,
				int size_cells, u64 *base, u64 *size)
{
	const fdt32_t *reg;
	int len = 0;

	reg = fdt_getprop(blob, node_off, "reg", &len);
	if (!reg || len < (addr_cells + size_cells) * (int)sizeof(fdt32_t))
		return false;

	if (addr_cells == 2)
		*base = ((u64)fdt32_to_cpu(reg[0]) << 32) | fdt32_to_cpu(reg[1]);
	else if (addr_cells == 1)
		*base = fdt32_to_cpu(reg[0]);
	else
		return false;

	if (size_cells == 2)
		*size = ((u64)fdt32_to_cpu(reg[addr_cells]) << 32) |
			fdt32_to_cpu(reg[addr_cells + 1]);
	else if (size_cells == 1)
		*size = fdt32_to_cpu(reg[addr_cells]);
	else
		return false;

	return *size > 0;
}

static bool qcom_range_in_usable_dram(u64 base, u64 size)
{
	int i;

	if (!size || base + size < base)
		return false;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		u64 bstart = gd->dram[i].start;
		u64 bsize = gd->dram[i].size;

		if (!bsize)
			continue;
		if (base >= bstart && (base + size) <= (bstart + bsize))
			return true;
	}
	return false;
}

static bool qcom_range_overlaps_rsvmem(const void *blob, int rsv_parent,
				       int skip_off, int ac, int sc,
				       u64 base, u64 size)
{
	int sub;

	fdt_for_each_subnode(sub, blob, rsv_parent) {
		u64 rbase, rsize;

		if (sub == skip_off)
			continue;
		if (!qcom_fdt_read_reg64(blob, sub, ac, sc, &rbase, &rsize))
			continue;
		if (base < (rbase + rsize) && rbase < (base + size))
			return true;
	}
	return false;
}

/*
 * Verify /reserved-memory/ramoops* lies inside a valid SMEM usable DRAM bank.
 * If a smaller-RAM SKU does not populate the static DT ramoops address, relocate
 * ramoops to a safe non-overlapping 2 MiB-aligned usable DRAM region or disable it.
 */
static void qcom_of_fixup_ramoops(void *blob)
{
	int rsv_parent, sub, ac, sc;

	rsv_parent = fdt_path_offset(blob, "/reserved-memory");
	if (rsv_parent < 0)
		return;

	ac = fdt_address_cells(blob, rsv_parent);
	sc = fdt_size_cells(blob, rsv_parent);
	if ((ac != 1 && ac != 2) || (sc != 1 && sc != 2))
		return;

	fdt_for_each_subnode(sub, blob, rsv_parent) {
		const char *compat = fdt_getprop(blob, sub, "compatible", NULL);
		u64 base = 0, size = 0, new_base = 0;
		bool relocated = false;
		int b;

		if (!compat || strcmp(compat, "ramoops"))
			continue;
		if (!qcom_fdt_read_reg64(blob, sub, ac, sc, &base, &size))
			continue;
		if (qcom_range_in_usable_dram(base, size) &&
		    !qcom_range_overlaps_rsvmem(blob, rsv_parent, sub, ac, sc, base, size))
			continue;

		for (b = CONFIG_NR_DRAM_BANKS - 1; b >= 0 && !relocated; b--) {
			u64 bstart = gd->dram[b].start;
			u64 bend = bstart + gd->dram[b].size;
			u64 cand;

			if (!gd->dram[b].size || bend <= bstart + size + SZ_64M)
				continue;
			if (ac == 1 && bstart >= (1ULL << 32))
				continue;
			if (ac == 1 && bend > (1ULL << 32))
				bend = 1ULL << 32;

			cand = ALIGN_DOWN(bend - SZ_64M - size, SZ_2M);
			while (cand >= bstart + SZ_16M) {
				if (!qcom_range_overlaps_rsvmem(blob, rsv_parent,
								sub, ac, sc,
								cand, size)) {
					new_base = cand;
					relocated = true;
					break;
				}
				if (cand < bstart + SZ_2M)
					break;
				cand -= SZ_2M;
			}
		}

		if (relocated) {
			fdt32_t cells[4];
			int n = 0;

			if (ac == 2)
				cells[n++] = cpu_to_fdt32((u32)(new_base >> 32));
			cells[n++] = cpu_to_fdt32((u32)new_base);
			if (sc == 2)
				cells[n++] = cpu_to_fdt32((u32)(size >> 32));
			cells[n++] = cpu_to_fdt32((u32)size);

			log_warning("Relocating out-of-range ramoops %#llx -> %#llx (size %#llx)\n",
				    base, new_base, size);
			fdt_setprop(blob, sub, "reg", cells, n * sizeof(fdt32_t));
		} else {
			log_warning("Disabling out-of-range ramoops at %#llx\n", base);
			fdt_status_disabled(blob, sub);
		}
		break;
	}
}

static void qcom_of_fixup_factory_and_ddr(void *blob)
{
	static const char *const tc956x_compats[] = { "pci1179,0220", NULL };
	static const char *const wifi_compats[] = {
		"pci17cb,1107", "pci17cb,1103", NULL,
	};
	static const char *const bt_compats[] = {
		"qcom,wcn7850-bt", "qcom,wcn6855-bt", NULL,
	};
	const struct qcom_factory_info *fi = qcom_get_factory_info();
	struct qcom_ddr_info ddr;
	int off, chosen;

	if (fi && fi->initialized) {
		u8 bt_le[6] = {
			fi->bt_mac[5], fi->bt_mac[4], fi->bt_mac[3],
			fi->bt_mac[2], fi->bt_mac[1], fi->bt_mac[0],
		};

		for (off = fdt_next_node(blob, -1, NULL);
		     off >= 0;
		     off = fdt_next_node(blob, off, NULL)) {
			const char *nname = fdt_get_name(blob, off, NULL);

			if (qcom_node_matches_compat_substr(blob, off, tc956x_compats)) {
				const u8 *mac = (nname && strstr(nname, "@0,1")) ?
						fi->lan1_mac : fi->lan_mac;

				fdt_setprop(blob, off, "local-mac-address", mac, 6);
			} else if (qcom_node_matches_compat_substr(blob, off, wifi_compats)) {
				fdt_setprop(blob, off, "local-mac-address",
					    fi->wifi_mac, 6);
			} else if (qcom_node_matches_compat_substr(blob, off, bt_compats)) {
				fdt_setprop(blob, off, "local-bd-address", bt_le, 6);
			}
		}
	}

	chosen = fdt_find_or_add_subnode(blob, 0, "chosen");
	if (chosen < 0)
		return;

	if (fi && fi->board_sn[0])
		fdt_setprop_string(blob, chosen, "qcom,board-serial", fi->board_sn);
	if (fi && fi->phone_sn[0])
		fdt_setprop_string(blob, chosen, "qcom,device-serial", fi->phone_sn);
	if (fi && fi->soc_id) {
		fdt32_t msm_cells[2] = {
			cpu_to_fdt32(fi->soc_id),
			cpu_to_fdt32(fi->soc_ver),
		};
		fdt32_t brd_cells[2] = {
			cpu_to_fdt32(fi->board_id),
			cpu_to_fdt32(fi->board_subtype),
		};

		fdt_setprop(blob, chosen, "qcom,msm-id", msm_cells, sizeof(msm_cells));
		fdt_setprop(blob, chosen, "qcom,board-id", brd_cells, sizeof(brd_cells));
	}
	if (fi && fi->board_variant[0])
		fdt_setprop_string(blob, chosen, "qcom,board-variant",
				   fi->board_variant);
	if (fi && fi->applied_dtb[0])
		fdt_setprop_string(blob, chosen, "qcom,applied-dtb",
				   fi->applied_dtb);
	if (fi && fi->applied_dtbo[0])
		fdt_setprop_string(blob, chosen, "qcom,applied-dtbo",
				   fi->applied_dtbo);

	if (!qcom_parse_smem_ddr_info(&ddr) && ddr.valid) {
		if (ddr.type_name)
			fdt_setprop_string(blob, chosen, "qcom,ddr-type",
					   ddr.type_name);
		if (ddr.num_channels)
			fdt_setprop_u32(blob, chosen, "qcom,ddr-channels",
					ddr.num_channels);
		if (ddr.max_freq_khz)
			fdt_setprop_u32(blob, chosen, "qcom,ddr-max-freq-khz",
					ddr.max_freq_khz);
		if (ddr.speed_mts)
			fdt_setprop_u32(blob, chosen, "qcom,ddr-speed-mts",
					ddr.speed_mts);
		if (ddr.total_bytes)
			fdt_setprop_u64(blob, chosen, "qcom,ddr-total-bytes",
					ddr.total_bytes);
		if (ddr.manufacturer_id)
			fdt_setprop_u32(blob, chosen, "qcom,ddr-manufacturer-id",
					ddr.manufacturer_id);
	}
}

static void qcom_of_fixup_bootargs(void *blob)
{
	const struct qcom_factory_info *fi = qcom_get_factory_info();
	const char *slot_suffix = (fi && fi->slot_suffix[0]) ?
				  fi->slot_suffix : env_get("slot_suffix");
	const char *orig;
	char new_args[1536];
	size_t w = 0;
	int chosen, len = 0;
	const char *p;

	if (!slot_suffix || !slot_suffix[0])
		slot_suffix = "_a";

	chosen = fdt_path_offset(blob, "/chosen");
	if (chosen < 0)
		return;

	orig = fdt_getprop(blob, chosen, "bootargs", &len);
	if (!orig || len <= 1) {
		orig = env_get("bootargs");
		if (!orig || !orig[0])
			return;
	}

	new_args[0] = '\0';
	p = orig;
	while (*p) {
		const char *tok_start;
		size_t tok_len;
		bool in_quote = false;
		char tok[256];

		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;

		tok_start = p;
		while (*p && (in_quote || (*p != ' ' && *p != '\t'))) {
			if (*p == '"')
				in_quote = !in_quote;
			p++;
		}
		tok_len = (size_t)(p - tok_start);
		if (tok_len >= sizeof(tok))
			tok_len = sizeof(tok) - 1;
		memcpy(tok, tok_start, tok_len);
		tok[tok_len] = '\0';

		if (!strncmp(tok, "androidboot.slot_suffix=", 24) ||
		    !strncmp(tok, "systemd.setenv=SLOT_SUFFIX=", 27) ||
		    !strncmp(tok, "systemd.setenv=\"SLOT_SUFFIX=", 28))
			continue;

		if (fi && fi->root_partuuid[0] &&
		    (!strcmp(tok, "root=/dev/sda4") ||
		     !strcmp(tok, "root=/dev/sda9") ||
		     !strcmp(tok, "root=PARTLABEL=system") ||
		     !strcmp(tok, "root=PARTLABEL=rootfs"))) {
			w += snprintf(new_args + w, sizeof(new_args) - w,
				      "%sroot=PARTUUID=%s",
				      w ? " " : "", fi->root_partuuid);
			continue;
		}

		if (w + tok_len + 2 < sizeof(new_args)) {
			if (w)
				new_args[w++] = ' ';
			memcpy(new_args + w, tok, tok_len);
			w += tok_len;
			new_args[w] = '\0';
		}
	}

	snprintf(new_args + w, sizeof(new_args) - w,
		 "%sandroidboot.slot_suffix=%s systemd.setenv=SLOT_SUFFIX=%s",
		 w ? " " : "", slot_suffix, slot_suffix);
	fdt_setprop_string(blob, chosen, "bootargs", new_args);
	env_set("bootargs", new_args);
}

int __weak ft_board_setup(void __maybe_unused *blob, struct bd_info __maybe_unused *bd)
{
	struct device_node *uboot_parent_np, *uboot_node_np;
	int kernel_parent, ret;
	const char *name;
	const void *prop;
	int proplen;

	qcom_apply_board_overlays(blob);
	qcom_of_fixup_partial_goods(blob);
	qcom_of_fixup_ramoops(blob);
	qcom_of_fixup_factory_and_ddr(blob);
	qcom_of_fixup_bootargs(blob);

	/* Only apply fixup for QCS615, QCS6490, and QCS8300 platforms */
	if (!of_device_is_compatible(gd->of_root, "qcom,talos-evk", NULL, NULL) &&
	    !of_device_is_compatible(gd->of_root, "qcom,qcs615", NULL, NULL) &&
	    !of_device_is_compatible(gd->of_root, "qcom,qcs6490-rb3gen2", NULL, NULL) &&
	    !of_device_is_compatible(gd->of_root, "qcom,qcm6490", NULL, NULL) &&
	    !of_device_is_compatible(gd->of_root, "qcom,qcs8300", NULL, NULL)) {
		return 0;
	}

	/* Get U-Boot's reserved-memory node */
	uboot_parent_np = of_find_node_by_path("/reserved-memory");
	if (!uboot_parent_np)
		return 0;

	/* Find kernel's reserved-memory node */
	kernel_parent = fdt_path_offset(blob, "/reserved-memory");
	if (kernel_parent < 0) {
		debug("No reserved-memory node in kernel DT, skipping fixup\n");
		return 0;
	}

	/* Iterate through U-Boot's reserved-memory subnodes */
	for (uboot_node_np = uboot_parent_np->child; uboot_node_np; uboot_node_np = uboot_node_np->sibling) {
		name = uboot_node_np->name;
		if (!name) {
			log_warning("Failed to get name for reserved-memory subnode\n");
			continue;
		}

		/* Check if this node already exists in kernel DT by name */
		if (fdt_subnode_offset(blob, kernel_parent, name) >= 0) {
			debug("Reserved region '%s' already exists in kernel DT, skipping\n", name);
			continue;
		}

		/* Get the reg property */
		prop = of_get_property(uboot_node_np, "reg", &proplen);
		if (!prop || proplen <= 0) {
			log_warning("Reserved region '%s' has no valid reg property, skipping\n", name);
			continue;
		}

		/* Add this node to kernel DT */
		int new_node = fdt_add_subnode(blob, kernel_parent, name);

		if (new_node < 0) {
			log_err("Failed to add reserved region '%s': %d\n", name, new_node);
			continue;
		}

		/* Copy the reg property */
		ret = fdt_setprop(blob, new_node, "reg", prop, proplen);
		if (ret < 0) {
			log_err("Failed to set reg property for '%s': %d\n", name, ret);
			continue;
		}

		/* Copy no-map property if it exists */
		if (of_get_property(uboot_node_np, "no-map", NULL)) {
			ret = fdt_setprop_empty(blob, new_node, "no-map");
			if (ret < 0)
				log_warning("Failed to set no-map for '%s': %d\n", name, ret);
		}

		/* Copy compatible property if it exists */
		prop = of_get_property(uboot_node_np, "compatible", &proplen);
		if (prop && proplen > 0) {
			ret = fdt_setprop(blob, new_node, "compatible", prop, proplen);
			if (ret < 0)
				log_warning("Failed to set compatible for '%s': %d\n", name, ret);
		}

		debug("Added reserved region '%s' to kernel DT\n", name);
	}

	return 0;
}
