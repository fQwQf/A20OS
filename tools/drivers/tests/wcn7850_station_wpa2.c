/* SPDX-License-Identifier: GPL-2.0 */
/* Protocol simulator; no physical device or real wireless network is used. */
#define _GNU_SOURCE
#include "wcn7850_station.h"
#include "wcn7850_regulatory.h"
#include "wcn7850_wire.h"
#include "rtw89_crypto.h"
#ifdef WCN_TEST_WPA3
#include "rtw89_sae.h"
static struct rtw89_sae *ap_sae;
#define KEY_VERSION 0U
#else
#define KEY_VERSION 2U
#endif
#include "uapi/a20/wcn7850_rx.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WCN_TEST_6GHZ
enum { TEST_FREQUENCY=5975, TEST_CHANNEL=5 };
static unsigned width_6ghz, center_6ghz;
static bool no_h2e;
static atomic_uint tpc_commands;
static unsigned append_6ghz_ies(uint8_t *frame,unsigned length)
{
    static const uint8_t ies[]={
        221,24,0,0x50,0xf2,2,1,1,0,0,
        0x03,0xa4,0,0,0x27,0xa4,0,0,0x42,0x43,94,0,0x62,0x32,47,0,
        255,22,35, 0,0,0,8,0,0, 4,0x20,0,0,0,0,0,0,0,0,0, 0xfe,0xff,0xfd,0xff,
        255,12,36, 0,0,2,7,0xfc,0xff, TEST_CHANNEL,2,7,0,6,
        255,3,59, 0x1c,0,
        195,4,0x12, 34,18,4, /* default-client EIRP at 20/40/80 MHz */
        195,2,0x18, 247,     /* default-client PSD -4.5 dBm/MHz */
        32,1,1,
    };
    memcpy(frame+length,ies,sizeof(ies));
    return length+sizeof(ies);
}
#else
enum { TEST_FREQUENCY=5180, TEST_CHANNEL=36 };
#endif
#ifdef WCN_TEST_HT
static atomic_uint ht_start, ht_peer, ba_start, ba_stop, ba_response;
static const uint8_t ht_ies[] = {
  45,26,0x21,0,0x0f,0xff,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,
  61,22,36,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  221,24,0,0x50,0xf2,2,1,1,0,0,
  0x03,0xa4,0,0,0x27,0xa4,0,0,0x42,0x43,94,0,0x62,0x32,47,0,
};
static unsigned test_mode=WCN_MODE_11NA_HT20, test_center=5180, test_width=20;
static unsigned append_ht_ies(uint8_t *frame,unsigned length)
{
    memcpy(frame+length,ht_ies,sizeof(ht_ies));
#ifdef WCN_TEST_VHT
    static const uint8_t vht_ies[]={
        191,12,0x30,0,0x80,0x03,0xfe,0xff,0x2c,1,0xfd,0xff,0xc8,0,
        192,5,1,42,0,0xfc,0xff,
    };
    frame[length+2]|=2; /* AP supports 20/40. */
    frame[length+31]=5; /* Upper secondary channel, HT40 operation. */
    memcpy(frame+length+sizeof(ht_ies),vht_ies,sizeof(vht_ies));
    length+=sizeof(vht_ies);
#endif
#ifdef WCN_TEST_HE
    static const uint8_t he_ies[]={
        255,24,35, 0,0,0,8,0,0, 4,0x20,0,0,0,0,0x80,0,0,0,0,
        0xfe,0xff,0xfd,0xff, 8,0x15,
        255,10,36, 0,0x40,0,7,0xfc,0xff, 1,42,0,
    };
    memcpy(frame+length+sizeof(ht_ies),he_ies,sizeof(he_ies));
    length+=sizeof(he_ies);
#endif
    return length+sizeof(ht_ies);
}
#endif
static int sockets[2];static atomic_bool running=true;static atomic_uint ethernet_received;static atomic_uint auth,assoc,tx_data;
static const uint8_t station[]={2,0,0,0,0,1},ap[]={2,0,0,0,0,2},remote[]={2,0,0,0,0,3};
extern uintptr_t rtw88_kfree_min_addr;
static unsigned get(const void *v){unsigned n;memcpy(&n,v,4);return n;}
static void put(void *v,unsigned n){memcpy(v,&n,4);}
#ifdef WCN_TEST_TRANSPORT_STALL
static atomic_bool command_stalled, release_command;
ssize_t __real_write(int fd,const void *p,size_t length);
ssize_t __wrap_write(int fd,const void *p,size_t length)
{
    const uint8_t *bytes=p;
    if (length==36 && get(bytes+4)==A20_WCN_WMI_SEND &&
        get(bytes+16)==0x5008 && get(bytes+32)==0x12345678 && !atomic_load(&release_command)) {
        atomic_store(&command_stalled,true);
        errno=EAGAIN;
        return -1;
    }
    return __real_write(fd,p,length);
}
static void *blocked_command(void *context)
{
    uint8_t p[32];
    int n=wcn_vdev_parameter(p,sizeof(p),0,1,0x12345678);
    assert(n==20 && !wcn_transport_command(context,p,n));
    return NULL;
}
#endif
int __wrap_open(const char *name,int flags,...){assert(!strcmp(name,"/dev/wcn7850"));(void)flags;return fcntl(sockets[1],F_DUPFD_CLOEXEC,0);}
int __wrap_ioctl(int fd,unsigned long request,...){(void)fd;va_list a;va_start(a,request);struct a20_wcn_info *i=va_arg(a,void*);va_end(a);assert(request==A20_WCN_INFO_RADIO_BANDS);memset(i,0,sizeof(*i));i->version=1;i->ready=1;i->rf_chains=2;i->htt_major=3;
#ifdef WCN_TEST_6GHZ
 i->he[1]=A20_WCN_HE_AVAILABLE|A20_WCN_HE_WIDE|A20_WCN_HE_LDPC;
 i->min_6ghz=5935;i->max_6ghz=7115;
#endif
#ifdef WCN_TEST_HT
 i->ht20[1]=A20_WCN_HT20|A20_WCN_HT20_SGI|A20_WCN_HT20_LDPC;
#ifdef WCN_TEST_VHT
 i->vht5=A20_WCN_VHT5_AVAILABLE|0x30U;
#ifdef WCN_TEST_HE
 i->he[1]=A20_WCN_HE_AVAILABLE|A20_WCN_HE_WIDE|A20_WCN_HE_LDPC;
#endif
#endif
#endif
 memcpy(i->mac,station,6);return 0;}
static void emit(unsigned type,unsigned id,const void *p,unsigned n){uint8_t bytes[4112];struct a20_wcn_message h={.version=1,.type=type,.length=n,.identifier=id};memcpy(bytes,&h,16);memcpy(bytes+16,p,n);assert(send(sockets[0],bytes,n+16,0)==(ssize_t)(n+16));}
static void wmi(unsigned event,unsigned tag,const void *p,unsigned n){uint8_t bytes[4096]={0};put(bytes,event);put(bytes+4,tag<<16|n);memcpy(bytes+8,p,n);emit(A20_WCN_WMI_EVENT,0,bytes,n+8);}
static void management_signal(const uint8_t *p,unsigned n,unsigned status,unsigned snr){uint8_t bytes[1024]={0};struct wcn_ath12k_wmi_mgmt_rx_params hdr={.channel=TEST_CHANNEL,.buf_len=n,.status=status,.rssi=-99,.snr=snr,.pdev_id=1,.chan_freq=TEST_FREQUENCY};put(bytes,0x7001);put(bytes+4,44U<<16|sizeof(hdr));memcpy(bytes+8,&hdr,sizeof(hdr));unsigned at=8+sizeof(hdr),aligned=(n+3)&~3U;put(bytes+at,17U<<16|aligned);memcpy(bytes+at+4,p,n);emit(A20_WCN_WMI_EVENT,0,bytes,at+4+aligned);}
static void management_status(const uint8_t *p,unsigned n,unsigned status){management_signal(p,n,status,55);}
static void management(const uint8_t *p,unsigned n){management_status(p,n,0);}
static unsigned frame(uint8_t *p,unsigned subtype){memset(p,0,128);p[0]=subtype;memcpy(p+4,station,6);memcpy(p+10,ap,6);memcpy(p+16,ap,6);return 24;}
#ifdef WCN_TEST_WPA3
static const uint8_t rsn[]={48,26,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,8,0xc0,0,0,0,0,15,172,6};
#elif defined(WCN_TEST_PMF)
static const uint8_t rsn[]={48,26,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0xc0,0,0,0,0,15,172,6};
#else
static const uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
#endif
static void beacon(void){
 uint8_t beacon[256];frame(beacon,0x80);beacon[32]=100;beacon[34]=17;
 const uint8_t ies[]={0,11,'S','u','r','f','a','c','e','-','n','e','t'
#ifndef WCN_TEST_6GHZ
                      ,1,8,12,18,24,36,48,72,96,108
#endif
 };
 memcpy(beacon+36,ies,sizeof(ies));memcpy(beacon+36+sizeof(ies),rsn,sizeof(rsn));unsigned total=36+sizeof(ies)+sizeof(rsn);
#ifdef WCN_TEST_H2E
#ifdef WCN_TEST_6GHZ
 if (!no_h2e) {
#endif
 const uint8_t rsnx[]={244,1,0x20};memcpy(beacon+total,rsnx,sizeof(rsnx));total+=sizeof(rsnx);
#ifdef WCN_TEST_6GHZ
 }
#endif
#endif

#ifdef WCN_TEST_HT
 total=append_ht_ies(beacon,total);
#endif
#ifdef WCN_TEST_6GHZ
 total=append_6ghz_ies(beacon,total);
#endif
 management(beacon,total);
#ifdef WCN_TEST_TRANSPORT_STALL
 /* A stronger unrelated open AP with the same SSID. */
 beacon[15]++;
 beacon[21]++;
 beacon[34]=1;
 management_signal(beacon,36+sizeof(ies),0,75);
#endif
}
static void scan(unsigned id){uint8_t status[28]={0};put(status,1);put(status+12,1);put(status+16,id);wmi(0x3001,36,status,28);beacon();put(status,2);wmi(0x3001,36,status,28);}
static uint8_t expected[46],pmk[32],kck[16],kek[16],tk[16];
#ifdef WCN_TEST_PMF
static atomic_uint pmf_response,pmf_query,igtk_installed,igtk_removed;
static bool omit_igtk;
static void hw_pmf_status(unsigned action,const uint8_t token[2],unsigned pn,unsigned status){
 uint8_t body[128];frame(body,0xd0);body[1]=0x40;body[24]=pn;body[27]=0x20;
 body[32]=8;body[33]=action;memcpy(body+34,token,2);
 /* WMI status success means firmware already authenticated/decrypted CCMP;
  * robust management still includes the IV and MIC space, as in Linux. */
 management_status(body,44,status);
}
static void hw_pmf(unsigned action,const uint8_t token[2],unsigned pn){hw_pmf_status(action,token,pn,0);}
static unsigned append_igtk(uint8_t *data,unsigned id,unsigned sequence,uint8_t marker)
{
    const uint8_t header[]={0xdd,28,0,15,172,9};
    memcpy(data,header,sizeof(header));
    memset(data+6,0,24);
    data[6]=id;
    data[8]=sequence;
    memset(data+14,marker,16);
    return 30;
}
static void broadcast_disassoc(unsigned id,unsigned sequence,uint8_t marker,bool bad_mic)
{
    uint8_t packet[128];
    frame(packet,0xa0);
    memset(packet+4,0xff,6);
    packet[24]=8;
    uint8_t *mmie=packet+26;
    mmie[0]=76;
    mmie[1]=16;
    mmie[2]=id;
    mmie[4]=sequence;
    uint8_t key[16],mic[16],message[40]={0};
    memset(key,marker,16);
    memcpy(message,packet,2);
    memcpy(message+2,packet+4,18);
    memcpy(message+20,packet+24,20);
    rtw89_aes_cmac(key,message,sizeof(message),mic);
    if (bad_mic)
        mic[0]^=1;
    memcpy(mmie+10,mic,8);
    management(packet,44);
}
#endif
static atomic_uint handshake,installed,group_ack,gtk_marker=0x33;
static void key_frame(unsigned info,const uint8_t *kd,unsigned kdlen,unsigned replay){
 info=(info&~7U)|KEY_VERSION;
 uint8_t native[400]={0},mic[20];unsigned wrapped=info&0x1000?kdlen+8:kdlen;
 native[0]=8;native[1]=2;memcpy(native+4,station,6);memcpy(native+10,ap,6);memcpy(native+16,ap,6);memcpy(native+24,"\xaa\xaa\x03\x00\x00\x00\x88\x8e",8);
 uint8_t *e=native+32,*k=e+4;e[0]=2;e[1]=3;e[2]=(95+wrapped)>>8;e[3]=95+wrapped;
 k[0]=2;k[1]=info>>8;k[2]=info;k[4]=16;k[12]=replay;memset(k+13,0x5a,32);k[93]=wrapped>>8;k[94]=wrapped;
 if(info&0x1000)rtw89_aes_wrap(kek,kd,kdlen,k+95);else if(kdlen)memcpy(k+95,kd,kdlen);
 if(info&0x100){
#ifdef WCN_TEST_WPA3
 rtw89_aes_cmac(kck,e,99+wrapped,mic);
#else
 rtw89_hmac_sha1(kck,16,e,99+wrapped,mic);
#endif
 memcpy(k+77,mic,16);}
 unsigned length=32+99+wrapped;uint8_t payload[12+400+400]={0};struct a20_wcn_rx *m=(void*)payload;m->payload_offset=400;m->payload_bytes=length;m->frequency=TEST_FREQUENCY;m->decapsulation=1;
 struct wcn_hal_rx_desc_wcn7850 *d=(void*)m->packet;d->msdu_end.info10=length;d->msdu_end.info11=1<<8;d->msdu_end.info13=1<<6;d->msdu_end.info14=(1U<<31)|(1U<<10);d->mpdu_start.info4=1;d->mpdu_start.frame_ctrl=0x208;
 memcpy(m->packet+400,native,length);emit(A20_WCN_RX_FRAME,0,payload,12+400+length);
}
static void check_key(const uint8_t *e,unsigned length){
 assert(length>=99);unsigned info=(e[5]<<8|e[6])|2U;assert(((e[5]<<8|e[6])&7U)==KEY_VERSION);uint8_t copy[300],mic[20];assert(length<=sizeof(copy));
 if(info==0x010a){
  uint8_t input[76],ptk[48],anonce[32];memset(anonce,0x5a,32);memcpy(input,station,6);memcpy(input+6,ap,6);
  const uint8_t *snonce=e+4+13;bool less=memcmp(anonce,snonce,32)<0;memcpy(input+12,less?anonce:snonce,32);memcpy(input+44,less?snonce:anonce,32);

#ifdef WCN_TEST_WPA3
  rtw89_kdf_sha256(pmk,32,"Pairwise key expansion",input,sizeof(input),ptk,48);
#else
  rtw89_sha1_prf(pmk,32,"Pairwise key expansion",input,sizeof(input),ptk,48);
#endif
  memcpy(kck,ptk,16);memcpy(kek,ptk+16,16);memcpy(tk,ptk+32,16);
 }
 memcpy(copy,e,length);memset(copy+4+77,0,16);
#ifdef WCN_TEST_WPA3
 rtw89_aes_cmac(kck,copy,length,mic);
#else
 rtw89_hmac_sha1(kck,16,copy,length,mic);
#endif
 assert(!memcmp(mic,e+4+77,16));
 if(info==0x010a){
  uint8_t kd[96]={0};
  unsigned bytes=sizeof(rsn)+24;
  memcpy(kd,rsn,sizeof(rsn));
  memcpy(kd+sizeof(rsn),"\xdd\x16\x00\x0f\xac\x01\x01\x00",8);
  memset(kd+sizeof(rsn)+8,0x33,16);
#ifdef WCN_TEST_PMF
  if (!omit_igtk)
      bytes+=append_igtk(kd+bytes,4,5,0x66);
#endif
  unsigned aligned=(bytes+7)&~7U;
  if(aligned>bytes)kd[bytes]=0xdd;
  key_frame(0x13ca,kd,aligned,2);
 }
 else if(info==0x030a)atomic_store(&handshake,1);
 else{assert(info==0x0302);atomic_fetch_add(&group_ack,1);}
}

static void receive_data(unsigned keyid,unsigned pn,bool multicast){uint8_t input[12+400+64]={0};struct a20_wcn_rx *m=(void*)input;m->payload_offset=400;m->payload_bytes=64;m->frequency=TEST_FREQUENCY;m->decapsulation=1;m->decrypted=1;
 struct wcn_hal_rx_desc_wcn7850 *d=(void*)m->packet;d->msdu_end.info10=64;d->msdu_end.info11=1<<8;d->msdu_end.info13=1<<6;d->msdu_end.info14=1U<<31;d->mpdu_start.info4=1|(1<<9);d->mpdu_start.info2=6<<2;d->mpdu_start.pn[0]=pn;d->mpdu_start.info5=keyid;d->mpdu_start.frame_ctrl=0x4208;
 uint8_t *body=m->packet+400;body[0]=8;body[1]=0x42;memcpy(body+4,station,6);memcpy(body+10,ap,6);memcpy(body+16,remote,6);uint8_t snap[]={0xaa,0xaa,3,0,0,0,8,0};memcpy(body+24,snap,8);for(unsigned i=0;i<32;i++)body[32+i]=i;
 if(multicast)memset(body+4,0xff,6);memcpy(expected,body+4,6);memcpy(expected+6,remote,6);expected[12]=8;expected[13]=0;memcpy(expected+14,body+32,32);emit(A20_WCN_RX_FRAME,0,input,sizeof(input));}
static void *firmware(void *context){(void)context;uint8_t bytes[4112];while(atomic_load(&running)){
 ssize_t n=recv(sockets[0],bytes,sizeof(bytes),0);if(n<0&&(errno==EAGAIN||errno==EINTR)){usleep(1000);continue;}if(n<=0)break;assert(n>=16);struct a20_wcn_message *m=(void*)bytes;assert(m->length==(unsigned)n-16);
 if(m->type==A20_WCN_WMI_SEND){unsigned command=get(m->payload);int result=0;emit(A20_WCN_RESULT,m->identifier,&result,4);
  if(command==0x3001)scan(get(m->payload+8));
#ifdef WCN_TEST_6GHZ
  else if(command==0x3003) {
   const struct wcn_ath12k_wmi_channel_params *list=(const void *)(m->payload+24);
   assert(list[1].mhz==TEST_FREQUENCY && list[1].info==((1U<<7)|(1U<<17)|(1U<<18)));
   assert((list[1].reg_info_1>>16)==20);
  }else if(command==0x502b) {
   unsigned count=width_6ghz/20;
   assert(m->length==28+count*12 && get(m->payload+4)==((0x3b5U<<16)|16U));
   assert(get(m->payload+12)==1 && get(m->payload+16)==(width_6ghz==80?2U:9U));
   assert(!get(m->payload+20));
   assert(get(m->payload+24)==((18U<<16)|(count*12)));
   for(unsigned i=0;i<count;i++) {
    const uint8_t *level=m->payload+28+i*12;
    assert(get(level)==((0x3b6U<<16)|8U));
    assert(get(level+4)==(count==1?TEST_FREQUENCY:5955)+20*i);
    assert((int32_t)get(level+8)==-5);
   }
   atomic_fetch_add(&tpc_commands,1);
  }
#endif
  else if(command==0x5003){
#ifdef WCN_TEST_6GHZ
   const uint8_t *channel=m->payload+4+sizeof(struct wcn_wmi_vdev_start_request_cmd);
   assert(get(channel+4)==TEST_FREQUENCY && get(channel+8)==center_6ghz);
   unsigned mode=width_6ghz==80?WCN_MODE_HE80:width_6ghz==40?WCN_MODE_HE40:WCN_MODE_HE20;
   assert(get(channel+16)==(mode|(1U<<17)));
#endif
#ifdef WCN_TEST_HT
   const uint8_t *channel=m->payload+4+sizeof(struct wcn_wmi_vdev_start_request_cmd);
   assert(get(channel+4)==5180&&get(channel+8)==test_center);
   unsigned bits=get(channel+16);
   assert((bits&0x3f)==test_mode&&(bits&0x800));
#ifdef WCN_TEST_VHT
   assert(bits&0x1000);
   assert(((bits>>6)&1U)==(test_width==40));
   assert(((get(channel+20)>>8)&255U)==18);
#ifdef WCN_TEST_HE
   assert(bits&(1U<<17));
#endif
#endif
   atomic_fetch_add(&ht_start,1);
#endif
   uint8_t reply[40]={0};wmi(0x5001,40,reply,40);}
  else if(command==0x6001){struct a20_wcn_peer peer={.flags=1,.id=21,.ast_index=10,.ast_hash=3};memcpy(peer.mac,ap,6);emit(A20_WCN_PEER_READY,1,&peer,sizeof(peer));}
  else if(command==0x6005){
#ifdef WCN_TEST_6GHZ
   const struct wcn_wmi_peer_assoc_complete_cmd *c=(const void*)(m->payload+4);
   assert(c->peer_he_caps_6ghz==0x1c && c->peer_he_mcs==1);
   assert(c->peer_max_mpdu==131071 && c->peer_mpdu_density==2);
   assert(!c->peer_ht_caps && !c->peer_vht_caps && !c->num_peer_ht_rates);
   assert((c->peer_flags&(0x08000000U|0x400U|2U))==(0x08000000U|0x400U|2U));
   assert(!!(c->peer_flags&0x04000000U)==(width_6ghz==80));
#endif
#ifdef WCN_TEST_HT
   const struct wcn_wmi_peer_assoc_complete_cmd *c=(const void*)(m->payload+4);
   assert(c->peer_phymode==test_mode&&c->peer_nss==1&&c->num_peer_ht_rates==8);
   assert((c->peer_flags&0x11002)==0x11002&&c->peer_mpdu_density==1);
   assert(c->peer_rate_caps==(test_width>=40?14:12));
   const uint8_t *ht=(const uint8_t*)(c+1)+4+((c->num_peer_legacy_rates+3)&~3U);
   assert(get(ht)==((17U<<16)|8));
   for(unsigned i=0;i<8;i++)assert(ht[4+i]==i);
#ifdef WCN_TEST_VHT
   assert(c->peer_flags&0x02000000U);
   assert(!!(c->peer_flags&0x04000000U)==(test_width==80));
   assert(!!(c->peer_flags&0x2000U)==(test_width>=40));
   assert(get(ht+12)==((102U<<16)|20));
   assert(get(ht+16)==200&&get(ht+20)==0x0100fffd);
   assert(get(ht+24)==300&&get(ht+28)==0xfffe&&get(ht+32)==255);
#ifdef WCN_TEST_HE
   assert(c->peer_max_mpdu==2097151U&&(c->peer_flags&0x400U));
   assert(c->peer_he_mcs==1&&c->peer_he_ops==0x4000U);
   assert(c->peer_he_cap_info==0x08000000U&&c->peer_he_cap_phy[0]==0x2004U);
   assert(c->peer_ppet.numss_m1==0&&c->peer_ppet.ru_info==1&&c->peer_ppet.ppet16_ppet8_ru3_ru0[0]==0x2aU);
   assert(get(ht+36)==((18U<<16)|12)&&get(ht+40)==((645U<<16)|8));
   assert(get(ht+44)==0xfffe&&get(ht+48)==0xfffd);
#else
   assert(c->peer_max_mpdu==1048575U);
#endif
#else
   assert(c->peer_max_mpdu==65535);
#endif
   atomic_fetch_add(&ht_peer,1);
#endif
  }
  else if(command==0x5005){key_frame(0x008a,NULL,0,1);}
  else if(command==0x5009){
   const struct wcn_wmi_vdev_install_key_cmd *c=(const void*)(m->payload+4);
   const uint8_t *key=(const uint8_t *)(c+1)+4;
#ifdef WCN_TEST_PMF
   if(c->key_idx==4||c->key_idx==5){
    assert(c->key_flags==1);
    if(c->key_cipher){
     assert(c->key_cipher==7&&c->key_len==16&&atomic_load(&installed)>=2);
     for(unsigned i=0;i<16;i++)assert(key[i]==(c->key_idx==4?0x66:0x77));
     atomic_fetch_add(&igtk_installed,1);
    }else{
     assert(!c->key_len);
     atomic_fetch_add(&igtk_removed,1);
    }
   }else
#endif
   if(c->key_cipher){
    assert(c->key_cipher==4&&c->key_len==16);
    if(!c->key_flags)assert(!memcmp(key,tk,16));
    else for(unsigned i=0;i<16;i++)assert(key[i]==atomic_load(&gtk_marker));
    atomic_fetch_add(&installed,1);
   }
   uint8_t reply[24]={0};memcpy(reply+4,ap,6);put(reply+12,c->key_idx);
   put(reply+16,c->key_flags);wmi(0x5003,42,reply,24);
  }
  else if(command==0x6002){uint8_t reply[12]={0};memcpy(reply+4,ap,6);wmi(0x6007,451,reply,12);}
  else if(command==0x5006){unsigned zero=0;wmi(0x5002,41,&zero,4);}
  else if(command==0x5002){unsigned zero=0;wmi(0x5006,450,&zero,4);}
 }else if(m->type==A20_WCN_REORDER){
  assert(m->length==sizeof(struct a20_wcn_reorder)&&(m->identifier&1U));const struct a20_wcn_reorder *r=(const void*)m->payload;
  assert(r->peer==21&&r->vdev==0&&r->tid==3);
#ifdef WCN_TEST_HT
  if(r->window==1){assert(!r->ssn&&!r->flags);atomic_fetch_add(&ba_stop,1);}
  else atomic_fetch_add(&ba_start,1);
#endif
  if(r->window!=1)assert(r->window==64&&r->ssn==4090&&r->flags==A20_WCN_REORDER_SET_SSN);
  int result=r->generation==1?0:-ESTALE;usleep(20000);emit(A20_WCN_RESULT,m->identifier,&result,4);
 }else if(m->type==A20_WCN_TX_SEND){const struct a20_wcn_tx *t=(void*)m->payload;int result=0;unsigned ack=1;emit(A20_WCN_RESULT,m->identifier,&result,4);emit(A20_WCN_TX_DONE,m->identifier,&ack,4);
  if(t->flags&1){uint8_t reply[256];if(t->frame[0]==0xb0){
#ifdef WCN_TEST_WPA3
   uint8_t response[512]={0};frame(response,0xb0);response[24]=3;assert(t->frame[24]==3);
#ifdef WCN_TEST_6GHZ
   assert(atomic_load(&tpc_commands)>0 && t->frequency==TEST_FREQUENCY);
#endif
   if(t->frame[26]==1){assert(!ap_sae);bool h2e=t->frame[28]==126;
#ifdef WCN_TEST_H2E
    assert(h2e);
#else
    assert(!h2e);
#endif
    ap_sae=rtw89_sae_begin(ap,station,(const uint8_t*)"Surface-net",11,(const uint8_t*)"correct horse battery",21,h2e);assert(ap_sae);
    int len=rtw89_sae_write_commit(ap_sae,NULL,0,response+30,sizeof(response)-30);assert(len>0);
    assert(!rtw89_sae_rx_commit(ap_sae,t->frame+30,m->length-sizeof(*t)-30));response[26]=1;response[28]=h2e?126:0;management(response,30+len);
   }else{assert(t->frame[26]==2&&ap_sae);assert(!rtw89_sae_rx_confirm(ap_sae,t->frame+30,m->length-sizeof(*t)-30));
    uint8_t pmkid[16];rtw89_sae_keys(ap_sae,pmk,pmkid);int len=rtw89_sae_write_confirm(ap_sae,response+30,sizeof(response)-30);assert(len>0);
    response[26]=2;management(response,30+len);rtw89_sae_end(ap_sae);ap_sae=NULL;atomic_fetch_add(&auth,1);}
#else
   atomic_fetch_add(&auth,1);frame(reply,0xb0);reply[26]=2;management(reply,30);
#endif
  }
#ifdef WCN_TEST_PMF
  else if(t->frame[0]==0xd0&&(t->frame[1]&0x40)){
   assert(m->length-sizeof(*t)==44&&t->frame[27]==0x20&&t->frame[32]==8);
   for(unsigned i=36;i<44;i++)assert(!t->frame[i]); /* FW fills the MIC. */
   if(t->frame[33]==1){assert(t->frame[34]==0x12&&t->frame[35]==0x34);atomic_fetch_add(&pmf_response,1);}
   else{assert(t->frame[33]==0);atomic_fetch_add(&pmf_query,1);hw_pmf(1,t->frame+34,13);}
  }
#endif

#ifdef WCN_TEST_HT
  else if(t->frame[0]==0xd0&&t->frame[24]==3&&t->frame[25]==1){
   assert(t->frame[26]==9&&!t->frame[27]&&!t->frame[28]&&atomic_load(&ba_start));
   atomic_fetch_add(&ba_response,1);
  }
#endif
  else if(t->frame[0]==0){atomic_fetch_add(&assoc,1);frame(reply,0x10);reply[24]=17;reply[28]=1;reply[29]=0xc0;
#ifdef WCN_TEST_6GHZ
   unsigned len=append_6ghz_ies(reply,30);
#else
   const uint8_t rates[]={1,8,12,18,24,36,48,72,96,108};memcpy(reply+30,rates,sizeof(rates));unsigned len=30+sizeof(rates);
#endif
#ifdef WCN_TEST_HT
   len=append_ht_ies(reply,len);
#endif
   management(reply,len);}}
  else if(t->frame[0]==0x48){assert(m->length-sizeof(*t)==24);}
  else if(t->frame[30]==0x88&&t->frame[31]==0x8e){unsigned info=t->frame[37]<<8|t->frame[38];assert(!!(t->frame[1]&0x40)==((info|2U)==0x0302));check_key(t->frame+32,m->length-sizeof(*t)-32);}
  else{assert(t->ast==10&&t->hash==3&&t->pdev==0);assert(t->frame[0]==8&&t->frame[1]==0x41&&!memcmp(t->frame+4,ap,6)&&!memcmp(t->frame+10,station,6)&&!memcmp(t->frame+16,remote,6));atomic_fetch_add(&tx_data,1);}
 }else if(m->type==A20_WCN_ETHERNET_RX){assert(m->length==sizeof(expected)&&!memcmp(m->payload,expected,sizeof(expected)));atomic_fetch_add(&ethernet_received,1);}
 }
 return NULL;}
static void event(void *ctx,unsigned type,uint32_t id,const void *p,size_t n){(void)ctx;wcn_station_event(type,id,p,n);}
int main(int argc,char **argv){
 struct wcn_channel channels[4]={{.frequency=TEST_FREQUENCY,.center=TEST_FREQUENCY,.maximum_power=20,.regulatory_power=20}};
 int channel_count=1;
#ifdef WCN_TEST_6GHZ
 assert(argc==2);
 no_h2e=!strcmp(argv[1],"no-h2e");
 width_6ghz=no_h2e?80:atoi(argv[1]);
 assert(width_6ghz==20 || width_6ghz==40 || width_6ghz==80);
 center_6ghz=width_6ghz==80?5985:width_6ghz==40?5965:TEST_FREQUENCY;
 struct wcn_regulatory domain={0};
 domain.client_6ghz[WCN_6GHZ_INDOOR_AP]=(struct wcn_6ghz_client_rules){
    .count=1,.maximum_bandwidth=width_6ghz,
    .rule={{.start=5945,.end=6025,.bandwidth=width_6ghz,.power=24,.psd=true,.psd_power=-3}},
 };
 channel_count=wcn_regulatory_channels_6ghz(&domain,WCN_6GHZ_INDOOR_AP,5955,6015,channels,4);
 assert(channel_count==4);
#elif defined(WCN_TEST_VHT)
 assert(argc==2);
 unsigned max_width=atoi(argv[1]);
 assert(max_width==20||max_width==40||max_width==80);
 test_width=max_width;
#ifdef WCN_TEST_HE
 test_mode=max_width==80?WCN_MODE_HE80:max_width==40?WCN_MODE_HE40:WCN_MODE_HE20;
#else
 test_mode=max_width==80?WCN_MODE_VHT80:max_width==40?WCN_MODE_VHT40:WCN_MODE_VHT20;
#endif
 test_center=max_width==80?5210:max_width==40?5190:5180;
 struct wcn_regulatory domain={.count=1,.rule={{.start=5170,.end=5250,.bandwidth=max_width,.power=18}}};
 channel_count=wcn_regulatory_channels(&domain,channels,4);
 assert(channel_count==4);
#else
 (void)argc;(void)argv;
#ifdef WCN_TEST_PMF
 omit_igtk=argc==2&&!strcmp(argv[1],"no-igtk");
#endif
#endif
 rtw88_kfree_min_addr=0;rtw89_pbkdf2_sha1((const uint8_t*)"correct horse battery",21,(const uint8_t*)"Surface-net",11,4096,pmk,32);assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,sockets));pthread_t fw;assert(!pthread_create(&fw,NULL,firmware,NULL));struct wcn_transport *transport;struct a20_wcn_info info;assert(!wcn_transport_open(&transport,event,NULL,&info));
 assert(!wcn_station_construct(transport,&info,channels,channel_count,NULL,NULL));assert(!wcn_station_up());assert(!wcn_station_scan(NULL,0));for(unsigned i=0;i<500&&wcn_station_scanning()==1;i++)usleep(10000);assert(!wcn_station_scanning());struct wcn_network network[2];
#ifdef WCN_TEST_TRANSPORT_STALL
 assert(wcn_station_networks(network,2)==2 && network[1].signal==-20 && !network[1].security);
#else
 assert(wcn_station_networks(network,2)==1);
#endif
 assert(network[0].signal==-40&&network[0].ssid_length==11&&!memcmp(network[0].ssid,"Surface-net",11));
#ifdef WCN_TEST_6GHZ
 assert(network[0].frequency==TEST_FREQUENCY);
 if (no_h2e) {
   assert(wcn_station_join((const uint8_t*)"Surface-net",11,(const uint8_t*)"correct horse battery",21)==-EOPNOTSUPP);
   assert(!atomic_load(&tpc_commands) && !atomic_load(&auth));
   puts("PASS: 6 GHz association without SAE H2E is refused before channel activation");
   goto shutdown_station;
 }
#endif
 assert(!wcn_station_join((const uint8_t*)"Surface-net",11,(const uint8_t*)"correct horse battery",21));
 struct wcn_station_status status={0};
 for(unsigned i=0;i<500;i++){
  wcn_station_status(&status);
  if((status.authorized&&atomic_load(&handshake))||status.error)break;
  usleep(10000);
 }
#ifdef WCN_TEST_PMF
 if(omit_igtk){
  assert(!status.authorized&&status.error==-EPROTO&&!atomic_load(&installed)&&!atomic_load(&igtk_installed));
  puts("PASS: PMF association without an authenticated IGTK is rejected");
  goto shutdown_station;
 }
 assert(atomic_load(&igtk_installed)==1);
#endif
 assert(status.authorized&&status.state==WCN_STATION_CONNECTED&&atomic_load(&auth)&&atomic_load(&assoc));
 assert(atomic_load(&handshake)&&atomic_load(&installed)==2);puts("PASS: real WCN station adapter and Legion MLME complete selected SAE/PSK and four-way authentication against a simulated AP; PTK/GTK and EAPOL MICs verified");
#ifdef WCN_TEST_TRANSPORT_STALL
 pthread_t blocked;
 assert(!pthread_create(&blocked,NULL,blocked_command,transport));
 for (unsigned i=0;i<500 && !atomic_load(&command_stalled);i++)usleep(1000);
 assert(atomic_load(&command_stalled));
#endif
 uint8_t ethernet[46]={0};memcpy(ethernet,remote,6);memcpy(ethernet+6,station,6);ethernet[12]=8;for(unsigned i=14;i<sizeof(ethernet);i++)ethernet[i]=i;emit(A20_WCN_ETHERNET_TX,0,ethernet,sizeof(ethernet));receive_data(0,1,false);
#ifdef WCN_TEST_TRANSPORT_STALL
 for (unsigned i=0;i<500 && !atomic_load(&ethernet_received);i++)usleep(1000);
 assert(atomic_load(&ethernet_received));
 atomic_store(&release_command,true);
 assert(!pthread_join(blocked,NULL));
 puts("PASS: a full command queue cannot drop or delay an unrelated Ethernet RX");
#endif
 for(unsigned i=0;i<500&&(!atomic_load(&tx_data)||!atomic_load(&ethernet_received));i++)usleep(10000);assert(atomic_load(&tx_data)&&atomic_load(&ethernet_received));puts("PASS: authenticated Ethernet TX/RX traverses the real station queues, WCN frame conversion and broker message transport");


#ifdef WCN_TEST_PMF
 const uint8_t token[]={0x12,0x34};hw_pmf(0,token,10);
 for(unsigned i=0;i<500&&!atomic_load(&pmf_response);i++){if(!(i%50))beacon();usleep(10000);}
 assert(atomic_load(&pmf_response)==1);hw_pmf(0,token,10);usleep(50000);assert(atomic_load(&pmf_response)==1);
 hw_pmf_status(0,token,11,0x08);hw_pmf_status(0,token,11,0x10);usleep(50000);assert(atomic_load(&pmf_response)==1);
 hw_pmf(0,token,11);for(unsigned i=0;i<500&&atomic_load(&pmf_response)<2;i++)usleep(10000);assert(atomic_load(&pmf_response)==2);
 uint8_t forged[128];frame(forged,0xc0);forged[24]=6;management(forged,26);
 for(unsigned i=0;i<500&&!atomic_load(&pmf_query);i++){if(!(i%50))beacon();usleep(10000);}
 assert(atomic_load(&pmf_query)==1);usleep(100000);wcn_station_status(&status);assert(status.authorized&&!status.error);
 puts("PASS: firmware-decrypted protected management reaches station; decrypt/MIC failures and replays are rejected and unprotected deauth triggers a protected SA Query");
#endif

#ifdef WCN_TEST_HT
 assert(atomic_load(&ht_start)==1&&atomic_load(&ht_peer)==1);
 uint8_t request[128];frame(request,0xd0);request[24]=3;request[25]=0;request[26]=9;
 unsigned ba_params=(64<<6)|(3<<2)|2, ssn=4090<<4;
 request[27]=ba_params;request[28]=ba_params>>8;request[31]=ssn;request[32]=ssn>>8;
 management(request,33);
 for(unsigned i=0;i<500&&!atomic_load(&ba_response);i++)usleep(10000);
 assert(atomic_load(&ba_response)==1&&atomic_load(&ba_start)==1);
 puts("PASS: negotiated VDEV/peer rates and accepted ADDBA after the RX reorder update");
#else
 struct a20_wcn_reorder reorder={.generation=1,.peer=21,.window=64,.ssn=4090,.tid=3,.flags=A20_WCN_REORDER_SET_SSN};
 assert(!wcn_transport_reorder(transport,&reorder));reorder.generation=2;assert(wcn_transport_reorder(transport,&reorder)==-ESTALE);
 puts("PASS: actual station transport waits for RX-reorder control results and preserves stale-generation errors");
#endif
 /* Group rekey: first rotate to another key slot, then replace the old slot.
  * A multicast PN is independent from the unicast PN under the pairwise key. */
 for(unsigned round=0;round<2;round++){
  unsigned id=round?1:2,marker=round?0x55:0x44;uint8_t kd[24]={0xdd,22,0,15,172,1};
  kd[6]=id;memset(kd+8,marker,16);atomic_store(&gtk_marker,marker);
  key_frame(0x1382,kd,sizeof(kd),3+round);
  for(unsigned i=0;i<500&&(atomic_load(&group_ack)<round+1||atomic_load(&installed)<round+3);i++)usleep(10000);
  assert(atomic_load(&group_ack)==round+1&&atomic_load(&installed)==round+3);
  receive_data(id,1,true);
  for(unsigned i=0;i<500&&atomic_load(&ethernet_received)<round+2;i++)usleep(10000);
  assert(atomic_load(&ethernet_received)==round+2);
  receive_data(id,1,true);usleep(50000);assert(atomic_load(&ethernet_received)==round+2);
 }
 puts("PASS: group-key rotation and replacement preserve multicast reception and reject repeated packet numbers");
#ifdef WCN_TEST_PMF
 uint8_t management_key[32]={0};
 management_key[append_igtk(management_key,5,7,0x77)]=0xdd;
 key_frame(0x1382,management_key,sizeof(management_key),5);
 for(unsigned i=0;i<500&&atomic_load(&group_ack)<3;i++)usleep(10000);
 assert(atomic_load(&group_ack)==3&&atomic_load(&installed)==4&&atomic_load(&igtk_installed)==2);
 key_frame(0x1382,management_key,sizeof(management_key),6);
 for(unsigned i=0;i<500&&atomic_load(&group_ack)<4;i++)usleep(10000);
 assert(atomic_load(&group_ack)==4&&atomic_load(&igtk_installed)==2);
 broadcast_disassoc(5,7,0x77,false); /* Initial IPN already covered. */
 broadcast_disassoc(5,8,0x77,true);
 broadcast_disassoc(5,8,0x66,false);
 broadcast_disassoc(4,4,0x66,false);
 usleep(50000);wcn_station_status(&status);assert(status.authorized&&!status.error);
 broadcast_disassoc(5,8,0x77,false);
 for(unsigned i=0;i<500;i++){wcn_station_status(&status);if(!status.authorized)break;usleep(10000);}
 assert(!status.authorized&&status.error==-2008&&atomic_load(&igtk_removed)==2);
 puts("PASS: IGTK-only rekey acknowledged; old IPN and invalid MIC rejected; valid group disassociation received");
#else
 wcn_station_leave();wcn_station_status(&status);assert(!status.authorized&&!status.error);
#endif
#ifdef WCN_TEST_HT
 assert(atomic_load(&ba_stop)==1);
#endif
 atomic_store(&gtk_marker,0x33);atomic_store(&handshake,0);
 assert(!wcn_station_join((const uint8_t*)"Surface-net",11,(const uint8_t*)"correct horse battery",21));
 for(unsigned i=0;i<500;i++){wcn_station_status(&status);if(status.authorized&&atomic_load(&handshake))break;usleep(10000);}
 assert(status.authorized&&!status.error&&atomic_load(&handshake)&&atomic_load(&auth)==2&&atomic_load(&assoc)==2);
 assert(atomic_load(&installed)==6);receive_data(0,1,false);
 for(unsigned i=0;i<500&&atomic_load(&ethernet_received)<4;i++)usleep(10000);
 assert(atomic_load(&ethernet_received)==4);
 puts("PASS: leave and rejoin repeat selected authentication, replace peer/keys and accept the new connection's PN sequence");
#ifdef WCN_TEST_PMF
shutdown_station:
#endif
 wcn_station_down();wcn_transport_close(transport);wcn_station_destroy();atomic_store(&running,false);shutdown(sockets[0],SHUT_RDWR);pthread_join(fw,NULL);close(sockets[0]);close(sockets[1]);puts("PASS: peer deletion, vdev stop/delete acknowledgements and station shutdown drain without deadlock");}
