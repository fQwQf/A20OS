/* Execute the real publisher and lease checks with a modeled DHCP child. */
#define main daemon_main_unused
#define waitpid test_waitpid
#define unlink test_unlink
#define fopen test_fopen
#define open test_open
#include "../../../user/wifi/station_network.c"
#include "../../../user/wifi/wcn7850d.c"
#undef open
#undef fopen
#undef unlink
#undef waitpid
#undef main
#include <assert.h>
static atomic_int adapter_fault,transport_fault,last_carrier,last_auth_error;
static atomic_uint published;
static char lease_contents[32];
static unsigned cleared;
static unsigned scans, leaves;
static bool exited, interrupted;
int a20_wifi_kmsg_fd;
void IOLog(const char *f,...){(void)f;}
void wcn_station_status(struct wcn_station_status *s){memset(s,0,sizeof(*s));s->state=WCN_STATION_CONNECTED;s->authorized=1;s->error=atomic_load(&last_auth_error);}
int wcn_station_error(void){return atomic_load(&adapter_fault);}
int wcn_transport_error(struct wcn_transport *t){(void)t;return atomic_load(&transport_fault);}
int wcn_transport_carrier(struct wcn_transport *t,bool up){(void)t;atomic_store(&last_carrier,up);atomic_fetch_add(&published,1);return 0;}
int wcn_station_scan(const uint8_t *ssid,size_t length)
{
    assert(length==4 && !memcmp(ssid,"test",length));
    scans++;
    return -EAGAIN;
}
int wcn_station_scanning(void){assert(!"no scan running");return 0;}
int wcn_station_cancel_scan(void){assert(!"no scan running");return 0;}
int wcn_station_join(const uint8_t *ssid,size_t length,const uint8_t *password,size_t bytes)
{
    (void)ssid;(void)length;(void)password;(void)bytes;
    assert(!"association must wait for scan results");
    return 0;
}
void wcn_station_leave(void){leaves++;}

pid_t test_waitpid(pid_t pid, int *status, int flags)
{
    (void)status;
    assert(pid==42 && flags==WNOHANG);
    if (interrupted) {
        interrupted=false;
        errno=EINTR;
        return -1;
    }
    return exited ? pid : 0;
}

int test_unlink(const char *path)
{
    if (!strcmp(path,"/run/a20-wifi-lease"))
        cleared |= 1;
    else if (!strcmp(path,"/run/a20-wifi-capport"))
        cleared |= 2;
    else
        assert(!"unexpected unlink");
    return 0;
}

FILE *test_fopen(const char *path, const char *mode)
{
    assert(!strcmp(path,"/run/a20-wifi-lease") && !strcmp(mode,"r"));
    return fmemopen(lease_contents, strlen(lease_contents), mode);
}

static int reg_fd;
int test_open(const char *path, int flags, ...)
{
    assert(strstr(path,"/var/log/a20/reg-unknown-phy") && (flags&O_EXCL));
    assert(!ftruncate(reg_fd,0) && !lseek(reg_fd,0,SEEK_SET));
    return dup(reg_fd);
}

void wcn_station_event(unsigned type,uint32_t id,const void *p,size_t n)
{
    (void)type;(void)id;(void)p;(void)n;
}

static void test_regulatory_replay(void)
{
    FILE *wire=tmpfile();
    assert(wire);
    reg_fd=fileno(wire);
    uint32_t p[23]={0x3a001,609U<<16|56};
    p[5]=2; p[11]=40; p[14]=1;
    p[16]=18U<<16|16; p[17]=608U<<16|12;
    p[18]=2402U|(2482U<<16); p[19]=40U|(20U<<16);
    p[21]=18U<<16; /* valid trailing FCC array */
    size_t bytes=22*sizeof(*p);
    event(NULL,A20_WCN_WMI_EVENT,0,p,bytes);
    assert(domain_ready && !domain_error && boot_domain.count==1);
    uint32_t saved[23];
    assert(pread(reg_fd,saved,bytes,0)==(ssize_t)bytes && !memcmp(saved,p,bytes));
    atomic_store(&station_live,true);
    p[3]=1; p[21]++; /* truncated auxiliary array on unused PHY 1 */
    event(NULL,A20_WCN_WMI_EVENT,0,p,bytes);
    assert(domain_ready && !domain_error && !atomic_load(&regulatory_changed));
    p[3]=0;
    event(NULL,A20_WCN_WMI_EVENT,0,p,bytes);
    assert(!domain_ready && domain_error==-EPROTO && atomic_load(&regulatory_changed));
    assert(pread(reg_fd,saved,bytes,0)==(ssize_t)bytes && !memcmp(saved,p,bytes));
    atomic_store(&station_live,false);
    atomic_store(&regulatory_changed,false);
    fclose(wire);
    puts("PASS: regulatory replay preserves exact wire bytes and isolates active PHY failures from the secondary PHY");
}

static void test_lease(void)
{
    char status[256];
    snprintf(network.interface,sizeof(network.interface),"lo");
    network.dhcp_pid=42;
    interrupted=true;
    assert(wifi_dhcp_running(&network) && !cleared);
    strcpy(lease_contents,"192.0.2.12\n");
    status_text(status,sizeof(status));
    assert(strstr(status,"ip=none"));
    strcpy(lease_contents,"127.0.0.1\n");
    status_text(status,sizeof(status));
    assert(strstr(status,"ip=127.0.0.1"));
    exited=true;
    status_text(status,sizeof(status));
    assert(strstr(status,"ip=none") && !network.dhcp_pid && cleared==3);
    puts("PASS: stale or mismatched DHCP leases and captive portal information never mark Wi-Fi online");
}

static void test_reconnect_security(void)
{
    struct wifi_command command = {.ssid_length=4,.ssid="test"};
    memcpy(network.joined_ssid,command.ssid,command.ssid_length);
    network.joined_ssid_length=command.ssid_length;
    network.joined_with_password=false;
    network.dhcp_pid=42;
    exited=false;
    assert(!wifi_connect_network(&network, &command) && !scans && !leaves);
    network.dhcp_pid=0;
    command.password_length=8;
    assert(wifi_connect_network(&network, &command)==-EAGAIN && scans==1 && leaves==1);
    puts("PASS: selecting the protected hotspot leaves an existing open association with the same SSID");
}

static int scan_report(struct wifi_scan_report *report)
{
    const uint8_t ssid[] = {'A', 0, 0xff};
    wifi_scan_result(report, ssid, sizeof(ssid), -41, 5180, 2);
    wifi_scan_result(report, "", 0, -72, 2412, 0);
    return 0;
}

static void test_control_socket(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct wifi_command cmd = {.version = WIFI_COMMAND_VERSION, .operation = WIFI_SCAN_JSON};
    assert(!wifi_write_full(pair[0], &cmd, sizeof(cmd)));
    wifi_handle_command(pair[1], &network, status_text, scan_report);
    struct wifi_reply reply;
    assert(!wifi_read_full(pair[0], &reply, sizeof(reply)) && !reply.result);
    const char expected[] =
        "[{\"ssid_hex\":\"4100ff\",\"signal\":-41,\"frequency\":5180,\"security\":2},"
        "{\"ssid_hex\":\"\",\"signal\":-72,\"frequency\":2412,\"security\":0}]";
    char text[sizeof(expected)] = {0};
    assert(reply.length == sizeof(expected) - 1);
    assert(!wifi_read_full(pair[0], text, reply.length) && !strcmp(expected, text));
    cmd.ssid_length = sizeof(cmd.ssid) + 1;
    assert(!wifi_write_full(pair[0], &cmd, sizeof(cmd)));
    wifi_handle_command(pair[1], &network, status_text, scan_report);
    assert(!wifi_read_full(pair[0], &reply, sizeof(reply)) && reply.result == -EINVAL && !reply.length);
    close(pair[0]);
    close(pair[1]);
    puts("PASS: control socket preserves binary and hidden SSIDs and rejects invalid lengths");
}

int main(void){
    test_control_socket();
    test_regulatory_replay();
    pthread_t t;atomic_store(&station_live,true);atomic_store(&last_auth_error,-EACCES);
    assert(!pthread_create(&t,NULL,publisher,NULL));
    while(!atomic_load(&published))usleep(1000);
    assert(!stopping&&atomic_load(&last_carrier)); /* Wrong password is retryable. */
    atomic_store(&adapter_fault,-ETIMEDOUT);
    for(unsigned i=0;i<1000&&!stopping;i++)usleep(1000);
    assert(stopping&&!atomic_load(&last_carrier));
    atomic_store(&publisher_stop,true);pthread_join(t,NULL);
    atomic_store(&adapter_fault,0);atomic_store(&transport_fault,-ENODEV);
    atomic_store(&publisher_stop,false);stopping=0;
    assert(!pthread_create(&t,NULL,publisher,NULL));
    for(unsigned i=0;i<1000&&!stopping;i++)usleep(1000);
    assert(stopping);atomic_store(&publisher_stop,true);pthread_join(t,NULL);
    puts("PASS: actual publisher withdraws carrier and exits on fatal adapter/transport errors, preserving authentication retries");
    test_lease();
    test_reconnect_security();
}
