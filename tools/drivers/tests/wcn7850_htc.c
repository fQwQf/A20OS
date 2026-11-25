/* Production HTC connect, mixed credit reports and consumer backpressure. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_htc.h"

static unsigned last_pipe, last_endpoint, sends;
static uint8_t outgoing[64];
static bool backpressure;
static unsigned received;

void klog(int level, const char *format, ...)
{
    (void)level;
    (void)format;
}

int surface_wcn_ce_send(struct surface_wcn_ce *ce, unsigned pipe, unsigned endpoint,
                        const void *packet, size_t length)
{
    assert(ce->started && length <= sizeof(outgoing));
    last_pipe = pipe;
    last_endpoint = endpoint;
    sends++;
    memcpy(outgoing, packet, length);
    return 0;
}

static int receive(void *context, unsigned service, const void *packet, size_t length)
{
    assert(context == &received && service == SURFACE_WCN_HTC_WMI);
    assert(length == 4 && !memcmp(packet, "data", 4));
    if (backpressure)
        return -EAGAIN;
    received++;
    return 0;
}

int main(void)
{
    struct surface_wcn_ce ce = {.started = true};
    struct surface_wcn_htc htc = {.ce = &ce, .receive = receive, .context = &received};
    const uint8_t ready[] = {0, 0, 8, 0, 0, 0, 0, 0, 1, 0, 8, 0, 32, 0, 9, 0};
    assert(!surface_wcn_htc_receive(&htc, 1, ready, sizeof(ready)));
    assert(!surface_wcn_htc_step(&htc, 1) && outgoing[8] == 2 && outgoing[11] == 3);
    const uint8_t htt[] = {0, 0, 12, 0, 0, 0, 0, 0,
                           3, 0, 0, 3, 0, 1, 248, 0, 0, 0, 0, 0};
    assert(!surface_wcn_htc_receive(&htc, 1, htt, sizeof(htt)));
    assert(!surface_wcn_htc_step(&htc, 2) && outgoing[8] == 2 && outgoing[11] == 1);
    const uint8_t wmi[] = {0, 0, 12, 0, 0, 0, 0, 0,
                           3, 0, 0, 1, 0, 2, 0, 8, 0, 0, 0, 0};
    assert(!surface_wcn_htc_receive(&htc, 2, wmi, sizeof(wmi)));
    assert(!surface_wcn_htc_step(&htc, 3) && outgoing[8] == 5 && htc.started);

    const uint8_t wakeup[] = {0, 0, 4, 0, 0, 0, 0, 0, 8, 0, 0, 0};
    assert(!surface_wcn_htc_receive(&htc, 1, wakeup, sizeof(wakeup)));
    assert(htc.started && sends == 3);
    assert(!surface_wcn_htc_send(&htc, SURFACE_WCN_HTC_WMI, "cmd", 3));
    assert(last_pipe == 3 && last_endpoint == 2 && htc.endpoint[2].credits == 7);

    const uint8_t mixed[] = {2, 2, 20, 0, 16, 0, 0, 0,
                             'd', 'a', 't', 'a', 1, 12, 0, 0,
                             0, 1, 0, 0, 1, 1, 0, 0, 2, 1, 0, 0};
    backpressure = true;
    assert(surface_wcn_htc_receive(&htc, 2, mixed, sizeof(mixed)) == -EAGAIN);
    assert(htc.endpoint[2].credits == 7 && !htc.returned_credits && !received);
    backpressure = false;
    assert(!surface_wcn_htc_receive(&htc, 2, mixed, sizeof(mixed)));
    assert(htc.endpoint[2].credits == 8 && htc.returned_credits == 1 && received == 1);
    assert(!htc.endpoint[0].credits && !htc.endpoint[1].credits);
    assert(!surface_wcn_htc_send(&htc, SURFACE_WCN_HTC_WMI, "cmd", 3));
    const uint8_t credits_only[] = {2,2,8,0,8,0,0,0, 1,4,0,0,2,1,0,0};
    assert(!surface_wcn_htc_receive(&htc, 1, credits_only, sizeof(credits_only)));
    assert(htc.endpoint[2].credits == 8 && htc.returned_credits == 2 && received == 1);
    puts("PASS: HTC mixed credits and wake notifications do not disrupt WMI or duplicate credits on retry");
    return 0;
}
