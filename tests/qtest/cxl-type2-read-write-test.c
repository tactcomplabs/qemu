/*
 * QTest testcase for the cxl-accel D2H read round-trip
 *
 * Spawns two QEMU instances (host role + device role), each with a
 * cxl-accel-test device connected over a real Unix domain socket, and
 * drives the test-only x-cxl-accel-* QOM properties (registered by
 * hw/mem/cxl_type2_test.c) to seed a region on the host, trigger a read from
 * the device, and confirm the correct bytes come back -- with no guest OS,
 * kernel driver, or MMIO-forwarding path involved.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qnum.h"

#define QEMU_ACCEL_CMD                                                         \
    "-machine q35,cxl=on "                                                     \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 "                           \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G "                          \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 "                        \
    "-object memory-backend-ram,id=cxl-mem0,size=256M "                        \
    "-object memory-backend-ram,id=cxl-lsa0,size=1M "                          \
    "-device cxl-accel-test,bus=rp0,memdev=cxl-mem0,lsa=cxl-lsa0,id=dev0,"     \
    "socket-path=%s,socket-role=%s"

#define DEV_PATH "/machine/peripheral/dev0"

/* Every byte of a seeded region is (SEED_BYTE ^ offset) */
#define SEED_OFFSET    0x1000 /* arbitrary value */
#define SEED_LEN       37     /* arbitrary value */
#define SEED_BYTE      0x42   /* same as cxl_type2_test.c */
#define STATUS_OK      0
#define STATUS_PENDING 0xFF /* same as cxl_type2_test.c */

static uint64_t expected_first8(uint64_t offset)
{
    uint8_t byte = SEED_BYTE ^ (uint8_t)offset;
    uint64_t val = 0;

    for (int i = 0; i < 8; i++) {
        val = (val << 8) | byte;
    }
    return val;
}

static void qom_set_uint(QTestState *qts, const char *property, uint64_t value)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-set', 'arguments': "
                                "{ 'path': %s, 'property': %s, "
                                "'value': %" PRIu64 " } }",
                                DEV_PATH, property, value);

    g_assert_true(qdict_haskey(response, "return"));
    qobject_unref(response);
}

static uint64_t qom_get_uint(QTestState *qts, const char *property)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-get', 'arguments': "
                                "{ 'path': %s, 'property': %s } }",
                                DEV_PATH, property);
    uint64_t val;

    g_assert_true(qdict_haskey(response, "return"));
    val = qnum_get_uint(qobject_to(QNum, qdict_get(response, "return")));
    qobject_unref(response);
    return val;
}

/*
 * Select `tag` via x-cxl-accel-completion-query-tag and poll
 * x-cxl-accel-completion-status until that specific tag's request
 * completes (bounded deadline, mirrors tests/qtest/ivshmem-test.c). Returns
 * the completion status; x-cxl-accel-completion-first8 can be read
 * immediately after using the same tag.
 */
static uint8_t poll_tag_completion(QTestState *qts, uint8_t tag)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    uint64_t status;

    qom_set_uint(qts, "x-cxl-accel-completion-query-tag", tag);
    while ((status = qom_get_uint(qts, "x-cxl-accel-completion-status")) ==
           STATUS_PENDING) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    return status;
}

static void test_d2h_read_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "device");
    QTestState *host, *dev;
    uint8_t tag;

    /*
     * The host role bind()s/listen()s inside realize(); start it first so
     * the device role's connect() succeeds without needing to wait/retry.
     */
    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-seed", SEED_OFFSET);
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-read", SEED_OFFSET);
    tag = qom_get_uint(dev, "x-cxl-accel-last-request-tag");

    g_assert_cmpint(poll_tag_completion(dev, tag), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(SEED_OFFSET));
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

static void test_d2h_write_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "device");
    QTestState *host, *dev;
    uint8_t tag;

    /*
     * The host role bind()s/listen()s inside realize(); start it first so
     * the device role's connect() succeeds without needing to wait/retry.
     */
    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-write", SEED_OFFSET);
    tag = qom_get_uint(dev, "x-cxl-accel-last-request-tag");

    /* No payload expected in completion, but still track status */
    g_assert_cmpint(poll_tag_completion(dev, tag), ==, STATUS_OK);
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag);

    /*
     * By the time the device's completion arrived, the host had already
     * stored the write (it sends the completion only after doing so on its
     * own connection), so a single synchronous check suffices here.
     */
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-verify", SEED_OFFSET);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-verify-first8"), ==,
                    expected_first8(SEED_OFFSET));

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

static void test_d2h_concurrent_reads(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "device");

    /*
     * Pick offsets far enough apart to ensure the local writes don't overlap.
     * Also, make sure lowest byte differs between offsets to prevent
     * expected_first8 from being the same for both transactions
     */
    const uint64_t offset_a = 0x1010, offset_b = 0x2020;
    QTestState *host, *dev;
    uint8_t tag_a, tag_b;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-seed", offset_a);
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-seed", offset_b);

    /*
     * Issue both reads before waiting on either, to prove the transport
     * tracks more than one outstanding request at a time.
     */
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-read", offset_a);
    tag_a = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-read", offset_b);
    tag_b = qom_get_uint(dev, "x-cxl-accel-last-request-tag");

    g_assert_cmpint(tag_a, !=, tag_b);

    /*
     * Resolve out of order (b then a) to prove completions are demuxed by
     * tag rather than by arrival/request order.
     */
    g_assert_cmpint(poll_tag_completion(dev, tag_b), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(offset_b));
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag_b);

    g_assert_cmpint(poll_tag_completion(dev, tag_a), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(offset_a));
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag_a);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

static void test_d2h_concurrent_writes(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "device");
    const uint64_t offset_a = 0x1010, offset_b = 0x2020;
    QTestState *host, *dev;
    uint8_t tag_a, tag_b;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-write", offset_a);
    tag_a = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-write", offset_b);
    tag_b = qom_get_uint(dev, "x-cxl-accel-last-request-tag");

    g_assert_cmpint(tag_a, !=, tag_b);

    g_assert_cmpint(poll_tag_completion(dev, tag_b), ==, STATUS_OK);
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag_b);
    g_assert_cmpint(poll_tag_completion(dev, tag_a), ==, STATUS_OK);
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag_a);

    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-verify", offset_a);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-verify-first8"), ==,
                    expected_first8(offset_a));
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-verify", offset_b);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-verify-first8"), ==,
                    expected_first8(offset_b));

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/cxl/type2/d2h_read_roundtrip", test_d2h_read_roundtrip);
    qtest_add_func("/cxl/type2/d2h_write_roundtrip", test_d2h_write_roundtrip);
    qtest_add_func("/cxl/type2/d2h_concurrent_reads",
                   test_d2h_concurrent_reads);
    qtest_add_func("/cxl/type2/d2h_concurrent_writes",
                   test_d2h_concurrent_writes);
    return g_test_run();
}
