#include "balance.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>

static uint64_t profile(const char *s)
{
    static const struct { const char *name; uint64_t value; } profiles[] = {
        {"single", 1ULL << 48}, {"raid0", 8}, {"raid1", 16}, {"dup", 32},
        {"raid10", 64}, {"raid5", 128}, {"raid6", 256}, {"raid1c3", 512}, {"raid1c4", 1024}
    };
    for (size_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++)
        if (!strcmp(s, profiles[i].name)) return profiles[i].value;
    return 0;
}

static int number(const char *s, uint64_t max, uint64_t *out)
{
    if (*s < '0' || *s > '9') return 0;
    char *end;
    errno = 0;
    uint64_t n = strtoull(s, &end, 10);
    if (errno || *end || n > max) return 0;
    *out = n;
    return 1;
}

static int interval(char *text, uint64_t max, uint64_t *low, uint64_t *high)
{
    char *dots = strstr(text, "..");
    if (!dots) return 0;
    *dots = 0;
    *low = 0;
    *high = max;
    return (!*text || number(text, max, low)) &&
           (!dots[2] || number(dots + 2, max, high)) && *low <= *high;
}

static int filter(btrfs_balance_filter_t *f, char *s)
{
    if (!strcmp(s, "soft")) { f->flags |= 512; return 1; }
    char *v = strchr(s, '=');
    if (!v || !v[1]) return 0;
    *v++ = 0;
    if (!strcmp(s, "convert")) {
        f->flags |= 256;
        return (f->target = profile(v)) != 0;
    }
    if (!strcmp(s, "profiles")) {
        f->flags |= 1;
        char *p;
        while ((p = strsep(&v, "|")) != NULL) {
            uint64_t bit = profile(p);
            if (!bit) return 0;
            f->profiles |= bit;
        }
        return 1;
    }
    if (!strcmp(s, "devid")) {
        f->flags |= 4;
        return number(v, UINT64_MAX, &f->devid) && f->devid;
    }
    uint64_t lo, hi;
    if (!strcmp(s, "drange") || !strcmp(s, "vrange")) {
        if (!interval(v, UINT64_MAX, &lo, &hi) || lo == hi) return 0;
        if (*s == 'd') { f->flags |= 8; f->pstart = lo; f->pend = hi; }
        else { f->flags |= 16; f->vstart = lo; f->vend = hi; }
        return 1;
    }
    if (!strcmp(s, "stripes")) {
        if (number(v, UINT32_MAX, &lo)) hi = lo;
        else if (!interval(v, UINT32_MAX, &lo, &hi)) return 0;
        f->flags |= 128;
        f->stripes_min = lo;
        f->stripes_max = hi;
        return 1;
    }
    int usage = !strcmp(s, "usage");
    if (!usage && strcmp(s, "limit")) return 0;
    uint64_t *field = usage ? &f->usage : &f->limit;
    if (number(v, usage ? 100 : UINT64_MAX, field)) {
        f->flags |= usage ? 2 : 32;
    } else {
        if (!interval(v, usage ? 100 : UINT32_MAX, &lo, &hi)) return 0;
        f->flags |= usage ? 1024 : 64;
        *field = (hi << 32) | lo;
    }
    return 1;
}

static int options(int count, char **argv, btrfs_balance_args_t *args)
{
    unsigned kinds = 0;
    for (int i = 0; i < count; i++) {
        char *option = argv[i];
        if (!strcmp(option, "-f") || !strcmp(option, "--force")) { args->flags |= 8; continue; }
        if (*option != '-' || !option[1]) return 0;
        unsigned k, bit;
        switch (option[1]) {
        case 'd': k = 0; bit = 1; break;
        case 'm': k = 1; bit = 4; break;
        case 's': k = 2; bit = 2; break;
        default: return 0;
        }
        kinds |= bit;
        char *value = option + 2;
        if (*value == '=') value++;
        if (!*value) continue;
        char *part;
        while ((part = strsep(&value, ",")) != NULL)
            if (!filter(&args->filters[k], part)) return 0;
    }
    if ((kinds & 6) == 4) { args->filters[2] = args->filters[1]; kinds |= 2; }
    args->flags |= kinds ? kinds : 7;
    return 1;
}

int balance_command(int argc, char **argv)
{
    if (argc < 2) goto invalid;
    btrfs_balance_args_t args = {0};
    unsigned long req = BT_BALANCE_V2, ctl = 0;
    if (!strcmp(argv[0], "start")) {
        if (!options(argc - 2, argv + 1, &args)) goto invalid;
    } else if (argc != 2) goto invalid;
    else if (!strcmp(argv[0], "resume")) args.flags = 16;
    else if (!strcmp(argv[0], "status")) req = BT_BALANCE_STATUS;
    else if (!strcmp(argv[0], "pause")) { req = BT_BALANCE_CTL; ctl = 1; }
    else if (!strcmp(argv[0], "cancel")) { req = BT_BALANCE_CTL; ctl = 2; }
    else goto invalid;
    int fd = open(argv[argc - 1], O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = ctl ? ioctl(fd, req, ctl) : ioctl(fd, req, &args);
    int saved = errno;
    close(fd);
    if (req == BT_BALANCE_STATUS && rc < 0 && saved == ENOTCONN) {
        puts("No balance found");
        return 0;
    }
    if (!rc && !ctl) {
        const char *status = req == BT_BALANCE_STATUS ? (args.state & 1 ? "running" : "paused") : "finished";
        printf("Balance %s, %llu of %llu selected block groups relocated (%llu considered)\n",
               status, (unsigned long long)args.completed, (unsigned long long)args.expected,
               (unsigned long long)args.considered);
    }
    if (rc > 0) { saved = EBUSY; rc = -1; }
    errno = saved;
    return rc;
invalid:
    fputs("Usage: a20-btrfs balance start [-f] [-dFILTERS] [-mFILTERS] [-sFILTERS] PATH\n"
          "       a20-btrfs balance status|pause|resume|cancel PATH\n", stderr);
    errno = EINVAL;
    return -1;
}
