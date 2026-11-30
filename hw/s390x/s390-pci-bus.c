/*
 * s390 PCI BUS
 *
 * Copyright 2014 IBM Corp.
 * Author(s): Frank Blaschka <frank.blaschka@de.ibm.com>
 *            Hong Bo Li <lihbbj@cn.ibm.com>
 *            Yi Min Zhao <zyimin@cn.ibm.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or (at
 * your option) any later version. See the COPYING file in the top-level
 * directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "exec/target_page.h"
#include "hw/s390x/s390-pci-bus.h"
#include "hw/s390x/s390-pci-inst.h"
#include "hw/s390x/s390-pci-kvm.h"
#include "hw/s390x/s390-pci-vfio.h"
#include "hw/s390x/s390-virtio-ccw.h"
#include "hw/core/boards.h"
#include "hw/pci/pci_bus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/msi.h"
#include "exec/cpu-common.h"
#include "migration/blocker.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "system/physmem.h"
#include "system/reset.h"
#include "system/runstate.h"

#include "trace.h"
#include "qapi/qapi-builtin-type-infos.h"

S390pciState *s390_get_phb(void)
{
    static S390pciState *phb;

    if (!phb) {
        phb = S390_PCI_HOST_BRIDGE(
            object_resolve_path(TYPE_S390_PCI_HOST_BRIDGE, NULL));
        assert(phb != NULL);
    }

    return phb;
}

int pci_chsc_sei_nt2_get_event(void *res)
{
    ChscSeiNt2Res *nt2_res = (ChscSeiNt2Res *)res;
    PciCcdfAvail *accdf;
    PciCcdfErr *eccdf;
    int rc = 1;
    SeiContainer *sei_cont;
    S390pciState *s = s390_get_phb();

    sei_cont = QTAILQ_FIRST(&s->pending_sei);
    if (sei_cont) {
        QTAILQ_REMOVE(&s->pending_sei, sei_cont, link);
        nt2_res->nt = 2;
        nt2_res->cc = sei_cont->cc;
        nt2_res->length = cpu_to_be16(sizeof(ChscSeiNt2Res));
        switch (sei_cont->cc) {
        case 1: /* error event */
            eccdf = (PciCcdfErr *)nt2_res->ccdf;
            eccdf->fid = cpu_to_be32(sei_cont->fid);
            eccdf->fh = cpu_to_be32(sei_cont->fh);
            eccdf->e = cpu_to_be32(sei_cont->e);
            eccdf->faddr = cpu_to_be64(sei_cont->faddr);
            eccdf->pec = cpu_to_be16(sei_cont->pec);
            break;
        case 2: /* availability event */
            accdf = (PciCcdfAvail *)nt2_res->ccdf;
            accdf->fid = cpu_to_be32(sei_cont->fid);
            accdf->fh = cpu_to_be32(sei_cont->fh);
            accdf->pec = cpu_to_be16(sei_cont->pec);
            break;
        default:
            abort();
        }
        g_free(sei_cont);
        rc = 0;
    }

    return rc;
}

int pci_chsc_sei_nt2_have_event(void)
{
    S390pciState *s = s390_get_phb();

    return !QTAILQ_EMPTY(&s->pending_sei);
}

S390PCIBusDevice *s390_pci_find_next_avail_dev(S390pciState *s,
                                               S390PCIBusDevice *pbdev)
{
    S390PCIBusDevice *ret = pbdev ? QTAILQ_NEXT(pbdev, link) :
        QTAILQ_FIRST(&s->zpci_devs);

    while (ret && ret->state == ZPCI_FS_RESERVED) {
        ret = QTAILQ_NEXT(ret, link);
    }

    return ret;
}

S390PCIBusDevice *s390_pci_find_dev_by_fid(S390pciState *s, uint32_t fid)
{
    S390PCIBusDevice *pbdev;

    QTAILQ_FOREACH(pbdev, &s->zpci_devs, link) {
        if (pbdev->fid == fid) {
            return pbdev;
        }
    }

    return NULL;
}

void s390_pci_sclp_configure(SCCB *sccb)
{
    IoaCfgSccb *psccb = (IoaCfgSccb *)sccb;
    S390PCIBusDevice *pbdev = s390_pci_find_dev_by_fid(s390_get_phb(),
                                                       be32_to_cpu(psccb->aid));
    uint16_t rc;

    if (!pbdev) {
        trace_s390_pci_sclp_nodev("configure", be32_to_cpu(psccb->aid));
        rc = SCLP_RC_ADAPTER_ID_NOT_RECOGNIZED;
        goto out;
    }

    switch (pbdev->state) {
    case ZPCI_FS_RESERVED:
        rc = SCLP_RC_ADAPTER_IN_RESERVED_STATE;
        break;
    case ZPCI_FS_STANDBY:
        pbdev->state = ZPCI_FS_DISABLED;
        rc = SCLP_RC_NORMAL_COMPLETION;
        break;
    default:
        rc = SCLP_RC_NO_ACTION_REQUIRED;
    }
out:
    psccb->header.response_code = cpu_to_be16(rc);
}

static void s390_pci_shutdown_notifier(Notifier *n, void *opaque)
{
    S390PCIBusDevice *pbdev = container_of(n, S390PCIBusDevice,
                                           shutdown_notifier);

    pci_device_reset(pbdev->pdev);
}

static void s390_pci_perform_unplug(S390PCIBusDevice *pbdev)
{
    const HotplugHandler *hotplug_ctrl;

    if (pbdev->pft == ZPCI_PFT_ISM) {
        notifier_remove(&pbdev->shutdown_notifier);
    }

    /* Unplug the PCI device */
    if (pbdev->pdev) {
        DeviceState *pdev = DEVICE(pbdev->pdev);

        hotplug_ctrl = qdev_get_hotplug_handler(pdev);
        hotplug_handler_unplug(hotplug_ctrl, pdev, &error_abort);
        object_unparent(OBJECT(pdev));
    }

    /* Unplug the zPCI device */
    hotplug_ctrl = qdev_get_hotplug_handler(DEVICE(pbdev));
    hotplug_handler_unplug(hotplug_ctrl, DEVICE(pbdev), &error_abort);
    object_unparent(OBJECT(pbdev));
}

void s390_pci_sclp_deconfigure(SCCB *sccb)
{
    IoaCfgSccb *psccb = (IoaCfgSccb *)sccb;
    S390PCIBusDevice *pbdev = s390_pci_find_dev_by_fid(s390_get_phb(),
                                                       be32_to_cpu(psccb->aid));
    uint16_t rc;

    if (!pbdev) {
        trace_s390_pci_sclp_nodev("deconfigure", be32_to_cpu(psccb->aid));
        rc = SCLP_RC_ADAPTER_ID_NOT_RECOGNIZED;
        goto out;
    }

    switch (pbdev->state) {
    case ZPCI_FS_RESERVED:
        rc = SCLP_RC_ADAPTER_IN_RESERVED_STATE;
        break;
    case ZPCI_FS_STANDBY:
        rc = SCLP_RC_NO_ACTION_REQUIRED;
        break;
    default:
        if (pbdev->interp && (pbdev->fh & FH_MASK_ENABLE)) {
            /* Interpreted devices were using interrupt forwarding */
            s390_pci_kvm_aif_disable(pbdev);
        } else if (pbdev->summary_ind) {
            pci_dereg_irqs(pbdev);
        }
        if (pbdev->iommu_enabled) {
            pci_dereg_ioat(pbdev);
        }
        pbdev->state = ZPCI_FS_STANDBY;
        rc = SCLP_RC_NORMAL_COMPLETION;

        if (pbdev->unplug_requested) {
            s390_pci_perform_unplug(pbdev);
        }
    }
out:
    psccb->header.response_code = cpu_to_be16(rc);
}

static S390PCIBusDevice *s390_pci_find_dev_by_uid(S390pciState *s, uint16_t uid)
{
    S390PCIBusDevice *pbdev;

    QTAILQ_FOREACH(pbdev, &s->zpci_devs, link) {
        if (pbdev->uid == uid) {
            return pbdev;
        }
    }

    return NULL;
}

S390PCIBusDevice *s390_pci_find_dev_by_target(S390pciState *s,
                                              const char *target)
{
    S390PCIBusDevice *pbdev;

    if (!target) {
        return NULL;
    }

    QTAILQ_FOREACH(pbdev, &s->zpci_devs, link) {
        if (!strcmp(pbdev->target, target)) {
            return pbdev;
        }
    }

    return NULL;
}

S390PCIBusDevice *s390_pci_find_dev_by_pci(S390pciState *s, PCIDevice *pci_dev)
{
    S390PCIBusDevice *pbdev;

    if (!pci_dev) {
        return NULL;
    }

    QTAILQ_FOREACH(pbdev, &s->zpci_devs, link) {
        if (pbdev->pdev == pci_dev) {
            return pbdev;
        }
    }

    return NULL;
}

S390PCIBusDevice *s390_pci_find_dev_by_idx(S390pciState *s, uint32_t idx)
{
    return g_hash_table_lookup(s->zpci_table, &idx);
}

S390PCIBusDevice *s390_pci_find_dev_by_fh(S390pciState *s, uint32_t fh)
{
    uint32_t idx = FH_MASK_INDEX & fh;
    S390PCIBusDevice *pbdev = s390_pci_find_dev_by_idx(s, idx);

    if (pbdev && pbdev->fh == fh) {
        return pbdev;
    }

    return NULL;
}

static void s390_pci_generate_event(uint8_t cc, uint16_t pec, uint32_t fh,
                                    uint32_t fid, uint64_t faddr, uint32_t e)
{
    SeiContainer *sei_cont;
    S390pciState *s = s390_get_phb();

    sei_cont = g_new0(SeiContainer, 1);
    sei_cont->fh = fh;
    sei_cont->fid = fid;
    sei_cont->cc = cc;
    sei_cont->pec = pec;
    sei_cont->faddr = faddr;
    sei_cont->e = e;

    QTAILQ_INSERT_TAIL(&s->pending_sei, sei_cont, link);
    css_generate_css_crws(0);
}

static void s390_pci_generate_plug_event(uint16_t pec, uint32_t fh,
                                         uint32_t fid)
{
    s390_pci_generate_event(2, pec, fh, fid, 0, 0);
}

void s390_pci_generate_error_event(uint16_t pec, uint32_t fh, uint32_t fid,
                                   uint64_t faddr, uint32_t e)
{
    s390_pci_generate_event(1, pec, fh, fid, faddr, e);
}

static void s390_pci_set_irq(void *opaque, int irq, int level)
{
    /* nothing to do */
}

static int s390_pci_map_irq(PCIDevice *pci_dev, int irq_num)
{
    /* nothing to do */
    return 0;
}

static uint64_t s390_pci_get_table_origin(uint64_t iota)
{
    return iota & ~ZPCI_IOTA_RTTO_FLAG;
}

static unsigned int calc_rtx(dma_addr_t ptr)
{
    return ((unsigned long) ptr >> ZPCI_RT_SHIFT) & ZPCI_INDEX_MASK;
}

static unsigned int calc_sx(dma_addr_t ptr)
{
    return ((unsigned long) ptr >> ZPCI_ST_SHIFT) & ZPCI_INDEX_MASK;
}

static unsigned int calc_px(dma_addr_t ptr)
{
    return ((unsigned long) ptr >> TARGET_PAGE_BITS) & ZPCI_PT_MASK;
}

static uint64_t get_rt_sto(uint64_t entry)
{
    return ((entry & ZPCI_TABLE_TYPE_MASK) == ZPCI_TABLE_TYPE_RTX)
                ? (entry & ZPCI_RTE_ADDR_MASK)
                : 0;
}

static uint64_t get_st_pto(uint64_t entry)
{
    return ((entry & ZPCI_TABLE_TYPE_MASK) == ZPCI_TABLE_TYPE_SX)
            ? (entry & ZPCI_STE_ADDR_MASK)
            : 0;
}

static bool rt_entry_isvalid(uint64_t entry)
{
    return (entry & ZPCI_TABLE_VALID_MASK) == ZPCI_TABLE_VALID;
}

static bool pt_entry_isvalid(uint64_t entry)
{
    return (entry & ZPCI_PTE_VALID_MASK) == ZPCI_PTE_VALID;
}

static bool entry_isprotected(uint64_t entry)
{
    return (entry & ZPCI_TABLE_PROT_MASK) == ZPCI_TABLE_PROTECTED;
}

/* ett is expected table type, -1 page table, 0 segment table, 1 region table */
static uint64_t get_table_index(uint64_t iova, int8_t ett)
{
    switch (ett) {
    case ZPCI_ETT_PT:
        return calc_px(iova);
    case ZPCI_ETT_ST:
        return calc_sx(iova);
    case ZPCI_ETT_RT:
        return calc_rtx(iova);
    default:
        g_assert_not_reached();
    }
}

static bool entry_isvalid(uint64_t entry, int8_t ett)
{
    switch (ett) {
    case ZPCI_ETT_PT:
        return pt_entry_isvalid(entry);
    case ZPCI_ETT_ST:
    case ZPCI_ETT_RT:
        return rt_entry_isvalid(entry);
    default:
        g_assert_not_reached();
    }
}

/* Return true if address translation is done */
static bool translate_iscomplete(uint64_t entry, int8_t ett)
{
    switch (ett) {
    case ZPCI_ETT_ST:
        return (entry & ZPCI_TABLE_FC) ? true : false;
    case ZPCI_ETT_RT:
        return false;
    case ZPCI_ETT_PT:
        return true;
    default:
        g_assert_not_reached();
    }
}

static uint64_t get_frame_size(int8_t ett)
{
    switch (ett) {
    case ZPCI_ETT_PT:
        return 1ULL << 12;
    case ZPCI_ETT_ST:
        return 1ULL << 20;
    case ZPCI_ETT_RT:
        return 1ULL << 31;
    default:
        g_assert_not_reached();
    }
}

static uint64_t get_next_table_origin(uint64_t entry, int8_t ett)
{
    switch (ett) {
    case ZPCI_ETT_PT:
        return entry & ZPCI_PTE_ADDR_MASK;
    case ZPCI_ETT_ST:
        return get_st_pto(entry);
    case ZPCI_ETT_RT:
        return get_rt_sto(entry);
    default:
        g_assert_not_reached();
    }
}

/**
 * table_translate: do translation within one table and return the following
 *                  table origin
 *
 * @entry: the entry being translated, the result is stored in this.
 * @to: the address of table origin.
 * @ett: expected table type, 1 region table, 0 segment table and -1 page table.
 * @error: error code
 */
static uint64_t table_translate(S390IOTLBEntry *entry, uint64_t to, int8_t ett,
                                uint16_t *error)
{
    uint64_t tx, te, nto = 0;
    uint16_t err = 0;

    tx = get_table_index(entry->iova, ett);
    te = address_space_ldq_be(&address_space_memory, to + tx * sizeof(uint64_t),
                              MEMTXATTRS_UNSPECIFIED, NULL);

    if (!te) {
        err = ERR_EVENT_INVALTE;
        goto out;
    }

    if (!entry_isvalid(te, ett)) {
        entry->perm &= IOMMU_NONE;
        goto out;
    }

    if (ett == ZPCI_ETT_RT && ((te & ZPCI_TABLE_LEN_RTX) != ZPCI_TABLE_LEN_RTX
                               || te & ZPCI_TABLE_OFFSET_MASK)) {
        err = ERR_EVENT_INVALTL;
        goto out;
    }

    nto = get_next_table_origin(te, ett);
    if (!nto) {
        err = ERR_EVENT_TT;
        goto out;
    }

    if (entry_isprotected(te)) {
        entry->perm &= IOMMU_RO;
    } else {
        entry->perm &= IOMMU_RW;
    }

    if (translate_iscomplete(te, ett)) {
        switch (ett) {
        case ZPCI_ETT_PT:
            entry->translated_addr = te & ZPCI_PTE_ADDR_MASK;
            break;
        case ZPCI_ETT_ST:
            entry->translated_addr = (te & ZPCI_SFAA_MASK) |
                (entry->iova & ~ZPCI_SFAA_MASK);
            break;
        }
        nto = 0;
    }
out:
    if (err) {
        entry->perm = IOMMU_NONE;
        *error = err;
    }
    entry->len = get_frame_size(ett);
    return nto;
}

uint16_t s390_guest_io_table_walk(uint64_t g_iota, hwaddr addr,
                                  S390IOTLBEntry *entry)
{
    uint64_t to = s390_pci_get_table_origin(g_iota);
    int8_t ett = 1;
    uint16_t error = 0;

    entry->iova = addr & TARGET_PAGE_MASK;
    entry->translated_addr = 0;
    entry->perm = IOMMU_RW;

    if (entry_isprotected(g_iota)) {
        entry->perm &= IOMMU_RO;
    }

    while (to) {
        to = table_translate(entry, to, ett--, &error);
    }

    return error;
}

static IOMMUTLBEntry s390_translate_iommu(IOMMUMemoryRegion *mr, hwaddr addr,
                                          IOMMUAccessFlags flag, int iommu_idx)
{
    S390PCIBusDevice *pbdev = container_of(mr, S390PCIBusDevice, iommu_mr);
    S390IOTLBEntry *entry;
    uint64_t iova = addr & TARGET_PAGE_MASK;
    uint16_t error = 0;
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = 0,
        .translated_addr = 0,
        .addr_mask = ~(hwaddr)0,
        .perm = IOMMU_NONE,
    };

    switch (pbdev->state) {
    case ZPCI_FS_ENABLED:
    case ZPCI_FS_BLOCKED:
        if (!pbdev->iommu_enabled) {
            return ret;
        }
        break;
    default:
        return ret;
    }

    trace_s390_pci_iommu_xlate(addr);

    if (addr < pbdev->pba || addr > pbdev->pal) {
        error = ERR_EVENT_OORANGE;
        goto err;
    }

    entry = g_hash_table_lookup(pbdev->iotlb, &iova);
    if (entry) {
        ret.iova = entry->iova;
        ret.translated_addr = entry->translated_addr;
        ret.addr_mask = entry->len - 1;
        ret.perm = entry->perm;
    } else {
        ret.iova = iova;
        ret.addr_mask = ~TARGET_PAGE_MASK;
        ret.perm = IOMMU_NONE;
    }

    if (flag != IOMMU_NONE && !(flag & ret.perm)) {
        error = ERR_EVENT_TPROTE;
    }
err:
    if (error) {
        pbdev->state = ZPCI_FS_ERROR;
        s390_pci_generate_error_event(error, pbdev->fh,
                                      pbdev->fid, addr, 0);
    }
    return ret;
}

static void s390_pci_ioat_replay(S390PCIBusDevice *pbdev)
{
    S390IOTLBEntry entry;
    uint16_t error = 0;
    uint32_t dma_avail;
    hwaddr curr, end;

    curr = pbdev->pba;
    end = pbdev->pal;

    if (pbdev->dm_mr) {
        /* If direct mapping is used, there are no guest tables to replay */
        return;
    }

    if (pbdev->dma_limit) {
        dma_avail = pbdev->dma_limit->avail;
    } else {
        dma_avail = 1;
    }

    while (curr < end) {
        error = s390_guest_io_table_walk(pbdev->g_iota, curr, &entry);
        if (error) {
            pbdev->state = ZPCI_FS_ERROR;
            s390_pci_generate_error_event(error, pbdev->fh, pbdev->fid, curr,
                                          0);
            error_report("Failure to walk table during iommu remap");
            return;
        }

        /* Advance to next frame boundary if start was not frame-aligned */
        curr = QEMU_ALIGN_UP(curr + 1, entry.len);
        if (entry.perm != IOMMU_NONE) {
            while (entry.iova < curr && entry.iova < end) {
                if (dma_avail > 0) {
                    dma_avail = s390_pci_update_iotlb(pbdev, &entry);
                } else {
                    /*
                     * There is no reliable method to request the guest to
                     * release mappings other than in response to a RPCIT
                     * instruction; generate a permanent error condition and
                     * require the device to be completely re-initialized from
                     * the guest side.
                     */
                    pbdev->state = ZPCI_FS_ERROR;
                    s390_pci_generate_error_event(ERR_EVENT_PERMERR, pbdev->fh,
                                                  pbdev->fid, 0, 0);
                    error_report("DMA mappings exhausted: iommu remap failed");
                    return;
                }
                entry.iova += TARGET_PAGE_SIZE;
                entry.translated_addr += TARGET_PAGE_SIZE;
            }
        }
    }
}

static void s390_pci_iommu_replay(IOMMUMemoryRegion *mr,
                                  IOMMUNotifier *notifier)
{
    S390PCIBusDevice *pbdev = container_of(mr, S390PCIBusDevice, iommu_mr);

    /*
     * The notifier argument is not used directly; s390_pci_ioat_replay()
     * broadcasts via memory_region_notify_iommu() instead.
     */
    s390_pci_ioat_replay(pbdev);
}

static S390PCIIOMMU *s390_pci_get_iommu(S390pciState *s, PCIBus *bus,
                                        int devfn)
{
    uint64_t key = (uintptr_t)bus;
    S390PCIIOMMUTable *table = g_hash_table_lookup(s->iommu_table, &key);
    S390PCIIOMMU *iommu;

    if (!table) {
        table = g_new0(S390PCIIOMMUTable, 1);
        table->key = key;
        g_hash_table_insert(s->iommu_table, &table->key, table);
    }

    iommu = table->iommu[PCI_SLOT(devfn)];
    if (!iommu) {
        iommu = S390_PCI_IOMMU(object_new(TYPE_S390_PCI_IOMMU));

        char *mr_name = g_strdup_printf("iommu-root-%02x:%02x.%01x",
                                        pci_bus_num(bus),
                                        PCI_SLOT(devfn),
                                        PCI_FUNC(devfn));
        char *as_name = g_strdup_printf("iommu-pci-%02x:%02x.%01x",
                                        pci_bus_num(bus),
                                        PCI_SLOT(devfn),
                                        PCI_FUNC(devfn));
        memory_region_init(&iommu->mr, OBJECT(iommu), mr_name, UINT64_MAX);
        address_space_init(&iommu->as, &iommu->mr, as_name);
        table->iommu[PCI_SLOT(devfn)] = iommu;

        g_free(mr_name);
        g_free(as_name);
    }

    return iommu;
}

static AddressSpace *s390_pci_dma_iommu(PCIBus *bus, void *opaque, int devfn)
{
    S390pciState *s = opaque;
    S390PCIIOMMU *iommu = s390_pci_get_iommu(s, bus, devfn);

    return &iommu->as;
}

static const PCIIOMMUOps s390_iommu_ops = {
    .get_address_space = s390_pci_dma_iommu,
};

/**
 * set_ind_bit_atomic - Atomically set a bit in an indicator
 *
 * @ind_loc:   Address of the indicator
 * @to_be_set: Bit to set
 *
 * Returns true if the bit was set by this function, false if it was
 * already set or mapping failed.
 */
static bool set_ind_bit_atomic(uint64_t ind_loc, uint8_t to_be_set)
{
    uint8_t expected, actual;
    hwaddr len = 1;
    /* avoid  multiple fetches */
    uint8_t volatile *ind_addr;

    ind_addr = physical_memory_map(ind_loc, &len, true);
    if (!ind_addr) {
        s390_pci_generate_error_event(ERR_EVENT_AIRERR, 0, 0, 0, 0);
        return false;
    }
    actual = *ind_addr;
    do {
        expected = actual;
        actual = qatomic_cmpxchg(ind_addr, expected, expected | to_be_set);
    } while (actual != expected);
    physical_memory_unmap((void *)ind_addr, len, 1, len);

    return (actual & to_be_set) ? false : true;
}

static void s390_msi_ctrl_write(void *opaque, hwaddr addr, uint64_t data,
                                unsigned int size)
{
    S390PCIBusDevice *pbdev = opaque;
    uint32_t vec = data & ZPCI_MSI_VEC_MASK;
    uint64_t ind_bit;
    uint32_t sum_bit;

    assert(pbdev);

    trace_s390_pci_msi_ctrl_write(data, pbdev->idx, vec);

    if (pbdev->state != ZPCI_FS_ENABLED) {
        return;
    }

    ind_bit = pbdev->routes.adapter.ind_offset;
    sum_bit = pbdev->routes.adapter.summary_offset;

    set_ind_bit_atomic(pbdev->routes.adapter.ind_addr + (ind_bit + vec) / 8,
                   0x80 >> ((ind_bit + vec) % 8));
    if (set_ind_bit_atomic(pbdev->routes.adapter.summary_addr + sum_bit / 8,
                   0x80 >> (sum_bit % 8))) {
        css_adapter_interrupt(CSS_IO_ADAPTER_PCI, pbdev->isc);
    }
}

static uint64_t s390_msi_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xffffffff;
}

static const MemoryRegionOps s390_msi_ctrl_ops = {
    .write = s390_msi_ctrl_write,
    .read = s390_msi_ctrl_read,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

void s390_pci_iommu_enable(S390PCIBusDevice *pbdev)
{
    S390PCIIOMMU *iommu = pbdev->iommu;
    /*
     * The iommu region is initialized against a 0-mapped address space,
     * so the smallest IOMMU region we can define runs from 0 to the end
     * of the PCI address space.
     */
    char *name = g_strdup_printf("iommu-s390-%04x", pbdev->uid);
    memory_region_init_iommu(&pbdev->iommu_mr, sizeof(pbdev->iommu_mr),
                             TYPE_S390_IOMMU_MEMORY_REGION, OBJECT(&iommu->mr),
                             name, pbdev->pal + 1);
    pbdev->iommu_enabled = true;
    memory_region_add_subregion(&iommu->mr, 0, MEMORY_REGION(&pbdev->iommu_mr));
    g_free(name);
}

void s390_pci_iommu_direct_map_enable(S390PCIBusDevice *pbdev)
{
    S390PCIIOMMU *iommu = pbdev->iommu;
    MachineState *ms = MACHINE(qdev_get_machine());
    S390CcwMachineState *s390ms = S390_CCW_MACHINE(ms);

    /*
     * For direct-mapping we must map the entire guest address space.  Rather
     * than using an iommu, create a memory region alias that maps GPA X to
     * IOVA X + SDMA.  VFIO will handle pinning via its memory listener.
     */
    g_autofree char *name = g_strdup_printf("iommu-dm-s390-%04x",
                                            pbdev->uid);

    pbdev->dm_mr = g_malloc0(sizeof(*pbdev->dm_mr));
    memory_region_init_alias(pbdev->dm_mr, OBJECT(&iommu->mr), name,
                             get_system_memory(), 0,
                             s390_get_memory_limit(s390ms));
    pbdev->iommu_enabled = true;
    memory_region_add_subregion(&iommu->mr, pbdev->zpci_fn.sdma,
                                pbdev->dm_mr);
}

void s390_pci_iommu_disable(S390PCIBusDevice *pbdev)
{
    S390PCIIOMMU *iommu = pbdev->iommu;
    pbdev->iommu_enabled = false;
    if (pbdev->dma_limit) {
        /*
         * Account for all the DMA mappings still in the IOTLB; they will be
         * returned to vfio when we delete the memory subregion via
         * memory_region_del_subregion() below.
         */
        pbdev->dma_limit->avail += g_hash_table_size(pbdev->iotlb);
    }
    g_hash_table_remove_all(pbdev->iotlb);
    if (pbdev->dm_mr) {
        memory_region_del_subregion(&iommu->mr, pbdev->dm_mr);
        object_unparent(OBJECT(pbdev->dm_mr));
        g_free(pbdev->dm_mr);
        pbdev->dm_mr = NULL;
    } else {
        memory_region_del_subregion(&iommu->mr,
                                    MEMORY_REGION(&pbdev->iommu_mr));
        object_unparent(OBJECT(&pbdev->iommu_mr));
    }
}

static void s390_pci_iommu_free(S390pciState *s, PCIBus *bus, int32_t devfn)
{
    uint64_t key = (uintptr_t)bus;
    S390PCIIOMMUTable *table = g_hash_table_lookup(s->iommu_table, &key);
    S390PCIIOMMU *iommu = table ? table->iommu[PCI_SLOT(devfn)] : NULL;

    if (!table || !iommu) {
        return;
    }

    table->iommu[PCI_SLOT(devfn)] = NULL;
    /*
     * An attached PCI device may have memory listeners, eg. VFIO PCI.
     * The associated subregion will already have been unmapped in
     * s390_pci_iommu_disable in response to the guest deconfigure request.
     * Remove the listeners now before destroying the address space.
     */
    address_space_remove_listeners(&iommu->as);
    address_space_destroy(&iommu->as);
    object_unparent(OBJECT(&iommu->mr));
    object_unparent(OBJECT(iommu));
    object_unref(OBJECT(iommu));
}

S390PCIGroup *s390_group_create(int id, int host_id)
{
    S390PCIGroup *group;
    S390pciState *s = s390_get_phb();

    group = g_new0(S390PCIGroup, 1);
    group->id = id;
    group->host_id = host_id;
    QTAILQ_INSERT_TAIL(&s->zpci_groups, group, link);
    return group;
}

S390PCIGroup *s390_group_find(int id)
{
    S390PCIGroup *group;
    S390pciState *s = s390_get_phb();

    QTAILQ_FOREACH(group, &s->zpci_groups, link) {
        if (group->id == id) {
            return group;
        }
    }
    return NULL;
}

S390PCIGroup *s390_group_find_host_sim(int host_id)
{
    S390PCIGroup *group;
    S390pciState *s = s390_get_phb();

    QTAILQ_FOREACH(group, &s->zpci_groups, link) {
        if (group->id >= ZPCI_SIM_GRP_START && group->host_id == host_id) {
            return group;
        }
    }
    return NULL;
}

static void s390_pci_init_default_group(void)
{
    S390PCIGroup *group;
    ClpRspQueryPciGrp *resgrp;

    group = s390_group_create(ZPCI_DEFAULT_FN_GRP, ZPCI_DEFAULT_FN_GRP);
    resgrp = &group->zpci_group;
    resgrp->fr = 1;
    resgrp->dasm = 0;
    resgrp->msia = ZPCI_MSI_ADDR;
    resgrp->mui = DEFAULT_MUI;
    resgrp->i = 128;
    resgrp->maxstbl = 128;
    resgrp->version = 0;
    resgrp->dtsm = ZPCI_DTSM;
}

static void set_pbdev_info(S390PCIBusDevice *pbdev)
{
    pbdev->zpci_fn.sdma = ZPCI_SDMA_ADDR;
    pbdev->zpci_fn.edma = ZPCI_EDMA_ADDR;
    pbdev->zpci_fn.pchid = 0;
    pbdev->zpci_fn.pfgid = ZPCI_DEFAULT_FN_GRP;
    pbdev->zpci_fn.fid = pbdev->fid;
    pbdev->zpci_fn.uid = pbdev->uid;
    pbdev->pci_group = s390_group_find(ZPCI_DEFAULT_FN_GRP);
}

static const VMStateDescription s390_pcihost_vmstate;

static void s390_pcihost_realize(DeviceState *dev, Error **errp)
{
    PCIBus *b;
    BusState *bus;
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    S390pciState *s = S390_PCI_HOST_BRIDGE(dev);

    trace_s390_pcihost("realize");

    b = pci_register_root_bus(dev, NULL, s390_pci_set_irq, s390_pci_map_irq,
                              NULL, get_system_memory(), get_system_io(), 0,
                              64, TYPE_PCI_BUS);
    pci_setup_iommu(b, &s390_iommu_ops, s);

    bus = BUS(b);
    qbus_set_hotplug_handler(bus, OBJECT(dev));
    phb->bus = b;

    s->bus = S390_PCI_BUS(qbus_new(TYPE_S390_PCI_BUS, dev, NULL));
    qbus_set_hotplug_handler(BUS(s->bus), OBJECT(dev));

    s->iommu_table = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                           NULL, g_free);
    s->zpci_table = g_hash_table_new_full(g_int_hash, g_int_equal, NULL, NULL);
    s->bus_no = 0;
    s->next_sim_grp = ZPCI_SIM_GRP_START;
    QTAILQ_INIT(&s->pending_sei);
    QTAILQ_INIT(&s->zpci_devs);
    QTAILQ_INIT(&s->zpci_dma_limit);
    QTAILQ_INIT(&s->zpci_groups);

    s390_pci_init_default_group();
    css_register_io_adapters(CSS_IO_ADAPTER_PCI, true, false,
                             S390_ADAPTER_SUPPRESSIBLE, errp);
    vmstate_register(VMSTATE_IF(dev), 0, &s390_pcihost_vmstate, s);
    s390_pcihost_kvm_realize();
}

static void s390_pcihost_unrealize(DeviceState *dev)
{
    S390PCIGroup *group;
    S390pciState *s = S390_PCI_HOST_BRIDGE(dev);

    while (!QTAILQ_EMPTY(&s->zpci_groups)) {
        group = QTAILQ_FIRST(&s->zpci_groups);
        QTAILQ_REMOVE(&s->zpci_groups, group, link);
    }
}

static int s390_pci_msix_init(S390PCIBusDevice *pbdev)
{
    char *name;
    uint8_t pos;
    uint16_t ctrl;
    uint32_t table, pba;

    pos = pci_find_capability(pbdev->pdev, PCI_CAP_ID_MSIX);
    if (!pos) {
        return -1;
    }

    ctrl = pci_host_config_read_common(pbdev->pdev, pos + PCI_MSIX_FLAGS,
             pci_config_size(pbdev->pdev), sizeof(ctrl));
    table = pci_host_config_read_common(pbdev->pdev, pos + PCI_MSIX_TABLE,
             pci_config_size(pbdev->pdev), sizeof(table));
    pba = pci_host_config_read_common(pbdev->pdev, pos + PCI_MSIX_PBA,
             pci_config_size(pbdev->pdev), sizeof(pba));

    pbdev->msix.table_bar = table & PCI_MSIX_FLAGS_BIRMASK;
    pbdev->msix.table_offset = table & ~PCI_MSIX_FLAGS_BIRMASK;
    pbdev->msix.pba_bar = pba & PCI_MSIX_FLAGS_BIRMASK;
    pbdev->msix.pba_offset = pba & ~PCI_MSIX_FLAGS_BIRMASK;
    pbdev->msix.entries = (ctrl & PCI_MSIX_FLAGS_QSIZE) + 1;

    name = g_strdup_printf("msix-s390-%04x", pbdev->uid);
    memory_region_init_io(&pbdev->msix_notify_mr, OBJECT(pbdev),
                          &s390_msi_ctrl_ops, pbdev, name, TARGET_PAGE_SIZE);
    memory_region_add_subregion(&pbdev->iommu->mr,
                                pbdev->pci_group->zpci_group.msia,
                                &pbdev->msix_notify_mr);
    g_free(name);

    return 0;
}

static void s390_pci_msix_free(S390PCIBusDevice *pbdev)
{
    if (pbdev->msix.entries == 0) {
        return;
    }

    memory_region_del_subregion(&pbdev->iommu->mr, &pbdev->msix_notify_mr);
    object_unparent(OBJECT(&pbdev->msix_notify_mr));
}

static S390PCIBusDevice *s390_pci_device_new(S390pciState *s,
                                             const char *target, Error **errp)
{
    Error *local_err = NULL;
    DeviceState *dev;

    dev = qdev_try_new(TYPE_S390_PCI_DEVICE);
    if (!dev) {
        error_setg(errp, "zPCI device could not be created");
        return NULL;
    }

    if (!object_property_set_str(OBJECT(dev), "target", target, &local_err)) {
        object_unparent(OBJECT(dev));
        error_propagate_prepend(errp, local_err,
                                "zPCI device could not be created: ");
        return NULL;
    }
    if (!qdev_realize_and_unref(dev, BUS(s->bus), &local_err)) {
        object_unparent(OBJECT(dev));
        error_propagate_prepend(errp, local_err,
                                "zPCI device could not be created: ");
        return NULL;
    }

    return S390_PCI_DEVICE(dev);
}

static bool s390_pci_alloc_idx(S390pciState *s, S390PCIBusDevice *pbdev)
{
    uint32_t idx;

    idx = s->next_idx;
    while (s390_pci_find_dev_by_idx(s, idx)) {
        idx = (idx + 1) & FH_MASK_INDEX;
        if (idx == s->next_idx) {
            return false;
        }
    }

    pbdev->idx = idx;
    return true;
}

static void s390_pcihost_pre_plug(const HotplugHandler *hotplug_dev,
                                  DeviceState *dev, Error **errp)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(hotplug_dev);

    if (!s390_has_feat(S390_FEAT_ZPCI)) {
        warn_report("Plugging a PCI/zPCI device without the 'zpci' CPU "
                    "feature enabled; the guest will not be able to see/use "
                    "this device");
    }

    if (object_dynamic_cast(OBJECT(dev), TYPE_S390_PCI_DEVICE)) {
        S390PCIBusDevice *pbdev = S390_PCI_DEVICE(dev);

        if (!s390_pci_alloc_idx(s, pbdev)) {
            error_setg(errp, "no slot for plugging zpci device");
            return;
        }
    }
}

static void s390_pci_update_subordinate(PCIDevice *dev, uint32_t nr)
{
    uint32_t old_nr;

    pci_default_write_config(dev, PCI_SUBORDINATE_BUS, nr, 1);
    while (!pci_bus_is_root(pci_get_bus(dev))) {
        dev = pci_get_bus(dev)->parent_dev;

        old_nr = pci_default_read_config(dev, PCI_SUBORDINATE_BUS, 1);
        if (old_nr < nr) {
            pci_default_write_config(dev, PCI_SUBORDINATE_BUS, nr, 1);
        }
    }
}

static int s390_pci_interp_plug(S390pciState *s, S390PCIBusDevice *pbdev)
{
    uint32_t idx, fh;

    if (!s390_pci_get_host_fh(pbdev, &fh)) {
        return -EPERM;
    }

    /*
     * The host device is already in an enabled state, but we always present
     * the initial device state to the guest as disabled (ZPCI_FS_DISABLED).
     * Therefore, mask off the enable bit from the passthrough handle until
     * the guest issues a CLP SET PCI FN later to enable the device.
     */
    pbdev->fh = fh & ~FH_MASK_ENABLE;

    /* Next, see if the idx is already in-use */
    idx = pbdev->fh & FH_MASK_INDEX;
    if (pbdev->idx != idx) {
        if (s390_pci_find_dev_by_idx(s, idx)) {
            return -EINVAL;
        }
        /*
         * Update the idx entry with the passed through idx
         * If the relinquished idx is lower than next_idx, use it
         * to replace next_idx
         */
        g_hash_table_remove(s->zpci_table, &pbdev->idx);
        if (idx < s->next_idx) {
            s->next_idx = idx;
        }
        pbdev->idx = idx;
        g_hash_table_insert(s->zpci_table, &pbdev->idx, pbdev);
    }

    return 0;
}

static int s390_set_zpci_migration_blocker(S390PCIBusDevice *pbdev,
        S390pciState *s, Error **errp)
{
    if (s->zpci_migr_enabled) {
        return 0;
    }
    error_setg(&pbdev->zpci_migr_blocker,
               "Migration blocked on this machine type by zPCI device "
               "uid %d", pbdev->uid);
    return migrate_add_blocker(&pbdev->zpci_migr_blocker, errp);
}

static void s390_clear_zpci_migration_blocker(S390PCIBusDevice *pbdev)
{
    migrate_del_blocker(&pbdev->zpci_migr_blocker);
}

static int s390_set_passthrough_migration_blocker(S390PCIBusDevice *pbdev,
                                            Error **errp)
{
    if (pbdev->fh & FH_SHM_EMUL) {
        return 0;
    }
    error_setg(&pbdev->passthrough_migr_blocker,
               "Migration blocked by passthrough zPCI device uid %d",
               pbdev->uid);
    return migrate_add_blocker(&pbdev->passthrough_migr_blocker, errp);
}

static void s390_clear_passthrough_migration_blocker(S390PCIBusDevice *pbdev)
{
    migrate_del_blocker(&pbdev->passthrough_migr_blocker);
}

static void s390_pcihost_plug(const HotplugHandler *hotplug_dev, DeviceState *dev,
                              Error **errp)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(hotplug_dev);
    PCIDevice *pdev = NULL;
    S390PCIBusDevice *pbdev = NULL;
    bool auto_pbdev = false;
    Error *local_err = NULL;
    int rc;

    if (object_dynamic_cast(OBJECT(dev), TYPE_PCI_BRIDGE)) {
        PCIBridge *pb = PCI_BRIDGE(dev);

        pdev = PCI_DEVICE(dev);
        pci_bridge_map_irq(pb, dev->id, s390_pci_map_irq);
        pci_setup_iommu(&pb->sec_bus, &s390_iommu_ops, s);

        qbus_set_hotplug_handler(BUS(&pb->sec_bus), OBJECT(s));

        if (dev->hotplugged) {
            pci_default_write_config(pdev, PCI_PRIMARY_BUS,
                                     pci_dev_bus_num(pdev), 1);
            s->bus_no += 1;
            pci_default_write_config(pdev, PCI_SECONDARY_BUS, s->bus_no, 1);

            s390_pci_update_subordinate(pdev, s->bus_no);
        }
    } else if (object_dynamic_cast(OBJECT(dev), TYPE_PCI_DEVICE)) {
        pdev = PCI_DEVICE(dev);

        /*
         * Multifunction is not supported due to the lack of CLP. However,
         * do not check for multifunction capability for SR-IOV devices because
         * SR-IOV devices automatically add the multifunction capability whether
         * the user intends to use the functions other than the PF.
         */
        if (pdev->cap_present & QEMU_PCI_CAP_MULTIFUNCTION &&
            !pdev->exp.sriov_cap) {
            error_setg(errp, "multifunction not supported in s390");
            return;
        }

        if (!dev->id) {
            /* In the case the PCI device does not define an id */
            /* we generate one based on the PCI address         */
            dev->id = g_strdup_printf("auto_%02x:%02x.%01x",
                                      pci_dev_bus_num(pdev),
                                      PCI_SLOT(pdev->devfn),
                                      PCI_FUNC(pdev->devfn));
        }

        pbdev = s390_pci_find_dev_by_target(s, dev->id);
        if (!pbdev) {
            /*
             * VFs are automatically created by PF, and creating zpci for them
             * will result in unexpected usage of fids. Currently QEMU does not
             * support multifunction for s390x so we don't need zpci for VFs
             * anyway.
             */
            if (pci_is_vf(pdev)) {
                return;
            }

            pbdev = s390_pci_device_new(s, dev->id, errp);
            if (!pbdev) {
                return;
            }
            auto_pbdev = true;
        }

        pbdev->pdev = pdev;
        pbdev->iommu = s390_pci_get_iommu(s, pci_get_bus(pdev), pdev->devfn);
        pbdev->state = ZPCI_FS_DISABLED;
        set_pbdev_info(pbdev);

        if (object_dynamic_cast(OBJECT(dev), "vfio-pci")) {
            /*
             * By default, interpretation is always requested; if the available
             * facilities indicate it is not available, fallback to the
             * interception model.
             */
            if (pbdev->interp) {
                if (s390_pci_kvm_interp_allowed()) {
                    rc = s390_pci_interp_plug(s, pbdev);
                    if (rc) {
                        error_setg(errp, "Plug failed for zPCI device in "
                                   "interpretation mode: %d", rc);
                        goto err_unlink_pbdev;
                    }
                } else {
                    trace_s390_pcihost("zPCI interpretation missing");
                    pbdev->interp = false;
                    pbdev->forwarding_assist = false;
                }
            }
            pbdev->dma_limit = s390_pci_start_dma_count(s, pbdev);
            /* Fill in CLP information passed via the vfio region */
            s390_pci_get_clp_info(pbdev);
            /* Setup error handler for error recovery */
            if (!s390_pci_setup_err_handler(pbdev, &local_err)) {
                warn_report_err(local_err);
            }

            if (!pbdev->interp) {
                /* Do vfio passthrough but intercept for I/O */
                pbdev->fh |= FH_SHM_VFIO;
                pbdev->forwarding_assist = false;
            }
            /* Register shutdown notifier and reset callback for ISM devices */
            if (pbdev->pft == ZPCI_PFT_ISM) {
                pbdev->shutdown_notifier.notify = s390_pci_shutdown_notifier;
                qemu_register_shutdown_notifier(&pbdev->shutdown_notifier);
            }
        } else {
            pbdev->fh |= FH_SHM_EMUL;
            /* Always intercept emulated devices */
            pbdev->interp = false;
            pbdev->forwarding_assist = false;
            pbdev->rtr_avail = false;
        }

        if (s390_set_passthrough_migration_blocker(pbdev, errp) != 0) {
            goto err_unlink_pbdev;
        }

        if (s390_pci_msix_init(pbdev) && !pbdev->interp) {
            error_setg(errp, "MSI-X support is mandatory "
                       "in the S390 architecture");
            s390_clear_passthrough_migration_blocker(pbdev);
            goto err_unlink_pbdev;
        }

        if (dev->hotplugged) {
            s390_pci_generate_plug_event(HP_EVENT_TO_CONFIGURED ,
                                         pbdev->fh, pbdev->fid);
        }
        return;

err_unlink_pbdev:
        if (pbdev->pft == ZPCI_PFT_ISM) {
            notifier_remove(&pbdev->shutdown_notifier);
        }
        if (pbdev->dma_limit) {
            s390_pci_end_dma_count(s, pbdev->dma_limit);
            pbdev->dma_limit = NULL;
        }
        pbdev->fh &= ~FH_MASK_SHM;
        pbdev->iommu = NULL;
        pbdev->pdev = NULL;
        pbdev->state = ZPCI_FS_RESERVED;
        if (auto_pbdev) {
            QTAILQ_REMOVE(&s->zpci_devs, pbdev, link);
            if (g_hash_table_lookup(s->zpci_table, &pbdev->idx) == pbdev) {
                g_hash_table_remove(s->zpci_table, &pbdev->idx);
            }
            g_hash_table_destroy(pbdev->iotlb);
            s390_clear_zpci_migration_blocker(pbdev);
            qdev_unrealize(DEVICE(pbdev));
            object_unparent(OBJECT(pbdev));
        }
        return;
    } else if (object_dynamic_cast(OBJECT(dev), TYPE_S390_PCI_DEVICE)) {
        pbdev = S390_PCI_DEVICE(dev);

        /* the allocated idx is actually getting used */
        s->next_idx = (pbdev->idx + 1) & FH_MASK_INDEX;
        pbdev->fh = pbdev->idx;
        pbdev->iotlb = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                             NULL, g_free);
        QTAILQ_INSERT_TAIL(&s->zpci_devs, pbdev, link);
        g_hash_table_insert(s->zpci_table, &pbdev->idx, pbdev);
        if (s390_set_zpci_migration_blocker(pbdev, s, errp) != 0) {
            g_hash_table_remove(s->zpci_table, &pbdev->idx);
            QTAILQ_REMOVE(&s->zpci_devs, pbdev, link);
            g_hash_table_destroy(pbdev->iotlb);
            return;
        }
    } else {
        g_assert_not_reached();
    }
}

static void s390_pcihost_unplug(const HotplugHandler *hotplug_dev, DeviceState *dev,
                                Error **errp)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(hotplug_dev);
    S390PCIBusDevice *pbdev = NULL;

    if (object_dynamic_cast(OBJECT(dev), TYPE_PCI_DEVICE)) {
        PCIDevice *pci_dev = PCI_DEVICE(dev);
        PCIBus *bus;
        int32_t devfn;

        pbdev = s390_pci_find_dev_by_pci(s, PCI_DEVICE(dev));
        if (!pbdev) {
            g_assert(pci_is_vf(pci_dev));
            return;
        }

        s390_clear_passthrough_migration_blocker(pbdev);

        s390_pci_generate_plug_event(HP_EVENT_STANDBY_TO_RESERVED,
                                     pbdev->fh, pbdev->fid);
        bus = pci_get_bus(pci_dev);
        devfn = pci_dev->devfn;
        qdev_unrealize(dev);

        s390_pci_msix_free(pbdev);
        s390_pci_iommu_free(s, bus, devfn);
        pbdev->pdev = NULL;
        pbdev->state = ZPCI_FS_RESERVED;
    } else if (object_dynamic_cast(OBJECT(dev), TYPE_S390_PCI_DEVICE)) {
        pbdev = S390_PCI_DEVICE(dev);
        pbdev->fid = 0;
        fmb_timer_free(pbdev);
        QTAILQ_REMOVE(&s->zpci_devs, pbdev, link);
        g_hash_table_remove(s->zpci_table, &pbdev->idx);
        if (pbdev->dma_limit) {
            s390_pci_end_dma_count(s, pbdev->dma_limit);
        }
        g_hash_table_destroy(pbdev->iotlb);
        s390_clear_zpci_migration_blocker(pbdev);
        qdev_unrealize(dev);
    }
}

static void s390_pcihost_unplug_request(const HotplugHandler *hotplug_dev,
                                        DeviceState *dev,
                                        Error **errp)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(hotplug_dev);
    S390PCIBusDevice *pbdev;

    if (object_dynamic_cast(OBJECT(dev), TYPE_PCI_BRIDGE)) {
        error_setg(errp, "PCI bridge hot unplug currently not supported");
    } else if (object_dynamic_cast(OBJECT(dev), TYPE_PCI_DEVICE)) {
        /*
         * Redirect the unplug request to the zPCI device and remember that
         * we've checked the PCI device already (to prevent endless recursion).
         */
        pbdev = s390_pci_find_dev_by_pci(s, PCI_DEVICE(dev));
        if (!pbdev) {
            g_assert(pci_is_vf(PCI_DEVICE(dev)));
            return;
        }

        pbdev->pci_unplug_request_processed = true;
        qdev_unplug(DEVICE(pbdev), errp);
    } else if (object_dynamic_cast(OBJECT(dev), TYPE_S390_PCI_DEVICE)) {
        pbdev = S390_PCI_DEVICE(dev);

        /*
         * If unplug was initially requested for the zPCI device, we
         * first have to redirect to the PCI device, which will in return
         * redirect back to us after performing its checks (if the request
         * is not blocked, e.g. because it's a PCI bridge).
         */
        if (pbdev->pdev && !pbdev->pci_unplug_request_processed) {
            qdev_unplug(DEVICE(pbdev->pdev), errp);
            return;
        }
        pbdev->pci_unplug_request_processed = false;

        switch (pbdev->state) {
        case ZPCI_FS_STANDBY:
        case ZPCI_FS_RESERVED:
            s390_pci_perform_unplug(pbdev);
            break;
        default:
            /*
             * Allow to send multiple requests, e.g. if the guest crashed
             * before releasing the device, we would not be able to send
             * another request to the same VM (e.g. fresh OS).
             */
            pbdev->unplug_requested = true;
            s390_pci_generate_plug_event(HP_EVENT_DECONFIGURE_REQUEST,
                                         pbdev->fh, pbdev->fid);
        }
    } else {
        g_assert_not_reached();
    }
}

static void s390_pci_enumerate_bridge(PCIBus *bus, PCIDevice *pdev,
                                      void *opaque)
{
    S390pciState *s = opaque;
    PCIBus *sec_bus = NULL;

    if ((pci_default_read_config(pdev, PCI_HEADER_TYPE, 1) !=
         PCI_HEADER_TYPE_BRIDGE)) {
        return;
    }

    (s->bus_no)++;
    pci_default_write_config(pdev, PCI_PRIMARY_BUS, pci_dev_bus_num(pdev), 1);
    pci_default_write_config(pdev, PCI_SECONDARY_BUS, s->bus_no, 1);
    pci_default_write_config(pdev, PCI_SUBORDINATE_BUS, s->bus_no, 1);

    sec_bus = pci_bridge_get_sec_bus(PCI_BRIDGE(pdev));
    if (!sec_bus) {
        return;
    }

    /* Assign numbers to all child bridges. The last is the highest number. */
    pci_for_each_device_under_bus(sec_bus, s390_pci_enumerate_bridge, s);
    pci_default_write_config(pdev, PCI_SUBORDINATE_BUS, s->bus_no, 1);
}

void s390_pci_ism_reset(void)
{
    S390pciState *s = s390_get_phb();

    S390PCIBusDevice *pbdev, *next;

    /* Trigger reset event for each passthrough ISM device currently in-use */
    QTAILQ_FOREACH_SAFE(pbdev, &s->zpci_devs, link, next) {
        if (pbdev->interp && pbdev->pft == ZPCI_PFT_ISM &&
            pbdev->fh & FH_MASK_ENABLE) {
            s390_pci_kvm_aif_disable(pbdev);

            pci_device_reset(pbdev->pdev);
        }
    }
}

static void s390_pci_clear_pending_sei(S390pciState *s)
{
    SeiContainer *sei_cont;

    while ((sei_cont = QTAILQ_FIRST(&s->pending_sei))) {
        QTAILQ_REMOVE(&s->pending_sei, sei_cont, link);
        g_free(sei_cont);
    }
}

static void s390_pcihost_reset_hold(Object *obj, ResetType type)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(obj);
    PCIBus *bus = s->parent_obj.bus;
    S390PCIBusDevice *pbdev, *next;

    /* Process all pending unplug requests */
    QTAILQ_FOREACH_SAFE(pbdev, &s->zpci_devs, link, next) {
        if (pbdev->unplug_requested) {
            if (pbdev->interp && (pbdev->fh & FH_MASK_ENABLE)) {
                /* Interpreted devices were using interrupt forwarding */
                s390_pci_kvm_aif_disable(pbdev);
            } else if (pbdev->summary_ind) {
                pci_dereg_irqs(pbdev);
            }
            if (pbdev->iommu_enabled) {
                pci_dereg_ioat(pbdev);
            }
            pbdev->state = ZPCI_FS_STANDBY;
            s390_pci_perform_unplug(pbdev);
        }
    }

    s390_pci_clear_pending_sei(s);

    /*
     * When resetting a PCI bridge, the assigned numbers are set to 0. So
     * on every system reset, we also have to reassign numbers.
     */
    s->bus_no = 0;
    pci_for_each_device_under_bus(bus, s390_pci_enumerate_bridge, s);
}

/*
 * TYPE_S390_PCI_HOST_BRIDGE device state migration is registered via
 * vmstate_register() rather than dc->vmsd because dc->vmsd is already assigned
 * by our base, TYPE_PCI_HOST_BRIDGE, to &vmstate_pcihost which migrates
 * PCIHostState.config_reg. There is no mechanism to add a subclass vmsd to the
 * parent's.
 */
static bool s390_pcihost_vmstate_needed(void *opaque)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(opaque);
    return s->zpci_migr_enabled;
}

static bool s390_pcihost_pending_sei_vmstate_needed(void *opaque)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(opaque);
    return s->zpci_migr_enabled && !QTAILQ_EMPTY(&s->pending_sei);
}

/* Per-element descriptor for pending_sei list */
static const VMStateDescription vmstate_sei_container = {
    .name = "s390_sei_container",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(fid, SeiContainer),
        VMSTATE_UINT32(fh, SeiContainer),
        VMSTATE_UINT8(cc, SeiContainer),
        VMSTATE_UINT16(pec, SeiContainer),
        VMSTATE_UINT64(faddr, SeiContainer),
        VMSTATE_UINT32(e, SeiContainer),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * When pending_sei load is executed, pending_sei can already contain SEIs
 * generated here in the target QEMU, for example, by state loads of zpci
 * devices. A dumb load here would place the older SEIs from the source QEMU
 * after the new SEIs. To fix this, we have pre_load() stash the new SEIs from
 * pending_sei and post_load() unstash them after the old ones.
 */
static void s390_pci_move_sei_list(SeiContainerList *dst, SeiContainerList *src)
{
    SeiContainer *sei_cont;

    while ((sei_cont = QTAILQ_FIRST(src))) {
        QTAILQ_REMOVE(src, sei_cont, link);
        QTAILQ_INSERT_TAIL(dst, sei_cont, link);
    }
}

static int s390_pcihost_pending_sei_vmstate_pre_load(void *opaque)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(opaque);

    QTAILQ_INIT(&s->pending_sei_stash);
    s390_pci_move_sei_list(&s->pending_sei_stash, &s->pending_sei);
    return 0;
}

static int s390_pcihost_pending_sei_vmstate_post_load(void *opaque,
                                                      int version_id)
{
    S390pciState *s = S390_PCI_HOST_BRIDGE(opaque);

    s390_pci_move_sei_list(&s->pending_sei, &s->pending_sei_stash);
    return 0;
}

static const VMStateDescription s390_pcihost_pending_sei_vmstate = {
    .name = TYPE_S390_PCI_HOST_BRIDGE "/pending-sei",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = s390_pcihost_pending_sei_vmstate_needed,
    .pre_load = s390_pcihost_pending_sei_vmstate_pre_load,
    .post_load = s390_pcihost_pending_sei_vmstate_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_QTAILQ_V(pending_sei, S390pciState, 1,
                         vmstate_sei_container, SeiContainer, link),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription s390_pcihost_vmstate = {
    .name = TYPE_S390_PCI_HOST_BRIDGE,
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = s390_pcihost_vmstate_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &s390_pcihost_pending_sei_vmstate,
        NULL
    }
};

static const Property phb_props[] = {
    DEFINE_PROP_BOOL("x-zpci-migr-enabled", S390pciState,
                     zpci_migr_enabled, true),
};

static void s390_pcihost_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = s390_pcihost_reset_hold;
    dc->realize = s390_pcihost_realize;
    dc->unrealize = s390_pcihost_unrealize;
    hc->pre_plug = s390_pcihost_pre_plug;
    hc->plug = s390_pcihost_plug;
    hc->unplug_request = s390_pcihost_unplug_request;
    hc->unplug = s390_pcihost_unplug;
    msi_nonbroken = true;
    device_class_set_props(dc, phb_props);
}

static const TypeInfo s390_pcihost_info = {
    .name          = TYPE_S390_PCI_HOST_BRIDGE,
    .parent        = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(S390pciState),
    .class_init    = s390_pcihost_class_init,
    .secure        = true,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_HOTPLUG_HANDLER },
        { }
    }
};

/* Return a unique bus "path" for zpci device */
static char *s390_pci_bus_get_dev_path(DeviceState *dev)
{
    S390PCIBusDevice *pbdev = S390_PCI_DEVICE(dev);
    return g_strdup_printf("uid-%04x", pbdev->uid);
}

static void s390_pcibus_class_init(ObjectClass *oc, const void *data)
{
    BusClass *bc = BUS_CLASS(oc);
    bc->get_dev_path = s390_pci_bus_get_dev_path;
}

static const TypeInfo s390_pcibus_info = {
    .name = TYPE_S390_PCI_BUS,
    .parent = TYPE_BUS,
    .instance_size = sizeof(S390PCIBus),
    /*
     * Implement get_dev_path() to provide each zpci device with a unique
     * stable UID-based bus "path". The "path" is used as part of idstr in the
     * migration stream, making idstr unique and instance_id always 0.
     * For migration to succeed, (idstr+instance_id) must match those generated
     * during QEMU start. Without unique idstr, QEMU will generate variable
     * instance_id to distinguish devices, and that instance_id can change
     * if a device is unplugged and plugged back, preventing migration.
     */
    .class_init = s390_pcibus_class_init,
    .secure = true,
};

static uint16_t s390_pci_generate_uid(S390pciState *s)
{
    uint16_t uid = 0;

    do {
        uid++;
        if (!s390_pci_find_dev_by_uid(s, uid)) {
            return uid;
        }
    } while (uid < ZPCI_MAX_UID);

    return UID_UNDEFINED;
}

static uint32_t s390_pci_generate_fid(S390pciState *s, Error **errp)
{
    uint32_t fid = 0;

    do {
        if (!s390_pci_find_dev_by_fid(s, fid)) {
            return fid;
        }
    } while (fid++ != ZPCI_MAX_FID);

    error_setg(errp, "no free fid could be found");
    return 0;
}

static void s390_pci_device_realize(DeviceState *dev, Error **errp)
{
    S390PCIBusDevice *zpci = S390_PCI_DEVICE(dev);
    S390pciState *s = s390_get_phb();

    if (!zpci->target) {
        error_setg(errp, "target must be defined");
        return;
    }

    if (s390_pci_find_dev_by_target(s, zpci->target)) {
        error_setg(errp, "target %s already has an associated zpci device",
                   zpci->target);
        return;
    }

    if (zpci->uid == UID_UNDEFINED) {
        zpci->uid = s390_pci_generate_uid(s);
        if (!zpci->uid) {
            error_setg(errp, "no free uid could be found");
            return;
        }
    } else if (s390_pci_find_dev_by_uid(s, zpci->uid)) {
        error_setg(errp, "uid %u already in use", zpci->uid);
        return;
    }

    if (!zpci->fid_defined) {
        Error *local_error = NULL;

        zpci->fid = s390_pci_generate_fid(s, &local_error);
        if (local_error) {
            error_propagate(errp, local_error);
            return;
        }
    } else if (s390_pci_find_dev_by_fid(s, zpci->fid)) {
        error_setg(errp, "fid %u already in use", zpci->fid);
        return;
    }

    zpci->state = ZPCI_FS_RESERVED;
    zpci->fmb.format = ZPCI_FMB_FORMAT;
}

static void s390_pci_device_reset_exit(Object *obj, ResetType type)
{
    S390PCIBusDevice *pbdev = S390_PCI_DEVICE(obj);

    switch (pbdev->state) {
    case ZPCI_FS_RESERVED:
        return;
    case ZPCI_FS_STANDBY:
        break;
    case ZPCI_FS_ERROR:
        /*
         * Attempt a reset to recover the device. A device in ERROR state
         * can be transitioned to ENABLED or DISABLED state via guest
         * driven actions.  Since this code path is also executed on
         * subsystem_reset() and the expected state of a configured device
         * after subsystem_reset() is to be in a DISABLED state, we need to
         * transition from ERROR to DISABLED.
         *
         * Linux guests drive the state transition from ERROR to DISABLED
         * via CLP_SET_DISABLE_PCI_FN. So it should be safe to transition
         * from ERROR to DISABLED state.
         */
        pci_device_reset(pbdev->pdev);
        /* fallthrough */
    default:
        pbdev->fh &= ~FH_MASK_ENABLE;
        pbdev->state = ZPCI_FS_DISABLED;
        break;
    }

    if (pbdev->interp) {
        /* Interpreted devices were using interrupt forwarding */
        s390_pci_kvm_aif_disable(pbdev);
    } else if (pbdev->summary_ind) {
        pci_dereg_irqs(pbdev);
    }
    if (pbdev->iommu_enabled) {
        pci_dereg_ioat(pbdev);
    }

    fmb_timer_free(pbdev);
}

static void s390_pci_get_fid(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    const Property *prop = opaque;
    uint32_t *ptr = object_field_prop_ptr(obj, prop);

    visit_type_uint32(v, name, ptr, errp);
}

static void s390_pci_set_fid(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    S390PCIBusDevice *zpci = S390_PCI_DEVICE(obj);
    const Property *prop = opaque;
    uint32_t *ptr = object_field_prop_ptr(obj, prop);

    if (!visit_type_uint32(v, name, ptr, errp)) {
        return;
    }
    zpci->fid_defined = true;
}

static const PropertyInfo s390_pci_fid_propinfo = {
    .type = "uint32",
    .qapi_type = &uint32_type_info,
    .description = "zpci_fid",
    .get = s390_pci_get_fid,
    .set = s390_pci_set_fid,
};

#define DEFINE_PROP_S390_PCI_FID(_n, _s, _f) \
    DEFINE_PROP(_n, _s, _f, s390_pci_fid_propinfo, uint32_t)

static const Property s390_pci_device_properties[] = {
    DEFINE_PROP_UINT16("uid", S390PCIBusDevice, uid, UID_UNDEFINED),
    DEFINE_PROP_S390_PCI_FID("fid", S390PCIBusDevice, fid),
    DEFINE_PROP_STRING("target", S390PCIBusDevice, target),
    DEFINE_PROP_BOOL("interpret", S390PCIBusDevice, interp, true),
    DEFINE_PROP_BOOL("forwarding-assist", S390PCIBusDevice, forwarding_assist,
                     true),
    DEFINE_PROP_BOOL("relaxed-translation", S390PCIBusDevice, rtr_avail,
                     true),
};

static int s390_pci_device_pre_load(void *opaque)
{
    S390PCIBusDevice *pbdev = S390_PCI_DEVICE(opaque);
    S390PCIBusDevice *found_pbdev;

    /*
     * Because state loading can change pbdev->idx make sure pbdev is removed
     * from the table before that happens. The table type used stores a pointer
     * to pbdev->idx and becomes corrupt if idx is changed from outside. But be
     * careful to not remove instead another pbdev whose state might have been
     * loaded earlier and that got assigned this idx value and had therefore
     * already replaced our pbdev in the table. post_load() will reinsert our
     * pbdev into the table. (found_pbdev could even be 0 if a previous
     * vmstate_load_vmsd() on this device failed before reaching post_load().)
     */
    found_pbdev = g_hash_table_lookup(s390_get_phb()->zpci_table, &pbdev->idx);
    if (found_pbdev == pbdev) {
        g_hash_table_remove(s390_get_phb()->zpci_table, &pbdev->idx);
    }

    return 0;
}

static bool s390_pci_device_post_load_errp(void *opaque, int version_id,
                                           Error **errp)
{
    S390PCIBusDevice *pbdev = S390_PCI_DEVICE(opaque);

    /*
     * Guard against the scenario that s390_pcihost_plug() of the target PCI
     * device succeeded in the source QEMU, but failed on this destination
     * QEMU, before migration state load. In this case we'll find !pbdev->pdev
     * but the pbdev->state != ZPCI_FS_RESERVED as just loaded from the stream.
     * Such value combination is invalid and migration should fail.
     */
    if (pbdev->state != ZPCI_FS_RESERVED && !pbdev->pdev) {
        error_setg(errp, "zpci device uid 0x%x state %d has no PCI device",
                   pbdev->uid, pbdev->state);
        return false;
    }

    pbdev->zpci_fn.fid = pbdev->fid;
    pbdev->zpci_fn.uid = pbdev->uid;

    /*
     * Now that pbdev->idx has been loaded, use it to place pbdev back into
     * the table. This may replace a different not-yet-state-loaded pbdev,
     * but pre_load() handles this case.
     */
    g_hash_table_replace(s390_get_phb()->zpci_table, &pbdev->idx, pbdev);

    /*
     * Regenerate IOMMU state, including IOTLB contents and QEMU memory regions.
     */
    if (pbdev->iommu_enabled) {
        if (!pbdev->iommu) {
            error_setg(errp, "iommu is NULL");
            return false;
        }
        if (!s390_pci_ioat_validate(pbdev, pbdev->pba, pbdev->pal,
                                    pbdev->g_iota, errp)) {
            error_prepend(errp, "migration stream error: ");
            return false;
        }
        if (s390_pci_is_translation_enabled(pbdev->g_iota)) {
            s390_pci_iommu_enable(pbdev);
            s390_pci_ioat_replay(pbdev);
        } else {
            /*
             * TODO: if/when either emulated devices are allowed to set
             * rtr_avail or migration of VFIO devices is added, this path
             * will need to call s390_pci_iommu_direct_map_enable(pbdev).
             */
            g_assert_not_reached();
        }
    }

    /*
     * Guest sets fmb_addr by mpcifc.ZPCI_MOD_FC_SET_MEASURE instruction,
     * whose handler consequently starts fmb_timer. We may need to restart it.
     */
    if (pbdev->fmb_addr) {
        if (pbdev->fmb_timer) {
            error_setg(errp, "fmb_timer is not NULL");
            return false;
        }
        if (!pbdev->pci_group) {
            error_setg(errp, "pci_group is NULL");
            return false;
        }
        pbdev->fmb_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                        fmb_update, pbdev);
        s390_pci_schedule_fmb_timer(pbdev,
                                    qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
    return true;
}

static const VMStateDescription s390_pci_device_vmstate = {
    .name = TYPE_S390_PCI_DEVICE,
    .version_id = 1,
    .minimum_version_id = 1,
    .priority = MIG_PRI_IOMMU,
    .pre_load = s390_pci_device_pre_load,
    .post_load_errp = s390_pci_device_post_load_errp,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(state, S390PCIBusDevice),
        VMSTATE_UINT16(uid, S390PCIBusDevice),
        VMSTATE_UINT32(idx, S390PCIBusDevice),
        VMSTATE_UINT32(fh, S390PCIBusDevice),
        VMSTATE_UINT32(fid, S390PCIBusDevice),
        VMSTATE_BOOL(fid_defined, S390PCIBusDevice),
        VMSTATE_UINT64(fmb_addr, S390PCIBusDevice),
        VMSTATE_UINT32(fmb.format, S390PCIBusDevice),
        VMSTATE_UINT32(fmb.sample, S390PCIBusDevice),
        VMSTATE_UINT64(fmb.last_update, S390PCIBusDevice),
        VMSTATE_UINT64_ARRAY(fmb.counter, S390PCIBusDevice,
                ARRAY_SIZE(((S390PCIBusDevice *)0)->fmb.counter)),
        VMSTATE_UINT64(fmb.fmt0.dma_rbytes, S390PCIBusDevice),
        VMSTATE_UINT64(fmb.fmt0.dma_wbytes, S390PCIBusDevice),
        VMSTATE_UINT8(isc, S390PCIBusDevice),
        VMSTATE_UINT16(noi, S390PCIBusDevice),
        VMSTATE_UINT8(sum, S390PCIBusDevice),
        VMSTATE_UINT8(pft, S390PCIBusDevice),
        VMSTATE_UINT64(routes.adapter.ind_addr, S390PCIBusDevice),
        VMSTATE_UINT64(routes.adapter.summary_addr, S390PCIBusDevice),
        VMSTATE_UINT64(routes.adapter.ind_offset, S390PCIBusDevice),
        VMSTATE_UINT32(routes.adapter.summary_offset, S390PCIBusDevice),
        VMSTATE_UINT32(routes.adapter.adapter_id, S390PCIBusDevice),
        VMSTATE_BOOL(iommu_enabled, S390PCIBusDevice),
        VMSTATE_UINT64(g_iota, S390PCIBusDevice),
        VMSTATE_UINT64(pba, S390PCIBusDevice),
        VMSTATE_UINT64(pal, S390PCIBusDevice),
        VMSTATE_PTR_TO_IND_ADDR(summary_ind, S390PCIBusDevice),
        VMSTATE_PTR_TO_IND_ADDR(indicator, S390PCIBusDevice),
        VMSTATE_BOOL(unplug_requested, S390PCIBusDevice),
        VMSTATE_BOOL(interp, S390PCIBusDevice),
        VMSTATE_BOOL(forwarding_assist, S390PCIBusDevice),
        VMSTATE_BOOL(aif, S390PCIBusDevice),
        VMSTATE_BOOL(rtr_avail, S390PCIBusDevice),
        VMSTATE_END_OF_LIST()
    }
};

static void s390_pci_device_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "zpci device";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    rc->phases.exit = s390_pci_device_reset_exit;
    dc->bus_type = TYPE_S390_PCI_BUS;
    dc->realize = s390_pci_device_realize;
    device_class_set_props(dc, s390_pci_device_properties);
    dc->vmsd = &s390_pci_device_vmstate;
}

static const TypeInfo s390_pci_device_info = {
    .name = TYPE_S390_PCI_DEVICE,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(S390PCIBusDevice),
    .class_init = s390_pci_device_class_init,
    .secure = true,
};

static const TypeInfo s390_pci_iommu_info = {
    .name = TYPE_S390_PCI_IOMMU,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(S390PCIIOMMU),
    .secure = true,
};

static void s390_iommu_memory_region_class_init(ObjectClass *klass,
                                                const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = s390_translate_iommu;
    imrc->replay = s390_pci_iommu_replay;
}

static const TypeInfo s390_iommu_memory_region_info = {
    .parent = TYPE_IOMMU_MEMORY_REGION,
    .name = TYPE_S390_IOMMU_MEMORY_REGION,
    .class_init = s390_iommu_memory_region_class_init,
};

static void s390_pci_register_types(void)
{
    type_register_static(&s390_pcihost_info);
    type_register_static(&s390_pcibus_info);
    type_register_static(&s390_pci_device_info);
    type_register_static(&s390_pci_iommu_info);
    type_register_static(&s390_iommu_memory_region_info);
}

type_init(s390_pci_register_types)
