#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/visitor.h"
#include "qom/object.h"
#include "hw/cxl/cxl_device.h"
#include "hw/pci/msix.h"
#include "trace.h"

#define TYPE_CXL_ACCEL_TEST "cxl-accel-test"
#define SEED_BYTE           0x42

/*
 * Test-only QOM subclass of cxl-accel, registering extra qom-set/qom-get
 * properties used exclusively by tests/qtest/cxl-type2* to initiate and
 * observe D2H read/write round-trips.
 *
 * realize/reset/config accessors are all inherited unchanged from
 * cxl-accel, so a cxl-accel-test instance behaves identically to a plain
 * cxl-accel one except for having these extra properties available.
 */
struct CXLAccelTestDev {
    CXLAccelDev parent_obj;

    /* First 8 bytes read back by the most recent x-cxl-accel-verify */
    uint64_t verify_first8;

    /* Tag most recently allocated by cxl_accel_test_send_read/_send_write */
    uint8_t last_alloc_tag;

    /*
     * Tag selected by x-cxl-accel-completion-query-tag, read by the
     * x-cxl-accel-completion-status/-first8 getters
     */
    uint8_t query_tag;

    /*
     * Length staged by x-cxl-accel-len, consumed by the next
     * x-cxl-accel-seed/-read/-write/-verify trigger. Split the same way
     * tag/status are, since a QOM property setter can only have one value.
     */
    uint32_t pending_len;
};

/*
 * Sentinel returned by x-cxl-accel-completion-status when the queried tag
 * hasn't completed yet. Different from legitimate status codes
 * (STATUS_OK/STATUS_ERR_OOB/STATUS_ERR_IO are 0/1/2) that get set by
 * completions
 */
#define CXL_ACCEL_TEST_STATUS_PENDING 0xFF

OBJECT_DECLARE_SIMPLE_TYPE(CXLAccelTestDev, CXL_ACCEL_TEST)

/*
 * Initiate a single outbound D2H/H2D read of len bytes at offset. Unlike the
 * MMIO-forwarding path, this doesn't block or bounds-check against the peer's
 * size. Instead, the tag's completion is polled by qtest.
 */
static void cxl_accel_test_send_read(CXLAccelDev *ct2d, uint64_t offset,
                                     uint32_t len, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(ct2d);
    uint8_t tag;
    struct cxl_accel_msg_hdr req;

    if (!ct2d->peer_connected || ct2d->sockfd < 0) {
        error_setg(errp, "cxl-accel-test: cannot send read, "
                         "peer not connected");
        return;
    }

    if (!cxl_accel_tag_alloc(ct2d, OP_READ, offset, len, false, &tag)) {
        error_setg(errp, "cxl-accel-test: cannot send read, "
                         "no free tags available");
        return;
    }
    test->last_alloc_tag = tag;

    req = (struct cxl_accel_msg_hdr){
        .opcode = OP_READ,
        .tag = tag,
        .status = 0,
        .offset = offset,
        .payload_len = len,
    };

    trace_cxl_accel_read_request_sent(req.tag, offset, len);
    cxl_accel_queue_tx(ct2d, &req, NULL, 0);
}

/*
 * Initiate a single outbound D2H/H2D write of len bytes at offset. Splats a
 * known fill byte to fill buffer and sends to peer. The aforementioned fill
 * byte is offset-dependent, allowing us to distinguish between multiple
 * writes to the same peer. Otherwise mirrors cxl_accel_test_send_read.
 */
static void cxl_accel_test_send_write(CXLAccelDev *ct2d, uint64_t offset,
                                      uint32_t len, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(ct2d);
    uint8_t tag;
    struct cxl_accel_msg_hdr hdr;
    g_autofree uint8_t *payload = NULL;
    uint8_t fill;
    uint64_t first8;

    if (!ct2d->peer_connected || ct2d->sockfd < 0) {
        error_setg(errp, "cxl-accel-test: cannot send write, "
                         "peer not connected");
        return;
    }

    if (len > CXL_ACCEL_SOCKET_MAX_PAYLOAD) {
        error_setg(errp, "cxl-accel-test: write exceeds max supported payload");
        return;
    }

    if (!cxl_accel_tag_alloc(ct2d, OP_WRITE, offset, len, false, &tag)) {
        error_setg(errp, "cxl-accel-test: cannot send write, "
                         "no free tags available");
        return;
    }
    test->last_alloc_tag = tag;

    hdr = (struct cxl_accel_msg_hdr){
        .opcode = OP_WRITE,
        .tag = tag,
        .status = 0,
        .offset = offset,
        .payload_len = len,
    };

    /*
     * Fill byte depends on the target offset so that two concurrent writes
     * to different offsets produce distinguishable content on the peer,
     * proving a mix-up didn't occur.
     */
    fill = SEED_BYTE ^ offset;

    payload = g_malloc(len);
    memset(payload, fill, len);

    memset(&first8, fill, sizeof(first8));
    trace_cxl_accel_write_request_sent(hdr.tag, offset, len, first8);
    cxl_accel_queue_tx(ct2d, &hdr, payload, len);
}

/*
 * QOM property setter (called by `qom-set`): stage the length used by the
 * next x-cxl-accel-seed/-read/-write/-verify trigger. Must be set before
 * each such trigger, the same way x-cxl-accel-completion-query-tag must be
 * set before reading x-cxl-accel-completion-status.
 */
static void cxl_accel_test_set_len(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);

    visit_type_uint32(v, name, &test->pending_len, errp);
}

/*
 * QOM property setter (called by `qom-set`): fill this device's own local
 * memory at offset (length derived from the last x-cxl-accel-len) with a known
 * constant so the peer's read returns a recognizable value.
 */
static void cxl_accel_test_set_seed(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t offset;

    if (!visit_type_uint64(v, name, &offset, errp)) {
        return;
    }

    g_autofree uint8_t *buf = g_malloc(test->pending_len);
    memset(buf, SEED_BYTE ^ offset, test->pending_len);
    if (!cxl_accel_write_mem(ct2d, offset, test->pending_len, buf)) {
        warn_report("cxl-accel-test: failed to seed offset %" PRIu64, offset);
    }
}

/*
 * QOM property setter (called by `qom-set`): initiate one read of the
 * peer's memory at offset (length derived from the last x-cxl-accel-len).
 */
static void cxl_accel_test_set_read(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t offset;

    if (!visit_type_uint64(v, name, &offset, errp)) {
        return;
    }

    cxl_accel_test_send_read(ct2d, offset, test->pending_len, errp);
}

/*
 * QOM property setter (called by `qom-set`): initiate one write to the
 * peer's memory at offset (length derived from the last x-cxl-accel-len).
 */
static void cxl_accel_test_set_write(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t offset;

    if (!visit_type_uint64(v, name, &offset, errp)) {
        return;
    }

    cxl_accel_test_send_write(ct2d, offset, test->pending_len, errp);
}

/*
 * QOM property getter (called by `qom-get`): the tag most recently
 * allocated by x-cxl-accel-read/-write, so a qtest can learn
 * which tag was assigned to the request it just issued.
 */
static void cxl_accel_test_get_last_request_tag(Object *obj, Visitor *v,
                                                const char *name, void *opaque,
                                                Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    uint8_t val = test->last_alloc_tag;

    visit_type_uint8(v, name, &val, errp);
}

/*
 * QOM property setter (called by `qom-set`): select which outstanding
 * request's completion the x-cxl-accel-completion-status/-first8 getters
 * below report on. Follows the same set-then-get split as
 * x-cxl-accel-verify/-verify-first8.
 */
static void cxl_accel_test_set_completion_query_tag(Object *obj, Visitor *v,
                                                    const char *name,
                                                    void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    uint8_t tag;

    if (!visit_type_uint8(v, name, &tag, errp)) {
        return;
    }

    test->query_tag = tag;
}

/*
 * QOM property getter (called by `qom-get`): completion status of the tag
 * selected by x-cxl-accel-completion-query-tag, so a qtest can poll/assert
 * on a specific request's outcome independently of any others in flight.
 * Returns CXL_ACCEL_TEST_STATUS_PENDING if that tag hasn't completed yet.
 */
static void cxl_accel_test_get_completion_status(Object *obj, Visitor *v,
                                                 const char *name, void *opaque,
                                                 Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    CXLAccelOutstandingReq *req = &ct2d->outstanding[test->query_tag];

    uint8_t val = CXL_ACCEL_TEST_STATUS_PENDING;

    /*
     * The transport IOThread resolves entries concurrently with this getter,
     * so state and status have to be sampled together under req_lock.
     */
    WITH_QEMU_LOCK_GUARD(&ct2d->req_lock)
    {
        if (req->state == CXL_ACCEL_REQ_COMPLETE) {
            val = req->completion_status;
        }
    }

    visit_type_uint8(v, name, &val, errp);
}

/*
 * QOM property getter (called by `qom-get`): first eight bytes of the
 * completion payload for the tag selected by
 * x-cxl-accel-completion-query-tag. Returns 0 if operation hasn't finished
 * (check -completion-status first to differentiate "not done yet" from "first8
 * is actually 0").
 */
static void cxl_accel_test_get_completion_first8(Object *obj, Visitor *v,
                                                 const char *name, void *opaque,
                                                 Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    CXLAccelOutstandingReq *req = &ct2d->outstanding[test->query_tag];
    uint64_t val = 0;

    WITH_QEMU_LOCK_GUARD(&ct2d->req_lock)
    {
        if (req->state == CXL_ACCEL_REQ_COMPLETE) {
            val = req->completion_data;
        }
    }

    visit_type_uint64(v, name, &val, errp);
}

/*
 * QOM property setter (called by `qom-set`): release a completed tag back
 * to the allocator once the qtest has finished reading its result.
 */
static void cxl_accel_test_set_release_tag(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint8_t tag;

    if (!visit_type_uint8(v, name, &tag, errp)) {
        return;
    }

    WITH_QEMU_LOCK_GUARD(&ct2d->req_lock)
    {
        cxl_accel_tag_free(ct2d, tag);
    }
}

/*
 * QOM property setter (called by `qom-set`): read this device's own local
 * memory at offset (length derived from the last x-cxl-accel-len) and stash its
 * first eight bytes in CXLAccelTestDev. This lets a later `qom-get` of
 * x-cxl-accel-verify-first8 return the read bytes to the user.
 *
 * Split into a setter (takes the offset) plus a separate getter (returns
 * the result) because a single QOM property can't do both: a `qom-get` call
 * carries no input value for a getter to read, so the offset has to arrive
 * via a distinct settable property first. This is the same pattern used by
 * the round-trip read test (x-cxl-accel-seed/x-cxl-accel-read).
 */
static void cxl_accel_test_set_verify(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t offset;

    if (!visit_type_uint64(v, name, &offset, errp)) {
        return;
    }

    g_autofree uint8_t *buf = g_malloc0(test->pending_len);
    if (!cxl_accel_read_mem(ct2d, offset, test->pending_len, buf)) {
        warn_report("cxl-accel-test: failed to verify offset %" PRIu64, offset);
        return;
    }

    test->verify_first8 = 0; /* zero out in case pending_len < 8 */
    memcpy(&test->verify_first8, buf,
           MIN(test->pending_len, sizeof(test->verify_first8)));
}

/*
 * QOM property getter (called by `qom-get`): first 8 bytes read back by
 * the most recent x-cxl-accel-verify.
 */
static void cxl_accel_test_get_verify_first8(Object *obj, Visitor *v,
                                             const char *name, void *opaque,
                                             Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);

    visit_type_uint64(v, name, &test->verify_first8, errp);
}

/*
 * QOM property setter (called by `qom-set`): program and commit HDM decoder 0
 * to map [base, base + mem_size) onto this device's backend with no interleave
 * (IW=0, IG=0), so cxl_type3_dpa() resolves a CFMW host address to
 * host_addr - base. This stands in for the decoder programming a guest kernel
 * would normally do, letting a qtest drive qtest_readq/writeq against the CFMW
 * and reach the real MMIO-forwarding path (cxl_accel_mmio_access) with no
 * guest. `base` must be the CFMW HPA the window is mapped at.
 */
static void cxl_accel_test_set_commit_decoder(Object *obj, Visitor *v,
                                              const char *name, void *opaque,
                                              Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    CXLType3Dev *ct3d = &ct2d->parent_obj;
    uint32_t *cache_mem = ct3d->cxl_cstate.crb.cache_mem_registers;
    uint64_t size = ct3d->cxl_dstate.mem_size;
    uint64_t base;

    if (!visit_type_uint64(v, name, &base, errp)) {
        return;
    }

    cache_mem[R_CXL_HDM_DECODER0_BASE_LO] = (uint32_t)base;
    cache_mem[R_CXL_HDM_DECODER0_BASE_HI] = (uint32_t)(base >> 32);
    cache_mem[R_CXL_HDM_DECODER0_SIZE_LO] = (uint32_t)size;
    cache_mem[R_CXL_HDM_DECODER0_SIZE_HI] = (uint32_t)(size >> 32);
    cache_mem[R_CXL_HDM_DECODER0_CTRL] = 0; /* IW=0, IG=0, uncommitted */

    hdm_decoder_commit(ct3d, 0);
}

/*
 * QOM property getter (called by `qom-get`): whether the device currently has
 * a live peer connection. Lets a qtest that plays the peer itself (over a raw
 * socket) wait until the device-role client's connect() has landed before
 * issuing requests, and observe the teardown/reconnect that a dropped or
 * malformed frame triggers.
 */
static void cxl_accel_test_get_peer_connected(Object *obj, Visitor *v,
                                              const char *name, void *opaque,
                                              Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    bool val = ct2d->peer_connected;

    visit_type_bool(v, name, &val, errp);
}

/*
 * QOM property getter (called by `qom-get`): the peer's memory size as learned
 * by the OP_SPECIAL handshake, or 0 if it hasn't completed on the current
 * connection. A qtest that exercises the MMIO-forwarding path must wait for
 * this to be nonzero, since forwarded accesses fail their bounds check until
 * then.
 */
static void cxl_accel_test_get_peer_memsize(Object *obj, Visitor *v,
                                            const char *name, void *opaque,
                                            Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t val = qatomic_read(&ct2d->peer_memsize);

    visit_type_uint64(v, name, &val, errp);
}

/*
 * QOM property getter (called by `qom-get`): the link status DVSEC register
 * as the guest would read it from config space, i.e. after link_bh has
 * published it, not the transport's internal copy.
 */
static void cxl_accel_test_get_link_status(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    uint32_t val = pci_get_long(PCI_DEVICE(obj)->config +
                                CXL_ACCEL_LINK_DVSEC_OFFSET +
                                CXL_ACCEL_LINK_DVSEC_STATUS);

    visit_type_uint32(v, name, &val, errp);
}

/*
 * QOM property setter (called by `qom-set`): write the link DVSEC control
 * register, as a guest driver would to enable the link interrupt. A qtest
 * has no firmware to map extended config space for it.
 */
static void cxl_accel_test_set_link_ctrl(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    uint16_t val;

    if (!visit_type_uint16(v, name, &val, errp)) {
        return;
    }
    pci_set_word(PCI_DEVICE(obj)->config + CXL_ACCEL_LINK_DVSEC_OFFSET +
                     CXL_ACCEL_LINK_DVSEC_CTRL,
                 val & CXL_ACCEL_LINK_CTRL_IRQ_EN);
}

/*
 * QOM property getter/setter for the link vector's MSI-X pending bit. With no
 * guest to enable MSI-X the function stays masked, so msix_notify() latches
 * the pending bit instead of sending a message; that is what a qtest can see.
 * Setting it (to any value) clears the bit.
 */
static void cxl_accel_test_get_link_irq_pending(Object *obj, Visitor *v,
                                                const char *name, void *opaque,
                                                Error **errp)
{
    PCIDevice *pdev = PCI_DEVICE(obj);
    bool val = pdev->msix_pba[CXL_ACCEL_LINK_MSIX_VEC / 8] &
               (1 << (CXL_ACCEL_LINK_MSIX_VEC % 8));

    visit_type_bool(v, name, &val, errp);
}

static void cxl_accel_test_set_link_irq_pending(Object *obj, Visitor *v,
                                                const char *name, void *opaque,
                                                Error **errp)
{
    bool val;

    if (!visit_type_bool(v, name, &val, errp)) {
        return;
    }
    msix_clr_pending(PCI_DEVICE(obj), CXL_ACCEL_LINK_MSIX_VEC);
}

static void cxl_accel_test_instance_init(Object *obj)
{
    object_property_add(obj, "x-cxl-accel-len", "uint32", NULL,
                        cxl_accel_test_set_len, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-seed", "uint64", NULL,
                        cxl_accel_test_set_seed, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-read", "uint64", NULL,
                        cxl_accel_test_set_read, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-write", "uint64", NULL,
                        cxl_accel_test_set_write, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-last-request-tag", "uint8",
                        cxl_accel_test_get_last_request_tag, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-completion-query-tag", "uint8", NULL,
                        cxl_accel_test_set_completion_query_tag, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-completion-status", "uint8",
                        cxl_accel_test_get_completion_status, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-completion-first8", "uint64",
                        cxl_accel_test_get_completion_first8, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-release-tag", "uint8", NULL,
                        cxl_accel_test_set_release_tag, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-verify", "uint64", NULL,
                        cxl_accel_test_set_verify, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-verify-first8", "uint64",
                        cxl_accel_test_get_verify_first8, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-peer-connected", "bool",
                        cxl_accel_test_get_peer_connected, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-peer-memsize", "uint64",
                        cxl_accel_test_get_peer_memsize, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-commit-decoder", "uint64", NULL,
                        cxl_accel_test_set_commit_decoder, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-link-status", "uint32",
                        cxl_accel_test_get_link_status, NULL, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-link-ctrl", "uint16", NULL,
                        cxl_accel_test_set_link_ctrl, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-link-irq-pending", "bool",
                        cxl_accel_test_get_link_irq_pending,
                        cxl_accel_test_set_link_irq_pending, NULL, NULL);
}

static const TypeInfo cxl_accel_test_info = {
    .name = TYPE_CXL_ACCEL_TEST,
    .parent = TYPE_CXL_ACCEL,
    .instance_size = sizeof(CXLAccelTestDev),
    .instance_init = cxl_accel_test_instance_init,
};

static void cxl_accel_test_register(void)
{
    type_register_static(&cxl_accel_test_info);
}

type_init(cxl_accel_test_register);
