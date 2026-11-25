/* SPDX-License-Identifier: GPL-2.0 */
/* Protocol simulator; no physical device or real wireless network is used. */
#include "wcn7850_regulatory.h"
#include "wcn7850_wire.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
static void put(void *p,unsigned n){memcpy(p,&n,4);}
static size_t packet(uint8_t *p,bool extended){
 put(p,extended?0x3a003:0x3a001);unsigned fixed=extended?sizeof(struct wcn_wmi_reg_chan_list_cc_ext_event):56;
 put(p+4,((extended?938U:609U)<<16)|fixed);uint8_t *f=p+8;put(f+12,1);f[8]='0';f[9]='0';put(f+36,40);put(f+44,160);put(f+48,1);put(f+52,2);
 if(extended)put(f+offsetof(struct wcn_wmi_reg_chan_list_cc_ext_event,num_6g_reg_rules_ap_lpi),1);
 unsigned count=extended?4:3,stride=extended?20:16;uint8_t *array=f+fixed;put(array,(18U<<16)|count*stride);array+=4;
 unsigned start[]={2402,5170,5250,5945},end[]={2482,5250,5330,7125};
 for(unsigned i=0;i<count;i++){uint8_t *r=array+i*stride;put(r,((extended?937U:608U)<<16)|(stride-4));put(r+4,start[i]|end[i]<<16);put(r+8,(i==3?320:80)|(20U<<16)|(6U<<24));put(r+12,i==2?10:0);}
 return 8+fixed+4+count*stride;
}
static void firmware_extensions(void)
{
    struct wcn_regulatory domain, before;
    struct wcn_channel channels[64];
    for (unsigned ext=0;ext<2;ext++) {
        uint8_t p[2048]={0};
        size_t base=packet(p,ext), n=base;
        uint8_t *rule=p+8+(ext?sizeof(struct wcn_wmi_reg_chan_list_cc_ext_event):56)+4;
        unsigned stride=ext?20:16;
        /* Advertised maximum exceeds an 80 MHz frequency interval. */
        put(rule+stride+8,160U|(21U<<16));
        put(p+8+44,40); /* cap each 5 GHz rule to the band maximum */
        if (ext) {
            put(p+n,18U<<16|8);put(p+n+4,1062U<<16|4);put(p+n+8,5180);n+=12;
        }
        put(p+n,18U<<16|16);
        put(p+n+4,1111U<<16|4);put(p+n+8,5200U|(9U<<16));
        put(p+n+12,1111U<<16|4);put(p+n+16,5825U|(4U<<16));n+=20;
        assert(!wcn_regulatory_parse(&domain,p,n) && domain.fcc_count==2);
        assert(wcn_regulatory_channels(&domain,channels,64)==21);
        assert(channels[13].frequency==5180 && channels[13].maximum_power==21);
        assert(channels[14].frequency==5200 && channels[14].maximum_power==9);
        assert(!channels[13].wide[WCN_80].center && channels[13].wide[WCN_40_PLUS].power==9);
        before=domain;
        assert(wcn_regulatory_parse(&domain,p,n-1)==-EPROTO);
        put(p+n-8,937U<<16|4); /* a second rules array cannot grant spectrum */
        assert(wcn_regulatory_parse(&domain,p,n)==-EPROTO && wcn_regulatory_equal(&domain,&before));
        put(p+base,18U<<16);
        put(p+base+4,18U<<16);
        assert(!wcn_regulatory_parse(&domain,p,base+(ext?8:4)) && !domain.fcc_count);
    }
    puts("PASS: both WMI channel-event ABIs accept supplemental arrays, bound bandwidth and FCC power, and reject malformed entries atomically");
}

static void extended_rule_tags(void)
{
    uint8_t p[512]={0};
    struct wcn_regulatory domain, expected;
    size_t bytes=packet(p,true);
    uint8_t *rules=p+12+sizeof(struct wcn_wmi_reg_chan_list_cc_ext_event);
    assert(!wcn_regulatory_parse(&expected,p,bytes));
    /* The two physical PHYs emit tag 608 with the full extended payload. */
    for (unsigned i=0;i<4;i++)
        put(rules+20*i,(608U<<16)|16);
    assert(!wcn_regulatory_parse(&domain,p,bytes) && wcn_regulatory_equal(&expected,&domain));
    put(rules,(608U<<16)|12);
    assert(wcn_regulatory_parse(&domain,p,bytes)==-EPROTO);
    put(rules,(609U<<16)|16);
    assert(wcn_regulatory_parse(&domain,p,bytes)==-EPROTO);
    bytes=packet(p,false);
    put(p+12+56,(937U<<16)|12);
    assert(wcn_regulatory_parse(&domain,p,bytes)==-EPROTO && wcn_regulatory_equal(&expected,&domain));
}

static void management_validation(void){
 uint8_t p[256]={0};struct wcn_ath12k_wmi_mgmt_rx_params h={.channel=36,.snr=55,.buf_len=44,.pdev_id=1};
 put(p,0x7001);put(p+4,(44U<<16)|sizeof(h));memcpy(p+8,&h,sizeof(h));
 unsigned at=8+sizeof(h);put(p+at,(17U<<16)|44);p[at+4]=0xd0;p[at+5]=0x40;
 unsigned bytes=at+4+44;struct wcn_management_frame frame={0};
 assert(!wcn_management_receive(p,bytes,&frame)&&frame.decrypted&&frame.length==44&&frame.frequency==5180&&frame.signal==-40);
 struct wcn_management_frame before=frame;
 for(unsigned n=0;n<bytes;n++){assert(wcn_management_receive(p,n,&frame)<0);assert(!memcmp(&frame,&before,sizeof(frame)));}
 const unsigned errors[]={1,8,16};for(unsigned n=0;n<3;n++){
  h.status=errors[n];memcpy(p+8,&h,sizeof(h));assert(wcn_management_receive(p,bytes,&frame)==-EBADMSG);
  assert(!memcmp(&frame,&before,sizeof(frame)));
 }
 h.status=0;memcpy(p+8,&h,sizeof(h));p[at+5]=0;
 assert(!wcn_management_receive(p,bytes,&frame)&&!frame.decrypted);
 puts("PASS: protected WMI management is marked HW-decrypted only after status validation; CRC/decrypt/MIC failures and truncated TLVs cannot publish frames");
}

static void wide_channels(void)
{
    struct wcn_channel channels[8];
    struct wcn_regulatory domain={
        .count=2,
        .rule={
            {.start=5170,.end=5250,.bandwidth=80,.power=24,.antenna=6},
            {.start=5210,.end=5250,.bandwidth=40,.power=16,.antenna=3,.flags=2|8},
        },
    };
    assert(wcn_regulatory_channels(&domain,channels,8)==4);
    const struct wcn_channel_span *span=&channels[0].wide[WCN_80];
    assert(channels[0].frequency==5180 && channels[0].wide[WCN_40_PLUS].center==5190);
    assert(!channels[1].wide[WCN_40_PLUS].center); /* 5200 pairs below, not across 40 MHz blocks. */
    assert(span->center==5210 && span->power==16 && span->antenna==3 && span->passive && span->dfs);
    domain.rule[1].flags|=1U<<7;
    assert(wcn_regulatory_channels(&domain,channels,8)==4);
    assert(!span->center && channels[0].wide[WCN_40_PLUS].center==5190);
    domain.rule[0].end=5210;
    domain.rule[0].bandwidth=40;
    domain.rule[1].flags=0;
    assert(wcn_regulatory_channels(&domain,channels,8)==4);
    assert(!span->center && channels[0].wide[WCN_40_PLUS].center==5190);
    puts("PASS: width policy requires one covering rule and respects secondary-channel limits, DFS and power");
}

static void client_rules(void)
{
    uint8_t p[1024]={0};
    size_t bytes=packet(p,true);
    uint8_t *fixed=p+8;
    uint8_t *array=fixed+sizeof(struct wcn_wmi_reg_chan_list_cc_ext_event);
#define PUT_FIELD(member,value) put(fixed+offsetof(struct wcn_wmi_reg_chan_list_cc_ext_event,member),value)
    PUT_FIELD(num_5g_reg_rules,3);
    PUT_FIELD(num_6g_reg_rules_ap_sp,2);
    PUT_FIELD(num_6g_reg_rules_ap_vlp,1);
    PUT_FIELD(num_6g_reg_rules_cl_lpi[0],1);
    PUT_FIELD(num_6g_reg_rules_cl_lpi[1],2);
    PUT_FIELD(num_6g_reg_rules_cl_sp[0],1);
    PUT_FIELD(num_6g_reg_rules_cl_sp[1],1);
    PUT_FIELD(num_6g_reg_rules_cl_vlp[0],1);
    PUT_FIELD(max_bw_6g_client_lpi[0],80);
    PUT_FIELD(max_bw_6g_client_sp[0],160);
    PUT_FIELD(max_bw_6g_client_vlp[0],40);
    enum { RULES=14, STRIDE=20 };
    put(array,(18U<<16)|RULES*STRIDE);
    for (unsigned i=3;i<RULES;i++) {
        uint8_t *rule=array+4+i*STRIDE;
        put(rule,(937U<<16)|16U);
        put(rule+4,5945U|(7125U<<16));
        put(rule+8,320U|((10U+i)<<16)|(6U<<24));
        put(rule+12,2);
        put(rule+16,4U|((uint32_t)(uint16_t)(-(int)i)<<16));
    }
    bytes+=(RULES-4)*STRIDE;
    struct wcn_regulatory domain;
    assert(!wcn_regulatory_parse(&domain,p,bytes) && domain.count==3);
    const struct wcn_6ghz_client_rules *lpi=&domain.client_6ghz[WCN_6GHZ_INDOOR_AP];
    const struct wcn_6ghz_client_rules *sp=&domain.client_6ghz[WCN_6GHZ_STANDARD_POWER_AP];
    const struct wcn_6ghz_client_rules *vlp=&domain.client_6ghz[WCN_6GHZ_VERY_LOW_POWER_AP];
    assert(lpi->count==1 && lpi->rule[0].power==18 && lpi->rule[0].bandwidth==80);
    assert(lpi->rule[0].psd && lpi->rule[0].psd_power==-8 && lpi->rule[0].flags==2);
    assert(sp->count==1 && sp->rule[0].power==21 && sp->rule[0].bandwidth==160);
    assert(vlp->count==1 && vlp->rule[0].power==23 && vlp->rule[0].bandwidth==40);
    struct wcn_channel channels[4];
    assert(wcn_regulatory_channels_6ghz(&domain,WCN_6GHZ_INDOOR_AP,5955,6015,channels,4)==4);
    assert(channels[0].psd && channels[0].psd_power==-8 && channels[0].regulatory_power==5);
    assert(channels[0].wide[WCN_80].center==5985 && channels[0].wide[WCN_80].power==11);
    assert(wcn_regulatory_channels_6ghz(&domain,WCN_6GHZ_INDOOR_AP,5975,6015,channels,4)==3);
    assert(!channels[0].wide[WCN_80].center && !channels[0].wide[WCN_40_MINUS].center);
    struct wcn_regulatory before=domain;
    assert(wcn_regulatory_equal(&before,&domain));
    put(array+4+8*STRIDE+16,4U|(0xf9U<<16));
    assert(!wcn_regulatory_parse(&domain,p,bytes) && lpi->rule[0].psd_power==-7);
    assert(!wcn_regulatory_equal(&before,&domain));
    before=domain;
    PUT_FIELD(num_6g_reg_rules_cl_lpi[0],6);
    assert(wcn_regulatory_parse(&domain,p,bytes)==-E2BIG && wcn_regulatory_equal(&before,&domain));
#undef PUT_FIELD
    puts("PASS: extended rules isolate default clients from AP/subordinate groups, preserve signed PSD, and detect changed domains");
}

static void scan_limits(void)
{
    uint8_t command[2040];
    struct wcn_channel channels[WCN_MAX_CHANNELS];
    uint16_t frequencies[WCN_MAX_CHANNELS];
    for (unsigned i=0;i<WCN_MAX_CHANNELS;i++) {
        frequencies[i]=5180+5*i;
        channels[i]=(struct wcn_channel){
            .frequency=frequencies[i],.center=frequencies[i],
            .maximum_power=17,.regulatory_power=20,.antenna=3,.dfs=true,
        };
    }
    assert(wcn_scan_channels(command,sizeof(command),1,channels,WCN_SCAN_CHANNELS_PER_COMMAND+1,false)==-EINVAL);
    for (unsigned offset=0;offset<WCN_MAX_CHANNELS;) {
        unsigned count=WCN_MAX_CHANNELS-offset;
        if (count>WCN_SCAN_CHANNELS_PER_COMMAND)
            count=WCN_SCAN_CHANNELS_PER_COMMAND;
        int bytes=wcn_scan_channels(command,sizeof(command),1,channels+offset,count,offset!=0);
        assert(bytes==(int)(24+count*sizeof(struct wcn_ath12k_wmi_channel_params)));
        uint32_t flags, num_chans;
        struct wcn_ath12k_wmi_channel_params first;
        memcpy(&num_chans,command+4+offsetof(struct wcn_wmi_scan_chan_list_cmd,num_scan_chans),4);
        memcpy(&flags,command+4+offsetof(struct wcn_wmi_scan_chan_list_cmd,flags),4);
        memcpy(&first,command+24,sizeof(first));
        assert(num_chans==count && flags==(offset!=0) && first.mhz==frequencies[offset]);
        assert(first.info==((1U<<7)|(1U<<10)) && first.reg_info_1==((34U<<8)|(40U<<16)));
        assert(first.reg_info_2==(6U|(40U<<8)));
        offset+=count;
    }
    struct wcn_scan_request scan={.frequencies=frequencies,.channels=WCN_MAX_CHANNELS};
    assert(wcn_scan_start(command,sizeof(command),&scan)>0);
    scan.channels++;
    assert(wcn_scan_start(command,sizeof(command),&scan)==-EINVAL);
    puts("PASS: WMI scan supports full-band lists, append batches, half-dB units and passive DFS channels");
}

static void transmit_power(void)
{
    uint8_t command[80];
    struct wcn_tpc_power limits={.lowest_frequency=5955,.level={7,11,12},.count=3};
    assert(wcn_vdev_tpc(command,sizeof(command),0,&limits)==64);
    uint32_t cmd[20];
    memcpy(cmd,command,64);
    assert(cmd[0]==0x502b && !cmd[3] && !cmd[4] && cmd[6]==((18U<<16)|36));
    assert(cmd[8]==5955 && cmd[9]==7);
    assert(cmd[11]==5965 && cmd[12]==11);
    assert(cmd[14]==5985 && cmd[15]==12);
    limits.psd=true;
    assert(wcn_vdev_tpc(command,sizeof(command),0,&limits)==-EINVAL);
    limits.count=4;
    limits.lowest_frequency=5935;
    assert(wcn_vdev_tpc(command,sizeof(command),0,&limits)==-EINVAL);
    puts("PASS: TPC EIRP levels use bandwidth centers and PSD levels require complete 20 MHz segments");
}

int main(void){
 management_validation();
 wide_channels();
 client_rules();
 scan_limits();
 firmware_extensions();
 extended_rule_tags();
 transmit_power();
 uint8_t p[2048]={0};struct wcn_regulatory r={0};struct wcn_channel c[64];
 for(unsigned ext=0;ext<2;ext++){memset(p,0,sizeof(p));size_t n=packet(p,ext);assert(!wcn_regulatory_parse(&r,p,n)&&r.count==3&&r.phy==0&&r.phys==1);int count=wcn_regulatory_channels(&r,c,64);assert(count==21&&c[0].frequency==2412&&c[12].frequency==2472&&c[13].frequency==5180&&c[20].frequency==5320);assert(c[17].passive&&c[17].dfs&&c[17].regulatory_power==20);
 struct wcn_regulatory before=r;for(size_t cut=0;cut<n;cut++){assert(wcn_regulatory_parse(&r,p,cut)<0);assert(!memcmp(&r,&before,sizeof(r)));}assert(wcn_regulatory_channels(&r,c,20)==-ENOSPC);
 }
 r.rule[1].flags=1;assert(wcn_regulatory_channels(&r,c,64)==17);
 puts("PASS: old/extended firmware domains produce the same permitted 2.4/5 GHz channels and preserve DFS/passive/power limits");
 puts("PASS: disabled channels and bandwidth boundaries enforced; truncated events cannot partially replace a domain");
 uint8_t command[2040];struct wcn_association a={.peer={2,0,0,0,0,1},.aid=12,.listen_interval=10,.mode=1,.rates={2,4,11,22,12,24,48},.rate_count=7,.protected=true,.qos=true};
 int n=wcn_peer_associate(command,sizeof(command),&a);assert(n>0);size_t left=n-4;uint8_t *cur=command+4;unsigned tlvs=0;while(left){unsigned header;memcpy(&header,cur,4);unsigned bytes=header&65535;assert(left>=4&&bytes<=left-4);left-=4+bytes;cur+=4+bytes;tlvs++;}assert(tlvs==8);
 printf("PASS: station association command includes complete legacy/HT/VHT/HE/MLO/EHT/partner TLV sequence (%d bytes)\n",n);
}
