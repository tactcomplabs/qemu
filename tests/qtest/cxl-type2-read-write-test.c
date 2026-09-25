/*
 * QTest testcase for the cxl-accel D2H read round-trip
 *
 * Spawns two QEMU instances (host role + device role), each with a
 * cxl-accel-test device connected over a real Unix domain socket, and
 * drives the test-only x-cxl-accel-* QOM properties (registered by
 * hw/mem/cxl_type2_test.c) to seed a region on one side, trigger a read or
 * write from the other, and confirm the correct bytes arrive -- with no guest
 * OS or kernel driver involved. Most tests inject requests directly; the
 * *_mmio_* tests go through the real MMIO-forwarding path via qtest_readq/
 * writeq against the CXL fixed memory window.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qnum.h"

/* Common machine fragment shared by every launch below. */
#define QEMU_ACCEL_MACHINE                                                     \
    "-machine q35,cxl=on "                                                     \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 "                           \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G "                          \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 "                        \
    "-object memory-backend-ram,id=cxl-mem0,size=%uM "                         \
    "-object memory-backend-ram,id=cxl-lsa0,size=1M "

/* %s = socket path, %s = socket role ("host"/"device") */
#define QEMU_ACCEL_CMD                                                         \
    QEMU_ACCEL_MACHINE                                                         \
    "-device cxl-accel-test,bus=rp0,memdev=cxl-mem0,lsa=cxl-lsa0,id=dev0,"     \
    "socket-path=%s,socket-role=%s"

/*
 * Same as QEMU_ACCEL_CMD but binds the device's transport to a user-supplied
 * IOThread instead of the private one realize() would otherwise create, so the
 * "iothread" link property (owns_iothread == false path) gets exercised.
 * %s = socket path, %s = socket role.
 */
#define QEMU_ACCEL_IOTHREAD_CMD                                                \
    QEMU_ACCEL_MACHINE                                                         \
    "-object iothread,id=cxlio "                                               \
    "-device cxl-accel-test,bus=rp0,memdev=cxl-mem0,lsa=cxl-lsa0,id=dev0,"     \
    "socket-path=%s,socket-role=%s,iothread=cxlio"

#define DEV_PATH "/machine/peripheral/dev0"

/* Every byte of a seeded region is (SEED_BYTE ^ offset) */
#define SEED_OFFSET    0x1000 /* arbitrary value */
#define SEED_LEN       37     /* arbitrary value */
#define SEED_BYTE      0x42   /* same as cxl_type2_test.c */
#define STATUS_OK      0
#define STATUS_ERR_IO  0x02 /* same as cxl_type2.c */
#define STATUS_PENDING 0xFF /* same as cxl_type2_test.c */

/* Memory sizes, with offsets for testing OOB accesses */
#define NORMAL_MEM_SIZE 256 /* 256 MiB */
#define SMALL_MEM_SIZE  128 /* 128 MiB */
#define MIB_TO_BYTES(n) ((uint64_t)(n) * 1024 * 1024)
#define ASYM_OOB_OFFSET (128ULL * 1024 * 1024) /* OOB for small memory size */
#define OOB_OFFSET      (512ULL * 1024 * 1024) /* OOB for both memory sizes */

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

static bool qom_get_bool(QTestState *qts, const char *property)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-get', 'arguments': "
                                "{ 'path': %s, 'property': %s } }",
                                DEV_PATH, property);
    bool val;

    g_assert_true(qdict_haskey(response, "return"));
    val = qdict_get_bool(response, "return");
    qobject_unref(response);
    return val;
}

/* Bounded wait until the device reports its peer connection is up. */
static void wait_peer_connected(QTestState *qts)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (!qom_get_bool(qts, "x-cxl-accel-peer-connected")) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
}

/*
 * Bounded wait until the memsize handshake on the current connection has
 * informed this side the peer's size, and check it learned the right one. The
 * MMIO-forwarding path fails every access until then.
 */
static void wait_peer_memsize(QTestState *qts, uint64_t expected)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    uint64_t size = 0;

    while (size == 0) {
        size = qom_get_uint(qts, "x-cxl-accel-peer-memsize");
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    g_assert_cmphex(size, ==, expected);
}

/*
 * Find the HPA the CXL fixed memory window is mapped at by parsing the flat
 * memory tree, rather than hardcoding an address that shifts with the machine
 * config. The CFMW MemoryRegion is named "cxl-fixed-memory-region". Once found,
 * instruct the cxl-accel-test device to commit the decoder starting at `base`
 */
static uint64_t mmio_setup(QTestState *qts)
{
    g_autofree char *out = qtest_hmp(qts, "info mtree -f");
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);

    for (int i = 0; lines[i]; i++) {
        /*
         * The HMP line we're searching for will look like:
         * addr_start-addr_end (prio 0, i/o): cxl-fixed-memory-region
         */
        if (strstr(lines[i], "cxl-fixed-memory-region")) {
            const char *p = lines[i];
            while (*p == ' ') {
                p++;
            }
            uint64_t base = g_ascii_strtoull(p, NULL, 16);
            qom_set_uint(qts, "x-cxl-accel-commit-decoder", base);
            return base;
        }
    }
    g_assert_not_reached();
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
    uint64_t status = STATUS_PENDING;

    qom_set_uint(qts, "x-cxl-accel-completion-query-tag", tag);
    while (status == STATUS_PENDING) {
        status = qom_get_uint(qts, "x-cxl-accel-completion-status");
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
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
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
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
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
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");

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
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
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

/*
 * A read and a write to an offset past the backend must both come back with a
 * non-OK completion status rather than being silently reported as OK. The peer
 * fails the access in cxl_accel_dpa_to_as() and returns STATUS_ERR_IO. This is
 * currently the only test covering completions carrying a status error.
 */
static void test_d2h_oob_status(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    QTestState *host, *dev;
    uint8_t tag;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-read", OOB_OFFSET);
    tag = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    g_assert_cmpint(poll_tag_completion(dev, tag), ==, STATUS_ERR_IO);
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag);

    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-write", OOB_OFFSET);
    tag = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    g_assert_cmpint(poll_tag_completion(dev, tag), ==, STATUS_ERR_IO);
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Host (128M) and device (256M) with different memdev sizes. Each side's CXL
 * window is sized by its own memdev, but accesses land in the peer's, so:
 *
 * - A request for a DPA past the end of the host's memory but inside the
 *   device's is valid on the wire and must be answered. The host's MMIO path
 *   can't produce one (its HDM decoder ends at 128M, so cxl_type3_dpa() rejects
 *   it before the peer_memsize check), so it is injected.
 * - The device's window reaches past the end of the host's memory. Those MMIO
 *   accesses decode fine locally and must be refused by the peer_memsize
 *   check, including one straddling the end, without dropping the link.
 *
 * qtest_readq() discards the MemTxResult and a failed read returns 0, so each
 * expected failure is paired with a seeded (nonzero) in-bounds read.
 */
static void test_asymmetric_backends(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, SMALL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    const uint64_t host_edge = ASYM_OOB_OFFSET - 8; /* in bounds on host */
    QTestState *host, *dev;
    uint64_t host_base, dev_base;
    uint8_t tag;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    /* Make sure handshake goes through so that we know peer's size */
    wait_peer_memsize(dev, MIB_TO_BYTES(SMALL_MEM_SIZE));
    wait_peer_memsize(host, MIB_TO_BYTES(NORMAL_MEM_SIZE));
    host_base = mmio_setup(host);
    dev_base = mmio_setup(dev);

    /*
     * Case I: Host successfully reads an address outside of its bounds, but
     * inside the device's. This must be done outside of the MMIO path, as
     * the bounds check inside cxl_type3_dpa() will fire before the host submits
     * the transaction.
     */
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-seed", ASYM_OOB_OFFSET);
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-read", ASYM_OOB_OFFSET);

    tag = qom_get_uint(host, "x-cxl-accel-last-request-tag");
    g_assert_cmpint(poll_tag_completion(host, tag), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(ASYM_OOB_OFFSET));
    qom_set_uint(host, "x-cxl-accel-release-tag", tag);

    /*
     * Case II: MMIO reads from 128 MB host to 256 MB device
     * Seed the device at the host's decoder edge and test reads at and beyond
     * the edge. The former should work and the latter should fail without
     * starting a transaction, since the address is outside the host's decoder
     * range
     */
    qom_set_uint(dev, "x-cxl-accel-len", sizeof(uint64_t));
    qom_set_uint(dev, "x-cxl-accel-seed", host_edge);
    g_assert_cmphex(qtest_readq(host, host_base + host_edge), ==,
                    expected_first8(host_edge));
    g_assert_cmphex(qtest_readq(host, host_base + ASYM_OOB_OFFSET), ==, 0);

    /*
     * Case III: MMIO reads from the 256 MB device to 128 MB host
     * Symmetric case of previous test. This time, the second transaction
     * should fail due to bounds checking with the device's peer_memsize, since
     * host_edge + 4 is a valid address within the device's decoder range.
     */
    qom_set_uint(host, "x-cxl-accel-len", sizeof(uint64_t));
    qom_set_uint(host, "x-cxl-accel-seed", host_edge);
    g_assert_cmphex(qtest_readq(dev, dev_base + host_edge), ==,
                    expected_first8(host_edge));
    g_assert_cmphex(qtest_readq(dev, dev_base + host_edge + 4), ==, 0);

    /* Refused writes don't reach the host, and the link survives */
    qtest_writeq(dev, dev_base + ASYM_OOB_OFFSET - 4, 0);
    g_assert_true(qom_get_bool(dev, "x-cxl-accel-peer-connected"));
    g_assert_cmphex(qtest_readq(dev, dev_base + host_edge), ==,
                    expected_first8(host_edge));

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Both roles initiate at once: the device reads the host's seeded memory while
 * the host concurrently reads the device's seeded memory. Each side is
 * simultaneously an initiator (blocked on its own tag) and a responder
 * (servicing the peer's read on its IOThread). This is the symmetric-peer case
 * the transport is designed around. Inbound requests are handled by the
 * IOThread, never on the thread that is itself waiting on the peer, so the two
 * outstanding reads cannot deadlock each other.
 */
static void test_bidirectional_reads(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    /* Distinct offsets with differing low bytes so the two patterns differ. */
    const uint64_t off_host = 0x1010, off_dev = 0x2020;
    QTestState *host, *dev;
    uint8_t tag_d, tag_h;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    /* Each side seeds its own local memory with a recognizable pattern. */
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-seed", off_host);
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-seed", off_dev);

    /* Issue both reads before waiting on either, so they overlap in flight. */
    qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(dev, "x-cxl-accel-read", off_host);
    tag_d = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(host, "x-cxl-accel-read", off_dev);
    tag_h = qom_get_uint(host, "x-cxl-accel-last-request-tag");

    /* The device read returns the host's pattern... */
    g_assert_cmpint(poll_tag_completion(dev, tag_d), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(off_host));
    qom_set_uint(dev, "x-cxl-accel-release-tag", tag_d);

    /* ...and the host read returns the device's pattern. */
    g_assert_cmpint(poll_tag_completion(host, tag_h), ==, STATUS_OK);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-completion-first8"), ==,
                    expected_first8(off_dev));
    qom_set_uint(host, "x-cxl-accel-release-tag", tag_h);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Spam many reads at once and resolve them in reverse order. This stresses
 * the tag allocator, the outstanding[] table, tx_queue draining and per-tag
 * completion demux far past the two-outstanding case, while staying under the
 * 255-tag ceiling.
 */
#define MANY_COUNT  200
#define MANY_BASE   0x10000
#define MANY_STRIDE 0x1000 /* > SEED_LEN, so seeded regions never overlap */

static void test_d2h_concurrent_many(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    QTestState *host, *dev;
    uint8_t tags[MANY_COUNT];

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);

    /* Seed the MANY_COUNT blocks on the host */
    for (int i = 0; i < MANY_COUNT; i++) {
        uint64_t off = MANY_BASE + (uint64_t)i * MANY_STRIDE;
        qom_set_uint(host, "x-cxl-accel-len", SEED_LEN);
        qom_set_uint(host, "x-cxl-accel-seed", off);
    }

    /* Seed the MANY_COUNT blocks on the device */
    for (int i = 0; i < MANY_COUNT; i++) {
        uint64_t off = MANY_BASE + (uint64_t)i * MANY_STRIDE;
        qom_set_uint(dev, "x-cxl-accel-len", SEED_LEN);
        qom_set_uint(dev, "x-cxl-accel-read", off);
        tags[i] = qom_get_uint(dev, "x-cxl-accel-last-request-tag");
    }

    /* Resolve in reverse of issue order to prove tag-based demux at scale. */
    for (int i = MANY_COUNT - 1; i >= 0; i--) {
        uint64_t off = MANY_BASE + (uint64_t)i * MANY_STRIDE;
        g_assert_cmpint(poll_tag_completion(dev, tags[i]), ==, STATUS_OK);
        g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-completion-first8"), ==,
                        expected_first8(off));
        qom_set_uint(dev, "x-cxl-accel-release-tag", tags[i]);
    }

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Repeat a basic read round-trip with both processes binding their transport
 * to a user-supplied IOThread (the "iothread" link property) rather than the
 * private one realize() creates. Exercises the owns_iothread == false setup and
 * teardown that the default-launch tests never reach.
 */
static void test_shared_iothread_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd = g_strdup_printf(
        QEMU_ACCEL_IOTHREAD_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd = g_strdup_printf(
        QEMU_ACCEL_IOTHREAD_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    QTestState *host, *dev;
    uint8_t tag;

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

/*
 * Test the MMIO-forwarding path instead of the injected test properties. It
 * commits the device's HDM decoder, then does a genuine qtest_readq/writeq
 * against the CFMW. This traps into cxl_accel_mmio_access(), which allocates a
 * tag, queues the frame, drops the BQL and blocks on the per-tag QemuEvent
 * until the transport IOThread wakes it with the peer's completion.
 */
static void test_d2h_mmio_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    const uint64_t wval = 0x1122334455667788ULL;
    const uint64_t offset = 0;
    QTestState *host, *dev;
    uint64_t base;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);
    wait_peer_memsize(dev, MIB_TO_BYTES(NORMAL_MEM_SIZE));
    base = mmio_setup(dev);

    /* Host seeds offset 0; a forwarded read of the CFMW returns that pattern */
    qom_set_uint(host, "x-cxl-accel-len", sizeof(wval));
    qom_set_uint(host, "x-cxl-accel-seed", offset);
    g_assert_cmphex(qtest_readq(dev, base), ==, expected_first8(offset));

    /* A forwarded write lands in the host's backend; verify it there. */
    qtest_writeq(dev, base, wval);
    qom_set_uint(host, "x-cxl-accel-len", sizeof(wval));
    qom_set_uint(host, "x-cxl-accel-verify", offset);
    g_assert_cmphex(qom_get_uint(host, "x-cxl-accel-verify-first8"), ==, wval);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Mirror of test_d2h_mmio_roundtrip() with the host role as the initiator.
 * The host never sends the memsize handshake itself; it learns the device's
 * size from the device's OP_SPECIAL request, so this fails if that request's
 * payload isn't recorded (every host-side access would fail its bounds check).
 */
static void test_h2d_mmio_roundtrip(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "device");
    const uint64_t wval = 0x8877665544332211ULL;
    const uint64_t offset = 0x2000;
    QTestState *host, *dev;
    uint64_t base;

    host = qtest_init(host_cmd);
    dev = qtest_init(dev_cmd);
    wait_peer_memsize(host, MIB_TO_BYTES(NORMAL_MEM_SIZE));
    base = mmio_setup(host);

    /* Device seeds offset; a forwarded host read returns that pattern */
    qom_set_uint(dev, "x-cxl-accel-len", sizeof(wval));
    qom_set_uint(dev, "x-cxl-accel-seed", offset);
    g_assert_cmphex(qtest_readq(host, base + offset), ==,
                    expected_first8(offset));

    /* A forwarded host write lands in the device's backend */
    qtest_writeq(host, base + offset, wval);
    qom_set_uint(dev, "x-cxl-accel-len", sizeof(wval));
    qom_set_uint(dev, "x-cxl-accel-verify", offset);
    g_assert_cmphex(qom_get_uint(dev, "x-cxl-accel-verify-first8"), ==, wval);

    qtest_quit(dev);
    qtest_quit(host);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * Start the device role before the host is listening. Its realize-time
 * connect fails and the link comes up later from the reconnect
 * timer on the IOThread, which must still run the memsize handshake so MMIO
 * forwarding works in both directions.
 */
static void test_device_first_mmio(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-test-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    g_autofree char *host_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, NORMAL_MEM_SIZE, sock_path, "host");
    g_autofree char *dev_cmd =
        g_strdup_printf(QEMU_ACCEL_CMD, SMALL_MEM_SIZE, sock_path, "device");
    const uint64_t offset = 0x3030;
    QTestState *host, *dev;
    uint64_t dev_base, host_base;

    dev = qtest_init(dev_cmd);
    g_assert_false(qom_get_bool(dev, "x-cxl-accel-peer-connected"));
    g_assert_cmpuint(qom_get_uint(dev, "x-cxl-accel-peer-memsize"), ==, 0);

    host = qtest_init(host_cmd);
    wait_peer_connected(dev);
    wait_peer_memsize(dev, MIB_TO_BYTES(NORMAL_MEM_SIZE));
    wait_peer_memsize(host, MIB_TO_BYTES(SMALL_MEM_SIZE));

    dev_base = mmio_setup(dev);
    host_base = mmio_setup(host);

    qom_set_uint(host, "x-cxl-accel-len", sizeof(uint64_t));
    qom_set_uint(host, "x-cxl-accel-seed", offset);
    g_assert_cmphex(qtest_readq(dev, dev_base + offset), ==,
                    expected_first8(offset));

    qom_set_uint(dev, "x-cxl-accel-len", sizeof(uint64_t));
    qom_set_uint(dev, "x-cxl-accel-seed", offset);
    g_assert_cmphex(qtest_readq(host, host_base + offset), ==,
                    expected_first8(offset));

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
    qtest_add_func("/cxl/type2/d2h_oob_status", test_d2h_oob_status);
    qtest_add_func("/cxl/type2/asymmetric_backends", test_asymmetric_backends);
    qtest_add_func("/cxl/type2/bidirectional_reads", test_bidirectional_reads);
    qtest_add_func("/cxl/type2/d2h_concurrent_many", test_d2h_concurrent_many);
    qtest_add_func("/cxl/type2/shared_iothread_roundtrip",
                   test_shared_iothread_roundtrip);
    qtest_add_func("/cxl/type2/d2h_mmio_roundtrip", test_d2h_mmio_roundtrip);
    qtest_add_func("/cxl/type2/h2d_mmio_roundtrip", test_h2d_mmio_roundtrip);
    qtest_add_func("/cxl/type2/device_first_mmio", test_device_first_mmio);
    return g_test_run();
}
