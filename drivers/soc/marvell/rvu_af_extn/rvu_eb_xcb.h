/* SPDX-License-Identifier: GPL-2.0 */
/* Marvell CN20K XCB — RVU AF extension (PCI device; see rvu_eb_xcb.c) */

#ifndef RVU_EB_XCB_H
#define RVU_EB_XCB_H

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>

struct dentry;

#define NUM_X2P2X			GENMASK_ULL(19, 16)
#define NUM_NCB				GENMASK_ULL(23, 20)
#define XCB_INT_VEC_IP			20 /* TODO */
#define XCBX_LINK_LMAC_RANGE_MASK	GENMASK_ULL(19, 16)
#define XCBX_LINK_LMAC_BASE_MASK	GENMASK_ULL(11, 0)
#define MAX_EPFX			16

#define XCBX_AF_CONST(a)			(0x1000ull | (u64)(a) << 32)
#define XCBX_X2P2X_CFG(a)			(0x6000ull | (u64)(a) << 32)
#define XCBX_X2P2X_CAL_STS_B(a)			(0x6008ull | (u64)(a) << 32)
#define XCBX_X2P2X_CHNL_BLK_ID_CFGX(a, b)	(0x6020ull | (u64)(a) << 32 | (u64)(b) << 3)
#define XCBX_X2P2X_LINK_PRI_CFG(a)		(0x6030ull | (u64)(a) << 32)
#define XCBX_X2P2X_LINK_CFGX(a, b)		(0x6080ull | (u64)(a) << 32 | (u64)(b) << 3)
#define XCBX_X2P2X_LINK_STSX(a, b)		(0x6180ull | (u64)(a) << 32 | (u64)(b) << 3)
#define XCBX_X2P2X_CRD_STSX(a, b)		(0x6200ull | (u64)(a) << 32 | (u64)(b) << 3)
#define XCBX_X2P2X_BP_DROP_STSX(a, b)		(0x6220ull | (u64)(a) << 32 | (u64)(b) << 3)
#define XCBX_X2P2X_LINKX_WRR_CFG(a, b)		(0x6100ull | (u64)(a) << 32 | (u64)(b) << 3)

enum xcb_devtype {
	CC_XCB,
	BPHY_XCB,
};

struct xcb_hwinfo {
	u8 xcb_x2p_intf;
	u8 xcb_devtype;
	u8 xcb_lmac_cnt;
	unsigned long	lmac_bmap; /* bitmap of enabled xcb lmac */
	u16 ip_vec;
	u8 total_pfs;
};

struct xcb_pfvf {
	u64 intr_mask;  /* Enabled Interrupt mask */
};

struct xcb {
	void __iomem		*reg_base;
	struct pci_dev		*pdev;
	struct device		*dev;
	struct xcb_hwinfo	*hw;
	u8			xcb_id;
	struct list_head	xcb_list;
	/* Lock for xcb stats */
	struct mutex		stats_lock;
	struct xcb_pfvf		*pf;
	u16			num_vec;
	void			*rvu;
	int			irq;
	char			irq_name[32];
	spinlock_t		lock;		/* protects xcb state */
	bool			initialized;
	struct dentry		*dbgfs_root;	/* debugfs root for this xcb */
};

extern struct pci_driver xcb_driver;

int xcb_eb_pci_register(void);
void xcb_eb_pci_unregister(void);

static inline void xcb_reg_write(struct xcb *xcb, u64 offset, u64 val)
{
	writeq(val, xcb->reg_base + offset);
}

static inline u64 xcb_reg_read(struct xcb *xcb, u64 offset)
{
	return readq(xcb->reg_base + offset);
}

#endif /* RVU_EB_XCB_H */
