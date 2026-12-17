#ifndef _PARA_EC_BOARD_H
#define _PARA_EC_BOARD_H

#include <stdint.h>

uint32_t para_ec_hclk_hz(void);
uint32_t para_ec_pclk1_hz(void);
uint32_t para_ec_pclk2_hz(void);

void para_ec_status_led_init(void);
void para_ec_status_led_set(int on);
void para_ec_status_led_toggle(void);

int para_ec_cluster_boot_identity(uint8_t node_id[16], uint64_t *epoch);
int para_ec_cluster_uart_init(void);
void para_ec_cluster_uart_irq(void);
uint32_t para_ec_cluster_uart_rx_drops(void);

#endif /* _PARA_EC_BOARD_H */
