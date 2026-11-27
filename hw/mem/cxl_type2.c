#include "qemu/osdep.h"

#include <errno.h>
#include <sys/types.h>

#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_device.h"
#include "hw/pci/pci.h"
#include "hw/pci/msix.h"
#include "hw/qdev-properties.h"
#include "sysemu/hostmem.h"
#include "trace.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "block/aio-wait.h"
#include "sysemu/iothread.h"

#define DWORD_BYTE 4

/* Safety net to ensure that size macro isn't stale */
QEMU_BUILD_BUG_ON(sizeof(struct cxl_accel_msg_hdr) !=
                  CXL_ACCEL_SOCKET_HDR_SIZE);

/* Default CDAT entries for a memory region */
enum {
    CT3_CDAT_DSMAS,
    CT3_CDAT_DSLBIS0,
    CT3_CDAT_DSLBIS1,
    CT3_CDAT_DSLBIS2,
    CT3_CDAT_DSLBIS3,
    CT3_CDAT_DSEMTS,
    CT3_CDAT_NUM_ENTRIES
};

static bool cxl_doe_cdat_rsp(DOECap *doe_cap)
{
    CDATObject *cdat = &CXL_ACCEL(doe_cap->pdev)->parent_obj.cxl_cstate.cdat;
    uint16_t ent;
    void *base;
    uint32_t len;
    CDATReq *req = pcie_doe_get_write_mbox_ptr(doe_cap);
    CDATRsp rsp;

    assert(cdat->entry_len);

    /* Discard if request length mismatched */
    if (pcie_doe_get_obj_len(req) < DIV_ROUND_UP(sizeof(CDATReq), DWORD_BYTE)) {
        return false;
    }

    ent = req->entry_handle;
    base = cdat->entry[ent].base;
    len = cdat->entry[ent].length;

    rsp = (CDATRsp) {
        .header = {
            .vendor_id = CXL_VENDOR_ID,
            .data_obj_type = CXL_DOE_TABLE_ACCESS,
            .reserved = 0x0,
            .length = DIV_ROUND_UP((sizeof(rsp) + len), DWORD_BYTE),
        },
        .rsp_code = CXL_DOE_TAB_RSP,
        .table_type = CXL_DOE_TAB_TYPE_CDAT,
        .entry_handle = (ent < cdat->entry_len - 1) ?
                        ent + 1 : CXL_DOE_TAB_ENT_MAX,
    };

    memcpy(doe_cap->read_mbox, &rsp, sizeof(rsp));
    memcpy(doe_cap->read_mbox + DIV_ROUND_UP(sizeof(rsp), DWORD_BYTE), base,
           len);

    doe_cap->read_mbox_len += rsp.header.length;

    return true;
}

static uint32_t ct2d_config_read(PCIDevice *pci_dev, uint32_t addr, int size)
{
    CXLAccelDev *ct2d = CXL_ACCEL(pci_dev);
    uint32_t val;

    if (pcie_doe_read_config(&ct2d->parent_obj.doe_cdat, addr, size, &val)) {
        return val;
    }

    return pci_default_read_config(pci_dev, addr, size);
}

static void ct2d_config_write(PCIDevice *pci_dev, uint32_t addr, uint32_t val,
                              int size)
{
    CXLAccelDev *ct2d = CXL_ACCEL(pci_dev);

    pcie_doe_write_config(&ct2d->parent_obj.doe_cdat, addr, val, size);
    pci_default_write_config(pci_dev, addr, val, size);
    pcie_aer_write_config(pci_dev, addr, val, size);
}

/*
 * Null value of all Fs suggested by IEEE RA guidelines for use of
 * EU, OUI and CID
 */
#define UI64_NULL (~(0ULL))

static void build_dvsecs(CXLAccelDev *ct2d)
{
    CXLType3Dev *parent = &ct2d->parent_obj;
    CXLComponentState *cxl_cstate = &parent->cxl_cstate;
    uint8_t *dvsec;
    uint32_t range1_size_hi, range1_size_lo,
        range1_base_hi = 0, range1_base_lo = 0, range2_size_hi = 0,
        range2_size_lo = 0, range2_base_hi = 0, range2_base_lo = 0;

    /*
     * Volatile memory is mapped as (0x0)
     * Persistent memory is mapped at (volatile->size)
     */
    if (parent->hostvmem) {
        range1_size_hi = parent->hostvmem->size >> 32;
        range1_size_lo =
            (2 << 5) | (2 << 2) | 0x3 | (parent->hostvmem->size & 0xF0000000);
        if (parent->hostpmem) {
            range2_size_hi = parent->hostpmem->size >> 32;
            range2_size_lo = (2 << 5) | (2 << 2) | 0x3 |
                             (parent->hostpmem->size & 0xF0000000);
        }
    } else {
        range1_size_hi = parent->hostpmem->size >> 32;
        range1_size_lo =
            (2 << 5) | (2 << 2) | 0x3 | (parent->hostpmem->size & 0xF0000000);
    }

    dvsec = (uint8_t *)&(CXLDVSECDevice){
        .cap = 0x1f, /* cxl.cache | cxl.io | cxl.mem */
        .ctrl = 0x2,
        .status2 = 0x2,
        .range1_size_hi = range1_size_hi,
        .range1_size_lo = range1_size_lo,
        .range1_base_hi = range1_base_hi,
        .range1_base_lo = range1_base_lo,
        .range2_size_hi = range2_size_hi,
        .range2_size_lo = range2_size_lo,
        .range2_base_hi = range2_base_hi,
        .range2_base_lo = range2_base_lo,
    };
    cxl_component_create_dvsec(
        cxl_cstate, CXL3_TYPE2_DEVICE, PCIE_CXL_DEVICE_DVSEC_LENGTH,
        PCIE_CXL_DEVICE_DVSEC, PCIE_CXL2_DEVICE_DVSEC_REVID, dvsec);

    dvsec = (uint8_t *)&(CXLDVSECRegisterLocator){
        .rsvd = 0,
        .reg0_base_lo = RBI_COMPONENT_REG | CXL_COMPONENT_REG_BAR_IDX,
        .reg0_base_hi = 0,
        .reg1_base_lo = RBI_CXL_DEVICE_REG | CXL_DEVICE_REG_BAR_IDX,
        .reg1_base_hi = 0,
    };
    cxl_component_create_dvsec(cxl_cstate, CXL3_TYPE2_DEVICE,
                               REG_LOC_DVSEC_LENGTH, REG_LOC_DVSEC,
                               REG_LOC_DVSEC_REVID, dvsec);
    dvsec = (uint8_t *)&(CXLDVSECDeviceGPF){
        .phase2_duration = 0x603, /* 3 seconds */
        .phase2_power = 0x33,     /* 0x33 miliwatts */
    };
    cxl_component_create_dvsec(cxl_cstate, CXL3_TYPE2_DEVICE,
                               GPF_DEVICE_DVSEC_LENGTH, GPF_DEVICE_DVSEC,
                               GPF_DEVICE_DVSEC_REVID, dvsec);

    dvsec = (uint8_t *)&(CXLDVSECPortFlexBus){
        .cap = 0x26,                     /* 68B, IO, Mem, non-MLD */
        .ctrl = 0x02,                    /* IO always enabled */
        .status = 0x26,                  /* same as capabilities */
        .rcvd_mod_ts_data_phase1 = 0xef, /* WTF? */
    };
    cxl_component_create_dvsec(
        cxl_cstate, CXL3_TYPE2_DEVICE, PCIE_FLEXBUS_PORT_DVSEC_LENGTH_2_0,
        PCIE_FLEXBUS_PORT_DVSEC, PCIE_FLEXBUS_PORT_DVSEC_REVID_2_0, dvsec);
}

/*
 * Peer link status DVSEC (layout in cxl_device.h). Built by hand rather than
 * with cxl_component_create_dvsec(), which stamps the CXL consortium vendor
 * ID on everything. This one is vendor-defined, so it carries the device's
 * own PCI vendor ID and sits at a fixed offset the driver doesn't depend on.
 */
static void build_link_dvsec(PCIDevice *pdev)
{
    uint16_t off = CXL_ACCEL_LINK_DVSEC_OFFSET;

    pcie_add_capability(pdev, PCI_EXT_CAP_ID_DVSEC, 1, off,
                        CXL_ACCEL_LINK_DVSEC_LENGTH);
    pci_set_long(pdev->config + off + PCIE_DVSEC_HEADER1_OFFSET,
                 (CXL_ACCEL_LINK_DVSEC_LENGTH << 20) |
                     pci_get_word(pdev->config + PCI_VENDOR_ID));
    pci_set_word(pdev->config + off + PCIE_DVSEC_ID_OFFSET,
                 CXL_ACCEL_LINK_DVSEC_ID);
    /* Mark the enable bit as writable */
    pdev->wmask[off + CXL_ACCEL_LINK_DVSEC_CTRL] = CXL_ACCEL_LINK_CTRL_IRQ_EN;
}

static DOEProtocol doe_cdat_prot[] = {
    { CXL_VENDOR_ID, CXL_DOE_TABLE_ACCESS, cxl_doe_cdat_rsp }, {}
};

static Property cxl_accel_props[] = {
    DEFINE_PROP_STRING("socket-path", CXLAccelDev, socket_path),

    DEFINE_PROP_STRING("socket-role", CXLAccelDev, socket_role_str),

    /*
     * Optional. The transport needs an event loop separate from the main
     * loop; realize() creates a private one when this is not set.
     */
    DEFINE_PROP_LINK("iothread", CXLAccelDev, iothread, TYPE_IOTHREAD,
                     IOThread *),

    DEFINE_PROP_END_OF_LIST(),
};

static uint64_t ct2d_get_lsa_size(CXLAccelDev *ct2d)
{
    return get_lsa_size(&ct2d->parent_obj);
}

static uint64_t ct2d_get_lsa(CXLAccelDev *ct2d, void *buf, uint64_t size,
                             uint64_t offset)
{
    return get_lsa(&ct2d->parent_obj, buf, size, offset);
}

static void ct2d_set_lsa(CXLAccelDev *ct2d, const void *buf, uint64_t size,
                         uint64_t offset)
{
    set_lsa(&ct2d->parent_obj, buf, size, offset);
}

static bool ct2d_set_cacheline(CXLAccelDev *ct2d, uint64_t dpa_offset,
                               uint8_t *data)
{
    return set_cacheline(&ct2d->parent_obj, dpa_offset, data);
}

#define CXL_GMER_VALID_CHANNEL   BIT(0)
#define CXL_GMER_VALID_RANK      BIT(1)
#define CXL_GMER_VALID_DEVICE    BIT(2)
#define CXL_GMER_VALID_COMPONENT BIT(3)

#define CXL_DRAM_VALID_CHANNEL         BIT(0)
#define CXL_DRAM_VALID_RANK            BIT(1)
#define CXL_DRAM_VALID_NIBBLE_MASK     BIT(2)
#define CXL_DRAM_VALID_BANK_GROUP      BIT(3)
#define CXL_DRAM_VALID_BANK            BIT(4)
#define CXL_DRAM_VALID_ROW             BIT(5)
#define CXL_DRAM_VALID_COLUMN          BIT(6)
#define CXL_DRAM_VALID_CORRECTION_MASK BIT(7)

/* Fixed retry interval for device-side reconnect; no backoff, no cap */
#define CXL_ACCEL_RECONNECT_INTERVAL_MS 500
/* Throttle "still trying to reconnect" warnings to roughly every 10s */
#define CXL_ACCEL_RECONNECT_WARN_EVERY 20

/* Define prototypes up front to avoid dependency hell */
static void cxl_accel_rearm_socket(CXLAccelDev *ct2d);
static void cxl_accel_close_peer(CXLAccelDev *ct2d, bool reconnect);
static void cxl_accel_read_cb(void *opaque);
static void cxl_accel_write_cb(void *opaque);
static void cxl_accel_link_up(CXLAccelDev *ct2d);
static void cxl_accel_arm_reconnect_timer(CXLAccelDev *ct2d);
static void cxl_accel_device_try_connect(CXLAccelDev *ct2d, Error **errp);
static void cxl_accel_reconnect_timer_cb(void *opaque);

/*
 * Frame to be transmitted over sockets. `data` contains both the serialized
 * cxl_accel_msg_hdr struct and the payload bytes (if applicable). `len`
 * is the total length of data. For a given header `hdr`, we set
 * `len = sizeof(struct cxl_accel_msg_hdr) + hdr.payload_len`. Every frame
 * will be heap-allocated and pushed to the `tx_queue`. The frames will
 * be sent and the transaction queue emptied when the socket is writable (see
 * write_cb() for details). Make this dynamically sized to avoid unnecessarily
 * filling the queue with data[CXL_ACCEL_SOCKET_MAX_PAYLOAD] objects
 */
struct CXLAccelTxFrame {
    size_t len;
    uint8_t data[];
};

/*
 * Drop all queued frames and reset the in-progress send offset.
 * g_queue_clear_full() would do this in one call, but it isn't available
 * until glib 2.60 and QEMU's minimum is 2.56.
 *
 * Caller must hold tx_lock.
 */
static void cxl_accel_clear_tx_queue(CXLAccelDev *ct2d)
{
    CXLAccelTxFrame *frame;

    while ((frame = g_queue_pop_head(&ct2d->tx_queue))) {
        g_free(frame);
    }
}

/*
 * Drop the frame currently being transmitted, if any. Only the transport
 * IOThread owns tx_inflight, so this must not be called from anywhere else.
 */
static void cxl_accel_drop_inflight(CXLAccelDev *ct2d)
{
    g_clear_pointer(&ct2d->tx_inflight, g_free);
    ct2d->tx_pos = 0;
}

/*
 * Set up fd handlers according to whether anything is queued to send
 *
 * The handlers belong to the transport IOThread's AioContext, never the main
 * loop's. A vCPU thread blocked on a peer round trip must not be the thread
 * responsible for servicing that peer's traffic, or the two deadlock.
 *
 * Rearming is deliberately confined to the IOThread. aio_set_fd_handler() is
 * safe to call cross-thread, but it is last-writer-wins, and this function
 * reads tx_queue to decide which handlers to install; letting two threads
 * race here would install handlers that disagree with the queue's state.
 */
static void cxl_accel_rearm_socket(CXLAccelDev *ct2d)
{
    bool tx_pending;

    if (ct2d->sockfd < 0) {
        return;
    }

    if (ct2d->connect_pending) {
        aio_set_fd_handler(ct2d->ctx, ct2d->sockfd, NULL, cxl_accel_write_cb,
                           NULL, NULL, ct2d);
        return;
    }

    WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
    {
        tx_pending = !g_queue_is_empty(&ct2d->tx_queue);
    }

    if (tx_pending) {
        /* enable both reading and writing */
        aio_set_fd_handler(ct2d->ctx, ct2d->sockfd, cxl_accel_read_cb,
                           cxl_accel_write_cb, NULL, NULL, ct2d);
    } else {
        /* no transmission, only reading */
        aio_set_fd_handler(ct2d->ctx, ct2d->sockfd, cxl_accel_read_cb, NULL,
                           NULL, NULL, ct2d);
    }
}

/*
 * Resolve a pending request with STATUS_ERR_CONN and wake its waiter, if any.
 * The memsize handshake has no requester left to read the result and free the
 * tag, so its tag is released here instead.
 *
 * Caller must hold req_lock.
 */
static void cxl_accel_fail_req(CXLAccelOutstandingReq *req)
{
    req->state = CXL_ACCEL_REQ_COMPLETE;
    req->completion_status = STATUS_ERR_CONN;
    qemu_event_set(&req->complete);

    if (req->opcode == OP_SPECIAL) {
        req->state = CXL_ACCEL_REQ_FREE;
    }
}

/*
 * Invalidate all pending requests, setting the status field to STATUS_ERR_CONN
 *
 * The motivation for this is handling the case when the connection drops after
 * the peer sends a completion but before this device can read the response off
 * the socket. If this happens, the device is unable to recover the completion
 * response and should inform the requester that the transaction failed.
 *
 * Note that we shouldn't mark these tags as free. If we did, another
 * transaction could be allocated the same tag and populate the table entry,
 * thereby fooling the original into thinking their request was successful. The
 * only mechanism for freeing tags is cxl_accel_tag_free(), which should be
 * invoked after the caller is finished processing the completed response.
 *
 * Each invalidated entry is also signalled, since a vCPU thread may be stuck
 * in cxl_accel_mmio_access() waiting on it. Without the wakeup, a dropped link
 * hangs that thread forever. The `state` change and the event_set have to
 * happen in the same req_lock critical section as each other, or a concurrent
 * qemu_event_reset() in cxl_accel_tag_alloc() could clobber the wakeup.
 */
static void cxl_accel_invalidate_pending_reqs(CXLAccelDev *ct2d)
{
    CXLAccelOutstandingReq *req;

    QEMU_LOCK_GUARD(&ct2d->req_lock);
    for (int i = 1; i < CXL_ACCEL_TAG_COUNT; i++) {
        req = &ct2d->outstanding[i];
        if (req->state == CXL_ACCEL_REQ_PENDING) {
            cxl_accel_fail_req(req);
        }
    }
}

/*
 * Recompute the guest-visible link status from the transport state and, if
 * it changed, bump the generation and kick link_bh to publish it. Called by
 * whichever thread changed peer_connected or peer_memsize. This is usually the
 * IOThread, but also the main thread when realize connects synchronously,
 * hence the cmpxchg.
 */
static void cxl_accel_update_link_status(CXLAccelDev *ct2d)
{
    uint32_t flags = 0;
    uint32_t old, new, seen;

    if (ct2d->peer_connected) {
        flags |= CXL_ACCEL_LINK_STS_CONNECTED;
        if (qatomic_read(&ct2d->peer_memsize)) {
            flags |= CXL_ACCEL_LINK_STS_READY;
        }
    }

    old = qatomic_read(&ct2d->link_status);
    for (;;) {
        if ((old & CXL_ACCEL_LINK_STS_FLAGS_MASK) == flags) {
            return; /* no change to link status */
        }
        /* Increment the link counter and merge in new flags */
        new = (((old >> CXL_ACCEL_LINK_STS_GEN_SHIFT) + 1)
               << CXL_ACCEL_LINK_STS_GEN_SHIFT) |
              flags;
        seen = qatomic_cmpxchg(&ct2d->link_status, old, new);
        if (seen == old) {
            break;
        }
        old = seen;
    }

    trace_cxl_accel_link_status(ct2d->socket_path, new);
    if (ct2d->link_bh) {
        qemu_bh_schedule(ct2d->link_bh);
    }
}

/*
 * Publish link_status into config space and raise the link vector. Runs on
 * the main loop under the BQL, which is what guards both config space and
 * the MSI-X table/PBA against concurrent guest writes.
 */
static void cxl_accel_link_bh_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;
    PCIDevice *pdev = PCI_DEVICE(ct2d);
    uint8_t *dvsec = pdev->config + CXL_ACCEL_LINK_DVSEC_OFFSET;
    uint32_t status = qatomic_read(&ct2d->link_status);

    if (pci_get_long(dvsec + CXL_ACCEL_LINK_DVSEC_STATUS) == status) {
        return; /* no change in status, forgo notification */
    }
    pci_set_long(dvsec + CXL_ACCEL_LINK_DVSEC_STATUS, status);

    /* Notify, if interrupts are enabled */
    if (pci_get_word(dvsec + CXL_ACCEL_LINK_DVSEC_CTRL) &
        CXL_ACCEL_LINK_CTRL_IRQ_EN) {
        msix_notify(pdev, CXL_ACCEL_LINK_MSIX_VEC);
    }
}

/*
 * Close socket resources after error, peer closure, or teardown
 *
 * Discern whether to schedule a device-side reconnect attempt
 * after tearing down state. Must be false when called from teardown paths
 * (cxl_accel_cleanup_socket_state), since re-arming a timer on an object
 * that's being destroyed would be a use-after-free risk.
 *
 * Runs on the transport IOThread, which owns sockfd and the fd handlers.
 */
static void cxl_accel_close_peer(CXLAccelDev *ct2d, bool should_reconnect)
{
    if (ct2d->sockfd >= 0) {
        aio_set_fd_handler(ct2d->ctx, ct2d->sockfd, NULL, NULL, NULL, NULL,
                           NULL);
        close(ct2d->sockfd);
        ct2d->sockfd = -1;
    }

    ct2d->peer_connected = false;
    ct2d->connect_pending = false;
    ct2d->rx_len = 0;

    /*
     * Zero out peer_memsize, blocking any remote access on the new connection
     * until the new handshake completes.
     *
     * NOTE: Unsure if this is needed, but it's a good safety check.
     * If later on we have multiple devices (each with different sizes)
     * connecting to the same host, this is necessary to guard against stale
     * memsizes.
     */
    qatomic_set(&ct2d->peer_memsize, 0);
    cxl_accel_update_link_status(ct2d);

    /*
     * Destroy both queued and pending transactions. Requests are invalidated
     * before the queue is cleared so that the two locks are taken in the
     * req_lock->tx_lock lock order used everywhere else
     */
    cxl_accel_invalidate_pending_reqs(ct2d);
    WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
    {
        cxl_accel_clear_tx_queue(ct2d);
    }
    cxl_accel_drop_inflight(ct2d);

    if (should_reconnect) {
        WITH_QEMU_LOCK_GUARD(&ct2d->req_lock)
        {
            ct2d->curr_conn_id++;
        }
        if (ct2d->socket_role == CXL_ACCEL_SOCKET_ROLE_DEVICE) {
            cxl_accel_arm_reconnect_timer(ct2d);
        }
    }
}

/* Validate received message header and prepare full frame */
static bool cxl_accel_frame_ready(const struct cxl_accel_msg_hdr *hdr,
                                  size_t *frame_len)
{
    switch (hdr->opcode) {
    case OP_READ:
        /* Ensure requested read length is valid (no empty reads) */
        if (hdr->payload_len == 0 ||
            hdr->payload_len > CXL_ACCEL_SOCKET_MAX_PAYLOAD) {
            return false;
        }
        *frame_len = sizeof(*hdr);
        return true;

    case OP_WRITE:
        /* Ensure write payload length is valid (no empty writes) */
        if (hdr->payload_len == 0 ||
            hdr->payload_len > CXL_ACCEL_SOCKET_MAX_PAYLOAD) {
            return false;
        }
        *frame_len = sizeof(*hdr) + hdr->payload_len;
        return true;

    case OP_COMPLETION:
        /*
         * Ensure length isn't too big
         * hdr->payload_len == 0 is permissible (write completion),
         */
        if (hdr->payload_len > CXL_ACCEL_SOCKET_MAX_PAYLOAD) {
            return false;
        }
        *frame_len = sizeof(*hdr) + hdr->payload_len;
        return true;

    case OP_SPECIAL:
        /* payload should be one uint64_t carrying peer's memory size */
        if (hdr->payload_len != 8) {
            return false;
        }
        *frame_len = sizeof(*hdr) + hdr->payload_len;
        return true;

    default:
        return false; /* unrecognized opcode */
    }
}

/* Consume len bytes from the receive buffer */
static void cxl_accel_consume_rx(CXLAccelDev *ct2d, size_t len)
{
    if (len >= ct2d->rx_len) {
        ct2d->rx_len = 0; /* entire array is now available */
        return;
    }

    memmove(ct2d->rx_buf, ct2d->rx_buf + len, ct2d->rx_len - len);
    ct2d->rx_len -= len;
}

/*
 * Determine guest address space and starting offset for a [dpa_offset,
 * dpa_offset + len) access. The underlying memory region
 * (volatile/permanent) is determined by dpa_offset.
 */
static bool cxl_accel_dpa_to_as(CXLAccelDev *ct2d, uint64_t dpa_offset,
                                uint32_t len, AddressSpace **as,
                                uint64_t *as_offset)
{
    MemoryRegion *vmr = NULL, *pmr = NULL;
    CXLType3Dev *parent = &ct2d->parent_obj;
    uint64_t vmem_size;

    if (parent->hostvmem) {
        vmr = host_memory_backend_get_memory(parent->hostvmem);
    }
    if (parent->hostpmem) {
        pmr = host_memory_backend_get_memory(parent->hostpmem);
    }

    if (!vmr && !pmr) {
        trace_cxl_accel_dpa_reject(dpa_offset, len, parent->cxl_dstate.mem_size,
                                   !!vmr, !!pmr, "no-backend");
        return false;
    }

    /*
     * Check that transaction is nontrivial and not OOB
     * NOTE: dpa_offset + len < dpa_offset checks if the LHS overflows uint64_t
     * Do not consolidate the first two statements into len <= 0
     */
    if (len == 0 || dpa_offset + len < dpa_offset ||
        dpa_offset + len > parent->cxl_dstate.mem_size) {
        trace_cxl_accel_dpa_reject(dpa_offset, len, parent->cxl_dstate.mem_size,
                                   !!vmr, !!pmr, "oob");
        return false;
    }

    if (!vmr) {
        *as = &parent->hostpmem_as;
        *as_offset = dpa_offset;
        return true;
    }

    /*
     * Attach volatile/permanent memdev depending on device offset. A range
     * straddling the boundary between the two isn't supported.
     */
    vmem_size = memory_region_size(vmr);
    if (dpa_offset + len <= vmem_size) {
        *as = &parent->hostvmem_as;
        *as_offset = dpa_offset;
        return true;
    }
    if (dpa_offset >= vmem_size) {
        *as = &parent->hostpmem_as;
        *as_offset = dpa_offset - vmem_size;
        return true;
    }
    trace_cxl_accel_dpa_reject(dpa_offset, len, parent->cxl_dstate.mem_size,
                               !!vmr, !!pmr, "straddle");
    return false;
}

/* Read len bytes at dpa_offset from the current device's address region */
bool cxl_accel_read_mem(CXLAccelDev *ct2d, uint64_t dpa_offset, uint32_t len,
                        uint8_t *data)
{
    AddressSpace *as;
    uint64_t as_offset;

    if (!cxl_accel_dpa_to_as(ct2d, dpa_offset, len, &as, &as_offset)) {
        return false;
    }

    /* TODO: Should there be any difference between D2H and H2D reads? */
    return address_space_read(as, as_offset, MEMTXATTRS_UNSPECIFIED, data,
                              len) == MEMTX_OK;
}

/* Write len bytes of data to dpa_offset in the device's address region */
bool cxl_accel_write_mem(CXLAccelDev *ct2d, uint64_t dpa_offset, uint32_t len,
                         const uint8_t *data)
{
    AddressSpace *as;
    uint64_t as_offset;

    if (!cxl_accel_dpa_to_as(ct2d, dpa_offset, len, &as, &as_offset)) {
        return false;
    }

    return address_space_write(as, as_offset, MEMTXATTRS_UNSPECIFIED, data,
                               len) == MEMTX_OK;
}

/*
 * Executes the operation present in *hdr
 * Generates completion packet and adds to tx_queue, if necessary
 *
 * Runs on the transport IOThread. Servicing a peer request here never blocks
 * and never re-enters the forwarding path: cxl_accel_dpa_to_as() resolves to
 * this device's own memory backends, not to the machine's CXL window, so the
 * two guests cannot form a cycle through each other.
 */
static bool cxl_accel_handle_frame(CXLAccelDev *ct2d,
                                   const struct cxl_accel_msg_hdr *hdr,
                                   const uint8_t *payload)
{
    struct cxl_accel_msg_hdr rsp = {
        .opcode = OP_COMPLETION,
        .tag = hdr->tag,
        .offset = hdr->offset,
        .status = STATUS_OK,
        .payload_len = 0,
    };
    g_autofree uint8_t *rsp_payload = NULL;

    switch (hdr->opcode) {
    case OP_READ:
        trace_cxl_accel_frame_read(hdr->tag, hdr->offset, hdr->payload_len);
        rsp.payload_len = hdr->payload_len;
        rsp_payload = g_malloc(hdr->payload_len);
        if (!cxl_accel_read_mem(ct2d, hdr->offset, hdr->payload_len,
                                rsp_payload)) {
            rsp.status = STATUS_ERR_IO;
            rsp.payload_len = 0;
        }
        break;

    case OP_WRITE:
        trace_cxl_accel_frame_write(hdr->tag, hdr->offset, hdr->payload_len);
        if (!cxl_accel_write_mem(ct2d, hdr->offset, hdr->payload_len,
                                 payload)) {
            rsp.status = STATUS_ERR_IO;
        }
        /*
         * NOTE: Claude wants to put a write fence here, as the two-write send
         * mentioned in the UCX plan may become visible to the receiving vCPU in
         * reverse order. This can only happen on a weakly-ordered host (i.e.
         * RISC-V). I'm not entirely sure this is necessary, since each write
         * is a synchronous trip over the socket, whose send/recv syscalls
         * almost surely contain fence instructions. Put it here anyways, since
         * the performance penalty is negligible on all hosts.
         */
        smp_wmb();
        break;

    case OP_COMPLETION: {
        CXLAccelOutstandingReq *req = &ct2d->outstanding[hdr->tag];

        QEMU_LOCK_GUARD(&ct2d->req_lock);

        /*
         * Check that we recognize the returned tag. Use warn_report_once to
         * prevent a misbehaving peer from flooding the logs
         */
        if (hdr->tag == CXL_ACCEL_TAG_INVALID ||
            req->state != CXL_ACCEL_REQ_PENDING) {
            warn_report_once("cxl-accel: unexpected completion for tag %u",
                             hdr->tag);
            return true; /* keep connection alive, even with bad response */
        }

        req->completion_status = hdr->status;
        req->completion_data = 0;

        if (req->opcode == OP_SPECIAL) {
            /*
             * Memsize handshake reply carrying the peer's size. Nobody waits
             * on this tag, so release it here rather than marking it COMPLETE.
             */
            if (hdr->status == STATUS_OK &&
                hdr->payload_len == sizeof(ct2d->peer_memsize)) {
                uint64_t peer_size;

                memcpy(&peer_size, payload, sizeof(peer_size));
                qatomic_set(&ct2d->peer_memsize, peer_size);
                trace_cxl_accel_peer_memsize(ct2d->socket_path, peer_size);
                cxl_accel_update_link_status(ct2d);
            }
            cxl_accel_tag_free(ct2d, hdr->tag);
            return true;
        }

        if (req->opcode == OP_READ) {
            /*
             * Hand the payload back to whoever is waiting on this tag rather
             * than storing it locally. For a forwarded guest read, the result
             * is the value of the load. A guest MMIO access is at most 8 bytes,
             * so a uint64_t completion_data can hold the entire result.
             */
            if (hdr->status == STATUS_OK) {
                memcpy(&req->completion_data, payload,
                       MIN(req->len, sizeof(req->completion_data)));
            }
            trace_cxl_accel_read_completion_ack(hdr->tag, hdr->offset,
                                                hdr->payload_len);
            trace_cxl_accel_read_completion_data(
                hdr->tag, hdr->offset, hdr->status, req->completion_data);

        } else {
            /* Write completions have no payload, just log an ack */
            trace_cxl_accel_frame_completion_recv(hdr->tag, hdr->offset,
                                                  hdr->payload_len);
        }

        req->state = CXL_ACCEL_REQ_COMPLETE;
        qemu_event_set(&req->complete);
        return true; /* no response needed */
    }

    case OP_SPECIAL: {
        /*
         * Memsize handshake request: the payload is the peer's size (length
         * already checked by cxl_accel_frame_ready()). Record it and answer
         * with ours, so one round trip informs both sides.
         */
        const uint64_t local_memsize = ct2d->parent_obj.cxl_dstate.mem_size;
        uint64_t peer_size;

        memcpy(&peer_size, payload, sizeof(peer_size));
        qatomic_set(&ct2d->peer_memsize, peer_size);
        trace_cxl_accel_peer_memsize(ct2d->socket_path, peer_size);
        cxl_accel_update_link_status(ct2d);

        rsp.payload_len = sizeof(local_memsize);
        rsp_payload = g_malloc(rsp.payload_len);
        memcpy(rsp_payload, &local_memsize, rsp.payload_len);
        break;
    }
    default:
        return false; /* unknown opcode */
    }

    trace_cxl_accel_completion_sent(rsp.tag, rsp.offset, rsp.status,
                                    rsp.payload_len);
    cxl_accel_queue_tx(ct2d, &rsp, rsp_payload, rsp.payload_len);
    return true;
}

/* Callback to execute when a socket is readable */
static void cxl_accel_read_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;

    if (ct2d->connect_pending || ct2d->sockfd < 0) {
        return;
    }

    while (true) {
        struct cxl_accel_msg_hdr hdr;
        ssize_t ret;

        /* Received entire transmission and buffer is full */
        if (ct2d->rx_len == sizeof(ct2d->rx_buf)) {
            trace_cxl_accel_peer_disconnected(ct2d->socket_path,
                                              "rx buffer full", true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        /* Read from send buffer until recv() succeeds or errors out */
        do {
            ret = recv(ct2d->sockfd, ct2d->rx_buf + ct2d->rx_len,
                       sizeof(ct2d->rx_buf) - ct2d->rx_len, 0);
        } while (ret < 0 && errno == EINTR);

        /* Connection closed by peer */
        if (ret == 0) {
            trace_cxl_accel_peer_disconnected(
                ct2d->socket_path, "peer closed connection (EOF)", true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        /* recv() failed, can we ignore the error? */
        if (ret < 0) {
            /* EAGAIN and EWOULDBLOCK are fine (send buffer is empty) */
            /* Can try to read the rest of the data later */
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            /* Some other error occurred, close connection */
            trace_cxl_accel_peer_disconnected(ct2d->socket_path, "recv() error",
                                              true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        ct2d->rx_len += ret;

        /* Do we have enough bytes to fill the header? */
        while (ct2d->rx_len >= sizeof(hdr)) {
            size_t frame_len;
            memcpy(&hdr, ct2d->rx_buf, sizeof(hdr));

            /* Is the frame ill-formed? */
            if (!cxl_accel_frame_ready(&hdr, &frame_len)) {
                trace_cxl_accel_peer_disconnected(
                    ct2d->socket_path, "ill-formed frame header", true);
                cxl_accel_close_peer(ct2d, true);
                return;
            }

            /* Reading the message will always cause buffer overflow, abort */
            if (frame_len > sizeof(ct2d->rx_buf)) {
                trace_cxl_accel_peer_disconnected(
                    ct2d->socket_path, "frame too large for receive buffer",
                    true);
                cxl_accel_close_peer(ct2d, true);
                return;
            }

            /* Whole frame hasn't arrived yet; wait for the rest */
            if (ct2d->rx_len < frame_len) {
                return;
            }

            /*
             * Execute the operation and, if a completion is owed, push it
             * onto tx_queue. Each frame is written into a buffer private to
             * cxl_accel_handle_frame() and copied onto its own queue entry.
             * This prevents multiple frames from the same loop (or one still
             * being consumed by write_cb()) from clobbering each other. This
             * removes the need to stall frame processing if a send is
             * already in flight.
             */
            if (!cxl_accel_handle_frame(ct2d, &hdr,
                                        ct2d->rx_buf + sizeof(hdr))) {
                trace_cxl_accel_peer_disconnected(
                    ct2d->socket_path, "protocol error in frame", true);
                cxl_accel_close_peer(ct2d, true);
                return;
            }

            /* Make space in the receive buffer for next transaction */
            cxl_accel_consume_rx(ct2d, frame_len);
        }
    }
}

/* Callback to execute when a socket is writable */
static void cxl_accel_write_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;
    ssize_t ret;

    if (ct2d->sockfd < 0) {
        return;
    }

    if (ct2d->connect_pending) {
        int so_error = 0;
        socklen_t len = sizeof(so_error);

        /* Did connect() work? */
        if (getsockopt(ct2d->sockfd, SOL_SOCKET, SO_ERROR, &so_error, &len) <
                0 ||
            so_error != 0) {
            trace_cxl_accel_peer_disconnected(ct2d->socket_path,
                                              "async connect failed", true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        ct2d->connect_pending = false;
        ct2d->peer_connected = true;
        cxl_accel_link_up(ct2d);
        return;
    }

    /*
     * Drain the queue: send whatever is in flight, moving on to the next
     * frame as each one completes. Continues across multiple frames in one
     * call so a burst of small queued frames doesn't each wait for a
     * separate writable event.
     */
    while (true) {
        CXLAccelTxFrame *head = ct2d->tx_inflight;

        if (!head) {
            WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
            {
                head = g_queue_pop_head(&ct2d->tx_queue);
            }

            /* Queue is empty, nothing to send */
            if (!head) {
                aio_set_fd_handler(ct2d->ctx, ct2d->sockfd, cxl_accel_read_cb,
                                   NULL, NULL, NULL, ct2d);
                return;
            }

            /*
             * Take ownership before the first send(). Holding the frame out
             * of the queue keeps a concurrent cxl_accel_clear_tx_queue()
             * from freeing it while send() is partway through it.
             */
            ct2d->tx_inflight = head;
            ct2d->tx_pos = 0;
        }

        /* Write data until send() succeeds or errors out  */
        do {
            ret = send(ct2d->sockfd, head->data + ct2d->tx_pos,
                       head->len - ct2d->tx_pos, MSG_NOSIGNAL);
        } while (ret < 0 && errno == EINTR);

        /* send() returned an error */
        if (ret < 0) {
            /* Send buffer is full, retry again later */
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            /* Hit some other error, close connection */
            trace_cxl_accel_peer_disconnected(ct2d->socket_path, "send() error",
                                              true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        /* Connection closed by peer, close our socket */
        if (ret == 0) {
            trace_cxl_accel_peer_disconnected(
                ct2d->socket_path, "peer closed connection (EOF on send)",
                true);
            cxl_accel_close_peer(ct2d, true);
            return;
        }

        ct2d->tx_pos += ret;
        if (ct2d->tx_pos < head->len) {
            /* Partial send; wait for the socket to become writable again */
            return;
        }

        cxl_accel_drop_inflight(ct2d);
    }
}

/* Kicks the IOThread to drain tx_queue after a cross-thread push */
static void cxl_accel_tx_bh_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;

    if (ct2d->sockfd < 0) {
        /*
         * Nothing can be sent, and nothing will retry these. Waiters are
         * already resolved with STATUS_ERR_CONN by the path that dropped the
         * link, so just release the memory.
         */
        cxl_accel_invalidate_pending_reqs(ct2d);
        WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
        {
            cxl_accel_clear_tx_queue(ct2d);
        }
        return;
    }

    cxl_accel_rearm_socket(ct2d);
    cxl_accel_write_cb(ct2d);
}

/*
 * Serialize `hdr` plus `len` bytes of `payload` into a frame and hand it to
 * the transport IOThread for transmission. `len` does NOT include the size of
 * the cxl_accel_msg_hdr struct, and `payload` may be NULL when len is 0.
 *
 * Callable from any thread: the IOThread when it owes the peer a completion,
 * a vCPU thread whose guest touches the CXL window, or the main thread when
 * the cxl-accel-test subclass injects a request. Everything past the queue
 * push is left to the IOThread — the caller never touches sockfd, never
 * rearms fd handlers, and never calls send() itself, since two threads
 * writing the same stream would interleave partial frames
 */
void cxl_accel_queue_tx(CXLAccelDev *ct2d, const struct cxl_accel_msg_hdr *hdr,
                        const void *payload, uint32_t len)
{
    size_t frame_len = sizeof(*hdr) + len;
    CXLAccelTxFrame *frame;

    assert(len <= CXL_ACCEL_SOCKET_MAX_PAYLOAD); /* no buffer overflow */
    assert(payload || len == 0);

    frame = g_malloc(sizeof(*frame) + frame_len);
    frame->len = frame_len;
    memcpy(frame->data, hdr, sizeof(*hdr));
    if (len) {
        memcpy(frame->data + sizeof(*hdr), payload, len);
    }

    WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
    {
        g_queue_push_tail(&ct2d->tx_queue, frame);
    }

    qemu_bh_schedule(ct2d->tx_bh);
}

/*
 * Allocate a free tag and mark it PENDING in the outstanding request table,
 * recording the request's opcode/offset/len for later reference. Returns
 * false if all 255 tags are currently pending. There is no blocking/waiting
 * fallback, so the caller must refuse to send if no tag is provided
 *
 * `has_waiter` says whether a thread will block on the entry and free the tag
 * itself. Entries without one (the memsize handshake, requests injected by
 * the cxl-accel-test subclass) may be reclaimed by cxl_accel_reset() once
 * resolved.
 */
bool cxl_accel_tag_alloc(CXLAccelDev *ct2d, uint8_t opcode, uint64_t offset,
                         uint32_t len, bool has_waiter, uint8_t *tag_out)
{
    QEMU_LOCK_GUARD(&ct2d->req_lock);

    for (int i = 0; i < CXL_ACCEL_TAG_COUNT; i++) {
        uint8_t tag = ct2d->next_tag_hint++;
        CXLAccelOutstandingReq *req = &ct2d->outstanding[tag];

        if (tag == CXL_ACCEL_TAG_INVALID || req->state != CXL_ACCEL_REQ_FREE) {
            continue;
        }

        req->state = CXL_ACCEL_REQ_PENDING;
        req->opcode = opcode;
        req->offset = offset;
        req->len = len;
        req->completion_status = STATUS_OK;
        req->completion_data = 0;
        req->deadline_ms =
            qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CXL_ACCEL_REQ_TIMEOUT_MS;
        req->conn_id = ct2d->curr_conn_id;
        req->has_waiter = has_waiter;

        /*
         * Arm the entry's event while still holding req_lock and before the
         * request is visible to the peer. qemu_event_reset() is an atomic OR
         * that would clobber a concurrent qemu_event_set(), so doing this
         * outside the critical section that publishes PENDING could destroy
         * a wakeup and park a vCPU forever.
         */
        qemu_event_reset(&req->complete);

        *tag_out = tag;
        return true;
    }

    return false;
}

/* Frees tag for future transaction. Caller must hold req_lock */
void cxl_accel_tag_free(CXLAccelDev *ct2d, uint8_t tag)
{
    if (tag != CXL_ACCEL_TAG_INVALID) {
        ct2d->outstanding[tag].state = CXL_ACCEL_REQ_FREE;
    }
}

/*
 * Tell the peer how much memory this device has and learn how much it has.
 *
 * The device role sends its local size in an OP_SPECIAL frame each time a
 * connection comes up. The host records it and answers with its own size, and
 * cxl_accel_handle_frame() records that on this side. Until the reply lands,
 * peer_memsize is 0 and forwarded accesses fail their bounds check.
 *
 * Nothing waits on the reply: the handshake has to work on connections made
 * by the reconnect timer on the IOThread, which cannot block on its own
 * traffic. A handshake that is never answered is failed by the watchdog,
 * which drops the link, and the reconnect retries it.
 *
 * Callable from any thread. Queued immediately after the connection is made,
 * before anyone else can see peer_memsize != 0, so it is always the first
 * frame this side sends on a connection.
 */
static void cxl_accel_start_handshake(CXLAccelDev *ct2d)
{
    const uint64_t local_memsize = ct2d->parent_obj.cxl_dstate.mem_size;
    struct cxl_accel_msg_hdr hdr = {
        .opcode = OP_SPECIAL,
        .status = STATUS_OK,
        .offset = 0, /* unused */
        .payload_len = sizeof(local_memsize),
    };

    if (!cxl_accel_tag_alloc(ct2d, OP_SPECIAL, 0, sizeof(local_memsize), false,
                             &hdr.tag)) {
        warn_report("cxl-accel: no free tag for memory size handshake");
        return;
    }

    trace_cxl_accel_handshake_sent(ct2d->socket_path, hdr.tag, local_memsize);
    cxl_accel_queue_tx(ct2d, &hdr, &local_memsize, sizeof(local_memsize));
}

/*
 * A connection has just been established (sockfd live, not connect_pending).
 * Start the device role's handshake and let the IOThread install fd handlers
 * through tx_bh. Callable from any thread, since realize makes the first
 * connection on the main thread.
 */
static void cxl_accel_link_up(CXLAccelDev *ct2d)
{
    trace_cxl_accel_peer_connected(ct2d->socket_path, ct2d->socket_role_str);
    cxl_accel_update_link_status(ct2d);

    if (ct2d->socket_role == CXL_ACCEL_SOCKET_ROLE_DEVICE) {
        cxl_accel_start_handshake(ct2d);
    }

    qemu_bh_schedule(ct2d->tx_bh);
}

/* Install fd handlers from the IOThread for a connection still in progress */
static void cxl_accel_rearm_bh(void *opaque)
{
    cxl_accel_rearm_socket(opaque);
}

/*
 * Forward one guest CXL.mem access to the peer process and wait for its
 * answer. The HDM-decoded window has no local backing store, so a guest
 * load/store here becomes a synchronous round trip to the memory of the QEMU
 * instance on the other end of the socket.
 *
 * Called from whichever thread dispatched the access. This can be a vCPU under
 * KVM or the main thread for a monitor/qtest access. Blocking it is safe
 * because the peer's traffic is serviced by the transport IOThread, never by
 * the thread stalled here. If this guest is waiting on the peer while the
 * peer's guest is concurrently waiting on us, both sides' IOThreads keep
 * answering and the cycle resolves. That is also why hw/remote/proxy.c's much
 * simpler send-then-recv-on-the-calling-thread transport cannot be reused here;
 * it is strictly master/slave and would deadlock on a symmetric peer link.
 */
static MemTxResult cxl_accel_mmio_access(PCIDevice *d, hwaddr host_addr,
                                         uint64_t *data, unsigned size,
                                         uint8_t opcode)
{
    CXLAccelDev *ct2d = CXL_ACCEL(d);
    CXLType3Dev *ct3d = &ct2d->parent_obj;
    CXLAccelOutstandingReq *req;
    struct cxl_accel_msg_hdr req_hdr;
    uint64_t dpa_offset = 0, result;
    uint8_t status, tag;

    /* H2D translation; the peer resolves the DPA against its own memory */
    if (!cxl_type3_dpa(ct3d, host_addr, &dpa_offset)) {
        return MEMTX_ERROR;
    }

    /*
     * Overflow-safe bounds check across the whole [dpa, dpa + size) range.
     * peer_memsize is 0 until the handshake completes, which fails everything.
     */
    if (size == 0 || dpa_offset + size < dpa_offset ||
        dpa_offset + size > qatomic_read(&ct2d->peer_memsize)) {
        return MEMTX_ERROR;
    }

    if (!ct2d->peer_connected || ct2d->sockfd < 0) {
        return MEMTX_ERROR;
    }

    /*
     * Nothing serializes MMIO dispatch on this window -- its MemoryRegion is
     * owned by the machine rather than a DeviceState, so the reentrancy guard
     * never engages and every vCPU can be in here at once. Tag exhaustion is
     * therefore reachable, and the only safe answer is to fail the access:
     * retrying here would burn a vCPU waiting on tags that only completions
     * can release.
     */
    if (!cxl_accel_tag_alloc(ct2d, opcode, dpa_offset, size, true, &tag)) {
        return MEMTX_ERROR;
    }
    req = &ct2d->outstanding[tag];

    req_hdr = (struct cxl_accel_msg_hdr){
        .opcode = opcode,
        .tag = tag,
        .status = STATUS_OK,
        .offset = dpa_offset,
        .payload_len = size,
    };

    /*
     * Host and guest are both little-endian for this project, so the low
     * `size` bytes of *data are the payload, matching what cxl_type3_write()
     * passes to address_space_write().
     */
    cxl_accel_queue_tx(ct2d, &req_hdr, opcode == OP_WRITE ? data : NULL,
                       opcode == OP_WRITE ? size : 0);

    /*
     * prepare_mmio_access() takes the BQL unconditionally on the way in
     * (softmmu/physmem.c), so it is held here even under KVM, whose MMIO exit
     * path itself runs without it. Holding it across an unbounded wait would
     * stall the main loop and every other BQL-taking thread, so drop it. The
     * check keeps this correct rather than merely conventional.
     */
    bool had_bql = qemu_mutex_iothread_locked();
    if (had_bql) {
        qemu_mutex_unlock_iothread();
    }

    /*
     * Wait until transaction is sent and completion returned. Loop while
     * req->state is pending instead of relying solely on
     * qemu_event_wait(). This prevents premature continuation due to a spurious
     * futex wakeup inside qemu_event_wait().
     */
    qemu_mutex_lock(&ct2d->req_lock);
    while (req->state == CXL_ACCEL_REQ_PENDING) {
        qemu_mutex_unlock(&ct2d->req_lock);
        qemu_event_wait(&req->complete);
        qemu_mutex_lock(&ct2d->req_lock);
    }
    status = req->completion_status;
    result = req->completion_data;

    /* Free the tag for future transactions */
    cxl_accel_tag_free(ct2d, tag);
    req->has_waiter = false;
    qemu_mutex_unlock(&ct2d->req_lock);

    if (had_bql) {
        qemu_mutex_lock_iothread();
    }

    if (status != STATUS_OK) {
        return MEMTX_ERROR;
    }

    if (opcode == OP_READ) {
        /*
         * completion_data was zeroed before the payload was copied in, so the
         * low `size` bytes are exactly what the peer returned.
         */
        *data = result;
    }

    return MEMTX_OK;
}

static MemTxResult cxl_accel_mmio_read(PCIDevice *d, hwaddr host_addr,
                                       uint64_t *data, unsigned size,
                                       MemTxAttrs attrs)
{
    return cxl_accel_mmio_access(d, host_addr, data, size, OP_READ);
}

static MemTxResult cxl_accel_mmio_write(PCIDevice *d, hwaddr host_addr,
                                        uint64_t data, unsigned size,
                                        MemTxAttrs attrs)
{
    return cxl_accel_mmio_access(d, host_addr, &data, size, OP_WRITE);
}

/*
 * Fail any request whose peer never answered.
 *
 * A thread blocked in cxl_accel_mmio_access() is still inside the RCU read
 * section that address_space_read()/write() opened around the dispatch, so it
 * never reaches a quiescent state. An unbounded wait would therefore hang
 * every synchronize_rcu() in the process -- device_del, memory hotplug,
 * address_space_destroy -- and stall start_exclusive() too, since the vCPU
 * stays marked running. A peer that is connected but wedged would take the
 * whole VM down with it rather than just one vCPU, so waits must be bounded.
 *
 * Like cxl_accel_invalidate_pending_reqs(), this resolves entries without
 * freeing their tags: the requester still has to read the result out, and it
 * releases the tag itself once it has. The handshake is the exception (see
 * cxl_accel_fail_req()). Other entries nobody is waiting on (requests injected
 * by the cxl-accel-test subclass) are reclaimed by cxl_accel_reset().
 */
static void cxl_accel_watchdog_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;
    const int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool reset_conn = false;

    WITH_QEMU_LOCK_GUARD(&ct2d->req_lock)
    {
        for (int i = 1; i < CXL_ACCEL_TAG_COUNT; i++) {
            CXLAccelOutstandingReq *req = &ct2d->outstanding[i];
            if (req->state == CXL_ACCEL_REQ_PENDING &&
                now >= req->deadline_ms) {
                cxl_accel_fail_req(req);
                reset_conn |= (req->conn_id == ct2d->curr_conn_id);
            }
        }
    }

    /*
     * Only reset the connection if a request associated with the current
     * connection timed out. Given that it is possible that a timeout occurs
     * from a request on an earlier connection, tearing down the current
     * connection would be inappropriate.
     */
    if (reset_conn) {
        trace_cxl_accel_peer_disconnected(ct2d->socket_path,
                                          "request timed out", true);
        cxl_accel_close_peer(ct2d, true);
    }

    timer_mod(ct2d->watchdog_timer, now + CXL_ACCEL_WATCHDOG_TICK_MS);
}

/*
 * Release tags whose request resolved with nobody left to free them (requests
 * injected by the cxl-accel-test subclass and never released). Pending entries
 * and entries a thread is still waiting on are left alone.
 *
 * This is all a device reset does to the transport. The link to the peer is
 * emulation plumbing, not device state: requests in flight are still answered
 * by the peer (or failed by the watchdog), and the peer's size is still valid.
 * Clearing rx/tx state under a live connection would instead cut a frame in
 * half and desync the stream, and failing in-flight requests early would let
 * their tags be reused while stale completions are still on the wire.
 *
 * Can be called from a vCPU thread (a guest config write reaching
 * bus_cold_reset(), hw/pci/pci_bridge.c), so it is lock-based only.
 */
static void cxl_accel_reclaim_orphan_tags(CXLAccelDev *ct2d)
{
    QEMU_LOCK_GUARD(&ct2d->req_lock);

    for (int i = 1; i < CXL_ACCEL_TAG_COUNT; i++) {
        CXLAccelOutstandingReq *req = &ct2d->outstanding[i];

        if (req->state == CXL_ACCEL_REQ_COMPLETE && !req->has_waiter) {
            cxl_accel_tag_free(ct2d, i);
        }
    }
}

static void cxl_accel_reset(DeviceState *dev)
{
    CXLAccelDev *ct2d = CXL_ACCEL(dev);
    CXLType3Dev *ct3d = &ct2d->parent_obj;
    uint32_t *reg_state = ct3d->cxl_cstate.crb.cache_mem_registers;
    uint32_t *write_msk = ct3d->cxl_cstate.crb.cache_mem_regs_write_mask;

    cxl_component_register_init_common(reg_state, write_msk, CXL3_TYPE2_DEVICE);
    cxl_device_register_init_common(&ct3d->cxl_dstate);
    cxl_accel_reclaim_orphan_tags(ct2d);

    /*
     * Like the rest of the transport, link status survives reset (the
     * status register is left alone); only the guest's interrupt enable is
     * cleared.
     */
    pci_set_word(PCI_DEVICE(ct2d)->config + CXL_ACCEL_LINK_DVSEC_OFFSET +
                     CXL_ACCEL_LINK_DVSEC_CTRL,
                 0);
}

/* Set up listener socket at socket_path on host */
static int cxl_accel_socket_listen(CXLAccelDev *ct2d)
{
    ct2d->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (ct2d->listen_fd < 0) {
        return -errno;
    }

    qemu_socket_set_nonblock(ct2d->listen_fd);

    memset(&ct2d->addr, 0, sizeof(ct2d->addr));

    ct2d->addr.sun_family = AF_UNIX;
    strncpy(ct2d->addr.sun_path, ct2d->socket_path,
            sizeof(ct2d->addr.sun_path) - 1);

    unlink(ct2d->socket_path);

    if (bind(ct2d->listen_fd, (struct sockaddr *)&ct2d->addr,
             sizeof(ct2d->addr)) < 0) {
        return -errno;
    }

    if (listen(ct2d->listen_fd, 1) < 0) {
        return -errno;
    }

    trace_cxl_accel_listen_started(ct2d->socket_path);
    return 0;
}

/* Socket Client Connect Helper */

static int cxl_accel_socket_connect(CXLAccelDev *ct2d)
{
    ct2d->sockfd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (ct2d->sockfd < 0) {
        return -errno;
    }

    qemu_socket_set_nonblock(ct2d->sockfd);

    memset(&ct2d->addr, 0, sizeof(ct2d->addr));

    ct2d->addr.sun_family = AF_UNIX;

    strncpy(ct2d->addr.sun_path, ct2d->socket_path,
            sizeof(ct2d->addr.sun_path) - 1);

    if (connect(ct2d->sockfd, (struct sockaddr *)&ct2d->addr,
                sizeof(ct2d->addr)) < 0) {
        if (errno == EINPROGRESS) {
            ct2d->connect_pending = true;
            return 0;
        }

        /* No connection made, return errno to caller for retry */
        int saved_errno = errno;
        close(ct2d->sockfd);
        ct2d->sockfd = -1;
        return -saved_errno;
    }

    ct2d->connect_pending = false;
    ct2d->peer_connected = true;

    return 0;
}

/* Accept Callback */

static void cxl_accel_accept(void *opaque)
{
    CXLAccelDev *ct2d = opaque;
    int fd;

    fd = accept(ct2d->listen_fd, NULL, NULL);
    if (fd < 0) {
        return;
    }

    if (ct2d->sockfd >= 0) {
        /*
         * Already have a live peer; reject the new connection rather than
         * clobbering in-flight state. listen_fd's handler is left installed
         * so the next connection (once the current peer disconnects, which
         * resets sockfd to -1 via cxl_accel_close_peer) is accepted normally.
         */
        close(fd);
        return;
    }

    qemu_socket_set_nonblock(fd);
    ct2d->sockfd = fd;
    ct2d->peer_connected = true;
    ct2d->connect_pending = false;
    trace_cxl_accel_peer_connected(ct2d->socket_path, ct2d->socket_role_str);
    cxl_accel_update_link_status(ct2d);

    /*
     * Rearm rather than installing a read-only handler: a producer may have
     * queued frames while there was no peer, and those still need draining.
     */
    cxl_accel_rearm_socket(ct2d);
}

static bool cxl_accel_set_role(CXLAccelDev *ct2d, Error **errp)
{
    if (!ct2d->socket_role_str) {
        error_setg(errp, "cxl-accel requires socket-role");
        return false;
    }

    if (strcmp(ct2d->socket_role_str, "device") == 0) {
        ct2d->socket_role = CXL_ACCEL_SOCKET_ROLE_DEVICE;
        return true;
    }

    if (strcmp(ct2d->socket_role_str, "host") == 0) {
        ct2d->socket_role = CXL_ACCEL_SOCKET_ROLE_HOST;
        return true;
    }

    error_setg(errp, "cxl-accel unknown socket role %s, must be device or host",
               ct2d->socket_role_str);
    return false;
}

/*
 * Errors that plausibly mean "the peer process hasn't started/isn't
 * listening yet" rather than a real configuration problem.
 * ECONNREFUSED = server socket hasn't run bind() and listen() yet
 * ENOENT = socket file doesn't exist yet
 * EAGAIN = write buffer empty / send buffer full
 */
static bool cxl_accel_connect_err_is_retryable(int err)
{
    return err == ECONNREFUSED || err == ENOENT || err == EAGAIN;
}

static void cxl_accel_arm_reconnect_timer(CXLAccelDev *ct2d)
{
    trace_cxl_accel_reconnect_scheduled(ct2d->socket_path,
                                        ct2d->reconnect_attempts);
    timer_mod(ct2d->reconnect_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                                         CXL_ACCEL_RECONNECT_INTERVAL_MS);
}

/*
 * Attempt one connect(). On success, arms the read/write fd handlers. On a
 * retryable failure, logs (throttled) and arms the reconnect timer, leaving
 * errp untouched. On a fatal failure, sets *errp.
 */
static void cxl_accel_device_try_connect(CXLAccelDev *ct2d, Error **errp)
{
    /* Throttle the trace function, so we don't pollute the logs */
    if (ct2d->reconnect_attempts % CXL_ACCEL_RECONNECT_WARN_EVERY == 0) {
        trace_cxl_accel_connect_attempt(ct2d->socket_path,
                                        ct2d->reconnect_attempts);
    }

    int ret = cxl_accel_socket_connect(ct2d);

    if (ret == 0) { /* success */
        ct2d->reconnect_attempts = 0;
        /*
         * This can run on the main thread (realize), so fd handlers are left
         * to the IOThread either way. A connect still in progress is finished
         * by write_cb(), which then brings the link up itself.
         */
        if (ct2d->connect_pending) {
            aio_bh_schedule_oneshot(ct2d->ctx, cxl_accel_rearm_bh, ct2d);
        } else {
            cxl_accel_link_up(ct2d);
        }
        return;
    }

    if (cxl_accel_connect_err_is_retryable(-ret)) {
        if (ct2d->reconnect_attempts % CXL_ACCEL_RECONNECT_WARN_EVERY == 0) {
            warn_report("cxl-accel: peer not reachable at '%s' (%s), retrying",
                        ct2d->socket_path, strerror(-ret));
        }
        ct2d->reconnect_attempts++;
        cxl_accel_arm_reconnect_timer(ct2d);
        return;
    }

    trace_cxl_accel_connect_fatal(ct2d->socket_path, strerror(-ret));
    error_setg(errp, "cxl-accel: failed to connect to '%s': %s",
               ct2d->socket_path, strerror(-ret));
}

static void cxl_accel_reconnect_timer_cb(void *opaque)
{
    CXLAccelDev *ct2d = opaque;
    Error *local_err = NULL;

    cxl_accel_device_try_connect(ct2d, &local_err);
    if (local_err) {
        /*
         * Fatal misconfiguration discovered after realize() already
         * returned success; nothing to propagate it to, so log and give up
         * (no re-arm) rather than crashing the VM.
         */
        error_report_err(local_err);
    }
}

/*
 * Tear the transport down. Runs on the transport IOThread, which owns the
 * socket, the fd handlers and the timers. Doing this from the main thread
 * would race a callback that is already executing: removing an fd handler
 * only marks it deleted, it does not wait for an in-flight dispatch to
 * finish, so the socket could be closed and the device freed underneath one.
 */
static void cxl_accel_quiesce_bh(void *opaque)
{
    CXLAccelDev *ct2d = opaque;

    /* Teardown: never schedule a reconnect on an object being destroyed */
    trace_cxl_accel_peer_disconnected(ct2d->socket_path, "device teardown",
                                      false);
    cxl_accel_close_peer(ct2d, false);

    if (ct2d->reconnect_timer) {
        timer_free(ct2d->reconnect_timer);
        ct2d->reconnect_timer = NULL;
    }

    if (ct2d->watchdog_timer) {
        timer_free(ct2d->watchdog_timer);
        ct2d->watchdog_timer = NULL;
    }

    if (ct2d->listen_fd >= 0) {
        aio_set_fd_handler(ct2d->ctx, ct2d->listen_fd, NULL, NULL, NULL, NULL,
                           NULL);
        close(ct2d->listen_fd);
        ct2d->listen_fd = -1;
    }

    if (ct2d->socket_path && ct2d->socket_role == CXL_ACCEL_SOCKET_ROLE_HOST) {
        unlink(ct2d->socket_path);
    }
}

static void cxl_accel_cleanup_socket_state(CXLAccelDev *ct2d)
{
    /*
     * Bounce the teardown onto the IOThread and wait for it, so that by the
     * time this returns no transport callback can still be running. Only
     * legal from the main thread, which is where both unrealize and realize's
     * error paths run.
     */
    if (ct2d->ctx) {
        aio_wait_bh_oneshot(ct2d->ctx, cxl_accel_quiesce_bh, ct2d);
    }

    if (ct2d->tx_bh) {
        qemu_bh_delete(ct2d->tx_bh);
        ct2d->tx_bh = NULL;
    }

    /*
     * The quiesce above may itself have scheduled link_bh (close_peer). Safe
     * to delete here: we hold the BQL, so it can't be running, and the
     * IOThread no longer has anything that could schedule it again.
     */
    if (ct2d->link_bh) {
        qemu_bh_delete(ct2d->link_bh);
        ct2d->link_bh = NULL;
    }

    for (int i = 0; i < CXL_ACCEL_TAG_COUNT; i++) {
        qemu_event_destroy(&ct2d->outstanding[i].complete);
    }

    WITH_QEMU_LOCK_GUARD(&ct2d->tx_lock)
    {
        cxl_accel_clear_tx_queue(ct2d);
    }

    qemu_mutex_destroy(&ct2d->tx_lock);
    qemu_mutex_destroy(&ct2d->req_lock);

    if (ct2d->iothread) {
        aio_context_unref(ct2d->ctx);
        if (ct2d->owns_iothread) {
            iothread_destroy(ct2d->iothread);
        } else {
            object_unref(OBJECT(ct2d->iothread));
        }
        ct2d->iothread = NULL;
        ct2d->ctx = NULL;
    }
}

/*
 * Device realization for cxl_accel, where the majority of the body is copied
 * from ct3_realize(). Opt for inlining over a function call so that we can use
 * the type 2 build_dvsecs(), which sets different capability registers than
 * type 3
 */
static void cxl_accel_realize(PCIDevice *pdev, Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(pdev);

    /* begin ct3_realize() */
    CXLType3Dev *ct3d = &ct2d->parent_obj;
    CXLComponentState *cxl_cstate = &ct3d->cxl_cstate;
    ComponentRegisters *regs = &cxl_cstate->crb;
    MemoryRegion *mr = &regs->component_registers;
    uint8_t *pci_conf = pdev->config;
    unsigned short msix_num = CXL_ACCEL_MSIX_NUM;
    int i, rc, ret;

    QTAILQ_INIT(&ct3d->error_list);

    if (!cxl_setup_memory(ct3d, errp)) {
        return;
    }

    pci_config_set_prog_interface(pci_conf, 0x10);

    pcie_endpoint_cap_init(pdev, 0x80);
    if (ct3d->sn != UI64_NULL) {
        pcie_dev_ser_num_init(pdev, 0x100, ct3d->sn);
        cxl_cstate->dvsec_offset = 0x100 + 0x0c;
    } else {
        cxl_cstate->dvsec_offset = 0x100;
    }

    ct3d->cxl_cstate.pdev = pdev;
    build_dvsecs(ct2d);
    build_link_dvsec(pdev);

    regs->special_ops = g_new0(MemoryRegionOps, 1);
    regs->special_ops->write = ct3d_reg_write;

    cxl_component_register_block_init(OBJECT(pdev), cxl_cstate, TYPE_CXL_TYPE3);

    pci_register_bar(
        pdev, CXL_COMPONENT_REG_BAR_IDX,
        PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64, mr);

    cxl_device_register_block_init(OBJECT(pdev), &ct3d->cxl_dstate);
    pci_register_bar(pdev, CXL_DEVICE_REG_BAR_IDX,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                         PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &ct3d->cxl_dstate.device_registers);

    /* MSI(-X) Initailization */
    rc = msix_init_exclusive_bar(pdev, msix_num, 4, NULL);
    if (rc) {
        goto err_address_space_free;
    }
    for (i = 0; i < msix_num; i++) {
        msix_vector_use(pdev, i);
    }

    /*
     * Local accesses to the region accessible by peers go through BAR 5, set
     * up below
     */
    HostMemoryBackend *local_backend = ct2d->parent_obj.hostvmem
                                           ? ct2d->parent_obj.hostvmem
                                           : ct2d->parent_obj.hostpmem;
    /*
     * NOTE: removed PCI_BASE_ADDRESS_MEM_TYPE_64, because there is no room for
     * a double word in config space at BAR 5. There are only 6 BARs available
     * and BARs 1-4 and 6 are in use, so using a double word at BAR 5 would
     * overflow into BAR 6 which is reserved for PCI_ROM_SLOT, so it violates
     * spec
     */
    if (local_backend) {
        MemoryRegion *local_mem = host_memory_backend_get_memory(local_backend);
        uint64_t backend_size = memory_region_size(local_mem);
        uint64_t local_size = backend_size;

        /* BAR 5 is a 32-bit BAR, so it can be at most 2 GiB */
        if (local_size > (1ULL << 31)) {
            local_size = 1ULL << 31;
        }
        /* pci_register_bar() asserts that the BAR size is a power of two */
        if (!is_power_of_2(local_size)) {
            local_size = pow2floor(local_size);
        }
        if (local_size != backend_size) {
            warn_report("cxl-accel: local memory size 0x%" PRIx64
                        " does not fit a 32-bit power-of-two BAR, "
                        "BAR 5 clipped to 0x%" PRIx64,
                        backend_size, local_size);
        }

        memory_region_init_alias(&ct2d->local_bar_mr, OBJECT(pdev),
                                 "cxl-accel-local-bar", local_mem, 0,
                                 local_size);
        pci_register_bar(pdev, 5,
                         PCI_BASE_ADDRESS_SPACE_MEMORY |
                             PCI_BASE_ADDRESS_MEM_PREFETCH,
                         &ct2d->local_bar_mr);
    }

    /* DOE Initailization */
    pcie_doe_init(pdev, &ct3d->doe_cdat, 0x190, doe_cdat_prot, true, 0);

    cxl_cstate->cdat.build_cdat_table = ct3_build_cdat_table;
    cxl_cstate->cdat.free_cdat_table = ct3_free_cdat_table;
    cxl_cstate->cdat.private = ct3d;
    cxl_doe_cdat_init(cxl_cstate, errp);
    if (*errp) {
        goto err_free_special_ops;
    }

    pcie_cap_deverr_init(pdev);
    /* Leave a bit of room for expansion */
    rc = pcie_aer_init(pdev, PCI_ERR_VER, 0x200, PCI_ERR_SIZEOF, NULL);
    if (rc) {
        goto err_release_cdat;
    }
    cxl_event_init(&ct3d->cxl_dstate, 2);
    /* end ct3_realize() */

    if (!ct2d->socket_path) {
        error_setg(errp, "cxl-accel requires socket-path");
        goto err_aer_exit;
    }

    ct2d->peer_connected = false;
    ct2d->connect_pending = false;
    ct2d->rx_len = 0;
    ct2d->peer_memsize = 0;
    g_queue_init(&ct2d->tx_queue);
    ct2d->tx_inflight = NULL;
    ct2d->tx_pos = 0;
    ct2d->reconnect_timer = NULL;
    ct2d->reconnect_attempts = 0;
    /*
     * QOM zero-initializes new objects, so without this, sockfd/listen_fd
     * default to 0, which happens to be the fd reserved for stdin. Every "is
     * there a live socket" check relies on a negative fd indicating there's no
     * socket
     */
    ct2d->sockfd = -1;
    ct2d->listen_fd = -1;
    memset(&ct2d->outstanding, 0, sizeof(ct2d->outstanding));
    ct2d->next_tag_hint = 1;
    ct2d->curr_conn_id = 0;

    qemu_mutex_init(&ct2d->req_lock);
    qemu_mutex_init(&ct2d->tx_lock);

    /*
     * memset() above is not enough: qemu_event_set/reset/wait all assert on
     * an initialized event.
     */
    for (int i = 0; i < CXL_ACCEL_TAG_COUNT; i++) {
        qemu_event_init(&ct2d->outstanding[i].complete, false);
    }

    /*
     * The transport needs an event loop of its own. A guest access to the CXL
     * window blocks the accessing thread until the peer answers, so whichever
     * thread services the peer's traffic must not be one that can be blocked
     * that way -- the main loop very much can be, since a monitor or qtest
     * access is dispatched from it.
     *
     * Users can supply an IOThread to pin or share it; otherwise realize
     * creates a private one, so no existing command line has to change and
     * there is no configuration in which the device silently deadlocks.
     */
    if (!ct2d->iothread) {
        g_autofree char *iothread_id = g_strdup_printf(
            "cxl-accel-iothread-%s", DEVICE(pdev)->id ?: "anon");

        ct2d->iothread = iothread_create(iothread_id, errp);
        if (!ct2d->iothread) {
            cxl_accel_cleanup_socket_state(ct2d);
            goto err_aer_exit;
        }
        ct2d->owns_iothread = true;
    } else {
        object_ref(OBJECT(ct2d->iothread));
        ct2d->owns_iothread = false;
    }
    ct2d->ctx = iothread_get_aio_context(ct2d->iothread);
    aio_context_ref(ct2d->ctx);

    ct2d->tx_bh = aio_bh_new(ct2d->ctx, cxl_accel_tx_bh_cb, ct2d);
    /* Main loop, not ct2d->ctx: see cxl_accel_link_bh_cb() */
    ct2d->link_status = 0;
    ct2d->link_bh = qemu_bh_new(cxl_accel_link_bh_cb, ct2d);
    ct2d->watchdog_timer = aio_timer_new(ct2d->ctx, QEMU_CLOCK_REALTIME,
                                         SCALE_MS, cxl_accel_watchdog_cb, ct2d);
    timer_mod(ct2d->watchdog_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                                        CXL_ACCEL_WATCHDOG_TICK_MS);

    if (!cxl_accel_set_role(ct2d, errp)) {
        cxl_accel_cleanup_socket_state(ct2d);
        goto err_aer_exit;
    }

    /*
     * Set up the initial connection between device and host
     * Host acts as the server (e.g. bind(), accept()) and device the client
     * (e.g. connect()) This can be done WLOG, since communication is
     * full-duplex after the initial connection is established
     */
    if (ct2d->socket_role == CXL_ACCEL_SOCKET_ROLE_HOST) {

        ret = cxl_accel_socket_listen(ct2d);

        if (ret < 0) {
            error_setg(errp, "failed to create accelerator listener");
            cxl_accel_cleanup_socket_state(ct2d);
            goto err_aer_exit;
        }

        aio_set_fd_handler(ct2d->ctx, ct2d->listen_fd, cxl_accel_accept, NULL,
                           NULL, NULL, ct2d);

    } else {

        ct2d->reconnect_timer =
            aio_timer_new(ct2d->ctx, QEMU_CLOCK_REALTIME, SCALE_MS,
                          cxl_accel_reconnect_timer_cb, ct2d);

        /*
         * The peer's host-side listener may not be up yet, even if host and
         * device VMs launch concurrently. A retryable failure here is not
         * fatal: cxl_accel_device_try_connect() arms the reconnect timer
         * instead of setting errp, so realize() still succeeds and the
         * transport comes up in the background once the peer is reachable.
         * Either way the memsize handshake starts when the link comes up.
         */
        cxl_accel_device_try_connect(ct2d, errp);

        if (*errp) {
            cxl_accel_cleanup_socket_state(ct2d);
            goto err_aer_exit;
        }
    }

    return;

err_aer_exit:
    pcie_aer_exit(pdev);
err_release_cdat:
    cxl_doe_cdat_release(cxl_cstate);
err_free_special_ops:
    g_free(regs->special_ops);
err_address_space_free:
    if (ct3d->hostpmem) {
        address_space_destroy(&ct3d->hostpmem_as);
    }
    if (ct3d->hostvmem) {
        address_space_destroy(&ct3d->hostvmem_as);
    }
}

/* Identical to ct3d_exit(), with extra socket cleanup */
static void cxl_accel_exit(PCIDevice *pdev)
{
    CXLAccelDev *ct2d = CXL_ACCEL(pdev);

    /*
     * Stop the transport before ct3_exit(), not after. ct3_exit() calls
     * address_space_destroy() on the backends that cxl_accel_read_mem() and
     * cxl_accel_write_mem() operate on, and the IOThread can be inside one of
     * those servicing a peer request right up until it is quiesced.
     */
    cxl_accel_cleanup_socket_state(ct2d);
    ct3_exit((PCIDevice *)&ct2d->parent_obj);
}

/* Accelerator Class Initialization */

static void cxl_accel_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(oc);
    CXLAccelClass *cvc = CXL_ACCEL_CLASS(oc);
    CXLType3Class *t3c = CXL_TYPE3_CLASS(oc);

    pc->realize = cxl_accel_realize;
    pc->exit = cxl_accel_exit;
    pc->class_id = PCI_CLASS_CXL_QEMU_ACCEL;
    pc->vendor_id = PCI_VENDOR_ID_INTEL;
    pc->device_id = 0xd94;
    pc->revision = 1;

    pc->config_write = ct2d_config_write;
    pc->config_read = ct2d_config_read;

    dc->desc = "CXL Accelerator Device (Type 2)";
    dc->reset = cxl_accel_reset;

    /* Add accelerator-only properties. */
    device_class_set_props(dc, cxl_accel_props);

    cvc->get_lsa_size = ct2d_get_lsa_size;
    cvc->get_lsa = ct2d_get_lsa;
    cvc->set_lsa = ct2d_set_lsa;
    cvc->set_cacheline = ct2d_set_cacheline;

    /*
     * Override the Type 3 handlers so the CXL.mem window is forwarded to the
     * peer process instead of resolving against this device's own backing
     * store. The backing store stays, since that is what the peer reads and
     * writes.
     */
    t3c->read = cxl_accel_mmio_read;
    t3c->write = cxl_accel_mmio_write;
}

static const TypeInfo cxl_accel_dev_info = {
    .name = TYPE_CXL_ACCEL,
    .parent = TYPE_CXL_TYPE3,
    .class_size = sizeof(struct CXLAccelClass),
    .class_init = cxl_accel_class_init,
    .instance_size = sizeof(CXLAccelDev),
};

static void cxl_accel_dev_registers(void)
{
    type_register_static(&cxl_accel_dev_info);
}

type_init(cxl_accel_dev_registers);
