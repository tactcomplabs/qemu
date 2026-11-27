/*
 * QEMU CXL Devices
 *
 * Copyright (c) 2020 Intel
 *
 * This work is licensed under the terms of the GNU GPL, version 2. See the
 * COPYING file in the top-level directory.
 */

#ifndef CXL_DEVICE_H
#define CXL_DEVICE_H

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "block/aio.h"
#include "hw/cxl/cxl_component.h"
#include "hw/cxl/cxl_events.h"
#include "hw/pci/pci_device.h"
#include "qapi/qapi-commands-cxl.h"
#include "qemu/thread.h"
#include "sysemu/iothread.h"

/*
 * The following is how a CXL device's Memory Device registers are laid out.
 * The only requirement from the spec is that the capabilities array and the
 * capability headers start at offset 0 and are contiguously packed. The headers
 * themselves provide offsets to the register fields. For this emulation, the
 * actual registers  * will start at offset 0x80 (m == 0x80). No secondary
 * mailbox is implemented which means that the offset of the start of the
 * mailbox payload (n) is given by
 * n = m + sizeof(mailbox registers) + sizeof(device registers).
 *
 *                       +---------------------------------+
 *                       |                                 |
 *                       |    Memory Device Registers      |
 *                       |                                 |
 * n + PAYLOAD_SIZE_MAX  -----------------------------------
 *                  ^    |                                 |
 *                  |    |                                 |
 *                  |    |                                 |
 *                  |    |                                 |
 *                  |    |                                 |
 *                  |    |         Mailbox Payload         |
 *                  |    |                                 |
 *                  |    |                                 |
 *                  |    |                                 |
 *                  n    -----------------------------------
 *                  ^    |       Mailbox Registers         |
 *                  |    |                                 |
 *                  |    -----------------------------------
 *                  |    |                                 |
 *                  |    |        Device Registers         |
 *                  |    |                                 |
 *                  m    ---------------------------------->
 *                  ^    |  Memory Device Capability Header|
 *                  |    -----------------------------------
 *                  |    |     Mailbox Capability Header   |
 *                  |    -----------------------------------
 *                  |    |     Device Capability Header    |
 *                  |    -----------------------------------
 *                  |    |     Device Cap Array Register   |
 *                  0    +---------------------------------+
 *
 */

#define CXL_DEVICE_CAP_HDR1_OFFSET 0x10 /* Figure 138 */
#define CXL_DEVICE_CAP_REG_SIZE    0x10 /* 8.2.8.2 */
#define CXL_DEVICE_CAPS_MAX        4    /* 8.2.8.2.1 + 8.2.8.5 */
#define CXL_CAPS_SIZE                                                          \
    (CXL_DEVICE_CAP_REG_SIZE * (CXL_DEVICE_CAPS_MAX + 1)) /* +1 for header */

#define CXL_DEVICE_STATUS_REGISTERS_OFFSET 0x80 /* Read comment above */
#define CXL_DEVICE_STATUS_REGISTERS_LENGTH 0x8  /* 8.2.8.3.1 */

#define CXL_MAILBOX_REGISTERS_OFFSET                                           \
    (CXL_DEVICE_STATUS_REGISTERS_OFFSET + CXL_DEVICE_STATUS_REGISTERS_LENGTH)
#define CXL_MAILBOX_REGISTERS_SIZE   0x20 /* 8.2.8.4, Figure 139 */
#define CXL_MAILBOX_PAYLOAD_SHIFT    11
#define CXL_MAILBOX_MAX_PAYLOAD_SIZE (1 << CXL_MAILBOX_PAYLOAD_SHIFT)
#define CXL_MAILBOX_REGISTERS_LENGTH                                           \
    (CXL_MAILBOX_REGISTERS_SIZE + CXL_MAILBOX_MAX_PAYLOAD_SIZE)

#define CXL_MEMORY_DEVICE_REGISTERS_OFFSET                                     \
    (CXL_MAILBOX_REGISTERS_OFFSET + CXL_MAILBOX_REGISTERS_LENGTH)
#define CXL_MEMORY_DEVICE_REGISTERS_LENGTH 0x8

#define CXL_MMIO_SIZE                                                          \
    (CXL_DEVICE_CAP_REG_SIZE + CXL_DEVICE_STATUS_REGISTERS_LENGTH +            \
     CXL_MAILBOX_REGISTERS_LENGTH + CXL_MEMORY_DEVICE_REGISTERS_LENGTH)

/* 8.2.8.4.5.1 Command Return Codes */
typedef enum {
    CXL_MBOX_SUCCESS = 0x0,
    CXL_MBOX_BG_STARTED = 0x1,
    CXL_MBOX_INVALID_INPUT = 0x2,
    CXL_MBOX_UNSUPPORTED = 0x3,
    CXL_MBOX_INTERNAL_ERROR = 0x4,
    CXL_MBOX_RETRY_REQUIRED = 0x5,
    CXL_MBOX_BUSY = 0x6,
    CXL_MBOX_MEDIA_DISABLED = 0x7,
    CXL_MBOX_FW_XFER_IN_PROGRESS = 0x8,
    CXL_MBOX_FW_XFER_OUT_OF_ORDER = 0x9,
    CXL_MBOX_FW_AUTH_FAILED = 0xa,
    CXL_MBOX_FW_INVALID_SLOT = 0xb,
    CXL_MBOX_FW_ROLLEDBACK = 0xc,
    CXL_MBOX_FW_REST_REQD = 0xd,
    CXL_MBOX_INVALID_HANDLE = 0xe,
    CXL_MBOX_INVALID_PA = 0xf,
    CXL_MBOX_INJECT_POISON_LIMIT = 0x10,
    CXL_MBOX_PERMANENT_MEDIA_FAILURE = 0x11,
    CXL_MBOX_ABORTED = 0x12,
    CXL_MBOX_INVALID_SECURITY_STATE = 0x13,
    CXL_MBOX_INCORRECT_PASSPHRASE = 0x14,
    CXL_MBOX_UNSUPPORTED_MAILBOX = 0x15,
    CXL_MBOX_INVALID_PAYLOAD_LENGTH = 0x16,
    CXL_MBOX_MAX = 0x17
} CXLRetCode;

typedef struct CXLEvent {
    CXLEventRecordRaw data;
    QSIMPLEQ_ENTRY(CXLEvent) node;
} CXLEvent;

typedef struct CXLEventLog {
    uint16_t next_handle;
    uint16_t overflow_err_count;
    uint64_t first_overflow_timestamp;
    uint64_t last_overflow_timestamp;
    bool irq_enabled;
    int irq_vec;
    QemuMutex lock;
    QSIMPLEQ_HEAD(, CXLEvent) events;
} CXLEventLog;

typedef struct cxl_device_state {
    MemoryRegion device_registers;

    /* mmio for device capabilities array - 8.2.8.2 */
    struct {
        MemoryRegion device;
        union {
            uint8_t dev_reg_state[CXL_DEVICE_STATUS_REGISTERS_LENGTH];
            uint16_t dev_reg_state16[CXL_DEVICE_STATUS_REGISTERS_LENGTH / 2];
            uint32_t dev_reg_state32[CXL_DEVICE_STATUS_REGISTERS_LENGTH / 4];
            uint64_t dev_reg_state64[CXL_DEVICE_STATUS_REGISTERS_LENGTH / 8];
        };
        uint64_t event_status;
    };
    MemoryRegion memory_device;
    struct {
        MemoryRegion caps;
        union {
            uint32_t caps_reg_state32[CXL_CAPS_SIZE / 4];
            uint64_t caps_reg_state64[CXL_CAPS_SIZE / 8];
        };
    };

    /* mmio for the mailbox registers 8.2.8.4 */
    struct {
        MemoryRegion mailbox;
        uint16_t payload_size;
        union {
            uint8_t mbox_reg_state[CXL_MAILBOX_REGISTERS_LENGTH];
            uint16_t mbox_reg_state16[CXL_MAILBOX_REGISTERS_LENGTH / 2];
            uint32_t mbox_reg_state32[CXL_MAILBOX_REGISTERS_LENGTH / 4];
            uint64_t mbox_reg_state64[CXL_MAILBOX_REGISTERS_LENGTH / 8];
        };
        struct cel_log {
            uint16_t opcode;
            uint16_t effect;
        } cel_log[1 << 16];
        size_t cel_size;
    };

    struct {
        bool set;
        uint64_t last_set;
        uint64_t host_set;
    } timestamp;

    /* memory region size, HDM */
    uint64_t mem_size;
    uint64_t pmem_size;
    uint64_t vmem_size;

    CXLEventLog event_logs[CXL_EVENT_TYPE_MAX];
} CXLDeviceState;

/* Initialize the register block for a device */
void cxl_device_register_block_init(Object *obj, CXLDeviceState *dev);

/* Set up default values for the register block */
void cxl_device_register_init_common(CXLDeviceState *dev);

/*
 * CXL 2.0 - 8.2.8.1 including errata F4
 * Documented as a 128 bit register, but 64 bit accesses and the second
 * 64 bits are currently reserved.
 */
REG64(CXL_DEV_CAP_ARRAY,
      0) /* Documented as 128 bit register but 64 byte accesses */
FIELD(CXL_DEV_CAP_ARRAY, CAP_ID, 0, 16)
FIELD(CXL_DEV_CAP_ARRAY, CAP_VERSION, 16, 8)
FIELD(CXL_DEV_CAP_ARRAY, CAP_COUNT, 32, 16)

void cxl_event_set_status(CXLDeviceState *cxl_dstate, CXLEventLogType log_type,
                          bool available);

/*
 * Helper macro to initialize capability headers for CXL devices.
 *
 * In the 8.2.8.2, this is listed as a 128b register, but in 8.2.8, it says:
 * > No registers defined in Section 8.2.8 are larger than 64-bits wide so that
 * > is the maximum access size allowed for these registers. If this rule is not
 * > followed, the behavior is undefined
 *
 * CXL 2.0 Errata F4 states futher that the layouts in the specification are
 * shown as greater than 128 bits, but implementations are expected to
 * use any size of access up to 64 bits.
 *
 * Here we've chosen to make it 4 dwords. The spec allows any pow2 multiple
 * access to be used for a register up to 64 bits.
 */
#define CXL_DEVICE_CAPABILITY_HEADER_REGISTER(n, offset)                       \
    REG32(CXL_DEV_##n##_CAP_HDR0, offset)                                      \
    FIELD(CXL_DEV_##n##_CAP_HDR0, CAP_ID, 0, 16)                               \
    FIELD(CXL_DEV_##n##_CAP_HDR0, CAP_VERSION, 16, 8)                          \
    REG32(CXL_DEV_##n##_CAP_HDR1, offset + 4)                                  \
    FIELD(CXL_DEV_##n##_CAP_HDR1, CAP_OFFSET, 0, 32)                           \
    REG32(CXL_DEV_##n##_CAP_HDR2, offset + 8)                                  \
    FIELD(CXL_DEV_##n##_CAP_HDR2, CAP_LENGTH, 0, 32)

CXL_DEVICE_CAPABILITY_HEADER_REGISTER(DEVICE_STATUS, CXL_DEVICE_CAP_HDR1_OFFSET)
CXL_DEVICE_CAPABILITY_HEADER_REGISTER(MAILBOX, CXL_DEVICE_CAP_HDR1_OFFSET +
                                                   CXL_DEVICE_CAP_REG_SIZE)
CXL_DEVICE_CAPABILITY_HEADER_REGISTER(MEMORY_DEVICE,
                                      CXL_DEVICE_CAP_HDR1_OFFSET +
                                          CXL_DEVICE_CAP_REG_SIZE * 2)

void cxl_initialize_mailbox(CXLDeviceState *cxl_dstate);
void cxl_process_mailbox(CXLDeviceState *cxl_dstate);

#define cxl_device_cap_init(dstate, reg, cap_id, ver)                          \
    do {                                                                       \
        uint32_t *cap_hdrs = dstate->caps_reg_state32;                         \
        int which = R_CXL_DEV_##reg##_CAP_HDR0;                                \
        cap_hdrs[which] = FIELD_DP32(                                          \
            cap_hdrs[which], CXL_DEV_##reg##_CAP_HDR0, CAP_ID, cap_id);        \
        cap_hdrs[which] = FIELD_DP32(                                          \
            cap_hdrs[which], CXL_DEV_##reg##_CAP_HDR0, CAP_VERSION, ver);      \
        cap_hdrs[which + 1] =                                                  \
            FIELD_DP32(cap_hdrs[which + 1], CXL_DEV_##reg##_CAP_HDR1,          \
                       CAP_OFFSET, CXL_##reg##_REGISTERS_OFFSET);              \
        cap_hdrs[which + 2] =                                                  \
            FIELD_DP32(cap_hdrs[which + 2], CXL_DEV_##reg##_CAP_HDR2,          \
                       CAP_LENGTH, CXL_##reg##_REGISTERS_LENGTH);              \
    } while (0)

/* CXL 3.0 8.2.8.3.1 Event Status Register */
REG64(CXL_DEV_EVENT_STATUS, 0)
FIELD(CXL_DEV_EVENT_STATUS, EVENT_STATUS, 0, 32)

/* CXL 2.0 8.2.8.4.3 Mailbox Capabilities Register */
REG32(CXL_DEV_MAILBOX_CAP, 0)
FIELD(CXL_DEV_MAILBOX_CAP, PAYLOAD_SIZE, 0, 5)
FIELD(CXL_DEV_MAILBOX_CAP, INT_CAP, 5, 1)
FIELD(CXL_DEV_MAILBOX_CAP, BG_INT_CAP, 6, 1)
FIELD(CXL_DEV_MAILBOX_CAP, MSI_N, 7, 4)

/* CXL 2.0 8.2.8.4.4 Mailbox Control Register */
REG32(CXL_DEV_MAILBOX_CTRL, 4)
FIELD(CXL_DEV_MAILBOX_CTRL, DOORBELL, 0, 1)
FIELD(CXL_DEV_MAILBOX_CTRL, INT_EN, 1, 1)
FIELD(CXL_DEV_MAILBOX_CTRL, BG_INT_EN, 2, 1)

/* CXL 2.0 8.2.8.4.5 Command Register */
REG64(CXL_DEV_MAILBOX_CMD, 8)
FIELD(CXL_DEV_MAILBOX_CMD, COMMAND, 0, 8)
FIELD(CXL_DEV_MAILBOX_CMD, COMMAND_SET, 8, 8)
FIELD(CXL_DEV_MAILBOX_CMD, LENGTH, 16, 20)

/* CXL 2.0 8.2.8.4.6 Mailbox Status Register */
REG64(CXL_DEV_MAILBOX_STS, 0x10)
FIELD(CXL_DEV_MAILBOX_STS, BG_OP, 0, 1)
FIELD(CXL_DEV_MAILBOX_STS, ERRNO, 32, 16)
FIELD(CXL_DEV_MAILBOX_STS, VENDOR_ERRNO, 48, 16)

/* CXL 2.0 8.2.8.4.7 Background Command Status Register */
REG64(CXL_DEV_BG_CMD_STS, 0x18)
FIELD(CXL_DEV_BG_CMD_STS, OP, 0, 16)
FIELD(CXL_DEV_BG_CMD_STS, PERCENTAGE_COMP, 16, 7)
FIELD(CXL_DEV_BG_CMD_STS, RET_CODE, 32, 16)
FIELD(CXL_DEV_BG_CMD_STS, VENDOR_RET_CODE, 48, 16)

/* CXL 2.0 8.2.8.4.8 Command Payload Registers */
REG32(CXL_DEV_CMD_PAYLOAD, 0x20)

REG64(CXL_MEM_DEV_STS, 0)
FIELD(CXL_MEM_DEV_STS, FATAL, 0, 1)
FIELD(CXL_MEM_DEV_STS, FW_HALT, 1, 1)
FIELD(CXL_MEM_DEV_STS, MEDIA_STATUS, 2, 2)
FIELD(CXL_MEM_DEV_STS, MBOX_READY, 4, 1)
FIELD(CXL_MEM_DEV_STS, RESET_NEEDED, 5, 3)

typedef struct CXLError {
    QTAILQ_ENTRY(CXLError) node;
    int type; /* Error code as per FE definition */
    uint32_t header[32];
} CXLError;

typedef QTAILQ_HEAD(, CXLError) CXLErrorList;

typedef struct CXLPoison {
    uint64_t start, length;
    uint8_t type;
#define CXL_POISON_TYPE_EXTERNAL 0x1
#define CXL_POISON_TYPE_INTERNAL 0x2
#define CXL_POISON_TYPE_INJECTED 0x3
    QLIST_ENTRY(CXLPoison) node;
} CXLPoison;

typedef QLIST_HEAD(, CXLPoison) CXLPoisonList;
#define CXL_POISON_LIST_LIMIT 256

typedef enum CXLAccelSocketRole {
    CXL_ACCEL_SOCKET_ROLE_HOST,
    CXL_ACCEL_SOCKET_ROLE_DEVICE,
} CXLAccelSocketRole;

typedef struct CXLFixedWindow CXLFixedWindow;

#define CXL_HDM_DECODER_COUNT 1

struct CXLType3Dev {
    /* Private */
    PCIDevice parent_obj;

    /* Properties */
    HostMemoryBackend *hostmem; /* deprecated */
    HostMemoryBackend *hostvmem;
    HostMemoryBackend *hostpmem;
    HostMemoryBackend *lsa;
    uint64_t sn;

    /* State */
    MemoryRegion direct_mr[CXL_HDM_DECODER_COUNT];
    CXLFixedWindow *direct_mr_fw[CXL_HDM_DECODER_COUNT];
    AddressSpace hostvmem_as;
    AddressSpace hostpmem_as;
    CXLComponentState cxl_cstate;
    CXLDeviceState cxl_dstate;

    /* DOE */
    DOECap doe_cdat;

    /* Error injection */
    CXLErrorList error_list;

    /* Poison Injection - cache */
    CXLPoisonList poison_list;
    unsigned int poison_list_cnt;
    bool poison_list_overflowed;
    uint64_t poison_list_overflow_ts;
};

#define TYPE_CXL_TYPE3 "cxl-type3"
OBJECT_DECLARE_TYPE(CXLType3Dev, CXLType3Class, CXL_TYPE3)

struct CXLType3Class {
    /* Private */
    PCIDeviceClass parent_class;

    /* public */
    uint64_t (*get_lsa_size)(CXLType3Dev *ct3d);

    uint64_t (*get_lsa)(CXLType3Dev *ct3d, void *buf, uint64_t size,
                        uint64_t offset);
    void (*set_lsa)(CXLType3Dev *ct3d, const void *buf, uint64_t size,
                    uint64_t offset);
    bool (*set_cacheline)(CXLType3Dev *ct3d, uint64_t dpa_offset,
                          uint8_t *data);

    /*
     * CXL.mem window access, dispatched from the machine's fixed memory
     * window (cxl_read_cfmws()/cxl_write_cfmws(), hw/cxl/cxl-host.c). Type 3
     * resolves the HPA against its own host memory backend; cxl-accel
     * overrides these to forward the access to its peer QEMU process.
     */
    MemTxResult (*read)(PCIDevice *d, hwaddr host_addr, uint64_t *data,
                        unsigned size, MemTxAttrs attrs);
    MemTxResult (*write)(PCIDevice *d, hwaddr host_addr, uint64_t data,
                         unsigned size, MemTxAttrs attrs);
};

/*
 * Accel devices are a type3 device but with additional functionality.
 */

/*
 * Dimensions for headers and payloads
 * A header is a struct containing metadata about a given operation
 * (see cxl_accel_msg_hdr below for details). The payload refers to the
 * contiguous range of memory required by some operations, namely an
 * OP_WRITE or a completion of an OP_READ request. Combined, the two
 * objects form a frame, defined in cxl_type2.c. Every transaction
 * over sockets must be serialized/deserialized into frames
 */
#define CXL_ACCEL_SOCKET_HDR_SIZE    15
#define CXL_ACCEL_SOCKET_MAX_PAYLOAD (1 << 16) /* 64 KB; cache line size */
#define CXL_ACCEL_SOCKET_MAX_FRAME_SIZE                                        \
    (CXL_ACCEL_SOCKET_HDR_SIZE + CXL_ACCEL_SOCKET_MAX_PAYLOAD)

/*
 * Fixed 15-byte wire header. Always transmitted first.
 * Followed immediately by `len` bytes of data, if any (see below).
 *
 * Field validity by opcode:
 *   opcode      — always valid
 *   tag         — always valid (echoed in COMPLETION to match request)
 *   status      — valid only in COMPLETION; set to 0x00 in requests
 *   offset      — DPA byte offset; always valid (echoed in COMPLETION)
 *   payload_len — size in bytes of the memory operation being requested or
 *             completed; always valid (echoed in COMPLETION)
 *
 * Whether `payload_len` bytes of are actually attached to this frame
 * depends on the opcode:
 * OP_READ       — never attached (payload_len is the requested read size)
 * OP_WRITE      — always attached (payload_len bytes to be written)
 * OP_COMPLETION — attached iff payload_len > 0 (a successful read's result
 * OP_SPECIAL    - special request sent by device to find peer's memory size
 *
 * A write completion or a failed op will have payload_len == 0
 */
typedef struct cxl_accel_msg_hdr {
    uint8_t opcode;       /* OP_READ / OP_WRITE / OP_COMPLETION         */
    uint8_t tag;          /* request tag, echoed in completion [0-255]  */
    uint8_t status;       /* STATUS_OK / STATUS_ERR_* (completion only) */
    uint64_t offset;      /* DPA byte offset of the memory operation    */
    uint32_t payload_len; /* payload size in bytes */
} __attribute__((packed)) cxl_accel_msg_hdr;

/* Opcodes */
#define OP_READ       0x00
#define OP_WRITE      0x01
#define OP_COMPLETION 0x02
#define OP_SPECIAL    0x03

/* Status codes for OP_COMPLETION */
#define STATUS_OK       0x00
#define STATUS_ERR_OOB  0x01 /* offset/len out of bounds */
#define STATUS_ERR_IO   0x02 /* internal device error    */
#define STATUS_ERR_CONN 0x03 /* connection dropped */

/* Tags to identify memory transactions with */
#define CXL_ACCEL_TAG_INVALID 0   /* tags [1-255] can be used */
#define CXL_ACCEL_TAG_COUNT   256 /* tag is uint8_t */

/*
 * Vendor-specific DVSEC exposing the state of the peer link to the guest,
 * so a driver can tell when forwarded accesses will fail instead of reading
 * whatever a failed MMIO leaves behind. Placed in the config space gap
 * between the DOE capability (0x190) and AER (0x200).
 *
 *   0x00  Extended capability header (32 bits)
 *   0x04  DVSEC header 1 (vendor = device's PCI vendor, rev 0, length 0x10)
 *   0x08  DVSEC ID (16 bits)
 *   0x0a  Control (16 bits, RW): bit 0 = raise MSI-X on link status change
 *   0x0c  Link status (32 bits, RO):
 *           bit 0      CONNECTED: a socket to the peer is up
 *           bit 1      READY: memsize handshake done, MMIO is forwarded
 *           bits 31:16 GENERATION: bumped on every change, wraps
 *
 * A status change raises CXL_ACCEL_LINK_MSIX_VEC if enabled in Control.
 */
#define CXL_ACCEL_LINK_DVSEC_OFFSET   0x1b0
#define CXL_ACCEL_LINK_DVSEC_LENGTH   0x10
#define CXL_ACCEL_LINK_DVSEC_ID       0x8000 /* arbitrary ID */
#define CXL_ACCEL_LINK_DVSEC_CTRL     0x0a
#define CXL_ACCEL_LINK_DVSEC_STATUS   0x0c
#define CXL_ACCEL_LINK_CTRL_IRQ_EN    (1 << 0)
#define CXL_ACCEL_LINK_STS_CONNECTED  (1 << 0)
#define CXL_ACCEL_LINK_STS_READY      (1 << 1)
#define CXL_ACCEL_LINK_STS_GEN_SHIFT  16
#define CXL_ACCEL_LINK_STS_FLAGS_MASK 0xffff

/* Type 3 uses vectors 0-5 (mailbox and event logs) */
#define CXL_ACCEL_LINK_MSIX_VEC 6
#define CXL_ACCEL_MSIX_NUM      7

/* State of a memory request */
typedef enum CXLAccelReqState {
    CXL_ACCEL_REQ_FREE = 0,
    CXL_ACCEL_REQ_PENDING,
    CXL_ACCEL_REQ_COMPLETE,
} CXLAccelReqState;

/*
 * How long a request may stay PENDING before the watchdog gives up on it.
 * See cxl_accel_watchdog_cb() in cxl_type2.c for why an unbounded wait is
 * not an option.
 */
#define CXL_ACCEL_REQ_TIMEOUT_MS   5000
#define CXL_ACCEL_WATCHDOG_TICK_MS 1000

/* Data to store inside outgoing request table in device */
typedef struct CXLAccelOutstandingReq {
    CXLAccelReqState state;
    uint8_t opcode; /* OP_READ/OP_WRITE that allocated this tag */
    uint64_t offset;
    uint32_t len;
    uint8_t completion_status; /* valid only when state == COMPLETE */

    /*
     * Result of the operation, valid only when state == COMPLETE. A guest
     * MMIO access is at most 8 bytes wide (cfmws_ops caps impl.max_access_size
     * at 8), so this doubles as the return-value slot for the forwarding
     * read path; a wider request keeps only its first 8 bytes.
     */
    uint64_t completion_data;

    /*
     * Signalled once state becomes COMPLETE, so a thread blocked in the
     * forwarding MMIO callback can be woken by whoever resolves the request:
     * the completion handler, the connection-drop path, or the watchdog.
     */
    QemuEvent complete;

    /*
     * true if a thread will block on this entry and free the tag itself;
     * set by cxl_accel_tag_alloc()'s caller
     */
    bool has_waiter;

    /* Deadline in QEMU_CLOCK_REALTIME ms; valid only when state == PENDING */
    int64_t deadline_ms;

    /*
     * Connection id, incremented every time the connection is dropped and
     * re-established See cxl_accel_close_peer() for why we keep track of this
     */
    uint32_t conn_id;

} CXLAccelOutstandingReq;

/* Defined in hw/mem/cxl_type2.c; only ever handled by pointer out here */
typedef struct CXLAccelTxFrame CXLAccelTxFrame;

struct CXLAccelDev {
    /* private */
    CXLType3Dev parent_obj;

    int listen_fd;
    int sockfd;
    struct sockaddr_un addr;
    char *socket_path;
    char *socket_role_str;
    CXLAccelSocketRole socket_role;
    bool peer_connected;
    bool connect_pending;
    size_t rx_len;
    uint8_t rx_buf[CXL_ACCEL_SOCKET_MAX_FRAME_SIZE];

    /*
     * How much memory does the peer have? Useful for detecting OOB accesses
     * without having to make the request over the socket. Learned by the
     * OP_SPECIAL handshake on every connection (cxl_accel_start_handshake())
     * and zeroed when the link drops, so 0 means "not known yet". Written by
     * the IOThread and read by vCPU threads, hence accessed with qatomic_*.
     */
    uint64_t peer_memsize;

    /*
     * Outbound frames awaiting transmission, in FIFO order. A queue (rather
     * than a single buffer) is needed because more than one frame can
     * become ready to send before write_cb() finishes draining the
     * previous one (e.g. this side owes the peer a completion while also
     * wanting to initiate its own request). Contains heap-allocated
     * CXLAccelTxFrame* (see cxl_type2.c).
     *
     * Guarded by tx_lock: producers are the transport IOThread (completions
     * it owes the peer) and any vCPU thread whose guest touched the CXL
     * window, so pushes can genuinely race the IOThread's drain.
     */
    GQueue tx_queue;
    QemuMutex tx_lock;

    /*
     * The frame currently being written to the socket. It is popped off
     * tx_queue before the first send() and belongs exclusively to the
     * transport IOThread until it is fully sent, so a concurrent
     * cxl_accel_clear_tx_queue() cannot free it mid-transmission and leave
     * a half-written frame on the wire. Not guarded by tx_lock; only the
     * IOThread ever touches these two fields.
     */
    CXLAccelTxFrame *tx_inflight;
    size_t tx_pos; /* bytes of tx_inflight already sent */

    /*
     * Outstanding request table, indexed by tag. The tag life cycle works as
     follows:
     * 1.) cxl_accel_tag_alloc() gives the caller a free tag and marks the
     corresponding entry as CXL_ACCEL_REQ_PENDING. The request is then sent
     to the device's peer.
     * 2.) When the completion packet returns, cxl_accel_handle_frame() sets
     the table entry's state to CXL_ACCEL_REQ_COMPLETE.
     * 3.) Once the original requester reads the returned data, it calls
     cxl_accel_tag_free(), which marks the tag as free for a future request.
     *
     * Guarded by req_lock: the table is reachable from vCPU threads (which
     * allocate a tag and then block on the entry's event) and from the
     * transport IOThread (which resolves entries on completion, connection
     * drop, or watchdog timeout).
     *
     * Lock order is req_lock before tx_lock. Neither may be held across
     * address_space_*(), socket I/O, qemu_event_wait(), or a call that
     * rearms fd handlers.
     */
    CXLAccelOutstandingReq outstanding[CXL_ACCEL_TAG_COUNT];
    uint8_t next_tag_hint;
    uint32_t curr_conn_id;
    QemuMutex req_lock;

    /*
     * The transport's event loop. Every fd handler, timer and bottom half
     * below belongs to this context, never to the main loop: a vCPU thread
     * blocked on a peer round trip must not be the thread responsible for
     * servicing that peer's traffic.
     *
     * `iothread` is the object owning `ctx`. It is either supplied by the
     * user through the "iothread" property or created by realize(); only in
     * the latter case does the device own it (owns_iothread).
     */
    IOThread *iothread;
    AioContext *ctx;
    bool owns_iothread;

    /* Kicks the IOThread into draining tx_queue after a cross-thread push */
    QEMUBH *tx_bh;

    /* Fails requests whose peer never answered; see cxl_accel_watchdog_cb() */
    QEMUTimer *watchdog_timer;

    /* Device-role reconnect state; stays NULL/0 for the host role */
    QEMUTimer *reconnect_timer;
    unsigned int reconnect_attempts;

    /*
     * Guest-visible link status (CXL_ACCEL_LINK_STS_* layout). Computed by
     * the transport threads with qatomic_* and copied into config space by
     * link_bh, which runs on the main loop. Config space and the MSI-X table
     * are only ever touched under the BQL, so the IOThread must not call
     * msix_notify() itself.
     */
    uint32_t link_status;
    QEMUBH *link_bh;

    /*
     * MemoryRegion alias for the BAR5 so the local region and the address
     * space which routes to the peer instance don't collide
     */
    MemoryRegion local_bar_mr;
};

#define TYPE_CXL_ACCEL "cxl-accel"
OBJECT_DECLARE_TYPE(CXLAccelDev, CXLAccelClass, CXL_ACCEL)

struct CXLAccelClass {
    /* Private: Must be first */
    CXLType3Class parent_class;

    /* public */
    uint64_t (*get_lsa_size)(CXLAccelDev *ct2d);

    uint64_t (*get_lsa)(CXLAccelDev *ct2d, void *buf, uint64_t size,
                        uint64_t offset);
    void (*set_lsa)(CXLAccelDev *ct2d, const void *buf, uint64_t size,
                    uint64_t offset);
    bool (*set_cacheline)(CXLAccelDev *ct2d, uint64_t dpa_offset,
                          uint8_t *data);
};

/*
 * Function declarations for cxl_type3.c
 * Move here, so that cxl_type2.c can look like
 *  void my_func(CXLAccelDev *ct2d) {
 *      my_func(ct2d->parent_obj);
 *      // do Type-2 specific stuff here
 *  }
 * instead of copying the entire definition
 */
int ct3_build_cdat_entries_for_mr(CDATSubHeader **cdat_table, int dsmad_handle,
                                  MemoryRegion *mr, bool is_pmem,
                                  uint64_t dpa_base);
int ct3_build_cdat_table(CDATSubHeader ***cdat_table, void *priv);
void ct3_free_cdat_table(CDATSubHeader **cdat_table, int num, void *priv);
uint32_t ct3d_config_read(PCIDevice *pci_dev, uint32_t addr, int size);
void ct3d_config_write(PCIDevice *pci_dev, uint32_t addr, uint32_t val,
                       int size);
void hdm_decoder_commit(CXLType3Dev *ct3d, int which);
void hdm_decoder_uncommit(CXLType3Dev *ct3d, int which);
int qmp_uncor_err_to_cxl(CxlUncorErrorType qmp_err);
int qmp_cor_err_to_cxl(CxlCorErrorType qmp_err);
void ct3d_reg_write(void *opaque, hwaddr offset, uint64_t value, unsigned size);
bool cxl_setup_memory(CXLType3Dev *ct3d, Error **errp);
void ct3_realize(PCIDevice *pci_dev, Error **errp);
void ct3_exit(PCIDevice *pci_dev);
bool cxl_type3_dpa(CXLType3Dev *ct3d, hwaddr host_addr, uint64_t *dpa);
int cxl_type3_hpa_to_as_and_dpa(CXLType3Dev *ct3d, hwaddr host_addr,
                                unsigned int size, AddressSpace **as,
                                uint64_t *dpa_offset);
void ct3d_reset(DeviceState *dev);
bool set_cacheline(CXLType3Dev *ct3d, uint64_t dpa_offset, uint8_t *data);
uint64_t get_lsa_size(CXLType3Dev *ct3d);
void validate_lsa_access(MemoryRegion *mr, uint64_t size, uint64_t offset);
uint64_t get_lsa(CXLType3Dev *ct3d, void *buf, uint64_t size, uint64_t offset);
void set_lsa(CXLType3Dev *ct3d, const void *buf, uint64_t size,
             uint64_t offset);
void cxl_assign_event_header(CXLEventRecordHdr *hdr, const QemuUUID *uuid,
                             uint32_t flags, uint8_t length,
                             uint64_t timestamp);
int ct3d_qmp_cxl_event_log_enc(CxlEventLog log);
void ct3_class_init(ObjectClass *oc, void *data);
void ct3d_registers(void);

/*
 * Function declarations for cxl_type2.c, exported so that
 * hw/mem/cxl_type2_test.c (the cxl-accel-test QOM subclass used only by
 * tests/qtest/cxl-type2-*) can use them without duplicating logic.
 */
void cxl_accel_queue_tx(CXLAccelDev *ct2d, const struct cxl_accel_msg_hdr *hdr,
                        const void *payload, uint32_t len);
bool cxl_accel_write_mem(CXLAccelDev *ct2d, uint64_t dpa_offset, uint32_t len,
                         const uint8_t *data);
bool cxl_accel_read_mem(CXLAccelDev *ct2d, uint64_t dpa_offset, uint32_t len,
                        uint8_t *data);
bool cxl_accel_tag_alloc(CXLAccelDev *ct2d, uint8_t opcode, uint64_t offset,
                         uint32_t len, bool has_waiter, uint8_t *tag_out);
void cxl_accel_tag_free(CXLAccelDev *ct2d, uint8_t tag);

uint64_t cxl_device_get_timestamp(CXLDeviceState *cxlds);

void cxl_event_init(CXLDeviceState *cxlds, int start_msg_num);
bool cxl_event_insert(CXLDeviceState *cxlds, CXLEventLogType log_type,
                      CXLEventRecordRaw *event);
CXLRetCode cxl_event_get_records(CXLDeviceState *cxlds, CXLGetEventPayload *pl,
                                 uint8_t log_type, int max_recs, uint16_t *len);
CXLRetCode cxl_event_clear_records(CXLDeviceState *cxlds,
                                   CXLClearEventPayload *pl);

void cxl_event_irq_assert(CXLType3Dev *ct3d);

void cxl_set_poison_list_overflowed(CXLType3Dev *ct3d);

#endif
