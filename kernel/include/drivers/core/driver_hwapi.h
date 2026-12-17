/*
 * A20OS Driver Model — Hardware Access API
 *
 * Arch-independent hardware access primitives.  Drivers include
 * ONLY this header for MMIO/DMA/IRQ — never arch/ headers.
 *
 * Ordinary builds use inline direct accesses with arch-specific barriers.
 * Shared-device platforms may route registers through a logical CPU owner.
 */
#ifndef _DRIVER_HWAPI_H
#define _DRIVER_HWAPI_H

#include "core/types.h"
#include "core/defs.h"
#include "drivers/dma/dma_buffer.h"

/* Platform policy for a shared device address space. Ordinary builds retain
 * the exact direct, inline accesses below. CPU-local APIC/timer accesses do
 * not use this driver HAL and must stay local. */
#ifdef CONFIG_SHARED_MMIO_OWNER
#include "core/shared_mmio.h"
#elif defined(CONFIG_AARCH64)
#include "arch_mmio.h"
#endif

struct device;

/* Relaxed accesses leave ordering to the caller. */
static inline uint32_t readl_relaxed(const volatile void *addr) {
#ifdef CONFIG_SHARED_MMIO_OWNER
    return (uint32_t)shared_mmio_read(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint32_t));
#elif defined(CONFIG_AARCH64)
    return aarch64_mmio_read32(addr);
#else
    return *(volatile const uint32_t *)addr;
#endif
}

static inline void writel_relaxed(uint32_t val, volatile void *addr) {
#ifdef CONFIG_SHARED_MMIO_OWNER
    shared_mmio_write(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint32_t), val);
#elif defined(CONFIG_AARCH64)
    aarch64_mmio_write32(addr, val);
#else
    *(volatile uint32_t *)addr = val;
#endif
}

/* ============================================================
 * MMIO access — direct by default; optional shared owner backend
 * ============================================================ */

static inline uint8_t readb(const volatile void *addr) {
#ifdef CONFIG_SHARED_MMIO_OWNER
    uint8_t val = (uint8_t)shared_mmio_read(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint8_t));
#else
    uint8_t val = *(volatile const uint8_t *)addr;
#endif
    rmb();
    return val;
}

static inline uint16_t readw(const volatile void *addr) {
#ifdef CONFIG_SHARED_MMIO_OWNER
    uint16_t val = (uint16_t)shared_mmio_read(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint16_t));
#else
    uint16_t val = *(volatile const uint16_t *)addr;
#endif
    rmb();
    return val;
}

static inline uint32_t readl(const volatile void *addr) {
    uint32_t val = readl_relaxed(addr);
    rmb();
    return val;
}

static inline uint64_t readq(const volatile void *addr) {
#ifdef CONFIG_SHARED_MMIO_OWNER
    uint64_t val = (uint64_t)shared_mmio_read(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint64_t));
#elif defined(CONFIG_AARCH64)
    uint64_t val = aarch64_mmio_read64(addr);
#else
    uint64_t val = *(volatile const uint64_t *)addr;
#endif
    rmb();
    return val;
}

static inline void writeb(uint8_t val, volatile void *addr) {
    wmb();
#ifdef CONFIG_SHARED_MMIO_OWNER
    shared_mmio_write(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint8_t), val);
#else
    *(volatile uint8_t *)addr = val;
#endif
}

static inline void writew(uint16_t val, volatile void *addr) {
    wmb();
#ifdef CONFIG_SHARED_MMIO_OWNER
    shared_mmio_write(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint16_t), val);
#else
    *(volatile uint16_t *)addr = val;
#endif
}

static inline void writel(uint32_t val, volatile void *addr) {
    wmb();
    writel_relaxed(val, addr);
}

static inline void writeq(uint64_t val, volatile void *addr) {
    wmb();
#ifdef CONFIG_SHARED_MMIO_OWNER
    shared_mmio_write(CONFIG_SHARED_MMIO_OWNER, addr, sizeof(uint64_t), val);
#elif defined(CONFIG_AARCH64)
    aarch64_mmio_write64(addr, val);
#else
    *(volatile uint64_t *)addr = val;
#endif
}

/* Port-mapped I/O. Unsupported architectures return all-ones on reads and
 * ignore writes; drivers must only use ports supplied as RES_IOPORT. */
uint8_t ioport_read8(uint16_t port);
void ioport_write8(uint16_t port, uint8_t value);
uint32_t ioport_read32(uint16_t port);
void ioport_write32(uint16_t port, uint32_t value);

/* ============================================================
 * DMA API — delegates to arch_dma_sync_for_*
 * DRIVER_IRQ_DMA_SEMANTICS: coherent allocations return zeroed CPU addresses
 * with stable dma_handle values; non-coherent arches must implement sync hooks
 * before device ownership changes. IRQ handlers run with board irqchip ack/eoi
 * ordering from driver_irq_dispatch(), and request/free must be paired.
 * DRIVER_DMA_MASK_MODEL: the address mask below constrains what the allocators
 * are allowed to return, so a coherent handle is always one the device can be
 * given.  See the block after the allocators for the full contract.
 * ============================================================ */
void  *dma_alloc_coherent(struct device *dev, size_t size, uint64_t *dma_handle);
void   dma_free_coherent(void *vaddr, size_t size, uint64_t dma_handle);
/* Page-backed physically contiguous allocation for queue/ring hardware whose
 * base address has an alignment requirement stronger than kmalloc provides. */
void  *dma_alloc_coherent_aligned(struct device *dev, size_t size,
                                  size_t alignment, uint64_t *dma_handle);
void   dma_free_coherent_aligned(void *vaddr, size_t size,
                                 uint64_t dma_handle);
void   dma_sync_for_device(void *vaddr, size_t size);
void   dma_sync_for_cpu(void *vaddr, size_t size);

/* ============================================================
 * DMA address mask
 *
 * DRIVER_DMA_MASK_MODEL:
 * - device_t.dma_mask holds the address bits the device's bus-master engine can
 *   be given.  0 means "not declared" and dma_get_mask() reports DMA_MASK_64BIT,
 *   so a device nobody has spoken for yet keeps the whole 64-bit window.
 * - A mask must be a run of low-order ones.  dma_set_mask() rejects anything
 *   else with -EINVAL rather than rounding it up or down: a half-declared window
 *   is how a driver ends up believing it is safe above 4 GiB.
 * - A non-coherent architecture can withhold DMA until cache maintenance has
 *   been authorized. In that state dma_set_mask() returns -EOPNOTSUPP and
 *   both allocators return NULL without allocating or exposing a DMA handle.
 * - The allocators take the device and refuse to return memory it cannot be
 *   given.  dma_alloc_coherent() keeps the kmalloc fast path and only falls
 *   back to physically contiguous pages when the slab block already lands
 *   outside the window; dma_alloc_coherent_aligned() asks the frame allocator
 *   and retries a bounded number of times.  When nothing satisfies the mask,
 *   both return NULL.  NULL is the caller's cue to fail probe -- there is no
 *   bounce path here and no handle is ever silently truncated.
 * - dma_alloc_*_coherent(NULL, ...) means "no device to constrain" and uses the
 *   full 64-bit window. Device drivers pass their discovered device so the
 *   allocation respects its DMA mask.
 * - The free entry points take no device: releasing consults no mask, and the
 *   dma_handle is what pairs an allocation with its release.  Because
 *   dma_alloc_coherent() may hand back either allocator's block and the release
 *   only receives the pointer, dma_free_coherent() asks the slab which one owns
 *   it (kmalloc_owns()) and dispatches: kfree() for a slab or big-alloc block,
 *   pfa_free() by way of dma_free_coherent_aligned() for a frame-allocator
 *   block.  A dma_alloc_coherent() block is released with dma_free_coherent()
 *   and a dma_alloc_coherent_aligned() block with the _aligned pair.
 * - dma_addr_ok()/dma_range_ok() are for the addresses a driver derives itself
 *   (a kmalloc()ed ring, a static context) rather than through the allocators.
 *   A driver that hands out such an address without checking is writing a bus
 *   address the device may not be able to decode.
 * ============================================================ */
#define DMA_MASK_32BIT 0x00000000ffffffffULL
#define DMA_MASK_64BIT 0xffffffffffffffffULL

/* Declare the window this device can be given.  Call it from probe once the
 * hardware capability has been read, before any DMA is allocated. */
int      dma_set_mask(struct device *dev, uint64_t mask);
uint64_t dma_get_mask(const struct device *dev);
/* 1 when @addr / @addr..@addr+@size-1 lie inside dev's window, else 0. */
int      dma_addr_ok(const struct device *dev, uint64_t addr);
int      dma_range_ok(const struct device *dev, uint64_t addr, size_t size);
/* Validate that [@buf, @buf+@bytes) lies in physically contiguous direct-map
 * RAM inside @dev's DMA mask and return its bus address in *@out_dma_addr. */
int      dma_try_direct_buf(const struct device *dev, const void *buf,
                            size_t bytes, uint64_t *out_dma_addr);

/* ============================================================
 * IRQ API — delegates to board irqchip_ops
 * ============================================================ */
typedef int (*irq_handler_t)(int irq, void *priv);

int   request_irq(uint32_t irq, irq_handler_t handler,
                  unsigned long flags, void *priv);
/* priv must match request_irq(). Task context, outside locks needed by the
 * handlers. Detaches the registration and waits for in-progress dispatches. */
void  free_irq(uint32_t irq, void *priv);
/* Task context, outside all locks needed by the handler. Sleeps for complete
 * dispatches (including controller EOI/rearm) without unregistering. Stop
 * the device's interrupt source first: this is not a barrier against future
 * interrupts and does not cancel deferred work. Never call from this IRQ's
 * own handler. Returns -EINVAL for a line outside the IRQ registry. */
int   synchronize_irq(uint32_t irq);
void  irq_enable(uint32_t irq);
void  irq_disable(uint32_t irq);
void  driver_irq_dispatch(uint32_t irq);

/* Reserve @count consecutive IRQ line ids and return the first, or a negative
 * errno.  A message-signalled device puts the returned number straight into
 * its interrupt message, so the ids have to be exclusive rather than routed.
 * The window comes from arch_irq_msix_vector_range(); a platform without one
 * returns -ENOTSUP and the caller keeps its fallback path. */
int   irq_alloc_vectors(unsigned count);
void  irq_free_vectors(uint32_t first, unsigned count);

#define IRQF_TRIGGER_RISING  0x01
#define IRQF_TRIGGER_FALLING 0x02
/* Both the existing registration and the new request must carry IRQF_SHARED
 * for a line to accept additional handlers; dispatch invokes every handler
 * on the line and free_irq() matches priv against primary and shared
 * handlers alike. */
#define IRQF_SHARED          0x04
#define IRQF_NO_AUTO_ENABLE  0x08
/* IRQ_TRIGGER_MODEL:
 *
 * A level-triggered line stays asserted until the device's interrupt source
 * is cleared.  If dispatch hands that line back to the CPU while it is still
 * asserted, the CPU takes the same interrupt again immediately; when the
 * interrupt-return preemption path enables interrupts before entering the
 * scheduler, those deliveries nest interrupt entry on the interrupted task's
 * kernel stack.  Dispatch therefore masks a level line before it calls the
 * handler.  After the handler it either
 *
 *   - unmasks it (the handler quiesced the source), or
 *   - leaves it masked under IRQF_ONESHOT, and the driver unmasks it with
 *     irq_enable() once the work that clears the source has actually run.
 *     This is the required model for a handler that only wakes a thread.
 *
 * arch_irq_line_is_level() answers from the platform's routing knowledge (on
 * x86_64: IOAPIC-routed PCI INTx).  A driver on a platform without that hook
 * declares its own line with IRQF_LEVEL.  Both are advisory to dispatch; a
 * driver that needs the oneshot shape must still say so, because only the
 * driver knows whether it can clear the source inside the handler.
 */
#define IRQF_LEVEL           0x10
#define IRQF_ONESHOT         0x20

/* Weak architecture hook: 1 when @irq is level-triggered.  The default keeps
 * every line edge-triggered, which is the safe answer for a platform that has
 * not described its routing. */
int arch_irq_line_is_level(uint32_t irq);

/* ============================================================
 * Delay / Timer helpers
 * ============================================================ */
void    udelay(unsigned usecs);
void    mdelay(unsigned msecs);
uint64_t clock_get_ticks(void);
uint64_t clock_ticks_per_sec(void);

#endif /* _DRIVER_HWAPI_H */
