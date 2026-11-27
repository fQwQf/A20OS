/* SPDX-License-Identifier: Apache-2.0 */
/* One owner for shared GCC vote words and GPLL0 status. Consumers share bits
 * through a native protocol instead of overlapping MMIO mappings. */
#include "core/errno.h"
#include "core/sync.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "surface_clocks.h"
#define CLOCK_PROTOCOL 0x53555246434c4b01ULL
static const unsigned offsets[]={0,8,0x10,0x20,0x28,0x30};
static const uint32_t masks[]={1U<<22,0x7fU|(7U<<20),0x87U|(1U<<27),
                              (1U<<6)|(1U<<7)|(1U<<12),1U<<22,1U};
static resource_t resources[]={
    {RES_MMIO,0x00152000,0x00152033,0,"Shared GCC vote registers"},
    {RES_MMIO,0x00100000,0x0010001b,0,"Shared GPLL0 status"},
};
platform_device_t surface_clocks={.dev={.name="surface-clocks",
    .software_id="a20,romulus13-gcc",.res=resources,.res_count=ARRAY_SIZE(resources)}};
struct clock_state {
    volatile uint8_t *votes,*pll;
    mutex_t lock;
    uint32_t initial[SURFACE_CLOCK_REGISTERS];
    uint16_t users[SURFACE_CLOCK_REGISTERS][32];
};
struct clock_ops {
    int (*read)(struct device *,unsigned,uint32_t *);
    int (*vote)(struct device *,struct surface_clock_client *,unsigned,uint32_t,bool);
};
static int index_of(unsigned off){for(unsigned n=0;n<ARRAY_SIZE(offsets);n++)if(offsets[n]==off)return n;return -1;}
static int clock_read(struct device *dev,unsigned off,uint32_t *out)
{
    struct clock_state *s=dev->drv_priv;
    if(!s || !out)return -EINVAL;
    int n=index_of(off);
    if(n<0 && off!=SURFACE_CLOCK_PLL && off!=SURFACE_CLOCK_PLL+0x10 &&
       off!=SURFACE_CLOCK_PLL+0x14 && off!=SURFACE_CLOCK_PLL+0x18)return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t v=readl(n>=0?s->votes+off:s->pll+off-SURFACE_CLOCK_PLL);
    mutex_unlock(&s->lock);
    if(v==~0U)return -EIO;
    *out=v;return 0;
}
static int clock_vote(struct device *dev,struct surface_clock_client *client,unsigned off,uint32_t mask,bool enable)
{
    struct clock_state *s=dev->drv_priv;int n=index_of(off);
    if(!s || !client || n<0 || !mask || (mask&~masks[n]))return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t changed=enable?mask&~client->votes[n]:mask&client->votes[n];
    int rc=0;uint32_t current=readl(s->votes+off),clear=0;
    if(current==~0U){rc=-EIO;goto done;}
    for(unsigned b=0;b<32;b++)if(changed&(1U<<b)) {
        if(enable && s->users[n][b]==65535){rc=-EOVERFLOW;goto done;}
        if(!enable && !s->users[n][b]){rc=-EIO;goto done;}
        if(!enable && s->users[n][b]==1 && !(s->initial[n]&(1U<<b)))clear|=1U<<b;
    }
    /* Retain newly acquired votes even if a posted write cannot be confirmed;
     * the consumer then owns the cleanup retry. Releases commit after readback. */
    if(enable) {
        for(unsigned b=0;b<32;b++)if(changed&(1U<<b))s->users[n][b]++;
        client->votes[n]|=changed;
    }
    uint32_t wanted=enable?current|mask:current&~clear;
    writel(wanted,s->votes+off);
    uint32_t actual=readl(s->votes+off);
    uint32_t check=enable?mask:clear;
    if(actual==~0U || ((actual^wanted)&check)){rc=-EIO;goto done;}
    if(!enable) {
        for(unsigned b=0;b<32;b++)if(changed&(1U<<b))s->users[n][b]--;
        client->votes[n]&=~changed;
    }
done:
    mutex_unlock(&s->lock);return rc;
}
static const struct clock_ops operations={.read=clock_read,.vote=clock_vote};
static const struct driver_protocol_requirement required={.id=CLOCK_PROTOCOL,.version=1,.ops_size=sizeof(operations),.capabilities=1};
int surface_clock_get(struct device *consumer,struct surface_clock_client *client)
{
    if(!consumer || !client || client->endpoint)return -EINVAL;
    int rc=device_add_dependency(consumer,&surface_clocks.dev);
    if(rc)return rc;
    driver_endpoint_t *endpoint=device_endpoint_get(&surface_clocks.dev);
    if(!endpoint)return -EPROBE_DEFER;
    struct driver_protocol_access access;
    rc=driver_protocol_begin(endpoint,&required,&access);
    if(!rc)driver_protocol_end(&access);
    if(rc){driver_endpoint_put(endpoint);return rc==-ENODEV?-EPROBE_DEFER:rc;}
    client->endpoint=endpoint;return 0;
}
int surface_clock_read(struct surface_clock_client *client,unsigned off,uint32_t *out)
{
    if(!client || !client->endpoint)return -ENODEV;
    struct driver_protocol_access access;
    int rc=driver_protocol_begin(client->endpoint,&required,&access);
    if(!rc){rc=((const struct clock_ops*)access.ops)->read(access.device,off,out);driver_protocol_end(&access);}
    return rc;
}
int surface_clock_vote(struct surface_clock_client *client,unsigned off,uint32_t mask,bool enable)
{
    if(!client || !client->endpoint)return -ENODEV;
    struct driver_protocol_access access;
    int rc=driver_protocol_begin(client->endpoint,&required,&access);
    if(!rc){rc=((const struct clock_ops*)access.ops)->vote(access.device,client,off,mask,enable);driver_protocol_end(&access);}
    return rc;
}
int surface_clock_clear(struct surface_clock_client *client)
{
    if(!client || !client->endpoint)return 0;
    for(unsigned n=0;n<ARRAY_SIZE(offsets);n++)if(client->votes[n]) {
        int rc=surface_clock_vote(client,offsets[n],client->votes[n],false);
        if(rc)return rc;
    }
    return 0;
}
int surface_clock_put(struct surface_clock_client *client)
{
    int rc=surface_clock_clear(client);
    if(!rc && client && client->endpoint){driver_endpoint_put(client->endpoint);client->endpoint=NULL;}
    return rc;
}
static void release(void *context){kfree(context);}
static int probe(device_t *dev)
{
    int rc=device_probe_use_remove(dev);if(rc)return rc;
    struct clock_state *s=kcalloc(1,sizeof(*s));if(!s)return -ENOMEM;
    mutex_init(&s->lock);dev->drv_priv=s;
    rc=device_add_resource_action(dev,release,s);
    if(rc){dev->drv_priv=NULL;kfree(s);return rc;}
    s->votes=device_map_mmio(dev,0);s->pll=device_map_mmio(dev,1);
    if(!s->votes || !s->pll)return -ENXIO;
    for(unsigned n=0;n<ARRAY_SIZE(offsets);n++) {
        s->initial[n]=readl(s->votes+offsets[n]);
        if(s->initial[n]==~0U)return -ENODEV;
    }
    const struct driver_protocol_descriptor descriptor={
        .info={.id=CLOCK_PROTOCOL,.version=1,.ops_size=sizeof(operations),.capabilities=1},.ops=&operations};
    return device_add_protocol(dev,&descriptor);
}
static int remove_device(device_t *dev)
{
    struct clock_state *s=dev->drv_priv;if(!s)return 0;
    for(unsigned n=0;n<ARRAY_SIZE(offsets);n++)for(unsigned b=0;b<32;b++)if(s->users[n][b])return -EBUSY;
    dev->drv_priv=NULL;return 0;
}
static const firmware_device_id_t ids[]={{.id="a20,romulus13-gcc"},{0}};
static driver_t driver={.name="surface-clocks",.bus=&platform_bus,.firmware_ids=ids,.probe=probe,.remove=remove_device};
DRIVER_REGISTER(driver);
