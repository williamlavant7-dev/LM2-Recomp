// nn::os fibers on host fibers.
//
// ScareScraper runs the SDK's task coordinator (nn::async::detail::FiberTaskCoordinatorBase) on fibers. The SDK keeps
// all of their bookkeeping itself (nn::os::InitializeFiber writes a start frame on the fiber's stack, SwitchToFiber
// tracks the current fiber in the thread) and does the switch in one assembly routine, DispatchFiberContext(from, to):
// it pushes r0, r4-r11, lr and d8-d15, stores sp in *from, loads sp from *to, pops the other fiber's frame and returns
// into it. Recompiled code can't do that: every guest function is a host function on the host stack, so returning
// "into" another fiber's lr runs nowhere (the crash in the logs: a fresh fiber's frame popped as zeros, then a jump
// to 0). So DispatchFiberContext is a host function (bound in place of the guest's: runtime/loader.c resolve), and each
// guest fiber gets a host fiber of its own - its own host stack - and a Cpu of its own: the recompiled code on that
// stack holds a pointer to it in every frame. Everything else stays the SDK's code.
//
// The Cpu is the fiber's, not the thread's, because a fiber moves between threads: the SDK's executor
// (nn::async::QueuingExecutor) runs a task on one of its worker threads, and the one that resumes it after an Await
// needn't be the one it paused on. A context switched to takes on the switching thread's own parts (its TLS: tpidr,
// tpidrro, and the runtime's thread object); its registers stay as it left them. (A Cpu per thread, swapped at each
// switch, had two threads share one after such a move: the next return went through another fiber's lr - "no
// function at" a return address.)
//
// Contexts are known by the guest address of their context field (*from / *to). The field gets a value of ours when
// its fiber switches out (odd: never a frame address), so a field holding anything else is a fiber the SDK
// (re)initialized since: a new host fiber starts from the frame it points at.
// Windows only for now (fibers of the OS; other platforms: ucontext, later).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../a32.h"
#include "../hle.h"

#ifdef _WIN32
#include <windows.h>

typedef struct HostFiber {
    uint32_t slot;          // the guest context field this context saved itself into (0: none yet)
    uint32_t written;       // the value written there when it switched out
    void *fiber;            // the host fiber
    bool base;              // a thread's own context (ConvertThreadToFiber; its Cpu is the thread's): never deleted
    uint32_t start_frame;   // a new fiber: the guest frame it starts from
    Cpu *cpu;               // the guest registers of this context
    struct HostFiber *next;
} HostFiber;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static HostFiber *g_fibers;
static __thread HostFiber *t_cur;  // this host thread's running context
static uint64_t g_created;

static void fiber_free(HostFiber *f) {
    if (f->base) return;
    DeleteFiber(f->fiber);
    _aligned_free(f->cpu);
    free(f);
}

// A new fiber: the frame InitializeFiber left (nn::os::detail::FiberImplByHorizon::InitializeImpl: 0x68 bytes below
// the stack's top, r0 = the FiberType, lr = the SDK's fiber entry), popped as DispatchFiberContext would, then its
// entry runs. It ends by switching to another fiber for good, so it never returns.
static void CALLBACK fiber_main(void *p) {
    HostFiber *f = p;
    Cpu *c = f->cpu;
    uint32_t fr = f->start_frame;
    c->x[0] = LD32(M32(fr));
    for (int i = 0; i < 8; i++) c->x[4 + i] = LD32(M32(fr + 4 + 4 * i));
    uint32_t lr = LD32(M32(fr + 0x24));
    for (int i = 0; i < 8; i++) DU_(8 + i) = LD64(M32(fr + 0x28 + 8 * i));
    c->x[13] = fr + 0x68;
    guest_call(c, lr);
    FATAL("[fiber] a fiber's entry returned (guest %#x)\n", lr);
}

HLE_FUNC32("_ZN2nn2os6detail20DispatchFiberContextEPPNS1_22FiberContextForHorizonES4_", hle_dispatch_fiber_context) {
    uint32_t from = (uint32_t)c->x[0], to = (uint32_t)c->x[1];
    if (!t_cur) {  // the thread's first switch: it becomes a fiber itself, its context the thread's Cpu
        HostFiber *b = calloc(1, sizeof *b);
        b->fiber = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
        if (!b->fiber) b->fiber = GetCurrentFiber();  // (already one)
        b->base = true, b->cpu = c;
        pthread_mutex_lock(&g_lock);
        b->next = g_fibers, g_fibers = b;
        pthread_mutex_unlock(&g_lock);
        t_cur = b;
    }
    HostFiber *me = t_cur;
    me->slot = from;
    me->written = (uint32_t)c->x[13] | 1;
    ST32(M32(from), me->written);

    uint32_t v = LD32(M32(to));
    pthread_mutex_lock(&g_lock);
    HostFiber *f = NULL, **pp = &g_fibers;
    for (HostFiber *k = g_fibers; k; pp = &k->next, k = k->next)
        if (k != me && k->slot == to) { f = k; break; }
    if (f && f->written != v) {  // re-initialized since it last ran: the old one is gone for good
        *pp = f->next;
        fiber_free(f);
        f = NULL;
    }
    if (!f) {
        f = calloc(1, sizeof *f);
        f->slot = to, f->written = v, f->start_frame = v;
        f->cpu = _aligned_malloc(sizeof(Cpu), 16);
        memcpy(f->cpu, c, sizeof(Cpu));  // (the thread's state to start from; the frame sets the registers)
        f->cpu->eh_top = NULL, f->cpu->eh_resume = 0;  // (a stack of its own: no landing pads above it yet)
        f->fiber = CreateFiberEx(64 << 10, 64 << 20, FIBER_FLAG_FLOAT_SWITCH, fiber_main, f);
        if (!f->fiber) FATAL("[fiber] CreateFiberEx failed (%lu)\n", (unsigned long)GetLastError());
        f->next = g_fibers, g_fibers = f;
        if (g_created++ < 8) LOG("[fiber] new fiber, frame %#x\n", v);
    }
    pthread_mutex_unlock(&g_lock);

    // it runs on this thread from now: the thread's own state
    f->cpu->tpidr = c->tpidr, f->cpu->tpidrro = c->tpidrro, f->cpu->thread = c->thread;
    f->cpu->excl_addr = 0;
    t_cur = f;
    SwitchToFiber(f->fiber);
    // back, maybe on another thread (whoever switched here gave c that thread's state); r0 0, as the original's
    // resumed side pops the 0 it pushed for r0
    c->x[0] = 0;
}

// Reboot: the old boot's threads are gone, and their fibers with them (not deleted: one may have been running)
RT_ON_RESET(fiber_reset) {
    pthread_mutex_lock(&g_lock);
    g_fibers = NULL;
    pthread_mutex_unlock(&g_lock);
}
#endif
