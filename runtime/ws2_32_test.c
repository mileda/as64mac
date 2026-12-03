// Self-test for runtime/ws2_32.c and iphlpapi.c, through the import thunks as the game's router calls them: UDP sockets
// on 127.0.0.1 (bool options, SO_REUSEADDR sharing a port, FIONBIO, WSAEWOULDBLOCK, WSAEMSGSIZE), select, a WSA event
// raised by WSAEventSelect, names and addresses, the adapter list.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/ws2_32.c runtime/iphlpapi.c runtime/ws2_32_test.c -liconv -licucore -framework CoreFoundation -o build/ws2_32_test && build/ws2_32_test
#include <stdio.h>
#include <string.h>

#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-52s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
static uint64_t call(const char *dll, const char *fn, int n, const uint64_t *a) { return call_guest(&C, rt_thunk(dll, fn), n, a); }
#define W(fn, ...) call("ws2_32.dll", #fn, N(__VA_ARGS__))
#define I(fn, ...) call("iphlpapi.dll", #fn, N(__VA_ARGS__))
static uint32_t err(void) { return (uint32_t)W(WSAGetLastError, 0); }

// a Windows sockaddr_in: family u16 2, port (network order), address
static void sin(uint8_t a[16], uint16_t port, const char *ip) {
    memset(a, 0, 16);
    a[0] = 2, a[2] = (uint8_t)(port >> 8), a[3] = (uint8_t)port;
    W(inet_pton, 2, P64(ip), P64(a + 4));
}

int main(void) {
    rt_init();
    rt_thread_init(&C);
    uint8_t wsa[408];
    CHECK("WSAStartup(2.2)", W(WSAStartup, 0x0202, P64(wsa)) == 0 && rd16(P64(wsa)) == 0x0202, 1);
    CHECK("by ordinal, as as64.exe imports them: #115 WSAStartup, #9 htons", call("ws2_32.dll", "#115", N(0x0202, P64(wsa))) == 0 &&
          (uint16_t)call("ws2_32.dll", "#9", N(0x1234)) == 0x3412, 1);

    uint64_t a = W(socket, 2, 2, 17), b = W(socket, 2, 2, 17), b2 = W(socket, 2, 2, 17);
    CHECK("socket(AF_INET, SOCK_DGRAM, UDP) x3", a != ~0ull && b != ~0ull && b2 != ~0ull, 1);
    uint8_t on = 1;  // the game passes a one-byte bool
    CHECK("setsockopt(SO_REUSEADDR, bool)", (uint32_t)W(setsockopt, b, 0xffff, 4, P64(&on), 1), 0);
    CHECK("setsockopt(SO_BROADCAST, bool)", (uint32_t)W(setsockopt, a, 0xffff, 0x20, P64(&on), 1), 0);
    int32_t buf = 65536;
    CHECK("setsockopt(SO_RCVBUF, int)", (uint32_t)W(setsockopt, b, 0xffff, 0x1002, P64(&buf), 4), 0);
    uint8_t sa[16], sb[16], from[16];
    sin(sa, 47811, "127.0.0.1"), sin(sb, 47812, "127.0.0.1");
    CHECK("bind a", (uint32_t)W(bind, a, P64(sa), 16), 0);
    CHECK("bind b", (uint32_t)W(bind, b, P64(sb), 16), 0);
    W(setsockopt, b2, 0xffff, 4, P64(&on), 1);
    CHECK("SO_REUSEADDR: a second socket binds b's port", (uint32_t)W(bind, b2, P64(sb), 16), 0);
    W(closesocket, b2);
    uint64_t c2 = W(socket, 2, 2, 17);
    CHECK("without it: WSAEADDRINUSE", (uint32_t)W(bind, c2, P64(sa), 16) == 0xffffffffu && err() == 10048, 1);
    W(closesocket, c2);

    uint32_t nb = 1;
    CHECK("ioctlsocket(FIONBIO)", (uint32_t)W(ioctlsocket, b, 0x8004667eu, P64(&nb)), 0);
    char got[64];
    int32_t fl = 16;
    CHECK("recvfrom on an empty non-blocking socket: WSAEWOULDBLOCK", (uint32_t)W(recvfrom, b, P64(got), 64, 0, P64(from), P64(&fl)) == 0xffffffffu && err() == 10035, 1);

    // an event raised by WSAEventSelect when b becomes readable
    uint64_t ev = W(WSACreateEvent, 0);
    CHECK("WSAEventSelect(b, FD_READ)", (uint32_t)W(WSAEventSelect, b, ev, 1), 0);
    CHECK("  nothing yet: WSA_WAIT_TIMEOUT", (uint32_t)W(WSAWaitForMultipleEvents, 1, P64(&ev), 0, 50, 0), 0x102);
    CHECK("sendto a -> b", (uint32_t)W(sendto, a, P64("hello, router"), 13, 0, P64(sb), 16), 13);
    CHECK("  the event is set: WSA_WAIT_EVENT_0", (uint32_t)W(WSAWaitForMultipleEvents, 1, P64(&ev), 0, 1000, 0), 0);
    W(WSAResetEvent, ev);
    // select: readable, a zero timeout
    uint8_t set[16] = {1};
    memcpy(set + 8, &b, 8);
    int32_t tv[2] = {0, 0};
    CHECK("select(read: b) -> 1, b kept in the set", (uint32_t)W(select, 0, P64(set), 0, 0, P64(tv)) == 1 && rd32(P64(set)) == 1, 1);
    fl = 16;
    memset(got, 0, sizeof got);
    CHECK("recvfrom -> 13 bytes", (uint32_t)W(recvfrom, b, P64(got), 64, 0, P64(from), P64(&fl)), 13);
    CHECK("  the data", strcmp(got, "hello, router"), 0);
    CHECK("  from: family 2 (u16), a's port and address", rd16(P64(from)) == 2 && !memcmp(from + 2, sa + 2, 6) && fl == 16, 1);
    W(sendto, a, P64("0123456789"), 10, 0, P64(sb), 16);
    W(WSAWaitForMultipleEvents, 1, P64(&ev), 0, 1000, 0);
    CHECK("recvfrom into a short buffer: WSAEMSGSIZE", (uint32_t)W(recvfrom, b, P64(got), 4, 0, 0, 0) == 0xffffffffu && err() == 10040 && !memcmp(got, "0123", 4), 1);
    memcpy(set + 8, &b, 8), set[0] = 1;
    CHECK("select(read: b) when empty -> 0, set emptied", (uint32_t)W(select, 0, P64(set), 0, 0, P64(tv)) == 0 && rd32(P64(set)) == 0, 1);
    uint64_t wev = W(WSACreateEvent, 0);
    CHECK("WSAEventSelect(a, FD_WRITE): set at once (writable)", !W(WSAEventSelect, a, wev, 2) && W(WSAWaitForMultipleEvents, 1, P64(&wev), 0, 1000, 0) == 0, 1);
    CHECK("WSACloseEvent", W(WSACloseEvent, ev) == 1 && W(WSACloseEvent, wev) == 1, 1);
    CHECK("closesocket", (uint32_t)W(closesocket, a) == 0 && (uint32_t)W(closesocket, b) == 0, 1);
    CHECK("closesocket again: WSAENOTSOCK", (uint32_t)W(closesocket, a) == 0xffffffffu && err() == 10038, 1);

    // names
    CHECK("htons(0x1234)", (uint32_t)W(htons, 0x1234), 0x3412);
    CHECK("htonl / ntohl", (uint32_t)W(htonl, 0x12345678) == 0x78563412 && (uint32_t)W(ntohl, 0x78563412) == 0x12345678, 1);
    uint32_t ip = 0;
    CHECK("inet_pton(\"10.1.2.3\")", W(inet_pton, 2, P64("10.1.2.3"), P64(&ip)) == 1 && ip == 0x0302010a, 1);
    CHECK("inet_pton(\"nope\") -> 0", (uint32_t)W(inet_pton, 2, P64("nope"), P64(&ip)), 0);
    char text[22];
    CHECK("inet_ntop", W(inet_ntop, 2, P64(&ip), P64(text), 22) == P64(text) && !strcmp(text, "10.1.2.3"), 1);
    uint8_t hints[48] = {0};
    hints[4] = 2;
    uint64_t res = 0;
    CHECK("getaddrinfo(\"localhost\", AF_INET)", (uint32_t)W(getaddrinfo, P64("localhost"), 0, P64(hints), P64(&res)) == 0 && res
          && rd32(res + 4) == 2 && rd16(rd64(res + 32)) == 2 && rd32(rd64(res + 32) + 4) == 0x0100007f, 1);
    CHECK("getaddrinfo(no such host) -> WSAHOST_NOT_FOUND", (uint32_t)W(getaddrinfo, P64("no-such-host.invalid"), 0, P64(hints), P64(&res)), 11001);

    // adapters
    uint32_t size = 0;
    CHECK("GetAdaptersInfo(NULL) -> ERROR_BUFFER_OVERFLOW, size a multiple of 704", I(GetAdaptersInfo, 0, P64(&size)) == 111 && size && size % 704 == 0, 1);
    static uint8_t ad[64 * 704];
    CHECK("GetAdaptersInfo", (uint32_t)I(GetAdaptersInfo, P64(ad), P64(&size)), 0);
    printf("     first adapter: %s %s index %u type %u\n", (char *)ad + 272, (char *)ad + 448, rd32(P64(ad) + 416), rd32(P64(ad) + 420));
    uint32_t aip = 0;
    W(inet_pton, 2, P64(ad + 448), P64(&aip));
    CHECK("  an IPv4 address, not loopback", aip && (aip & 0xff) != 127, 1);
    uint8_t row[860] = {0};
    memcpy(row + 512, ad + 416, 4);
    CHECK("GetIfEntry(its index): MTU, operational", I(GetIfEntry, P64(row)) == 0 && rd32(P64(row) + 520) >= 576, 1);
    printf("     MTU %u speed %u status %u\n", rd32(P64(row) + 520), rd32(P64(row) + 524), rd32(P64(row) + 544));
    uint32_t best = 0;
    CHECK("GetBestInterface(own address) -> its index", I(GetBestInterface, aip, P64(&best)) == 0 && best == rd32(P64(ad) + 416), 1);
    CHECK("WSACleanup", (uint32_t)W(WSACleanup, 0), 0);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
