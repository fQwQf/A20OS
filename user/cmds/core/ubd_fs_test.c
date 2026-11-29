/*
 * ubd_fs_test — filesystem-level proof + throughput for the user-space
 * virtio-blk driver (M4, mainstream hybrid form).
 *
 * Spawns ubd-rv.a20drv (which attaches its ring to the kernel block proxy and
 * lets the kernel choose the mountpoint), then:
 *   1. verifies big.bin exists in the configured /ubd or the dynamic
 *      /udisk<instance> mount (filesystem read through the driver);
 *   2. reads it 5x, reporting MB/s — the first read is cold (through the
 *      user driver), later reads should be page-cache warm (the kernel
 *      page cache absorbs the user-driver path, the mainstream claim).
 */
#define _GNU_SOURCE
#include "../../liba20rt/a20_arch.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

#define BIG_SIZE  (4u * 1024 * 1024)
#define READS     5
#define CHUNK     (1024u * 1024)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The kernel honors a20.udisk.mount= when present and otherwise mounts each
 * backend at /udisk<instance>.  Probe both contracts so the test does not
 * depend on a singleton mount path. */
static const char *find_big(int tries)
{
    static const char *const candidates[] = {
        "/ubd/big.bin", "/udisk1/big.bin", "/udisk2/big.bin",
        "/udisk3/big.bin", "/udisk4/big.bin",
    };
    for (int i = 0; i < tries; i++) {
        for (unsigned c = 0; c < sizeof(candidates) / sizeof(candidates[0]); c++) {
            struct stat st;
            if (stat(candidates[c], &st) == 0)
                return candidates[c];
        }
        usleep(20000);
    }
    return NULL;
}

int main(void)
{
    /* 1. The unified driver manager owns the ubd service and injects its
     *    device capability through StartInfo; this test only observes the
     *    resulting mount, it never starts the hardware service itself. */
    const char *big_path = find_big(1000);

    /* 2. The chosen mount must be present after the driver attaches. */
    if (!big_path) {
        printf("UBD_FS: FAIL big.bin not visible\n");
        return 1;
    }
    printf("UBD_FS: %s mounted, big.bin present (size=%u)\n", big_path,
           BIG_SIZE);

    /* 3. Read it repeatedly, timing each pass. */
    static char buf[CHUNK];
    uint64_t best = ~0ull;
    for (int pass = 0; pass < READS; pass++) {
        printf("UBD_FS: pass#%d open %s\n", pass + 1, big_path);
        fflush(stdout);
        int fd = open(big_path, O_RDONLY);
        if (fd < 0) {
            printf("UBD_FS: FAIL open\n");
            return 2;
        }
        printf("UBD_FS: pass#%d fd=%d reading\n", pass + 1, fd);
        fflush(stdout);
        uint64_t t0 = now_ns();
        uint64_t total = 0;
        int ok = 1;
        while (total < BIG_SIZE) {
            ssize_t n = read(fd, buf, CHUNK);
            if (n <= 0) { ok = 0; break; }
            total += (uint64_t)n;
        }
        close(fd);
        uint64_t dt = now_ns() - t0;
        uint64_t mb_s = dt ? (total / 1000000) * 1000000000ull / dt : 0;
        if (ok && dt < best) best = dt;
        printf("UBD_FS: read#%d %llu MiB in %llu ms (%llu MiB/s)%s\n",
               pass + 1,
               (unsigned long long)(total >> 20),
               (unsigned long long)(dt / 1000000),
               (unsigned long long)mb_s,
               ok ? "" : " ERROR");
        if (!ok) return 3;
    }
    if (best == ~0ull) return 4;

    printf("UBD_FS: PASS (best full read %llu ms)\n",
           (unsigned long long)(best / 1000000));
    return 0;
}
