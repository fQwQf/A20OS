/*
 * SysV IPC ctl ABI conformance test.
 *
 * shmctl/msgctl/semctl are the only places where the kernel hands a
 * fixed-size reply to a libc struct it cannot see at compile time.  A size
 * mistake there fails silently in both directions: a reply longer than the
 * struct corrupts whatever the caller's buffer had next to it, and a shorter
 * one returns 0 while leaving the tail holding whatever was already there.
 *
 * The kernel-side STATIC_ASSERTs only pin the kernel's idea of the size, so
 * they cannot notice a disagreement with the libc actually linked in, and
 * cannot notice an under-sized reply at all.  This test pins the other end.
 * It fills a buffer with a canary byte, makes the call, and then checks
 * exactly which bytes the kernel touched.  Anything written past the struct is
 * an overrun; anything inside the struct still holding the canary was never
 * written.
 */

#include <errno.h>
#include <grp.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define CANARY 0xA5
#define PAD    64

#define CHK(cond, msg)                                                        \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("SYSV_IPC_ABI: FAIL %s:%d %s (errno=%d %s)\n", __func__,     \
                   __LINE__, (msg), errno, strerror(errno));                   \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* Report every byte the kernel wrote outside [0, struct_size). */
static int check_no_overrun(const char *what, const unsigned char *buf,
                            size_t struct_size, size_t total)
{
    size_t first = 0, count = 0;
    for (size_t i = struct_size; i < total; i++) {
        if (buf[i] != CANARY) {
            if (!count)
                first = i;
            count++;
        }
    }
    if (count) {
        printf("SYSV_IPC_ABI: FAIL %s overran struct by %zu bytes "
               "(offsets %zu..%zu, struct is %zu)\n",
               what, count, first, first + count - 1, struct_size);
        return 1;
    }
    return 0;
}

/* Report every byte inside the struct the kernel left untouched. */
static int check_fully_written(const char *what, const unsigned char *buf,
                               size_t from, size_t struct_size)
{
    for (size_t i = from; i < struct_size; i++) {
        if (buf[i] == CANARY) {
            printf("SYSV_IPC_ABI: FAIL %s never wrote offset %zu "
                   "(struct is %zu bytes)\n", what, i, struct_size);
            return 1;
        }
    }
    return 0;
}

static int test_shm_info(void)
{
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    CHK(id >= 0, "shmget");

    unsigned char buf[sizeof(struct shm_info) + PAD];
    memset(buf, CANARY, sizeof(buf));
    /* The prototype says shmid_ds* for every cmd; what the kernel writes is
     * the struct the cmd names, which is why the buffer is sized here. */
    CHK(shmctl(id, SHM_INFO, (struct shmid_ds *)buf) == 0, "shmctl(SHM_INFO)");
    CHK(check_no_overrun("shmctl(SHM_INFO)", buf, sizeof(struct shm_info),
                         sizeof(buf)) == 0, "shm_info overrun");
    printf("  shmctl(SHM_INFO): %zu-byte struct, no overrun\n",
           sizeof(struct shm_info));

    shmctl(id, IPC_RMID, NULL);
    return 0;
}

static int test_shm_stat(void)
{
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    CHK(id >= 0, "shmget");

    /* SHM_STAT must fill the same layout as IPC_STAT; it used to fall through
     * and return 0 with the caller's buffer untouched. */
    unsigned char buf[sizeof(struct shmid_ds) + PAD];
    memset(buf, CANARY, sizeof(buf));
    CHK(shmctl(id, SHM_STAT, (struct shmid_ds *)buf) == 0, "shmctl(SHM_STAT)");
    CHK(check_fully_written("shmctl(SHM_STAT)", buf, 0, sizeof(struct shmid_ds))
        == 0, "shmid_ds under-filled");
    CHK(check_no_overrun("shmctl(SHM_STAT)", buf, sizeof(struct shmid_ds),
                         sizeof(buf)) == 0, "shmid_ds overrun");

    unsigned char ibuf[sizeof(struct shm_info) + PAD];
    memset(ibuf, CANARY, sizeof(ibuf));
    CHK(shmctl(id, IPC_STAT, (struct shmid_ds *)ibuf) == 0, "shmctl(IPC_STAT)");
    CHK(check_no_overrun("shmctl(IPC_STAT)", ibuf, sizeof(struct shmid_ds),
                         sizeof(ibuf)) == 0, "shmid_ds overrun");
    printf("  shmctl(SHM_STAT/IPC_STAT): %zu-byte struct, fully written\n",
           sizeof(struct shmid_ds));

    shmctl(id, IPC_RMID, NULL);
    return 0;
}

static int test_msg_stat(void)
{
    int id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    CHK(id >= 0, "msgget");

    /* msg_lspid, msg_lrpid and __unused sit past the 96 bytes the kernel used
     * to write, so they came back holding the caller's own stack garbage. */
    unsigned char buf[sizeof(struct msqid_ds) + PAD];
    memset(buf, CANARY, sizeof(buf));
    CHK(msgctl(id, IPC_STAT, (struct msqid_ds *)buf) == 0, "msgctl(IPC_STAT)");
    CHK(check_fully_written("msgctl(IPC_STAT)", buf,
                            offsetof(struct msqid_ds, msg_lspid),
                            sizeof(struct msqid_ds)) == 0,
        "msqid_ds tail under-filled");
    CHK(check_no_overrun("msgctl(IPC_STAT)", buf, sizeof(struct msqid_ds),
                         sizeof(buf)) == 0, "msqid_ds overrun");
    printf("  msgctl(IPC_STAT): %zu-byte struct, tail written from offset %zu\n",
           sizeof(struct msqid_ds), offsetof(struct msqid_ds, msg_lspid));

    /* MSG_STAT returns the id rather than 0. */
    struct msqid_ds ds;
    memset(&ds, 0, sizeof(ds));
    CHK(msgctl(id, MSG_STAT, &ds) == id, "msgctl(MSG_STAT) returns id");

    msgctl(id, IPC_RMID, NULL);
    return 0;
}

static int test_sem_stat(void)
{
    int id = semget(IPC_PRIVATE, 4, IPC_CREAT | 0600);
    CHK(id >= 0, "semget");

    unsigned char buf[sizeof(struct semid_ds) + PAD];
    memset(buf, CANARY, sizeof(buf));
    CHK(semctl(id, 0, SEM_STAT, buf) == id, "semctl(SEM_STAT)");
    CHK(check_fully_written("semctl(SEM_STAT)", buf, 0, sizeof(struct semid_ds))
        == 0, "semid_ds under-filled");
    CHK(check_no_overrun("semctl(SEM_STAT)", buf, sizeof(struct semid_ds),
                         sizeof(buf)) == 0, "semid_ds overrun");
    printf("  semctl(SEM_STAT): %zu-byte struct, fully written\n",
           sizeof(struct semid_ds));

    unsigned char ibuf[sizeof(struct seminfo) + PAD];
    memset(ibuf, CANARY, sizeof(ibuf));
    CHK(semctl(id, 0, SEM_INFO, (struct seminfo *)ibuf) == id,
        "semctl(SEM_INFO)");
    CHK(check_no_overrun("semctl(SEM_INFO)", ibuf, sizeof(struct seminfo),
                         sizeof(ibuf)) == 0, "seminfo overrun");
    const struct seminfo *info = (const struct seminfo *)ibuf;
    printf("  semctl(SEM_INFO): %zu-byte struct, semmni=%d semusz=%d\n",
           sizeof(struct seminfo), info->semmni, info->semusz);

    semctl(id, 0, IPC_RMID);
    return 0;
}

static int test_semop_transactions(void)
{
    int id = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
    CHK(id >= 0, "semget semop");
    unsigned short initial[2] = {1, 3};
    CHK(semctl(id, 0, SETALL, initial) == 0, "semctl SETALL semop");

    struct sembuf atomic_ops[2] = {
        { .sem_num = 0, .sem_op = -1, .sem_flg = 0 },
        { .sem_num = 1, .sem_op = 2, .sem_flg = 0 },
    };
    CHK(semop(id, atomic_ops, 2) == 0, "semop atomic pair");
    CHK(semctl(id, 0, GETVAL) == 0, "semop decrement result");
    CHK(semctl(id, 1, GETVAL) == 5, "semop increment result");

    struct sembuf nowait = { .sem_num = 0, .sem_op = -1, .sem_flg = IPC_NOWAIT };
    errno = 0;
    CHK(semop(id, &nowait, 1) == -1 && errno == EAGAIN,
        "semop NOWAIT keeps value");
    CHK(semctl(id, 0, GETVAL) == 0, "semop NOWAIT rollback");
    struct sembuf invalid = { .sem_num = 2, .sem_op = 1, .sem_flg = 0 };
    errno = 0;
    CHK(semop(id, &invalid, 1) == -1 && errno == EFBIG,
        "semop invalid index");

    CHK(semctl(id, 0, SETVAL, 0) == 0, "semctl block setup");
    struct sembuf down = { .sem_num = 0, .sem_op = -1, .sem_flg = 0 };
    pid_t child = fork();
    CHK(child >= 0, "fork semop waiter");
    if (child == 0) {
        alarm(2);
        _exit(semop(id, &down, 1) == 0 ? 0 : 2);
    }
    usleep(50000);
    struct sembuf up = { .sem_num = 0, .sem_op = 1, .sem_flg = 0 };
    CHK(semop(id, &up, 1) == 0, "semop wake decrement waiter");
    int status = 0;
    CHK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0, "semop blocked decrement");
    CHK(semctl(id, 0, GETVAL) == 0, "semop waiter counter result");

    CHK(semctl(id, 1, SETVAL, 1) == 0, "semctl zero-wait setup");
    struct sembuf wait_zero = { .sem_num = 1, .sem_op = 0, .sem_flg = 0 };
    child = fork();
    CHK(child >= 0, "fork zero waiter");
    if (child == 0) {
        alarm(2);
        _exit(semop(id, &wait_zero, 1) == 0 ? 0 : 3);
    }
    usleep(50000);
    CHK(semctl(id, 1, SETVAL, 0) == 0, "semctl wake zero waiter");
    status = 0;
    CHK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0, "semop wait for zero");
    CHK(semctl(id, 0, IPC_RMID) == 0, "semctl RMID semop");
    puts("SYSV_IPC_ABI: semop atomic+NOWAIT+wait/wake PASS");
    return 0;
}

static sigjmp_buf g_shm_fault_jmp;

static void shm_fault_handler(int signo)
{
    (void)signo;
    siglongjmp(g_shm_fault_jmp, 1);
}

/*
 * SHM_RDONLY has to mean read-only in the page tables, and the DAC check
 * has to distinguish it from a read-write attach.  Root owns the segment and
 * narrows it with IPC_SET, then an unprivileged child verifies both halves.
 */
static int test_shm_readonly_mapping(void)
{
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0666);
    CHK(id >= 0, "shmget readonly");
    char *owner = shmat(id, NULL, 0);
    CHK(owner != (void *)-1, "owner rw shmat");
    memset(owner, 'A', 4096);

    struct shmid_ds ds;
    memset(&ds, 0, sizeof(ds));
    CHK(shmctl(id, IPC_STAT, &ds) == 0, "IPC_STAT before IPC_SET");
    ds.shm_perm.mode = 0444;
    CHK(shmctl(id, IPC_SET, &ds) == 0, "IPC_SET mode 0444");
    memset(&ds, 0, sizeof(ds));
    CHK(shmctl(id, IPC_STAT, &ds) == 0, "IPC_STAT after IPC_SET");
    CHK((ds.shm_perm.mode & 0777) == 0444, "IPC_SET persisted");

    pid_t child = fork();
    CHK(child >= 0, "fork readonly child");
    if (child == 0) {
        if (setgid(1000) < 0 || setuid(1000) < 0)
            _exit(10);
        void *ro = shmat(id, NULL, SHM_RDONLY);
        if (ro == (void *)-1)
            _exit(11);
        if (memcmp(ro, "AAAA", 4) != 0)
            _exit(12);

        /* mprotect is the second half of the SHM_RDONLY contract: the attach
         * grant is the ceiling, so writing the VMA back to RW must fail even
         * though the caller owns the address range. */
        errno = 0;
        if (mprotect(ro, 4096, PROT_READ | PROT_WRITE) == 0 || errno != EACCES)
            _exit(14);

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = shm_fault_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGSEGV, &sa, NULL) < 0)
            _exit(13);
        if (sigsetjmp(g_shm_fault_jmp, 1) == 0) {
            *(volatile char *)ro = 'B';
            _exit(15); /* SHM_RDONLY was mapped writable */
        }
        if (shmdt(ro) < 0)
            _exit(16);

        /* The same 0444 segment must reject a read-write attach. */
        void *rw = shmat(id, NULL, 0);
        if (rw != (void *)-1) {
            shmdt(rw);
            _exit(17);
        }
        _exit(0);
    }

    int status = 0;
    CHK(waitpid(child, &status, 0) == child, "wait readonly child");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("SYSV_IPC_ABI: FAIL readonly child status=%d "
               "(10=setuid,11=no ro attach,12=bad bytes,13=sigaction,"
               "14=mprotect widened,15=write succeeded,16=detach,"
               "17=rw attach allowed)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    CHK(shmdt(owner) == 0, "owner detach");
    CHK(shmctl(id, IPC_RMID, NULL) == 0, "shmctl RMID readonly");
    puts("  shmat(SHM_RDONLY): read-only PTE, mprotect refused, write fault, "
         "DAC write denied");
    return 0;
}

/*
 * A supplementary group must grant the same group-class access as the
 * primary gid, and dropping it must remove that access.  Root narrows the
 * segment to 0440 root:gid100, then two unprivileged children attach: one
 * keeps gid 100 only in its supplementary set, the other has no such group.
 */
static int test_shm_supplementary_group(void)
{
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0660);
    CHK(id >= 0, "shmget group");
    char *owner = shmat(id, NULL, 0);
    CHK(owner != (void *)-1, "owner shmat group");
    memset(owner, 'G', 4096);

    struct shmid_ds ds;
    memset(&ds, 0, sizeof(ds));
    CHK(shmctl(id, IPC_STAT, &ds) == 0, "IPC_STAT group");
    ds.shm_perm.gid = 100;
    ds.shm_perm.mode = 0440;
    CHK(shmctl(id, IPC_SET, &ds) == 0, "IPC_SET group 100 mode 0440");

    pid_t child = fork();
    CHK(child >= 0, "fork supplementary child");
    if (child == 0) {
        gid_t extra = 100;
        if (setgroups(1, &extra) < 0)
            _exit(20);
        if (setgid(2000) < 0 || setuid(1000) < 0)
            _exit(21);
        void *ro = shmat(id, NULL, SHM_RDONLY);
        if (ro == (void *)-1)
            _exit(22);
        if (memcmp(ro, "GGGG", 4) != 0)
            _exit(23);
        if (shmdt(ro) < 0)
            _exit(24);
        _exit(0);
    }
    int status = 0;
    CHK(waitpid(child, &status, 0) == child, "wait supplementary child");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("SYSV_IPC_ABI: FAIL supplementary child status=%d "
               "(20=setgroups,21=setgid/setuid,22=attach,23=bytes,24=detach)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }

    child = fork();
    CHK(child >= 0, "fork excluded child");
    if (child == 0) {
        if (setgroups(0, NULL) < 0)
            _exit(30);
        if (setgid(2000) < 0 || setuid(1000) < 0)
            _exit(31);
        errno = 0;
        void *ro = shmat(id, NULL, SHM_RDONLY);
        if (ro != (void *)-1) {
            shmdt(ro);
            _exit(32);
        }
        if (errno != EACCES)
            _exit(33);
        _exit(0);
    }
    status = 0;
    CHK(waitpid(child, &status, 0) == child, "wait excluded child");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("SYSV_IPC_ABI: FAIL excluded child status=%d "
               "(30=setgroups,31=setgid/setuid,32=attach allowed,33=errno)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    CHK(shmdt(owner) == 0, "owner detach group");
    CHK(shmctl(id, IPC_RMID, NULL) == 0, "shmctl RMID group");
    puts("  supplementary group: group read granted, group removal denied");
    return 0;
}

static int test_shm_attach_after_rmid(void)
{
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    CHK(id >= 0, "shmget removed attach");
    char *first = shmat(id, NULL, 0);
    CHK(first != (void *)-1, "first shmat");
    strcpy(first, "parent");
    CHK(shmctl(id, IPC_RMID, NULL) == 0, "mark shared segment removed");
    char *second = shmat(id, NULL, 0);
    CHK(second != (void *)-1, "shmat after IPC_RMID (GIMP plug-in pattern)");
    CHK(strcmp(second, "parent") == 0, "shared bytes after IPC_RMID");
    strcpy(second, "plugin");
    CHK(strcmp(first, "plugin") == 0, "shared write after IPC_RMID");
    CHK(shmdt(first) == 0 && shmdt(second) == 0, "last detach removes segment");
    CHK(shmat(id, NULL, 0) == (void *)-1, "removed segment cannot be resurrected");
    puts("  shmat after IPC_RMID: shared bytes and last-detach lifetime");
    return 0;
}

int main(void)
{
    if (test_shm_info() || test_shm_stat() || test_shm_readonly_mapping() ||
        test_shm_supplementary_group() ||
        test_shm_attach_after_rmid() || test_msg_stat() ||
        test_sem_stat() || test_semop_transactions()) {
        printf("SYSV_IPC_ABI: FAIL\n");
        return 1;
    }
    printf("SYSV_IPC_ABI: PASS\n");
    return 0;
}
