/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_CC_H
#define A20_SURFACE_WCN_CC_H
#include "core/types.h"
/* Linux default memory profile: four TX descriptor pools, then RX. */
#define SURFACE_WCN_CC_TX_COUNT (4U * 32768U)
#define SURFACE_WCN_CC_RX_COUNT 12288U
#define SURFACE_WCN_CC_COUNT (SURFACE_WCN_CC_TX_COUNT + SURFACE_WCN_CC_RX_COUNT)
#define SURFACE_WCN_CC_PAGES (SURFACE_WCN_CC_COUNT / 512U)
struct device;
struct surface_wcn_pcie;
struct surface_wcn_qmi;
struct surface_wcn_cc {
    struct surface_wcn_pcie *port;
    uint32_t spt_iova;
    bool prepared, enabled, failed;
};
/* All backing belongs to the PCIe SMMU domain until endpoint shutdown.
 * All operations run on the serialized radio workqueue. */
int surface_wcn_cc_prepare(struct surface_wcn_cc *, struct surface_wcn_pcie *,
                            struct device *, const struct surface_wcn_qmi *);
int surface_wcn_cc_enable(struct surface_wcn_cc *);
/* Publish a descriptor token before publishing its RX/TX ring entry. The
 * host keeps generation and in-flight ownership outside device DMA memory. */
int surface_wcn_cc_set(struct surface_wcn_cc *, unsigned cookie, unsigned generation);
/* Validates encoding/range/type only. Caller must also match generation
 * and in-flight state before accepting the device's completion. */
int surface_wcn_cc_decode(const struct surface_wcn_cc *, uint64_t token, bool receive,
                           unsigned *cookie, unsigned *generation);
#endif
