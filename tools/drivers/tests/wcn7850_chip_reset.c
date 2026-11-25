/* Production WCN reset and dynamic BAR access, with a retained-AMSS model. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_reset.h"
#define BAR 0x7c400000UL
struct cell {unsigned offset;uint32_t value;};
static struct cell reg[64];static unsigned regs,window,resets,warm_reads,cause_reads;
static bool read_fault,ignore_release,ignore_ltssm,inherited_dp,retain_warm;
static uint32_t *cell(unsigned off){for(unsigned n=0;n<regs;n++)if(reg[n].offset==off)return &reg[n].value;assert(regs<64);reg[regs]=(struct cell){off,0};return &reg[regs++].value;}
static unsigned offset(const volatile void *p){uintptr_t off=(uintptr_t)p-BAR;assert(off<0x100000&&!(off&3));if(off>=0x80000)off=((window&63)<<19)|(off&0x7ffff);return off;}
bool surface_wcn_dp_register_allowed(unsigned off){(void)off;return false;}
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
 assert(surface_wcn_reset_register_allowed(off));
 if(off==0x1e081b0&&ignore_ltssm)return 0;
 if(off==0x1f80504 && retain_warm)return 0;
 if(off==0x3008) {
  if(v&1){assert(warm_reads>=2&&cause_reads==1&&(retain_warm || !*cell(0x1f80504)));assert(!(*cell(0x1f8031c)&4));resets++;inherited_dp=false;window=0;}
  else if(ignore_release)return 0;
 }
 *cell(off)=v;return 0;
}
static struct surface_wcn_pcie setup(void){
 memset(reg,0,sizeof(reg));regs=window=resets=warm_reads=cause_reads=0;
 read_fault=ignore_release=ignore_ltssm=retain_warm=false;inherited_dp=true;
 *cell(0x1e081b0)=0x100;*cell(0x1f8031c)=0x84;*cell(0x1f80504)=0xabcdef;*cell(0x3008)=0x80;
 return (struct surface_wcn_pcie){
  .bar=(void*)BAR,.dma={.arena=(void*)1,.arena_dma=0xde800000,.programmed=true}
 };
}
int main(void){
 struct surface_wcn_pcie p=setup();assert(!surface_wcn_chip_reset(&p));
 assert(resets==1&&!inherited_dp&&!p.chip_reset_asserted);
 assert(*cell(0x3008)==0x80&&window==(1U<<30));
 assert(*cell(0x360)==0&&*cell(0x368)==0&&*cell(0x394)==0&&*cell(0x39c)==0);
 puts("PASS: retained AMSS/DP state is globally reset before MHI, warm entry/vector state cleared and BAR window restored");
 p=setup();retain_warm=true;
 assert(!surface_wcn_chip_reset(&p)&&resets==1&&!p.chip_reset_asserted);
 puts("PASS: retained firmware warm entry allows global reset and release");
 p=setup();p.dma.programmed=false;
 assert(surface_wcn_chip_reset(&p)==-ENODEV&&!resets);
 p.dma.firmware_owned=true;
 assert(!surface_wcn_chip_reset(&p)&&resets==1);
 p.dma.failed=true;
 assert(surface_wcn_chip_reset(&p)==-ENODEV&&resets==1);
 puts("PASS: chip reset and dynamic BAR access work with firmware-owned DMA and reject inactive DMA");
 p=setup();read_fault=true;assert(surface_wcn_chip_reset(&p)==-EIO&&!p.chip_reset_asserted&&!(*cell(0x3008)&1));
 p=setup();ignore_release=true;assert(surface_wcn_chip_reset(&p)==-EIO&&p.chip_reset_asserted);
 ignore_release=false;assert(!surface_wcn_chip_reset_finish(&p)&&!p.chip_reset_asserted);
 p=setup();ignore_ltssm=true;assert(surface_wcn_chip_reset(&p)==-EIO&&!resets);
 assert(!surface_wcn_reset_register_allowed(0x1e38338)); /* QCN9274, not WCN7850 */
 puts("PASS: failed posted-read still lowers global reset; failed release is retained for retry; wrong-chip registers excluded");
}
