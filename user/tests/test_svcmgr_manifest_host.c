/* Host tests for the shared service-manifest parser. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "svcmgr_manifest.h"

static int fake_group(void *ctx, const char *name, uint32_t *out_gid)
{
    (void)ctx;
    if (!strcmp(name, "a20-rawio"))
        *out_gid = 2;
    else if (!strcmp(name, "a20-fs"))
        *out_gid = 3;
    else if (!strcmp(name, "a20-admin"))
        *out_gid = 4;
    else
        return -1;
    return 0;
}

static int parse(const char *text, svcmgr_manifest_entry_t *entries,
                 uint32_t capacity, uint32_t *count, char *err, size_t err_cap)
{
    return svcmgr_manifest_parse(text, (uint32_t)strlen(text), "rv", fake_group,
                                 NULL, 7, entries, capacity, count, err,
                                 (uint32_t)err_cap);
}

int main(void)
{
    {
        static const char group[] =
            "root:x:0:\n"
            "daemon:x:1:\n"
            "a20-rawio:x:2:\n"
            "a20-fs:*:3:\n"
            "empty::41:\n";
        uint32_t gid = 0;
        assert(svcmgr_group_text_lookup(group, (uint32_t)strlen(group),
                                        "a20-rawio", &gid) == 0 && gid == 2);
        assert(svcmgr_group_text_lookup(group, (uint32_t)strlen(group),
                                        "a20-fs", &gid) == 0 && gid == 3);
        assert(svcmgr_group_text_lookup(group, (uint32_t)strlen(group),
                                        "empty", &gid) == 0 && gid == 41);
        assert(svcmgr_group_text_lookup(group, (uint32_t)strlen(group),
                                        "missing", &gid) != 0);
    }

    static const char valid[] =
        "# supervisor policy\r\n"
        "[service rtcd]\r\n"
        "path = /bin/rtcd-%ARCH%.a20drv\r\n"
        "endpoint_slot = rtcd\r\n"
        "ping = time\r\n"
        "uid = 2\r\n"
        "gid = a20-rawio\r\n"
        "caps = CAP_SYS_RAWIO\r\n"
        "allow_uid = 0\r\n"
        "allow_gid = a20-rawio\r\n"
        "allow_caps = CAP_SYS_RAWIO\r\n"
        "\r\n"
        "[service ufsd]\r\n"
        "path = /bin/ufsd-%ARCH%\r\n"
        "endpoint_slot = service\r\n"
        "ping = echo\r\n"
        "args = /ufs %A20_UFSD_BLK% fat\r\n"
        "uid = 4\r\n"
        "gid = a20-admin\r\n"
        "caps = CAP_SYS_ADMIN,CAP_AUDIT_READ\r\n"
        "allow_uid = any\r\n"
        "allow_gid = 4\r\n"
        "max_handles = 96\r\n"
        "max_memory_mb = 64\r\n"
        "max_nproc = 64\r\n"
        "max_vmo_pages = 512\r\n"
        "cpu_quota_us = 50000\r\n"
        "cpu_period_us = 100000\r\n"
        "\r\n"
        "[service authd]\r\n"
        "path = /bin/a20-authd\r\n"
        "linux_abi = 1\r\n"
        "ping = none\r\n"
        "uid = 0\r\n"
        "gid = 0\r\n"
        "caps = none\r\n"
        "allow_uid = 0\r\n"
        "allow_gid = any\r\n";

    svcmgr_manifest_entry_t entries[SVCMGR_MANIFEST_MAX_SERVICES];
    uint32_t count = 0;
    char err[192];
    assert(parse(valid, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count, err,
                 sizeof(err)) == 0);
    assert(count == 3);

    assert(strcmp(entries[0].name, "rtcd") == 0);
    assert(strcmp(entries[0].path, "/bin/rtcd-rv.a20drv") == 0);
    assert(entries[0].endpoint_slot == SVCMGR_MANIFEST_SLOT_RTCD);
    assert(entries[0].ping_kind == SVCMGR_MANIFEST_PING_TIME);
    assert(entries[0].uid == 2);
    assert(entries[0].gid == 2);
    assert(entries[0].caps == (1ULL << 17));
    assert(entries[0].allowed_uid == 0);
    assert(entries[0].allowed_gid == 2);
    assert(entries[0].allowed_caps == (1ULL << 17));

    assert(strcmp(entries[1].path, "/bin/ufsd-rv") == 0);
    assert(strcmp(entries[1].args, "/ufs 7 fat") == 0);
    assert(entries[1].endpoint_slot == SVCMGR_MANIFEST_SLOT_SERVICE);
    assert(entries[1].gid == 4);
    assert(entries[1].allowed_uid == SVCMGR_MANIFEST_ANY_UID);
    assert(entries[1].allowed_gid == 4);
    assert(entries[1].caps == ((1ULL << 21) | (1ULL << 37)));
    assert(entries[1].max_handles == 96);
    assert(entries[1].max_memory_mb == 64);
    assert(entries[1].max_nproc == 64);
    assert(entries[1].max_vmo_pages == 512);
    assert(entries[1].cpu_quota_us == 50000);
    assert(entries[1].cpu_period_us == 100000);
    assert(entries[0].max_handles == 0);
    assert(entries[0].max_memory_mb == 0);
    assert(entries[0].max_nproc == 0);
    assert(entries[0].max_vmo_pages == 0);
    assert(entries[0].cpu_quota_us == 0);
    assert(entries[0].cpu_period_us == 0);

    assert(strcmp(entries[2].name, "authd") == 0);
    assert(entries[2].linux_abi == 1);
    assert(entries[2].ping_kind == SVCMGR_MANIFEST_PING_NONE);
    assert(entries[2].caps == 0);

    /* Missing explicit security fields is an error, not a default. */
    {
        static const char missing[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "[service half]\n"
            "path = /bin/half-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 5\n";
        assert(parse(missing, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count, err,
                     sizeof(err)) != 0);
        assert(strstr(err, "uid, gid and caps") != NULL);
    }

    /* Unknown group names fail while loading. */
    {
        static const char bad_group[] =
            "[service rtcd]\n"
            "path = /bin/rtcd-%ARCH%.a20drv\n"
            "endpoint_slot = rtcd\n"
            "ping = time\n"
            "uid = 2\n"
            "gid = no-such-group\n"
            "caps = CAP_SYS_RAWIO\n"
            "allow_uid = 0\n"
            "allow_gid = any\n";
        assert(parse(bad_group, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "unknown group") != NULL);
    }

    /* Linux-ABI privileges cannot be silently ignored. */
    {
        static const char bad_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 1\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n";
        assert(parse(bad_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "inherit uid 0") != NULL);
    }

    /* Unknown keys and expansion tokens fail closed. */
    {
        static const char unknown_key[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "permit_everything = 1\n";
        assert(parse(unknown_key, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "unknown key") != NULL);

        static const char bad_token[] =
            "[service echod]\n"
            "path = /bin/%NOPE%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n";
        assert(parse(bad_token, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "expansion token") != NULL);
    }

    /* Duplicate sections and unknown capability bits are rejected. */
    {
        static const char duplicate[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "[service echod]\n"
            "path = /bin/other-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n";
        assert(parse(duplicate, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "duplicate service") != NULL);

        static const char bad_cap[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = 0x20000000000\n"
            "allow_uid = any\n"
            "allow_gid = any\n";
        assert(parse(bad_cap, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "capability") != NULL);
    }

    /* Handle quotas are optional, bounded, and Native-only. */
    {
        static const char bad_zero[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_handles = 0\n";
        assert(parse(bad_zero, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "max_handles") != NULL);

        static const char bad_large[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_handles = 2097153\n";
        assert(parse(bad_large, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "max_handles") != NULL);

        static const char bad_dup[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_handles = 32\n"
            "max_handles = 64\n";
        assert(parse(bad_dup, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "duplicate key") != NULL);

        static const char bad_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 0\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n"
            "max_handles = 64\n";
        assert(parse(bad_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES, &count,
                     err, sizeof(err)) != 0);
        assert(strstr(err, "Native handle quota") != NULL);

        static const char bad_mem_zero[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_memory_mb = 0\n";
        assert(parse(bad_mem_zero, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_memory_mb") != NULL);

        static const char bad_mem_large[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_memory_mb = 4097\n";
        assert(parse(bad_mem_large, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_memory_mb") != NULL);

        static const char bad_mem_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 0\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n"
            "max_memory_mb = 64\n";
        assert(parse(bad_mem_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "Native memory quota") != NULL);

        static const char bad_nproc_zero[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_nproc = 0\n";
        assert(parse(bad_nproc_zero, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_nproc") != NULL);

        static const char bad_nproc_large[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_nproc = 4097\n";
        assert(parse(bad_nproc_large, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_nproc") != NULL);

        static const char bad_nproc_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 0\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n"
            "max_nproc = 32\n";
        assert(parse(bad_nproc_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "Native process quota") != NULL);
    }

    /* VMO-page and CPU-bandwidth quotas are bounded and Native-only. */
    {
        static const char bad_vmo_zero[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_vmo_pages = 0\n";
        assert(parse(bad_vmo_zero, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_vmo_pages") != NULL);

        static const char bad_vmo_large[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "max_vmo_pages = 1048577\n";
        assert(parse(bad_vmo_large, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "max_vmo_pages") != NULL);

        static const char bad_vmo_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 0\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n"
            "max_vmo_pages = 32\n";
        assert(parse(bad_vmo_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "Native VMO page quota") != NULL);

        static const char bad_cpu_zero[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "cpu_quota_us = 0\n";
        assert(parse(bad_cpu_zero, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "cpu_quota_us") != NULL);

        static const char bad_cpu_period[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "cpu_quota_us = 10000\n"
            "cpu_period_us = 999\n";
        assert(parse(bad_cpu_period, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "cpu_period_us") != NULL);

        static const char bad_cpu_no_quota[] =
            "[service echod]\n"
            "path = /bin/svc-echod-%ARCH%\n"
            "endpoint_slot = service\n"
            "ping = echo\n"
            "uid = 3\n"
            "gid = a20-fs\n"
            "caps = none\n"
            "allow_uid = any\n"
            "allow_gid = any\n"
            "cpu_period_us = 100000\n";
        assert(parse(bad_cpu_no_quota, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "cpu_period_us requires") != NULL);

        static const char bad_cpu_linux[] =
            "[service authd]\n"
            "path = /bin/a20-authd\n"
            "linux_abi = 1\n"
            "ping = none\n"
            "uid = 0\n"
            "gid = 0\n"
            "caps = none\n"
            "allow_uid = 0\n"
            "allow_gid = any\n"
            "cpu_quota_us = 50000\n"
            "cpu_period_us = 100000\n";
        assert(parse(bad_cpu_linux, entries, SVCMGR_MANIFEST_MAX_SERVICES,
                     &count, err, sizeof(err)) != 0);
        assert(strstr(err, "Native CPU bandwidth quota") != NULL);
    }

    printf("SVCMGR_MANIFEST_HOST: PASS\n");
    return 0;
}
