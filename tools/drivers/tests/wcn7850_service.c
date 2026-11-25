/* Real broker; only execution environment and hardware transport are mocked. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "drivers/core/driver_core.h"
#include "../../../kernel/arch/aarch64/boards/surface-laptop-7/drivers/surface_wcn_service.c"

uint64_t spin_lock_irqsave(spinlock_t *p){assert(!p->locked);p->locked=1;return 0;}
void spin_unlock_irqrestore(spinlock_t *p,uint64_t f){assert(!f&&p->locked);p->locked=0;}
void mutex_lock(mutex_t *p){assert(!p->locked);p->locked=1;}
void mutex_unlock(mutex_t *p){assert(p->locked);p->locked=0;}
static bool allowed=true;
bool drv_current_can_access_raw_io(void){return allowed;}
void net_stack_attach_interfaces(void){}
static uint8_t published_mac[6];
int net_stack_device_hwaddr(device_t *d,const uint8_t *mac){
    assert(d && mac);
    memcpy(published_mac, mac, sizeof(published_mac));
    return 0;
}
long copy_to_user(void *dest,const void *source,size_t n){memcpy(dest,source,n);return 0;}
int surface_wcn_htc_send(struct surface_wcn_htc *p,unsigned s,const void *b,size_t n){(void)p;(void)s;(void)b;(void)n;return 0;}
int surface_wcn_tx_send(struct surface_wcn_tx *p,const struct surface_wcn_tx_params *v,const void *b,size_t n){(void)p;(void)v;(void)b;(void)n;return 0;}
static int reorder_result=-EAGAIN;
int surface_wcn_reo_update(struct surface_wcn_reo *r,struct surface_wcn_htt *h,struct surface_wcn_dp *d,const struct a20_wcn_reorder *p,uint32_t id){assert(r&&h&&p&&id==7);(void)d;return reorder_result;}

static device_t dev;
static struct surface_wcn_wmi wmi={.ready=true};
static struct surface_wcn_htt htt={.configured=true};
static struct surface_wcn_tx tx={.prepared=true};
static struct surface_wcn_reo reo;
static void bind_radio(void){assert(!surface_wcn_service_bind(&dev,&wmi,&htt,&tx,&reo));}
static void regulatory(unsigned marker){uint32_t r[5]={0x3a003,0,0,0,marker};surface_wcn_service_wmi(r,sizeof(r));}
static void dirty(vfile_t *f){struct {struct a20_wcn_message h;uint32_t data[2];} m={.h={.version=A20_WCN_ABI,.type=A20_WCN_WMI_SEND,.length=8}};assert(file_write(f,(char*)&m,sizeof(m))==sizeof(m));}

int main(void){
    vfile_t a={0},b={0};char data[128];
    const uint8_t firmware_mac[6] = {0,3,0x7f,0x12,1,2};
    uint8_t factory_mac[6] = {0x08,0x11,0x22,0x33,0x44,0x55};
    memcpy(wmi.mac, firmware_mac, 6);
    bind_radio();
    assert(!memcmp(published_mac, firmware_mac, 6));
    assert(!memcmp(service.info.mac, firmware_mac, 6));
    surface_wcn_service_unbind(&dev);
    dev.plat_data = factory_mac;
    wmi.phy_count=3;
    wmi.services[0]=1U<<8;
    wmi.services[3]=1U<<2;
    wmi.services[8]=(1U<<24)|(1U<<25);
    wmi.phy[0]=(struct surface_wcn_wmi_phy){.mode=SURFACE_WCN_WMI_MODE_DBS,.bands=1,.ht={0x1003},.tx={1},.rx={1}};
    wmi.phy[1]=(struct surface_wcn_wmi_phy){.mode=SURFACE_WCN_WMI_MODE_DBS,.bands=2,.ht={0,3},.tx={0,1},.rx={0,1}};
    wmi.phy[2]=(struct surface_wcn_wmi_phy){.mode=0,.bands=2,.ht={0,0},.tx={0,1},.rx={0,1}};
    wmi.phy[1].vht[1]=0x1230;
    wmi.phy[1].he_phy[1][0]=0x2004;
    wmi.reg_count=1;
    wmi.reg[0]=(struct surface_wcn_wmi_reg){.phy=0,.low={0,5180},.high={0,6875}};
    allowed=false;assert(surface_wcn_file_ops.open(&a)==-EPERM);allowed=true;
    assert(surface_wcn_file_ops.open(&a)==-ENODEV);bind_radio();regulatory(11);
    assert(!surface_wcn_file_ops.open(&a));assert(surface_wcn_file_ops.open(&b)==-EBUSY);
    struct a20_wcn_info info={.vht5=0x42,.max_6ghz=0x1234};
    assert(!file_ioctl(&a,A20_WCN_INFO,&info));
    assert(!memcmp(info.mac, factory_mac, 6));
    assert(!memcmp(published_mac, factory_mac, 6));
    assert(!memcmp(wmi.mac, firmware_mac, 6));
    assert(info.ht20[0]==(A20_WCN_HT20|A20_WCN_HT20_SGI|A20_WCN_HT20_LDPC));
    assert(info.ht20[1]==(A20_WCN_HT20|A20_WCN_HT20_SGI));
    assert(info.vht5==0x42); /* Legacy ioctl writes only its historical size. */
    assert(!file_ioctl(&a,A20_WCN_INFO_EXTENDED,&info));
    assert(info.vht5==(A20_WCN_VHT5_AVAILABLE|0x30));
    assert(info.he[0]==0 && info.he[1]==(A20_WCN_HE_AVAILABLE|A20_WCN_HE_WIDE|A20_WCN_HE_LDPC));
    assert(info.max_6ghz==0x1234);
    assert(!file_ioctl(&a,A20_WCN_INFO_RADIO_BANDS,&info));
    assert(info.min_6ghz==5935 && info.max_6ghz==6875);
    struct a20_wcn_info missing_service=info;
    wmi.services[8]=1U<<25;
    channel_range_6ghz(&missing_service,&wmi);
    assert(!missing_service.min_6ghz && !missing_service.max_6ghz);
    wmi.services[8]|=1U<<24;
    assert(surface_wcn_service_new_generation()==-EBUSY);
    assert(file_read(&a,data,sizeof(data))>0);assert(!surface_wcn_service_needs_restart(&dev));
    assert(!file_close(&a));assert(!surface_wcn_service_needs_restart(&dev));
    assert(!surface_wcn_file_ops.open(&b));dirty(&b);assert(surface_wcn_service_poll()==1);assert(!file_close(&b));
    assert(surface_wcn_service_needs_restart(&dev));assert(surface_wcn_file_ops.open(&a)==-EBUSY);
    assert(surface_wcn_service_new_generation()==-EBUSY);
    surface_wcn_service_unbind(&dev);assert(!surface_wcn_service_new_generation());
    assert(!service.regulatory_bytes[0]&&!service.events.head&&!service.commands.head);
    bind_radio();assert(!surface_wcn_file_ops.open(&a));assert(file_read(&a,data,sizeof(data))==-EAGAIN);
    dirty(&a);regulatory(22);surface_wcn_service_unbind(&dev);
    assert(file_poll(&a,POLLIN)==POLLHUP);assert(surface_wcn_service_new_generation()==-EBUSY);
    assert(file_write(&a,data,0)==-EMSGSIZE);assert(surface_wcn_file_ops.open(&b)==-ENODEV);
    assert(file_read(&a,data,sizeof(data))>0);
    assert(((struct a20_wcn_message*)data)->type==A20_WCN_ERROR);
    assert(!file_close(&a));assert(!surface_wcn_service_new_generation());
    regulatory(33);bind_radio();assert(!surface_wcn_file_ops.open(&b));
    int n=file_read(&b,data,sizeof(data));assert(n==sizeof(struct a20_wcn_message)+20);
    uint32_t marker;memcpy(&marker,data+sizeof(struct a20_wcn_message)+16,4);assert(marker==33);
    assert(file_read(&b,data,sizeof(data))==-EAGAIN);
    dirty(&b);for(unsigned i=0;i<QUEUE_SIZE;i++)event(A20_WCN_TX_DONE,i,NULL,0,true);
    assert(service.fault==-ENOBUFS&&!service.carrier);
    assert(!surface_wcn_service_needs_restart(&dev));assert(!file_close(&b));
    assert(surface_wcn_service_needs_restart(&dev));surface_wcn_service_unbind(&dev);
    assert(!surface_wcn_service_new_generation());bind_radio();assert(!surface_wcn_file_ops.open(&a));
    assert(file_read(&a,data,sizeof(data))==-EAGAIN&&!service.fault);
    struct {struct a20_wcn_message h;struct a20_wcn_reorder r;} request={.h={.version=A20_WCN_ABI,.type=A20_WCN_REORDER,.length=sizeof(struct a20_wcn_reorder),.identifier=7},.r={.generation=1,.window=64}};
    assert(file_write(&a,(const char*)&request,sizeof(request))==sizeof(request));
    assert(surface_wcn_service_poll()==0&&file_read(&a,data,sizeof(data))==-EAGAIN);
    reorder_result=0;assert(surface_wcn_service_poll()==1&&file_read(&a,data,sizeof(data))==20);
    struct a20_wcn_message reply;memcpy(&reply,data,sizeof(reply));assert(reply.type==A20_WCN_RESULT&&reply.identifier==7);
    int32_t result;memcpy(&result,data+sizeof(reply),4);assert(!result);
    assert(!file_close(&a));surface_wcn_service_unbind(&dev);
    puts("PASS: INFO-only reopen, dirty-owner reset, disconnect/error ownership and regulatory/event isolation");
}
