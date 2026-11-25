/* SPDX-License-Identifier: BSD-3-Clause */
#include "wcn7850_regulatory.h"
#include "wcn7850_wire.h"
#include <endian.h>
#include <errno.h>
#include <string.h>
static uint32_t get32(const void *p) {uint32_t n;memcpy(&n,p,4);return le32toh(n);}

/* The header lists SP before LPI; the ARRAY_STRUCT orders its rule groups
 * LPI, SP, VLP, first for APs and then for clients. Each AP type has two
 * client groups on the wire (default, subordinate). */
static int client_rule_ranges(const uint8_t *fixed, struct wcn_regulatory *domain,
                              unsigned first[WCN_6GHZ_AP_TYPES], unsigned *total)
{
#define FIELD(member) offsetof(struct wcn_wmi_reg_chan_list_cc_ext_event, member)
    static const size_t ap_count[]={
        FIELD(num_6g_reg_rules_ap_lpi), FIELD(num_6g_reg_rules_ap_sp), FIELD(num_6g_reg_rules_ap_vlp),
    };
    static const size_t client_count[]={
        FIELD(num_6g_reg_rules_cl_lpi), FIELD(num_6g_reg_rules_cl_sp), FIELD(num_6g_reg_rules_cl_vlp),
    };
    static const size_t client_bandwidth[]={
        FIELD(max_bw_6g_client_lpi), FIELD(max_bw_6g_client_sp), FIELD(max_bw_6g_client_vlp),
    };
#undef FIELD
    for (unsigned i=0;i<WCN_6GHZ_AP_TYPES;i++) {
        unsigned count=get32(fixed+ap_count[i]);
        if (count>5)
            return -E2BIG;
        *total+=count;
    }
    for (unsigned i=0;i<WCN_6GHZ_AP_TYPES;i++) {
        unsigned count=get32(fixed+client_count[i]);
        unsigned subordinate=get32(fixed+client_count[i]+4);
        unsigned bandwidth=get32(fixed+client_bandwidth[i]);
        if (count>5 || subordinate>5)
            return -E2BIG;
        if (get32(fixed+client_count[i]+8) || get32(fixed+client_count[i]+12))
            return -EPROTO;

        first[i]=*total;
        domain->client_6ghz[i].count=count;
        domain->client_6ghz[i].maximum_bandwidth=count?bandwidth:0;
        *total+=count+subordinate;
    }
    return 0;
}

/* WMI appends channel priorities and per-frequency FCC power limits in
 * separate ARRAY_STRUCT TLVs after the ordinary rule array. Only the
 * primary table grants spectrum. Supplemental entries cannot add a channel. */
static int auxiliary_rules(struct wcn_regulatory *domain, const uint8_t *p,
                           size_t bytes, bool allow_priority, bool *saw_fcc)
{
    if (bytes % 8)
        return -EPROTO;
    if (!bytes)
        return 0;
    unsigned tag=get32(p)>>16;
    if (tag!=1111 && !(tag==1062 && allow_priority))
        return -EPROTO;
    if (tag==1111) {
        if (*saw_fcc || bytes/8>WCN_MAX_CHANNELS)
            return -EPROTO;
        *saw_fcc=true;
    }
    for (;bytes;p+=8,bytes-=8) {
        if (get32(p)!=((tag<<16)|4U))
            return -EPROTO;
        if (tag==1111) {
            unsigned info=get32(p+4);
            domain->fcc[domain->fcc_count].frequency=info&0xffff;
            domain->fcc[domain->fcc_count++].power=(info>>16)&0xff;
        }
    }
    return 0;
}

int wcn_regulatory_parse(struct wcn_regulatory *out,const void *packet,size_t bytes)
{
    if (!out || !packet || bytes<8 || bytes>4096) return -EINVAL;
    const uint8_t *p=packet;unsigned event=get32(p)&0xffffffU;
    bool extended=event==0x3a003;
    if (!extended && event!=0x3a001) return -ENOMSG;
    const uint8_t *fixed=NULL,*array=NULL;size_t array_bytes=0;
    size_t fixed_bytes=extended?sizeof(struct wcn_wmi_reg_chan_list_cc_ext_event):56;
    struct wcn_regulatory next={0};
    unsigned extras=0;
    bool saw_fcc=false;
    p+=4;bytes-=4;
    while (bytes) {
        if (bytes<4) return -EPROTO;
        unsigned header=get32(p),tag=header>>16,n=header&65535;
        if (n>bytes-4) return -EPROTO;
        if (tag==(extended?938U:609U)) {
            if (fixed || n<fixed_bytes) return -EPROTO;
            fixed=p+4;
        } else if (tag==18) {
            if (!fixed) return -EPROTO;
            if (!array) {
                array=p+4;array_bytes=n;
            } else {
                if (++extras>(extended?2U:1U)) return -EPROTO;
                int rc=auxiliary_rules(&next,p+4,n,extended && extras==1,&saw_fcc);
                if (rc) return rc;
            }
        }
        bytes-=4+n;p+=4+n;
    }
    if (!fixed || !array || get32(fixed)) return -EPROTO;
    unsigned n2=get32(fixed+48),n5=get32(fixed+52),total=n2+n5;
    if (n2>10 || n5>10) return -E2BIG;
    next.phy=get32(fixed+4);next.phys=get32(fixed+12);
    unsigned first[WCN_6GHZ_AP_TYPES]={0};
    if (extended) {
        int rc=client_rule_ranges(fixed,&next,first,&total);
        if (rc)
            return rc;
    }
    size_t stride=extended?20:16;
    if (!total || total*stride!=array_bytes) return -EPROTO;
    /* ath12k selects the pdev by phy_id. num_phy is informational. */
    if (next.phy>=4) return -EPROTO;
    next.country[0]=fixed[8];next.country[1]=fixed[9];
    for (unsigned i=0;i<total;i++) {
        const uint8_t *rule=array+i*stride;unsigned tag=get32(rule)>>16;
        /* WCN7850 build 0x1103006c also labels extended rules with the
         * original rule tag (608). The outer event selects the layout. */
        if ((tag!=608U && !(extended && tag==937U)) ||
            (get32(rule)&65535)!=stride-4)
            return -EPROTO;
        unsigned freq=get32(rule+4),power=get32(rule+8),flags=get32(rule+12);
        unsigned start=freq&65535,end=freq>>16,bw=power&65535;
        if (!start || start>=end) return -EPROTO;
        /* Firmware advertises a maximum. A narrower interval can still
         * authorize a 20 MHz channel without authorizing the wider span. */
        if (bw>end-start) bw=end-start;
        struct wcn_regulatory_rule parsed={
            .start=start,.end=end,.bandwidth=bw,.power=power>>16,.antenna=power>>24,.flags=flags,
        };
        if (i<n2+n5) {
            /* The firmware may repeat 6 GHz entries in the 5 GHz group. */
            if (start<5925) {
                unsigned band_max=get32(fixed+(i<n2?36:44));
                if (parsed.bandwidth>band_max) parsed.bandwidth=band_max;
                next.rule[next.count++]=parsed;
            }
            continue;
        }
        for (unsigned group=0;group<WCN_6GHZ_AP_TYPES;group++) {
            struct wcn_6ghz_client_rules *client=&next.client_6ghz[group];
            if (i<first[group] || i-first[group]>=client->count)
                continue;
            if (start<5925 || end>7125)
                return -EPROTO;
            if (parsed.bandwidth>client->maximum_bandwidth)
                parsed.bandwidth=client->maximum_bandwidth;
            uint32_t psd=get32(rule+16);
            parsed.psd=!!(psd&(1U<<2));
            if (parsed.psd)
                parsed.psd_power=(int8_t)(psd>>16);
            client->rule[i-first[group]]=parsed;
            break;
        }
    }
    *out=next;return 0;
}

static bool rules_equal(const struct wcn_regulatory_rule *a, const struct wcn_regulatory_rule *b,
                        unsigned count)
{
    for (unsigned i=0;i<count;i++)
        if (a[i].start!=b[i].start || a[i].end!=b[i].end || a[i].bandwidth!=b[i].bandwidth ||
            a[i].flags!=b[i].flags || a[i].power!=b[i].power || a[i].antenna!=b[i].antenna ||
            a[i].psd!=b[i].psd || a[i].psd_power!=b[i].psd_power)
            return false;
    return true;
}

bool wcn_regulatory_equal(const struct wcn_regulatory *a, const struct wcn_regulatory *b)
{
    if (a->phy!=b->phy || a->phys!=b->phys || a->count!=b->count ||
        memcmp(a->country,b->country,sizeof(a->country)) || !rules_equal(a->rule,b->rule,a->count))
        return false;
    if (a->fcc_count!=b->fcc_count)
        return false;
    for (unsigned i=0;i<a->fcc_count;i++)
        if (a->fcc[i].frequency!=b->fcc[i].frequency || a->fcc[i].power!=b->fcc[i].power)
            return false;
    for (unsigned i=0;i<WCN_6GHZ_AP_TYPES;i++) {
        const struct wcn_6ghz_client_rules *left=&a->client_6ghz[i], *right=&b->client_6ghz[i];
        if (left->count!=right->count || left->maximum_bandwidth!=right->maximum_bandwidth ||
            !rules_equal(left->rule,right->rule,left->count))
            return false;
    }
    return true;
}

static void limit_channel_power(const struct wcn_regulatory *domain,
                                struct wcn_channel *channels, unsigned count)
{
    for (unsigned i=0;i<count;i++) {
        struct wcn_channel *channel=&channels[i];
        for (unsigned j=0;j<domain->fcc_count;j++) {
            unsigned frequency=domain->fcc[j].frequency, power=domain->fcc[j].power;
            if (channel->frequency==frequency && channel->maximum_power>power)
                channel->maximum_power=channel->regulatory_power=power;
            for (unsigned k=0;k<sizeof(channel->wide)/sizeof(channel->wide[0]);k++) {
                struct wcn_channel_span *span=&channel->wide[k];
                unsigned half=k==WCN_80?40:20;
                if (span->center && frequency>span->center-half &&
                    frequency<span->center+half && span->power>power)
                    span->power=power;
            }
        }
    }
}

static int rule_power(const struct wcn_regulatory_rule *rule, unsigned width)
{
    int power=rule->power;
    if (rule->psd) {
        /* floor(10 * log10(width in MHz)) */
        int total=rule->psd_power+(width==80?19:width==40?16:13);
        if (power>total)
            power=total;
    }
    return power;
}

static struct wcn_channel_span wide_span(const struct wcn_regulatory_rule *rules, unsigned rule_count,
                                         const struct wcn_channel *channels, unsigned count,
                                         unsigned center, unsigned width)
{
    unsigned low=center-width/2, high=center+width/2;
    unsigned prohibited=1U|(1U<<4)|(1U<<6)|(1U<<11);
    if (width==80)
        prohibited|=1U<<7;
    bool covered=false;
    struct wcn_channel_span span={.center=center,.power=255,.antenna=255};
    for (unsigned i=0;i<rule_count;i++) {
        const struct wcn_regulatory_rule *rule=&rules[i];
        if (rule->start>=high || rule->end<=low)
            continue;
        if (rule->flags&prohibited)
            return (struct wcn_channel_span){0};
        if (rule->start<=low && rule->end>=high && rule->bandwidth>=width)
            covered=true;
        int power=rule_power(rule,width);
        if (power<0)
            return (struct wcn_channel_span){0};
        if (span.power>power)
            span.power=power;
        if (span.antenna>rule->antenna)
            span.antenna=rule->antenna;
        span.passive|=!!(rule->flags&2U);
        span.dfs|=!!(rule->flags&8U);
    }
    if (!covered)
        return (struct wcn_channel_span){0};
    for (unsigned frequency=low+10;frequency<high;frequency+=20) {
        unsigned i=0;
        while (i<count && channels[i].frequency!=frequency)
            i++;
        if (i==count)
            return (struct wcn_channel_span){0};
    }
    return span;
}

static void wide_channels(const struct wcn_regulatory *reg, struct wcn_channel *channels, unsigned count)
{
    static const uint16_t centers5[]={5210,5290,5530,5610,5690,5775,5855};
    for (unsigned i=0;i<count;i++) {
        unsigned primary=channels[i].frequency;
        if (primary<2484) {
            channels[i].wide[WCN_40_MINUS]=wide_span(reg->rule,reg->count,channels,count,primary-10,40);
            channels[i].wide[WCN_40_PLUS]=wide_span(reg->rule,reg->count,channels,count,primary+10,40);
            continue;
        }
        for (unsigned j=0;j<sizeof(centers5)/sizeof(*centers5);j++) {
            unsigned center=centers5[j];
            unsigned delta=primary>center?primary-center:center-primary;
            if (delta!=10 && delta!=30)
                continue;
            unsigned center40=primary<center?center-20:center+20;
            unsigned index=center40>primary?WCN_40_PLUS:WCN_40_MINUS;
            channels[i].wide[index]=wide_span(reg->rule,reg->count,channels,count,center40,40);
            channels[i].wide[WCN_80]=wide_span(reg->rule,reg->count,channels,count,center,80);
            break;
        }
    }
}

int wcn_regulatory_channels(const struct wcn_regulatory *reg,struct wcn_channel *out,size_t capacity)
{
    if (!reg || !out || reg->count>20 || reg->fcc_count>WCN_MAX_CHANNELS) return -EINVAL;
    const uint16_t frequencies[]={2412,2417,2422,2427,2432,2437,2442,2447,2452,2457,2462,2467,2472,2484,
        5180,5200,5220,5240,5260,5280,5300,5320,5500,5520,5540,5560,5580,5600,5620,5640,5660,5680,5700,5720,
        5745,5765,5785,5805,5825,5845,5865,5885};
    struct wcn_channel channels[sizeof(frequencies)/sizeof(*frequencies)];unsigned count=0;
    for (unsigned i=0;i<sizeof(frequencies)/sizeof(*frequencies);i++) {
        unsigned frequency=frequencies[i],flags=0,power=255,antenna=255;bool matched=false;
        for (unsigned j=0;j<reg->count;j++) {
            if (reg->rule[j].start>frequency-10 || reg->rule[j].end<frequency+10 || reg->rule[j].bandwidth<20) continue;
            matched=true;flags|=reg->rule[j].flags;
            if (reg->rule[j].power<power) power=reg->rule[j].power;
            if (reg->rule[j].antenna<antenna) antenna=reg->rule[j].antenna;
        }
        if (!matched || (flags&(1U|(1U<<11))) || (frequency>5000 && (flags&(1U<<6)))) continue;
        channels[count++]=(struct wcn_channel){.frequency=frequency,.center=frequency,
            .mode=frequency>5000?0:flags&(1U<<6)?2:1,.maximum_power=power,.regulatory_power=power,
            .antenna=antenna,.passive=!!(flags&2U),.dfs=!!(flags&8U)};
    }
    if (capacity<count) return -ENOSPC;
    wide_channels(reg,channels,count);
    limit_channel_power(reg,channels,count);
    memcpy(out,channels,count*sizeof(*out));return count;
}

int wcn_regulatory_channels_6ghz(const struct wcn_regulatory *reg, enum wcn_6ghz_ap_type type,
                                 unsigned minimum, unsigned maximum, struct wcn_channel *out,
                                 size_t capacity)
{
    if (!reg || !out || reg->fcc_count>WCN_MAX_CHANNELS || (unsigned)type>=WCN_6GHZ_AP_TYPES)
        return -EINVAL;
    const struct wcn_6ghz_client_rules *client=&reg->client_6ghz[type];
    if (client->count>sizeof(client->rule)/sizeof(client->rule[0]))
        return -EINVAL;
    struct wcn_channel channels[60];
    unsigned count=0;
    for (unsigned frequency=5935;frequency<=7115;frequency+=20) {
        if (frequency<minimum || frequency>maximum)
            continue;
        bool covered=false, psd=false;
        unsigned antenna=255, flags=0;
        int power=255, psd_power=127;
        for (unsigned j=0;j<client->count;j++) {
            const struct wcn_regulatory_rule *rule=&client->rule[j];
            if (rule->start>=frequency+10 || rule->end<=frequency-10)
                continue;
            covered|=rule->start<=frequency-10 && rule->end>=frequency+10 && rule->bandwidth>=20;
            flags|=rule->flags;
            int limit=rule_power(rule,20);
            if (power>limit)
                power=limit;
            if (antenna>rule->antenna)
                antenna=rule->antenna;
            if (rule->psd) {
                psd=true;
                if (psd_power>rule->psd_power)
                    psd_power=rule->psd_power;
            }
        }
        if (!covered || power<0 || (flags&(1U|(1U<<3)|(1U<<6)|(1U<<11))))
            continue;
        channels[count++]=(struct wcn_channel){
            .frequency=frequency,.center=frequency,.maximum_power=power,.regulatory_power=power,
            .antenna=antenna,.passive=true,.he=true,.psd=psd,.psd_power=psd?psd_power:0,
        };
    }
    if (capacity<count)
        return -ENOSPC;
    for (unsigned i=0;i<count;i++) {
        unsigned frequency=channels[i].frequency;
        if (frequency==5935) /* the exceptional channel 2 is 20 MHz only */
            continue;
        unsigned center40=5965+((frequency-5955)/40)*40;
        unsigned center80=5985+((frequency-5955)/80)*80;
        unsigned direction=center40>frequency?WCN_40_PLUS:WCN_40_MINUS;
        channels[i].wide[direction]=wide_span(client->rule,client->count,channels,count,center40,40);
        channels[i].wide[WCN_80]=wide_span(client->rule,client->count,channels,count,center80,80);
    }
    limit_channel_power(reg,channels,count);
    memcpy(out,channels,count*sizeof(*out));
    return count;
}
