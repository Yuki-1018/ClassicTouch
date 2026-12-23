// kqueue / kevent. A guest kqueue is a host kqueue (fd filters, signals, timers pass through,
// with 32-bit <-> 64-bit struct kevent translation) plus a list of EVFILT_MACHPORT knotes that
// are checked against the IPC state. A host EVFILT_USER event wakes a blocked kevent() whenever
// a message is queued anywhere (Ipc::on_enqueue) or the task exits. Host events are fetched no
// more than the guest's list can take (see sys_kevent): a fetched-and-dropped EV_DISPATCH or
// EV_CLEAR event is lost for good.
#include "profile/profile.h"
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <string>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <vector>

#include "kern/abi64.h"
#include "kern/kernel.h"
#include "kern/hostio.h"

namespace kern {
void wq_enqueue_workloop_kevents(Kernel& k, Task& t, uint64_t wlh_id, std::vector<Task::WqKevEvent> batch);
void wq_cancel_workloop_events(Kernel& k, Task& t, uint64_t wlh_id);
void wq_cancel_workloop_events_locked(Task& t, uint64_t wlh_id);
void wq_cancel_kevent(Kernel& k, Task& t, uint64_t wlh_id, int16_t filter, uint64_t ident, uint64_t udata, bool match_udata);
void wq_cancel_kevent_locked(Task& t, uint64_t wlh_id, int16_t filter, uint64_t ident, uint64_t udata, bool match_udata, bool any_wlh);
// notifyd last-32 workloop/knote ring (run #282: en=0 orphan, [kq-enable] cap hid the final step)
void nd_ring_log(Task& t, const char* fmt, ...);
void nd_ring_dump();
namespace {

constexpr uintptr_t kWakeIdent = 0x10c0de;
constexpr int16_t kFiltMachPort = -8;

#pragma pack(push, 4)
struct GKevent32 {  // armv7 struct kevent
    uint32_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int32_t data;
    uint32_t udata;
};
#pragma pack(pop)
static_assert(sizeof(GKevent32) == 20);
// One guest event, either layout. ext0/ext1 are kevent64_s ext[2] (0 for 32-bit kevent).
// ident/data/udata are 64-bit so kevent64 keeps them whole; the 32-bit kevent layout narrows on copy.
struct GKevent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext0 = 0, ext1 = 0;
    uint32_t qos = 0, xflags = 0;
    uint64_t ext2 = 0, ext3 = 0;
};

// MACH_RCV_MSG in a kevent64 EVFILT_MACHPORT knote's fflags (iOS 6 libdispatch): like xnu-2050
// filt_machport, the kernel receives the message itself into ext[0] (buffer) / ext[1] (size) and
// returns the mach_msg result in fflags. 32-bit kevent never carries it.
constexpr uint32_t kMachRcvMsg = 0x2, kMachRcvLarge = 0x4, kMachRcvLargeIdentity = 0x8, kMachRcvTimeout = 0x100;
constexpr uint32_t kMachRcvOptMask = kMachRcvMsg | kMachRcvLarge | kMachRcvLargeIdentity | 0xff000000u;   // + trailer type/elements

struct MachKnote { uint32_t name; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true; uint64_t ext0 = 0, ext1 = 0; bool direct = false; uint32_t qos = 0; bool in_flight = false; bool dead = false; bool dispatch_disabled = false; };
// EVFILT_SIGNAL / EVFILT_PROC: guest signals and pids are not host ones, so these are kept here
// and fired by the kernel's signal and exit paths. EVFILT_VM (libdispatch DISPATCH_SOURCE_TYPE_VM, UIKit's
// memory warning) too: guest memory pressure is the host app's, fired by kq_post_vm_pressure.
constexpr int16_t kEVFILT_VM = -12;
constexpr int16_t kEVFILT_WORKLOOP = -17;
constexpr uint32_t kNOTE_VM_PRESSURE = 0x80000000u;
constexpr uint32_t kNOTE_WL_THREAD_REQUEST = 0x00000001u;
constexpr uint32_t kNOTE_WL_SYNC_WAIT      = 0x00000004u;
constexpr uint32_t kNOTE_WL_SYNC_WAKE      = 0x00000008u;
constexpr uint32_t kNOTE_WL_UPDATE_QOS     = 0x00000010u;
constexpr uint32_t kNOTE_WL_END_OWNERSHIP  = 0x00000020u;
constexpr uint32_t kNOTE_WL_DISCOVER_OWNER = 0x00000080u;
constexpr uint32_t kNOTE_WL_IGNORE_ESTALE  = 0x00000100u;

struct WlSyncKnote {
    std::condition_variable cv;
    bool woken = false;
    bool deleted = false;
    int waiting = 0;
};
std::mutex g_wl_sync_mu;
// libdispatch sync knotes are per waiter: SYNC_WAIT and SYNC_WAKE both carry
// ident = dsc_waiter, while EV_DELETE removes that exact knote (or the leaving
// owner's own). Keying only by workloop wakes unrelated waiters.
std::map<std::tuple<Task*, int, uint64_t, uint64_t>, std::shared_ptr<WlSyncKnote>> g_wl_sync;
struct SoftKnote {
    int16_t filter; uint64_t ident; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true;
    uint32_t pend_fflags = 0; int64_t data = 0; bool pending = false; uint32_t qos = 0;
    uint64_t ext1 = 0, ext2 = 0, ext3 = 0;  // EVFILT_WORKLOOP debounce: addr/mask/expected
};
// A guest kqueue is two host kqueues: G (the guest-visible fd: guest fd filters, timers, plus a
// "ready" EVFILT_USER fired only when a Mach or soft knote has an event, so select()/poll() on
// the kqueue fd reports readable exactly when kevent() would return something) and W, private,
// on which a blocked kevent() waits: G readable or a wakeup (exit, signal kick).
// Host fd knotes (EVFILT_READ/WRITE/VNODE) are keyed by host fd, but XNU keys them by the guest fd
// and drops them when that fd is closed in the owning process. FdReg records which guest fd each
// host knote was registered through: it is the ident returned to the guest (a dup of the same host
// file must not answer for it), and closing that guest fd deletes the host knote (kq_fd_closed).
// Without this a pipe read end that a forked child still held kept firing EV_EOF into launchd with
// the udata of a job it had already freed (use after free: "pointer being freed/reallocated was
// not allocated" aborts in launchd).
// It also keeps the knote's last registration (flags, fflags, data, udata, enabled), so the knote can be
// put back when the host file under hfd is swapped (kq_host_fd_replaced).
struct FdReg {
    int gfd; int16_t filter; int hfd;
    uint16_t flags = 0; uint32_t fflags = 0; int64_t data = 0; uint64_t udata = 0; bool enabled = true;
    uint32_t qos = 0;
};
// Filters whose ident is a file descriptor (translated guest <-> host). EVFILT_SOCK (-13): socket state
// (connected, reset, closed...); iOS 8 CFNetwork arms it on every TCP socket and drops the connection if it fails.
inline bool fd_filter(int16_t f) { return f == EVFILT_READ || f == EVFILT_WRITE || f == EVFILT_VNODE || (f == -13 && profile::ios8plus()); }
struct Kq {
    Task* owner = nullptr; FdTable* fdt = nullptr; int w = -1;
    std::vector<MachKnote> mach; std::vector<SoftKnote> soft; std::vector<FdReg> regs;
    std::map<std::pair<int16_t, uint64_t>, uint32_t> qos_map;
    std::map<std::pair<int16_t, uint64_t>, uint16_t> xflags_map;
};
constexpr uintptr_t kReadyIdent = 0x10c0df;

std::mutex g_mu;
std::map<int, Kq> g_kqs;  // host kqueue fd -> state
std::mutex g_nd_mu;
std::array<std::string, 32> g_nd_ring;
size_t g_nd_pos = 0;
uint64_t g_nd_seq = 0;

void trigger(int fd, uintptr_t ident) {
    struct kevent ev;
    EV_SET(&ev, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr);
}
void wake_one(int fd) { trigger(fd, kReadyIdent); }   // soft knote fired: G becomes readable
// Untrigger G's ready event (delete + re-add drops a pending activation; g_mu held). kevent() calls
// it before re-checking what is left when it filled the guest list from Mach or soft knotes and
// never fetched from G, or the trigger would outlive the event: select() would then report
// the kqueue readable with nothing to return (fairplayd blocked in kevent() forever on a NOTE_EXIT
// it had already taken, which hung checkpointd and, behind it, Settings > Wallpaper).
void reset_ready(int fd) {
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_DELETE, 0, 0, nullptr);
    EV_SET(&ev[1], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 2, nullptr, 0, nullptr);
}

// Is any enabled Mach knote of this kq ready? (Ipc::mu and g_mu held)
bool mach_any(Kq& kq) {
    if (!kq.owner || kq.owner->zombie) return false;
    for (auto& kn : kq.mach) {
        if (kn.dead || !kn.enabled || kn.in_flight) continue;
        ipc::Entry* e = kq.owner->space.find(kn.name);
        if (!e) continue;
        if ((e->type & ipc::TYPE_RECEIVE) && e->port && !e->port->queue.empty()) return true;
        if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) return true;
    }
    return false;
}

// Ipc::on_enqueue (Ipc::mu held): a message was queued somewhere, or a task is exiting.
// A direct receive in mach_ready runs with g_mu held and can queue notifications (copyout
// releases rights): then the scan is deferred until mach_ready returns (t_defer).
// With a port: a Mach knote names a right in its kqueue owner's space, and a port (or a set holding it) can
// only be watched from the space with its receive right, so only the receiver's kqueues can have become
// ready (xnu keeps the knotes on the port's klist for the same reason). Others are not scanned.
thread_local bool t_in_ready = false, t_deferred = false;
void on_enqueue_locked(ipc::Port* port = nullptr) {
    static const bool all = getenv("IOSUSER_KQ_SCAN_ALL") != nullptr;   // debug: the old scan of every kqueue
    Task* only = port && !all ? port->receiver : nullptr;
    if (port && !all && !only) return;   // in transit or a kernel object: in no space, no knote can see it
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        if (mach_any(kq)) trigger(fd, kReadyIdent);
        if (kq.owner && kq.owner->exiting) trigger(kq.w, kWakeIdent);
    }
}
void on_enqueue(ipc::Port* port) {
    if (t_in_ready) { t_deferred = true; return; }   // the deferred pass scans every kqueue
    std::lock_guard<std::mutex> g(g_mu);
    on_enqueue_locked(port);
}

void wake_all() {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) trigger(kq.w, kWakeIdent);
}

Ret sys_kqueue(Kernel& k, const uint32_t*) {
    int fd = hostio::kqueue();
    if (fd < 0) return Ret::fail(errno);
    int w = hostio::kqueue();
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 1, nullptr, 0, nullptr);
    EV_SET(&ev[0], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&ev[1], kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(w, ev, 2, nullptr, 0, nullptr);
    {
        std::lock_guard<std::mutex> g(g_mu);
        Kq q;
        q.owner = &k.task();
        q.fdt = &k.task().fds;
        q.w = w;
        g_kqs[fd] = q;
    }
    // Once per Kernel (the host app runs a new one when it switches devices).
    static std::atomic<void*> armed{nullptr};
    if (armed.load() != &k.ipc) {
        std::lock_guard<std::mutex> g(g_mu);
        if (armed.load() != &k.ipc) { k.ipc.on_enqueue = on_enqueue; armed = &k.ipc; }
    }
    return Ret::ok(k.new_fd(fd, false, true));
}

// Pending soft events (g_mu held).
void soft_ready(Kq& kq, std::vector<GKevent>& out, size_t max) {
    for (auto& kn : kq.soft) {
        if (!kn.enabled || !kn.pending || out.size() >= max) continue;
        uint16_t fl = kn.flags;
        if (kn.filter == EVFILT_PROC && (kn.pend_fflags & NOTE_EXIT)) fl |= EV_EOF;
        GKevent ev{kn.ident, kn.filter, fl, kn.pend_fflags, kn.data, kn.udata};
        ev.qos = kn.qos;
        out.push_back(ev);
        kn.pending = false;
        kn.pend_fflags = 0;
        kn.data = 0;
        if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) kn.enabled = false;
    }
    kq.soft.erase(std::remove_if(kq.soft.begin(), kq.soft.end(), [](const SoftKnote& n) { return (n.flags & EV_ONESHOT) && !n.enabled; }), kq.soft.end());
}

// Pending EVFILT_MACHPORT events (Ipc::mu held, via lk).
void mach_ready(Kernel& k, Kq& kq, std::vector<GKevent>& out, size_t max, std::unique_lock<std::mutex>& lk) {
    Task& t = *kq.owner;
    for (auto& kn : kq.mach) {
        if (kn.dead || !kn.enabled || out.size() >= max) continue;
        ipc::Entry* e = t.space.find(kn.name);
        if (!e) continue;
        ipc::Port* ready = nullptr;
        if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
        else if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) { ready = p; break; }
        if (!ready) continue;
        // Like xnu-1504 filt_machport: data = the name of the port holding the message (a member
        // for a port set). libdispatch looks its source up by this name; with anything else it
        // never disables the knote and its manager thread spins on the same event.
        auto rn = t.space.rev.find(ready);
        uint32_t rname = rn != t.space.rev.end() ? rn->second : kn.name;
        GKevent ev{kn.name, kFiltMachPort, kn.flags, kn.fflags, (int64_t)(uint32_t)rname, kn.udata, kn.ext0, kn.ext1};
        if (kn.direct && &t == &k.task()) {
            // Direct receive (xnu-2050 filt_machport). Never waits; on MACH_RCV_TOO_LARGE with
            // MACH_RCV_LARGE the message stays queued and data/ext[1] give its port and size.
            uint32_t opt = (kn.fflags & kMachRcvOptMask) | kMachRcvTimeout;
            int32_t kr = k.ipc.receive(t, (uint32_t)kn.ext0, opt, (uint32_t)kn.ext1, rname, 0, lk);
            if (kr == ipc::RCV_TIMED_OUT) continue;
            ev.fflags = (uint32_t)kr;
            ev.data = 0;
            if (kr == ipc::KERN_SUCCESS) ev.ext1 = t.mem->r32((uint32_t)kn.ext0 + 4);
            else if (kr == ipc::RCV_TOO_LARGE && (kn.fflags & kMachRcvLarge)) { ev.data = (int64_t)(uint32_t)rname; ev.ext1 = t.mem->r32((uint32_t)kn.ext0 + 4); }
            if (k.trace) {
                uint32_t h[6] = {}, b = (uint32_t)kn.ext0;
                t.mem->read(b, h, 24);
                uint32_t tb = b + ((h[1] + 3) & ~3u), tr[15] = {};
                if (kr == ipc::KERN_SUCCESS) t.mem->read(tb, tr, 60);
                fprintf(stderr, "[kq] t%llu machport 0x%x direct receive -> 0x%x size %llu (bits 0x%x remote 0x%x local 0x%x id 0x%x; trailer type %u size %u seq %u ctx 0x%x%08x)\n",
                        (unsigned long long)k.thread().tid, rname, (uint32_t)kr, (unsigned long long)ev.ext1, h[0], h[2], h[3], h[5], tr[0], tr[1], tr[2], tr[14], tr[13]);
                if (kr == ipc::KERN_SUCCESS && h[1] > 24) {
                    uint32_t w[16] = {}, n = std::min<uint32_t>((h[1] - 24) / 4, 16);
                    t.mem->read(b + 24, w, n * 4);
                    fprintf(stderr, "[kq]   body:");
                    for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %08x", w[i]);
                    fprintf(stderr, "\n");
                }
            }
        }
        out.push_back(ev);
        if (kn.flags & EV_ONESHOT) kn.enabled = false;
        if (kn.flags & EV_DISPATCH) kn.enabled = false;
    }
}

// kevent(kq, changelist, nchanges, eventlist, nevents, const struct timespec* timeout)
// kevent64_s (iOS 6): ident u64, filter i16, flags u16, fflags u32, data i64, udata u64, ext[2] u64.
// A 64-bit task's struct kevent (LP64) is kevent64_s without ext[2]: 32 bytes.
bool kev_read(Kernel& k, bool k64, uint32_t addr, uint32_t i, GKevent& c) {
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        if (!k.mem().read(addr + 32 * i, b, 32)) return false;
        c = GKevent{};
        memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
        memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
        return true;
    }
    if (!k64) {
        GKevent32 g;
        if (!k.mem().read(addr + 20 * i, &g, sizeof g)) return false;
        c = GKevent{g.ident, g.filter, g.flags, g.fflags, g.data, g.udata};   // data sign-extends (intptr_t)
        return true;
    }
    uint8_t b[48];
    if (!k.mem().read(addr + 48 * i, b, 48)) return false;
    memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
    memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
    memcpy(&c.ext0, b + 32, 8); memcpy(&c.ext1, b + 40, 8);
    return true;
}
void kev_write(Kernel& k, bool k64, uint32_t addr, uint32_t i, const GKevent& e) {
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
        memcpy(b + 12, &e.fflags, 4); memcpy(b + 16, &e.data, 8); memcpy(b + 24, &e.udata, 8);
        k.mem().write(addr + 32 * i, b, 32);
        return;
    }
    if (!k64) {
        GKevent32 g{(uint32_t)e.ident, e.filter, e.flags, e.fflags, (int32_t)e.data, (uint32_t)e.udata};
        k.mem().write(addr + 20 * i, &g, 20);
        return;
    }
    uint8_t b[48] = {};
    memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
    memcpy(b + 12, &e.fflags, 4);
    memcpy(b + 16, &e.data, 8);
    memcpy(b + 24, &e.udata, 8);
    memcpy(b + 32, &e.ext0, 8); memcpy(b + 40, &e.ext1, 8);
    k.mem().write(addr + 48 * i, b, 48);
}

Ret sys_kevent_impl(Kernel& k, uint32_t* a, bool k64) {
    // a[5] (kevent64 `flags`) is ignored, as in xnu 2107 (kevent_internal: __unused flags; the iOS 6 SDK has
    // no KEVENT_FLAG_*). The timeout is checked first (itimerfix: negative or >= 1e9 ns is EINVAL).
    uint32_t tsaddr = k64 ? a[6] : a[5];
    int32_t tsv[2] = {0, 0};
    if (tsaddr) {
        if (!abi64::read_tvs(k.mem(), tsaddr, tsv, 1)) return Ret::fail(EFAULT);
        if (tsv[0] < 0 || tsv[1] < 0 || tsv[1] >= 1000000000) return Ret::fail(EINVAL);
    }
    FileRef kqf = k.task().fds.get((int)a[0]);
    if (!kqf || !kqf->kqueue) return Ret::fail(EBADF);
    int kqfd = kqf->fd;
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_kqs.count(kqfd)) return Ret::fail(EBADF);
    }
    std::vector<GKevent> out;
    const uint32_t max = a[4];
    // xnu kevent_internal: an error or EV_RECEIPT takes an output slot (data = errno). With no slot left
    // an error ends the call and is returned as the errno (nevents == 0: the first error).
    int32_t fatal = 0;
    auto emit = [&](GKevent ev, int32_t err) {
#ifndef __APPLE__
        if (err && (ev.flags & EV_ERROR)) ev.data = linux_compat::linux_to_darwin_errno(err);
#endif
        if (out.size() < max) { out.push_back(ev); return true; }
        if (err) fatal = err;
        return err == 0;
    };
    // Changes.
    for (uint32_t i = 0; i < a[2] && !fatal; i++) {
        GKevent c;
        if (!kev_read(k, k64, a[1], i, c)) return Ret::fail(EFAULT);
        if (k.trace) fprintf(stderr, "[kq] t%llu change ident %llu filter %d flags 0x%x fflags 0x%x udata 0x%llx\n", (unsigned long long)k.thread().tid, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, (unsigned long long)c.udata);
        if (c.filter == kFiltMachPort) {
            int32_t err = 0;
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].mach;
                auto it = std::find_if(v.begin(), v.end(), [&](const MachKnote& n) { return n.name == c.ident; });
                if (c.flags & EV_DELETE) { if (it != v.end()) v.erase(it); else err = ENOENT; }
                else {
                    if (it == v.end()) {
                        if (!(c.flags & EV_ADD)) err = ENOENT;
                        else { v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true}); it = v.end() - 1; }
                    }
                    if (!err) {
                        it->udata = c.udata;
                        it->direct = k64 && (c.fflags & kMachRcvMsg);   // only kevent64 (iOS 6) asks for it
                        if (k64) { it->fflags = c.fflags; it->ext0 = c.ext0; it->ext1 = c.ext1; }
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    }
                }
            }
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        if (c.filter == EVFILT_PROC || c.filter == EVFILT_SIGNAL || c.filter == kEVFILT_VM) {
            int32_t err = 0;
            if (c.filter == EVFILT_PROC && (c.flags & EV_ADD)) {
                std::lock_guard<std::mutex> g(k.ipc.mu);
                Task* t = k.find_task((int)(uint32_t)c.ident);
                if (!t || t->zombie) err = ESRCH;
            }
            if (!err) {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].soft;
                auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
                if (c.flags & EV_DELETE) { if (it != v.end()) v.erase(it); else err = ENOENT; }
                else {
                    if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                    if (it != v.end()) {
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | 0x0100u);
                        if (c.filter == kEVFILT_VM) it->flags |= EV_CLEAR;   // xnu filt_vmattach
                        it->fflags = c.fflags;
                        it->udata = c.udata;
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    } else err = ENOENT;
                }
            }
            if (k.trace) fprintf(stderr, "[kq] %d soft knote %s %llu flags 0x%x fflags 0x%x -> %d\n", k.task().pid, c.filter == EVFILT_PROC ? "proc" : c.filter == kEVFILT_VM ? "vm" : "signal", (unsigned long long)c.ident, c.flags, c.fflags, err);
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        uintptr_t ident = c.ident;
        if (fd_filter(c.filter)) {
            int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
            if (h < 0) {
                int32_t e = (c.flags & EV_DELETE) ? ENOENT : EBADF;
                if (!emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, e, c.udata}, e)) break;
                continue;
            }
            ident = (uintptr_t)h;
        }
        struct kevent hc;
        EV_SET(&hc, ident, c.filter, c.flags | EV_RECEIPT, c.fflags, c.data, (void*)(uintptr_t)c.udata);   // 64-bit data/udata pass whole (host struct kevent)
        struct kevent res;
        struct timespec zero = {0, 0};
        int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
        int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
        if (err == ENOENT && (c.flags & EV_DELETE) && (c.flags & 0x0300u)) err = 0;
        if (err && k.trace) fprintf(stderr, "[kq] change ident %llu filter %d -> error %d\n", (unsigned long long)c.ident, c.filter, err);
        if (fd_filter(c.filter)) {
            std::lock_guard<std::mutex> g(g_mu);
            auto& regs = g_kqs[kqfd].regs;
            auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
            if (c.flags & EV_DELETE) { if (it != regs.end()) regs.erase(it); }
            else if (!err) {
                if (it == regs.end() && (c.flags & EV_ADD)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                if (it != regs.end()) {
                    it->hfd = (int)ident;
                    it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                    it->fflags = c.fflags;
                    it->data = c.data;
                    it->udata = c.udata;
                    if (c.flags & EV_DISABLE) it->enabled = false;
                    else if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = true;
                }
            }
        }
        if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
    }
    if (fatal) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
        return Ret::fail(fatal);
    }
    if (a[2]) {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        if (mach_any(g_kqs[kqfd])) trigger(kqfd, kReadyIdent);
    }
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d, nchanges %u, nevents %u) -> %zu receipts/errors\n", (unsigned long long)k.thread().tid, kqfd, a[2], max, out.size());
    if (max == 0 || !out.empty()) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
        return Ret::ok((int64_t)out.size());
    }
    bool has_timeout = tsaddr != 0;
    struct timespec deadline_ts{};
    struct timeval start;
    gettimeofday(&start, nullptr);
    int64_t limit_ns = 0;
    if (has_timeout) {
        limit_ns = (int64_t)tsv[0] * 1000000000 + tsv[1];
    }
    Task& t = k.task();
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d) waiting (%s)\n", (unsigned long long)k.thread().tid, kqfd, has_timeout ? "timeout" : "forever");
    // Last pass: did Mach/soft knotes give events, and did the host fetch take kReadyIdent?
    bool from_ipc = false, ate_ready = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            std::lock_guard<std::mutex> g(g_mu);
            t_in_ready = true;
            mach_ready(k, g_kqs[kqfd], out, max, lk);
            t_in_ready = false;
            if (t_deferred) { t_deferred = false; on_enqueue_locked(); }
            soft_ready(g_kqs[kqfd], out, max);
        }
        from_ipc = !out.empty();   // out is empty at the top of every pass
        // Guest-visible host events (never blocks), then wait on W if there is nothing yet.
        // Fetch exactly the room left: a host event fetched but not handed to the guest is lost for
        // good when its knote is EV_CLEAR or EV_DISPATCH (libdispatch read/write sources are
        // EV_DISPATCH and its manager waits with nevents = 1; a dropped read event left lockdownd
        // never reading a client request, and SpringBoard/DataMigrator blocked in select forever).
        // Only our kReadyIdent (or a stale knote) can take a slot without giving the guest an
        // event; then fetch once more for that slot. A level-triggered event the first fetch
        // already returned comes back: skip it. An EV_CLEAR one that fired again: merge it.
        struct timespec zero = {0, 0};
        struct Seen { uintptr_t ident; int16_t filter; size_t idx; };
        std::vector<Seen> seen;
        ate_ready = false;
        for (int pass = 0; pass < 2 && out.size() < max; pass++) {
        std::vector<struct kevent> hev(max - out.size());
        int n = hostio::kevent(kqfd, nullptr, 0, hev.data(), (int)hev.size(), &zero);
        if (n < 0 && errno != EINTR) return Ret::fail(errno);
        bool internal = false;
        for (int i = 0; i < n; i++) {
            if (hev[i].filter == EVFILT_USER && (hev[i].ident == kWakeIdent || hev[i].ident == kReadyIdent)) { internal = ate_ready = true; continue; }
            if (pass > 0) {
                auto sit = std::find_if(seen.begin(), seen.end(), [&](const Seen& s) { return s.ident == hev[i].ident && s.filter == hev[i].filter; });
                if (sit != seen.end()) {
                    if (hev[i].flags & EV_CLEAR) {
                        GKevent& o = out[sit->idx];
                        o.fflags |= hev[i].fflags;
                        o.data = hev[i].filter == EVFILT_TIMER ? o.data + (int64_t)hev[i].data : (int64_t)hev[i].data;
                        o.flags |= (uint16_t)(hev[i].flags & (EV_EOF | EV_ERROR));
                    }
                    continue;
                }
            }
            uint64_t ident = (uint32_t)hev[i].ident;
            if (fd_filter(hev[i].filter)) {
                int g = -1;
                {
                    std::lock_guard<std::mutex> gl(g_mu);
                    auto& regs = g_kqs[kqfd].regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                    if (it != regs.end()) {
                        g = it->gfd;
                        if (hev[i].flags & EV_ONESHOT) regs.erase(it);   // the host dropped it
                    }
                }
                if (g < 0) {
                    // No guest fd owns this host knote any more (missed close path): never hand the
                    // guest a stale udata. Delete it so a level-triggered EOF stops waking us.
                    fprintf(stderr, "[kq] pid %d: dropping stale host knote fd %d filter %d udata 0x%x\n", t.pid, (int)hev[i].ident, hev[i].filter, (uint32_t)(uintptr_t)hev[i].udata);
                    struct kevent d;
                    EV_SET(&d, hev[i].ident, hev[i].filter, EV_DELETE, 0, 0, nullptr);
                    hostio::kevent(kqfd, &d, 1, nullptr, 0, nullptr);
                    internal = true;
                    continue;
                }
                ident = (uint32_t)g;
            }
            GKevent e{ident, hev[i].filter, (uint16_t)(hev[i].flags & ~EV_RECEIPT), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata};
            seen.push_back({hev[i].ident, hev[i].filter, out.size()});
            out.push_back(e);
        }
        if (!internal || n < (int)hev.size()) break;   // drained, or every slot went to the guest
        }
        // kReadyIdent was consumed with nothing to show: a message may have been queued after
        // mach_ready ran (its trigger is now gone). Look again instead of blocking on W.
        if (out.empty() && ate_ready && !t.exiting && !k.thread().kicked) continue;
        struct timespec* tp = &zero;
        if (out.empty() && !t.exiting && !k.thread().kicked) {
            if (has_timeout) {
                struct timeval now;
                gettimeofday(&now, nullptr);
                int64_t el = ((int64_t)now.tv_sec - start.tv_sec) * 1000000000 + ((int64_t)now.tv_usec - start.tv_usec) * 1000;
                int64_t left = limit_ns - el;
                if (left < 0) left = 0;
                deadline_ts = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
                tp = &deadline_ts;
            } else {
                tp = nullptr;
            }
            int w;
            {
                std::lock_guard<std::mutex> g(g_mu);
                w = g_kqs[kqfd].w;
            }
            struct kevent wev[4];
            hostio::kevent(w, nullptr, 0, wev, 4, tp);
        }
        if (!out.empty() || t.exiting) break;
        if (k.thread().kicked) return Ret::fail(EINTR);
        if (has_timeout && tp && tp->tv_sec == 0 && tp->tv_nsec == 0) break;
    }
    {
        // G readable exactly when Mach or soft events are left (max reached). When the last pass
        // filled the list from Mach/soft knotes without fetching kReadyIdent from G (the list was
        // full first), the trigger that announced them is stale: drop it, then set it again if
        // anything is still pending. Both locks are held, so a post (kq_post_proc/signal,
        // on_enqueue) is either seen here or triggers after.
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        Kq& q = g_kqs[kqfd];
        if (from_ipc && !ate_ready) reset_ready(kqfd);
        bool more = mach_any(q);
        for (auto& kn : q.soft) more |= kn.enabled && kn.pending;
        if (more) trigger(kqfd, kReadyIdent);
    }
    for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
    if (k.trace) {
        fprintf(stderr, "[kq] kevent(%d) -> %zu events", kqfd, out.size());
        for (auto& e : out) fprintf(stderr, " {ident 0x%llx filter %d flags 0x%x fflags 0x%x data %lld}", (unsigned long long)e.ident, e.filter, e.flags, e.fflags, (long long)e.data);
        fprintf(stderr, "\n");
    }
    return Ret::ok((int64_t)out.size());
}

Ret sys_kevent(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, false); }
Ret sys_kevent64(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, true); }

// ---- iOS 10-12 kevent_qos (72-byte struct kevent_qos_s) + implicit workqueue kqueue + dynamic workloops ----
constexpr uint32_t kKevFlagImmediate   = 0x000001;
constexpr uint32_t kKevFlagErrorEvents = 0x000002;
constexpr uint32_t kKevFlagStackEvents = 0x000004;
constexpr uint32_t kKevFlagStackData   = 0x000008;
constexpr uint32_t kKevFlagWorkq       = 0x000020;

// Dynamic workloop kqueues keyed by (Task*, workloop_id) -> host kqfd (under g_mu).
std::map<std::pair<Task*, uint64_t>, int> g_id_kqs;

bool kev_read_qos(Kernel& k, uint32_t addr, uint32_t i, GKevent& c) {
    uint8_t b[72];
    if (!k.mem().read(addr + 72 * i, b, 72)) return false;
    c = GKevent{};
    memcpy(&c.ident,  b + 0,  8);
    memcpy(&c.filter, b + 8,  2);
    memcpy(&c.flags,  b + 10, 2);
    memcpy(&c.qos,    b + 12, 4);
    memcpy(&c.udata,  b + 16, 8);
    memcpy(&c.fflags, b + 24, 4);
    memcpy(&c.xflags, b + 28, 4);
    memcpy(&c.data,   b + 32, 8);
    memcpy(&c.ext0,   b + 40, 8);
    memcpy(&c.ext1,   b + 48, 8);
    memcpy(&c.ext2,   b + 56, 8);
    memcpy(&c.ext3,   b + 64, 8);
    return true;
}

void kev_write_qos(Kernel& k, uint32_t addr, uint32_t i, bool stack_events, const GKevent& e) {
    uint8_t b[72] = {};
    memcpy(b + 0,  &e.ident,  8);
    memcpy(b + 8,  &e.filter, 2);
    memcpy(b + 10, &e.flags,  2);
    memcpy(b + 12, &e.qos,    4);
    memcpy(b + 16, &e.udata,  8);
    memcpy(b + 24, &e.fflags, 4);
    memcpy(b + 28, &e.xflags, 4);
    memcpy(b + 32, &e.data,   8);
    memcpy(b + 40, &e.ext0,   8);
    memcpy(b + 48, &e.ext1,   8);
    memcpy(b + 56, &e.ext2,   8);
    memcpy(b + 64, &e.ext3,   8);
    uint32_t dst = stack_events ? (addr - 72 * (i + 1)) : (addr + 72 * i);
    k.mem().write(dst, b, 72);
}

void on_port_dead(Task& t, uint32_t name) {
    nd_ring_log(t, "dead name=0x%x", name);
    {
        std::lock_guard<std::mutex> g(g_mu);
        for (auto& [fd, kq] : g_kqs) {
            if (kq.owner != &t) continue;
            for (auto& kn : kq.mach) {
                if (kn.name == name) {
                    kn.dead = true;
                    kn.enabled = false;
                    kn.in_flight = false;
                }
            }
        }
    }
    wq_cancel_kevent_locked(t, 0, kFiltMachPort, name, 0, false, true);
}

void arm_ipc_enqueue(Kernel& k) {
    static std::atomic<void*> armed{nullptr};
    if (armed.load() != &k.ipc) {
        std::lock_guard<std::mutex> g(g_mu);
        if (armed.load() != &k.ipc) {
            k.ipc.on_enqueue = on_enqueue;
            k.ipc.on_port_dead = on_port_dead;
            armed = &k.ipc;
        }
    }
}

int apply_qos_changes_locked_none(Kernel& k, int kqfd, uint32_t ch_addr, uint32_t nchanges,
                                  std::vector<GKevent>& out, uint32_t max, bool err_events, int32_t& fatal,
                                  uint64_t wlh_id = 0, bool submit = false) {
    auto make_err = [](const GKevent& c, int32_t err) {
        GKevent r = c;
        r.flags = (uint16_t)(c.flags | EV_ERROR);
        r.data = err;
        return r;
    };
    auto emit = [&](GKevent ev, int32_t err) {
#ifndef __APPLE__
        if (err && (ev.flags & EV_ERROR)) ev.data = linux_compat::linux_to_darwin_errno(err);
#endif
        if (out.size() < max) { out.push_back(ev); return true; }
        if (err) fatal = err;
        return err == 0 || submit;  // kernreturn changelist: no error channel, one ENOENT must not abort the rest
    };
    for (uint32_t i = 0; i < nchanges && (!fatal || submit); i++) {
        GKevent c;
        if (!kev_read_qos(k, ch_addr, i, c)) { fatal = EFAULT; return -1; }
        if (k.trace) {
            fprintf(stderr, "[kq-qos] pid %d t%llu change ident 0x%llx filter %d flags 0x%x qos 0x%x fflags 0x%x udata 0x%llx data 0x%llx ext=[0x%llx,0x%llx,0x%llx,0x%llx]\n",
                    k.task().pid, (unsigned long long)k.thread().tid, (unsigned long long)c.ident, c.filter, c.flags, c.qos, c.fflags, (unsigned long long)c.udata, (long long)c.data,
                    (unsigned long long)c.ext0, (unsigned long long)c.ext1, (unsigned long long)c.ext2, (unsigned long long)c.ext3);
            if (c.filter == kEVFILT_WORKLOOP && wlh_id) {
                uint64_t q[12] = {};
                k.mem().read((uint32_t)wlh_id, q, sizeof(q));
                fprintf(stderr, "[kq-wl]  wlh=0x%llx q[0..11]: %llx %llx %llx %llx | %llx %llx %llx %llx | %llx %llx %llx %llx\n",
                        (unsigned long long)wlh_id,
                        (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3],
                        (unsigned long long)q[4], (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7],
                        (unsigned long long)q[8], (unsigned long long)q[9], (unsigned long long)q[10], (unsigned long long)q[11]);
            }
        }
        if (c.filter == kFiltMachPort) {
            int32_t err = 0;
            const bool udata_spec = (c.flags & 0x0100u) != 0;
            const bool vanish_ok = (c.flags & 0x0300u) != 0;
            bool port_gone = false;
            int nd_en = -1, nd_kfd = kqfd;
            if (c.flags & EV_DELETE) {
                std::lock_guard<std::mutex> ilk(k.ipc.mu);
                port_gone = (k.task().space.find((uint32_t)c.ident) == nullptr);
            }
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto kit = g_kqs.find(kqfd);
                if (kit == g_kqs.end()) return -1;
                auto& v = kit->second.mach;
                auto it = std::find_if(v.begin(), v.end(), [&](const MachKnote& n) {
                    return n.name == c.ident && (!udata_spec || n.udata == c.udata);
                });
                if (c.flags & EV_DELETE) {
                    if (it != v.end()) {
                        v.erase(it);
                    } else {
                        bool found_other = false;
                        for (auto& [ofd, okq] : g_kqs) {
                            if (okq.owner != &k.task()) continue;
                            auto& ov = okq.mach;
                            auto oit = std::find_if(ov.begin(), ov.end(), [&](const MachKnote& n) {
                                return n.name == c.ident && (!udata_spec || n.udata == c.udata);
                            });
                            if (oit != ov.end()) { ov.erase(oit); found_other = true; break; }
                        }
                        if (!found_other && !vanish_ok && !port_gone && !(c.flags & EV_ADD)) err = ENOENT;
                    }
                } else {
                    // Pure EV_ENABLE/EV_DISABLE routed to a kqueue that does not hold the
                    // knote (wlh routing is our guess): find it in the owner's other
                    // kqueues, mirroring the EV_DELETE fallback above. Otherwise an
                    // EV_DISPATCH knote stays disabled forever and its port goes deaf
                    // (backboardd watchdog q=2698, notifyd q=35).
                    MachKnote* kn = (it != v.end()) ? &*it : nullptr;
                    int kn_fd = kqfd;
                    if (!kn && !(c.flags & EV_ADD)) {
                        for (auto& [ofd, okq] : g_kqs) {
                            if (ofd == kqfd || okq.owner != &k.task()) continue;
                            for (auto& n : okq.mach)
                                if (n.name == c.ident && (!udata_spec || n.udata == c.udata)) { kn = &n; kn_fd = ofd; break; }
                            if (kn) break;
                        }
                        if (kn) {
                            static std::atomic<int> xkq_log{0};
                            if (xkq_log.fetch_add(1) < 32)
                                fprintf(stderr, "[kq-enable-xkq] pid %d %s ident 0x%llx flags 0x%x routed fd=%d wlh=0x%llx\n",
                                        k.task().pid, k.task().exe.c_str(), (unsigned long long)c.ident, c.flags, kqfd,
                                        (unsigned long long)wlh_id);
                        }
                    }
                    if (!kn) {
                        if (!(c.flags & EV_ADD)) err = ENOENT;
                        else { v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true}); kn = &v.back(); }
                    } else if (kn->dead && !(c.flags & EV_ADD)) {
                        err = ENOENT;
                    }
                    if (!err) {
                        kn->dead = false;
                        // XNU: a bare EV_ENABLE/EV_DISABLE keeps the registered
                        // attributes; only EV_ADD (re)defines direct/fflags/ext/flags.
                        // Overwriting on enable zeroed direct/fflags (libdispatch
                        // sends enable-only changes) and deafened workloop ports.
                        if (c.flags & EV_ADD) {
                            kn->udata = c.udata;
                            kn->qos = c.qos;
                            kn->direct = (c.fflags & kMachRcvMsg) != 0;
                            kn->fflags = c.fflags;
                            kn->ext0 = c.ext0;
                            kn->ext1 = c.ext1;
                            kn->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | 0x0100u);
                        }
                        bool was_dispatch_disabled = kn->dispatch_disabled;
                        if (c.flags & (EV_DISABLE | EV_ENABLE | EV_ADD | EV_DELETE)) kn->dispatch_disabled = false;
                        if (c.flags & EV_DISABLE) kn->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) {
                            kn->enabled = !(c.flags & EV_DISABLE); kn->in_flight = false;
                            // Wake watcher only when re-enabling a knote the
                            // kernel dispatch-disabled, or cross-kqueue:
                            // unconditional trigger storms the watcher.
                            if (kn->enabled && (was_dispatch_disabled || kn_fd != kqfd)) trigger(kn_fd, kReadyIdent);
                        }
                        nd_en = kn ? (int)kn->enabled : -1; nd_kfd = kn_fd;
                    }
                }
            }
            nd_ring_log(k.task(), "chg t%llu sub=%d fd=%d kfd=%d wlh=0x%llx name=0x%llx fl=0x%x ffl=0x%x en=%d err=%d",
                        (unsigned long long)k.thread().tid, (int)submit, kqfd, nd_kfd,
                        (unsigned long long)wlh_id, (unsigned long long)c.ident, c.flags, c.fflags, nd_en, err);
            if (submit && (c.flags & EV_ENABLE) &&
                (k.task().exe.find("notifyd") != std::string::npos ||
                 k.task().exe.find("backboardd") != std::string::npos ||
                 k.task().exe.find("containermanagerd") != std::string::npos)) {
                static std::atomic<int> en_log{0};
                if (en_log.fetch_add(1) < 48)
                    fprintf(stderr, "[kq-enable] pid %d %s ident 0x%llx flags 0x%x udata 0x%llx err %d routed fd=%d wlh=0x%llx\n",
                            k.task().pid, k.task().exe.c_str(), (unsigned long long)c.ident, c.flags,
                            (unsigned long long)c.udata, err, kqfd, (unsigned long long)wlh_id);
            }
            if (c.flags & EV_DELETE) wq_cancel_kevent(k, k.task(), wlh_id, c.filter, c.ident, c.udata, udata_spec);
            if ((err || (c.flags & EV_RECEIPT)) && (!err_events || err)) {
                if (!emit(make_err(c, err), err)) break;
            } else if ((c.flags & EV_RECEIPT) && !err_events) {
                if (!emit(make_err(c, 0), 0)) break;
            }
            continue;
        }
        if (c.filter == kEVFILT_WORKLOOP) {
            int32_t err = 0;
            // XNU EVFILT_WORKLOOP debounce check: ext[1]=addr, ext[2]=mask, ext[3]=expected value.
            bool stale = false;
            bool wl_sync_woken = false;
            uint64_t cur_state = 0;
            if (c.ext1 != 0) {
                if (!k.mem().read((uint32_t)c.ext1, &cur_state, 8)) {
                    err = EFAULT;
                } else if (c.ext2 != 0 && (cur_state & c.ext2) != (c.ext3 & c.ext2)) {
                    stale = true;
                }
            }
            if (k.task().exe.find("/fud") != std::string::npos) {
                static std::atomic<int> fudwl_all_log{0};
                if (fudwl_all_log.fetch_add(1) < 120)
                    fprintf(stderr, "[fudwl] all t%llu fd=%d wlh=0x%llx id=0x%llx fl=0x%x ffl=0x%x stale=%d cur=0x%llx ext1=0x%llx ext2=0x%llx ext3=0x%llx\n",
                            (unsigned long long)k.thread().tid, kqfd, (unsigned long long)wlh_id,
                            (unsigned long long)c.ident, c.flags, c.fflags, (int)stale,
                            (unsigned long long)cur_state, (unsigned long long)c.ext1,
                            (unsigned long long)c.ext2, (unsigned long long)c.ext3);
            }
            static const bool trace_ld = getenv("IOSUSER_TRACE_LD") != nullptr;
            if (trace_ld && k.task().exe.find("lockdownd") != std::string::npos) {
                fprintf(stderr, "[ld-wl] tid %llu wlh=0x%llx ident=0x%llx fl=0x%x ffl=0x%x ext1=0x%llx cur=0x%llx exp=0x%llx mask=0x%llx stale=%d\n",
                        (unsigned long long)k.thread().tid, (unsigned long long)wlh_id, (unsigned long long)c.ident,
                        c.flags, c.fflags, (unsigned long long)c.ext1, (unsigned long long)cur_state,
                        (unsigned long long)c.ext3, (unsigned long long)c.ext2, (int)stale);
            }
            if (!err && (c.fflags & kNOTE_WL_SYNC_WAKE)) {
                auto key = std::make_tuple(&k.task(), k.task().pid, wlh_id, c.ident);
                if (c.flags & EV_DELETE) {
                    std::lock_guard<std::mutex> slk(g_wl_sync_mu);
                    // wlh_id in the key depends on the syscall path
                    // (kevent_qos=0, kevent_id=id, submit=cur_wlh): a wake
                    // routed differently than the wait must still land.
                    // ident (dsc_waiter) is unique per task.
                    bool woke_any = false;
                    for (auto it = g_wl_sync.begin(); it != g_wl_sync.end();) {
                        auto& [kt, kpid, kwlh, kident] = it->first;
                        if (kt == &k.task() && kpid == k.task().pid && kident == c.ident) {
                            it->second->woken = true;
                            it->second->deleted = true;
                            it->second->cv.notify_all();
                            it = g_wl_sync.erase(it);
                            woke_any = true;
                        } else ++it;
                    }
                    if (!woke_any && (c.fflags & kNOTE_WL_END_OWNERSHIP)) {
                        // Wake before any waiter registered: latch it, or
                        // the later SYNC_WAIT blocks forever with dq_state
                        // owner stuck on the old tid.
                        auto& kn = g_wl_sync[key];
                        if (!kn) kn = std::make_shared<WlSyncKnote>();
                        kn->woken = true;
                    } else if (!woke_any && !(c.fflags & kNOTE_WL_END_OWNERSHIP)) {
                        // Unregistered SYNC_WAKE delete: libdispatch creates a
                        // pre-woken knote on ENOENT. END_OWNERSHIP cleanup
                        // (fflags 0x28) must return 0 or libdispatch brks.
                        err = ENOENT;
                    }
                } else if (stale && !(c.fflags & kNOTE_WL_END_OWNERSHIP) &&
                           !(c.fflags & kNOTE_WL_IGNORE_ESTALE)) {
                    err = ESTALE;
                } else {
                    std::lock_guard<std::mutex> slk(g_wl_sync_mu);
                    bool woke_any = false;
                    for (auto& [kk, kn] : g_wl_sync) {
                        auto& [kt, kpid, kwlh, kident] = kk;
                        if (kt == &k.task() && kpid == k.task().pid && kident == c.ident) {
                            kn->woken = true; kn->cv.notify_all(); woke_any = true;
                        }
                    }
                    if (!woke_any) {
                        auto& kn = g_wl_sync[key];
                        if (!kn) kn = std::make_shared<WlSyncKnote>();
                        kn->woken = true;
                        kn->cv.notify_all();
                    }
                }
            } else if (!err && (c.fflags & kNOTE_WL_SYNC_WAIT)) {
                auto key = std::make_tuple(&k.task(), k.task().pid, wlh_id, c.ident);
                if (c.flags & EV_DELETE) {
                    std::lock_guard<std::mutex> slk(g_wl_sync_mu);
                    auto it = g_wl_sync.find(key);
                    if (it != g_wl_sync.end()) {
                        it->second->deleted = true;
                        it->second->cv.notify_all();
                        g_wl_sync.erase(it);
                    } else {
                        err = ENOENT;
                    }
                } else {
                    auto stale_now = [&](uint64_t& cur) {
                        return c.ext1 != 0 && c.ext2 != 0 &&
                               k.mem().read((uint32_t)c.ext1, &cur, 8) &&
                               (cur & c.ext2) != (c.ext3 & c.ext2);
                    };
                    std::unique_lock<std::mutex> slk(g_wl_sync_mu);
                    auto it = g_wl_sync.find(key);
                    if (it != g_wl_sync.end() && it->second->woken) {
                        wl_sync_woken = true;
                        // Consume the wakeup: leaving woken latched lets a
                        // later SYNC_WAIT for this ident return immediately
                        // while another thread owns the workloop.
                        it->second->woken = false;
                        if (it->second->waiting == 0) g_wl_sync.erase(it);
                    } else {
                        uint64_t cur = cur_state;
                        bool moved = stale || stale_now(cur);
                        if (moved && !(c.fflags & kNOTE_WL_IGNORE_ESTALE)) {
                            stale = true;
                            cur_state = cur;
                            err = ESTALE;
                        } else {
                            auto kn = (it != g_wl_sync.end()) ? it->second
                                      : (g_wl_sync[key] = std::make_shared<WlSyncKnote>());
                            kn->waiting++;
                            static const bool dbg_stuck = getenv("IOSUSER_DEBUG_STUCK") != nullptr;
                            int waits = 0;
                            while (!kn->woken && !kn->deleted && !k.task().exiting && !k.thread().kicked) {
                                kn->cv.wait_for(slk, std::chrono::milliseconds(50));
                                uint64_t fresh = 0;
                                if (!kn->woken && !kn->deleted &&
                                    !(c.fflags & kNOTE_WL_IGNORE_ESTALE) && stale_now(fresh)) {
                                    stale = true;
                                    cur_state = fresh;
                                    err = ESTALE;
                                    break;
                                }
                                if (dbg_stuck && ++waits == 60 && !kn->woken) {
                                    uint64_t dqs = 0;
                                    if (wlh_id >= 0x100400000ull && wlh_id < 0x180000000ull)
                                        k.mem().read((uint32_t)(wlh_id + 0x38), &dqs, 8);
                                    fprintf(stderr, "[wlsync-stuck] pid %d %s tid %llu wlh 0x%llx ident 0x%llx dqs=0x%llx\n",
                                            k.task().pid, k.task().exe.c_str(), (unsigned long long)k.thread().tid,
                                            (unsigned long long)wlh_id, (unsigned long long)c.ident, (unsigned long long)dqs);
                                }
                            }
                            kn->waiting--;
                            if (!err && kn->woken) {
                                wl_sync_woken = true;
                                kn->woken = false;
                                if (kn->waiting == 0) {
                                    auto eit = g_wl_sync.find(key);
                                    if (eit != g_wl_sync.end() && eit->second == kn) g_wl_sync.erase(eit);
                                }
                            }
                            if (err == ESTALE && kn->waiting == 0 && !kn->woken) {
                                auto eit = g_wl_sync.find(key);
                                if (eit != g_wl_sync.end() && eit->second == kn) g_wl_sync.erase(eit);
                            }
                        }
                    }
                }
            } else if (!err) {
                bool wake_wl = false, cancel_wl = false;
                // Serialize the whole thread-request decision under ipc.mu -> g_mu
                // (the established lock order; wq_kq_loop and on_enqueue take the
                // same order). The debounce check above read dq_state unlocked:
                // a leaving servicer could decide EV_DELETE is not stale, then a
                // concurrent registration (wake=1) landed, then the delete erased
                // that fresh request and cancelled its batch -- orphaning an
                // ENQUEUED unowned workloop (notifyd en=0, runs #297/#298).
                // Re-read dq_state and recompute stale inside the lock so
                // register / delete / pick / cancel are atomic w.r.t. each other.
                std::lock_guard<std::mutex> ilk(k.ipc.mu);
                std::lock_guard<std::mutex> g(g_mu);
                if (c.ext1 != 0 && k.mem().read((uint32_t)c.ext1, &cur_state, 8))
                    stale = c.ext2 != 0 && (cur_state & c.ext2) != (c.ext3 & c.ext2);
                if (stale) {
                    if ((c.flags & EV_DELETE) && (c.fflags & kNOTE_WL_THREAD_REQUEST)) {
                        // Keep the thread request whatever dq_state is now:
                        // ESTALE is invisible on the workloop-return path
                        // (max=0), so guest will not re-register; dropping
                        // it orphans the workloop. pending stays false;
                        // level rescue delivers at INNER|ENQUEUED unowned.
                        // Leaving workloop saw stale state AND work is still enqueued (DQ_ENQUEUED, any role) with no lock owner: re-arm.
                        auto kit = g_kqs.find(kqfd);
                        if (kit != g_kqs.end()) {
                            auto& v = kit->second.soft;
                            auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
                            if (it == v.end()) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                            it->flags = (c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH)) | EV_CLEAR;
                            it->fflags = c.fflags | kNOTE_WL_THREAD_REQUEST;
                            it->udata = c.udata;
                            it->qos = c.qos;
                            it->ext1 = c.ext1; it->ext2 = c.ext2; it->ext3 = c.ext3;
                            it->enabled = true;
                            it->pending = (cur_state & 0x0000006000000001ull) == 0x0000002000000001ull &&
                                          ((uint32_t)cur_state & ~3u) == 0;
                            it->pend_fflags = it->fflags;
                            it->data = c.data;
                            wake_wl = it->pending;
                        }
                    }
                    // Stale EV_DELETE: dq_state moved (new work / ownership). XNU
                    // rejects the delete and leaves any pending EVFILT_WORKLOOP
                    // request intact; cancelling it orphans the enqueued work
                    // (EV_DISPATCH mach knote stuck en=0, servicers=0).
                    if (!(c.fflags & kNOTE_WL_IGNORE_ESTALE)) err = ESTALE;
                } else {
                    auto kit = g_kqs.find(kqfd);
                    if (kit == g_kqs.end()) return -1;
                    auto& v = kit->second.soft;
                    auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
                    if (c.flags & EV_DELETE) {
                        if (it != v.end()) v.erase(it);
                        else if (!(c.flags & EV_ADD)) err = ENOENT;
                        if (c.fflags & kNOTE_WL_THREAD_REQUEST) cancel_wl = true;
                    } else {
                        if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                        if (it != v.end()) {
                            // Bare EV_ENABLE/DISABLE/UPDATE_QOS keeps the
                            // registered attributes (mach side already does);
                            // overwriting zeroed THREAD_REQUEST/ext and the
                            // level rescue could never fire again.
                            if (c.flags & EV_ADD) {
                                it->flags = (c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH)) | EV_CLEAR;
                                it->fflags = c.fflags;
                                it->udata = c.udata;
                                it->qos = c.qos;
                                it->ext1 = c.ext1; it->ext2 = c.ext2; it->ext3 = c.ext3;
                            }
                            if (c.flags & EV_DISABLE) it->enabled = false;
                            if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                            if (it->enabled && (it->fflags & kNOTE_WL_THREAD_REQUEST)) {
                                it->pending = true;
                                it->pend_fflags = it->fflags;
                                it->data = c.data;
                                wake_wl = true;
                            }
                        } else err = ENOENT;
                    }
                }
                if (k.task().exe.find("/fud") != std::string::npos) {
                    static std::atomic<int> fudwl_log{0};
                    if (fudwl_log.fetch_add(1) < 80)
                        fprintf(stderr, "[fudwl] chg t%llu fd=%d wlh=0x%llx id=0x%llx fl=0x%x ffl=0x%x stale=%d err=%d wake=%d cancel=%d cur=0x%llx ext1=0x%llx ext2=0x%llx ext3=0x%llx\n",
                                (unsigned long long)k.thread().tid, kqfd, (unsigned long long)wlh_id,
                                (unsigned long long)c.ident, c.flags, c.fflags, (int)stale, err,
                                (int)wake_wl, (int)cancel_wl, (unsigned long long)cur_state,
                                (unsigned long long)c.ext1, (unsigned long long)c.ext2, (unsigned long long)c.ext3);
                }
                nd_ring_log(k.task(), "wlchg t%llu sub=%d fd=%d wlh=0x%llx id=0x%llx fl=0x%x ffl=0x%x stale=%d err=%d wake=%d cancel=%d cur=0x%llx ext1=0x%llx ext2=0x%llx",
                            (unsigned long long)k.thread().tid, (int)submit, kqfd,
                            (unsigned long long)wlh_id, (unsigned long long)c.ident, c.flags, c.fflags,
                            (int)stale, err, (int)wake_wl, (int)cancel_wl,
                            (unsigned long long)cur_state, (unsigned long long)c.ext1,
                            (unsigned long long)c.ext2);
                if (cancel_wl && wlh_id) wq_cancel_workloop_events_locked(k.task(), wlh_id);
                if (wake_wl) wake_one(kqfd);
            }
            if ((c.fflags & kNOTE_WL_SYNC_WAIT) && !(c.flags & EV_DELETE)) {
                // Diagnostic: a thread spinning in SYNC_WAIT (ESTALE/EINTR
                // retry or immediate return) logs its exact inputs/result
                // on calls 500-502, capped globally.
                thread_local uint64_t tl_sync_cnt = 0;
                uint64_t n = ++tl_sync_cnt;
                if (n >= 500 && n <= 502) {
                    static std::atomic<int> wlspin_log{0};
                    if (wlspin_log.fetch_add(1) < 16) {
                        uint64_t cur = cur_state;
                        if (c.ext1) k.mem().read((uint32_t)c.ext1, &cur, 8);
                        fprintf(stderr, "[wlsync-spin] pid %d %s t%llu wlh=0x%llx ident=0x%llx fl=0x%x ffl=0x%x ext1=0x%llx ext2=0x%llx ext3=0x%llx cur=0x%llx stale=%d woken=%d err=%d\n",
                                k.task().pid, k.task().exe.c_str(), (unsigned long long)k.thread().tid,
                                (unsigned long long)wlh_id, (unsigned long long)c.ident, c.flags, c.fflags,
                                (unsigned long long)c.ext1, (unsigned long long)c.ext2, (unsigned long long)c.ext3,
                                (unsigned long long)cur, (int)stale, (int)wl_sync_woken, err);
                    }
                }
            }
            if ((err || (c.flags & EV_RECEIPT)) && (!err_events || err)) {
                GKevent ev = make_err(c, err);
                if (err == ESTALE && c.ext1) ev.ext3 = cur_state;
                if (!emit(ev, err)) break;
            }
            continue;
        }
        if (c.filter == EVFILT_PROC || c.filter == EVFILT_SIGNAL || c.filter == kEVFILT_VM) {
            int32_t err = 0;
            const bool udata_spec = (c.flags & 0x0100u) != 0;
            if (c.filter == EVFILT_PROC && (c.flags & EV_ADD)) {
                std::lock_guard<std::mutex> g(k.ipc.mu);
                Task* t = k.find_task((int)(uint32_t)c.ident);
                if (!t || t->zombie) err = ESRCH;
            }
            if (!err) {
                std::lock_guard<std::mutex> g(g_mu);
                auto kit = g_kqs.find(kqfd);
                if (kit == g_kqs.end()) return -1;
                auto& v = kit->second.soft;
                auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) {
                    return n.filter == c.filter && n.ident == c.ident && (!udata_spec || n.udata == c.udata);
                });
                if (c.flags & EV_DELETE) {
                    if (it != v.end()) {
                        v.erase(it);
                    } else {
                        bool found_other = false;
                        for (auto& [ofd, okq] : g_kqs) {
                            if (okq.owner != &k.task()) continue;
                            auto& ov = okq.soft;
                            auto oit = std::find_if(ov.begin(), ov.end(), [&](const SoftKnote& n) {
                                return n.filter == c.filter && n.ident == c.ident && (!udata_spec || n.udata == c.udata);
                            });
                            if (oit != ov.end()) { ov.erase(oit); found_other = true; break; }
                        }
                        if (!found_other && !(c.flags & 0x0300u) && c.filter != EVFILT_PROC) err = ENOENT;
                    }
                } else {
                    if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                    if (it != v.end()) {
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | 0x0100u);
                        if (c.filter == kEVFILT_VM) it->flags |= EV_CLEAR;
                        it->fflags = c.fflags;
                        it->udata = c.udata;
                        it->qos = c.qos;
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    } else err = ENOENT;
                }
            }
            if (c.flags & EV_DELETE) wq_cancel_kevent(k, k.task(), wlh_id, c.filter, c.ident, c.udata, udata_spec);
            if ((err || (c.flags & EV_RECEIPT)) && (!err_events || err)) {
                if (!emit(make_err(c, err), err)) break;
            }
            continue;
        }
        uintptr_t ident = (uintptr_t)c.ident;
        if (fd_filter(c.filter)) {
            int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
            if (h < 0) {
                // XNU EV_UDATA_SPECIFIC (0x100) keeps vanished knotes alive across close() so EV_DELETE returns 0.
                int32_t e = ((c.flags & EV_DELETE) && (c.flags & 0x0300u)) ? 0 : ((c.flags & EV_DELETE) ? ENOENT : EBADF);
                if (e == EBADF) {
                    FileRef f = (c.ident >> 32) ? nullptr : k.task().fds.get((int)(uint32_t)c.ident);
                    fprintf(stderr, "[kq-qos] pid %d t%llu EBADF on filter %d ident 0x%llx flags 0x%x (f=%s fd=%d path=%s)\n",
                            k.task().pid, (unsigned long long)k.thread().tid, c.filter, (unsigned long long)c.ident, c.flags,
                            f ? "yes" : "no", f ? f->fd : -1, f ? f->gpath.c_str() : "");
                }
                if (c.flags & EV_DELETE) wq_cancel_kevent(k, k.task(), wlh_id, c.filter, c.ident, c.udata, (c.flags & 0x0100u) != 0);
                if ((e || (c.flags & EV_RECEIPT)) && (!err_events || e)) {
                    if (!emit(make_err(c, e), e)) break;
                }
                continue;
            }
            ident = (uintptr_t)h;
        }
        uint32_t hfflags = c.fflags;
        int64_t hdata = c.data;
        uint16_t hflags = c.flags;
#ifndef __APPLE__
        // Translate iOS 12 NOTE_MACHTIME (0x100, 24 MHz ticks) -> NOTE_NSECONDS (4) on Linux.
        if (c.filter == EVFILT_TIMER) {
            if (hfflags & 0x100u) {
                hdata = (int64_t)((__uint128_t)(uint64_t)hdata * 125 / 3);
                hfflags = (hfflags & ~0x100u) | NOTE_NSECONDS;
            }
            hfflags &= (NOTE_SECONDS | NOTE_USECONDS | NOTE_NSECONDS | NOTE_ABSOLUTE);
        }
        hflags &= (uint16_t)~0x0300u;   // strip EV_UDATA_SPECIFIC / EV_VANISHED on Linux
#endif
        struct kevent hc;
        EV_SET(&hc, ident, c.filter, (uint16_t)(hflags | EV_RECEIPT), hfflags, (intptr_t)hdata, (void*)(uintptr_t)c.udata);
        struct kevent res{};
        struct timespec zero = {0, 0};
        int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
        int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
        if (err == ENOENT && (c.flags & EV_DELETE) && (c.flags & 0x0300u)) err = 0;
        if (!err) {
            std::lock_guard<std::mutex> g(g_mu);
            auto kit = g_kqs.find(kqfd);
            if (kit != g_kqs.end()) {
                if (c.flags & EV_DELETE) {
                    kit->second.qos_map.erase({c.filter, c.ident});
                    kit->second.xflags_map.erase({c.filter, c.ident});
                } else {
                    kit->second.qos_map[{c.filter, c.ident}] = c.qos;
                    kit->second.xflags_map[{c.filter, c.ident}] = (uint16_t)(c.flags & 0x0100u);
                }
                if (fd_filter(c.filter)) {
                    auto& regs = kit->second.regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
                    if (c.flags & EV_DELETE) { if (it != regs.end()) regs.erase(it); }
                    else {
                        if (it == regs.end() && (c.flags & EV_ADD)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                        if (it != regs.end()) {
                            it->hfd = (int)ident;
                            it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | 0x0100u);
                            it->fflags = c.fflags;
                            it->data = c.data;
                            it->udata = c.udata;
                            it->qos = c.qos;
                            if (c.flags & EV_DISABLE) it->enabled = false;
                            else if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = true;
                        }
                    }
                }
            }
        }
        if (c.flags & EV_DELETE) {
            wq_cancel_kevent(k, k.task(), wlh_id, c.filter, c.ident, c.udata, (c.flags & 0x0100u) != 0);
        }
        if ((err || (c.flags & EV_RECEIPT)) && (!err_events || err)) {
            if (!emit(make_err(c, err), err)) break;
        }
    }
    if (nchanges) {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        auto kit = g_kqs.find(kqfd);
        if (kit != g_kqs.end() && mach_any(kit->second)) trigger(kqfd, kReadyIdent);
    }
    return 0;
}

void wq_kq_loop(Kernel* k, Task* t, int wq_kqfd, int w) {
    struct timespec zero = {0, 0};
    struct timespec poll_ts = {0, 50000000};   // 50 ms
    while (!t->exiting && !t->wq_kq_stop) {
        t->wq_kq_beats.fetch_add(1, std::memory_order_relaxed);
        t->wq_kq_beat_ms.store((uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
        if (!t->wqthread) {
            struct kevent wev[8];
            hostio::kevent(w, nullptr, 0, wev, 8, &poll_ts);
            continue;
        }
        // Gather all kqueues watched by this task's workq watcher: {0 -> wq_kqfd} plus any dynamic workloop kqueues.
        std::vector<std::pair<uint64_t, int>> targets;
        targets.push_back({0ull, wq_kqfd});
        {
            std::lock_guard<std::mutex> g(g_mu);
            for (const auto& kv : g_id_kqs)
                if (kv.first.first == t) targets.push_back({kv.first.second, kv.second});
        }

        bool any_dispatched = false;
        bool any_ate_ready = false;
        for (const auto& [wlh_id, kqfd] : targets) {
            std::vector<Task::WqKevEvent> batch;
            bool from_ipc = false, ate_ready = false;
            {
                std::unique_lock<std::mutex> lk(k->ipc.mu);
                std::lock_guard<std::mutex> g(g_mu);
                auto kit = g_kqs.find(kqfd);
                if (kit == g_kqs.end()) continue;
                Kq& kq = kit->second;
                size_t nkn = kq.mach.size();
                size_t scan0 = nkn ? t->wq_kq_scan_off % nkn : 0;
                for (size_t ki = 0; ki < nkn; ki++) {
                    auto& kn = kq.mach[(scan0 + ki) % nkn];
                    if (kn.dead || !kn.enabled || kn.in_flight || batch.size() >= 16) continue;
                    ipc::Entry* e = t->space.find(kn.name);
                    if (!e) continue;
                    ipc::Port* ready = nullptr;
                    if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
                    else if (e->type & ipc::TYPE_PORT_SET)
                        for (ipc::Port* p : e->pset->members)
                            if (!p->queue.empty()) { ready = p; break; }
                    if (!ready) continue;
                    auto rn = t->space.rev.find(ready);
                    uint32_t rname = rn != t->space.rev.end() ? rn->second : kn.name;
                    Task::WqKevEvent ev{};
                    ev.ident = kn.name;
                    ev.filter = kFiltMachPort;
                    ev.flags = kn.flags;
                    ev.qos = kn.qos;
                    ev.udata = kn.udata;
                    ev.fflags = kn.fflags;
                    ev.data = (int64_t)(uint32_t)rname;
                    ev.ext[0] = kn.ext0;
                    ev.ext[1] = kn.ext1;
                    ev.direct_mach = kn.direct;
                    ev.mach_rname = rname;
                    if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) { kn.enabled = false; if ((kn.flags & EV_DISPATCH) && !(kn.flags & EV_ONESHOT)) kn.dispatch_disabled = true; }
                    else if (kn.direct) kn.in_flight = true;
                    nd_ring_log(*t, "pick fd=%d wlh=0x%llx name=0x%x fl=0x%x q=%zu id=%d sz=%zu",
                                kqfd, (unsigned long long)wlh_id, kn.name, kn.flags,
                                ready->queue.size(), ready->queue.front()->id,
                                ready->queue.front()->data.size());
                    batch.push_back(ev);
                    if (batch.size() >= 16) t->wq_kq_scan_off = (scan0 + ki + 1) % (nkn ? nkn : 1);
                }
                for (auto& kn : kq.soft) {
                    if (!kn.enabled || batch.size() >= 16) continue;
                    if (!kn.pending) {
                        // EVFILT_WORKLOOP is level-triggered in XNU: the knote
                        // stays ready while dq_state is ENQUEUED with no lock
                        // owner. Our pending flag is edge-triggered, so a
                        // consumed request whose servicer merged a mach message
                        // and returned nch=0 (relying on this thread request)
                        // orphaned the workloop (notifyd en=0, servicers=0).
                        if (kn.filter != kEVFILT_WORKLOOP || !(kn.fflags & kNOTE_WL_THREAD_REQUEST)) continue;
                        uint64_t dqs = 0;
                        // Level-triggered rescue: enqueued + unowned, any
                        // role. Role==INNER-only orphaned OUTER workloops
                        // (iOS 11 launchd/fud intermittent stall); ext-only
                        // spun because it also fires when idle/owned.
                        bool dq_ok = kn.ident >= 0x100400000ull && kn.ident < 0x180000000ull &&
                            t->mem && t->mem->read((uint32_t)(kn.ident + 0x38), &dqs, 8) &&
                            (dqs & 0x0000006000000001ull) == 0x0000002000000001ull &&
                            ((uint32_t)dqs & ~3u) == 0;
                        if (!dq_ok) {
                            if (t->exe.find("/fud") != std::string::npos) {
                                static std::atomic<int> fudrescue_log{0};
                                if (fudrescue_log.fetch_add(1) < 40) {
                                    uint64_t cur = 0;
                                    if (kn.ext1 && t->mem) t->mem->read((uint32_t)kn.ext1, &cur, 8);
                                    fprintf(stderr, "[fudwl] rescue-drop fd=%d wlh=0x%llx id=0x%llx dqs=0x%llx cur=0x%llx ext1=0x%llx ext2=0x%llx ext3=0x%llx en=%d ffl=0x%x\n",
                                            kqfd, (unsigned long long)wlh_id, (unsigned long long)kn.ident,
                                            (unsigned long long)dqs, (unsigned long long)cur,
                                            (unsigned long long)kn.ext1, (unsigned long long)kn.ext2,
                                            (unsigned long long)kn.ext3, (int)kn.enabled, kn.fflags);
                                }
                            }
                            continue;
                        }
                        kn.pending = true;
                        kn.pend_fflags = kn.fflags;
                        nd_ring_log(*t, "wlready fd=%d wlh=0x%llx dqs=0x%llx", kqfd,
                                    (unsigned long long)kn.ident, (unsigned long long)dqs);
                    }
                    Task::WqKevEvent ev{};
                    ev.ident = kn.ident;
                    ev.filter = kn.filter;
                    ev.flags = kn.flags;
                    if (kn.filter == EVFILT_PROC && (kn.pend_fflags & NOTE_EXIT)) ev.flags |= EV_EOF;
                    ev.qos = kn.qos;
                    ev.udata = kn.udata;
                    ev.fflags = kn.pend_fflags;
                    ev.data = kn.data;
                    ev.ext[1] = kn.ext1; ev.ext[2] = kn.ext2; ev.ext[3] = kn.ext3;
                    kn.pending = false; kn.pend_fflags = 0; kn.data = 0;
                    if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) kn.enabled = false;
                    batch.push_back(ev);
                }
                kq.soft.erase(std::remove_if(kq.soft.begin(), kq.soft.end(), [](const SoftKnote& n) { return (n.flags & EV_ONESHOT) && !n.enabled; }), kq.soft.end());
            }
            from_ipc = !batch.empty();
            if (batch.size() < 16) {
                struct kevent hev[16];
                int want = (int)(16 - batch.size());
                int n = hostio::kevent(kqfd, nullptr, 0, hev, want, &zero);
                for (int i = 0; i < n; i++) {
                    if (hev[i].filter == EVFILT_USER && (hev[i].ident == kWakeIdent || hev[i].ident == kReadyIdent)) { ate_ready = true; continue; }
                    uint64_t ident = (uint64_t)hev[i].ident;
                    uint32_t qos = 0;
                    uint16_t extra_fl = 0;
                    {
                        std::lock_guard<std::mutex> g(g_mu);
                        auto kit = g_kqs.find(kqfd);
                        if (kit == g_kqs.end()) break;
                        if (fd_filter(hev[i].filter)) {
                            auto& regs = kit->second.regs;
                            auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                            if (it == regs.end()) continue;
                            ident = (uint64_t)(uint32_t)it->gfd;
                            qos = it->qos;
                            extra_fl = (uint16_t)(it->flags & 0x0100u);
                            if (hev[i].flags & EV_ONESHOT) regs.erase(it);
                        } else {
                            auto qit = kit->second.qos_map.find({hev[i].filter, ident});
                            if (qit != kit->second.qos_map.end()) qos = qit->second;
                            auto xit = kit->second.xflags_map.find({hev[i].filter, ident});
                            if (xit != kit->second.xflags_map.end()) extra_fl = xit->second;
                        }
                    }
                    Task::WqKevEvent ev{};
                    ev.ident = ident;
                    ev.filter = hev[i].filter;
                    ev.flags = (uint16_t)((hev[i].flags & ~EV_RECEIPT) | extra_fl);
                    ev.qos = qos;
                    ev.udata = (uint64_t)(uintptr_t)hev[i].udata;
                    ev.fflags = hev[i].fflags;
                    ev.data = (int64_t)hev[i].data;
                    batch.push_back(ev);
                }
            }
            if (!batch.empty()) {
                {
                    std::lock_guard<std::mutex> lk(k->ipc.mu);
                    std::lock_guard<std::mutex> g(g_mu);
                    auto kit = g_kqs.find(kqfd);
                    if (kit != g_kqs.end()) {
                        if (from_ipc && !ate_ready) reset_ready(kqfd);
                        bool more = mach_any(kit->second);
                        for (auto& kn : kit->second.soft) more |= kn.enabled && kn.pending;
                        if (more) trigger(kqfd, kReadyIdent);
                    }
                }
                if (wlh_id == 0) {
                    std::vector<Task::WqKevEvent> mgr_batch, anon_batch;
                    for (auto& ev : batch) {
                        if ((ev.qos & 0x02000000u) || ev.udata == 0xfffffffffffffff8ull) mgr_batch.push_back(std::move(ev));
                        else anon_batch.push_back(std::move(ev));
                    }
                    if (!mgr_batch.empty()) wq_enqueue_workloop_kevents(*k, *t, 0, std::move(mgr_batch));
                    if (!anon_batch.empty()) wq_enqueue_workloop_kevents(*k, *t, 0, std::move(anon_batch));
                } else {
                    wq_enqueue_workloop_kevents(*k, *t, wlh_id, std::move(batch));
                }
                any_dispatched = true;
            }
            if (ate_ready) any_ate_ready = true;
        }
        if (any_dispatched || any_ate_ready) continue;
        struct kevent wev[8];
        hostio::kevent(w, nullptr, 0, wev, 8, &poll_ts);
    }
}

int ensure_wq_kq(Kernel& k, Task& t);

int ensure_id_kq(Kernel& k, Task& t, uint64_t id, bool create) {
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_id_kqs.find({&t, id});
        if (it != g_id_kqs.end()) return it->second;
        if (!create) return -1;
    }
    int base_wq = ensure_wq_kq(k, t);
    if (base_wq < 0) return -1;
    int fd = hostio::kqueue();
    if (fd < 0) return -1;
    struct kevent ev{};
    EV_SET(&ev, kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr);
    int w = -1;
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto bit = g_kqs.find(base_wq);
        if (bit == g_kqs.end()) { hostio::close(fd); return -1; }
        w = bit->second.w;
        auto it = g_id_kqs.find({&t, id});
        if (it != g_id_kqs.end()) { hostio::close(fd); return it->second; }
        Kq q;
        q.owner = &t;
        q.fdt = &t.fds;
        q.w = w;   // shares task's single watcher kqueue (do not close w when this id kq closes)
        g_kqs[fd] = q;
        g_id_kqs[{&t, id}] = fd;
    }
    struct kevent wev{};
    EV_SET(&wev, (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    hostio::kevent(w, &wev, 1, nullptr, 0, nullptr);
    return fd;
}

int ensure_wq_kq(Kernel& k, Task& t) {
    if (t.wq_kq_hfd >= 0) return t.wq_kq_hfd;
    int fd = hostio::kqueue();
    if (fd < 0) return -1;
    int w = hostio::kqueue();
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 1, nullptr, 0, nullptr);
    EV_SET(&ev[0], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&ev[1], kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(w, ev, 2, nullptr, 0, nullptr);
    {
        std::lock_guard<std::mutex> g(g_mu);
        Kq q;
        q.owner = &t;
        q.fdt = &t.fds;
        q.w = w;
        g_kqs[fd] = q;
    }
    arm_ipc_enqueue(k);
    t.wq_kq_hfd = fd;
    t.wq_kq_stop = false;
    t.wq_kq_thread = std::thread(wq_kq_loop, &k, &t, fd, w);
    return fd;
}

}  // namespace

void nd_ring_log(Task& t, const char* fmt, ...) {
    if (t.exe.find("notifyd") == std::string::npos) return;
    static const auto t0 = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char body[192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    char line[224];
    snprintf(line, sizeof line, "%.2f %s", el, body);
    std::lock_guard<std::mutex> g(g_nd_mu);
    g_nd_ring[g_nd_pos % g_nd_ring.size()] = line;
    g_nd_pos++; g_nd_seq++;
}
void nd_ring_dump() {
    std::array<std::string, 32> snap; size_t pos; uint64_t seq;
    {
        std::lock_guard<std::mutex> g(g_nd_mu);
        snap = g_nd_ring; pos = g_nd_pos; seq = g_nd_seq;
    }
    size_t n = pos < snap.size() ? pos : snap.size();
    for (size_t i = 0; i < n; i++)
        fprintf(stderr, "[ndring] #%llu %s\n", (unsigned long long)(seq - n + i),
                snap[(pos - n + i) % snap.size()].c_str());
}

Ret sys_kevent_qos(Kernel& k, const uint32_t* a) {
    int fd = (int)a[0];
    uint32_t ch_addr = a[1], nchanges = a[2];
    uint32_t ev_addr = a[3], max = a[4];
    uint32_t data_out = a[5], data_avail_ptr = a[6];
    uint32_t flags = k.cpu().is64() ? (uint32_t)k.cpu().xreg(7) : a[7];

    int kqfd = -1;
    if (fd == -1 && (flags & kKevFlagWorkq)) {
        kqfd = ensure_wq_kq(k, k.task());
        if (kqfd < 0) return Ret::fail(ENOMEM);
    } else {
        FileRef kqf = k.task().fds.get(fd);
        if (!kqf || !kqf->kqueue) return Ret::fail(EBADF);
        kqfd = kqf->fd;
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_kqs.count(kqfd)) return Ret::fail(EBADF);
    }

    std::vector<GKevent> out;
    int32_t fatal = 0;
    const bool err_events = (flags & kKevFlagErrorEvents) != 0;
    const bool stack_events = (flags & kKevFlagStackEvents) != 0;
    const bool stack_data = (flags & kKevFlagStackData) != 0;

    if (nchanges > 0) {
        apply_qos_changes_locked_none(k, kqfd, ch_addr, nchanges, out, max, err_events, fatal, 0);
    }
    if (fatal) {
        for (size_t i = 0; i < out.size(); i++) kev_write_qos(k, ev_addr, (uint32_t)i, stack_events, out[i]);
        return Ret::fail(fatal);
    }
    if (max == 0 || !out.empty() || (flags & kKevFlagImmediate)) {
        for (size_t i = 0; i < out.size(); i++) kev_write_qos(k, ev_addr, (uint32_t)i, stack_events, out[i]);
        return Ret::ok((int64_t)out.size());
    }

    // Blocking wait on explicit kqueue fd (non-IMMEDIATE, nevents > 0)
    Task& t = k.task();
    uint64_t data_avail = 0;
    if (data_avail_ptr) data_avail = k.mem().is64 ? abi64::rd_size(k.mem(), data_avail_ptr) : k.mem().r32(data_avail_ptr);
    uint32_t data_cur = data_out;
    bool ate_ready = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            std::lock_guard<std::mutex> g(g_mu);
            t_in_ready = true;
            auto& kq = g_kqs[kqfd];
            for (auto& kn : kq.mach) {
                if (kn.dead || !kn.enabled || out.size() >= max) continue;
                ipc::Entry* e = t.space.find(kn.name);
                if (!e) continue;
                ipc::Port* ready = nullptr;
                if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
                else if (e->type & ipc::TYPE_PORT_SET)
                    for (ipc::Port* p : e->pset->members)
                        if (!p->queue.empty()) { ready = p; break; }
                if (!ready) continue;
                auto rn = t.space.rev.find(ready);
                uint32_t rname = rn != t.space.rev.end() ? rn->second : kn.name;
                GKevent ev{kn.name, kFiltMachPort, kn.flags, kn.fflags, (int64_t)(uint32_t)rname, kn.udata, kn.ext0, kn.ext1};
                ev.qos = kn.qos;
                if (kn.direct) {
                    uint32_t dst = (uint32_t)kn.ext0;
                    uint32_t sz = (uint32_t)kn.ext1;
                    bool used_data = false;
                    if (!dst && data_out && data_avail >= 64) {
                        uint32_t chunk = (uint32_t)std::min<uint64_t>(data_avail, 16384);
                        dst = stack_data ? ((data_cur - chunk) & ~15u) : data_cur;
                        sz = chunk;
                        used_data = true;
                    }
                    uint32_t opt = (kn.fflags & kMachRcvOptMask) | kMachRcvTimeout;
                    int32_t kr = k.ipc.receive(t, dst, opt, sz, rname, 0, lk);
                    if (kr == ipc::RCV_TIMED_OUT) continue;
                    ev.fflags = (uint32_t)kr;
                    ev.data = 0;
                    ev.ext0 = abi64::va_or_null(dst);
                    if (kr == ipc::KERN_SUCCESS) {
                        uint32_t msz = t.mem->r32(dst + 4);
                        uint32_t tsz = t.mem->r32(dst + ((msz + 3) & ~3u) + 4);
                        uint32_t tot = (msz + tsz + 15u) & ~15u;
                        ev.ext1 = (uint64_t)msz + tsz;
                        if (used_data) {
                            if (stack_data) data_cur = dst; else data_cur += tot;
                            data_avail = data_avail > tot ? data_avail - tot : 0;
                        }
                    } else if (kr == ipc::RCV_TOO_LARGE) {
                        ev.data = (int64_t)(uint32_t)rname;
                        ev.ext1 = t.mem->r32(dst + 4);
                    }
                }
                out.push_back(ev);
                if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) kn.enabled = false;
            }
            t_in_ready = false;
            if (t_deferred) { t_deferred = false; on_enqueue_locked(); }
            soft_ready(kq, out, max);
        }
        struct timespec zero = {0, 0};
        ate_ready = false;
        if (out.size() < max) {
            std::vector<struct kevent> hev(max - out.size());
            int n = hostio::kevent(kqfd, nullptr, 0, hev.data(), (int)hev.size(), &zero);
            for (int i = 0; i < n; i++) {
                if (hev[i].filter == EVFILT_USER && (hev[i].ident == kWakeIdent || hev[i].ident == kReadyIdent)) { ate_ready = true; continue; }
                uint64_t ident = (uint64_t)hev[i].ident;
                uint32_t qos = 0;
                uint16_t extra_fl = 0;
                {
                    std::lock_guard<std::mutex> g(g_mu);
                    if (fd_filter(hev[i].filter)) {
                        auto& regs = g_kqs[kqfd].regs;
                        auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                        if (it == regs.end()) continue;
                        ident = (uint32_t)it->gfd;
                        qos = it->qos;
                        extra_fl = (uint16_t)(it->flags & 0x0100u);
                        if (hev[i].flags & EV_ONESHOT) regs.erase(it);
                    } else {
                        auto qit = g_kqs[kqfd].qos_map.find({hev[i].filter, ident});
                        if (qit != g_kqs[kqfd].qos_map.end()) qos = qit->second;
                        auto xit = g_kqs[kqfd].xflags_map.find({hev[i].filter, ident});
                        if (xit != g_kqs[kqfd].xflags_map.end()) extra_fl = xit->second;
                    }
                }
                GKevent e{ident, hev[i].filter, (uint16_t)((hev[i].flags & ~EV_RECEIPT) | extra_fl), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata};
                e.qos = qos;
                out.push_back(e);
            }
        }
        if (out.empty() && ate_ready && !t.exiting && !k.thread().kicked) continue;
        if (out.empty() && !t.exiting && !k.thread().kicked) {
            int w;
            { std::lock_guard<std::mutex> g(g_mu); w = g_kqs[kqfd].w; }
            struct kevent wev[4];
            hostio::kevent(w, nullptr, 0, wev, 4, nullptr);
        }
        if (!out.empty() || t.exiting) break;
        if (k.thread().kicked) return Ret::fail(EINTR);
    }
    if (data_avail_ptr) {
        if (k.mem().is64) k.mem().write(data_avail_ptr, &data_avail, 8);
        else { uint32_t da32 = (uint32_t)data_avail; k.mem().write(data_avail_ptr, &da32, 4); }
    }
    for (size_t i = 0; i < out.size(); i++) kev_write_qos(k, ev_addr, (uint32_t)i, stack_events, out[i]);
    return Ret::ok((int64_t)out.size());
}

Ret sys_kevent_id(Kernel& k, const uint32_t* a) {
    uint64_t id = k.cpu().is64() ? k.cpu().xreg(0) : ((uint64_t)a[0] | ((uint64_t)a[1] << 32));
    uint32_t ch_addr = a[1], nchanges = a[2];
    uint32_t ev_addr = a[3], max = a[4];
    uint32_t flags = k.cpu().is64() ? (uint32_t)k.cpu().xreg(7) : a[7];
    if (k.trace) fprintf(stderr, "[kq-id]  pid %d t%llu kevent_id(id=0x%llx nch=%u nev=%u flags=0x%x)\n",
                         k.task().pid, (unsigned long long)k.thread().tid, (unsigned long long)id, nchanges, max, flags);
    if (!id) return Ret::fail(EINVAL);
    // KEVENT_FLAG_DYNAMIC_KQUEUE (0x400/0x1000) or EV_ADD creates the dynamic kqueue on demand.
    int kqfd = ensure_id_kq(k, k.task(), id, true);
    if (kqfd < 0) return Ret::fail(ENOMEM);

    std::vector<GKevent> out;
    int32_t fatal = 0;
    const bool err_events = (flags & kKevFlagErrorEvents) != 0;
    const bool stack_events = (flags & kKevFlagStackEvents) != 0;
    if (nchanges > 0) {
        apply_qos_changes_locked_none(k, kqfd, ch_addr, nchanges, out, max, err_events, fatal, id);
    }
    if (fatal) {
        for (size_t i = 0; i < out.size(); i++) kev_write_qos(k, ev_addr, (uint32_t)i, stack_events, out[i]);
        return Ret::fail(fatal);
    }
    for (size_t i = 0; i < out.size(); i++) kev_write_qos(k, ev_addr, (uint32_t)i, stack_events, out[i]);
    return Ret::ok((int64_t)out.size());
}

Ret sys_kqueue_workloop_ctl(Kernel& k, const uint32_t* a) {
    uint32_t cmd = a[0];
    uint32_t addr = a[2], sz = a[3];
    // KQ_WORKLOOP_CREATE = 1, KQ_WORKLOOP_DESTROY = 2; params+8 holds uint64_t kqwlp_id.
    uint64_t id = 0;
    if (addr && sz >= 16) k.mem().read(addr + 8, &id, 8);
    if (cmd == 1 && id) {
        int fd = ensure_id_kq(k, k.task(), id, true);
        return fd < 0 ? Ret::fail(ENOMEM) : Ret::ok(0);
    }
    if (cmd == 2 && id) {
        int fd = -1;
        {
            std::lock_guard<std::mutex> g(g_mu);
            auto it = g_id_kqs.find({&k.task(), id});
            if (it != g_id_kqs.end()) {
                fd = it->second;
                g_id_kqs.erase(it);
                g_kqs.erase(fd);   // do NOT close shared w!
            }
        }
        if (fd >= 0) hostio::close(fd);
        return Ret::ok(0);
    }
    return Ret::ok(0);
}

int kq_submit_id_changes(Kernel& k, uint64_t wlh_id, uint32_t ch_addr, uint32_t nchanges) {
    if (!ch_addr || !nchanges) return 0;
    int kqfd = wlh_id ? ensure_id_kq(k, k.task(), wlh_id, false) : k.task().wq_kq_hfd;
    if (kqfd < 0) {
        static std::atomic<int> drop_log{0};
        if (drop_log.fetch_add(1) < 32)
            fprintf(stderr, "[kq-submit-drop] pid %d %s wlh=0x%llx nchanges=%u no id kqueue\n",
                    k.task().pid, k.task().exe.c_str(), (unsigned long long)wlh_id, nchanges);
        return 0;
    }
    std::vector<GKevent> out;
    int32_t fatal = 0;
    apply_qos_changes_locked_none(k, kqfd, ch_addr, nchanges, out, 0, true, fatal, wlh_id, true);
    return fatal;
}

bool kq_mach_knote_alive(Task& t, uint64_t wlh_id, uint32_t name, uint64_t udata) {
    std::lock_guard<std::mutex> g(g_mu);
    int kqfd = t.wq_kq_hfd;
    if (wlh_id) {
        auto it = g_id_kqs.find({&t, wlh_id});
        if (it == g_id_kqs.end()) return false;
        kqfd = it->second;
    }
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) return false;
    for (const auto& kn : kit->second.mach)
        if (!kn.dead && kn.name == name && kn.udata == udata) return true;
    return false;
}

void kq_clear_mach_inflight_id(Task& t, uint64_t wlh_id, uint32_t name) {
    std::lock_guard<std::mutex> g(g_mu);
    int kqfd = t.wq_kq_hfd;
    if (wlh_id) {
        auto it = g_id_kqs.find({&t, wlh_id});
        if (it == g_id_kqs.end()) return;
        kqfd = it->second;
    }
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) return;
    for (auto& kn : kit->second.mach)
        if (kn.name == name) kn.in_flight = false;
}

// An EVFILT_MACHPORT event that was batched but never delivered (direct receive timed
// out, or the worker stack ran out) leaves its knote disabled/in-flight; user space
// cannot re-enable what it never saw. Restore it so the next message is delivered.
void kq_rearm_mach_id(Task& t, uint64_t wlh_id, uint32_t name, uint64_t udata) {
    std::lock_guard<std::mutex> g(g_mu);
    int nd_hit = 0, nd_en = -1;
    auto nd_done = [&]() {
        nd_ring_log(t, "arm wlh=0x%llx name=0x%x udata=0x%llx hit=%d en=%d",
                    (unsigned long long)wlh_id, name, (unsigned long long)udata, nd_hit, nd_en);
    };
    int kqfd = t.wq_kq_hfd;
    if (wlh_id) {
        auto it = g_id_kqs.find({&t, wlh_id});
        if (it == g_id_kqs.end()) { nd_done(); return; }
        kqfd = it->second;
    }
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) { nd_done(); return; }
    for (auto& kn : kit->second.mach) {
        if (kn.dead || kn.name != name || kn.udata != udata) continue;
        nd_hit++;
        kn.in_flight = false;
        if ((kn.flags & EV_DISPATCH) && !(kn.flags & EV_ONESHOT)) kn.enabled = true;
        nd_en = (int)kn.enabled;
    }
    nd_done();
}

// A workloop servicer returning without re-enabling an EV_DISPATCH mach knote
// the kernel disabled at pick time (ret nch=0, no chg: notifyd deaf, runs
// #282/#284/#287) leaves the port deaf forever: no servicer is spawned for a
// disabled knote. The guest never asked to disable it (a guest EV_DISABLE /
// EV_ENABLE / EV_ADD / EV_DELETE clears dispatch_disabled), so restore it on
// workloop return and wake the watcher.
// A -17 thread request dropped at the enter_kevents dq_state gate was
// already consumed (pending cleared, EV_DISPATCH disabled at pick); the
// guest never saw it and will not re-register, orphaning the workloop
// (iOS 11 fud/launchd stall). Re-enable the surviving knote only; the
// level-triggered rescue re-delivers once INNER|ENQUEUED unowned holds.
// Delivery conditions are unchanged, so iOS 12 brk avoidance is intact.
void kq_rearm_workloop_id(Task& t, uint64_t wlh_id, const Task::WqKevEvent& ev) {
    std::lock_guard<std::mutex> g(g_mu);
    int kqfd = t.wq_kq_hfd;
    if (wlh_id) {
        auto it = g_id_kqs.find({&t, wlh_id});
        if (it != g_id_kqs.end()) kqfd = it->second;
    }
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) return;
    auto& v = kit->second.soft;
    auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) {
        return n.filter == kEVFILT_WORKLOOP && n.ident == ev.ident;
    });
    bool recreated = false;
    if (it == v.end()) {
        // Pick erased it (ONESHOT) or a leaving servicer deleted it: the
        // guest never saw this request, so restore it from the event.
        v.push_back(SoftKnote{kEVFILT_WORKLOOP, ev.ident});
        it = v.end() - 1;
        recreated = true;
    }
    it->flags = EV_CLEAR;  // level-triggered; ONESHOT would erase on pick
    it->fflags = ev.fflags | kNOTE_WL_THREAD_REQUEST;
    it->udata = ev.udata;
    it->qos = ev.qos;
    it->ext1 = ev.ext[1]; it->ext2 = ev.ext[2]; it->ext3 = ev.ext[3];
    it->enabled = true;
    // pending=false: level rescue re-delivers at INNER|ENQUEUED unowned.
    // Do not clear a pending a fresh registration set meanwhile.
    if (recreated) it->pending = false;
    static std::atomic<int> rearm_log{0};
    if (rearm_log.fetch_add(1) < 40)
        fprintf(stderr, "[wlrearm] pid%d %s wlh=0x%llx id=0x%llx recreated=%d ffl=0x%x ext1=0x%llx\n",
                t.pid, t.exe.c_str(), (unsigned long long)wlh_id,
                (unsigned long long)ev.ident, (int)recreated, it->fflags,
                (unsigned long long)it->ext1);
    wake_one(kqfd);
}

void kq_log_dispatch_disabled(Task& t, uint64_t wlh_id) {
    std::lock_guard<std::mutex> g(g_mu);
    int kqfd = t.wq_kq_hfd;
    if (wlh_id) {
        auto it = g_id_kqs.find({&t, wlh_id});
        if (it == g_id_kqs.end()) return;
        kqfd = it->second;
    }
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) return;
    bool orphan = false;
    for (auto& kn : kit->second.mach) {
        if (kn.dead || kn.enabled || !kn.dispatch_disabled) continue;
        nd_ring_log(t, "left-disabled wlh=0x%llx name=0x%x", (unsigned long long)wlh_id, kn.name);
        orphan = true;
    }
    if (!orphan || !wlh_id) return;
    // The servicer merged the message and returned nch=0 relying on an
    // EVFILT_WORKLOOP thread request to drain the workloop, but that request
    // can be deleted by a concurrently leaving servicer (runs #297/#298:
    // wlchg EV_DELETE cancel=1 right after registration wake=1), leaving
    // dq_state ENQUEUED with no owner and the mach knote en=0 forever.
    // EVFILT_WORKLOOP is level-triggered while enqueued+unowned, so restore
    // the thread request here instead of re-enabling the mach knote behind
    // libdispatch (which would drop the merged message).
    uint64_t dqs = 0;
    if (wlh_id < 0x100400000ull || wlh_id >= 0x180000000ull ||
        !t.mem || !t.mem->read((uint32_t)(wlh_id + 0x38), &dqs, 8) ||
        (dqs & 0x0000006000000001ull) != 0x0000002000000001ull ||
        ((uint32_t)dqs & ~3u) != 0) return;
    auto& v = kit->second.soft;
    auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) {
        return n.filter == kEVFILT_WORKLOOP && n.ident == wlh_id;
    });
    if (it == v.end()) { v.push_back(SoftKnote{kEVFILT_WORKLOOP, wlh_id}); it = v.end() - 1; it->udata = wlh_id; }
    it->flags = EV_CLEAR;
    it->fflags |= kNOTE_WL_THREAD_REQUEST;
    it->enabled = true;
    it->pending = true;
    it->pend_fflags = it->fflags;
    nd_ring_log(t, "wlrescue fd=%d wlh=0x%llx dqs=0x%llx", kqfd,
                (unsigned long long)wlh_id, (unsigned long long)dqs);
    wake_one(kqfd);
}

// dump_threads aid (Ipc::mu held): mach knotes that are stuck (queued but disabled /
// in-flight) -- a queued port whose knote never fires is the daemon-deaf flake signature.
void kq_dump_state_locked(Task& t) {
    if (t.exe.find("notifyd") != std::string::npos) nd_ring_dump();
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.owner != &t) continue;
        for (auto& kn : kq.mach) {
            ipc::Entry* e = t.space.find(kn.name);
            size_t q = 0;
            if (e && (e->type & ipc::TYPE_RECEIVE) && e->port) q = e->port->queue.size();
            else if (e && (e->type & ipc::TYPE_PORT_SET))
                for (ipc::Port* p : e->pset->members) q += p->queue.size();
            if (q || kn.in_flight || (!kn.enabled && !kn.dead)) {
                uint64_t wlh = 0;
                for (auto& kv : g_id_kqs) if (kv.first.first == &t && kv.second == fd) wlh = kv.first.second;
                ipc::Port* hp = nullptr;
                if (e && (e->type & ipc::TYPE_RECEIVE) && e->port && !e->port->queue.empty()) hp = e->port.get();
                else if (e && (e->type & ipc::TYPE_PORT_SET))
                    for (ipc::Port* pp : e->pset->members) if (!pp->queue.empty()) { hp = pp; break; }
                fprintf(stderr, "[kqstate] pid %d %s fd=%d wlh=0x%llx name=0x%x en=%d inflight=%d dead=%d direct=%d flags=0x%x q=%zu udata=0x%llx port=%s#%llu headid=%d sender=%d headsz=%zu head_age_ms=%llu\n",
                        t.pid, t.exe.c_str(), fd, (unsigned long long)wlh, kn.name, (int)kn.enabled, (int)kn.in_flight, (int)kn.dead,
                        (int)kn.direct, kn.flags, q, (unsigned long long)kn.udata,
                        hp ? hp->label.c_str() : "-", hp ? (unsigned long long)hp->serial : 0ull,
                        hp ? hp->queue.front()->id : 0, hp ? hp->queue.front()->sender_pid : 0,
                        hp ? hp->queue.front()->data.size() : (size_t)0,
                        (unsigned long long)(hp && hp->queue.front()->enqueue_ms ? (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - hp->queue.front()->enqueue_ms : 0));
            }
        }
    }
}

int kq_submit_qos_changes(Kernel& k, int kqfd, uint32_t ch_addr, uint32_t nchanges) {
    if (kqfd < 0 || !ch_addr || !nchanges) return 0;
    std::vector<GKevent> out;
    int32_t fatal = 0;
    apply_qos_changes_locked_none(k, kqfd, ch_addr, nchanges, out, 0, true, fatal);
    return fatal;
}

void kq_clear_mach_inflight(int kqfd, uint32_t name) {
    if (kqfd < 0) return;
    std::lock_guard<std::mutex> g(g_mu);
    auto kit = g_kqs.find(kqfd);
    if (kit == g_kqs.end()) return;
    for (auto& kn : kit->second.mach)
        if (kn.name == name) kn.in_flight = false;
}

void kq_cleanup_task(Task& t) {
    t.wq_kq_stop = true;
    {
        std::lock_guard<std::mutex> slk(g_wl_sync_mu);
        for (auto it = g_wl_sync.begin(); it != g_wl_sync.end();) {
            if (std::get<0>(it->first) == &t) {
                it->second->woken = true;
                it->second->deleted = true;
                it->second->cv.notify_all();
                it = g_wl_sync.erase(it);
            } else {
                ++it;
            }
        }
    }
    int fd = t.wq_kq_hfd;
    if (fd >= 0) {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_kqs.find(fd);
        if (it != g_kqs.end() && it->second.w >= 0) trigger(it->second.w, kWakeIdent);
    }
    if (t.wq_kq_thread.joinable()) t.wq_kq_thread.join();
    std::vector<int> id_fds;
    {
        std::lock_guard<std::mutex> g(g_mu);
        for (auto it = g_id_kqs.begin(); it != g_id_kqs.end();) {
            if (it->first.first == &t) {
                id_fds.push_back(it->second);
                g_kqs.erase(it->second);
                it = g_id_kqs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (int ifd : id_fds) hostio::close(ifd);
    if (fd >= 0) {
        t.wq_kq_hfd = -1;
        kqueue_closed(fd);
        hostio::close(fd);
    }
}

Task::~Task() {
    kq_cleanup_task(*this);
}

Ret sys_kevent64_ios6(Kernel& k, const uint32_t* a) { return sys_kevent64(k, a); }

void kqueue_closed(int fd) {
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_kqs.find(fd);
    if (it == g_kqs.end()) return;
    if (it->second.w >= 0) hostio::close(it->second.w);
    g_kqs.erase(it);
}

void kq_fd_closed(FdTable* fdt, int gfd, int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.fdt != fdt) continue;
        for (size_t i = 0; i < kq.regs.size();) {
            FdReg r = kq.regs[i];
            if (r.gfd != gfd) { i++; continue; }
            kq.regs.erase(kq.regs.begin() + i);
            if (r.hfd != hostfd) continue;
            bool shared = std::any_of(kq.regs.begin(), kq.regs.end(), [&](const FdReg& o) { return o.hfd == r.hfd && o.filter == r.filter; });
            if (shared) continue;   // a dup of the same host file is still registered for this filter
            struct kevent d;
            EV_SET(&d, (uintptr_t)r.hfd, r.filter, EV_DELETE, 0, 0, nullptr);
            hostio::kevent(fd, &d, 1, nullptr, 0, nullptr);
        }
    }
}

int kq_host_fd_replaced(int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs)
        for (auto& r : kq.regs) {
            if (r.hfd != hostfd) continue;
            // dup2 closed the old file, which took its knotes with it. A dup sharing this host fd and filter
            // registers the same knote: the last registration wins, as it does on the host.
            struct kevent ev;
            EV_SET(&ev, (uintptr_t)r.hfd, r.filter, EV_ADD | r.flags | (r.enabled ? 0 : EV_DISABLE), r.fflags, r.data,
                   (void*)(uintptr_t)r.udata);
            if (hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr) == 0) n++;
        }
    return n;
}

void kq_post_signal(Task& t, int sig) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.owner != &t) continue;
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == EVFILT_SIGNAL && kn.ident == (uint32_t)sig) { kn.pending = true; kn.data++; hit = true; }
        if (hit) wake_one(fd);
    }
}

void kq_post_proc(int pid, uint32_t note, int32_t data) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == EVFILT_PROC && kn.ident == (uint32_t)pid && (kn.fflags & note)) {
                kn.pending = true; kn.pend_fflags |= note; kn.data = data; hit = true;
            }
        if (hit) wake_one(fd);
    }
}

int kq_post_vm_pressure(const Task* only) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        bool hit = false;
        for (auto& kn : kq.soft)   // xnu filt_vm: NOTE_VM_PRESSURE for knotes that asked for it
            if (kn.filter == kEVFILT_VM && (kn.fflags & kNOTE_VM_PRESSURE)) {
                kn.pending = true; kn.pend_fflags |= kNOTE_VM_PRESSURE; hit = true;
            }
        if (hit) { wake_one(fd); n++; }
    }
    return n;
}

void kq_wake_all() { wake_all(); }

void register_bsd_kqueue(SyscallTable& t) {
    t.bsd[362] = sys_kqueue;
    t.bsd[363] = sys_kevent;
}

}  // namespace kern
