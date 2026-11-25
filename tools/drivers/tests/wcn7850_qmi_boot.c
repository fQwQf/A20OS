/* Production QRTR/QMI startup with a modeled firmware peer. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn_board.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_mhi.h"
#include "surface_wcn_qrtr.h"

#define ROUTER 4U
#define SERVER 9U
#define PORT 0x5001U
#define CONTROL 0xfffffffeU
#define DRAM_DMA 0xe6000000U

static struct surface_wcn_qrtr router;
static struct surface_pcie_smmu mmu = {.extra_count = 1}; /* M3 precedes RESPOND_MEM. */
static uint32_t outgoing[264];
static unsigned sends;
static unsigned rollbacks;
static uint8_t board_data[800], regdb_data[24];

void klog(int level, const char *format, ...)
{
    (void)level;
    (void)format;
}

int surface_wcn_mhi_send(volatile uint8_t *bar, void *arena, const void *packet,
                         size_t length)
{
    assert(!bar && !arena && length <= sizeof(outgoing));
    memset(outgoing, 0, sizeof(outgoing));
    memcpy(outgoing, packet, length);
    sends++;
    return 0;
}

unsigned surface_pcie_dma_blocks_free(const struct surface_pcie_smmu *dma)
{
    assert(dma == &mmu);
    return SURFACE_PCIE_DMA_EXTRA_BLOCKS - dma->extra_count;
}

int surface_pcie_smmu_alloc(struct surface_pcie_smmu *dma, struct device *dev,
                           size_t n, uint32_t *address)
{
    assert(dma == &mmu && !dev);
    if (n == 0x900000)
        return -ENOMEM;
    assert(n == 0x100000 || n == 0x200000);
    *address = DRAM_DMA + (dma->extra_count++ - 1) * SURFACE_PCIE_DMA_BLOCK;
    return 0;
}

int surface_pcie_smmu_release_unpublished(struct surface_pcie_smmu *dma, unsigned first)
{
    assert(dma == &mmu && first == 1 && dma->extra_count == 2);
    dma->extra_count = first;
    rollbacks++;
    return 0;
}

int surface_wcn_board_find(const void *image, size_t bytes, unsigned kind,
                           const char *name, const void **data, size_t *length)
{
    assert(image == board_data && bytes == sizeof(board_data));
    if (!kind) {
        assert(!strcmp(name, "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,"
                             "subsystem-device=1107,qmi-chip-id=2,qmi-board-id=255"));
        *data = board_data;
        *length = sizeof(board_data);
    } else {
        assert(kind == 1 && !strcmp(name, "bus=pci"));
        *data = regdb_data;
        *length = sizeof(regdb_data);
    }
    return 0;
}

static void from_server(uint8_t type, uint16_t id, const uint8_t *tlvs,
                        size_t length, bool confirm)
{
    uint32_t packet[24] = {1, 1, SERVER, PORT, confirm, 7 + length, 1, SURFACE_WCN_QMI_PORT};
    uint16_t tx = type == 2 ? router.qmi.transaction : 0;
    uint8_t *qmi = (uint8_t *)(packet + 8);
    const uint8_t header[7] = {type, tx, tx >> 8, id, id >> 8, length, length >> 8};
    assert(32 + 7 + length <= sizeof(packet));
    memcpy(qmi, header, sizeof(header));
    memcpy(qmi + 7, tlvs, length);
    assert(!surface_wcn_qrtr_receive(&router, packet, 32 + ((7 + length + 3) & ~3U)));
}

static const uint8_t *request(uint16_t message)
{
    unsigned before = sends;
    assert(!surface_wcn_qmi_step(&router.qmi, &router, 1));
    assert(sends == before + 1 && outgoing[6] == SERVER && outgoing[7] == PORT);
    const uint8_t *qmi = (const uint8_t *)(outgoing + 8);
    assert(qmi[3] == (message & 255U) && qmi[4] == message >> 8);
    return qmi + 7;
}

static void accept(uint16_t message)
{
    const uint8_t result[] = {2, 4, 0, 0, 0, 0, 0};
    from_server(2, message, result, sizeof(result), false);
}

int main(void)
{
    assert(!surface_wcn_qrtr_hello(&router));
    assert(!surface_wcn_qrtr_flush(&router) && outgoing[1] == 2 && outgoing[6] == 0xffffffffU);
    const uint32_t bad[] = {1, 2, ROUTER, 0xfffffffeU, 0, 20, 1, 0xfffffffeU, 2};
    assert(!surface_wcn_qrtr_receive(&router, bad, sizeof(bad)) && router.dropped_bad_packet);
    const uint32_t hello[13] = {1, 2, ROUTER, 0xfffffffeU, 0, 20, 1, 0xfffffffeU, 2};
    assert(!surface_wcn_qrtr_receive(&router, hello, sizeof(hello)));
    assert(!surface_wcn_qrtr_flush(&router) && outgoing[1] == 2 && outgoing[6] == ROUTER);
    unsigned before = sends;
    assert(!surface_wcn_qrtr_receive(&router, hello, sizeof(hello)));
    assert(!surface_wcn_qrtr_flush(&router) && sends == before);
    /* A v2 router may advertise a service on a different node. */
    const uint32_t announce[] = {0x00000403, 20, 0xfffe0000U | ROUTER,
                                 0xfffe0001, 4, 0x45, 0x101, SERVER, PORT};
    assert(!surface_wcn_qrtr_receive(&router, announce, sizeof(announce)));
    assert(router.node == SERVER && router.wlfw_port == PORT);
    request(0x57);
    const uint8_t phy[] = {2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 2};
    from_server(2, 0x57, phy, sizeof(phy), true);
    assert(!surface_wcn_qrtr_flush(&router));
    assert(outgoing[1] == 7 && outgoing[3] == SURFACE_WCN_QMI_PORT && outgoing[6] == SERVER &&
           outgoing[7] == PORT && outgoing[9] == 1 && outgoing[10] == SURFACE_WCN_QMI_PORT);
    request(0x20);
    accept(0x20);
    router.qmi.board_image = board_data;
    router.qmi.board_bytes = sizeof(board_data);
    router.qmi.m3_iova = 0xef200000;
    router.qmi.m3_bytes = 4096;
    const uint8_t *host = request(0x34);
    assert(!memcmp(host + 7, "\x13\x01\x00\x0e", 4));
    accept(0x34);
    const uint8_t large_memory[] = {1, 19, 0, 2,
                                    0, 0, 0x10, 0, 1, 0, 0, 0, 0,
                                    0, 0, 0x90, 0, 1, 0, 0, 0, 0};
    from_server(4, 0x35, large_memory, sizeof(large_memory), false);
    assert(!surface_wcn_qmi_allocate_memory(&router.qmi, &mmu, NULL));
    assert(rollbacks == 1 && mmu.extra_count == 1 && router.qmi.memory_deferred);
    const uint8_t *empty = request(0x36);
    assert(!memcmp(empty, "\x01\x01\x00\x00", 4));
    const uint8_t deferred_result[] = {2, 4, 0, 1, 0, 0, 0};
    from_server(2, 0x36, deferred_result, sizeof(deferred_result), false);
    assert(!router.qmi.memory_requested && !router.qmi.memory_replied);
    const uint8_t memory[] = {1, 28, 0, 3,
                              0, 0, 0x10, 0, 1, 0, 0, 0, 0,
                              0, 0, 0x20, 0, 1, 0, 0, 0, 0,
                              0, 0, 0x02, 0, 2, 0, 0, 0, 0};
    from_server(4, 0x35, memory, sizeof(memory), false);
    assert(!surface_wcn_qmi_allocate_memory(&router.qmi, &mmu, NULL));
    const uint8_t *reply = request(0x36);
    assert(reply[3] == 3 && reply[7] == 0xe6 && reply[14] == 0x10);
    assert(reply[7 + 17] == 0xe6 && reply[6 + 17] == 0x20 && reply[14 + 17] == 0x20);
    /* The unsupported memory region keeps its size and type while
     * reporting a zero DMA address. */
    const uint8_t declined[] = {0, 0, 0, 0, 0, 0, 0, 0,
                                0, 0, 2, 0, 2, 0, 0, 0, 0};
    assert(!memcmp(reply+4+34, declined, sizeof(declined)));
    accept(0x36);
    from_server(4, 0x37, memory, 0, false);
    request(0x24);
    const uint8_t target[] = {2, 4, 0, 0, 0, 0, 0,
                              0x10, 8, 0, 2, 0, 0, 0, 4, 0, 0, 0};
    from_server(2, 0x24, target, sizeof(target), false);
    assert(!surface_wcn_qmi_select_board(&router.qmi, 0x17cb, 0x1107));
    request(0x25);
    accept(0x25);
    request(0x25);
    assert(router.qmi.download_bytes == 768);
    accept(0x25);
    request(0x25);
    assert(router.qmi.download_bytes == 32);
    accept(0x25);
    request(0x3c);
    accept(0x3c);
    from_server(4, 0x38, memory, 0, false);
    router.qmi.ce_prepared = true;
    router.qmi.shadow_count = SURFACE_WCN_CE_RINGS;
    request(0x2f);
    accept(0x2f);
    const uint8_t *config = request(0x23);
    assert(!memcmp(config, "\x10\x03\0WIN", 6));
    accept(0x23);
    request(0x22);
    accept(0x22);
    assert(router.qmi.mode_accepted);
    const uint32_t remove[] = {1, 5, ROUTER, CONTROL, 0, 20, 1, CONTROL,
                               5, 0x45, 0x101, SERVER, PORT};
    assert(surface_wcn_qrtr_receive(&router, remove, sizeof(remove)) == -ECONNRESET);
    puts("PASS: QRTR discovery and credits, QMI memory, calibration, M3 and CE configuration");
}
