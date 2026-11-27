/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_CC_H
#define A20_WCN7850_CC_H
#include "core/types.h"
/* Linux default memory profile: four TX descriptor pools, then RX. */
#define WCN7850_CC_TX_COUNT (4U * 32768U)
#define WCN7850_CC_RX_COUNT 12288U
#define WCN7850_CC_COUNT (WCN7850_CC_TX_COUNT + WCN7850_CC_RX_COUNT)
#define WCN7850_CC_PAGES (WCN7850_CC_COUNT / 512U)
struct device;
struct wcn7850_bus;
struct wcn7850_qmi;
struct wcn7850_cc {
    struct wcn7850_bus *port;
    uint32_t spt_iova;
    bool prepared, enabled, failed;
};
/* All backing belongs to the PCIe SMMU domain until endpoint shutdown.
 * All operations run on the serialized radio workqueue. */
int wcn7850_cc_prepare(struct wcn7850_cc *, struct wcn7850_bus *,
                            struct device *, const struct wcn7850_qmi *);
int wcn7850_cc_enable(struct wcn7850_cc *);
/* Publish a descriptor token before publishing its RX/TX ring entry. The
 * host keeps generation and in-flight ownership outside device DMA memory. */
int wcn7850_cc_set(struct wcn7850_cc *, unsigned cookie, unsigned generation);
/* Validates encoding/range/type only. Caller must also match generation
 * and in-flight state before accepting the device's completion. */
int wcn7850_cc_decode(const struct wcn7850_cc *, uint64_t token, bool receive,
                           unsigned *cookie, unsigned *generation);
#endif
