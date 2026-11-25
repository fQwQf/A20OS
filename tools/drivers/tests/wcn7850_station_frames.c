/* SPDX-License-Identifier: GPL-2.0 */
/* WCN format conversion into Legion data/replay checks; no physical radio. */
#include "rtw89_net80211.h"
#include "wcn7850_frame.h"
#include "uapi/a20/wcn7850_rx.h"
#include <assert.h>
#include <stdio.h>
static unsigned delivered;static uint8_t expected[46];
extern uintptr_t rtw88_kfree_min_addr;
static void tx(struct ieee80211_hw *h,struct ieee80211_tx_control *c,struct sk_buff *s){(void)c;ieee80211_free_txskb(h,s);}
static int start(struct ieee80211_hw *h){return 0;}
static void stop(struct ieee80211_hw *h,bool s){}
static int add(struct ieee80211_hw *h,struct ieee80211_vif *v){return 0;}
static void remove_vif(struct ieee80211_hw *h,struct ieee80211_vif *v){}
static int config(struct ieee80211_hw *h,int r,u32 c){return 0;}
static void filter(struct ieee80211_hw *h,unsigned c,unsigned *t,u64 m){}
static void wake(struct ieee80211_hw *h,struct ieee80211_txq *q){}
static const struct ieee80211_ops ops={.tx=tx,.start=start,.stop=stop,.add_interface=add,.remove_interface=remove_vif,.config=config,.configure_filter=filter,.wake_tx_queue=wake};
static void ethernet(const u8 *p,size_t n){assert(n==sizeof(expected)&&!memcmp(p,expected,n));delivered++;}
static void deliver(const uint8_t *p,unsigned length){struct sk_buff *skb=dev_alloc_skb(length);assert(skb);memcpy(skb_put(skb,length),p,length);IEEE80211_SKB_RXCB(skb)->flag=RX_FLAG_DECRYPTED;IEEE80211_SKB_RXCB(skb)->freq=5180;IEEE80211_SKB_RXCB(skb)->band=NL80211_BAND_5GHZ;rtw89_data_rx(skb);}

static struct wcn_rx_aggregate rings[A20_WCN_RX_RING_COUNT];
static const uint8_t *mpdu;
static int collect(struct a20_wcn_rx *m, size_t bytes, unsigned flags, uint32_t sequence, unsigned epoch)
{
    static uint8_t scratch[2304];
    bool decrypted = false;
    m->flags = A20_WCN_RX_VALID | flags;
    int result = wcn_frame_rx_mpdu(rings, sequence, epoch, m, bytes,
                                  scratch, sizeof(scratch), &mpdu, &decrypted);
    if (result > 0)
        assert(decrypted);
    return result;
}

static void check_amsdu(struct a20_wcn_rx *m, size_t bytes, const uint8_t mac[6], const uint8_t ap[6])
{
    struct wcn_hal_rx_desc_wcn7850 *d = (void *)m->packet;
    d->msdu_end.info14 = 1U << 31;
    d->mpdu_start.pn[0] = 44;
    d->mpdu_start.info4 |= 0x4c;
    d->mpdu_start.seq_ctrl = 0xf920;
    memcpy(d->mpdu_start.addr1, mac, 6);
    memcpy(d->mpdu_start.addr2, ap, 6);

    unsigned before = delivered;
    assert(!collect(m, bytes, A20_WCN_RX_FIRST, 100, 7));
    assert(collect(m, bytes, A20_WCN_RX_LAST, 102, 7) == -EPROTO);
    assert(!collect(m, bytes, A20_WCN_RX_FIRST, 200, 7));
    assert(collect(m, bytes, A20_WCN_RX_LAST, 201, 8) == -EPROTO);
    assert(!collect(m, bytes, A20_WCN_RX_FIRST, 300, 7));
    d->mpdu_start.pn[0]++;
    assert(collect(m, bytes, A20_WCN_RX_LAST, 301, 7) == -EPROTO);
    d->mpdu_start.pn[0]--;
    assert(!collect(m, bytes, A20_WCN_RX_FIRST, 400, 7));
    assert(collect(m, bytes, A20_WCN_RX_LAST | (1U << A20_WCN_RX_RING_SHIFT), 401, 7) == -EPROTO);
    assert(collect(m, bytes, A20_WCN_RX_LAST, 401, 7) > 0);
    assert(delivered == before);

    /* Two real Ethernet outputs from the same PN, even with ring counter wrap. */
    assert(!collect(m, bytes, A20_WCN_RX_FIRST, UINT32_MAX, 7));
    int n = collect(m, bytes, A20_WCN_RX_LAST, 0, 7);
    assert(n == 156 && mpdu[24] == 0x83);
    deliver(mpdu, n);
    assert(delivered == before+2);
    deliver(mpdu, n);
    assert(delivered == before+2);
    puts("PASS: split A-MSDU delivers two MSDUs after one CCMP PN check; incomplete and cross-generation aggregates are rejected");
}
int main(void){
 rtw88_kfree_min_addr=0;assert(!rtw88_compat_init());
 uint8_t mac[]={2,0,0,0,0,1},ap[]={2,0,0,0,0,2},source[]={2,0,0,0,0,3};
 struct ieee80211_hw *h=ieee80211_alloc_hw(0,&ops);assert(h);
 struct ieee80211_vif *v=rtw89_m80211_vif_alloc(h,NL80211_IFTYPE_STATION,mac);assert(v);
 struct ieee80211_sta *sta=rtw89_m80211_sta_alloc(v,ap);assert(sta);
 rtw89_data_init(h,ethernet,NULL);rtw89_data_attach(v,sta,ap,NL80211_BAND_5GHZ,true);rtw89_data_set_rx_key(-1,true,0);rtw89_data_authorize();
 uint8_t input[sizeof(struct a20_wcn_rx)+400+64]={0},out[256];struct a20_wcn_rx *m=(void*)input;
 m->payload_offset=400;m->payload_bytes=64;m->frequency=5180;m->decapsulation=1;m->tid=3;m->decrypted=1;
 struct wcn_hal_rx_desc_wcn7850 *d=(void*)m->packet;d->msdu_end.info10=64;d->msdu_end.info11=1<<8;d->msdu_end.info14=1U<<31;
 d->mpdu_start.info4=1|(1<<9);d->mpdu_start.info2=(6<<2)|(3<<15);d->mpdu_start.pn[0]=42;d->mpdu_start.info5=0x80;d->mpdu_start.frame_ctrl=0x4288;
 uint8_t *body=m->packet+400;body[0]=8;body[1]=0x42;memcpy(body+4,mac,6);memcpy(body+10,ap,6);memcpy(body+16,source,6);
 uint8_t snap[]={0xaa,0xaa,3,0,0,0,8,0};memcpy(body+24,snap,8);for(unsigned i=0;i<32;i++)body[32+i]=i+1;
 memcpy(expected,mac,6);memcpy(expected+6,source,6);expected[12]=8;expected[13]=0;memcpy(expected+14,body+32,32);
 bool decrypted=false;int n=wcn_frame_receive(out,sizeof(out),m,sizeof(input),&decrypted);assert(n==86&&decrypted);deliver(out,n);assert(delivered==1);
 deliver(out,n);struct rtw89_data_stats stats;rtw89_data_get_stats(&stats);assert(delivered==1&&stats.rx_replay==1);
 d->mpdu_start.pn[0]=43;n=wcn_frame_receive(out,sizeof(out),m,sizeof(input),&decrypted);assert(n==86);deliver(out,n);assert(delivered==2);
 d->msdu_end.info14|=1<<10;assert(wcn_frame_receive(out,sizeof(out),m,sizeof(input),&decrypted)==-EBADMSG);
 puts("PASS: WCN7850 native-WiFi reaches the real Legion Ethernet receive path without payload/FCS truncation");
 puts("PASS: CCMP PN survives conversion; the real Legion stack rejects replay and accepts a newer PN");
 puts("PASS: hardware decrypt failure cannot become authenticated station data");
 check_amsdu(m,sizeof(input),mac,ap);
 rtw89_data_exit();rtw89_m80211_sta_free(sta);rtw89_m80211_vif_free(v);ieee80211_free_hw(h);rtw88_compat_exit();return 0;
}
