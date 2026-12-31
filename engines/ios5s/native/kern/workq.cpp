// Kernel workqueues for iOS 4's libSystem (xnu-1504 item-queue protocol).
//
// libSystem keeps its own per-priority work item lists and hands items to the kernel with
// workq_kernreturn(WQOPS_QUEUE_ADD, item, affinity, prio). The kernel runs each item on a
// workqueue thread, entering the registered wqthread entry (start_wqthread -> _pthread_wqthread):
//   r0 = pthread self (top of the new stack), r1 = thread port, r2 = stack base (above the guard),
//   r3 = item, r4 = reuse (0 = fresh thread, 1 = recycled), sp = self.
// When the item is done the thread calls WQOPS_THREAD_RETURN: the kernel either re-enters
// wqthread with the next item (reuse = 1, same stack) or parks the thread.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>

#include "kern/kernel.h"
#include "kern/abi64.h"
#include "profile/profile.h"

namespace kern {
int kq_submit_id_changes(Kernel& k, uint64_t wlh_id, uint32_t ch_addr, uint32_t nchanges);
void kq_clear_mach_inflight_id(Task& t, uint64_t wlh_id, uint32_t name);
void kq_rearm_mach_id(Task& t, uint64_t wlh_id, uint32_t name, uint64_t udata);
void kq_rearm_workloop_id(Task& t, uint64_t ident, uint64_t udata);
void kq_log_dispatch_disabled(Task& t, uint64_t wlh_id);
void wq_kick_ready_locked(Kernel& k, Task& t);
bool kq_mach_knote_alive(Task& t, uint64_t wlh_id, uint32_t name, uint64_t udata);
void nd_ring_log(Task& t, const char* fmt, ...);

namespace {

constexpr int kQueueAdd = 1, kQueueRemove = 2, kThreadReturn = 4, kSetConc = 8;
// iOS 6 'new SPI' (xnu-2107): the kernel is asked for threads (no item); each runs libdispatch's
// worker once with flags = NEWSPI | priority index | REUSE.
constexpr int kQueueNewSpiSupp = 0x10, kQueueReqThreads = 0x20;
// iOS 10-12 workq_kernreturn ops (verified from libsystem_pthread.dylib in iOS 12.5.7).
constexpr int kThreadKeventReturn = 0x40, kSetEventMgrPrio = 0x80, kThreadWorkloopReturn = 0x100, kShouldNarrow = 0x200, kSetupDispatch = 0x400;
constexpr uint32_t kFlagReuse = 0x20000, kFlagNewSpi = 0x40000;
constexpr uint32_t kFlagKevent = 0x80000, kFlagOvercommit12 = 0x10000, kFlagWorkloop = 0x400000, kFlagEventMgr = 0x100000, kFlagQos12 = 0x4000;

struct WqWlhBatch {
    uint64_t wlh_id = 0;
    std::vector<Task::WqKevEvent> events;
    bool is_mgr = false;
    bool serialized() const { return wlh_id != 0 || is_mgr; }
    uint64_t key() const { return wlh_id != 0 ? wlh_id : ~0ull; }
};
// Per-task queue of pending kevent/workloop batches (protected by k.ipc.mu).
std::unordered_map<Task*, std::deque<WqWlhBatch>> g_wq_batches;
// Newly spawned worker batches waiting for their host thread to acquire k.ipc.mu (protected by k.ipc.mu).
std::unordered_map<Task*, std::vector<std::weak_ptr<WqWlhBatch>>> g_inflight_batches;
// Per-thread active workloop_id and serialized servicer key (protected by k.ipc.mu).
std::unordered_map<uint64_t, uint64_t> g_thr_wlh;
std::unordered_map<uint64_t, std::pair<Task*, uint64_t>> g_thr_skey;
std::set<std::pair<Task*, uint64_t>> g_active_servicer;

void release_servicer_locked(Kernel& k, uint64_t tid) {
    auto it = g_thr_skey.find(tid);
    if (it != g_thr_skey.end()) {
        g_active_servicer.erase(it->second);
        g_thr_skey.erase(it);
        k.ipc.cv.notify_all();
    }
}

bool pop_ready_batch_locked(Task& t, WqWlhBatch& out) {
    auto& bq = g_wq_batches[&t];
    for (auto it = bq.begin(); it != bq.end(); ++it) {
        if (it->serialized() && g_active_servicer.count({&t, it->key()})) continue;
        out = std::move(*it);
        bq.erase(it);
        if (out.serialized()) g_active_servicer.insert({&t, out.key()});
        return true;
    }
    return false;
}
constexpr uint32_t kStackSize = 512 * 1024, kGuard = 0x1000;
constexpr int kMaxWqThreads = 512;   // WORKQUEUE_MAXTHREADS
constexpr int kWqNumPrios = 4;       // WORKQUEUE_NUMPRIOS
constexpr uint32_t kWqOvercommit = 0x10000;   // WORKQUEUE_OVERCOMMIT
// iOS 8 (libpthread-105 kext, t.wq_fineprio): a request's priority is a pthread_priority_t. Queued as
// (bucket index << 8) | qos_class_t value | WORKQUEUE_OVERCOMMIT: the index orders pop_item (0 = user-interactive
// first), the rest is what _setup_wqthread passes in the flags (QoS class in the low bits, WQ_FLAG_THREAD_OVERCOMMIT).
constexpr uint32_t kFineIdxMask = 0xff00;
constexpr int kWqNumBuckets = 6;     // WORKQUEUE_NUM_BUCKETS
// _pthread_priority_get_qos_newest + pthread_priority_get_class_index (kern_policy.c): the QoS class bit -> (qos, index).
inline int fine_prio(uint32_t pp) {
    static const struct { uint32_t cbit; int qos, idx; } m[] = {
        {0x20, 0x21, 0}, {0x10, 0x19, 1}, {0x08, 0x15, 2}, {0x04, 0x11, 3}, {0x02, 0x09, 4}, {0x01, 0x05, 5}};
    uint32_t cbit = (pp >> 8) & 0xffff;
    for (auto& e : m) if (cbit == e.cbit) return e.idx << 8 | e.qos;
    return 2 << 8;   // unknown: the default band, QOS_CLASS_UNSPECIFIED
}
// iOS 12 __pthread_wqthread expects XNU thread_qos_t (1..6) in flags & 0xff with kFlagQos12 (0x4000).
inline uint32_t thread_qos_from_pp(uint32_t pp) {
    uint32_t cbit = (pp >> 8) & 0xff;
    if (cbit & 0x20) return 6;   // USER_INTERACTIVE
    if (cbit & 0x10) return 5;   // USER_INITIATED
    if (cbit & 0x08) return 4;   // DEFAULT / LEGACY
    if (cbit & 0x04) return 3;   // UTILITY
    if (cbit & 0x02) return 2;   // BACKGROUND
    if (cbit & 0x01) return 1;   // MAINTENANCE
    return 4;
}
inline uint32_t thread_qos_from_ios8_qos(int qos) {
    switch (qos & 0xff) {
    case 0x21: return 6;
    case 0x19: return 5;
    case 0x15: return 4;
    case 0x11: return 3;
    case 0x09: return 2;
    case 0x05: return 1;
    default:   return 4;
    }
}
constexpr int kReducePoolSecs = 5;   // WQ_REDUCE_POOL_WINDOW_USECS
// uu_sigmask of a workqueue thread: everything blocked except the per-thread signals
// (xnu workq_threadmask = threadmask | sigcantmask); the thread kept at this on every return.
constexpr uint32_t kWqSigMask = ~0x11ff8u;

// Highest priority (lowest number) first, FIFO within a priority. Ipc::mu held.
bool pop_item(Task& t, uint32_t& item, int* prio = nullptr) {
    if (t.wq_items.empty()) return false;
    auto best = t.wq_items.begin();
    for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
        if ((it->second & 0xffff) < (best->second & 0xffff)) best = it;
    item = best->first;
    if (prio) *prio = best->second;
    t.wq_items.erase(best);
    return true;
}

void enter_item(cpu::Cpu& c, const Thread& th, uint32_t entry, uint32_t item, uint32_t reuse, int prio = 0) {
    if (c.is64()) {   // A64 _pthread_wqthread(self, kport, stackaddr, item, flags, nevents) (kern/abi64.h)
        uint32_t flags = 0;
        if (item == 0) {
            if (profile::ios12plus()) {
                uint32_t tq = thread_qos_from_ios8_qos(prio);
                flags = kFlagNewSpi | kFlagQos12 | tq | ((prio & kWqOvercommit) ? kFlagOvercommit12 : 0) | (reuse ? kFlagReuse : 0);
            } else {
                flags = kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0);
            }
        } else {
            flags = reuse;
        }
        c.set_xreg(0, abi64::va(th.wq_self));
        c.set_xreg(1, th.wq_kport);
        c.set_xreg(2, abi64::va_or_null(th.wq_stack));
        c.set_xreg(3, abi64::va_or_null(item));
        c.set_xreg(4, flags);
        c.set_xreg(5, 0);
        c.set_xreg(31, abi64::va(th.wq_self));
        c.set_xreg(30, 0);
        c.set_xreg(32, abi64::va(entry));
        return;
    }
    c.set_reg(0, th.wq_self);
    c.set_reg(1, th.wq_kport);
    c.set_reg(2, th.wq_stack);
    c.set_reg(3, item);
    c.set_reg(4, item == 0 ? (kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0)) : reuse);
    c.set_reg(13, th.wq_self);
    c.set_reg(14, 0);
    c.set_reg(15, entry & ~1u);
    c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
}

// Enter _pthread_wqthread with a batch of kevent_qos_s events written onto the worker's stack.
// Caller holds k.ipc.mu via lk. Returns false if all events vanished (e.g. Mach msg already taken).
bool enter_kevents(Kernel& k, Task& t, cpu::Cpu& c, const Thread& th, uint32_t entry,
                   uint64_t wlh_id, std::vector<Task::WqKevEvent>& batch, bool reuse, std::unique_lock<std::mutex>& lk) {
    // Reserve headroom below th.wq_self (struct _opaque_pthread_t): libdispatch writes
    // multi-entry kevent_qos_s changelists upward from kev_va before WQOPS_THREAD_WORKLOOP_RETURN,
    // so placing kev_va right at th.wq_self - 72 caused entry[1] to overwrite pthread_t->sig/tqe_next!
    uint32_t sp = th.wq_self - 16384u;
    std::vector<Task::WqKevEvent> ready;
    ready.reserve(batch.size());
    for (size_t ei = 0; ei < batch.size(); ei++) {
        auto& ev = batch[ei];
        if (ev.filter == -8 && !kq_mach_knote_alive(t, wlh_id, (uint32_t)ev.ident, ev.udata)) {
            kq_rearm_mach_id(t, wlh_id, (uint32_t)ev.ident, ev.udata);
            continue;
        }
        if (ev.direct_mach) {
            constexpr uint32_t kMachRcvOptMask = 0xff00000eu;   // + MACH_RCV_LARGE_IDENTITY (0x8): header identity on RCV_TOO_LARGE
            constexpr uint32_t kMachRcvTimeout = 0x100u;
            uint32_t dst = (uint32_t)ev.ext[0];
            uint32_t sz = (uint32_t)ev.ext[1];
            bool on_stack = (dst == 0);
            if (on_stack) {
                sz = 16384;
                if (sp < th.wq_stack + sz + 4096) {
                    // Remaining events were already disabled/in-flight when the batch was
                    // built; rearm them so they are redelivered instead of lost.
                    for (size_t j = ei; j < batch.size(); j++)
                        if (batch[j].filter == -8)
                            kq_rearm_mach_id(t, wlh_id, (uint32_t)batch[j].ident, batch[j].udata);
                    break;
                }
                sp = (sp - sz) & ~15u;
                dst = sp;
            }
            uint32_t opt = (ev.fflags & kMachRcvOptMask) | kMachRcvTimeout;
            int32_t kr = k.ipc.receive(t, dst, opt, sz, ev.mach_rname, 0, lk);
            nd_ring_log(t, "ent t%llu wlh=0x%llx name=0x%llx kr=0x%x ext1=%llu nready=%zu reuse=%d",
                        (unsigned long long)th.tid, (unsigned long long)wlh_id,
                        (unsigned long long)ev.ident, (uint32_t)kr,
                        (unsigned long long)ev.ext[1], ready.size(), (int)reuse);
            kq_clear_mach_inflight_id(t, wlh_id, (uint32_t)ev.ident);
            if (kr == ipc::RCV_TIMED_OUT || kr == ipc::RCV_INTERRUPTED) {
                if (on_stack) sp += sz;
                // The message was already taken elsewhere, so user space never sees this
                // event and cannot EV_ENABLE an EV_DISPATCH knote. Rearm it here or the
                // port goes deaf for good.
                kq_rearm_mach_id(t, wlh_id, (uint32_t)ev.ident, ev.udata);
                continue;
            }
            ev.fflags = (uint32_t)kr;
            ev.data = 0;
            ev.ext[0] = abi64::va_or_null(dst);
            if (kr == ipc::KERN_SUCCESS) {
                uint32_t msz = t.mem->r32(dst + 4);
                uint32_t tsz = t.mem->r32(dst + ((msz + 3) & ~3u) + 4);
                ev.ext[1] = (uint64_t)msz + tsz;
            } else if (kr == ipc::RCV_TOO_LARGE) {
                ev.data = (int64_t)(uint32_t)ev.mach_rname;
                ev.ext[1] = t.mem->r32(dst + 4);
            }
        }
        if (ev.filter == -17 && wlh_id >= 0x100400000ull && wlh_id < 0x180000000ull) {
            // Deliver if EITHER gate passes: dq_state INNER|ENQUEUED unowned
            // (iOS 12 boot path; ext-only gate stalled boot, run #468-476)
            // OR XNU ext debounce *(ext1)&ext2 == ext3&ext2 (iOS 11
            // cancel/connect requests whose role is not INNER).
            uint64_t dqs = 0;
            bool dq_ok = t.mem && t.mem->read((uint32_t)(wlh_id + 0x38), &dqs, 8) &&
                         (dqs & 0x0000006000000001ull) == 0x0000002000000001ull &&
                         ((uint32_t)dqs & ~3u) == 0;
            bool ext_ok = false;
            // dq_state with both role/enqueued bits (0x6000000001) is already
            // owned/enqueued: delivering via ext made libdispatch brk
            // (notifyd t=62.3 device #510, x25=0x6000000001). Never deliver.
            bool dq_busy = (dqs & 0x0000006000000001ull) == 0x0000006000000001ull;
            // ext debounce must NOT bypass ROLE_INNER|ENQUEUED: libdispatch
            // drain_deferred_wlh asserts that exact state (iOS11 brk
            // 0x1807f3e30, iOS12 notifyd death). ext_ok stays false; the
            // fudwl log below records would-be ext passes for evidence.
            (void)dq_busy;
            static const bool fud_vlog = getenv("IOSUSER_VERBOSE_LOG") != nullptr;
            if (fud_vlog && t.exe.find("/fud") != std::string::npos) {
                static std::atomic<int> fudgate_log{0};
                if (fudgate_log.fetch_add(1) < 80) {
                    uint64_t cur = 0;
                    if (ev.ext[1] && t.mem) t.mem->read((uint32_t)ev.ext[1], &cur, 8);
                    fprintf(stderr, "[fudwl] gate t%llu wlh=0x%llx id=0x%llx ffl=0x%x dq=%d ext=%d dqs=0x%llx cur=0x%llx ext1=0x%llx ext2=0x%llx ext3=0x%llx\n",
                            (unsigned long long)th.tid, (unsigned long long)wlh_id,
                            (unsigned long long)ev.ident, ev.fflags, (int)dq_ok, (int)ext_ok,
                            (unsigned long long)dqs, (unsigned long long)cur,
                            (unsigned long long)ev.ext[1], (unsigned long long)ev.ext[2],
                            (unsigned long long)ev.ext[3]);
                }
            }
            if (!dq_ok && !ext_ok) { kq_rearm_workloop_id(t, ev.ident, ev.udata); continue; }
        }
        ready.push_back(ev);
    }
    {
        uint64_t dqs = 0;
        if (wlh_id >= 0x100400000ull && wlh_id < 0x180000000ull)
            t.mem->read((uint32_t)(wlh_id + 0x38), &dqs, 8);
        nd_ring_log(t, "entret t%llu wlh=0x%llx nready=%zu reuse=%d f0=%d id0=0x%llx ud0=0x%llx dqs=0x%llx",
                    (unsigned long long)th.tid, (unsigned long long)wlh_id, ready.size(), (int)reuse,
                    ready.empty() ? 0 : (int)ready[0].filter,
                    (unsigned long long)(ready.empty() ? 0 : ready[0].ident),
                    (unsigned long long)(ready.empty() ? 0 : ready[0].udata),
                    (unsigned long long)dqs);
    }
    if (ready.empty()) return false;

    uint32_t kev_bytes = (uint32_t)(ready.size() * 72);
    uint32_t kev_va = (sp - kev_bytes) & ~15u;
    for (size_t i = 0; i < ready.size(); i++) {
        const auto& e = ready[i];
        uint8_t b[72] = {};
        memcpy(b + 0,  &e.ident,  8);
        memcpy(b + 8,  &e.filter, 2);
        memcpy(b + 10, &e.flags,  2);
        memcpy(b + 12, &e.qos,    4);
        memcpy(b + 16, &e.udata,  8);
        memcpy(b + 24, &e.fflags, 4);
        memcpy(b + 28, &e.xflags, 4);
        memcpy(b + 32, &e.data,   8);
        memcpy(b + 40, &e.ext[0], 8);
        memcpy(b + 48, &e.ext[1], 8);
        memcpy(b + 56, &e.ext[2], 8);
        memcpy(b + 64, &e.ext[3], 8);
        t.mem->write(kev_va + (uint32_t)(72 * i), b, 72);
    }
    if (wlh_id) {
        // __pthread_wqthread reads workloop_id at *(uint64_t*)(keventlist - 8)!
        t.mem->write(kev_va - 8, &wlh_id, 8);
    }
    g_thr_wlh[th.tid] = wlh_id;

    bool is_mgr = false;
    uint32_t qos = 0;
    for (const auto& e : ready) {
        if ((e.qos & 0x02000000u) || e.udata == 0xfffffffffffffff8ull) is_mgr = true;
        if (e.qos) qos = e.qos;
    }
    uint32_t flags = kFlagKevent | kFlagNewSpi | (reuse ? kFlagReuse : 0);
    // iOS 11 libpthread expects qos_class_t (0x05..0x21), not iOS 12 thread_qos_t+kFlagQos12.
    auto qos_class = [](uint32_t pp) -> uint32_t {
        uint32_t c = (pp >> 8) & 0xff;
        if (c & 0x20) return 0x21; if (c & 0x10) return 0x19; if (c & 0x08) return 0x15;
        if (c & 0x04) return 0x11; if (c & 0x02) return 0x09; if (c & 0x01) return 0x05;
        return 0x15;
    };
    const uint32_t qflags = profile::ios12plus()
        ? (kFlagQos12 | thread_qos_from_pp(qos) | kFlagOvercommit12)
        : (qos_class(qos) | kFlagOvercommit12);  // overcommit bit is above low16 qos_class_t
    if (wlh_id) {
        flags |= kFlagWorkloop | qflags;
    } else if (is_mgr) {
        flags |= kFlagEventMgr;
    } else {
        flags |= qflags;
    }

    uint32_t run_sp = (kev_va - 80) & ~15u;
    c.set_xreg(0, abi64::va(th.wq_self));
    c.set_xreg(1, th.wq_kport);
    c.set_xreg(2, abi64::va_or_null(th.wq_stack));
    c.set_xreg(3, abi64::va(kev_va));
    c.set_xreg(4, flags);
    c.set_xreg(5, (uint64_t)ready.size());
    c.set_xreg(31, abi64::va(run_sp));
    c.set_xreg(30, 0);
    c.set_xreg(32, abi64::va(entry));
    return true;
}

// New workqueue thread for `item`. Ipc::mu held.
bool spawn_wq_thread(Kernel& k, Task& t, uint32_t item, int prio = 0) {
    const uint32_t pg = t.mem->is64 ? 0x4000 : mem::kPageSize;
    uint32_t pth = (t.pthsize + pg - 1) & ~(pg - 1);
    int err;
    uint32_t base = k.do_mmap(t, 0, pg + kStackSize + pth, 3, 0x1002, -1, 0, err);
    if (err) return false;
    t.mem->protect(base, pg, 0);
    uint32_t self = base + pg + kStackSize, stack = base + pg, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    Kernel* kp = &k;
    Thread* nt = k.create_thread(t, true, [kp, box, entry, item, prio](cpu::Cpu& c) {
        Thread* th;
        {
            std::lock_guard<std::mutex> lk(kp->ipc.mu);
            th = *box;
        }
        enter_item(c, *th, entry, item, 0, prio);
    });
    *box = nt;
    nt->wq = true;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    t.wq_threads++; nt->wq_counted = true;
    if (k.trace) fprintf(stderr, "[wq] %d new workqueue thread tid %llu for item 0x%x (self 0x%x)\n", t.pid, (unsigned long long)nt->tid, item, self);
    return true;
}

// New workqueue thread delivering kevent_qos_s batch. Ipc::mu held.
bool spawn_wq_thread_kev(Kernel& k, Task& t, WqWlhBatch batch) {
    const uint32_t pg = t.mem->is64 ? 0x4000 : mem::kPageSize;
    uint32_t pth = (t.pthsize + pg - 1) & ~(pg - 1);
    int err;
    uint32_t base = k.do_mmap(t, 0, pg + kStackSize + pth, 3, 0x1002, -1, 0, err);
    if (err) return false;
    t.mem->protect(base, pg, 0);
    uint32_t self = base + pg + kStackSize, stack = base + pg, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    auto bptr = std::make_shared<WqWlhBatch>(std::move(batch));
    bool ser = bptr->serialized();
    uint64_t skey = bptr->key();
    {
        auto& inf = g_inflight_batches[&t];
        inf.erase(std::remove_if(inf.begin(), inf.end(), [](const std::weak_ptr<WqWlhBatch>& w) { return w.expired(); }), inf.end());
        inf.push_back(bptr);
    }
    Thread* nt = k.create_thread(t, true, [&k, &t, box, entry, bptr, ser, skey](cpu::Cpu& c) {
        std::unique_lock<std::mutex> lk(k.ipc.mu);
        {
            auto iit = g_inflight_batches.find(&t);
            if (iit != g_inflight_batches.end()) {
                auto& inf = iit->second;
                inf.erase(std::remove_if(inf.begin(), inf.end(), [&](const std::weak_ptr<WqWlhBatch>& w) {
                    auto sp = w.lock();
                    return !sp || sp == bptr;
                }), inf.end());
                if (inf.empty()) g_inflight_batches.erase(iit);
            }
        }
        if (ser) g_thr_skey[(*box)->tid] = {&t, skey};
        if (bptr->events.empty() || !enter_kevents(k, t, c, **box, entry, bptr->wlh_id, bptr->events, false, lk)) {
            release_servicer_locked(k, (*box)->tid);
            (*box)->terminate = true;
            t.wq_threads--; (*box)->wq_counted = false;
            wq_kick_ready_locked(k, t);   // batches queued behind this servicer still need one
            c.halt();
        }
    });
    if (ser) g_thr_skey[nt->tid] = {&t, skey};
    *box = nt;
    nt->wq = true;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    t.wq_threads++; nt->wq_counted = true;
    if (k.trace) fprintf(stderr, "[wq] %d new kevent workqueue thread tid %llu wlh 0x%llx (self 0x%x)\n",
                         t.pid, (unsigned long long)nt->tid, (unsigned long long)bptr->wlh_id, self);
    return true;
}

Ret sys_workq_open(Kernel& k, const uint32_t*) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task& t = k.task();
    if (!t.wqthread) return Ret::fail(EINVAL);
    t.wq_open = true;
    if (k.trace) fprintf(stderr, "[wq] %d workq_open\n", t.pid);
    return Ret::ok(0);
}

// workq_kernreturn(options, item, affinity, prio)
Ret sys_workq_kernreturn(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    Thread& me = k.thread();
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    static const bool trace_ld = getenv("IOSUSER_TRACE_LD") != nullptr;
    if (trace_ld && t.exe.find("lockdownd") != std::string::npos) {
        fprintf(stderr, "[ld-wq] pid %d tid %llu op=0x%x item=0x%x aff=%u prio=0x%x (idle=%d thr=%d)\n",
                t.pid, (unsigned long long)me.tid, a[0], a[1], a[2], a[3], t.wq_idle, t.wq_threads);
    }
    if ((int)a[0] == kQueueNewSpiSupp) return Ret::ok(0);
    if ((int)a[0] == kSetEventMgrPrio || (int)a[0] == kShouldNarrow || (int)a[0] == kSetupDispatch) return Ret::ok(0);
    if ((int)a[0] == kQueueReqThreads) {
        if (!t.wqthread) return Ret::fail(EINVAL);
        // affinity = thread count, prio = priority [| WORKQUEUE_OVERCOMMIT] (xnu workq_kernreturn);
        // iOS 8: prio = pthread_priority_t, overcommit = _PTHREAD_PRIORITY_OVERCOMMIT_FLAG (bit 31).
        int reqcount = (int)a[2], pr_in = (int)(a[3] & ~kWqOvercommit);
        int rec = (int)(a[3] & (kWqOvercommit | 0xffff));
        if (t.wq_fineprio) {
            rec = fine_prio(a[3]) | ((a[3] & 0x80000000u) ? (int)kWqOvercommit : 0);
            pr_in = (rec >> 8) & 0xff;
            if (reqcount <= 0 || pr_in >= kWqNumBuckets) return Ret::fail(EINVAL);
        } else if (reqcount <= 0 || pr_in < 0 || pr_in >= kWqNumPrios) return Ret::fail(EINVAL);
        for (int i = 0; i < reqcount; i++) {
            t.wq_items.push_back({0u, rec});
            if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); continue; }
            if (t.wq_threads < kMaxWqThreads) {
                uint32_t item; int pr;
                pop_item(t, item, &pr);
                if (!spawn_wq_thread(k, t, item, pr)) { t.wq_items.push_front({item, pr}); return Ret::fail(ENOMEM); }
            } else if (!(a[3] & kWqOvercommit)) {
                // at the thread limit: the request waits for a returning thread
            }
        }
        if (k.trace) fprintf(stderr, "[wq] %d reqthreads n=%u prio %u (idle %d, threads %d)\n", t.pid, a[2], a[3], t.wq_idle, t.wq_threads);
        return Ret::ok(0);
    }
    if (!t.wq_open) return Ret::fail(EINVAL);
    switch ((int)a[0]) {
    case kQueueAdd: {
        t.wq_items.push_back({a[1], (int)a[3]});
        if (k.trace) fprintf(stderr, "[wq] %d queue_add item 0x%x affinity %d prio %d (idle %d, threads %d)\n", t.pid, a[1], (int)a[2], (int)a[3], t.wq_idle, t.wq_threads);
        // Hand it to an idle thread only if one is left for it: idle threads that were already
        // woken for earlier items have not popped them yet. Otherwise a second item could wait
        // behind a first one that blocks on it (libdispatch: CFMachPort teardown waits on a
        // worker for the low queue for a cancel handler that needs a worker for the default
        // queue; lockdownd and CommCenter deadlocked there).
        if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); return Ret::ok(0); }
        if (t.wq_threads < kMaxWqThreads) {
            uint32_t item;
            pop_item(t, item);
            if (!spawn_wq_thread(k, t, item)) { t.wq_items.push_front({item, (int)a[3]}); return Ret::fail(ENOMEM); }
        }
        return Ret::ok(0);
    }
    case kQueueRemove: {
        for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
            if (it->first == a[1]) { t.wq_items.erase(it); return Ret::ok(0); }
        return Ret::fail(ESRCH);
    }
    case kThreadWorkloopReturn:
    case kThreadKeventReturn:
    case kThreadReturn: {
        if (!me.wq) return Ret::fail(EINVAL);
        {
            auto nd_it = g_thr_wlh.find(me.tid);
            uint64_t dq_addr = 0, dq_val = 0;
            if (a[1] && (int)a[2] > 0 && k.mem().read(a[1] + 48, &dq_addr, 8) && dq_addr)
                k.mem().read((uint32_t)dq_addr, &dq_val, 8);
            if (!dq_addr && nd_it != g_thr_wlh.end() && nd_it->second >= 0x100400000ull &&
                nd_it->second < 0x180000000ull) {
                dq_addr = nd_it->second + 0x38;
                k.mem().read((uint32_t)dq_addr, &dq_val, 8);
            }
            nd_ring_log(t, "ret t%llu op=0x%x cur_wlh=0x%llx ch=0x%x nch=%u dq=0x%llx@0x%llx",
                        (unsigned long long)me.tid, a[0],
                        (unsigned long long)(nd_it != g_thr_wlh.end() ? nd_it->second : 0),
                        a[1], a[2], (unsigned long long)dq_val, (unsigned long long)dq_addr);
        }
        if (((int)a[0] == kThreadKeventReturn || (int)a[0] == kThreadWorkloopReturn) && a[1] && (int)a[2] > 0) {
            uint64_t cur_wlh = ((int)a[0] == kThreadWorkloopReturn) ? g_thr_wlh[me.tid] : 0ull;
            lk.unlock();
            kq_submit_id_changes(k, cur_wlh, a[1], a[2]);
            lk.lock();
        }
        if ((int)a[0] == kThreadWorkloopReturn || (int)a[0] == kThreadKeventReturn) {
            auto wit = g_thr_wlh.find(me.tid);
            kq_log_dispatch_disabled(t, wit != g_thr_wlh.end() ? wit->second : 0);
        }
        release_servicer_locked(k, me.tid);
        me.sigmask = kWqSigMask;   // reset to the default workqueue thread mask
        uint32_t item = 0; int prio = 0;
        WqWlhBatch kbatch;
#ifdef IOS_USER_COOPERATIVE
        // A parked idle thread stays counted (QUEUE_ADD must see it as idle, or every add while a
        // thread sleeps in the park spawns a new one); a restart does not count it again; the thread
        // dying or leaving for another call undoes it (RestartState).
        if (!me.restart.has(sched::RestartState::kCounted)) { t.wq_idle++; me.restart.count([](void* o) { ((Task*)o)->wq_idle--; }, &t); }
#else
        t.wq_idle++; me.wq_idle_counted = true;
#endif
        auto idle_until = std::chrono::steady_clock::now() + std::chrono::seconds(kReducePoolSecs);
#ifdef IOS_USER_COOPERATIVE
        idle_until = coop::deadline_once(me, idle_until);
#endif
        int got = 0;   // 1 = item, 2 = kevent/workloop batch
        for (;;) {
            if (pop_ready_batch_locked(t, kbatch)) {
                got = 2;
                break;
            }
            if (pop_item(t, item, &prio)) { got = 1; break; }
            if (t.exiting) break;
            if (k.ipc.cv.wait_key_until(lk, &t.wq_items, idle_until, ipc::WaitPoint::WorkqPark) == std::cv_status::timeout) {
                if (pop_ready_batch_locked(t, kbatch)) { got = 2; break; }
                if (pop_item(t, item, &prio)) { got = 1; break; }
                break;   // timed out with no runnable work (avoid spinning while another servicer holds a serialized wlh)
            }
#ifdef IOS_USER_COOPERATIVE
            if (k.ipc.cv.parked()) return Ret::fail(EINTR);   // cooperative: restart, still counted
#endif
        }
#ifdef IOS_USER_COOPERATIVE
        me.restart.undo = nullptr;   // uncounted here, not again by finish()
#endif
        t.wq_idle--; me.wq_idle_counted = false;
        if (got) wq_kick_ready_locked(k, t);   // other ready batches must not wait on this thread
        if (!got) {
            wq_kick_ready_locked(k, t);   // a batch may have arrived while this thread retired
            // Idle too long (or exiting): the thread goes away.
            g_thr_wlh.erase(me.tid);
            t.wq_threads--; me.wq_counted = false;
            if (k.trace) fprintf(stderr, "[wq] %d tid %llu retires\n", t.pid, (unsigned long long)me.tid);
            lk.unlock();
            me.terminate = true;
            k.cpu().halt();
            return Ret::none();
        }
        if (got == 2) {
            if (kbatch.serialized()) g_thr_skey[me.tid] = {&t, kbatch.key()};
            if (enter_kevents(k, t, k.cpu(), me, t.wqthread, kbatch.wlh_id, kbatch.events, true, lk)) {
                lk.unlock();
                if (k.trace) fprintf(stderr, "[wq] %d tid %llu reused for %zu kevents (wlh 0x%llx)\n",
                                     t.pid, (unsigned long long)me.tid, kbatch.events.size(), (unsigned long long)kbatch.wlh_id);
                return Ret::none();
            }
            release_servicer_locked(k, me.tid);
            g_thr_wlh.erase(me.tid);
            t.wq_threads--; me.wq_counted = false;
            wq_kick_ready_locked(k, t);
            lk.unlock();
            me.terminate = true;
            k.cpu().halt();
            return Ret::none();
        }
        g_thr_wlh.erase(me.tid);
        lk.unlock();
        if (k.trace) fprintf(stderr, "[wq] %d tid %llu reused for item 0x%x\n", t.pid, (unsigned long long)me.tid, item);
        enter_item(k.cpu(), me, t.wqthread, item, 1, prio);
        return Ret::none();
    }
    case kSetConc:
        return Ret::ok(0);
    default:
        fprintf(stderr, "[wq] %d workq_kernreturn: unknown op %u\n", t.pid, a[0]);
        return Ret::fail(EINVAL);
    }
}

}  // namespace

void wq_cancel_kevent_locked(Task& t, uint64_t wlh_id, int16_t filter, uint64_t ident, uint64_t udata, bool match_udata, bool any_wlh) {
    size_t nd_before = 0, nd_after = 0;
    auto it = g_wq_batches.find(&t);
    if (it != g_wq_batches.end()) {
        for (auto& b : it->second) nd_before += b.events.size();
        auto& bq = it->second;
        for (auto bi = bq.begin(); bi != bq.end();) {
            if (any_wlh || bi->wlh_id == wlh_id) {
                auto& evs = bi->events;
                evs.erase(std::remove_if(evs.begin(), evs.end(), [&](const Task::WqKevEvent& e) {
                    if (e.filter != filter || e.ident != ident) return false;
                    if (match_udata && e.udata != udata) return false;
                    return true;
                }), evs.end());
                if (evs.empty()) { bi = bq.erase(bi); continue; }
            }
            ++bi;
        }
        for (auto& b : bq) nd_after += b.events.size();
    }
    auto iit = g_inflight_batches.find(&t);
    if (iit != g_inflight_batches.end()) {
        auto& inf = iit->second;
        for (auto wi = inf.begin(); wi != inf.end();) {
            auto sp = wi->lock();
            if (!sp) { wi = inf.erase(wi); continue; }
            if (any_wlh || sp->wlh_id == wlh_id) {
                size_t bsz = sp->events.size();
                nd_before += bsz;
                sp->events.erase(std::remove_if(sp->events.begin(), sp->events.end(), [&](const Task::WqKevEvent& e) {
                    if (e.filter != filter || e.ident != ident) return false;
                    if (match_udata && e.udata != udata) return false;
                    return true;
                }), sp->events.end());
                nd_after += sp->events.size();
            }
            ++wi;
        }
        if (inf.empty()) g_inflight_batches.erase(iit);
    }
    nd_ring_log(t, "can wlh=0x%llx filt=%d ident=0x%llx udata=0x%llx any=%d rm=%zu",
                (unsigned long long)wlh_id, filter, (unsigned long long)ident,
                (unsigned long long)udata, (int)any_wlh, nd_before - nd_after);
}

void wq_cancel_kevent(Kernel& k, Task& t, uint64_t wlh_id, int16_t filter, uint64_t ident, uint64_t udata, bool match_udata) {
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    wq_cancel_kevent_locked(t, wlh_id, filter, ident, udata, match_udata, false);
}

void wq_cancel_workloop_events_locked(Task& t, uint64_t wlh_id) {
    if (!wlh_id) return;
    auto it = g_wq_batches.find(&t);
    if (it != g_wq_batches.end()) {
        auto& bq = it->second;
        for (auto bi = bq.begin(); bi != bq.end();) {
            if (bi->wlh_id == wlh_id) {
                auto& evs = bi->events;
                evs.erase(std::remove_if(evs.begin(), evs.end(),
                          [](const Task::WqKevEvent& e) { return e.filter == -17; }), evs.end());
                if (evs.empty()) { bi = bq.erase(bi); continue; }
            }
            ++bi;
        }
    }
    auto iit = g_inflight_batches.find(&t);
    if (iit != g_inflight_batches.end()) {
        auto& inf = iit->second;
        for (auto wi = inf.begin(); wi != inf.end();) {
            auto sp = wi->lock();
            if (!sp) { wi = inf.erase(wi); continue; }
            if (sp->wlh_id == wlh_id) {
                sp->events.erase(std::remove_if(sp->events.begin(), sp->events.end(),
                                 [](const Task::WqKevEvent& e) { return e.filter == -17; }), sp->events.end());
            }
            ++wi;
        }
        if (inf.empty()) g_inflight_batches.erase(iit);
    }
}

void wq_cancel_workloop_events(Kernel& k, Task& t, uint64_t wlh_id) {
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    wq_cancel_workloop_events_locked(t, wlh_id);
}

// A ready batch must always have a servicer: wake an idle thread, or spawn one when none
// is idle. Without this, a batch queued behind a serialized workloop whose servicer then
// failed enter_kevents (or returned and took other work) was orphaned in g_wq_batches
// forever and the daemon (notifyd/containermanagerd) sat idle with its XPC port deaf,
// hanging every synchronous client. Ipc::mu held.
void wq_kick_ready_locked(Kernel& k, Task& t) {
    for (;;) {
        if (t.exiting || !t.wqthread) return;
        bool any = false;
        auto it = g_wq_batches.find(&t);
        if (it != g_wq_batches.end())
            for (auto& b : it->second)
                if (!(b.serialized() && g_active_servicer.count({&t, b.key()}))) { any = true; break; }
        if (!any) return;
        if (t.wq_idle > 0) { k.ipc.cv.notify_key_one(&t.wq_items); return; }
        if (t.wq_threads >= kMaxWqThreads) return;
        WqWlhBatch ready;
        if (!pop_ready_batch_locked(t, ready)) return;
        if (!spawn_wq_thread_kev(k, t, std::move(ready))) {
            if (ready.serialized()) g_active_servicer.erase({&t, ready.key()});
            g_wq_batches[&t].push_front(std::move(ready));
            return;
        }
    }
}

void wq_on_thread_exit_locked(Kernel& k, Thread& th) {
    g_thr_wlh.erase(th.tid);
    // A workqueue thread can die without kernreturn (bsdthread_terminate, signal, exec):
    // its wq_threads/wq_idle counts must not leak, or wq_kick_ready_locked later sees a
    // phantom idle thread (notify, no spawn) or the 512 cap and orphans ready batches
    // forever -- the notifyd/containermanagerd idle-with-queued-XPC flake.
    if (th.task && (th.wq_counted || th.wq_idle_counted)) {
        if (th.wq_counted) { th.task->wq_threads--; th.wq_counted = false; }
        if (th.wq_idle_counted) { th.task->wq_idle--; th.wq_idle_counted = false; }
    }
    auto it = g_thr_skey.find(th.tid);
    int nd_ser = (it != g_thr_skey.end()) ? 1 : 0;
    if (it != g_thr_skey.end()) {
        g_active_servicer.erase(it->second);
        g_thr_skey.erase(it);
        k.ipc.cv.notify_all();
    }
    if (th.task)
        nd_ring_log(*th.task, "exit t%llu wq=%d ser=%d thr=%d idle=%d",
                    (unsigned long long)th.tid, (int)th.wq, nd_ser,
                    th.task->wq_threads, th.task->wq_idle);
    if (th.task && th.wq) wq_kick_ready_locked(k, *th.task);
}

// dump_threads aid (Ipc::mu held): queued batches / active servicers for one task.
void wq_dump_state_locked(Task& t) {
    size_t nb = 0; int ser = 0;
    auto it = g_wq_batches.find(&t);
    if (it != g_wq_batches.end()) nb = it->second.size();
    for (auto& s : g_active_servicer) if (s.first == &t) ser++;
    if (nb || ser || t.wq_threads || t.wq_idle) {
        // Active servicer TIDs + workloop keys: which thread holds the workloop whose
        // knote is en=0 with a growing queue (backboardd watchdog q=17624, run #280).
        std::vector<std::pair<uint64_t, uint64_t>> st;
        for (auto& e : g_thr_skey) if (e.second.first == &t) st.push_back({e.first, e.second.second});
        std::sort(st.begin(), st.end());
        std::string stids;
        for (size_t i = 0; i < st.size() && i < 8; i++) {
            char b[48];
            snprintf(b, sizeof b, "%st%llu:0x%llx", i ? "," : "", (unsigned long long)st[i].first,
                     (unsigned long long)st[i].second);
            stids += b;
        }
        fprintf(stderr, "[wqstate] pid %d %s wq_threads=%d wq_idle=%d items=%zu batches=%zu servicers=%d beats=%llu beat_age_ms=%llu stids=%s\n",
                t.pid, t.exe.c_str(), t.wq_threads, t.wq_idle, t.wq_items.size(), nb, ser,
                (unsigned long long)t.wq_kq_beats.load(),
                (unsigned long long)(t.wq_kq_beat_ms.load() ? (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - t.wq_kq_beat_ms.load() : 0),
                stids.empty() ? "none" : stids.c_str());
    }
}

void wq_enqueue_workloop_kevents_locked(Kernel& k, Task& t, uint64_t wlh_id, std::vector<Task::WqKevEvent> batch) {
    if (batch.empty()) return;
    if (t.exiting || !t.wqthread) return;
    static const bool trace_ld = getenv("IOSUSER_TRACE_LD") != nullptr;
    if (trace_ld && t.exe.find("lockdownd") != std::string::npos) {
        fprintf(stderr, "[ld-wqenq] pid %d wlh=0x%llx n=%zu filt=%d ident=0x%llx ffl=0x%x (idle=%d thr=%d)\n",
                t.pid, (unsigned long long)wlh_id, batch.size(), batch[0].filter,
                (unsigned long long)batch[0].ident, batch[0].fflags, t.wq_idle, t.wq_threads);
    }
    bool is_mgr = false;
    if (!wlh_id) {
        for (const auto& e : batch)
            if ((e.qos & 0x02000000u) || e.udata == 0xfffffffffffffff8ull) is_mgr = true;
    }
    auto& bq = g_wq_batches[&t];
    // Coalesce duplicate EVFILT_WORKLOOP-only requests for the same workloop_id (XNU has one kqwl_request slot).
    if (wlh_id && batch.size() == 1 && batch[0].filter == -17) {
        for (const auto& existing : bq) {
            if (existing.wlh_id == wlh_id && existing.events.size() == 1 && existing.events[0].filter == -17)
                return;
        }
    }
    bq.push_back(WqWlhBatch{wlh_id, std::move(batch), is_mgr});
    // Kick even when this batch is queued behind a running servicer: other ready
    // batches may still need a thread, and the servicer's return path kicks again.
    wq_kick_ready_locked(k, t);
}

void wq_enqueue_workloop_kevents(Kernel& k, Task& t, uint64_t wlh_id, std::vector<Task::WqKevEvent> batch) {
    if (batch.empty()) return;
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    wq_enqueue_workloop_kevents_locked(k, t, wlh_id, std::move(batch));
}

void wq_enqueue_kevents(Kernel& k, Task& t, std::vector<Task::WqKevEvent> batch) {
    wq_enqueue_workloop_kevents(k, t, 0ull, std::move(batch));
}

void register_bsd_workq(SyscallTable& t) {
    t.bsd[367] = sys_workq_open;
    t.bsd[368] = sys_workq_kernreturn;
}

}  // namespace kern
