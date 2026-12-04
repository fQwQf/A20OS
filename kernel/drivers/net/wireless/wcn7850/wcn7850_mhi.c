/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/random.h"
#include "core/string.h"
#include "drivers/core/driver_hwapi.h"
#include "wcn7850_bus.h"
#include "wcn7850_mhi.h"


enum mhi_register {
    MHICFG = 0x10, CHDBOFF = 0x18, ERDBOFF = 0x20, BHIOFF = 0x28,
    BHIEOFF = 0x2c, MHICTRL = 0x38, MHISTATUS = 0x48,
    CCABAP = 0x58, ECABAP = 0x60, CRCBAP = 0x68, CRDB = 0x70,
    CTRLBASE = 0x80, CTRLLIMIT = 0x88, DATABASE = 0x98, DATALIMIT = 0xa0,
};

enum bhi_register {
    BHI_ADDR = 0x08, BHI_SIZE = 0x10, BHI_DB = 0x18, BHI_INT = 0x20,
    BHI_EE = 0x28, BHI_STATUS = 0x2c, BHI_ERRCODE = 0x30,
    BHI_ERRDBG1 = 0x34, BHI_ERRDBG2 = 0x38, BHI_ERRDBG3 = 0x3c,
    BHIE_ADDR = 0x2c, BHIE_SIZE = 0x34, BHIE_DB = 0x3c, BHIE_STATUS = 0x44,
};

#define MHI_READY BIT(0)
#define MHI_RESET BIT(1)
#define MHI_SYSERR BIT(2)
#define MHI_STATE_SHIFT 8U
#define MHI_STATE_MASK (0xffU << MHI_STATE_SHIFT)
#define MHI_STATE_READY 1U
#define MHI_STATE_M0 2U
#define MHI_STATE_M1 3U
#define MHI_STATE_M2 4U
#define MHI_STATE_SYSERR 0xffU
#define MHI_EE_PBL 0U
#define MHI_EE_SBL 1U
#define MHI_EE_AMSS 2U
#define MHI_EE_RDDM 3U
#define MHI_EE_WFW 4U
#define MHI_WAKE_CHANNEL 127U
#define MHI_CH_STATE_ENABLED 1U
#define MHI_CH_DB_BURST_DISABLE (2U << 8)
#define MHI_EVENT_VALID 1U
#define MHI_CC_EOT 2U
#define MHI_CC_OVERFLOW 3U
#define MHI_CC_EOB 4U
#define MHI_CC_OOB 5U
#define MHI_CC_DB_MODE 6U
#define BOOT_SEGMENT (512U << 10)
#define WCN_DMA_LIMIT ((1ULL << 36) - 1)
#define XFER_STATE_MASK (3U << 30)
#define XFER_COMPLETE (2U << 30)
#define XFER_ERROR (3U << 30)
#define XFER_SEQ_MASK 0x3fffffffU
#define MHI_TIMEOUT_MS 2000U
#define MHI_BOOT_TIMEOUT_MS 90000U /* Linux ath12k MHI_TIMEOUT_DEFAULT_MS */
struct boot_wait {const bool *closing;unsigned elapsed;};
#define BOOT_CONTEXT_OFFSET WCN7850_MHI_FW_MAX
#define IPCR_RX_SLOTS 64U
#define IPCR_PACKET_BYTES 8192U

struct mhi_element {
    uint64_t ptr;
    uint32_t data, flags;
};

struct mhi_ring_context {
    uint32_t config, type, vec_or_event_ring;
    uint64_t base, length, read, write;
} __attribute__((packed, aligned(4)));

struct bhi_segment {
    uint64_t addr, length;
};

struct mhi_boot_contexts {
    struct mhi_ring_context channels[128];
    struct mhi_ring_context events[2];
    struct mhi_ring_context command;
    struct bhi_segment vector[WCN7850_MHI_FW_MAX / BOOT_SEGMENT] ALIGNED(16);
    uint64_t ctrl_events[32][2] ALIGNED(512);
    uint64_t data_events[256][2] ALIGNED(4096);
    uint64_t commands[128][2] ALIGNED(2048);
    struct mhi_element tx[64] ALIGNED(1024);
    struct mhi_element rx[64] ALIGNED(1024);
    uint8_t rx_data[IPCR_RX_SLOTS][IPCR_PACKET_BYTES] ALIGNED(64);
    uint8_t tx_data[IPCR_PACKET_BYTES] ALIGNED(64);
    /* Host state is outside the device-owned contexts and rings. */
    uint32_t arena_dma;
    unsigned event_read[2];
    unsigned command_next, pending_command;
    unsigned rx_read, rx_write, tx_read, tx_write;
    unsigned channel_db, event_db;
    bool command_pending, tx_pending, ipcr_started;
    int command_result;
};

STATIC_ASSERT(sizeof(struct mhi_ring_context) == 44, mhi_context_layout);
STATIC_ASSERT(BOOT_CONTEXT_OFFSET + sizeof(struct mhi_boot_contexts) <= WCN7850_DMA_ARENA_BYTES,
              mhi_boot_context_in_arena);

static int get(volatile uint8_t *p, uint32_t *value)
{
    int rc = wcn7850_read32(p, value);
    if (!rc && *value == 0xffffffffU)
        rc = -EIO;
    return rc;
}

static int set(volatile uint8_t *p, uint32_t value)
{
    return wcn7850_write32(p, value);
}

static int address(volatile uint8_t *p, uint64_t value)
{
    int rc = set(p + 4, (uint32_t)(value >> 32));
    return rc ? rc : set(p, (uint32_t)value);
}

static int wait_value(volatile uint8_t *reg, uint32_t mask, uint32_t expected)
{
    for (unsigned ms = 0; ms < MHI_TIMEOUT_MS; ms++) {
        uint32_t value;
        int rc = get(reg, &value);
        if (rc)
            return rc;
        if ((value & mask) == expected)
            return 0;
        udelay(1000);
    }
    return -ETIMEDOUT;
}

static bool boot_cancelled(const struct boot_wait *wait)
{
    return wait->closing && __atomic_load_n(wait->closing, __ATOMIC_ACQUIRE);
}
static int boot_wait_value(volatile uint8_t *reg, uint32_t mask, uint32_t expected,
                            struct boot_wait *wait)
{
    while (wait->elapsed < MHI_BOOT_TIMEOUT_MS) {
        if (boot_cancelled(wait)) return -ESHUTDOWN;
        uint32_t value;int rc=get(reg,&value);
        if (rc || (value&mask)==expected) return rc;
        udelay(1000);wait->elapsed++;
    }
    return -ETIMEDOUT;
}
static int wait_transfer(volatile uint8_t *reg, uint32_t old_status, struct boot_wait *wait)
{
    while (wait->elapsed < MHI_BOOT_TIMEOUT_MS) {
        if (boot_cancelled(wait)) return -ESHUTDOWN;
        uint32_t value;int rc=get(reg,&value);
        if (rc) return rc;
        uint32_t state = value & XFER_STATE_MASK;
        if (value != old_status) {
            if (state == XFER_COMPLETE || state == XFER_ERROR)
                return state == XFER_COMPLETE ? 0 : -EIO;
            /* Once the old completion has changed to an in-flight state,
             * even a terminal value identical to it can be this transfer. */
            old_status = value;
        }
        udelay(1000);wait->elapsed++;
    }
    return -ETIMEDOUT;
}

static bool fits(unsigned offset, unsigned size, unsigned limit)
{
    return offset >= 0x100U && !(offset & 3U) && offset <= limit && size <= limit - offset;
}

static int set_mhi_state(volatile uint8_t *bar, unsigned state)
{
    uint32_t ctrl;
    int rc = get(bar + MHICTRL, &ctrl);
    return rc ? rc : set(bar + MHICTRL, (ctrl & ~MHI_STATE_MASK) | (state << MHI_STATE_SHIFT));
}

static int replay_doorbells(volatile uint8_t *bar, const struct mhi_boot_contexts *c)
{
    /* An M0 transition can lose a doorbell written as the device idled.
     * Reannounce current producer pointers, without submitting new entries. */
    int rc = address(bar + c->event_db, c->events[0].write);
    if (!rc)
        rc = address(bar + c->event_db + 8, c->events[1].write);
    if (!rc && c->command_pending)
        rc = address(bar + CRDB, c->command.write);
    if (!rc && c->ipcr_started) {
        if (c->tx_pending)
            rc = address(bar + c->channel_db + 20 * 8, c->channels[20].write);
        if (!rc)
            rc = address(bar + c->channel_db + 21 * 8, c->channels[21].write);
    }
    return rc;
}

static int ensure_m0(volatile uint8_t *bar, const struct mhi_boot_contexts *c,
                     struct boot_wait *boot)
{
    bool requested_m2 = false, woke = false;
    volatile uint8_t *wake = bar + c->channel_db + MHI_WAKE_CHANNEL * 8;
    for (unsigned i = 0; i < MHI_TIMEOUT_MS; i++) {
        if (boot && boot_cancelled(boot))
            return -ESHUTDOWN;
        if (boot && boot->elapsed == MHI_BOOT_TIMEOUT_MS)
            return -ETIMEDOUT;
        uint32_t status;
        int rc = get(bar + MHISTATUS, &status);
        if (rc || (status & MHI_SYSERR))
            return rc ? rc : -EIO;
        unsigned state = (status & MHI_STATE_MASK) >> MHI_STATE_SHIFT;
        switch (state) {
        case MHI_STATE_M0:
            if (boot && !woke) {
                rc = address(wake, 1);
                if (rc)
                    return rc;
            }
            return boot || requested_m2 || woke ? replay_doorbells(bar, c) : 0;
        case MHI_STATE_M1:
            /* As in Linux, acknowledge M1 with M2, then request a wake. */
            if (!requested_m2) {
                rc = set_mhi_state(bar, MHI_STATE_M2);
                requested_m2 = true;
            }
            break;
        case MHI_STATE_M2:
            if (!woke) {
                rc = address(wake, 1);
                woke = true;
            }
            break;
        case MHI_STATE_READY:
            if (boot)
                break;
            /* Active channels cannot survive a transition back to READY. */
            return -EIO;
        default:
            return -EIO;
        }
        if (rc)
            return rc;
        udelay(1000);
        if (boot)
            boot->elapsed++;
    }
    klog_event(KLOG_WARN, "SURFACE-WCN", "MHI did not return to M0 after wake\n");
    return -ETIMEDOUT;
}

static int bhi_boot(volatile uint8_t *bhi, uint32_t image_dma, uint32_t sequence,
                    struct boot_wait *wait, bool *dma_published)
{
    uint32_t ee;
    int rc = get(bhi + BHI_EE, &ee);
    if (rc || ee != MHI_EE_PBL)
        return rc ? rc : -EBUSY;
    if ((rc = set(bhi + BHI_INT, 0)) || (rc = set(bhi + BHI_STATUS, 0)) ||
        (rc = address(bhi + BHI_ADDR, image_dma)) ||
        (rc = set(bhi + BHI_SIZE, BOOT_SEGMENT)))
        return rc;
    /* Read the request back before ringing IMGTXDB. Even a successful
     * posted MMIO write does not prove the endpoint latched the address. */
    uint32_t low, high, bytes;
    if ((rc = get(bhi + BHI_ADDR, &low)) ||
        (rc = get(bhi + BHI_ADDR + 4, &high)) ||
        (rc = get(bhi + BHI_SIZE, &bytes)))
        return rc;
    if (low != image_dma || high || bytes != BOOT_SEGMENT) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "MHI BHI source register mismatch before download\n");
        return -EIO;
    }
    if (boot_cancelled(wait))
        return -ESHUTDOWN;
    *dma_published = true;
    rc = set(bhi + BHI_DB, sequence);
    return rc ? rc : wait_transfer(bhi + BHI_STATUS, 0, wait);
}

static void report_bhi_failure(volatile uint8_t *bar, volatile uint8_t *bhi,
                               uint32_t image_dma, uint32_t sequence, int error,
                               const uint8_t *staged)
{
    uint32_t status = ~0U, ee = ~0U, code = ~0U;
    uint32_t debug1 = ~0U, debug2 = ~0U, debug3 = ~0U;
    uint32_t control = ~0U, mhi_status = ~0U;
    uint32_t source_low = ~0U, source_high = ~0U, bytes = ~0U;
    /* Preserve the raw value and read outcome. A BHI error status can have
     * every bit set, whereas a failed MMIO access supplies no register value. */
    int status_read = wcn7850_read32(bhi + BHI_STATUS, &status);
    (void)wcn7850_read32(bhi + BHI_EE, &ee);
    (void)wcn7850_read32(bhi + BHI_ERRCODE, &code);
    (void)wcn7850_read32(bhi + BHI_ERRDBG1, &debug1);
    (void)wcn7850_read32(bhi + BHI_ERRDBG2, &debug2);
    (void)wcn7850_read32(bhi + BHI_ERRDBG3, &debug3);
    (void)wcn7850_read32(bar + MHICTRL, &control);
    (void)wcn7850_read32(bar + MHISTATUS, &mhi_status);
    (void)wcn7850_read32(bhi + BHI_ADDR, &source_low);
    (void)wcn7850_read32(bhi + BHI_ADDR + 4, &source_high);
    (void)wcn7850_read32(bhi + BHI_SIZE, &bytes);
    klog_event(KLOG_WARN, "SURFACE-WCN",
               "MHI BHI failed (%d): status=0x%x read=%d EE=%u error=0x%x dbg=%08x/%08x/%08x\n",
               error, status, status_read, ee, code, debug1, debug2, debug3);
    klog_event(KLOG_WARN, "SURFACE-WCN",
               "MHI BHI request: DMA=0x%x size=0x%x session=0x%x MHI CTRL=0x%x STATUS=0x%x\n",
               image_dma, BOOT_SEGMENT, sequence, control, mhi_status);
    klog_event(KLOG_WARN, "SURFACE-WCN", "MHI BHI source readback: DMA=0x%08x%08x size=0x%x\n",
               source_high, source_low, bytes);
    /* Fingerprint the CPU-visible bytes presented to BHI. The package
     * records the same CRC over the first segment, independent of revision. */
    uint32_t crc = ~0U;
    for (size_t i = 0; i < BOOT_SEGMENT; i++) {
        crc ^= staged[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((0U - (crc & 1U)) & 0xedb88320U);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN", "staged BHI firmware CRC32=%08x\n", ~crc);
}

static int bhie_boot(volatile uint8_t *bhie, uint32_t vector, size_t bytes,
                     struct boot_wait *wait)
{
    uint32_t doorbell, status;
    int rc = get(bhie + BHIE_DB, &doorbell);
    if (!rc)
        rc = get(bhie + BHIE_STATUS, &status);
    if (rc)
        return rc;

    /* Linux preserves bits outside the sequence and decides completion from
     * the status field. A fresh terminal status need not echo the sequence. */
    uint32_t sequence = (doorbell & XFER_SEQ_MASK) + 1;
    if (sequence > XFER_SEQ_MASK)
        sequence = 1;
    if (sequence == (status & XFER_SEQ_MASK))
        sequence = sequence == XFER_SEQ_MASK ? 1 : sequence + 1;
    rc = address(bhie + BHIE_ADDR, vector);
    if (!rc)
        rc = set(bhie + BHIE_SIZE, bytes);
    if (!rc)
        rc = set(bhie + BHIE_DB, (doorbell & ~XFER_SEQ_MASK) | sequence);
    if (!rc)
        rc = wait_transfer(bhie + BHIE_STATUS, status, wait);
    return rc;
}

static unsigned prepare_contexts(struct mhi_boot_contexts *c, void *arena,
                                 uint32_t arena_dma, size_t length)
{
    uint32_t image_start = 0;
    if (length >= BOOT_SEGMENT + 4 && !memcmp((uint8_t *)arena + BOOT_SEGMENT, "\177ELF", 4))
        image_start = BOOT_SEGMENT;

    memset(c, 0, sizeof(*c));
    c->arena_dma = arena_dma;
    /* Firmware sees the channel table as soon as CCABAP is published.
     * Set the immutable channel attributes before READY, while disabled. */
    for (unsigned ch = 20; ch <= 21; ch++) {
        c->channels[ch].config = MHI_CH_DB_BURST_DISABLE;
        c->channels[ch].type = ch == 20 ? 1 : 2;
        c->channels[ch].vec_or_event_ring = 1;
    }
    unsigned vectors = 0;
    for (size_t off = image_start; off < length; off += BOOT_SEGMENT) {
        size_t bytes = length - off;
        if (bytes > BOOT_SEGMENT)
            bytes = BOOT_SEGMENT;
        c->vector[vectors++] = (struct bhi_segment){arena_dma + off, bytes};
    }

    const uint32_t base = arena_dma + BOOT_CONTEXT_OFFSET;
    uint32_t ctrl = base + __builtin_offsetof(struct mhi_boot_contexts, ctrl_events);
    uint32_t data = base + __builtin_offsetof(struct mhi_boot_contexts, data_events);
    uint32_t cmd = base + __builtin_offsetof(struct mhi_boot_contexts, commands);
    /* Keep the WCN7850 event-ring layout even though the host polls them. */
    c->events[0] = (struct mhi_ring_context){
        .type = MHI_EVENT_VALID, .vec_or_event_ring = 1,
        .base = ctrl, .length = sizeof(c->ctrl_events), .read = ctrl,
        .write = ctrl + sizeof(c->ctrl_events) - 16,
    };
    c->events[1] = (struct mhi_ring_context){
        .type = MHI_EVENT_VALID, .vec_or_event_ring = 2, .config = 1U << 16,
        .base = data, .length = sizeof(c->data_events), .read = data,
        .write = data + sizeof(c->data_events) - 16,
    };
    c->command = (struct mhi_ring_context){
        .base = cmd, .length = sizeof(c->commands), .read = cmd, .write = cmd,
    };
    dma_sync_for_device(c, sizeof(*c));
    return vectors;
}

static int request_m0(volatile uint8_t *bar, struct mhi_boot_contexts *c,
                      struct boot_wait *wait)
{
    int rc = boot_wait_value(bar + MHICTRL, MHI_RESET, 0, wait);
    if (!rc)
        rc = boot_wait_value(bar + MHISTATUS, MHI_READY, MHI_READY, wait);
    if (rc)
        return rc;
    uint32_t channel_db, event_db, cfg;
    if ((rc = get(bar + CHDBOFF, &channel_db)) || (rc = get(bar + ERDBOFF, &event_db)) ||
        (rc = get(bar + MHICFG, &cfg)))
        return rc;
    const unsigned channel_bytes = (MHI_WAKE_CHANNEL + 1) * 8;
    if (!fits(channel_db, channel_bytes, WCN7850_MHI_MMIO_BYTES) || (channel_db & 7U) ||
        !fits(event_db, 16, WCN7850_MHI_MMIO_BYTES) || (event_db & 7U) ||
        (channel_db < event_db + 16 && event_db < channel_db + channel_bytes))
        return -ERANGE;
    c->channel_db = channel_db;
    c->event_db = event_db;

    const uint32_t base = c->arena_dma + BOOT_CONTEXT_OFFSET;
    /* ath12k advertises the PCI streaming DMA mask to MHI. The coherent
     * allocation mask used for firmware and rings is separately 32-bit;
     * the MHI interval describes addresses, it does not map any pages. */
    if ((rc = address(bar + CCABAP, base + __builtin_offsetof(struct mhi_boot_contexts, channels))) ||
        (rc = address(bar + ECABAP, base + __builtin_offsetof(struct mhi_boot_contexts, events))) ||
        (rc = address(bar + CRCBAP, base + __builtin_offsetof(struct mhi_boot_contexts, command))) ||
        (rc = address(bar + CTRLBASE, 0)) || (rc = address(bar + DATABASE, 0)) ||
        (rc = address(bar + CTRLLIMIT, WCN_DMA_LIMIT)) ||
        (rc = address(bar + DATALIMIT, WCN_DMA_LIMIT)) ||
        (rc = set(bar + MHICFG, (cfg & 0xffffU) | (2U << 16))) ||
        (rc = address(bar + event_db, c->events[0].write)) ||
        (rc = address(bar + event_db + 8, c->events[1].write)))
        return rc;
    return set_mhi_state(bar, MHI_STATE_M0);
}

int wcn7850_mhi_reset(volatile uint8_t *bar)
{
    uint32_t control = ~0U;
    int rc = get(bar + MHICTRL, &control);
    if (!rc)
        rc = set(bar + MHICTRL, control | MHI_RESET);
    if (!rc)
        rc = wait_value(bar + MHICTRL, MHI_RESET, 0);
    if (rc) {
        uint32_t status = ~0U;
        (void)get(bar + MHICTRL, &control);
        (void)get(bar + MHISTATUS, &status);
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "MHI reset failed (%d): CTRL=0x%x STATUS=0x%x\n", rc, control, status);
    }
    return rc;
}

int wcn7850_mhi_reset_for_boot(volatile uint8_t *bar)
{
    /* ath12k_mhi_set_mhictrl_reset() issues a literal reset and waits 10 ms
     * after SoC reset, before ath12k enables PCI MSI. */
    int rc = set(bar + MHICTRL, MHI_RESET);
    if (!rc)
        udelay(10000);
    return rc;
}

static int prepare_pbl(volatile uint8_t *bar)
{
    /* Only SYS_ERR needs another reset-clear check before BHI. The normal
     * READY path checks RESET after BHI, as mhi_async_power_up does. */
    uint32_t status;
    int rc = get(bar + MHISTATUS, &status);
    if (!rc && ((status & MHI_STATE_MASK) >> MHI_STATE_SHIFT) == MHI_STATE_SYSERR) {
        rc = wcn7850_mhi_reset(bar);
        if (!rc)
            rc = get(bar + MHISTATUS, &status);
        if (!rc && ((status & MHI_STATE_MASK) >> MHI_STATE_SHIFT) == MHI_STATE_SYSERR)
            rc = -EIO;
    }
    return rc;
}

static struct mhi_boot_contexts *boot_context(void *arena)
{
    return (void *)((uint8_t *)arena + BOOT_CONTEXT_OFFSET);
}

static uint32_t bus_address(struct mhi_boot_contexts *c, const void *data)
{
    return c->arena_dma + BOOT_CONTEXT_OFFSET +
           (uintptr_t)data - (uintptr_t)c;
}

static bool ring_pointer(uint64_t ptr, uint64_t base, unsigned count)
{
    return ptr >= base && ptr - base < count * 16U && !((ptr - base) & 15U);
}

static int transfer_event(volatile uint8_t *bar, struct mhi_boot_contexts *c,
                           const struct mhi_element *event,
                           wcn7850_mhi_receive_t receive, void *opaque)
{
    unsigned channel = event->flags >> 24;
    unsigned code = event->data >> 24;
    size_t length = event->data & 0xffffU;
    if (code == MHI_CC_OOB || code == MHI_CC_DB_MODE) {
        if (channel == 20 && c->tx_pending)
            return address(bar + c->channel_db + 20 * 8, c->channels[20].write);
        if (channel == 21 && c->ipcr_started)
            return address(bar + c->channel_db + 21 * 8, c->channels[21].write);
        return channel == 20 || channel == 21 ? 0 : -EPROTO;
    }
    bool overflow = code == MHI_CC_OVERFLOW;
    if (code != MHI_CC_EOT && code != MHI_CC_EOB && !overflow)
        return -EIO;
    if (channel == 20) {
        if (!c->tx_pending || event->ptr != bus_address(c, &c->tx[c->tx_read]) ||
            (!overflow && length > c->tx[c->tx_read].data))
            return -EIO;
        c->tx_pending = false;
        c->tx_read = (c->tx_read + 1) % 64;
        if (overflow)
            klog_event(KLOG_WARN, "SURFACE-WCN", "MHI discarded an overflowing IPCR transmission\n");
        return 0;
    }
    if (channel != 21 || (!overflow && length > IPCR_PACKET_BYTES) ||
        event->ptr != bus_address(c, &c->rx[c->rx_read]))
        return -EIO;
    if (!receive && !overflow)
        return -EAGAIN;
    uint64_t buffer = c->rx[c->rx_read].ptr;
    uint64_t buffers = bus_address(c, c->rx_data);
    if (buffer < buffers || buffer - buffers >= sizeof(c->rx_data) ||
        ((buffer - buffers) % IPCR_PACKET_BYTES))
        return -EIO;
    void *payload = (uint8_t *)c->rx_data + (buffer - buffers);
    if (!overflow) {
        dma_sync_for_cpu(payload, length);
        int rc = receive(opaque, payload, length);
        if (rc)
            return rc;
    }
    /* Linux QRTR drops a failed transfer. Repost the buffer even when
     * firmware reports overflow without a complete datagram. */
    /* Rotate the completed buffer into the one unposted ring slot. */
    c->rx[c->rx_write] = (struct mhi_element){
        .ptr = bus_address(c, payload), .data = IPCR_PACKET_BYTES,
        .flags = (2U << 16) | BIT(9),
    };
    /* Buffer ownership follows descriptors after the first ring wrap. */
    dma_sync_for_device(payload, IPCR_PACKET_BYTES);
    dma_sync_for_device(&c->rx[c->rx_write], sizeof(c->rx[0]));
    c->rx_read = (c->rx_read + 1) % IPCR_RX_SLOTS;
    c->rx_write = (c->rx_write + 1) % IPCR_RX_SLOTS;
    c->channels[21].write = bus_address(c, &c->rx[c->rx_write]);
    dma_sync_for_device(&c->channels[21], sizeof(c->channels[21]));
    return address(bar + c->channel_db + 21 * 8, c->channels[21].write);
}

static int handle_event(volatile uint8_t *bar, struct mhi_boot_contexts *c,
                         const struct mhi_element *event,
                         wcn7850_mhi_receive_t receive, void *opaque)
{
    unsigned type = (event->flags >> 16) & 0xffU;
    if (type == 0x21) {
        if (!c->command_pending || event->ptr != bus_address(c, c->commands[c->pending_command]))
            return -EIO;
        c->command_result = (event->data >> 24) == 1 ? 0 : -EIO;
        c->command_pending = false;
        return 0;
    }
    if (type == 0x22)
        return transfer_event(bar, c, event, receive, opaque);
    unsigned value = event->data >> 24;
    if (type == 0x20)
        return value >= MHI_STATE_READY && value <= MHI_STATE_M2 ? 0 : -EIO;
    if (type == 0x40) {
        if (value == MHI_EE_RDDM)
            klog_event(KLOG_WARN, "SURFACE-WCN", "MHI reported firmware crash (RDDM)\n");
        return value == MHI_EE_SBL || value == MHI_EE_AMSS || value == MHI_EE_WFW ? 0 : -EIO;
    }
    if (type == 0x50) /* Bandwidth hint. ath12k keeps the negotiated PCIe link. */
        return 0;
    klog_event(KLOG_WARN, "SURFACE-WCN", "Unexpected MHI event type=0x%x value=0x%x\n", type, value);
    return -EIO;
}

int wcn7850_mhi_poll(volatile uint8_t *bar, void *arena,
                         wcn7850_mhi_receive_t receive, void *opaque)
{
    struct mhi_boot_contexts *c = boot_context(arena);
    if (!c->event_db)
        return -ENODEV;
    int rc = ensure_m0(bar, c, NULL);
    if (rc)
        return rc;
    for (unsigned ring = 0; ring < 2; ring++) {
        struct mhi_ring_context *ctx = &c->events[ring];
        uint64_t *entries = ring ? &c->data_events[0][0] : &c->ctrl_events[0][0];
        unsigned count = ring ? 256 : 32;
        uint64_t base = bus_address(c, entries);
        dma_sync_for_cpu(ctx, sizeof(*ctx));
        uint64_t device_read = ctx->read;
        if (!ring_pointer(device_read, base, count))
            return -EIO;
        unsigned target = (device_read - base) / 16;
        unsigned available = (target + count - c->event_read[ring]) % count;
        for (unsigned i = 0; i < available; i++) {
            struct mhi_element *entry = (void *)(entries + 2 * c->event_read[ring]);
            dma_sync_for_cpu(entry, sizeof(*entry));
            struct mhi_element event = *entry;
            rc = handle_event(bar, c, &event, receive, opaque);
            if (rc)
                return rc;
            c->event_read[ring] = (c->event_read[ring] + 1) % count;
            ctx->write = base + ((c->event_read[ring] + count - 1) % count) * 16;
            dma_sync_for_device(ctx, sizeof(*ctx));
            rc = address(bar + c->event_db + 8 * ring, ctx->write);
            if (rc)
                return rc;
        }
    }
    return 0;
}

static int start_channel(volatile uint8_t *bar, struct mhi_boot_contexts *c, unsigned channel)
{
    unsigned slot = c->command_next;
    struct mhi_element *command = (void *)c->commands[slot];
    *command = (struct mhi_element){.flags = (channel << 24) | (0x12U << 16)};
    dma_sync_for_device(command, sizeof(*command));
    c->pending_command = slot;
    c->command_pending = true;
    c->command_next = (slot + 1) % 128;
    c->command.write = bus_address(c, c->commands[c->command_next]);
    dma_sync_for_device(&c->command, sizeof(c->command));
    int rc = address(bar + CRDB, c->command.write);
    for (unsigned ms = 0; !rc && ms < MHI_TIMEOUT_MS; ms++) {
        void *arena = (uint8_t *)c - BOOT_CONTEXT_OFFSET;
        rc = wcn7850_mhi_poll(bar, arena, NULL, NULL);
        if (!rc && !c->command_pending)
            return c->command_result;
        udelay(1000);
    }
    return rc ? rc : -ETIMEDOUT;
}

int wcn7850_mhi_ipcr_start(volatile uint8_t *bar, void *arena)
{
    struct mhi_boot_contexts *c = boot_context(arena);
    if (c->ipcr_started || c->command_pending)
        return -EBUSY;
    if (!c->channel_db || !c->event_db)
        return -ENODEV;
    int rc = ensure_m0(bar, c, NULL);
    if (rc)
        return rc;
    for (unsigned ch = 20; ch <= 21; ch++) {
        struct mhi_element *ring = ch == 20 ? c->tx : c->rx;
        uint32_t base = bus_address(c, ring);
        c->channels[ch] = (struct mhi_ring_context){
            .config = MHI_CH_STATE_ENABLED | MHI_CH_DB_BURST_DISABLE,
            .type = ch == 20 ? 1 : 2, .vec_or_event_ring = 1,
            .base = base, .length = 64 * sizeof(*ring), .read = base, .write = base,
        };
        dma_sync_for_device(&c->channels[ch], sizeof(c->channels[ch]));
        rc = start_channel(bar, c, ch);
        if (rc)
            return rc;
    }
    for (unsigned i = 0; i < IPCR_RX_SLOTS - 1; i++)
        c->rx[i] = (struct mhi_element){
            .ptr = bus_address(c, c->rx_data[i]), .data = IPCR_PACKET_BYTES,
            .flags = (2U << 16) | BIT(9),
        };
    c->rx_write = IPCR_RX_SLOTS - 1;
    dma_sync_for_device(c->rx_data, sizeof(c->rx_data));
    dma_sync_for_device(c->rx, sizeof(c->rx));
    c->channels[21].write = bus_address(c, &c->rx[c->rx_write]);
    dma_sync_for_device(&c->channels[21], sizeof(c->channels[21]));
    rc = address(bar + c->channel_db + 21 * 8, c->channels[21].write);
    if (!rc) {
        c->ipcr_started = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "MHI IPCR channels 20/21 started\n");
    }
    return rc;
}

int wcn7850_mhi_send(volatile uint8_t *bar, void *arena, const void *packet, size_t length)
{
    struct mhi_boot_contexts *c = boot_context(arena);
    if (!c->ipcr_started)
        return -ENODEV;
    if (!packet || !length || length > IPCR_PACKET_BYTES)
        return -EINVAL;
    if (c->tx_pending)
        return -EAGAIN;
    memcpy(c->tx_data, packet, length);
    dma_sync_for_device(c->tx_data, length);
    c->tx[c->tx_write] = (struct mhi_element){
        .ptr = bus_address(c, c->tx_data), .data = length,
        .flags = (2U << 16) | BIT(9),
    };
    dma_sync_for_device(&c->tx[c->tx_write], sizeof(c->tx[0]));
    c->tx_write = (c->tx_write + 1) % 64;
    c->tx_pending = true;
    c->channels[20].write = bus_address(c, &c->tx[c->tx_write]);
    dma_sync_for_device(&c->channels[20], sizeof(c->channels[20]));
    return address(bar + c->channel_db + 20 * 8, c->channels[20].write);
}

int wcn7850_mhi_boot(volatile uint8_t *bar, void *arena, uint32_t arena_dma,
                         const void *image, size_t length, const bool *closing,
                         bool *dma_published)
{
    struct boot_wait wait={.closing=closing};
    if (boot_cancelled(&wait)) return -ESHUTDOWN;
    if (!bar || !arena || !dma_published || *dma_published ||
        ((uintptr_t)arena & (__alignof__(struct mhi_boot_contexts)-1)) ||
        !arena_dma || (arena_dma & (__alignof__(struct mhi_boot_contexts) - 1)) ||
        arena_dma > DMA_MASK_32BIT - (WCN7850_DMA_ARENA_BYTES - 1) ||
        !image || length < BOOT_SEGMENT || length > WCN7850_MHI_FW_MAX ||
        memcmp(image, "\177ELF", 4))
        return -EINVAL;
    /* The exported register aperture bounds accesses. MHIREGLEN is
     * informational, so it does not restrict doorbell or BHI offsets. */
    uint32_t bhi_off, bhie_off;
    int rc = get(bar + BHIOFF, &bhi_off);
    if (!rc)
        rc = get(bar + BHIEOFF, &bhie_off);
    if (rc)
        return rc;
    if (!fits(bhi_off, BHI_ERRDBG3 + 4, WCN7850_MHI_MMIO_BYTES) ||
        !fits(bhie_off, BHIE_STATUS + 4, WCN7850_MHI_MMIO_BYTES) ||
        (bhi_off < bhie_off + BHIE_STATUS + 4 && bhie_off < bhi_off + BHI_ERRDBG3 + 4))
        return -ERANGE;

    volatile uint8_t *bhi = bar + bhi_off;
    volatile uint8_t *bhie = bar + bhie_off;
    rc = prepare_pbl(bar);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "MHI PBL preparation failed (%d)\n", rc);
        return rc;
    }
    if (boot_cancelled(&wait))
        return -ESHUTDOWN;
    memcpy(arena, image, BOOT_SEGMENT);
    dma_sync_for_device(arena, BOOT_SEGMENT);
    if (memcmp(arena, image, BOOT_SEGMENT)) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "staged BHI firmware differs from file before doorbell\n");
        return -EIO;
    }

    /* Follow Linux MHI: choose the session on the host, independent of
     * any value the endpoint makes visible at the BHI doorbell. */
    uint32_t session;
    do {
        random_fill(&session, sizeof(session));
        session &= XFER_SEQ_MASK;
    } while (!session);
    rc = bhi_boot(bhi, arena_dma, session, &wait, dma_published);
    if (rc) {
        if (rc != -ESHUTDOWN)
            report_bhi_failure(bar, bhi, arena_dma, session, rc, arena);
        return rc;
    }
    memcpy((uint8_t *)arena + BOOT_SEGMENT, (const uint8_t *)image + BOOT_SEGMENT,
           length - BOOT_SEGMENT);
    if (length > BOOT_SEGMENT)
        dma_sync_for_device((uint8_t *)arena + BOOT_SEGMENT, length - BOOT_SEGMENT);
    struct mhi_boot_contexts *c = boot_context(arena);
    unsigned vectors = prepare_contexts(c, arena, arena_dma, length);

    /* MHI READY permits publishing contexts and requesting M0. SBL is the
     * gate for BHIE. Confirm M0 after the mission firmware has arrived. */
    rc = request_m0(bar, c, &wait);
    if (!rc)
        rc = boot_wait_value(bhi + BHI_EE, 0xffffffffU, MHI_EE_SBL, &wait);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "MHI READY/SBL failed (%d)\n", rc);
        return rc;
    }

    rc = bhie_boot(bhie, bus_address(c, c->vector), vectors * sizeof(c->vector[0]), &wait);
    if (!rc)
        rc = boot_wait_value(bhi + BHI_EE, 0xffffffffU, MHI_EE_AMSS, &wait);
    if (!rc)
        rc = ensure_m0(bar, c, &wait);
    if (rc) {
        uint32_t status = ~0U, ee = ~0U;
        (void)get(bhie + BHIE_STATUS, &status);
        (void)get(bhi + BHI_EE, &ee);
        klog_event(KLOG_WARN, "SURFACE-WCN", "MHI BHIE/AMSS failed (%d): status=0x%x EE=%u\n", rc, status, ee);
    } else
        klog_event(KLOG_INFO, "SURFACE-WCN", "MHI firmware entered AMSS/M0\n");
    return rc;
}
