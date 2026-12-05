#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>
#include <sys/syscall.h>

#define KEXEC_FILE_UNLOAD 1UL

static void usage(void)
{
    fprintf(stderr,
            "usage: kexec -l [--cmdline \"...\"] kernel.elf  load an image\n"
            "       kexec [--cmdline \"...\"] kernel.elf      load and execute\n"
            "       kexec -e                                execute loaded image\n"
            "       kexec -d                                discard loaded image\n");
}

static int load_image(const char *path, const char *cmdline)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("kexec: open");
        return -1;
    }
    size_t cmdline_len = cmdline ? strlen(cmdline) + 1 : 0;
    long rc = syscall(SYS_kexec_file_load, fd, -1, cmdline_len, cmdline, 0);
    int saved = errno;
    close(fd);
    if (rc < 0) {
        errno = saved;
        perror("kexec: kexec_file_load");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "-d")) {
        if (syscall(SYS_kexec_file_load, -1, -1, 0, NULL, KEXEC_FILE_UNLOAD) < 0) {
            perror("kexec: unload");
            return 1;
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "-e")) {
        puts("kexec: executing loaded kernel");
        fflush(stdout);
        if (reboot(RB_KEXEC) < 0) {
            perror("kexec: reboot");
            return 1;
        }
        return 0;
    }
    int load_only = 0;
    const char *cmdline = NULL;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l")) {
            load_only = 1;
        } else if (!strcmp(argv[i], "--cmdline") ||
                   !strcmp(argv[i], "--append") ||
                   !strcmp(argv[i], "-c")) {
            if (i + 1 >= argc) {
                usage();
                return 2;
            }
            cmdline = argv[++i];
        } else if (!strncmp(argv[i], "--cmdline=", 10)) {
            cmdline = argv[i] + 10;
        } else if (!strncmp(argv[i], "--append=", 9)) {
            cmdline = argv[i] + 9;
        } else if (argv[i][0] == '-' || path) {
            usage();
            return 2;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        usage();
        return 2;
    }
    if (load_image(path, cmdline) < 0)
        return 1;
    puts("kexec: image staged (Linux ABI)");
    if (load_only)
        return 0;
    puts("kexec: executing loaded kernel");
    fflush(stdout);
    if (reboot(RB_KEXEC) < 0) {
        perror("kexec: reboot");
        return 1;
    }
    return 0;
}
