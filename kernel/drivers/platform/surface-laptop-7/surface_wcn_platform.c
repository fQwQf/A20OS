/* PCIe4 clock/reset/PHY integration for Romulus13. Hardware definitions and
 * sequencing reference Linux gcc-x1e80100.c, gdsc.c, phy-qcom-qmp-pcie.c and
 * pcie-qcom.c (cfg_sc8280xp / ops_1_21_0). Not the X1 gen4 PHY variant. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn.h"
#include "surface_wcn_platform.h"
#include "surface_wcn_phy_regs.h"
#include "surface_reset.h"
static int read_reg(volatile uint8_t *r,uint32_t *v)
{
    int rc=surface_wcn_try_read32(r,v);
    return rc ? rc : *v==0xffffffffU ? -EIO : 0;
}
static int poll(volatile uint8_t *r,uint32_t mask,uint32_t want,unsigned us)
{
    uint32_t v;
    for(unsigned spin=0;spin<=us/10;spin++) {
        int rc=read_reg(r,&v);
        if(rc || (v&mask)==want) return rc;
        udelay(10);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 wait: reg=0x%lx mask=0x%x want=0x%x read=0x%x\n",
               (unsigned long)(uintptr_t)r, mask, want, v);
    return -ETIMEDOUT;
}

static int recover_flush(struct surface_wcn_platform *p)
{
    volatile uint8_t *parf = p->base[WCN_PLAT_PARF];
    uint32_t ltssm;
    int rc = read_reg(parf + SURFACE_WCN_PCIE_LTSSM, &ltssm);
    if (rc || !(ltssm & SURFACE_WCN_PCIE_FLUSH_MODE))
        return rc;

    /* qcom_pcie_link_reinit(): drain the old link before resetting the
     * controller and PHY. PERST# is held asserted by the caller. */
    rc = poll(parf + SURFACE_WCN_PCIE_PARF_STATUS, SURFACE_WCN_PCIE_FLUSH_COMPLETED,
              SURFACE_WCN_PCIE_FLUSH_COMPLETED, 100);
    if (!rc)
        rc = surface_wcn_try_write32(parf + SURFACE_WCN_PCIE_LTSSM,
                                      ltssm | SURFACE_WCN_PCIE_CLEAR_FLUSH);
    if (!rc)
        rc = poll(parf + SURFACE_WCN_PCIE_LTSSM, SURFACE_WCN_PCIE_FLUSH_MODE, 0, 100);
    if (!rc)
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 drained inherited flush, resetting root and PHY\n");
    return rc;
}

static int wait_branch(volatile uint8_t *reg, bool has_hwcg)
{
    const uint32_t off = BIT(31), fsm_mask = 7U << 28, fsm_on = 2U << 28;
    uint32_t value;
    for (unsigned retry = 0; retry < 200; retry++) {
        int rc = read_reg(reg, &value);
        if (rc)
            return rc;
        /* clk_branch2_ops accepts enabled NoC FSMs and defers idle gating
         * to hardware when this branch's HWCG bit is set. */
        if ((has_hwcg && (value & BIT(1))) || !(value & off) ||
            (value & fsm_mask) == fsm_on)
            return 0;
        udelay(1);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 clock branch 0x%lx did not enable: CBCR=0x%x\n",
               (unsigned long)(uintptr_t)reg, value);
    return -ETIMEDOUT;
}
static int update(volatile uint8_t *r,uint32_t mask,uint32_t value)
{
    uint32_t v;int rc=read_reg(r,&v);
    if(!rc)rc=surface_wcn_try_write32(r,(v&~mask)|(value&mask));
    if(!rc)rc=poll(r,mask,value&mask,1000);
    return rc;
}
static int reset_vote(struct surface_wcn_platform *p, unsigned window,
                      unsigned offset, uint32_t mask, uint32_t value);

static int change(struct surface_wcn_platform *p,unsigned region,unsigned off,uint32_t mask,uint32_t value)
{
    if(region==WCN_PLAT_VOTES)
        return surface_clock_vote(&p->clocks,off,mask,(value&mask)==mask);
    if(region==WCN_PLAT_RESETS)
        return reset_vote(p,SURFACE_RESET_WINDOW_PCIE,off,mask,value);
    volatile uint8_t *r=p->base[region]+off;
    uint32_t saved;int rc=read_reg(r,&saved);
    if(rc || (saved&mask)==(value&mask)) return rc;
    unsigned n;
    for(n=0;n<p->changed;n++) if(p->changes[n].reg==r) break;
    if(n==p->changed) {
        if(n==ARRAY_SIZE(p->changes)) return -ENOSPC;
        p->changes[n].reg=r;p->changes[n].saved=saved;p->changes[n].mask=0;p->changed++;
    }
    p->changes[n].mask|=mask;
    return update(r,mask,value);
}
static int reset_vote(struct surface_wcn_platform *p, unsigned window,
                      unsigned offset, uint32_t mask, uint32_t value)
{
    if (!p->dev)
        return -ENODEV;
    for (unsigned bit = 0; bit < 32; bit++) {
        uint32_t one = 1U << bit;
        if (!(mask & one))
            continue;
        uint32_t line = SURFACE_RESET_LINE(window, offset, bit);
        unsigned n;
        for (n = 0; n < p->reset_count; n++)
            if (p->resets[n].line == line)
                break;
        if (n == p->reset_count) {
            if (n == ARRAY_SIZE(p->resets))
                return -ENOSPC;
            struct reset_control *control;
            int rc = reset_control_get(p->dev, SURFACE_RESET_PROVIDER, line,
                                       &control);
            if (rc)
                return rc;
            int original;
            rc = reset_control_status(control, &original);
            if (rc) {
                (void)reset_control_put(control);
                return rc;
            }
            p->resets[n] = (typeof(p->resets[n])){
                .control = control, .line = line, .original = original,
            };
            p->reset_count++;
        }
        int rc = (value & one) ? reset_control_assert(p->resets[n].control)
                               : reset_control_deassert(p->resets[n].control);
        if (rc)
            return rc;
        p->resets[n].changed = true;
    }
    return 0;
}

static int domain(struct surface_wcn_platform *p,unsigned region,unsigned offset,unsigned wait)
{
    /* GDSCR, not CFG_GDSCR. Retain FF is bit11 in GDSCR itself. */
    int rc=change(p,region,offset,0xfff007U,0x220000U|(wait<<12));
    if(!rc)rc=poll(p->base[region]+offset+4,1U<<16,1U<<16,2000);
    if(!rc){udelay(1);rc=change(p,region,offset,1U<<11,1U<<11);}
    return rc;
}
static int program_rcg(struct surface_wcn_platform *p,unsigned command,unsigned config)
{
    volatile uint8_t *r=p->base[WCN_PLAT_GCC]+command;
    int rc=change(p,WCN_PLAT_GCC,command,2,2);
    if(!rc)rc=poll(r,1U<<31,0,1000);
    if(!rc)rc=change(p,WCN_PLAT_GCC,command+4,0x10371fU,config);
    uint32_t v;
    if(!rc)rc=read_reg(r,&v);
    if(!rc)rc=surface_wcn_try_write32(r,v|1U);
    if(!rc)rc=poll(r,1,0,1000);
    if(!rc)rc=change(p,WCN_PLAT_GCC,command,2,0);
    return rc;
}
static int validate_phy_data(struct surface_wcn_platform *p)
{
    const uint8_t *data=p->phy_data;
    if(!data || p->phy_bytes<8 || data[0]!='Q' || data[1]!='M' || data[2]!='P' ||
       data[3]!='1' || data[6]!=1 || data[7])return -EPROTO;
    unsigned count=data[4]|(unsigned)data[5]<<8;
    if(!count || count>512 || p->phy_bytes!=8+count*4U)return -EPROTO;
    for(unsigned n=0;n<count;n++) {
        const uint8_t *entry=data+8+n*4;
        unsigned offset=entry[0]|(unsigned)entry[1]<<8;
        if(entry[3])return -EPROTO;
        bool allowed=false;
        for(unsigned r=0;r<ARRAY_SIZE(wcn_phy_config_offsets);r++)
            if(offset==wcn_phy_config_offsets[r])allowed=true;
        if(!allowed)return -EPROTO;
        for(unsigned j=0;j<n;j++)
            if(data[8+j*4]==entry[0] && data[9+j*4]==entry[1])return -EPROTO;
    }
    return count;
}
static int surface_wcn_start_clocks(struct surface_wcn_platform *p)
{
    int rc = domain(p, WCN_PLAT_GCC, 4, 15);
    if (!rc) rc = domain(p, WCN_PLAT_PHY_GCC, 0, 2);
    /* GPLL0 is firmware configured at 600 MHz / even output 300 MHz.
     * Do not reprogram the shared PLL. Hold its existing vote and check rate. */
    uint32_t l, alpha, user;
    if (!rc) rc = change(p, WCN_PLAT_VOTES, 0x30, 1, 1);
    if (!rc) {
        unsigned spin;
        for (spin = 0; spin < 100; spin++) {
            uint32_t status;
            rc = surface_clock_read(&p->clocks, SURFACE_CLOCK_PLL, &status);
            if (rc || (status & (1U << 31))) break;
            udelay(10);
        }
        if (!rc && spin == 100) rc = -ETIMEDOUT;
    }
    if (!rc) rc = surface_clock_read(&p->clocks, SURFACE_CLOCK_PLL + 0x10, &l);
    if (!rc) rc = surface_clock_read(&p->clocks, SURFACE_CLOCK_PLL + 0x14, &alpha);
    if (!rc) rc = surface_clock_read(&p->clocks, SURFACE_CLOCK_PLL + 0x18, &user);
    if (!rc && ((l & 0xffffU) != 31 || (alpha & 0xffffU) != 0x4000 || ((user >> 10) & 15U) != 1))
        rc = -EOPNOTSUPP;
    if (!rc) rc = program_rcg(p, 0x80, 1); /* XO /1: 19.2MHz, HID=2*1-1 */
    if (!rc) rc = program_rcg(p, 0x64, 0x605); /* GPLL0 even /3: 100MHz */
    if (!rc) rc = change(p, WCN_PLAT_VOTES, 8, 0x6f, 0x6f);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_GCC] + 0x38, false);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_GCC] + 0x34, true);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_GCC] + 0x1c, true);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_GCC] + 0x18, false);
    if (!rc) rc = change(p, WCN_PLAT_VOTES, 0x28, 1U << 22, 1U << 22);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_NOC] + 0x18, true);
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_NOC], true);
    return rc;
}

static int surface_wcn_start_parf(struct surface_wcn_platform *p)
{
    int rc = recover_flush(p);
    if (!rc) {
        rc = change(p, WCN_PLAT_GCC, 0, 1, 1);
        if (!rc) rc = change(p, WCN_PLAT_RESETS, 0, 1, 1);
        udelay(1000);
        if (!rc) rc = change(p, WCN_PLAT_GCC, 0, 1, 0);
        if (!rc) rc = change(p, WCN_PLAT_RESETS, 0, 1, 0);
        udelay(1000);
    }
    static const struct { uint32_t off, mask, val; } parf_ops[] = {
        {0x1000, 0xffffffffU, 4},
        {0x40,   1U,          0},
        {0x350,  0xffffffffU, SURFACE_WCN_PCIE_DBI_BASE},
        {0x354,  0xffffffffU, 0},
        {0x634,  0xffffffffU, SURFACE_WCN_PCIE_ATU_BASE},
        {0x638,  0xffffffffU, 0},
        {0x358,  0xffffffffU, 0},
        {0x35c,  0xffffffffU, 0x80000000U},
        {0x0,    1U << 29,    0},
        {0x174,  1U << 4,     1U << 4},
        {0x20,   1U << 5,     0},
        {0x1a8,  1U << 31,    1U << 31},
    };
    for (unsigned i = 0; !rc && i < sizeof(parf_ops) / sizeof(parf_ops[0]); i++)
        rc = change(p, WCN_PLAT_PARF, parf_ops[i].off, parf_ops[i].mask, parf_ops[i].val);
    return rc;
}

static int surface_wcn_start_phy(struct surface_wcn_platform *p, unsigned phy_count)
{
    volatile uint8_t *phy = p->base[WCN_PLAT_PHY];
    p->cold_phy = true;
    int rc = change(p, WCN_PLAT_RESETS, 8, 1, 1); /* PHY BCR */
    if (!rc) rc = change(p, WCN_PLAT_RESETS, 12, 1, 1); /* NOCSR_COM_PHY BCR */
    udelay(200);
    if (!rc) rc = change(p, WCN_PLAT_RESETS, 8, 1, 0);
    if (!rc) rc = change(p, WCN_PLAT_REF, 0, 1, 1);
    if (!rc) { udelay(10); rc = change(p, WCN_PLAT_VOTES, 0, 1U << 22, 1U << 22); }
    if (!rc) rc = wait_branch(p->base[WCN_PLAT_GCC] + 0x50, false);
    if (!rc) {
        rc = update(phy + 0x240, 3, 3);
        const uint8_t *data = p->phy_data;
        for (unsigned n = 0; !rc && n < phy_count; n++) {
            const uint8_t *entry = data + 8 + n * 4;
            unsigned offset = entry[0] | (unsigned)entry[1] << 8;
            rc = surface_wcn_try_write32(phy + offset, entry[2]);
        }
    }
    if (!rc) rc = change(p, WCN_PLAT_GCC, 0x7c, 3, 0); /* PHY pipe source */
    if (!rc) rc = change(p, WCN_PLAT_VOTES, 8, 1U << 4, 1U << 4);
    if (!rc) rc = change(p, WCN_PLAT_VOTES, 0x10, 1U << 27, 1U << 27);
    if (!rc) rc = change(p, WCN_PLAT_RESETS, 12, 1, 0);
    if (!rc) rc = update(phy + 0x200, 1, 0);
    if (!rc) rc = update(phy + 0x244, 3, 3);
    if (!rc) udelay(1000);
    if (!rc) rc = poll(phy + 0x214, 1U << 6, 0, 10000);
    return rc;
}

int surface_wcn_platform_start(struct surface_wcn_platform *p)
{
    if (p->ready) return 0;
    for (unsigned i = 0; i < WCN_PLAT_COUNT; i++)
        if (surface_wcn_platform_has_mmio(i) && !p->base[i])
            return -ENXIO;
    int phy_count = validate_phy_data(p);
    if (phy_count < 0) return phy_count;
    int rc = surface_wcn_power_start(&p->power);
    if (!rc) rc = surface_wcn_power_vote_link(&p->power, 1, 1);
    if (!rc) rc = surface_wcn_start_clocks(p);
    if (!rc) rc = surface_wcn_start_parf(p);
    if (!rc) rc = surface_wcn_start_phy(p, (unsigned)phy_count);
    if (!rc) {
        p->ready = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 clocks and gen3x2 PHY ready after reset\n");
    }
    return rc;
}
int surface_wcn_platform_stop(struct surface_wcn_platform *p)
{
    /* Caller has stopped endpoint DMA, restored SMMU abort, and asserted PERST. */
    int rc=0;
    if(p->cold_phy) {
        rc=reset_vote(p,SURFACE_RESET_WINDOW_PCIE,12,1,1);
        if(rc)return rc;
        p->cold_phy=false;
    }
    while(p->changed) {
        unsigned n=p->changed-1;
        typeof(*p->changes) *c=&p->changes[n];
        if(c->reg==p->base[WCN_PLAT_GCC]+4 || c->reg==p->base[WCN_PLAT_PHY_GCC]) {
            rc=surface_clock_clear(&p->clocks);
            if(rc)return rc;
        }
        bool rcg_cfg=c->reg==p->base[WCN_PLAT_GCC]+0x84 ||
                     c->reg==p->base[WCN_PLAT_GCC]+0x68;
        if(rcg_cfg) {
            rc=update(c->reg-4,2,2);
            if(!rc)rc=poll(c->reg-4,1U<<31,0,1000);
            if(rc)return rc;
        }
        rc=update(c->reg,c->mask,c->saved);
        if(rc)return rc;
        /* Restoring RCG CFG requires an UPDATE before withdrawing its clocks. */
        if(rcg_cfg) {
            volatile uint8_t *command=c->reg-4;uint32_t v;
            rc=read_reg(command,&v);
            if(!rc)rc=surface_wcn_try_write32(command,v|1U);
            if(!rc)rc=poll(command,1,0,1000);
            if(rc)return rc;
        }
        p->changed--;
    }
    rc=surface_clock_clear(&p->clocks);
    if(rc)return rc;
    while(p->reset_count) {
        unsigned n=p->reset_count-1;
        typeof(p->resets[n]) *r=&p->resets[n];
        if(r->changed) {
            rc=r->original?reset_control_assert(r->control)
                          :reset_control_deassert(r->control);
            if(rc)return rc;
            r->changed=false;
        }
        rc=reset_control_put(r->control);
        if(rc)return rc;
        p->reset_count--;
    }
    p->ready=false;
    /* A timed-out RPMh transaction has only controller-owned state. The
     * power engine rejects retry without blocking PCIe or GPIO cleanup. */
    return 0;
}
