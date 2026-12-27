/* Real UDP for shims_net.c (joining LAN / dedicated servers). Kept apart from the guest headers:
 * winsock on the PC host, BSD sockets on the Quest. Addresses are the guest's: the dword at
 * sockaddr_in.sin_addr (network order in memory), ports in host order. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t_;
#define nr_errno WSAGetLastError()
#define E_AGAIN WSAEWOULDBLOCK
static void nonblock(int fd) { u_long one = 1; ioctlsocket((SOCKET)fd, FIONBIO, &one); }
static void start(void) { static int up; if (!up) { WSADATA w; WSAStartup(0x0202, &w); up = 1; } }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define closesocket close
#define nr_errno errno
#define E_AGAIN EAGAIN
static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
static void start(void) {}
#endif
#include <stdint.h>
#include <string.h>

/* a UDP socket on `port` (any free one when it is taken); *got = the port it has */
int nr_open(uint16_t port, uint16_t *got) {
    start();
    int fd = (int)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a)) { a.sin_port = 0; if (bind(fd, (struct sockaddr *)&a, sizeof a)) { closesocket(fd); return -1; } }
    int one = 1, big = 262144;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);      /* LAN server search */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
    nonblock(fd);
    socklen_t l = sizeof a; if (!getsockname(fd, (struct sockaddr *)&a, &l) && got) *got = ntohs(a.sin_port);
    return fd;
}
void nr_close(int fd) { closesocket(fd); }
/* bytes sent, or -1 (*would_block set when the send buffer is full) */
int nr_send(int fd, const void *buf, int len, uint32_t addr, uint16_t port, int *would_block) {
    struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(port); memcpy(&a.sin_addr, &addr, 4);
    int r = (int)sendto(fd, buf, len, 0, (struct sockaddr *)&a, sizeof a);
    *would_block = r < 0 && nr_errno == E_AGAIN;
    return r;
}
/* bytes received, or -1 when there is nothing (an ICMP "port closed" from an earlier send counts as nothing) */
int nr_recv(int fd, void *buf, int len, uint32_t *addr, uint16_t *port, int peek) {
    for (int tries = 0; tries < 8; tries++) {
        struct sockaddr_in a; socklen_t l = sizeof a; memset(&a, 0, sizeof a);
        int r = (int)recvfrom(fd, buf, len, peek ? MSG_PEEK : 0, (struct sockaddr *)&a, &l);
        if (r >= 0) { memcpy(addr, &a.sin_addr, 4); *port = ntohs(a.sin_port); return r; }
        if (nr_errno == E_AGAIN) return -1;
    }
    return -1;
}
/* name -> IPv4 address (guest form), 0 = not found */
uint32_t nr_lookup(const char *name) {
    start();
    struct addrinfo h, *r = 0; memset(&h, 0, sizeof h); h.ai_family = AF_INET; h.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(name, 0, &h, &r) || !r) return 0;
    uint32_t v; memcpy(&v, &((struct sockaddr_in *)r->ai_addr)->sin_addr, 4);
    freeaddrinfo(r);
    return v;
}
