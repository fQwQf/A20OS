/*
 * Shared service-manifest model for the A20 supervisor.
 *
 * The manifest is root-owned policy, not build-time data.  The Rust
 * supervisor (svcmgr.rs) is the single implementation and consumes exactly
 * this parser, applying the resulting uid/gid/capability record at the
 * process-creation boundary.  Group names
 * are resolved against /etc/group while the manifest is loaded; the running
 * manager never performs a name lookup.
 */
#ifndef A20_SVCMGR_MANIFEST_H
#define A20_SVCMGR_MANIFEST_H

#include <stdint.h>
#include <stddef.h>

#define SVCMGR_MANIFEST_MAX_SERVICES 8u
#define SVCMGR_MANIFEST_NAME_MAX     32u
#define SVCMGR_MANIFEST_PATH_MAX     128u
#define SVCMGR_MANIFEST_ARGS_MAX     160u

#define SVCMGR_MANIFEST_ANY_UID 0xFFFFFFFFu
#define SVCMGR_MANIFEST_ANY_GID 0xFFFFFFFFu

/* The kernel's Native credential space ends at CAP_CHECKPOINT_RESTORE (40).
 * A manifest may not name or set bits outside this mask. */
#define SVCMGR_MANIFEST_CAP_VALID ((1ULL << 41) - 1)

/* Matches the kernel's A20_LIMIT_HANDLES_ABSOLUTE (2 << 20); a manifest
 * handle quota can only narrow the per-task capability table budget. */
#define SVCMGR_MANIFEST_HANDLES_MAX (2u << 20)

/* Matches A20_LIMIT_MEMORY_ABSOLUTE (4 GiB); exposed as megabytes of
 * RLIMIT_AS for Native services. */
#define SVCMGR_MANIFEST_MEMORY_MAX_MB 4096u

/* Matches A20_LIMIT_THREADS_ABSOLUTE (4096); exposed as RLIMIT_NPROC for
 * Native services.  Clone/thread creation checks this through the shared
 * RLIMIT_NPROC validation path. */
#define SVCMGR_MANIFEST_NPROC_MAX 4096u

/* Matches the kernel spawn v9 service-group bounds. */
#define SVCMGR_MANIFEST_VMO_PAGES_MAX (1u << 20)
#define SVCMGR_MANIFEST_CPU_QUOTA_US_MAX 1000000000u
#define SVCMGR_MANIFEST_CPU_PERIOD_US_MIN 1000u
#define SVCMGR_MANIFEST_CPU_PERIOD_US_MAX 1000000000u

/* These mirror A20_SVC_ENDPOINT_SLOT and A20_RTCD_EP_SLOT; the managers
 * static-assert that the generated IDL still agrees. */
#define SVCMGR_MANIFEST_SLOT_SERVICE 104u
#define SVCMGR_MANIFEST_SLOT_RTCD    107u

enum svcmgr_manifest_ping {
    SVCMGR_MANIFEST_PING_ECHO = 0,
    SVCMGR_MANIFEST_PING_TIME = 1,
    SVCMGR_MANIFEST_PING_NONE = 2,
};

typedef struct svcmgr_manifest_entry {
    char     name[SVCMGR_MANIFEST_NAME_MAX];
    char     path[SVCMGR_MANIFEST_PATH_MAX];
    char     args[SVCMGR_MANIFEST_ARGS_MAX];
    uint32_t endpoint_slot;
    uint32_t uid;
    uint32_t gid;
    uint32_t allowed_uid;
    uint32_t allowed_gid;
    uint64_t caps;
    uint64_t allowed_caps;
    uint8_t  ping_kind;
    uint8_t  linux_abi;
    uint8_t  reserved[2];
    uint32_t max_handles;   /* 0 = kernel default; else capability quota */
    uint32_t max_memory_mb; /* 0 = unlimited; else RLIMIT_AS cap in MiB */
    uint32_t max_nproc;     /* 0 = kernel default; else RLIMIT_NPROC cap */
    uint32_t max_vmo_pages; /* 0 = unlimited; else materialized VMO page budget */
    uint32_t cpu_quota_us;  /* 0 = unlimited; else CPU bandwidth quota (us) */
    uint32_t cpu_period_us; /* 0 = kernel default period; else period (us) */
} svcmgr_manifest_entry_t;

/*
 * Resolve one group name.  Returns 0 and stores the numeric gid on success,
 * non-zero when the name is unknown.  The parser calls this only for group
 * values that are not decimal numbers.
 */
typedef int (*svcmgr_group_lookup_fn)(void *ctx, const char *name,
                                      uint32_t *out_gid);

/*
 * Resolve `name` in raw /etc/group text.  Exposed separately so the host test
 * exercises the real name:password:gid:members field layout.
 */
int svcmgr_group_text_lookup(const char *text, uint32_t text_len,
                             const char *name, uint32_t *out_gid);

/*
 * Pure, allocation-free parser.  `%ARCH%` and `%A20_UFSD_BLK%` are expanded
 * in path/args.  Returns 0 on success; on failure returns -1 and writes a
 * bound, line-numbered diagnostic into err.
 */
int svcmgr_manifest_parse(const char *text, uint32_t text_len,
                          const char *arch_tag,
                          svcmgr_group_lookup_fn group_lookup,
                          void *group_ctx, uint32_t ufsd_blk,
                          svcmgr_manifest_entry_t *entries,
                          uint32_t capacity, uint32_t *out_count,
                          char *err, uint32_t err_cap);

/*
 * Load /etc/a20/services.conf after checking that it is a regular file owned
 * by uid 0 with no group/other write permission.  /etc/group is read lazily
 * (and checked the same way) only when the manifest uses a group name.
 */
int svcmgr_manifest_load(svcmgr_manifest_entry_t *entries, uint32_t capacity,
                         uint32_t ufsd_blk, uint32_t *out_count,
                         char *err, uint32_t err_cap);

#define A20_SVCMGR_MANIFEST_PATH "/etc/a20/services.conf"

#endif /* A20_SVCMGR_MANIFEST_H */
