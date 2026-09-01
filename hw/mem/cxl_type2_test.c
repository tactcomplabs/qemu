#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/visitor.h"
#include "qom/object.h"
#include "hw/cxl/cxl_device.h"
#include "trace.h"

#define TYPE_CXL_ACCEL_TEST "cxl-accel-test"
#define SEED_BYTE           0x42

/*
 * Test-only QOM subclass of cxl-accel, registering extra qom-set/qom-get
 * properties used exclusively by tests/qtest/cxl-type2-test.c to initiate and
 * observe D2H read/write round-trips.
 *
 * realize/reset/config accessors are all inherited unchanged from
 * cxl-accel, so a cxl-accel-test instance behaves identically to a plain
 * cxl-accel one except for having these extra properties available.
 *
 * The only additional piece of information is verify_first8- the first eight
 * bytes of the host's cache line.
 */
struct CXLAccelTestDev {
    CXLAccelDev parent_obj;

    /* First 8 bytes read back by the most recent x-cxl-accel-verify-line */
    uint64_t verify_first8;
};

OBJECT_DECLARE_SIMPLE_TYPE(CXLAccelTestDev, CXL_ACCEL_TEST)

/*
 * Initiate a single outbound D2H/H2D read for line_idx. The transport is
 * currently responder-only (nothing initiates a request without the
 * not-yet-implemented MMIO-forwarding path), so this is the injected
 * "first speaker" used to start the round-trip.
 */
static void cxl_accel_test_send_read(CXLAccelDev *ct2d, uint64_t offset,
                                     uint32_t len)
{
    struct cxl_accel_msg_hdr req = {
        .opcode = OP_READ,
        .tag = 1, /* TODO: Find some way to create unique transaction IDs */
        .status = 0,
        .offset = offset,
        .payload_len = len,
    };

    if (!ct2d->peer_connected || ct2d->sockfd < 0) {
        warn_report("cxl-accel-test: cannot send read, peer not connected");
        return;
    }

    /*
     * Tag is hardcoded to 1 (see TODO above), so this test harness can only
     * track one outstanding request at a time.
     */
    if (!g_queue_is_empty(&ct2d->tx_queue)) {
        warn_report("cxl-accel-test: cannot send read, transmission in flight");
        return;
    }

    memcpy(ct2d->tx_scratch, &req, sizeof(req));
    trace_cxl_accel_read_request_sent(req.tag, offset, len);
    cxl_accel_queue_tx(ct2d, 0);
}

/*
 * Initiate a single outbound D2H/H2D write for line_idx, sending a fixed,
 * dummy cache line of local data (not read from any of this
 * device's own memory) so the test can check the peer stored exactly
 * those bytes. Otherwise mirrors cxl_accel_test_send_read.
 */
static void cxl_accel_test_send_write(CXLAccelDev *ct2d, uint64_t offset,
                                      uint32_t len)
{
    struct cxl_accel_msg_hdr hdr = {
        .opcode = OP_WRITE,
        .tag = 1,
        .status = 0,
        .offset = offset,
        .payload_len = len,
    };
    uint64_t first8;

    if (!ct2d->peer_connected || ct2d->sockfd < 0) {
        warn_report("cxl-accel-test: cannot send write, peer not connected");
        return;
    }

    /*
     * Tag is hardcoded to 1 (see cxl_accel_test_send_read()), so this test
     * harness can only track one outstanding request at a time.
     */
    if (!g_queue_is_empty(&ct2d->tx_queue)) {
        warn_report("cxl-accel-test: cannot send write, "
                    "transmission in flight");
        return;
    }

    memcpy(ct2d->tx_scratch, &hdr, sizeof(hdr));
    memset(ct2d->tx_scratch + sizeof(hdr), SEED_BYTE,
           CXL_ACCEL_SOCKET_MAX_PAYLOAD);

    memset(&first8, SEED_BYTE, sizeof(first8));
    trace_cxl_accel_write_request_sent(hdr.tag, offset, len, first8);
    cxl_accel_queue_tx(ct2d, CXL_ACCEL_SOCKET_MAX_PAYLOAD);
}

/*
 * QOM property setter (called by `qom-set`): fill this device's own local
 * line with a known constant so the peer's read returns a
 * recognizable value.
 */
static void cxl_accel_test_set_seed_line(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint16_t line;
    uint64_t offset;

    if (!visit_type_uint16(v, name, &line, errp)) {
        return;
    }

    g_autofree uint8_t *buf = g_malloc(CXL_ACCEL_SOCKET_MAX_PAYLOAD);
    memset(buf, SEED_BYTE, CXL_ACCEL_SOCKET_MAX_PAYLOAD);
    offset = CXL_ACCEL_SOCKET_MAX_PAYLOAD * line;
    if (!cxl_accel_write_mem(ct2d, offset, CXL_ACCEL_SOCKET_MAX_PAYLOAD, buf)) {
        warn_report("cxl-accel-test: failed to seed line %u", line);
    }
}

/*
 * QOM property setter (called by `qom-set`): initiate one read of the
 * peer's line.
 */
static void cxl_accel_test_set_read_line(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint16_t line;
    if (!visit_type_uint16(v, name, &line, errp)) {
        return;
    }

    uint64_t offset = line * CXL_ACCEL_SOCKET_MAX_PAYLOAD;
    cxl_accel_test_send_read(ct2d, offset, CXL_ACCEL_SOCKET_MAX_PAYLOAD);
}

/*
 * QOM property setter (called by `qom-set`): initiate one write to the
 * peer's line.
 */
static void cxl_accel_test_set_write_line(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint16_t line;
    if (!visit_type_uint16(v, name, &line, errp)) {
        return;
    }

    uint64_t offset = line * CXL_ACCEL_SOCKET_MAX_PAYLOAD;
    cxl_accel_test_send_write(ct2d, offset, CXL_ACCEL_SOCKET_MAX_PAYLOAD);
}

/*
 * QOM property getter (called by `qom-get`): status of the most recently
 * received read completion, so a qtest can poll/assert on the outcome
 * instead of scraping trace output.
 */
static void cxl_accel_test_get_last_completion_status(Object *obj, Visitor *v,
                                                      const char *name,
                                                      void *opaque,
                                                      Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint8_t val = ct2d->last_completion_status;

    visit_type_uint8(v, name, &val, errp);
}

/*
 * QOM property getter (called by `qom-get`): first 8 bytes of the most
 * recently received read completion's payload.
 */
static void cxl_accel_test_get_last_completion_first8(Object *obj, Visitor *v,
                                                      const char *name,
                                                      void *opaque,
                                                      Error **errp)
{
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint64_t val = ct2d->last_completion_first8;

    visit_type_uint64(v, name, &val, errp);
}

/*
 * QOM property setter (called by `qom-set`): read this device's own local
 * line from its memory and stash its first 8 bytes in CXLAccelTestDev.
 * This lets a later `qom-get` of x-cxl-accel-verify-line-first8 return
 * the read bytes to the user.

 * Split into a setter (takes the line index) plus a separate getter (returns
 * the result) because a single QOM property can't do both: a `qom-get` call
 * carries no input value for a getter to read, so the line index has to arrive
 * via a distinct settable property first. This is the same pattern for the
 * round-trip read test (x-cxl-accel-seed-line/x-cxl-accel-read-line)
 */
static void cxl_accel_test_set_verify_line(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);
    CXLAccelDev *ct2d = CXL_ACCEL(obj);
    uint16_t line;
    uint64_t offset;
    g_autofree uint8_t *buf = NULL;

    if (!visit_type_uint16(v, name, &line, errp)) {
        return;
    }

    offset = CXL_ACCEL_SOCKET_MAX_PAYLOAD * line;
    buf = g_malloc(CXL_ACCEL_SOCKET_MAX_PAYLOAD);
    if (!cxl_accel_read_mem(ct2d, offset, CXL_ACCEL_SOCKET_MAX_PAYLOAD, buf)) {
        warn_report("cxl-accel-test: failed to verify line %u", line);
        return;
    }

    memcpy(&test->verify_first8, buf, sizeof(test->verify_first8));
}

/*
 * QOM property getter (called by `qom-get`): first 8 bytes read back by
 * the most recent x-cxl-accel-verify-line.
 */
static void cxl_accel_test_get_verify_first8(Object *obj, Visitor *v,
                                             const char *name, void *opaque,
                                             Error **errp)
{
    CXLAccelTestDev *test = CXL_ACCEL_TEST(obj);

    visit_type_uint64(v, name, &test->verify_first8, errp);
}

static void cxl_accel_test_instance_init(Object *obj)
{
    object_property_add(obj, "x-cxl-accel-seed-line", "uint16", NULL,
                        cxl_accel_test_set_seed_line, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-read-line", "uint16", NULL,
                        cxl_accel_test_set_read_line, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-write-line", "uint16", NULL,
                        cxl_accel_test_set_write_line, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-last-completion-status", "uint8",
                        cxl_accel_test_get_last_completion_status, NULL, NULL,
                        NULL);
    object_property_add(obj, "x-cxl-accel-last-completion-first8", "uint64",
                        cxl_accel_test_get_last_completion_first8, NULL, NULL,
                        NULL);
    object_property_add(obj, "x-cxl-accel-verify-line", "uint16", NULL,
                        cxl_accel_test_set_verify_line, NULL, NULL);
    object_property_add(obj, "x-cxl-accel-verify-line-first8", "uint64",
                        cxl_accel_test_get_verify_first8, NULL, NULL, NULL);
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
