#ifndef _PARA_KVM_BOARD_H
#define _PARA_KVM_BOARD_H

#include <stdint.h>

uint32_t para_kvm_hclk_hz(void);
uint32_t para_kvm_pclk1_hz(void);
uint32_t para_kvm_pclk2_hz(void);

void para_kvm_status_led_init(void);
void para_kvm_status_led_set(int on);
void para_kvm_status_led_toggle(void);

int para_kvm_cluster_boot_identity(uint8_t node_id[16], uint64_t *epoch);
int para_kvm_cluster_usb_hs_init(void);
void para_kvm_cluster_usb_hs_irq(void);
uint32_t para_kvm_cluster_usb_hs_rx_drops(void);

#endif /* _PARA_KVM_BOARD_H */
