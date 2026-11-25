#include "surface_workers.h"
#include "surface_wcn_resources.h"
/* WCN7850 firmware and station transport for Romulus13. Resources come from the
 * Qualcomm GCC driver and the hamoa/Romulus Linux device trees. */
#include "core/errno.h"
#include "drvmod/drvmod.h"
#include "core/bootargs.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/core/firmware.h"
#include "drivers/core/protocol.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "mm/slab.h"
#include "board_boot.h"
#include "surface_wcn.h"
#include "surface_wcn_mhi.h"
#include "surface_wcn_qrtr.h"
#include "surface_wcn_pcie.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_wmi.h"
#include "surface_wcn_cc.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_htt.h"
#include "surface_wcn_rx.h"
#include "surface_wcn_tx.h"
#include "surface_wcn_service.h"
#include "surface_wcn_reo.h"
#include "surface_wcn_platform.h"

#ifdef CONFIG_SURFACE_DRIVERS

#define GPIO_IN 1U
#define GPIO_OUT BIT(1)
#define GPIO_OE BIT(9)
#define GPIO_MODE_MASK 0x3ffU /* mux, bias, drive, output-enable */
#define GCC_CLK_OFF BIT(31)
#define GCC_GDSC_POWER_UP BIT(16)
#define PCIE_LINK_UP BIT(4)
#define PCIE_LINK_TRAINING BIT(29)
#define GENI_UART_PROTOCOL 2U
#define PCIE4_ROOT_ID 0x011117cbU
#define SMMUV3_ENABLED BIT(0)
#define SMMUV3_GBPA_ABORT BIT(20)
#define SMMUV3_GBPA_UPDATE BIT(31)

struct wcn_probe_state {
    device_t *dev;
    volatile uint8_t *base[ARRAY_SIZE(wcn_resources)];
};

struct wcn_gpio {
    volatile uint8_t *base;
    uint32_t ctl, io;
    bool changed;
};

struct surface_wcn_state {
    struct surface_wcn_pcie port;
    struct surface_wcn_platform platform;
    struct driver_workqueue *queue;
    struct driver_work *work;
    struct wcn_gpio rail, wlan, perst;
    volatile uint8_t *bt;
    device_t *dev;
    struct surface_wcn_qrtr qrtr;
    struct surface_wcn_ce ce;
    struct surface_wcn_htc htc;
    struct surface_wcn_wmi wmi;
    struct surface_wcn_cc cc;
    struct surface_wcn_dp dp;
    struct surface_wcn_htt htt;
    struct surface_wcn_rx rx;
    struct surface_wcn_tx tx;
    struct surface_wcn_reo reo;
    bool booted, closing, restarting;
    unsigned recovery_attempts;
    uint64_t service_deadline;
    struct driver_firmware *amss_image, *m3_image, *board_image, *phy_image;
};


static volatile uint8_t *map_region(struct wcn_probe_state *probe, enum wcn_region region)
{
    if (!probe->base[region]) {
        void *address;
        const resource_t *res = &wcn_resources[region];
        int rc = device_map_resource_exclusive(probe->dev, res, &address);
        if (rc)
            kwarn("[SURFACE-WCN] Cannot map %s at 0x%lx (%d)\n",
                  res->name, (unsigned long)res->start, rc);
        else
            probe->base[region] = address;
    }
    return probe->base[region];
}

static int read_register(struct wcn_probe_state *probe, enum wcn_register id, uint32_t *value)
{
    const typeof(*wcn_registers) *reg = &wcn_registers[id];
    volatile uint8_t *base = map_region(probe, reg->region);
    if (!base)
        return -ENXIO;
    int rc = surface_wcn_try_read32(base + reg->offset, value);
    if (!rc && *value == 0xffffffffU)
        return -EIO;
    return rc;
}

static bool pcie_dma_blocked(struct wcn_probe_state *probe, unsigned bus)
{
    uint32_t id0, id1, cr0, gbpa, strtab;
    if (read_register(probe, PCIE_SMMU_IDR0, &id0) ||
        read_register(probe, PCIE_SMMU_IDR1, &id1) ||
        read_register(probe, PCIE_SMMU_CR0ACK, &cr0) ||
        read_register(probe, PCIE_SMMU_GBPA, &gbpa) ||
        read_register(probe, PCIE_SMMU_STRTAB_CFG, &strtab)) {
        kinfo("[SURFACE-WCN] PCIe SMMUv3 registers unavailable\n");
        return false;
    }
    /* The live Romulus device tree gives PCIe4 an iommu-map base of
     * 0x40000. The WLAN requester is function 0, device 0 on this bus. */
    unsigned sid = 0x40000U + (bus << 8);
    kinfo("[SURFACE-WCN] PCIe SMMUv3 SID=0x%x IDR0=0x%x IDR1=0x%x CR0ACK=0x%x GBPA=0x%x STRTAB_CFG=0x%x\n",
          sid, id0, id1, cr0, gbpa, strtab);
    /* Before reviving a dropped link, ensure a previously armed endpoint
     * cannot resume DMA from stale firmware configuration. */
    return !(cr0 & SMMUV3_ENABLED) &&
           (gbpa & (SMMUV3_GBPA_UPDATE | SMMUV3_GBPA_ABORT)) == SMMUV3_GBPA_ABORT;
}

static bool pcie_controller_ready(struct wcn_probe_state *probe)
{
    uint32_t reset, power, ahb;
    if (read_register(probe, PCIE_RESET, &reset) ||
        read_register(probe, PCIE_POWER, &power) ||
        read_register(probe, PCIE_CFG_AHB, &ahb)) {
        kinfo("[SURFACE-WCN] PCIe4 power/clock status unavailable\n");
        return false;
    }
    if ((reset & 1U) || !(power & GCC_GDSC_POWER_UP) || (ahb & GCC_CLK_OFF)) {
        kinfo("[SURFACE-WCN] PCIe4 inactive: BCR=0x%x CFG_GDSCR=0x%x AHB=0x%x\n",
              reset, power, ahb);
        return false;
    }
    return true;
}

static int map_port(struct wcn_probe_state *probe, struct surface_wcn_pcie *pcie)
{
    pcie->dbi = map_region(probe, PCIE_DBI);
    pcie->atu = map_region(probe, PCIE_ATU);
    pcie->config = map_region(probe, PCIE_CFG);
    pcie->mem = map_region(probe, PCIE_MEM);
    return pcie->dbi && pcie->atu && pcie->config && pcie->mem ? 0 : -ENXIO;
}

static void map_phy(struct wcn_probe_state *probe, struct surface_wcn_pcie *pcie)
{
    uint32_t phy_power, pipe_clock;
    if (!read_register(probe, PCIE_PHY_POWER, &phy_power) &&
        !read_register(probe, PCIE_PIPE_CLOCK, &pipe_clock) &&
        (phy_power & GCC_GDSC_POWER_UP) && !(pipe_clock & GCC_CLK_OFF)) {
        pcie->parf = map_region(probe, PCIE_PARF);
        pcie->pcs = map_region(probe, PCIE_PCS);
        if (pcie->pcs) pcie->pcs += 0x200;
    }
}

static void probe_wifi(struct wcn_probe_state *probe, struct surface_wcn_pcie *pcie, bool powered)
{
    if (!pcie_controller_ready(probe))
        return;

    uint32_t root, status, buses;
    int rc = read_register(probe, PCIE_ROOT_ID, &root);
    if (rc) {
        kinfo("[SURFACE-WCN] PCIe4 DBI ID read failed (%d)\n", rc);
        return;
    }
    if (root != PCIE4_ROOT_ID) {
        kinfo("[SURFACE-WCN] PCIe4 unexpected DBI ID 0x%08x\n", root);
        return;
    }
    rc = read_register(probe, PCIE_LINK, &status);
    if (rc) {
        kinfo("[SURFACE-WCN] PCIe4 DEBUG1 read failed (%d)\n", rc);
    } else {
        kinfo("[SURFACE-WCN] PCIe4 root=%x:%x link=%s (DEBUG1=0x%x)\n",
              root & 0xffffU, root >> 16,
              (status & (PCIE_LINK_UP | PCIE_LINK_TRAINING)) == PCIE_LINK_UP ? "up" : "down",
              status);
    }
    unsigned bus = 1;
    if (!read_register(probe, PCIE_BUS_NUMBERS, &buses)) {
        unsigned secondary = (buses >> 8) & 0xffU;
        kinfo("[SURFACE-WCN] PCIe4 bridge buses primary=%u secondary=%u subordinate=%u\n",
              buses & 0xffU, secondary, (buses >> 16) & 0xffU);
        if (secondary)
            bus = secondary;
    }
    if (!powered)
        return;
    bool dma_blocked = pcie_dma_blocked(probe, bus);

    if (map_port(probe, pcie)) {
        kwarn("[SURFACE-WCN] PCIe4 resource mapping failed\n");
        return;
    }
    if (dma_blocked)
        map_phy(probe, pcie);
    rc = surface_wcn_pcie_probe(pcie);
    if (rc)
        kinfo("[SURFACE-WCN] WLAN transport probe ended (%d)\n", rc);
}

static void report_bluetooth(struct wcn_probe_state *probe)
{
    uint32_t clock;
    if (read_register(probe, UART_CLOCK, &clock)) {
        kinfo("[SURFACE-WCN] Bluetooth UART14 clock status unavailable\n");
        return;
    }
    if (clock & GCC_CLK_OFF) {
        kinfo("[SURFACE-WCN] Bluetooth UART14 clock inactive (CBCR=0x%x)\n", clock);
        return;
    }

    uint32_t revision, interface;
    if (read_register(probe, UART_PROTOCOL, &revision) ||
        read_register(probe, UART_INTERFACE, &interface)) {
        kinfo("[SURFACE-WCN] Bluetooth UART14 GENI status unavailable\n");
        return;
    }
    unsigned protocol = (revision >> 8) & 0xff;
    kinfo("[SURFACE-WCN] Bluetooth UART14 protocol=%u FIFO=%s (FW=0x%x)\n",
          protocol, protocol == GENI_UART_PROTOCOL && !(interface & 1) ? "available" : "unavailable",
          revision);
}

static int gpio_write_checked(volatile uint8_t *reg, uint32_t value, uint32_t mask)
{
    int rc = surface_wcn_try_write32(reg, value);
    uint32_t actual;
    if (!rc)
        rc = surface_wcn_try_read32(reg, &actual);
    if (!rc && (actual == 0xffffffffU || (actual & mask) != (value & mask)))
        rc = -EIO;
    return rc;
}

static int gpio_drive(struct wcn_gpio *gpio, bool high)
{
    uint32_t io;
    int rc = surface_wcn_try_read32(gpio->base + 4, &io);
    if (rc || io == 0xffffffffU)
        return rc ? rc : -EIO;
    if (!gpio->changed) {
        uint32_t ctl;
        rc = surface_wcn_try_read32(gpio->base, &ctl);
        if (rc || ctl == 0xffffffffU)
            return rc ? rc : -EIO;
        gpio->ctl = ctl;
        gpio->io = io;
        gpio->changed = true;
    }
    io = high ? io | GPIO_OUT : io & ~GPIO_OUT;
    rc = gpio_write_checked(gpio->base + 4, io, GPIO_OUT);
    if (rc)
        return rc;
    return gpio_write_checked(gpio->base, (gpio->ctl & ~GPIO_MODE_MASK) | GPIO_OE, GPIO_MODE_MASK);
}

static int gpio_restore(struct wcn_gpio *gpio)
{
    if (!gpio->changed)
        return 0;
    int rc = 0;
    /* An input must be released before restoring an unrelated old latch. */
    if (!(gpio->ctl & GPIO_OE))
        rc = gpio_write_checked(gpio->base, gpio->ctl, GPIO_MODE_MASK);
    if (!rc)
        rc = gpio_write_checked(gpio->base + 4, gpio->io, GPIO_OUT);
    if (!rc && (gpio->ctl & GPIO_OE))
        rc = gpio_write_checked(gpio->base, gpio->ctl, GPIO_MODE_MASK);
    if (!rc)
        gpio->changed = false;
    return rc;
}

static int wifi_power_on(struct surface_wcn_state *state)
{
    uint32_t rail, bt, wlan, perst;
    int rc = surface_wcn_try_read32(state->rail.base + 4, &rail);
    if (!rc)
        rc = surface_wcn_try_read32(state->bt + 4, &bt);
    if (!rc)
        rc = surface_wcn_try_read32(state->wlan.base + 4, &wlan);
    if (!rc)
        rc = surface_wcn_try_read32(state->perst.base + 4, &perst);
    if (rc)
        return rc;
    if (rail == 0xffffffffU || bt == 0xffffffffU || wlan == 0xffffffffU || perst == 0xffffffffU)
        return -EIO;
    if ((rail & wlan & perst) & GPIO_IN)
        return 0;
    if (!(rail & GPIO_IN) && (bt & GPIO_IN))
        return -EBUSY;

    /* Hold PERST# while the endpoint rails settle. VDDIO is always on in
     * the Romulus PMIC configuration. GPIO116 belongs to Bluetooth. */
    rc = gpio_drive(&state->perst, false);
    if (!rc && !(rail & GPIO_IN))
        rc = gpio_drive(&state->rail, true);
    if (!rc && !(wlan & GPIO_IN))
        rc = gpio_drive(&state->wlan, true);
    if (rc)
        return rc;
    mdelay(100);  /* Covers the WLAN PMU's 50 ms and PCIe tPVPERL. */
    rc = gpio_drive(&state->perst, true);
    if (!rc) {
        udelay(1000); /* qcom-pcie waits after both PERST# edges. */
        state->port.cold_endpoint = true;
        kinfo("[SURFACE-WCN] WLAN rails and PERST# sequenced\n");
    }
    return rc;
}

static int wifi_stop(struct surface_wcn_state *state)
{
    surface_wcn_service_unbind(state->dev);
    int rc = surface_wcn_pcie_restore(&state->port);
    if (rc && state->perst.changed &&
        (state->port.mhi_dma_published || state->port.chip_reset_asserted ||
         state->port.command_changed)) {
        int reset = gpio_drive(&state->perst, false);
        uint32_t level;
        if (!reset) {
            mdelay(1);
            reset = surface_wcn_try_read32(state->perst.base + 4, &level);
        }
        if (!reset && (level & GPIO_IN))
            reset = -EIO;
        if (!reset)
            reset = surface_wcn_pcie_restore_after_perst(&state->port);
        if (reset)
            kwarn("[SURFACE-WCN] PCIe4 stop failed (%d), PERST# recovery failed (%d)\n", rc, reset);
        rc = reset;
    } else if (!rc && state->perst.changed) {
        rc = gpio_drive(&state->perst, false);
    }
    if (!rc)
        rc = gpio_restore(&state->wlan);
    if (!rc)
        rc = gpio_restore(&state->rail);
    if (!rc)
        rc = surface_wcn_platform_stop(&state->platform);
    if (!rc)
        rc = gpio_restore(&state->perst);
    return rc;
}

/* wifi_stop must have succeeded: no endpoint DMA or old completion can still
 * reference these contexts. Preserve only the device-managed MMIO mappings. */
static void wifi_new_generation(struct surface_wcn_state *state)
{
    struct surface_wcn_pcie old = state->port;
    state->port = (struct surface_wcn_pcie){
        .dbi=old.dbi, .atu=old.atu, .config=old.config, .mem=old.mem,
        .parf=old.parf, .pcs=old.pcs, .smmu_regs=old.smmu_regs,
        .closing=&state->closing,
    };
    memset(&state->qrtr, 0, sizeof(state->qrtr));
    memset(&state->ce, 0, sizeof(state->ce));
    memset(&state->htc, 0, sizeof(state->htc));
    memset(&state->wmi, 0, sizeof(state->wmi));
    memset(&state->cc, 0, sizeof(state->cc));
    memset(&state->dp, 0, sizeof(state->dp));
    memset(&state->htt, 0, sizeof(state->htt));
    memset(&state->rx, 0, sizeof(state->rx));
    memset(&state->tx, 0, sizeof(state->tx));
    memset(&state->reo, 0, sizeof(state->reo));
    state->booted = state->restarting = false;
    state->service_deadline = 0;
}

static int load_wifi_images(struct surface_wcn_state *state)
{
    const struct {
        const char *name;
        size_t limit;
        struct driver_firmware **image;
    } files[] = {
        {"amss.bin", SURFACE_WCN_MHI_FW_MAX, &state->amss_image},
        {"m3.bin", 1U << 20, &state->m3_image},
        {"board-2.bin", 8U << 20, &state->board_image},
        {"wcn7850-phy.bin", 4096, &state->phy_image},
    };

    struct driver_firmware_source *source = NULL;
    int rc = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(files); i++) {
        if (*files[i].image)
            continue;
        if (!source) {
            rc = driver_firmware_source_open_directory(
                "/extra/lib/firmware/ath12k/WCN7850/hw2.0", &source);
            if (rc) {
                kwarn("[SURFACE-WCN] cannot open WCN7850 firmware directory (%d)\n", rc);
                break;
            }
        }
        rc = driver_firmware_load(source, files[i].name, files[i].limit, files[i].image);
        if (rc) {
            kwarn("[SURFACE-WCN] cannot load %s (%d)\n", files[i].name, rc);
            break;
        }
    }
    if (source) {
        driver_firmware_source_put(source);
        if (!rc)
            kinfo("[SURFACE-WCN] loaded AMSS, M3, board data and PCIe PHY table\n");
    }
    return rc;
}

static int prepare_qmi_images(struct surface_wcn_state *state)
{
    struct surface_wcn_qmi *qmi = &state->qrtr.qmi;
    if (qmi->m3_iova)
        return 0;
    qmi->board_image = driver_firmware_data(state->board_image);
    qmi->board_bytes = driver_firmware_size(state->board_image);
    size_t bytes = driver_firmware_size(state->m3_image);
    uint32_t address;
    int rc = surface_pcie_smmu_alloc(&state->port.dma, state->dev, bytes, &address);
    if (!rc)
        rc = surface_pcie_smmu_write(&state->port.dma, address,
                                    driver_firmware_data(state->m3_image), bytes);
    if (!rc) {
        qmi->m3_iova = address;
        qmi->m3_bytes = bytes;
    }
    return rc;
}

static int wifi_service_event(void *context, unsigned service, const void *packet, size_t length)
{
    struct surface_wcn_state *state = context;
    if (service == SURFACE_WCN_HTC_WMI) {
        int rc = surface_wcn_wmi_receive(&state->wmi, packet, length);
        const uint8_t *p = packet;
        if (rc && rc != -EAGAIN && length >= 4)
            kwarn("[SURFACE-WCN] WMI RX event=0x%x bytes=%u rc=%d\n",
                  p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16, (unsigned)length, rc);
        if (!rc && length >= 4 && p[0] == 6 && p[1] == 0x70 && !p[2])
            rc = surface_wcn_tx_management_event(&state->tx, packet, length);
        if (!rc)
            surface_wcn_service_wmi(packet, length);
        return rc;
    }
    if (service != SURFACE_WCN_HTC_HTT)
        return -EPROTO;
    int rc = surface_wcn_htt_receive(&state->htt, packet, length);
    if (rc)
        kwarn("[SURFACE-WCN] HTT RX rejected type=%d bytes=%u version_sent=%u version_ready=%u rc=%d\n",
              length ? (int)*(const uint8_t *)packet : -1, (unsigned)length,
              state->htt.version_sent, state->htt.version_ready, rc);
    return rc;
}

static void wifi_start_work(void *context)
{
    struct surface_wcn_state *state = context;
    if (__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE))
        return;
    const char *stage = "firmware bundle";
    unsigned delay_ms = 2;
    int rc;
    if (state->booted && surface_wcn_service_needs_restart(state->dev)) {
        /* The owner has closed. Capture device/host ring positions before
         * reset erases the evidence of the last station submission. */
        int snapshot = surface_wcn_pcie_inspect_mhi(state->port.bar, NULL);
        if (snapshot)
            kwarn("[SURFACE-WCN] station shutdown MHI snapshot failed (%d)\n", snapshot);
        if (state->htc.wmi_blocked)
            kwarn("[SURFACE-WCN] WMI blocked at shutdown: credits_returned=%u HTT_probe_sent=%u reply=%u probe_error=%d MSI_seen=0x%x\n",
                  state->htc.returned_credits, state->htt.probe_sent, state->htt.probe_answered,
                  state->htt.probe_error, state->port.observed_msi);
        surface_wcn_ce_report_pointers(&state->ce);
        surface_wcn_rx_report(&state->rx);
        stage = "station shutdown";
        rc = wifi_stop(state);
        if (rc) {
            kwarn("[SURFACE-WCN] restart refused: DMA shutdown failed (%d)\n", rc);
            return;
        }
        state->restarting = true;
    }
    if (state->restarting) {
        rc = surface_wcn_service_new_generation();
        if (rc == -EBUSY) {
            /* The disconnected owner must observe its error and close before
             * a replacement can see new firmware events or packet IDs. */
            rc = 0;
            delay_ms = 1000;
            goto done;
        }
        if (rc) goto done;
        wifi_new_generation(state);
        kinfo("[SURFACE-WCN] starting a fresh station generation\n");
    }
    if (state->booted) {
        if (state->service_deadline && timer_get_ticks() >= state->service_deadline) {
            if (!state->qrtr.wlfw_port)
                stage = "QRTR WLFW discovery";
            else if (!state->qrtr.qmi.mode_accepted)
                stage = "QMI firmware startup";
            else if (!state->wmi.ready)
                stage = "HTC/WMI ready";
            else
                stage = "HTT data path ready";
            rc = -ETIMEDOUT;
            goto done;
        }
        stage = "MSI acknowledgement";
        rc = surface_wcn_pcie_poll_msi(&state->port);
        if (!rc) {
            stage = "MHI IPCR poll";
            rc = surface_wcn_mhi_poll(state->qrtr.bar, state->qrtr.arena,
                                       surface_wcn_qrtr_receive, &state->qrtr);
            if (rc == -EAGAIN)
                rc = 0;
        }
        if (!rc)
            rc = surface_wcn_qrtr_flush(&state->qrtr);
        if (!rc && state->qrtr.qmi.registered) {
            stage = "QMI firmware files";
            rc = prepare_qmi_images(state);
        }
        if (!rc && state->qrtr.qmi.memory_requested && !state->qrtr.qmi.memory_allocated) {
            stage = "QMI DMA memory";
            rc = surface_wcn_qmi_allocate_memory(&state->qrtr.qmi, &state->port.dma, state->dev);
        }
        if (!rc && state->qrtr.qmi.target_ready) {
            stage = "QMI board selection";
            rc = surface_wcn_qmi_select_board(&state->qrtr.qmi, state->port.subvendor, state->port.subdevice);
        }
        if (!rc && state->qrtr.qmi.m3_accepted && state->qrtr.qmi.firmware_ready) {
            stage = "CE DMA preparation";
            rc = surface_wcn_ce_prepare(&state->ce, &state->port, state->dev, &state->qrtr.qmi);
            if (!rc) {
                stage = "DP DMA preparation";
                rc = surface_wcn_dp_prepare(&state->dp, &state->port, state->dev, &state->qrtr.qmi);
            }
        }
        if (!rc) {
            uint64_t ticks = timer_get_ticks();
            uint64_t ms = (ticks / TICKS_PER_SEC) * 1000 +
                          (ticks % TICKS_PER_SEC) * 1000 / TICKS_PER_SEC;
            stage = "QMI handshake";
            rc = surface_wcn_qmi_step(&state->qrtr.qmi, &state->qrtr, ms);
            if (!rc && state->qrtr.qmi.mode_accepted) {
                stage = "CE queue startup";
                rc = surface_wcn_ce_start(&state->ce);
                if (!rc) {
                    stage = "DP cookie table preparation";
                    rc = surface_wcn_cc_prepare(&state->cc, &state->port, state->dev, &state->qrtr.qmi);
                }
                if (!rc) {
                    stage = "DP queue startup";
                    rc = surface_wcn_dp_start(&state->dp);
                }
                if (!rc) {
                    state->htc.ce = &state->ce;
                    state->htc.receive = wifi_service_event;
                    state->htc.context = state;
                    state->wmi.htc = &state->htc;
                    state->htt.htc = &state->htc;
                    state->htt.dp = &state->dp;
                    stage = "CE receive";
                    rc = surface_wcn_ce_poll(&state->ce, surface_wcn_htc_receive, &state->htc);
                }
                if (!rc) {
                    stage = "HTC services";
                    rc = surface_wcn_htc_step(&state->htc, ms);
                }
                if (!rc) {
                    if (surface_wcn_wmi_capabilities_ready(&state->wmi)) {
                        stage = "DP cookie conversion";
                        rc = surface_wcn_cc_enable(&state->cc);
                        if (!rc)
                            state->wmi.data_path_prepared = state->dp.started && state->cc.enabled;
                    }
                }
                if (!rc) {
                    stage = "WMI initialization";
                    rc = surface_wcn_wmi_step(&state->wmi, ms);
                }
                if (!rc && state->wmi.ready) {
                    state->rx.deliver = surface_wcn_service_rx;
                    state->tx.complete = surface_wcn_service_tx;
                    stage = "RX buffer preparation";
                    rc = surface_wcn_rx_prepare(&state->rx, &state->dp, &state->cc, state->dev);
                    if (!rc) {
                        stage = "RX queues";
                        rc = surface_wcn_rx_poll(&state->rx);
                    }
                    if (!rc) {
                        stage = "HTT data path";
                        unsigned checkpoint = 1 + state->htt.rings_sent + state->htt.filters_sent;
                        if (!state->htt.version_ready || state->htt.configured ||
                            (state->rx.refill_primed && surface_wcn_wmi_checkpoint(&state->wmi, checkpoint, ms)))
                            rc = surface_wcn_htt_step(&state->htt, &state->wmi, ms);
                    }
                    if (!rc && state->htt.configured) {
                        stage = "TX buffer preparation";
                        rc = surface_wcn_tx_prepare(&state->tx, &state->dp, &state->cc, &state->htc, state->dev);
                        if (!rc) {
                            stage = "TX completions";
                            rc = surface_wcn_tx_poll(&state->tx);
                        }
                        if (!rc) {
                            stage = "Station transport";
                            rc = surface_wcn_service_bind(state->dev, &state->wmi, &state->htt, &state->tx, &state->reo);
                            if (!rc) {
                                if (state->service_deadline)
                                    kinfo("[SURFACE-WCN] station transport bound after HTT configuration\n");
                                state->recovery_attempts = 0;
                                state->service_deadline = 0;
                            }
                        }
                        if (!rc)
                            state->reo.ready = surface_wcn_service_peer;
                        if (!rc) {
                            stage = "Peer RX queues";
                            rc = surface_wcn_reo_step(&state->reo, &state->htt, &state->dp, ms);
                        }
                        if (!rc) {
                            stage = "Station commands";
                            for (unsigned budget = 0; budget < 16; budget++) {
                                int consumed = surface_wcn_service_poll();
                                if (consumed < 0) {rc = consumed; break;}
                                if (!consumed) break;
                            }
                        }
                    }
                }
            }
        }
        goto done;
    }
    rc = load_wifi_images(state);
    if (rc)
        goto done;
    state->platform.phy_data = driver_firmware_data(state->phy_image);
    state->platform.phy_bytes = driver_firmware_size(state->phy_image);
    stage = "WLAN endpoint reset";
    state->port.cold_endpoint = false;
    rc = gpio_drive(&state->perst, false);
    if (rc)
        goto done;
    mdelay(1); /* Same minimum assertion settling delay as pcie-qcom. */
    stage = "PCIe4 clocks and PHY";
    rc = surface_wcn_platform_start(&state->platform);
    if (!rc) {
        stage = "PCIe4 root configuration";
        rc = surface_wcn_pcie_setup_root(&state->port);
    }
    if (!rc) {
        stage = "PCIe DMA setup";
        rc = surface_pcie_dma_start(&state->port.dma, state->dev, state->port.smmu_regs,
                                    SURFACE_WCN_PCIE_SID);
    }
    if (!rc) {
        stage = "WLAN power";
        rc = wifi_power_on(state);
    }
    if (!rc) {
        stage = "PCIe/MHI boot";
        rc = surface_wcn_pcie_boot(&state->port, &state->platform.power,
                                   driver_firmware_data(state->amss_image),
                                   driver_firmware_size(state->amss_image));
    }
    if (!rc) {
        stage = "MHI IPCR channels";
        state->qrtr.bar = state->port.bar;
        state->qrtr.arena = driver_dma_buffer_data(state->port.dma.arena);
        rc = surface_wcn_mhi_ipcr_start(state->qrtr.bar, state->qrtr.arena);
    }
    if (!rc) {
        stage = "QRTR HELLO";
        rc = surface_wcn_qrtr_hello(&state->qrtr);
        if (!rc)
            rc = surface_wcn_qrtr_flush(&state->qrtr);
    }
    if (!rc) {
        state->booted = true;
        state->service_deadline = timer_get_ticks() + MS_TO_TICKS(90000);
    }
done:
    if (rc) {
        kwarn("[SURFACE-WCN] %s failed (%d)\n", stage, rc);
        surface_wcn_ce_report_pointers(&state->ce);
        surface_wcn_rx_report(&state->rx);
        int cleanup = wifi_stop(state);
        if (cleanup)
            kwarn("[SURFACE-WCN] retained hardware resources after shutdown error (%d)\n", cleanup);
        if (cleanup || state->platform.power.poisoned ||
            ++state->recovery_attempts > 3)
            return;
        state->restarting = true;
        delay_ms = 1000;
    }
    if (!__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE)) {
        int scheduled = driver_work_schedule(state->work, timer_get_ticks() + MS_TO_TICKS(delay_ms));
        if (scheduled < 0)
            kwarn("[SURFACE-WCN] IPCR poll scheduling failed (%d)\n", scheduled);
    }
}

static int rpmh_irq_masked(int irq, void *context)
{
    (void)irq;
    (void)context;
    /* The line is masked for polled operation. Keep it masked on dispatch. */
    return 0;
}

static void rpmh_irq_release(void *context)
{
    free_irq(wcn_resources[PCIE_RSC_IRQ].start, context);
}

static int wifi_prepare_boot(struct wcn_probe_state *probe, struct surface_wcn_state *state)
{
    struct surface_wcn_pcie *port = &state->port;
    port->closing = &state->closing;
    int rc = map_port(probe, port);
    if (rc)
        return rc;
    static const unsigned platform_regions[WCN_PLAT_COUNT] = {
        PCIE_GCC, PCIE_PHY_GCC, 0, PCIE_RESETS, PCIE_NOC, 0,
        PCIE_PCS, PCIE_REF, PCIE_PARF,
    };
    for (unsigned i = 0; i < WCN_PLAT_COUNT; i++) {
        if (i == WCN_PLAT_VOTES || i == WCN_PLAT_PLL) continue;
        state->platform.base[i] = map_region(probe, platform_regions[i]);
        if (!state->platform.base[i]) return -ENXIO;
    }
    state->platform.power.rsc = map_region(probe, PCIE_RSC);
    state->platform.power.db = map_region(probe, PCIE_CMD_DB);
    if (!state->platform.power.rsc || !state->platform.power.db) return -ENXIO;
    port->parf = state->platform.base[WCN_PLAT_PARF];
    port->pcs = state->platform.base[WCN_PLAT_PHY] + 0x200;
    port->smmu_regs = map_region(probe, PCIE_SMMU);
    state->rail.base = map_region(probe, WCN_RAIL);
    state->bt = map_region(probe, WCN_ENABLES);
    state->perst.base = map_region(probe, WCN_PERST);
    if (!port->smmu_regs || !state->rail.base || !state->bt || !state->perst.base)
        return -ENXIO;
    state->wlan.base = state->bt + 0x1000;

    unsigned rpmh_irq = wcn_resources[PCIE_RSC_IRQ].start;
    rc = request_irq(rpmh_irq, rpmh_irq_masked,
                     IRQF_NO_AUTO_ENABLE | IRQF_LEVEL | IRQF_ONESHOT, state);
    if (rc)
        return rc;
    irq_disable(rpmh_irq);
    rc = device_add_resource_action(probe->dev, rpmh_irq_release, state);
    if (rc) {
        rpmh_irq_release(state);
        return rc;
    }

    state->queue = driver_workqueue_create();
    if (!state->queue)
        return -ENOMEM;
    state->work = driver_work_create(state->queue, wifi_start_work, state);
    if (!state->work)
        return -ENOMEM;
    rc = driver_work_schedule(state->work, 0);
    return rc < 0 ? rc : 0;
}

static int wcn_stop_worker(void *context)
{
    struct surface_wcn_state *state = context;
    __atomic_store_n(&state->closing, true, __ATOMIC_RELEASE);
    return state->queue ? driver_workqueue_destroy(&state->queue,
                           timer_get_ticks() + MS_TO_TICKS(20000)) : 0;
}

static void wcn_release(void *context)
{
    struct surface_wcn_state *state = context;
    if (state->work)
        driver_work_put(state->work);
    driver_firmware_put(state->amss_image);
    driver_firmware_put(state->m3_image);
    driver_firmware_put(state->board_image);
    driver_firmware_put(state->phy_image);
    kfree(state);
}

static int wcn_probe(device_t *dev)
{
    const char *args = bootargs_get();
    bool boot = args && strstr(args, "a20.surface.wifi=on");
#ifdef CONFIG_WIFI_WCN7850
    boot = !(args && strstr(args, "a20.surface.wifi=off"));
#endif
    if (boot && !surface_workers_ready())
        return -EPROBE_DEFER;
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct surface_wcn_state *state = kcalloc(1, sizeof(*state));
    if (!state)
        return -ENOMEM;
    state->dev = dev;
    rc = device_add_execution_action(dev, wcn_stop_worker, wcn_release, state);
    if (rc) {
        kfree(state);
        return rc;
    }
    dev->drv_priv = state;
    rc = surface_clock_get(dev, &state->platform.clocks);
    if (rc) return rc;
    struct wcn_probe_state probe = {.dev = dev};
    uint32_t rail, bt, wlan, perst;
    bool powered = false;
    if (read_register(&probe, RAIL_LEVEL, &rail) || read_register(&probe, BT_LEVEL, &bt) ||
        read_register(&probe, WLAN_LEVEL, &wlan) || read_register(&probe, PERST_LEVEL, &perst)) {
        kinfo("[SURFACE-WCN] radio GPIO levels unavailable\n");
    } else {
        kinfo("[SURFACE-WCN] GPIO levels: 3V3_EN=%u BT_EN=%u WLAN_EN=%u PERST_N=%u\n",
              rail & GPIO_IN, bt & GPIO_IN, wlan & GPIO_IN, perst & GPIO_IN);
        powered = (rail & wlan & perst & GPIO_IN) != 0;
    }
    report_bluetooth(&probe);
    if (boot) {
        const struct driver_protocol_descriptor protocol = {
            .info = {DRIVER_PROTOCOL_DEVFS_FILE, 1, sizeof(surface_wcn_file_ops), 0},
            .ops = &surface_wcn_file_ops,
        };
        rc = drv_device_set_devfs_name(dev, "wcn7850");
        if (!rc)
            rc = device_add_protocol(dev, &protocol);
        if (rc)
            return rc;
        rc = wifi_prepare_boot(&probe, state);
        if (rc)
            kwarn("[SURFACE-WCN] Wi-Fi boot prerequisites failed (%d)\n", rc);
        return rc;
    }
    probe_wifi(&probe, &state->port, powered);
    return 0;
}

static int wcn_remove(device_t *dev)
{
    struct surface_wcn_state *state = dev->drv_priv;
    if (!state)
        return 0;

    int rc = wifi_stop(state);
    if (!rc) rc = surface_clock_put(&state->platform.clocks);
    if (rc)
        return rc;
    surface_wcn_service_discard_owner();
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t wcn_ids[] = {
    {.id = "a20,romulus13-wcn7850"}, {0},
};

static driver_t wcn_driver = {
    .name = "surface-wcn7850", .bus = &platform_bus, .firmware_ids = wcn_ids,
    .probe = wcn_probe, .remove = wcn_remove,
    .class_type = DEV_CLASS_NET, .class_ops = &surface_wcn_net_ops,
};
DRIVER_REGISTER(wcn_driver);
#endif
