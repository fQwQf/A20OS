/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 copy engines. Hardware formats and target configuration follow
 * Linux ath12k/{ce,qmi,pci}.c and wifi7/{ce,hal,hal_wcn7850}.c. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_qmi.h"
#include "surface_wcn_hal.h"

#ifdef CONFIG_SURFACE_DRIVERS
#define CE_BASE 0x01b80000U
#define CE_STRIDE 0x2000U
#define CE_ENABLE BIT(6)
#define CE_LOOP_DISABLE BIT(1)

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = v >> (8 * i);
}

int surface_wcn_ce_read32(struct surface_wcn_pcie *port, unsigned offset, uint32_t *value)
{
    return surface_wcn_reg_read32(port, offset, value);
}

int surface_wcn_ce_write32(struct surface_wcn_pcie *port, unsigned offset, uint32_t value)
{
    return surface_wcn_reg_write32(port, offset, value);
}

int surface_wcn_ce_qmi_config(const struct surface_wcn_qmi *qmi, uint8_t *out, size_t capacity)
{
    /* pipe, host-relative direction, target entries, maximum bytes, flags.
     * CE6/8 are target autonomous engines, CE7 is unused. CE9..11 belong
     * to MHI and must never be reconfigured as host CE queues. */
    static const uint32_t pipes[9][5] = {
        {0, 2, 32, 2048, 0}, {1, 1, 32, 2048, 0}, {2, 1, 32, 2048, 0},
        {3, 2, 32, 2048, 0}, {4, 2, 256, 256, 8}, {5, 1, 32, 2048, 0},
        {6, 3, 32, 16384, 0}, {7, 4, 0, 0, 8}, {8, 3, 32, 16384, 0},
    };
    static const uint32_t service[14][3] = {
        {0x104, 2, 3}, {0x104, 1, 2}, {0x102, 2, 3}, {0x102, 1, 2},
        {0x101, 2, 3}, {0x101, 1, 2}, {0x103, 2, 3}, {0x103, 1, 2},
        {0x100, 2, 3}, {0x100, 1, 2}, {0x001, 2, 0}, {0x001, 1, 2},
        {0x300, 2, 4}, {0x300, 1, 1},
    };
    if (!qmi->ce_prepared || qmi->shadow_count < SURFACE_WCN_CE_RINGS ||
        qmi->shadow_count > SURFACE_WCN_QMI_SHADOW_MAX)
        return -EINVAL;
    size_t length = 6 + 4 + sizeof(pipes) + 4 + sizeof(service) + 4 + 4 * qmi->shadow_count;
    if (!out || capacity < length)
        return -ENOSPC;
    /* Linux uses WIN as the firmware compatibility host-version string. */
    memcpy(out, "\x10\x03\0WIN", 6);
    size_t pos = 6;
    out[pos++] = 0x11; out[pos++] = 1 + sizeof(pipes); out[pos++] = 0; out[pos++] = 9;
    for (unsigned i = 0; i < 9; i++)
        for (unsigned j = 0; j < 5; j++, pos += 4)
            put32(out + pos, pipes[i][j]);
    out[pos++] = 0x12; out[pos++] = 1 + sizeof(service); out[pos++] = 0; out[pos++] = 14;
    for (unsigned i = 0; i < 14; i++)
        for (unsigned j = 0; j < 3; j++, pos += 4)
            put32(out + pos, service[i][j]);
    out[pos++] = 0x17; out[pos++] = 1 + 4 * qmi->shadow_count;
    out[pos++] = 0; out[pos++] = qmi->shadow_count;
    for (unsigned i = 0; i < qmi->shadow_count; i++, pos += 4)
        put32(out + pos, qmi->shadow[i]);
    return pos;
}

int surface_wcn_ce_prepare(struct surface_wcn_ce *ce, struct surface_wcn_pcie *port,
                            struct device *dev, struct surface_wcn_qmi *qmi)
{
    if (ce->prepared)
        return ce->port == port && qmi->ce_prepared ? 0 : -EBUSY;
    if (ce->iova || qmi->ce_prepared)
        return -EBUSY;
    /* All queue/payload backing fits into one isolated 2 MiB allocation.
     * Each hardware-updated pointer owns a whole cache line. */
    static const struct {
        unsigned pipe, entries, words, buffer_size, ring_id;
        bool dst, status;
    } spec[SURFACE_WCN_CE_RINGS] = {
        {0, 16, 4, 2048, 64, false, false},
        {1, 512, 2, 2048, 82, true, false}, {1, 512, 4, 0, 101, true, true},
        {2, 64, 2, 2048, 83, true, false}, {2, 64, 4, 0, 102, true, true},
        {3, 32, 4, 2048, 67, false, false}, {4, 2048, 4, 256, 68, false, false},
    };
    uint32_t bytes = 0;
    for (unsigned i = 0; i < SURFACE_WCN_CE_RINGS; i++) {
        struct surface_wcn_ce_ring *r = &ce->ring[i];
        r->ce_id = spec[i].pipe;
        r->entries = spec[i].entries;
        r->words = spec[i].words;
        r->buffer_size = spec[i].buffer_size;
        r->ring_id = spec[i].ring_id;
        r->status = spec[i].status;
        r->regs = CE_BASE + r->ce_id * CE_STRIDE + (spec[i].dst ? 0x1000 : 0) +
                  (r->status ? 0x58 : 0);
        r->pointer_reg = CE_BASE + r->ce_id * CE_STRIDE + (spec[i].dst ? 0x1000 : 0) +
                        (r->status ? 0x408 : 0x400);
        r->descriptor = bytes;
        bytes += r->entries * r->words * 4;
        r->remote_pointer = bytes;
        bytes += 64;
        r->buffers = bytes;
        bytes += r->entries * r->buffer_size;
    }
    if (bytes > SURFACE_PCIE_DMA_BLOCK)
        return -E2BIG;
    ce->port = port;
    int rc = surface_pcie_smmu_alloc(&port->dma, dev, bytes, &ce->iova);
    if (rc)
        return rc;
    for (unsigned i = 0; i < SURFACE_WCN_CE_RINGS; i++) {
        struct surface_wcn_ce_ring *r = &ce->ring[i];
        r->descriptor += ce->iova;
        r->remote_pointer += ce->iova;
        r->buffers += ce->iova;
        qmi->shadow[i] = r->pointer_reg + (r->status ? 4 : 0);
    }
    qmi->shadow_count = SURFACE_WCN_CE_RINGS;
    qmi->ce_prepared = ce->prepared = true;
    kinfo("[SURFACE-WCN] CE DMA prepared: %u bytes, %u shadow registers\n", bytes, qmi->shadow_count);
    return 0;
}

static int write_reg(struct surface_wcn_ce *ce, unsigned reg, uint32_t value)
{
    int rc = surface_wcn_ce_write32(ce->port, reg, value);
    if (rc)
        ce->failed = true;
    return rc;
}

static int ring_init(struct surface_wcn_ce *ce, struct surface_wcn_ce_ring *r)
{
    /* Relative offsets match WCN7850 TCL source and REO destination SRNG
     * layouts, also used by the CE blocks. All addresses have zero MSB. */
    /* WCN7850 MSI layout assigns CE0..3 vectors 3..6. CE4 is polled.
     * PCI setup verifies CFG_BASE and message data base zero at both ends. */
    bool irq = r->ce_id < 4;
    bool supply = r->words == 2;
    if (irq && !ce->port->active_msi_cap)
        return -ENODEV;
    const unsigned offsets[] = {0x10, 0, 4, 8, 0x14, 0x18, 0x1c, 0x20,
                                0x24, 0x30, 0x34, 0x48, 0x50, 0x4c};
    const uint32_t values[] = {0, r->descriptor, r->entries * r->words << 8,
        r->words | (r->status ? r->ring_id << 8 : 0),
        r->status ? r->remote_pointer : 0, 0,
        r->status ? 0 : r->remote_pointer, 0,
        irq ? ((0x1000U >> 3) << 16) | r->words : 0,
        irq ? (supply ? 1024U << 16 : r->words) : 0,
        irq && supply ? (r->entries - 3) * r->words : 0,
        irq ? SURFACE_WCN_PCIE_CFG_BASE : 0, irq ? 3 + r->ce_id : 0, irq ? BIT(8) : 0};
    /* Refuse to overwrite an already active firmware/previous-owner queue. */
    uint32_t misc;
    int rc = surface_wcn_ce_read32(ce->port, r->regs + 0x10, &misc);
    if (rc || misc == 0xffffffffU || (misc & CE_ENABLE))
        return rc ? rc : -EBUSY;
    for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
        /* Only touch the registers documented for this direction. */
        if ((r->status && (offsets[i] == 0x30 || offsets[i] == 0x34 ||
                           offsets[i] == 0x1c || offsets[i] == 0x20)) ||
            (!r->status && (offsets[i] == 0x14 || offsets[i] == 0x18 || offsets[i] == 0x24)))
            continue;
        rc = write_reg(ce, r->regs + offsets[i], values[i]);
        if (rc)
            return rc;
    }
    rc = write_reg(ce, r->pointer_reg, 0);
    if (!rc)
        rc = write_reg(ce, r->pointer_reg + 4, 0);
    if (!rc && r->words == 2) {
        uint32_t ctrl;
        rc = surface_wcn_ce_read32(ce->port, r->regs + 0xb0, &ctrl);
        if (!rc && ctrl == 0xffffffffU)
            rc = -EIO;
        if (!rc)
            rc = write_reg(ce, r->regs + 0xb0, (ctrl & ~0xffffU) | r->buffer_size);
    }
    if (!rc)
        rc = write_reg(ce, r->regs + 0x10, CE_ENABLE | (r->status ? 0 : CE_LOOP_DISABLE));
    if (!rc) {
        rc = surface_wcn_ce_read32(ce->port, r->regs + 0x10, &misc);
        if (!rc && (misc == 0xffffffffU || !(misc & CE_ENABLE)))
            rc = -EIO;
    }
    return rc;
}

static int publish(struct surface_wcn_ce *ce, unsigned ring, unsigned pointer)
{
    return write_reg(ce, SURFACE_WCN_CE_SHADOW_BASE + ring * 4, pointer);
}

static int post_rx(struct surface_wcn_ce *ce, unsigned index, unsigned buffer)
{
    struct surface_wcn_ce_ring *r = &ce->ring[index];
    uint8_t desc[8] = {0};
    put32(desc, r->buffers + buffer * r->buffer_size);
    int rc = surface_pcie_smmu_write(&ce->port->dma, r->descriptor + r->head * 8, desc, sizeof(desc));
    if (rc)
        return rc;
    ce->rx_buffer[r->ce_id - 1][r->head] = buffer;
    r->head = (r->head + 1) % r->entries;
    r->outstanding++;
    return 0;
}

int surface_wcn_ce_start(struct surface_wcn_ce *ce)
{
    if (!ce->prepared || ce->failed)
        return -ENODEV;
    if (ce->started)
        return 0;
    int rc = 0;
    for (unsigned i = 0; i < SURFACE_WCN_CE_RINGS && !rc; i++)
        rc = ring_init(ce, &ce->ring[i]);
    for (unsigned i = 1; i <= 3 && !rc; i += 2) {
        struct surface_wcn_ce_ring *r = &ce->ring[i];
        for (unsigned j = 0; j < r->entries - 2 && !rc; j++)
            rc = post_rx(ce, i, j);
        if (!rc)
            rc = publish(ce, i, r->head * r->words);
    }
    ce->failed = rc != 0;
    ce->started = !rc;
    if (!rc)
        kinfo("[SURFACE-WCN] CE queues started (polling)\n");
    return rc;
}

static int remote_index(struct surface_wcn_ce *ce, struct surface_wcn_ce_ring *r,
                         unsigned *index)
{
    uint8_t raw[4];
    int rc = surface_pcie_smmu_read(&ce->port->dma, r->remote_pointer, raw, sizeof(raw));
    if (rc)
        return rc;
    unsigned value = get32(raw);
    if (value >= r->entries * r->words || value % r->words)
        return -EPROTO;
    *index = value / r->words;
    return 0;
}

/* Snapshot status and source rings before recovery. All pointers are in dwords. */
void surface_wcn_ce_report_pointers(struct surface_wcn_ce *ce)
{
    if (!ce->started)
        return;
    for (unsigned i = 2; i <= 4; i += 2) {
        struct surface_wcn_ce_ring *r = &ce->ring[i];
        uint32_t hp = 0;
        uint8_t raw[4] = {0};
        int reg_rc = surface_wcn_ce_read32(ce->port, r->pointer_reg, &hp);
        int dma_rc = surface_pcie_smmu_read(&ce->port->dma, r->remote_pointer, raw, sizeof(raw));
        kwarn("[SURFACE-WCN] CE%u status HP reg=0x%x rc=%d DMA=0x%x rc=%d host_TP=0x%x posted=%u\n",
              r->ce_id, hp, reg_rc, get32(raw), dma_rc, r->tail * r->words,
              ce->ring[i-1].outstanding);
    }
    for (unsigned i = 1; i < SURFACE_WCN_CE_RINGS; i++) {
        if (ce->ring[i].status)
            continue;
        struct surface_wcn_ce_ring *r = &ce->ring[i];
        uint32_t hp = 0, tp = 0;
        uint8_t raw[4] = {0};
        int hp_rc = surface_wcn_ce_read32(ce->port, r->pointer_reg, &hp);
        int tp_rc = surface_wcn_ce_read32(ce->port, r->pointer_reg + 4, &tp);
        int dma_rc = surface_pcie_smmu_read(&ce->port->dma, r->remote_pointer, raw, sizeof(raw));
        kwarn("[SURFACE-WCN] CE%u %s host_HP=0x%x reg_HP=0x%x rc=%d reg_TP=0x%x rc=%d DMA_TP=0x%x rc=%d\n",
              r->ce_id, r->words == 2 ? "RX supply" : "source", r->head * r->words, hp, hp_rc, tp, tp_rc, get32(raw), dma_rc);
    }
}

int surface_wcn_ce_send(struct surface_wcn_ce *ce, unsigned pipe, unsigned transfer_id,
                         const void *packet, size_t length)
{
    if (!ce->started || ce->failed)
        return -ENODEV;
    unsigned index = pipe == 0 ? 0 : pipe == 3 ? 5 : pipe == 4 ? 6 : SURFACE_WCN_CE_RINGS;
    if (index == SURFACE_WCN_CE_RINGS || transfer_id > 0xffffU || !packet || !length)
        return -EINVAL;
    struct surface_wcn_ce_ring *r = &ce->ring[index];
    if (length > r->buffer_size)
        return -EMSGSIZE;
    unsigned tail;
    int rc = remote_index(ce, r, &tail);
    if (rc)
        goto fail;
    unsigned completed = (tail + r->entries - r->tail) % r->entries;
    if (completed > r->outstanding) {
        rc = -EPROTO;
        goto fail;
    }
    r->tail = tail;
    r->outstanding -= completed;
    if (r->outstanding >= r->entries - 1)
        return -EAGAIN;
    uint32_t buffer = r->buffers + r->head * r->buffer_size;
    rc = surface_pcie_smmu_write(&ce->port->dma, buffer, packet, length);
    uint8_t desc[16] = {0};
    put32(desc, buffer);
    put32(desc + 4, length << 16);
    put32(desc + 8, transfer_id);
    if (!rc)
        rc = surface_pcie_smmu_write(&ce->port->dma, r->descriptor + r->head * 16, desc, sizeof(desc));
    if (!rc) {
        r->head = (r->head + 1) % r->entries;
        r->outstanding++;
        rc = publish(ce, index, r->head * r->words);
    }
fail:
    if (rc)
        ce->failed = true;
    return rc;
}

int surface_wcn_ce_poll(struct surface_wcn_ce *ce, surface_wcn_ce_receive_fn receive,
                         void *context)
{
    if (!ce->started || ce->failed || !receive)
        return -ENODEV;
    int rc = 0;
    for (unsigned index = 2; index <= 4 && !rc; index += 2) {
        struct surface_wcn_ce_ring *s = &ce->ring[index], *r = s - 1;
        unsigned head;
        rc = remote_index(ce, s, &head);
        if (rc)
            break;
        unsigned ready = (head + s->entries - s->tail) % s->entries;
        if (ready > r->outstanding) {
            rc = -EPROTO;
            break;
        }
        /* Bound each poll so QRTR/QMI and the scheduler keep progressing. */
        if (ready > 32)
            ready = 32;
        while (ready-- && !rc) {
            uint8_t desc[16], payload[2048];
            rc = surface_pcie_smmu_read(&ce->port->dma, s->descriptor + s->tail * 16, desc, sizeof(desc));
            if (rc)
                break;
            unsigned length = get32(desc) >> 16;
            if (!length || length > r->buffer_size) {
                rc = -EPROTO;
                break;
            }
            unsigned buffer = ce->rx_buffer[r->ce_id - 1][r->tail];
            if (buffer >= r->entries) {
                rc = -EPROTO;
                break;
            }
            rc = surface_pcie_smmu_read(&ce->port->dma, r->buffers + buffer * r->buffer_size, payload, length);
            if (rc)
                break;
            if (r->ce_id == 1 && length >= 8 && !ce->first_ce1_logged) {
                ce->first_ce1_logged = true;
                kinfo("[SURFACE-WCN] first CE1 RX bytes=%u eid=%u flags=0x%x declared=%u trailer=%u\n",
                      length, payload[0], payload[1], payload[2] | ((unsigned)payload[3] << 8),
                      payload[4]);
                if (length == 16)
                    kinfo("[SURFACE-WCN] first CE1 16-byte frame body LE32=0x%x,0x%x\n",
                          get32(payload + 8), get32(payload + 12));
            }
            int delivered = receive(context, r->ce_id, payload, length);
            if (delivered == -EAGAIN)
                break; /* Retry this descriptor on the next poll. */
            if (delivered) {
                kwarn("[SURFACE-WCN] CE%u RX rejected slot=%u bytes=%u eid=%u flags=0x%x declared=%u trailer=%u rc=%d\n",
                      r->ce_id, s->tail, length, payload[0], length >= 2 ? payload[1] : 0,
                      length >= 4 ? payload[2] | ((unsigned)payload[3] << 8) : 0,
                      length >= 5 ? payload[4] : 0, delivered);
                rc = delivered;
                break;
            }
            /* The DMA head pointer determines completion. Do not clear the
             * consumed descriptor: on non-coherent CPUs a cache-line clean
             * could overwrite hardware updates to neighbouring entries. */
            s->tail = (s->tail + 1) % s->entries;
            r->tail = (r->tail + 1) % r->entries;
            r->outstanding--;
            rc = post_rx(ce, index - 1, buffer);
            if (!rc)
                rc = publish(ce, index - 1, r->head * r->words);
            if (!rc)
                rc = publish(ce, index, s->tail * s->words);
        }
    }
    if (rc)
        ce->failed = true;
    return rc;
}
#endif
