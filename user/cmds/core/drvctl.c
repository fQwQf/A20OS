/*
 * drvctl - manage A20 driver packages (.a20drv) in the DriverStore.
 *
 * The .a20drv descriptor inside the package is the ONLY driver metadata
 * (there is no sidecar manifest). drvctl validates and installs the package
 * into the persistent DriverStore and can activate kernel modules immediately.
 */

#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define DRIVER_STORE "/bin/lib/drivers/"
#define NAME_MAX_LEN 48

#define A20_DRIVER_DESCRIPTOR_MAGIC   0x41323044U /* "A20D" */
#define A20_DRIVER_DESCRIPTOR_VERSION 2U
/* Keep in sync with kernel/include/drivers/driver_descriptor.h. */
#define A20_DRIVER_ABI               13U
#define A20_DRIVER_ABI_SDK_V1        0x00010001U
#define A20_DRIVER_ABI_SDK_V2        0x00020001U
#define A20_DRIVER_MAX_MATCH 4
/* kernel/include/core/syscall_nr.h: A20 Linux-ABI extension. */
#ifndef SYS_a20_driver_activate
#define SYS_a20_driver_activate 925
#endif

/* Byte layout mirrors kernel/include/drivers/driver_descriptor.h
 * (a20_driver_descriptor_t).  All fields are 4-byte aligned, so the C
 * layout is identical to the kernel's. */
typedef struct a20_driver_match_desc {
    uint32_t bus;
    uint32_t vendor;
    uint32_t device;
} a20_driver_match_desc_t;

typedef struct a20_driver_desc {
    uint32_t magic;
    uint32_t version;
    uint32_t placement;
    uint32_t type;
    char name[32];
    uint32_t abi;
    uint32_t resource_mask;
    uint32_t reserved;
    a20_driver_match_desc_t match[A20_DRIVER_MAX_MATCH];
    uint32_t match_count;
} a20_driver_desc_t;

_Static_assert(sizeof(a20_driver_desc_t) == 112, "descriptor layout drift");

static const char *placement_str(uint32_t p)
{
    switch (p) {
    case 1: return "kernel-module";
    case 2: return "user-service";
    default: return "?";
    }
}

static const char *type_str(uint32_t t)
{
    switch (t) {
    case 1: return "rtc";
    case 2: return "block";
    case 3: return "input";
    case 4: return "audio";
    case 5: return "security";
    case 6: return "net";
    case 7: return "display";
    case 8: return "usb";
    case 9: return "char";
    default: return "?";
    }
}

static int valid_name(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= NAME_MAX_LEN)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.'))
            return 0;
    }
    return 1;
}

static int read_descriptor(const char *path, a20_driver_desc_t *out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    off_t file_size = lseek(fd, 0, SEEK_END);
    if (file_size < 0) {
        close(fd);
        return -1;
    }
    uint64_t length = (uint64_t)file_size;
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) {
        close(fd);
        return -1;
    }
    if (memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_shentsize != sizeof(Elf64_Shdr) || eh.e_shnum == 0 ||
        eh.e_shnum > 128 || eh.e_shstrndx >= eh.e_shnum) {
        close(fd);
        return -1;
    }

    Elf64_Shdr shdrs[128];
    size_t shdr_bytes = sizeof(Elf64_Shdr) * eh.e_shnum;
    if (eh.e_shoff > length || shdr_bytes > length - eh.e_shoff ||
        pread(fd, shdrs, shdr_bytes, eh.e_shoff) != (ssize_t)shdr_bytes) {
        close(fd);
        return -1;
    }
    Elf64_Shdr *shstr = &shdrs[eh.e_shstrndx];
    if (shstr->sh_type != SHT_STRTAB || !shstr->sh_size ||
        shstr->sh_offset > length || shstr->sh_size > length - shstr->sh_offset) {
        close(fd);
        return -1;
    }

    const char descriptor_name[] = ".a20drv";
    for (int i = 0; i < eh.e_shnum; i++) {
        Elf64_Shdr *sh = &shdrs[i];
        if (sh->sh_name >= shstr->sh_size ||
            sizeof(descriptor_name) > shstr->sh_size - sh->sh_name)
            continue;
        char name[sizeof(descriptor_name)];
        if (pread(fd, name, sizeof(name), shstr->sh_offset + sh->sh_name) !=
            (ssize_t)sizeof(name)) {
            close(fd);
            return -1;
        }
        if (memcmp(name, descriptor_name, sizeof(name)) != 0)
            continue;
        if (sh->sh_type != SHT_PROGBITS || sh->sh_size != sizeof(*out) ||
            sh->sh_offset > length || sh->sh_size > length - sh->sh_offset) {
            close(fd);
            return -1;
        }
        if (pread(fd, out, sizeof(*out), sh->sh_offset) !=
            (ssize_t)sizeof(*out)) {
            close(fd);
            return -1;
        }
        close(fd);
        if (out->magic != A20_DRIVER_DESCRIPTOR_MAGIC ||
            out->version != A20_DRIVER_DESCRIPTOR_VERSION ||
            (out->abi != A20_DRIVER_ABI &&
             out->abi != A20_DRIVER_ABI_SDK_V1 &&
             out->abi != A20_DRIVER_ABI_SDK_V2) ||
            out->match_count > A20_DRIVER_MAX_MATCH || !out->name[0] ||
            !memchr(out->name, '\0', sizeof(out->name)))
            return -1;
        return 0;
    }
    close(fd);
    return -1;
}

static const char *abi_str(uint32_t abi)
{
    if (abi == A20_DRIVER_ABI_SDK_V1)
        return "sdk-v1";
    if (abi == A20_DRIVER_ABI_SDK_V2)
        return "sdk-v2";
    return "in-tree";
}

static int write_package(int in, int out)
{
    char buf[4096];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return (int)n;
        size_t sent = 0;
        while (sent < (size_t)n) {
            ssize_t written = write(out, buf + sent, (size_t)n - sent);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return -1;
            sent += (size_t)written;
        }
    }
}

static int copy_file(const char *src, const char *dst, a20_driver_desc_t *desc)
{
    char stage[160];
    int length = snprintf(stage, sizeof(stage), "%s.tmp.XXXXXX", dst);
    if (length < 0 || (size_t)length >= sizeof(stage))
        return -1;
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    int out = mkstemp(stage);
    if (out < 0) {
        close(in);
        return -1;
    }
    int result = write_package(in, out);
    close(in);
    if (!result && (fchmod(out, 0644) < 0 || fsync(out) < 0))
        result = -1;
    if (close(out) < 0)
        result = -1;
    if (!result && (read_descriptor(stage, desc) < 0 || rename(stage, dst) < 0))
        result = -1;
    if (result < 0)
        unlink(stage);
    return result;
}

static int store_path(char *out, size_t cap, const char *name)
{
    int n = snprintf(out, cap, "%s%s.a20drv", DRIVER_STORE, name);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* Ask driver_manager to load/register the installed package in this boot.
 * The manager resolves the runtime or distro store and handles both kernel
 * modules and user-service packages, so install no longer has to wait for
 * the next driver_manager_init(). */
static int activate_name(const char *name)
{
    if (syscall(SYS_a20_driver_activate, name) < 0) {
        fprintf(stderr, "drvctl: activate %s failed: %s\n", name,
                strerror(errno));
        return 6;
    }
    printf("DRVCTL: activated %s\n", name);
    return 0;
}

static int activate_package(const char *name)
{
    char dst[128];
    a20_driver_desc_t desc;
    if (!valid_name(name) || store_path(dst, sizeof(dst), name) < 0)
        return 1;
    if (read_descriptor(dst, &desc) < 0) {
        fprintf(stderr, "drvctl: %s has no valid .a20drv descriptor\n", dst);
        return 2;
    }
    return activate_name(name);
}

static int install_package(const char *module, const char *name, int activate)
{
    char dst[128];
    a20_driver_desc_t desc;
    if (!valid_name(name))
        return 1;
    if (read_descriptor(module, &desc) < 0) {
        fprintf(stderr, "drvctl: %s has no valid .a20drv descriptor\n",
                module);
        return 2;
    }
    if (store_path(dst, sizeof(dst), name) < 0)
        return 3;
    if (copy_file(module, dst, &desc) < 0) {
        fprintf(stderr, "drvctl: could not install %s\n", dst);
        return 4;
    }
    int dir = open(DRIVER_STORE, O_RDONLY | O_DIRECTORY);
    int synced = dir < 0 ? -1 : fsync(dir);
    if (dir >= 0)
        close(dir);
    if (synced < 0) {
        fprintf(stderr, "drvctl: could not sync the DriverStore directory\n");
        return 4;
    }
    printf("DRVCTL: staged %s (placement=%s type=%s abi=%s)\n", dst,
           placement_str(desc.placement), type_str(desc.type),
           abi_str(desc.abi));
    if (activate)
        return activate_name(name);
    if (desc.placement == 2)
        printf("DRVCTL: user service package staged for activation\n");
    return 0;
}

static int unload_package(const char *name)
{
    char path[128];
    a20_driver_desc_t desc;
    if (!valid_name(name) || store_path(path, sizeof(path), name) < 0)
        return 1;
    const char *package = read_descriptor(path, &desc) == 0 ? desc.name : name;
    if (syscall(SYS_delete_module, package, 0) < 0) {
        fprintf(stderr, "drvctl: unload %s failed: %s\n", package, strerror(errno));
        return 6;
    }
    printf("DRVCTL: unloaded %s\n", package);
    return 0;
}

static int remove_package(const char *name)
{
    char dst[128];
    if (!valid_name(name) || store_path(dst, sizeof(dst), name) < 0)
        return 1;
    int result = unlink(dst) < 0 ? 1 : 0;
    return result;
}

static int list_packages(void)
{
    DIR *dir = opendir(DRIVER_STORE);
    if (!dir)
        return 1;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t n = strlen(entry->d_name);
        if (n <= 7 || strcmp(entry->d_name + n - 7, ".a20drv") != 0)
            continue;
        char path[128];
        snprintf(path, sizeof(path), "%s%s", DRIVER_STORE, entry->d_name);
        a20_driver_desc_t desc;
        if (read_descriptor(path, &desc) == 0)
            printf("%-40s placement=%s type=%s abi=%s match=%u\n",
                   entry->d_name, placement_str(desc.placement),
                   type_str(desc.type),
                   abi_str(desc.abi),
                   desc.match_count);
        else
            printf("%s: invalid descriptor\n", entry->d_name);
    }
    closedir(dir);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "list") == 0)
        return list_packages();
    if (argc == 3 && strcmp(argv[1], "remove") == 0)
        return remove_package(argv[2]);
    if (argc == 3 && strcmp(argv[1], "activate") == 0)
        return activate_package(argv[2]);
    if (argc == 3 && strcmp(argv[1], "unload") == 0)
        return unload_package(argv[2]);
    if (argc == 4 && strcmp(argv[1], "install") == 0)
        return install_package(argv[2], argv[3], 1);
    if (argc == 5 && strcmp(argv[1], "install") == 0 &&
        strcmp(argv[4], "--stage-only") == 0)
        return install_package(argv[2], argv[3], 0);
    if (argc == 5 && strcmp(argv[1], "install") == 0 &&
        strcmp(argv[4], "--activate") == 0)
        return install_package(argv[2], argv[3], 1);

    fprintf(stderr, "usage: drvctl install MODULE NAME [--stage-only]\n");
    fprintf(stderr, "       drvctl activate NAME\n");
    fprintf(stderr, "       drvctl unload NAME\n");
    fprintf(stderr, "       drvctl remove NAME\n");
    fprintf(stderr, "       drvctl list\n");
    return 2;
}
