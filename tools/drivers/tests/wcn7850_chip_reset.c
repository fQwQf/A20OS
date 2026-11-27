/* Production WCN reset and dynamic BAR access, with a retained-AMSS model. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn.h"
#include "wcn7850_ce.h"
#include "surface_wcn_pcie.h"
#include "wcn7850_reset.h"
#define BAR 0x7c400000UL
struct cell {unsigned offset;uint32_t value;};
static struct cell reg[64];static unsigned regs,window,resets,warm_reads,cause_reads;
static bool read_fault,ignore_release,ignore_ltssm,inherited_dp,retain_warm;
static uint32_t *cell(unsigned off){for(unsigned n=0;n<regs;n++)if(reg[n].offset==off)return &reg[n].value;assert(regs<64);reg[regs]=(struct cell){off,0};return &reg[regs++].value;}
static unsigned offset(const volatile void *p){uintptr_t off=(uintptr_t)p-BAR;assert(off<0x100000&&!(off&3));if(off>=0x80000)off=((window&63)<<19)|(off&0x7ffff);return off;}
bool wcn7850_dp_register_allowed(unsigned off){(void)off;return false;}
void klog(int level, const char *format, ...) { (void)level; (void)format; }
void udelay(unsigned us){(void)us;}
int surface_wcn_try_read32(const volatile void *p,uint32_t *v){
 unsigned off=offset(p);
 if(off==0x310c){*v=window;return 0;}
 if(off==0x1f80504)warm_reads++;
 if(off==0x1f8060c)cause_reads++;
 if(off==0x3008&&read_fault&&(*cell(off)&1)){*v=~0U;return -EIO;}
 *v=*cell(off);return 0;
}
int surface_wcn_try_write32(volatile void *p,uint32_t v){
 unsigned off=offset(p);
 if(off==0x310c){window=v;return 0;}
 assert(wcn7850_reset_register_allowed(off));
 if(off==0x1e081b0&&ignore_ltssm)return 0;
 if(off==0x1f80504 && retain_warm)return 0;
 if(off==0x3008) {
  if(v&1){assert(warm_reads>=2&&cause_reads==1&&(retain_warm || !*cell(0x1f80504)));assert(!(*cell(0x1f8031c)&4));resets++;inherited_dp=false;window=0;}
  else if(ignore_release)return 0;
 }
 *cell(off)=v;return 0;
}
static struct wcn7850_bus setup(void){
 memset(reg,0,sizeof(reg));regs=window=resets=warm_reads=cause_reads=0;
 read_fault=ignore_release=ignore_ltssm=retain_warm=false;inherited_dp=true;
 *cell(0x1e081b0)=0x100;*cell(0x1f8031c)=0x84;*cell(0x1f80504)=0xabcdef;*cell(0x3008)=0x80;
 return (struct wcn7850_bus){
  .bar=(void*)BAR,.dma={.arena=(void*)1,.arena_dma=0xde800000,.programmed=true}
 };
}
int main(void){
 struct wcn7850_bus p=setup();assert(!wcn7850_chip_reset(&p, &p.reset));
 assert(resets==1&&!inherited_dp&&!p.reset.asserted);
 assert(*cell(0x3008)==0x80&&window==(1U<<30));
 assert(*cell(0x360)==0&&*cell(0x368)==0&&*cell(0x394)==0&&*cell(0x39c)==0);
 puts("PASS: retained AMSS/DP state is globally reset before MHI, warm entry/vector state cleared and BAR window restored");
 p=setup();retain_warm=true;
 assert(!wcn7850_chip_reset(&p, &p.reset)&&resets==1&&!p.reset.asserted);
 puts("PASS: retained firmware warm entry allows global reset and release");
 p=setup();p.dma.programmed=false;
 assert(wcn7850_chip_reset(&p, &p.reset)==-ENODEV&&!resets);
 p.dma.firmware_owned=true;
 assert(!wcn7850_chip_reset(&p, &p.reset)&&resets==1);
 p.dma.failed=true;
 assert(wcn7850_chip_reset(&p, &p.reset)==-ENODEV&&resets==1);
 puts("PASS: chip reset and dynamic BAR access work with firmware-owned DMA and reject inactive DMA");
 p=setup();read_fault=true;assert(wcn7850_chip_reset(&p, &p.reset)==-EIO&&!p.reset.asserted&&!(*cell(0x3008)&1));
 p=setup();ignore_release=true;assert(wcn7850_chip_reset(&p, &p.reset)==-EIO&&p.reset.asserted);
 ignore_release=false;assert(!wcn7850_chip_reset_finish(&p, &p.reset)&&!p.reset.asserted);
 p=setup();ignore_ltssm=true;assert(wcn7850_chip_reset(&p, &p.reset)==-EIO&&!resets);
 assert(!wcn7850_reset_register_allowed(0x1e38338)); /* QCN9274, not WCN7850 */
 puts("PASS: failed posted-read still lowers global reset; failed release is retained for retry; wrong-chip registers excluded");
}
