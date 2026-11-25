/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 startup reset. Hardware order/register facts from Linux ath12k
 * pci.c:ath12k_pci_sw_reset(), mhi.c and wifi7/hal_wcn7850.c.
 * The sole radio workqueue runs this before any CE/DP queue is published. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn.h"
#include "surface_wcn_hal.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_reset.h"
#ifdef CONFIG_SURFACE_DRIVERS
#define CHIP_RESET 0x3008U
#define CHIP_LTSSM 0x1e081b0U
#define CHIP_HOT_RESET 0x1e40304U
#define CHIP_INTR_CLEAR 0x1e08228U /* W1C: never check by reading back ones */
#define CHIP_QFPROM_POWER 0x1f8031cU
#define CHIP_WARM_ENTRY 0x1f80504U
#define CHIP_RESET_CAUSE 0x1f8060cU /* read clears reset cause */
static const unsigned vectors[]={0x360,0x368,0x394,0x39c};

bool surface_wcn_reset_register_allowed(unsigned offset)
{
    if(offset==CHIP_RESET || offset==CHIP_LTSSM || offset==CHIP_HOT_RESET ||
       offset==CHIP_INTR_CLEAR || offset==CHIP_QFPROM_POWER ||
       offset==CHIP_WARM_ENTRY || offset==CHIP_RESET_CAUSE)return true;
    for(unsigned i=0;i<ARRAY_SIZE(vectors);i++)if(offset==vectors[i])return true;
    return false;
}
static int read_register(struct surface_wcn_pcie *p,unsigned offset,uint32_t *v)
{
    int rc=surface_wcn_reg_read32(p,offset,v);
    if (!rc && *v == ~0U)
        rc = -EIO;
    if (rc)
        kwarn("[SURFACE-WCN] chip reset read reg=0x%x rc=%d\n", offset, rc);
    return rc;
}
static int write_checked(struct surface_wcn_pcie *p,unsigned offset,uint32_t v,uint32_t mask)
{
    int rc=surface_wcn_reg_write32(p,offset,v);
    uint32_t actual;
    if(!rc)rc=read_register(p,offset,&actual);
    if (!rc && ((actual ^ v) & mask)) {
        kwarn("[SURFACE-WCN] chip reset reg=0x%x expected=0x%x mask=0x%x read=0x%x\n",
              offset, v, mask, actual);
        rc = -EIO;
    }
    return rc;
}
int surface_wcn_chip_reset_finish(struct surface_wcn_pcie *p)
{
    if(!p->chip_reset_asserted)return 0;
    /* Always lower the reset bit, including after an uncertain posted write.
     * Keep the PCIe/DMA resources if even that operation cannot be confirmed. */
    int rc=surface_wcn_reg_write32(p,CHIP_RESET,p->chip_reset_value);
    uint32_t v;
    if(!rc)rc=surface_wcn_reg_read32(p,CHIP_RESET,&v); /* posted write flush */
    udelay(10000);
    if(!rc)rc=read_register(p,CHIP_RESET,&v);
    if(!rc && (v&1U))rc=-EIO;
    if(!rc)p->chip_reset_asserted=false;
    return rc;
}
int surface_wcn_chip_reset(struct surface_wcn_pcie *p)
{
    if(!p->bar || !surface_pcie_dma_ready(&p->dma))return -ENODEV;
    int rc=surface_wcn_chip_reset_finish(p);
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
    rc=surface_wcn_reg_write32(p,CHIP_INTR_CLEAR,~0U);
    if(!rc)rc=read_register(p,CHIP_QFPROM_POWER,&v);
    if(!rc)rc=write_checked(p,CHIP_QFPROM_POWER,v&~4U,4U);
    for(unsigned n=0;!rc && n<ARRAY_SIZE(vectors);n++)
        rc=surface_wcn_reg_write32(p,vectors[n],0);
    if(!rc)rc=read_register(p,CHIP_WARM_ENTRY,&v);
    if(rc)return rc;
    udelay(10000);
    /* Linux samples WARM_SW_ENTRY after settling. Firmware can own this
     * word until global reset; boot_mhi checks for PBL after that reset. */
    rc=surface_wcn_reg_write32(p,CHIP_WARM_ENTRY,0);
    if(rc)return rc;
    udelay(10000);
    rc=read_register(p,CHIP_WARM_ENTRY,&v);
    if(rc)return rc;
    if(v)
        kwarn("[SURFACE-WCN] warm entry after 10 ms=0x%x; requesting global reset\n", v);
    rc=read_register(p,CHIP_RESET_CAUSE,&v);
    if(!rc)rc=read_register(p,CHIP_RESET,&v);
    if(rc)return rc;
    p->chip_reset_value=v&~1U;p->chip_reset_asserted=true;
    rc=surface_wcn_reg_write32(p,CHIP_RESET,p->chip_reset_value|1U);
    if(!rc)rc=surface_wcn_reg_read32(p,CHIP_RESET,&v); /* flush before delay */
    udelay(10000);
    int release=surface_wcn_chip_reset_finish(p);
    if(release)return release;
    if(rc)return rc;
    /* The global reset clears dynamic/static BAR windows. All later register
     * accesses select their own dynamic window; discard the old selection. */
    rc=surface_wcn_try_write32(p->bar+SURFACE_WCN_CE_WINDOW,1U<<30);
    if(!rc)rc=surface_wcn_try_read32(p->bar+SURFACE_WCN_CE_WINDOW,&v);
    if(!rc && v!=(1U<<30))rc=-EIO;
    return rc;
}
#endif
