// friend:u - friends (nn::friends). There are no friends or play history here: lists and counts come back empty,
// updates (play history, presence, online play sessions) are taken and dropped. ScareScraper opens it when a game
// starts (the players met go into the play history); with no service behind it, CreateFriendService came back without
// an object and the game called through an empty one (a jump to 0).
#include "../hle.h"
#include "../ipc.h"

#define FRIENDS_RESULT_NO_NOTIFICATION (121u | (15u << 9))  // INotificationService::Pop: the queue is empty

static uint32_t friend_event(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

static void zero_out_bufs(IpcReq *req) {  // (lists: nothing in them)
    for (int i = 0; i < 4; i++) {
        IpcBuf *b = out_buf(req, i);
        if (b && b->addr && b->size) memset((void *)(uintptr_t)b->addr, 0, b->size);
    }
}

static void friend_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static int nlog;
    if (nlog++ < 32) LOG("[friend] IFriendService cmd %u\n", req->cmd);
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = friend_event(); break;  // GetCompletionEvent
    default:  // the lists (ids, friends, blocked users, profiles...: 0 of each), counts, settings, updates: ok
        zero_out_bufs(req);
        memset(resp->data, 0, 0x10);
        resp_size(resp, 0x10);
    }
}

static void friend_notifications(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = friend_event(); break;  // GetEvent: never signalled
    case 2: resp->result = FRIENDS_RESULT_NO_NOTIFICATION; break;       // Pop
    default: break;                                                     // Clear
    }
}

static void friend_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IFriendService", friend_service, NULL)); break;
    case 1: ipc_return_object(resp, service_new("INotificationService", friend_notifications, NULL)); break;
    case 2: ipc_return_object(resp, service_new("IDaemonSuspendSessionService", friend_notifications, NULL)); break;
    default: LOG("[friend] root cmd %u (ok)\n", req->cmd);
    }
}
SERVICE("friend:u", friend_u) { friend_root(s, req, resp); }
SERVICE("friend:v", friend_v) { friend_root(s, req, resp); }
SERVICE("friend:m", friend_m) { friend_root(s, req, resp); }
