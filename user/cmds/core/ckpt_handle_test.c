/*
 * Checkpoint/restore handle continuity guest test.
 *
 * The child opens a regular file as fd 42, writes a known payload and leaves
 * the offset at 3.  The parent checkpoints it to an A20CKPT1 image, kills the
 * frozen original, then forks a restorer that becomes the checkpointed task.
 * The restored task checks that fd 42, its offset and its contents survived,
 * and writes a result file for the still-live parent.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define SYS_A20_TASK_CHECKPOINT 923
#define SYS_A20_TASK_RESTORE    924
#define A20_CKPT_F_RESUME       1u
#define A20_CKPT_F_SKIP_FDS     2u

#define ANCHOR_PATH "/bin/ckpt_handle.anchor"
#define IMAGE_PATH  "/bin/ckpt_handle.img"
#define RESULT_PATH "/bin/ckpt_handle.result"

static pid_t g_original_pid;

static int write_all(int fd, const char *s, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, s + done, len - done);
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static void child_run(int ready_fd)
{
    g_original_pid = getpid();
    int fd = open(ANCHOR_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        _exit(10);
    if (fd != 42) {
        if (dup2(fd, 42) != 42)
            _exit(11);
        close(fd);
    }
    if (write_all(42, "ABCDEF", 6) < 0 || lseek(42, 3, SEEK_SET) != 3 ||
        fsync(42) < 0)
        _exit(12);
    if (write_all(ready_fd, "R", 1) < 0)
        _exit(13);
    close(ready_fd);

    for (;;) {
        sleep(1);
        if (getpid() == g_original_pid)
            continue;

        char payload[8];
        ssize_t n = pread(42, payload, 6, 0);
        off_t off = lseek(42, 0, SEEK_CUR);
        int good = off == 3 && n == 6 &&
                   memcmp(payload, "ABCDEF", 6) == 0;
        int out = open(RESULT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out >= 0) {
            const char *msg = good
                ? "CKPT-HANDLE: PASS fd=42 off=3 data=ABCDEF\n"
                : "CKPT-HANDLE: FAIL fd/offset/data mismatch\n";
            (void)write_all(out, msg, strlen(msg));
            close(out);
        }
        _exit(good ? 0 : 1);
    }
}

static int checkpoint_child(pid_t pid)
{
    int out = open(IMAGE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0)
        return -1;
    long rc = syscall(SYS_A20_TASK_CHECKPOINT, (long)pid, (long)out,
                      (long)(A20_CKPT_F_RESUME | A20_CKPT_F_SKIP_FDS));
    int saved = errno;
    close(out);
    errno = saved;
    return rc < 0 ? -1 : 0;
}

int main(void)
{
    int ready[2] = {-1, -1};
    pid_t child = -1;
    pid_t restorer = -1;
    char result[128] = {0};
    int ok = 0;

    unlink(ANCHOR_PATH);
    unlink(IMAGE_PATH);
    unlink(RESULT_PATH);
    if (pipe(ready) < 0)
        goto out;
    child = fork();
    if (child < 0)
        goto out;
    if (child == 0) {
        close(ready[0]);
        child_run(ready[1]);
    }
    close(ready[1]);
    char byte = 0;
    if (read(ready[0], &byte, 1) != 1 || byte != 'R')
        goto out;
    close(ready[0]);
    ready[0] = -1;

    if (checkpoint_child(child) < 0)
        goto out;
    kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    child = -1;

    restorer = fork();
    if (restorer < 0)
        goto out;
    if (restorer == 0) {
        int in = open(IMAGE_PATH, O_RDONLY);
        if (in < 0)
            _exit(30);
        syscall(SYS_A20_TASK_RESTORE, (long)in);
        _exit(31);
    }
    int status = 0;
    if (waitpid(restorer, &status, 0) != restorer ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        goto out;
    restorer = -1;

    int in = open(RESULT_PATH, O_RDONLY);
    if (in < 0)
        goto out;
    ssize_t n = read(in, result, sizeof(result) - 1);
    close(in);
    if (n <= 0)
        goto out;
    result[n] = '\0';
    if (strstr(result, "CKPT-HANDLE: PASS fd=42 off=3 data=ABCDEF"))
        ok = 1;

out:
    if (ready[0] >= 0)
        close(ready[0]);
    if (child > 0) {
        kill(child, SIGKILL);
        (void)waitpid(child, NULL, 0);
    }
    if (restorer > 0)
        (void)waitpid(restorer, NULL, 0);
    if (ok) {
        fputs("[CKPT-HANDLE] PASS fd=42 off=3 data=ABCDEF\n", stdout);
        unlink(ANCHOR_PATH);
        unlink(IMAGE_PATH);
        unlink(RESULT_PATH);
        return 0;
    }
    fputs("[CKPT-HANDLE] FAIL\n", stdout);
    return 1;
}
