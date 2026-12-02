// nifm:u - the network connection. There is no network play here: the service answers as a Switch that can't connect -
// every connection request ends unaccepted, the connection status is "not connected" - so the game shows its own
// message. It was a logging stub: CreateGeneralService came back with no object, and ScareScraper's Online
// (nn::nifm::detail::RequestClient's constructor) called CreateRequest through an empty one (a jump to 0).
#include "../hle.h"
#include "../ipc.h"

#define NIFM_RESULT_REQUEST_REJECTED (110u | (112u << 9))   // a request that wasn't accepted (no connection)
#define NIFM_RESULT_NOT_CONNECTED (110u | (300u << 9))      // GetInternetConnectionStatus / the IP address: none

enum { NIFM_REQUEST_FREE = 1 };  // (nn::nifm::RequestState: done, not accepted)

typedef struct { KEvent *ev[2]; uint32_t ev_r[2]; } NifmRequest;

static void nifm_signal(NifmRequest *r) {  // (the request's state "changed": the game re-reads it)
    pthread_mutex_lock(&g_klock);
    for (int i = 0; i < 2; i++) kernel_signal((KObject *)r->ev[i]);
    pthread_mutex_unlock(&g_klock);
}

static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    static int nlog;  // (each request, the first 64: which the game waits on)
    if (nlog++ < 64) LOG("[nifm] %s cmd %u\n", s->name, req->cmd);
    NifmRequest *r = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = NIFM_REQUEST_FREE; resp_size(resp, 4); break;  // GetRequestState
    case 1: resp->result = NIFM_RESULT_REQUEST_REJECTED; break;                  // GetResult
    case 2:  // GetSystemEventReadableHandles
        resp->copy_handles[resp->ncopy++] = r->ev_r[0];
        resp->copy_handles[resp->ncopy++] = r->ev_r[1];
        break;
    case 4:  // Submit: decided at once
        LOG("[nifm] connection request: no network here, not accepted\n");
        nifm_signal(r);
        break;
    case 21:  // GetAppletInfo: no connection applet to show (an applet started anyway finishes at once: services/am.c)
        OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0, OUT(uint32_t, 8) = 0;
        resp_size(resp, 12);
        break;
    default: break;  // Cancel, SetRequirement*, SetConnectionConfirmationOption...: ok
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    static int nlog;  // (each request, the first 64: which the game waits on)
    if (nlog++ < 64) LOG("[nifm] %s cmd %u\n", s->name, req->cmd);
    (void)s;
    switch (req->cmd) {
    case 1: {  // GetClientId
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 4) *(uint32_t *)(uintptr_t)b->addr = 1;
        break;
    }
    case 4: {  // CreateRequest(requirement preset)
        NifmRequest *r = calloc(1, sizeof *r);
        uint32_t w;
        for (int i = 0; i < 2; i++) r->ev[i] = kernel_create_event_pair(&w, &r->ev_r[i]);
        ipc_return_object(resp, service_new("IRequest", nifm_request, r));
        break;
    }
    case 5: case 12: case 18:  // GetCurrentNetworkProfile / GetCurrentIpAddress / GetInternetConnectionStatus
        resp->result = NIFM_RESULT_NOT_CONNECTED;
        break;
    case 21: case 22:  // IsAnyInternetRequestAccepted / IsAnyForegroundRequestAccepted
        OUT(uint8_t, 0) = 0;
        resp_size(resp, 1);
        break;
    default: LOG("[nifm] IGeneralService cmd %u (ok)\n", req->cmd);
    }
}

static void nifm_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 4 || req->cmd == 5)  // CreateGeneralServiceOld / CreateGeneralService
        ipc_return_object(resp, service_new("IGeneralService", nifm_general, NULL));
}
SERVICE("nifm:u", nifm_u) { nifm_root(s, req, resp); }
SERVICE("nifm:a", nifm_a) { nifm_root(s, req, resp); }
SERVICE("nifm:s", nifm_s) { nifm_root(s, req, resp); }
