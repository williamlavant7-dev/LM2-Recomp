// ldn:u - local wireless play (nn::ldn), as a host that no one joins.
//
// ScareScraper has no single-player mode of its own: one player is Local Play with nobody else, which opens local
// wireless and creates a network. So the service plays a lone host, as the Switch's emulators do with multiplayer off:
// Initialize, OpenAccessPoint and CreateNetwork succeed, the network has one node (this console), scans find
// nothing and joining another network fails. (It was missing, then answered "wireless off": the game crashed
// calling through an empty object, then waited on its Local Play menu for good - it has nowhere else to go.)
// Layouts: switchbrew's LDN services page (NetworkInfo 0x480, NodeInfo 0x40, the CreateNetwork input).
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

#define LDN_RESULT_NOT_FOUND (203u | (64u << 9))     // Connect: no network to join (nn::ldn::ResultConnectionFailed)
#define LDN_RESULT_BAD_STATE (203u | (32u << 9))     // a request in the wrong state (nn::ldn::ResultInvalidState)

enum { ST_NONE, ST_INITIALIZED, ST_ACCESS_POINT, ST_ACCESS_POINT_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };

#define LDN_HOST_IP 0x0A720001u    // 10.114.0.1: this console's address on its own network
#define LDN_NETMASK 0xFFFF0000u

typedef struct {
    uint32_t state;
    KEvent *ev;
    uint32_t ev_r;
    uint8_t info[0x480];       // the NetworkInfo of the network it hosts
    uint8_t security[0x20];    // GetSecurityParameter: the security parameter and the session id
    uint8_t net_config[0x20];  // GetNetworkConfig: CreateNetwork's NetworkConfig
} Ldn;

static void set_state(Ldn *l, uint32_t st) {
    l->state = st;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)l->ev);
    pthread_mutex_unlock(&g_klock);
}

static void out_bytes(IpcReq *req, int i, const void *src, size_t n) {
    IpcBuf *b = out_buf(req, i);
    if (!b || !b->addr) return;
    memcpy((void *)(uintptr_t)b->addr, src, n < b->size ? n : b->size);
}

// CreateNetwork(SecurityConfig 0x44, UserConfig 0x30, 4 bytes of padding, NetworkConfig 0x20): the NetworkInfo of a
// network with this console as its only node
static void create_network(Ldn *l, IpcReq *req) {
    const uint8_t *user = req->data + 0x44, *cfg = req->data + 0x78;
    memcpy(l->net_config, cfg, 0x20);
    uint8_t *ni = l->info;
    memset(ni, 0, sizeof l->info);
    memcpy(ni + 0x00, cfg, 0x10);                           // NetworkId.IntentId (the game's id and scene)
    for (int i = 0; i < 0x10; i++) ni[0x10 + i] = (uint8_t)(rand() & 0xFF);  // NetworkId.SessionId
    static const uint8_t mac[6] = {0x02, 0x00, 0x4C, 0x4D, 0x32, 0x01};  // (a locally administered address)
    memcpy(ni + 0x20, mac, 6);                              // CommonNetworkInfo.Bssid
    ni[0x26] = 9, memcpy(ni + 0x27, "LM2Recomp", 9);        // .Ssid
    uint16_t channel = (uint16_t)(cfg[0x10] | cfg[0x11] << 8);
    ni[0x48] = (uint8_t)(channel ? channel : 1), ni[0x49] = 0;  // .Channel
    ni[0x4A] = 3;                                           // .LinkLevel
    ni[0x4B] = 2;                                           // .NetworkType: Ldn
    uint8_t *ldn = ni + 0x50;                               // LdnNetworkInfo
    for (int i = 0; i < 0x10; i++) ldn[i] = (uint8_t)(rand() & 0xFF);  // .SecurityParameter
    memcpy(l->security, ldn, 0x10), memcpy(l->security + 0x10, ni + 0x10, 0x10);
    ldn[0x10] = req->data[0], ldn[0x11] = req->data[1];     // .SecurityMode
    ldn[0x16] = cfg[0x12] ? cfg[0x12] : 8;                  // .NodeCountMax
    ldn[0x17] = 1;                                          // .NodeCount
    uint8_t *node = ldn + 0x18;                             // .Nodes[0]: this console
    uint32_t ip = LDN_HOST_IP;
    memcpy(node + 0x00, &ip, 4);
    memcpy(node + 0x04, mac, 6);
    node[0x0A] = 0;                                         // NodeId
    node[0x0B] = 1;                                         // IsConnected
    memcpy(node + 0x0C, user, 0x21);                        // UserName
    node[0x2E] = cfg[0x14], node[0x2F] = cfg[0x15];         // LocalCommunicationVersion
}

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    Ldn *l = s->state;
    static int nlog;  // (each request, the first 64)
    if (nlog++ < 64) LOG("[ldn] cmd %u (state %u)\n", req->cmd, l->state);
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = l->state; resp_size(resp, 4); break;  // GetState
    case 1: case 101:  // GetNetworkInfo / GetNetworkInfoLatestUpdate (+ the nodes' updates: none)
        if (l->state != ST_ACCESS_POINT_CREATED) { resp->result = LDN_RESULT_BAD_STATE; break; }
        out_bytes(req, 0, l->info, sizeof l->info);
        if (req->cmd == 101) {
            IpcBuf *b = out_buf(req, 1);
            if (b && b->addr) memset((void *)(uintptr_t)b->addr, 0, b->size);
        }
        break;
    case 2:  // GetIpv4Address
        OUT(uint32_t, 0) = LDN_HOST_IP, OUT(uint32_t, 4) = LDN_NETMASK;
        resp_size(resp, 8);
        break;
    case 3: OUT(uint16_t, 0) = 0; resp_size(resp, 2); break;  // GetDisconnectReason: none
    case 4: memcpy(resp->data, l->security, 0x20); resp_size(resp, 0x20); break;  // GetSecurityParameter
    case 5: memcpy(resp->data, l->net_config, 0x20); resp_size(resp, 0x20); break;  // GetNetworkConfig
    case 100: resp->copy_handles[resp->ncopy++] = l->ev_r; break;  // AttachStateChangeEvent
    case 102: case 103: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // Scan / ScanPrivate: nobody nearby
    case 200: set_state(l, ST_ACCESS_POINT); break;  // OpenAccessPoint
    case 201: case 301: set_state(l, ST_INITIALIZED); break;  // CloseAccessPoint / CloseStation
    case 202: case 203:  // CreateNetwork / CreateNetworkPrivate
        create_network(l, req);
        LOG("[ldn] network created: this console alone (%u players at most)\n", l->info[0x50 + 0x16]);
        set_state(l, ST_ACCESS_POINT_CREATED);
        break;
    case 204: set_state(l, ST_ACCESS_POINT); break;  // DestroyNetwork
    case 206: {  // SetAdvertiseData: kept in the network's info
        IpcBuf *a = in_buf(req, 0);
        uint16_t n = a && a->size < 0x180 ? (uint16_t)a->size : (uint16_t)(a ? 0x180 : 0);
        if (n) memcpy(l->info + 0x50 + 0x21C, (void *)(uintptr_t)a->addr, n);  // .AdvertiseData
        memcpy(l->info + 0x50 + 0x21A, &n, 2);                                // .AdvertiseDataSize
        break;
    }
    case 300: set_state(l, ST_STATION); break;  // OpenStation
    case 302: case 303: resp->result = LDN_RESULT_NOT_FOUND; break;  // Connect / ConnectPrivate: nothing to join
    case 304: set_state(l, ST_STATION); break;  // Disconnect
    case 400: case 402: case 403: set_state(l, ST_INITIALIZED); break;  // Initialize (WithVersion / WithPriority)
    case 401: set_state(l, ST_NONE); break;  // Finalize
    default: break;  // Reject, SetStationAcceptPolicy, accept filters, SetWirelessControllerRestriction...: ok
    }
}

static void ldn_close(Service *s) { free(s->state); }

SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserLocalCommunicationService
        Ldn *l = calloc(1, sizeof *l);
        uint32_t w;
        l->ev = kernel_create_event_pair(&w, &l->ev_r);
        Service *o = service_new("IUserLocalCommunicationService", ldn_user, l);
        o->on_close = ldn_close;
        ipc_return_object(resp, o);
    }
}
