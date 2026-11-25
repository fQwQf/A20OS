/* SPDX-License-Identifier: Apache-2.0 */
/* Linux ath12k_dp_peer_setup(): default routing and all seventeen receive
 * TID queues are required before EAPOL/DHCP can reach the station driver. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "surface_wcn_reo.h"
#include "surface_wcn_htt.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_pcie.h"

#ifdef CONFIG_SURFACE_DRIVERS
static uint32_t get32(const uint8_t *p)
{
    return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static void put32(uint8_t *p,uint32_t n)
{
    for (unsigned i=0;i<4;i++) p[i]=n>>(8*i);
}
static int prepare_peer(struct surface_wcn_dp *dp,uint32_t base)
{
    for (unsigned tid=0;tid<SURFACE_WCN_REO_TIDS;tid++) {
        uint8_t descriptor[SURFACE_WCN_REO_QUEUE_BYTES]={0};
        unsigned ac=(tid==0||tid==3)?0:(tid==1||tid==2)?1:(tid==4||tid==5)?2:3;
        put32(descriptor,0xddbeef84U);
        put32(descriptor+4,tid);
        /* Match Linux's BA window=1 setup. QoS uses an encoded window of
         * two; non-QoS uses RETRY. PN checks stay in the userspace station
         * layer, which receives the hardware-authenticated CCMP PN. */
        put32(descriptor+8,3U | ac<<5 | (tid==16?1U<<8:1U<<11) | (1U<<27));
        if (tid!=16) {
            put32(descriptor+128,0xadbeef94U);
            put32(descriptor+256,0xbdbeef94U);
            put32(descriptor+384,0xcdbeef94U);
        }
        int rc=surface_pcie_smmu_write(&dp->port->dma,base+tid*SURFACE_WCN_REO_QUEUE_BYTES,descriptor,sizeof(descriptor));
        if (rc) return rc;
    }
    return 0;
}

static int update_status(struct surface_wcn_reo *reo,struct surface_wcn_dp *dp)
{
    for(unsigned budget=0;budget<16;budget++) {
        uint8_t entry[112];int rc=surface_wcn_dp_receive(dp,12,entry,sizeof(entry));
        if(rc==-EAGAIN)return 0;
        if(rc<0)return rc;
        if(rc!=sizeof(entry))return -EPROTO;
        unsigned h=get32(entry),tag=(h>>1)&511U,bytes=(h>>10)&4095U;
        if(tag!=172||bytes<8||bytes>sizeof(entry)-8 ||
           !reo->pending.active||reo->pending.done)
            return -EPROTO;
        unsigned status=get32(entry+8);
        if((status&0xffffU)!=reo->serial)return -EPROTO;
        if((status>>26)&3U)return -EIO;
        reo->pending.done=true;
    }
    return 0;
}

static int find_peer(struct surface_wcn_reo *reo,struct surface_wcn_htt *htt,
                     const struct a20_wcn_reorder *r)
{
    for(unsigned i=0;i<16;i++) {
        const struct surface_wcn_htt_peer *p=&htt->peer[i];
        if(p->valid&&p->id==r->peer&&p->vdev==r->vdev&&p->generation==r->generation&&
           reo->peer[i].generation==p->generation&&reo->peer[i].announced)
            return i;
    }
    return -ESTALE;
}

int surface_wcn_reo_update(struct surface_wcn_reo *reo,struct surface_wcn_htt *htt,
                          struct surface_wcn_dp *dp,const struct a20_wcn_reorder *r,uint32_t identifier)
{
    if(reo->failed||!htt->configured||!dp->started)return -ENODEV;
    if(!r||!identifier||!(identifier&1U)||!r->generation||r->vdev>=4||r->tid>=16||
       !r->window||r->window>256||r->ssn>4095||
       (r->flags&~A20_WCN_REORDER_SET_SSN)||r->reserved[0]||r->reserved[1]||r->reserved[2])
        return -EINVAL;
    if(reo->pending.active) {
        if(reo->pending.identifier!=identifier||memcmp(&reo->pending.request,r,sizeof(*r)))return -EBUSY;
        if(!reo->pending.done)return -EAGAIN;
        reo->pending.active=false;
        return find_peer(reo,htt,r)<0?-ESTALE:0;
    }
    int slot=find_peer(reo,htt,r);if(slot<0)return slot;
    if(reo->serial==0xffffU)return -EOVERFLOW; /* Never alias a delayed completion. */
    uint8_t entry[48]={0};
    put32(entry,(339U<<1)|(36U<<10)); /* REO UPDATE_RX_QUEUE, TLV64. */
    put32(entry+8,(reo->serial+1)|(1U<<16)); /* command number, NEED_STATUS */
    put32(entry+12,reo->peer[slot].base+r->tid*SURFACE_WCN_REO_QUEUE_BYTES);
    put32(entry+16,(1U<<18)|((r->flags&A20_WCN_REORDER_SET_SSN)?1U<<26:0));
    unsigned window=r->window==1?2:r->window; /* Linux QoS window encoding. */
    put32(entry+24,(window-1)|((r->flags&A20_WCN_REORDER_SET_SSN)?(unsigned)r->ssn<<13:0));
    int rc=surface_wcn_dp_submit(dp,11,entry,sizeof(entry));
    if(rc==-EAGAIN)return rc;
    if(rc){reo->failed=true;return rc;}
    reo->serial++;
    reo->pending.request=*r;reo->pending.identifier=identifier;
    reo->pending.sent_at=reo->now_ms;reo->pending.active=true;reo->pending.done=false;
    return -EAGAIN;
}

int surface_wcn_reo_step(struct surface_wcn_reo *reo,struct surface_wcn_htt *htt,
                          struct surface_wcn_dp *dp,uint64_t now_ms)
{
    if(reo->failed)return -ENODEV;
    reo->now_ms=now_ms;
    if (!htt->configured || !dp->started) return 0;
    int status=update_status(reo,dp);
    if(!status&&reo->pending.active&&!reo->pending.done&&now_ms-reo->pending.sent_at>=2000)
        status=-ETIMEDOUT;
    if(status){reo->failed=true;return status;}
    for (unsigned i=0;i<16;i++) {
        const struct surface_wcn_htt_peer *peer=&htt->peer[i];
        if (!peer->valid) continue;
        if (reo->peer[i].generation!=peer->generation) {
            if (reo->allocated==SURFACE_WCN_REO_PEERS) return -ENOSPC;
            /* An UNMAP does not prove REO's cached queue is quiescent. A
             * remapped peer gets fresh backing; old queues are retained
             * until endpoint/domain shutdown instead of being rewritten. */
            uint32_t base=dp->reo_queues+SURFACE_WCN_REO_PEER_BYTES*reo->allocated++;
            int rc=prepare_peer(dp,base);
            if (rc) return rc;
            reo->peer[i].generation=peer->generation;
            reo->peer[i].base=base;
            reo->peer[i].commands=0;reo->peer[i].announced=false;
        }
        unsigned command=reo->peer[i].commands;
        if (command==18) {
            if (!reo->peer[i].announced) {
                reo->peer[i].announced=true;
                kinfo("[SURFACE-WCN] REO peer=%u generation=%u queues posted=%u DMA=0x%x\n",
                      peer->id, peer->generation, SURFACE_WCN_REO_TIDS, reo->peer[i].base);
                if (reo->ready) reo->ready(peer);
            }
            continue;
        }
        uint8_t packet[44]={0};
        put32(packet,command?0x6013:0x6004);
        put32(packet+4,command?(549U<<16)|36:(100U<<16)|20);
        put32(packet+8,peer->vdev);memcpy(packet+12,peer->mac,6);
        unsigned bytes;
        if (!command) {
            put32(packet+20,19); /* SET_DEFAULT_ROUTING */
            put32(packet+24,3);  /* hash and REO SW destination 1 */
            bytes=28;
        } else {
            unsigned tid=command-1;
            put32(packet+20,tid);
            put32(packet+24,reo->peer[i].base+tid*SURFACE_WCN_REO_QUEUE_BYTES);
            put32(packet+32,tid);put32(packet+36,1);put32(packet+40,1);
            bytes=44;
        }
        int rc=surface_wcn_htc_send(htt->htc,SURFACE_WCN_HTC_WMI,packet,bytes);
        if (!rc) reo->peer[i].commands++;
        return rc==-EAGAIN?0:rc;
    }
    return 0;
}
#endif
