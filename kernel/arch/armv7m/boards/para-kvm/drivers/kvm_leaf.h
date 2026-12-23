#ifndef _PARA_KVM_LEAF_H
#define _PARA_KVM_LEAF_H

#include <stdint.h>
#include "uapi/a20/para_kvm.h"

void para_kvm_leaf_early_gpio_init(void);
void para_kvm_leaf_init(void);
void para_kvm_leaf_service_1ms(uint64_t now_ms);
void para_kvm_leaf_sbu_uart_irq(void);
void para_kvm_leaf_target_usb_irq(void);

int para_kvm_register_cluster_sink(void);
int para_kvm_evaluate_scsi_cdb(uint8_t cdb_op, uint8_t *out_sense_key, uint16_t *out_asc);

/* Dual-protocol direct frame handlers for OTGHS CDC-ACM auto-detection:
 *   1) Raw 16-byte PKV1 WebSerial frame -> returns 24-byte PKVT telemetry reply
 *   2) Standard WCH CH9329 (0x57 0xAB) frame -> returns 7..14-byte CH9329 reply */
void para_kvm_note_clx_slip_activity(void);
uint32_t para_kvm_handle_raw_pkv1_frame(const uint8_t frame[PARA_KVM_LEAF_RPC_BYTES],
                                        uint8_t reply_out[PARA_KVM_TELEM_REPLY_BYTES]);
uint32_t para_kvm_handle_ch9329_frame(const uint8_t *frame,
                                      uint32_t frame_len,
                                      uint8_t reply_out[24]);

const a20_para_kvm_telemetry_t *para_kvm_leaf_telemetry(void);

#endif /* _PARA_KVM_LEAF_H */
