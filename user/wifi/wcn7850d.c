/* SPDX-License-Identifier: BSD-3-Clause
 * WCN7850 service. The local control protocol and DHCP workflow follow
 * Legion's rtw89d; authentication is in the separately linked GPL station. */
#define _GNU_SOURCE
#include "control.h"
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
static char interface[IF_NAMESIZE];
static pid_t dhcp_pid;
static uint8_t joined_ssid[32];
static uint32_t joined_ssid_length;
static bool joined_with_password;
static _Atomic sig_atomic_t stopping;
static atomic_bool publisher_stop,station_live,regulatory_changed;
static pthread_mutex_t boot_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t link_lock=PTHREAD_MUTEX_INITIALIZER;
static struct wcn_regulatory boot_domain;
static bool domain_ready;
static int domain_error;
static char boot_id[33]="unknown";
extern char **environ;
static uint64_t monotonic_ms(void) {struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000;}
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

static void find_interface(void)
{
    int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct if_nameindex *names = if_nameindex();
    if (socket_fd >= 0 && names) {
        for (struct if_nameindex *name = names; name->if_index; name++) {
            struct ifreq request = {0};
            snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", name->if_name);
            if (!ioctl(socket_fd, SIOCGIFHWADDR, &request) &&
                !memcmp(request.ifr_hwaddr.sa_data, card.mac, 6)) {
                snprintf(interface, sizeof(interface), "%s", name->if_name);
                break;
            }
        }
    }
    if (names)
        if_freenameindex(names);
    if (socket_fd >= 0)
        close(socket_fd);
}

static int address_text(char *out, size_t size)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq request = {0};
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", interface);
    int valid = fd >= 0 && !ioctl(fd, SIOCGIFADDR, &request) &&
                ((struct sockaddr_in *)&request.ifr_addr)->sin_addr.s_addr;
    if (valid)
        inet_ntop(AF_INET, &((struct sockaddr_in *)&request.ifr_addr)->sin_addr, out, size);
    else
        snprintf(out, size, "none");
    if (fd >= 0)
        close(fd);
    return valid;
}

static void clear_dhcp_state(void)
{
    dhcp_pid = 0;
    unlink("/run/a20-wifi-lease");
    unlink("/run/a20-wifi-capport");
}

static bool dhcp_running(void)
{
    if (dhcp_pid <= 0)
        return false;
    pid_t result;
    do {
        result = waitpid(dhcp_pid, NULL, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == dhcp_pid || (result < 0 && errno == ECHILD)) {
        clear_dhcp_state();
        return false;
    }
    return result == 0;
}

static void stop_dhcp(void)
{
    if (dhcp_running()) {
        kill(-dhcp_pid, SIGTERM);
        uint64_t deadline = monotonic_ms() + 2000;
        while (dhcp_running() && monotonic_ms() < deadline)
            usleep(20000);
        if (dhcp_running()) {
            kill(-dhcp_pid, SIGKILL);
            while (waitpid(dhcp_pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    clear_dhcp_state();
}

static bool lease_address(char address[INET_ADDRSTRLEN])
{
    char lease[INET_ADDRSTRLEN + 1];
    FILE *file = fopen("/run/a20-wifi-lease", "r");
    if (!file)
        return false;
    bool read = fgets(lease, sizeof(lease), file) != NULL;
    fclose(file);
    if (!read)
        return false;
    lease[strcspn(lease, "\n")] = '\0';
    return address_text(address, INET_ADDRSTRLEN) && !strcmp(lease, address);
}

static int start_dhcp(void)
{
    stop_dhcp();
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq request = {0};
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", interface);
    request.ifr_addr.sa_family = AF_INET;
    if (fd < 0 || ioctl(fd, SIOCSIFADDR, &request) ||
        ioctl(fd, SIOCGIFFLAGS, &request)) {
        int error = errno;
        if (fd >= 0)
            close(fd);
        return -error;
    }
    request.ifr_flags |= IFF_UP;
    int result = ioctl(fd, SIOCSIFFLAGS, &request);
    int error = errno;
    close(fd);
    if (result)
        return -error;
    const char *script = access("/a20/wifi-dhcp", X_OK) == 0 ?
                         "/a20/wifi-dhcp" : "/bin/wifi-dhcp";
    if (access(script, X_OK) != 0)
        return -errno;
    char *arguments[] = {"udhcpc", "-f", "-n", "-R", "-t", "5", "-O", "114", "-O", "121", "-i", interface,
                         "-s", (char *)script, NULL};
    posix_spawnattr_t attr;
    error = posix_spawnattr_init(&attr);
    if (error)
        return -error;
    error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    if (!error)
        error = posix_spawnattr_setpgroup(&attr, 0);
    if (!error)
        error = posix_spawnp(&dhcp_pid, "udhcpc", NULL, &attr, arguments, environ);
    posix_spawnattr_destroy(&attr);
    if (error) {
        dhcp_pid = 0;
        return -error;
    }
    uint64_t deadline = monotonic_ms() + 20000;
    while (!stopping && monotonic_ms() < deadline) {
        if (!dhcp_running())
            return -ENETUNREACH;
        struct wcn_station_status link;
        wcn_station_status(&link);
        if (!link.authorized) {
            stop_dhcp();
            return -ENETDOWN;
        }
        char address[INET_ADDRSTRLEN];
        if (lease_address(address)) {
            IOLog("[WIFI] DHCP lease ready on %s address=%s\n", interface, address);
            return 0;
        }
        usleep(50000);
    }
    stop_dhcp();
    return stopping ? -EINTR : -ETIMEDOUT;
}

static size_t status_text(char *buffer, size_t capacity)
{
    struct wcn_station_status link;
    wcn_station_status(&link);
    char address[INET_ADDRSTRLEN];
    if (!link.authorized || !dhcp_running() || !lease_address(address))
        snprintf(address, sizeof(address), "none");
    return snprintf(buffer, capacity,
                    "interface=%s state=%u authorized=%u frequency=%u error=%d "
                    "tx=%u rx=%u ip=%s\n",
                    interface, link.state, link.authorized, link.frequency,
                    link.error, link.tx, link.rx, address);
}

static int wait_scan(void)
{
    uint64_t deadline=monotonic_ms()+22000;
    for (;;) {
        int state=wcn_station_scanning();
        if(state<=0)return state;
        if(stopping){(void)wcn_station_cancel_scan();return -EINTR;}
        if(monotonic_ms()>=deadline){(void)wcn_station_cancel_scan();return -ETIMEDOUT;}
        usleep(20000);
    }
}

static int connect_network(const struct wifi_command *command)
{
    struct wcn_station_status current;
    wcn_station_status(&current);
    if (current.state == WCN_STATION_CONNECTED && current.authorized &&
        joined_ssid_length == command->ssid_length &&
        joined_with_password == (command->password_length != 0) &&
        !memcmp(joined_ssid, command->ssid, joined_ssid_length)) {
        char address[INET_ADDRSTRLEN];
        IOLog("[WIFI] already associated; preserving radio link\n");
        if (dhcp_running() && lease_address(address))
            return 0;
        return start_dhcp();
    }
    stop_dhcp();
    joined_ssid_length = 0;
    if (current.state != WCN_STATION_IDLE) {
        wcn_station_leave();
        publish_link();
    }
    IOLog("[WIFI] directed scan starting\n");
    int result = wcn_station_scan((const uint8_t *)command->ssid, command->ssid_length);
    if (!result)
        result = wait_scan();
    if (result) {
        IOLog("[WIFI] directed scan failed (%d)\n", result);
        return result;
    }
    IOLog("[WIFI] association/authentication starting\n");
    result = wcn_station_join((const uint8_t *)command->ssid, command->ssid_length,
                             (const uint8_t *)command->password, command->password_length);
    if (result) {
        IOLog("[WIFI] association request failed (%d)\n", result);
        return result;
    }
    uint64_t deadline = monotonic_ms() + 45000;
    while (!stopping && monotonic_ms() < deadline) {
        struct wcn_station_status link;
        wcn_station_status(&link);
        if (link.state == WCN_STATION_CONNECTED && link.authorized) {
            memcpy(joined_ssid, command->ssid, command->ssid_length);
            joined_ssid_length = command->ssid_length;
            joined_with_password = command->password_length != 0;
            publish_link();
            IOLog("[WIFI] authenticated; DHCP starting on %s\n", interface);
            result = start_dhcp();
            IOLog("[WIFI] DHCP completed (%d)\n", result);
            return result;
        }
        if (link.state == WCN_STATION_IDLE && link.error) {
            IOLog("[WIFI] association/authentication failed (%d)\n", link.error);
            return link.error;
        }
        usleep(50000);
    }
    IOLog("[WIFI] association/authentication timed out\n");
    wcn_station_leave();
    publish_link();
    return stopping ? -EINTR : -ETIMEDOUT;
}

static int read_full(int fd, void *buffer, size_t size)
{
    unsigned char *bytes = buffer;
    while (size) {
        ssize_t count = read(fd, bytes, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
        bytes += count;
        size -= count;
    }
    return 0;
}
static int write_full(int fd, const void *buffer, size_t size)
{
    const unsigned char *bytes = buffer;
    while (size) {
        ssize_t count = write(fd, bytes, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
        bytes += count;
        size -= count;
    }
    return 0;
}

static void handle_command(int fd)
{
    struct timeval timeout = {.tv_sec = 3};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    struct wifi_command command = {0};
    struct wifi_reply reply = {.result = -EINVAL};
    char text[20000] = {0};
    if (!read_full(fd, &command, sizeof(command)) &&
        command.version == WIFI_COMMAND_VERSION && command.ssid_length <= 32 &&
        command.password_length <= 63) {
        if (command.operation == WIFI_STATUS) {
            reply.result = 0;
            reply.length = status_text(text, sizeof(text));
        } else if (command.operation == WIFI_SCAN || command.operation == WIFI_SCAN_JSON) {
            IOLog("[WIFI] scan starting\n");
            reply.result = wcn_station_scan(NULL,0);
            if (!reply.result)
                reply.result = wait_scan();
            if (!reply.result) {
                struct wcn_network networks[128];
                unsigned count = wcn_station_networks(networks, 128);
                IOLog("[WIFI] scan completed: %u result(s)\n", count);
                if (command.operation == WIFI_SCAN_JSON)
                    text[reply.length++] = '[';
                for (unsigned i = 0; i < count && reply.length + 150 < sizeof(text); i++) {
                    const struct wcn_network *network = &networks[i];
                    char ssid[33];
                    unsigned length = network->ssid_length > 32 ? 32 : network->ssid_length;
                    if (command.operation == WIFI_SCAN_JSON) {
                        char hex[65];
                        static const char digits[] = "0123456789abcdef";
                        for (unsigned j = 0; j < length; j++) {
                            unsigned char value = network->ssid[j];
                            hex[j * 2] = digits[value >> 4];
                            hex[j * 2 + 1] = digits[value & 15];
                        }
                        hex[length * 2] = 0;
                        reply.length += snprintf(text + reply.length, sizeof(text) - reply.length,
                            "%s{\"ssid_hex\":\"%s\",\"signal\":%d,\"frequency\":%u,\"security\":%u}",
                            i ? "," : "", hex, network->signal, network->frequency, network->security);
                        continue;
                    }
                    for (unsigned j = 0; j < length; j++) {
                        unsigned char value = network->ssid[j];
                        ssid[j] = value < 32 || value == 127 ? '?' : value;
                    }
                    ssid[length] = 0;
                    reply.length += snprintf(text + reply.length, sizeof(text) - reply.length,
                        "%3d dBm %4u MHz security=%02x %s\n",
                        network->signal, network->frequency, network->security, ssid);
                }
                if (command.operation == WIFI_SCAN_JSON)
                    text[reply.length++] = ']';
            }
            if (reply.result)
                IOLog("[WIFI] scan failed (%d)\n", reply.result);
        } else if (command.operation == WIFI_CONNECT && command.ssid_length) {
            reply.result = connect_network(&command);
            reply.length = status_text(text, sizeof(text));
        } else if (command.operation == WIFI_DISCONNECT) {
            stop_dhcp();
            joined_ssid_length = 0;
            wcn_station_leave();
            publish_link();
            reply.result = 0;
        }
    }
    if (command.operation == WIFI_STATUS || command.operation == WIFI_CONNECT)
        IOLog("[WIFI] control op=%u result=%d status: %s\n", command.operation,
              reply.result, reply.length ? text : "unavailable");
    explicit_bzero(&command, sizeof(command));
    (void)write_full(fd, &reply, sizeof(reply));
    (void)write_full(fd, text, reply.length);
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
          boot_id, (unsigned long long)monotonic_ms(), argv[0]);
    int result=-ENODEV;
    /* Linux allows 90s for MHI firmware startup; leave time for QMI/WMI. */
    uint64_t deadline=monotonic_ms()+180000;
    while(!stopping&&monotonic_ms()<deadline) {
        result=wcn_transport_open(&transport,event,NULL,&card);
        if(result!=-ENODEV&&result!=-ENOENT&&result!=-EBUSY)break;
        usleep(100000);
    }
    if (result) {
        IOLog("[WIFI] WCN7850 kernel transport unavailable (%d) boot=%s mono_ms=%llu stopping=%d\n",
              result, boot_id, (unsigned long long)monotonic_ms(), (int)stopping);
        return 1;
    }
    struct wcn_channel channels[WCN_MAX_CHANNELS];int count=0;
    struct wcn_regulatory selected;
    deadline=monotonic_ms()+5000;
    while(!stopping&&monotonic_ms()<deadline) {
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
        find_interface();
        if (!interface[0]) {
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
        IOLog("[WIFI] WCN7850 station service ready on %s; control %s\n",interface,WIFI_SOCKET);
        while(!stopping) {
            if (dhcp_running()) {
                struct wcn_station_status link;
                wcn_station_status(&link);
                if (!link.authorized)
                    stop_dhcp();
            }
            struct pollfd descriptor={.fd=listener,.events=POLLIN};
            int wait=poll(&descriptor,1,200);
            if(wait<0&&errno!=EINTR){result=-errno;break;}
            if(wait<=0)continue;
            int client=accept4(listener,NULL,NULL,SOCK_CLOEXEC);
            if(client>=0){handle_command(client);close(client);}
        }
        if(!result)result=wcn_transport_error(transport);
        if(!result)result=wcn_station_error();
        if(!result&&atomic_load(&regulatory_changed))result=-ESTALE;
    } else IOLog("[WIFI] WCN7850 station startup failed (%d)\n",result);
    if(listener>=0){close(listener);unlink(WIFI_SOCKET);}
    stop_dhcp();
    atomic_store(&publisher_stop,true);if(publishing)pthread_join(publish_thread,NULL);
    if(constructed){wcn_station_down();(void)wcn_transport_carrier(transport,false);}
    atomic_store(&station_live,false);
    wcn_transport_close(transport);
    if(constructed)wcn_station_destroy();
    if(a20_wifi_kmsg_fd>=0)close(a20_wifi_kmsg_fd);
    return result?1:0;
}
