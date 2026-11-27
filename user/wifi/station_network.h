#ifndef A20_WIFI_STATION_NETWORK_H
#define A20_WIFI_STATION_NETWORK_H
#include "control.h"
#include <net/if.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct wifi_link_state { bool idle, connected, authorized; int error; };
struct wifi_radio_ops {
    struct wifi_link_state (*link)(void);
    bool (*stopping)(void);
    int (*scan)(const struct wifi_command *);
    int (*join)(const struct wifi_command *);
    void (*leave)(void);
    void (*publish)(void);
};
struct wifi_network {
    const struct wifi_radio_ops *radio;
    char interface[IF_NAMESIZE];
    pid_t dhcp_pid;
    uint8_t joined_ssid[32];
    uint32_t joined_ssid_length;
    bool joined_with_password;
};
uint64_t wifi_monotonic_ms(void);
void wifi_find_interface(struct wifi_network *, const uint8_t mac[6]);
bool wifi_dhcp_running(struct wifi_network *);
bool wifi_lease_address(struct wifi_network *, char address[INET_ADDRSTRLEN]);
void wifi_stop_dhcp(struct wifi_network *);
int wifi_connect_network(struct wifi_network *, const struct wifi_command *);
struct wifi_scan_report {
    char *text;
    size_t capacity, length;
    bool json;
};
void wifi_scan_result(struct wifi_scan_report *, const void *ssid, unsigned length,
                      int signal, unsigned frequency, unsigned security);
void wifi_handle_command(int fd, struct wifi_network *,
                         size_t (*status)(char *, size_t),
                         int (*scan)(struct wifi_scan_report *));
#endif
