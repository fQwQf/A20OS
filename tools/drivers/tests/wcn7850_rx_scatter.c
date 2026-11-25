/* SPDX-License-Identifier: Apache-2.0 */
/* Execute the real receive path with two in-memory DMA buffers. */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include "../../../kernel/arch/aarch64/boards/surface-laptop-7/drivers/surface_wcn_rx.c"

#define RX_BASE 0x10000000U
static struct surface_wcn_pcie port;
static struct surface_wcn_dp dp={.port=&port, .started=true};
static struct surface_wcn_cc cc={.enabled=true};
static struct surface_wcn_rx rx;
static uint8_t dma[2][SURFACE_WCN_RX_BYTES];
static unsigned delivered;
static unsigned allocated, fail_block;
static const unsigned header=sizeof(struct wcn_hal_rx_desc_wcn7850);

void klog(int level, const char *format, ...)
{
    (void)level;
    (void)format;
}

unsigned surface_pcie_dma_blocks_free(const struct surface_pcie_smmu *s)
{
    assert(s==&port.dma);
    return SURFACE_WCN_RX_BLOCKS+2-allocated;
}

int surface_pcie_smmu_alloc(struct surface_pcie_smmu *s, struct device *dev,
                           size_t bytes, uint32_t *address)
{
    (void)dev;
    assert(s==&port.dma && bytes==SURFACE_PCIE_DMA_BLOCK);
    if (allocated==fail_block)
        return -ENOMEM;
    *address=RX_BASE+allocated*2*SURFACE_PCIE_DMA_BLOCK;
    allocated++;
    return 0;
}

static uint32_t monitor_tp, monitor_tlv;
int surface_pcie_smmu_write(struct surface_pcie_smmu *s,uint32_t address,const void *data,size_t n)
{
    assert(s==&port.dma);
    for (unsigned i=0;i<2;i++) {
        typeof(dp.lmac[0]) *r=&dp.lmac[4+i];
        if (address==r->host_pointer) {
            assert(n==4 && get32(data)==rx.monitor_head[i]*2);
            return 0;
        }
        if (address==rx.monitor_buffers[i]) {
            assert(n==4 && !get32(data));
            monitor_tlv=0;
            return 0;
        }
        if (address>=r->descriptors && address<r->host_pointer) {
            unsigned slot=(address-r->descriptors)/8;
            assert(n==8 && get32(data)==rx.monitor_buffers[i]+slot*2048);
            assert(get32((const uint8_t*)data+4)==((slot<<12)|0x600));
            return 0;
        }
    }
    assert(0);
    return -EINVAL;
}
int surface_pcie_smmu_read(struct surface_pcie_smmu *s,uint32_t address,void *output,size_t n)
{
    if (n==4) {
        if (address==dp.lmac[4].device_pointer) put32(output,monitor_tp);
        else {assert(address==rx.monitor_buffers[0]);put32(output,monitor_tlv);}
        return 0;
    }
    assert(s==&port.dma && n==SURFACE_WCN_RX_BYTES);
    assert(address==RX_BASE || address==RX_BASE+2*SURFACE_PCIE_DMA_BLOCK);
    memcpy(output,dma[address!=RX_BASE],n);
    return 0;
}
int surface_wcn_cc_decode(const struct surface_wcn_cc *cc,uint64_t token,bool receive,unsigned *slot,unsigned *generation)
{
    (void)cc;(void)token;(void)receive;(void)slot;(void)generation;
    assert(!"test uses unconverted cookies");
    return -EINVAL;
}
int surface_wcn_dp_submit(struct surface_wcn_dp *dp,unsigned ring,const void *p,size_t n)
{
    (void)dp;(void)ring;(void)p;(void)n;
    assert(!"test uses data buffers");
    return -EINVAL;
}
static void deliver(void *ctx,const void *packet,size_t n,const struct surface_wcn_rx_info *info)
{
    (void)ctx;
    const uint8_t *p=packet;
    assert(info->payload_offset==header+2 && info->payload_bytes==2200 && n==header+2+2200);
    assert(info->peer==27 && info->frequency==5180 && info->tid==3 && info->decrypted);
    assert(info->flags==(A20_WCN_RX_VALID|A20_WCN_RX_FIRST|A20_WCN_RX_LAST));
    assert(info->sequence==rx.ring_sequence[0]);
    for (size_t i=0;i<2200;i++)
        assert(p[header+2+i]==(uint8_t)i);
    delivered++;
}
static void prepare(void)
{
    memset(&rx,0,sizeof(rx));
    memset(dma,0,sizeof(dma));
    delivered=0;
    allocated=0;
    fail_block=SURFACE_WCN_RX_BLOCKS+2;
    for (unsigned i=0;i<2;i++) {
        typeof(dp.lmac[0]) *r=&dp.lmac[4+i];
        r->entries=1024; r->words=2;
        r->descriptors=0x200000+i*0x4000;
        r->host_pointer=r->descriptors+0x2000;
        r->device_pointer=r->host_pointer+64;
    }
    assert(!surface_wcn_rx_prepare(&rx,&dp,&cc,NULL));
    assert(allocated==SURFACE_WCN_RX_BLOCKS+2 && rx.free_count==SURFACE_WCN_RX_BUFFERS);
    rx.free_count=0; /* Model the two buffers as already removed from the free list. */
    rx.deliver=deliver;
    struct wcn_hal_rx_desc_wcn7850 first={0},last={0};
    first.mpdu_start.info2=3U<<15;
    first.mpdu_start.sw_peer_id=27;
    last.msdu_end.info5=(2U<<10)|(3U<<12);
    last.msdu_end.info10=2200;
    last.msdu_end.info11=1U<<8;
    last.msdu_end.info14=1U<<31;
    last.msdu_end.phy_meta_data=5180U<<16;
    memcpy(dma[0],&first,sizeof(first));
    memcpy(dma[1],&last,sizeof(last));
    unsigned first_bytes=SURFACE_WCN_RX_BYTES-header-2;
    for (unsigned i=0;i<2200;i++) {
        if (i<first_bytes)
            dma[0][header+2+i]=(uint8_t)i;
        else
            dma[1][header+i-first_bytes]=(uint8_t)i;
    }
}
static void receive(unsigned ring,unsigned slot,uint32_t msdu,uint32_t peer,bool valid)
{
    uint8_t entry[32]={0};
    unsigned block = slot;
    slot *= SURFACE_WCN_RX_BUFFERS_PER_BLOCK;
    rx.posted[slot]=true;
    put32(entry,RX_BASE+block*2*SURFACE_PCIE_DMA_BLOCK);
    put32(entry+4,(SURFACE_WCN_CC_TX_COUNT+slot)<<12);
    put32(entry+8,3U<<28);
    put32(entry+12,peer);
    put32(entry+16,msdu);
    put32(entry+28,valid?2:0);
    assert(!receive_packet(&rx,ring,entry));
    assert(!rx.posted[slot]);
}
int main(void)
{
    fail_block=2;
    assert(surface_wcn_rx_prepare(&rx,&dp,&cc,NULL)==-ENOMEM);
    assert(rx.failed && allocated==2 && !rx.prepared);
    assert(surface_wcn_rx_prepare(&rx,&dp,&cc,NULL)==-ENODEV && allocated==2);
    prepare();
    assert(!refill_monitor(&rx,0) && rx.monitor_head[0]==1023);
    monitor_tp=4;
    assert(!refill_monitor(&rx,0) && rx.monitor_head[0]==0 && rx.monitor_wrapped[0]);
    monitor_tlv=294<<1;
    assert(!refill_monitor(&rx,0) && rx.monitor_head[0]==1 && !monitor_tlv);
    receive(0,0,5,27,true);
    assert(!delivered && !rx.ring_sequence[0] && rx.partial[0].active);
    memset(dma[0],0,sizeof(dma[0])); /* DMA may reuse the first buffer. */
    receive(0,1,2,27,true);
    assert(delivered==1 && rx.recycled==2 && rx.ring_sequence[0]==1 && !rx.partial[0].active);
    puts("PASS: fragmented RX pool and partial allocation cleanup, with frames assembled across disjoint DMA blocks");
    prepare();
    receive(0,0,5,27,true);
    receive(1,1,2,27,true);
    assert(!delivered && rx.partial[0].active);
    receive(0,1,2,28,true);
    assert(!delivered && !rx.partial[0].active && rx.dropped==2);
    prepare();
    receive(0,0,5,27,true);
    receive(0,0,4,27,true);
    receive(0,1,2,27,true);
    assert(!delivered && rx.recycled==3 && rx.dropped==1);
    prepare();
    receive(0,0,5,27,true);
    receive(0,1,2,27,false);
    assert(!delivered && rx.dropped==1 && !rx.partial[0].active);
    prepare();
    receive(0,0,5,27,true);
    put32(dma[1]+offsetof(struct wcn_hal_rx_desc_wcn7850,msdu_end.info10),2305);
    receive(0,1,2,27,true);
    assert(!delivered && rx.dropped==1 && rx.recycled==2);
    puts("PASS: invalid length, peer/ring mismatch, excessive continuation and routing errors recycle without delivery");
}
