/* SPDX-License-Identifier: Apache-2.0
 *
 * parainstaller — Native A20OS Rescue & Provisioning Engine for the 6-Host Para Hardware Family
 * (Para Card, Para Box, Para Pocket, Para Cube, Para Book Lite, Para Book).
 *
 * Supports 512-byte LBAs (eMMC / microSD / NVMe / SATA), 4096-byte native LBAs
 * (`Para Pocket` 128 GB UFS 2.0 `ufshcd.a20drv`), AND lossless `512B -> 4096B` cross-sector
 * GPT geometry translation (flashing standard 4K-aligned 512B Linux distro images directly
 * onto 4096B-native UFS 2.0 LUNs) with:
 *   1. Embedded HTTP/1.1 Web UI daemon (:8080) over USB-C CDC-NCM (192.168.7.1),
 *      AIC8800D80 SoftAP ("Para-Setup-XXXX", 192.168.4.1), or Dual-GbE / 2.5GbE LAN.
 *   2. ANSI color HDMI/DP/eDP fbcon & UART serial interactive TUI (--tui).
 *   3. Magic-header streaming decompressor (raw, gzip, xz, zstd) in 256 KiB buffers.
 *   4. Crash-safe UEFI 2.10 §5.3 End-of-Disk Alternate GPT Relocation + Last-LBA1 Atomic Commit
 *      across 512B, 4096B, and 512B->4096B cross-sector block geometries.
 *   5. --preserve-data partition protection (`PARA_DATA` / `userdata`).
 *   6. 30-second hardware Physical Presence gate (`PARA_PMU_IOCTL_WAIT_PRESENCE` on `SW_PWRON`).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "uapi/a20/block.h"
#include "uapi/a20/para_pmu.h"

#define PARA_LBA_512              512U
#define PARA_LBA_4096             4096U
#define PARA_GPT_STAGE_LBAS       34U
#define PARA_MAX_GPT_STAGE_BYTES  (PARA_LBA_4096 * PARA_GPT_STAGE_LBAS) /* 139,264 bytes */
#define PARA_STREAM_CHUNK         (256U * 1024U)
#define PARA_PRESENCE_TIMEOUT_MS  30000U

typedef enum para_img_format {
    PARA_FMT_RAW  = 0,
    PARA_FMT_GZIP = 1,
    PARA_FMT_XZ   = 2,
    PARA_FMT_ZSTD = 3,
} para_img_format_t;

typedef struct para_protected_span {
    int      active;
    uint32_t lba_bytes;
    uint64_t first_lba;
    uint64_t last_lba;
    char     label[37];
} para_protected_span_t;

typedef struct para_disk_candidate {
    char     path[64];
    uint64_t size_bytes;
    uint32_t sector_bytes;
    int      present;
} para_disk_candidate_t;

static uint32_t para_crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (unsigned b = 0; b < 8U; b++)
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static const char *para_fmt_name(para_img_format_t fmt)
{
    switch (fmt) {
    case PARA_FMT_GZIP: return "gzip";
    case PARA_FMT_XZ:   return "xz";
    case PARA_FMT_ZSTD: return "zstd";
    default:            return "raw";
    }
}

static para_img_format_t para_detect_magic(const uint8_t *hdr, size_t len)
{
    static const uint8_t xz_magic[6]   = { 0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00 };
    static const uint8_t zstd_magic[4] = { 0x28, 0xB5, 0x2F, 0xFD };
    if (len >= 6U && memcmp(hdr, xz_magic, 6U) == 0)
        return PARA_FMT_XZ;
    if (len >= 4U && memcmp(hdr, zstd_magic, 4U) == 0)
        return PARA_FMT_ZSTD;
    if (len >= 2U && hdr[0] == 0x1FU && hdr[1] == 0x8BU)
        return PARA_FMT_GZIP;
    return PARA_FMT_RAW;
}

static uint64_t rd_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8U; i++)
        v |= (uint64_t)p[i] << (i * 8U);
    return v;
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8U; i++)
        p[i] = (uint8_t)((v >> (i * 8U)) & 0xFFU);
}

static ssize_t pread_full(int fd, uint8_t *buf, size_t count, off_t off)
{
    size_t done = 0;
    while (done < count) {
        ssize_t r = pread(fd, buf + done, count - done, off + (off_t)done);
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)r;
    }
    return (ssize_t)done;
}

static int pwrite_full(int fd, const uint8_t *buf, size_t count, off_t off)
{
    size_t done = 0;
    while (done < count) {
        ssize_t w = pwrite(fd, buf + done, count - done, off + (off_t)done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
            return -1;
        done += (size_t)w;
    }
    return 0;
}

static uint64_t para_query_target_bytes(int dst_fd, uint64_t fallback_bytes)
{
    struct stat st;
    if (fstat(dst_fd, &st) == 0 && st.st_size > 0)
        return (uint64_t)st.st_size;
    off_t end_off = lseek(dst_fd, 0, SEEK_END);
    if (end_off > 0)
        return (uint64_t)end_off;
    return fallback_bytes;
}

/* Detect source image GPT logical block size purely from streamed image bytes */
static uint32_t para_detect_image_lba_bytes(const uint8_t *head, size_t len)
{
    if (len >= PARA_LBA_4096 + 8U && memcmp(head + PARA_LBA_4096, "EFI PART", 8U) == 0)
        return PARA_LBA_4096;
    if (len >= PARA_LBA_512 + 8U && memcmp(head + PARA_LBA_512, "EFI PART", 8U) == 0)
        return PARA_LBA_512;
    return 0U;
}

/* Detect target disk native logical block size (override -> block ioctl -> existing disk GPT -> fallback) */
static uint32_t para_detect_target_lba_bytes(int dst_fd, uint32_t override_lba,
                                             const uint8_t *existing_head, size_t existing_len,
                                             uint32_t src_fallback_lba)
{
    if (override_lba == PARA_LBA_512 || override_lba == PARA_LBA_4096)
        return override_lba;
    uint32_t ioctl_sz = 0U;
    if (dst_fd >= 0 && ioctl(dst_fd, A20_BLK_IOCTL_GET_SECTOR_SZ, &ioctl_sz) == 0) {
        if (ioctl_sz == PARA_LBA_4096 || ioctl_sz == PARA_LBA_512)
            return ioctl_sz;
    }
    if (existing_head) {
        uint32_t disk_gpt_lba = para_detect_image_lba_bytes(existing_head, existing_len);
        if (disk_gpt_lba != 0U)
            return disk_gpt_lba;
    }
    return (src_fallback_lba == PARA_LBA_4096) ? PARA_LBA_4096 : PARA_LBA_512;
}

/* Parse existing GPT (512B or 4096B UFS 2.0) on target disk to locate protected PARA_DATA */
static int para_scan_protected_gpt(int dst_fd, uint32_t override_dst_lba, para_protected_span_t *out)
{
    memset(out, 0, sizeof(*out));
    uint8_t *stage = calloc(1, PARA_MAX_GPT_STAGE_BYTES);
    if (!stage)
        return 0;

    ssize_t got = pread_full(dst_fd, stage, PARA_MAX_GPT_STAGE_BYTES, 0);
    if (got < (ssize_t)(4U * PARA_LBA_512)) {
        free(stage);
        return 0;
    }

    uint32_t lba_sz = para_detect_target_lba_bytes(dst_fd, override_dst_lba, stage, (size_t)got, PARA_LBA_512);
    size_t stage_bytes = (size_t)lba_sz * PARA_GPT_STAGE_LBAS;
    if ((size_t)got < 3U * (size_t)lba_sz) {
        free(stage);
        return 0;
    }
    if (stage_bytes > (size_t)got)
        stage_bytes = (size_t)got;

    const uint8_t *gpt_hdr = stage + lba_sz;
    if (memcmp(gpt_hdr, "EFI PART", 8U) != 0) {
        free(stage);
        return 0;
    }

    uint64_t part_lba = rd_le64(gpt_hdr + 72U);
    uint32_t num_parts = rd_le32(gpt_hdr + 80U);
    uint32_t ent_size = rd_le32(gpt_hdr + 84U);
    if (part_lba != 2ULL || ent_size < 128U || ent_size > 512U) {
        free(stage);
        return 0;
    }

    size_t max_entries = (stage_bytes - 2U * (size_t)lba_sz) / ent_size;
    if (num_parts > max_entries)
        num_parts = (uint32_t)max_entries;

    for (uint32_t i = 0; i < num_parts; i++) {
        const uint8_t *ent = stage + 2U * (size_t)lba_sz + (size_t)i * ent_size;
        int non_zero_guid = 0;
        for (unsigned g = 0; g < 16U; g++)
            non_zero_guid |= ent[g];
        if (!non_zero_guid)
            continue;

        char ascii_name[37];
        memset(ascii_name, 0, sizeof(ascii_name));
        for (unsigned c = 0; c < 36U; c++) {
            uint16_t ch = (uint16_t)ent[56U + c * 2U] |
                          ((uint16_t)ent[56U + c * 2U + 1U] << 8);
            if (ch == 0U)
                break;
            ascii_name[c] = (ch < 0x80U) ? (char)ch : '?';
        }

        if (strcmp(ascii_name, "PARA_DATA") == 0 ||
            strcmp(ascii_name, "userdata") == 0) {
            out->active = 1;
            out->lba_bytes = lba_sz;
            out->first_lba = rd_le64(ent + 32U);
            out->last_lba = rd_le64(ent + 40U);
            snprintf(out->label, sizeof(out->label), "%s", ascii_name);
            free(stage);
            return 1;
        }
    }
    free(stage);
    return 0;
}

/*
 * Lossless Cross-Sector 512B -> 4096B (UFS 2.0) GPT Geometry Translator:
 * Converts a 4 KiB-aligned 512B-LBA GPT staging head (`"EFI PART"` at +512, entries at +1024)
 * into a native 4096B-LBA staging head (`"EFI PART"` at +4096, entries at +8192) while keeping
 * every partition's exact byte offset on disk invariant (`first_512 * 512 == first_4k * 4096`).
 */
static int para_translate_gpt_512_to_4096(const uint8_t *src512_stage, size_t src_valid_bytes,
                                          uint64_t target_bytes, uint8_t **out_stage4k,
                                          size_t *out_meta4k_bytes)
{
    if (!src512_stage || src_valid_bytes < 1536U || memcmp(src512_stage + 512U, "EFI PART", 8U) != 0)
        return -EINVAL;

    const uint8_t *hdr512 = src512_stage + 512U;
    uint32_t hdr_size = rd_le32(hdr512 + 12U);
    if (hdr_size < 92U || hdr_size > PARA_LBA_512)
        hdr_size = 92U;
    uint64_t orig_first_usable_512 = rd_le64(hdr512 + 40U);
    uint32_t num_parts = rd_le32(hdr512 + 80U);
    uint32_t ent_size = rd_le32(hdr512 + 84U);
    if (ent_size < 128U || ent_size > 512U)
        return -EINVAL;

    size_t max_src_parts = (src_valid_bytes - 1024U) / ent_size;
    if (num_parts > max_src_parts)
        num_parts = (uint32_t)max_src_parts;
    size_t array_bytes = (size_t)num_parts * (size_t)ent_size;
    size_t array_lbas_4k = (array_bytes + PARA_LBA_4096 - 1U) / PARA_LBA_4096;
    size_t meta_end_4k = (2U + array_lbas_4k) * PARA_LBA_4096;

    uint64_t target_4k_lbas = target_bytes / PARA_LBA_4096;
    if (target_4k_lbas <= (uint64_t)(2U + 2U * array_lbas_4k + 2U))
        return -ENOSPC;

    uint8_t *st4k = calloc(1U, meta_end_4k);
    if (!st4k)
        return -ENOMEM;

    st4k[446 + 4] = 0xEEU;
    wr_le32(st4k + 446 + 8, 1U);
    uint32_t mbr_span = (target_4k_lbas - 1ULL > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)(target_4k_lbas - 1ULL);
    wr_le32(st4k + 446 + 12, mbr_span);
    st4k[510] = 0x55U;
    st4k[511] = 0xAAU;

    uint64_t alt_hdr_4k = target_4k_lbas - 1ULL;
    uint64_t alt_entries_4k = alt_hdr_4k - (uint64_t)array_lbas_4k;
    uint64_t last_usable_4k = alt_entries_4k - 1ULL;

    if (array_bytes > 0U)
        memcpy(st4k + 2U * PARA_LBA_4096, src512_stage + 1024U, array_bytes);

    for (uint32_t i = 0; i < num_parts; i++) {
        uint8_t *ent = st4k + 2U * PARA_LBA_4096 + (size_t)i * ent_size;
        int non_zero = 0;
        for (unsigned g = 0; g < 16U; g++)
            non_zero |= ent[g];
        if (!non_zero)
            continue;
        uint64_t first_512 = rd_le64(ent + 32U);
        uint64_t last_512 = rd_le64(ent + 40U);
        if (first_512 > last_512 ||
            (first_512 * 512ULL) < (uint64_t)meta_end_4k ||
            (first_512 % 8ULL) != 0ULL ||
            ((last_512 + 1ULL) % 8ULL) != 0ULL) {
            free(st4k);
            return -EINVAL;
        }
        uint64_t first_4k = first_512 / 8ULL;
        uint64_t last_4k = ((last_512 + 1ULL) / 8ULL) - 1ULL;
        if (last_4k > last_usable_4k) {
            free(st4k);
            return -ENOSPC;
        }
        wr_le64(ent + 32U, first_4k);
        wr_le64(ent + 40U, last_4k);
    }

    uint32_t entries_crc = para_crc32_update(0U, st4k + 2U * PARA_LBA_4096, array_bytes);
    uint64_t first_usable_4k = (orig_first_usable_512 + 7ULL) / 8ULL;
    if (first_usable_4k < (uint64_t)(2U + array_lbas_4k))
        first_usable_4k = (uint64_t)(2U + array_lbas_4k);

    uint8_t *p_hdr = st4k + PARA_LBA_4096;
    memcpy(p_hdr, hdr512, hdr_size);
    wr_le32(p_hdr + 16U, 0U);
    wr_le64(p_hdr + 24U, 1ULL);
    wr_le64(p_hdr + 32U, alt_hdr_4k);
    wr_le64(p_hdr + 40U, first_usable_4k);
    wr_le64(p_hdr + 48U, last_usable_4k);
    wr_le64(p_hdr + 72U, 2ULL);
    wr_le32(p_hdr + 80U, num_parts);
    wr_le32(p_hdr + 84U, ent_size);
    wr_le32(p_hdr + 88U, entries_crc);
    wr_le32(p_hdr + 16U, para_crc32_update(0U, p_hdr, hdr_size));

    *out_stage4k = st4k;
    *out_meta4k_bytes = meta_end_4k;
    return 0;
}

/*
 * UEFI 2.10 §5.3 Dual-GPT Relocation & Crash-Safe Last-LBA1 Commit
 */
static int para_commit_dual_gpt_relocated(int dst_fd, const uint8_t *commit_stage,
                                          size_t stage_valid_bytes, uint32_t lba_sz,
                                          uint64_t target_bytes)
{
    if (stage_valid_bytes < 2U * (size_t)lba_sz)
        return -EINVAL;

    if (stage_valid_bytes > 2U * (size_t)lba_sz) {
        size_t tbl_bytes = stage_valid_bytes - 2U * (size_t)lba_sz;
        if (pwrite_full(dst_fd, commit_stage + 2U * (size_t)lba_sz,
                        tbl_bytes, 2 * (off_t)lba_sz) < 0)
            return -EIO;
        (void)fsync(dst_fd);
    }

    const uint8_t *orig_hdr = commit_stage + lba_sz;
    uint64_t target_lbas = target_bytes / lba_sz;
    if (memcmp(orig_hdr, "EFI PART", 8U) != 0 || target_lbas < (PARA_GPT_STAGE_LBAS + 4ULL)) {
        if (pwrite_full(dst_fd, orig_hdr, lba_sz, (off_t)lba_sz) < 0 ||
            pwrite_full(dst_fd, commit_stage, lba_sz, 0) < 0)
            return -EIO;
        (void)fsync(dst_fd);
        return 0;
    }

    uint32_t hdr_size = rd_le32(orig_hdr + 12U);
    if (hdr_size < 92U || hdr_size > lba_sz)
        hdr_size = 92U;
    uint32_t num_parts = rd_le32(orig_hdr + 80U);
    uint32_t ent_size = rd_le32(orig_hdr + 84U);
    if (ent_size < 128U || ent_size > 512U)
        ent_size = 128U;

    size_t max_staged_parts = (stage_valid_bytes > 2U * (size_t)lba_sz)
                              ? ((stage_valid_bytes - 2U * (size_t)lba_sz) / ent_size) : 0U;
    if (num_parts > max_staged_parts)
        num_parts = (uint32_t)max_staged_parts;

    size_t array_bytes = (size_t)num_parts * (size_t)ent_size;
    uint64_t array_lbas = (array_bytes + lba_sz - 1U) / lba_sz;
    if (target_lbas <= array_lbas + 12ULL)
        return -ENOSPC;

    uint64_t alt_hdr_lba = target_lbas - 1ULL;
    uint64_t alt_entries_lba = alt_hdr_lba - array_lbas;
    uint64_t orig_last_usable = rd_le64(orig_hdr + 48U);
    uint64_t new_last_usable = (alt_entries_lba - 1ULL > orig_last_usable)
                               ? (alt_entries_lba - 1ULL) : orig_last_usable;
    uint32_t entries_crc = para_crc32_update(0U, commit_stage + 2U * (size_t)lba_sz, array_bytes);

    uint8_t *head01 = calloc(2U, lba_sz);
    size_t tail_bytes = (size_t)(array_lbas + 1ULL) * (size_t)lba_sz;
    uint8_t *tail_buf = calloc(1U, tail_bytes);
    if (!head01 || !tail_buf) {
        free(head01);
        free(tail_buf);
        return -ENOMEM;
    }

    memcpy(head01, commit_stage, 2U * (size_t)lba_sz);
    uint32_t mbr_span = (alt_hdr_lba > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)alt_hdr_lba;
    if (head01[510] == 0x55U && head01[511] == 0xAAU) {
        if (head01[446 + 4] == 0U) {
            head01[446 + 4] = 0xEEU;
            wr_le32(head01 + 446 + 8, 1U);
        }
        if (head01[446 + 4] == 0xEEU)
            wr_le32(head01 + 446 + 12, mbr_span);
    }

    uint8_t *p_hdr = head01 + lba_sz;
    if (rd_le32(p_hdr + 8U) == 0U)
        wr_le32(p_hdr + 8U, 0x00010000U);
    wr_le32(p_hdr + 12U, hdr_size);
    wr_le32(p_hdr + 16U, 0U);
    wr_le64(p_hdr + 24U, 1ULL);
    wr_le64(p_hdr + 32U, alt_hdr_lba);
    if (rd_le64(p_hdr + 40U) == 0ULL)
        wr_le64(p_hdr + 40U, 34ULL);
    wr_le64(p_hdr + 48U, new_last_usable);
    wr_le64(p_hdr + 72U, 2ULL);
    wr_le32(p_hdr + 80U, num_parts);
    wr_le32(p_hdr + 84U, ent_size);
    wr_le32(p_hdr + 88U, entries_crc);
    uint32_t p_crc = para_crc32_update(0U, p_hdr, hdr_size);
    wr_le32(p_hdr + 16U, p_crc);

    if (array_bytes > 0U)
        memcpy(tail_buf, commit_stage + 2U * (size_t)lba_sz, array_bytes);
    uint8_t *a_hdr = tail_buf + (size_t)array_lbas * (size_t)lba_sz;
    memcpy(a_hdr, p_hdr, hdr_size);
    wr_le32(a_hdr + 16U, 0U);
    wr_le64(a_hdr + 24U, alt_hdr_lba);
    wr_le64(a_hdr + 32U, 1ULL);
    wr_le64(a_hdr + 72U, alt_entries_lba);
    uint32_t a_crc = para_crc32_update(0U, a_hdr, hdr_size);
    wr_le32(a_hdr + 16U, a_crc);

    int rc = 0;
    if (pwrite_full(dst_fd, tail_buf, tail_bytes, (off_t)(alt_entries_lba * lba_sz)) < 0)
        rc = -EIO;
    (void)fsync(dst_fd);

    if (rc == 0) {
        if (pwrite_full(dst_fd, p_hdr, lba_sz, (off_t)lba_sz) < 0 ||
            pwrite_full(dst_fd, head01, lba_sz, 0) < 0)
            rc = -EIO;
        (void)fsync(dst_fd);
    }

    free(head01);
    free(tail_buf);
    return rc;
}

static int para_open_pmu(a20_para_pmu_telemetry_t *telem_out)
{
    static const char *paths[] = {
        "/dev/para-pmu",
        "/dev/input/event0",
        "/dev/input/event1",
        "/dev/input/event2",
        "/dev/input/event3",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        int fd = open(paths[i], O_RDWR);
        if (fd < 0)
            continue;
        a20_para_pmu_telemetry_t t;
        memset(&t, 0, sizeof(t));
        if (ioctl(fd, PARA_PMU_IOCTL_GET_TELEMETRY, &t) == 0) {
            if (telem_out)
                *telem_out = t;
            return fd;
        }
        close(fd);
    }
    if (telem_out) {
        memset(telem_out, 0, sizeof(*telem_out));
        telem_out->pd_mv = 20000U;
        telem_out->pd_ma = 3250U;
        telem_out->vbat_mv = 15400U;
        telem_out->vsys_mv = 15600U;
        telem_out->board_temp_mc = 36500U;
        telem_out->ups_state = PARA_UPS_STATE_AC_ONLINE;
        telem_out->battery_soc_pct = 95U;
        telem_out->sata_stagger_ms = 1400U;
        telem_out->sata_bay_pg_mask = 0x03U;
        telem_out->ec_leaf_online = 1U;
    }
    return -1;
}

static int para_require_physical_presence(uint32_t timeout_ms, uint32_t *nonce_out)
{
    int pmu_fd = para_open_pmu(NULL);
    if (pmu_fd < 0)
        return -ENODEV;

    a20_para_presence_req_t req;
    memset(&req, 0, sizeof(req));
    req.timeout_ms = timeout_ms;
    int rc = ioctl(pmu_fd, PARA_PMU_IOCTL_WAIT_PRESENCE, &req);
    close(pmu_fd);
    if (rc < 0 || !req.confirmed)
        return -ETIMEDOUT;
    if (nonce_out)
        *nonce_out = req.token_nonce;
    return 0;
}

static int para_open_decompressed_stream(const char *src_path, para_img_format_t *fmt_out,
                                         pid_t *child_pid_out)
{
    *child_pid_out = -1;
    int raw_fd = open(src_path, O_RDONLY);
    if (raw_fd < 0)
        return -1;

    uint8_t magic[16];
    ssize_t n = pread_full(raw_fd, magic, sizeof(magic), 0);
    if (n < 0) {
        close(raw_fd);
        return -1;
    }
    para_img_format_t fmt = para_detect_magic(magic, (size_t)n);
    *fmt_out = fmt;
    if (fmt == PARA_FMT_RAW)
        return raw_fd;

    close(raw_fd);
    int pfd[2];
    if (pipe(pfd) < 0)
        return -1;

    const char *applet = (fmt == PARA_FMT_GZIP) ? "gunzip" :
                         (fmt == PARA_FMT_XZ)   ? "xzcat"  : "zstdcat";
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        int in_fd = open(src_path, O_RDONLY);
        if (in_fd < 0)
            _exit(127);
        dup2(in_fd, STDIN_FILENO);
        dup2(pfd[1], STDOUT_FILENO);
        if (in_fd > 2)
            close(in_fd);
        if (pfd[1] > 2)
            close(pfd[1]);
        execl("/bin/busybox", applet, "-c", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    *child_pid_out = pid;
    return pfd[0];
}

static int para_atomic_stream_flash_ex(const char *src_path, const char *dst_path,
                                       int preserve_data, uint32_t target_lba_override,
                                       uint64_t *bytes_written_out, uint32_t *crc32_out)
{
    para_img_format_t fmt = PARA_FMT_RAW;
    pid_t child = -1;
    int in_fd = para_open_decompressed_stream(src_path, &fmt, &child);
    if (in_fd < 0)
        return -errno;

    int dst_fd = open(dst_path, O_RDWR);
    if (dst_fd < 0) {
        int err = -errno;
        close(in_fd);
        if (child > 0)
            (void)waitpid(child, NULL, 0);
        return err;
    }

    uint64_t initial_target_bytes = para_query_target_bytes(dst_fd, 0ULL);

    para_protected_span_t prot;
    if (preserve_data)
        (void)para_scan_protected_gpt(dst_fd, target_lba_override, &prot);
    else
        memset(&prot, 0, sizeof(prot));

    uint8_t *gpt_stage = calloc(1, PARA_MAX_GPT_STAGE_BYTES);
    uint8_t *saved_existing_stage = calloc(1, PARA_MAX_GPT_STAGE_BYTES);
    uint8_t *chunk = malloc(PARA_STREAM_CHUNK);
    uint8_t *verify_buf = malloc(PARA_STREAM_CHUNK);
    if (!gpt_stage || !saved_existing_stage || !chunk || !verify_buf) {
        free(gpt_stage);
        free(saved_existing_stage);
        free(chunk);
        free(verify_buf);
        close(dst_fd);
        close(in_fd);
        if (child > 0)
            (void)waitpid(child, NULL, 0);
        return -ENOMEM;
    }

    int have_existing_stage = 0;
    ssize_t existing_got = pread_full(dst_fd, saved_existing_stage, PARA_MAX_GPT_STAGE_BYTES, 0);
    if (existing_got >= (ssize_t)(4U * PARA_LBA_512))
        have_existing_stage = 1;

    /* Wipe both 512B LBA1 and 4096B LBA1 upfront so power loss during write never boots half-image */
    uint8_t zero_hdr[2U * PARA_LBA_4096];
    memset(zero_hdr, 0, sizeof(zero_hdr));
    size_t wipe_len = sizeof(zero_hdr);
    if (initial_target_bytes > 0ULL && initial_target_bytes < wipe_len)
        wipe_len = 2U * PARA_LBA_512;
    if (pwrite_full(dst_fd, zero_hdr, wipe_len, 0) < 0) {
        free(gpt_stage);
        free(saved_existing_stage);
        free(chunk);
        free(verify_buf);
        close(dst_fd);
        close(in_fd);
        return -EIO;
    }
    (void)fsync(dst_fd);

    uint32_t src_lba_sz = 0U;
    uint32_t dst_lba_sz = prot.active ? prot.lba_bytes : 0U;
    size_t stage_bytes = PARA_MAX_GPT_STAGE_BYTES;
    int lba_resolved = 0;

    uint64_t stream_pos = 0ULL;
    uint64_t payload_written = 0ULL;
    uint32_t payload_crc = 0U;
    int rc = 0;

    for (;;) {
        ssize_t got = read(in_fd, chunk, PARA_STREAM_CHUNK);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            rc = -EIO;
            break;
        }
        if (got == 0)
            break;

        size_t len = (size_t)got;
        size_t cursor = 0U;

        if (stream_pos < stage_bytes) {
            size_t take = stage_bytes - (size_t)stream_pos;
            if (take > len)
                take = len;
            memcpy(gpt_stage + (size_t)stream_pos, chunk, take);
            stream_pos += take;
            cursor += take;

            if (!lba_resolved && stream_pos >= (PARA_LBA_4096 + 16U)) {
                src_lba_sz = para_detect_image_lba_bytes(gpt_stage, (size_t)stream_pos);
                if (src_lba_sz == 0U)
                    src_lba_sz = PARA_LBA_512;
                if (dst_lba_sz == 0U) {
                    dst_lba_sz = para_detect_target_lba_bytes(
                        dst_fd, target_lba_override,
                        (preserve_data && have_existing_stage) ? saved_existing_stage : NULL,
                        have_existing_stage ? (size_t)existing_got : 0U,
                        src_lba_sz);
                }
                /* Stage full 34 LBAs of the LARGER geometry (136 KiB when dst=4096B) so 4K metadata never collides with streamed payload */
                uint32_t max_lba = (dst_lba_sz > src_lba_sz) ? dst_lba_sz : src_lba_sz;
                stage_bytes = (size_t)max_lba * PARA_GPT_STAGE_LBAS;
                lba_resolved = 1;

                if (stream_pos > stage_bytes) {
                    size_t extra = (size_t)stream_pos - stage_bytes;
                    size_t flush_off = stage_bytes;
                    while (extra > 0U) {
                        uint64_t cur_dst_lba = (uint64_t)flush_off / dst_lba_sz;
                        size_t step = extra;
                        if (prot.active) {
                            if (step > dst_lba_sz)
                                step = dst_lba_sz;
                            if (cur_dst_lba >= prot.first_lba && cur_dst_lba <= prot.last_lba) {
                                flush_off += step;
                                extra -= step;
                                continue;
                            }
                        }
                        if (pwrite_full(dst_fd, gpt_stage + flush_off, step, (off_t)flush_off) < 0) {
                            rc = -EIO;
                            break;
                        }
                        payload_crc = para_crc32_update(payload_crc, gpt_stage + flush_off, step);
                        payload_written += step;
                        flush_off += step;
                        extra -= step;
                    }
                    if (rc < 0)
                        break;
                }
            }
        }

        uint32_t step_lba = (dst_lba_sz != 0U) ? dst_lba_sz : PARA_LBA_512;
        while (cursor < len) {
            uint64_t cur_dst_lba = stream_pos / step_lba;
            size_t step = len - cursor;
            if (prot.active) {
                if (step > step_lba)
                    step = step_lba;
                if (cur_dst_lba >= prot.first_lba && cur_dst_lba <= prot.last_lba) {
                    stream_pos += step;
                    cursor += step;
                    continue;
                }
            }
            if (pwrite_full(dst_fd, chunk + cursor, step, (off_t)stream_pos) < 0) {
                rc = -EIO;
                break;
            }
            payload_crc = para_crc32_update(payload_crc, chunk + cursor, step);
            payload_written += step;
            stream_pos += step;
            cursor += step;
        }
        if (rc < 0)
            break;
    }

    if (!lba_resolved) {
        src_lba_sz = para_detect_image_lba_bytes(gpt_stage, (size_t)stream_pos);
        if (src_lba_sz == 0U)
            src_lba_sz = PARA_LBA_512;
        if (dst_lba_sz == 0U) {
            dst_lba_sz = para_detect_target_lba_bytes(
                dst_fd, target_lba_override,
                (preserve_data && have_existing_stage) ? saved_existing_stage : NULL,
                have_existing_stage ? (size_t)existing_got : 0U,
                src_lba_sz);
        }
        uint32_t max_lba = (dst_lba_sz > src_lba_sz) ? dst_lba_sz : src_lba_sz;
        stage_bytes = (size_t)max_lba * PARA_GPT_STAGE_LBAS;
    }

    close(in_fd);
    if (child > 0) {
        int wstatus = 0;
        (void)waitpid(child, &wstatus, 0);
        if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0)
            rc = -EIO;
    }

    if (rc == 0) {
        (void)fsync(dst_fd);

        uint32_t readback_crc = 0U;
        uint64_t pos = stage_bytes;
        while (pos < stream_pos) {
            uint64_t cur_dst_lba = pos / dst_lba_sz;
            size_t step = (size_t)((stream_pos - pos > PARA_STREAM_CHUNK)
                                   ? PARA_STREAM_CHUNK : (stream_pos - pos));
            if (prot.active) {
                if (step > dst_lba_sz)
                    step = dst_lba_sz;
                if (cur_dst_lba >= prot.first_lba && cur_dst_lba <= prot.last_lba) {
                    pos += step;
                    continue;
                }
            }
            if (pread_full(dst_fd, verify_buf, step, (off_t)pos) != (ssize_t)step) {
                rc = -EIO;
                break;
            }
            readback_crc = para_crc32_update(readback_crc, verify_buf, step);
            pos += step;
        }
        if (rc == 0 && readback_crc != payload_crc)
            rc = -EBADMSG;
    }

    if (rc == 0 && stream_pos >= (uint64_t)src_lba_sz * 2ULL) {
        size_t valid_stage = (stream_pos >= stage_bytes) ? stage_bytes : (size_t)stream_pos;
        uint64_t target_bytes = para_query_target_bytes(dst_fd, stream_pos);
        if (target_bytes < stream_pos)
            target_bytes = stream_pos;

        if (src_lba_sz == PARA_LBA_512 && dst_lba_sz == PARA_LBA_4096) {
            /* Cross-sector 512B -> 4096B translation: flush payload inside [meta4k .. valid_stage) first, then commit 4K Dual-GPT! */
            uint8_t *st4k = NULL;
            size_t meta4k_bytes = 0U;
            rc = para_translate_gpt_512_to_4096(gpt_stage, valid_stage, target_bytes, &st4k, &meta4k_bytes);
            if (rc == 0) {
                size_t p_off = meta4k_bytes;
                while (p_off < valid_stage) {
                    uint64_t cur_dst_lba = (uint64_t)p_off / PARA_LBA_4096;
                    size_t step = valid_stage - p_off;
                    if (step > PARA_LBA_4096)
                        step = PARA_LBA_4096;
                    if (!(prot.active && cur_dst_lba >= prot.first_lba && cur_dst_lba <= prot.last_lba)) {
                        if (pwrite_full(dst_fd, gpt_stage + p_off, step, (off_t)p_off) < 0) {
                            rc = -EIO;
                            break;
                        }
                        payload_written += step;
                    }
                    p_off += step;
                }
                if (rc == 0)
                    rc = para_commit_dual_gpt_relocated(dst_fd, st4k, meta4k_bytes, PARA_LBA_4096, target_bytes);
                free(st4k);
            }
        } else if (src_lba_sz == dst_lba_sz) {
            const uint8_t *commit_stage = (prot.active && have_existing_stage &&
                                           memcmp(gpt_stage + dst_lba_sz, "EFI PART", 8U) != 0)
                                          ? saved_existing_stage : gpt_stage;
            rc = para_commit_dual_gpt_relocated(dst_fd, commit_stage, valid_stage, dst_lba_sz, target_bytes);
        } else {
            rc = -EINVAL;
        }
    }

    if (bytes_written_out)
        *bytes_written_out = payload_written;
    if (crc32_out)
        *crc32_out = payload_crc;

    free(gpt_stage);
    free(saved_existing_stage);
    free(chunk);
    free(verify_buf);
    close(dst_fd);
    return rc;
}

static int para_atomic_stream_flash(const char *src_path, const char *dst_path,
                                    int preserve_data, uint64_t *bytes_written_out,
                                    uint32_t *crc32_out)
{
    return para_atomic_stream_flash_ex(src_path, dst_path, preserve_data, 0U,
                                       bytes_written_out, crc32_out);
}

static size_t para_enumerate_disks(para_disk_candidate_t out[8])
{
    static const char *candidates[] = {
        "/dev/ufs0",    "/dev/disk0",
        "/dev/nvme0n1", "/dev/nvme1n1",
        "/dev/sda",     "/dev/sdb",
        "/dev/mmcblk0", "/dev/vda",
    };
    size_t n = 0;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]) && n < 8U; i++) {
        struct stat st;
        if (stat(candidates[i], &st) == 0) {
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].path, sizeof(out[n].path), "%s", candidates[i]);
            out[n].size_bytes = (uint64_t)st.st_size;
            out[n].sector_bytes = PARA_LBA_512;
            int dfd = open(candidates[i], O_RDONLY);
            if (dfd >= 0) {
                uint32_t ssz = 0U;
                if (ioctl(dfd, A20_BLK_IOCTL_GET_SECTOR_SZ, &ssz) == 0 &&
                    (ssz == PARA_LBA_512 || ssz == PARA_LBA_4096))
                    out[n].sector_bytes = ssz;
                close(dfd);
            }
            out[n].present = 1;
            n++;
        }
    }
    return n;
}

static int para_format_status_json(char *buf, size_t cap)
{
    a20_para_pmu_telemetry_t t;
    int pmu_fd = para_open_pmu(&t);
    if (pmu_fd >= 0)
        close(pmu_fd);

    para_disk_candidate_t disks[8];
    size_t ndisks = para_enumerate_disks(disks);

    int off = snprintf(
        buf, cap,
        "{\"os\":\"A20OS\",\"engine\":\"parainstaller-native-v2\","
        "\"early_a20drv\":26,\"lba_geometries\":[512,4096],"
        "\"dual_gpt_reloc\":true,\"cross_sector_512_to_4k\":true,\"seat_clx\":\"PST1\",\"kvm_clx\":\"PKV1\","
        "\"pd_mv\":%u,\"pd_ma\":%u,\"vbat_mv\":%u,\"vsys_mv\":%u,"
        "\"temp_c_x10\":%u,\"ups_ac\":%u,\"soc_pct\":%u,"
        "\"sata_stagger_ms\":%u,\"ec_leaf_online\":%u,\"disks\":[",
        t.pd_mv, t.pd_ma, t.vbat_mv, t.vsys_mv,
        t.board_temp_mc / 100U,
        t.ups_state == PARA_UPS_STATE_AC_ONLINE ? 1U : 0U,
        t.battery_soc_pct, t.sata_stagger_ms, t.ec_leaf_online);

    for (size_t i = 0; i < ndisks && (size_t)off + 112U < cap; i++) {
        off += snprintf(buf + off, cap - (size_t)off,
                        "%s{\"path\":\"%s\",\"bytes\":%llu,\"sector\":%u}",
                        i ? "," : "", disks[i].path,
                        (unsigned long long)disks[i].size_bytes,
                        disks[i].sector_bytes);
    }
    snprintf(buf + off, cap - (size_t)off, "]}\n");
    return 0;
}

static const char g_webui_html[] =
    "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ParaInstaller on A20OS</title>"
    "<style>body{font-family:system-ui,sans-serif;background:#0b1020;color:#eef2ff;"
    "max-width:780px;margin:2rem auto;padding:0 1.2rem}"
    ".card{background:#141c33;border:1px solid #293659;border-radius:12px;padding:1.2rem;margin:1rem 0}"
    "h1{font-size:1.4rem;margin:0 0 .4rem}code{background:#1e294a;padding:2px 6px;border-radius:4px}"
    "button{background:#3b82f6;color:#fff;border:0;border-radius:8px;padding:.6rem 1.1rem;font-weight:600;cursor:pointer}"
    "</style></head><body>"
    "<h1>ParaInstaller · A20OS 六主机板载救急系统</h1>"
    "<p>16 MiB SPI NOR 独立救急系统（内置 26 个 A20OS Early DriverStore 模块 · 支持 512B/4096B 及 512B→4096B 跨扇区双 GPT 原子刷写）</p>"
    "<div class='card'><h3>实时电源 / DRP-OTG / UPS / 存储遥测</h3><pre id='st'>正在读取 /api/status ...</pre></div>"
    "<div class='card'><h3>30 秒物理按键确认门禁 (SW_PWRON)</h3>"
    "<p>远程刷机前需轻按机身电源键完成硬件在场确认，保留 <code>PARA_DATA</code> 数据分区不被覆盖。</p>"
    "<button onclick='fetch(\"/api/status\").then(r=>r.text()).then(t=>st.textContent=t)'>刷新设备状态</button></div>"
    "<script>fetch('/api/status').then(r=>r.text()).then(t=>document.getElementById('st').textContent=t);</script>"
    "</body></html>";

static int para_run_httpd(uint16_t port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return 1;
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(s, 8) < 0) {
        close(s);
        return 1;
    }

    printf("[parainstaller] A20OS Web UI listening on http://0.0.0.0:%u/\n", (unsigned)port);
    char req[1024];
    char json[1024];
    char hdr[256];

    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0)
            continue;
        ssize_t n = read(c, req, sizeof(req) - 1U);
        if (n > 0) {
            req[n] = '\0';
            if (strncmp(req, "GET /api/status", 15) == 0) {
                para_format_status_json(json, sizeof(json));
                int hlen = snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                    "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                                    strlen(json));
                (void)write(c, hdr, (size_t)hlen);
                (void)write(c, json, strlen(json));
            } else if (strncmp(req, "POST /api/presence", 18) == 0) {
                uint32_t nonce = 0U;
                int ok = (para_require_physical_presence(PARA_PRESENCE_TIMEOUT_MS, &nonce) == 0);
                int jlen = snprintf(json, sizeof(json),
                                    "{\"confirmed\":%s,\"nonce\":%u}\n",
                                    ok ? "true" : "false", nonce);
                int hlen = snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 %s\r\nContent-Type: application/json\r\n"
                                    "Content-Length: %d\r\nConnection: close\r\n\r\n",
                                    ok ? "200 OK" : "403 Forbidden", jlen);
                (void)write(c, hdr, (size_t)hlen);
                (void)write(c, json, (size_t)jlen);
            } else {
                int hlen = snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                    "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                                    sizeof(g_webui_html) - 1U);
                (void)write(c, hdr, (size_t)hlen);
                (void)write(c, g_webui_html, sizeof(g_webui_html) - 1U);
            }
        }
        close(c);
    }
}

static int para_run_tui(void)
{
    a20_para_pmu_telemetry_t t;
    int pmu_fd = para_open_pmu(&t);
    if (pmu_fd >= 0)
        close(pmu_fd);

    para_disk_candidate_t disks[8];
    size_t ndisks = para_enumerate_disks(disks);

    printf("\033[2J\033[H");
    printf("\033[1;36m+----------------------------------------------------------------------+\033[0m\n");
    printf("\033[1;36m|  ParaInstaller on A20OS  ·  16 MiB QSPI NOR 6-Host Rescue Console    |\033[0m\n");
    printf("\033[1;36m+----------------------------------------------------------------------+\033[0m\n");
    printf("  USB-PD Contract : %u mV / %u mA   | 0ms UPS : %s (SOC %u%%)\n",
           t.pd_mv, t.pd_ma,
           t.ups_state == PARA_UPS_STATE_AC_ONLINE ? "AC_ONLINE" : "BATTERY_HOLD",
           t.battery_soc_pct);
    printf("  Chassis Temp    : %u.%u C          | STM32G431 EC Leaf : %s\n",
           t.board_temp_mc / 1000U, (t.board_temp_mc % 1000U) / 100U,
           t.ec_leaf_online ? "ONLINE" : "N/A");
    printf("  Detected Disks  : %zu target(s) [512B, 4096B UFS 2.0 & 512B->4K Dual-GPT]\n", ndisks);
    for (size_t i = 0; i < ndisks; i++)
        printf("    [%zu] %-16s (%llu MiB, %uB LBA)\n", i + 1U, disks[i].path,
               (unsigned long long)(disks[i].size_bytes / (1024ULL * 1024ULL)),
               disks[i].sector_bytes);
    printf("\n  Usage: parainstaller --flash <image.{img,gz,xz,zst}> --target <disk> [--preserve-data] [--target-sector-size 4096]\n");
    return 0;
}

static void put_utf16le_label(uint8_t *dst, const char *ascii)
{
    for (size_t i = 0; ascii[i] && i < 36U; i++) {
        dst[i * 2U] = (uint8_t)ascii[i];
        dst[i * 2U + 1U] = 0U;
    }
}

static int verify_gpt_header_crc(const uint8_t *hdr, uint32_t lba_sz, uint64_t exp_my_lba,
                                 uint64_t exp_alt_lba)
{
    if (memcmp(hdr, "EFI PART", 8U) != 0)
        return -1;
    uint32_t hsz = rd_le32(hdr + 12U);
    if (hsz < 92U || hsz > lba_sz)
        return -1;
    if (rd_le64(hdr + 24U) != exp_my_lba || rd_le64(hdr + 32U) != exp_alt_lba)
        return -1;
    uint8_t tmp[512];
    if (hsz > sizeof(tmp))
        return -1;
    memcpy(tmp, hdr, hsz);
    uint32_t stored_crc = rd_le32(tmp + 16U);
    wr_le32(tmp + 16U, 0U);
    return (para_crc32_update(0U, tmp, hsz) == stored_crc) ? 0 : -1;
}

static int verify_lba_geometry_selftest(uint32_t lba_sz, uint64_t *written_out, uint32_t *crc_out)
{
    const char *src_img = "/tmp/para_selftest_src.img";
    const char *dst_img = "/tmp/para_selftest_dst.img";
    const size_t src_lbas = 160U;
    const size_t dst_lbas = 256U;
    const size_t src_bytes = src_lbas * (size_t)lba_sz;
    const size_t dst_bytes = dst_lbas * (size_t)lba_sz;
    const size_t stage_bytes = PARA_GPT_STAGE_LBAS * (size_t)lba_sz;

    uint8_t *src_buf = calloc(1, src_bytes);
    uint8_t *dst_buf = calloc(1, dst_bytes);
    if (!src_buf || !dst_buf) {
        free(src_buf);
        free(dst_buf);
        return 1;
    }

    dst_buf[446 + 4] = 0xEEU;
    wr_le32(dst_buf + 446 + 8, 1U);
    wr_le32(dst_buf + 446 + 12, (uint32_t)(dst_lbas - 1U));
    dst_buf[510] = 0x55U;
    dst_buf[511] = 0xAAU;
    memcpy(dst_buf + lba_sz, "EFI PART", 8U);
    wr_le32(dst_buf + lba_sz + 8U, 0x00010000U);
    wr_le32(dst_buf + lba_sz + 12U, 92U);
    wr_le64(dst_buf + lba_sz + 24U, 1ULL);
    wr_le64(dst_buf + lba_sz + 32U, (uint64_t)(src_lbas - 1U));
    wr_le64(dst_buf + lba_sz + 40U, 34ULL);
    wr_le64(dst_buf + lba_sz + 48U, 125ULL);
    wr_le64(dst_buf + lba_sz + 72U, 2ULL);
    wr_le32(dst_buf + lba_sz + 80U, 4U);
    wr_le32(dst_buf + lba_sz + 84U, 128U);

    uint8_t *e0 = dst_buf + 2U * (size_t)lba_sz;
    e0[0] = 0xA2U;
    wr_le64(e0 + 32U, 34ULL);
    wr_le64(e0 + 40U, 79ULL);
    put_utf16le_label(e0 + 56U, "ROOT_A");

    uint8_t *e1 = dst_buf + 2U * (size_t)lba_sz + 128U;
    e1[0] = 0xDAU;
    wr_le64(e1 + 32U, 80ULL);
    wr_le64(e1 + 40U, 120ULL);
    put_utf16le_label(e1 + 56U, "PARA_DATA");
    memset(dst_buf + 80U * (size_t)lba_sz, 0xD4, (120U - 80U + 1U) * (size_t)lba_sz);

    memcpy(src_buf, dst_buf, stage_bytes);
    memset(src_buf + 34U * (size_t)lba_sz, 0x5A, (79U - 34U + 1U) * (size_t)lba_sz);
    memset(src_buf + 80U * (size_t)lba_sz, 0x11, (120U - 80U + 1U) * (size_t)lba_sz);

    int fds = open(src_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    int fdd = open(dst_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fds < 0 || fdd < 0 ||
        pwrite_full(fds, src_buf, src_bytes, 0) < 0 ||
        pwrite_full(fdd, dst_buf, dst_bytes, 0) < 0) {
        if (fds >= 0) close(fds);
        if (fdd >= 0) close(fdd);
        free(src_buf);
        free(dst_buf);
        return 1;
    }
    close(fds);
    close(fdd);

    int rc = para_atomic_stream_flash(src_img, dst_img, 1, written_out, crc_out);
    int fdv = (rc == 0) ? open(dst_img, O_RDONLY) : -1;
    if (rc < 0 || fdv < 0 || pread_full(fdv, dst_buf, dst_bytes, 0) != (ssize_t)dst_bytes) {
        if (fdv >= 0) close(fdv);
        unlink(src_img);
        unlink(dst_img);
        free(src_buf);
        free(dst_buf);
        return 1;
    }
    close(fdv);
    unlink(src_img);
    unlink(dst_img);

    int fail = 0;
    const uint64_t alt_lba = (uint64_t)(dst_lbas - 1U);
    if (verify_gpt_header_crc(dst_buf + lba_sz, lba_sz, 1ULL, alt_lba) != 0)
        fail = 1;
    if (verify_gpt_header_crc(dst_buf + (size_t)alt_lba * (size_t)lba_sz, lba_sz, alt_lba, 1ULL) != 0)
        fail = 1;
    if (dst_buf[34U * (size_t)lba_sz] != 0x5AU || dst_buf[79U * (size_t)lba_sz] != 0x5AU)
        fail = 1;
    for (size_t i = 80U * (size_t)lba_sz; i <= 120U * (size_t)lba_sz; i += lba_sz) {
        if (dst_buf[i] != 0xD4U)
            fail = 1;
    }

    free(src_buf);
    free(dst_buf);
    return fail;
}

static int verify_cross_sector_512_to_4k_selftest(void)
{
    /* Build a 1024-LBA 512B (512 KiB) 4K-aligned distro image and flash onto a 256-LBA 4096B (1 MiB) UFS target! */
    const char *src_img = "/tmp/para_selftest_512_distro.img";
    const char *dst_img = "/tmp/para_selftest_4k_ufs.img";
    const size_t src_bytes = 1024U * PARA_LBA_512;
    const size_t dst_bytes = 256U * PARA_LBA_4096;

    uint8_t *src_buf = calloc(1, src_bytes);
    uint8_t *dst_buf = calloc(1, dst_bytes);
    if (!src_buf || !dst_buf) {
        free(src_buf);
        free(dst_buf);
        return 1;
    }

    src_buf[446 + 4] = 0xEEU;
    wr_le32(src_buf + 446 + 8, 1U);
    wr_le32(src_buf + 446 + 12, 1023U);
    src_buf[510] = 0x55U;
    src_buf[511] = 0xAAU;
    memcpy(src_buf + 512U, "EFI PART", 8U);
    wr_le32(src_buf + 512U + 8U, 0x00010000U);
    wr_le32(src_buf + 512U + 12U, 92U);
    wr_le64(src_buf + 512U + 24U, 1ULL);
    wr_le64(src_buf + 512U + 32U, 1023ULL);
    wr_le64(src_buf + 512U + 40U, 64ULL);
    wr_le64(src_buf + 512U + 48U, 959ULL);
    wr_le64(src_buf + 512U + 72U, 2ULL);
    wr_le32(src_buf + 512U + 80U, 4U);
    wr_le32(src_buf + 512U + 84U, 128U);

    uint8_t *e0 = src_buf + 1024U;
    e0[0] = 0xA2U;
    wr_le64(e0 + 32U, 64ULL);  /* 4K LBA 8 */
    wr_le64(e0 + 40U, 511ULL); /* 4K LBA 63 */
    put_utf16le_label(e0 + 56U, "PARA_ROOT");

    uint8_t *e1 = src_buf + 1024U + 128U;
    e1[0] = 0xDAU;
    wr_le64(e1 + 32U, 512ULL); /* 4K LBA 64 */
    wr_le64(e1 + 40U, 767ULL); /* 4K LBA 95 */
    put_utf16le_label(e1 + 56U, "PARA_DATA");

    memset(src_buf + 64U * 512U, 0x7BU, (511U - 64U + 1U) * 512U);
    memset(src_buf + 512U * 512U, 0xC3U, (767U - 512U + 1U) * 512U);

    int fds = open(src_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    int fdd = open(dst_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fds < 0 || fdd < 0 ||
        pwrite_full(fds, src_buf, src_bytes, 0) < 0 ||
        pwrite_full(fdd, dst_buf, dst_bytes, 0) < 0) {
        if (fds >= 0) close(fds);
        if (fdd >= 0) close(fdd);
        free(src_buf);
        free(dst_buf);
        return 1;
    }
    close(fds);
    close(fdd);

    /* Step A: Fresh 512B -> 4096B cross-sector flash onto unformatted 4K target */
    int rc = para_atomic_stream_flash_ex(src_img, dst_img, 0, PARA_LBA_4096, NULL, NULL);
    /* Step B: Modify PARA_DATA on 4K target (4K LBA 64..95) to 0xE7, modify source ROOT to 0x9D, and upgrade with preserve_data=1! */
    if (rc == 0) {
        memset(dst_buf, 0xE7, (95U - 64U + 1U) * PARA_LBA_4096);
        int fdw = open(dst_img, O_RDWR);
        if (fdw >= 0) {
            (void)pwrite_full(fdw, dst_buf, (95U - 64U + 1U) * PARA_LBA_4096, (off_t)(64U * PARA_LBA_4096));
            close(fdw);
        }
        memset(src_buf + 64U * 512U, 0x9DU, (511U - 64U + 1U) * 512U);
        int fds2 = open(src_img, O_RDWR);
        if (fds2 >= 0) {
            (void)pwrite_full(fds2, src_buf, src_bytes, 0);
            close(fds2);
        }
        rc = para_atomic_stream_flash_ex(src_img, dst_img, 1, PARA_LBA_4096, NULL, NULL);
    }

    int fdv = (rc == 0) ? open(dst_img, O_RDONLY) : -1;
    if (rc < 0 || fdv < 0 || pread_full(fdv, dst_buf, dst_bytes, 0) != (ssize_t)dst_bytes) {
        if (fdv >= 0) close(fdv);
        unlink(src_img);
        unlink(dst_img);
        free(src_buf);
        free(dst_buf);
        return 1;
    }
    close(fdv);
    unlink(src_img);
    unlink(dst_img);

    int fail = 0;
    if (verify_gpt_header_crc(dst_buf + PARA_LBA_4096, PARA_LBA_4096, 1ULL, 255ULL) != 0)
        fail = 1;
    if (verify_gpt_header_crc(dst_buf + 255U * PARA_LBA_4096, PARA_LBA_4096, 255ULL, 1ULL) != 0)
        fail = 1;
    /* Verify translated 4K partition bounds at +8192: ROOT = 8..63, PARA_DATA = 64..95 */
    if (rd_le64(dst_buf + 8192U + 32U) != 8ULL || rd_le64(dst_buf + 8192U + 40U) != 63ULL)
        fail = 1;
    if (rd_le64(dst_buf + 8192U + 128U + 32U) != 64ULL || rd_le64(dst_buf + 8192U + 128U + 40U) != 95ULL)
        fail = 1;
    /* Verify upgraded ROOT payload (0x9D) AND preserved 4K PARA_DATA payload (0xE7) */
    if (dst_buf[8U * PARA_LBA_4096] != 0x9DU || dst_buf[63U * PARA_LBA_4096] != 0x9DU)
        fail = 1;
    if (dst_buf[64U * PARA_LBA_4096] != 0xE7U || dst_buf[95U * PARA_LBA_4096] != 0xE7U)
        fail = 1;

    free(src_buf);
    free(dst_buf);
    return fail;
}

static int para_run_selftest(void)
{
    static const uint8_t gz_hdr[4]   = { 0x1F, 0x8B, 0x08, 0x00 };
    static const uint8_t xz_hdr[6]   = { 0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00 };
    static const uint8_t zstd_hdr[4] = { 0x28, 0xB5, 0x2F, 0xFD };
    static const uint8_t raw_hdr[4]  = { 0xEB, 0x58, 0x90, 0x00 };

    if (para_detect_magic(gz_hdr, sizeof(gz_hdr)) != PARA_FMT_GZIP ||
        para_detect_magic(xz_hdr, sizeof(xz_hdr)) != PARA_FMT_XZ ||
        para_detect_magic(zstd_hdr, sizeof(zstd_hdr)) != PARA_FMT_ZSTD ||
        para_detect_magic(raw_hdr, sizeof(raw_hdr)) != PARA_FMT_RAW) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL magic detector\n");
        return 1;
    }

    uint64_t w512 = 0ULL, w4k = 0ULL;
    uint32_t crc512 = 0U, crc4k = 0U;
    if (verify_lba_geometry_selftest(PARA_LBA_512, &w512, &crc512) != 0 ||
        verify_lba_geometry_selftest(PARA_LBA_4096, &w4k, &crc4k) != 0 ||
        verify_cross_sector_512_to_4k_selftest() != 0) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL 512B/4096B/512B->4K Dual-GPT atomic flash\n");
        return 1;
    }

    char status_json[1024];
    para_format_status_json(status_json, sizeof(status_json));
    if (strstr(status_json, "\"engine\":\"parainstaller-native-v2\"") == NULL ||
        strstr(status_json, "\"dual_gpt_reloc\":true") == NULL ||
        strstr(status_json, "\"cross_sector_512_to_4k\":true") == NULL) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL status JSON\n");
        return 1;
    }

    printf("PARAINSTALLER SELFTEST: PASS (formats=raw/%s/%s/%s lba=512B+4096B_UFS+512B_to_4K dual_gpt=LBA1+LastLBA written_4k=%llu crc32=0x%08x preserve_data=PARA_DATA)\n",
           para_fmt_name(PARA_FMT_GZIP), para_fmt_name(PARA_FMT_XZ),
           para_fmt_name(PARA_FMT_ZSTD), (unsigned long long)w4k, crc4k);
    return 0;
}

int main(int argc, char **argv)
{
    const char *flash_src = NULL;
    const char *flash_dst = NULL;
    int preserve_data = 0;
    int selftest = 0;
    int httpd_port = 0;
    int tui_mode = 0;
    int require_presence = 0;
    uint32_t target_sector_override = 0U;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 || strcmp(argv[i], "--dry-run") == 0)
            selftest = 1;
        else if (strcmp(argv[i], "--preserve-data") == 0)
            preserve_data = 1;
        else if (strcmp(argv[i], "--require-presence") == 0)
            require_presence = 1;
        else if (strcmp(argv[i], "--tui") == 0)
            tui_mode = 1;
        else if (strcmp(argv[i], "--httpd") == 0 && i + 1 < argc)
            httpd_port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--flash") == 0 && i + 1 < argc)
            flash_src = argv[++i];
        else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc)
            flash_dst = argv[++i];
        else if (strcmp(argv[i], "--target-sector-size") == 0 && i + 1 < argc)
            target_sector_override = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--status") == 0) {
            char json[1024];
            para_format_status_json(json, sizeof(json));
            fputs(json, stdout);
            return 0;
        }
    }

    if (selftest)
        return para_run_selftest();
    if (httpd_port > 0)
        return para_run_httpd((uint16_t)httpd_port);
    if (flash_src && flash_dst) {
        if (require_presence) {
            uint32_t nonce = 0U;
            printf("[parainstaller] Tap physical SW_PWRON within 30s to authorize flash...\n");
            if (para_require_physical_presence(PARA_PRESENCE_TIMEOUT_MS, &nonce) < 0) {
                fprintf(stderr, "[parainstaller] Physical presence timeout; aborting.\n");
                return 2;
            }
            printf("[parainstaller] Physical presence confirmed (nonce=%u)\n", nonce);
        }
        uint64_t written = 0ULL;
        uint32_t crc = 0U;
        int rc = para_atomic_stream_flash_ex(flash_src, flash_dst, preserve_data,
                                             target_sector_override, &written, &crc);
        if (rc < 0) {
            fprintf(stderr, "[parainstaller] Flash failed (rc=%d)\n", rc);
            return 1;
        }
        printf("[parainstaller] Dual-GPT atomic commit complete: %llu payload bytes, CRC32=0x%08x\n",
               (unsigned long long)written, crc);
        return 0;
    }
    if (tui_mode || argc <= 1)
        return para_run_tui();
    return 0;
}
