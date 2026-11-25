/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include "wcn7850_transport.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define COMMANDS 32U
struct wcn_transport {
    int fd;
    pthread_t thread;
    pthread_mutex_t write_lock, control;
    pthread_cond_t changed;
    atomic_int fault;
    atomic_bool stopping;
    uint32_t sequence;
    struct {uint32_t identifier; int result; bool done;} command[COMMANDS];
    wcn_transport_event_fn event;
    void *context;
};
static uint64_t milliseconds(void)
{
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void fail(struct wcn_transport *t,int error)
{
    int expected=0;
    atomic_compare_exchange_strong(&t->fault,&expected,error);
    pthread_mutex_lock(&t->control);
    pthread_cond_broadcast(&t->changed);
    pthread_mutex_unlock(&t->control);
}
static int send_message(struct wcn_transport *t,unsigned type,uint32_t id,const void *p,size_t n,bool wait)
{
    if (!t || !p || n>A20_WCN_PAYLOAD_MAX) return -EINVAL;
    uint8_t packet[sizeof(struct a20_wcn_message)+A20_WCN_PAYLOAD_MAX];
    struct a20_wcn_message header={.version=htole32(A20_WCN_ABI),.type=htole32(type),
        .length=htole32(n),.identifier=htole32(id)};
    memcpy(packet,&header,sizeof(header));memcpy(packet+sizeof(header),p,n);
    uint64_t deadline=milliseconds()+3000;int rc;
    for (;;) {
        rc=atomic_load(&t->fault);
        if (rc || atomic_load(&t->stopping)) {if (!rc) rc=-ENODEV;break;}
        /* Serialize the single nonblocking write. Release the lock before
         * retrying a full kernel queue so unrelated RX can still progress. */
        int locked=pthread_mutex_lock(&t->write_lock);
        if (locked) return -locked;
        ssize_t result=write(t->fd,packet,sizeof(header)+n);
        int error=errno;
        pthread_mutex_unlock(&t->write_lock);
        if (result==(ssize_t)(sizeof(header)+n)) {rc=0;break;}
        if (result>=0) {rc=-EIO;break;}
        if (error==EINTR) continue;
        if (error!=EAGAIN) {rc=-error;break;}
        if (!wait) {rc=-EAGAIN;break;}
        if (milliseconds()>=deadline) {rc=-ETIMEDOUT;break;}
        struct timespec delay={.tv_nsec=1000000};nanosleep(&delay,NULL);
    }
    return rc;
}
static void *receive(void *context)
{
    struct wcn_transport *t=context;
    uint8_t packet[sizeof(struct a20_wcn_message)+A20_WCN_PAYLOAD_MAX];
    while (!atomic_load(&t->stopping) && !atomic_load(&t->fault)) {
        struct pollfd wait={.fd=t->fd,.events=POLLIN};
        int result=poll(&wait,1,20);
        if (result<0) {if(errno==EINTR)continue;fail(t,-errno);break;}
        if (!result) continue;
        if (!(wait.revents&POLLIN)) {if(wait.revents&(POLLERR|POLLHUP|POLLNVAL))fail(t,-ENODEV);continue;}
        ssize_t n=read(t->fd,packet,sizeof(packet));
        if (n<0) {if(errno==EAGAIN||errno==EINTR)continue;fail(t,-errno);break;}
        if (n<(ssize_t)sizeof(struct a20_wcn_message)) {fail(t,-EPROTO);break;}
        struct a20_wcn_message header;memcpy(&header,packet,sizeof(header));
        unsigned type=le32toh(header.type),id=le32toh(header.identifier),bytes=le32toh(header.length);
        const uint8_t *payload=packet+sizeof(header);
        if (le32toh(header.version)!=A20_WCN_ABI || bytes!=(size_t)n-sizeof(header)) {fail(t,-EPROTO);break;}
        bool consumed=false;
        if (type==A20_WCN_RESULT && (id&1U)) {
            if (bytes!=4) {fail(t,-EPROTO);break;}
            uint32_t value;memcpy(&value,payload,4);int status=(int32_t)le32toh(value);
            pthread_mutex_lock(&t->control);
            for (unsigned i=0;i<COMMANDS;i++)
                if (t->command[i].identifier==id) {
                    if (!t->command[i].done) {t->command[i].result=status;t->command[i].done=true;}
                    consumed=true;break;
                }
            pthread_cond_broadcast(&t->changed);
            pthread_mutex_unlock(&t->control);
        }
        if (type==A20_WCN_ERROR) {
            int error=-EPROTO;
            if (bytes==4) {uint32_t value;memcpy(&value,payload,4);int status=(int32_t)le32toh(value);if(status<0)error=status;}
            fail(t,error);
        }
        if (!consumed && t->event)
            t->event(t->context,type,id,payload,bytes);
    }
    return NULL;
}
int wcn_transport_open(struct wcn_transport **out,wcn_transport_event_fn event,void *context,struct a20_wcn_info *info)
{
    if (!out || !info) return -EINVAL;
    *out=NULL;
    struct wcn_transport *t=calloc(1,sizeof(*t));if(!t)return -ENOMEM;
    t->fd=open("/dev/wcn7850",O_RDWR|O_CLOEXEC|O_NONBLOCK);
    if (t->fd<0) {int error=-errno;free(t);return error;}
    memset(info,0,sizeof(*info));
    int rc=ioctl(t->fd,A20_WCN_INFO_RADIO_BANDS,info)?-errno:0;
    if(rc==-ENOTTY)
        rc=ioctl(t->fd,A20_WCN_INFO_EXTENDED,info)?-errno:0;
    if(rc==-ENOTTY)
        rc=ioctl(t->fd,A20_WCN_INFO,info)?-errno:0;
    if (!rc && (le32toh(info->version)!=A20_WCN_ABI || !le32toh(info->ready))) rc=-EPROTO;
    if (rc) {close(t->fd);free(t);return rc;}
    t->event=event;t->context=context;
    int initialized=0;pthread_condattr_t attr;bool attr_ready=false;
    if (!(rc=pthread_mutex_init(&t->write_lock,NULL))) initialized=1;
    if (!rc && !(rc=pthread_mutex_init(&t->control,NULL))) initialized=2;
    if (!rc && !(rc=pthread_condattr_init(&attr))) attr_ready=true;
    if (!rc) rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if (!rc && !(rc=pthread_cond_init(&t->changed,&attr))) initialized=3;
    if (attr_ready) pthread_condattr_destroy(&attr);
    if (!rc) rc=pthread_create(&t->thread,NULL,receive,t);
    if (rc) {
        if(initialized>=3)pthread_cond_destroy(&t->changed);
        if(initialized>=2)pthread_mutex_destroy(&t->control);
        if(initialized>=1)pthread_mutex_destroy(&t->write_lock);
        close(t->fd);free(t);return -rc;
    }
    *out=t;return 0;
}
static int synchronous(struct wcn_transport *t,unsigned type,const void *packet,size_t bytes)
{
    if (!t || !packet) return -EINVAL;
    if (pthread_equal(pthread_self(),t->thread)) return -EDEADLK;
    pthread_mutex_lock(&t->control);
    unsigned slot;
    for(slot=0;slot<COMMANDS && t->command[slot].identifier;slot++);
    if (slot==COMMANDS || t->sequence>=0x7ffffffeU) {pthread_mutex_unlock(&t->control);return -ENOSPC;}
    uint32_t id=(++t->sequence<<1)|1U;
    t->command[slot].identifier=id;t->command[slot].done=false;
    pthread_mutex_unlock(&t->control);
    int rc=send_message(t,type,id,packet,bytes,true);
    pthread_mutex_lock(&t->control);
    struct timespec deadline;clock_gettime(CLOCK_MONOTONIC,&deadline);deadline.tv_sec+=5;
    while (!rc && !t->command[slot].done && !atomic_load(&t->stopping)) {
        rc=atomic_load(&t->fault);
        if(rc)break;
        int wait=pthread_cond_timedwait(&t->changed,&t->control,&deadline);
        if(wait){rc=-wait;break;}
    }
    if (!rc) rc=t->command[slot].done?t->command[slot].result:-ENODEV;
    t->command[slot].identifier=0;
    pthread_mutex_unlock(&t->control);
    return rc;
}
int wcn_transport_command(struct wcn_transport *t,const void *packet,size_t bytes)
{
    if(bytes<8||bytes>2040)return -EINVAL;
    return synchronous(t,A20_WCN_WMI_SEND,packet,bytes);
}
int wcn_transport_reorder(struct wcn_transport *t,const struct a20_wcn_reorder *request)
{
    return synchronous(t,A20_WCN_REORDER,request,sizeof(*request));
}
int wcn_transport_transmit(struct wcn_transport *t,uint32_t id,const struct a20_wcn_tx *packet,size_t bytes)
{
    if (!id || (id&1U) || bytes<sizeof(*packet)+24) return -EINVAL;
    return send_message(t,A20_WCN_TX_SEND,id,packet,bytes,false);
}
int wcn_transport_ethernet(struct wcn_transport *t,const void *frame,size_t bytes)
{
    if(bytes<14 || bytes>2048)return -EMSGSIZE;
    return send_message(t,A20_WCN_ETHERNET_RX,0,frame,bytes,false);
}
int wcn_transport_carrier(struct wcn_transport *t,bool up)
{
    uint32_t value=htole32(up?1:0);return send_message(t,A20_WCN_CARRIER,0,&value,4,true);
}
int wcn_transport_error(struct wcn_transport *t) {return t?atomic_load(&t->fault):-ENODEV;}
void wcn_transport_close(struct wcn_transport *t)
{
    if (!t) return;
    atomic_store(&t->stopping,true);
    pthread_mutex_lock(&t->control);pthread_cond_broadcast(&t->changed);pthread_mutex_unlock(&t->control);
    pthread_join(t->thread,NULL);close(t->fd);
    pthread_cond_destroy(&t->changed);pthread_mutex_destroy(&t->control);pthread_mutex_destroy(&t->write_lock);
    free(t);
}
