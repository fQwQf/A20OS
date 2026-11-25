#define _GNU_SOURCE
#include <assert.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "surface_pcie_smmu.h"
#include "surface_wcn.h"
#include "drivers/core/dma_buffer.h"
#define SMMU 0x09050000UL
#define ECAM 0x3f000000UL
#define BAR  0x10000000UL
#define RAM  0x41000000UL
#define TABLE 0x40000000UL

static FILE *send_wire, *recv_wire;
static pid_t qemu;
static bool drop_cmdq_base, drop_producer;
static bool firmware_dma;
static int fail_allocation = -1;
struct device {int unused;};
struct driver_dma_buffer {void *data; size_t size; uint64_t phys;};
static struct driver_dma_buffer *allocations[130];
static char result[256];

void klog(int level, const char *fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

static uint64_t qtest(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(send_wire, fmt, ap);
    va_end(ap);
    fputc('\n', send_wire);
    fflush(send_wire);
    do {
        assert(fgets(result, sizeof(result), recv_wire));
    } while (!strncmp(result, "IRQ ", 4));
    if (strncmp(result, "OK", 2))
        fprintf(stderr, "qtest rejected request: %s\n", result);
    assert(!strncmp(result, "OK", 2));
    return strtoull(result + 2, NULL, 0);
}

static void shutdown_qemu(void)
{
    if (qemu <= 0)
        return;
    kill(qemu, SIGTERM);
    waitpid(qemu, NULL, 0);
}

static void start_qemu(const char *bios)
{
    int wires[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, wires));
    qemu = fork();
    assert(qemu >= 0);
    if (!qemu) {
        close(wires[0]);
        dup2(wires[1], STDIN_FILENO);
        dup2(wires[1], STDOUT_FILENO);
        close(wires[1]);
        execlp("qemu-system-aarch64", "qemu-system-aarch64", "-machine",
            "virt,gic-version=3,iommu=smmuv3,highmem-ecam=off,highmem-mmio=off,accel=tcg",
            "-m", "256", "-nodefaults", "-display", "none", "-serial", "none",
            "-qtest-log", "/dev/null", "-qtest", "stdio", "-bios", bios,
            "-device", "edu,addr=1,dma_mask=0xffffffff", "-device",
            "edu,addr=2,dma_mask=0xffffffff", NULL);
        _exit(125);
    }
    atexit(shutdown_qemu);
    close(wires[1]);
    send_wire = fdopen(wires[0], "w");
    recv_wire = fdopen(dup(wires[0]), "r");
    assert(send_wire && recv_wire);
}

void udelay(unsigned us) { usleep(us); }

int dma_set_mask(struct device *d, uint64_t mask)
{
    (void)d;
    assert(mask == 0xffffffff);
    return 0;
}

int driver_dma_buffer_create(struct device *d, size_t size, size_t align,
                             struct driver_dma_buffer **out)
{
    (void)d;
    if (fail_allocation == 0) { *out = NULL; return -12; }
    if (fail_allocation > 0) fail_allocation--;
    unsigned n = size == SURFACE_PCIE_DMA_SIZE;
    if (size == SURFACE_PCIE_DMA_BLOCK || (firmware_dma && n == 0))
        for (n = 2; n < 130 && allocations[n]; n++) {}
    assert(n < 130 && !allocations[n]);
    struct driver_dma_buffer *b = calloc(1, sizeof(*b));
    assert(b && !posix_memalign(&b->data, align, size));
    memset(b->data, 0, size);
    b->size = size;
    b->phys = !n ? TABLE : n == 1 ? RAM : RAM + 0x1000000UL + (n - 2) * 0x200000UL;
    allocations[n] = b;
    *out = b;
    return 0;
}

void driver_dma_buffer_put(struct driver_dma_buffer *b)
{
    if (!b)
        return;
    unsigned n;
    for (n = 0; n < 130 && allocations[n] != b; n++) {}
    assert(n < 130);
    allocations[n] = NULL;
    free(b->data);
    free(b);
}
void *driver_dma_buffer_data(const struct driver_dma_buffer *b) { return b->data; }
uint64_t driver_dma_buffer_address(const struct driver_dma_buffer *b) { return b->phys; }
size_t driver_dma_buffer_size(const struct driver_dma_buffer *b) { return b->size; }

void dma_sync_for_device(void *data, size_t size)
{
    if (firmware_dma)
        return;
    if (data != allocations[0]->data) {
        for (unsigned i = 2; i < 130; i++)
            if (allocations[i] && data == allocations[i]->data && size == allocations[i]->size)
                return;
        assert(!"unknown DMA memory");
    }
    const uint8_t *bytes = data;
    for (size_t off = 0; off < size; off += 512) {
        char hex[1025];
        size_t step = size - off > 512 ? 512 : size - off;
        for (size_t n = 0; n < step; n++)
            snprintf(hex + n * 2, 3, "%02x", bytes[off + n]);
        qtest("write 0x%lx %zu 0x%s", TABLE + off, step, hex);
    }
}
void dma_sync_for_cpu(void *data, size_t size)
{
    if (firmware_dma)
        return;
    for (unsigned n = 0; n < 130; n++) {
        struct driver_dma_buffer *b = allocations[n];
        if (!b || (uintptr_t)data < (uintptr_t)b->data) continue;
        size_t offset = (uintptr_t)data - (uintptr_t)b->data;
        if (offset > b->size || size > b->size - offset) continue;
        for (size_t j=0;j<size;j++) {
            uint8_t byte=qtest("readb 0x%lx",b->phys+offset+j);
            ((uint8_t *)data)[j]=byte;
        }
        return;
    }
    assert(!"unknown DMA CPU range");
}
int surface_wcn_try_read32(const volatile void *p, uint32_t *out)
{
    assert(surface_pcie_smmu_read_address((uintptr_t)p - SMMU, 4));
    if (firmware_dma) {
        assert((uintptr_t)p == SMMU);
        return -5;
    }
    *out = qtest("readl 0x%" PRIxPTR, (uintptr_t)p);
    return 0;
}
int surface_wcn_try_read64(const volatile void *p, uint64_t *out)
{
    assert(surface_pcie_smmu_read_address((uintptr_t)p - SMMU, 8));
    *out = qtest("readq 0x%" PRIxPTR, (uintptr_t)p);
    return 0;
}
int surface_wcn_try_write32(volatile void *p, uint32_t value)
{
    assert(!firmware_dma);
    assert(surface_pcie_smmu_write_address((uintptr_t)p - SMMU, 4));
    if (!drop_producer || (uintptr_t)p != SMMU + 0x98)
        qtest("writel 0x%" PRIxPTR " 0x%x", (uintptr_t)p, value);
    return 0;
}
int surface_wcn_try_write64(volatile void *p, uint64_t value)
{
    assert(!firmware_dma);
    assert(surface_pcie_smmu_write_address((uintptr_t)p - SMMU, 8));
    if (!drop_cmdq_base || (uintptr_t)p != SMMU + 0x90)
        qtest("writeq 0x%" PRIxPTR " 0x%" PRIx64, (uintptr_t)p, value);
    return 0;
}

static void edu_init(unsigned slot, unsigned long bar)
{
    unsigned long cfg = ECAM + slot * 0x8000;
    assert(qtest("readl 0x%lx", cfg) == 0x11e81234);
    qtest("writel 0x%lx 0x%lx", cfg + 0x10, bar);
    qtest("writew 0x%lx 6", cfg + 4);
    assert((qtest("readl 0x%lx", bar) & 0xffff) == 0x00ed);
}
static void transfer(unsigned long bar, unsigned long src, unsigned long dst, unsigned cmd)
{
    qtest("writeq 0x%lx 0x%lx", bar + 0x80, src);
    qtest("writeq 0x%lx 0x%lx", bar + 0x88, dst);
    qtest("writeq 0x%lx 8", bar + 0x90);
    qtest("writeq 0x%lx %u", bar + 0x98, cmd);
    for (unsigned i = 0; i < 100; i++) {
        if (!(qtest("readq 0x%lx", bar + 0x98) & 1))
            return;
        usleep(5000);
    }
    assert(!"EDU DMA did not complete");
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    start_qemu(argv[1]);
    edu_init(1, BAR);
    edu_init(2, BAR + 0x100000);
    struct device dev = {0};
    struct surface_pcie_smmu mmu = {0};
    /* Model an enabled UEFI SMMU with inherited interrupt enable. The
     * ordinary attach operation still refuses an active controller. */
    qtest("writel 0x9050044 0x80000000");
    qtest("writel 0x9050050 1");
    qtest("writel 0x9050020 9");
    assert(surface_pcie_smmu_start(&mmu, &dev, (void *)SMMU, 8) == -16);
    int rc = surface_pcie_dma_start(&mmu, &dev, (void *)SMMU, 8);
    assert(!rc && !mmu.firmware_owned && mmu.arena_dma == SURFACE_PCIE_DMA_BASE);
    assert(qtest("readl 0x9050024") == 9 && !qtest("readl 0x9050054"));
    assert(qtest("readl 0x9050044") & (1U<<20));
    puts("PASS: real QEMU SMMUv3 retires enabled firmware controller and IRQs with untranslated DMA aborted");
    fprintf(stderr, "SMMUv3 start=%d ACK=0x%lx GBPA=0x%lx CONS=0x%lx\n", rc,
            (unsigned long)qtest("readl 0x9050024"),
            (unsigned long)qtest("readl 0x9050044"),
            (unsigned long)qtest("readl 0x905009c"));
    assert(!rc);
    qtest("writeq 0x%lx 0x1122334455667788", RAM);
    transfer(BAR, SURFACE_PCIE_DMA_BASE, 0x40000, 1);
    transfer(BAR, 0x40000, SURFACE_PCIE_DMA_BASE + 8, 3);
    assert(qtest("readq 0x%lx", RAM + 8) == 0x1122334455667788ULL);
    puts("PASS: real QEMU SMMUv3 translates EDU DMA via the production page tables");
    transfer(BAR + 0x100000, SURFACE_PCIE_DMA_BASE, 0x40000, 1);
    transfer(BAR + 0x100000, 0x40000, SURFACE_PCIE_DMA_BASE + 16, 3);
    assert(!qtest("readq 0x%lx", RAM + 16));
    transfer(BAR, 0x40000, SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE, 3);
    assert(!qtest("readq 0x%lx", RAM + SURFACE_PCIE_DMA_SIZE));
    puts("PASS: unauthorized requester and unmapped IOVA were denied");
    uint32_t extra;
    assert(!surface_pcie_smmu_alloc(&mmu,&dev,0x200001,&extra));
    assert(extra == SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE && mmu.extra_count == 2);
    qtest("writeq 0x%lx 0x123456789abcdef0", allocations[3]->phys);
    transfer(BAR, extra + 0x200000, 0x40000, 1);
    transfer(BAR, 0x40000, extra + 0x200010, 3);
    assert(qtest("readq 0x%lx", allocations[3]->phys+0x10) == 0x123456789abcdef0ULL);
    uint64_t reread=0;
    assert(!surface_pcie_smmu_read(&mmu,extra+0x200010,&reread,sizeof(reread)));
    assert(reread==0x123456789abcdef0ULL);
    puts("PASS: added contiguous IOVA spans separate physical blocks and permits bidirectional DMA");
    fail_allocation = 1;
    assert(surface_pcie_smmu_alloc(&mmu,&dev,0x400001,&extra) == -12);
    assert(!extra && mmu.extra_count == 2 && !allocations[4]);
    fail_allocation = -1;
    for (unsigned i=0;i<18;i++)
        assert(!surface_pcie_smmu_alloc(&mmu,&dev,1,&extra));
    assert(mmu.command_prod == 9);
    qtest("writeq 0x%lx 0xfedcba9876543210", allocations[21]->phys);
    transfer(BAR, extra, 0x40000, 1);
    transfer(BAR, 0x40000, extra + 8, 3);
    assert(qtest("readq 0x%lx", allocations[21]->phys+8) == 0xfedcba9876543210ULL);
    assert(surface_pcie_smmu_alloc(&mmu,&dev,(size_t)-1,&extra) == -28 && !extra);
    puts("PASS: allocation failure rolls back before publication, command ring wraps and bounds hold");
    drop_producer = true;
    assert(surface_pcie_smmu_alloc(&mmu,&dev,1,&extra) == -110);
    assert(!extra && mmu.failed && mmu.extra_count == 21 && allocations[22]);
    assert(surface_pcie_smmu_alloc(&mmu,&dev,1,&extra) == -19);
    drop_producer = false;
    puts("PASS: failed invalidation pins backing memory and blocks further allocation");

    assert(!surface_pcie_smmu_stop(&mmu));
    for (unsigned i=0;i<130;i++) assert(!allocations[i]);
    assert(!qtest("readl 0x9050024"));
    assert(qtest("readl 0x9050044") & (1 << 20));
    transfer(BAR, 0x40000, RAM + 24, 3);
    assert(!qtest("readq 0x%lx", RAM + 24));
    puts("PASS: stop restored the disabled controller and blocked untranslated writes");

    assert(!surface_pcie_dma_start(&mmu, &dev, (void *)SMMU, 8));
    assert(!surface_pcie_smmu_alloc(&mmu, &dev, 1, &extra));
    unsigned checkpoint = mmu.extra_count;
    assert(!surface_pcie_smmu_alloc(&mmu, &dev, 1, &extra));
    uint64_t released = allocations[3]->phys;
    qtest("writeq 0x%lx 0", released);
    assert(!surface_pcie_smmu_release_unpublished(&mmu, checkpoint));
    assert(mmu.extra_count == 1 && allocations[2] && !allocations[3]);
    transfer(BAR, 0x40000, extra, 3);
    assert(!qtest("readq 0x%lx", released));
    assert(!surface_pcie_smmu_stop(&mmu));
    puts("PASS: rollback revokes unpublished IOVA without freeing prior DMA buffers");

    drop_cmdq_base = true;
    assert(surface_pcie_dma_start(&mmu, &dev, (void *)SMMU, 8) == -5);
    assert(!mmu.firmware_owned && !allocations[0] && !allocations[1] &&
           !qtest("readl 0x9050024"));
    puts("PASS: ignored CMDQ_BASE write prevents activation");

    firmware_dma = true;
    assert(!surface_pcie_dma_start(&mmu, &dev, (void *)SMMU, 8));
    assert(mmu.firmware_owned && mmu.arena_dma == RAM && !mmu.programmed);
    const size_t region_bytes = 0x800001;
    assert(!surface_pcie_smmu_alloc(&mmu, &dev, region_bytes, &extra));
    assert(extra == allocations[2]->phys && mmu.extra_count == 1);
    assert(surface_pcie_dma_blocks_free(&mmu) == SURFACE_PCIE_DMA_EXTRA_BLOCKS - 5);
    uint32_t marker = 0xbaadf00d;
    uint32_t observed = 0;
    assert(!surface_pcie_smmu_write(&mmu, extra + region_bytes - 4, &marker, 4));
    assert(!surface_pcie_smmu_read(&mmu, extra + region_bytes - 4, &observed, 4));
    assert(observed == marker);
    assert(surface_pcie_smmu_read(&mmu, extra + region_bytes - 3, &observed, 4) == -22);
    assert(!surface_pcie_smmu_alloc(&mmu, &dev, 1, &extra));
    assert(!surface_pcie_smmu_release_unpublished(&mmu, 1));
    assert(mmu.extra_count == 1 && allocations[2] && !allocations[3]);
    assert(surface_pcie_dma_blocks_free(&mmu) == SURFACE_PCIE_DMA_EXTRA_BLOCKS - 5);
    assert(!surface_pcie_smmu_stop(&mmu));
    assert(!mmu.arena_dma && !mmu.firmware_owned && !allocations[1] && !allocations[2]);
    puts("PASS: firmware-owned DMA never touches SMMU configuration and retains exact buffer bounds");
}
