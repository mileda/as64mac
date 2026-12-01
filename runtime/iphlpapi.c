// IP Helper (iphlpapi), the three calls AS64's router uses (AS64 source: game/multiplayer/mp_router.cpp
// GetLocalAddresses, eSocket, eRouter::Send): the IPv4 adapters, an interface's row, the interface toward an address.
// Built from getifaddrs: an adapter is an interface with an IPv4 address (the first one), as GetAdaptersInfo lists
// them; loopback is left out as Windows leaves it out. Types: utun / ppp / ipsec are IF_TYPE_PPP (23), the rest
// Ethernet (6). shortcut: Wi-Fi is reported as Ethernet (Windows: IF_TYPE_IEEE80211 71; the game only tells PPP and
// loopback apart), AdapterName is the BSD name not a GUID, gateway / DHCP / WINS are empty.
// Self-test: runtime/ws2_32_test.c.
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"

enum { NO_ERROR = 0, ERROR_INVALID_PARAMETER_ = 87, ERROR_BUFFER_OVERFLOW = 111, ERROR_NO_DATA = 232,
       ERROR_INVALID_DATA = 13, ERROR_NOT_FOUND = 1168 };
enum { ADAPTER_SIZE = 704 };  // sizeof(IP_ADAPTER_INFO) on x64

typedef struct { char name[IFNAMSIZ]; uint32_t index, type, mtu, speed, up, ip, mask; uint8_t mac[6]; int has_mac; } If;
static int if_type(const char *n) { return !strncmp(n, "utun", 4) || !strncmp(n, "ppp", 3) || !strncmp(n, "ipsec", 5) ? 23 : 6; }
// The interfaces (n at most); with v4 set, only those with an IPv4 address, loopback left out.
static int interfaces(If *out, int n, int v4) {
    struct ifaddrs *all;
    if (getifaddrs(&all)) return 0;
    int k = 0;
    for (struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_LINK) continue;
        if (k == n) break;
        If *f = &out[k];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%s", a->ifa_name);
        f->index = if_nametoindex(a->ifa_name);
        f->type = a->ifa_flags & IFF_LOOPBACK ? 24 : (uint32_t)if_type(a->ifa_name);
        f->up = (a->ifa_flags & IFF_UP) && (a->ifa_flags & IFF_RUNNING);
        const struct sockaddr_dl *dl = (const struct sockaddr_dl *)a->ifa_addr;
        if (dl->sdl_alen == 6) memcpy(f->mac, LLADDR(dl), 6), f->has_mac = 1;
        const struct if_data *d = a->ifa_data;
        if (d) f->mtu = d->ifi_mtu, f->speed = d->ifi_baudrate > 0xffffffffu ? 0xffffffffu : (uint32_t)d->ifi_baudrate;
        for (struct ifaddrs *b = all; b; b = b->ifa_next)
            if (b->ifa_addr && b->ifa_addr->sa_family == AF_INET && !strcmp(b->ifa_name, a->ifa_name)) {
                f->ip = ((const struct sockaddr_in *)b->ifa_addr)->sin_addr.s_addr;
                f->mask = b->ifa_netmask ? ((const struct sockaddr_in *)b->ifa_netmask)->sin_addr.s_addr : 0;
                break;
            }
        if (v4 && (!f->ip || f->type == 24)) continue;
        k++;
    }
    freeifaddrs(all);
    return k;
}
static void ip_string(uint64_t g, uint32_t ip, uint32_t mask) {  // IP_ADDR_STRING { next, IpAddress[16] @8, IpMask[16] @24, context @40 }
    struct in_addr a = {ip}, m = {mask};
    inet_ntop(AF_INET, &a, (char *)(uintptr_t)(g + 8), 16);
    inet_ntop(AF_INET, &m, (char *)(uintptr_t)(g + 24), 16);
}
// GetAdaptersInfo(IP_ADAPTER_INFO *, ULONG *size): IP_ADAPTER_INFO x64 { Next @0, ComboIndex @8, AdapterName[260] @12,
// Description[132] @272, AddressLength @404, Address[8] @408, Index @416, Type @420, DhcpEnabled @424, CurrentIpAddress
// @432, IpAddressList @440, GatewayList @488, DhcpServer @536, HaveWins @584, Primary / SecondaryWinsServer @592 / @640,
// LeaseObtained @688, LeaseExpires @696 }.
HOST(iphlpapi, GetAdaptersInfo) {
    if (!ARG(1)) return ret_i32(c, ERROR_INVALID_PARAMETER_);
    If f[64];
    int n = interfaces(f, 64, 1);
    if (!n) return ret_i32(c, ERROR_NO_DATA);
    uint32_t need = (uint32_t)n * ADAPTER_SIZE;
    if (!ARG(0) || rd32(ARG(1)) < need) return wr32(ARG(1), need), ret_i32(c, ERROR_BUFFER_OVERFLOW);
    for (int i = 0; i < n; i++) {
        uint64_t a = ARG(0) + (uint64_t)i * ADAPTER_SIZE;
        memset((void *)(uintptr_t)a, 0, ADAPTER_SIZE);
        wr64(a, i + 1 < n ? a + ADAPTER_SIZE : 0);
        wr32(a + 8, f[i].index);
        snprintf((char *)(uintptr_t)(a + 12), 260, "%s", f[i].name);
        snprintf((char *)(uintptr_t)(a + 272), 132, "%s", f[i].name);
        if (f[i].has_mac) wr32(a + 404, 6), memcpy((void *)(uintptr_t)(a + 408), f[i].mac, 6);
        wr32(a + 416, f[i].index), wr32(a + 420, f[i].type);
        ip_string(a + 440, f[i].ip, f[i].mask);
        ip_string(a + 488, 0, 0), ip_string(a + 536, 0, 0), ip_string(a + 592, 0, 0), ip_string(a + 640, 0, 0);
    }
    ret_i32(c, NO_ERROR);
}
// GetIfEntry(MIB_IFROW *): by dwIndex @512; wszName[256] @0, dwType @516, dwMtu @520, dwSpeed @524, dwPhysAddrLen @528,
// bPhysAddr[8] @532, dwAdminStatus @540, dwOperStatus @544 (5 operational, 0 non-operational), dwDescrLen @600,
// bDescr[256] @604 (the counters between are left 0).
HOST(iphlpapi, GetIfEntry) {
    if (!ARG(0)) return ret_i32(c, ERROR_INVALID_PARAMETER_);
    uint64_t r = ARG(0);
    uint32_t idx = rd32(r + 512);
    If f[64];
    int n = interfaces(f, 64, 0), i = 0;
    while (i < n && f[i].index != idx) i++;
    if (i == n) return ret_i32(c, ERROR_INVALID_DATA);
    memset((void *)(uintptr_t)r, 0, 860);
    for (int k = 0; f[i].name[k]; k++) wr16(r + 2ull * k, (uint8_t)f[i].name[k]);
    wr32(r + 512, idx), wr32(r + 516, f[i].type), wr32(r + 520, f[i].mtu), wr32(r + 524, f[i].speed);
    if (f[i].has_mac) wr32(r + 528, 6), memcpy((void *)(uintptr_t)(r + 532), f[i].mac, 6);
    wr32(r + 540, 1), wr32(r + 544, f[i].up ? 5 : 0);
    uint32_t dl = (uint32_t)strlen(f[i].name);
    wr32(r + 600, dl), memcpy((void *)(uintptr_t)(r + 604), f[i].name, dl);
    ret_i32(c, NO_ERROR);
}
// GetBestInterface(IPv4 address (network order), DWORD *index): the interface the route to it leaves by (a connected
// UDP socket's local address names it; nothing is sent).
HOST(iphlpapi, GetBestInterface) {
    if (!ARG(1)) return ret_i32(c, ERROR_INVALID_PARAMETER_);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(9), .sin_addr = {(uint32_t)ARG(0)}}, me;
    socklen_t ml = sizeof me;
    int ok = s >= 0 && !connect(s, (struct sockaddr *)&to, sizeof to) && !getsockname(s, (struct sockaddr *)&me, &ml);
    if (s >= 0) close(s);
    if (!ok) return ret_i32(c, ERROR_NOT_FOUND);
    If f[64];
    int n = interfaces(f, 64, 0);
    for (int i = 0; i < n; i++)
        if (f[i].ip == me.sin_addr.s_addr) return wr32(ARG(1), f[i].index), ret_i32(c, NO_ERROR);
    ret_i32(c, ERROR_NOT_FOUND);
}
