/* SPDX-License-Identifier: GPL-2.0 */
/* WCN7850 ieee80211_ops for Legion's unchanged station/crypto library.
 * PCIe, DMA ownership and RX peer queues stay in the kernel broker. */
#include "rtw89_net80211.h"
#include "rtw89_crypto.h"
#include "wcn7850_station.h"
#include "wcn7850_frame.h"
#include "wcn7850_regulatory.h"
#include <endian.h>
#include <errno.h>

#define NETWORKS 128U
#define TX_SLOTS 512U
enum wcn_bss_security {
    WCN_BSS_UNSUPPORTED = BIT(0),
    WCN_BSS_PSK = BIT(1),
    WCN_BSS_SAE = BIT(2),
    WCN_BSS_8021X = BIT(3),
    WCN_BSS_PMF_REQUIRED = BIT(4),
};
static struct {
    struct ieee80211_hw *hw;
    struct ieee80211_vif *vif;
    struct wcn_transport *transport;
    struct a20_wcn_info info;
    struct wcn_channel limits[WCN_MAX_CHANNELS];
    unsigned channels;
    struct ieee80211_channel channel[WCN_MAX_CHANNELS];
    struct ieee80211_supported_band band[NL80211_BAND_6GHZ+1];
    struct ieee80211_sband_iftype_data he_iftype[NL80211_BAND_6GHZ+1];
    struct ieee80211_rate rate[12];
    struct wcn_wmm wmm[4];
    struct {struct wcn_network n;uint16_t capability,interval,ies_length;uint8_t ies[1024];unsigned long seen;} bss[NETWORKS];
    unsigned bss_count;
    spinlock_t lock;
    struct sk_buff_head queued;
    struct delayed_work tx_work;
    struct {struct sk_buff *skb;uint32_t id;} pending[TX_SLOTS];
    unsigned serial,epoch,peer_generation;
    struct a20_wcn_peer peer;
    struct wcn_rx_aggregate rx_aggregate[A20_WCN_RX_RING_COUNT];
    uint16_t frequency,scan_id;
    _Atomic int error;
    int scan_error;
    _Atomic bool constructed,up;
    bool started,scanning,peer_valid,protected,target_vht,target_he;
    uint8_t channel_mode, channel_width;
    int ap_eirp[3], ap_psd;
    bool ap_has_psd;
    unsigned power_reduction;
    uint8_t pairwise_key[16];
    bool pairwise_key_valid;
    struct {unsigned kind,event,tag,key;bool armed,done;int status;} wait;
    void (*changed)(void *);
    void *context;
} radio;
static enum nl80211_band channel_band(unsigned frequency)
{
    if (wcn_frequency_is_6ghz(frequency))
        return NL80211_BAND_6GHZ;
    return frequency>=5000?NL80211_BAND_5GHZ:NL80211_BAND_2GHZ;
}
static uint32_t get32(const void *v) {uint32_t n;memcpy(&n,v,4);return le32toh(n);}
static const uint8_t *tlv(const void *packet,size_t length,unsigned tag,size_t minimum)
{
    if (length<4) return NULL;
    const uint8_t *p=(const uint8_t *)packet+4;length-=4;
    while (length>=4) {
        unsigned h=get32(p),n=h&65535;
        if(n>length-4)return NULL;
        if(h>>16==tag)return n>=minimum?p+4:NULL;
        p+=4+n;length-=4+n;
    }
    return NULL;
}
static void changed(void) {if(radio.changed)radio.changed(radio.context);}
static int command(const uint8_t *p,int n)
{
    if(n<0)return n;
    int rc=wcn_transport_command(radio.transport,p,n);
    if (rc && n>=4)
        IOLog("[WIFI] WMI command=0x%x bytes=%d transport rc=%d\n",get32(p)&0xffffffU,n,rc);
    return rc;
}
static int arm(unsigned kind,unsigned event,unsigned tag,unsigned key)
{
    spin_lock(&radio.lock);
    int rc=radio.wait.armed?-EBUSY:0;
    if(!rc)radio.wait=(typeof(radio.wait)){.kind=kind,.event=event,.tag=tag,.key=key,.armed=true};
    spin_unlock(&radio.lock);return rc;
}
static int finish_wait(int submitted)
{
    unsigned long until=jiffies+5*HZ;int rc=submitted;
    for (;;) {
        spin_lock(&radio.lock);bool done=radio.wait.done;int status=radio.wait.status;
        spin_unlock(&radio.lock);
        if(rc || done){if(!rc)rc=status;break;}
        rc=wcn_transport_error(radio.transport);
        if(rc)break;
        if(time_after_eq(jiffies,until)){rc=-ETIMEDOUT;break;}
        IOSleep(1);
    }
    spin_lock(&radio.lock);radio.wait.armed=false;spin_unlock(&radio.lock);
    return rc;
}
static int firmware(const uint8_t *p,int n,unsigned event,unsigned tag,unsigned key)
{
    if(n<0)return n;
    int rc=arm(A20_WCN_WMI_EVENT,event,tag,key);
    return rc?rc:finish_wait(command(p,n));
}
static void failure(int error)
{
    if(!error)return;
    spin_lock(&radio.lock);if(!radio.error)radio.error=error;spin_unlock(&radio.lock);
    if(radio.up)rtw89_mlme_connection_lost();
    changed();
}
static void tx_done(struct sk_buff *skb,bool acked)
{
    struct ieee80211_tx_info *info=IEEE80211_SKB_CB(skb);
    ieee80211_tx_info_clear_status(info);
    info->flags&=~IEEE80211_TX_STAT_ACK;
    if(acked)info->flags|=IEEE80211_TX_STAT_ACK;
    ieee80211_tx_status_irqsafe(radio.hw,skb);
}
static void completion(unsigned id,bool acked)
{
    struct sk_buff *skb=NULL;
    spin_lock(&radio.lock);
    for(unsigned i=0;i<TX_SLOTS;i++)if(radio.pending[i].id==id&&radio.pending[i].skb) {
        skb=radio.pending[i].skb;radio.pending[i].skb=NULL;radio.pending[i].id=0;break;
    }
    spin_unlock(&radio.lock);
    if(skb)tx_done(skb,acked);
}
static int management_offload(uint8_t *frame,size_t bytes)
{
    if(!(frame[1]&0x40U))return 0;
    /* Legion protects robust management in software. WCN's WMI path instead
     * expects a plaintext body with the generated IV and MIC tailroom, then
     * encrypts it using the installed peer key (ath12k_mac_mgmt_tx_wmi()). */
    if(bytes<24+8+8 || (frame[4]&1U) || frame[27]!=0x20 || frame[26])return -EPROTO;
    uint8_t key[16];spin_lock(&radio.lock);bool valid=radio.pairwise_key_valid;
    memcpy(key,radio.pairwise_key,sizeof(key));spin_unlock(&radio.lock);
    const uint8_t *iv=frame+24;
    uint64_t pn=iv[0]|(uint64_t)iv[1]<<8|(uint64_t)iv[4]<<16|
                (uint64_t)iv[5]<<24|(uint64_t)iv[6]<<32|(uint64_t)iv[7]<<40;
    bool verified=valid&&pn&&rtw89_ccmp_decrypt(key,frame,24,pn,frame+32,bytes-40,frame+bytes-8);
    memset(key,0,sizeof(key));
    if(!verified)return -EBADMSG;
    memset(frame+bytes-8,0,8);
    return 0;
}
static void transmit_work(struct work_struct *work)
{
    (void)work;
    for(unsigned budget=0;budget<32;budget++) {
        struct sk_buff *skb=skb_dequeue(&radio.queued);if(!skb)return;
        unsigned slot;
        spin_lock(&radio.lock);
        bool stale=(uintptr_t)IEEE80211_SKB_CB(skb)->driver_data[0]!=radio.epoch;
        for(slot=0;slot<TX_SLOTS&&radio.pending[slot].skb;slot++);
        struct a20_wcn_peer peer=radio.peer;bool peer_valid=radio.peer_valid;
        unsigned frequency=radio.frequency;
        if(stale||radio.error||radio.serial>=0x7ffffffeU){spin_unlock(&radio.lock);tx_done(skb,false);continue;}
        if(slot==TX_SLOTS){spin_unlock(&radio.lock);skb_queue_head(&radio.queued,skb);break;}
        unsigned id=++radio.serial<<1;
        radio.pending[slot].id=id;radio.pending[slot].skb=skb;
        spin_unlock(&radio.lock);
        uint8_t packet[sizeof(struct a20_wcn_tx)+2304];
        struct a20_wcn_tx *request=(void *)packet;memset(request,0,sizeof(*request));
        bool management=ieee80211_is_mgmt(((struct ieee80211_hdr *)skb->data)->frame_control);
        int length;
        if(management) {
            length=skb->len<=2304?(int)skb->len:-EMSGSIZE;
            if(length>0) {
                memcpy(request->frame,skb->data,length);
                int rc=management_offload(request->frame,length);
                if(rc)length=rc;
            }
            request->flags=A20_WCN_TX_MANAGEMENT;
        } else {
            length=wcn_frame_transmit(request->frame,2304,skb->data,skb->len);
            request->ast=peer.ast_index;
            request->hash=le16toh(peer.ast_hash)&15U;
            request->tid=skb->priority&15U;
            if(!peer_valid||!(peer.flags&A20_WCN_PEER_AST_VALID))length=-ENOLINK;
        }
        request->pdev=WCN_STATION_PDEV_ID;request->frequency=htole16(frequency);
        int rc=length<0?length:wcn_transport_transmit(radio.transport,id,request,sizeof(*request)+length);
        if(rc) {
            spin_lock(&radio.lock);radio.pending[slot].id=0;radio.pending[slot].skb=NULL;spin_unlock(&radio.lock);
            if(rc==-EAGAIN){skb_queue_head(&radio.queued,skb);break;}
            tx_done(skb,false);
        }
    }
    if(!skb_queue_empty(&radio.queued))schedule_delayed_work(&radio.tx_work,msecs_to_jiffies(2));
}
static void tx(struct ieee80211_hw *hw,struct ieee80211_tx_control *control,struct sk_buff *skb)
{
    (void)hw;(void)control;
    if(skb->len<24||skb->len>2304||skb_queue_len(&radio.queued)>=512){tx_done(skb,false);return;}
    spin_lock(&radio.lock);IEEE80211_SKB_CB(skb)->driver_data[0]=(void *)(uintptr_t)radio.epoch;spin_unlock(&radio.lock);
    skb_queue_tail(&radio.queued,skb);schedule_delayed_work(&radio.tx_work,0);
}
static void wake(struct ieee80211_hw *hw,struct ieee80211_txq *q)
{
    struct sk_buff *skb;
    while((skb=ieee80211_tx_dequeue(hw,q))) {struct ieee80211_tx_control control={.sta=q->sta};tx(hw,&control,skb);}
}
static int start(struct ieee80211_hw *hw) {(void)hw;return radio.error;}
static void stop(struct ieee80211_hw *hw,bool suspend) {(void)hw;(void)suspend;}
static int add_interface(struct ieee80211_hw *hw,struct ieee80211_vif *vif)
{
    (void)hw;uint8_t p[256];int rc=command(p,wcn_vdev_create(p,sizeof(p),0,WCN_STATION_PDEV_ID,vif->addr,1));
    const unsigned parameters[]={48,91,34,1};const uint32_t values[]={1,1,1,0xffffffffU};
    IOLog("[WIFI] WMI VDEV_CREATE vdev=0 pdev=%u submit=%d\n",WCN_STATION_PDEV_ID,rc);
    for (unsigned i=0;i<4&&!rc;i++) {
        rc=command(p,wcn_vdev_parameter(p,sizeof(p),0,parameters[i],values[i]));
        IOLog("[WIFI] WMI VDEV_SET_PARAM id=%u value=0x%x submit=%d\n",parameters[i],values[i],rc);
    }
    return rc;
}
static void remove_interface(struct ieee80211_hw *hw,struct ieee80211_vif *vif)
{
    (void)hw;(void)vif;uint8_t p[32];int n=wcn_vdev_delete(p,sizeof(p),0);
    failure(firmware(p,n,0x5006,450,0));
}
static int config(struct ieee80211_hw *hw,int radio_index,u32 flags) {(void)hw;(void)radio_index;(void)flags;return 0;}
static void filter(struct ieee80211_hw *hw,unsigned changed,unsigned *total,u64 multicast)
{(void)hw;(void)changed;(void)multicast;*total=0;}
static int add_channel(struct ieee80211_hw *hw,struct ieee80211_chanctx_conf *ctx)
{
    (void)hw;
    switch (ctx->def.width) {
    case NL80211_CHAN_WIDTH_20_NOHT: case NL80211_CHAN_WIDTH_20:
    case NL80211_CHAN_WIDTH_40: case NL80211_CHAN_WIDTH_80:
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}
static void remove_channel(struct ieee80211_hw *hw,struct ieee80211_chanctx_conf *ctx) {(void)hw;(void)ctx;}
static int set_6ghz_tpc(const struct wcn_channel *channel,unsigned width)
{
    unsigned count=width==NL80211_CHAN_WIDTH_80?3:width==NL80211_CHAN_WIDTH_40?2:1;
    unsigned segments=1U<<(count-1);
    unsigned lowest=channel->center-10*(segments-1);
    unsigned highest=lowest+20*(segments-1);
    int local=channel->regulatory_power, psd=radio.ap_psd;
    bool use_psd=radio.ap_has_psd;
    for (unsigned i=0;i<radio.channels;i++) {
        const struct wcn_channel *part=&radio.limits[i];
        if (part->frequency<lowest || part->frequency>highest)
            continue;
        if (local>part->regulatory_power)
            local=part->regulatory_power;
        if (part->psd) {
            use_psd=true;
            int limit=(int)part->psd_power-(int)radio.power_reduction;
            if (psd>limit)
                psd=limit;
        }
    }
    local-=(int)radio.power_reduction;
    struct wcn_tpc_power power={
        .lowest_frequency=lowest,.count=count,.ap_power_type=WCN_6GHZ_INDOOR_AP,
    };
    for (unsigned i=0;i<count;i++) {
        int eirp=local<radio.ap_eirp[i]?local:radio.ap_eirp[i];
        if (eirp<INT8_MIN)
            return -ERANGE;
        power.level[i]=eirp>INT8_MAX?INT8_MAX:eirp;
    }
    if (use_psd) {
        if (psd<INT8_MIN)
            return -ERANGE;
        /* Apply the lowest cap to all 20 MHz segments. The firmware enforces
         * PSD for narrower OFDMA allocations and the separate total EIRP. */
        power.psd=true;
        power.count=segments;
        power.eirp=power.level[0];
        for (unsigned i=1;i<count;i++)
            if (power.eirp>power.level[i])
                power.eirp=power.level[i];
        for (unsigned i=0;i<segments;i++)
            power.level[i]=psd;
    }
    uint8_t p[80];
    return command(p,wcn_vdev_tpc(p,sizeof(p),0,&power));
}

static int assign_channel(struct ieee80211_hw *hw,struct ieee80211_vif *vif,struct ieee80211_bss_conf *bss,struct ieee80211_chanctx_conf *ctx)
{
    (void)hw;(void)vif;(void)bss;
    unsigned i;for(i=0;i<radio.channels;i++)if(radio.limits[i].frequency==ctx->def.chan->center_freq)break;
    if(i==radio.channels)return -EINVAL;
    struct wcn_channel channel=radio.limits[i];
    bool band6=channel_band(channel.frequency)==NL80211_BAND_6GHZ;
    bool band5=channel.frequency>=5000;
    bool vht=band5 && radio.target_vht;
    bool he=radio.target_he;
    unsigned width=ctx->def.width;
    if (width==NL80211_CHAN_WIDTH_40 || width==NL80211_CHAN_WIDTH_80) {
        unsigned center=ctx->def.center_freq1;
        unsigned index=width==NL80211_CHAN_WIDTH_80?WCN_80:center>channel.frequency?WCN_40_PLUS:WCN_40_MINUS;
        const struct wcn_channel_span *span=&channel.wide[index];
        if (!span->center || span->center!=center || (index==WCN_80 && !(vht||band6)))
            return -EINVAL;
        channel.center=span->center;
        channel.maximum_power=channel.regulatory_power=span->power;
        channel.antenna=span->antenna;
        channel.passive=span->passive;
        channel.dfs=span->dfs;
        channel.ht=true;
        channel.vht=vht;
        channel.mode=index==WCN_80?WCN_MODE_VHT80:vht?WCN_MODE_VHT40:
                     band5?WCN_MODE_11NA_HT40:WCN_MODE_11NG_HT40;
    } else if (width==NL80211_CHAN_WIDTH_20) {
        channel.ht=true;
        channel.vht=vht;
        channel.mode=vht?WCN_MODE_VHT20:band5?WCN_MODE_11NA_HT20:WCN_MODE_11NG_HT20;
    }
    if (he && channel.ht) {
        channel.he=true;
        if (band5)
            channel.mode=width==NL80211_CHAN_WIDTH_80?WCN_MODE_HE80:
                         width==NL80211_CHAN_WIDTH_40?WCN_MODE_HE40:WCN_MODE_HE20;
        else
            channel.mode=width==NL80211_CHAN_WIDTH_40?WCN_MODE_HE40_2G:WCN_MODE_HE20_2G;
    }
    if (band6) {
        if (!he || width==NL80211_CHAN_WIDTH_20_NOHT)
            return -EOPNOTSUPP;
        channel.ht=channel.vht=false;
        channel.he=true;
        channel.passive=false; /* VDEV start follows reception of an eligible AP beacon. */
        channel.mode=width==NL80211_CHAN_WIDTH_80?WCN_MODE_HE80:
                     width==NL80211_CHAN_WIDTH_40?WCN_MODE_HE40:WCN_MODE_HE20;
    }
    uint8_t p[256];int n=wcn_vdev_start(p,sizeof(p),0,&channel,1,true);
    int rc=firmware(p,n,0x5001,40,0);
    if (!rc && band6) {
        rc=set_6ghz_tpc(&channel,width);
        if (rc) {
            n=wcn_vdev_stop(p,sizeof(p),0);
            failure(firmware(p,n,0x5002,41,0));
        }
    }
    if(!rc){spin_lock(&radio.lock);radio.frequency=channel.frequency;radio.channel_mode=channel.mode;radio.channel_width=width;radio.started=true;spin_unlock(&radio.lock);}
    return rc;
}
static void unassign_channel(struct ieee80211_hw *hw,struct ieee80211_vif *vif,struct ieee80211_bss_conf *bss,struct ieee80211_chanctx_conf *ctx)
{
    (void)hw;(void)vif;(void)bss;(void)ctx;
    if(!radio.started)return;
    uint8_t p[32];int n=wcn_vdev_stop(p,sizeof(p),0);failure(firmware(p,n,0x5002,41,0));radio.started=false;
}
static int sta_state(struct ieee80211_hw *hw,struct ieee80211_vif *vif,struct ieee80211_sta *sta,
                     enum ieee80211_sta_state old,enum ieee80211_sta_state next)
{
    uint8_t p[1024];int n,rc=0;
    if(old==IEEE80211_STA_NOTEXIST&&next==IEEE80211_STA_NONE) {
        spin_lock(&radio.lock);radio.epoch++;radio.peer_valid=false;memcpy(radio.peer.mac,sta->addr,6);spin_unlock(&radio.lock);
        n=wcn_peer_create(p,sizeof(p),0,sta->addr);rc=arm(A20_WCN_PEER_READY,0,0,0);
        if(!rc)rc=finish_wait(command(p,n));
    } else if(next==IEEE80211_STA_ASSOC&&old<next) {
        enum nl80211_band band=channel_band(radio.frequency);
        struct wcn_association a={.aid=sta->aid,.listen_interval=hw->conf.listen_interval,
            .mode=band==NL80211_BAND_2GHZ?1:0,.capability=vif->bss_conf.assoc_capability,
            .qos=sta->wme,.pmf=sta->mfp,.protected=radio.protected,.band_6ghz=band==NL80211_BAND_6GHZ};
        memcpy(a.peer,sta->addr,6);
        struct ieee80211_supported_band *sband=hw->wiphy->bands[band];
        for(int i=0;i<sband->n_bitrates;i++)if(sta->deflink.supp_rates[band]&BIT(i))a.rates[a.rate_count++]=sband->bitrates[i].bitrate/5;
        const struct ieee80211_sta_ht_cap *ht=&sta->deflink.ht_cap;
        if (radio.channel_mode>=WCN_MODE_11NA_HT20 && sta->wme && ht->ht_supported) {
            bool width80=radio.channel_width==NL80211_CHAN_WIDTH_80;
            bool wide=width80 || radio.channel_width==NL80211_CHAN_WIDTH_40;
            a.mode=band==NL80211_BAND_2GHZ ?
                   (wide?WCN_MODE_11NG_HT40:WCN_MODE_11NG_HT20) :
                   (wide?WCN_MODE_11NA_HT40:WCN_MODE_11NA_HT20);
            a.ht_mcs=ht->mcs.rx_mask[0] ? ht->mcs.rx_mask[0] : 0xff;
            a.ht_cap=ht->cap & (IEEE80211_HT_CAP_LDPC_CODING | IEEE80211_HT_CAP_SGI_20 |
                                 IEEE80211_HT_CAP_SM_PS);
            if (wide)
                a.ht_cap|=ht->cap & (IEEE80211_HT_CAP_SUP_WIDTH_20_40 | IEEE80211_HT_CAP_SGI_40);
            a.ampdu_factor=ht->ampdu_factor;
            a.ampdu_density=ht->ampdu_density;
            const struct ieee80211_sta_vht_cap *vht=&sta->deflink.vht_cap;
            if (radio.channel_mode>=WCN_MODE_VHT20 && vht->vht_supported) {
                a.vht=true;
                a.mode=width80?WCN_MODE_VHT80:wide?WCN_MODE_VHT40:WCN_MODE_VHT20;
                a.vht_cap=vht->cap;
                a.vht_rx_mcs=le16_to_cpu(vht->vht_mcs.rx_mcs_map);
                a.vht_tx_mcs=le16_to_cpu(vht->vht_mcs.tx_mcs_map);
                a.vht_rx_rate=le16_to_cpu(vht->vht_mcs.rx_highest)&0x1fffU;
                a.vht_tx_rate=le16_to_cpu(vht->vht_mcs.tx_highest)&0x1fffU;
            }
        }
        const struct ieee80211_sta_he_cap *he=&sta->deflink.he_cap;
        if ((a.ht_mcs || a.band_6ghz) && radio.channel_mode>=WCN_MODE_HE20 && he->has_he) {
            a.mode=radio.channel_mode;
            memcpy(a.he_mac,he->he_cap_elem.mac_cap_info,sizeof(a.he_mac));
            memcpy(a.he_phy,he->he_cap_elem.phy_cap_info,sizeof(a.he_phy));
            memcpy(a.he_ppe,he->ppe_thres,sizeof(a.he_ppe));
            a.he_rx_mcs=le16_to_cpu(he->he_mcs_nss_supp.rx_mcs_80);
            a.he_tx_mcs=le16_to_cpu(he->he_mcs_nss_supp.tx_mcs_80);
            a.he_operation=vif->bss_conf.he_oper.params;
            a.he_6ghz_cap=le16_to_cpu(sta->deflink.he_6ghz_capa.capa);
        }
        n=wcn_peer_associate(p,sizeof(p),&a);
        bool confirmation=!!(get32(&radio.info.services[79/32])&BIT(79%32));
        rc=confirmation?firmware(p,n,0x6006,434,0):command(p,n);
    } else if(next==IEEE80211_STA_AUTHORIZED) {
        rc=command(p,wcn_peer_parameter(p,sizeof(p),0,sta->addr,3,1));
    } else if(next==IEEE80211_STA_NOTEXIST) {
        n=wcn_peer_delete(p,sizeof(p),0,sta->addr);rc=firmware(p,n,0x6007,451,0);
        spin_lock(&radio.lock);radio.peer_valid=false;radio.epoch++;spin_unlock(&radio.lock);
    }
    return rc;
}
static int set_key(struct ieee80211_hw *hw,enum set_key_cmd operation,struct ieee80211_vif *vif,
                    struct ieee80211_sta *sta,struct ieee80211_key_conf *key)
{
    (void)hw;(void)vif;
    unsigned cipher;
    switch(key->cipher) {
    case WLAN_CIPHER_SUITE_CCMP:
        if(key->keyidx<0 || key->keyidx>3)return -EINVAL;
        cipher=4;
        break;
    case WLAN_CIPHER_SUITE_AES_CMAC:
        if(sta || (key->keyidx!=4 && key->keyidx!=5))return -EINVAL;
        cipher=7;
        break;
    default:
        return -EOPNOTSUPP;
    }
    if(operation==SET_KEY && key->keylen!=16)return -EINVAL;
    uint8_t p[256],peer[6];spin_lock(&radio.lock);memcpy(peer,radio.peer.mac,6);spin_unlock(&radio.lock);
    int n=wcn_install_key(p,sizeof(p),0,peer,key->keyidx,!sta,operation==SET_KEY?cipher:0,
                           operation==SET_KEY?key->key:NULL,operation==SET_KEY?key->keylen:0,0);
    int rc=firmware(p,n,0x5003,42,key->keyidx);
    if(!rc)key->hw_key_idx=key->keyidx; /* native-WiFi: firmware supplies IV/MIC */
    if(!rc&&sta && cipher==4) {
        spin_lock(&radio.lock);
        radio.pairwise_key_valid=operation==SET_KEY;
        if(radio.pairwise_key_valid)memcpy(radio.pairwise_key,key->key,sizeof(radio.pairwise_key));
        else memset(radio.pairwise_key,0,sizeof(radio.pairwise_key));
        spin_unlock(&radio.lock);
    }
    return rc;
}
static void vif_changed(struct ieee80211_hw *hw,struct ieee80211_vif *vif,u64 changed_bits)
{
    (void)hw;
    if(changed_bits&BSS_CHANGED_ASSOC) {
        uint8_t p[64];
        int n=vif->cfg.assoc?wcn_vdev_up(p,sizeof(p),0,vif->cfg.aid,vif->cfg.ap_addr):wcn_vdev_down(p,sizeof(p),0);
        failure(command(p,n));
    }
}
static int conf_tx(struct ieee80211_hw *hw,struct ieee80211_vif *vif,unsigned link,u16 ac,
                     const struct ieee80211_tx_queue_params *params)
{
    (void)hw;(void)vif;(void)link;
    const unsigned order[]={3,2,0,1};
    if(ac>=4)return -EINVAL;
    radio.wmm[order[ac]]=(struct wcn_wmm){.cwmin=params->cw_min,.cwmax=params->cw_max,
        .txop=params->txop,.aifs=params->aifs,.acm=params->acm};
    uint8_t p[128];return command(p,wcn_vdev_wmm(p,sizeof(p),0,radio.wmm));
}
static void flush(struct ieee80211_hw *hw,struct ieee80211_vif *vif,u32 queues,bool drop)
{
    (void)hw;(void)vif;(void)queues;
    if(drop)skb_queue_purge(&radio.queued);
    unsigned long deadline=jiffies+2*HZ;
    for(;;) {
        bool pending=!skb_queue_empty(&radio.queued);spin_lock(&radio.lock);
        for(unsigned i=0;i<TX_SLOTS;i++)pending|=radio.pending[i].skb!=NULL;
        spin_unlock(&radio.lock);if(!pending)return;
        if(time_after_eq(jiffies,deadline)){failure(-ETIMEDOUT);return;}IOSleep(1);
    }
}
static int aggregation(struct ieee80211_hw *hw,struct ieee80211_vif *vif,
                       struct ieee80211_ampdu_params *params)
{
    (void)hw;(void)vif;
    if(params->action!=IEEE80211_AMPDU_RX_START&&params->action!=IEEE80211_AMPDU_RX_STOP)
        return -EOPNOTSUPP; /* Like Linux ath12k, TX aggregation belongs to FW. */
    if(params->tid>=16||params->ssn>4095||
       (params->action==IEEE80211_AMPDU_RX_START&&(!params->buf_size||params->buf_size>256)))return -EINVAL;
    spin_lock(&radio.lock);struct a20_wcn_peer peer=radio.peer;
    bool valid=radio.peer_valid;unsigned generation=radio.peer_generation;spin_unlock(&radio.lock);
    if(!params->sta||!valid||!generation||memcmp(params->sta->addr,peer.mac,6))return -ENOLINK;
    struct a20_wcn_reorder r={.generation=htole32(generation),.peer=peer.id,.vdev=peer.vdev,.tid=params->tid,
        .window=htole16(params->action==IEEE80211_AMPDU_RX_START?params->buf_size:1),
        .ssn=htole16(params->ssn),.flags=params->action==IEEE80211_AMPDU_RX_START?A20_WCN_REORDER_SET_SSN:0};
    int rc=wcn_transport_reorder(radio.transport,&r);
    if(rc&&params->action==IEEE80211_AMPDU_RX_STOP)failure(rc);
    return rc;
}
static const struct ieee80211_ops operations={
    .tx=tx,.start=start,.stop=stop,.config=config,.add_interface=add_interface,.remove_interface=remove_interface,
    .configure_filter=filter,.wake_tx_queue=wake,.add_chanctx=add_channel,.remove_chanctx=remove_channel,
    .assign_vif_chanctx=assign_channel,.unassign_vif_chanctx=unassign_channel,.sta_state=sta_state,.set_key=set_key,
    .vif_cfg_changed=vif_changed,.flush=flush,.conf_tx=conf_tx,
    .ampdu_action=aggregation,
};
static void tx_status(void *ctx,struct sk_buff *skb) {(void)ctx;rtw89_mlme_tx_status(skb);kfree_skb(skb);}
static void dequeued(void *ctx,struct ieee80211_txq *q) {(void)ctx;rtw89_data_tx_dequeued(q);}
static void ethernet(const uint8_t *p,size_t n) {(void)wcn_transport_ethernet(radio.transport,p,n);}
static const struct rtw89_m80211_glue_ops glue={.tx_status=tx_status,.tx_dequeued=dequeued};

int wcn_station_construct(struct wcn_transport *transport,const struct a20_wcn_info *info,
                            const struct wcn_channel *limits,size_t count,void (*notify)(void *),void *context)
{
    if(radio.constructed||!transport||!info||!limits||!count||count>WCN_MAX_CHANNELS)return -EINVAL;
    memset(&radio,0,sizeof(radio));int rc=rtw88_compat_init();if(rc)return rc;
    spin_lock_init(&radio.lock);skb_queue_head_init(&radio.queued);INIT_DELAYED_WORK(&radio.tx_work,transmit_work);
    radio.transport=transport;radio.info=*info;radio.channels=count;radio.changed=notify;radio.context=context;
    radio.wmm[0]=(struct wcn_wmm){.cwmin=15,.cwmax=1023,.aifs=3};
    radio.wmm[1]=(struct wcn_wmm){.cwmin=15,.cwmax=1023,.aifs=7};
    radio.wmm[2]=(struct wcn_wmm){.cwmin=7,.cwmax=15,.aifs=2,.txop=94};
    radio.wmm[3]=(struct wcn_wmm){.cwmin=3,.cwmax=7,.aifs=2,.txop=47};
    memcpy(radio.limits,limits,count*sizeof(*limits));
    radio.hw=ieee80211_alloc_hw(0,&operations);if(!radio.hw){rc=-ENOMEM;goto fail;}
    const unsigned rates[]={10,20,55,110,60,90,120,180,240,360,480,540};
    for(unsigned i=0;i<12;i++)radio.rate[i].bitrate=rates[i];
    unsigned at=0;
    static const enum nl80211_band bands[]={NL80211_BAND_2GHZ,NL80211_BAND_5GHZ,NL80211_BAND_6GHZ};
    for (unsigned b=0;b<ARRAY_SIZE(bands);b++) {
        enum nl80211_band band=bands[b];
        bool band6=band==NL80211_BAND_6GHZ;
        unsigned phy_band=band==NL80211_BAND_2GHZ?0:1;
        radio.band[band].band=band;radio.band[band].channels=radio.channel+at;
        radio.band[band].bitrates=radio.rate+(band?4:0);radio.band[band].n_bitrates=band?8:12;
        bool allowed40=false;
        for (unsigned i=0;i<count;i++)
            if (channel_band(limits[i].frequency)==band &&
                (limits[i].wide[WCN_40_PLUS].center || limits[i].wide[WCN_40_MINUS].center))
                allowed40=true;
        if (!band6 && (info->ht20[phy_band] & A20_WCN_HT20)) {
            struct ieee80211_sta_ht_cap *ht=&radio.band[band].ht_cap;
            ht->ht_supported=true;
            ht->ampdu_factor=IEEE80211_HT_MAX_AMPDU_64K;
            ht->mcs.rx_mask[0]=0xff; /* VDEV advertises one TX/RX stream. */
            ht->mcs.tx_params=IEEE80211_HT_MCS_TX_DEFINED;
            if (info->ht20[phy_band] & A20_WCN_HT20_SGI)
                ht->cap |= IEEE80211_HT_CAP_SGI_20;
            if (info->ht20[phy_band] & A20_WCN_HT20_LDPC)
                ht->cap |= IEEE80211_HT_CAP_LDPC_CODING;
            if (allowed40)
                ht->cap |= IEEE80211_HT_CAP_SUP_WIDTH_20_40;
            if (band==NL80211_BAND_5GHZ && (info->vht5&A20_WCN_VHT5_AVAILABLE)) {
                struct ieee80211_sta_vht_cap *vht=&radio.band[band].vht_cap;
                vht->vht_supported=true;
                vht->cap=info->vht5 & (IEEE80211_VHT_CAP_RXLDPC | IEEE80211_VHT_CAP_SHORT_GI_80);
                vht->vht_mcs.rx_mcs_map=cpu_to_le16(0xfffe); /* Linux single-stream MCS 0–9. */
                vht->vht_mcs.tx_mcs_map=cpu_to_le16(0xfffe);
            }
        }
        if ((info->he[phy_band]&A20_WCN_HE_AVAILABLE) &&
            (band6 || radio.band[band].ht_cap.ht_supported) &&
            (band!=NL80211_BAND_5GHZ || radio.band[band].vht_cap.vht_supported)) {
                struct ieee80211_sband_iftype_data *iftype=&radio.he_iftype[band];
                struct ieee80211_sta_he_cap *he=&iftype->he_cap;
                iftype->types_mask=BIT(NL80211_IFTYPE_STATION);
                he->has_he=true;
                if (allowed40 && (info->he[phy_band]&A20_WCN_HE_WIDE))
                    he->he_cap_elem.phy_cap_info[0]=band==NL80211_BAND_2GHZ ?
                        IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G :
                        IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G;
                bool ldpc=!!(info->he[phy_band]&A20_WCN_HE_LDPC);
                if (ldpc)
                    he->he_cap_elem.phy_cap_info[1]|=IEEE80211_HE_PHY_CAP1_LDPC_CODING_IN_PAYLOAD;
                he->he_mcs_nss_supp.rx_mcs_80=cpu_to_le16(ldpc?0xfffe:0xfffd);
                he->he_mcs_nss_supp.tx_mcs_80=he->he_mcs_nss_supp.rx_mcs_80;
                if (band6)
                    iftype->he_6ghz_capa.capa=cpu_to_le16(3U<<3);
                radio.band[band].iftype_data=iftype;
                radio.band[band].n_iftype_data=1;
        }
        for(unsigned i=0;i<count;i++)if(channel_band(limits[i].frequency)==band) {
            struct ieee80211_channel *c=&radio.channel[at++];c->band=band;c->center_freq=limits[i].frequency;
            c->hw_value=ieee80211_frequency_to_channel(limits[i].frequency);
            c->max_power=limits[i].regulatory_power;c->max_antenna_gain=limits[i].antenna;
            c->flags=(limits[i].passive?IEEE80211_CHAN_NO_IR:0)|(limits[i].dfs?IEEE80211_CHAN_RADAR:0);
            radio.band[band].n_channels++;
        }
        if(radio.band[band].n_channels)radio.hw->wiphy->bands[band]=&radio.band[band];
    }
    memcpy(radio.hw->wiphy->perm_addr,info->mac,6);radio.hw->queues=4;radio.hw->conf.listen_interval=10;
    radio.hw->wiphy->interface_modes=BIT(NL80211_IFTYPE_STATION);radio.hw->wiphy->max_scan_ssids=1;
    ieee80211_hw_set(radio.hw,RX_INCLUDES_FCS);
    rc=ieee80211_register_hw(radio.hw);if(rc)goto fail;
    rtw89_m80211_set_glue(radio.hw,&glue,NULL);rtw89_data_init(radio.hw,ethernet,NULL);
    radio.vif=rtw89_m80211_vif_alloc(radio.hw,NL80211_IFTYPE_STATION,info->mac);
    if(!radio.vif){rc=-ENOMEM;rtw89_data_exit();ieee80211_unregister_hw(radio.hw);goto fail;}
    radio.constructed=true;return 0;
fail:
    if(radio.hw)ieee80211_free_hw(radio.hw);
    radio.hw=NULL;
    spin_lock_destroy(&radio.queued.lock);spin_lock_destroy(&radio.lock);rtw88_compat_exit();return rc;
}
static int configure_station_pdev(void)
{
    static const struct { unsigned id, value; } params[] = {
        { WCN_PDEV_PMF_QOS, 1 }, { WCN_PDEV_DYNAMIC_BW, 1 }, { WCN_PDEV_ARP_AC_OVERRIDE, 0 },
    };
    uint8_t p[2040];
    for (unsigned i = 0; i < sizeof(params)/sizeof(params[0]); i++) {
        int rc = command(p, wcn_pdev_parameter(p, sizeof(p), WCN_STATION_PDEV_ID,
                                                params[i].id, params[i].value));
        IOLog("[WIFI] pdev startup param=%u rc=%d\n", params[i].id, rc);
        if (rc)
            return rc;
    }
    for (unsigned offset = 0; offset < radio.channels;) {
        unsigned batch = radio.channels - offset;
        if (batch > WCN_SCAN_CHANNELS_PER_COMMAND)
            batch = WCN_SCAN_CHANNELS_PER_COMMAND;
        int rc = command(p, wcn_scan_channels(p, sizeof(p), WCN_STATION_PDEV_ID,
                                               radio.limits + offset, batch, offset != 0));
        IOLog("[WIFI] pdev channel list first=%u count=%u rc=%d\n", offset, batch, rc);
        if (rc)
            return rc;
        offset += batch;
    }
    return 0;
}

int wcn_station_up(void)
{
    if(!radio.constructed)return -ENODEV;
    wiphy_lock(radio.hw->wiphy);
    int rc=configure_station_pdev();
    if(!rc)rc=add_interface(radio.hw,radio.vif);
    if(!rc){rtw89_m80211_vif_set_in_driver(radio.vif,true);rtw89_mlme_start(radio.hw,radio.vif,changed);radio.up=true;}
    wiphy_unlock(radio.hw->wiphy);return rc;
}

static unsigned security(const uint8_t *ies,size_t length,unsigned capability)
{
    const struct element *rsn=cfg80211_find_elem(WLAN_EID_RSN,ies,length);
    if(!rsn)return capability&WLAN_CAPABILITY_PRIVACY?WCN_BSS_UNSUPPORTED:0;
    const uint8_t *p=rsn->data;size_t left=rsn->datalen;
    if(left<8||get_unaligned_le16(p)!=1)return WCN_BSS_UNSUPPORTED;
    p+=6;left-=6;unsigned pairs=get_unaligned_le16(p);p+=2;left-=2;
    if(pairs>left/4)return WCN_BSS_UNSUPPORTED;
    bool ccmp=false;
    for(unsigned i=0;i<pairs;i++)if(!memcmp(p+i*4,"\x00\x0f\xac\x04",4))ccmp=true;
    p+=pairs*4;left-=pairs*4;if(left<2)return WCN_BSS_UNSUPPORTED;
    unsigned akms=get_unaligned_le16(p);p+=2;left-=2;if(akms>left/4)return WCN_BSS_UNSUPPORTED;
    unsigned flags=0;
    for(unsigned i=0;i<akms;i++)if(!memcmp(p+i*4,"\x00\x0f\xac",3)) {
        unsigned type=p[i*4+3];
        if(type==2||type==6)flags|=WCN_BSS_PSK;
        if(type==8)flags|=WCN_BSS_SAE;
        if(type==1)flags|=WCN_BSS_8021X;
    }
    p+=akms*4;left-=akms*4;
    if(left>=2&&(get_unaligned_le16(p)&BIT(6)))flags|=WCN_BSS_PMF_REQUIRED;
    return ccmp&&flags?flags:WCN_BSS_UNSUPPORTED;
}
static void note_network(const struct wcn_management_frame *frame)
{
    const uint8_t *p=frame->frame;
    if(frame->length<36||frame->length-36>1024)return;
    bool permitted=false;for(unsigned i=0;i<radio.channels;i++)permitted|=radio.limits[i].frequency==frame->frequency;
    if(!permitted)return;
    const struct element *ssid=cfg80211_find_elem(WLAN_EID_SSID,p+36,frame->length-36);
    if(!ssid||ssid->datalen>32)return;
    spin_lock(&radio.lock);
    unsigned slot;
    for(slot=0;slot<radio.bss_count;slot++)if(!memcmp(radio.bss[slot].n.bssid,p+16,6))break;
    if(slot==NETWORKS) {
        slot=0;for(unsigned i=1;i<NETWORKS;i++)if(time_before(radio.bss[i].seen,radio.bss[slot].seen))slot=i;
    } else if(slot==radio.bss_count)radio.bss_count++;
    typeof(radio.bss[0]) *record=&radio.bss[slot];
    if(memcmp(record->n.bssid,p+16,6))memset(record,0,sizeof(*record));
    memcpy(record->n.bssid,p+16,6);
    if(ssid->datalen){record->n.ssid_length=ssid->datalen;memcpy(record->n.ssid,ssid->data,ssid->datalen);}
    record->n.frequency=frame->frequency;record->n.signal=frame->signal;
    record->interval=get_unaligned_le16(p+32);record->capability=get_unaligned_le16(p+34);
    record->ies_length=frame->length-36;memcpy(record->ies,p+36,record->ies_length);
    record->n.security=security(record->ies,record->ies_length,record->capability);record->seen=jiffies;
    spin_unlock(&radio.lock);
}
static struct sk_buff *received_skb(const uint8_t *p,size_t n,unsigned frequency,bool decrypted,bool fcs_space)
{
    struct sk_buff *skb=dev_alloc_skb(n+(fcs_space?4:0));if(!skb)return NULL;
    memcpy(skb_put(skb,n),p,n);if(fcs_space)memset(skb_put(skb,4),0,4);
    struct ieee80211_rx_status *status=IEEE80211_SKB_RXCB(skb);
    status->freq=frequency;status->band=channel_band(frequency);
    status->flag=RX_FLAG_NO_SIGNAL_VAL|(decrypted?RX_FLAG_DECRYPTED:0);
    return skb;
}
void wcn_station_event(unsigned type,uint32_t id,const void *packet,size_t length)
{
    if(!radio.constructed)return;
    if(type==A20_WCN_ERROR){failure(length==4?(int32_t)get32(packet):-EPROTO);return;}
    if(type==A20_WCN_PEER_READY) {
        if(length!=sizeof(struct a20_wcn_peer)){failure(-EPROTO);return;}
        const struct a20_wcn_peer *p=packet;spin_lock(&radio.lock);
        if(radio.wait.armed&&radio.wait.kind==type&&!memcmp(p->mac,radio.peer.mac,6)&&!p->vdev) {
            radio.peer=*p;radio.peer_valid=!!(p->flags&A20_WCN_PEER_AST_VALID);
            radio.peer_generation=id;
            radio.wait.status=radio.peer_valid?0:-EOPNOTSUPP;radio.wait.done=true;
        }
        spin_unlock(&radio.lock);return;
    }
    if(type==A20_WCN_TX_DONE) {
        if(length!=4||get32(packet)>1){failure(-EPROTO);return;}
        completion(id,get32(packet));return;
    }
    if(type==A20_WCN_RESULT) {
        if(length!=4){failure(-EPROTO);return;}
        if(!(id&1U)&&(int32_t)get32(packet)<0)completion(id,false);
        return;
    }
    if(type==A20_WCN_ETHERNET_TX) {
        if(!radio.up||length<14||length>2048)return;
        struct sk_buff *skb=rtw89_data_tx_alloc(length);if(!skb)return;
        memcpy(skb->data,packet,length);(void)rtw89_data_tx(skb);return;
    }
    if(type==A20_WCN_RX_FRAME) {
        if(!radio.up||length<sizeof(struct a20_wcn_rx))return;
        uint8_t scratch[A20_WCN_RX_MAX_MSDU+24];
        const uint8_t *frame;
        bool decrypted=false;
        spin_lock(&radio.lock);
        unsigned epoch=radio.epoch;
        spin_unlock(&radio.lock);
        int n=wcn_frame_rx_mpdu(radio.rx_aggregate,id,epoch,packet,length,
                               scratch,sizeof(scratch),&frame,&decrypted);
        if(n<=0)return;
        const struct a20_wcn_rx *info=packet;
        struct sk_buff *skb=received_skb(frame,n,le16toh(info->frequency),decrypted,false);
        if(skb)rtw89_data_rx(skb);
        return;
    }
    if(type!=A20_WCN_WMI_EVENT||length<4)return;
    unsigned event=get32(packet)&0xffffffU;
    spin_lock(&radio.lock);
    if(radio.wait.armed&&radio.wait.kind==type&&radio.wait.event==event) {
        size_t minimum=radio.wait.tag==40?40:radio.wait.tag==42?24:radio.wait.tag==434||radio.wait.tag==451?12:4;
        const uint8_t *p=tlv(packet,length,radio.wait.tag,minimum);
        if(p&&!get32(p)) {
            bool matches=true;int status=0;
            if(radio.wait.tag==40)status=get32(p+12)?-EIO:0;
            if(radio.wait.tag==42) {matches=get32(p+12)==radio.wait.key&&!memcmp(p+4,radio.peer.mac,6);status=get32(p+20)?-EIO:0;}
            if(radio.wait.tag==434||radio.wait.tag==451)matches=!memcmp(p+4,radio.peer.mac,6);
            if(matches){radio.wait.status=status;radio.wait.done=true;}
        }
    }
    spin_unlock(&radio.lock);
    if(!radio.up)return;
    if(event==0x3001) {
        const uint8_t *p=tlv(packet,length,36,28);if(!p)return;
        unsigned flags=get32(p),reason=get32(p+4);
        if (flags&(BIT(0)|BIT(1)|BIT(4)|BIT(6)))
            IOLog("[WIFI] WMI scan event id=0x%x request=%u vdev=%u flags=0x%x reason=%u\n",
                  get32(p+16),get32(p+12),get32(p+20),flags,reason);
        spin_lock(&radio.lock);
        if(radio.scanning&&get32(p+16)==(0xa000U|(radio.scan_id&4095U))&&!get32(p+20)&&get32(p+12)==1) {
            if(flags&(BIT(1)|BIT(4)|BIT(6))) {
                radio.scanning=false;radio.scan_error=flags&BIT(6)?-EIO:reason?-ECANCELED:0;
            }
        }
        spin_unlock(&radio.lock);changed();
    } else if(event==0x7001) {
        struct wcn_management_frame frame;if(wcn_management_receive(packet,length,&frame))return;
        __le16 fc=get_unaligned_le16(frame.frame);
        if(ieee80211_is_beacon(fc)||ieee80211_is_probe_resp(fc))note_network(&frame);
        struct sk_buff *skb=received_skb(frame.frame,frame.length,frame.frequency,frame.decrypted,true);if(!skb)return;
        if(ieee80211_is_beacon(fc))rtw89_mlme_rx_beacon(skb);
        else if(ieee80211_is_probe_resp(fc))kfree_skb(skb);
        else rtw89_mlme_rx(skb);
    } else if(event==0x6001)rtw89_mlme_connection_lost();
}
int wcn_station_scan(const uint8_t *ssid,size_t length)
{
    if(!radio.up||length>32||(length&&!ssid))return -EINVAL;
    wiphy_lock(radio.hw->wiphy);
    spin_lock(&radio.lock);int rc=radio.scanning?-EBUSY:radio.error;
    if(!rc){radio.scan_id++;radio.scan_error=0;radio.scanning=true;radio.bss_count=0;}
    spin_unlock(&radio.lock);
    uint8_t p[2040];uint16_t frequencies[WCN_MAX_CHANNELS];
    if(!rc) {
        for(unsigned i=0;i<radio.channels;i++)frequencies[i]=radio.limits[i].frequency;
        struct wcn_scan_request request={.identifier=radio.scan_id,.frequencies=frequencies,.channels=radio.channels,.ssid=ssid,.ssid_length=length};
        if (!rc) {
            IOLog("[WIFI] requesting WMI scan id=0x%x channels=%u\n",
                  0xa000U|(request.identifier&4095U),radio.channels);
            rc=command(p,wcn_scan_start(p,sizeof(p),&request));
        }
        if(rc){spin_lock(&radio.lock);radio.scanning=false;radio.scan_error=rc;spin_unlock(&radio.lock);}
    }
    wiphy_unlock(radio.hw->wiphy);return rc;
}
int wcn_station_scanning(void)
{
    if(!radio.constructed)return -ENODEV;
    spin_lock(&radio.lock);int state=radio.scanning?1:radio.scan_error;spin_unlock(&radio.lock);return state;
}
unsigned wcn_station_networks(struct wcn_network *out,unsigned maximum)
{
    if(!radio.constructed||!out)return 0;
    spin_lock(&radio.lock);unsigned n=radio.bss_count<maximum?radio.bss_count:maximum;
    for(unsigned i=0;i<n;i++)out[i]=radio.bss[i].n;
    spin_unlock(&radio.lock);return n;
}

/* The shared MLME checks that every constituent channel exists. Apply the
 * WCN regulatory width limits to its private copy of the operation IEs,
 * leaving the scan cache and the AP's capability/security IEs intact. */
static void narrow_vht_operation(uint8_t vht[3], const struct wcn_channel *channel, unsigned center40)
{
    unsigned frequency=channel->frequency;
    unsigned center80=5000+5U*vht[1];
    if (vht[0]==IEEE80211_VHT_CHANWIDTH_160MHZ)
        center80=frequency<center80?center80-40:center80+40;
    unsigned primary40=frequency<center80?center80-20:center80+20;
    if (!center40 || primary40!=center40 || center80!=channel->wide[WCN_80].center ||
        vht[0]==IEEE80211_VHT_CHANWIDTH_USE_HT || vht[0]>3) {
        vht[0]=IEEE80211_VHT_CHANWIDTH_USE_HT;
        vht[1]=vht[2]=0;
    } else {
        vht[0]=IEEE80211_VHT_CHANWIDTH_80MHZ;
        vht[1]=(center80-5000)/5;
        vht[2]=0;
    }
}

static const struct element *extension(const uint8_t *ies,size_t bytes,unsigned type)
{
    const struct element *element;
    for_each_element(element,ies,bytes)
        if (element->id==WLAN_EID_EXTENSION && element->datalen && element->data[0]==type)
            return element;
    return NULL;
}

static const struct ieee80211_he_6ghz_oper *operation_6ghz(const uint8_t *ies,size_t bytes)
{
    const struct element *elem=extension(ies,bytes,WLAN_EID_EXT_HE_OPERATION);
    if (!elem || elem->datalen<1+sizeof(struct ieee80211_he_operation) ||
        elem->datalen<ieee80211_he_oper_size(elem->data+1))
        return NULL;
    return ieee80211_he_6ghz_oper((const void *)(elem->data+1));
}

static bool eligible_6ghz(unsigned frequency,unsigned security_flags,const uint8_t *ies,size_t bytes)
{
    const struct ieee80211_he_6ghz_oper *op=operation_6ghz(ies,bytes);
    const struct element *rsnxe=cfg80211_find_elem(WLAN_EID_RSNX,ies,bytes);
    return op && cfg80211_6ghz_power_type(op->control,0)==IEEE80211_REG_LPI_AP &&
           (unsigned)ieee80211_channel_to_frequency(op->primary,NL80211_BAND_6GHZ)==frequency &&
           (security_flags & (WCN_BSS_SAE | WCN_BSS_PMF_REQUIRED)) ==
               (WCN_BSS_SAE | WCN_BSS_PMF_REQUIRED) &&
           rsnxe && rsnxe->datalen && (rsnxe->data[0]&WLAN_RSNX_CAPA_SAE_H2E);
}

static int half_db_round_down(uint8_t value)
{
    int power=(int8_t)value;
    return power>=0?power/2:(power-1)/2;
}

static void ap_power_limits(const uint8_t *ies,size_t bytes)
{
    const struct element *elem;
    for (unsigned i=0;i<3;i++)
        radio.ap_eirp[i]=127;
    radio.ap_psd=127;
    radio.ap_has_psd=false;
    radio.power_reduction=0;
    for_each_element(elem,ies,bytes) {
        if (elem->id==WLAN_EID_PWR_CONSTRAINT && elem->datalen==1 &&
            elem->data[0]>radio.power_reduction)
            radio.power_reduction=elem->data[0];
        if (elem->id!=WLAN_EID_TX_POWER_ENVELOPE ||
            !ieee80211_valid_tpe_element(elem->data,elem->datalen))
            continue;
        unsigned info=elem->data[0], count=info&7U, interpretation=(info>>3)&7U;
        if (info>>6 || interpretation>3)
            continue; /* Default client category and known power types. */
        if (interpretation&1U) {
            unsigned values=count?1U<<(count-1):1U;
            unsigned extra=elem->datalen>values+1?elem->data[values+1]&IEEE80211_TX_PWR_ENV_EXT_COUNT:0;
            /* Use the smallest segment limit when channel ordering is not
             * available. This also covers a narrowed client bandwidth. */
            for (unsigned i=0;i<values+extra;i++) {
                uint8_t value=elem->data[i+1+(i>=values)];
                if (value!=IEEE80211_TPE_PSD_NO_LIMIT) {
                    radio.ap_has_psd=true;
                    if (half_db_round_down(value)<radio.ap_psd)
                        radio.ap_psd=half_db_round_down(value);
                }
            }
        } else {
            for (unsigned i=0;i<3;i++) {
                uint8_t value=elem->data[1+(i<=count?i:count)];
                if (value!=IEEE80211_TPE_MAX_TX_PWR_NO_CONSTRAINT && half_db_round_down(value)<radio.ap_eirp[i])
                    radio.ap_eirp[i]=half_db_round_down(value);
            }
        }
    }
}

static void restrict_bss_width(unsigned frequency, uint8_t *ies, size_t bytes)
{
    radio.target_vht=radio.target_he=false;
    const struct wcn_channel *channel=NULL;
    for (unsigned i=0;i<radio.channels;i++)
        if (radio.limits[i].frequency==frequency) {
            channel=&radio.limits[i];
            break;
        }
    if (!channel)
        return;
    if (wcn_frequency_is_6ghz(frequency)) {
        struct ieee80211_he_6ghz_oper *op=(void *)operation_6ghz(ies,bytes);
        if (!op)
            return;
        unsigned width=op->control&3U;
        unsigned center=ieee80211_channel_to_frequency(op->ccfs0,NL80211_BAND_6GHZ);
        const struct wcn_channel_span *span=channel->wide;
        unsigned center40=width>=2?(frequency<center?center-20:center+20):center;
        unsigned direction=center40>frequency?WCN_40_PLUS:WCN_40_MINUS;
        if (width>=2 && span[WCN_80].center && center==span[WCN_80].center)
            width=2;
        else if (width && span[direction].center && center40==span[direction].center)
            width=1;
        else
            width=0;
        op->control=(op->control&~3U)|width;
        op->ccfs0=width==2?(center-5950)/5:width==1?(center40-5950)/5:op->primary;
        op->ccfs1=0;
        radio.target_he=true;
        ap_power_limits(ies,bytes);
        return;
    }
    const struct element *elem=cfg80211_find_elem(WLAN_EID_HT_OPERATION,ies,bytes);
    if (!elem || elem->datalen<sizeof(struct ieee80211_ht_operation))
        return;
    uint8_t *ht=(uint8_t *)elem->data;
    unsigned secondary=ht[1]&IEEE80211_HT_PARAM_CHA_SEC_OFFSET;
    unsigned center40=0;
    if (secondary==IEEE80211_HT_PARAM_CHA_SEC_ABOVE)
        center40=channel->wide[WCN_40_PLUS].center;
    else if (secondary==IEEE80211_HT_PARAM_CHA_SEC_BELOW)
        center40=channel->wide[WCN_40_MINUS].center;
    if (!center40)
        ht[1]&=~IEEE80211_HT_PARAM_CHA_SEC_OFFSET;

    bool band5=frequency>=5000;
    if (band5 && radio.band[NL80211_BAND_5GHZ].vht_cap.vht_supported) {
        const struct element *cap=cfg80211_find_elem(WLAN_EID_VHT_CAPABILITY,ies,bytes);
        elem=cfg80211_find_elem(WLAN_EID_VHT_OPERATION,ies,bytes);
        if (cap && cap->datalen>=sizeof(struct ieee80211_vht_cap) &&
            elem && elem->datalen>=sizeof(struct ieee80211_vht_operation)) {
            narrow_vht_operation((uint8_t *)elem->data,channel,center40);
            radio.target_vht=true;
        }
    }
    if (!radio.he_iftype[band5].he_cap.has_he || (band5 && !radio.target_vht))
        return;
    const struct element *cap=extension(ies,bytes,WLAN_EID_EXT_HE_CAPABILITY);
    elem=extension(ies,bytes,WLAN_EID_EXT_HE_OPERATION);
    if (!cap || !ieee80211_he_capa_size_ok(cap->data+1,cap->datalen-1) ||
        !elem || elem->datalen<1+sizeof(struct ieee80211_he_operation) ||
        elem->datalen<ieee80211_he_oper_size(elem->data+1))
        return;
    uint8_t *oper=(uint8_t *)elem->data+1;
    if (band5 && (get32(oper)&IEEE80211_HE_OPERATION_VHT_OPER_INFO))
        narrow_vht_operation(oper+sizeof(struct ieee80211_he_operation),channel,center40);
    radio.target_he=true;
}

int wcn_station_cancel_scan(void)
{
    if(!radio.up)return 0;
    wiphy_lock(radio.hw->wiphy);
    spin_lock(&radio.lock);bool active=radio.scanning;unsigned id=radio.scan_id;spin_unlock(&radio.lock);
    int rc=0;
    if(active) {
        uint8_t p[32];rc=command(p,wcn_scan_stop(p,sizeof(p),0,WCN_STATION_PDEV_ID,id));
        unsigned long until=jiffies+3*HZ;
        while(!rc) {
            spin_lock(&radio.lock);active=radio.scanning;spin_unlock(&radio.lock);
            if(!active)break;
            rc=wcn_transport_error(radio.transport);
            if(!rc&&time_after_eq(jiffies,until))rc=-ETIMEDOUT;
            if(!rc)IOSleep(1);
        }
        if(rc) {
            /* A command ACK alone does not prove the off-channel scan ended.
             * Retire this station instead of starting another scan over it. */
            spin_lock(&radio.lock);radio.scanning=false;radio.scan_error=rc;spin_unlock(&radio.lock);
            failure(rc);
        }
    }
    wiphy_unlock(radio.hw->wiphy);return rc;
}
int wcn_station_error(void) {return radio.error;}
int wcn_station_join(const uint8_t *ssid,size_t length,const uint8_t *password,size_t password_length)
{
    if(!radio.up||!ssid||!length||length>32||password_length>63||(password_length&&!password))return -EINVAL;
    int cancelled=wcn_station_cancel_scan();if(cancelled)return cancelled;
    typeof(radio.bss[0]) target;bool found=false;
    const unsigned supported = WCN_BSS_SAE | (password_length >= 8 ? WCN_BSS_PSK : 0);
    int rejected = -ENOENT;
    spin_lock(&radio.lock);
    for (unsigned i=0;i<radio.bss_count;i++) {
        const typeof(radio.bss[0]) *candidate=&radio.bss[i];
        if (candidate->n.ssid_length!=length || memcmp(ssid,candidate->n.ssid,length))
            continue;
        unsigned advertised = candidate->n.security;
        if (!!advertised != !!password_length) {
            if (rejected == -ENOENT)
                rejected = -EACCES;
            continue;
        }
        if ((advertised && !(advertised & supported)) ||
            (wcn_frequency_is_6ghz(candidate->n.frequency) &&
             !eligible_6ghz(candidate->n.frequency, advertised, candidate->ies,
                            candidate->ies_length))) {
            rejected = -EOPNOTSUPP;
            continue;
        }
        if (!found || candidate->n.signal>target.n.signal) {
            target=*candidate;
            found=true;
        }
    }
    int rc=radio.error;spin_unlock(&radio.lock);if(rc)return rc;if(!found)return rejected;
    uint8_t pmk[32]={0};bool have_pmk=password_length>=8;
    if(have_pmk)rtw89_pbkdf2_sha1(password,password_length,ssid,length,4096,pmk,sizeof(pmk));
    struct rtw89_mlme_bss bss={.ssid_len=length,.freq=target.n.frequency,.capability=target.capability,
        .beacon_int=target.interval,.ies=target.ies,.ies_len=target.ies_length};
    memcpy(bss.ssid,ssid,length);memcpy(bss.bssid,target.n.bssid,6);
    wiphy_lock(radio.hw->wiphy);
    radio.protected=!!(target.capability&WLAN_CAPABILITY_PRIVACY);
    restrict_bss_width(target.n.frequency,target.ies,target.ies_length);
    rc=rtw89_mlme_connect(&bss,have_pmk?pmk:NULL,password,password_length);
    wiphy_unlock(radio.hw->wiphy);memset(pmk,0,sizeof(pmk));return rc;
}
void wcn_station_leave(void)
{
    if(!radio.up)return;
    wiphy_lock(radio.hw->wiphy);rtw89_mlme_disconnect(WLAN_REASON_DEAUTH_LEAVING);wiphy_unlock(radio.hw->wiphy);
}
void wcn_station_status(struct wcn_station_status *out)
{
    memset(out,0,sizeof(*out));if(!radio.constructed){out->error=-ENODEV;return;}
    struct rtw89_mlme_status status;struct rtw89_data_stats data;
    wiphy_lock(radio.hw->wiphy);rtw89_mlme_get_status(&status);rtw89_data_get_stats(&data);
    out->state=status.state;out->authorized=rtw89_mlme_authorized();out->frequency=status.freq;
    out->tx=data.tx_frames;out->rx=data.rx_frames;out->error=radio.error?radio.error:status.last_error;
    wiphy_unlock(radio.hw->wiphy);
}
void wcn_station_down(void)
{
    if(!radio.up)return;
    (void)wcn_station_cancel_scan();
    wiphy_lock(radio.hw->wiphy);rtw89_mlme_stop();radio.up=false;
    remove_interface(radio.hw,radio.vif);rtw89_m80211_vif_set_in_driver(radio.vif,false);wiphy_unlock(radio.hw->wiphy);
}
void wcn_station_destroy(void)
{
    if(!radio.constructed)return;
    cancel_delayed_work_sync(&radio.tx_work);skb_queue_purge(&radio.queued);
    for(unsigned i=0;i<TX_SLOTS;i++)if(radio.pending[i].skb)kfree_skb(radio.pending[i].skb);
    rtw89_data_exit();rtw89_m80211_vif_free(radio.vif);ieee80211_unregister_hw(radio.hw);ieee80211_free_hw(radio.hw);
    spin_lock_destroy(&radio.queued.lock);spin_lock_destroy(&radio.lock);rtw88_compat_exit();memset(&radio,0,sizeof(radio));
}
