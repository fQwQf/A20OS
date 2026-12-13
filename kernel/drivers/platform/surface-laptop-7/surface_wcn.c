#include "wcn7850_runtime.h"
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
#include "drivers/firmware/firmware.h"
#include "drivers/core/protocol.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "mm/slab.h"
#include "arm_pc_machine_boot.h"
#include "surface_wcn.h"
#include "wcn7850_mhi.h"
#include "surface_wcn_pcie.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn_platform.h"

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
    struct wcn7850_bus port;
    struct surface_wcn_platform platform;
    struct driver_workqueue *queue;
    struct driver_work *work;
    struct wcn_gpio rail, wlan, perst;
    volatile uint8_t *bt;
    device_t *dev;
    struct wcn7850_runtime radio;
    bool booted, closing, restarting;
    struct driver_firmware *amss_image, *phy_image;
};


static volatile uint8_t *map_region(struct wcn_probe_state *probe, enum wcn_region region)
{
    if (!probe->base[region]) {
        void *address;
        const resource_t *res = &wcn_resources[region];
        int rc = device_map_resource_exclusive(probe->dev, res, &address);
        if (rc)
            klog_event(KLOG_WARN, "SURFACE-WCN", "Cannot map %s at 0x%lx (%d)\n",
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
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe SMMUv3 registers unavailable\n");
        return false;
    }
    /* The live Romulus device tree gives PCIe4 an iommu-map base of
     * 0x40000. The WLAN requester is function 0, device 0 on this bus. */
    unsigned sid = 0x40000U + (bus << 8);
    klog_event(KLOG_INFO, "SURFACE-WCN",
               "PCIe SMMUv3 SID=0x%x IDR0=0x%x IDR1=0x%x CR0ACK=0x%x GBPA=0x%x STRTAB_CFG=0x%x\n",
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
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 power/clock status unavailable\n");
        return false;
    }
    if ((reset & 1U) || !(power & GCC_GDSC_POWER_UP) || (ahb & GCC_CLK_OFF)) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 inactive: BCR=0x%x CFG_GDSCR=0x%x AHB=0x%x\n",
                   reset, power, ahb);
        return false;
    }
    return true;
}

static int map_port(struct wcn_probe_state *probe, struct wcn7850_bus *pcie)
{
    pcie->dbi = map_region(probe, PCIE_DBI);
    pcie->atu = map_region(probe, PCIE_ATU);
    pcie->config = map_region(probe, PCIE_CFG);
    pcie->mem = map_region(probe, PCIE_MEM);
    return pcie->dbi && pcie->atu && pcie->config && pcie->mem ? 0 : -ENXIO;
}

static void map_phy(struct wcn_probe_state *probe, struct wcn7850_bus *pcie)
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

static void probe_wifi(struct wcn_probe_state *probe, struct wcn7850_bus *pcie, bool powered)
{
    if (!pcie_controller_ready(probe))
        return;

    uint32_t root, status, buses;
    int rc = read_register(probe, PCIE_ROOT_ID, &root);
    if (rc) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 DBI ID read failed (%d)\n", rc);
        return;
    }
    if (root != PCIE4_ROOT_ID) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 unexpected DBI ID 0x%08x\n", root);
        return;
    }
    rc = read_register(probe, PCIE_LINK, &status);
    if (rc) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 DEBUG1 read failed (%d)\n", rc);
    } else {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 root=%x:%x link=%s (DEBUG1=0x%x)\n",
                   root & 0xffffU, root >> 16,
                   (status & (PCIE_LINK_UP | PCIE_LINK_TRAINING)) == PCIE_LINK_UP ? "up" : "down",
                   status);
    }
    unsigned bus = 1;
    if (!read_register(probe, PCIE_BUS_NUMBERS, &buses)) {
        unsigned secondary = (buses >> 8) & 0xffU;
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 bridge buses primary=%u secondary=%u subordinate=%u\n",
                   buses & 0xffU, secondary, (buses >> 16) & 0xffU);
        if (secondary)
            bus = secondary;
    }
    if (!powered)
        return;
    bool dma_blocked = pcie_dma_blocked(probe, bus);

    if (map_port(probe, pcie)) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 resource mapping failed\n");
        return;
    }
    if (dma_blocked)
        map_phy(probe, pcie);
    rc = surface_wcn_pcie_probe(pcie);
    if (rc)
        klog_event(KLOG_INFO, "SURFACE-WCN", "WLAN transport probe ended (%d)\n", rc);
}

static void report_bluetooth(struct wcn_probe_state *probe)
{
    uint32_t clock;
    if (read_register(probe, UART_CLOCK, &clock)) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "Bluetooth UART14 clock status unavailable\n");
        return;
    }
    if (clock & GCC_CLK_OFF) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "Bluetooth UART14 clock inactive (CBCR=0x%x)\n", clock);
        return;
    }

    uint32_t revision, interface;
    if (read_register(probe, UART_PROTOCOL, &revision) ||
        read_register(probe, UART_INTERFACE, &interface)) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "Bluetooth UART14 GENI status unavailable\n");
        return;
    }
    unsigned protocol = (revision >> 8) & 0xff;
    klog_event(KLOG_INFO, "SURFACE-WCN", "Bluetooth UART14 protocol=%u FIFO=%s (FW=0x%x)\n",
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
        klog_event(KLOG_INFO, "SURFACE-WCN", "WLAN rails and PERST# sequenced\n");
    }
    return rc;
}

static int wifi_stop(struct surface_wcn_state *state)
{
    wcn7850_service_unbind(state->dev);
    int rc = surface_wcn_pcie_restore(&state->port);
    if (rc && state->perst.changed &&
        (state->port.mhi_dma_published || state->port.reset.asserted ||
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
            klog_event(KLOG_WARN, "SURFACE-WCN",
                       "PCIe4 stop failed (%d), PERST# recovery failed (%d)\n", rc, reset);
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
    struct wcn7850_bus old = state->port;
    state->port = (struct wcn7850_bus){
        .dbi=old.dbi, .atu=old.atu, .config=old.config, .mem=old.mem,
        .parf=old.parf, .pcs=old.pcs, .smmu_regs=old.smmu_regs,
        .closing=&state->closing,
    };
    struct driver_firmware *board = state->radio.board_image, *m3 = state->radio.m3_image;
    unsigned attempts = state->radio.recovery_attempts;
    memset(&state->radio, 0, sizeof(state->radio));
    state->radio.board_image = board;
    state->radio.m3_image = m3;
    state->radio.recovery_attempts = attempts;
    state->booted = state->restarting = false;
}

static int load_wifi_images(struct surface_wcn_state *state)
{
    const struct {
        const char *name;
        size_t limit;
        struct driver_firmware **image;
    } files[] = {
        {"amss.bin", WCN7850_MHI_FW_MAX, &state->amss_image},
        {"m3.bin", 1U << 20, &state->radio.m3_image},
        {"board-2.bin", 8U << 20, &state->radio.board_image},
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
                klog_event(KLOG_WARN, "SURFACE-WCN", "cannot open WCN7850 firmware directory (%d)\n", rc);
                break;
            }
        }
        rc = driver_firmware_load(source, files[i].name, files[i].limit, files[i].image);
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "cannot load %s (%d)\n", files[i].name, rc);
            break;
        }
    }
    if (source) {
        driver_firmware_source_put(source);
        if (!rc)
            klog_event(KLOG_INFO, "SURFACE-WCN", "loaded AMSS, M3, board data and PCIe PHY table\n");
    }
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
    if (state->booted && wcn7850_service_needs_restart(state->dev)) {
        /* The owner has closed. Capture device/host ring positions before
         * reset erases the evidence of the last station submission. */
        int snapshot = surface_wcn_pcie_inspect_mhi(state->port.bar, NULL);
        if (snapshot)
            klog_event(KLOG_WARN, "SURFACE-WCN", "station shutdown MHI snapshot failed (%d)\n", snapshot);
        if (state->radio.htc.wmi_blocked)
            klog_event(KLOG_WARN, "SURFACE-WCN",
                       "WMI blocked at shutdown: credits_returned=%u HTT_probe_sent=%u reply=%u probe_error=%d MSI_seen=0x%x\n",
                       state->radio.htc.returned_credits, state->radio.htt.probe_sent, state->radio.htt.probe_answered,
                       state->radio.htt.probe_error, state->port.observed_msi);
        wcn7850_ce_report_pointers(&state->radio.ce);
        wcn7850_rx_report(&state->radio.rx);
        stage = "station shutdown";
        rc = wifi_stop(state);
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "restart refused: DMA shutdown failed (%d)\n", rc);
            return;
        }
        state->restarting = true;
    }
    if (state->restarting) {
        rc = wcn7850_service_new_generation();
        if (rc == -EBUSY) {
            /* The disconnected owner must observe its error and close before
             * a replacement can see new firmware events or packet IDs. */
            rc = 0;
            delay_ms = 1000;
            goto done;
        }
        if (rc) goto done;
        wifi_new_generation(state);
        klog_event(KLOG_INFO, "SURFACE-WCN", "starting a fresh station generation\n");
    }
    if (state->booted) {
        rc = wcn7850_runtime_poll(&state->radio, &stage);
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
        state->radio.port = &state->port;
        state->radio.dev = state->dev;
        state->radio.subvendor = state->port.subvendor;
        state->radio.subdevice = state->port.subdevice;
        state->radio.platform_mac = (struct wcn7850_station_mac){state->dev->plat_data, "Surface UEFI"};
        rc = wcn7850_runtime_start(&state->radio, driver_dma_buffer_data(state->port.dma.arena), &stage);
        state->booted = !rc;
    }
done:
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "%s failed (%d)\n", stage, rc);
        wcn7850_ce_report_pointers(&state->radio.ce);
        wcn7850_rx_report(&state->radio.rx);
        int cleanup = wifi_stop(state);
        if (cleanup)
            klog_event(KLOG_WARN, "SURFACE-WCN",
                       "retained hardware resources after shutdown error (%d)\n", cleanup);
        if (cleanup || state->platform.power.poisoned ||
            ++state->radio.recovery_attempts > 3)
            return;
        state->restarting = true;
        delay_ms = 1000;
    }
    if (!__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE)) {
        int scheduled = driver_work_schedule(state->work, timer_get_ticks() + MS_TO_TICKS(delay_ms));
        if (scheduled < 0)
            klog_event(KLOG_WARN, "SURFACE-WCN", "IPCR poll scheduling failed (%d)\n", scheduled);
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
    struct wcn7850_bus *port = &state->port;
    port->closing = &state->closing;
    int rc = map_port(probe, port);
    if (rc)
        return rc;
    static const unsigned platform_regions[WCN_PLAT_COUNT] = {
        [WCN_PLAT_GCC] = PCIE_GCC,
        [WCN_PLAT_PHY_GCC] = PCIE_PHY_GCC,
        [WCN_PLAT_NOC] = PCIE_NOC,
        [WCN_PLAT_PHY] = PCIE_PCS,
        [WCN_PLAT_REF] = PCIE_REF,
        [WCN_PLAT_PARF] = PCIE_PARF,
    };
    for (unsigned i = 0; i < WCN_PLAT_COUNT; i++) {
        if (!surface_wcn_platform_has_mmio(i))
            continue;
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
    driver_firmware_put(state->radio.m3_image);
    driver_firmware_put(state->radio.board_image);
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
    state->platform.dev = dev;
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
        klog_event(KLOG_INFO, "SURFACE-WCN", "radio GPIO levels unavailable\n");
    } else {
        klog_event(KLOG_INFO, "SURFACE-WCN", "GPIO levels: 3V3_EN=%u BT_EN=%u WLAN_EN=%u PERST_N=%u\n",
                   rail & GPIO_IN, bt & GPIO_IN, wlan & GPIO_IN, perst & GPIO_IN);
        powered = (rail & wlan & perst & GPIO_IN) != 0;
    }
    report_bluetooth(&probe);
    if (boot) {
        const struct driver_protocol_descriptor protocol = {
            .info = {DRIVER_PROTOCOL_DEVFS_FILE, 1, sizeof(wcn7850_file_ops), 0},
            .ops = &wcn7850_file_ops,
        };
        rc = drv_device_set_devfs_name_indexed(dev, "wcn7850");
        if (!rc)
            rc = device_add_protocol(dev, &protocol);
        if (rc)
            return rc;
        rc = wifi_prepare_boot(&probe, state);
        if (rc)
            klog_event(KLOG_WARN, "SURFACE-WCN", "Wi-Fi boot prerequisites failed (%d)\n", rc);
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
    wcn7850_service_discard_owner();
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t wcn_ids[] = {
    {.id = "a20,romulus13-wcn7850"}, {0},
};

static driver_t wcn_driver = {
    .name = "surface-wcn7850", .bus = &platform_bus, .firmware_ids = wcn_ids,
    .probe = wcn_probe, .remove = wcn_remove,
    .class_type = DEV_CLASS_NET, .class_ops = &wcn7850_net_ops,
};
DRIVER_REGISTER(wcn_driver);
