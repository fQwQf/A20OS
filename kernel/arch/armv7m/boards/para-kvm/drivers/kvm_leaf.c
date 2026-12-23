#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "board_config.h"
#include "core/string.h"
#include "drivers/at32f405_io.h"
#include "drivers/kvm_leaf.h"
#include "ipc/ipc.h"
#include "mcu/leaf.h"

#define MMIO32(addr)   (*(volatile uint32_t *)(uintptr_t)(addr))
#define CRM_AHBEN1     MMIO32(AT32F405_CRM_BASE + 0x30UL)
#define GPIOB_CFGR     MMIO32(AT32F405_GPIOB_BASE + 0x00UL)
#define GPIOB_IDT      MMIO32(AT32F405_GPIOB_BASE + 0x10UL)
#define GPIOB_SCR      MMIO32(AT32F405_GPIOB_BASE + 0x18UL)

#define PINB_ATX_OPTO  0U /* PB0 -> EL357N-G 3.75 kV photocoupler LED anode */
#define PINB_HD_LOCK   1U /* PB1 <- MS2130 HDMI TMDS clock lock indicator */

#define SBU_RING_BYTES 4096U

typedef struct kvm_iso_cache_slot {
    uint32_t lba_2048;
    uint8_t  valid;
    uint8_t  data[PARA_KVM_ISO_SECTOR_BYTES];
} kvm_iso_cache_slot_t;

static a20_para_kvm_telemetry_t g_kvm;
static kvm_iso_cache_slot_t g_iso_cache[PARA_KVM_SRAM_CACHE_SLOTS];
static uint8_t  g_sbu_ring[SBU_RING_BYTES];
static uint32_t g_sbu_head;

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint16_t crc16_ccitt_step(uint16_t crc, uint8_t b)
{
    crc ^= (uint16_t)((uint16_t)b << 8);
    for (unsigned i = 0; i < 8U; i++)
        crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
    return crc;
}

static uint16_t kvm_crc16_span(const uint8_t *buf, uint32_t len)
{
    uint16_t crc = 0xFFFFU;
    for (uint32_t i = 0U; i < len; i++)
        crc = crc16_ccitt_step(crc, buf[i]);
    return crc;
}

static uint16_t kvm_leaf_cmd_crc16(const uint8_t raw[PARA_KVM_LEAF_RPC_BYTES])
{
    uint16_t crc = 0xFFFFU;
    for (unsigned i = 0; i < 6U; i++)
        crc = crc16_ccitt_step(crc, raw[i]);
    for (unsigned i = 8U; i < PARA_KVM_LEAF_RPC_BYTES; i++)
        crc = crc16_ccitt_step(crc, raw[i]);
    return crc;
}

int para_kvm_evaluate_scsi_cdb(uint8_t cdb_op, uint8_t *out_sense_key, uint16_t *out_asc)
{
    if (a20_para_kvm_scsi_is_write_op(cdb_op)) {
        g_kvm.iso_writes_blocked++;
        g_kvm.last_scsi_sense_key = PARA_KVM_SCSI_SENSE_DATA_PROTECT;
        g_kvm.last_scsi_asc = PARA_KVM_SCSI_ASC_WRITE_PROTECTED;
        if (out_sense_key)
            *out_sense_key = PARA_KVM_SCSI_SENSE_DATA_PROTECT;
        if (out_asc)
            *out_asc = PARA_KVM_SCSI_ASC_WRITE_PROTECTED;
        return -1;
    }

    if (!g_kvm.iso_mounted &&
        (cdb_op == 0x08U || cdb_op == 0x25U || cdb_op == 0x28U ||
         cdb_op == 0x88U || cdb_op == 0xA8U)) {
        g_kvm.last_scsi_sense_key = PARA_KVM_SCSI_SENSE_NOT_READY;
        g_kvm.last_scsi_asc = PARA_KVM_SCSI_ASC_MEDIUM_NOT_PRES;
        if (out_sense_key)
            *out_sense_key = PARA_KVM_SCSI_SENSE_NOT_READY;
        if (out_asc)
            *out_asc = PARA_KVM_SCSI_ASC_MEDIUM_NOT_PRES;
        return -1;
    }

    if (cdb_op == 0x08U || cdb_op == 0x28U || cdb_op == 0x88U || cdb_op == 0xA8U)
        g_kvm.iso_reads_served++;

    g_kvm.last_scsi_sense_key = PARA_KVM_SCSI_SENSE_NONE;
    g_kvm.last_scsi_asc = 0U;
    if (out_sense_key)
        *out_sense_key = PARA_KVM_SCSI_SENSE_NONE;
    if (out_asc)
        *out_asc = 0U;
    return 0;
}

static void kvm_atx_opto_set(int active)
{
    GPIOB_SCR = active ? (1U << PINB_ATX_OPTO) : (1U << (PINB_ATX_OPTO + 16U));
}

void para_kvm_leaf_early_gpio_init(void)
{
    CRM_AHBEN1 |= (1U << 1); /* GPIOB */
    GPIOB_SCR = (1U << (PINB_ATX_OPTO + 16U));
    GPIOB_CFGR = (GPIOB_CFGR & ~((3U << 0) | (3U << 2))) | (1U << 0);
}

void para_kvm_leaf_init(void)
{
    memset(&g_kvm, 0, sizeof(g_kvm));
    memset(g_iso_cache, 0, sizeof(g_iso_cache));
    memset(g_sbu_ring, 0, sizeof(g_sbu_ring));
    g_sbu_head = 0U;

    g_kvm.ro_airgap_enforced = 1U;
    g_kvm.sbu_uart_baud = 115200U;
    g_kvm.active_wire_proto = PARA_KVM_PROTO_AUTO_SENSE;

    at32f405_adc_init();
    (void)at32f405_uart_init(AT32F405_UART_TARGET_SBU, g_kvm.sbu_uart_baud, 1);
    (void)at32f405_otgfs1_init_composite_kvm();

    g_kvm.target_vbus_mv = at32f405_read_target_vbus_mv();
    g_kvm.target_power_s0 = (g_kvm.target_vbus_mv >= 4100U) ? 1U : 0U;
}

void para_kvm_note_clx_slip_activity(void)
{
    g_kvm.active_wire_proto = PARA_KVM_PROTO_CLX_SLIP;
}

void para_kvm_leaf_sbu_uart_irq(void)
{
    uint8_t b;
    while (at32f405_uart_poll_byte(AT32F405_UART_TARGET_SBU, &b) > 0) {
        g_sbu_ring[g_sbu_head % SBU_RING_BYTES] = b;
        g_sbu_head++;
        g_kvm.sbu_uart_rx_bytes++;
    }
}

void para_kvm_leaf_target_usb_irq(void)
{
    uint8_t cdb[16];
    uint32_t tag = 0U;
    while (at32f405_otgfs1_poll_msc_cdb(cdb, &tag) > 0) {
        uint8_t sk = 0U;
        uint16_t asc = 0U;
        int rc = para_kvm_evaluate_scsi_cdb(cdb[0], &sk, &asc);
        (void)at32f405_otgfs1_complete_msc_csw(tag, (rc == 0) ? 0U : 1U, sk, asc);
    }
    g_kvm.kbd_leds = at32f405_otgfs1_poll_kbd_leds();
}

void para_kvm_leaf_service_1ms(uint64_t now_ms)
{
    if (g_kvm.atx_remaining_ms > 0U) {
        g_kvm.atx_remaining_ms--;
        if (g_kvm.atx_remaining_ms == 0U) {
            kvm_atx_opto_set(0);
            g_kvm.atx_active_pulse = (uint8_t)PARA_KVM_ATX_NONE;
            g_kvm.atx_pulses_completed++;
        }
    }

    if ((now_ms % 10ULL) == 0ULL) {
        g_kvm.target_vbus_mv = at32f405_read_target_vbus_mv();
        g_kvm.target_power_s0 = (g_kvm.target_vbus_mv >= 4100U) ? 1U : 0U;
        g_kvm.hdmi_signal_locked = (GPIOB_IDT & (1U << PINB_HD_LOCK)) ? 1U : 0U;
        g_kvm.kbd_leds = at32f405_otgfs1_poll_kbd_leds();
    }
}

static uint32_t para_kvm_exec_pkv1_buf(const uint8_t *buf, uint32_t len)
{
    if (!buf || len != PARA_KVM_LEAF_RPC_BYTES)
        return A20_ERR_INVALID_ARGUMENT;
    if (rd_le32(buf) != PARA_KVM_LEAF_RPC_MAGIC)
        return A20_ERR_INVALID_ARGUMENT;
    if (rd_le16(buf + 6U) != kvm_leaf_cmd_crc16(buf)) {
        g_kvm.proto_crc_errors++;
        return A20_ERR_INVALID_ARGUMENT;
    }

    uint8_t op = buf[4];
    uint8_t arg8 = buf[5];
    uint32_t arg32_0 = rd_le32(buf + 8U);

    switch (op) {
    case PARA_KVM_OP_NOP_PING:
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_KBD_BOOT_REPORT:
        g_kvm.kbd_modifiers = arg8;
        for (unsigned i = 0; i < 6U; i++)
            g_kvm.kbd_keys[i] = buf[8U + i];
        (void)at32f405_otgfs1_submit_kbd_boot_report(g_kvm.kbd_modifiers, g_kvm.kbd_keys);
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_MOUSE_REPORT: {
        int16_t mx = (int16_t)rd_le16(buf + 8U);
        int16_t my = (int16_t)rd_le16(buf + 10U);
        int8_t wheel = (int8_t)buf[12];
        int abs_mode = (buf[13] != 0U) ? 1 : 0;
        (void)at32f405_otgfs1_submit_mouse_report(arg8, mx, my, wheel, abs_mode);
        g_kvm.pkv1_frames_ok++;
        return 0U;
    }

    case PARA_KVM_OP_HID_RELEASE_ALL:
        g_kvm.kbd_modifiers = 0U;
        memset(g_kvm.kbd_keys, 0, sizeof(g_kvm.kbd_keys));
        (void)at32f405_otgfs1_submit_kbd_boot_report(0U, g_kvm.kbd_keys);
        (void)at32f405_otgfs1_submit_mouse_report(0U, 0, 0, 0, 0);
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_SET_RO_AIRGAP:
        g_kvm.ro_airgap_enforced = 1U;
        if (arg8 == 0U)
            return A20_ERR_ACCESS;
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_MOUNT_VIRTUAL_ISO:
        g_kvm.iso_total_lbas = arg32_0;
        g_kvm.iso_mounted = (arg32_0 > 0U) ? 1U : 0U;
        g_kvm.ro_airgap_enforced = 1U;
        for (unsigned i = 0; i < PARA_KVM_SRAM_CACHE_SLOTS; i++)
            g_iso_cache[i].valid = 0U;
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_ATX_OPTO_PULSE:
        if (arg32_0 != PARA_KVM_ATX_GUARD_TOKEN)
            return A20_ERR_ACCESS;
        if (arg8 == (uint8_t)PARA_KVM_ATX_POWER_SHORT_250MS ||
            arg8 == (uint8_t)PARA_KVM_ATX_RESET_PULSE_250MS) {
            g_kvm.atx_active_pulse = arg8;
            g_kvm.atx_remaining_ms = 250U;
            kvm_atx_opto_set(1);
            g_kvm.pkv1_frames_ok++;
            return 0U;
        }
        if (arg8 == (uint8_t)PARA_KVM_ATX_POWER_FORCE_4500MS) {
            g_kvm.atx_active_pulse = arg8;
            g_kvm.atx_remaining_ms = 4500U;
            kvm_atx_opto_set(1);
            g_kvm.pkv1_frames_ok++;
            return 0U;
        }
        return A20_ERR_INVALID_ARGUMENT;

    case PARA_KVM_OP_SET_SBU_UART_BAUD:
        if (arg32_0 < 9600U || arg32_0 > 1500000U)
            return A20_ERR_INVALID_ARGUMENT;
        g_kvm.sbu_uart_baud = arg32_0;
        (void)at32f405_uart_init(AT32F405_UART_TARGET_SBU, arg32_0, 1);
        g_kvm.pkv1_frames_ok++;
        return 0U;

    case PARA_KVM_OP_SCSI_TEST_CDB:
        g_kvm.pkv1_frames_ok++;
        return (para_kvm_evaluate_scsi_cdb(arg8, NULL, NULL) == 0)
                   ? 0U : A20_ERR_ACCESS;

    default:
        return A20_ERR_INVALID_ARGUMENT;
    }
}

static uint32_t para_kvm_cluster_sink_rx(void *ctx, const uint8_t *buf, uint32_t len)
{
    (void)ctx;
    g_kvm.active_wire_proto = PARA_KVM_PROTO_CLX_SLIP;
    return para_kvm_exec_pkv1_buf(buf, len);
}

uint32_t para_kvm_handle_raw_pkv1_frame(const uint8_t frame[PARA_KVM_LEAF_RPC_BYTES],
                                        uint8_t reply_out[PARA_KVM_TELEM_REPLY_BYTES])
{
    g_kvm.active_wire_proto = PARA_KVM_PROTO_PKV1_RAW;
    uint32_t rc = para_kvm_exec_pkv1_buf(frame, PARA_KVM_LEAF_RPC_BYTES);

    memset(reply_out, 0, PARA_KVM_TELEM_REPLY_BYTES);
    wr_le32(reply_out + 0U, PARA_KVM_TELEM_REPLY_MAGIC);
    reply_out[4] = frame[4];
    reply_out[5] = (rc == 0U) ? 0U : 1U;
    reply_out[6] = g_kvm.active_wire_proto;
    reply_out[7] = (uint8_t)((g_kvm.target_power_s0 ? 1U : 0U) |
                             (g_kvm.hdmi_signal_locked ? 2U : 0U) |
                             (g_kvm.ro_airgap_enforced ? 4U : 0U) |
                             (g_kvm.iso_mounted ? 8U : 0U));
    wr_le16(reply_out + 8U, (uint16_t)(g_kvm.target_vbus_mv > 65535U ? 65535U : g_kvm.target_vbus_mv));
    reply_out[10] = g_kvm.kbd_leds;
    reply_out[11] = g_kvm.last_scsi_sense_key;
    wr_le32(reply_out + 12U, g_kvm.pkv1_frames_ok);
    wr_le32(reply_out + 16U, g_kvm.ch9329_frames_ok);
    wr_le16(reply_out + 20U, (uint16_t)(g_kvm.atx_pulses_completed & 0xFFFFU));
    wr_le16(reply_out + 22U, kvm_crc16_span(reply_out, 22U));
    return PARA_KVM_TELEM_REPLY_BYTES;
}

static uint32_t ch9329_pack_status(uint8_t addr, uint8_t rsp_cmd, uint8_t status, uint8_t out[24])
{
    out[0] = PARA_KVM_CH9329_HDR0;
    out[1] = PARA_KVM_CH9329_HDR1;
    out[2] = addr;
    out[3] = rsp_cmd;
    out[4] = 1U;
    out[5] = status;
    out[6] = a20_para_kvm_ch9329_sum(out, 6U);
    return 7U;
}

uint32_t para_kvm_handle_ch9329_frame(const uint8_t *frame,
                                      uint32_t frame_len,
                                      uint8_t reply_out[24])
{
    if (!frame || frame_len < 6U || frame[0] != PARA_KVM_CH9329_HDR0 || frame[1] != PARA_KVM_CH9329_HDR1)
        return 0U;

    uint8_t addr = frame[2];
    uint8_t cmd  = frame[3];
    uint8_t dlen = frame[4];
    if ((uint32_t)dlen + 6U != frame_len || dlen > PARA_KVM_CH9329_MAX_DATA)
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_PARA, reply_out);

    uint8_t expected_sum = a20_para_kvm_ch9329_sum(frame, 5U + (size_t)dlen);
    if (frame[5U + dlen] != expected_sum) {
        g_kvm.proto_crc_errors++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_CHECKSUM, reply_out);
    }

    g_kvm.active_wire_proto = PARA_KVM_PROTO_CH9329;
    const uint8_t *data = frame + 5U;

    switch (cmd) {
    case PARA_KVM_CH9329_CMD_GET_INFO:
        reply_out[0]  = PARA_KVM_CH9329_HDR0;
        reply_out[1]  = PARA_KVM_CH9329_HDR1;
        reply_out[2]  = addr;
        reply_out[3]  = (uint8_t)(cmd | 0x80U);
        reply_out[4]  = 8U;
        reply_out[5]  = PARA_KVM_CH9329_VER_V11;
        reply_out[6]  = PARA_KVM_CH9329_USB_CONNECTED;
        reply_out[7]  = g_kvm.kbd_leds;
        reply_out[8]  = 0U;
        reply_out[9]  = 0U;
        reply_out[10] = 0U;
        reply_out[11] = 0U;
        reply_out[12] = 0U;
        reply_out[13] = a20_para_kvm_ch9329_sum(reply_out, 13U);
        g_kvm.ch9329_frames_ok++;
        return 14U;

    case PARA_KVM_CH9329_CMD_SEND_KB_GENERAL:
        if (dlen != 8U)
            return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_PARA, reply_out);
        g_kvm.kbd_modifiers = data[0];
        for (unsigned i = 0U; i < 6U; i++)
            g_kvm.kbd_keys[i] = data[2U + i];
        (void)at32f405_otgfs1_submit_kbd_boot_report(g_kvm.kbd_modifiers, g_kvm.kbd_keys);
        g_kvm.ch9329_frames_ok++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0x80U), PARA_KVM_CH9329_ACK_OK, reply_out);

    case PARA_KVM_CH9329_CMD_SEND_KB_MEDIA:
        g_kvm.ch9329_frames_ok++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0x80U), PARA_KVM_CH9329_ACK_OK, reply_out);

    case PARA_KVM_CH9329_CMD_SEND_MS_ABS: {
        if (dlen != 7U)
            return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_PARA, reply_out);
        int16_t ax = (int16_t)(rd_le16(data + 2U) & 0x0FFFU);
        int16_t ay = (int16_t)(rd_le16(data + 4U) & 0x0FFFU);
        int8_t wheel = (int8_t)data[6];
        (void)at32f405_otgfs1_submit_mouse_report(data[1], ax, ay, wheel, 1);
        g_kvm.ch9329_frames_ok++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0x80U), PARA_KVM_CH9329_ACK_OK, reply_out);
    }

    case PARA_KVM_CH9329_CMD_SEND_MS_REL: {
        if (dlen != 5U)
            return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_PARA, reply_out);
        int16_t dx = (int16_t)(int8_t)data[2];
        int16_t dy = (int16_t)(int8_t)data[3];
        int8_t wheel = (int8_t)data[4];
        (void)at32f405_otgfs1_submit_mouse_report(data[1], dx, dy, wheel, 0);
        g_kvm.ch9329_frames_ok++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0x80U), PARA_KVM_CH9329_ACK_OK, reply_out);
    }

    case PARA_KVM_CH9329_CMD_SER_SYNC_RESET:
        g_kvm.kbd_modifiers = 0U;
        memset(g_kvm.kbd_keys, 0, sizeof(g_kvm.kbd_keys));
        (void)at32f405_otgfs1_submit_kbd_boot_report(0U, g_kvm.kbd_keys);
        (void)at32f405_otgfs1_submit_mouse_report(0U, 0, 0, 0, 0);
        g_kvm.ch9329_frames_ok++;
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0x80U), PARA_KVM_CH9329_ACK_OK, reply_out);

    default:
        return ch9329_pack_status(addr, (uint8_t)(cmd | 0xC0U), PARA_KVM_CH9329_ERR_OPERATE, reply_out);
    }
}

int para_kvm_register_cluster_sink(void)
{
    return a20_mcu_leaf_set_sink(PARA_KVM_SVC_CTRL,
                                 (uint32_t)(sizeof(PARA_KVM_SVC_CTRL) - 1U),
                                 para_kvm_cluster_sink_rx, NULL);
}

const a20_para_kvm_telemetry_t *para_kvm_leaf_telemetry(void)
{
    return &g_kvm;
}

#endif /* CONFIG_BOARD_PARA_KVM */
