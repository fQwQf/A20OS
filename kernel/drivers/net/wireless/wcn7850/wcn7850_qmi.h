#ifndef A20_WCN7850_QMI_H
#define A20_WCN7850_QMI_H
#include "core/types.h"

#define WCN7850_QMI_PORT 0x4000U
#define WCN7850_QMI_SEGMENTS 52U
#define WCN7850_QMI_SHADOW_MAX 60U

struct wcn7850_qrtr;
struct wcn7850_dma;
struct device;
struct wcn7850_qmi_mem {
    uint32_t size, type, iova;
    unsigned configurations;
    struct {
        uint64_t offset;
        uint32_t size;
        bool secure;
    } config[2];
};

struct wcn7850_qmi {
    uint64_t sent_at_ms;
    uint16_t sequence, transaction, request;
    unsigned phase, radios;
    uint32_t board_id;
    uint32_t chip_id, chip_family, soc_id;
    struct {uint64_t start, size;} devmem[4];
    bool devmem_valid;
    const void *board_image;
    size_t board_bytes;
    uint32_t m3_iova, m3_bytes;
    bool host_accepted, memory_ready, target_ready;
    const uint8_t *board, *regdb;
    size_t board_length, regdb_length, download_offset;
    unsigned download_kind, download_segment, download_bytes;
    bool m3_accepted, firmware_ready;
    bool ce_prepared, ini_accepted, config_accepted, mode_accepted;
    unsigned shadow_count;
    uint32_t shadow[WCN7850_QMI_SHADOW_MAX];
    bool sent, registered, memory_requested, memory_allocating, memory_allocated, memory_replied;
    bool memory_deferred;
    unsigned memory_count;
    struct wcn7850_qmi_mem memory[WCN7850_QMI_SEGMENTS];
};

/* All functions run on the radio's single serialized workqueue. */
void wcn7850_qmi_reset(struct wcn7850_qmi *qmi);
int wcn7850_qmi_step(struct wcn7850_qmi *qmi, struct wcn7850_qrtr *router,
                          uint64_t now_ms);
int wcn7850_qmi_receive(struct wcn7850_qmi *qmi, const void *payload, size_t bytes);
int wcn7850_qmi_allocate_memory(struct wcn7850_qmi *qmi,
                                    struct wcn7850_dma *smmu, struct device *dev);
int wcn7850_qmi_select_board(struct wcn7850_qmi *qmi, unsigned subvendor, unsigned subdevice);
#endif
