/*
 * QTest testcases for the cxl-accel transport teardown/error paths
 *
 * Unlike cxl-type2-read-write-test.c, which pairs two real QEMU instances that
 * always answer each other correctly, these tests make the test process itself
 * the peer. It binds/listens the Unix socket itself and writes the wire
 * protocol by hand, so it can drive the adversarial cases a well-behaved peer
 * never produces (e.g. a malformed frame, an abrupt disconnect, a peer that
 * never answers (watchdog), and tag exhaustion). QEMU-under-test runs a single
 * cxl-accel-test device in the "device" (client) role, which is the initiator
 * that owns the x-cxl-accel-* properties.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/sockets.h"
#include "libqtest.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qnum.h"

/* Device-role (client) launch; %s = socket path. The test is the server. */
#define QEMU_XPORT_CMD                                                         \
    "-machine q35,cxl=on "                                                     \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 "                           \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G "                          \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 "                        \
    "-object memory-backend-ram,id=cxl-mem0,size=256M "                        \
    "-object memory-backend-ram,id=cxl-lsa0,size=1M "                          \
    "-device cxl-accel-test,bus=rp0,memdev=cxl-mem0,lsa=cxl-lsa0,id=dev0,"     \
    "socket-path=%s,socket-role=device"

#define DEV_PATH "/machine/peripheral/dev0"

/* Wire constants, kept in sync with hw/mem/cxl_type2.c by hand. */
#define OP_READ       0x00
#define OP_WRITE      0x01
#define OP_COMPLETION 0x02
#define OP_SPECIAL    0x03
#define OP_BOGUS      0x7f /* not a valid opcode: forces frame rejection */

#define STATUS_OK       0x00
#define STATUS_ERR_CONN 0x03
#define STATUS_PENDING  0xFF /* same as cxl_type2_test.c */

#define HDR_SIZE 15

#define SEED_LEN  37     /* arbitrary, matches the read-write test */
#define IN_BOUNDS 0x1000 /* an offset comfortably inside the 256M backend */

/* Size the fake peer reports; same as the device's own backend */
#define FAKE_PEER_MEM_SIZE (256ULL * 1024 * 1024)

/* Usable tags are 1..255; the 256th concurrent request must be refused. */
#define USABLE_TAGS 255

/* Generous bounds; connect/reconnect is retried every 500ms device-side. */
#define CONN_TIMEOUT_MS 5000
/* Must exceed CXL_ACCEL_REQ_TIMEOUT_MS (5000ms) so the watchdog fires first. */
#define WATCHDOG_WAIT_S 8

/* On-wire header, packed to the documented 15 bytes. */
typedef struct QEMU_PACKED {
    uint8_t opcode;
    uint8_t tag;
    uint8_t status;
    uint64_t offset;
    uint32_t payload_len;
} accel_hdr;

QEMU_BUILD_BUG_ON(sizeof(accel_hdr) != HDR_SIZE);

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

/* Like qom_set_uint but returns whether the set succeeded, without assert. */
static bool qom_try_set_uint(QTestState *qts, const char *property,
                             uint64_t value)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-set', 'arguments': "
                                "{ 'path': %s, 'property': %s, "
                                "'value': %" PRIu64 " } }",
                                DEV_PATH, property, value);
    bool ok = qdict_haskey(response, "return");

    qobject_unref(response);
    return ok;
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

/*
 * Poll a specific tag's completion until it resolves or `timeout_s` elapses.
 * Mirrors poll_tag_completion() in cxl-type2-read-write-test.c but takes an
 * explicit timeout so the watchdog case can wait past the 5s request deadline.
 */
static uint8_t poll_tag_completion(QTestState *qts, uint8_t tag, int timeout_s)
{
    gint64 deadline =
        g_get_monotonic_time() + (gint64)timeout_s * G_TIME_SPAN_SECOND;
    uint64_t status = STATUS_PENDING;

    qom_set_uint(qts, "x-cxl-accel-completion-query-tag", tag);
    while (status == STATUS_PENDING) {
        status = qom_get_uint(qts, "x-cxl-accel-completion-status");
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    return status;
}

/* Bounded wait until device reports that peer is connected */
static void wait_peer_connected(QTestState *qts)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (!qom_get_bool(qts, "x-cxl-accel-peer-connected")) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
}

/* ---- raw fake-peer socket helpers ---- */

static int fake_peer_listen(const char *path)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(strlen(path), <, sizeof(addr.sun_path));
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    unlink(path);
    g_assert_cmpint(bind(fd, (struct sockaddr *)&addr, sizeof(addr)), ==, 0);
    g_assert_cmpint(listen(fd, 1), ==, 0);
    return fd;
}

/* Wait up to CONN_TIMEOUT_MS for the device-role client to (re)connect. */
static int fake_peer_accept(int listen_fd)
{
    GPollFD pfd = { .fd = listen_fd, .events = G_IO_IN };
    int conn;

    g_assert_cmpint(g_poll(&pfd, 1, CONN_TIMEOUT_MS), >, 0);
    conn = accept(listen_fd, NULL, NULL);
    g_assert_cmpint(conn, >=, 0);
    return conn;
}

/* Read exactly n bytes, honoring a deadline; false on timeout/EOF/error. */
static bool recv_all(int fd, void *buf, size_t n, int timeout_ms)
{
    gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
    uint8_t *p = buf;
    size_t got = 0;

    while (got < n) {
        int remain_ms = (deadline - g_get_monotonic_time()) / 1000;
        GPollFD pfd = { .fd = fd, .events = G_IO_IN };
        ssize_t r;

        if (remain_ms <= 0 || g_poll(&pfd, 1, remain_ms) <= 0) {
            return false;
        }
        r = recv(fd, p + got, n - got, 0);
        if (r <= 0) {
            return false; /* EOF or error */
        }
        got += r;
    }
    return true;
}

static void send_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    size_t sent = 0;

    while (sent < n) {
        ssize_t r = send(fd, p + sent, n - sent, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        g_assert_cmpint(r, >, 0);
        sent += r;
    }
}

/*
 * Receive one request frame from the device. The device only ever initiates
 * OP_READ/OP_WRITE; OP_WRITE carries payload_len bytes we drain and discard.
 * Returns the parsed header via *hdr.
 */
static bool recv_request(int fd, accel_hdr *hdr)
{
    if (!recv_all(fd, hdr, HDR_SIZE, CONN_TIMEOUT_MS)) {
        return false;
    }
    if (hdr->opcode == OP_WRITE && hdr->payload_len) {
        g_autofree uint8_t *drain = g_malloc(hdr->payload_len);
        if (!recv_all(fd, drain, hdr->payload_len, CONN_TIMEOUT_MS)) {
            return false;
        }
    }
    return true;
}

/*
 * Every time the device (client) connects, its first frame is an OP_SPECIAL
 * carrying its local memsize. Check that, then reply with our memsize to
 * complete the handshake. Do this before reading any requests the test issues
 * on behalf of the device, since the OP_SPECIAL frame is ahead of them on the
 * stream.
 */
static void complete_handshake(int conn_fd)
{
    accel_hdr req_hdr;
    uint64_t dev_size;

    g_assert_true(recv_all(conn_fd, &req_hdr, HDR_SIZE, CONN_TIMEOUT_MS));
    g_assert_cmpint(req_hdr.opcode, ==, OP_SPECIAL);
    g_assert_cmpint(req_hdr.payload_len, ==, sizeof(dev_size));
    g_assert_true(
        recv_all(conn_fd, &dev_size, sizeof(dev_size), CONN_TIMEOUT_MS));
    g_assert_cmphex(dev_size, ==, FAKE_PEER_MEM_SIZE);

    const uint64_t mem_size = FAKE_PEER_MEM_SIZE;
    const accel_hdr reply_hdr = { .opcode = OP_COMPLETION,
                                  .tag = req_hdr.tag,
                                  .offset = req_hdr.offset, /* unused */
                                  .payload_len = sizeof(mem_size) };

    send_all(conn_fd, &reply_hdr, HDR_SIZE);
    send_all(conn_fd, &mem_size, sizeof(mem_size));
}

/* Bounded wait until the device has recorded our size from the handshake */
static void wait_peer_memsize(QTestState *qts)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (qom_get_uint(qts, "x-cxl-accel-peer-memsize") == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    g_assert_cmphex(qom_get_uint(qts, "x-cxl-accel-peer-memsize"), ==,
                    FAKE_PEER_MEM_SIZE);
}

/*
 * Common setup: bind the fake-peer socket, launch the device-role QEMU, accept
 * its connection, answer the handshake and wait until the device has both
 * reported the peer as connected and learned its size.
 *
 * realize() connects to our listening socket but doesn't wait on the
 * handshake, so qtest_init() returns with the OP_SPECIAL frame waiting for us.
 */
static QTestState *xport_start(const char *tmpdir, const char *sock_path,
                               int *listen_fd, int *conn_fd)
{
    g_autofree char *cmd = g_strdup_printf(QEMU_XPORT_CMD, sock_path);
    QTestState *qts;

    *listen_fd = fake_peer_listen(sock_path);
    qts = qtest_init(cmd);

    *conn_fd = fake_peer_accept(*listen_fd);
    complete_handshake(*conn_fd);
    wait_peer_connected(qts);
    wait_peer_memsize(qts);
    return qts;
}

static void xport_cleanup(QTestState *qts, int listen_fd, int conn_fd,
                          const char *sock_path, char *tmpdir)
{
    qtest_quit(qts);
    if (conn_fd >= 0) {
        close(conn_fd);
    }
    close(listen_fd);
    unlink(sock_path);
    rmdir(tmpdir);
}

/*
 * A malformed reply (unknown opcode) must make the device tear the connection
 * down rather than desync the stream. The in-flight read fails with
 * STATUS_ERR_CONN and the device-role client reconnects. Guards against silent
 * fail-and-return bugs.
 */
static void test_malformed_frame(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-xport-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    int listen_fd, conn_fd, reconn_fd;
    QTestState *qts;
    accel_hdr req;
    uint8_t tag;

    qts = xport_start(tmpdir, sock_path, &listen_fd, &conn_fd);

    qom_set_uint(qts, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(qts, "x-cxl-accel-read", IN_BOUNDS);
    tag = qom_get_uint(qts, "x-cxl-accel-last-request-tag");

    g_assert_true(recv_request(conn_fd, &req));
    g_assert_cmpint(req.opcode, ==, OP_READ);

    /* Reply with a frame the device must reject. */
    accel_hdr bad_completion = {
        .opcode = OP_BOGUS,
        .tag = req.tag,
        .offset = req.offset,
    };
    send_all(conn_fd, &bad_completion, HDR_SIZE);

    /* The in-flight request is failed by the teardown path... */
    g_assert_cmpint(poll_tag_completion(qts, tag, 5), ==, STATUS_ERR_CONN);
    /* ...and the device closes and reconnects, proving the stream was reset. */
    reconn_fd = fake_peer_accept(listen_fd);

    /*
     * The old peer's size was forgotten with the old connection, and the new
     * connection prompts the device to start another handshake
     */
    g_assert_cmpuint(qom_get_uint(qts, "x-cxl-accel-peer-memsize"), ==, 0);
    complete_handshake(reconn_fd);
    wait_peer_memsize(qts);

    close(reconn_fd);
    xport_cleanup(qts, listen_fd, conn_fd, sock_path, tmpdir);
}

/*
 * If the peer drops the connection with a request still outstanding, that
 * request must be woken with STATUS_ERR_CONN rather than left pending forever.
 */
static void test_peer_disconnect(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-xport-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    int listen_fd, conn_fd;
    QTestState *qts;
    accel_hdr req;
    uint8_t tag;

    qts = xport_start(tmpdir, sock_path, &listen_fd, &conn_fd);

    qom_set_uint(qts, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(qts, "x-cxl-accel-read", IN_BOUNDS);
    tag = qom_get_uint(qts, "x-cxl-accel-last-request-tag");

    g_assert_true(recv_request(conn_fd, &req));
    g_assert_cmpint(req.opcode, ==, OP_READ);

    /* Drop the connection without answering. */
    close(conn_fd);

    g_assert_cmpint(poll_tag_completion(qts, tag, 5), ==, STATUS_ERR_CONN);

    xport_cleanup(qts, listen_fd, -1, sock_path, tmpdir);
}

/*
 * Link status DVSEC layout, kept in sync with include/hw/cxl/cxl_device.h by
 * hand like the wire constants above.
 */
#define LINK_STS_CONNECTED 0x1
#define LINK_STS_READY     0x2
#define LINK_STS_FLAGS(s)  ((s) & 0xffff)
#define LINK_STS_GEN(s)    ((s) >> 16)
#define LINK_CTRL_IRQ_EN   0x1

/* Clear the link vector's latched pending bit */
static void qom_clear_link_irq(QTestState *qts)
{
    QDict *response = qtest_qmp(qts,
                                "{ 'execute': 'qom-set', 'arguments': "
                                "{ 'path': %s, "
                                "'property': 'x-cxl-accel-link-irq-pending', "
                                "'value': false } }",
                                DEV_PATH);

    g_assert_true(qdict_haskey(response, "return"));
    qobject_unref(response);
}

/*
 * The register is published by a main-loop BH, so it trails the transport
 * slightly. Wait for the flags and return the whole register.
 */
static uint32_t wait_link_flags(QTestState *qts, uint32_t flags)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    uint32_t status = 0;

    while (LINK_STS_FLAGS(status) != flags) {
        status = qom_get_uint(qts, "x-cxl-accel-link-status");
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }

    return status;
}

/*
 * The guest-visible link status must follow the transport: READY once the
 * handshake is done, cleared when the peer goes away, READY again after the
 * reconnect, with the generation incrementing on every change. The link vector
 * is raised for each change only while the guest has enabled it.
 */
static void test_link_status_irq(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-xport-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    const uint32_t up = LINK_STS_CONNECTED | LINK_STS_READY;
    int listen_fd, conn_fd, reconn_fd;
    uint32_t status, prev;
    QTestState *qts;

    qts = xport_start(tmpdir, sock_path, &listen_fd, &conn_fd);

    /* Link came up with the interrupt disabled: status moves, no vector */
    status = wait_link_flags(qts, up);
    g_assert_cmpuint(LINK_STS_GEN(status), >, 0);
    g_assert_false(qom_get_bool(qts, "x-cxl-accel-link-irq-pending"));

    qom_set_uint(qts, "x-cxl-accel-link-ctrl", LINK_CTRL_IRQ_EN);

    /* Peer goes away */
    close(conn_fd);
    prev = status;
    status = wait_link_flags(qts, 0);
    g_assert_cmpuint(LINK_STS_GEN(status), !=, LINK_STS_GEN(prev));
    g_assert_true(qom_get_bool(qts, "x-cxl-accel-link-irq-pending"));
    qom_clear_link_irq(qts);

    /* Device reconnects; READY only once the handshake is answered */
    reconn_fd = fake_peer_accept(listen_fd);
    status = qom_get_uint(qts, "x-cxl-accel-link-status");
    g_assert_false(status & LINK_STS_READY);
    complete_handshake(reconn_fd);
    prev = status;
    status = wait_link_flags(qts, up);
    g_assert_cmpuint(LINK_STS_GEN(status), !=, LINK_STS_GEN(prev));
    g_assert_true(qom_get_bool(qts, "x-cxl-accel-link-irq-pending"));

    close(reconn_fd);
    xport_cleanup(qts, listen_fd, -1, sock_path, tmpdir);
}

/*
 * A connected-but-silent peer must not hang a request forever. The watchdog
 * gives up after CXL_ACCEL_REQ_TIMEOUT_MS and fails it with STATUS_ERR_CONN.
 * This is slow (waits > 5s), so it only runs under g_test_slow().
 */
static void test_watchdog_timeout(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-xport-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    int listen_fd, conn_fd;
    QTestState *qts;
    accel_hdr req;
    uint8_t tag;

    if (!g_test_slow()) {
        g_test_skip("slow test (waits for the 5s request watchdog)");
        return;
    }

    qts = xport_start(tmpdir, sock_path, &listen_fd, &conn_fd);

    qom_set_uint(qts, "x-cxl-accel-len", SEED_LEN);
    qom_set_uint(qts, "x-cxl-accel-read", IN_BOUNDS);
    tag = qom_get_uint(qts, "x-cxl-accel-last-request-tag");

    g_assert_true(recv_request(conn_fd, &req));
    g_assert_cmpint(req.opcode, ==, OP_READ);

    /* Never answer; the watchdog must resolve the request on its own. */
    g_assert_cmpint(poll_tag_completion(qts, tag, WATCHDOG_WAIT_S), ==,
                    STATUS_ERR_CONN);

    xport_cleanup(qts, listen_fd, conn_fd, sock_path, tmpdir);
}

/*
 * With every request left outstanding (peer never answers), the allocator must
 * hand out all 255 usable tags and then refuse subsequent requests rather than
 * block.
 */
static void test_tag_exhaustion(void)
{
    g_autofree char *tmpdir = g_dir_make_tmp("cxl-type2-xport-XXXXXX", NULL);
    g_autofree char *sock_path = g_strdup_printf("%s/cxl-accel.sock", tmpdir);
    int listen_fd, conn_fd;
    QTestState *qts;

    qts = xport_start(tmpdir, sock_path, &listen_fd, &conn_fd);

    qom_set_uint(qts, "x-cxl-accel-len", SEED_LEN);

    /* All 255 usable tags allocate successfully while unanswered. */
    for (int i = 0; i < USABLE_TAGS; i++) {
        g_assert_true(qom_try_set_uint(qts, "x-cxl-accel-read", IN_BOUNDS));
    }
    /* The next request finds no free tag and is refused, not blocked. */
    g_assert_false(qom_try_set_uint(qts, "x-cxl-accel-read", IN_BOUNDS));

    xport_cleanup(qts, listen_fd, conn_fd, sock_path, tmpdir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/cxl/type2/malformed_frame", test_malformed_frame);
    qtest_add_func("/cxl/type2/peer_disconnect", test_peer_disconnect);
    qtest_add_func("/cxl/type2/link_status_irq", test_link_status_irq);
    qtest_add_func("/cxl/type2/watchdog_timeout", test_watchdog_timeout);
    qtest_add_func("/cxl/type2/tag_exhaustion", test_tag_exhaustion);
    return g_test_run();
}
