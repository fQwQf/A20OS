/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef A20_WCN_BIP_H
#define A20_WCN_BIP_H

#include <stddef.h>
#include <stdint.h>

#define WCN_BIP_MMIE_BYTES 18U

struct wcn_bip_key {
    uint64_t ipn;
    uint16_t id;
    uint8_t material[16];
};

/* Two IGTK slots per association. Call from the serialized MLME worker. */
struct wcn_bip {
    struct wcn_bip_key keys[2];
};

/* Parse only authenticated and unwrapped Key Data. 1 found, 0 absent,
 * negative for malformed/truncated IGTK data. */
int wcn_bip_extract(const void *data, size_t bytes, struct wcn_bip_key *key);
void wcn_bip_install(struct wcn_bip *bip, struct wcn_bip_key *key);
void wcn_bip_erase(void *data, size_t bytes);

/* Verify an intact multicast management MPDU (FCS already removed).
 * Return its length without MMIE, or 0 on failure. */
size_t wcn_bip_receive(struct wcn_bip *bip, const void *frame, size_t bytes);

#endif
