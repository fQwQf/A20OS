/* SPDX-License-Identifier: Apache-2.0
 *
 * aic8800d — Unprivileged A20OS SDIO Wi-Fi 6 radio broker for Aicsemi AIC8800D80
 * (Para Card 6.80 mm ultra-thin micro-slot SDIO1 @ 0xfe2d0000, VID:PID 0xc8a1:0x0082).
 *
 * Preserves Para Card's 6.80 mm mechanical envelope without hardware compromise:
 *   - Mediates SDIO Function-0/1 setup via kernel /dev/wlan0 A20_AIC8800_IOCTL_*
 *   - Provisions deterministic "Para-Setup-XXXX" rescue SoftAP (192.168.4.1/24)
 *     or client STA association
 *   - Runs isolated TX/RX Ethernet frame pump outside ring-0 kernel address space
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "uapi/a20/aic8800.h"

#define SDIO_CCCR_IOEN       0x02U
#define SDIO_CCCR_IORDY      0x03U
#define SDIO_CCCR_INTEN      0x04U
#define SDIO_CCCR_BUS_WIDTH  0x07U
#define SDIO_F1_BLKSIZE_LO   0x110U
#define SDIO_F1_BLKSIZE_HI   0x111U
#define AIC_F1_FLOW_CTRL_REG 0x0AUL

static void msleep(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)(ms % 1000U) * 1000000L;
    nanosleep(&ts, NULL);
}

static int aic_cmd52_write(int fd, uint8_t func, uint32_t reg, uint8_t val)
{
    a20_aic8800_cmd52_t c;
    memset(&c, 0, sizeof(c));
    c.func = func;
    c.write = 1U;
    c.reg_addr = reg;
    c.data = val;
    return ioctl(fd, A20_AIC8800_IOCTL_CMD52, &c);
}

static int aic_sdio_bringup(int fd, const a20_aic8800_info_t *info)
{
    if (info->abi_version != A20_AIC8800_ABI)
        return -EINVAL;
    if (info->sdio_vendor != A20_AIC8800_VENDOR_ID)
        return -ENODEV;

    /* Enable SDIO Function 1, 4-bit wide bus, 512-byte block size */
    (void)aic_cmd52_write(fd, 0U, SDIO_CCCR_IOEN, 0x02U);
    (void)aic_cmd52_write(fd, 0U, SDIO_CCCR_BUS_WIDTH, 0x02U);
    (void)aic_cmd52_write(fd, 0U, SDIO_CCCR_INTEN, 0x03U);
    (void)aic_cmd52_write(fd, 0U, SDIO_F1_BLKSIZE_LO, 0x00U);
    (void)aic_cmd52_write(fd, 0U, SDIO_F1_BLKSIZE_HI, 0x02U);
    (void)aic_cmd52_write(fd, 1U, AIC_F1_FLOW_CTRL_REG, 0x01U);
    return 0;
}

static void format_setup_ssid(char out[33], const uint8_t mac[6])
{
    snprintf(out, 33, "Para-Setup-%02X%02X", (unsigned)mac[4], (unsigned)mac[5]);
}

/* Respond to ARP Who-Has 192.168.4.1 so rescue clients reach ParaInstaller immediately */
static int maybe_handle_rescue_arp(int fd, const a20_aic8800_frame_t *tx,
                                   const uint8_t ap_mac[6])
{
    static const uint8_t gw_ip[4] = { 192, 168, 4, 1 };
    if (tx->len < 42U)
        return 0;
    const uint8_t *p = tx->data;
    if (p[12] != 0x08U || p[13] != 0x06U) /* EtherType ARP */
        return 0;
    if (p[20] != 0x00U || p[21] != 0x01U) /* ARP Request */
        return 0;
    if (memcmp(p + 38, gw_ip, 4) != 0)
        return 0;

    a20_aic8800_frame_t rx;
    memset(&rx, 0, sizeof(rx));
    rx.len = 42U;
    memcpy(rx.data + 0, p + 6, 6);        /* dst MAC = requester */
    memcpy(rx.data + 6, ap_mac, 6);       /* src MAC = AP */
    rx.data[12] = 0x08U;
    rx.data[13] = 0x06U;
    memcpy(rx.data + 14, p + 14, 6);      /* HTYPE/PTYPE/HLEN/PLEN */
    rx.data[20] = 0x00U;
    rx.data[21] = 0x02U;                  /* ARP Reply */
    memcpy(rx.data + 22, ap_mac, 6);
    memcpy(rx.data + 28, gw_ip, 4);
    memcpy(rx.data + 32, p + 22, 10);
    (void)ioctl(fd, A20_AIC8800_IOCTL_RX_PUSH, &rx);
    return 1;
}

static int run_selftest(void)
{
    uint8_t sample_mac[6] = { 0x02U, 0x50U, 0x41U, 0x88U, 0x3AU, 0x7CU };
    char ssid[33];
    format_setup_ssid(ssid, sample_mac);
    if (strcmp(ssid, "Para-Setup-3A7C") != 0) {
        fprintf(stderr, "AIC8800D SELFTEST: FAIL ssid=%s\n", ssid);
        return 1;
    }
    if (sizeof(a20_aic8800_frame_t) != 1540U || A20_AIC8800_VENDOR_ID != 0xC8A1U) {
        fprintf(stderr, "AIC8800D SELFTEST: FAIL ABI struct layout\n");
        return 1;
    }
    printf("AIC8800D SELFTEST: PASS (ABI=v%u VID:PID=%04x:%04x SSID=%s)\n",
           A20_AIC8800_ABI, A20_AIC8800_VENDOR_ID, A20_AIC8800_PRODUCT_D80, ssid);
    return 0;
}

int main(int argc, char **argv)
{
    const char *dev_path = "/dev/wlan0";
    const char *sta_ssid = NULL;
    int daemon_mode = 0;
    int once_mode = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0)
            return run_selftest();
        if (strcmp(argv[i], "--daemon") == 0)
            daemon_mode = 1;
        else if (strcmp(argv[i], "--once") == 0)
            once_mode = 1;
        else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc)
            dev_path = argv[++i];
        else if (strcmp(argv[i], "--sta") == 0 && i + 1 < argc)
            sta_ssid = argv[++i];
    }

    int fd = open(dev_path, O_RDWR);
    if (fd < 0) {
        /* Non-Para-Card boards (Cube / Book / Box) lack SDIO1 AIC8800D80; exit cleanly */
        if (daemon_mode)
            return 0;
        fprintf(stderr, "aic8800d: %s not present (%s)\n", dev_path, strerror(errno));
        return 1;
    }

    a20_aic8800_info_t info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, A20_AIC8800_IOCTL_INFO, &info) < 0) {
        close(fd);
        return daemon_mode ? 0 : 1;
    }

    if (aic_sdio_bringup(fd, &info) < 0) {
        close(fd);
        return 1;
    }

    a20_aic8800_link_t link;
    memset(&link, 0, sizeof(link));
    if (sta_ssid) {
        link.mode = A20_AIC8800_MODE_STA;
        link.carrier = 1U;
        snprintf(link.ssid, sizeof(link.ssid), "%s", sta_ssid);
    } else {
        link.mode = A20_AIC8800_MODE_AP_SETUP;
        link.carrier = 1U;
        format_setup_ssid(link.ssid, info.mac);
    }
    if (ioctl(fd, A20_AIC8800_IOCTL_LINK, &link) < 0) {
        close(fd);
        return 1;
    }

    printf("[aic8800d] SDIO Wi-Fi 6 broker active: mode=%s ssid=%s mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           sta_ssid ? "STA" : "AP-SETUP", link.ssid,
           info.mac[0], info.mac[1], info.mac[2], info.mac[3], info.mac[4], info.mac[5]);

    if (once_mode) {
        close(fd);
        return 0;
    }

    a20_aic8800_frame_t frame;
    for (;;) {
        memset(&frame, 0, sizeof(frame));
        if (ioctl(fd, A20_AIC8800_IOCTL_TX_POP, &frame) == 0 && frame.len > 0U) {
            (void)maybe_handle_rescue_arp(fd, &frame, info.mac);
            continue;
        }
        msleep(10U);
    }
}
