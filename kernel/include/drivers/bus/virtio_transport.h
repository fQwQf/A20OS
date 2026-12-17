#ifndef _VIRTIO_TRANSPORT_H
#define _VIRTIO_TRANSPORT_H

#include "core/types.h"

/* ============================================================
 * VirtIO Transport Abstraction
 *
 * Decouples the virtio-blk driver from the underlying transport
 * (MMIO on RISC-V, PCI modern on LoongArch).  The driver calls
 * read32/write32 through function pointers; the arch layer
 * provides the implementation; buses publish devices before driver binding.
 *
 * Register offsets passed to read32/write32 are the MMIO-style
 * offsets (VIRTIO_MMIO_* defines from virtio_blk.h).  The
 * transport internally translates them to the correct BAR +
 * offset for PCI, or does a plain memory access for MMIO.
 * ============================================================ */

#define VIRTIO_TRANSPORT_MAX_SHM 4U

typedef struct virtio_shm_region {
    uint64_t paddr;
    uint64_t length;
    uint8_t  id;
    uint8_t  valid;
} virtio_shm_region_t;

typedef struct virtio_transport {
    /* Read / write a 32-bit register (MMIO-style offset). */
    uint32_t (*read32)(struct virtio_transport *t, uint32_t off);
    void     (*write32)(struct virtio_transport *t, uint32_t off, uint32_t val);

    /* Optional byte-granular register access for VirtIO device-specific
     * configuration fields whose config_len may not be 4-byte aligned
     * (e.g. virtio-input EV_KEY bitmaps). NULL falls back to read32/write32. */
    uint8_t  (*read8)(struct virtio_transport *t, uint32_t off);
    void     (*write8)(struct virtio_transport *t, uint32_t off, uint8_t val);

    /* Transport-private data (e.g. MMIO base or PCI BAR info). */
    void    *priv;

    /* Set by arch probe: 1 = legacy virtio (PFN-based queue setup). */
    int      legacy;

    /* Platform IRQ line for this device, or -1 if not IRQ-driven. */
    int      irq;

    /* 1 when the IRQ is a shareable PCI INTx line: the driver must pass
     * IRQF_SHARED at registration so several functions on one GSI can
     * coexist, and must keep device-level interrupts disabled when the
     * registration failed (a source without a handler would hold the
     * shared level line asserted forever). */
    int      shared_irq;

    /* Optional message-signalled interrupt hooks, supplied by a transport
     * whose medium can carry one (PCI).  NULL elsewhere.  The split is
     * deliberate: msix_prepare() reserves and programs but leaves every
     * vector masked, so the driver can register its handlers on the
     * returned lines, and only then call msix_arm() to let the device
     * deliver.  A driver that skips the arm step leaves the device silent
     * rather than posting a message nothing is listening for. */
    int  (*msix_prepare)(struct virtio_transport *t, unsigned vectors);
    void (*msix_arm)(struct virtio_transport *t);
    void (*msix_teardown)(struct virtio_transport *t);

    /* First driver IRQ line id and the count, valid only after a successful
     * msix_prepare().  -1/0 when the device is not on message-signalled
     * interrupts and irq/shared_irq still describe it. */
    int  msix_base;
    int  msix_vectors;

    /* VirtIO shared memory regions (PCI SHARED_MEMORY_CFG or MMIO SHM). */
    virtio_shm_region_t shm[VIRTIO_TRANSPORT_MAX_SHM];
} virtio_transport_t;

/* Task context, outside spinlocks. Caller owns the transport and excludes
 * submissions/reinitialization for the whole call. Write status=0 and wait
 * for status readback=0 (Virtio 1.3 sections 2.4 and 4.1.4.3.2).
 * timeout_ms is 1..1000; an independent poll budget also bounds early boot
 * and a stalled clock. Failure never authorizes queue/storage/IRQ release;
 * retain the instance and retry under its native device remove protocol.
 * Does not drain software callers, unregister IRQs, or free the transport. */
int virtio_transport_reset(virtio_transport_t *transport, uint32_t timeout_ms);

#endif /* _VIRTIO_TRANSPORT_H */
