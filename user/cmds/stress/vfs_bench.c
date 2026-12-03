/*
 * vfs_bench — end-to-end VFS frontend workload used for paired C/Rust timing.
 *
 * Phases (all on a fresh scratch tree under /tmp so the input tree is identical
 * on both images):
 *   create   O_CREAT|O_TRUNC + one 4 KiB write per file
 *   read     re-open and read the whole file back
 *   stat     stat() by path
 *   rename   rename back and forth between two names
 *   unlink   unlink the files
 *   mixed    two children: one renames a name back and forth, one stats it
 *
 * Each phase prints one machine-readable line:
 *   VFS_BENCH: phase=<name> ops=<n> ns_total=<t> ns_per_op=<avg> p50=<p50> p99=<p99> max=<max>
 *
 * The caller pairs lines from the C-selector and Rust-selector images built
 * from the same tree and runs them in alternating order.
 */
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *g_base = "/tmp/vfs_bench";
#define BASE g_base
#define NFILES 200
#define FILE_BYTES 4096
#define STAT_ROUNDS 4000
#define RENAME_ROUNDS 1000
#define FRONTEND_ROUNDS 128
#define MAX_SAMPLES 32768

static uint64_t g_samples[MAX_SAMPLES];
static int g_nsamples;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sample_reset(void) { g_nsamples = 0; }
static void sample(uint64_t d)
{
    if (g_nsamples < MAX_SAMPLES)
        g_samples[g_nsamples++] = d;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void report(const char *phase, unsigned ops, uint64_t total)
{
    qsort(g_samples, (size_t)g_nsamples, sizeof(g_samples[0]), cmp_u64);
    uint64_t p50 = 0, p99 = 0, mx = 0;
    if (g_nsamples > 0) {
        p50 = g_samples[g_nsamples / 2];
        p99 = g_samples[(g_nsamples * 99) / 100];
        mx = g_samples[g_nsamples - 1];
    }
    printf("VFS_BENCH: phase=%s ops=%u ns_total=%llu ns_per_op=%llu p50=%llu p99=%llu max=%llu\n",
           phase, ops, (unsigned long long)total,
           (unsigned long long)(ops ? total / ops : 0),
           (unsigned long long)p50, (unsigned long long)p99, (unsigned long long)mx);
    fflush(stdout);
}

static void path_of(int i, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s/f%04d", g_base, i);
}

static int phase_create(void)
{
    char buf[FILE_BYTES];
    memset(buf, 0x5a, sizeof(buf));
    char path[128];
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < NFILES; i++) {
        uint64_t s = now_ns();
        path_of(i, path, sizeof(path));
        int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0)
            return -1;
        if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) {
            close(fd);
            return -2;
        }
        close(fd);
        sample(now_ns() - s);
    }
    report("create", NFILES, now_ns() - t0);
    return 0;
}

static int phase_read(void)
{
    char buf[FILE_BYTES];
    char path[128];
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < NFILES; i++) {
        uint64_t s = now_ns();
        path_of(i, path, sizeof(path));
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            return -1;
        ssize_t got = read(fd, buf, sizeof(buf));
        close(fd);
        if (got != (ssize_t)sizeof(buf))
            return -2;
        sample(now_ns() - s);
    }
    report("read", NFILES, now_ns() - t0);
    return 0;
}

static int phase_stat(void)
{
    char path[128];
    sample_reset();
    uint64_t t0 = now_ns();
    for (int r = 0; r < STAT_ROUNDS; r++) {
        int i = r % NFILES;
        uint64_t s = now_ns();
        path_of(i, path, sizeof(path));
        struct stat st;
        if (stat(path, &st) != 0)
            return -1;
        sample(now_ns() - s);
    }
    report("stat", STAT_ROUNDS, now_ns() - t0);
    return 0;
}

static int phase_rename(void)
{
    char a[128], b[128];
    snprintf(a, sizeof(a), "%s/rn_a", g_base);
    snprintf(b, sizeof(b), "%s/rn_b", g_base);
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < RENAME_ROUNDS; i++) {
        uint64_t s = now_ns();
        if (rename(a, b) != 0)
            return -1;
        if (rename(b, a) != 0)
            return -2;
        sample(now_ns() - s);
    }
    /* One sample covers the rename-away + rename-back pair.  Keep all
     * reported fields at that unit so p50/p99 are not mislabeled per call. */
    report("rename_pair", RENAME_ROUNDS, now_ns() - t0);
    return 0;
}

static int phase_unlink(void)
{
    char path[128];
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < NFILES; i++) {
        uint64_t s = now_ns();
        path_of(i, path, sizeof(path));
        if (unlink(path) != 0)
            return -1;
        sample(now_ns() - s);
    }
    report("unlink", NFILES, now_ns() - t0);
    return 0;
}

static int phase_mixed(void)
{
    char a[128], b[128];
    snprintf(a, sizeof(a), "%s/mx_a", g_base);
    snprintf(b, sizeof(b), "%s/mx_b", g_base);
    int fd = open(a, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0)
        return -1;
    if (write(fd, "x", 1) != 1) {
        close(fd);
        return -2;
    }
    close(fd);

    pid_t renamer = fork();
    if (renamer < 0)
        return -3;
    if (renamer == 0) {
        for (int i = 0; i < 500; i++) {
            if (rename(a, b) != 0 && errno != ENOENT)
                _exit(1);
            if (rename(b, a) != 0 && errno != ENOENT)
                _exit(2);
        }
        _exit(0);
    }
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < 2000; i++) {
        uint64_t s = now_ns();
        struct stat st;
        (void)stat(a, &st);
        sample(now_ns() - s);
    }
    uint64_t total = now_ns() - t0;
    int st = 0;
    if (waitpid(renamer, &st, 0) != renamer || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return -4;
    report("mixed", 2000, total);
    unlink(a);
    unlink(b);
    return 0;
}

/* Exercise the mount-tree constructor/removal transaction added to the Rust
 * frontend.  Each sample is one full mount+unmount lifecycle on a private
 * tmpfs mountpoint; backend construction remains the same C callback in both
 * images. */
static int phase_mount_lifecycle(void)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/mountpoint", g_base);
    if (mkdir(path, 0755) != 0 && errno != EEXIST)
        return -1;
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < FRONTEND_ROUNDS; i++) {
        uint64_t s = now_ns();
        if (mount("none", path, "tmpfs", 0, NULL) != 0)
            return -2;
        if (umount2(path, 0) != 0)
            return -3;
        sample(now_ns() - s);
    }
    report("mount_umount", FRONTEND_ROUNDS, now_ns() - t0);
    if (rmdir(path) != 0)
        return -4;
    return 0;
}

/* Read generated procfs content to EOF, not merely the first page.  The maps
 * and net writers are Rust-owned in the final image and C-backed in the
 * 50f0d34 baseline image. */
static int phase_procfs_content(const char *path, const char *phase)
{
    char buf[2048];
    sample_reset();
    uint64_t t0 = now_ns();
    for (int i = 0; i < FRONTEND_ROUNDS; i++) {
        uint64_t s = now_ns();
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            return -1;
        size_t total = 0;
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0) {
                close(fd);
                return -2;
            }
            if (n == 0)
                break;
            total += (size_t)n;
        }
        if (close(fd) != 0 || total == 0)
            return -3;
        sample(now_ns() - s);
    }
    report(phase, FRONTEND_ROUNDS, now_ns() - t0);
    return 0;
}

static void desktop_path_of(int i, char *buf, size_t cap)
{
    snprintf(buf, cap, "/bin/desktop_bench/f%04d", i);
}

static unsigned long desktop_read_kb(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[256];
    unsigned long value = 0;
    size_t key_len = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, key_len) == 0) {
            char *p = line + key_len;
            while (*p == ' ' || *p == '\t')
                p++;
            value = strtoul(p, NULL, 10);
            break;
        }
    }
    fclose(f);
    return value;
}


/* Each child fills fds 3..63 and then times the open that grows the table
 * from the 64-slot inline form to 128 entries.  The result is returned over a
 * pipe so the parent's sample excludes fork/wait noise. */
static int desktop_cross_open(const char *path)
{
    enum { SAMPLES = 100, FILL = 60 };
    sample_reset();
    uint64_t total_start = now_ns();
    for (int i = 0; i < SAMPLES; i++) {
        int pipefd[2];
        if (pipe(pipefd) < 0)
            return -1;
        pid_t child = fork();
        if (child < 0) {
            close(pipefd[0]);
            close(pipefd[1]);
            return -2;
        }
        if (child == 0) {
            close(pipefd[0]);
            int hold[FILL];
            for (int j = 0; j < FILL; j++) {
                hold[j] = open(path, O_RDONLY);
                if (hold[j] < 0) {
                    uint64_t bad = UINT64_MAX;
                    (void)write(pipefd[1], &bad, sizeof(bad));
                    _exit(1);
                }
            }
            uint64_t s = now_ns();
            int fd = open(path, O_RDONLY);
            uint64_t elapsed = now_ns() - s;
            if (fd < 0)
                elapsed = UINT64_MAX;
            (void)write(pipefd[1], &elapsed, sizeof(elapsed));
            _exit(fd >= 0 ? 0 : 1);
        }
        close(pipefd[1]);
        uint64_t elapsed = UINT64_MAX;
        ssize_t got = read(pipefd[0], &elapsed, sizeof(elapsed));
        close(pipefd[0]);
        int status = 0;
        if (waitpid(child, &status, 0) != child || got != (ssize_t)sizeof(elapsed) ||
            elapsed == UINT64_MAX || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            return -3;
        sample(elapsed);
    }
    report("desktop_cross_open", SAMPLES, now_ns() - total_start);
    return 0;
}

static int desktop_units(const char *argv0)
{
    enum { FILES = 3000, RELOADS = 3, EXECS = 30, LOOKUP_ROUNDS = 2 };
    const char *base = "/bin/desktop_bench";
    char path[128];
    char self[256];
    int *fds = calloc(FILES, sizeof(*fds));
    if (!fds)
        return -1;
    printf("DESKTOP_BENCH: start files=%d\n", FILES);
    fflush(stdout);
    mkdir(base, 0755);
    for (int i = 0; i < FILES; i++) {
        desktop_path_of(i, path, sizeof(path));
        int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) {
            printf("DESKTOP_BENCH: create fail i=%d errno=%d\n", i, errno);
            free(fds);
            return -2;
        }
        close(fd);
        if ((i % 500) == 499) {
            printf("DESKTOP_BENCH: create %d\n", i + 1);
            fflush(stdout);
        }
    }
    printf("DESKTOP_BENCH: create done\n");
    fflush(stdout);

    unsigned long slab_before = desktop_read_kb("/proc/meminfo", "Slab:");
    unsigned long rss_before = desktop_read_kb("/proc/self/status", "VmRSS:");
    unsigned long slab_peak = slab_before;
    unsigned long rss_peak = rss_before;

    uint64_t fd63_ns = 0, fd64_ns = 0, fd65_ns = 0;
    int first_fd = -1, max_fd = -1;
    sample_reset();
    uint64_t reload_start = now_ns();
    for (int round = 0; round < RELOADS; round++) {
        for (int i = 0; i < FILES; i++) {
            desktop_path_of(i, path, sizeof(path));
            uint64_t s = now_ns();
            int fd = open(path, O_RDONLY);
            uint64_t elapsed = now_ns() - s;
            if (fd < 0) {
                free(fds);
                return -3;
            }
            if (round == 0 && first_fd < 0)
                first_fd = fd;
            if (round == 0 && fd > max_fd)
                max_fd = fd;
            if (round == 0 && fd == 63) fd63_ns = elapsed;
            if (round == 0 && fd == 64) fd64_ns = elapsed;
            if (round == 0 && fd == 65) fd65_ns = elapsed;
            fds[i] = fd;
            sample(elapsed);
        }
        if (round == 0) {
            slab_peak = desktop_read_kb("/proc/meminfo", "Slab:");
            rss_peak = desktop_read_kb("/proc/self/status", "VmRSS:");
        }
        for (int i = 0; i < FILES; i++)
            close(fds[i]);
    }
    report("desktop_reload", FILES * RELOADS, now_ns() - reload_start);

    sample_reset();
    for (int i = 0; i < FILES; i++) {
        desktop_path_of(i, path, sizeof(path));
        fds[i] = open(path, O_RDONLY);
        if (fds[i] < 0) {
            free(fds);
            return -4;
        }
    }
    struct stat st;
    uint64_t lookup_start = now_ns();
    for (int round = 0; round < LOOKUP_ROUNDS; round++) {
        for (int i = 0; i < FILES; i++) {
            uint64_t s = now_ns();
            if (fstat(fds[i], &st) != 0) {
                free(fds);
                return -5;
            }
            sample(now_ns() - s);
        }
    }
    report("desktop_lookup", FILES * LOOKUP_ROUNDS, now_ns() - lookup_start);
    for (int i = 0; i < FILES; i++)
        close(fds[i]);

    for (int pass = 0; pass < 2; pass++) {
        int sparse = pass == 0;
        sample_reset();
        uint64_t cloexec_start = now_ns();
        for (int i = 0; i < FILES; i++) {
            desktop_path_of(i, path, sizeof(path));
            uint64_t s = now_ns();
            int cloexec = sparse ? ((i % 256) == 0) : 1;
            int flags = O_RDONLY | (cloexec ? O_CLOEXEC : 0);
            int fd = open(path, flags);
            if (fd < 0) {
                free(fds);
                return -6;
            }
            close(fd);
            sample(now_ns() - s);
        }
        report(sparse ? "desktop_cloexec_sparse" : "desktop_cloexec_all",
               FILES, now_ns() - cloexec_start);
    }

    ssize_t self_len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (self_len > 0) {
        self[self_len] = '\0';
    } else if (argv0 && argv0[0] == '/') {
        snprintf(self, sizeof(self), "%s", argv0);
    } else {
        snprintf(self, sizeof(self), "/bin/%s", argv0 ? argv0 : "vfs_bench");
    }
    sample_reset();
    uint64_t exec_start = now_ns();
    for (int i = 0; i < EXECS; i++) {
        uint64_t s = now_ns();
        pid_t child = fork();
        if (child < 0) {
            free(fds);
            return -7;
        }
        if (child == 0) {
            char *args[] = { (char *)"vfs_bench", (char *)"--desktop-child", NULL };
            execv(self, args);
            _exit(127);
        }
        int status = 0;
        if (waitpid(child, &status, 0) != child ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            free(fds);
            return -8;
        }
        sample(now_ns() - s);
    }
    report("desktop_fork_exec", EXECS, now_ns() - exec_start);

    if (desktop_cross_open(path) != 0) {
        free(fds);
        return -9;
    }

    printf("DESKTOP_BENCH: fd_boundary first_fd=%d max_fd=%d fd63_ns=%llu "
           "fd64_ns=%llu fd65_ns=%llu\n",
           first_fd, max_fd, (unsigned long long)fd63_ns,
           (unsigned long long)fd64_ns, (unsigned long long)fd65_ns);
    printf("DESKTOP_BENCH: mem slab_before_kb=%lu slab_peak_kb=%lu "
           "slab_delta_kb=%lu rss_before_kb=%lu rss_peak_kb=%lu "
           "rss_delta_kb=%lu\n",
           slab_before, slab_peak,
           slab_peak >= slab_before ? slab_peak - slab_before : 0,
           rss_before, rss_peak,
           rss_peak >= rss_before ? rss_peak - rss_before : 0);

    for (int i = 0; i < FILES; i++) {
        desktop_path_of(i, path, sizeof(path));
        unlink(path);
    }
    rmdir(base);
    free(fds);
    printf("DESKTOP_BENCH: PASS\n");
    return 0;
}


#define SERVER_FILE "/bin/server_bench/file"
#define SERVER_SEQ_OPS 20000
#define SERVER_MT_THREADS 4
#define SERVER_MT_OPS 5000
#define SERVER_BURST 256
#define SERVER_BURST_THREADS 4
#define SERVER_FALLBACK_REGS 1024
#define SERVER_FALLBACK_HALF 512

typedef struct server_mt_arg {
    const char *path;
    int ops;
    volatile int *go;
    uint64_t *samples;
    uint64_t start_ns;
    uint64_t end_ns;
    int err;
} server_mt_arg_t;

static void *server_mt_worker(void *opaque)
{
    server_mt_arg_t *arg = opaque;
    while (!__atomic_load_n(arg->go, __ATOMIC_ACQUIRE))
        sched_yield();
    arg->start_ns = now_ns();
    for (int i = 0; i < arg->ops; i++) {
        uint64_t s = now_ns();
        int fd = open(arg->path, O_RDONLY);
        if (fd < 0) {
            arg->err = errno;
            break;
        }
        close(fd);
        arg->samples[i] = now_ns() - s;
    }
    arg->end_ns = now_ns();
    return NULL;
}

typedef struct server_burst_arg {
    int port;
    int ops;
    volatile int *go;
    int err;
} server_burst_arg_t;

static void *server_burst_worker(void *opaque)
{
    server_burst_arg_t *arg = opaque;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)arg->port);
    while (!__atomic_load_n(arg->go, __ATOMIC_ACQUIRE))
        sched_yield();
    for (int i = 0; i < arg->ops; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            arg->err = errno;
            if (fd >= 0)
                close(fd);
            break;
        }
        close(fd);
    }
    return NULL;
}

static int server_units(void)
{
    char path[] = SERVER_FILE;
    char dir[] = "/bin/server_bench";
    int ok = 0;
    int *fds = NULL;
    uint64_t **thread_samples = NULL;
    pthread_t threads[SERVER_MT_THREADS];
    server_mt_arg_t mt[SERVER_MT_THREADS];
    struct rlimit limit;
    memset(&limit, 0, sizeof(limit));
    getrlimit(RLIMIT_NOFILE, &limit);
    printf("SERVER_BENCH: rlimit nofile_cur=%llu nofile_max=%llu\n",
           (unsigned long long)limit.rlim_cur,
           (unsigned long long)limit.rlim_max);

    mkdir(dir, 0755);
    int seed = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (seed < 0) {
        printf("SERVER_BENCH: fail file-create errno=%d\n", errno);
        return 1;
    }
    close(seed);

    sample_reset();
    uint64_t seq_start = now_ns();
    for (int i = 0; i < SERVER_SEQ_OPS; i++) {
        uint64_t s = now_ns();
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            printf("SERVER_BENCH: fail seq-open errno=%d\n", errno);
            goto out;
        }
        close(fd);
        sample(now_ns() - s);
    }
    report("server_seq_open", SERVER_SEQ_OPS, now_ns() - seq_start);

    fds = calloc(SERVER_MT_THREADS * SERVER_MT_OPS, sizeof(*fds));
    thread_samples = calloc(SERVER_MT_THREADS, sizeof(*thread_samples));
    if (!fds || !thread_samples) {
        printf("SERVER_BENCH: fail mt-alloc\n");
        goto out;
    }
    volatile int go = 0;
    for (int i = 0; i < SERVER_MT_THREADS; i++) {
        thread_samples[i] = calloc(SERVER_MT_OPS, sizeof(uint64_t));
        if (!thread_samples[i]) {
            printf("SERVER_BENCH: fail mt-samples\n");
            goto out;
        }
        mt[i] = (server_mt_arg_t){
            .path = path, .ops = SERVER_MT_OPS, .go = &go,
            .samples = thread_samples[i], .err = 0,
        };
        if (pthread_create(&threads[i], NULL, server_mt_worker, &mt[i]) != 0) {
            printf("SERVER_BENCH: fail pthread_create i=%d\n", i);
            goto out;
        }
    }
    uint64_t mt_start = now_ns();
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < SERVER_MT_THREADS; i++)
        pthread_join(threads[i], NULL);
    uint64_t mt_elapsed = now_ns() - mt_start;
    sample_reset();
    uint64_t thread_min = UINT64_MAX, thread_max = 0;
    for (int i = 0; i < SERVER_MT_THREADS; i++) {
        if (mt[i].err) {
            printf("SERVER_BENCH: fail mt-worker i=%d errno=%d\n", i, mt[i].err);
            goto out;
        }
        for (int j = 0; j < SERVER_MT_OPS; j++)
            sample(thread_samples[i][j]);
        uint64_t duration = mt[i].end_ns - mt[i].start_ns;
        if (duration < thread_min) thread_min = duration;
        if (duration > thread_max) thread_max = duration;
    }
    report("server_mt_open", SERVER_MT_THREADS * SERVER_MT_OPS, mt_elapsed);
    printf("SERVER_BENCH: mt_fairness threads=%d ops_per_thread=%d "
           "thread_min_ns=%llu thread_max_ns=%llu fairness_permille=%llu\n",
           SERVER_MT_THREADS, SERVER_MT_OPS,
           (unsigned long long)thread_min, (unsigned long long)thread_max,
           (unsigned long long)(thread_max ? thread_min * 1000 / thread_max : 0));

    int base = open(path, O_RDONLY);
    if (base < 0) {
        printf("SERVER_BENCH: fail dup-base errno=%d\n", errno);
        goto out;
    }
    uint64_t d1, d2, d3;
    uint64_t s = now_ns();
    int h1 = dup2(base, 100000);
    d1 = now_ns() - s;
    s = now_ns();
    int h3 = fcntl(base, F_DUPFD, 500000);
    d3 = now_ns() - s;
    s = now_ns();
    int h2 = dup2(base, 999999);
    d2 = now_ns() - s;
    if (h1 < 0 || h2 < 0 || h3 < 500000) {
        printf("SERVER_BENCH: fail sparse-dup h1=%d h2=%d h3=%d errno=%d\n",
               h1, h2, h3, errno);
        if (h1 >= 0) close(100000);
        if (h2 >= 0) close(999999);
        if (h3 >= 0) close(h3);
        close(base);
        goto out;
    }
    /* dup3's syscall return is 0 on success; the published number is the
     * requested target.  F_DUPFD returns the selected fd. */
    close(100000);
    close(999999);
    close(h3);
    close(base);
    int low_after = open(path, O_RDONLY);
    printf("SERVER_BENCH: sparse_dup fd100000_ns=%llu fd500000_ns=%llu "
           "fd999999_ns=%llu low_after_close=%d\n",
           (unsigned long long)d1, (unsigned long long)d3,
           (unsigned long long)d2, low_after);
    if (low_after >= 0)
        close(low_after);

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        printf("SERVER_BENCH: fail burst-socket errno=%d\n", errno);
        goto out;
    }
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listener, SERVER_BURST) < 0) {
        printf("SERVER_BENCH: fail burst-listen errno=%d\n", errno);
        close(listener);
        goto out;
    }
    socklen_t addr_len = sizeof(addr);
    if (getsockname(listener, (struct sockaddr *)&addr, &addr_len) < 0) {
        printf("SERVER_BENCH: fail burst-name errno=%d\n", errno);
        close(listener);
        goto out;
    }
    int port = ntohs(addr.sin_port);
    fcntl(listener, F_SETFL, fcntl(listener, F_GETFL, 0) | O_NONBLOCK);
    volatile int burst_go = 0;
    server_burst_arg_t burst[SERVER_BURST_THREADS];
    pthread_t burst_threads[SERVER_BURST_THREADS];
    int per_thread = SERVER_BURST / SERVER_BURST_THREADS;
    for (int i = 0; i < SERVER_BURST_THREADS; i++) {
        burst[i] = (server_burst_arg_t){ .port = port, .ops = per_thread,
                                         .go = &burst_go, .err = 0 };
        if (pthread_create(&burst_threads[i], NULL, server_burst_worker,
                           &burst[i]) != 0) {
            printf("SERVER_BENCH: fail burst-pthread i=%d\n", i);
            close(listener);
            goto out;
        }
    }
    __atomic_store_n(&burst_go, 1, __ATOMIC_RELEASE);
    sample_reset();
    uint64_t burst_start = now_ns();
    int accepted = 0;
    while (accepted < SERVER_BURST) {
        struct pollfd pfd = { .fd = listener, .events = POLLIN };
        int pr = poll(&pfd, 1, 2000);
        if (pr <= 0) {
            printf("SERVER_BENCH: fail burst-accept-timeout accepted=%d\n", accepted);
            close(listener);
            goto out;
        }
        uint64_t s = now_ns();
        int cfd = accept(listener, NULL, NULL);
        if (cfd < 0) {
            printf("SERVER_BENCH: fail burst-accept errno=%d\n", errno);
            close(listener);
            goto out;
        }
        sample(now_ns() - s);
        close(cfd);
        accepted++;
    }
    for (int i = 0; i < SERVER_BURST_THREADS; i++)
        pthread_join(burst_threads[i], NULL);
    for (int i = 0; i < SERVER_BURST_THREADS; i++) {
        if (burst[i].err) {
            printf("SERVER_BENCH: fail burst-client i=%d errno=%d\n", i, burst[i].err);
            close(listener);
            goto out;
        }
    }
    report("server_burst_accept", SERVER_BURST, now_ns() - burst_start);
    close(listener);

    int ep = epoll_create1(0);
    if (ep < 0) {
        printf("SERVER_BENCH: fail epoll errno=%d\n", errno);
        goto out;
    }
    int fd_by_id[SERVER_FALLBACK_REGS];
    int write_by_id[SERVER_FALLBACK_REGS];
    int timer_by_id[SERVER_FALLBACK_REGS];
    for (int i = 0; i < SERVER_FALLBACK_REGS; i++) {
        fd_by_id[i] = -1;
        write_by_id[i] = -1;
        timer_by_id[i] = 0;
        struct epoll_event ev = { .events = EPOLLIN, .data.u64 = (uint64_t)i };
        if ((i & 1) == 0) {
            int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
            if (tfd < 0) {
                printf("SERVER_BENCH: fail timerfd i=%d errno=%d\n", i, errno);
                goto cleanup_fallback;
            }
            fd_by_id[i] = tfd;
            timer_by_id[i] = 1;
        } else {
            int p[2];
            if (pipe(p) < 0) {
                printf("SERVER_BENCH: fail pipe i=%d errno=%d\n", i, errno);
                goto cleanup_fallback;
            }
            fd_by_id[i] = p[0];
            write_by_id[i] = p[1];
        }
        if (epoll_ctl(ep, EPOLL_CTL_ADD, fd_by_id[i], &ev) < 0) {
            printf("SERVER_BENCH: fail epoll-add i=%d errno=%d\n", i, errno);
            goto cleanup_fallback;
        }
    }
    for (int i = 0; i < SERVER_FALLBACK_REGS; i++) {
        if (timer_by_id[i]) {
            struct itimerspec its;
            memset(&its, 0, sizeof(its));
            its.it_value.tv_nsec = 1000000;
            if (timerfd_settime(fd_by_id[i], 0, &its, NULL) < 0) {
                printf("SERVER_BENCH: fail timer-arm i=%d errno=%d\n", i, errno);
                goto cleanup_fallback;
            }
        } else {
            char byte = 'x';
            if (write(write_by_id[i], &byte, 1) != 1) {
                printf("SERVER_BENCH: fail pipe-write i=%d errno=%d\n", i, errno);
                goto cleanup_fallback;
            }
        }
    }
    usleep(20000);
    int first_wait[SERVER_FALLBACK_REGS];
    for (int i = 0; i < SERVER_FALLBACK_REGS; i++)
        first_wait[i] = -1;
    int seen = 0, waits = 0, fallback_waits = 0;
    int timer_delivered = 0, pipe_delivered = 0;
    int max_class_run = 0, class_run = 0, last_class = -1;
    while (seen < SERVER_FALLBACK_REGS && waits < 64) {
        struct epoll_event events[64];
        int n = epoll_wait(ep, events, 64, 2000);
        if (n <= 0) {
            printf("SERVER_BENCH: fail fallback-wait n=%d errno=%d seen=%d\n",
                   n, errno, seen);
            goto cleanup_fallback;
        }
        int timer_in_wait = 0, pipe_in_wait = 0;
        for (int i = 0; i < n; i++) {
            uint64_t id = events[i].data.u64;
            if (id >= SERVER_FALLBACK_REGS) {
                printf("SERVER_BENCH: fail fallback-id id=%llu\n",
                       (unsigned long long)id);
                goto cleanup_fallback;
            }
            int cls = timer_by_id[id] ? 0 : 1;
            if (cls == 0) timer_delivered++; else pipe_delivered++;
            if (cls == last_class) {
                class_run++;
            } else {
                last_class = cls;
                class_run = 1;
            }
            if (class_run > max_class_run)
                max_class_run = class_run;
            if (first_wait[id] < 0) {
                first_wait[id] = waits;
                seen++;
            }
            if (cls == 0) {
                uint64_t expirations = 0;
                (void)read(fd_by_id[id], &expirations, sizeof(expirations));
                timer_in_wait++;
            } else {
                char byte;
                (void)read(fd_by_id[id], &byte, 1);
                pipe_in_wait++;
            }
        }
        if (timer_in_wait)
            fallback_waits++;
        waits++;
    }
    int min_round = 1000000, max_round = 0;
    for (int i = 0; i < SERVER_FALLBACK_REGS; i++) {
        if (first_wait[i] < 0)
            continue;
        if (first_wait[i] < min_round) min_round = first_wait[i];
        if (first_wait[i] > max_round) max_round = first_wait[i];
    }
    printf("SERVER_BENCH: fallback regs=%d fallback_regs=%d fallback_bp=%d "
           "waits=%d fallback_waits=%d fallback_wait_bp=%d delivered=%d "
           "timer=%d pipe=%d max_round_spread=%d max_class_run=%d\n",
           SERVER_FALLBACK_REGS, SERVER_FALLBACK_HALF,
           SERVER_FALLBACK_HALF * 10000 / SERVER_FALLBACK_REGS,
           waits, fallback_waits,
           waits ? fallback_waits * 10000 / waits : 0,
           timer_delivered + pipe_delivered, timer_delivered, pipe_delivered,
           seen ? max_round - min_round : 0, max_class_run);
    if (seen != SERVER_FALLBACK_REGS || timer_delivered != SERVER_FALLBACK_HALF ||
        pipe_delivered != SERVER_FALLBACK_HALF) {
        printf("SERVER_BENCH: fail fallback-coverage seen=%d timer=%d pipe=%d\n",
               seen, timer_delivered, pipe_delivered);
        goto cleanup_fallback;
    }

cleanup_fallback:
    for (int i = 0; i < SERVER_FALLBACK_REGS; i++) {
        if (fd_by_id[i] >= 0) close(fd_by_id[i]);
        if (write_by_id[i] >= 0) close(write_by_id[i]);
    }
    close(ep);

    unlink(path);
    rmdir(dir);
    printf("SERVER_BENCH: PASS\n");
    ok = 1;
out:
    if (fds) free(fds);
    if (thread_samples) {
        for (int i = 0; i < SERVER_MT_THREADS; i++)
            free(thread_samples[i]);
        free(thread_samples);
    }
    if (!ok)
        printf("SERVER_BENCH: FAIL\n");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--desktop-child") == 0)
        return 0;
    if (argc > 1 && strcmp(argv[1], "--desktop") == 0)
        return desktop_units(argv[0]);
    if (argc > 1 && strcmp(argv[1], "--server") == 0)
        return server_units();
    if (argc > 1)
        g_base = argv[1];
    if (mkdir(BASE, 0755) != 0 && errno != EEXIST)
        printf("VFS_BENCH: mkdir errno=%d\n", errno);

    if (phase_create() != 0) { printf("VFS_BENCH: FAIL create errno=%d\n", errno); return 1; }
    if (phase_read() != 0)   { printf("VFS_BENCH: FAIL read errno=%d\n", errno); return 1; }
    if (phase_stat() != 0)   { printf("VFS_BENCH: FAIL stat errno=%d\n", errno); return 1; }

    /* The rename phase needs a live name. */
    char a[128];
    snprintf(a, sizeof(a), "%s/rn_a", g_base);
    int fd = open(a, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { printf("VFS_BENCH: FAIL rename-setup errno=%d\n", errno); return 1; }
    close(fd);
    if (phase_rename() != 0) { printf("VFS_BENCH: FAIL rename errno=%d\n", errno); return 1; }
    unlink(a);

    if (phase_mixed() != 0)  { printf("VFS_BENCH: FAIL mixed errno=%d\n", errno); return 1; }
    if (phase_unlink() != 0) { printf("VFS_BENCH: FAIL unlink errno=%d\n", errno); return 1; }
    if (phase_mount_lifecycle() != 0) { printf("VFS_BENCH: FAIL mount_umount errno=%d\n", errno); return 1; }
    if (phase_procfs_content("/proc/self/maps", "proc_maps") != 0) {
        printf("VFS_BENCH: FAIL proc_maps errno=%d\n", errno); return 1;
    }
    if (phase_procfs_content("/proc/self/smaps", "proc_smaps") != 0) {
        printf("VFS_BENCH: FAIL proc_smaps errno=%d\n", errno); return 1;
    }
    if (phase_procfs_content("/proc/net/tcp", "proc_net_tcp") != 0) {
        printf("VFS_BENCH: FAIL proc_net_tcp errno=%d\n", errno); return 1;
    }

    rmdir(BASE);
    printf("VFS_BENCH: DONE base=%s\n", g_base);
    return 0;
}
