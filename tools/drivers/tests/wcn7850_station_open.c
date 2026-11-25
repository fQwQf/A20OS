/* SPDX-License-Identifier: GPL-2.0 */
/* Protocol simulator; no physical device or real wireless network is used. */
#define _GNU_SOURCE
#include "wcn7850_station.h"
#include "wcn7850_regulatory.h"
#include "wcn7850_wire.h"
#include "uapi/a20/wcn7850_rx.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
static atomic_bool hold_scan,drop_cancel;static atomic_uint cancelled;
static struct wcn_channel channels[WCN_MAX_CHANNELS]={{.frequency=5180,.center=5180,.maximum_power=20,.regulatory_power=20}};
static unsigned channel_count=1, startup_step;
static int sockets[2];static atomic_bool running=true,ethernet_received;static atomic_uint auth,assoc,tx_data;
static const uint8_t station[]={2,0,0,0,0,1},ap[]={2,0,0,0,0,2},remote[]={2,0,0,0,0,3};
extern uintptr_t rtw88_kfree_min_addr;
static unsigned get(const void *v){unsigned n;memcpy(&n,v,4);return n;}
static void put(void *v,unsigned n){memcpy(v,&n,4);}
int __wrap_open(const char *name,int flags,...){assert(!strcmp(name,"/dev/wcn7850"));(void)flags;return fcntl(sockets[1],F_DUPFD_CLOEXEC,0);}
int __wrap_ioctl(int fd,unsigned long request,...){(void)fd;va_list a;va_start(a,request);struct a20_wcn_info *i=va_arg(a,void*);va_end(a);if(request==A20_WCN_INFO_RADIO_BANDS||request==A20_WCN_INFO_EXTENDED){errno=ENOTTY;return -1;}assert(request==A20_WCN_INFO);memset(i,0,offsetof(struct a20_wcn_info,vht5));i->version=1;i->ready=1;i->rf_chains=2;i->htt_major=3;memcpy(i->mac,station,6);return 0;}
static void emit(unsigned type,unsigned id,const void *p,unsigned n){uint8_t bytes[4112];struct a20_wcn_message h={.version=1,.type=type,.length=n,.identifier=id};memcpy(bytes,&h,16);memcpy(bytes+16,p,n);assert(send(sockets[0],bytes,n+16,0)==(ssize_t)(n+16));}
static void wmi(unsigned event,unsigned tag,const void *p,unsigned n){uint8_t bytes[4096]={0};put(bytes,event);put(bytes+4,tag<<16|n);memcpy(bytes+8,p,n);emit(A20_WCN_WMI_EVENT,0,bytes,n+8);}
static void management(const uint8_t *p,unsigned n){uint8_t bytes[1024]={0};struct wcn_ath12k_wmi_mgmt_rx_params hdr={.channel=36,.buf_len=n,.rssi=-99,.snr=55,.pdev_id=1,.chan_freq=0};put(bytes,0x7001);put(bytes+4,44U<<16|sizeof(hdr));memcpy(bytes+8,&hdr,sizeof(hdr));unsigned at=8+sizeof(hdr),aligned=(n+3)&~3U;put(bytes+at,17U<<16|aligned);memcpy(bytes+at+4,p,n);emit(A20_WCN_WMI_EVENT,0,bytes,at+4+aligned);}
static unsigned frame(uint8_t *p,unsigned subtype){memset(p,0,128);p[0]=subtype;memcpy(p+4,station,6);memcpy(p+10,ap,6);memcpy(p+16,ap,6);return 24;}
static void scan(unsigned id){uint8_t status[28]={0};put(status,1);put(status+12,1);put(status+16,id);wmi(0x3001,36,status,28);
 uint8_t beacon[128];frame(beacon,0x80);beacon[32]=100;beacon[34]=1;const uint8_t ies[]={0,11,'S','u','r','f','a','c','e','-','n','e','t',1,8,12,18,24,36,48,72,96,108};memcpy(beacon+36,ies,sizeof(ies));management(beacon,36+sizeof(ies));if(!atomic_load(&hold_scan)){put(status,2);wmi(0x3001,36,status,28);}}
static uint8_t expected[46];
static void receive_data(void){uint8_t input[12+400+64]={0};struct a20_wcn_rx *m=(void*)input;m->payload_offset=400;m->payload_bytes=64;m->frequency=5180;m->decapsulation=1;
 struct wcn_hal_rx_desc_wcn7850 *d=(void*)m->packet;d->msdu_end.info10=64;d->msdu_end.info11=1<<8;d->msdu_end.info13=1<<6;d->msdu_end.info14=(1U<<31)|(1U<<10);d->mpdu_start.info4=1;d->mpdu_start.frame_ctrl=0x208;
 uint8_t *body=m->packet+400;body[0]=8;body[1]=2;memcpy(body+4,station,6);memcpy(body+10,ap,6);memcpy(body+16,remote,6);uint8_t snap[]={0xaa,0xaa,3,0,0,0,8,0};memcpy(body+24,snap,8);for(unsigned i=0;i<32;i++)body[32+i]=i;
 memcpy(expected,station,6);memcpy(expected+6,remote,6);expected[12]=8;expected[13]=0;memcpy(expected+14,body+32,32);emit(A20_WCN_RX_FRAME,0,input,sizeof(input));}
static void *firmware(void *context){(void)context;uint8_t bytes[4112];while(atomic_load(&running)){
 ssize_t n=recv(sockets[0],bytes,sizeof(bytes),0);if(n<0&&(errno==EAGAIN||errno==EINTR)){usleep(1000);continue;}if(n<=0)break;assert(n>=16);struct a20_wcn_message *m=(void*)bytes;assert(m->length==(unsigned)n-16);
 if(m->type==A20_WCN_WMI_SEND){unsigned command=get(m->payload);int result=0;emit(A20_WCN_RESULT,m->identifier,&result,4);
  if(command==0x4003){
   const unsigned ids[]={34,10,35}, values[]={1,1,0};
   assert(startup_step<3 && m->length==20 && get(m->payload+4)==((82U<<16)|12));
   assert(!get(m->payload+8) && get(m->payload+12)==ids[startup_step]);
   assert(get(m->payload+16)==values[startup_step]);
   startup_step++;
  }else if(command==0x5001){
   assert(startup_step++==4);
   const struct wcn_wmi_vdev_create_cmd *v=(const void *)(m->payload+4);
   assert(!v->pdev_id && v->mbssid_flags==1);
   assert(!memcmp(v->vdev_macaddr.addr,station,6));
  }else if(command==0x3003){
   assert(startup_step++==3);
   assert(get(m->payload+8)==channel_count && !get(m->payload+12) && !get(m->payload+16));
   assert(m->length==24+channel_count*sizeof(struct wcn_ath12k_wmi_channel_params));
   for(unsigned i=0;i<channel_count;i++){
    struct wcn_ath12k_wmi_channel_params wire;
    memcpy(&wire,m->payload+24+i*sizeof(wire),sizeof(wire));
    assert(wire.mhz==channels[i].frequency && !!(wire.info&(1U<<7))==(channels[i].passive||channels[i].dfs));
   }
  }else if(command==0x3001){
   assert(startup_step==5);
   const uint8_t *list=m->payload+4+sizeof(struct wcn_wmi_start_scan_cmd);
   assert(get(list)==((16U<<16)|channel_count*4));
   for(unsigned i=0;i<channel_count;i++)assert(get(list+4+4*i)==channels[i].frequency);
   scan(get(m->payload+8));
  }
  else if(command==0x3002){assert(m->length==28&&get(m->payload+4)==((78U<<16)|20)&&get(m->payload+8)==1&&get(m->payload+16)==0&&get(m->payload+20)==0&&get(m->payload+24)==0);atomic_fetch_add(&cancelled,1);if(!atomic_load(&drop_cancel)){uint8_t status[28]={0};put(status,2);put(status+4,1);put(status+12,1);put(status+16,get(m->payload+12));wmi(0x3001,36,status,28);}}
  else if(command==0x5003){const struct wcn_wmi_vdev_start_request_cmd *v=(const void *)(m->payload+4);assert(v->mbssid_flags==1);uint8_t reply[40]={0};wmi(0x5001,40,reply,40);}
  else if(command==0x6001){struct a20_wcn_peer peer={.flags=1,.id=21,.ast_index=10,.ast_hash=3};memcpy(peer.mac,ap,6);emit(A20_WCN_PEER_READY,1,&peer,sizeof(peer));}
  else if(command==0x6002){uint8_t reply[12]={0};memcpy(reply+4,ap,6);wmi(0x6007,451,reply,12);}
  else if(command==0x5006){unsigned zero=0;wmi(0x5002,41,&zero,4);}
  else if(command==0x5002){unsigned zero=0;wmi(0x5006,450,&zero,4);}
 }else if(m->type==A20_WCN_TX_SEND){const struct a20_wcn_tx *t=(void*)m->payload;int result=0;unsigned ack=1;emit(A20_WCN_RESULT,m->identifier,&result,4);emit(A20_WCN_TX_DONE,m->identifier,&ack,4);
  if(t->flags&1){uint8_t reply[128];assert(!memcmp(t->frame+10,station,6));if(t->frame[0]==0xb0){atomic_fetch_add(&auth,1);frame(reply,0xb0);reply[26]=2;management(reply,30);}else if(t->frame[0]==0){atomic_fetch_add(&assoc,1);frame(reply,0x10);reply[24]=1;reply[28]=1;reply[29]=0xc0;const uint8_t rates[]={1,8,12,18,24,36,48,72,96,108};memcpy(reply+30,rates,sizeof(rates));management(reply,30+sizeof(rates));}}
  else{assert(t->ast==10&&t->hash==3&&t->pdev==0);assert(t->frame[0]==8&&t->frame[1]==1&&!memcmp(t->frame+4,ap,6)&&!memcmp(t->frame+10,station,6)&&!memcmp(t->frame+16,remote,6));atomic_fetch_add(&tx_data,1);}
 }else if(m->type==A20_WCN_ETHERNET_RX){assert(m->length==sizeof(expected)&&!memcmp(m->payload,expected,sizeof(expected)));atomic_store(&ethernet_received,true);}
 }
 return NULL;}
static void event(void *ctx,unsigned type,uint32_t id,const void *p,size_t n){(void)ctx;wcn_station_event(type,id,p,n);}
static void load_surface_domain(const char *path)
{
    uint8_t packet[A20_WCN_PAYLOAD_MAX+1];
    FILE *file=fopen(path,"rb");assert(file);
    size_t bytes=fread(packet,1,sizeof(packet),file);
    assert(feof(file) && !ferror(file) && !fclose(file));
    struct wcn_regulatory domain;
    assert(!wcn_regulatory_parse(&domain,packet,bytes) && domain.phy==0);
    int n=wcn_regulatory_channels(&domain,channels,WCN_MAX_CHANNELS);
    assert(n>0 && n<=WCN_SCAN_CHANNELS_PER_COMMAND);
    channel_count=n;
    unsigned passive=0;
    for(unsigned i=0;i<channel_count;i++)passive+=channels[i].passive||channels[i].dfs;
    printf("Replayed PHY 0 country %.2s: %u 2.4/5 GHz channels, %u passive, %u LPI client rules\n",
           domain.country,channel_count,passive,domain.client_6ghz[WCN_6GHZ_INDOOR_AP].count);
}
int main(int argc,char **argv){assert(argc==1 || argc==2);if(argc==2)load_surface_domain(argv[1]);rtw88_kfree_min_addr=0;assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,sockets));pthread_t fw;assert(!pthread_create(&fw,NULL,firmware,NULL));struct wcn_transport *transport;struct a20_wcn_info info;assert(!wcn_transport_open(&transport,event,NULL,&info));
 assert(!wcn_station_construct(transport,&info,channels,channel_count,NULL,NULL));assert(!wcn_station_up());assert(!wcn_station_scan(NULL,0));for(unsigned i=0;i<500&&wcn_station_scanning()==1;i++)usleep(10000);assert(!wcn_station_scanning());struct wcn_network network[2];assert(wcn_station_networks(network,2)==1&&network[0].signal==-40&&network[0].ssid_length==11&&!memcmp(network[0].ssid,"Surface-net",11));
 assert(wcn_station_join((const uint8_t*)"Surface-net",11,(const uint8_t*)"secret-pass",11)==-EACCES);
 assert(!atomic_load(&auth));
 assert(!wcn_station_join((const uint8_t*)"Surface-net",11,NULL,0));struct wcn_station_status status={0};for(unsigned i=0;i<500;i++){wcn_station_status(&status);if(status.authorized)break;usleep(10000);}assert(status.authorized&&status.state==WCN_STATION_CONNECTED&&atomic_load(&auth)&&atomic_load(&assoc));
 puts("PASS: actual WCN station adapter and unchanged Legion MLME scan, authenticate and associate with a simulated open AP");
 uint8_t ethernet[46]={0};memcpy(ethernet,remote,6);memcpy(ethernet+6,station,6);ethernet[12]=8;for(unsigned i=14;i<sizeof(ethernet);i++)ethernet[i]=i;emit(A20_WCN_ETHERNET_TX,0,ethernet,sizeof(ethernet));receive_data();
 for(unsigned i=0;i<500&&(!atomic_load(&tx_data)||!atomic_load(&ethernet_received));i++)usleep(10000);assert(atomic_load(&tx_data)&&atomic_load(&ethernet_received));puts("PASS: Ethernet TX/RX traverses the real station queues, WCN frame conversion and broker message transport");

 atomic_store(&hold_scan,true);assert(!wcn_station_scan(NULL,0));assert(wcn_station_scanning()==1);
 assert(!wcn_station_cancel_scan());assert(wcn_station_scanning()==-ECANCELED&&!wcn_station_error()&&atomic_load(&cancelled)==1);
 atomic_store(&hold_scan,false);assert(!wcn_station_scan(NULL,0));
 for(unsigned i=0;i<500&&wcn_station_scanning()==1;i++)usleep(10000);
 assert(!wcn_station_scanning());puts("PASS: cancelling an active scan waits for its firmware completion and permits the next scan");
 atomic_store(&hold_scan,true);atomic_store(&drop_cancel,true);assert(!wcn_station_scan(NULL,0));
 assert(wcn_station_cancel_scan()==-ETIMEDOUT&&wcn_station_error()==-ETIMEDOUT&&wcn_station_scanning()==-ETIMEDOUT);
 assert(wcn_station_scan(NULL,0)==-ETIMEDOUT);puts("PASS: a scan-stop command ACK without firmware completion retires the adapter for recovery");
 wcn_station_down();wcn_transport_close(transport);wcn_station_destroy();atomic_store(&running,false);shutdown(sockets[0],SHUT_RDWR);pthread_join(fw,NULL);close(sockets[0]);close(sockets[1]);puts("PASS: peer deletion, vdev stop/delete acknowledgements and station shutdown drain without deadlock");}
