/* Actual REO queue lifetimes and TLV64 commands; host DMA/transport model. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn_reo.h"
#include "surface_wcn_htt.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_pcie.h"
#define BASE 0x10000000U
#define PEER_BYTES (17U*512)
static struct surface_wcn_reo reo;
static struct surface_wcn_htt htt;
static struct surface_wcn_dp dp;
static struct surface_wcn_pcie port;
static uint8_t memory[PEER_BYTES*64],submitted[48],status[112];
static unsigned dma_writes,commands,announced,submissions;
static int submit_result,status_bytes;
static uint32_t get(const void *v){uint32_t n;memcpy(&n,v,4);return n;}
static void put(void *v,uint32_t n){memcpy(v,&n,4);}
void klog(int level, const char *format, ...) {}
int surface_pcie_smmu_write(struct surface_pcie_smmu *s,uint32_t p,const void *v,size_t n){assert(s==&port.dma&&p>=BASE&&p-BASE<=sizeof(memory)-n&&n==512);dma_writes++;memcpy(memory+p-BASE,v,n);return 0;}
int surface_wcn_htc_send(struct surface_wcn_htc *h,unsigned service,const void *v,size_t n){(void)h;assert(service==SURFACE_WCN_HTC_WMI);assert(get(v)==(commands%18?0x6013:0x6004));assert(n==(commands%18?44:28));commands++;return 0;}
int surface_wcn_dp_submit(struct surface_wcn_dp *d,unsigned r,const void *p,size_t n){assert(d==&dp&&r==11&&n==48);submissions++;memcpy(submitted,p,n);return submit_result;}
int surface_wcn_dp_receive(struct surface_wcn_dp *d,unsigned r,void *p,size_t n){assert(d==&dp&&r==12&&n==112);if(!status_bytes)return -EAGAIN;memcpy(p,status,n);int result=status_bytes;status_bytes=0;return result;}
static void ready(const struct surface_wcn_htt_peer *p){assert(p->id==29);announced++;}
static int step(uint64_t now){return surface_wcn_reo_step(&reo,&htt,&dp,now);}
static void setup(void){
 memset(&reo,0,sizeof(reo));memset(&htt,0,sizeof(htt));memset(&dp,0,sizeof(dp));memset(memory,0,sizeof(memory));
 dma_writes=commands=announced=submissions=0;submit_result=status_bytes=0;reo.ready=ready;
 htt.configured=true;dp.started=true;dp.port=&port;dp.reo_queues=BASE;
 htt.peer[0]=(struct surface_wcn_htt_peer){.valid=true,.generation=1,.id=29,.mac={2,0,0,0,0,1}};
 for(unsigned i=0;i<19;i++)assert(!step(100+i));
 assert(announced==1&&commands==18&&dma_writes==17);
}
static struct a20_wcn_reorder request(void){return (struct a20_wcn_reorder){.generation=1,.peer=29,.window=64,.ssn=4090,.tid=3,.flags=A20_WCN_REORDER_SET_SSN};}
static int update(struct a20_wcn_reorder *r,uint32_t id){return surface_wcn_reo_update(&reo,&htt,&dp,r,id);}
static void completion(unsigned cmd,unsigned execution){memset(status,0,sizeof(status));put(status,(172U<<1)|(8U<<10));put(status+8,cmd|(execution<<26));status_bytes=112;}
int main(void){
 setup();struct a20_wcn_reorder r=request();uint8_t saved[PEER_BYTES];memcpy(saved,memory,sizeof(saved));
 assert(update(&r,101)==-EAGAIN&&reo.pending.active&&reo.serial==1&&submissions==1);
 assert(get(submitted)==((339U<<1)|(36U<<10))&&get(submitted+4)==0);
 assert(get(submitted+8)==(1U|(1U<<16))&&get(submitted+12)==BASE+3*512);
 assert(get(submitted+16)==((1U<<18)|(1U<<26))&&!get(submitted+20));
 assert(get(submitted+24)==(63U|(4090U<<13)));
 assert(update(&r,101)==-EAGAIN&&submissions==1&&update(&r,103)==-EBUSY);
 completion(1,0);assert(!step(120)&&reo.pending.done);assert(!update(&r,101)&&!reo.pending.active);
 assert(!memcmp(saved,memory,sizeof(saved))&&dma_writes==17);
 r.window=1;r.flags=0;r.ssn=0;assert(update(&r,103)==-EAGAIN);
 assert(get(submitted+16)==(1U<<18)&&get(submitted+24)==1&&get(submitted+8)==(2U|(1U<<16)));
 completion(2,0);assert(!step(121)&&!update(&r,103));
 r=request();r.window=256;assert(update(&r,105)==-EAGAIN&&get(submitted+24)==(255U|(4090U<<13)));
 completion(3,0);assert(!step(122)&&!update(&r,105)&&dma_writes==17&&!memcmp(saved,memory,sizeof(saved)));
 puts("PASS: actual REO TLV64 BA start/stop encodings, hardware completion and unchanged live DMA queue descriptors");
 setup();r=request();submit_result=-EAGAIN;assert(update(&r,1)==-EAGAIN&&!reo.pending.active&&!reo.serial);
 submit_result=0;r.generation=99;assert(update(&r,1)==-ESTALE&&!reo.pending.active);r=request();
 r.window=257;assert(update(&r,1)==-EINVAL);r=request();r.tid=16;assert(update(&r,1)==-EINVAL);
 r=request();r.ssn=4096;assert(update(&r,1)==-EINVAL);r=request();r.reserved[2]=1;assert(update(&r,1)==-EINVAL);
 r=request();assert(update(&r,0)==-EINVAL&&update(&r,2)==-EINVAL);
 assert(update(&r,1)==-EAGAIN);htt.peer[0].valid=false;completion(1,0);assert(!step(120)&&update(&r,1)==-ESTALE);
 htt.peer[0].valid=true;htt.peer[0].generation=2;
 for(unsigned i=0;i<19;i++)assert(!step(121+i));
 assert(announced==2&&reo.peer[0].base==BASE+PEER_BYTES&&!memcmp(saved,memory,sizeof(saved)));
 assert(update(&r,3)==-ESTALE);
 for(unsigned generation=3; generation<=SURFACE_WCN_REO_PEERS; generation++){
  htt.peer[0].generation=generation;
  for(unsigned cmd=0; cmd<19; cmd++)assert(!step(200+generation*19+cmd));
  assert(reo.peer[0].base==BASE+(generation-1)*PEER_BYTES);
 }
 htt.peer[0].generation++;
 assert(step(2000)==-ENOSPC && !memcmp(saved,memory,sizeof(saved)));
 puts("PASS: ring backpressure, reserved fields, bounds and stale peer generations cannot publish an unsafe queue update");
 for(unsigned fault=0;fault<5;fault++){
  setup();r=request();assert(update(&r,1)==-EAGAIN);completion(1,0);int expected=-EPROTO;
  if(fault==0)put(status,(171U<<1)|(8U<<10));
  if(fault==1)put(status+8,2);
  if(fault==2){put(status+8,1|(2U<<26));expected=-EIO;}
  if(fault==3)status_bytes=12;
  if(fault==4)put(status,(172U<<1)|(105U<<10));
  assert(step(120)==expected&&reo.failed&&update(&r,1)==-ENODEV&&dma_writes==17);
 }
 setup();r=request();assert(update(&r,1)==-EAGAIN);assert(step(2118)==-ETIMEDOUT&&reo.failed&&reo.pending.active);
 assert(update(&r,1)==-ENODEV&&submissions==1&&dma_writes==17);
 setup();reo.serial=0xffffU;r=request();assert(update(&r,1)==-EOVERFLOW&&!submissions);
 puts("PASS: unexpected/failed hardware status, missing completion and command-number exhaustion fail closed without rewriting DMA queues");
}
