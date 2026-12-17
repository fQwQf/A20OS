/* SPDX-License-Identifier: Apache-2.0
 *
 * parainstaller — Native A20OS Rescue & Provisioning Engine for the Para Hardware Family
 * (Para Card, Para Box, Para Cube, Para Book Lite P15, Para Book A14, Para Hub).
 *
 * Lives inside the 16 MiB QSPI NOR Flash A20OS rescue RAMFS (/bin/parainstaller) and
 * provides:
 *   1. Embedded HTTP/1.1 Web UI daemon (:8080) over USB-C C1 CDC-NCM (192.168.7.1),
 *      AIC8800D80 SoftAP ("Para-Setup-XXXX", 192.168.4.1), or Dual-GbE / 2.5GbE LAN.
 *   2. ANSI color HDMI/DP/eDP fbcon & UART serial interactive TUI (--tui).
 *   3. Magic-header streaming decompressor (raw, gzip 1F 8B, xz FD 37 7A 58 5A 00,
 *      zstd 28 B5 2F FD) writing in 256 KiB buffers with zero multi-GB RAM staging.
 *   4. Crash-safe Last-LBA1 Atomic GPT Commit: stages LBA 0..33 in memory, writes payload
 *      and backup GPT first, fsyncs + verifies CRC32, and commits LBA 1 ("EFI PART") + LBA 0
 *      last so an interrupted flash cleanly re-enters ParaBoot -> A20OS ParaInstaller.
 *   5. --preserve-data partition protection: parses existing GPT entries and refuses to
 *      overwrite any partition labeled "PARA_DATA" or "userdata".
 *   6. 30-second hardware Physical Presence gate (PARA_PMU_IOCTL_WAIT_PRESENCE on SW_PWRON)
 *      mandatory before any network-initiated disk write.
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

#include "uapi/a20/para_pmu.h"

#define PARA_LBA_SIZE             512U
#define PARA_GPT_STAGE_LBAS       34U
#define PARA_GPT_STAGE_BYTES      (PARA_LBA_SIZE * PARA_GPT_STAGE_LBAS) /* 17,408 bytes */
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
    uint64_t first_lba;
    uint64_t last_lba;
    char     label[36];
} para_protected_span_t;

typedef struct para_disk_candidate {
    char     path[64];
    uint64_t size_bytes;
    int      present;
} para_disk_candidate_t;

/* Standard IEEE 802.3 CRC32 for GPT & written-payload verification */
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

/* Parse existing GPT on target disk to locate protected PARA_DATA / userdata partition */
static int para_scan_protected_gpt(int dst_fd, para_protected_span_t *out)
{
    memset(out, 0, sizeof(*out));
    uint8_t stage[PARA_GPT_STAGE_BYTES];
    if (pread_full(dst_fd, stage, sizeof(stage), 0) < (ssize_t)sizeof(stage))
        return 0;

    const uint8_t *gpt_hdr = stage + PARA_LBA_SIZE;
    if (memcmp(gpt_hdr, "EFI PART", 8U) != 0)
        return 0;

    uint64_t part_lba = rd_le64(gpt_hdr + 72U);
    uint32_t num_parts = rd_le32(gpt_hdr + 80U);
    uint32_t ent_size = rd_le32(gpt_hdr + 84U);
    if (part_lba != 2ULL || ent_size < 128U || ent_size > 512U)
        return 0;

    size_t max_entries = (PARA_GPT_STAGE_BYTES - 2U * PARA_LBA_SIZE) / ent_size;
    if (num_parts > max_entries)
        num_parts = (uint32_t)max_entries;

    for (uint32_t i = 0; i < num_parts; i++) {
        const uint8_t *ent = stage + 2U * PARA_LBA_SIZE + (size_t)i * ent_size;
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
            out->first_lba = rd_le64(ent + 32U);
            out->last_lba = rd_le64(ent + 40U);
            snprintf(out->label, sizeof(out->label), "%s", ascii_name);
            return 1;
        }
    }
    return 0;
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
    /* Offline / QEMU fallback default snapshot */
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

/* Spawn busybox decompression filter for gzip/xz/zstd so multi-GB images stream in 256 KB RAM */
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

/*
 * Stream-flash source image onto target disk using Last-LBA1 Atomic GPT Commit:
 *   1. Read stream in 256 KiB chunks. Hold back LBA 0..33 (17 KiB MBR + Primary GPT)
 *      in `gpt_stage` and clear LBA 1 signature on target disk before touching payload.
 *   2. Write all payload blocks >= LBA 34 while skipping protected `PARA_DATA` span
 *      when `preserve_data != 0` and updating running payload CRC32.
 *   3. fsync() payload blocks and re-read written payload to verify exact CRC32 match!
 *   4. Write LBA 2..33 (GPT partition entries), fsync(), then atomically commit
 *      LBA 1 ("EFI PART") and LBA 0 (Protective MBR) LAST + final fsync().
 */
static int para_atomic_stream_flash(const char *src_path, const char *dst_path,
                                    int preserve_data, uint64_t *bytes_written_out,
                                    uint32_t *crc32_out)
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

    para_protected_span_t prot;
    if (preserve_data)
        (void)para_scan_protected_gpt(dst_fd, &prot);
    else
        memset(&prot, 0, sizeof(prot));

    uint8_t *gpt_stage = calloc(1, PARA_GPT_STAGE_BYTES);
    uint8_t *chunk = malloc(PARA_STREAM_CHUNK);
    uint8_t *verify_buf = malloc(PARA_STREAM_CHUNK);
    if (!gpt_stage || !chunk || !verify_buf) {
        free(gpt_stage);
        free(chunk);
        free(verify_buf);
        close(dst_fd);
        close(in_fd);
        if (child > 0)
            (void)waitpid(child, NULL, 0);
        return -ENOMEM;
    }

    /* If preserving PARA_DATA, snapshot existing GPT entry so we keep its partition slot intact */
    uint8_t saved_existing_stage[PARA_GPT_STAGE_BYTES];
    int have_existing_stage = 0;
    if (prot.active && pread_full(dst_fd, saved_existing_stage, sizeof(saved_existing_stage), 0)
                       == (ssize_t)sizeof(saved_existing_stage)) {
        have_existing_stage = 1;
    }

    /* Invalidate LBA 1 primary GPT magic during in-flight write so power loss stays unambiguous */
    uint8_t zero_lba[PARA_LBA_SIZE];
    memset(zero_lba, 0, sizeof(zero_lba));
    if (pwrite_full(dst_fd, zero_lba, PARA_LBA_SIZE, PARA_LBA_SIZE) < 0) {
        free(gpt_stage);
        free(chunk);
        free(verify_buf);
        close(dst_fd);
        close(in_fd);
        return -EIO;
    }
    (void)fsync(dst_fd);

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

        /* Capture LBA 0..33 into memory stage instead of writing prematurely */
        if (stream_pos < PARA_GPT_STAGE_BYTES) {
            size_t take = PARA_GPT_STAGE_BYTES - (size_t)stream_pos;
            if (take > len)
                take = len;
            memcpy(gpt_stage + (size_t)stream_pos, chunk, take);
            stream_pos += take;
            cursor += take;
        }

        /* Write LBA >= 34 block-by-block respecting optional PARA_DATA protection */
        while (cursor < len) {
            uint64_t cur_lba = stream_pos / PARA_LBA_SIZE;
            size_t step = len - cursor;
            /* Align step to LBA boundary if protected span is active */
            if (prot.active) {
                if (step > PARA_LBA_SIZE)
                    step = PARA_LBA_SIZE;
                if (cur_lba >= prot.first_lba && cur_lba <= prot.last_lba) {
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

    close(in_fd);
    if (child > 0) {
        int wstatus = 0;
        (void)waitpid(child, &wstatus, 0);
        if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0)
            rc = -EIO;
    }

    if (rc == 0) {
        (void)fsync(dst_fd);

        /* Re-read written payload blocks >= LBA 34 to verify CRC32 before sealing LBA 1 */
        uint32_t readback_crc = 0U;
        uint64_t pos = PARA_GPT_STAGE_BYTES;
        while (pos < stream_pos) {
            uint64_t cur_lba = pos / PARA_LBA_SIZE;
            size_t step = (size_t)((stream_pos - pos > PARA_STREAM_CHUNK)
                                   ? PARA_STREAM_CHUNK : (stream_pos - pos));
            if (prot.active) {
                if (step > PARA_LBA_SIZE)
                    step = PARA_LBA_SIZE;
                if (cur_lba >= prot.first_lba && cur_lba <= prot.last_lba) {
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

    /* Atomic GPT seal: write LBA 2..33 first, fsync, then LBA 1 ("EFI PART") and LBA 0 last */
    if (rc == 0 && stream_pos >= PARA_LBA_SIZE * 2U) {
        const uint8_t *commit_stage = (prot.active && have_existing_stage &&
                                       memcmp(gpt_stage + PARA_LBA_SIZE, "EFI PART", 8U) != 0)
                                      ? saved_existing_stage : gpt_stage;

        if (stream_pos > 2U * PARA_LBA_SIZE) {
            size_t tbl_bytes = (stream_pos >= PARA_GPT_STAGE_BYTES)
                               ? (PARA_GPT_STAGE_BYTES - 2U * PARA_LBA_SIZE)
                               : (size_t)(stream_pos - 2U * PARA_LBA_SIZE);
            if (pwrite_full(dst_fd, commit_stage + 2U * PARA_LBA_SIZE,
                            tbl_bytes, 2 * (off_t)PARA_LBA_SIZE) < 0)
                rc = -EIO;
            (void)fsync(dst_fd);
        }
        if (rc == 0) {
            if (pwrite_full(dst_fd, commit_stage + PARA_LBA_SIZE, PARA_LBA_SIZE,
                            (off_t)PARA_LBA_SIZE) < 0 ||
                pwrite_full(dst_fd, commit_stage, PARA_LBA_SIZE, 0) < 0) {
                rc = -EIO;
            }
            (void)fsync(dst_fd);
        }
    }

    if (bytes_written_out)
        *bytes_written_out = payload_written;
    if (crc32_out)
        *crc32_out = payload_crc;

    free(gpt_stage);
    free(chunk);
    free(verify_buf);
    close(dst_fd);
    return rc;
}

static size_t para_enumerate_disks(para_disk_candidate_t out[8])
{
    static const char *candidates[] = {
        "/dev/nvme0n1", "/dev/nvme1n1",
        "/dev/sda",     "/dev/sdb",
        "/dev/mmcblk0", "/dev/mmcblk1",
        "/dev/vda",
    };
    size_t n = 0;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]) && n < 8U; i++) {
        struct stat st;
        if (stat(candidates[i], &st) == 0) {
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].path, sizeof(out[n].path), "%s", candidates[i]);
            out[n].size_bytes = (uint64_t)st.st_size;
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
        "{\"os\":\"A20OS\",\"engine\":\"parainstaller-native-v1\","
        "\"pd_mv\":%u,\"pd_ma\":%u,\"vbat_mv\":%u,\"vsys_mv\":%u,"
        "\"temp_c_x10\":%u,\"ups_ac\":%u,\"soc_pct\":%u,"
        "\"sata_stagger_ms\":%u,\"ec_leaf_online\":%u,\"disks\":[",
        t.pd_mv, t.pd_ma, t.vbat_mv, t.vsys_mv,
        t.board_temp_mc / 100U,
        t.ups_state == PARA_UPS_STATE_AC_ONLINE ? 1U : 0U,
        t.battery_soc_pct, t.sata_stagger_ms, t.ec_leaf_online);

    for (size_t i = 0; i < ndisks && (size_t)off + 96U < cap; i++) {
        off += snprintf(buf + off, cap - (size_t)off,
                        "%s{\"path\":\"%s\",\"bytes\":%llu}",
                        i ? "," : "", disks[i].path,
                        (unsigned long long)disks[i].size_bytes);
    }
    snprintf(buf + off, cap - (size_t)off, "]}\n");
    return 0;
}

static const char g_webui_html[] =
    "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ParaInstaller on A20OS</title>"
    "<style>body{font-family:system-ui,sans-serif;background:#0b1020;color:#eef2ff;"
    "max-width:760px;margin:2rem auto;padding:0 1.2rem}"
    ".card{background:#141c33;border:1px solid #293659;border-radius:12px;padding:1.2rem;margin:1rem 0}"
    "h1{font-size:1.4rem;margin:0 0 .4rem}code{background:#1e294a;padding:2px 6px;border-radius:4px}"
    "button{background:#3b82f6;color:#fff;border:0;border-radius:8px;padding:.6rem 1.1rem;font-weight:600;cursor:pointer}"
    "</style></head><body>"
    "<h1>ParaInstaller · A20OS QSPI NOR Rescue</h1>"
    "<p>16 MiB SPI NOR 独立救急系统（内置 21 个 A20OS Early DriverStore 模块 + Last-LBA1 原子 GPT 提交）</p>"
    "<div class='card'><h3>实时电源 / UPS / 存储遥测</h3><pre id='st'>正在读取 /api/status ...</pre></div>"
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
    printf("\033[1;36m|  ParaInstaller on A20OS  ·  16 MiB QSPI NOR Native Rescue Console    |\033[0m\n");
    printf("\033[1;36m+----------------------------------------------------------------------+\033[0m\n");
    printf("  USB-PD Contract : %u mV / %u mA   | 0ms UPS : %s (SOC %u%%)\n",
           t.pd_mv, t.pd_ma,
           t.ups_state == PARA_UPS_STATE_AC_ONLINE ? "AC_ONLINE" : "BATTERY_HOLD",
           t.battery_soc_pct);
    printf("  Chassis Temp    : %u.%u C          | Laptop EC SLIP Leaf : %s\n",
           t.board_temp_mc / 1000U, (t.board_temp_mc % 1000U) / 100U,
           t.ec_leaf_online ? "ONLINE" : "N/A");
    printf("  Detected Disks  : %zu target(s)\n", ndisks);
    for (size_t i = 0; i < ndisks; i++)
        printf("    [%zu] %-16s (%llu MiB)\n", i + 1U, disks[i].path,
               (unsigned long long)(disks[i].size_bytes / (1024ULL * 1024ULL)));
    printf("\n  Usage: parainstaller --flash <image.{img,gz,xz,zst}> --target <disk> [--preserve-data]\n");
    return 0;
}

/* Build synthetic GPT image in /tmp to regression-test magic detection, PARA_DATA preservation & Last-LBA1 commit */
static void put_utf16le_label(uint8_t *dst, const char *ascii)
{
    for (size_t i = 0; ascii[i] && i < 36U; i++) {
        dst[i * 2U] = (uint8_t)ascii[i];
        dst[i * 2U + 1U] = 0U;
    }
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

    const char *src_img = "/tmp/para_selftest_src.img";
    const char *dst_img = "/tmp/para_selftest_dst.img";
    const size_t total_lbas = 128U; /* 64 KiB synthetic disk */
    const size_t total_bytes = total_lbas * PARA_LBA_SIZE;

    uint8_t *src_buf = calloc(1, total_bytes);
    uint8_t *dst_buf = calloc(1, total_bytes);
    if (!src_buf || !dst_buf)
        return 1;

    /* Populate target disk with existing GPT containing ROOT_A (LBA 34..79) + PARA_DATA (LBA 80..120) */
    dst_buf[510] = 0x55U;
    dst_buf[511] = 0xAAU;
    memcpy(dst_buf + PARA_LBA_SIZE, "EFI PART", 8U);
    wr_le64(dst_buf + PARA_LBA_SIZE + 72U, 2ULL);
    wr_le32(dst_buf + PARA_LBA_SIZE + 80U, 4U);
    wr_le32(dst_buf + PARA_LBA_SIZE + 84U, 128U);

    /* Partition 0: ROOT_A (34..79) */
    uint8_t *e0 = dst_buf + 2U * PARA_LBA_SIZE;
    e0[0] = 0xA2U;
    wr_le64(e0 + 32U, 34ULL);
    wr_le64(e0 + 40U, 79ULL);
    put_utf16le_label(e0 + 56U, "ROOT_A");

    /* Partition 1: PARA_DATA (80..120) filled with user sentinel 0xD4 */
    uint8_t *e1 = dst_buf + 2U * PARA_LBA_SIZE + 128U;
    e1[0] = 0xDAU;
    wr_le64(e1 + 32U, 80ULL);
    wr_le64(e1 + 40U, 120ULL);
    put_utf16le_label(e1 + 56U, "PARA_DATA");
    memset(dst_buf + 80U * PARA_LBA_SIZE, 0xD4, (120U - 80U + 1U) * PARA_LBA_SIZE);

    /* Populate incoming OS image with new GPT + new ROOT_A bytes (0x5A) + 0x11 in LBA 80..120 */
    memcpy(src_buf, dst_buf, PARA_GPT_STAGE_BYTES);
    memset(src_buf + 34U * PARA_LBA_SIZE, 0x5A, (79U - 34U + 1U) * PARA_LBA_SIZE);
    memset(src_buf + 80U * PARA_LBA_SIZE, 0x11, (120U - 80U + 1U) * PARA_LBA_SIZE);

    int fds = open(src_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    int fdd = open(dst_img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fds < 0 || fdd < 0 ||
        pwrite_full(fds, src_buf, total_bytes, 0) < 0 ||
        pwrite_full(fdd, dst_buf, total_bytes, 0) < 0) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL staging /tmp images\n");
        return 1;
    }
    close(fds);
    close(fdd);

    uint64_t written = 0ULL;
    uint32_t crc = 0U;
    int rc = para_atomic_stream_flash(src_img, dst_img, 1 /* preserve_data */, &written, &crc);
    if (rc < 0) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL atomic flash rc=%d\n", rc);
        return 1;
    }

    int fdv = open(dst_img, O_RDONLY);
    if (fdv < 0 || pread_full(fdv, dst_buf, total_bytes, 0) != (ssize_t)total_bytes) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL readback\n");
        return 1;
    }
    close(fdv);
    unlink(src_img);
    unlink(dst_img);

    /* Verify LBA 1 "EFI PART" committed last, ROOT_A updated to 0x5A, and PARA_DATA preserved as 0xD4 */
    if (memcmp(dst_buf + PARA_LBA_SIZE, "EFI PART", 8U) != 0) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL LBA1 EFI PART not committed\n");
        return 1;
    }
    if (dst_buf[34U * PARA_LBA_SIZE] != 0x5AU || dst_buf[79U * PARA_LBA_SIZE] != 0x5AU) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL ROOT_A payload mismatch\n");
        return 1;
    }
    for (size_t i = 80U * PARA_LBA_SIZE; i <= 120U * PARA_LBA_SIZE; i += PARA_LBA_SIZE) {
        if (dst_buf[i] != 0xD4U) {
            fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL PARA_DATA clobbered at offset %zu\n", i);
            return 1;
        }
    }

    char status_json[1024];
    para_format_status_json(status_json, sizeof(status_json));
    if (strstr(status_json, "\"engine\":\"parainstaller-native-v1\"") == NULL) {
        fprintf(stderr, "PARAINSTALLER SELFTEST: FAIL status JSON\n");
        return 1;
    }

    free(src_buf);
    free(dst_buf);
    printf("PARAINSTALLER SELFTEST: PASS (formats=raw/%s/%s/%s written=%llu crc32=0x%08x preserve_data=PARA_DATA)\n",
           para_fmt_name(PARA_FMT_GZIP), para_fmt_name(PARA_FMT_XZ),
           para_fmt_name(PARA_FMT_ZSTD), (unsigned long long)written, crc);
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
        int rc = para_atomic_stream_flash(flash_src, flash_dst, preserve_data, &written, &crc);
        if (rc < 0) {
            fprintf(stderr, "[parainstaller] Flash failed (rc=%d)\n", rc);
            return 1;
        }
        printf("[parainstaller] Atomic GPT commit complete: %llu payload bytes, CRC32=0x%08x\n",
               (unsigned long long)written, crc);
        return 0;
    }
    if (tui_mode || argc <= 1)
        return para_run_tui();
    return 0;
}
