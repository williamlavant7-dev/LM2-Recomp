// ldn:u - local wireless play (nn::ldn), as a network of PCs on the same local network.
//
// ScareScraper's Local Play: one console creates a network (CreateNetwork), the others scan for it and join
// (Connect), then the game talks to the members' 10.114.0.x addresses over UDP sockets (bsd.c). Here each copy of
// the game opens one UDP port on the PC (LDN_PORT_BASE, the first free of 8, so two copies can run on one PC):
//   - a scan broadcasts a question on the local network (and to this PC's other ports); a copy that hosts answers
//     with its network's info (NetworkInfo, with the lobby's advertise data);
//   - joining asks the host, which gives the newcomer a node and sends the network's info to every member when it
//     changes, and once a second as a sign of life (a member silent for 5 s has left);
//   - the game's datagrams go wrapped with their 10.114.0.x addresses to the host, which hands them on (bsd.c).
// One player alone is the same network with nobody joining: solo ScareScraper is Local Play alone, as before. (It
// was missing, then answered "wireless off": the game crashed calling through an empty object, then waited on its
// Local Play menu for good - it has nowhere else to go.)
// Layouts: switchbrew's LDN services page (NetworkInfo 0x480, NodeInfo 0x40, the CreateNetwork and Connect inputs).
// The design follows the emulators' LAN modes; no code from them.
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#undef IN  // (Windows' empty IN / OUT / GPTR: ipc.h and hle.h have their own)
#undef OUT
#undef GPTR
#else
#include <arpa/inet.h>
#include <netdb.h>  // (getaddrinfo: joining by address)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#endif

#include "../hle.h"
#include "../ipc.h"
#include "../platform.h"
#include "../settings.h"
#include "ldn_net.h"

#define LDN_RESULT_NOT_FOUND (203u | (64u << 9))     // Connect: no network to join (nn::ldn::ResultConnectionFailed)
#define LDN_RESULT_BAD_STATE (203u | (32u << 9))     // a request in the wrong state (nn::ldn::ResultInvalidState)

enum { ST_NONE, ST_INITIALIZED, ST_ACCESS_POINT, ST_ACCESS_POINT_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
enum { DR_NONE, DR_BY_USER, DR_BY_SYSTEM, DR_DESTROYED_BY_USER, DR_DESTROYED_BY_SYSTEM, DR_REJECTED, DR_SIGNAL_LOST };

#define LDN_IP(node) (0x0A720001u + (node))  // 10.114.0.1 the host, 10.114.0.2... the others
#define LDN_NETMASK 0xFFFF0000u
#define NODES 8
#define LDN_PORT_BASE 41950  // LARECOMP_LDN_PORT: another base (every copy that should meet needs the same)
#define PORT_TRIES 8
#define TIMEOUT_NS 5000000000ull
#define NI_SIZE 0x480
#define NODE(info, i) ((info) + 0x50 + 0x18 + (i) * 0x40)  // NetworkInfo's LdnNetworkInfo.Nodes[i]

// Messages between copies: "LM2L", version, type, then the body
enum { M_SCAN = 1, M_ADVERTISE, M_CONNECT, M_ACCEPT, M_REFUSE, M_UPDATE, M_LEAVE, M_DATA, M_PING };
#define PROTO 1
#define HDR 12  // magic 4, version 1, type 1, 2 unused, the sender's instance id 4

typedef struct {
    int used;
    struct sockaddr_in addr;
    uint32_t inst;
    uint64_t seen;
} Peer;

typedef struct {
    struct sockaddr_in addr;
    uint8_t info[NI_SIZE];
} Found;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;          // a scan answer or a join answer came
    uint32_t state, reason;
    KEvent *ev;
    uint32_t ev_r;
    uint8_t info[NI_SIZE];      // the NetworkInfo of the network it hosts or joined
    uint8_t security[0x20];     // GetSecurityParameter: the security parameter and the session id
    uint8_t net_config[0x20];   // GetNetworkConfig
    uint8_t updates[NODES];     // GetNetworkInfoLatestUpdate: 1 joined, 2 left, since the last call
    uint8_t node;               // this console's node
    Peer peers[NODES];          // host: the members by node (0: this console); station: [0] the host
    Found found[16];            // the last scan's networks
    int nfound;
    int join_answer;            // Connect: 0 waiting, 1 accepted, -1 refused
    sock_t sock;
    uint16_t port;
    uint32_t inst;
    int started;
} g = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .sock = BAD_SOCK};

// A NetworkInfo from another copy, before the game reads it: on a Switch only the system writes one, so the game trusts
// its counts and sizes. With Play online it can come from anyone.
static int net_info_ok(const uint8_t *ni) {
    const uint8_t *ldn = ni + 0x50;
    uint16_t adv;
    memcpy(&adv, ldn + 0x21A, 2);
    if (ni[0x26] > 0x20 || ldn[0x16] == 0 || ldn[0x16] > NODES || ldn[0x17] > ldn[0x16] || adv > 0x180) return 0;
    for (int i = 0; i < NODES; i++)
        if (!memchr(NODE(ni, i) + 0x0C, 0, 0x21)) return 0;  // (a name without its end)
    return 1;
}

static void signal_event(void) {
    if (!g.ev) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)g.ev);
    pthread_mutex_unlock(&g_klock);
}

static void set_state(uint32_t st) {
    g.state = st;
    signal_event();
}

uint32_t ldn_my_ip(void) {
    return g.state == ST_ACCESS_POINT_CREATED || g.state == ST_STATION_CONNECTED ? LDN_IP(g.node) : 0;
}

// ------------------------------------------------------------------ the PC's UDP port

// ------------------------------------------------------------------ online (Settings > Online)
// Over the internet, two ways:
//   - Join address: a scan also asks the host's address (its public IP and port; the host forwards that UDP port on
//     its router to its PC). Everything else is as on the local network: the joiner's messages open its own router's
//     way back, and it sends a sign of life every second, which keeps it open.
//   - Relay server (tools/lm2relay.py, on any PC every player can reach) and a room name: every message goes to the
//     relay, which hands it to the room's other players. No router needs setting up. The local network isn't used
//     then. A member behind the relay is known by a made-up address, 240.0.0.<its id at the relay>.
//   - Play online: the same through the public lobby server (LM2_PUBLIC_SERVER, or the public_server setting), in one
//     room for everyone, so Find Players and the game's list show every game hosted there. A host sends its game's
//     info to the server every second, which answers searches from those (in a room of thousands a search isn't
//     passed on to everyone). The players are strangers: what comes from the network is checked (net_info_ok).
// LARECOMP_LDN_JOIN / LARECOMP_LDN_RELAY / LARECOMP_LDN_ROOM / LARECOMP_LDN_PUBLIC: the same for test runs.
#define RELAY_PORT 41940
#define RELAY_ALL 0             // (to the relay: every other player in the room)
#define RELAY_ALIVE 0xFFFFFFFFu  // (to the relay: only a sign of life)
#define RELAY_LOBBY 0x0FFFFFFEu  // (to the relay: this host's game info, for its answers to searches)
#define LM2_PUBLIC_SERVER "138.197.119.82"  // the public lobby server (tools/lm2relay.py; docs/lobby-server.md)
#define PUBLIC_ROOM "public1"   // (its room: the message version, so another one never meets this one)
static struct {
    int relay_on, join_on;
    struct sockaddr_in relay, join;
    char room[32];
} net;

static struct sockaddr_in relay_member(uint32_t id) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET, a.sin_addr.s_addr = htonl(0xF0000000u | id), a.sin_port = htons(1);
    return a;
}
static int is_relay_member(const struct sockaddr_in *a) { return (ntohl(a->sin_addr.s_addr) >> 28) == 0xF; }

// host[:port] (a name or an IPv4 address) -> address; 0 when it can't be found
static int resolve(const char *s, int def_port, struct sockaddr_in *out) {
    char host[128];
    snprintf(host, sizeof host, "%s", s);
    char *e = host + strlen(host);
    while (e > host && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    char *h = host;
    while (*h == ' ' || *h == '\t') h++;
    int port = def_port;
    char *colon = strrchr(h, ':');
    if (colon) *colon = 0, port = atoi(colon + 1);
    if (!*h || port <= 0 || port > 65535) return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET, hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(h, NULL, &hints, &res) != 0 || !res) return 0;
    *out = *(struct sockaddr_in *)res->ai_addr;
    out->sin_port = htons((uint16_t)port);
    freeaddrinfo(res);
    return 1;
}

static void relay_send(uint32_t to, const void *data, size_t n) {
    static uint8_t buf[6 + 32 + 4 + HDR + 0x10000 + 16];
    size_t rl = strlen(net.room);
    if (n > sizeof buf - 42) return;
    memcpy(buf, "LM2R", 4);
    buf[4] = 1, buf[5] = (uint8_t)rl;
    memcpy(buf + 6, net.room, rl);
    memcpy(buf + 6 + rl, &to, 4);
    if (n) memcpy(buf + 10 + rl, data, n);
    sendto(g.sock, (const char *)buf, (int)(10 + rl + n), 0, (const struct sockaddr *)&net.relay, sizeof net.relay);
}

static void send_msg(const struct sockaddr_in *to, int type, const void *body, size_t n) {
    static uint8_t buf[HDR + 0x10000 + 16];  // (g.mu is held by every caller)
    if (g.sock == BAD_SOCK || n > sizeof buf - HDR) return;
    memcpy(buf, "LM2L", 4);
    buf[4] = PROTO, buf[5] = (uint8_t)type, buf[6] = buf[7] = 0;
    memcpy(buf + 8, &g.inst, 4);
    if (n) memcpy(buf + HDR, body, n);
    if (net.relay_on) {
        if (is_relay_member(to)) relay_send(ntohl(to->sin_addr.s_addr) & 0x0FFFFFFF, buf, HDR + n);
        return;  // (with a relay, only its room)
    }
    sendto(g.sock, (const char *)buf, (int)(HDR + n), 0, (const struct sockaddr *)to, sizeof *to);
}

static struct sockaddr_in addr_of(uint32_t ip, uint16_t port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET, a.sin_port = htons(port), a.sin_addr.s_addr = htonl(ip);
    return a;
}

static int port_base(void) {
    const char *e = getenv("LARECOMP_LDN_PORT");
    return e && atoi(e) > 0 ? atoi(e) : LDN_PORT_BASE;
}

static void *rx_thread(void *arg);

// (the game's Local Play and the Player Finder tab, on the menu's thread, both start it)
static int lan_start_once(void);
static int lan_start(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int r = lan_start_once();
    pthread_mutex_unlock(&mu);
    return r;
}
static int lan_start_once(void) {
    if (g.started) return g.sock != BAD_SOCK;
    g.started = 1;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    g.inst = (uint32_t)plat_now_ns() ^ (uint32_t)(uintptr_t)&g ^ (uint32_t)time(NULL) * 2654435761u;
    if (!g.inst) g.inst = 1;
    srand(g.inst);
    int base = port_base();
    for (int i = 0; i < PORT_TRIES; i++) {
        sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == BAD_SOCK) break;
        struct sockaddr_in a = addr_of(INADDR_ANY, (uint16_t)(base + i));
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
            int on = 1;
            setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof on);
#ifdef _WIN32
            DWORD tmo = 200;
            BOOL no = FALSE;  // (else a datagram to a port nobody has makes the next receive fail)
            DWORD got;
            WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, NULL, 0, &got, NULL, NULL);  // SIO_UDP_CONNRESET
#else
            struct timeval tmo = {0, 200000};
#endif
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
            g.sock = s, g.port = (uint16_t)(base + i);
            break;
        }
        sock_close(s);
    }
    if (g.sock == BAD_SOCK) {
        LOG("[ldn] no UDP port free from %d: Local Play with other PCs is off\n", base);
        return 0;
    }
    LOG("[ldn] Local Play on UDP port %u\n", g.port);
    pthread_t t;
    pthread_create(&t, NULL, rx_thread, NULL);
    return 1;
}

// Every port another copy may have, on the local network and on this PC; and LARECOMP_LDN_PEERS (ip[:port],...) for
// networks where broadcasts don't arrive
static void send_scan(void) {
    if (net.relay_on) {
        struct sockaddr_in all = relay_member(RELAY_ALL);
        send_msg(&all, M_SCAN, NULL, 0);
        return;
    }
    if (net.join_on) send_msg(&net.join, M_SCAN, NULL, 0);
    int base = port_base();
    for (int i = 0; i < PORT_TRIES; i++) {
        struct sockaddr_in b = addr_of(INADDR_BROADCAST, (uint16_t)(base + i));
        struct sockaddr_in l = addr_of(INADDR_LOOPBACK, (uint16_t)(base + i));
        send_msg(&b, M_SCAN, NULL, 0);
        if (base + i != g.port) send_msg(&l, M_SCAN, NULL, 0);
    }
    for (const char *p = getenv("LARECOMP_LDN_PEERS"); p && *p;) {
        char host[64];
        size_t n = strcspn(p, ",");
        snprintf(host, sizeof host, "%.*s", (int)(n < 63 ? n : 63), p);
        char *colon = strchr(host, ':');
        int port = colon ? (*colon = 0, atoi(colon + 1)) : base;
        struct in_addr ia;
        if (inet_pton(AF_INET, host, &ia) == 1) {
            struct sockaddr_in a = addr_of(ntohl(ia.s_addr), (uint16_t)port);
            send_msg(&a, M_SCAN, NULL, 0);
        }
        p += n + (p[n] == ',');
    }
}

// The public lobby server's address ("": none)
const char *ldn_public_server(void) {
    if (getenv("LARECOMP_LDN_PUBLIC")) return getenv("LARECOMP_LDN_PUBLIC");
    return g_settings.public_server[0] ? g_settings.public_server : LM2_PUBLIC_SERVER;
}

// The online settings as they are when the game opens Local Play (they can change in the menu between games).
static void online_config(void) {
    const char *join = getenv("LARECOMP_LDN_JOIN") ? getenv("LARECOMP_LDN_JOIN") : g_settings.online_join;
    const char *relay = getenv("LARECOMP_LDN_RELAY") ? getenv("LARECOMP_LDN_RELAY") : g_settings.online_relay;
    const char *room = getenv("LARECOMP_LDN_ROOM") ? getenv("LARECOMP_LDN_ROOM") : g_settings.online_room;
    if (g_settings.online_play && ldn_public_server()[0]) relay = ldn_public_server(), room = PUBLIC_ROOM, join = "";
    net.relay_on = relay[0] && resolve(relay, RELAY_PORT, &net.relay);
    net.join_on = !net.relay_on && join[0] && resolve(join, LDN_PORT_BASE, &net.join);
    snprintf(net.room, sizeof net.room, "%s", room[0] ? room : "LM2");
    char a[32];
    if (net.relay_on) {
        inet_ntop(AF_INET, &net.relay.sin_addr, a, sizeof a);
        LOG("[ldn] online through the relay %s:%u, room \"%s\"\n", a, ntohs(net.relay.sin_port), net.room);
        relay_send(RELAY_ALIVE, NULL, 0);
    } else if (relay[0]) {
        LOG("[ldn] relay server \"%s\" not found: local network only\n", relay);
    }
    if (net.join_on) {
        inet_ntop(AF_INET, &net.join.sin_addr, a, sizeof a);
        LOG("[ldn] also looking for a game at %s:%u\n", a, ntohs(net.join.sin_port));
    } else if (join[0] && !net.relay_on) {
        LOG("[ldn] join address \"%s\" not found\n", join);
    }
}

int ldn_lan_port(void) { return g.sock != BAD_SOCK ? g.port : port_base(); }

// ------------------------------------------------------------------ Player Finder (Settings > Online)
// The games of copies that host, as the tab shows them while it's open: it scans every 2 s on its own (the game scans
// only while its Local Play list is open), and every answer is kept here with when it came, whatever the game is
// doing. Joining stays the game's: the tab says whose game to pick in its list.
typedef struct {
    struct sockaddr_in addr;
    uint8_t info[NI_SIZE];
    uint64_t seen;
} Seen;
static Seen seen_games[16];
#define SEEN_FOR_NS 5000000000ull

static void finder_note(const struct sockaddr_in *from, const uint8_t *ni) {  // (g.mu held)
    uint64_t now = plat_now_ns();
    int slot = -1;
    for (int i = 0; i < 16; i++) {
        if (seen_games[i].seen && !memcmp(seen_games[i].info + 0x10, ni + 0x10, 0x10)) { slot = i; break; }
        if (slot < 0 && (!seen_games[i].seen || now - seen_games[i].seen > SEEN_FOR_NS)) slot = i;
    }
    if (slot < 0) return;
    // (a copy on this PC answers both the broadcast and the loopback scan: the network address is the one to show)
    int loopback = (ntohl(from->sin_addr.s_addr) >> 24) == 127;
    int had = seen_games[slot].seen && !memcmp(seen_games[slot].info + 0x10, ni + 0x10, 0x10);
    if (!loopback || !had || (ntohl(seen_games[slot].addr.sin_addr.s_addr) >> 24) == 127) seen_games[slot].addr = *from;
    memcpy(seen_games[slot].info, ni, NI_SIZE);
    seen_games[slot].seen = now;
}

typedef struct {
    char host[0x21];   // the host's player name
    char addr[32];     // where it answered from (ip:port; "online" through a relay or the lobby server)
    int players, max;
} LdnGame;

static void copy_name(char *out, const uint8_t *ni, int node) {
    memcpy(out, NODE(ni, node) + 0x0C, 0x20);
    out[0x20] = 0;
    if (!out[0]) snprintf(out, 0x21, "?");
}

// The tab's list, called every frame it's shown: starts the PC's port if the game hasn't yet, takes up a change of the
// Online settings while no game is on (in one the game's own setup stays until it ends; take_settings 0 while one is
// being typed), and scans every 2 s.
int ldn_finder_games(LdnGame *out, int max, int take_settings) {
    static uint64_t next_scan;
    static char applied[460];
    if (!lan_start()) return -1;
    pthread_mutex_lock(&g.mu);
    char want[460];
    snprintf(want, sizeof want, "%s|%s|%s|%d|%s", g_settings.online_join, g_settings.online_relay, g_settings.online_room,
             g_settings.online_play, ldn_public_server());
    if (take_settings && strcmp(want, applied) && g.state != ST_ACCESS_POINT_CREATED && g.state != ST_STATION_CONNECTED) {
        snprintf(applied, sizeof applied, "%s", want);
        online_config();
    }
    uint64_t now = plat_now_ns();
    if (now >= next_scan) {
        next_scan = now + 2000000000ull;
        send_scan();
    }
    int n = 0;
    for (int i = 0; i < 16 && n < max; i++) {
        const Seen *s = &seen_games[i];
        if (!s->seen || now - s->seen > SEEN_FOR_NS) continue;
        LdnGame *o = &out[n++];
        copy_name(o->host, s->info, 0);
        if (is_relay_member(&s->addr)) snprintf(o->addr, sizeof o->addr, "online");
        else {
            char a[24];
            inet_ntop(AF_INET, &s->addr.sin_addr, a, sizeof a);
            snprintf(o->addr, sizeof o->addr, "%s:%u", a, ntohs(s->addr.sin_port));
        }
        o->players = s->info[0x50 + 0x17], o->max = s->info[0x50 + 0x16];
    }
    pthread_mutex_unlock(&g.mu);
    return n;
}

// This copy's own game, for the tab: 1 hosting, 2 joined someone's, 0 neither; host: the host's name
int ldn_finder_status(char *host, int *players, int *max) {
    pthread_mutex_lock(&g.mu);
    int st = g.state == ST_ACCESS_POINT_CREATED ? 1 : g.state == ST_STATION_CONNECTED ? 2 : 0;
    if (st) {
        copy_name(host, g.info, 0);
        *players = g.info[0x50 + 0x17], *max = g.info[0x50 + 0x16];
    }
    pthread_mutex_unlock(&g.mu);
    return st;
}

// This PC's address on the local network (the one its traffic leaves by) and the port: what a friend types into Join
// address. (Connecting a UDP socket only picks the route: nothing is sent.)
int ldn_finder_my_address(char *out, size_t cap) {
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return 0;
    struct sockaddr_in to = addr_of(0xC0000201u, 9), me;  // (192.0.2.1: a documentation address, never reached)
    socklen_t ml = sizeof me;
    int ok = connect(s, (struct sockaddr *)&to, sizeof to) == 0 && getsockname(s, (struct sockaddr *)&me, &ml) == 0 &&
             me.sin_addr.s_addr != 0;
    sock_close(s);
    if (!ok) return 0;
    char a[24];
    inet_ntop(AF_INET, &me.sin_addr, a, sizeof a);
    snprintf(out, cap, "%s:%d", a, ldn_lan_port());
    return 1;
}

// ------------------------------------------------------------------ the network

// The NetworkInfo of a new network with this console as its only node.
// CreateNetwork(SecurityConfig 0x44, UserConfig 0x30, 4 bytes of padding, NetworkConfig 0x20)
static void create_network(IpcReq *req) {
    const uint8_t *user = req->data + 0x44, *cfg = req->data + 0x78;
    memcpy(g.net_config, cfg, 0x20);
    uint8_t *ni = g.info;
    memset(ni, 0, sizeof g.info);
    memcpy(ni + 0x00, cfg, 0x10);                           // NetworkId.IntentId (the game's id and scene)
    for (int i = 0; i < 0x10; i++) ni[0x10 + i] = (uint8_t)(rand() & 0xFF);  // NetworkId.SessionId
    uint8_t mac[6] = {0x02, 0x00, 0x4C, 0x4D, 0x32, 0x01};  // (a locally administered address)
    memcpy(ni + 0x20, mac, 6);                              // CommonNetworkInfo.Bssid
    ni[0x26] = 9, memcpy(ni + 0x27, "LM2Recomp", 9);        // .Ssid
    uint16_t channel = (uint16_t)(cfg[0x10] | cfg[0x11] << 8);
    ni[0x48] = (uint8_t)(channel ? channel : 1), ni[0x49] = 0;  // .Channel
    ni[0x4A] = 3;                                           // .LinkLevel
    ni[0x4B] = 2;                                           // .NetworkType: Ldn
    uint8_t *ldn = ni + 0x50;                               // LdnNetworkInfo
    for (int i = 0; i < 0x10; i++) ldn[i] = (uint8_t)(rand() & 0xFF);  // .SecurityParameter
    memcpy(g.security, ldn, 0x10), memcpy(g.security + 0x10, ni + 0x10, 0x10);
    ldn[0x10] = req->data[0], ldn[0x11] = req->data[1];     // .SecurityMode
    ldn[0x16] = cfg[0x12] ? cfg[0x12] : NODES;              // .NodeCountMax
    ldn[0x17] = 1;                                          // .NodeCount
    uint8_t *node = NODE(ni, 0);                            // .Nodes[0]: this console
    uint32_t ip = LDN_IP(0);
    memcpy(node + 0x00, &ip, 4);
    memcpy(node + 0x04, mac, 6);
    node[0x0A] = 0;                                         // NodeId
    node[0x0B] = 1;                                         // IsConnected
    memcpy(node + 0x0C, user, 0x21);                        // UserName
    node[0x2E] = cfg[0x14], node[0x2F] = cfg[0x15];         // LocalCommunicationVersion
    memset(g.peers, 0, sizeof g.peers), memset(g.updates, 0, sizeof g.updates);
    g.node = 0;
}

static void count_nodes(void) {
    int n = 0;
    for (int i = 0; i < NODES; i++) n += NODE(g.info, i)[0x0B] != 0;
    g.info[0x50 + 0x17] = (uint8_t)n;
}

static void host_send_update(int to) {  // the network's info to one member (or every one: -1)
    for (int i = 1; i < NODES; i++)
        if (g.peers[i].used && (to < 0 || to == i)) send_msg(&g.peers[i].addr, M_UPDATE, g.info, NI_SIZE);
}

static void host_drop(int i, const char *why) {
    LOG("[ldn] player %d left (%s)\n", i + 1, why);
    memset(&g.peers[i], 0, sizeof g.peers[i]);
    memset(NODE(g.info, i), 0, 0x40);
    count_nodes();
    g.updates[i] = 2;
    host_send_update(-1);
    signal_event();
}

// The host ends its network: every member is told.
static void host_close(void) {
    uint8_t r = DR_DESTROYED_BY_USER;
    for (int i = 1; i < NODES; i++)
        if (g.peers[i].used) send_msg(&g.peers[i].addr, M_LEAVE, &r, 1);
    memset(g.peers, 0, sizeof g.peers);
}

static void station_leave(void) {
    if (g.state != ST_STATION_CONNECTED) return;
    uint8_t r = DR_BY_USER;
    send_msg(&g.peers[0].addr, M_LEAVE, &r, 1);
    memset(g.peers, 0, sizeof g.peers);
}

// A member's new info from the host: what joined or left since the last one.
static void station_update(const uint8_t *ni) {
    if (!memcmp(ni, g.info, NI_SIZE)) return;
    for (int i = 0; i < NODES; i++) {
        int was = NODE(g.info, i)[0x0B], is = NODE(ni, i)[0x0B];
        if (was != is) g.updates[i] = is ? 1 : 2;
    }
    memcpy(g.info, ni, NI_SIZE);
    signal_event();
}

static void host_connect(const struct sockaddr_in *from, uint32_t inst, const uint8_t *b, size_t n) {
    if (n < 0x42 || g.state != ST_ACCESS_POINT_CREATED || memcmp(b, g.info + 0x10, 0x10)) {
        send_msg(from, M_REFUSE, NULL, 0);
        return;
    }
    int slot = -1;
    for (int i = 1; i < NODES; i++)
        if (g.peers[i].used && g.peers[i].inst == inst) slot = i;  // (its answer was lost: the same node again)
    if (slot < 0) {
        int max = g.info[0x50 + 0x16];
        for (int i = 1; i < NODES && i < max && slot < 0; i++)
            if (!g.peers[i].used) slot = i;
        if (slot < 0 || g.info[0x50 + 0x12]) {  // full, or StationAcceptPolicy: no one else
            send_msg(from, M_REFUSE, NULL, 0);
            return;
        }
        uint8_t *node = NODE(g.info, slot);
        uint32_t ip = LDN_IP(slot);
        uint8_t mac[6] = {0x02, 0x00, 0x4C, 0x4D, 0x32, (uint8_t)(slot + 1)};
        memset(node, 0, 0x40);
        memcpy(node + 0x00, &ip, 4);
        memcpy(node + 0x04, mac, 6);
        node[0x0A] = (uint8_t)slot, node[0x0B] = 1;
        memcpy(node + 0x0C, b + 0x10, 0x20);                 // UserName
        node[0x0C + 0x20] = 0;
        memcpy(node + 0x2E, b + 0x40, 2);                    // LocalCommunicationVersion
        g.peers[slot] = (Peer){1, *from, inst, plat_now_ns()};
        count_nodes();
        g.updates[slot] = 1;
        char ip_s[32];
        inet_ntop(AF_INET, &from->sin_addr, ip_s, sizeof ip_s);
        LOG("[ldn] player %d joined from %s:%u\n", slot + 1, ip_s, ntohs(from->sin_port));
        signal_event();
    }
    uint8_t ans[1 + NI_SIZE];
    ans[0] = (uint8_t)slot;
    memcpy(ans + 1, g.info, NI_SIZE);
    send_msg(from, M_ACCEPT, ans, sizeof ans);
    for (int i = 1; i < NODES; i++)
        if (i != slot) host_send_update(i);
}

static int find_node(uint32_t ip) {
    for (int i = 0; i < NODES; i++)
        if (ip == LDN_IP(i)) return i;
    return -1;
}

int ldn_send_data(uint16_t src_port, uint32_t dst_ip, uint16_t dst_port, const void *data, size_t n) {
    static uint8_t buf[12 + 0x10000];  // (under g.mu)
    if (n > 0x10000) return 0;
    pthread_mutex_lock(&g.mu);
    uint32_t me = ldn_my_ip();
    int sent = 0;
    if (me) {
        memcpy(buf, &me, 4), memcpy(buf + 4, &src_port, 2), memcpy(buf + 6, &dst_ip, 4), memcpy(buf + 10, &dst_port, 2);
        memcpy(buf + 12, data, n);
        if (g.state == ST_STATION_CONNECTED) send_msg(&g.peers[0].addr, M_DATA, buf, 12 + n), sent = 1;
        else
            for (int i = 1; i < NODES; i++)
                if (g.peers[i].used && (dst_ip == LDN_BROADCAST_IP || dst_ip == LDN_IP(i)))
                    send_msg(&g.peers[i].addr, M_DATA, buf, 12 + n), sent = 1;
    }
    pthread_mutex_unlock(&g.mu);
    return sent;
}

// A datagram of the game's: for this console, and on the host also handed on to the member it's for.
static void on_data(int from_node, const uint8_t *b, size_t n) {
    if (n < 12) return;
    uint32_t src, dst;
    uint16_t sport, dport;
    memcpy(&src, b, 4), memcpy(&sport, b + 4, 2), memcpy(&dst, b + 6, 4), memcpy(&dport, b + 10, 2);
    uint32_t me = ldn_my_ip();
    if (g.state == ST_ACCESS_POINT_CREATED)
        for (int i = 1; i < NODES; i++)
            if (i != from_node && g.peers[i].used && (dst == LDN_BROADCAST_IP || dst == LDN_IP(i)))
                send_msg(&g.peers[i].addr, M_DATA, b, n);
    if (dst == me || dst == LDN_BROADCAST_IP) {
        pthread_mutex_unlock(&g.mu);
        bsd_deliver(src, sport, dport, b + 12, n - 12);
        pthread_mutex_lock(&g.mu);
    }
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void on_msg(const struct sockaddr_in *from, const uint8_t *m, size_t len) {
    if (len < HDR || memcmp(m, "LM2L", 4) || m[4] != PROTO) return;
    uint32_t inst;
    memcpy(&inst, m + 8, 4);
    if (inst == g.inst) return;  // (its own broadcast)
    const uint8_t *b = m + HDR;
    size_t n = len - HDR;
    int type = m[5], node = -1;
    uint64_t now = plat_now_ns();
    if (g.state == ST_ACCESS_POINT_CREATED) {
        for (int i = 1; i < NODES; i++)
            if (g.peers[i].used && g.peers[i].inst == inst && same_addr(&g.peers[i].addr, from)) node = i;
        if (node > 0) g.peers[node].seen = now;
    } else if (g.state == ST_STATION_CONNECTED && g.peers[0].inst == inst && same_addr(&g.peers[0].addr, from)) {
        node = 0;
        g.peers[0].seen = now;
    }
    switch (type) {
    case M_SCAN:
        if (g.state == ST_ACCESS_POINT_CREATED) send_msg(from, M_ADVERTISE, g.info, NI_SIZE);
        break;
    case M_ADVERTISE:
        if (n < NI_SIZE || !net_info_ok(b)) break;
        finder_note(from, b);
        if (g.state != ST_STATION) break;
        for (int i = 0; i < g.nfound; i++)
            if (!memcmp(g.found[i].info + 0x10, b + 0x10, 0x10)) { memcpy(g.found[i].info, b, NI_SIZE); return; }
        if (g.nfound < 16) {
            g.found[g.nfound].addr = *from;
            memcpy(g.found[g.nfound++].info, b, NI_SIZE);
        }
        break;
    case M_CONNECT: host_connect(from, inst, b, n); break;
    case M_ACCEPT:
        if (n < 1 + NI_SIZE || g.state != ST_STATION || g.join_answer || !same_addr(&g.peers[0].addr, from)) break;
        if (b[0] == 0 || b[0] >= NODES || !net_info_ok(b + 1)) break;
        g.node = b[0];
        memcpy(g.info, b + 1, NI_SIZE);
        g.peers[0].used = 1, g.peers[0].inst = inst, g.peers[0].seen = now;
        g.join_answer = 1;
        pthread_cond_broadcast(&g.cv);
        break;
    case M_REFUSE:
        if (g.state == ST_STATION && !g.join_answer) g.join_answer = -1, pthread_cond_broadcast(&g.cv);
        break;
    case M_UPDATE:
        if (node == 0 && n >= NI_SIZE && net_info_ok(b)) station_update(b);
        break;
    case M_LEAVE:
        if (node > 0) host_drop(node, "left the network");
        else if (node == 0) {
            LOG("[ldn] the host closed the network\n");
            memset(g.peers, 0, sizeof g.peers);
            g.reason = n ? b[0] : DR_DESTROYED_BY_USER;
            set_state(ST_STATION);
        }
        break;
    case M_DATA:
        if (node >= 0) on_data(node, b, n);
        break;
    default: break;  // M_PING: only a sign of life
    }
}

static void *rx_thread(void *arg) {
    (void)arg;
    static uint8_t buf[HDR + 0x10000 + 64];
    uint64_t next_beat = 0;
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int r = (int)recvfrom(g.sock, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        pthread_mutex_lock(&g.mu);
        if (r >= 10 && net.relay_on && !memcmp(buf, "LM2R", 4) && same_addr(&from, &net.relay)) {
            uint32_t id;  // (from the relay: "LM2R", version, 0, the sender's id, its message)
            memcpy(&id, buf + 6, 4);
            struct sockaddr_in member = relay_member(id & 0x0FFFFFFF);
            on_msg(&member, buf + 10, (size_t)r - 10);
        } else if (r > 0) on_msg(&from, buf, (size_t)r);
        uint64_t now = plat_now_ns();
        if (now >= next_beat) {  // once a second: signs of life, and who has gone quiet
            next_beat = now + 1000000000ull;
            if (net.relay_on) relay_send(RELAY_ALIVE, NULL, 0);
            if (g.state == ST_ACCESS_POINT_CREATED) {
                if (net.relay_on) {  // (the relay's list of games: it answers searches with it)
                    struct sockaddr_in lobby = relay_member(RELAY_LOBBY);
                    send_msg(&lobby, M_ADVERTISE, g.info, NI_SIZE);
                }
                host_send_update(-1);
                for (int i = 1; i < NODES; i++)
                    if (g.peers[i].used && now - g.peers[i].seen > TIMEOUT_NS) host_drop(i, "no answer");
            } else if (g.state == ST_STATION_CONNECTED) {
                send_msg(&g.peers[0].addr, M_PING, NULL, 0);
                if (now - g.peers[0].seen > TIMEOUT_NS) {
                    LOG("[ldn] the host stopped answering\n");
                    memset(g.peers, 0, sizeof g.peers);
                    g.reason = DR_SIGNAL_LOST;
                    set_state(ST_STATION);
                }
            }
        }
        pthread_mutex_unlock(&g.mu);
    }
    return NULL;
}

static void wait_cv(uint64_t until) {  // (g.mu held; at most 0.1 s, the caller loops)
    uint64_t now = plat_now_ns();
    if (now >= until) return;
    uint64_t left = until - now;
    if (left > 100000000ull) left = 100000000ull;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += (long)left;
    t.tv_sec += t.tv_nsec / 1000000000, t.tv_nsec %= 1000000000;
    pthread_cond_timedwait(&g.cv, &g.mu, &t);
}

// Scan(channel, ScanFilter): the networks of copies that host, after a short wait for their answers
static void scan(IpcReq *req, IpcResp *resp) {
    g.nfound = 0;
    if (lan_start()) {
        send_scan();
        uint64_t until = plat_now_ns() + 300000000ull;
        while (plat_now_ns() < until) wait_cv(until);
    }
    IpcBuf *b = out_buf(req, 0);
    uint32_t n = 0;
    for (int i = 0; i < g.nfound && b && b->addr && (n + 1) * NI_SIZE <= b->size; i++)
        memcpy((uint8_t *)(uintptr_t)b->addr + n++ * NI_SIZE, g.found[i].info, NI_SIZE);
    static int nlog;
    if (n || nlog++ < 4) LOG("[ldn] scan: %u network(s)\n", n);
    OUT(uint32_t, 0) = n;
    resp_size(resp, 4);
}

// Connect(SecurityConfig 0x44, UserConfig 0x30, LocalCommunicationVersion, option; the network's NetworkInfo from a
// scan in buffer 0)
static void connect_network(IpcReq *req, IpcResp *resp) {
    IpcBuf *nb = in_buf(req, 0);
    const uint8_t *want = nb && nb->addr && nb->size >= NI_SIZE ? (const uint8_t *)(uintptr_t)nb->addr : NULL;
    int f = -1;
    for (int i = 0; want && i < g.nfound; i++)
        if (!memcmp(g.found[i].info + 0x10, want + 0x10, 0x10)) f = i;
    if (f < 0 || g.state != ST_STATION) { resp->result = LDN_RESULT_NOT_FOUND; return; }
    uint8_t ask[0x42];
    memcpy(ask, want + 0x10, 0x10);              // the network's SessionId
    memcpy(ask + 0x10, req->data + 0x44, 0x30);  // UserConfig: the player's name
    memcpy(ask + 0x40, req->data + 0x74, 2);     // LocalCommunicationVersion
    memset(g.peers, 0, sizeof g.peers);
    g.peers[0].addr = g.found[f].addr;
    g.join_answer = 0;
    uint64_t until = plat_now_ns() + 3000000000ull, resend = 0;
    while (!g.join_answer && plat_now_ns() < until) {
        if (plat_now_ns() >= resend) {
            send_msg(&g.peers[0].addr, M_CONNECT, ask, sizeof ask);
            resend = plat_now_ns() + 500000000ull;
        }
        wait_cv(until);
    }
    if (g.join_answer != 1) {
        LOG("[ldn] join: %s\n", g.join_answer ? "refused" : "no answer");
        memset(g.peers, 0, sizeof g.peers);
        resp->result = LDN_RESULT_NOT_FOUND;
        return;
    }
    LOG("[ldn] joined as player %u\n", g.node + 1);
    for (int i = 0; i < NODES; i++)  // (everyone already there counts as just joined: the game waits for the host's)
        g.updates[i] = NODE(g.info, i)[0x0B] ? 1 : 0;
    memcpy(g.security, want + 0x50, 0x10), memcpy(g.security + 0x10, want + 0x10, 0x10);
    g.reason = DR_NONE;
    set_state(ST_STATION_CONNECTED);
}

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static int nlog, nrep, rep_state = -1;  // (each request, the first 64; repeated ones, the first 8 in each state)
    if ((int)g.state != rep_state) rep_state = (int)g.state, nrep = 0;
    int repeated = req->cmd == 0 || req->cmd == 1 || req->cmd == 101 || req->cmd == 102;
    if (repeated ? nrep++ < 8 : nlog++ < 64) LOG("[ldn] cmd %u (state %u)\n", req->cmd, g.state);
    pthread_mutex_lock(&g.mu);
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = g.state; resp_size(resp, 4); break;  // GetState
    case 1: case 101: {  // GetNetworkInfo / GetNetworkInfoLatestUpdate (+ each node joined / left since last time)
        if (g.state != ST_ACCESS_POINT_CREATED && g.state != ST_STATION_CONNECTED) {
            resp->result = LDN_RESULT_BAD_STATE;
            break;
        }
        IpcBuf *b = out_buf(req, 0);
        if (b && b->addr) memcpy((void *)(uintptr_t)b->addr, g.info, b->size < NI_SIZE ? b->size : NI_SIZE);
        if (req->cmd == 101) {
            IpcBuf *u = out_buf(req, 1);
            if (u && u->addr) {
                memset((void *)(uintptr_t)u->addr, 0, u->size);
                for (int i = 0; i < NODES && (uint64_t)(i + 1) * 8 <= u->size; i++)
                    ((uint8_t *)(uintptr_t)u->addr)[i * 8] = g.updates[i];  // (NodeLatestUpdate: 8 bytes each)
            }
            static int nseen;
            for (int i = 0; i < NODES; i++)
                if (g.updates[i] && nseen++ < 32)
                    LOG("[ldn] the game sees player %d %s\n", i + 1, g.updates[i] == 1 ? "join" : "leave");
            memset(g.updates, 0, sizeof g.updates);
        }
        break;
    }
    case 2:  // GetIpv4Address
        OUT(uint32_t, 0) = ldn_my_ip(), OUT(uint32_t, 4) = LDN_NETMASK;
        resp_size(resp, 8);
        break;
    case 3: OUT(uint16_t, 0) = (uint16_t)g.reason; resp_size(resp, 2); break;  // GetDisconnectReason
    case 4: memcpy(resp->data, g.security, 0x20); resp_size(resp, 0x20); break;  // GetSecurityParameter
    case 5: memcpy(resp->data, g.net_config, 0x20); resp_size(resp, 0x20); break;  // GetNetworkConfig
    case 100: resp->copy_handles[resp->ncopy++] = g.ev_r; break;  // AttachStateChangeEvent
    case 102: case 103: scan(req, resp); break;  // Scan / ScanPrivate
    case 200: if (lan_start()) online_config(); set_state(ST_ACCESS_POINT); break;  // OpenAccessPoint
    case 201:  // CloseAccessPoint
        if (g.state == ST_ACCESS_POINT_CREATED) host_close();
        set_state(ST_INITIALIZED);
        break;
    case 202: case 203:  // CreateNetwork / CreateNetworkPrivate
        create_network(req);
        LOG("[ldn] network created (%u players at most)\n", g.info[0x50 + 0x16]);
        g.reason = DR_NONE;
        set_state(ST_ACCESS_POINT_CREATED);
        break;
    case 204: host_close(); set_state(ST_ACCESS_POINT); break;  // DestroyNetwork
    case 205: {  // Reject(Ipv4Address): send a member away
        int i = find_node(IN(uint32_t, 0));
        if (g.state == ST_ACCESS_POINT_CREATED && i > 0 && g.peers[i].used) {
            uint8_t r = DR_REJECTED;
            send_msg(&g.peers[i].addr, M_LEAVE, &r, 1);
            host_drop(i, "sent away");
        }
        break;
    }
    case 206: {  // SetAdvertiseData: kept in the network's info (the lobby's settings), and sent to the members
        IpcBuf *a = in_buf(req, 0);
        uint16_t n = a && a->size < 0x180 ? (uint16_t)a->size : (uint16_t)(a ? 0x180 : 0);
        memset(g.info + 0x50 + 0x21C, 0, 0x180);
        if (n) memcpy(g.info + 0x50 + 0x21C, (void *)(uintptr_t)a->addr, n);  // .AdvertiseData
        memcpy(g.info + 0x50 + 0x21A, &n, 2);                                // .AdvertiseDataSize
        if (g.state == ST_ACCESS_POINT_CREATED) host_send_update(-1);
        break;
    }
    case 207: g.info[0x50 + 0x12] = IN(uint8_t, 0); break;  // SetStationAcceptPolicy
    case 300: if (lan_start()) online_config(); g.reason = DR_NONE; set_state(ST_STATION); break;  // OpenStation
    case 301: station_leave(); set_state(ST_INITIALIZED); break;  // CloseStation
    case 302: case 303: connect_network(req, resp); break;  // Connect / ConnectPrivate
    case 304: station_leave(); g.reason = DR_BY_USER; set_state(ST_STATION); break;  // Disconnect
    case 400: case 402: case 403: set_state(ST_INITIALIZED); break;  // Initialize (WithVersion / WithPriority)
    case 401:  // Finalize
        if (g.state == ST_ACCESS_POINT_CREATED) host_close();
        station_leave();
        set_state(ST_NONE);
        break;
    default: break;  // accept filters, SetWirelessControllerRestriction...: ok
    }
    pthread_mutex_unlock(&g.mu);
}

SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserLocalCommunicationService
        pthread_mutex_lock(&g.mu);
        if (!g.ev) {
            uint32_t w;
            g.ev = kernel_create_event_pair(&w, &g.ev_r);
        }
        pthread_mutex_unlock(&g.mu);
        ipc_return_object(resp, service_new("IUserLocalCommunicationService", ldn_user, NULL));
    }
}
