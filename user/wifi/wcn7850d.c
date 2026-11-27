/* SPDX-License-Identifier: BSD-3-Clause
 * WCN7850 service. The local control protocol and DHCP workflow follow
 * Legion's rtw89d; authentication is in the separately linked GPL station. */
#define _GNU_SOURCE
#include "station_network.h"

#include "wcn7850_station.h"
#include "wcn7850_regulatory.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


extern int a20_wifi_kmsg_fd;
extern uintptr_t rtw88_kfree_min_addr;
extern void IOLog(const char *,...);
static struct wcn_transport *transport;
static struct a20_wcn_info card;
static _Atomic sig_atomic_t stopping;
static atomic_bool publisher_stop,station_live,regulatory_changed;
static pthread_mutex_t boot_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t link_lock=PTHREAD_MUTEX_INITIALIZER;
static struct wcn_regulatory boot_domain;
static bool domain_ready;
static int domain_error;
static char boot_id[33]="unknown";
extern char **environ;
static void stop_signal(int signal) {(void)signal;stopping=1;}
static void notify_changed(void *context) {(void)context;}
static void publish_link(void)
{
    pthread_mutex_lock(&link_lock);
    struct wcn_station_status state;wcn_station_status(&state);
    bool up=state.state==WCN_STATION_CONNECTED&&state.authorized&&!wcn_station_error()&&!atomic_load(&regulatory_changed);
    int rc=wcn_transport_carrier(transport,up);
    if(rc&&rc!=-ENODEV)IOLog("[WIFI] carrier update failed (%d)\n",rc);
    pthread_mutex_unlock(&link_lock);
}
/* The receive thread is the sole caller. Save one complete wire event for
 * each PHY and outcome per boot, including across OpenRC service retries. */
static void record_regulatory(const uint8_t *packet, size_t bytes, unsigned phy, bool valid)
{
    static bool recorded[5][2];
    unsigned slot=phy<4?phy:4;
    if (recorded[slot][valid])
        return;
    recorded[slot][valid]=true;
    char path[112];
    snprintf(path,sizeof(path),"/var/log/a20/reg-%s-phy%u-%s.bin",
             boot_id,slot,valid?"ok":"rejected");
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if (fd>=0) {
        size_t done=0;
        while (done<bytes) {
            ssize_t n=write(fd,packet+done,bytes-done);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) break;
            done+=(size_t)n;
        }
        bool saved=done==bytes && !fsync(fd);
        if (close(fd)) saved=false;
        if (saved) {
            IOLog("[WIFI] saved regulatory event %s bytes=%zu\n",path,bytes);
            return;
        }
        unlink(path);
    } else if (errno==EEXIST) {
        struct stat st;
        if (!stat(path,&st) && st.st_size==(off_t)bytes) return;
    }
    /* WIFI.LOG remains available on systems where no sidecar can be created. */
    const char hex[]="0123456789abcdef";
    for (size_t at=0;at<bytes;at+=32) {
        char line[65];size_t count=bytes-at<32?bytes-at:32;
        for (size_t j=0;j<count;j++) {
            line[2*j]=hex[packet[at+j]>>4];line[2*j+1]=hex[packet[at+j]&15];
        }
        line[count*2]=0;
        IOLog("[WIFI] regulatory wire phy=%u offset=%zu/%zu %s\n",phy,at,bytes,line);
    }
}

static void event(void *context,unsigned type,uint32_t id,const void *p,size_t n)
{
    (void)context;
    if(type==A20_WCN_WMI_EVENT&&n>=4) {
        uint32_t code;memcpy(&code,p,4);code&=0xffffffU;
        if(code==0x3a001||code==0x3a003) {
            struct wcn_regulatory domain;int rc=wcn_regulatory_parse(&domain,p,n);
            /* The cache and WMI ABI put phy_id in the first fixed TLV. */
            uint32_t phy=UINT32_MAX, header=0;
            if (n>=16) {
                memcpy(&header,(const uint8_t *)p+4,4);
                header=le32toh(header);
                if ((header>>16)==(code==0x3a003?938U:609U) &&
                    (header&65535)>=8 && (header&65535)<=n-8) {
                    memcpy(&phy,(const uint8_t *)p+12,4);phy=le32toh(phy);
                }
            }
            record_regulatory(p,n,phy,!rc);
            if(rc) {
                IOLog("[WIFI] invalid firmware channel domain rc=%d event=0x%x phy=%u bytes=%zu fixed=0x%x\n",
                      rc,code,phy,n,header);
                /* WCN7850 in single-pdev mode uses PHY 0. The secondary
                 * event must not invalidate an independently accepted PHY 0. */
                if (phy!=1) {
                    pthread_mutex_lock(&boot_lock);
                    domain_ready=false;
                    domain_error=rc;
                    if (atomic_load(&station_live)) atomic_store(&regulatory_changed,true);
                    pthread_mutex_unlock(&boot_lock);
                }
            }
            else if(!domain.phy) {
                IOLog("[WIFI] firmware domain phy=0 country=0x%02x%02x rules_2g5g=%u rules_6g_lpi=%u fcc=%u\n",
                      (unsigned char)domain.country[0],(unsigned char)domain.country[1],domain.count,
                      domain.client_6ghz[WCN_6GHZ_INDOOR_AP].count,domain.fcc_count);
                pthread_mutex_lock(&boot_lock);
                if(domain_ready&&!wcn_regulatory_equal(&boot_domain,&domain)&&atomic_load(&station_live))atomic_store(&regulatory_changed,true);
                boot_domain=domain;domain_ready=true;domain_error=0;
                pthread_mutex_unlock(&boot_lock);
            }
        }
    }
    if(atomic_load(&station_live))wcn_station_event(type,id,p,n);
}
static void *publisher(void *context)
{
    (void)context;
    while(!atomic_load(&publisher_stop)) {
        if(atomic_load(&station_live))publish_link();
        if(atomic_load(&regulatory_changed)||wcn_transport_error(transport)||wcn_station_error())stopping=1;
        usleep(100000);
    }
    return NULL;
}

static const struct wifi_radio_ops radio_ops;
static struct wifi_network network = {.radio = &radio_ops};

static size_t status_text(char *buffer, size_t capacity)
{
    struct wcn_station_status link;
    wcn_station_status(&link);
    char address[INET_ADDRSTRLEN];
    if (!link.authorized || !wifi_dhcp_running(&network) || !wifi_lease_address(&network, address))
        snprintf(address, sizeof(address), "none");
    return snprintf(buffer, capacity,
                    "interface=%s state=%u authorized=%u frequency=%u error=%d "
                    "tx=%u rx=%u ip=%s\n",
                    network.interface, link.state, link.authorized, link.frequency,
                    link.error, link.tx, link.rx, address);
}

static int wait_scan(void)
{
    uint64_t deadline=wifi_monotonic_ms()+22000;
    for (;;) {
        int state=wcn_station_scanning();
        if(state<=0)return state;
        if(stopping){(void)wcn_station_cancel_scan();return -EINTR;}
        if(wifi_monotonic_ms()>=deadline){(void)wcn_station_cancel_scan();return -ETIMEDOUT;}
        usleep(20000);
    }
}

static struct wifi_link_state radio_link(void)
{
    struct wcn_station_status link;
    wcn_station_status(&link);
    return (struct wifi_link_state){
        .idle = link.state == WCN_STATION_IDLE, .connected = link.state == WCN_STATION_CONNECTED,
        .authorized = link.authorized, .error = link.error,
    };
}

static bool radio_stopping(void) { return stopping; }

static int directed_scan(const struct wifi_command *command)
{
    int rc = wcn_station_scan((const uint8_t *)command->ssid, command->ssid_length);
    return rc ? rc : wait_scan();
}

static int join_network(const struct wifi_command *command)
{
    return wcn_station_join((const uint8_t *)command->ssid, command->ssid_length,
                         (const uint8_t *)command->password, command->password_length);
}

static const struct wifi_radio_ops radio_ops = {
    .link = radio_link, .stopping = radio_stopping, .scan = directed_scan,
    .join = join_network, .leave = wcn_station_leave, .publish = publish_link,
};

static int scan_networks(struct wifi_scan_report *report)
{
    int rc = wcn_station_scan(NULL, 0);
    if (!rc)
        rc = wait_scan();
    if (rc)
        return rc;
    struct wcn_network networks[128];
    unsigned count = wcn_station_networks(networks, sizeof(networks) / sizeof(networks[0]));
    IOLog("[WIFI] scan completed: %u result(s)\n", count);
    for (unsigned i = 0; i < count; i++)
        wifi_scan_result(report, networks[i].ssid, networks[i].ssid_length,
                         networks[i].signal, networks[i].frequency, networks[i].security);
    return 0;
}

int main(int argc,char **argv)
{
    if(argc!=1){fprintf(stderr,"usage: wcn7850d\n");return 2;}
    rtw88_kfree_min_addr=0;
    signal(SIGINT,stop_signal);signal(SIGTERM,stop_signal);signal(SIGPIPE,SIG_IGN);
    a20_wifi_kmsg_fd=open("/dev/kmsg",O_WRONLY|O_CLOEXEC|O_NONBLOCK);
    FILE *current = fopen("/var/log/a20/CURRENT", "r");
    if (current) {
        char id[33];
        if (fscanf(current, "boot=%32[0-9a-f]", id) == 1 && strlen(id) == 32)
            memcpy(boot_id, id, sizeof(boot_id));
        fclose(current);
    }
    IOLog("[WIFI] WCN7850 service starting boot=%s mono_ms=%llu exec=%s\n",
          boot_id, (unsigned long long)wifi_monotonic_ms(), argv[0]);
    int result=-ENODEV;
    /* Linux allows 90s for MHI firmware startup; leave time for QMI/WMI. */
    uint64_t deadline=wifi_monotonic_ms()+180000;
    while(!stopping&&wifi_monotonic_ms()<deadline) {
        result=wcn_transport_open(&transport,event,NULL,&card);
        if(result!=-ENODEV&&result!=-ENOENT&&result!=-EBUSY)break;
        usleep(100000);
    }
    if (result) {
        IOLog("[WIFI] WCN7850 kernel transport unavailable (%d) boot=%s mono_ms=%llu stopping=%d\n",
              result, boot_id, (unsigned long long)wifi_monotonic_ms(), (int)stopping);
        return 1;
    }
    struct wcn_channel channels[WCN_MAX_CHANNELS];int count=0;
    struct wcn_regulatory selected;
    deadline=wifi_monotonic_ms()+5000;
    while(!stopping&&wifi_monotonic_ms()<deadline) {
        pthread_mutex_lock(&boot_lock);bool ready=domain_ready;
        count=domain_error;
        if (ready) {
            selected=boot_domain;
            count=wcn_regulatory_channels(&boot_domain,channels,WCN_MAX_CHANNELS);
            if (count>=0 && le16toh(card.max_6ghz)) {
                int extra=wcn_regulatory_channels_6ghz(&boot_domain,WCN_6GHZ_INDOOR_AP,
                    le16toh(card.min_6ghz),le16toh(card.max_6ghz),
                    channels+count,WCN_MAX_CHANNELS-count);
                count=extra<0?extra:count+extra;
            }
        }
        pthread_mutex_unlock(&boot_lock);
        if(ready)break;
        usleep(10000);
    }
    if(count<=0)result=count?count:-ENODATA;
    else IOLog("[WIFI] station channel list contains %d permitted channels\n",count);
    if (!result) {
        result=wcn_station_construct(transport,&card,channels,count,notify_changed,NULL);
        if (result) IOLog("[WIFI] station construction failed (%d)\n",result);
    }
    bool constructed=!result;
    if (constructed) {
        pthread_mutex_lock(&boot_lock);
        if (!domain_ready || !wcn_regulatory_equal(&selected,&boot_domain))
            result=-ESTALE;
        else
            atomic_store(&station_live,true);
        pthread_mutex_unlock(&boot_lock);
        if (!result) {
            result=wcn_station_up();
            if (result) IOLog("[WIFI] station interface setup failed (%d)\n",result);
        }
    }
    if (!result) {
        wifi_find_interface(&network, card.mac);
        if (!network.interface[0]) {
            IOLog("[WIFI] no network interface matched the firmware MAC\n");
            result=-ENODEV;
        }
    }
    pthread_t publish_thread;bool publishing=false;
    if(!result){int error=pthread_create(&publish_thread,NULL,publisher,NULL);if(error)result=-error;else publishing=true;}
    int listener=-1;
    if(!result) {
        umask(0077);mkdir("/run",0755);
        listener=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        struct sockaddr_un address={.sun_family=AF_UNIX};snprintf(address.sun_path,sizeof(address.sun_path),"%s",WIFI_SOCKET);
        unlink(WIFI_SOCKET);
        if(listener<0||bind(listener,(struct sockaddr *)&address,sizeof(address))||listen(listener,4))result=-errno;
    }
    if(!result) {
        IOLog("[WIFI] WCN7850 station service ready on %s; control %s\n",network.interface,WIFI_SOCKET);
        while(!stopping) {
            if (wifi_dhcp_running(&network)) {
                struct wcn_station_status link;
                wcn_station_status(&link);
                if (!link.authorized)
                    wifi_stop_dhcp(&network);
            }
            struct pollfd descriptor={.fd=listener,.events=POLLIN};
            int wait=poll(&descriptor,1,200);
            if(wait<0&&errno!=EINTR){result=-errno;break;}
            if(wait<=0)continue;
            int client=accept4(listener,NULL,NULL,SOCK_CLOEXEC);
            if(client>=0){wifi_handle_command(client, &network, status_text, scan_networks);close(client);}
        }
        if(!result)result=wcn_transport_error(transport);
        if(!result)result=wcn_station_error();
        if(!result&&atomic_load(&regulatory_changed))result=-ESTALE;
    } else IOLog("[WIFI] WCN7850 station startup failed (%d)\n",result);
    if(listener>=0){close(listener);unlink(WIFI_SOCKET);}
    wifi_stop_dhcp(&network);
    atomic_store(&publisher_stop,true);if(publishing)pthread_join(publish_thread,NULL);
    if(constructed){wcn_station_down();(void)wcn_transport_carrier(transport,false);}
    atomic_store(&station_live,false);
    wcn_transport_close(transport);
    if(constructed)wcn_station_destroy();
    if(a20_wifi_kmsg_fd>=0)close(a20_wifi_kmsg_fd);
    return result?1:0;
}
