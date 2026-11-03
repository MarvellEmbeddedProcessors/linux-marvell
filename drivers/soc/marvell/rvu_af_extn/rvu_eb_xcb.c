// SPDX-License-Identifier: GPL-2.0
/*
 * CN20K XCB — RVU AF extension (separate PCI device; init coordinated from RVU AF).
 *
 * Copyright (C) 2026 Marvell.
 */

#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <linux/soc/marvell/silicons.h>

#include "rvu.h"
#include "rvu_eb_xcb.h"

#ifdef CONFIG_DEBUG_FS
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#endif

#define DRV_NAME	"Marvell XCB Driver"

#define PCI_CFG_REG_BAR_NUM	0

#define PCI_DEVID_XCB	0xA037

static const struct pci_device_id xcb_id_table[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_CAVIUM, PCI_DEVID_XCB) },
	{ 0, }
};

static void cn20k_xcb_assign_ids(void);
static LIST_HEAD(xcb_list);

static void cn20k_xcb_assign_ids(void)
{
	struct pci_dev *pdev = NULL;
	struct xcb *tmp_xcb;
	u16 count = 0;

	while ((pdev = pci_get_device(PCI_VENDOR_ID_CAVIUM,
				      PCI_DEVID_XCB, pdev))) {
		list_for_each_entry(tmp_xcb, &xcb_list, xcb_list) {
			if (pci_dev_id(tmp_xcb->pdev) ==
			    pci_dev_id(pdev)) {
				tmp_xcb->xcb_id = count;
				break;
			}
		}
		count++;
		pci_dev_put(pdev);
	}
}

static int xcb_get_blkcnt(void)
{
	struct xcb *xcb;
	int xcb_cnt = 0;

	if (!pci_dev_present(xcb_id_table))
		return 0;

	list_for_each_entry(xcb, &xcb_list, xcb_list) {
		xcb->xcb_id = xcb_cnt;
		xcb_cnt++;
	}

	return xcb_cnt;
}

static struct xcb *xcb_get_pdata(int xcb_id)
{
	struct xcb *xcb_dev;

	list_for_each_entry(xcb_dev, &xcb_list, xcb_list) {
		if (xcb_dev->xcb_id == xcb_id)
			return xcb_dev;
	}
	return NULL;
}

static int xcb_x2p_calibration(struct rvu *rvu, struct xcb *xcb,
			       int node_id, int bphy_xcb_id)
{
	unsigned long timeout = jiffies + usecs_to_jiffies(20000);
	u16 dev_type_bmap = 0;
	int x2p, err = 0;
	u64 val;
	int epf;

	for (epf = 0; epf < MAX_EPFX; epf++) {
		val = rvu_read64(rvu, BLKADDR_DPI0, DPI_AF_EPFX_CFG(epf));
		dev_type_bmap |= (!!(val & BIT_ULL(0))) << epf;
	}

	val = xcb_reg_read(xcb, XCBX_X2P2X_CFG(bphy_xcb_id));
	val |= BIT_ULL(0);
	if (dev_type_bmap != 0xff)
		val |= BIT_ULL(1);
	xcb_reg_write(xcb, XCBX_X2P2X_CFG(bphy_xcb_id), val);

	while (!(xcb_reg_read(xcb, XCBX_X2P2X_CAL_STS_B(bphy_xcb_id))
			      & (val & 0x3) << 16)) {
		if (time_before(jiffies, timeout)) {
			usleep_range(80, 100);
			continue;
		}
		err = -EBUSY;
		dev_err(xcb->dev, "XCB X2P calibration fail, ignoring(ASIM?)\n");
		return 0;
	}

	val = xcb_reg_read(xcb, XCBX_X2P2X_CAL_STS_B(bphy_xcb_id));
	for (x2p = 0; x2p < xcb->hw->xcb_x2p_intf; x2p++) {
		if (val & BIT_ULL(x2p))
			continue;
		err = -EBUSY;
		dev_err(xcb->dev, "XCB:%d x2p=%d didn't respond to X2P calibration\n",
			bphy_xcb_id, x2p);
	}
	xcb_reg_write(xcb, XCBX_X2P2X_CFG(bphy_xcb_id),
		      xcb_reg_read(xcb, XCBX_X2P2X_CFG(bphy_xcb_id)) & ~(0x3));

	return err;
}

static bool rvu_xcb_get_nix_chan(struct rvu *rvu, struct xcb *xcb, u16 *base,
				 int lmac, int bphy_xcb_id, int node_id)
{
	int nix_link, comp_xcb_sel;
	bool found = false;
	u64 cfg;

	(void)xcb;

	/* NIX XCB_SEL uses compute-side numbering: BPHY0 -> 0/1, BPHY1 -> 2/3 */
	if (node_id == 0)
		comp_xcb_sel = bphy_xcb_id;
	else
		comp_xcb_sel = (node_id - 1) * 2 + bphy_xcb_id;

	for (nix_link = 4; nix_link <= rvu->hw->cgx_links; nix_link++) {
		cfg = rvu_read64(rvu, BLKADDR_NIX0,
				 NIX_AF_LINKX_CFG(nix_link));
		if (FIELD_GET(GENMASK_ULL(31, 30), cfg) == comp_xcb_sel &&
		    FIELD_GET(GENMASK_ULL(35, 32), cfg) == lmac) {
			*base = FIELD_GET(XCBX_LINK_LMAC_BASE_MASK, cfg);
			found = true;
			break;
		}
	}

	return found;
}

static int get_bphy_xcb_id(int xcb_id, int *node_id)
{
	int bphy_xcb_id;

	if (xcb_id > 3) {
		bphy_xcb_id = (xcb_id - 4) % 3;
		*node_id = ((xcb_id - 4) / 3) + 1;
	} else {
		*node_id = 0;
		return xcb_id;
	}

	return bphy_xcb_id;
}

static void rvu_cn20k_xcb_set_channel(struct rvu *rvu)
{
	int xcb_id, lmac, bphy_xcb_id, node_id;
	u16 xcb_chan_base;
	struct xcb *xcb;
	u64 cfg;

	for (xcb_id = 0; xcb_id < rvu->xcb_blk_cnt; xcb_id++) {
		xcb = xcb_get_pdata(xcb_id);
		if (!xcb)
			continue;

		bphy_xcb_id = get_bphy_xcb_id(xcb->xcb_id, &node_id);

		/* Secondary BPHY XCBs are owned by firmware, leave them alone */
		if (node_id != 0 && bphy_xcb_id != 0)
			continue;

		for (lmac = 0; lmac < xcb->hw->xcb_lmac_cnt; lmac++) {
			if (!rvu_xcb_get_nix_chan(rvu, xcb, &xcb_chan_base,
						  lmac, bphy_xcb_id, node_id))
				continue;

			/* Instance is selected by the BAR, offset instance must be 0 */
			cfg = xcb_reg_read(xcb,
					   XCBX_X2P2X_LINK_CFGX(0, lmac));
			cfg &= ~(XCBX_LINK_LMAC_BASE_MASK |
				 XCBX_LINK_LMAC_RANGE_MASK);
			cfg |= FIELD_PREP(XCBX_LINK_LMAC_RANGE_MASK, ilog2(16));
			cfg |= FIELD_PREP(XCBX_LINK_LMAC_BASE_MASK,
					  xcb_chan_base);
			xcb_reg_write(xcb, XCBX_X2P2X_LINK_CFGX(0, lmac), cfg);
		}
	}
}

static void xcb_set_hw_capabilities(struct rvu *rvu, struct xcb *xcb)
{
	struct xcb_hwinfo *hw = xcb->hw;
	u64 xcb_const, nix_const3;
	int node_id;
	u8 num_xcb;

	xcb_const = xcb_reg_read(xcb,
				 XCBX_AF_CONST(get_bphy_xcb_id
					       (xcb->xcb_id, &node_id)));

	nix_const3 = rvu_read64(rvu, BLKADDR_NIX0, NIX_AF_CONST3);
	hw->xcb_lmac_cnt = (nix_const3 >> 52) & 0xFULL;
	num_xcb = (nix_const3 >> 48) & 0xFULL;
	hw->xcb_x2p_intf = FIELD_GET(NUM_X2P2X, xcb_const);
	hw->xcb_x2p_intf = 13;
	hw->xcb_devtype = xcb_const & BIT_ULL(0);
	if (xcb->xcb_id > 3)
		hw->xcb_devtype = BPHY_XCB;
	hw->ip_vec = XCB_INT_VEC_IP;
	hw->total_pfs = hw->xcb_devtype ? 3 : num_xcb;
}

#ifdef CONFIG_DEBUG_FS
static atomic_t xcb_dbg_dir_count = ATOMIC_INIT(0);
static struct dentry *xcb_debugfs_parent;

static int xcb_dbg_link_sts_show(struct seq_file *s, void *unused)
{
	struct xcb *xcb = s->private;
	int node_id, bphy_xcb_id, x2p2_link_sts;

	if (!xcb->hw || !xcb->hw->xcb_lmac_cnt) {
		seq_puts(s, "XCB hw not initialized or no LMACs\n");
		return 0;
	}
	bphy_xcb_id = get_bphy_xcb_id(xcb->xcb_id, &node_id);
	seq_printf(s, "xcb_id %u bphy_xcb_id %d (XCBX_X2P2X_LINK_STSX)\n\n",
		   xcb->xcb_id, bphy_xcb_id);
	for (x2p2_link_sts = 0; x2p2_link_sts < xcb->hw->xcb_x2p_intf; x2p2_link_sts++) {
		u64 val = xcb_reg_read(xcb, XCBX_X2P2X_LINK_STSX(bphy_xcb_id, x2p2_link_sts));

		seq_printf(s, "  x2p2_link_sts %d: 0x%016llx\n", x2p2_link_sts, val);
	}
	return 0;
}

static int xcb_dbg_crd_sts_show(struct seq_file *s, void *unused)
{
	struct xcb *xcb = s->private;
	int node_id, bphy_xcb_id, crd_sts;

	if (!xcb->hw || !xcb->hw->xcb_lmac_cnt) {
		seq_puts(s, "XCB hw not initialized or no LMACs\n");
		return 0;
	}
	bphy_xcb_id = get_bphy_xcb_id(xcb->xcb_id, &node_id);
	seq_printf(s, "xcb_id %u bphy_xcb_id %d (XCBX_X2P2X_CRD_STSX)\n\n",
		   xcb->xcb_id, bphy_xcb_id);
	for (crd_sts = 0; crd_sts < 2; crd_sts++) {
		u64 val = xcb_reg_read(xcb, XCBX_X2P2X_CRD_STSX(bphy_xcb_id, crd_sts));

		seq_printf(s, "  crd_sts %d: 0x%016llx\n", crd_sts, val);
	}
	return 0;
}

static int xcb_dbg_bp_drop_sts_show(struct seq_file *s, void *unused)
{
	struct xcb *xcb = s->private;
	int node_id, bphy_xcb_id, bp_drop_sts;

	if (!xcb->hw || !xcb->hw->xcb_lmac_cnt) {
		seq_puts(s, "XCB hw not initialized or no LMACs\n");
		return 0;
	}

	bphy_xcb_id = get_bphy_xcb_id(xcb->xcb_id, &node_id);
	seq_printf(s, "xcb_id %u bphy_xcb_id %d (XCBX_X2P2X_BP_DROP_STSX)\n\n",
		   xcb->xcb_id, bphy_xcb_id);
	for (bp_drop_sts = 0; bp_drop_sts < 2; bp_drop_sts++) {
		u64 val = xcb_reg_read(xcb, XCBX_X2P2X_BP_DROP_STSX(bphy_xcb_id, bp_drop_sts));

		seq_printf(s, "  bp_drop_sts %d: 0x%016llx\n", bp_drop_sts, val);
	}
	return 0;
}

static int xcb_dbg_link_sts_open(struct inode *inode, struct file *file)
{
	return single_open(file, xcb_dbg_link_sts_show, inode->i_private);
}

static const struct file_operations xcb_dbg_link_sts_fops = {
	.owner   = THIS_MODULE,
	.open    = xcb_dbg_link_sts_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

static int xcb_dbg_crd_sts_open(struct inode *inode, struct file *file)
{
	return single_open(file, xcb_dbg_crd_sts_show, inode->i_private);
}

static const struct file_operations xcb_dbg_crd_sts_fops = {
	.owner   = THIS_MODULE,
	.open    = xcb_dbg_crd_sts_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

static int xcb_dbg_bp_drop_sts_open(struct inode *inode, struct file *file)
{
	return single_open(file, xcb_dbg_bp_drop_sts_show, inode->i_private);
}

static const struct file_operations xcb_dbg_bp_drop_sts_fops = {
	.owner   = THIS_MODULE,
	.open    = xcb_dbg_bp_drop_sts_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

static void xcb_debugfs_init(struct xcb *xcb)
{
	struct dentry *cn20k_dir;
	char name[16];
	int idx;
	struct dentry *dir;

	if (!xcb_debugfs_parent) {
		cn20k_dir = debugfs_create_dir("cn20k-xcb", NULL);
		if (!cn20k_dir)
			return;
		xcb_debugfs_parent = debugfs_create_dir("xcb", cn20k_dir);
		if (!xcb_debugfs_parent) {
			debugfs_remove(cn20k_dir);
			return;
		}
	}

	idx = atomic_inc_return(&xcb_dbg_dir_count) - 1;
	snprintf(name, sizeof(name), "xcb%d", idx);

	dir = debugfs_create_dir(name, xcb_debugfs_parent);
	if (!dir) {
		dev_err(xcb->dev, "xcb: failed to create debugfs dir %s\n", name);
		return;
	}
	xcb->dbgfs_root = dir;

	debugfs_create_file("link_sts", 0444, xcb->dbgfs_root, xcb, &xcb_dbg_link_sts_fops);
	debugfs_create_file("crd_sts", 0444, xcb->dbgfs_root, xcb, &xcb_dbg_crd_sts_fops);
	debugfs_create_file("bp_drop_sts", 0444, xcb->dbgfs_root, xcb, &xcb_dbg_bp_drop_sts_fops);
}

static void xcb_debugfs_remove(struct xcb *xcb)
{
	debugfs_remove_recursive(xcb->dbgfs_root);
	xcb->dbgfs_root = NULL;
}
#else
static void xcb_debugfs_init(struct xcb *xcb) { }
static void xcb_debugfs_remove(struct xcb *xcb) { }
#endif

int rvu_xcb_init(struct rvu *rvu)
{
	int err = 0, xcb_id, bphy_xcb_id, node_id;
	struct xcb *xcb;
	int i;

	if (!is_cnf20ka(rvu->pdev))
		return 0;

	rvu->xcb_blk_cnt = xcb_get_blkcnt();
	if (!rvu->xcb_blk_cnt)
		return 0;

	for (xcb_id = 0; xcb_id < rvu->xcb_blk_cnt; xcb_id++) {
		xcb = xcb_get_pdata(xcb_id);
		if (!xcb)
			return -ENOMEM;

		if (!xcb->initialized) {
			dev_err(rvu->dev, "Skip further configuration XCB:%d\n",
				xcb_id);
			continue;
		}

		xcb_set_hw_capabilities(rvu, xcb);
	}

	cn20k_xcb_assign_ids();

	rvu_cn20k_xcb_set_channel(rvu);

	for (xcb_id = 0; xcb_id < rvu->xcb_blk_cnt; xcb_id++) {
		xcb = xcb_get_pdata(xcb_id);
		if (!xcb)
			return -ENOMEM;

		if (!(xcb->hw->xcb_devtype == BPHY_XCB))
			continue;

		bphy_xcb_id = get_bphy_xcb_id(xcb->xcb_id, &node_id);

		xcb->rvu = rvu;
		xcb_reg_write(xcb, XCBX_X2P2X_CHNL_BLK_ID_CFGX(bphy_xcb_id, 0), 0x0);
		xcb_reg_write(xcb, XCBX_X2P2X_CHNL_BLK_ID_CFGX(bphy_xcb_id, 1), 0x0);
		xcb_reg_write(xcb, XCBX_X2P2X_LINK_PRI_CFG(bphy_xcb_id), 0);

		for (i = 0; i < 13; i++) {
			xcb_reg_write(xcb, XCBX_X2P2X_LINKX_WRR_CFG(0, i), 0xff);
			xcb_reg_write(xcb, XCBX_X2P2X_LINKX_WRR_CFG(1, i), 0xff);
			xcb_reg_write(xcb, XCBX_X2P2X_LINKX_WRR_CFG(2, i), 0xff);
		}

		xcb->pf = devm_kcalloc(xcb->dev, 1,
				       sizeof(struct xcb_pfvf), GFP_KERNEL);

		err = xcb_x2p_calibration(rvu, xcb, node_id, bphy_xcb_id);
		if (err)
			dev_err(rvu->dev, "Failed to caliberate NODE:%d XCB:%d\n", node_id, bphy_xcb_id);
	}

	return err;
}

void rvu_xcb_exit(struct rvu *rvu)
{
	struct xcb *xcb;

	list_for_each_entry(xcb, &xcb_list, xcb_list)
		xcb_debugfs_remove(xcb);
}

static int xcb_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct xcb *xcb;
	int err = 0;

	xcb = devm_kzalloc(dev, sizeof(*xcb), GFP_KERNEL);
	if (!xcb)
		return -ENOMEM;

	mutex_init(&xcb->stats_lock);
	spin_lock_init(&xcb->lock);

	xcb->hw = devm_kzalloc(dev, sizeof(struct xcb_hwinfo), GFP_KERNEL);
	if (!xcb->hw)
		return -ENOMEM;

	err = pcim_enable_device(pdev);
	if (err) {
		dev_err(dev, "Failed to enable PCI device\n");
		pci_set_drvdata(pdev, NULL);
		return err;
	}

	err = pci_request_regions(pdev, DRV_NAME);
	if (err) {
		dev_err(dev, "PCI request regions failed 0x%x\n", err);
		goto exit;
	}

	xcb->reg_base = pcim_iomap(pdev, PCI_CFG_REG_BAR_NUM, 0);
	if (!xcb->reg_base) {
		dev_err(dev, "xcb: Cannot map CSR memory space, aborting\n");
		err = -ENOMEM;
		goto exit;
	}

	pci_set_drvdata(pdev, xcb);
	xcb->pdev = pdev;
	xcb->dev = &pdev->dev;

	list_add_tail(&xcb->xcb_list, &xcb_list);
	xcb->initialized = true;

	xcb_debugfs_init(xcb);

	return 0;

exit:
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	pci_set_drvdata(pdev, NULL);
	return err;
}

static void xcb_remove(struct pci_dev *pdev)
{
	struct xcb *xcb = pci_get_drvdata(pdev);

	if (xcb) {
		xcb_debugfs_remove(xcb);
		list_del(&xcb->xcb_list);
	}
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	pci_set_drvdata(pdev, NULL);
}

struct pci_driver xcb_driver = {
	.name = DRV_NAME,
	.id_table = xcb_id_table,
	.probe = xcb_probe,
	.remove = xcb_remove,
};

/**
 * xcb_eb_pci_register - register XCB PCI driver (must run before RVU AF probe).
 */
int xcb_eb_pci_register(void)
{
	return pci_register_driver(&xcb_driver);
}

void xcb_eb_pci_unregister(void)
{
	pci_unregister_driver(&xcb_driver);
}
