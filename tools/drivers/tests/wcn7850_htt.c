/* WCN7850 HTC/HTT receive and the control messages that depend on VERSION_CONF. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "wcn7850_ce.h"
#include "wcn7850_dp.h"
#include "surface_wcn_pcie.h"
#include "wcn7850_htc.h"
#include "wcn7850_htt.h"
#include "wcn7850_wmi.h"

static uint8_t frame[80];
static size_t frame_size;
static unsigned transmitted;
static bool busy;

void klog(int level, const char *format, ...)
{
    (void)level;
    (void)format;
}

int wcn7850_ce_send(struct wcn7850_ce *ce, unsigned pipe, unsigned eid,
                        const void *packet, size_t length)
{
    assert(ce->started && pipe == 4 && eid == 1 && length <= sizeof(frame));
    if (busy)
        return -EAGAIN;
    memcpy(frame, packet, length);
    frame_size = length;
    assert(frame[0] == eid && frame[5] == transmitted && frame[2] + 8U == length);
    transmitted++;
    return 0;
}

static int receive(void *context, unsigned service, const void *packet, size_t length)
{
    assert(service == WCN7850_HTC_HTT);
    return wcn7850_htt_receive(context, packet, length);
}

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(void)
{
    struct wcn7850_bus port = {.active_msi_cap=0x50};
    struct wcn7850_dp dp = {.started = true, .port=&port};
    struct wcn7850_ce ce = {.started = true};
    struct wcn7850_htt htt = {.dp = &dp};
    struct wcn7850_htc htc = {.ce = &ce, .started = true, .htt_endpoint = 1,
                                  .context = &htt, .receive = receive};
    htc.endpoint[1].service = WCN7850_HTC_HTT;
    htc.endpoint[1].maximum = 248;
    htt.htc = &htc;
    struct wcn7850_wmi wmi = {.ready = true, .mode_sent = true};

    /* Constructed frames, including the 16-byte physical size seen on the A45. */
    uint8_t reply[16] = {1,0,8,0,0,0,0,0, 0,7,3,0, 0xde,0xad,0xbe,0xef};
    assert(!wcn7850_htc_receive(&htc, 1, reply, sizeof(reply)));
    assert(!htt.version_ready && !htt.version_sent);
    busy = true;
    assert(!wcn7850_htt_step(&htt, &wmi, 10) && !htt.version_sent);
    busy = false;
    assert(!wcn7850_htt_step(&htt, &wmi, 11) && htt.version_sent);
    const uint8_t request[8] = {0,0,0,0,5,4,2,0};
    assert(frame_size == 16 && !memcmp(frame+8, request, sizeof(request)));
    assert(wcn7850_htt_step(&htt, &wmi, 3011) == -ETIMEDOUT);
    assert(wcn7850_htc_receive(&htc, 1, reply, 15) == -EPROTO);
    reply[2] = 3;
    assert(wcn7850_htc_receive(&htc, 1, reply, sizeof(reply)) == -EPROTO);
    reply[2] = 8;
    reply[10] = 2;
    assert(wcn7850_htc_receive(&htc, 1, reply, sizeof(reply)) == -EOPNOTSUPP);
    assert(!htt.version_ready);
    reply[10] = 3;
    assert(!wcn7850_htc_receive(&htc, 1, reply, sizeof(reply)));
    assert(htt.version_ready && htt.major == 3 && htt.minor == 7);
    reply[2] = 4;
    assert(!wcn7850_htc_receive(&htc, 1, reply, sizeof(reply)));
    assert(!wcn7850_htc_receive(&htc, 1, reply, 12));
    reply[9]++;
    assert(wcn7850_htc_receive(&htc, 1, reply, 12) == -EPROTO && htt.minor == 7);

    busy = true;
    assert(!wcn7850_htt_step(&htt, &wmi, 3012) && !htt.rings_sent);
    busy = false;
    const uint32_t ring_ids[] = {0x0205000b,0x0100010b,0x0100020b,0x0007010b,0x0101010b,0x0101020b};
    for (unsigned i = 0; i < 6; i++) {
        dp.lmac[i].mac = i == 2 || i == 5;
        dp.lmac[i].destination = i == 3;
        dp.lmac[i].entries = i >= 3 ? 1024 : 4096;
        dp.lmac[i].words = i == 3 ? 8 : 2;
        dp.lmac[i].descriptors = 0x200000 + i * 0x10000;
        dp.lmac[i].host_pointer = 0x400000 + i * 128;
        dp.lmac[i].device_pointer = 0x500000 + i * 128;
        assert(!wcn7850_htt_step(&htt, &wmi, 3013 + i));
        assert(htt.rings_sent == i + 1 && frame_size == 60 && word(frame+8) == ring_ids[i]);
        assert(word(frame+12) == dp.lmac[i].descriptors);
        assert(word(frame+40) == (i >= 4 ? SURFACE_WCN_PCIE_CFG_BASE : 0));
        assert(word(frame+48) == (i >= 4 ? 12+i-4 : 0));
        assert(word(frame+52) == (i == 3 ? 0x200008 : i >= 4 ? 0x190002 : 0x190000));
        assert(word(frame+56) == (i == 3 ? 0 : i >= 4 ? 256 : 1024));
        assert(word(frame+24) == (i == 3 ? dp.lmac[i].device_pointer : dp.lmac[i].host_pointer));
        assert(word(frame+32) == (i == 3 ? dp.lmac[i].host_pointer : dp.lmac[i].device_pointer));
    }
    for (unsigned i = 0; i < 2; i++) {
        assert(!wcn7850_htt_step(&htt, &wmi, 3020 + i));
        assert(htt.filters_sent == i + 1 && frame_size == 76);
        assert(word(frame+8) == (0x1400000cU | ((i + 1) << 8)) && word(frame+12) == 2048);
    }
    assert(!wcn7850_htt_step(&htt, &wmi, 3022) && htt.configured && transmitted == 9);
    htc.wmi_blocked = true;
    assert(!wcn7850_htt_step(&htt, &wmi, 3100));
    htc.wmi_blocked = false;
    assert(!wcn7850_htt_step(&htt, &wmi, 3200));
    htc.wmi_blocked = true;
    assert(!wcn7850_htt_step(&htt, &wmi, 3300));
    assert(!wcn7850_htt_step(&htt, &wmi, 3549) && transmitted == 9);
    busy = true;
    assert(!wcn7850_htt_step(&htt, &wmi, 3550) && !htt.probe_sent);
    busy = false;
    assert(!wcn7850_htt_step(&htt, &wmi, 3551) && htt.probe_sent && transmitted == 10);
    assert(frame_size == 16 && !memcmp(frame+8, request, sizeof(request)));
    reply[9] = 7;
    assert(!wcn7850_htc_receive(&htc, 1, reply, 12) && htt.probe_answered);
    assert(!wcn7850_htt_step(&htt, &wmi, 3900) && transmitted == 10);
    puts("PASS: timed HTT handshake, extended/legacy replies, ring and filter commands on HTC/CE4");
}
