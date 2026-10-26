/* SPDX-License-Identifier: GPL-2.0
 * PCIe PTM (Precision Time Management) EP driver
 *
 * Copyright (c) 2023 Marvell.
 */
#ifndef __PTM_EP_H__
#define __PTM_EP_H__

/*
 * This register only supported on cn10k.
 * The documentation for this register is not clear, and the current
 * implementation works for 0x418, and should work for all multiple
 * of 8 addresses.  It has not been tested for multiple of 4 addresses,
 * nor for addresses with bit 16 set.
 */
#define PEMX_PFX_CSX_PFCFGX(pem, pf, offset)      ((0x8e0000008000 | (u64)pem << 36 \
						| pf << 18 \
						| ((offset >> 16) & 1) << 16 \
						| (offset >> 3) << 3) \
						+ (((offset >> 2) & 1) << 2))

/*
 * cn20k: PEM config space window is at (pem << 32) instead of (pem << 36).
 * Offsets taken from ptp_octeon_ptm.c (PEM base + offset).
 */
#define PEMX_PFX_CSX_PFCFGX_CN20K(pem, pf, offset)  ((0xC28000008000 | (u64)(pem) << 32 \
						| (pf) << 18 \
						| (((offset) >> 16) & 1) << 16 \
						| ((offset) >> 3) << 3) \
						+ ((((offset) >> 2) & 1) << 2))

#define PEMX_CFG_WR(a)			(0x8E0000000018ull | (u64)a << 36)
#define PEMX_CFG_RD(a)			(0x8E0000000020ull | (u64)a << 36)
#define PEMX_CFG_WR_PF			18

/* Config space registers   */
#define PCIEEPX_PTM_REQ_STAT		(cn20k ? 0x48c : (cn10k ? 0x3a8 : 0x474))
#define PCIEEPX_PTM_REQ_T4L		(cn20k ? 0x4a8 : (cn10k ? 0x3c4 : 0x490))
#define PCIEEPX_PTM_REQ_T4M		(cn20k ? 0x4ac : (cn10k ? 0x3c8 : 0x494))


/* Octeon CSRs   */
/*
 * cn20k: PEM(n) PF_BAR0 is at a fixed address (PEM_BAR_E):
 * 0xC28000000000 + 0x100000000 * n.  PEM0 is used here.
 */
#define PEM_CN20K_BASE(pem)		(0xC28000000000ULL + 0x100000000ULL * (pem))
#define PEMX_PTM_CTL			(cn20k ? PEM_CN20K_BASE(0) + 0x98ULL : 0x8e0000000098ULL)
#define PEMX_PTM_CTL_CAP		(1ULL << 10)
#define PEMX_PTM_LCL_TIME		(cn20k ? PEM_CN20K_BASE(0) + 0xa0ULL : 0x8e00000000a0ULL) /* PTM time */
#define PEMX_PTM_MAS_TIME		(cn20k ? PEM_CN20K_BASE(0) + 0xa8ULL : 0x8e00000000a8ULL) /* PTP time */

static u32 read_pcie_config32(int ep_pem, int cfg_addr);
static void npu_csr_write(u64 csr_addr, uint64_t val);
static uint64_t npu_csr_read(u64 csr_addr);

#endif
