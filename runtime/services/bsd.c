// bsd:u - the game's sockets (nn::socket), for Local Play.
//
// ScareScraper's networking (nn::pia) talks over UDP sockets to the 10.114.0.x addresses of the local network that
// ldn.c makes. These sockets don't open anything on the PC: a datagram to this console stays here, one to another
// console goes to its copy of the game through ldn.c (ldn_net.h), and what comes back lands in the socket bound to
// its port. (It was a logging stub: every call "succeeded" with zeros, enough for one player alone.)
// Layouts: libnx's bsd.c (the commands' inputs and outputs) and the BSD sockaddr_in, pollfd and errno values.
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "../platform.h"
#include "ldn_net.h"

enum { B_EBADF = 9, B_EINVAL = 22, B_EMFILE = 24, B_EAGAIN = 35, B_EMSGSIZE = 40, B_EOPNOTSUPP = 45,
       B_EAFNOSUPPORT = 47, B_EADDRINUSE = 48, B_ENOTCONN = 57, B_ECONNREFUSED = 61 };
enum { B_POLLIN = 0x1, B_POLLOUT = 0x4, B_POLLNVAL = 0x20, B_POLLRDNORM = 0x40, B_POLLWRNORM = 0x4 };
#define B_SOCK_DGRAM 2
#define B_MSG_PEEK 0x2
#define B_MSG_DONTWAIT 0x80
#define B_O_NONBLOCK 0x4
#define B_FIONBIO 0x8004667Eu
#define B_FIONREAD 0x4004667Fu
#define NSOCK 64
#define QUEUE_MAX 256  // datagrams waiting in one socket (more are dropped, as a full receive buffer would)

typedef struct Dgram {
    struct Dgram *next;
    uint32_t ip;
    uint16_t port;
    uint32_t n;
    uint8_t data[];
} Dgram;

typedef struct {
    int used, type, nonblock;
    uint16_t port;               // bound port (0: not bound yet)
    uint32_t peer_ip;            // Connect on a datagram socket: Send's destination
    uint16_t peer_port;
    Dgram *head, *tail;
    int queued;
} Sock;

static Sock socks[NSOCK];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t arrived = PTHREAD_COND_INITIALIZER;  // a datagram came in (Poll and blocking receives wait)
static uint16_t next_port = 49152;

static int ldn_log(void) {  // LARECOMP_LDN_LOG=1: each datagram (the first 400 each way) and the first Polls
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LDN_LOG") != NULL;
    return on;
}

static Sock *sock_get(int fd) { return fd >= 0 && fd < NSOCK && socks[fd].used ? &socks[fd] : NULL; }

static int port_used(uint16_t p) {
    for (int i = 0; i < NSOCK; i++)
        if (socks[i].used && socks[i].port == p) return 1;
    return 0;
}

static void bind_any_port(Sock *s) {  // (an unbound socket that sends gets a port, as BSD does)
    while (port_used(next_port)) next_port = next_port == 65535 ? 49152 : next_port + 1;
    s->port = next_port++;
}

static void queue_clear(Sock *s) {
    while (s->head) { Dgram *d = s->head; s->head = d->next; free(d); }
    s->tail = NULL, s->queued = 0;
}

void bsd_deliver(uint32_t src_ip, uint16_t src_port, uint16_t dst_port, const void *data, size_t n) {
    pthread_mutex_lock(&mu);
    for (int i = 0; i < NSOCK; i++) {
        Sock *s = &socks[i];
        if (!s->used || s->type != B_SOCK_DGRAM || s->port != dst_port || s->queued >= QUEUE_MAX) continue;
        Dgram *d = malloc(sizeof *d + n);
        d->next = NULL, d->ip = src_ip, d->port = src_port, d->n = (uint32_t)n;
        memcpy(d->data, data, n);
        if (s->tail) s->tail->next = d; else s->head = d;
        s->tail = d, s->queued++;
        pthread_cond_broadcast(&arrived);
        break;
    }
    pthread_mutex_unlock(&mu);
}

// Wait for a datagram until the deadline (ms from now; < 0: no limit). Called with mu held.
static void wait_arrival(int ms) {
    if (ms < 0) { pthread_cond_wait(&arrived, &mu); return; }
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000, t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
    pthread_cond_timedwait(&arrived, &mu, &t);
}

// sockaddr_in as the Switch has it: length, family, port and address in network order
static int read_addr(IpcBuf *b, uint32_t *ip, uint16_t *port) {
    if (!b || !b->addr || b->size < 8) return 0;
    const uint8_t *a = (const uint8_t *)(uintptr_t)b->addr;
    *port = (uint16_t)(a[2] << 8 | a[3]);
    *ip = (uint32_t)a[4] << 24 | (uint32_t)a[5] << 16 | (uint32_t)a[6] << 8 | a[7];
    return 1;
}

static uint32_t write_addr(IpcBuf *b, uint32_t ip, uint16_t port) {
    if (!b || !b->addr || b->size < 16) return 0;
    uint8_t *a = (uint8_t *)(uintptr_t)b->addr;
    memset(a, 0, 16);
    a[0] = 16, a[1] = 2;  // AF_INET
    a[2] = (uint8_t)(port >> 8), a[3] = (uint8_t)port;
    a[4] = (uint8_t)(ip >> 24), a[5] = (uint8_t)(ip >> 16), a[6] = (uint8_t)(ip >> 8), a[7] = (uint8_t)ip;
    return 16;
}

static void ret(IpcResp *resp, int32_t r, int32_t err) {
    OUT(int32_t, 0) = r, OUT(int32_t, 4) = r < 0 ? err : 0;
    resp_size(resp, 8);
}

static int send_dgram(Sock *s, uint32_t ip, uint16_t port, const void *data, size_t n) {
    if (!s->port) bind_any_port(s);
    static int nlog;
    if (ldn_log() && nlog++ < 400)
        LOG("[bsd] send %u -> %08x:%u, %u bytes\n", s->port, ip, port, (unsigned)n);
    uint32_t me = ldn_my_ip();
    if (ip == me || ip >> 24 == 127 || (ip == LDN_BROADCAST_IP && !me)) {  // (to itself: never leaves the PC)
        pthread_mutex_unlock(&mu);
        bsd_deliver(me ? me : 0x7F000001u, s->port, port, data, n);
        pthread_mutex_lock(&mu);
    } else {
        uint16_t sp = s->port;
        pthread_mutex_unlock(&mu);
        ldn_send_data(sp, ip, port, data, n);  // (no network: lost, as on air with nobody there)
        pthread_mutex_lock(&mu);
    }
    return (int)n;
}

// RecvFrom / Recv: the next datagram (msg out buffer 0, sender's address out buffer 1 for RecvFrom)
static void recv_dgram(Sock *s, IpcReq *req, IpcResp *resp, int flags, int with_addr) {
    int fd = (int)(s - socks);
    while (!s->head) {
        if (s->nonblock || (flags & B_MSG_DONTWAIT)) { ret(resp, -1, B_EAGAIN); return; }
        wait_arrival(-1);
        if (!sock_get(fd)) { ret(resp, -1, B_EBADF); return; }  // (closed while waiting)
    }
    Dgram *d = s->head;
    IpcBuf *mb = out_buf(req, 0);
    uint32_t n = mb && mb->addr ? (d->n < mb->size ? d->n : (uint32_t)mb->size) : 0;
    if (n) memcpy((void *)(uintptr_t)mb->addr, d->data, n);
    uint32_t alen = with_addr ? write_addr(out_buf(req, 1), d->ip, d->port) : 0;
    static int nlog;
    if (ldn_log() && nlog++ < 400)
        LOG("[bsd] recv %u <- %08x:%u, %u bytes (buffer %u)\n", s->port, d->ip, d->port, d->n, mb ? (unsigned)mb->size : 0);
    if (!(flags & B_MSG_PEEK)) {
        s->head = d->next;
        if (!s->head) s->tail = NULL;
        s->queued--;
        free(d);
    }
    ret(resp, (int32_t)n, 0);
    OUT(uint32_t, 8) = alen;
    resp_size(resp, 12);
}

static void poll_fds(IpcReq *req, IpcResp *resp) {
    int32_t nfds = IN(int32_t, 0), timeout = IN(int32_t, 4);
    IpcBuf *ib = in_buf(req, 0), *ob = out_buf(req, 0);
    if (nfds < 0 || !ib || !ib->addr || ib->size < (uint64_t)nfds * 8) { ret(resp, -1, B_EINVAL); return; }
    const uint8_t *in = (const uint8_t *)(uintptr_t)ib->addr;
    uint8_t *out = ob && ob->addr && ob->size >= (uint64_t)nfds * 8 ? (uint8_t *)(uintptr_t)ob->addr : NULL;
    uint64_t until = timeout > 0 ? plat_now_ns() + (uint64_t)timeout * 1000000 : 0;
    static int nlog;
    if (ldn_log() && nlog++ < 16) {
        int32_t fd0 = -1;
        int16_t ev0 = 0;
        if (nfds) memcpy(&fd0, in, 4), memcpy(&ev0, in + 4, 2);
        LOG("[bsd] poll %d fd(s) (first %d events %#x), timeout %d\n", nfds, fd0, ev0, timeout);
    }
    for (;;) {
        int ready = 0;
        for (int i = 0; i < nfds; i++) {
            int32_t fd;
            int16_t ev, rev = 0;
            memcpy(&fd, in + i * 8, 4), memcpy(&ev, in + i * 8 + 4, 2);
            Sock *s = sock_get(fd);
            if (fd < 0) rev = 0;
            else if (!s) rev = B_POLLNVAL;
            else {
                if (s->head) rev |= ev & (B_POLLIN | B_POLLRDNORM);
                rev |= ev & (B_POLLOUT | B_POLLWRNORM);  // (sending never waits)
            }
            if (out) memcpy(out + i * 8, in + i * 8, 6), memcpy(out + i * 8 + 6, &rev, 2);
            if (rev) ready++;
        }
        if (ready || timeout == 0) { ret(resp, ready, 0); return; }
        if (timeout < 0) wait_arrival(-1);
        else {
            uint64_t now = plat_now_ns();
            if (now >= until) { ret(resp, 0, 0); return; }
            wait_arrival((int)((until - now + 999999) / 1000000));
        }
    }
}

SERVICE("bsd:u", bsd_u) {
    (void)s;
    static int nlog;  // (each request, the first 64)
    if (nlog++ < 64 && req->cmd != 6) LOG("[bsd] cmd %u\n", req->cmd);
    pthread_mutex_lock(&mu);
    int32_t fd = (int32_t)IN(int32_t, 0);
    Sock *so = req->cmd >= 8 && req->cmd != 23 ? sock_get(fd) : NULL;
    if (req->cmd >= 8 && req->cmd <= 27 && req->cmd != 23 && !so) {  // (every one of those starts with the socket)
        ret(resp, -1, B_EBADF);
        pthread_mutex_unlock(&mu);
        return;
    }
    switch (req->cmd) {
    case 0: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // RegisterClient
    case 1: break;                                             // StartMonitoring
    case 2: case 3: {  // Socket / SocketExempt(domain, type, protocol)
        int32_t domain = IN(int32_t, 0), type = IN(int32_t, 4) & 0x0FFFFFFF;
        if (domain != 2) { ret(resp, -1, B_EAFNOSUPPORT); break; }
        int i = 0;
        while (i < NSOCK && socks[i].used) i++;
        if (i == NSOCK) { ret(resp, -1, B_EMFILE); break; }
        memset(&socks[i], 0, sizeof socks[i]);
        socks[i].used = 1, socks[i].type = type;
        LOG("[bsd] socket %d (type %d)\n", i, type);
        ret(resp, i, 0);
        break;
    }
    case 6: poll_fds(req, resp); break;  // Poll
    case 8: case 9:  // Recv / RecvFrom(fd, flags)
        if (so->type != B_SOCK_DGRAM) { ret(resp, -1, B_ENOTCONN); break; }
        recv_dgram(so, req, resp, IN(int32_t, 4), req->cmd == 9);
        break;
    case 10: case 11: case 24: {  // Send / SendTo(fd, flags) / Write(fd): message in buffer 0, address in buffer 1
        IpcBuf *mb = in_buf(req, 0);
        uint32_t ip = so->peer_ip;
        uint16_t port = so->peer_port;
        if (so->type != B_SOCK_DGRAM) { ret(resp, -1, B_ENOTCONN); break; }
        if (req->cmd == 11 && !read_addr(in_buf(req, 1), &ip, &port)) { ret(resp, -1, B_EINVAL); break; }
        if (!port) { ret(resp, -1, B_ENOTCONN); break; }
        if (mb && mb->size > 0xFFFF) { ret(resp, -1, B_EMSGSIZE); break; }
        ret(resp, send_dgram(so, ip, port, mb && mb->addr ? (const void *)(uintptr_t)mb->addr : "", mb ? mb->size : 0), 0);
        break;
    }
    case 13: {  // Bind(fd): address in buffer 0
        uint32_t ip;
        uint16_t port;
        if (!read_addr(in_buf(req, 0), &ip, &port)) { ret(resp, -1, B_EINVAL); break; }
        if (port && port_used(port)) { ret(resp, -1, B_EADDRINUSE); break; }
        if (port) so->port = port; else bind_any_port(so);
        LOG("[bsd] socket %d bound to port %u\n", fd, so->port);
        ret(resp, 0, 0);
        break;
    }
    case 14: {  // Connect(fd): a datagram socket's default destination; there is no one to connect a stream to
        if (so->type != B_SOCK_DGRAM) { ret(resp, -1, B_ECONNREFUSED); break; }
        if (!read_addr(in_buf(req, 0), &so->peer_ip, &so->peer_port)) { ret(resp, -1, B_EINVAL); break; }
        if (!so->port) bind_any_port(so);
        ret(resp, 0, 0);
        break;
    }
    case 15: case 16: {  // GetPeerName / GetSockName(fd): address out in buffer 0
        if (req->cmd == 15 && !so->peer_port) { ret(resp, -1, B_ENOTCONN); break; }
        uint32_t alen = req->cmd == 15 ? write_addr(out_buf(req, 0), so->peer_ip, so->peer_port)
                                       : write_addr(out_buf(req, 0), so->port ? ldn_my_ip() : 0, so->port);
        ret(resp, 0, 0);
        OUT(uint32_t, 8) = alen;
        resp_size(resp, 12);
        break;
    }
    case 17: {  // GetSockOpt(fd, level, name): zeros
        IpcBuf *b = out_buf(req, 0);
        uint32_t n = b && b->addr ? (b->size < 4 ? (uint32_t)b->size : 4) : 0;
        if (n) memset((void *)(uintptr_t)b->addr, 0, n);
        ret(resp, 0, 0);
        OUT(uint32_t, 8) = n;
        resp_size(resp, 12);
        break;
    }
    case 18: ret(resp, -1, B_EOPNOTSUPP); break;  // Listen
    case 19: {  // Ioctl(fd, request, bufcount)
        uint32_t r = IN(uint32_t, 4);
        IpcBuf *b = in_buf(req, 0), *ob = out_buf(req, 0);
        if (r == B_FIONBIO && b && b->addr && b->size >= 4) so->nonblock = *(const int32_t *)(uintptr_t)b->addr != 0;
        if (r == B_FIONREAD && ob && ob->addr && ob->size >= 4)
            *(int32_t *)(uintptr_t)ob->addr = so->head ? (int32_t)so->head->n : 0;
        ret(resp, 0, 0);
        break;
    }
    case 20: {  // Fcntl(fd, cmd, flags): F_GETFL / F_SETFL, for O_NONBLOCK
        int32_t c = IN(int32_t, 4), flags = IN(int32_t, 8);
        if (c == 4) so->nonblock = (flags & B_O_NONBLOCK) != 0, ret(resp, 0, 0);
        else ret(resp, c == 3 ? (so->nonblock ? B_O_NONBLOCK : 0) : 0, 0);
        break;
    }
    case 21: case 22: ret(resp, 0, 0); break;  // SetSockOpt (buffer sizes, broadcast, reuse...) / Shutdown
    case 23: ret(resp, 0, 0); break;           // ShutdownAllSockets
    case 25: recv_dgram(so, req, resp, 0, 0); break;  // Read
    case 26:  // Close
        LOG("[bsd] socket %d closed\n", fd);
        queue_clear(so);
        so->used = 0;
        pthread_cond_broadcast(&arrived);  // (wakes a receive waiting on it)
        ret(resp, 0, 0);
        break;
    default:
        LOG("[bsd] cmd %u not handled: failed\n", req->cmd);
        ret(resp, -1, B_EOPNOTSUPP);
        break;
    }
    pthread_mutex_unlock(&mu);
}
