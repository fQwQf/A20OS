#ifndef A20_SURFACE_WCN_QMI_H
#define A20_SURFACE_WCN_QMI_H
#include "core/types.h"

#define SURFACE_WCN_QMI_PORT 0x4000U
#define SURFACE_WCN_QMI_SEGMENTS 52U
#define SURFACE_WCN_QMI_SHADOW_MAX 60U

struct surface_wcn_qrtr;
struct surface_pcie_smmu;
struct device;
struct surface_wcn_qmi_mem {
    uint32_t size, type, iova;
    unsigned configurations;
    struct {
        uint64_t offset;
        uint32_t size;
        bool secure;
    } config[2];
};

struct surface_wcn_qmi {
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
    uint32_t shadow[SURFACE_WCN_QMI_SHADOW_MAX];
    bool sent, registered, memory_requested, memory_allocating, memory_allocated, memory_replied;
    bool memory_deferred;
    unsigned memory_count;
    struct surface_wcn_qmi_mem memory[SURFACE_WCN_QMI_SEGMENTS];
};

/* All functions run on the radio's single serialized workqueue. */
void surface_wcn_qmi_reset(struct surface_wcn_qmi *qmi);
int surface_wcn_qmi_step(struct surface_wcn_qmi *qmi, struct surface_wcn_qrtr *router,
                          uint64_t now_ms);
int surface_wcn_qmi_receive(struct surface_wcn_qmi *qmi, const void *payload, size_t bytes);
int surface_wcn_qmi_allocate_memory(struct surface_wcn_qmi *qmi,
                                    struct surface_pcie_smmu *smmu, struct device *dev);
int surface_wcn_qmi_select_board(struct surface_wcn_qmi *qmi, unsigned subvendor, unsigned subdevice);
#endif
