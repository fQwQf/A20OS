/* Host register model for production cold-start code; never accesses hardware. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn.h"
#include "surface_wcn_platform.h"
#include "../../../kernel/drivers/platform/surface-laptop-7/pcie_phy_table.h"
#define RSC 0x17520000UL
#define DB 0x81c60000UL
#define PHY 0x1c0e000UL
#define GCC 0x16b000UL
#define VOTES 0x152000UL
#define TCS (RSC+0xd00)
#define PARF SURFACE_WCN_PCIE_PARF_BASE
static unsigned flush_requests;
struct cell {uintptr_t address;uint32_t value;};
static struct cell cells[2048];static unsigned count,table_writes,rpmh_writes;
static uint8_t database[0x20000];
static uint8_t phy_blob[8+sizeof(wcn_phy_init)/sizeof(*wcn_phy_init)*4];
static uint32_t votes[38];
static bool lost_completion, cold, stopping;
static bool gated_branches;
static bool vrm_response_flags;
static bool drop_bcm_vote;
static uint64_t ticks;
static uintptr_t failed_address;
static uint32_t *cell(uintptr_t address) {
 for(unsigned n=0;n<count;n++)if(cells[n].address==address)return &cells[n].value;
 assert(count<2048);cells[count]=(struct cell){address,0};return &cells[count++].value;
}
static uint32_t get(uintptr_t a){return *cell(a);}
static void put(uintptr_t a,uint32_t v){*cell(a)=v;}
void klog(int level,const char *fmt,...){(void)level;(void)fmt;}
void udelay(unsigned us){(void)us;}
uint64_t timer_get_ticks(void){return ticks;}
void proc_sleep_until(uint64_t wake_time){assert(wake_time > ticks);ticks=wake_time;}
int surface_wcn_try_read32(const volatile void *reg,uint32_t *value) {
 uintptr_t a=(uintptr_t)reg;
 assert(surface_wcn_platform_address(a,false));
 if(a==failed_address)return -EIO;
 if(a>=DB && a<DB+sizeof(database))memcpy(value,database+(a-DB),4);
 else *value=get(a);
 return 0;
}
static void start_phy(void) {
 if(stopping)return;
 if ((get(PHY+0x244)&3)!=3 || (get(PHY+0x240)&3)!=3 ||
     (get(0x1b301c)&1) || (get(0x1b3020)&1))return;
 assert(get(0x1fd5100)&1);
 assert(get(VOTES+8)&(1U<<4));assert(get(VOTES+0x10)&(1U<<27));
 assert((get(GCC+0x7c)&3)==0);
 if(cold)assert(table_writes==sizeof(wcn_phy_init)/sizeof(*wcn_phy_init));
 put(PHY+0x214,0);
}
int surface_wcn_try_write32(volatile void *reg,uint32_t value) {
 uintptr_t a=(uintptr_t)reg;
 assert(surface_wcn_platform_address(a,true));
 if(a==failed_address)return -EIO;
 if(a==TCS+8){put(TCS+4,get(TCS+4)&~value);return 0;}
 if(a==PARF+SURFACE_WCN_PCIE_LTSSM && (value&SURFACE_WCN_PCIE_CLEAR_FLUSH)) {
  assert(get(PARF+0x230)&(1U<<8));
  value&=~SURFACE_WCN_PCIE_FLUSH_MODE;
  flush_requests++;
 }
 put(a,value);
 if(a==TCS+0x24 && (value&(1U<<24))) {
  uint32_t message=get(TCS+0x34),address=get(TCS+0x38);
  bool bcm = address >> 16 == 5;
  unsigned index = bcm ? 32 + (address & 0xffff) / 4 :
                   ((address >> 16) == 3 ? 0 : 8) + ((address & 0xffff) / 16) * 3 + (address & 15) / 4;
  assert(index<sizeof(votes)/sizeof(*votes));assert(message&256);
  assert((get(TCS)&1) && "Active TCS needs its controller completion enable");
  assert((address>>16)!=3 || (message&(1U<<16)));
  if(message&(1U<<16)){
   uint32_t vote=get(TCS+0x3c);
   assert(!(vote & 0x80000000U));
   if (bcm) {
    assert((vote & 0x60000000U) == 0x60000000U);
    if (!drop_bcm_vote) votes[index] = vote & 0x0fffffffU;
   } else votes[index]=vote;
   rpmh_writes++;
  } else {
   uint32_t response=votes[index];
   if(vrm_response_flags && address>>16==4)response|=0x80000000U;
   put(TCS+0x44,response);
  }
  if(!lost_completion)put(TCS+4,1);
 }
 if(a==GCC+0x80 || a==GCC+0x64)put(a,value&~((1U<<31)|1U));
 if(a==GCC+4) {
  if (!(value & 1)) assert((votes[32] & 0x3fffU) >= 62 && "PCIe-DDR vote must precede clock enable");
  put(GCC+8,(value&1)?0:1U<<16);
 }
 if(a==0x16c000)put(0x16c004,(value&1)?0:1U<<16);
 if(a==VOTES+0x30 && (value&1))put(0x100000,1U<<31);
 if(a==VOTES+8){
  const unsigned offsets[]={0x1c,0x28,0x34,0x38,0x44,0x18};
  for(unsigned n=0;n<6;n++)put(GCC+offsets[n],value&(1U<<n)?0:1U<<31);
  put(0x110014,value&64?0:1U<<31);
  if(gated_branches && (value&0x6f)==0x6f) {
   put(GCC+0x34,0x80000002U); /* HWCG holds the idle branch off */
   put(GCC+0x18,0xa0000000U); /* NoC FSM reports ON */
  }
 }
 if(a==VOTES+0x28)put(0x11002c,value&(1U<<22)?0:1U<<31);
 if(a==VOTES)put(GCC+0x50,value&(1U<<22)?0:1U<<31);
 if(a>=PHY && a<PHY+0x2000) {
  for(unsigned n=0;n<sizeof(wcn_phy_init)/sizeof(*wcn_phy_init);n++)
   if(a==PHY+wcn_phy_init[n].offset){assert(value==wcn_phy_init[n].value);table_writes++;break;}
 }
 if(a==PHY+0x244 || a==0x1b3020)start_phy();
 return 0;
}
int surface_clock_read(struct surface_clock_client *c,unsigned off,uint32_t *out) {
 (void)c;return surface_wcn_try_read32((void*)(off>=SURFACE_CLOCK_PLL?0x100000UL+off-SURFACE_CLOCK_PLL:VOTES+off),out);
}
int surface_clock_vote(struct surface_clock_client *c,unsigned off,uint32_t mask,bool enable) {
 const unsigned offsets[]={0,8,0x10,0x20,0x28,0x30};unsigned n;
 for(n=0;n<SURFACE_CLOCK_REGISTERS;n++)if(offsets[n]==off)break;
 assert(n<SURFACE_CLOCK_REGISTERS);if(enable)c->votes[n]|=mask;else c->votes[n]&=~mask;
 return surface_wcn_try_write32((void*)(VOTES+off),enable?get(VOTES+off)|mask:get(VOTES+off)&~mask);
}
int surface_clock_clear(struct surface_clock_client *c) {
 const unsigned offsets[]={0,8,0x10,0x20,0x28,0x30};
 for(unsigned n=0;n<SURFACE_CLOCK_REGISTERS;n++)if(c->votes[n]) {
  int rc=surface_clock_vote(c,offsets[n],c->votes[n],false);if(rc)return rc;
 }
 return 0;
}
static void db16(unsigned off,unsigned v){uint16_t w=v;memcpy(database+off,&w,2);}
static void db32(unsigned off,uint32_t v){memcpy(database+off,&v,4);}
static void entry(unsigned at,const char *key,uint32_t address,unsigned aux,unsigned bytes) {
 memcpy(database+at,key,strlen(key));db32(at+16,address);db16(at+20,bytes);db16(at+22,aux);
}
static struct surface_wcn_platform setup(bool retained) {
 memset(cells,0,sizeof(cells));count=table_writes=rpmh_writes=flush_requests=0;
 memset(database,0,sizeof(database));memset(votes,0,sizeof(votes));
 lost_completion=false;failed_address=0;cold=!retained;stopping=false;
 gated_branches=false;vrm_response_flags=false;drop_bcm_vote=false;ticks=0;
 db32(0,1);db32(4,0x0c0330db);
 db16(8,3);db16(10,0);db16(12,256);db16(14,2);
 db16(24,4);db16(26,48);db16(28,300);db16(30,6);
 entry(144,"xo.lvl",0x30000,0,0);entry(168,"cx.lvl",0x30010,0,12);
 unsigned levels[]={0,48,128,192,256,384};for(unsigned n=0;n<6;n++)db16(144+256+n*2,levels[n]);
 const char *names[]={"smpf1","smpj5","smpc4","ldoe3","ldoi3","ldob15"};
 for(unsigned n=0;n<6;n++)entry(192+n*24,names[n],0x40000+n*16,0,0);
 const char *bcms[]={"PC0","SH1","SH0","ACV","MC0","CN0"};
 db16(40,5);db16(42,320);db16(44,512);db16(46,6);
 for(unsigned n=0;n<6;n++) {
  entry(144+320+n*24,bcms[n],0x50000+n*4,n*8,8);
  db32(144+512+n*8,n==3?0:1000000);
  db16(144+512+n*8+4,n==3?0:16);
 }
 put(RSC,3U<<16);put(RSC+0xc,(7U<<12)|(16U<<27));put(TCS,4);
 put(GCC+4,1);put(0x16c000,1);put(GCC+0x7c,2);
 put(GCC+0x80,1U<<31);put(GCC+0x64,1U<<31);
 put(0x100010,31);put(0x100014,0x4000);put(0x100018,1U<<10);
 put(PHY+0x200,1);put(PHY+0x214,1U<<6);
 if(retained){put(GCC+8,1U<<16);put(PHY+0x240,3);put(PHY+0x244,3);put(PHY+0x214,0);}
 memcpy(phy_blob,"QMP1",4);phy_blob[4]=sizeof(wcn_phy_init)/sizeof(*wcn_phy_init);phy_blob[5]=0;phy_blob[6]=1;phy_blob[7]=0;
 for(unsigned n=0;n<sizeof(wcn_phy_init)/sizeof(*wcn_phy_init);n++) {
  phy_blob[8+n*4]=wcn_phy_init[n].offset;phy_blob[9+n*4]=wcn_phy_init[n].offset>>8;
  phy_blob[10+n*4]=wcn_phy_init[n].value;phy_blob[11+n*4]=0;
 }
 struct surface_wcn_platform p={0};p.phy_data=phy_blob;p.phy_bytes=sizeof(phy_blob);
 const uintptr_t bases[]={GCC,0x16c000,VOTES,0x1b3014,0x110014,0x100000,PHY,0x1fd5100,0x1c08000};
 for(unsigned n=0;n<WCN_PLAT_COUNT;n++)p.base[n]=(void*)bases[n];
 p.power.rsc=(void*)RSC;p.power.db=(void*)DB;return p;
}
int main(void) {
 struct surface_wcn_platform p=setup(false);
 int rc=surface_wcn_platform_start(&p);if(rc)fprintf(stderr,"cold start=%d\n",rc);assert(!rc && p.ready && p.cold_phy);
 assert(table_writes==sizeof(wcn_phy_init)/sizeof(*wcn_phy_init));
 assert(get(TCS)==4 && !get(TCS+0x2c) && !get(TCS+4));
 assert(votes[0]==3 && votes[3]==4 && votes[8]==1000 && votes[8+4*3]==880);
 assert(rpmh_writes==26);assert((get(GCC+0x84)&0x371f)==1);assert((get(GCC+0x68)&0x371f)==0x605);
 assert(votes[32]==62 && votes[33]==62 && votes[34]==250 && votes[35]==8 && votes[36]==1000 && votes[37]==1);
 assert(!surface_wcn_power_vote_link(&p.power, 3, 2));
 assert(votes[32]==492 && votes[33]==492 && votes[34]==1969 && votes[35]==8 && votes[36]==7876 && votes[37]==1);
 unsigned updated = rpmh_writes;
 assert(!surface_wcn_power_vote_link(&p.power, 3, 2) && rpmh_writes==updated);
 stopping=true;assert(!surface_wcn_platform_stop(&p) && !p.changed && !p.ready);
 assert((get(GCC+4)&1) && (get(0x16c000)&1) && !(get(VOTES+8)&0x7f));
 puts("PASS: cold RPMh parent/LDO/CX/XO votes, GCC RCG/branches and both QMP lanes; stop restores clock votes");
 p=setup(false);votes[32]=(42U<<14)|800;votes[33]=(3U<<14)|1;votes[35]=4;
 assert(!surface_wcn_platform_start(&p));
 assert(votes[32]==((42U<<14)|800) && votes[33]==((3U<<14)|62) && votes[35]==12);
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 p=setup(false);database[144+320+5*24]=0; /* missing CN0 */
 assert(surface_wcn_platform_start(&p)==-ENOENT && !p.changed && rpmh_writes==20);
 assert(!(votes[32] || votes[35]));
 p=setup(false);drop_bcm_vote=true;
 assert(surface_wcn_platform_start(&p)==-EIO && !p.changed && !votes[32]);
 puts("PASS: PCIe-DDR and CPU-PCIe BCM votes preserve inherited bandwidth and stop on missing or rejected votes");
 p=setup(true);vrm_response_flags=true;votes[8]=1100;votes[17]=1200;
 assert(!surface_wcn_platform_start(&p));
 assert(table_writes==sizeof(wcn_phy_init)/sizeof(*wcn_phy_init) && p.cold_phy && votes[8]==1100);
 assert(votes[17]==1200 && votes[18]==1 && votes[19]==7);
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 puts("PASS: flagged VRM responses retain decoded voltage even when rebuilding the UEFI PHY configuration");
 p=setup(false);vrm_response_flags=true;votes[17]=1201;
 assert(surface_wcn_platform_start(&p)==-ERANGE && !p.changed && votes[17]==1201);
 puts("PASS: decoded over-limit VRM voltage still blocks initialization");
 p=setup(true);gated_branches=true;
 assert(!surface_wcn_platform_start(&p));
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 puts("PASS: idle hardware-gated and enabled NoC branches match Linux clock readiness checks");
 p=setup(true);
 put(PARF+SURFACE_WCN_PCIE_LTSSM,SURFACE_WCN_PCIE_CLEAR_FLUSH);
 assert(!surface_wcn_platform_start(&p)&&p.cold_phy&&!flush_requests);
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 p=setup(true);cold=true;
 put(PARF+SURFACE_WCN_PCIE_LTSSM,SURFACE_WCN_PCIE_FLUSH_MODE);
 put(PARF+0x230,1U<<8);
 assert(!surface_wcn_platform_start(&p)&&p.cold_phy&&flush_requests==1);
 assert(table_writes==sizeof(wcn_phy_init)/sizeof(*wcn_phy_init));
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 p=setup(true);
 put(PARF+SURFACE_WCN_PCIE_LTSSM,SURFACE_WCN_PCIE_FLUSH_MODE);
 assert(surface_wcn_platform_start(&p)==-ETIMEDOUT&&!table_writes&&!flush_requests);
 stopping=true;assert(!surface_wcn_platform_stop(&p));
 puts("PASS: an active QCOM link flush drains before core/PHY reset; a stale clear bit does not block startup");
 p=setup(false);database[4]=0;assert(surface_wcn_platform_start(&p)==-EPROTO && !rpmh_writes && !p.changed);
 p=setup(false);lost_completion=true;assert(surface_wcn_platform_start(&p)==-ETIMEDOUT && p.power.poisoned && !p.changed && ticks==10000);
 assert(surface_wcn_platform_start(&p)==-ENODEV);
 assert(!surface_wcn_platform_stop(&p));
 puts("PASS: malformed command DB and lost RPMh completion stop initialization before PCIe clock writes");
 const uintptr_t failures[]={GCC+4,VOTES+8,0x1fd5100,PHY+0xc0,PHY+0x244};
 for(unsigned n=0;n<sizeof(failures)/sizeof(*failures);n++){
  p=setup(false);failed_address=failures[n];assert(surface_wcn_platform_start(&p)<0);
  failed_address=0;stopping=true;assert(!surface_wcn_platform_stop(&p));assert(!p.changed);
 }
 assert(!surface_wcn_platform_address(PHY+0x1ffc,true));
 assert(!surface_wcn_platform_address(RSC+0xd00+3*672+0x24,true));
 assert(!surface_wcn_platform_address(DB,true));
 puts("PASS: staged initialization failures unwind; unused PHY, sleep/wake TCS and command DB writes are excluded");
}
