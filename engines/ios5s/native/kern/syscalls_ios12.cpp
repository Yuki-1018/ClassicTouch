// iOS 12.x (xnu-4903.272.5) syscall table: the iOS 8 table plus xnu-3248..4903 deltas
// (verified against iPhone6,1 12.5.7 16H81 kernelcache.release.iphone6 syscallnames[]).
#include "kern/kernel.h"
#include "kern/abi64.h"
#include "kern/task.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace kern {
Ret sys_kevent_id(Kernel& k, const uint32_t* a);
Ret sys_kqueue_workloop_ctl(Kernel& k, const uint32_t* a);

namespace {

Ret call8(Kernel& k, int num, const uint32_t* a) { return ios8_table().bsd.at(num)(k, a); }

// ---- ulock_wait (515) / ulock_wake (516) (xnu-4903 bsd/kern/sys_ulock.c) ----
// Backing primitive for os_unfair_lock, os_once, and iOS 10+ pthread/libdispatch fast locks.
constexpr uint32_t UL_COMPARE_AND_WAIT        = 1;
constexpr uint32_t UL_UNFAIR_LOCK             = 2;
constexpr uint32_t UL_COMPARE_AND_WAIT_SHARED = 3;
constexpr uint32_t UL_UNFAIR_LOCK64_SHARED    = 4;
constexpr uint32_t UL_COMPARE_AND_WAIT64      = 5;
constexpr uint32_t UL_COMPARE_AND_WAIT64_SHARED = 6;

constexpr uint32_t ULF_WAKE_ALL    = 0x00000100;
constexpr uint32_t ULF_WAKE_THREAD = 0x00000200;
constexpr uint32_t ULF_NO_ERRNO    = 0x01000000;

struct UlockWaiter {
    std::condition_variable cv;
    uint32_t thread_port = 0;
    bool woken = false;
};

std::mutex g_ulock_mu;
std::map<std::pair<const mem::GuestMem*, uint32_t>, std::deque<UlockWaiter*>> g_ulocks;

Ret ulock_err(uint32_t op, int host_err) {
    if (op & ULF_NO_ERRNO) {
#ifdef __APPLE__
        int de = host_err;
#else
        int de = linux_compat::linux_to_darwin_errno(host_err);
#endif
        return Ret::ok(-de);
    }
    return Ret::fail(host_err);
}

Ret sys_ulock_wait(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[0];
    const uint32_t opcode = op & 0xffu;
    const uint32_t addr = a[1];
    const uint64_t val = k.cpu().is64() ? k.cpu().xreg(2) : ((uint64_t)a[2] | ((uint64_t)a[3] << 32));
    const uint32_t timeout_us = k.cpu().is64() ? (uint32_t)k.cpu().xreg(3) : a[4];

    if (!addr) return ulock_err(op, EINVAL);
    const bool wide64 = (opcode == UL_UNFAIR_LOCK64_SHARED || opcode == UL_COMPARE_AND_WAIT64 ||
                         opcode == UL_COMPARE_AND_WAIT64_SHARED);
    auto key = std::make_pair(&k.mem(), addr);

    UlockWaiter w;
    {
        std::lock_guard<std::mutex> ilk(k.ipc.mu);
        auto pit = k.task().space.rev.find(k.thread().port.get());
        w.thread_port = (pit != k.task().space.rev.end()) ? pit->second : (uint32_t)k.thread().tid;
    }

    // Spin diagnostic: a thread re-entering ulock_wait thousands of times is
    // either returning immediately (cur != val) or being woken spuriously.
    static std::mutex ulock_cnt_mu;
    static std::map<std::pair<const mem::GuestMem*, uint64_t>, uint64_t> ulock_cnt;
    uint64_t tl_ulock_cnt;
    { std::lock_guard<std::mutex> cg(ulock_cnt_mu); tl_ulock_cnt = ++ulock_cnt[{&k.mem(), k.thread().tid}]; }
    if (tl_ulock_cnt == 5001) {
        static std::atomic<int> ulock_spin_log{0};
        if (ulock_spin_log.fetch_add(1) < 16) {
            uint64_t cur0 = 0; k.mem().read(addr, &cur0, 8);
            fprintf(stderr, "[ulock-spin] pid %d %s t%llu op=0x%x addr=0x%x val=0x%llx cur=0x%llx to=%u lr=0x%llx\n",
                    k.task().pid, k.task().exe.c_str(), (unsigned long long)k.thread().tid, op, addr,
                    (unsigned long long)val, (unsigned long long)cur0, timeout_us,
                    (unsigned long long)(k.cpu().is64() ? k.cpu().xreg(30) : k.cpu().reg(14)));
        }
    }
    std::unique_lock<std::mutex> lk(g_ulock_mu);
    uint64_t cur = 0;
    if (wide64) {
        if (!k.mem().read(addr, &cur, 8)) return ulock_err(op, EFAULT);
        if (cur != val) return Ret::ok((int64_t)g_ulocks[key].size());
    } else {
        uint32_t cur32 = 0;
        if (!k.mem().read(addr, &cur32, 4)) return ulock_err(op, EFAULT);
        if (cur32 != (uint32_t)val) return Ret::ok((int64_t)g_ulocks[key].size());
    }

    static const bool trace_ld = getenv("IOSUSER_TRACE_LD") != nullptr;
    if (trace_ld && k.task().exe.find("lockdownd") != std::string::npos) {
        fprintf(stderr, "[ld-ulock] wait tid %llu kport 0x%x op=0x%x addr=0x%x val=0x%llx to=%u lr=0x%llx\n",
                (unsigned long long)k.thread().tid, w.thread_port, op, addr, (unsigned long long)val, timeout_us,
                (unsigned long long)(k.cpu().is64() ? k.cpu().xreg(30) : k.cpu().reg(14)));
    }
    auto& q = g_ulocks[key];
    q.push_back(&w);

    bool timed_out = false;
    if (timeout_us > 0) {
        auto dl = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
        while (!w.woken && !k.task().exiting && !k.thread().kicked) {
            if (w.cv.wait_until(lk, dl) == std::cv_status::timeout) {
                timed_out = !w.woken;
                break;
            }
        }
    } else {
        static const bool dbg_stuck = getenv("IOSUSER_DEBUG_STUCK") != nullptr;
        int waits = 0;
        while (!w.woken && !k.task().exiting && !k.thread().kicked) {
            w.cv.wait_for(lk, std::chrono::milliseconds(50));
            if (dbg_stuck && ++waits == 60 && !w.woken) {
                fprintf(stderr, "[ulock-stuck] pid %d %s tid %llu kport 0x%x op 0x%x addr 0x%x val 0x%llx lr=0x%llx\n",
                        k.task().pid, k.task().exe.c_str(), (unsigned long long)k.thread().tid, w.thread_port,
                        op, addr, (unsigned long long)val, (unsigned long long)(k.cpu().is64() ? k.cpu().xreg(30) : k.cpu().reg(14)));
                if (k.cpu().is64() && k.task().exe.find("lockdownd") != std::string::npos) {
                    // Inspect _dispatch_sync_recurse stack frame: dsc is at addr - 0x60; also read x20 saved in caller frame
                    uint64_t fp = k.cpu().xreg(29);
                    uint64_t f0[2] = {}, f1[2] = {}, f2[2] = {};
                    if (fp >= 0x100000000ull) k.mem().read((uint32_t)fp, f0, 16);
                    if (f0[0] >= 0x100000000ull) k.mem().read((uint32_t)f0[0], f1, 16);
                    if (f1[0] >= 0x100000000ull) k.mem().read((uint32_t)f1[0], f2, 16);
                    uint64_t saved_x20 = 0;
                    if (f1[0] >= 0x100000010ull) k.mem().read((uint32_t)(f1[0] - 0x10), &saved_x20, 8);
                    uint64_t dsc[14] = {};
                    if (addr >= 0x60) k.mem().read(addr - 0x60, dsc, sizeof(dsc));
                    fprintf(stderr, "[ld-stuck] f0=(0x%llx,0x%llx) f1=(0x%llx,0x%llx) saved_x20=0x%llx dsc.wlh=0x%llx dsc.waiter=0x%x\n",
                            (unsigned long long)f0[0], (unsigned long long)f0[1],
                            (unsigned long long)f1[0], (unsigned long long)f1[1],
                            (unsigned long long)saved_x20, (unsigned long long)dsc[6], (uint32_t)(dsc[12] >> 32));
                    if (saved_x20 >= 0x100400000ull && saved_x20 < 0x1c0000000ull) {
                        uint64_t qd[12] = {};
                        k.mem().read((uint32_t)saved_x20, qd, sizeof(qd));
                        std::string lbl = qd[9] ? k.str((uint32_t)qd[9]) : "";
                        fprintf(stderr, "[ld-stuck] dq=0x%llx vtbl=0x%llx tgt=0x%llx tail=0x%llx head=0x%llx dqs=0x%llx lbl='%s' width=0x%llx\n",
                                (unsigned long long)saved_x20, (unsigned long long)qd[0], (unsigned long long)qd[3],
                                (unsigned long long)qd[5], (unsigned long long)qd[6], (unsigned long long)qd[7],
                                lbl.c_str(), (unsigned long long)qd[10]);
                        uint64_t tgt = qd[3];
                        if (tgt >= 0x100400000ull && tgt < 0x1c0000000ull) {
                            uint64_t td[12] = {};
                            k.mem().read((uint32_t)tgt, td, sizeof(td));
                            std::string tlbl = td[9] ? k.str((uint32_t)td[9]) : "";
                            fprintf(stderr, "[ld-stuck] tgt=0x%llx vtbl=0x%llx tgt2=0x%llx head=0x%llx dqs=0x%llx lbl='%s'\n",
                                    (unsigned long long)tgt, (unsigned long long)td[0], (unsigned long long)td[3],
                                    (unsigned long long)td[6], (unsigned long long)td[7], tlbl.c_str());
                        }
                    }
                }
            }
        }
    }

    auto it = g_ulocks.find(key);
    int64_t rem = 0;
    if (it != g_ulocks.end()) {
        auto& dq = it->second;
        for (auto dit = dq.begin(); dit != dq.end(); ++dit) {
            if (*dit == &w) { dq.erase(dit); break; }
        }
        rem = (int64_t)dq.size();
        if (dq.empty()) g_ulocks.erase(it);
    }

    if (timed_out) return ulock_err(op, ETIMEDOUT);
    if (!w.woken && k.thread().kicked) return ulock_err(op, EINTR);
    return Ret::ok(rem);
}

Ret sys_ulock_wake(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[0];
    const uint32_t addr = a[1];
    const uint64_t wake_val = k.cpu().is64() ? k.cpu().xreg(2) : ((uint64_t)a[2] | ((uint64_t)a[3] << 32));
    if (!addr) return ulock_err(op, EINVAL);

    auto key = std::make_pair(&k.mem(), addr);
    std::lock_guard<std::mutex> lk(g_ulock_mu);
    auto it = g_ulocks.find(key);
    if (it == g_ulocks.end() || it->second.empty()) return ulock_err(op, ENOENT);

    auto& dq = it->second;
    int woken = 0;
    if (op & ULF_WAKE_ALL) {
        while (!dq.empty()) {
            UlockWaiter* w = dq.front();
            dq.pop_front();
            w->woken = true;
            w->cv.notify_one();
            ++woken;
        }
        g_ulocks.erase(it);
    } else if (op & ULF_WAKE_THREAD) {
        uint32_t target = (uint32_t)wake_val;
        for (auto dit = dq.begin(); dit != dq.end(); ++dit) {
            if (((*dit)->thread_port & ~3u) == (target & ~3u)) {
                UlockWaiter* w = *dit;
                dq.erase(dit);
                w->woken = true;
                w->cv.notify_one();
                ++woken;
                break;
            }
        }
        if (dq.empty()) g_ulocks.erase(it);
    } else {
        UlockWaiter* w = dq.front();
        dq.pop_front();
        w->woken = true;
        w->cv.notify_one();
        ++woken;
        if (dq.empty()) g_ulocks.erase(it);
    }
    return woken ? Ret::ok(0) : ulock_err(op, ENOENT);
}

// getentropy(void* buf, size_t buflen) (500): max 256 bytes per XNU.
// Uses host cryptographic entropy (/dev/urandom or arc4random_buf) so UUIDs never collide across reboots.
Ret sys_getentropy(Kernel& k, const uint32_t* a) {
    uint32_t buf = a[0], len = a[1];
    if (len > 256) return Ret::fail(EIO);
    if (len == 0) return Ret::ok(0);
    uint8_t tmp[256];
#ifdef __APPLE__
    arc4random_buf(tmp, len);
#else
    bool ok = false;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t r = read(fd, tmp + got, len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        ok = (got == len);
    }
    if (!ok) {
        static std::mutex mu;
        static std::mt19937_64 rng([] {
            std::random_device rd;
            uint64_t s = ((uint64_t)rd() << 32) ^ (uint64_t)rd() ^
                         (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count();
            return s;
        }());
        std::lock_guard<std::mutex> lk(mu);
        for (uint32_t i = 0; i < len; i += 8) {
            uint64_t v = rng();
            memcpy(tmp + i, &v, std::min<uint32_t>(8, len - i));
        }
    }
#endif
    return k.mem().write(buf, tmp, len) ? Ret::ok(0) : Ret::fail(EFAULT);
}

// terminate_with_payload (520) / abort_with_payload (521)
Ret sys_abort_with_payload(Kernel& k, const uint32_t* a) {
    uint32_t ns = a[0];
    uint64_t code = k.cpu().is64() ? k.cpu().xreg(1) : a[1];
    uint32_t reason_ptr = k.cpu().is64() ? (uint32_t)k.cpu().xreg(4) : a[4];
    std::string reason = reason_ptr ? k.str(reason_ptr) : "";
    fprintf(stderr, "[bsd] pid %d (%s) abort_with_payload(ns=%u code=0x%llx reason=\"%s\") pc=0x%llx lr=0x%llx\n",
            k.task().pid, k.task().exe.c_str(), ns, (unsigned long long)code, reason.c_str(),
            (unsigned long long)(k.cpu().is64() ? k.cpu().xreg(32) : k.cpu().reg(15)),
            (unsigned long long)(k.cpu().is64() ? k.cpu().xreg(30) : k.cpu().reg(14)));
    if (k.cpu().is64()) {
        fprintf(stderr, "[abort-bt]");
        uint64_t fp = k.cpu().xreg(29);
        for (int i = 0; i < 12 && fp >= 0x100000000ull && (fp & 7) == 0; ++i) {
            uint64_t pair[2] = {};
            if (!k.mem().read((uint32_t)fp, pair, 16)) break;
            fprintf(stderr, " 0x%llx", (unsigned long long)pair[1]);
            if (pair[0] <= fp) break;
            fp = pair[0];
        }
        fprintf(stderr, "\n");
    }
    k.stop(134);
    return Ret::ok(0);
}

Ret sys_terminate_with_payload(Kernel& k, const uint32_t* a) {
    int pid = (int)a[0];
    uint32_t ns = a[1];
    uint64_t code = k.cpu().is64() ? k.cpu().xreg(2) : a[2];
    uint32_t reason_ptr = k.cpu().is64() ? (uint32_t)k.cpu().xreg(5) : a[5];
    std::string reason = reason_ptr ? k.str(reason_ptr) : "";
    fprintf(stderr, "[bsd] pid %d terminate_with_payload(target=%d ns=%u code=0x%llx reason=\"%s\")\n",
            k.task().pid, pid, ns, (unsigned long long)code, reason.c_str());
    if (pid == k.task().pid || pid == 0) {
        k.stop(137);
        return Ret::ok(0);
    }
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    if (Task* t = k.find_task(pid)) k.exit_task_locked(*t, 137);
    return Ret::ok(0);
}

// os_fault_with_payload (529): diagnostic fault report, returns 0.
Ret sys_os_fault_with_payload(Kernel& k, const uint32_t* a) {
    uint32_t reason_ptr = k.cpu().is64() ? (uint32_t)k.cpu().xreg(3) : a[3];
    std::string reason = reason_ptr ? k.str(reason_ptr) : "";
    if (k.trace || !reason.empty())
        fprintf(stderr, "[bsd] pid %d os_fault_with_payload(reason=\"%s\")\n", k.task().pid, reason.c_str());
    return Ret::ok(0);
}

// renameatx_np(fromfd, from, tofd, to, flags) (488)
// Darwin flags: RENAME_SECLUDE=1, RENAME_SWAP=2, RENAME_EXCL=4.
Ret sys_renameatx_np(Kernel& k, const uint32_t* a) {
    constexpr uint32_t kRenameSwap = 0x2u;
    constexpr uint32_t kRenameExcl = 0x4u;
    const uint32_t flags = a[4];
    if ((flags & (kRenameSwap | kRenameExcl)) == 0) return call8(k, 465, a);

    auto resolve_at = [&](int32_t dirfd, uint32_t pa, std::string& gpath, int& err) -> bool {
        if (!pa) { err = EFAULT; return false; }
        std::string rel = k.str(pa);
        if (rel.empty()) { err = ENOENT; return false; }
        if (dirfd == -2 || rel[0] == '/') {
            gpath = rel;
            return true;
        }
        FileRef f = k.task().fds.get(dirfd);
        if (!f) { err = EBADF; return false; }
        if (f->gpath.empty()) { err = ENOTDIR; return false; }
        gpath = f->gpath + (f->gpath.back() == '/' ? "" : "/") + rel;
        return true;
    };

    std::string gf_in, gt_in;
    int err = 0;
    if (!resolve_at((int32_t)a[0], a[1], gf_in, err) || !resolve_at((int32_t)a[2], a[3], gt_in, err))
        return Ret::fail(err);

    std::string gf, gt;
    std::string hf = k.vfs.resolve(gf_in, k.task().cwd, false, &gf);
    std::string ht = k.vfs.resolve(gt_in, k.task().cwd, false, &gt);
    struct stat st_from{}, st_to{};
    bool from_exists = (lstat(hf.c_str(), &st_from) == 0);
    bool to_exists = (lstat(ht.c_str(), &st_to) == 0);

    if (flags & kRenameExcl) {
        if (!from_exists) return Ret::fail(ENOENT);
        if (to_exists) return Ret::fail(EEXIST);
        return call8(k, 465, a);
    }

    // RENAME_SWAP: both must exist; swap via a temporary sibling path through VFS rename(128).
    if (!from_exists || !to_exists) return Ret::fail(ENOENT);
    if (gf == gt) return Ret::ok(0);
    static std::atomic<uint64_t> swap_seq{1};
    std::string gtmp = gt + ".__ios5s_swap_" + std::to_string(k.task().pid) + "_" + std::to_string(swap_seq++);
    uint32_t sp = k.cpu().is64() ? (uint32_t)k.cpu().xreg(31) : k.cpu().reg(13);
    auto write_slot = [&](int slot, const std::string& s, uint32_t& va) -> bool {
        if (s.size() >= 1024) return false;
        va = (sp - 256 - 1024 * (uint32_t)(slot + 1)) & ~15u;
        return k.mem().write(va, s.c_str(), s.size() + 1);
    };
    uint32_t v_from = 0, v_to = 0, v_tmp = 0;
    if (!write_slot(0, gf, v_from) || !write_slot(1, gt, v_to) || !write_slot(2, gtmp, v_tmp))
        return Ret::fail(EFAULT);
    uint32_t r1[8] = {v_to, v_tmp};
    Ret ret = call8(k, 128, r1);
    if (ret.err) return ret;
    uint32_t r2[8] = {v_from, v_to};
    ret = call8(k, 128, r2);
    if (ret.err) {
        uint32_t rb[8] = {v_tmp, v_to};
        (void)call8(k, 128, rb);
        return ret;
    }
    uint32_t r3[8] = {v_tmp, v_from};
    return call8(k, 128, r3);
}

// persona(op, flags, info, id, idlen) (494): single system persona (id 0).
Ret sys_persona(Kernel& k, const uint32_t* a) {
    uint32_t op = a[0];
    if (op == 1 /* PERSONA_OP_ALLOC */ || op == 3 /* PERSONA_OP_GET */) {
        if (a[3]) {
            uint32_t id = 0;
            k.mem().write(a[3], &id, 4);
        }
        return Ret::ok(0);
    }
    if ((op == 4 /* PERSONA_OP_INFO */ || op == 5 /* PERSONA_OP_PIDINFO */) && a[2]) {
        uint32_t ver = 1;
        k.mem().read(a[2], &ver, 4);
        uint8_t z[256] = {};
        memcpy(z, &ver, 4);
        k.mem().write(a[2], z, 128);
        return Ret::ok(0);
    }
    return Ret::ok(0);
}

// csrctl(op, useraddr, usersize) (483): SIP status (iOS 9+ securityd/libsystem_kernel).
Ret sys_csrctl(Kernel& k, const uint32_t* a) {
    uint32_t op = a[0], addr = a[1], sz = a[2];
    if (op == 1 /* CSR_SYSCALL_GET_ACTIVE_CONFIG */) {
        if (!addr || sz < 4) return Ret::fail(EINVAL);
        uint32_t cfg = 0;
        return k.mem().write(addr, &cfg, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    return Ret::fail(EPERM);  // CSR_SYSCALL_CHECK: standard non-internal iOS configuration
}

// thread_selfusage (482): returns monotonic CPU ns estimate in x0.
Ret sys_thread_selfusage(Kernel&, const uint32_t*) {
    return Ret::ok64(1000000);
}

// kdebug_typefilter (177 in xnu-4903? No, kdebug_typefilter is 177 on some / sysctl)
// memorystatus_get_level (453): report 80% free memory so jetsam/daemons stay happy.
Ret sys_memorystatus_get_level(Kernel& k, const uint32_t* a) {
    if (a[0]) {
        int32_t lvl = 80;
        if (!k.mem().write(a[0], &lvl, 4)) return Ret::fail(EFAULT);
    }
    return Ret::ok(0);
}

// coalition_info (459): flavor 1 = RESOURCE_USAGE (OUT); flavor 2 = SET_NAME (IN), 3 = SET_EFFICIENCY (IN).
// Never write to buffer on IN flavors (launchd passes svc->program's basename pointer directly!).
Ret sys_coalition_info(Kernel& k, const uint32_t* a) {
    uint32_t flavor = a[0], buf = a[2], szp = a[3];
    if (flavor == 1 /* COALITION_INFO_RESOURCE_USAGE */ && buf && szp) {
        uint32_t sz = abi64::rd_size(k.mem(), szp);
        if (sz > 4096) sz = 4096;
        std::vector<uint8_t> z(sz, 0);
        if (sz) k.mem().write(buf, z.data(), sz);
    }
    return Ret::ok(0);
}

// kevent_qos (374) & kevent_id (375): initial bridge so libdispatch iOS 12 bring-up logs clearly
// and falls back / dispatches cleanly while we iterate on exact iOS 12 kevent_qos_s structs.
Ret sys_kevent_qos_stub(Kernel& k, const uint32_t* a) {
    static std::atomic<int> logged{0};
    if (logged++ < 20)
        fprintf(stderr, "[kq12] pid %d (%s) kevent_qos(fd=%d nch=%d nev=%d flags=0x%x)\n",
                k.task().pid, k.task().exe.c_str(), (int)a[0], (int)a[2], (int)a[4], a[7]);
    return Ret::fail(ENOSYS);
}
Ret sys_kevent_id_stub(Kernel& k, const uint32_t* a) {
    static std::atomic<int> logged{0};
    if (logged++ < 20)
        fprintf(stderr, "[kq12] pid %d (%s) kevent_id(id=0x%llx nch=%d nev=%d flags=0x%x)\n",
                k.task().pid, k.task().exe.c_str(), (unsigned long long)k.cpu().xreg(0), (int)a[2], (int)a[4], a[7]);
    return Ret::fail(ENOSYS);
}
Ret sys_kqueue_workloop_ctl_stub(Kernel& k, const uint32_t* a) {
    static std::atomic<int> logged{0};
    if (logged++ < 20)
        fprintf(stderr, "[kq12] pid %d (%s) kqueue_workloop_ctl(cmd=%u opt=0x%llx)\n",
                k.task().pid, k.task().exe.c_str(), a[0], (unsigned long long)k.cpu().xreg(1));
    return Ret::fail(ENOSYS);
}

}  // namespace

const SyscallTable& ios12_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios8_table();
        // xnu-4903 additions/updates verified from iPhone6,1 12.5.7 kernelcache:
        s.bsd[229] = [](Kernel&, const uint32_t*) { return Ret::ok(0); }; s.bsd_names[229] = "fsetattrlist";
        s.bsd[374] = sys_kevent_qos;                s.bsd_names[374] = "kevent_qos";
        s.bsd[375] = sys_kevent_id;                 s.bsd_names[375] = "kevent_id";
        s.bsd[451] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); }; s.bsd_names[451] = "telemetry";
        s.bsd[453] = sys_memorystatus_get_level;    s.bsd_names[453] = "memorystatus_get_level";
        s.bsd[459] = sys_coalition_info;            s.bsd_names[459] = "coalition_info";
        s.bsd[482] = sys_thread_selfusage;          s.bsd_names[482] = "thread_selfusage";
        s.bsd[483] = sys_csrctl;                    s.bsd_names[483] = "csrctl";
        s.bsd[488] = sys_renameatx_np;              s.bsd_names[488] = "renameatx_np";
        s.bsd[494] = sys_persona;                   s.bsd_names[494] = "persona";
        s.bsd[499] = [](Kernel&, const uint32_t*) { return Ret::ok(0); }; s.bsd_names[499] = "work_interval_ctl";
        s.bsd[500] = sys_getentropy;                s.bsd_names[500] = "getentropy";
        s.bsd[501] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); }; s.bsd_names[501] = "necp_open";
        s.bsd[502] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); }; s.bsd_names[502] = "necp_client_action";
        s.bsd[515] = sys_ulock_wait;                s.bsd_names[515] = "ulock_wait";
        s.bsd[516] = sys_ulock_wake;                s.bsd_names[516] = "ulock_wake";
        s.bsd[520] = sys_terminate_with_payload;    s.bsd_names[520] = "terminate_with_payload";
        s.bsd[521] = sys_abort_with_payload;        s.bsd_names[521] = "abort_with_payload";
        s.bsd[522] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); }; s.bsd_names[522] = "necp_session_open";
        s.bsd[523] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); }; s.bsd_names[523] = "necp_session_action";
        s.bsd[525] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };        s.bsd_names[525] = "net_qos_guideline";
        s.bsd[529] = sys_os_fault_with_payload;     s.bsd_names[529] = "os_fault_with_payload";
        s.bsd[530] = sys_kqueue_workloop_ctl;       s.bsd_names[530] = "kqueue_workloop_ctl";
        s.bsd[531] = [](Kernel&, const uint32_t*) { return Ret::ok64(0); };      s.bsd_names[531] = "__mach_bridge_remote_time";
        return s;
    }();
    return t;
}

}  // namespace kern
