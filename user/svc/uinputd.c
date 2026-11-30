/*
 * uinputd — user placement of the dual-placement virtio-input driver
 * (docs/zh/hybrid-kernel/04-dual-placement.md).
 *
 * Same shared protocol source as the kernel probe
 * (kernel/drvmod/examples/vinput_probe.c).  This shell owns the
 * device at runtime: full init (status/negotiation), event virtqueue
 * over a drv_dma buffer, IRQ -> EventQ delivery.  It prints each
 * EV_KEY press and exits PASS on the first one (smoke-dual-input
 * injects a key through the QEMU monitor).
 */
#define DRV_ENV_USER 1
#include "drivers/dual/virtio_input.h"
#include "drivers/dual/virtq.h"
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"
#include "drivers/driver_descriptor.h"
#include "drivers/virtio_ids.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_USER_SERVICE,
                      A20_DRIVER_TYPE_INPUT, "virtio-input-user", A20_DRIVER_ABI, A20_DRIVER_RES_MMIO | A20_DRIVER_RES_IRQ | A20_DRIVER_RES_DMA,
                      0, 1,
                      A20_DRIVER_MATCH(A20_DRIVER_BUS_VIRTIO,
                                           VIRTIO_ID_INPUT, 0));

/* Descriptor matching identity only: MMIO length, IRQ and DMA addresses come
 * from the device capability that the open call resolves at runtime. */
#define VINPUT_DUAL_MIN_SIZE 0x200ULL

#define IRQ_TAG 0x55494E49ULL /* "UINI" */

static a20_handle_t g_out = A20_HANDLE_NULL;
static a20_handle_t g_dev_cap = A20_HANDLE_NULL;
static uint32_t g_irq;

static void log_str(const char *s)
{
    if (g_out != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_out, s, a20_strlen(s), (void *)0);
}

static void log_dec(uint32_t v)
{
    char b[12];
    int n = 0;
    if (v == 0) {
        b[n++] = '0';
    } else {
        char t[12];
        int m = 0;
        while (v) { t[m++] = (char)('0' + v % 10); v /= 10; }
        while (m) b[n++] = t[--m];
    }
    if (g_out != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_out, b, (uint64_t)n, (void *)0);
}

static void uinputd_stop(uint64_t base)
{
    /* Task exit closes the DMA VMO. Stop the device first, including exits
     * after publishing a queue but before IRQ/event registration succeeds. */
    drv_mmio_write32(base, VMMIO_STATUS, 0);
    int reported = 0;
    while (drv_mmio_read32(base, VMMIO_STATUS) != 0) {
        if (!reported) {
            log_str("UINPUTD: reset pending; retaining DMA\n");
            reported = 1;
        }
        a20_thread_sleep((a20_time_t){ .nsecs = 1000000 });
    }
    log_str("UINPUTD: stopped reset=0\n");
}

int main(int argc, char **argv, char **envp)
{
    (void)argc;
    (void)argv;
    (void)envp;

    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL)
        return 1;

    /* driver_manager injects the matched device capability through StartInfo.
     * A hardware service never rediscovers or maps a physical base itself. */
    g_dev_cap = si ? si->device_cap : A20_HANDLE_NULL;
    if (g_dev_cap == A20_HANDLE_NULL) {
        log_str("UINPUTD: no StartInfo device capability\n");
        return 10;
    }
    log_str("UINPUTD: using StartInfo device capability\n");
    a20_device_resource_args_t res;
    if (a20_device_get_resource(g_dev_cap, A20_DEVICE_RES_MMIO, 0, &res) !=
            A20_OK ||
        res.out_size < VINPUT_DUAL_MIN_SIZE) {
        log_str("UINPUTD: MMIO resource missing\n");
        return 2;
    }
    uint64_t base = 0;
    if (a20_device_map_resource(g_dev_cap, 0, 3, &base) != A20_OK ||
        !base) {
        log_str("UINPUTD: map failed\n");
        return 2;
    }
    if (a20_device_get_resource(g_dev_cap, A20_DEVICE_RES_IRQ, 0, &res) !=
            A20_OK ||
        !res.out_start || res.out_start > 0xffffffffU) {
        log_str("UINPUTD: IRQ resource missing\n");
        return 2;
    }
    g_irq = (uint32_t)res.out_start;
    log_str("UINPUTD: claimed via device capability irq=");
    log_dec(g_irq);
    log_str("\n");

    vmmio_probe_t p;
    if (vmmio_probe(base, &p) != 0 || p.device_id != VIRTIO_INPUT_DEVICE_ID) {
        log_str("UINPUTD: no input device\n");
        return 3;
    }

    char name[64];
    uint32_t n = vinput_cfg_string(base, VIRTIO_INPUT_CFG_ID_NAME,
                                   name, sizeof(name));
    log_str("UINPUTD: name=");
    log_str(name);
    log_str("\n");
    if (n == 0)
        return 4;

    /* Own the device: full init is destructive and single-owner. */
    if (vinput_dev_init(base) != 0) {
        log_str("UINPUTD: dev init failed\n");
        return 5;
    }

    drv_dma_t dma;
    if (drv_dma_alloc(&dma, 1) != 0) {
        log_str("UINPUTD: dma alloc failed\n");
        return 6;
    }

    virtq_t evq;
    if (virtq_init(&evq, base, 0 /* eventq */, 8, &dma) != 0) {
        drv_mmio_write32(base, VMMIO_QUEUE_SEL, 0);
        log_str("UINPUTD: virtq init failed, num_max=");
        log_dec(drv_mmio_read32(base, VMMIO_QUEUE_NUM_MAX));
        log_str(" pa=");
        log_dec((uint32_t)drv_dma_phys(&dma, 0));
        log_str("\n");
        uinputd_stop(base);
        return 7;
    }

    /* Post all 8 event buffers in the page's data area (queues are
     * live from QUEUE_READY; DRIVER_OK comes after queue setup). */
    uint64_t page_pa = drv_dma_phys(&dma, 0);
    for (uint32_t i = 0; i < 8; i++)
        virtq_post_inbuf(&evq, i, page_pa + evq.buf_off + i * 8, 8);
    vinput_driver_ok(base);
    virtq_notify(&evq);

    a20_handle_t eq;
    if (a20_event_queue_create(&eq) != A20_OK) {
        uinputd_stop(base);
        return 8;
    }
    if (a20_device_bind_irq(g_dev_cap, 0, eq, IRQ_TAG) != A20_OK) {
        log_str("UINPUTD: irq bind failed\n");
        uinputd_stop(base);
        return 9;
    }
    log_str("UINPUTD: irq bound\n");
    log_str("UINPUTD: ready\n");

    for (;;) {
        a20_event_t ev;
        a20_time_t t3 = { .secs = 3, .nsecs = 0 };
        a20_status_t wr = a20_event_wait(eq, t3, &ev);
        if (wr == -A20_ERR_TIMED_OUT) {
            volatile virtq_avail_t *av = virtq_avail(&evq);
            volatile virtq_used_t *us = virtq_used(&evq);
            log_str("UINPUTD: diag avail=");
            log_dec(av->idx);
            log_str(" used=");
            log_dec(us->idx);
            log_str(" last=");
            log_dec(evq.last_used);
            log_str(" intr=");
            log_dec(drv_mmio_read32(base, VMMIO_INTR_STATUS));
            log_str(" pa=");
            log_dec((uint32_t)(page_pa >> 20));
            log_str("M rdy=");
            drv_mmio_write32(base, VMMIO_QUEUE_SEL, 0);
            log_dec(drv_mmio_read32(base, VMMIO_QUEUE_READY));
            log_str("\n");
            continue;
        }
        if (wr < 0)
            continue;
        if (ev.user_data != IRQ_TAG)
            continue;

        virtq_irq_ack(&evq);
        a20_device_irq_ack(g_irq);

        uint32_t id, len;
        while (virtq_poll_used(&evq, &id, &len)) {
            if (len == sizeof(virtio_input_event_t)) {
                volatile virtio_input_event_t *e =
                    (volatile virtio_input_event_t *)(uintptr_t)
                    (drv_dma_va(&dma, 0) + evq.buf_off + id * 8);
                log_str("UINPUTD: ev type=");
                log_dec(e->type);
                log_str(" code=");
                log_dec(e->code);
                log_str(" value=");
                log_dec(e->value);
                log_str("\n");
                if (e->type == EV_KEY && e->value == 1) {
                    uinputd_stop(base);
                    log_str("UINPUTD: PASS\n");
                    return 0;
                }
            }
            /* repost the consumed buffer */
            virtq_post_inbuf(&evq, id, page_pa + evq.buf_off + id * 8, 8);
            virtq_notify(&evq);
        }
    }
}
