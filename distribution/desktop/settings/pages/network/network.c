/* distribution/desktop/settings/pages/network/network.c — Network & internet: every adapter, whether it is connected, and its addresses. */
#include "settings/settings.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NETWORK_DIRECTORY "/sys/class/net"
#define ADAPTER_LIMIT     16

typedef struct {
    char name[IF_NAMESIZE];
    char address[INET6_ADDRSTRLEN];        /* the first IPv4 address, else the first IPv6 one */
    int  up, wireless, has_ipv4;
} adapter_t;

static adapter_t *adapter_find(adapter_t *adapters, int *count, const char *name) {
    for (int index = 0; index < *count; index++)
        if (strcmp(adapters[index].name, name) == 0) return &adapters[index];
    if (*count == ADAPTER_LIMIT) return NULL;
    adapter_t *adapter = &adapters[(*count)++];
    memset(adapter, 0, sizeof(*adapter));
    snprintf(adapter->name, sizeof(adapter->name), "%s", name);
    char path[128];
    snprintf(path, sizeof(path), NETWORK_DIRECTORY "/%s/wireless", name);
    adapter->wireless = access(path, F_OK) == 0;
    return adapter;
}

/* The adapters from getifaddrs, the loopback left out. */
static int adapters_read(adapter_t *adapters) {
    struct ifaddrs *list, *item;
    int count = 0;
    if (getifaddrs(&list) < 0) return 0;
    for (item = list; item; item = item->ifa_next) {
        if (item->ifa_flags & IFF_LOOPBACK) continue;
        adapter_t *adapter = adapter_find(adapters, &count, item->ifa_name);
        if (!adapter) continue;
        adapter->up |= (item->ifa_flags & IFF_RUNNING) != 0;
        if (!item->ifa_addr) continue;
        int family = item->ifa_addr->sa_family;
        if (family == AF_INET && !adapter->has_ipv4) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)item->ifa_addr)->sin_addr, adapter->address, sizeof(adapter->address));
            adapter->has_ipv4 = 1;
        } else if (family == AF_INET6 && !adapter->address[0])
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)item->ifa_addr)->sin6_addr, adapter->address, sizeof(adapter->address));
    }
    freeifaddrs(list);
    return count;
}

void network_page_draw(page_t *page) {
    adapter_t adapters[ADAPTER_LIMIT];
    int count = adapters_read(adapters);
    page_section(page, "Adapters");
    if (count == 0) { page_row(page, "ic_fluent_plug_disconnected_20_regular", "No network adapter", "The computer has no network card the system can use yet"); return; }
    for (int index = 0; index < count; index++) {
        const adapter_t *adapter = &adapters[index];
        char title[64], detail[128];
        snprintf(title, sizeof(title), "%s (%s)", adapter->wireless ? "Wi-Fi" : "Ethernet", adapter->name);
        if (!adapter->up) snprintf(detail, sizeof(detail), "Not connected");
        else if (adapter->address[0]) snprintf(detail, sizeof(detail), "Connected \u00b7 address %s", adapter->address);
        else snprintf(detail, sizeof(detail), "Connected \u00b7 waiting for an address");
        page_row(page, adapter->wireless ? "ic_fluent_wifi_1_20_regular" : "ic_fluent_network_adapter_16_regular", title, detail);
    }
}
