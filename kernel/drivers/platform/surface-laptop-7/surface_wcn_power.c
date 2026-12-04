/* Romulus13 boot power votes. Hardware formats: Linux cmd-db.c, rpmh-rsc.c,
 * qcom-rpmh-regulator.c, bcm-voter.c and hamoa.dtsi. Bounded polled transport;
 * no sleep/wake TCS, solver configuration or other DRV is modified. */
#include "core/errno.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"
#include "proc/proc.h"
#include "arm_pc_machine_boot.h"
#include "surface_wcn.h"
#include "surface_wcn_power.h"
#include "surface_wcn_power_regs.h"

#define BCM_SLAVE 5U
#define BCM_COMMIT BIT(30)
#define BCM_VALID BIT(29)
#define BCM_VOTE_MASK 0x3fffU
#define BCM_AVG_SHIFT 14U

static int rd(const volatile uint8_t *base, unsigned off, uint32_t *v)
{
    int rc = surface_wcn_try_read32(base + off, v);
    return rc ? rc : *v == 0xffffffffU ? -EIO : 0;
}
static int wr(volatile uint8_t *base, unsigned off, uint32_t v)
{
    int rc = surface_wcn_try_write32(base + off, v);
    uint32_t actual;
    if (!rc) rc = rd(base, off, &actual);
    return rc ? rc : actual == v ? 0 : -EIO;
}
static int db16(struct surface_wcn_power *p, unsigned off, unsigned *v)
{
    if (off > DB_SIZE - 2 || off & 1U) return -EPROTO;
    uint32_t word;
    int rc = rd(p->db, off & ~3U, &word);
    if (!rc) *v = (word >> ((off & 2U) * 8)) & 0xffffU;
    return rc;
}
struct wcn_power_resource {uint32_t address; unsigned aux, bytes;};
static int lookup(struct surface_wcn_power *p, const char *name, unsigned slave,
                  struct wcn_power_resource *out)
{
    uint8_t key[8] = {0};
    size_t len = strlen(name);
    if (!len || len > sizeof(key)) return -EINVAL;
    memcpy(key, name, len);
    uint32_t ids[2]; memcpy(ids, key, sizeof(ids));
    for (unsigned group = 0; group < 8; group++) {
        unsigned h = 8 + group * 16, sid, offset, data, count;
        int rc = db16(p,h,&sid);
        if (!rc) rc=db16(p,h+2,&offset);
        if (!rc) rc=db16(p,h+4,&data);
        if (!rc) rc=db16(p,h+6,&count);
        if (rc) return rc;
        if (!sid) break;
        if (sid != slave) continue;
        if (offset & 3U || offset > DB_SIZE - DB_HEADER ||
            count > (DB_SIZE - DB_HEADER - offset) / 24U) return -EPROTO;
        for (unsigned i=0;i<count;i++) {
            unsigned at=DB_HEADER+offset+i*24;
            uint32_t id0,id1,address; unsigned bytes,aux;
            rc=rd(p->db,at,&id0);
            if (!rc) rc=rd(p->db,at+4,&id1);
            if (rc) return rc;
            if (id0 != ids[0] || id1 != ids[1]) continue;
            rc=rd(p->db,at+16,&address);
            if (!rc) rc=db16(p,at+20,&bytes);
            if (!rc) rc=db16(p,at+22,&aux);
            if (rc) return rc;
            unsigned begin=DB_HEADER+data+aux;
            if (!address || (slave != BCM_SLAVE && (address & 3U)) ||
                ((address >> 16) & 15U) != slave ||
                begin > DB_SIZE || bytes > DB_SIZE-begin) return -EPROTO;
            *out=(struct wcn_power_resource){address,begin,bytes}; return 0;
        }
    }
    return -ENOENT;
}

static int transfer(struct surface_wcn_power *p, uint32_t address, uint32_t *data, bool write)
{
    if (p->poisoned) return -EIO;
    const struct tcs_layout *l=&layouts[p->layout];
    volatile uint8_t *global=p->rsc+TCS_BASE, *tcs=NULL;
    uint32_t irq, enabled, ctl; unsigned slot;
    int rc=rd(global,TCS_IRQ_STATUS,&irq);
    if (rc) return rc;
    for (slot=0;slot<ACTIVE_COUNT;slot++) {
        tcs=global+slot*TCS_STRIDE;
        rc=rd(tcs,l->control,&ctl);
        if (!rc) rc=rd(tcs,l->enable,&enabled);
        if (rc) return rc;
        if (!enabled && !(ctl & (AMC_ENABLE|AMC_TRIGGER)) && !(irq & (1U<<slot))) break;
    }
    if (slot==ACTIVE_COUNT) return -EBUSY;
    uint32_t bit = 1U << slot;
    uint32_t irq_enable;
    rc=rd(global,TCS_IRQ_ENABLE,&irq_enable);
    if (rc) return rc;
    /* Keep the GIC line masked, but enable the active TCS in the RSC as
     * Linux does. The worker polls the controller's completion latch. */
    rc=wr(global,TCS_IRQ_ENABLE,irq_enable | bit);
    if (!rc) rc=wr(tcs,l->message,8U | (1U<<8) | (write ? 1U<<16 : 0));
    if (!rc) rc=wr(tcs,l->address,address);
    if (!rc && write) rc=wr(tcs,l->data,*data);
    if (!rc) rc=wr(tcs,l->enable,1);
    /* Clear stale AMC state in the same two steps as rpmh-rsc.c. */
    if (!rc) rc=wr(tcs,l->control,ctl & ~AMC_TRIGGER);
    if (!rc) rc=wr(tcs,l->control,ctl & ~(AMC_TRIGGER | AMC_ENABLE));
    if (!rc) rc=wr(tcs,l->control,AMC_ENABLE);
    if (!rc) rc=surface_wcn_try_write32(tcs+l->control,AMC_ENABLE|AMC_TRIGGER);
    /* Any write error after enabling is uncertain: retain the controller. */
    if (rc) {p->poisoned=true; return rc;}
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(RPMH_TIMEOUT_MS);
    for (unsigned poll = 0; ; poll++) {
        rc=rd(global,TCS_IRQ_STATUS,&irq);
        if (rc || (irq & bit)) break;
        uint64_t now = timer_get_ticks();
        if (now >= deadline || poll >= RPMH_TIMEOUT_MS) {
            rc = -ETIMEDOUT;
            break;
        }
        proc_sleep_until(now + MS_TO_TICKS(1));
    }
    if (!rc && !write) rc=rd(tcs,l->response,data);
    if (rc) {
        uint32_t status = 0, control = 0;
        (void)rd(tcs, l->status, &status);
        (void)rd(tcs, l->control, &control);
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "RPMh %s addr=0x%x TCS%u completion failed (%d): IRQ=0x%x CMD=0x%x CTL=0x%x\n",
                   write ? "write" : "read", address, slot, rc, irq, status, control);
        p->poisoned=true;
        return rc;
    }
    /* Trigger must be cleared before mode enable (rpmh-rsc.c). */
    rc=wr(tcs,l->control,AMC_ENABLE);
    if (!rc) rc=wr(tcs,l->control,0);
    if (!rc) rc=wr(tcs,l->enable,0);
    if (!rc) rc=surface_wcn_try_write32(global+TCS_IRQ_CLEAR,bit); /* W1C */
    if (!rc) rc=wr(global,TCS_IRQ_ENABLE,irq_enable);
    if (rc) p->poisoned=true;
    return rc;
}
static int vote_vrm(struct surface_wcn_power *p, uint32_t address, uint32_t mask,
                    uint32_t minimum, uint32_t maximum)
{
    uint32_t response;
    int rc=transfer(p,address,&response,false);
    if (rc)
        return rc;
    uint32_t current=response & mask;
    if (current>maximum) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "RPMh addr=0x%x current=%u exceeds max=%u (response=0x%x)\n",
                   address, current, maximum, response);
        return -ERANGE;
    }
    if (current > minimum) minimum = current;
    return transfer(p,address,&minimum,true);
}
static int regulator(struct surface_wcn_power *p,const char *name,unsigned mv,
                     unsigned max_mv,unsigned mode)
{
    struct wcn_power_resource r;
    int rc=lookup(p,name,4,&r);
    if (!rc) rc=vote_vrm(p,r.address,VRM_VOLTAGE_MASK,mv,max_mv);
    if (!rc) rc=vote_vrm(p,r.address+8,VRM_MODE_MASK,mode,VRM_MODE_MASK);
    if (!rc) rc=vote_vrm(p,r.address+4,VRM_ENABLE_MASK,1,VRM_ENABLE_MASK);
    return rc;
}

int surface_wcn_power_vote_link(struct surface_wcn_power *p,
                                unsigned speed, unsigned lanes)
{
    /* PCIe4's pcie-mem and cpu-pcie paths in hamoa.dtsi and x1e80100.c.
     * Each bandwidth BCM uses the narrowest member on the active path. */
    static const struct {
        const char *name;
        unsigned bus_width;
        unsigned enable_mask;
        bool cpu_path;
    } path[] = {
        {"PC0", 64, 0, false}, /* PCIe north ANOC to GEM NOC */
        {"SH1", 64, 0, false}, /* GEM PCIe master; CPU path is only 1 kB/s */
        {"SH0", 16, 0, false}, /* LLCC */
        {"ACV",  0, BIT(3), false}, /* EBI enable mask */
        {"MC0",  4, 0, false}, /* EBI bandwidth */
        {"CN0",  8, 0, true},  /* CPU to PCIe4 configuration path */
    };
    /* PCIe link payload Mbit/s per lane, with line encoding overhead. */
    static const unsigned link_mbps[] = {0, 2000, 4000, 8000 * 128 / 130};
    if (!p->ready || p->poisoned)
        return -ENODEV;
    if (!speed || speed >= ARRAY_SIZE(link_mbps) || !lanes || lanes > 2)
        return -EINVAL;
    unsigned peak_kbps = lanes * link_mbps[speed] * 125U;
    struct {uint32_t address; unsigned peak;} requests[ARRAY_SIZE(path)];
    /* Validate every command DB entry before issuing BCM requests. */
    for (unsigned i = 0; i < ARRAY_SIZE(path); i++) {
        struct wcn_power_resource r;
        int rc = lookup(p, path[i].name, BCM_SLAVE, &r);
        unsigned unit_low, unit_high, width;
        if (!rc && (r.bytes < 8 || (r.aux & 1U)))
            rc = -EPROTO;
        if (!rc)
            rc = db16(p, r.aux, &unit_low);
        if (!rc)
            rc = db16(p, r.aux + 2, &unit_high);
        if (!rc)
            rc = db16(p, r.aux + 4, &width);
        uint32_t unit = 0;
        if (!rc) {
            unit = unit_low | (unit_high << 16);
            if (path[i].bus_width && (!unit || !width))
                rc = -EPROTO;
        }
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "RPMh interconnect %s command DB invalid (%d)\n",
                       path[i].name, rc);
            return rc;
        }
        requests[i].address = r.address;
        requests[i].peak = path[i].enable_mask;
        if (path[i].bus_width) {
            unsigned bandwidth = path[i].cpu_path ? 1 : peak_kbps;
            uint64_t scaled = (uint64_t)bandwidth * width / path[i].bus_width;
            /* Linux bcm_div preserves nonzero requests through each divider. */
            if (!scaled)
                scaled = 1;
            uint64_t peak = scaled * 1000U / unit;
            if (peak > BCM_VOTE_MASK)
                peak = BCM_VOTE_MASK;
            requests[i].peak = peak ? (unsigned)peak : 1;
        }
    }

    for (unsigned i = 0; i < ARRAY_SIZE(path); i++) {
        uint32_t current;
        int rc = transfer(p, requests[i].address, &current, false);
        if (rc)
            return rc;
        /* Keep the firmware's average vote and any larger peak or enable bits
         * from other consumers on this APPS voter. BCM reads return X/Y. */
        unsigned peak = current & BCM_VOTE_MASK;
        unsigned next = peak;
        if (path[i].enable_mask)
            next |= requests[i].peak;
        else if (peak < requests[i].peak)
            next = requests[i].peak;
        if (next == peak)
            continue;
        uint32_t average = current & (BCM_VOTE_MASK << BCM_AVG_SHIFT);
        uint32_t command = BCM_COMMIT | BCM_VALID | average | next;
        rc = transfer(p, requests[i].address, &command, true);
        if (rc)
            return rc;
        rc = transfer(p, requests[i].address, &current, false);
        if (rc)
            return rc;
        if ((current & (BCM_VOTE_MASK << BCM_AVG_SHIFT)) != average ||
            (current & BCM_VOTE_MASK) != next) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "RPMh interconnect %s vote was not applied (0x%x)\n",
                       path[i].name, current);
            return -EIO;
        }
    }
    klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 RPMh interconnect ready: Gen%u x%u, PCIe-DDR peak %u kB/s\n",
               speed, lanes, peak_kbps);
    return 0;
}

int surface_wcn_power_start(struct surface_wcn_power *p)
{
    if (p->ready) return 0;
    if (!p->rsc || !p->db || p->poisoned) return -ENODEV;
    uint32_t version, magic, config;
    int rc=rd(p->db,4,&magic);
    if (!rc && magic != 0x0c0330dbU) rc=-EPROTO;
    if (!rc) rc=rd(p->rsc,0,&version);
    if (!rc) rc=rd(p->rsc,0xc,&config);
    if (rc) return rc;
    unsigned major=(version>>16)&255U;
    if (major != 2 && major != 3) return -EOPNOTSUPP;
    if (((config>>12)&63U)<7 || ((config>>27)&31U)<1) return -EPROTO;
    p->layout=major>=3;
    struct wcn_power_resource xo,cx;
    rc=lookup(p,"xo.lvl",3,&xo);
    /* The Linux ARC clock and power-domain providers write their own vote.
     * VRM reads below are supported by the regulator driver's protocol. */
    uint32_t xo_on = 3;
    if (!rc) rc=transfer(p,xo.address,&xo_on,true);
    if (!rc) rc=lookup(p,"cx.lvl",3,&cx);
    unsigned corner=0,previous=0;
    if (!rc && (!cx.bytes || cx.bytes>64 || cx.bytes&1U)) rc=-EPROTO;
    if (!rc) {
        for (unsigned n=0;n<cx.bytes/2;n++) {
            unsigned level;
            rc=db16(p,cx.aux+n*2,&level);
            if (rc) break;
            if (n && !level) break;
            if (level<previous) {rc=-EPROTO;break;}
            if (level>=256) {corner=n;break;} /* DT PCIe nominal OPP */
            previous=level;
        }
        if (!rc && !corner) rc=-EOPNOTSUPP;
    }
    if (!rc) rc=transfer(p,cx.address,&corner,true);
    /* Supply parents before their LDO children. Never reduce firmware votes.
     * DT limits: S1F 700..1100, S5J 1256..1304, S4C 1856..2000 mV. */
    if (!rc) rc=regulator(p,"smpf1",1000,1100,6);
    if (!rc) rc=regulator(p,"smpj5",1256,1304,6);
    if (!rc) rc=regulator(p,"smpc4",1856,2000,6);
    if (!rc) rc=regulator(p,"ldoe3",1200,1200,7);
    if (!rc) rc=regulator(p,"ldoi3",880,920,7);
    if (!rc) rc=regulator(p,"ldob15",1800,1800,7);
    if (!rc) {p->ready=true;klog_event(KLOG_INFO, "SURFACE-WCN", "RPMh PHY supplies, CX nominal and XO ready\n");}
    return rc;
}
