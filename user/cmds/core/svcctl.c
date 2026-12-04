/*
 * svcctl — service checkpoint/restore control tool (CRIU-lite front end).
 *
 *   svcctl checkpoint <pid> <file>   freeze task and dump A20CKPT1 image
 *   svcctl restore <file>            become the checkpointed task (exec-style)
 *
 * Both map to the A20 Linux-ABI bridge syscalls; the kernel implementation
 * lives in kernel/proc/checkpoint.c and kernel/proc/ckpt_restore.c.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SYS_A20_TASK_CHECKPOINT 923
#define SYS_A20_TASK_RESTORE   924

#define A20_CKPT_F_RESUME               0x1U
#define A20_CKPT_F_SKIP_UNSUPPORTED_FDS 0x2U

static void usage(void)
{
    fprintf(stderr,
            "usage: svcctl checkpoint [--resume] [--freeze] [--skip-unsupported-fds|-s] <pid> <file>\n"
            "       svcctl restore <file>\n");
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "checkpoint")) {
        int freeze = 0;
        unsigned ckpt_flags = A20_CKPT_F_RESUME;
        int pos = 0;
        const char *pid_arg = NULL;
        const char *out_path = NULL;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--resume")) {
                freeze = 0;
                ckpt_flags |= A20_CKPT_F_RESUME;
            } else if (!strcmp(argv[i], "--freeze")) {
                freeze = 1;
                ckpt_flags &= ~A20_CKPT_F_RESUME;
            } else if (!strcmp(argv[i], "--skip-unsupported-fds") ||
                       !strcmp(argv[i], "-s")) {
                ckpt_flags |= A20_CKPT_F_SKIP_UNSUPPORTED_FDS;
            } else if (argv[i][0] == '-') {
                usage();
                return 2;
            } else if (pos == 0) {
                pid_arg = argv[i];
                pos++;
            } else if (pos == 1) {
                out_path = argv[i];
                pos++;
            } else {
                usage();
                return 2;
            }
        }
        if (pos != 2 || !pid_arg || !out_path) {
            usage();
            return 2;
        }
        int pid = atoi(pid_arg);
        if (pid <= 0) {
            fprintf(stderr, "svcctl: invalid pid '%s'\n", pid_arg);
            return 2;
        }
        int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            perror("svcctl: open output");
            return 1;
        }
        long rc = syscall(SYS_A20_TASK_CHECKPOINT, pid, fd, ckpt_flags);
        int saved = errno;
        close(fd);
        if (rc < 0) {
            unlink(out_path);
            errno = saved;
            perror("svcctl: checkpoint");
            return 1;
        }
        if (freeze && kill(pid, SIGSTOP) < 0)
            perror("svcctl: kill SIGSTOP");
        printf("svcctl: checkpointed pid=%d -> %s\n", pid, out_path);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "restore")) {
        int fd = open(argv[2], O_RDONLY);
        if (fd < 0) {
            perror("svcctl: open image");
            return 1;
        }
        /* Success replaces this process entirely; only failure returns. */
        syscall(SYS_A20_TASK_RESTORE, fd);
        perror("svcctl: restore");
        close(fd);
        return 1;
    }
    usage();
    return 2;
}
