/*
 * QTest testcase for the cxl-accel D2H read round-trip
 *
 * Spawns two QEMU instances (host role + device role), each with a
 * cxl-accel-test device connected over a real Unix domain socket, and
 * drives the test-only x-cxl-accel-* QOM properties (registered by
 * hw/mem/cxl_type2_test.c) to seed a line on the host, trigger a read from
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

/* Every byte of a seeded line is (0xA5 ^ line_idx); STATUS_OK == 0x00 */
#define SEED_LINE 3
#define SEED_BYTE 0x42
#define STATUS_OK 0

static void qom_set_uint(QTestState *qts, const char *property, uint16_t value)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-set', 'arguments': "
                                "{ 'path': %s, 'property': %s, "
                                "'value': %u } }",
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

static void test_d2h_read_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, sock_path, "device");
    QTestState *host, *dev;
    gint64 deadline;
    uint64_t expect_first8 = 0;

    for (int i = 0; i < 8; i++) {
        expect_first8 = (expect_first8 << 8) | SEED_BYTE;
    }

    /*
     * The host role bind()s/listen()s inside realize(); start it first so
     * the device role's connect() succeeds without needing to wait/retry.
     */
    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(host, "x-cxl-accel-seed-line", SEED_LINE);
    qom_set_uint(dev, "x-cxl-accel-read-line", SEED_LINE);

    /*
     * The request/completion round trip happens asynchronously over the
     * two subprocesses' own event loops; poll with a bounded deadline
     * (mirrors tests/qtest/ivshmem-test.c).
     */
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qom_get_uint(dev, "x-cxl-accel-last-completion-first8") == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }

    g_assert_cmpint(qom_get_uint(dev, "x-cxl-accel-last-completion-status"), ==,
                    STATUS_OK);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-last-completion-first8"), ==,
                    expect_first8);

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
    gint64 deadline;
    uint64_t expect_first8 = 0;
    uint64_t got_first8;

    for (int i = 0; i < 8; i++) {
        expect_first8 = (expect_first8 << 8) | SEED_BYTE;
    }

    /*
     * The host role bind()s/listen()s inside realize(); start it first so
     * the device role's connect() succeeds without needing to wait/retry.
     */
    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(dev, "x-cxl-accel-write-line", SEED_LINE);

    /*
     * A write completion carries no payload (it's just a status ack), so
     * unlike the read case there's nothing on the device side to poll.
     * Instead poll the host's own memory directly: x-cxl-accel-verify-line
     * re-reads the given line on every call, and x-cxl-accel-verify-line-
     * first8 reports what it found. If first8 changes from the default value
     * (0), our write must have completed. Bounded deadline mirrors
     * tests/qtest/ivshmem-test.c.
     */
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (true) {
        qom_set_uint(host, "x-cxl-accel-verify-line", SEED_LINE);
        got_first8 = qom_get_uint(host, "x-cxl-accel-verify-line-first8");
        if (got_first8 != 0) {
            break;
        }
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }

    g_assert_cmphex(got_first8, ==, expect_first8);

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
    return g_test_run();
}
