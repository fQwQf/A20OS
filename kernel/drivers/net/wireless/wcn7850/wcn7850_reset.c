/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 startup reset. Hardware order/register facts from Linux ath12k
 * pci.c:ath12k_pci_sw_reset(), mhi.c and wifi7/hal_wcn7850.c.
 * The sole radio workqueue runs this before any CE/DP queue is published. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "wcn7850_bus.h"
#include "wcn7850_hal.h"
#include "wcn7850_ce.h"
#include "wcn7850_reset.h"
#define CHIP_RESET 0x3008U
#define CHIP_LTSSM 0x1e081b0U
#define CHIP_HOT_RESET 0x1e40304U
#define CHIP_INTR_CLEAR 0x1e08228U /* W1C: never check by reading back ones */
#define CHIP_QFPROM_POWER 0x1f8031cU
#define CHIP_WARM_ENTRY 0x1f80504U
#define CHIP_RESET_CAUSE 0x1f8060cU /* read clears reset cause */
static const unsigned vectors[]={0x360,0x368,0x394,0x39c};

bool wcn7850_reset_register_allowed(unsigned offset)
{
    if(offset==CHIP_RESET || offset==CHIP_LTSSM || offset==CHIP_HOT_RESET ||
       offset==CHIP_INTR_CLEAR || offset==CHIP_QFPROM_POWER ||
       offset==CHIP_WARM_ENTRY || offset==CHIP_RESET_CAUSE)return true;
    for(unsigned i=0;i<ARRAY_SIZE(vectors);i++)if(offset==vectors[i])return true;
    return false;
}
static int read_register(struct wcn7850_bus *p,unsigned offset,uint32_t *v)
{
    int rc=wcn7850_reg_read32(p,offset,v);
    if (!rc && *v == ~0U)
        rc = -EIO;
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-WCN", "chip reset read reg=0x%x rc=%d\n", offset, rc);
    return rc;
}
static int write_checked(struct wcn7850_bus *p,unsigned offset,uint32_t v,uint32_t mask)
{
    int rc=wcn7850_reg_write32(p,offset,v);
    uint32_t actual;
    if(!rc)rc=read_register(p,offset,&actual);
    if (!rc && ((actual ^ v) & mask)) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "chip reset reg=0x%x expected=0x%x mask=0x%x read=0x%x\n",
                   offset, v, mask, actual);
        rc = -EIO;
    }
    return rc;
}
int wcn7850_chip_reset_finish(struct wcn7850_bus *p, struct wcn7850_reset *reset)
{
    if(!reset->asserted)return 0;
    /* Always lower the reset bit, including after an uncertain posted write.
     * Keep the PCIe/DMA resources if even that operation cannot be confirmed. */
    int rc=wcn7850_reg_write32(p,CHIP_RESET,reset->saved_value);
    uint32_t v;
    if(!rc)rc=wcn7850_reg_read32(p,CHIP_RESET,&v); /* posted write flush */
    udelay(10000);
    if(!rc)rc=read_register(p,CHIP_RESET,&v);
    if(!rc && (v&1U))rc=-EIO;
    if(!rc)reset->asserted=false;
    return rc;
}
int wcn7850_chip_reset(struct wcn7850_bus *p, struct wcn7850_reset *reset)
{
    if(!wcn7850_bus_bar(p) || !wcn7850_dma_ready(wcn7850_bus_dma(p)))return -ENODEV;
    int rc=wcn7850_chip_reset_finish(p, reset);
    uint32_t v=~0U;
    if(rc)return rc;
    /* Hot reset may leave the endpoint LTSSM unstable. Linux retries five
     * times before proceeding; here failure prevents firmware publication. */
    for(unsigned attempt=0;attempt<5;attempt++) {
        rc=read_register(p,CHIP_LTSSM,&v);
        if(!rc && v==0x111U)break;
        udelay(5000);
        rc=write_checked(p,CHIP_LTSSM,0x111U,~0U);
        if(!rc)break;
    }
    if(rc)return rc;
    rc=read_register(p,CHIP_HOT_RESET,&v);
    if(!rc)rc=write_checked(p,CHIP_HOT_RESET,v|0x10U,0x10U);
    if(rc)return rc;
    udelay(5000);
    rc=wcn7850_reg_write32(p,CHIP_INTR_CLEAR,~0U);
    if(!rc)rc=read_register(p,CHIP_QFPROM_POWER,&v);
    if(!rc)rc=write_checked(p,CHIP_QFPROM_POWER,v&~4U,4U);
    for(unsigned n=0;!rc && n<ARRAY_SIZE(vectors);n++)
        rc=wcn7850_reg_write32(p,vectors[n],0);
    if(!rc)rc=read_register(p,CHIP_WARM_ENTRY,&v);
    if(rc)return rc;
    udelay(10000);
    /* Linux samples WARM_SW_ENTRY after settling. Firmware can own this
     * word until global reset; boot_mhi checks for PBL after that reset. */
    rc=wcn7850_reg_write32(p,CHIP_WARM_ENTRY,0);
    if(rc)return rc;
    udelay(10000);
    rc=read_register(p,CHIP_WARM_ENTRY,&v);
    if(rc)return rc;
    if(v)
        klog_event(KLOG_WARN, "SURFACE-WCN", "warm entry after 10 ms=0x%x; requesting global reset\n", v);
    rc=read_register(p,CHIP_RESET_CAUSE,&v);
    if(!rc)rc=read_register(p,CHIP_RESET,&v);
    if(rc)return rc;
    reset->saved_value=v&~1U;reset->asserted=true;
    rc=wcn7850_reg_write32(p,CHIP_RESET,reset->saved_value|1U);
    if(!rc)rc=wcn7850_reg_read32(p,CHIP_RESET,&v); /* flush before delay */
    udelay(10000);
    int release=wcn7850_chip_reset_finish(p, reset);
    if(release)return release;
    if(rc)return rc;
    /* The global reset clears dynamic/static BAR windows. All later register
     * accesses select their own dynamic window; discard the old selection. */
    rc=wcn7850_write32(wcn7850_bus_bar(p)+WCN7850_CE_WINDOW,1U<<30);
    if(!rc)rc=wcn7850_read32(wcn7850_bus_bar(p)+WCN7850_CE_WINDOW,&v);
    if(!rc && v!=(1U<<30))rc=-EIO;
    return rc;
}
