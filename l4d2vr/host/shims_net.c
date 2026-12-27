/* WS2_32.dll (imported by ordinal). Source opens UDP sockets even for a local listen server and
 * quits with "Couldn't allocate any server IP port" when bind fails (run 19), so sockets open and
 * bind to a port number of their own, and sends to 127.0.0.1 land in the queue of the socket bound
 * to that port: a solo game never touches the network.
 * The first send to another machine (connect <ip>, the LAN server search) gives the socket a real
 * UDP one (net_real.c). Packets are only taken from addresses this game sent to, like a home
 * router does; after a LAN broadcast, from private addresses. L4D2_NET_OPEN=1 takes them from
 * anyone (hosting), L4D2_NO_NET=1 stays offline. TCP connects (rcon) are refused. */
#include "shim.h"
#include <strings.h>

#define S(n) static void shim_WS2_32_##n##_(Cpu *c); static void shim_WS2_32_##n(Cpu *c) { if (getenv("L4D2_NETLOG")) host_log("net: %s esp %08x ebx %08x args %x %x %x", #n, R4(16), R4(12), ARG(0), ARG(1), ARG(2)); shim_WS2_32_##n##_(c); } static void shim_WS2_32_##n##_(Cpu *c)
#define E(n) { "WS2_32", #n, shim_WS2_32_##n }
#define SOCKERR 0xffffffffu
#define WSAEWOULDBLOCK 10035u
#define WSAENOTSOCK 10038u
#define WSAEADDRINUSE 10048u
#define WSAENETUNREACH 10051u
#define WSAECONNREFUSED 10061u
#define WSAHOST_NOT_FOUND 11001u
#define LOOPBACK 0x0100007fu            /* 127.0.0.1 in network order, as a little-endian dword */
uint32_t g_wsa_err;
#define wsa_err g_wsa_err

#define NSOCK 64
#define NPKT 64
typedef struct { uint32_t len, from_addr; uint16_t from_port; uint8_t data[1500]; } Pkt;
typedef struct {
    int used, type;                     /* 1 SOCK_STREAM, 2 SOCK_DGRAM */
    uint16_t port;                      /* host order, 0 = not bound */
    uint32_t addr;                      /* as given to bind (network order dword) */
    Pkt *q; int head, count;
    int real;                           /* net_real.c socket + 1, 0 = none yet */
    uint32_t peer[64]; unsigned npeer; int lan;   /* who may answer */
 int open;   /* hosting: anyone may send to it */ } Sock;
int nr_open(uint16_t port, uint16_t *got); void nr_close(int fd);
int nr_send(int fd, const void *buf, int len, uint32_t addr, uint16_t port, int *would_block);
int nr_recv(int fd, void *buf, int len, uint32_t *addr, uint16_t *port, int peek);
uint32_t nr_lookup(const char *name);
#include <pthread.h>
static pthread_mutex_t net_mx = PTHREAD_MUTEX_INITIALIZER;   /* the engine's and the mod's threads */
static Sock socks[NSOCK];
static uint16_t next_port = 27100;
#define HBASE 0x400u                    /* socket handles: HBASE + index * 4 */

static int net_off(void) { static int v = -1; if (v < 0) { const char *e = getenv("L4D2_NO_NET"); v = e && atoi(e); } return v; }
static int net_open(void) { static int v = -1; if (v < 0) { const char *e = getenv("L4D2_NET_OPEN"); v = e && atoi(e); } return v; }
static int is_private(uint32_t a) { unsigned b0 = a & 255, b1 = a >> 8 & 255; return b0 == 10 || (b0 == 172 && b1 >= 16 && b1 < 32) || (b0 == 192 && b1 == 168) || (b0 == 169 && b1 == 254); }
static void peer_add(Sock *s, uint32_t a) {
    if (a == 0xffffffffu || (is_private(a) && a >> 24 == 255)) { s->lan = 1; return; }
    for (unsigned i = 0; i < s->npeer && i < 64; i++) if (s->peer[i] == a) return;
    s->peer[s->npeer++ & 63] = a; if (s->npeer >= 128) s->npeer = 64 + (s->npeer & 63);
}
static int peer_ok(Sock *s, uint32_t a) {
    if (s->open || (s->lan && is_private(a))) return 1;
    for (unsigned i = 0; i < s->npeer && i < 64; i++) if (s->peer[i] == a) return 1;
    return 0;
}
/* the next packet from the network that may come in, without taking it when peek; -1 = none */
static int real_recv(Sock *s, void *buf, int len, uint32_t *addr, uint16_t *port, int peek) {
    if (!s->real) return -1;
    static __thread uint8_t pk[65536];
    for (int i = 0; i < 256; i++) {
        int n = nr_recv(s->real - 1, pk, sizeof pk, addr, port, 1);
        if (n < 0) return -1;
        int ok = peer_ok(s, *addr);
        if (!ok || !peek) { uint32_t a; uint16_t p; nr_recv(s->real - 1, pk, sizeof pk, &a, &p, 0); }
        if (!ok) continue;
        if (n > len) n = len;
        if (buf) memcpy(buf, pk, (size_t)n);
        return n;
    }
    return -1;
}
static int net_ready(Sock *s) { uint32_t a; uint16_t p; return s->count || real_recv(s, 0, 0, &a, &p, 1) >= 0; }

static Sock *sock_of(uint32_t h) {
    uint32_t i = (h - HBASE) / 4;
    if (h < HBASE || (h - HBASE) % 4 || i >= NSOCK || !socks[i].used) return 0;
    return &socks[i];
}
static Sock *sock_on_port(uint16_t port) {
    for (int i = 0; i < NSOCK; i++) if (socks[i].used && socks[i].port == port) return &socks[i];
    return 0;
}
static uint16_t be16(uint32_t a) { return (uint16_t)(M1(a) << 8 | M1(a + 1)); }
static void put_be16(uint32_t a, uint16_t v) { M1(a) = (uint8_t)(v >> 8); M1(a + 1) = (uint8_t)v; }
static void put_sockaddr(uint32_t sa, uint32_t lenp, uint32_t addr, uint16_t port) {
    if (!sa) return;
    if (lenp && M4(lenp) < 16) { if (lenp) M4(lenp) = 16; return; }
    memset(GP(sa), 0, 16); M2(sa) = 2; put_be16(sa + 2, port); M4(sa + 4) = addr;
    if (lenp) M4(lenp) = 16;
}

static uint32_t bswap32(uint32_t v) { return (v >> 24) | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | (v << 24); }
S(ordinal_23) {                                                           /* socket(af, type, proto) */
    for (int i = 0; i < NSOCK; i++) if (!socks[i].used) {
        memset(&socks[i], 0, sizeof socks[i]);
        socks[i].used = 1; socks[i].type = (int)ARG(1);
        host_log("net: socket(%u, %u, %u) -> %x", ARG(0), ARG(1), ARG(2), HBASE + i * 4);
        RET_STD(3, HBASE + i * 4);
    }
    wsa_err = 10024; RET_STD(3, SOCKERR);                                   /* WSAEMFILE */
}
S(ordinal_3) {                                                            /* closesocket */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(1, SOCKERR); }
    pthread_mutex_lock(&net_mx); if (s->real) nr_close(s->real - 1); free(s->q); memset(s, 0, sizeof *s); pthread_mutex_unlock(&net_mx);
    RET_STD(1, 0);
}
S(ordinal_2) {                                                            /* bind(s, sa, len) */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(3, SOCKERR); }
    uint16_t port = ARG(1) ? be16(ARG(1) + 2) : 0;
    if (port && sock_on_port(port)) { wsa_err = WSAEADDRINUSE; RET_STD(3, SOCKERR); }
    if (!port) { while (sock_on_port(next_port)) next_port++; port = next_port++; }
    s->port = port; s->addr = ARG(1) ? M4(ARG(1) + 4) : 0;
    host_log("net: bind(%x) port %u", ARG(0), port);
    /* hosting (L4D2_NET_OPEN=1): the server's port listens at once; the client's port (27005) stays closed */
    if (net_open() && !net_off() && s->type == 2 && port != 27005 && !s->real) {
        uint16_t got = 0; pthread_mutex_lock(&net_mx);
        int fd = nr_open(port, &got); s->real = fd < 0 ? 0 : fd + 1; s->open = fd >= 0;
        pthread_mutex_unlock(&net_mx);
        host_log("net: port %u open to other players (real port %u%s)", port, got, fd < 0 ? ", FAILED" : "");
    }
    RET_STD(3, 0);
}
S(ordinal_6) {                                                            /* getsockname(s, sa, lenp) */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(3, SOCKERR); }
    put_sockaddr(ARG(1), ARG(2), s->addr, s->port);
    RET_STD(3, 0);
}
S(ordinal_1)   { wsa_err = WSAEWOULDBLOCK; RET_STD(3, SOCKERR); }       /* accept: nobody comes */
S(ordinal_4)   { wsa_err = WSAECONNREFUSED; RET_STD(3, SOCKERR); }      /* connect */
S(ordinal_13)  { RET_STD(2, sock_of(ARG(0)) ? 0 : SOCKERR); }           /* listen */
S(ordinal_10)  {                                                          /* ioctlsocket(s, cmd, argp) */
    if (!sock_of(ARG(0))) { wsa_err = WSAENOTSOCK; RET_STD(3, SOCKERR); }
    if (ARG(1) == 0x4004667fu && ARG(2)) {                                  /* FIONREAD */
        Sock *s = sock_of(ARG(0));
        uint32_t fa; uint16_t fp; static __thread uint8_t pk[65536];
        pthread_mutex_lock(&net_mx); int n = s->count ? (int)s->q[s->head].len : real_recv(s, pk, sizeof pk, &fa, &fp, 1); pthread_mutex_unlock(&net_mx);
        M4(ARG(2)) = n > 0 ? (uint32_t)n : 0;
    }
    RET_STD(3, 0);                                                          /* FIONBIO etc.: fine */
}
S(ordinal_21)  { RET_STD(5, sock_of(ARG(0)) ? 0 : SOCKERR); }           /* setsockopt */
S(ordinal_8)   { RET_STD(1, bswap32(ARG(0))); }                           /* htonl */
S(ordinal_9)   { RET_STD(1, (uint16_t)(ARG(0) << 8 | (ARG(0) >> 8 & 0xff))); }   /* htons */
S(ordinal_11) {                                                           /* inet_addr */
    unsigned a, b, cc, d;
    if (sscanf(GP(ARG(0)), "%u.%u.%u.%u", &a, &b, &cc, &d) != 4 || a > 255 || b > 255 || cc > 255 || d > 255) RET_STD(1, 0xffffffffu);
    RET_STD(1, a | b << 8 | cc << 16 | d << 24);
}
S(ordinal_12) {                                                           /* inet_ntoa */
    static uint32_t buf; if (!buf) buf = g_malloc(16);
    uint32_t v = ARG(0);
    snprintf(GP(buf), 16, "%u.%u.%u.%u", v & 255, v >> 8 & 255, v >> 16 & 255, v >> 24);
    RET_STD(1, buf);
}
S(ordinal_14)  { RET_STD(1, bswap32(ARG(0))); }                           /* ntohl */
S(ordinal_15)  { RET_STD(1, (uint16_t)(ARG(0) << 8 | (ARG(0) >> 8 & 0xff))); }   /* ntohs */
S(ordinal_17) {                                                           /* recvfrom(s, buf, len, flags, from, fromlen) */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(6, SOCKERR); }
    pthread_mutex_lock(&net_mx);
    if (!s->count) {
        uint32_t fa = 0; uint16_t fp = 0; int r = real_recv(s, GP(ARG(1)), (int)ARG(2), &fa, &fp, ARG(3) & 2);
        pthread_mutex_unlock(&net_mx);
        if (r < 0) { wsa_err = WSAEWOULDBLOCK; RET_STD(6, SOCKERR); }
        put_sockaddr(ARG(4), ARG(5), fa, fp);
        RET_STD(6, (uint32_t)r);
    }
    Pkt *p = &s->q[s->head];
    uint32_t n = p->len < ARG(2) ? p->len : ARG(2);
    memcpy(GP(ARG(1)), p->data, n);
    put_sockaddr(ARG(4), ARG(5), p->from_addr, p->from_port);
    if (!(ARG(3) & 2)) { s->head = (s->head + 1) % NPKT; s->count--; }      /* MSG_PEEK keeps it */
    pthread_mutex_unlock(&net_mx);
    RET_STD(6, n);
}
S(ordinal_16) {                                                           /* recv(s, buf, len, flags) */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(4, SOCKERR); }
    wsa_err = WSAEWOULDBLOCK; RET_STD(4, SOCKERR);
}
/* one datagram; returns the bytes sent or SOCKERR with wsa_err set */
static uint32_t send_to(Sock *s, const void *data, uint32_t len, uint32_t addr, uint16_t port) {
    if (!s->port) { while (sock_on_port(next_port)) next_port++; s->port = next_port++; }   /* implicit bind */
    if (addr == LOOPBACK || addr == 0) {
        pthread_mutex_lock(&net_mx);
        Sock *d = sock_on_port(port);
        if (d && d->type == 2 && len <= 1500 && d->count < NPKT) {
            if (!d->q) d->q = calloc(NPKT, sizeof(Pkt));
            Pkt *p = &d->q[(d->head + d->count) % NPKT];
            p->len = len; p->from_addr = LOOPBACK; p->from_port = s->port;
            memcpy(p->data, data, len);
            d->count++;
        }
        pthread_mutex_unlock(&net_mx);
        return len;
    }
    if (net_off() || s->type != 2) return len;                               /* dropped */
    pthread_mutex_lock(&net_mx);
    if (!s->real) {
        uint16_t got = 0; int fd = nr_open(s->port, &got);
        host_log("net: port %u goes online (real port %u%s), first packet to %u.%u.%u.%u:%u", s->port, got, fd < 0 ? ", FAILED" : "",
                 addr & 255, addr >> 8 & 255, addr >> 16 & 255, addr >> 24, port);
        s->real = fd < 0 ? 0 : fd + 1;
    }
    int wb = 0, r = -1;
    if (s->real) { peer_add(s, addr); r = nr_send(s->real - 1, data, (int)len, addr, port, &wb); }
    pthread_mutex_unlock(&net_mx);
    if (r < 0) { wsa_err = wb ? WSAEWOULDBLOCK : WSAENETUNREACH; return SOCKERR; }
    return (uint32_t)r;
}
S(ordinal_20) {                                                           /* sendto(s, buf, len, flags, to, tolen) */
    Sock *s = sock_of(ARG(0));
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(6, SOCKERR); }
    if (!ARG(4)) { wsa_err = WSAENETUNREACH; RET_STD(6, SOCKERR); }
    uint32_t r = send_to(s, GP(ARG(1)), ARG(2), M4(ARG(4) + 4), be16(ARG(4) + 2));
    RET_STD(6, r);
}
/* WSASendTo(s, bufs {len, ptr}, n, *sent, flags, to, tolen, overlapped, completion) */
S(WSASendTo) {
    Sock *s = sock_of(ARG(0)); uint32_t bufs = ARG(1), n = ARG(2), len = 0; static __thread uint8_t pk[65536];
    if (!s) { wsa_err = WSAENOTSOCK; RET_STD(9, SOCKERR); }
    if (!ARG(5)) { wsa_err = WSAENETUNREACH; RET_STD(9, SOCKERR); }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t l = M4(bufs + i * 8);
        if (l > sizeof pk - len) { wsa_err = 10040; RET_STD(9, SOCKERR); }   /* WSAEMSGSIZE */
        memcpy(pk + len, GP(M4(bufs + i * 8 + 4)), l); len += l;
    }
    uint32_t r = send_to(s, pk, len, M4(ARG(5) + 4), be16(ARG(5) + 2));
    if (r == SOCKERR) RET_STD(9, SOCKERR);
    if (ARG(3)) M4(ARG(3)) = r;
    RET_STD(9, 0);
}
S(ordinal_19)  { RET_STD(4, sock_of(ARG(0)) ? ARG(2) : SOCKERR); }      /* send: dropped */
S(ordinal_18) {                                                           /* select(n, rd, wr, ex, timeout) */
    uint32_t rd = ARG(1), wr = ARG(2), ex = ARG(3), total = 0;
    if (rd) {
        uint32_t n = M4(rd), k = 0;
        for (uint32_t i = 0; i < n && i < 64; i++) {
            Sock *s = sock_of(M4(rd + 4 + i * 4));
            int rdy = 0; if (s) { pthread_mutex_lock(&net_mx); rdy = net_ready(s); pthread_mutex_unlock(&net_mx); }
            if (rdy) M4(rd + 4 + k++ * 4) = M4(rd + 4 + i * 4);
        }
        M4(rd) = k; total += k;
    }
    if (wr) total += M4(wr) < 64 ? M4(wr) : 64;                             /* always writable */
    if (ex) M4(ex) = 0;
    RET_STD(5, total);
}
/* gethostbyname(name) -> hostent {name, aliases, type, len, addr_list}; one static result, as in winsock */
S(ordinal_52) {
    const char *name = ARG(0) ? GP(ARG(0)) : "";
    uint32_t v = 0; unsigned a, b, cc, d; char tail;
    if (!name[0] || !strcasecmp(name, "quest") || !strcasecmp(name, "localhost")) v = LOOPBACK;      /* this machine (gethostname) */
    else if (sscanf(name, "%u.%u.%u.%u%c", &a, &b, &cc, &d, &tail) == 4 && a < 256 && b < 256 && cc < 256 && d < 256) v = a | b << 8 | cc << 16 | d << 24;
    else if (!net_off()) { v = nr_lookup(name); host_log("net: lookup %s: %s", name, v ? "found" : "not found"); }
    if (!v) { wsa_err = WSAHOST_NOT_FOUND; RET_STD(1, 0); }
    static uint32_t h; if (!h) h = g_malloc(320);
    snprintf(GP(h + 64), 256, "%s", name);
    M4(h) = h + 64; M4(h + 4) = h + 24; M2(h + 8) = 2; M2(h + 10) = 4; M4(h + 12) = h + 16;
    M4(h + 16) = h + 28; M4(h + 20) = 0; M4(h + 24) = 0; M4(h + 28) = v;
    RET_STD(1, h);
}
S(ordinal_57)  { snprintf(GP(ARG(0)), ARG(1), "quest"); RET_STD(2, 0); }  /* gethostname */
S(ordinal_101) { RET_STD(4, sock_of(ARG(0)) ? 0 : SOCKERR); }           /* WSAAsyncSelect */
S(ordinal_111) { RET_STD(0, wsa_err); }                                   /* WSAGetLastError */
S(ordinal_115) {                                                          /* WSAStartup */
    uint32_t d = ARG(1);
    if (d) { memset(GP(d), 0, 400); M2(d) = (uint16_t)ARG(0); M2(d + 2) = 0x0202; snprintf(GP(d + 4), 257, "WinSock 2.0"); snprintf(GP(d + 261), 129, "Running"); }
    RET_STD(2, 0);
}
S(ordinal_116) { RET_STD(0, 0); }                                         /* WSACleanup */
S(ordinal_151) {                                                          /* __WSAFDIsSet(s, set) */
    uint32_t set = ARG(1), n = set ? M4(set) : 0;
    for (uint32_t i = 0; i < n && i < 64; i++) if (M4(set + 4 + i * 4) == ARG(0)) RET_STD(2, 1);
    RET_STD(2, 0);
}
S(getnameinfo) { RET_STD(7, 11003u); }                                    /* WSANO_RECOVERY */

const ShimEnt shims_net[] = {
    E(ordinal_1), E(ordinal_2), E(ordinal_3), E(ordinal_4), E(ordinal_6), E(ordinal_8), E(ordinal_9), E(ordinal_10),
    E(ordinal_11), E(ordinal_12), E(ordinal_13), E(ordinal_14), E(ordinal_15), E(ordinal_16), E(ordinal_17),
    E(ordinal_18), E(ordinal_19), E(ordinal_20), E(ordinal_21), E(ordinal_23), E(ordinal_52), E(ordinal_57),
    E(ordinal_101), E(ordinal_111), E(ordinal_115), E(ordinal_116), E(ordinal_151), E(getnameinfo), E(WSASendTo),
    { 0, 0, 0 }
};
