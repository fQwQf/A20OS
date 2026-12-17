/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/stdio.h"
#include "wcn7850_qmi.h"
#include "wcn7850_qrtr.h"
#include "wcn7850_bus.h"
#include "wcn7850_board.h"
#include "wcn7850_ce.h"

#define QMI_TIMEOUT_MS 10000U
#define QMI_PHY_CAP 0x57U
#define QMI_IND_REGISTER 0x20U
#define QMI_REQUEST_MEMORY 0x35U
#define QMI_RESPOND_MEMORY 0x36U
#define QMI_HOST_CAP 0x34U
#define QMI_TARGET_CAP 0x24U
#define QMI_MEMORY_READY 0x37U
#define QMI_BDF_DOWNLOAD 0x25U
#define QMI_M3_INFO 0x3cU
#define QMI_FW_READY 0x38U
#define QMI_WLAN_INI 0x2fU
#define QMI_WLAN_CONFIG 0x23U
#define QMI_WLAN_MODE 0x22U
#define DOWNLOAD_BYTES 768U
#define QMI_BOARD_ID_DEFAULT 0xffU

int wcn7850_qmi_select_board(struct wcn7850_qmi *qmi, unsigned subvendor, unsigned subdevice)
{
    if (!qmi->target_ready || !qmi->board_image)
        return -ENODATA;
    if (qmi->board && qmi->regdb)
        return 0;
    char name[200];
    snprintf(name, sizeof(name), "bus=pci,vendor=17cb,device=1107,subsystem-vendor=%04x,"
             "subsystem-device=%04x,qmi-chip-id=%u,qmi-board-id=%u",
             subvendor, subdevice, qmi->chip_id, qmi->board_id);
    const void *board, *regdb;
    size_t board_bytes, regdb_bytes;
    int rc = wcn7850_board_find(qmi->board_image, qmi->board_bytes, 0, name, &board, &board_bytes);
    if (!rc)
        rc = wcn7850_board_find(qmi->board_image, qmi->board_bytes, 1, "bus=pci", &regdb, &regdb_bytes);
    if (rc)
        return rc;
    if (board_bytes > 256U * 1024 || regdb_bytes > 256U * 1024)
        return -E2BIG;
    qmi->board = board;
    qmi->board_length = board_bytes;
    qmi->regdb = regdb;
    qmi->regdb_length = regdb_bytes;
    klog_event(KLOG_INFO, "SURFACE-WCN", "selected BDF '%s', board=%lu regdb=%lu bytes\n", name,
               (unsigned long)board_bytes, (unsigned long)regdb_bytes);
    return 0;
}

static uint16_t read16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read32(const uint8_t *p)
{
    return read16(p) | ((uint32_t)read16(p + 2) << 16);
}

static uint64_t read64(const uint8_t *p)
{
    return read32(p) | ((uint64_t)read32(p + 4) << 32);
}

static void write16(uint8_t *p, uint16_t value)
{
    p[0] = value;
    p[1] = value >> 8;
}

static void write32(uint8_t *p, uint32_t value)
{
    write16(p, value);
    write16(p + 2, value >> 16);
}

static bool host_memory(unsigned type)
{
    return type == 1 || type == 3 || type == 4 || type == 9 || type == 0xb;
}

int wcn7850_qmi_allocate_memory(struct wcn7850_qmi *qmi,
                                    struct wcn7850_dma *smmu, struct device *dev)
{
    if (!qmi->memory_requested)
        return -ENODATA;
    if (qmi->memory_allocated || qmi->memory_deferred)
        return 0;
    if (qmi->memory_allocating)
        return -EBUSY;
    unsigned blocks = 0;
    for (unsigned i = 0; i < qmi->memory_count; i++) {
        const struct wcn7850_qmi_mem *m = &qmi->memory[i];
        if (!host_memory(m->type))
            continue;
        for (unsigned j = 0; j < m->configurations; j++)
            if (m->config[j].secure)
                return -EOPNOTSUPP;
        blocks += m->size / WCN7850_DMA_BLOCK_BYTES + (m->size % WCN7850_DMA_BLOCK_BYTES != 0);
        if (blocks > wcn7850_dma_blocks_free(smmu))
            return -ENOSPC;
    }
    unsigned first = wcn7850_dma_checkpoint(smmu);
    qmi->memory_allocating = true;
    for (unsigned i = 0; i < qmi->memory_count; i++) {
        struct wcn7850_qmi_mem *m = &qmi->memory[i];
        if (!host_memory(m->type))
            continue;
        int rc = wcn7850_dma_alloc(smmu, dev, m->size, &m->iova);
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "QMI memory type=%u size=%u DMA allocation failed (%d)\n",
                       m->type, m->size, rc);
            /* ath12k asks for smaller chunks using an empty RESPOND_MEM
             * when a contiguous allocation larger than 2 MiB fails. */
            if ((rc == -ENOMEM || rc == -E2BIG) && m->size > WCN7850_DMA_BLOCK_BYTES) {
                rc = wcn7850_dma_release_unpublished(smmu, first);
                if (rc)
                    return rc;
                qmi->memory_deferred = true;
                qmi->memory_allocating = false;
                return 0;
            }
            return rc; /* Endpoint shutdown owns any already mapped segments. */
        }
    }
    qmi->memory_allocated = true;
    return 0;
}

void wcn7850_qmi_reset(struct wcn7850_qmi *qmi)
{
    uint16_t sequence = qmi->sequence;
    const void *board_image = qmi->board_image;
    size_t board_bytes = qmi->board_bytes;
    uint32_t m3_iova = qmi->m3_iova, m3_bytes = qmi->m3_bytes;
    memset(qmi, 0, sizeof(*qmi));
    /* Keep delayed replies from a removed service out of a new transaction. */
    qmi->sequence = sequence;
    qmi->board_image = board_image;
    qmi->board_bytes = board_bytes;
    qmi->m3_iova = m3_iova;
    qmi->m3_bytes = m3_bytes;
}

static void begin_request(struct wcn7850_qmi *qmi, unsigned request)
{
    qmi->sequence++;
    if (!qmi->sequence)
        qmi->sequence++;
    qmi->transaction = qmi->sequence;
    qmi->request = request;
    qmi->sent = false;
}

int wcn7850_qmi_step(struct wcn7850_qmi *qmi, struct wcn7850_qrtr *router,
                          uint64_t now_ms)
{
    if (!router->wlfw_port || qmi->mode_accepted)
        return 0;
    if (qmi->sent) {
        if (now_ms - qmi->sent_at_ms < QMI_TIMEOUT_MS)
            return 0;
        /* Linux treats PHY_CAP as optional and falls back to two radios. */
        if (qmi->request != QMI_PHY_CAP)
            return -ETIMEDOUT;
        qmi->radios = 2;
        qmi->phase = 1;
        qmi->request = 0;
    }
    if (!qmi->request) {
        unsigned request = qmi->phase ? QMI_IND_REGISTER : QMI_PHY_CAP;
        if (qmi->m3_accepted) {
            if (!qmi->firmware_ready || !qmi->ce_prepared)
                return 0;
            request = !qmi->ini_accepted ? QMI_WLAN_INI :
                      !qmi->config_accepted ? QMI_WLAN_CONFIG : QMI_WLAN_MODE;
        } else if (qmi->registered) {
            if (!qmi->host_accepted) {
                if (!qmi->board_image || !qmi->board_bytes || !qmi->m3_iova || !qmi->m3_bytes)
                    return 0;
                request = QMI_HOST_CAP;
            } else if (qmi->memory_deferred || (qmi->memory_allocated && !qmi->memory_replied)) {
                request = QMI_RESPOND_MEMORY;
            } else if (qmi->target_ready) {
                if (!qmi->board || !qmi->regdb)
                    return 0;
                request = qmi->download_kind < 2 ? QMI_BDF_DOWNLOAD : QMI_M3_INFO;
            } else if (qmi->memory_ready && qmi->memory_replied) {
                request = QMI_TARGET_CAP;
            } else {
                return 0;
            }
        }
        begin_request(qmi, request);
    }
    uint8_t packet[7 + 4 + WCN7850_QMI_SEGMENTS * 17] = {0};
    write16(packet + 1, qmi->transaction);
    write16(packet + 3, qmi->request);
    size_t length = 7;
    if (qmi->request == QMI_WLAN_INI) {
        packet[7] = 0x10; packet[8] = 1; packet[10] = 1;
        length = 11;
    } else if (qmi->request == QMI_WLAN_CONFIG) {
        int size = wcn7850_ce_qmi_config(qmi, packet + 7, sizeof(packet) - 7);
        if (size < 0)
            return size;
        length += size;
    } else if (qmi->request == QMI_WLAN_MODE) {
        /* NORMAL=0; hardware debug disabled. Linux sends MODE after CFG. */
        packet[7] = 1; packet[8] = 4;
        packet[14] = 0x10; packet[15] = 1;
        length = 18;
    } else if (qmi->request == QMI_IND_REGISTER) {
        /* Linux ath12k's client ID and enabled firmware indications. */
        static const uint8_t registration[] = {
            0x15, 4, 0, 0x4c, 0x45, 0x4e, 0x4b,
            0x10, 1, 0, 1, 0x16, 1, 0, 1, 0x17, 1, 0, 1,
            0x18, 1, 0, 1, 0x1b, 1, 0, 1,
        };
        memcpy(packet + 7, registration, sizeof(registration));
        length += sizeof(registration);
    } else if (qmi->request == QMI_HOST_CAP) {
        /* WCN7850, Linux memory mode 0. MLO and dynamic DDR remain disabled.
         * GPIO rfkill is unusable on Romulus13. CNSS features match Linux. */
        static const uint8_t capabilities[] = {
            0x10, 4, 0, 1, 0, 0, 0, /* one client */
            0x13, 1, 0, 0x0e, /* host C-state, internal sleep clock, PCIe global reset */
            0x14, 1, 0, 1, /* BDF download */
            0x16, 1, 0, 1, 0x17, 1, 0, 1, /* M3 and M3 cache */
            0x1a, 1, 0, 0, /* calibration not already complete */
            0x1c, 1, 0, 0, /* memory mode */
            0x21, 1, 0, 0, /* MLO */
            0x27, 8, 0, 0x18, 0, 0, 0, 0, 0, 0, 0,
        };
        memcpy(packet + 7, capabilities, sizeof(capabilities));
        length += sizeof(capabilities);
    } else if (qmi->request == QMI_BDF_DOWNLOAD) {
        const uint8_t *data = qmi->download_kind ? qmi->board : qmi->regdb;
        size_t total = qmi->download_kind ? qmi->board_length : qmi->regdb_length;
        if (qmi->download_offset >= total)
            return -EIO;
        size_t remaining = total - qmi->download_offset;
        unsigned count = remaining > DOWNLOAD_BYTES ? DOWNLOAD_BYTES : remaining;
        packet[7] = 1; write16(packet + 8, 1); packet[10] = 1;
        packet[11] = 0x10; write16(packet + 12, 4); write32(packet + 14, qmi->board_id);
        packet[18] = 0x11; write16(packet + 19, 4); write32(packet + 21, remaining);
        packet[25] = 0x12; write16(packet + 26, 4); write32(packet + 28, qmi->download_segment);
        packet[32] = 0x13; write16(packet + 33, count + 2); write16(packet + 35, count);
        memcpy(packet + 37, data + qmi->download_offset, count);
        length = 37 + count;
        packet[length] = 0x14; write16(packet + length + 1, 1);
        packet[length + 3] = remaining == count;
        packet[length + 4] = 0x15; write16(packet + length + 5, 1);
        packet[length + 7] = qmi->download_kind ?
            (qmi->board_length >= 4 && !memcmp(qmi->board, "\177ELF", 4) ? 1 : 0) : 4;
        length += 8;
        qmi->download_bytes = count;
    } else if (qmi->request == QMI_M3_INFO) {
        packet[7] = 1; write16(packet + 8, 8); write32(packet + 10, qmi->m3_iova);
        packet[18] = 2; write16(packet + 19, 4); write32(packet + 21, qmi->m3_bytes);
        length = 25;
    } else if (qmi->request == QMI_RESPOND_MEMORY) {
        unsigned count = qmi->memory_deferred ? 0 : qmi->memory_count;
        packet[7] = 1;
        write16(packet + 8, 1 + count * 17);
        packet[10] = count;
        length = 11;
        for (unsigned i = 0; i < count; i++) {
            const struct wcn7850_qmi_mem *m = &qmi->memory[i];
            write32(packet + length, m->iova);
            write32(packet + length + 4, 0);
            /* A zero address declines a region. Keep the requested size and
             * type intact, as ath12k does in RESPOND_MEM. */
            write32(packet + length + 8, m->size);
            write32(packet + length + 12, m->type);
            packet[length + 16] = 0; /* Fresh, zeroed allocation. */
            length += 17;
        }
    }
    write16(packet + 5, length - 7);
    int rc = wcn7850_qrtr_send_data(router, packet, length);
    if (rc == -EAGAIN)
        return 0;
    if (!rc) {
        qmi->sent = true;
        qmi->sent_at_ms = now_ms;
    }
    return rc;
}

static int decode_memory(const uint8_t *p, size_t bytes, struct wcn7850_qmi *next)
{
    if (!bytes || !p[0] || p[0] > WCN7850_QMI_SEGMENTS)
        return -EPROTO;
    unsigned count = *p++;
    bytes--;
    memset(next->memory, 0, sizeof(next->memory));
    for (unsigned i = 0; i < count; i++) {
        if (bytes < 9)
            return -EPROTO;
        struct wcn7850_qmi_mem *m = &next->memory[i];
        m->size = read32(p);
        m->type = read32(p + 4);
        m->configurations = p[8];
        p += 9;
        bytes -= 9;
        if (!m->size || m->type > 0x7fffffffU || m->configurations > 2)
            return -EPROTO;
        for (unsigned j = 0; j < m->configurations; j++) {
            if (bytes < 13)
                return -EPROTO;
            m->config[j].offset = read64(p);
            m->config[j].size = read32(p + 8);
            m->config[j].secure = p[12] != 0;
            if (p[12] > 1 || m->config[j].offset + m->config[j].size < m->config[j].offset)
                return -EPROTO;
            p += 13;
            bytes -= 13;
        }
    }
    if (bytes)
        return -EPROTO;
    next->memory_count = count;
    next->memory_requested = true;
    return 0;
}

static int wcn7850_qmi_parse_tlv(const struct wcn7850_qmi *qmi,
                                 struct wcn7850_qmi *next, unsigned type,
                                 unsigned message, unsigned tag,
                                 const uint8_t *p, unsigned length,
                                 unsigned *result, unsigned *error)
{
    if (type == 4 && message == QMI_REQUEST_MEMORY && tag == 1)
        return qmi->memory_requested ? -EBUSY : decode_memory(p, length, next);
    if (type != 2)
        return 0;
    if (tag == 2) {
        if (length != 4) return -EPROTO;
        *result = read16(p);
        *error = read16(p + 2);
    } else if (message == QMI_PHY_CAP && tag == 0x10) {
        if (length != 1 || !p[0] || p[0] > 2) return -EPROTO;
        next->radios = p[0];
    } else if ((message == QMI_PHY_CAP || message == QMI_TARGET_CAP) && tag == 0x11) {
        if (length != 4) return -EPROTO;
        next->board_id = read32(p);
    } else if (message == QMI_TARGET_CAP && tag == 0x10) {
        if (length != 8) return -EPROTO;
        next->chip_id = read32(p);
        next->chip_family = read32(p + 4);
    } else if (message == QMI_TARGET_CAP && tag == 0x12) {
        if (length != 4) return -EPROTO;
        next->soc_id = read32(p);
    } else if (message == QMI_TARGET_CAP && tag == 0x1c) {
        /* Linux's STATIC_ARRAY: four u64 address/size pairs, no count prefix. */
        if (length != sizeof(next->devmem)) return -EPROTO;
        for (unsigned i = 0; i < 4; i++) {
            uint64_t start = read64(p + i * 16), size = read64(p + i * 16 + 8);
            if (start + size < start) return -EPROTO;
            next->devmem[i].start = start;
            next->devmem[i].size = size;
        }
        next->devmem_valid = true;
    }
    return 0;
}

static int wcn7850_qmi_apply_response(const struct wcn7850_qmi *qmi,
                                      struct wcn7850_qmi *next,
                                      unsigned message, unsigned result,
                                      unsigned error, const uint8_t seen[32])
{
    if (result == 0xffff)
        return -EPROTO;
    bool deferred = message == QMI_RESPOND_MEMORY && qmi->memory_deferred;
    if (result && message != QMI_PHY_CAP && !(deferred && !error)) {
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "QMI request=0x%x failed result=%u error=%u\n", message, result, error);
        return -EIO;
    }
    next->request = 0;
    next->sent = false;
    switch (message) {
    case QMI_PHY_CAP:
        if (result || !next->radios)
            next->radios = 2;
        next->phase = 1;
        klog_event(KLOG_INFO, "SURFACE-WCN",
                   "QMI PHY capability radios=%u board=0x%x\n", next->radios, next->board_id);
        break;
    case QMI_IND_REGISTER:
        next->registered = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI firmware indications registered\n");
        break;
    case QMI_RESPOND_MEMORY:
        if (deferred) {
            next->memory_requested = false;
            next->memory_deferred = false;
            next->memory_ready = false;
            klog_event(KLOG_INFO, "SURFACE-WCN", "QMI waiting for smaller firmware DMA allocations\n");
        } else {
            next->memory_replied = true;
            klog_event(KLOG_INFO, "SURFACE-WCN", "QMI firmware memory accepted\n");
        }
        break;
    case QMI_HOST_CAP:
        next->host_accepted = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI host capabilities accepted\n");
        break;
    case QMI_TARGET_CAP:
        if (!(seen[0x10 / 8] & (1U << (0x10 % 8))))
            return -EPROTO;
        /* Linux uses board 0xff if the optional board-info TLV is
         * absent. The PCI-specific calibration still has to match. */
        if (!(seen[0x11 / 8] & (1U << (0x11 % 8))))
            next->board_id = QMI_BOARD_ID_DEFAULT;
        next->target_ready = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI target chip=%u family=%u board=%u SoC=0x%x\n",
                   next->chip_id, next->chip_family, next->board_id, next->soc_id);
        break;
    case QMI_BDF_DOWNLOAD: {
        size_t total = next->download_kind ? next->board_length : next->regdb_length;
        next->download_offset += next->download_bytes;
        next->download_segment++;
        if (next->download_offset == total) {
            next->download_offset = 0;
            next->download_segment = 0;
            next->download_kind++;
        }
        break;
    }
    case QMI_M3_INFO:
        next->m3_accepted = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI board/regdb download and M3 setup completed\n");
        break;
    case QMI_WLAN_INI:
        next->ini_accepted = true;
        break;
    case QMI_WLAN_CONFIG:
        next->config_accepted = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI CE/service/shadow configuration accepted\n");
        break;
    case QMI_WLAN_MODE:
        next->mode_accepted = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI firmware NORMAL mode accepted\n");
        break;
    default:
        break;
    }
    return 0;
}

int wcn7850_qmi_receive(struct wcn7850_qmi *qmi, const void *payload, size_t bytes)
{
    const uint8_t *p = payload;
    if (bytes < 7 || read16(p + 5) != bytes - 7)
        return -EPROTO;
    unsigned type = p[0], transaction = read16(p + 1), message = read16(p + 3);
    if (type != 2 && type != 4)
        return -EPROTO;
    if (type == 2 && (!qmi->sent || transaction != qmi->transaction || message != qmi->request))
        return 0; /* A delayed response never advances the current request. */
    struct wcn7850_qmi next = *qmi;
    uint8_t seen[32] = {0};
    unsigned result = 0xffff, error = 0;
    p += 7;
    bytes -= 7;
    while (bytes) {
        if (bytes < 3)
            return -EPROTO;
        unsigned tag = p[0], length = read16(p + 1);
        p += 3;
        bytes -= 3;
        if (length > bytes || (seen[tag / 8] & (1U << (tag % 8))))
            return -EPROTO;
        seen[tag / 8] |= 1U << (tag % 8);
        int rc = wcn7850_qmi_parse_tlv(qmi, &next, type, message, tag, p, length,
                                       &result, &error);
        if (rc)
            return rc;
        p += length;
        bytes -= length;
    }
    if (type == 2) {
        int rc = wcn7850_qmi_apply_response(qmi, &next, message, result, error, seen);
        if (rc)
            return rc;
    } else if (message == QMI_REQUEST_MEMORY) {
        if (!next.memory_requested)
            return -EPROTO;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI firmware requested %u DMA segments\n", next.memory_count);
    } else if (message == QMI_MEMORY_READY) {
        next.memory_ready = true;
    } else if (message == QMI_FW_READY) {
        next.firmware_ready = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "QMI firmware ready notification\n");
    }
    *qmi = next;
    return 0;
}
