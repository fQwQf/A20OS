/* Connection and IPv4 lease lifecycle, shared by the supervised station services. */
#define _GNU_SOURCE
#include "station_network.h"
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
extern void IOLog(const char *, ...);

uint64_t wifi_monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

void wifi_find_interface(struct wifi_network *net, const uint8_t mac[6])
{
    int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct if_nameindex *names = if_nameindex();
    if (socket_fd >= 0 && names) {
        for (struct if_nameindex *name = names; name->if_index; name++) {
            struct ifreq request = {0};
            snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", name->if_name);
            if (!ioctl(socket_fd, SIOCGIFHWADDR, &request) &&
                !memcmp(request.ifr_hwaddr.sa_data, mac, 6)) {
                snprintf(net->interface, sizeof(net->interface), "%s", name->if_name);
                break;
            }
        }
    }
    if (names)
        if_freenameindex(names);
    if (socket_fd >= 0)
        close(socket_fd);
}

static int wifi_address_text(struct wifi_network *net, char *out, size_t size)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq request = {0};
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", net->interface);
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

static void wifi_clear_dhcp_state(struct wifi_network *net)
{
    net->dhcp_pid = 0;
    unlink("/run/a20-wifi-lease");
    unlink("/run/a20-wifi-capport");
}

bool wifi_dhcp_running(struct wifi_network *net)
{
    if (net->dhcp_pid <= 0)
        return false;
    pid_t result;
    do {
        result = waitpid(net->dhcp_pid, NULL, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == net->dhcp_pid || (result < 0 && errno == ECHILD)) {
        wifi_clear_dhcp_state(net);
        return false;
    }
    return result == 0;
}

void wifi_stop_dhcp(struct wifi_network *net)
{
    if (wifi_dhcp_running(net)) {
        kill(-net->dhcp_pid, SIGTERM);
        uint64_t deadline = wifi_monotonic_ms() + 2000;
        while (wifi_dhcp_running(net) && wifi_monotonic_ms() < deadline)
            usleep(20000);
        if (wifi_dhcp_running(net)) {
            kill(-net->dhcp_pid, SIGKILL);
            while (waitpid(net->dhcp_pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    wifi_clear_dhcp_state(net);
}

bool wifi_lease_address(struct wifi_network *net, char address[INET_ADDRSTRLEN])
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
    return wifi_address_text(net, address, INET_ADDRSTRLEN) && !strcmp(lease, address);
}

static int wifi_start_dhcp(struct wifi_network *net)
{
    wifi_stop_dhcp(net);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq request = {0};
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", net->interface);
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
    char *arguments[] = {"udhcpc", "-f", "-n", "-R", "-t", "5", "-O", "114", "-O", "121", "-i", net->interface,
                         "-s", (char *)script, NULL};
    posix_spawnattr_t attr;
    error = posix_spawnattr_init(&attr);
    if (error)
        return -error;
    error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    if (!error)
        error = posix_spawnattr_setpgroup(&attr, 0);
    if (!error)
        error = posix_spawnp(&net->dhcp_pid, "udhcpc", NULL, &attr, arguments, environ);
    posix_spawnattr_destroy(&attr);
    if (error) {
        net->dhcp_pid = 0;
        return -error;
    }
    uint64_t deadline = wifi_monotonic_ms() + 20000;
    while (!net->radio->stopping() && wifi_monotonic_ms() < deadline) {
        if (!wifi_dhcp_running(net))
            return -ENETUNREACH;
        struct wifi_link_state link = net->radio->link();
        if (!link.authorized) {
            wifi_stop_dhcp(net);
            return -ENETDOWN;
        }
        char address[INET_ADDRSTRLEN];
        if (wifi_lease_address(net, address)) {
            IOLog("[WIFI] DHCP lease ready on %s address=%s\n", net->interface, address);
            return 0;
        }
        usleep(50000);
    }
    wifi_stop_dhcp(net);
    return net->radio->stopping() ? -EINTR : -ETIMEDOUT;
}

int wifi_connect_network(struct wifi_network *net, const struct wifi_command *command)
{
    struct wifi_link_state current = net->radio->link();
    if (current.connected && current.authorized &&
        net->joined_ssid_length == command->ssid_length &&
        net->joined_with_password == (command->password_length != 0) &&
        !memcmp(net->joined_ssid, command->ssid, net->joined_ssid_length)) {
        char address[INET_ADDRSTRLEN];
        IOLog("[WIFI] already associated; preserving radio link\n");
        if (wifi_dhcp_running(net) && wifi_lease_address(net, address))
            return 0;
        return wifi_start_dhcp(net);
    }
    wifi_stop_dhcp(net);
    net->joined_ssid_length = 0;
    if (!current.idle) {
        net->radio->leave();
        net->radio->publish();
    }
    IOLog("[WIFI] directed scan starting\n");
    int result = net->radio->scan(command);
    if (result) {
        IOLog("[WIFI] directed scan failed (%d)\n", result);
        return result;
    }
    IOLog("[WIFI] association/authentication starting\n");
    result = net->radio->join(command);
    if (result) {
        IOLog("[WIFI] association request failed (%d)\n", result);
        return result;
    }
    uint64_t deadline = wifi_monotonic_ms() + 45000;
    while (!net->radio->stopping() && wifi_monotonic_ms() < deadline) {
        struct wifi_link_state link = net->radio->link();
        if (link.connected && link.authorized) {
            memcpy(net->joined_ssid, command->ssid, command->ssid_length);
            net->joined_ssid_length = command->ssid_length;
            net->joined_with_password = command->password_length != 0;
            net->radio->publish();
            IOLog("[WIFI] authenticated; DHCP starting on %s\n", net->interface);
            result = wifi_start_dhcp(net);
            IOLog("[WIFI] DHCP completed (%d)\n", result);
            return result;
        }
        if (link.idle && link.error) {
            IOLog("[WIFI] association/authentication failed (%d)\n", link.error);
            return link.error;
        }
        usleep(50000);
    }
    IOLog("[WIFI] association/authentication timed out\n");
    net->radio->leave();
    net->radio->publish();
    return net->radio->stopping() ? -EINTR : -ETIMEDOUT;
}

static int wifi_read_full(int fd, void *buffer, size_t size)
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

static int wifi_write_full(int fd, const void *buffer, size_t size)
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

void wifi_scan_result(struct wifi_scan_report *report, const void *ssid, unsigned length,
                      int signal, unsigned frequency, unsigned security)
{
    const uint8_t *bytes = ssid;
    char name[65];
    if (length > 32)
        length = 32;
    if (report->json) {
        static const char hex[] = "0123456789abcdef";
        for (unsigned i = 0; i < length; i++) {
            name[2 * i] = hex[bytes[i] >> 4];
            name[2 * i + 1] = hex[bytes[i] & 15];
        }
        name[2 * length] = 0;
    } else {
        for (unsigned i = 0; i < length; i++)
            name[i] = bytes[i] < 32 || bytes[i] == 127 ? '?' : bytes[i];
        name[length] = 0;
    }

    char row[192];
    int n;
    if (report->json)
        n = snprintf(row, sizeof(row), "%s{\"ssid_hex\":\"%s\",\"signal\":%d,\"frequency\":%u,\"security\":%u}",
                     report->length > 1 ? "," : "", name, signal, frequency, security);
    else
        n = snprintf(row, sizeof(row), "%3d dBm %4u MHz security=%02x %s\n",
                     signal, frequency, security, name);
    /* Keep room for the closing bracket. Emit only complete entries. */
    if (n >= 0 && (size_t)n < sizeof(row) && report->length + n < report->capacity) {
        memcpy(report->text + report->length, row, n);
        report->length += n;
    }
}
void wifi_handle_command(int fd, struct wifi_network *net,
                         size_t (*status)(char *, size_t),
                         int (*scan)(struct wifi_scan_report *))
{
    struct timeval timeout = {.tv_sec = 3};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    struct wifi_command command = {0};
    struct wifi_reply reply = {.result = -EINVAL};
    char text[20000] = {0};
    if (!wifi_read_full(fd, &command, sizeof(command)) &&
        command.version == WIFI_COMMAND_VERSION && command.ssid_length <= 32 &&
        command.password_length <= 63) {
        if (command.operation == WIFI_STATUS) {
            reply.result = 0;
            reply.length = status(text, sizeof(text));
        } else if (command.operation == WIFI_SCAN || command.operation == WIFI_SCAN_JSON) {
            IOLog("[WIFI] scan starting\n");
            struct wifi_scan_report report = {
                .text = text, .capacity = sizeof(text), .json = command.operation == WIFI_SCAN_JSON,
            };
            if (report.json)
                text[report.length++] = '[';
            reply.result = scan(&report);
            if (!reply.result) {
                if (report.json)
                    text[report.length++] = ']';
                reply.length = report.length;
            }
            if (reply.result)
                IOLog("[WIFI] scan failed (%d)\n", reply.result);
        } else if (command.operation == WIFI_CONNECT && command.ssid_length) {
            reply.result = wifi_connect_network(net, &command);
            reply.length = status(text, sizeof(text));
        } else if (command.operation == WIFI_DISCONNECT) {
            wifi_stop_dhcp(net);
            net->joined_ssid_length = 0;
            net->radio->leave();
            net->radio->publish();
            reply.result = 0;
        }
    }
    if (command.operation == WIFI_STATUS || command.operation == WIFI_CONNECT)
        IOLog("[WIFI] control op=%u result=%d status: %s\n", command.operation,
              reply.result, reply.length ? text : "unavailable");
    explicit_bzero(&command, sizeof(command));
    (void)wifi_write_full(fd, &reply, sizeof(reply));
    (void)wifi_write_full(fd, text, reply.length);
}
