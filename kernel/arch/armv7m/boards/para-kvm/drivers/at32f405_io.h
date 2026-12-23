#ifndef _PARA_KVM_AT32F405_IO_H
#define _PARA_KVM_AT32F405_IO_H

#include <stdint.h>

typedef enum at32f405_uart_port {
    AT32F405_UART_CONSOLE1 = 0, /* USART1 (PA9/PA10) 115200 debug console */
    AT32F405_UART_TARGET_SBU = 1, /* USART2 (PA2/PA3) J_HID_OUT SBU1/SBU2 target panic capture */
} at32f405_uart_port_t;

typedef struct at32f405_uart_info {
    uint32_t clock_hz;
    uint32_t requested_baud;
    uint32_t actual_baud;
    uint32_t divider;
    uint32_t error_count;
} at32f405_uart_info_t;

int at32f405_uart_init(at32f405_uart_port_t port, uint32_t baud, int enable_rx_irq);
int at32f405_uart_send_byte(at32f405_uart_port_t port, uint8_t byte, uint32_t spin_limit);
int at32f405_uart_poll_byte(at32f405_uart_port_t port, uint8_t *out);
int at32f405_uart_wait_tx_complete(at32f405_uart_port_t port, uint32_t spin_limit);
const at32f405_uart_info_t *at32f405_uart_get_info(at32f405_uart_port_t port);

/* OTGHS (0x40040000, integrated 480 Mbps High-Speed PHY -> J_CONSOLE D+/D-) */
int at32f405_otghs_init(void);
int at32f405_otghs_send_byte(uint8_t byte, uint32_t spin_limit);
int at32f405_otghs_poll_byte(uint8_t *out);

/* OTGFS1 (0x50000000, integrated 12 Mbps Full-Speed PHY -> J_HID_OUT Target Server) */
int at32f405_otgfs1_init_composite_kvm(void);
int at32f405_otgfs1_submit_kbd_boot_report(uint8_t modifiers, const uint8_t keys[6]);
int at32f405_otgfs1_submit_mouse_report(uint8_t buttons, int16_t x, int16_t y, int8_t wheel, int absolute_mode);
uint8_t at32f405_otgfs1_poll_kbd_leds(void);
int at32f405_otgfs1_poll_msc_cdb(uint8_t cdb_out[16], uint32_t *tag_out);
int at32f405_otgfs1_complete_msc_csw(uint32_t tag, uint8_t csw_status, uint8_t sense_key, uint16_t asc);

/* ADC1_IN0 (PA0): Isolated 100k/47k TGT_VBUS target server S0/S5 voltage sense (in mV) */
void at32f405_adc_init(void);
uint32_t at32f405_read_target_vbus_mv(void);

#endif /* _PARA_KVM_AT32F405_IO_H */
