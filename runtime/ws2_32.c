// Winsock (ws2_32) on BSD sockets, for AS64's multiplayer transport (AS64 source: game/multiplayer: mp_address.cpp Init /
// ResolveHost, mp_router.cpp eSocket, eXNetThread / eSendingThread). With Steam the game uses eSteamTransport and only
// WSAStartup / inet_ntop / getaddrinfo reach here; LAN and direct-IP games run the UDP router on these sockets.
//   - A SOCKET is the host fd. Errors go to the thread's last error as WSA codes (WSAGetLastError is GetLastError).
//   - sockaddr: Windows' has a 16-bit family at 0, BSD's a length byte and a family byte; converted both ways.
//     AF_INET6 is 23 on Windows, 30 here.
//   - Windows takes a one-byte bool for boolean socket options (the game passes `bool`); widened to int here.
//     SO_REUSEADDR also sets SO_REUSEPORT: Windows' SO_REUSEADDR lets a second UDP socket bind the same port, BSD's
//     needs both.
//   - recvfrom of a datagram longer than the buffer fails with WSAEMSGSIZE (the start is kept), as on Windows.
//   - WSAEventSelect: a kqueue thread sets the WSA event (a kernel32 manual-reset event) when a selected socket
//     becomes readable (FD_READ) or writable (FD_WRITE), and the socket turns non-blocking, as on Windows.
//     shortcut: edge-triggered (EV_CLEAR): an event per change, where Windows re-arms FD_READ at each recv and FD_WRITE
//     only after a WSAEWOULDBLOCK; the game waits with timeouts and re-polls with select, so it costs it nothing.
//     Other FD_ events (accept, connect, close, OOB) are not done (the game selects read and write only).
//   - shortcut: no WSAECONNRESET from ICMP port-unreachable on an unconnected UDP socket (Windows' default
//     SIO_UDP_CONNRESET behaviour); the game treats it as a dropped packet either way.
//   - as64.exe imports 13 of its functions by ordinal (ws2_32's fixed ones: WSAStartup is #115): registered below.
// Self-test: runtime/ws2_32_test.c.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

enum { WSAEINTR = 10004, WSAEBADF = 10009, WSAEACCES = 10013, WSAEFAULT = 10014, WSAEINVAL = 10022,
       WSAEMFILE = 10024, WSAEWOULDBLOCK = 10035, WSAEINPROGRESS = 10036, WSAEALREADY = 10037, WSAENOTSOCK = 10038,
       WSAEDESTADDRREQ = 10039, WSAEMSGSIZE = 10040, WSAEPROTOTYPE = 10041, WSAENOPROTOOPT = 10042,
       WSAEPROTONOSUPPORT = 10043, WSAESOCKTNOSUPPORT = 10044, WSAEOPNOTSUPP = 10045, WSAEAFNOSUPPORT = 10047,
       WSAEADDRINUSE = 10048, WSAEADDRNOTAVAIL = 10049, WSAENETDOWN = 10050, WSAENETUNREACH = 10051,
       WSAENETRESET = 10052, WSAECONNABORTED = 10053, WSAECONNRESET = 10054, WSAENOBUFS = 10055, WSAEISCONN = 10056,
       WSAENOTCONN = 10057, WSAETIMEDOUT = 10060, WSAECONNREFUSED = 10061, WSAEHOSTUNREACH = 10065,
       WSAHOST_NOT_FOUND = 11001, WSATRY_AGAIN = 11002, WSANO_RECOVERY = 11003, WSATYPE_NOT_FOUND = 10109,
       WSA_NOT_ENOUGH_MEMORY = 8 };
#define INVALID_SOCKET 0xffffffffffffffffull
#define SOCKET_ERROR 0xffffffffu

static uint32_t wsa_error(int e) {
    switch (e) {
    case EINTR: return WSAEINTR;
    case EBADF: return WSAENOTSOCK;
    case EACCES: case EPERM: return WSAEACCES;
    case EFAULT: return WSAEFAULT;
    case EINVAL: return WSAEINVAL;
    case EMFILE: case ENFILE: return WSAEMFILE;
    case EAGAIN: return WSAEWOULDBLOCK;
    case EINPROGRESS: return WSAEINPROGRESS;
    case EALREADY: return WSAEALREADY;
    case ENOTSOCK: return WSAENOTSOCK;
    case EDESTADDRREQ: return WSAEDESTADDRREQ;
    case EMSGSIZE: return WSAEMSGSIZE;
    case EPROTOTYPE: return WSAEPROTOTYPE;
    case ENOPROTOOPT: return WSAENOPROTOOPT;
    case EPROTONOSUPPORT: return WSAEPROTONOSUPPORT;
    case ESOCKTNOSUPPORT: return WSAESOCKTNOSUPPORT;
    case EOPNOTSUPP: return WSAEOPNOTSUPP;
    case EAFNOSUPPORT: return WSAEAFNOSUPPORT;
    case EADDRINUSE: return WSAEADDRINUSE;
    case EADDRNOTAVAIL: return WSAEADDRNOTAVAIL;
    case ENETDOWN: return WSAENETDOWN;
    case ENETUNREACH: return WSAENETUNREACH;
    case ENETRESET: return WSAENETRESET;
    case ECONNABORTED: return WSAECONNABORTED;
    case ECONNRESET: return WSAECONNRESET;
    case ENOBUFS: return WSAENOBUFS;
    case EISCONN: return WSAEISCONN;
    case ENOTCONN: return WSAENOTCONN;
    case ETIMEDOUT: return WSAETIMEDOUT;
    case ECONNREFUSED: return WSAECONNREFUSED;
    case EHOSTUNREACH: case EHOSTDOWN: return WSAEHOSTUNREACH;
    default: return WSAEINVAL;
    }
}
static void fail(CPU *c) { set_last_error(c, wsa_error(errno)); }
static int fd_of(uint64_t s) { return s < 0x7fffffff ? (int)s : -1; }

static int af_host(uint32_t af) { return af == 23 ? AF_INET6 : (int)af; }
static uint16_t af_guest(int af) { return af == AF_INET6 ? 23 : (uint16_t)af; }
// Windows sockaddr (family u16 @0) -> host; 0 on a bad length or family.
static socklen_t addr_in(uint64_t g, int len, struct sockaddr_storage *h) {
    memset(h, 0, sizeof *h);
    if (!g || len < 2 || len > (int)sizeof *h) return 0;
    memcpy(h, (void *)(uintptr_t)g, (size_t)len);
    h->ss_family = (sa_family_t)af_host(rd16(g));
    h->ss_len = (uint8_t)len;
    return (socklen_t)len;
}
// host -> Windows sockaddr at g (*glen in/out, as Windows: WSAEFAULT if too small)
static int addr_out(const struct sockaddr_storage *h, socklen_t hl, uint64_t g, uint64_t glen) {
    if (!g) return 1;
    if (!glen || (int32_t)rd32(glen) < (int)hl) return 0;
    memcpy((void *)(uintptr_t)g, h, hl);
    wr16(g, af_guest(h->ss_family));
    wr32(glen, hl);
    return 1;
}

// WSAStartup(version, WSADATA *): WSADATA x64 { wVersion, wHighVersion, iMaxSockets, iMaxUdpDg, lpVendorInfo @8,
// szDescription[257] @16, szSystemStatus[129] @273 }.
HOST(ws2_32, WSAStartup) {
    uint16_t v = (uint16_t)ARG(0);
    if (!ARG(1)) return ret_i32(c, WSAEFAULT);
    memset((void *)(uintptr_t)ARG(1), 0, 408);
    if ((v & 0xff) < 1 || ((v & 0xff) == 1 && (v >> 8) < 1)) return ret_i32(c, 10092);  // WSAVERNOTSUPPORTED
    wr16(ARG(1), (v & 0xff) > 2 || ((v & 0xff) == 2 && (v >> 8) > 2) ? 0x0202 : v), wr16(ARG(1) + 2, 0x0202);
    strcpy((char *)(uintptr_t)(ARG(1) + 16), "WinSock 2.0");
    strcpy((char *)(uintptr_t)(ARG(1) + 273), "Running");
    ret_i32(c, 0);
}
HOST(ws2_32, WSACleanup) { ret_i32(c, 0); }
HOST(ws2_32, WSAGetLastError) { ret_i32(c, rd32(c->gs_base + TEB_LAST_ERROR)); }

HOST(ws2_32, socket) {  // (af, type, protocol)
    int fd = socket(af_host((uint32_t)ARG(0)), (int)ARG(1), (int)ARG(2));
    if (fd < 0) return fail(c), ret_i64(c, INVALID_SOCKET);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // Windows has no SIGPIPE
    ret_i64(c, (uint64_t)fd);
}
static void unselect(int fd);
HOST(ws2_32, closesocket) {
    int fd = fd_of(ARG(0));
    unselect(fd);
    if (fd < 0 || close(fd)) return fail(c), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, 0);
}
HOST(ws2_32, bind) {  // (s, sockaddr *, len)
    struct sockaddr_storage a;
    socklen_t n = addr_in(ARG(1), (int32_t)ARG(2), &a);
    if (!n) return set_last_error(c, WSAEFAULT), ret_i32(c, SOCKET_ERROR);
    if (bind(fd_of(ARG(0)), (struct sockaddr *)&a, n)) return fail(c), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, 0);
}
// setsockopt(s, level, name, value, len). SOL_SOCKET (0xffff) and the option numbers used are the same on both.
HOST(ws2_32, setsockopt) {
    int fd = fd_of(ARG(0)), level = (int)ARG(1), name = (int)ARG(2), len = (int32_t)ARG(4);
    if (!ARG(3) && len) return set_last_error(c, WSAEFAULT), ret_i32(c, SOCKET_ERROR);
    int v = 0, r;
    const void *p = (const void *)(uintptr_t)ARG(3);
    int boolean = level == SOL_SOCKET && (name == SO_REUSEADDR || name == SO_BROADCAST || name == SO_KEEPALIVE
                                         || name == SO_DONTROUTE || name == SO_OOBINLINE);
    if (len > 0 && len < 4 && (boolean || level == SOL_SOCKET)) {  // a bool / char value
        for (int i = 0; i < len; i++) v |= rd8(ARG(3) + (uint64_t)i);
        p = &v, len = sizeof v;
    }
    r = setsockopt(fd, level, name, p, (socklen_t)len);
    if (!r && level == SOL_SOCKET && name == SO_REUSEADDR) r = setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, p, (socklen_t)len);
    if (r) return fail(c), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, 0);
}
HOST(ws2_32, ioctlsocket) {  // (s, cmd, u_long * (32 bits))
    int fd = fd_of(ARG(0));
    uint32_t cmd = (uint32_t)ARG(1);
    if (!ARG(2)) return set_last_error(c, WSAEFAULT), ret_i32(c, SOCKET_ERROR);
    if (cmd == 0x8004667eu) {  // FIONBIO
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0 || fcntl(fd, F_SETFL, rd32(ARG(2)) ? fl | O_NONBLOCK : fl & ~O_NONBLOCK)) return fail(c), ret_i32(c, SOCKET_ERROR);
        return ret_i32(c, 0);
    }
    if (cmd == 0x4004667fu) {  // FIONREAD
        int n = 0;
        if (ioctl(fd, FIONREAD, &n)) return fail(c), ret_i32(c, SOCKET_ERROR);
        wr32(ARG(2), (uint32_t)n);
        return ret_i32(c, 0);
    }
    fprintf(stderr, "[ws2_32] ioctlsocket(%#x): not done\n", cmd);
    set_last_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);
}
HOST(ws2_32, sendto) {  // (s, buf, len, flags, to, tolen)
    struct sockaddr_storage a;
    socklen_t n = ARG(4) ? addr_in(ARG(4), (int32_t)ARG(5), &a) : 0;
    if (ARG(4) && !n) return set_last_error(c, WSAEFAULT), ret_i32(c, SOCKET_ERROR);
    ssize_t r = sendto(fd_of(ARG(0)), (const void *)(uintptr_t)ARG(1), (size_t)(int32_t)ARG(2), (int)ARG(3),
                       n ? (struct sockaddr *)&a : NULL, n);
    if (r < 0) return fail(c), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, (uint32_t)r);
}
HOST(ws2_32, recvfrom) {  // (s, buf, len, flags, from, int *fromlen)
    struct sockaddr_storage a;
    struct iovec io = {(void *)(uintptr_t)ARG(1), (size_t)(int32_t)ARG(2)};
    struct msghdr m = {.msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &io, .msg_iovlen = 1};
    ssize_t r = recvmsg(fd_of(ARG(0)), &m, (int)ARG(3));
    if (r < 0) return fail(c), ret_i32(c, SOCKET_ERROR);
    if (!addr_out(&a, m.msg_namelen, ARG(4), ARG(5))) return set_last_error(c, WSAEFAULT), ret_i32(c, SOCKET_ERROR);
    if (m.msg_flags & MSG_TRUNC) return set_last_error(c, WSAEMSGSIZE), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, (uint32_t)r);
}

// select(nfds (ignored), fd_set *read, *write, *except, const timeval *): Windows' fd_set { u_int count; SOCKET
// array[64] @8 } is a list; timeval is two 32-bit longs. The sets come back holding the ready sockets.
enum { FD_SETSIZE_W = 64 };
static int set_in(uint64_t g, fd_set *h, int *maxfd) {
    FD_ZERO(h);
    if (!g) return 1;
    uint32_t n = rd32(g);
    if (n > FD_SETSIZE_W) return 0;
    for (uint32_t i = 0; i < n; i++) {
        int fd = fd_of(rd64(g + 8 + 8ull * i));
        if (fd < 0 || fd >= FD_SETSIZE) return 0;
        FD_SET(fd, h);
        if (fd > *maxfd) *maxfd = fd;
    }
    return 1;
}
static void set_out(uint64_t g, const fd_set *h) {
    if (!g) return;
    uint32_t n = rd32(g), k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t s = rd64(g + 8 + 8ull * i);
        if (FD_ISSET(fd_of(s), h)) wr64(g + 8 + 8ull * k++, s);
    }
    wr32(g, k);
}
HOST(ws2_32, select) {
    fd_set r, w, e;
    int maxfd = -1;
    if (!set_in(ARG(1), &r, &maxfd) || !set_in(ARG(2), &w, &maxfd) || !set_in(ARG(3), &e, &maxfd))
        return set_last_error(c, WSAENOTSOCK), ret_i32(c, SOCKET_ERROR);
    if (maxfd < 0) return set_last_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);  // Windows: no socket at all
    struct timeval tv, *t = NULL;
    if (ARG(4)) tv.tv_sec = (int32_t)rd32(ARG(4)), tv.tv_usec = (int32_t)rd32(ARG(4) + 4), t = &tv;
    int n;
    do n = select(maxfd + 1, &r, &w, &e, t); while (n < 0 && errno == EINTR);
    if (n < 0) return fail(c), ret_i32(c, SOCKET_ERROR);
    set_out(ARG(1), &r), set_out(ARG(2), &w), set_out(ARG(3), &e);
    ret_i32(c, (uint32_t)n);
}

// ---- WSA events: kernel32 manual-reset events; WSAEventSelect through one kqueue thread ----
static uint64_t ev_new(void) {
    Obj *o;
    uint64_t h = obj_new(OBJ_EVENT, &o);
    if (o) o->manual = 1;
    return h;
}
static void ev_set(uint64_t h, int on) {
    Obj *o OBJ_HELD = obj_get(h, OBJ_EVENT);  // held: a WSACloseEvent meanwhile doesn't free it
    if (!o) return;
    obj_lock();
    o->signaled = on;
    obj_unlock();
    if (on) obj_signal();
}
HOST(ws2_32, WSACreateEvent) {
    uint64_t h = ev_new();
    if (!h) set_last_error(c, WSA_NOT_ENOUGH_MEMORY);
    ret_i64(c, h);
}
HOST(ws2_32, WSASetEvent) { if (!obj_exists(ARG(0), OBJ_EVENT)) return set_last_error(c, 6), ret_i32(c, 0); ev_set(ARG(0), 1); ret_i32(c, 1); }
HOST(ws2_32, WSAResetEvent) { if (!obj_exists(ARG(0), OBJ_EVENT)) return set_last_error(c, 6), ret_i32(c, 0); ev_set(ARG(0), 0); ret_i32(c, 1); }
HOST(ws2_32, WSACloseEvent) { if (!obj_close(ARG(0))) return set_last_error(c, 6), ret_i32(c, 0); ret_i32(c, 1); }
// WSAWaitForMultipleEvents(count, events, wait all, ms, alertable): WaitForMultipleObjects' results (WSA_WAIT_EVENT_0
// + i, WSA_WAIT_TIMEOUT 0x102, WSA_WAIT_FAILED ~0).
HOST(ws2_32, WSAWaitForMultipleEvents) {
    uint32_t n = (uint32_t)ARG(0);
    if (!n || n > 64 || !ARG(1)) return set_last_error(c, 87), ret_i32(c, 0xffffffffu);
    uint64_t hs[64];
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(ARG(1) + 8ull * i);
    ret_i32(c, obj_wait(c, (int)n, hs, (uint32_t)ARG(2) != 0, (uint32_t)ARG(3)));
}

static int KQ = -1;
static pthread_once_t KQ_ONCE = PTHREAD_ONCE_INIT;
static void *kq_thread(void *arg) {
    (void)arg;
    for (;;) {
        struct kevent ev[32];
        int n = kevent(KQ, NULL, 0, ev, 32, NULL);
        for (int i = 0; i < n; i++)
            if (!(ev[i].flags & EV_ERROR)) ev_set((uint64_t)(uintptr_t)ev[i].udata, 1);
    }
    return NULL;
}
static void kq_start(void) {
    KQ = kqueue();
    pthread_t t;
    if (KQ >= 0) pthread_create(&t, NULL, kq_thread, NULL), pthread_detach(t);
}
static void unselect(int fd) {
    if (KQ < 0 || fd < 0) return;
    struct kevent ev[2];
    EV_SET(&ev[0], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    EV_SET(&ev[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    for (int i = 0; i < 2; i++) kevent(KQ, &ev[i], 1, NULL, 0, NULL);  // one at a time: a missing filter is ENOENT
}
// WSAEventSelect(s, event, FD_ mask): FD_READ 1, FD_WRITE 2; 0 (or no event) cancels.
HOST(ws2_32, WSAEventSelect) {
    int fd = fd_of(ARG(0));
    uint32_t mask = (uint32_t)ARG(2);
    pthread_once(&KQ_ONCE, kq_start);
    if (fd < 0 || fcntl(fd, F_GETFL) < 0) return set_last_error(c, WSAENOTSOCK), ret_i32(c, SOCKET_ERROR);
    if (KQ < 0) return set_last_error(c, WSAENOBUFS), ret_i32(c, SOCKET_ERROR);
    unselect(fd);
    if (!ARG(1) || !mask) return ret_i32(c, 0);
    if (!obj_exists(ARG(1), OBJ_EVENT)) return set_last_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);
    if (mask & ~3u) fprintf(stderr, "[ws2_32] WSAEventSelect events %#x: only FD_READ / FD_WRITE are done\n", mask);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct kevent ev[2];
    int k = 0;
    if (mask & 1) EV_SET(&ev[k++], fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)ARG(1));
    if (mask & 2) EV_SET(&ev[k++], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)ARG(1));
    if (k && kevent(KQ, ev, k, NULL, 0, NULL) < 0) return fail(c), ret_i32(c, SOCKET_ERROR);
    ret_i32(c, 0);
}

// ---- names and addresses ----
HOST(ws2_32, htons) { ret_i32(c, (uint16_t)__builtin_bswap16((uint16_t)ARG(0))); }
HOST(ws2_32, htonl) { ret_i32(c, __builtin_bswap32((uint32_t)ARG(0))); }
HOST(ws2_32, ntohl) { ret_i32(c, __builtin_bswap32((uint32_t)ARG(0))); }
HOST(ws2_32, ntohs) { ret_i32(c, (uint16_t)__builtin_bswap16((uint16_t)ARG(0))); }
HOST(ws2_32, inet_pton) {  // (family, text, out): 1, 0 (not an address), -1 (bad family, WSAEAFNOSUPPORT)
    int af = af_host((uint32_t)ARG(0));
    if (af != AF_INET && af != AF_INET6) return set_last_error(c, WSAEAFNOSUPPORT), ret_i32(c, 0xffffffffu);
    if (!ARG(1) || !ARG(2)) return set_last_error(c, WSAEFAULT), ret_i32(c, 0xffffffffu);
    ret_i32(c, (uint32_t)inet_pton(af, (const char *)(uintptr_t)ARG(1), (void *)(uintptr_t)ARG(2)));
}
HOST(ws2_32, inet_ntop) {  // (family, addr, buffer, size) -> buffer or NULL
    int af = af_host((uint32_t)ARG(0));
    if (af != AF_INET && af != AF_INET6) return set_last_error(c, WSAEAFNOSUPPORT), ret_i64(c, 0);
    if (!ARG(1) || !ARG(2)) return set_last_error(c, 87), ret_i64(c, 0);
    if (!inet_ntop(af, (const void *)(uintptr_t)ARG(1), (char *)(uintptr_t)ARG(2), (socklen_t)ARG(3)))
        return set_last_error(c, 87), ret_i64(c, 0);  // ERROR_INVALID_PARAMETER: buffer too small
    ret_i64(c, ARG(2));
}
// getaddrinfo(node, service, hints, ADDRINFOA **): ADDRINFOA x64 { flags, family, socktype, protocol, size_t addrlen
// @16, canonname @24, addr @32, next @40 }. The list is the host's, copied; shortcut: never freed (freeaddrinfo isn't
// imported: the game keeps it too).
static uint32_t eai_wsa(int e) {
    switch (e) {
    case EAI_AGAIN: return WSATRY_AGAIN;
    case EAI_BADFLAGS: return WSAEINVAL;
    case EAI_FAIL: return WSANO_RECOVERY;
    case EAI_FAMILY: return WSAEAFNOSUPPORT;
    case EAI_MEMORY: return WSA_NOT_ENOUGH_MEMORY;
    case EAI_SERVICE: return WSATYPE_NOT_FOUND;
    case EAI_SOCKTYPE: return WSAESOCKTNOSUPPORT;
    default: return WSAHOST_NOT_FOUND;  // EAI_NONAME, EAI_NODATA
    }
}
HOST(ws2_32, getaddrinfo) {
    if (!ARG(3)) return ret_i32(c, WSAEINVAL);
    wr64(ARG(3), 0);
    struct addrinfo hints = {0}, *res = NULL;
    if (ARG(2)) {
        hints.ai_flags = (int)rd32(ARG(2)) & (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST);
        hints.ai_family = af_host(rd32(ARG(2) + 4)), hints.ai_socktype = (int)rd32(ARG(2) + 8), hints.ai_protocol = (int)rd32(ARG(2) + 12);
    }
    int e = getaddrinfo(ARG(0) ? (const char *)(uintptr_t)ARG(0) : NULL, ARG(1) ? (const char *)(uintptr_t)ARG(1) : NULL, ARG(2) ? &hints : NULL, &res);
    if (e) return set_last_error(c, eai_wsa(e)), ret_i32(c, eai_wsa(e));
    uint64_t first = 0, *link = &first;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        uint8_t *g = calloc(1, 48 + sizeof(struct sockaddr_storage));
        if (!g) break;
        uint64_t ga = (uint64_t)(uintptr_t)g, sa = ga + 48;
        wr32(ga, (uint32_t)a->ai_flags), wr32(ga + 4, af_guest(a->ai_family)), wr32(ga + 8, (uint32_t)a->ai_socktype), wr32(ga + 12, (uint32_t)a->ai_protocol);
        wr64(ga + 16, a->ai_addrlen);
        memcpy(g + 48, a->ai_addr, a->ai_addrlen);
        wr16(sa, af_guest(a->ai_addr->sa_family));
        wr64(ga + 32, sa);
        if (a->ai_canonname) wr64(ga + 24, (uint64_t)(uintptr_t)strdup(a->ai_canonname));
        *link = ga, link = (uint64_t *)(uintptr_t)(ga + 40);
    }
    freeaddrinfo(res);
    wr64(ARG(3), first);
    ret_i32(c, 0);
}

// as64.exe's imports by ordinal (ws2_32's fixed Winsock numbers), mapped to the functions above
__attribute__((constructor)) static void ws2_ordinals(void) {
    static const struct { int ord; const char *name; } O[] = {{2, "bind"}, {3, "closesocket"}, {9, "htons"}, {10, "ioctlsocket"},
        {15, "ntohs"}, {17, "recvfrom"}, {18, "select"}, {20, "sendto"}, {21, "setsockopt"}, {23, "socket"}, {111, "WSAGetLastError"},
        {115, "WSAStartup"}, {116, "WSACleanup"}};
    for (unsigned i = 0; i < sizeof O / sizeof O[0]; i++) rt_register_ordinal("ws2_32.dll", O[i].ord, O[i].name);
}
