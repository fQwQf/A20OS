/* SPDX-License-Identifier: BSD-3-Clause
 * Built as a separate userspace program with the upstream GPL Wi-Fi stack. */
#define _GNU_SOURCE
#include "station_network.h"

#include "rtw89_glue.h"
#include "uapi/a20/wifi.h"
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

extern int rtw89_selftest(void);
extern uintptr_t rtw88_kfree_min_addr;
extern int rtw88_log_level;
extern int a20_wifi_kmsg_fd;
extern void IOLog(const char *format, ...);

static int hardware = -1;
static volatile sig_atomic_t stopping;
static atomic_bool interrupt_polling, datapath_stopping, link_changed;
static pthread_t datapath;
static struct a20_wifi_info card;
extern char **environ;

static void wifi_error(const char *operation)
{
    int error = errno;
    IOLog("[WIFI] %s: %s (errno=%d)\n", operation, strerror(error), error);
    (void)fsync(STDERR_FILENO);
    errno = error;
}

static void stop_signal(int signal) { (void)signal; stopping = 1; }


static uint32_t config_read(void *context, unsigned offset, unsigned width)
{
    (void)context;
    struct a20_wifi_cfg cfg = {.offset = offset, .width = width};
    if (ioctl(hardware, A20_WIFI_CFG_READ, &cfg)) {
        wifi_error("PCI config read");
        return UINT32_MAX;
    }
    return cfg.value;
}

static void config_write(void *context, unsigned offset, unsigned width, uint32_t value)
{
    (void)context;
    struct a20_wifi_cfg cfg = {.offset = offset, .width = width, .value = value};
    if (ioctl(hardware, A20_WIFI_CFG_WRITE, &cfg))
        wifi_error("PCI config write");
}

struct allocation {
    struct a20_wifi_dma dma;
    void *memory;
};

static void *dma_allocate(void *context, size_t size, uint64_t *bus, void **cookie)
{
    (void)context;
    struct allocation *allocation = calloc(1, sizeof(*allocation));
    if (!allocation)
        return NULL;
    allocation->dma.size = size;
    if (ioctl(hardware, A20_WIFI_DMA_ALLOC, &allocation->dma)) {
        wifi_error("DMA allocation");
        free(allocation);
        return NULL;
    }
    allocation->memory = mmap(NULL, allocation->dma.size, PROT_READ | PROT_WRITE,
                              MAP_SHARED, hardware,
                              allocation->dma.token * A20_WIFI_DMA_OFFSET);
    if (allocation->memory == MAP_FAILED) {
        wifi_error("DMA mapping");
        (void)ioctl(hardware, A20_WIFI_DMA_FREE, &allocation->dma);
        free(allocation);
        return NULL;
    }
    *bus = allocation->dma.bus_address;
    *cookie = allocation;
    return allocation->memory;
}

static void dma_release(void *context, void *cookie)
{
    (void)context;
    struct allocation *allocation = cookie;
    /* DMA_FREE revokes the one user mapping before releasing its pages. */
    if (ioctl(hardware, A20_WIFI_DMA_FREE, &allocation->dma))
        wifi_error("DMA release");
    free(allocation);
}

static void irq_enable(void *context, bool enabled)
{
    (void)context;
    atomic_store(&interrupt_polling, enabled);
}
static void changed(void *context)
{
    (void)context;
    atomic_store(&link_changed, true);
}
static void received(void *context, const uint8_t *frame, size_t length)
{
    (void)context;
    if (write(hardware, frame, length) < 0 && errno != EAGAIN && errno != ENETDOWN)
        wifi_error("receive transport");
}

static void publish_link(void)
{
    struct rtw89_glue_link state;
    rtw89_glue_link(&state);
    struct a20_wifi_link link = {
        .authorized = state.state == RTW89_GLUE_LINK_CONNECTED && state.authorized,
    };
    if (ioctl(hardware, A20_WIFI_LINK, &link))
        wifi_error("carrier");
}

static void *pump(void *argument)
{
    (void)argument;
    uint8_t packet[2048];
    ssize_t pending = 0;
    while (!atomic_load(&datapath_stopping)) {
        if (atomic_load(&interrupt_polling))
            rtw89_glue_interrupt();
        if (atomic_exchange(&link_changed, false))
            publish_link();
        if (!pending) {
            ssize_t length = read(hardware, packet, sizeof(packet));
            if (length > 0)
                pending = length;
        }
        if (pending && rtw89_glue_tx_room()) {
            uint8_t *frame;
            void *handle = rtw89_glue_tx_alloc(pending, &frame);
            if (handle) {
                memcpy(frame, packet, pending);
                (void)rtw89_glue_tx(handle); /* consumes the handle on all paths */
                pending = 0;
            }
        }
        usleep(1000);
    }
    return NULL;
}

static const struct wifi_radio_ops radio_ops;
static struct wifi_network network = {.radio = &radio_ops};

static size_t status_text(char *buffer, size_t capacity)
{
    struct rtw89_glue_link link;
    rtw89_glue_link(&link);
    char address[INET_ADDRSTRLEN];
    if (!link.authorized || !wifi_dhcp_running(&network) || !wifi_lease_address(&network, address))
        snprintf(address, sizeof(address), "none");
    return snprintf(buffer, capacity,
                    "interface=%s state=%u authorized=%u frequency=%u signal=%d error=%d "
                    "tx=%u rx=%u ip=%s\n",
                    network.interface, link.state, link.authorized, link.freq, link.signal,
                    link.last_error, link.tx_frames, link.rx_frames, address);
}

static int wait_scan(void)
{
    uint64_t deadline = wifi_monotonic_ms() + 20000;
    while (rtw89_glue_scanning() && !stopping) {
        if (wifi_monotonic_ms() >= deadline)
            return -ETIMEDOUT;
        usleep(20000);
    }
    return stopping ? -EINTR : 0;
}

static struct wifi_link_state radio_link(void)
{
    struct rtw89_glue_link link;
    rtw89_glue_link(&link);
    return (struct wifi_link_state){
        .idle = link.state == RTW89_GLUE_LINK_DOWN, .connected = link.state == RTW89_GLUE_LINK_CONNECTED,
        .authorized = link.authorized, .error = link.last_error,
    };
}

static bool radio_stopping(void) { return stopping; }

static int directed_scan(const struct wifi_command *command)
{
    int rc = rtw89_glue_scan_for((const uint8_t *)command->ssid, command->ssid_length);
    return rc ? rc : wait_scan();
}

static int join_network(const struct wifi_command *command)
{
    return rtw89_glue_join((const uint8_t *)command->ssid, command->ssid_length,
                         command->password, command->password_length);
}

static const struct wifi_radio_ops radio_ops = {
    .link = radio_link, .stopping = radio_stopping, .scan = directed_scan,
    .join = join_network, .leave = rtw89_glue_leave, .publish = publish_link,
};

static int scan_networks(struct wifi_scan_report *report)
{
    int rc = rtw89_glue_scan();
    if (!rc)
        rc = wait_scan();
    if (rc)
        return rc;
    struct rtw89_glue_bss networks[128];
    unsigned count = rtw89_glue_scan_results(networks, sizeof(networks) / sizeof(networks[0]));
    IOLog("[WIFI] scan completed: %u result(s)\n", count);
    for (unsigned i = 0; i < count; i++)
        wifi_scan_result(report, networks[i].ssid, networks[i].ssid_len,
                         networks[i].signal, networks[i].freq, networks[i].security);
    return 0;
}

int main(int argc, char **argv)
{
    rtw88_kfree_min_addr = 0;
    rtw88_log_level = 2;
    if (argc == 2 && !strcmp(argv[1], "--self-test")) {
        int result = rtw89_selftest();
        printf("rtw89 self-test %s\n", result ? "FAIL" : "PASS");
        return result ? 1 : 0;
    }
    if (argc != 1) {
        fprintf(stderr, "usage: rtw89d [--self-test]\n");
        return 2;
    }
    signal(SIGINT, stop_signal);
    signal(SIGTERM, stop_signal);
    signal(SIGPIPE, SIG_IGN);
    a20_wifi_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    IOLog("[WIFI] service starting; opening PCI transport\n");
    hardware = open("/dev/rtw89", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (hardware < 0 || ioctl(hardware, A20_WIFI_INFO, &card) ||
        card.version != A20_WIFI_ABI) {
        wifi_error("open hardware transport / INFO");
        return 1;
    }
    IOLog("[WIFI] PCI %04x:%04x subsystem=%04x:%04x BAR2 bytes=%llu\n",
          card.vendor, card.device, card.subvendor, card.subdevice,
          (unsigned long long)card.mmio_size);
    void *mmio = mmap(NULL, card.mmio_size, PROT_READ | PROT_WRITE, MAP_SHARED, hardware, 0);
    if (mmio == MAP_FAILED) {
        wifi_error("map BAR2");
        close(hardware);
        return 1;
    }
    IOLog("[WIFI] BAR2 user mapping ready; probing radio\n");
    struct rtw89_glue_platform platform = {
        .cfg_read = config_read, .cfg_write = config_write,
        .dma_alloc = dma_allocate, .dma_free = dma_release,
        .irq_enable = irq_enable, .link_changed = changed, .rx_frame = received,
    };
    struct rtw89_glue_device device = {
        .vendor = card.vendor, .device = card.device, .revision = card.revision,
        .subsystem_vendor = card.subvendor, .subsystem_device = card.subdevice,
        .mmio_base = mmio, .mmio_len = card.mmio_size,
    };
    int thread_error = pthread_create(&datapath, NULL, pump, NULL);
    int result = thread_error ? -thread_error : rtw89_glue_probe(&platform, &device);
    IOLog("[WIFI] radio probe result=%d\n", result);
    if (!result) {
        struct rtw89_glue_info radio;
        struct a20_wifi_hwaddr address = {0};
        if (!rtw89_glue_get_info(&radio))
            result = -ENODEV;
        else {
            memcpy(address.mac, radio.mac, 6);
            if (ioctl(hardware, A20_WIFI_HWADDR, &address))
                result = -errno;
            else
                memcpy(card.mac, radio.mac, 6);
        }
        IOLog("[WIFI] permanent MAC publication result=%d\n", result);
    }
    if (!result) {
        result = rtw89_glue_up();
        IOLog("[WIFI] radio start result=%d\n", result);
    }
    int listener = -1;
    if (!result) {
        wifi_find_interface(&network, card.mac);
        if (!network.interface[0])
            result = -ENODEV;
    }
    if (!result) {
        umask(0077);
        mkdir("/run", 0755);
        listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", WIFI_SOCKET);
        unlink(WIFI_SOCKET);
        if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) ||
            listen(listener, 4))
            result = -errno;
    }
    if (!result) {
        IOLog("[WIFI] rtw89 radio ready on %s; control %s\n", network.interface, WIFI_SOCKET);
        while (!stopping) {
            if (wifi_dhcp_running(&network)) {
                struct rtw89_glue_link link;
                rtw89_glue_link(&link);
                if (link.state != RTW89_GLUE_LINK_CONNECTED || !link.authorized)
                    wifi_stop_dhcp(&network);
            }
            struct pollfd descriptor = {.fd = listener, .events = POLLIN};
            if (poll(&descriptor, 1, 200) <= 0)
                continue;
            int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
            if (client >= 0) {
                wifi_handle_command(client, &network, status_text, scan_networks);
                close(client);
            }
        }
    } else {
        IOLog("[WIFI] bring-up failed (%d); see the preceding rtw89 diagnostic\n", result);
    }
    if (listener >= 0) {
        close(listener);
        unlink(WIFI_SOCKET);
    }
    /* Keep interrupt processing alive until the radio has drained its work. */
    wifi_stop_dhcp(&network);
    rtw89_glue_down();
    atomic_store(&datapath_stopping, true);
    if (!thread_error)
        pthread_join(datapath, NULL);
    rtw89_glue_remove();
    (void)ioctl(hardware, A20_WIFI_QUIESCE, NULL);
    close(hardware);
    return result ? 1 : 0;
}
