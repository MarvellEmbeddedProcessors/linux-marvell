// SPDX-License-Identifier: GPL-2.0
/* Marvell RVU Admin Function driver
 *
 * Copyright (C) 2025 Marvell.
 *
 */
#include <linux/bitfield.h>

#include "../rvu.h"
#include "api.h"

u8 cgx_idx_on_cplt(struct rvu *rvu, u8 cplt_cgx_base)
{
	return ((cplt_cgx_base - 1) % rvu->fwdata->num_rpm_in_chiplet);
}

bool is_pf_cgxcpltmapped(struct rvu *rvu, u8 pf)
{
	if (!is_cnf20ka(rvu->pdev))
		return false;

	/* 16 chiplet LMAC PFs + 2 RFOH PFs */
	return (pf >= PF_CPLTMAP_BASE && pf < (PF_CPLTMAP_BASE + 18));
}

bool is_pf_cpltmapped(struct rvu *rvu, u8 pf)
{
	/* CNF20ka BPHY RPM is managed by ODP application
	 * PTP is supported by this BPHY RPM
	 */
	return (is_cnf20ka(rvu->pdev) && is_pf_cgxcpltmapped(rvu, pf));
}

bool cnf20ka_assign_nix_link(struct rvu *rvu, int blkaddr, struct rvu_hwinfo *hw,
			     int link, u8 comp_lmacs,
			     u16 *start, int *lmac, u8 *cplt_cgx_base,
			     u8 *cgx_lmac_map, u64 *cfg)
{
	int node;
	unsigned long lmac_bmap;
	bool found;
	bool do_break = false;

	if (link == comp_lmacs) {
		*start = BIT_ULL(11);
	} else if ((link == (cplt_lmac_cnt(rvu, 1) + comp_lmacs + 1)) &&
		   rvu->fwdata->csr_rpmx_cmr_num_lmacs[2][0]) {
		/* +1 for chiplet 1 RFOH link */
		*start = BIT_ULL(11) | BIT_ULL(9);
	}
	found = false;
	for (; *lmac < comp_lmacs && !found; (*lmac)++) {
		lmac_bmap = get_active_cplt_lmac(rvu, *cplt_cgx_base, NULL, &node);
		for_each_set_bit_wrap(*lmac, &lmac_bmap,
				      rvu->hw->lmac_per_cgx,
				      *lmac) {
			*cgx_lmac_map =
				cgxlmac_id_to_bmap(*cplt_cgx_base, *lmac);
			found = true;
			*start |=
				cgx_idx_on_cplt(rvu, *cplt_cgx_base) << 7;
			break;
		}
		if (*lmac >= hw->lmac_per_cgx - 1) {
			*lmac = -1;
			if (*cplt_cgx_base < U8_MAX)
				(*cplt_cgx_base)++;
		}
	}
	*cfg |= FIELD_PREP(GENMASK_ULL(21, 20), 2);
	*cfg |= FIELD_PREP(GENMASK_ULL(26, 25), 2);
	/* For cnf20k, NIX LINKS are mapped to XCB0/1 LMACs in
	 * case of 1st chiplet, for 2nd chiplet XCB2/3 are
	 * used.
	 * Single chiplet case:
	 *  XCB0_LMAC0--> XCB0_LMAC11 mapped to 4-15 NIX links.
	 * Two chiplet case:
	 *  XCB0_LMAC0--> XCB0_LMAC7 mapped to 4-11 NIX links.
	 *  XCB2_LMAC0--> XCB2_LMAC7 mapped to 12-19 NIX links.
	 */
	if (!rvu->fwdata->csr_rpmx_cmr_num_lmacs[2][0] ||
	    (link <= cplt_lmac_cnt(rvu, 1) + comp_lmacs)) {
		*cfg |= FIELD_PREP(GENMASK_ULL(31, 30), 0);
		/* Last link of the chiplet is RFOH, fixed to XCB LMAC 11 */
		if (rvu->fwdata->csr_rpmx_cmr_num_lmacs[2][0] &&
		    link == cplt_lmac_cnt(rvu, 1) + comp_lmacs) {
			*cfg |= FIELD_PREP(GENMASK_ULL(35, 32),
					   CPLT_RFOH1_LMAC);
		} else {
			*cfg |= FIELD_PREP(GENMASK_ULL(35, 32),
					   link - comp_lmacs);
		}
		if (link > cplt_lmac_cnt(rvu, 1) + comp_lmacs)
			do_break = true;
	} else {
		*cfg |= FIELD_PREP(GENMASK_ULL(31, 30), 2);
		/* Chiplet 2: last link is RFOH */
		if (link == cplt_lmac_cnt(rvu, 1) + cplt_lmac_cnt(rvu, 2) +
		    comp_lmacs + 1) {
			*cfg |= FIELD_PREP(GENMASK_ULL(35, 32),
					   CPLT_RFOH1_LMAC);
		} else {
			*cfg |= FIELD_PREP(GENMASK_ULL(35, 32),
					   link %
					   (cplt_lmac_cnt(rvu, 2) +
					    comp_lmacs + 1));
		}
	}

	return do_break;
}
