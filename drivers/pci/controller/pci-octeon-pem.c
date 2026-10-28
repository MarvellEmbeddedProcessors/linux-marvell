// SPDX-License-Identifier: GPL-2.0
/* Octeon PEM driver
 *
 * Copyright (C) 2021 Marvell.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#include <linux/array_size.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <soc/marvell/octeontx/octeontx_smc.h>

#include "../hotplug/pciehp.h"
#include "../pci.h"

#define DRV_NAME	"octeon-pem"
#define DRV_VERSION	"1.0"

#define PCI_DEVID_OCTEON_PEM	0xA06C
/*
 * The CN20K admin function BAR0/BAR4 (fixed NCB PEM_BAR_E apertures) are
 * pinned by the PCI quirk in drivers/pci/quirks.c, so the driver just maps
 * the BARs through the normal PCI resources.
 */

/*
 * Register offsets/shifts below differ between CN10K-era and CN20K-era
 * silicon, even though both report the same PCI Device ID (0xA06C) for
 * this PEM management function - see pem_hw_params and pem_get_hw_params()
 * below. on_offset, rst_int_linkdown and soft_perst_bit are identical
 * across both generations today, but are still kept as per-model fields
 * rather than global #defines, so a future generation with a different
 * value doesn't require restructuring this again.
 *
 * auto_soft_perst_on_linkdown reflects a genuine behavioral difference:
 * CN10K-era silicon has PEM()_S_RST_CTL[PRST_LNKDWN], which makes hardware
 * auto-assert RST_SOFT_PERST[SOFT_PERST] on link-down, holding the link in
 * reset until software clears it. CN20K-era silicon has no equivalent
 * control bit, so pem_irq_handler() below asserts SOFT_PERST itself in
 * software when this is false, to get the same "link held down until
 * we're ready" guarantee.
 */
struct pem_hw_params {
	u8	domain_offset;
	u8	id_shift;
	u8	id_mask;
	u16	on_offset;
	u16	rst_soft_perst_offset;
	u16	rst_int_offset;
	u16	rst_int_ena_w1c_offset;
	u16	rst_int_ena_w1s_offset;
	u64	rst_int_linkdown;
	u64	pem_oor_bit;
	u64	soft_perst_bit;
	u8	msix_vec_count;
	bool	auto_soft_perst_on_linkdown;

	/*
	 * Both CN10K- and CN20K-era firmware/DT give each PEM's managed
	 * root port its own, separate PCI domain, with no bus-hierarchy
	 * relation to this admin (management) function - the only way to
	 * find it is to compute that other domain's number from pem->index
	 * (the PEM instance number) plus domain_offset, and look it up with
	 * pci_get_domain_bus_and_slot(). (Confirmed on CN20K real hardware:
	 * the admin function this driver binds to lives in PCP's ECAM-scan
	 * domain, e.g. domain 1, while the real root port + downstream
	 * device live in a dedicated per-PEM ECAM domain, e.g. domain
	 * index+5 - they are never in the same domain.)
	 *
	 * The two generations differ in how pem->index itself is derived,
	 * though - see index_from_admin_bus below.
	 */

	/*
	 * CN10K-era BAR0 address reliably encodes the PEM instance number
	 * (via id_shift/id_mask), so pem->index is extracted from it.
	 *
	 * CN20K-era BAR0 address does not reliably recover anything
	 * meaningful (confirmed on real hardware - the extracted "index"
	 * isn't even stable across two functions of the same PEM). There is
	 * also no arithmetic relationship between this admin function's own
	 * (bus, device) in PCP's ECAM-scan domain and the PEM instance
	 * number - PCP's lookup.c dom0_dev_table[] packs a variable number
	 * of PEM admin functions per bus (e.g. 2 on bus 0x4, 4 on bus 0x5
	 * on this platform), so it must be resolved via a fixed
	 * (bus, device) -> index table instead - see
	 * cn20k_pem_index_from_admin_bus() below, which mirrors that same
	 * table. When this flag is set, pem->index is derived that way
	 * instead of from the BAR0 address.
	 */
	bool	index_from_admin_bus;
};

/*
 * CN20K PEM admin-function (bus, device) -> PEM instance number mapping.
 * This is NOT derivable from any address/arithmetic formula - it mirrors
 * a fixed hardware/firmware table owned by PCP, dom0_dev_table[]'s PEM0-
 * PEM5 entries in
 * firmware/xcp/pcp/modules/hal/pcp/soc/arm/marvell_xcp/cn20k_xcp/lookup.c.
 * Keep this in sync if that table ever changes.
 */
static const struct {
	u8 bus;
	u8 dev;
} cn20k_pem_admin_loc[] = {
	[0] = { .bus = 0x4, .dev = 0x0 }, /* PEM0 */
	[1] = { .bus = 0x4, .dev = 0x1 }, /* PEM1 */
	[2] = { .bus = 0x5, .dev = 0x0 }, /* PEM2 */
	[3] = { .bus = 0x5, .dev = 0x1 }, /* PEM3 */
	[4] = { .bus = 0x5, .dev = 0x2 }, /* PEM4 */
	[5] = { .bus = 0x5, .dev = 0x3 }, /* PEM5 */
};

static int cn20k_pem_index_from_admin_bus(struct pci_dev *pdev)
{
	u8 bus = pdev->bus->number;
	u8 dev = PCI_SLOT(pdev->devfn);
	int i;

	for (i = 0; i < ARRAY_SIZE(cn20k_pem_admin_loc); i++)
		if (cn20k_pem_admin_loc[i].bus == bus &&
		    cn20k_pem_admin_loc[i].dev == dev)
			return i;

	return -1;
}

/* CN10K-era (e.g. CN10K) PEM register layout. Per-PEM-instance
 * stride in the fixed CSR address is 1 << 36, hence id_shift = 36.
 */
static const struct pem_hw_params pem_hw_cn10k = {
	.domain_offset		= 0x3,
	.id_shift		= 36,
	.id_mask		= 0x7,
	.on_offset		= 0xE0,
	.rst_soft_perst_offset	= 0x298,
	.rst_int_offset		= 0x300,
	.rst_int_ena_w1c_offset	= 0x310,
	.rst_int_ena_w1s_offset	= 0x318,
	.rst_int_linkdown	= BIT(1),
	.pem_oor_bit		= BIT(1),
	.soft_perst_bit		= BIT(0),
	.msix_vec_count		= 10,
	.auto_soft_perst_on_linkdown = true,
	.index_from_admin_bus	= false,
};

/* CN20K-era (CN20KA/CNF20KA) PEM register layout. Per-PEM-instance
 * stride in the fixed CSR address is 1 << 32, hence id_shift = 32.
 * Offsets taken from EBF_PEMX_ON/RST_SOFT_PERST/RST_INT/RST_INT_ENA_W1x
 * in cn20k/libebf-arch/ebf-csrs-pem.h.
 */
static const struct pem_hw_params pem_hw_cn20k = {
	.domain_offset		= 0x5,
	.id_shift		= 32,
	.id_mask		= 0x7,
	.on_offset		= 0xE0,
	.rst_soft_perst_offset	= 0x1d8,
	.rst_int_offset		= 0x200,
	.rst_int_ena_w1c_offset	= 0x210,
	.rst_int_ena_w1s_offset	= 0x218,
	.rst_int_linkdown	= BIT(1),
	.pem_oor_bit		= BIT(1),
	.soft_perst_bit		= BIT(0),
	.msix_vec_count		= 16,
	.auto_soft_perst_on_linkdown = false,
	.index_from_admin_bus	= true,
};

static const struct pem_hw_params *pem_get_hw_params(struct pci_dev *pdev)
{
	if (is_soc_cn20kx())
		return &pem_hw_cn20k;
	if (is_soc_cn10kx())
		return &pem_hw_cn10k;

	dev_warn(&pdev->dev,
		 "unknown SoC generation; defaulting to CN10K-era PEM layout\n");
	return &pem_hw_cn10k;
}

struct pem_ctlr {
	int				index;
	char				irq_name[32];
	void __iomem			*base;
	struct pci_dev			*pdev;
	struct work_struct		recover_rc_work;
	const struct pem_hw_params	*hw;
	bool				msix_enabled;
};

/* Ack pending LINKDOWN and re-enable after recovery (or failed recovery). */
static void pem_rst_int_linkdown_reenable(struct pem_ctlr *pem)
{
	if (!pem->base)
		return;

	writeq(pem->hw->rst_int_linkdown, pem->base + pem->hw->rst_int_offset);
	writeq(pem->hw->rst_int_linkdown,
	       pem->base + pem->hw->rst_int_ena_w1s_offset);
}

static int pem_derive_index(struct pem_ctlr *pem, struct pci_dev *pdev)
{
	if (pem->hw->index_from_admin_bus)
		return cn20k_pem_index_from_admin_bus(pdev);

	return ((u64)pci_resource_start(pdev, 0) >> pem->hw->id_shift) &
	       pem->hw->id_mask;
}

static int pem_map_csr_bar0(struct pem_ctlr *pem, struct device *dev)
{
	struct pci_dev *pdev = pem->pdev;

	pem->base = pcim_iomap(pdev, 0, pci_resource_len(pdev, 0));
	if (!pem->base) {
		dev_err(dev, "Unable to map BAR0\n");
		return -ENODEV;
	}
	return 0;
}

static struct pcie_device *to_pciehp_dev(struct pci_dev *dev)
{
	struct device *device;

	device = pcie_port_find_device(dev, PCIE_PORT_SERVICE_HP);
	if (!device)
		return NULL;
	return to_pcie_device(device);
}

/*
 * Find the root port this admin (management) function manages. The root
 * port always lives in its own PCI domain (pem->index + domain_offset),
 * never in this admin function's own domain/bus hierarchy - see the
 * domain_offset/index_from_admin_bus comments on struct pem_hw_params for
 * how pem->index itself is derived, which differs between CN10K and CN20K.
 *
 * Returns a reference-counted struct pci_dev (as pci_get_domain_bus_and_slot()
 * would), or NULL if not found/not yet enumerated.
 */
static struct pci_dev *pem_find_root_port(struct pem_ctlr *pem)
{
	int domain = pem->index + pem->hw->domain_offset;
	struct pci_dev *root_port;

	root_port = pci_get_domain_bus_and_slot(domain, 0, 0);

	if (!root_port)
		dev_warn(&pem->pdev->dev,
			 "PEM%d: RC bridge not found in domain %d\n",
			 pem->index, domain);

	return root_port;
}

static void pem_recover_rc_link(struct work_struct *ws)
{
	struct pem_ctlr *pem = container_of(ws, struct pem_ctlr,
					    recover_rc_work);
	struct pci_dev *pem_dev = pem->pdev;
	struct pci_dev *root_port;
	struct pci_bus *bus;
	struct pcie_device *pcie;
	struct controller *ctrl;
	int rc_domain, timeout = 100;
	u64 pem_reg;

	root_port = pem_find_root_port(pem);
	if (!root_port) {
		dev_err(&pem_dev->dev, "failed to get root port\n");
		goto reenable_irq;
	}

	/*
	 * Derived from the root port we actually found, not recomputed from
	 * pem->index/domain_offset, so this is guaranteed to match the
	 * domain pci_stop_and_remove_bus_device()/pci_rescan_bus() below
	 * actually need to operate on, regardless of how pem->index itself
	 * was derived.
	 */
	rc_domain = pci_domain_nr(root_port->bus);

	dev_dbg(&pem_dev->dev, "PEM%d rcvr work\n", pem->index);

	/* Check if HP interrupt thread is in progress
	 * and wait for it to complete
	 */
	pcie = to_pciehp_dev(root_port);
	if (!pcie) {
		dev_err(&pem_dev->dev, "PEM%d: no pciehp on root port\n",
			pem->index);
		goto out_put;
	}
	ctrl = get_service_data(pcie);
	wait_event(ctrl->requester,
		   !atomic_read(&ctrl->pending_events) &&
		   !ctrl->ist_running);
	dev_dbg(&pem_dev->dev, "PEM%d HP ist done\n", pem->index);

	/* Disable hot-plug interrupt
	 * Removal and rescan below would setup again.
	 */
	pcie_disable_interrupt(ctrl);
	dev_dbg(&pem_dev->dev, "PEM%d Disable interrupt\n", pem->index);

	pci_lock_rescan_remove();

	pci_walk_bus(root_port->subordinate, pci_dev_set_disconnected, NULL);

	/* Clean-up device and RC bridge */
	pci_stop_and_remove_bus_device(root_port);

	pci_unlock_rescan_remove();

	usleep_range(100, 200);

	/*
	 * Clear SOFT_PERST, letting the link start retraining. On CN10K
	 * this releases hardware's own auto-assert; on CN20K it releases
	 * the assert pem_irq_handler() did itself in software above.
	 */
	writeq(0x0, pem->base + pem->hw->rst_soft_perst_offset);

	while (timeout--) {
		/* Check for PEM_OOR to be set */
		pem_reg = readq(pem->base + pem->hw->on_offset);
		if (pem_reg & pem->hw->pem_oor_bit)
			break;
		usleep_range(1000, 2000);
	}
	if (!timeout) {
		dev_warn(&pem_dev->dev,
			 "PEM failed to get out of reset\n");
		goto out_put;
	}

	pci_lock_rescan_remove();

	/*
	 * Hardware resets and initializes config space of RC bridge
	 * on every link down event with auto-mode in use.
	 * Re-scan will setup RC bridge cleanly in kernel
	 * after removal and to be ready for next link-up event.
	 *
	 * Each PEM's root port has its own dedicated PCI domain (rc_domain
	 * here), containing only this root port and whatever is enumerated
	 * below it, so rescanning every bus in rc_domain is scoped to this
	 * PEM alone on both CN10K and CN20K.
	 */
	bus = NULL;
	while ((bus = pci_find_next_bus(bus)) != NULL)
		if (bus->domain_nr == rc_domain)
			pci_rescan_bus(bus);
	pci_unlock_rescan_remove();
	pci_dev_put(root_port);
	root_port = NULL;

reenable_irq:
	pem_rst_int_linkdown_reenable(pem);
	return;

out_put:
	pci_dev_put(root_port);
	goto reenable_irq;
}

static irqreturn_t pem_irq_handler(int irq, void *dev_id)
{
	struct pem_ctlr *pem = (struct pem_ctlr *)dev_id;

	/* Disable RST_INT[LINKDOWN] interrupt */
	writeq(pem->hw->rst_int_linkdown,
	       pem->base + pem->hw->rst_int_ena_w1c_offset);

	/*
	 * CN10K-era silicon's PRST_LNKDWN already made hardware assert
	 * SOFT_PERST automatically on this same link-down event. CN20K-era
	 * silicon has no such auto-assert, so do it here instead, as early
	 * as possible, to hold the link down until pem_recover_rc_link()
	 * has safely torn down the stale PCI device tree below - closing
	 * the race window where the link could otherwise retrain on its
	 * own before that work has even run.
	 */
	if (!pem->hw->auto_soft_perst_on_linkdown)
		writeq(pem->hw->soft_perst_bit,
		       pem->base + pem->hw->rst_soft_perst_offset);

	schedule_work(&pem->recover_rc_work);

	return IRQ_HANDLED;
}

/* MSI-X table entry index for RST_INT - EBF_PEM_INT_VEC_E_RST_INT in both
 * cn10k/libebf-arch/ebf-csrs-pem.h and cn20k/libebf-arch/ebf-csrs-pem.h.
 */
#define PEM_MSIX_VEC_RST_INT	9

static int pem_register_interrupts(struct pci_dev *pdev)
{
	struct pem_ctlr *pem = pci_get_drvdata(pdev);
	int nvec, irq, err;

	nvec = pci_msix_vec_count(pdev);
	/* Some earlier silicon versions do not support RST vector
	 * so check on table size before registering otherwise
	 * return with info message. Total vector count differs between
	 * generations (10 on CN10K, 16 on CN20K; see pem->hw->msix_vec_count).
	 */
	if (nvec != pem->hw->msix_vec_count) {
		dev_warn(&pdev->dev,
			 "unexpected MSI-X table size %d (expected %u)\n",
			 nvec, pem->hw->msix_vec_count);
		return -EOPNOTSUPP;
	}

	err = pci_alloc_irq_vectors(pdev, nvec, nvec, PCI_IRQ_MSIX);
	if (err < 0) {
		dev_err(&pdev->dev,
			"pci_alloc_irq_vectors() failed %d (nvec=%d)\n",
			err, nvec);
		return err;
	}

	irq = pci_irq_vector(pdev, PEM_MSIX_VEC_RST_INT);

	snprintf(pem->irq_name, 32, "PEM%d RST_INT", pem->index);

	/* register interrupt for RST_INT */
	err = devm_request_irq(&pdev->dev, irq, pem_irq_handler, 0,
				pem->irq_name, pem);
	if (err) {
		pci_free_irq_vectors(pdev);
		return err;
	}

	pem->msix_enabled = true;
	return 0;
}

static int pem_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct pem_ctlr *pem;
	struct pci_dev *root_port;
	int err;

	pem = devm_kzalloc(dev, sizeof(struct pem_ctlr), GFP_KERNEL);
	if (!pem)
		return -ENOMEM;

	pem->pdev = pdev;
	pem->hw = pem_get_hw_params(pdev);
	pci_set_drvdata(pdev, pem);

	err = pcim_enable_device(pdev);
	if (err) {
		dev_err(dev, "Failed to enable PCI device\n");
		goto enable_failed;
	}

	/* 48-bit DMA mask required for MSI-X IOVA allocation on this SMMU. */
	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(48));
	if (err) {
		dev_err(dev, "Failed to set DMA mask\n");
		goto enable_failed;
	}

	err = pci_request_regions(pdev, DRV_NAME);
	if (err) {
		dev_err(dev, "PCI request regions failed 0x%x\n", err);
		goto region_failed;
	}

	pci_set_master(pdev);

	pem->index = pem_derive_index(pem, pdev);
	if (pem->index < 0) {
		dev_err(&pdev->dev,
			"Unknown PEM admin function at bus %#x dev %#x\n",
			pdev->bus->number, PCI_SLOT(pdev->devfn));
		err = -ENODEV;
		goto bar0_map_failed;
	}

	err = pem_map_csr_bar0(pem, dev);
	if (err)
		goto bar0_map_failed;

	root_port = pem_find_root_port(pem);
	if (!root_port) {
		dev_err(&pdev->dev, "Root port not found\n");
		err = -ENODEV;
		goto bar0_map_failed;
	}
	if (!root_port->is_hotplug_bridge) {
		dev_dbg(&pdev->dev, "PEM%d: hot-plug disabled\n", pem->index);
		pci_dev_put(root_port);
		err = -ENODEV;
		goto bar0_map_failed;
	}
	pci_dev_put(root_port);

	INIT_WORK(&pem->recover_rc_work, pem_recover_rc_link);

	err = pem_register_interrupts(pdev);
	if (err) {
		dev_err(dev, "Register interrupt failed (%d)\n", err);
		goto irq_failed;
	}

	/* Enable RST_INT[LINKDOWN] interrupt */
	writeq(pem->hw->rst_int_linkdown,
	       pem->base + pem->hw->rst_int_ena_w1s_offset);

	dev_info(&pdev->dev, "PEM%d probed (hot-plug RC domain %u)\n",
		 pem->index, pem->index + pem->hw->domain_offset);
	return 0;

irq_failed:
	if (pem->msix_enabled) {
		pci_free_irq_vectors(pdev);
		pem->msix_enabled = false;
	}
bar0_map_failed:
	pci_release_regions(pdev);
region_failed:
enable_failed:
	pci_set_drvdata(pdev, NULL);
	return err;
}

static void pem_remove(struct pci_dev *pdev)
{
	struct pem_ctlr *pem = pci_get_drvdata(pdev);

	if (pem) {
		cancel_work_sync(&pem->recover_rc_work);
		if (pem->base) {
			writeq(pem->hw->rst_int_linkdown,
			       pem->base + pem->hw->rst_int_ena_w1c_offset);
		}
		if (pem->msix_enabled) {
			pci_free_irq_vectors(pdev);
			pem->msix_enabled = false;
		}
	}

	pci_release_regions(pdev);
}

/* Supported devices */
static const struct pci_device_id pem_id_table[] = {
	{PCI_VDEVICE(CAVIUM, PCI_DEVID_OCTEON_PEM)},
	{0} /* end of table */
};

static struct pci_driver pem_driver = {
	.name = DRV_NAME,
	.id_table = pem_id_table,
	.probe = pem_probe,
	.remove = pem_remove,
};

module_pci_driver(pem_driver);

MODULE_AUTHOR("Marvell Inc.");
MODULE_DESCRIPTION("Marvell Octeon PEM Driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(DRV_VERSION);
MODULE_DEVICE_TABLE(pci, pem_id_table);
