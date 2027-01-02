// Sockets, pipes, select and poll. Host sockets back guest sockets (one host process, so an
// AF_UNIX connection between two guest tasks is a host socket pair inside this process).
// AF_UNIX paths are guest paths placed in the overlay; the host process runs with its cwd at
// the overlay root and binds relative paths, so sun_path stays under 104 bytes.
// SCM_RIGHTS fd passing translates guest fds to host fds and back into the receiver's table.
// AF_INET/AF_INET6 are host sockets too (the host is Darwin: same sockaddr layouts, sockopt numbers
// and errno); the guest's own address (en0, net/) is mapped to the host's on bind/connect and back
// on getsockname. PF_ROUTE and PF_SYSTEM are emulated in net/.
#include "profile/profile.h"
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "kern/abi64.h"
#include "kern/kernel.h"
#include "kern/hostio.h"
#include "kern/guest_abi.h"
#include "net/net.h"

namespace kern {
bool host_sockinfo(int hfd, uint64_t* so, uint64_t* conn);   // kern/host_sockinfo.cpp
// Guest TCP port -> actual host bound port mapping (used by host IPA installer / USB mux bridge
// to reach guest lockdownd on 62078 even when the host iOS device occupies port 62078).
static std::mutex g_port_map_mu;
static std::unordered_map<uint16_t, uint16_t> g_guest_port_v4;
static std::unordered_map<uint16_t, uint16_t> g_guest_port_v6;

uint16_t guest_tcp_port_lookup(uint16_t guest_port) {
    std::lock_guard<std::mutex> lk(g_port_map_mu);
    if (auto it = g_guest_port_v4.find(guest_port); it != g_guest_port_v4.end()) return it->second;
    if (auto it = g_guest_port_v6.find(guest_port); it != g_guest_port_v6.end()) return it->second;
    return 0;
}

void guest_tcp_port_clear() {
    std::lock_guard<std::mutex> lk(g_port_map_mu);
    g_guest_port_v4.clear();
    g_guest_port_v6.clear();
}

namespace {

static inline bool is_net_diag_exe(const std::string& exe) {
    return exe.find("configd") != std::string::npos ||
           exe.find("captiveagent") != std::string::npos ||
           exe.find("mDNSResponder") != std::string::npos ||
           exe.find("wifid") != std::string::npos ||
           exe.find("/Setup") != std::string::npos;
}

// Guest sockaddr -> host sockaddr (AF_UNIX: guest path -> path relative to the overlay root).
// *err (if given) says why it failed: EINVAL, or ENOENT for a name that does not exist (see below).
bool sa_in(Kernel& k, uint32_t addr, uint32_t len, sockaddr_storage& out, socklen_t& olen, bool create, int* err = nullptr) {
    if (err) *err = EINVAL;
    // XNU takes up to SOCK_MAXADDRLEN (255); lockdown_connect passes 210 for an AF_UNIX path.
    if (!addr || len > 255) return false;
    if (len > sizeof out) len = sizeof out;
    memset(&out, 0, sizeof out);
    k.mem().read(addr, &out, len);
    olen = len;
#ifndef __APPLE__
    {
        uint8_t* raw = reinterpret_cast<uint8_t*>(&out);
        uint8_t dfam = raw[1];
        uint16_t lfam = dfam == 30 ? AF_INET6 : (uint16_t)dfam;
        out.ss_family = lfam;
    }
#endif
    if (out.ss_family != AF_UNIX) return true;
    sockaddr_un& u = (sockaddr_un&)out;
    char gp[105] = {};
    memcpy(gp, u.sun_path, std::min<size_t>(len > 2 ? len - 2 : 0, 104));
    std::string h = create ? k.vfs.resolve_write(gp, k.task().cwd) : k.vfs.resolve(gp, k.task().cwd);
    if (!k.vfs.overlay.empty() && h.rfind(k.vfs.overlay + "/", 0) == 0) h = h.substr(k.vfs.overlay.size() + 1);
    if (h.size() >= sizeof u.sun_path) {
        // A name not in the overlay resolves into the rootfs mount, whose host path can pass sun_path's 104
        // bytes (a long mount point, the iPhone app's container). Nothing listens there (a read-only image
        // has no sockets), so a missing one is ENOENT, as XNU says for a connect to a name with no socket
        // (clients such as iOS 3 lockdown_connect retry on that, not on EINVAL).
        struct stat st;
        if (!create && stat(h.c_str(), &st) != 0) { if (err) *err = ENOENT; return false; }
        fprintf(stderr, "[net] AF_UNIX path too long: %s\n", h.c_str());
        return false;
    }
    memset(u.sun_path, 0, sizeof u.sun_path);
    memcpy(u.sun_path, h.c_str(), h.size());
#ifdef __APPLE__
    u.sun_len = (uint8_t)(2 + h.size() + 1);
    olen = u.sun_len;
#else   // web: no sun_len in the host struct (AF_UNIX names move to hostio's namespace, Phase 6)
    olen = (socklen_t)(2 + h.size() + 1);
#endif
    if (k.trace) fprintf(stderr, "[net] %d AF_UNIX %s -> %s\n", k.task().pid, gp, h.c_str());
    return true;
}

void sa_out(Kernel& k, uint32_t addr, uint32_t lenp, const sockaddr_storage& sa, socklen_t len) {
    if (!addr || !lenp) return;
    uint32_t cap = k.mem().r32(lenp);
#ifndef __APPLE__
    sockaddr_storage tmp = sa;
    uint8_t* raw = reinterpret_cast<uint8_t*>(&tmp);
    uint16_t lfam = sa.ss_family;
    raw[0] = (uint8_t)std::min<socklen_t>(len, 255);
    raw[1] = lfam == AF_INET6 ? 30 : (uint8_t)lfam;
    k.mem().write(addr, &tmp, std::min<uint32_t>(cap, len));
#else
    k.mem().write(addr, &sa, std::min<uint32_t>(cap, len));
#endif
    k.mem().w32(lenp, len);
}

// Guest-visible SO_NOSIGPIPE (xnu SOF_NOSIGPIPE, default off). The host socket always has it on, so the
// host process never dies of SIGPIPE; the guest's choice is kept per host fd and decides whether EPIPE
// from send raises a guest SIGPIPE (xnu sendit). Reset whenever a socket is created or received.
std::mutex g_nsp_mu;
std::unordered_set<int> g_nsp;
bool nosigpipe_get(int hfd) { std::lock_guard<std::mutex> g(g_nsp_mu); return g_nsp.count(hfd) != 0; }
void nosigpipe_set(int hfd, bool on) { std::lock_guard<std::mutex> g(g_nsp_mu); if (on) g_nsp.insert(hfd); else g_nsp.erase(hfd); }
// AF_UNIX peer credentials. Every guest task lives in this one host process, so the host's
// LOCAL_PEERCRED / LOCAL_PEERPID name the emulator (host uid/pid), not the guest peer.
// On macOS, host_sockinfo() maps sockets via proc_pidfdinfo (soi_so / unsi_conn_so).
// On iOS (no <libproc.h>) and Linux, host_sockinfo() is unavailable, so without a fallback
// lockdownd receives the host app's PID on /var/run/lockdown.sock, fails csops(ENTITLEMENTS_BLOB),
// and rejects Setup.app's GetValue("BrickState") with GetProhibited -> "Connect to iTunes".
// Track AF_UNIX peer credentials portably by host fd (accept/connect/socketpair) and pending
// connect FIFO per bound AF_UNIX path so LOCAL_PEERPID/LOCAL_PEERCRED work identically on iOS,
// macOS, and Linux.
struct PeerCred { int pid; uint32_t euid, egid; };
std::mutex g_peer_mu;
std::unordered_map<uint64_t, PeerCred> g_peer;
std::unordered_map<int, PeerCred> g_fd_peer;
std::unordered_map<std::string, PeerCred> g_unix_bind_cred;
std::unordered_map<std::string, std::deque<PeerCred>> g_unix_pending;
std::string unix_sock_key(const sockaddr_storage& sa, socklen_t l) {
    if (sa.ss_family != AF_UNIX) return "";
    const auto& u = (const sockaddr_un&)sa;
    size_t off = offsetof(sockaddr_un, sun_path);
    if ((size_t)l <= off) return "";
    size_t maxn = std::min<size_t>((size_t)l - off, sizeof u.sun_path);
    size_t n = strnlen(u.sun_path, maxn);
    std::string p(u.sun_path, n);
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') p.erase(0, 2);
    if (p.empty()) return "";
    struct stat st{};
    if (stat(p.c_str(), &st) == 0) {
        char buf[64];
        snprintf(buf, sizeof buf, "ino:%llu:%llu", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
        return buf;
    }
    return p;
}
void note_peer(Kernel& k, int hfd) {
    uint64_t so = 0;
    if (!host_sockinfo(hfd, &so, nullptr) || !so) return;
    std::lock_guard<std::mutex> g(g_peer_mu);
    g_peer[so] = {k.task().pid, k.task().euid, k.task().egid};
}
void note_unix_bind(Kernel& k, const sockaddr_storage& sa, socklen_t l) {
    std::string key = unix_sock_key(sa, l);
    if (key.empty()) return;
    std::lock_guard<std::mutex> g(g_peer_mu);
    g_unix_bind_cred[key] = {k.task().pid, k.task().euid, k.task().egid};
    g_unix_pending[key].clear();
}
// Enqueue BEFORE hostio::connect() so a concurrent accept() thread never beats us to the FIFO.
std::string note_unix_connect_begin(Kernel& k, int hfd, const sockaddr_storage& sa, socklen_t l) {
    std::string key = unix_sock_key(sa, l);
    if (key.empty()) return "";
    PeerCred me{k.task().pid, k.task().euid, k.task().egid};
    std::lock_guard<std::mutex> g(g_peer_mu);
    auto& q = g_unix_pending[key];
    if (q.size() > 256) q.pop_front();
    q.push_back(me);
    auto bit = g_unix_bind_cred.find(key);
    if (bit != g_unix_bind_cred.end()) g_fd_peer[hfd] = bit->second;
    else g_fd_peer.erase(hfd);
    return key;
}
void note_unix_connect_abort(const std::string& key, int pid, int hfd) {
    if (key.empty()) return;
    std::lock_guard<std::mutex> g(g_peer_mu);
    g_fd_peer.erase(hfd);
    auto it = g_unix_pending.find(key);
    if (it == g_unix_pending.end()) return;
    for (auto rit = it->second.rbegin(); rit != it->second.rend(); ++rit) {
        if (rit->pid == pid) {
            it->second.erase(std::next(rit).base());
            break;
        }
    }
}
void note_unix_accept(int listen_hfd, int conn_hfd) {
    sockaddr_storage lsa{};
    socklen_t ll = sizeof lsa;
    if (hostio::getsockname(listen_hfd, (sockaddr*)&lsa, &ll) != 0 || lsa.ss_family != AF_UNIX) {
        std::lock_guard<std::mutex> g(g_peer_mu);
        g_fd_peer.erase(conn_hfd);
        return;
    }
    std::string key = unix_sock_key(lsa, ll);
    std::lock_guard<std::mutex> g(g_peer_mu);
    auto it = g_unix_pending.find(key);
    if (it != g_unix_pending.end() && !it->second.empty()) {
        g_fd_peer[conn_hfd] = it->second.front();
        it->second.pop_front();
    } else {
        g_fd_peer.erase(conn_hfd);
    }
}
void note_unix_pair(Kernel& k, int fd0, int fd1) {
    PeerCred me{k.task().pid, k.task().euid, k.task().egid};
    std::lock_guard<std::mutex> g(g_peer_mu);
    g_fd_peer[fd0] = me;
    g_fd_peer[fd1] = me;
}
// LOCAL_PEERCRED (1) / LOCAL_PEERPID (2) at SOL_LOCAL (0). False: not ours, use the host answer.
bool peer_opt(Kernel& k, int hfd, uint32_t opt, uint32_t optval, uint32_t optlen_p) {
    PeerCred pc{};
    bool found = false;
    uint64_t conn = 0;
    if (host_sockinfo(hfd, nullptr, &conn) && conn) {
        std::lock_guard<std::mutex> g(g_peer_mu);
        auto it = g_peer.find(conn);
        if (it != g_peer.end()) { pc = it->second; found = true; }
    }
    if (!found) {
        std::lock_guard<std::mutex> g(g_peer_mu);
        auto it = g_fd_peer.find(hfd);
        if (it != g_fd_peer.end()) { pc = it->second; found = true; }
    }
    if (!found) return false;
    uint32_t l = optlen_p ? k.mem().r32(optlen_p) : 0;
    if (opt == 1) {   // struct xucred: cr_version, cr_uid, short cr_ngroups, gid_t cr_groups[16] (76 bytes)
        uint8_t x[76] = {};
        uint32_t uid = pc.euid; uint16_t ng = 1;
        memcpy(x + 4, &uid, 4); memcpy(x + 8, &ng, 2); memcpy(x + 12, &pc.egid, 4);
        l = std::min<uint32_t>(l, sizeof x);
        if (optval && l) k.mem().write(optval, x, l);
    } else {
        int32_t v = pc.pid;
        l = std::min<uint32_t>(l, 4);
        if (optval && l) k.mem().write(optval, &v, l);
    }
    if (optlen_p) k.mem().w32(optlen_p, l);
    return true;
}

void host_nosigpipe(int hfd) {
    int one = 1;
    hostio::setsockopt(hfd, gabi::SOL_SOCKET_, gabi::SO_NOSIGPIPE_, &one, sizeof one);
    nosigpipe_set(hfd, false);
}
// sendto/sendmsg failed with `err`: EPIPE on a socket without guest SO_NOSIGPIPE raises SIGPIPE.
void sigpipe_on_epipe(Kernel& k, int hfd, int err) {
    if (err != EPIPE || nosigpipe_get(hfd)) return;
    std::lock_guard<std::mutex> g(k.ipc.mu);
    k.post_signal(k.task(), 13, nullptr, &k.thread());   // SIGPIPE
}

Ret sys_socket(Kernel& k, const uint32_t* a) {
    if (Ret r; net::socket_hook(k, (int)a[0], (int)a[1], (int)a[2], r)) {
        if (r.err == 0 && r.val >= 0) nosigpipe_set(k.hfd((uint32_t)r.val), false);
        return r;
    }
    int dom = (int)a[0];
#ifndef __APPLE__
    if (dom == 30) dom = AF_INET6;
#endif
    int s = hostio::socket(dom, (int)a[1], (int)a[2]);
    if (k.trace || s < 0) fprintf(stderr, "[net] %d socket(%u, %u, %u) = %d\n", k.task().pid, a[0], a[1], a[2], s);
    else if ((dom == AF_INET || dom == AF_INET6) && is_net_diag_exe(k.task().exe) &&
             k.task().exe.find("configd") == std::string::npos) {
        static std::atomic<int> ns_log{0};
        if (ns_log.fetch_add(1) < 32)
            fprintf(stderr, "[net-s] pid=%d sock(%d,%u,%u)=%d\n", k.task().pid, dom, a[1], a[2], s);
    }
    if (s < 0) return Ret::fail(errno);
    { std::lock_guard<std::mutex> g(g_peer_mu); g_fd_peer.erase(s); }
    host_nosigpipe(s);
    return Ret::ok(k.new_fd(s));
}

Ret sys_bind(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    sockaddr_storage sa;
    socklen_t l;
    if (!sa_in(k, a[1], a[2], sa, l, true)) return Ret::fail(EINVAL);
    net::rewrite_bind(&sa, l);
    uint16_t want_port = 0;
    if (sa.ss_family == AF_INET) want_port = ntohs(((sockaddr_in*)&sa)->sin_port);
    else if (sa.ss_family == AF_INET6) want_port = ntohs(((sockaddr_in6*)&sa)->sin6_port);
    int r = hostio::bind(s, (sockaddr*)&sa, l);
    if (r == 0 && sa.ss_family == AF_UNIX) note_unix_bind(k, sa, l);
    // The guest's fixed ports share the host's port space: on an iPhone host, its own lockdownd holds
    // 62078 (iPhone OS 1.x lockdownd exits when its bind fails), and on a Mac another emulator may. The
    // guest owns its whole port space, so take any free port instead; record guest->host port mapping
    // so host tools (IPA installer / lockdown client) can connect directly to guest lockdownd.
    if (r < 0 && errno == EADDRINUSE && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6)) {
        uint16_t* port = sa.ss_family == AF_INET ? &((sockaddr_in*)&sa)->sin_port : &((sockaddr_in6*)&sa)->sin6_port;
        if (*port) {
            unsigned want = ntohs(*port);
            *port = 0;
            r = hostio::bind(s, (sockaddr*)&sa, l);
            fprintf(stderr, "[net] %d bind: port %u in use on the host; %s\n", k.task().pid, want, r == 0 ? "bound to a free port" : strerror(errno));
        }
    }
    if (r == 0 && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6)) {
        sockaddr_storage bound{};
        socklen_t bl = sizeof bound;
        if (getsockname(s, (sockaddr*)&bound, &bl) == 0) {
            uint16_t actual = (bound.ss_family == AF_INET)
                ? ntohs(((sockaddr_in*)&bound)->sin_port)
                : (bound.ss_family == AF_INET6 ? ntohs(((sockaddr_in6*)&bound)->sin6_port) : 0);
            if (actual) {
                uint16_t gport = want_port ? want_port : actual;
                std::lock_guard<std::mutex> lk(g_port_map_mu);
                if (bound.ss_family == AF_INET) g_guest_port_v4[gport] = actual;
                else if (bound.ss_family == AF_INET6) g_guest_port_v6[gport] = actual;
                if (want_port == 62078)
                    fprintf(stderr, "[net] %d guest lockdownd port 62078 -> host %s port %u\n",
                            k.task().pid, bound.ss_family == AF_INET ? "IPv4" : "IPv6", actual);
            }
        }
    }
    if (k.trace || r < 0) fprintf(stderr, "[net] %d bind -> %d %s\n", k.task().pid, r, r < 0 ? strerror(errno) : "");
    return r < 0 ? Ret::fail(errno) : Ret::ok(0);
}

Ret sys_connect(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    sockaddr_storage sa;
    socklen_t l;
    if (int e; !sa_in(k, a[1], a[2], sa, l, false, &e)) return Ret::fail(e);
    if (Ret rr; net::connect_hook(k, a[0], &sa, l, rr)) return rr;   // PF_SYSTEM kernel controls (net/)
    net::rewrite_connect(&sa, l);
    // If a guest fixed port (e.g. lockdownd 62078) collided on the host and was rebound to a free
    // host port in sys_bind, redirect guest loopback connections to that remapped host port.
    if (sa.ss_family == AF_INET) {
        auto* s4 = (sockaddr_in*)&sa;
        uint32_t ip = ntohl(s4->sin_addr.s_addr);
        if (ip == INADDR_LOOPBACK) {
            uint16_t p = ntohs(s4->sin_port);
            uint16_t mapped = guest_tcp_port_lookup(p);
            if (mapped && mapped != p) s4->sin_port = htons(mapped);
        }
    } else if (sa.ss_family == AF_INET6) {
        auto* s6 = (sockaddr_in6*)&sa;
        if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr)) {
            uint16_t p = ntohs(s6->sin6_port);
            uint16_t mapped = guest_tcp_port_lookup(p);
            if (mapped && mapped != p) s6->sin6_port = htons(mapped);
        }
    }
    std::string unix_key;
    if (sa.ss_family == AF_UNIX) unix_key = note_unix_connect_begin(k, s, sa, l);
    int r = hostio::connect(s, (sockaddr*)&sa, l);
    const int err = r < 0 ? errno : 0;
    net::log_connect(k.task().pid, &sa, l, r, err);
    if ((r == 0 || err == EINPROGRESS) && sa.ss_family == AF_UNIX) {
        note_peer(k, s);
    } else if (!unix_key.empty()) {
        note_unix_connect_abort(unix_key, k.task().pid, s);
    }
    if (k.trace || r < 0) fprintf(stderr, "[net] %d connect(family %d) -> %d %s\n", k.task().pid, sa.ss_family, r, r < 0 ? strerror(err) : "");
    else if (sa.ss_family == AF_UNIX && is_net_diag_exe(k.task().exe)) {
        const auto& u = (const sockaddr_un&)sa;
        if (strstr(u.sun_path, "mDNS") || strstr(u.sun_path, "captive") || strstr(u.sun_path, "configd") || strstr(u.sun_path, "network")) {
            static std::atomic<int> uc_log{0};
            if (uc_log.fetch_add(1) < 24)
                fprintf(stderr, "[net-uc] pid=%d %s -> %d %s\n", k.task().pid, u.sun_path, r, r < 0 ? strerror(err) : "ok");
        }
    } else if ((sa.ss_family == AF_INET || sa.ss_family == AF_INET6) && is_net_diag_exe(k.task().exe)) {
        static std::atomic<int> ic_log{0};
        if (ic_log.fetch_add(1) < 24)
            fprintf(stderr, "[net-ic] pid=%d fam=%d -> %d %s\n", k.task().pid, sa.ss_family, r, r < 0 ? strerror(err) : "ok");
    }
    return r < 0 ? Ret::fail(err) : Ret::ok(0);
}

Ret sys_listen(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    return hostio::listen(s, (int)a[1]) < 0 ? Ret::fail(errno) : Ret::ok(0);
}

Ret sys_accept(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    sockaddr_storage sa{};
    socklen_t l = sizeof sa;
    int c = hostio::accept(s, (sockaddr*)&sa, &l);
    if (c < 0) return Ret::fail(errno);
    host_nosigpipe(c);
    note_peer(k, c);   // the connector asking LOCAL_PEERCRED sees the acceptor
    note_unix_accept(s, c);
    sa_out(k, a[1], a[2], sa, l);
    return Ret::ok(k.new_fd(c));
}

Ret sys_socketpair(Kernel& k, const uint32_t* a) {
    int sv[2];
    if (hostio::socketpair((int)a[0], (int)a[1], (int)a[2], sv) < 0) return Ret::fail(errno);
    host_nosigpipe(sv[0]); host_nosigpipe(sv[1]);
    if (a[0] == AF_UNIX) { note_peer(k, sv[0]); note_peer(k, sv[1]); note_unix_pair(k, sv[0], sv[1]); }
    uint32_t g[2] = {(uint32_t)k.new_fd(sv[0]), (uint32_t)k.new_fd(sv[1])};
    k.mem().write(a[3], g, 8);
    return Ret::ok(0);
}

Ret sys_pipe(Kernel& k, const uint32_t*) {
    int p[2];
    if (hostio::pipe(p) < 0) return Ret::fail(errno);
    int r = k.new_fd(p[0]), w = k.new_fd(p[1]);
    return Ret::ok64((int64_t)(uint32_t)r | ((int64_t)(uint32_t)w << 32));   // fds in r0, r1
}

Ret sys_shutdown(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    return hostio::shutdown(s, (int)a[1]) < 0 ? Ret::fail(errno) : Ret::ok(0);
}

// xnu 2107 SOL_SOCKET options newer than the host may know (traffic class, defunct, opportunistic,
// flush, recv-anyif, ...): the host answers ENOPROTOOPT, xnu 2107 accepts them.
bool xnu_only_sockopt(int level, int opt) {
    return level == gabi::SOL_SOCKET_ && ((opt >= 0x1086 && opt <= 0x1088) || (opt >= 0x1100 && opt <= 0x1105) || opt == 0x1108 || opt == 0x1118);
}

Ret sys_setsockopt(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    if (a[4] > (1u << 20)) return Ret::fail(EINVAL);
    std::vector<uint8_t> v(a[4]);
    if (a[4] && !k.mem().read(a[3], v.data(), a[4])) return Ret::fail(EFAULT);
    if (a[1] == 0xffff && a[2] == gabi::SO_NOSIGPIPE_) {   // kept in the guest view only, see nosigpipe_get
        if (a[4] < 4) return Ret::fail(EINVAL);
        int32_t on;
        memcpy(&on, v.data(), 4);
        nosigpipe_set(s, on != 0);
        return Ret::ok(0);
    }
    // IP_BOUND_IF (IPPROTO_IP 25) / IP_MULTICAST_IFINDEX (IPPROTO_IP 66) / IPV6_BOUND_IF (IPPROTO_IPV6 125)
    // carry a guest interface index. Guest en0 is index 2, which on the host is some other interface or
    // nonexistent (mDNSResponder failed with EADDRNOTAVAIL in boot21.log:1344,1362). Guest lo0 (1) is host
    // lo0; any other index means our en0 (or 0 = default): accept it without binding.
    if (((a[1] == 0 && (a[2] == 25 || a[2] == 66)) || (a[1] == 41 && a[2] == 125)) && a[4] >= 4) {
        uint32_t idx;
        memcpy(&idx, v.data(), 4);
        if (net::config().trace) fprintf(stderr, "[net] %d setsockopt(%u, %s %u)%s\n", k.task().pid, a[1], a[2] == 66 ? "MULTICAST_IFINDEX" : "BOUND_IF", idx, idx != 1 ? " -> not bound on host" : "");
        if (idx != 1) return Ret::ok(0);
    }
    // IP_MULTICAST_IF (9) / IP_ADD_MEMBERSHIP (12) / IP_DROP_MEMBERSHIP (13) carry en0's fake guest
    // address (192.168.2.2), which does not exist on the host (boot21.log:1308,1340,1341,1345 ->
    // EADDRNOTAVAIL). Rewrite config().addr to INADDR_ANY (0) so the host uses its default interface.
    if (net::enabled() && a[1] == 0) {
        const uint32_t guest_be = htonl(net::config().addr);
        if (a[2] == 9 && a[4] >= 4) {
            uint32_t addr_be;
            memcpy(&addr_be, v.data(), 4);
            if (addr_be == guest_be) memset(v.data(), 0, 4);
        } else if ((a[2] == 12 || a[2] == 13) && a[4] >= 8) {
            uint32_t if_be;
            memcpy(&if_be, v.data() + 4, 4);
            if (if_be == guest_be) memset(v.data() + 4, 0, 4);
        }
    }
    int r;
#ifndef __APPLE__
    auto darwin_to_linux_sockopt = [](int lvl, int opt, int& hlvl, int& hopt) -> int {
        // returns: 1 = mapped, 0 = accept as no-op (Darwin-only), -1 = pass through
        if (lvl == 0xffff) {
            hlvl = SOL_SOCKET;
            switch (opt) {
            case 0x0001: hopt = SO_DEBUG; return 1;
            case 0x0004: hopt = SO_REUSEADDR; return 1;
            case 0x0008: hopt = SO_KEEPALIVE; return 1;
            case 0x0010: hopt = SO_DONTROUTE; return 1;
            case 0x0020: hopt = SO_BROADCAST; return 1;
            case 0x0080: hopt = SO_LINGER; return 1;
            case 0x0100: hopt = SO_OOBINLINE; return 1;
            case 0x0200: hopt = SO_REUSEPORT; return 1;
            case 0x1001: hopt = SO_SNDBUF; return 1;
            case 0x1002: hopt = SO_RCVBUF; return 1;
            case 0x1003: hopt = SO_SNDLOWAT; return 1;
            case 0x1004: hopt = SO_RCVLOWAT; return 1;
            case 0x1005: hopt = SO_SNDTIMEO; return 1;
            case 0x1006: hopt = SO_RCVTIMEO; return 1;
            case 0x1007: hopt = SO_ERROR; return 1;
            case 0x1008: hopt = SO_TYPE; return 1;
            default: return 0;  // Darwin-only SOL_SOCKET option (SO_TIMESTAMP, SO_NOSIGPIPE, SO_NECP_*, etc.)
            }
        }
        if (lvl == 0 /* IPPROTO_IP */) {
            hlvl = IPPROTO_IP;
            switch (opt) {
            case 9: hopt = IP_MULTICAST_IF; return 1;
            case 12: hopt = IP_ADD_MEMBERSHIP; return 1;
            case 13: hopt = IP_DROP_MEMBERSHIP; return 1;
            case 66: return 0;  // IP_MULTICAST_IFINDEX (Darwin-only)
            default: break;
            }
        }
        if (lvl == 41 /* IPPROTO_IPV6 */ && opt == 27 /* IPV6_V6ONLY on Darwin */) {
            hlvl = IPPROTO_IPV6; hopt = IPV6_V6ONLY; return 1;
        }
        hlvl = lvl; hopt = opt; return -1;
    };
#endif
    if (a[1] == 0xffff && (a[2] == 0x1005 || a[2] == 0x1006)) {   // SO_SNDTIMEO / SO_RCVTIMEO
        if (a[4] != 8 && a[4] != 16) return Ret::fail(EINVAL);
        struct timeval tv{};
        if (a[4] == 16 && k.mem().is64) {
            int64_t sec = 0; int32_t usec = 0;
            memcpy(&sec, v.data(), 8); memcpy(&usec, v.data() + 8, 4);
            tv.tv_sec = (time_t)sec; tv.tv_usec = usec;
        } else {
            int32_t tv32[2];
            memcpy(tv32, v.data(), 8);
            tv.tv_sec = tv32[0]; tv.tv_usec = tv32[1];
        }
#ifdef __APPLE__
        r = hostio::setsockopt(s, gabi::SOL_SOCKET_, (int)a[2], &tv, sizeof tv);
#else
        r = hostio::setsockopt(s, SOL_SOCKET, a[2] == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, sizeof tv);
#endif
    } else {
#ifdef __APPLE__
        r = hostio::setsockopt(s, (int)a[1], (int)a[2], v.data(), (socklen_t)a[4]);
#else
        int hlvl = (int)a[1], hopt = (int)a[2];
        int m = darwin_to_linux_sockopt((int)a[1], (int)a[2], hlvl, hopt);
        if (m == 0) return Ret::ok(0);
        r = hostio::setsockopt(s, hlvl, hopt, v.data(), (socklen_t)a[4]);
#endif
    }
    if (r >= 0) return Ret::ok(0);
    int e = errno;
    if (k.trace) fprintf(stderr, "[net] setsockopt(%u, %u) -> %s\n", a[1], a[2], strerror(e));
    if (e == ENOPROTOOPT && xnu_only_sockopt((int)a[1], (int)a[2])) return Ret::ok(0);
    // SO_DELEGATED / SO_DELEGATED_UUID / SO_NECP_ATTRIBUTES: a process acting for another (WebKit networking
    // for Safari) tags its sockets, the dns_sd connection to mDNSResponder included. The host refuses them on its
    // own sockets (not entitled: EINVAL/EPERM) and libdns_sd then fails every lookup. Not modeled: accepted.
    if (profile::ios8plus() && a[1] == 0xffff && a[2] >= 0x1107 && a[2] <= 0x1109) return Ret::ok(0);
    // Emulated PF_ROUTE / PF_SYSTEM sockets sit on a host datagram stand-in that rejects options the real
    // protocol accepts: the guest sees success (no option state is kept).
    if (auto f = k.task().fds.get((int)a[0]); f && f->net) return Ret::ok(0);
    if (!k.trace && is_net_diag_exe(k.task().exe)) {
        static std::atomic<int> so_err_log{0};
        if (so_err_log.fetch_add(1) < 32)
            fprintf(stderr, "[net-so] pid=%d lvl=0x%x opt=0x%x -> %d %s\n", k.task().pid, a[1], a[2], e, strerror(e));
    }
    return Ret::fail(e);
}

Ret sys_getsockopt(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    if (a[1] == 0 && (a[2] == 1 || a[2] == 2) && peer_opt(k, s, a[2], a[3], a[4])) return Ret::ok(0);
    // XNU IPPROTO_TCP (6) opt 0x204 (TCP_PEER_PID / peer_is_safe): iOS 12 lockdownd checks
    // getsockopt(fd, IPPROTO_TCP, 0x204, &pid, &len) == 0 && pid == 0 on loopback TCP (62078)
    // to verify the peer is kernel usbmux. Return pid=0 for loopback peers so host tools
    // (IPA installer / USB mux bridge) can talk to guest lockdownd on 62078.
    if (a[1] == 6 && a[2] == 0x204) {
        sockaddr_storage psa{};
        socklen_t pl = sizeof psa;
        if (hostio::getpeername(s, (sockaddr*)&psa, &pl) == 0 &&
            ((psa.ss_family == AF_INET && ntohl(((sockaddr_in*)&psa)->sin_addr.s_addr) == INADDR_LOOPBACK) ||
             (psa.ss_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((sockaddr_in6*)&psa)->sin6_addr)))) {
            int32_t pid = 0;
            socklen_t l = a[4] ? std::min<socklen_t>(k.mem().r32(a[4]), 4) : 4;
            if (a[3] && l) k.mem().write(a[3], &pid, l);
            if (a[4]) k.mem().w32(a[4], l);
            return Ret::ok(0);
        }
    }
    socklen_t l = a[4] ? k.mem().r32(a[4]) : 0;
    if (a[1] == 0xffff && a[2] == gabi::SO_NOSIGPIPE_) {   // the guest's own setting, not the host's forced 1
        int32_t v = nosigpipe_get(s) ? 1 : 0;
        l = std::min<socklen_t>(l, 4);
        if (a[3] && l) k.mem().write(a[3], &v, l);
        if (a[4]) k.mem().w32(a[4], l);
        return Ret::ok(0);
    }
    if (a[1] == 0xffff && (a[2] == 0x1005 || a[2] == 0x1006) && l >= 8) {   // SO_SNDTIMEO / SO_RCVTIMEO: 32-bit timeval
        struct timeval tv = {};
        socklen_t tl = sizeof tv;
        if (hostio::getsockopt(s, gabi::SOL_SOCKET_, (int)a[2], &tv, &tl) < 0) return Ret::fail(errno);
        int32_t tv32[2] = {(int32_t)tv.tv_sec, (int32_t)tv.tv_usec};
        if (a[3]) k.mem().write(a[3], tv32, 8);
        k.mem().w32(a[4], 8);
        return Ret::ok(0);
    }
    std::vector<uint8_t> v(l + 16);
    if (hostio::getsockopt(s, (int)a[1], (int)a[2], v.data(), &l) < 0) return Ret::fail(errno);
    if (a[3]) k.mem().write(a[3], v.data(), l);
    if (a[4]) k.mem().w32(a[4], l);
    return Ret::ok(0);
}

Ret do_name(Kernel& k, const uint32_t* a, bool peer) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    sockaddr_storage sa{};
    socklen_t l = sizeof sa;
    if ((peer ? hostio::getpeername(s, (sockaddr*)&sa, &l) : hostio::getsockname(s, (sockaddr*)&sa, &l)) < 0) return Ret::fail(errno);
    if (!peer) net::rewrite_local(&sa, l);
    sa_out(k, a[1], a[2], sa, l);
    return Ret::ok(0);
}
Ret sys_getsockname(Kernel& k, const uint32_t* a) { return do_name(k, a, false); }
Ret sys_getpeername(Kernel& k, const uint32_t* a) { return do_name(k, a, true); }

// sendto(s, buf, len, flags, to, tolen)
Ret sys_sendto(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    if (Ret r; net::write_hook(k, a[0], a[1], a[2], r)) return r;
    sockaddr_storage sa;
    socklen_t l = 0;
    bool has = a[4] && sa_in(k, a[4], a[5], sa, l, false);
    if (has) net::rewrite_connect(&sa, l);
    mem::GuestSpan buf(k.mem(), a[1], a[2], true, false);
    // Debug knob: IOSUSER_DUMP_SYSLOG=1 prints every sendto payload (asl/syslog lines) as text.
    static const bool dump_sl = getenv("IOSUSER_DUMP_SYSLOG") != nullptr;
    if ((dump_sl || k.task().exe.find("backboardd") != std::string::npos) && a[2]) {
        std::string t((const char*)buf.data(), std::min<uint32_t>(a[2], 600));
        for (char& c : t) if ((unsigned char)c < 32) c = ' ';
        fprintf(stderr, "[syslog %d] %s\n", k.task().pid, t.c_str());
    } else if (is_net_diag_exe(k.task().exe) && a[2] && (!has || sa.ss_family == AF_UNIX)) {
        size_t lim = std::min<uint32_t>(a[2], 400);
        bool any_nonspace = false, binary = false;
        for (size_t i = 0; i < lim; i++) {
            unsigned char c = ((const unsigned char*)buf.data())[i];
            if (c >= 33 && c < 127) any_nonspace = true;
            else if (c < 9 || (c > 13 && c < 32) || c >= 127) binary = true;
        }
        if (any_nonspace) {
            static std::atomic<int> net_sl_log{0};
            if (net_sl_log.fetch_add(1) < 40) {
                std::string t((const char*)buf.data(), lim);
                for (char& c : t) if ((unsigned char)c < 32 || (unsigned char)c >= 127) c = '.';
                if (binary) {
                    char hx[48] = {};
                    size_t n = std::min<size_t>(lim, 12), p = 0;
                    for (size_t i = 0; i < n; i++) p += (size_t)snprintf(hx + p, sizeof hx - p, "%02x", ((const unsigned char*)buf.data())[i]);
                    fprintf(stderr, "[syslog-net %d] [%s] %s\n", k.task().pid, hx, t.c_str());
                } else {
                    fprintf(stderr, "[syslog-net %d] %s\n", k.task().pid, t.c_str());
                }
            }
        }
    }
    static const bool logEcho = getenv("IOSUSER_ECHO_ASL") != nullptr;   // syslog datagrams (iPhone OS 2 syslog()); README debug aids
    if (logEcho && a[2] > 3 && ((const char*)buf.data())[0] == '<') {
        // Cap identical syslog echoes at 3: a guest assertion loop otherwise
        // floods boot.log (91k assertion lines, run #105).
        static std::unordered_map<size_t,int> seen;
        size_t h = std::hash<std::string>{}(std::string((const char*)buf.data(), std::min<uint32_t>(a[2],256)));
        if (seen[h]++ < 3)
            fprintf(stderr, "[syslog %d] %.*s\n", k.task().pid, (int)std::min<uint32_t>(a[2], 1024), (const char*)buf.data());
    }
    int sfl = (int)a[3];
#ifndef __APPLE__
    // On Darwin, AF_UNIX SOCK_DGRAM sendto never blocks when the peer queue is full (returns ENOBUFS);
    // on Linux it blocks forever if syslogd/reader is stopped, deadlocking launchd in __simple_asl_send!
    bool unix_dgram = false;
    {
        int stype = 0; socklen_t sl = sizeof(stype);
        sockaddr_storage lsa{}; socklen_t ll = sizeof(lsa);
        if (getsockopt(s, SOL_SOCKET, SO_TYPE, &stype, &sl) == 0 && stype == SOCK_DGRAM &&
            ((has && sa.ss_family == AF_UNIX) || (getsockname(s, (sockaddr*)&lsa, &ll) == 0 && lsa.ss_family == AF_UNIX))) {
            unix_dgram = true;
            sfl |= MSG_DONTWAIT;
        }
    }
#endif
    ssize_t n = hostio::sendto(s, buf.data(), a[2], sfl, has ? (sockaddr*)&sa : nullptr, has ? l : 0);
    if (has && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6)) {
        const uint8_t* p = (const uint8_t*)&sa;
        uint16_t port = (uint16_t)(p[2] << 8 | p[3]);
        static std::atomic<int> st_log{0}, st53_log{0};
        if ((port == 53 ? st53_log.fetch_add(1) < 24 : st_log.fetch_add(1) < 16)) {
            fprintf(stderr, "[net-tx] pid=%d sendto fam=%d port=%u len=%u -> %zd%s%s\n",
                    k.task().pid, sa.ss_family, port, a[2], n, n < 0 ? " " : "", n < 0 ? strerror(errno) : "");
        }
    }
    if (n < 0) {
        int e = errno;
#ifndef __APPLE__
        if (unix_dgram && (e == EAGAIN || e == EWOULDBLOCK)) e = ENOBUFS;
#endif
        if (has && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6) && e != EAGAIN && e != EWOULDBLOCK && e != ENOBUFS) {
            static std::atomic<int> st_err_log{0};
            if (st_err_log.fetch_add(1) < 16)
                fprintf(stderr, "[net] %d sendto(fam %d) -> %d %s\n", k.task().pid, sa.ss_family, e, strerror(e));
        }
        sigpipe_on_epipe(k, s, e);
        return Ret::fail(e);
    }
    return Ret::ok(n);
}

// recvfrom(s, buf, len, flags, from, fromlenp)
Ret sys_recvfrom(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    sockaddr_storage sa{};
    socklen_t l = sizeof sa;
    mem::GuestSpan buf(k.mem(), a[1], a[2], false, true);
    ssize_t n = hostio::recvfrom(s, buf.data(), a[2], (int)a[3], (sockaddr*)&sa, &l);
    if (n < 0) return Ret::fail(errno);
    net::rewrite_from(&sa, l);   // DNS answer from the host's current server: the source the guest asked
    if (n > 0) n = (ssize_t)net::dns_reply(k.task().pid, (uint8_t*)buf.data(), (size_t)n, a[2], &sa, l);   // update hosts: NXDOMAIN
    buf.done(n);   // soft-MMU GuestSpan is a bounce buffer: copy the data back (no-op for the native direct mapping)
    if (a[4]) sa_out(k, a[4], a[5], sa, l);
    return Ret::ok(n);
}

// msghdr (ILP32): {name, namelen, iov, iovlen, control, controllen, flags}. cmsghdr {len, level,
// type} is 12 bytes with 4-byte alignment on both sides, so control data copies as is, except
// SCM_RIGHTS fds.
struct GMsg { uint32_t name, namelen, iov, iovlen, control, controllen; int32_t flags; };
// LP64 (arm64) msghdr: {u64 name; u32 namelen; u64 iov; i32 iovlen; u64 control; u32 controllen; i32 flags}, 48 bytes.
// Pointers are window addresses: the low 32 bits are the offset.
struct GMsg64 { uint64_t name; uint32_t namelen, pad0; uint64_t iov; int32_t iovlen, pad1; uint64_t control; uint32_t controllen; int32_t flags; };
static_assert(sizeof(GMsg64) == 48, "LP64 msghdr");
bool read_msg(Kernel& k, uint32_t at, GMsg& g) {
    if (!k.mem().is64) return k.mem().read(at, &g, sizeof g);
    GMsg64 w;
    if (!k.mem().read(at, &w, sizeof w)) return false;
    g = {(uint32_t)w.name, w.namelen, (uint32_t)w.iov, (uint32_t)w.iovlen, (uint32_t)w.control, w.controllen, w.flags};
    return true;
}
// recvmsg's write-back: namelen, controllen, flags only (pointers unchanged).
void write_msg(Kernel& k, uint32_t at, const GMsg& g) {
    if (!k.mem().is64) { k.mem().write(at, &g, sizeof g); return; }
    k.mem().write(at + offsetof(GMsg64, namelen), &g.namelen, 4);
    k.mem().write(at + offsetof(GMsg64, controllen), &g.controllen, 4);
    k.mem().write(at + offsetof(GMsg64, flags), &g.flags, 4);
}

// Host iovecs over guest buffers; `sp` keeps the spans alive across the host call (out: the
// caller hands the received byte count to iovs_done).
std::vector<iovec> iovs(Kernel& k, uint32_t iov, uint32_t n, std::vector<mem::GuestSpan>& sp, bool out) {
    std::vector<iovec> v(n);
    sp.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t b, l;
        abi64::iov_at(k.mem(), iov, i, b, l);
        sp.emplace_back(k.mem(), b, l, !out, out);
        v[i] = {sp.back().data(), l};
    }
    return v;
}
void iovs_done(std::vector<mem::GuestSpan>& sp, const std::vector<iovec>& v, ssize_t n) {
    for (size_t i = 0, left = n > 0 ? (size_t)n : 0; i < sp.size(); i++) { size_t c = std::min(left, v[i].iov_len); sp[i].done((long)c); left -= c; }
}

Ret sys_sendmsg(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    GMsg g;
    if (!read_msg(k, a[1], g)) return Ret::fail(EFAULT);
    msghdr m{};
    sockaddr_storage sa;
    socklen_t l;
    if (g.name && sa_in(k, g.name, g.namelen, sa, l, false)) { net::rewrite_connect(&sa, l); m.msg_name = &sa; m.msg_namelen = l; }
    std::vector<mem::GuestSpan> sp;
    auto v = iovs(k, g.iov, g.iovlen, sp, false);
    m.msg_iov = v.data();
    m.msg_iovlen = (int)g.iovlen;
    std::vector<uint8_t> ctl(g.controllen);
    if (g.controllen) {
        k.mem().read(g.control, ctl.data(), g.controllen);
        for (cmsghdr* c = (cmsghdr*)ctl.data(); (uint8_t*)c + sizeof(cmsghdr) <= ctl.data() + ctl.size() && c->cmsg_len >= sizeof(cmsghdr);
             c = (cmsghdr*)((uint8_t*)c + ((c->cmsg_len + 3) & ~3u))) {
            if (c->cmsg_level == gabi::SOL_SOCKET_ && c->cmsg_type == gabi::SCM_RIGHTS_) {
                int* fds = (int*)CMSG_DATA(c);
                size_t n = (c->cmsg_len - sizeof(cmsghdr)) / 4;
                for (size_t i = 0; i < n; i++) {
                    int h = k.hfd((uint32_t)fds[i]);
                    if (k.trace) fprintf(stderr, "[net] %d SCM_RIGHTS send guest fd %d (host %d)\n", k.task().pid, fds[i], h);
                    if (h < 0) return Ret::fail(EBADF);
                    fds[i] = h;
                }
            }
        }
        m.msg_control = ctl.data();
        m.msg_controllen = g.controllen;
    }
    ssize_t n = hostio::sendmsg(s, &m, (int)a[2]);
    if (m.msg_name && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6)) {
        const uint8_t* p = (const uint8_t*)&sa;
        uint16_t port = (uint16_t)(p[2] << 8 | p[3]);
        static std::atomic<int> sm_log{0}, sm53_log{0};
        if ((port == 53 ? sm53_log.fetch_add(1) < 24 : sm_log.fetch_add(1) < 16)) {
            fprintf(stderr, "[net-tx] pid=%d sendmsg fam=%d port=%u iov=%u -> %zd%s%s\n",
                    k.task().pid, sa.ss_family, port, g.iovlen, n, n < 0 ? " " : "", n < 0 ? strerror(errno) : "");
        }
    }
    if (n < 0) {
        int e = errno;
        if (m.msg_name && (sa.ss_family == AF_INET || sa.ss_family == AF_INET6) && e != EAGAIN && e != EWOULDBLOCK && e != ENOBUFS) {
            static std::atomic<int> sm_err_log{0};
            if (sm_err_log.fetch_add(1) < 16)
                fprintf(stderr, "[net] %d sendmsg(fam %d) -> %d %s\n", k.task().pid, sa.ss_family, e, strerror(e));
        }
        sigpipe_on_epipe(k, s, e);
        return Ret::fail(e);
    }
    return Ret::ok(n);
}

Ret sys_recvmsg(Kernel& k, const uint32_t* a) {
    int s = k.hfd(a[0]);
    if (s < 0) return Ret::fail(EBADF);
    GMsg g;
    if (!read_msg(k, a[1], g)) return Ret::fail(EFAULT);
    msghdr m{};
    sockaddr_storage sa{};
    m.msg_name = &sa;   // always: dns_reply needs the source (written back only if the guest asked)
    m.msg_namelen = sizeof sa;
    std::vector<mem::GuestSpan> sp;
    auto v = iovs(k, g.iov, g.iovlen, sp, true);
    m.msg_iov = v.data();
    m.msg_iovlen = (int)g.iovlen;
    std::vector<uint8_t> ctl(g.controllen + 64);
    if (g.controllen) { m.msg_control = ctl.data(); m.msg_controllen = g.controllen; }
    ssize_t n = hostio::recvmsg(s, &m, (int)a[2]);
    if (n >= 0) net::rewrite_from(&sa, m.msg_namelen);
    if (n > 0 && g.iovlen && (size_t)n <= v[0].iov_len)   // one-buffer datagram (mDNSResponder): update hosts -> NXDOMAIN
        n = (ssize_t)net::dns_reply(k.task().pid, (uint8_t*)v[0].iov_base, (size_t)n, v[0].iov_len, &sa, m.msg_namelen);
    iovs_done(sp, v, n);
    if (n < 0) return Ret::fail(errno);
    if (k.trace && getenv("IOSUSER_DUMP_SOCK") && g.iovlen) {   // first bytes received (launch_msg replies)
        fprintf(stderr, "[net] %d recvmsg %zd:", k.task().pid, n);
        for (ssize_t i = 0; i < n && i < 96 && i < (ssize_t)v[0].iov_len; i += 4) fprintf(stderr, " %08x", *(uint32_t*)((uint8_t*)v[0].iov_base + i));
        fprintf(stderr, "\n");
    }
    if (g.controllen && m.msg_controllen) {
        for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level == gabi::SOL_SOCKET_ && c->cmsg_type == gabi::SCM_RIGHTS_) {
                int* fds = (int*)CMSG_DATA(c);
                size_t cnt = (c->cmsg_len - sizeof(cmsghdr)) / 4;
                for (size_t i = 0; i < cnt; i++) {
                    nosigpipe_set(fds[i], false);   // a host dup: the guest flag does not travel
                    int gfd = k.new_fd(fds[i]);
                    if (k.trace) fprintf(stderr, "[net] %d SCM_RIGHTS recv host fd %d -> guest fd %d\n", k.task().pid, fds[i], gfd);
                    fds[i] = gfd;
                }
            }
        }
        k.mem().write(g.control, ctl.data(), m.msg_controllen);
    }
    g.controllen = m.msg_controllen;
    g.flags = m.msg_flags;
    if (g.name) {
        g.namelen = std::min<uint32_t>(g.namelen, m.msg_namelen);
        k.mem().write(g.name, &sa, g.namelen);
    }
    write_msg(k, a[1], g);
    return Ret::ok(n);
}

// poll over host fds; returns guest-visible revents. timeout_ms < 0 = forever.
// Waits in slices so exit and signal kicks are noticed even if the host call is not interrupted.
int poll_guest(Kernel& k, std::vector<pollfd>& p, int timeout_ms) {
#ifdef IOS_USER_COOPERATIVE
    // One park per syscall: hostio keeps the deadline in the syscall context across restarts, so a
    // 250 ms slice loop would spin forever on the first expired slice. Kicks end the park (EINTR).
    int r0 = hostio::poll(p.data(), (nfds_t)p.size(), timeout_ms);
    return r0 < 0 ? -errno : r0;
#endif
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        int slice = 250;
        if (timeout_ms >= 0) {
            int el = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            slice = std::min(slice, std::max(0, timeout_ms - el));
        }
        int r = hostio::poll(p.data(), (nfds_t)p.size(), slice);
        if (r != 0) return r < 0 ? -errno : r;
        if (k.task().exiting || k.thread().kicked) return -EINTR;
        if (timeout_ms >= 0 && slice < 250) return 0;
    }
}

// select(nfds, readfds, writefds, exceptfds, timeval*): implemented with host poll(), so host fd
// numbers above FD_SETSIZE are fine.
Ret select_impl(Kernel& k, const uint32_t* a, int64_t tmo_in, bool tmo_given) {
    int nfds = (int)a[0];
    if (nfds < 0) return Ret::fail(EINVAL);
    {   // xnu clamps nd to the fd table size ("forgiving")
        std::lock_guard<std::mutex> g(k.task().fds.mu);
        nfds = std::min<int>(nfds, (int)k.task().fds.v.size());
    }
    int64_t tmo = tmo_given ? tmo_in : -1;
    if (!tmo_given && a[4]) {   // itimerfix before anything else; seconds in 64-bit arithmetic
        int32_t tv[2];
        if (!abi64::read_tvs(k.mem(), a[4], tv, 1)) return Ret::fail(EFAULT);
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000) return Ret::fail(EINVAL);
        tmo = std::min<int64_t>((int64_t)tv[0] * 1000 + tv[1] / 1000, INT32_MAX);
    }
    uint32_t sets[3] = {a[1], a[2], a[3]};
    int words = (nfds + 31) / 32;
    std::vector<uint32_t> in[3];
    for (int s = 0; s < 3; s++) {
        in[s].assign(words, 0);
        if (sets[s] && words) k.mem().read(sets[s], in[s].data(), 4 * words);
    }
    std::vector<pollfd> p;
    std::vector<int> gfd;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (in[0][fd / 32] & (1u << (fd % 32))) ev |= POLLIN;
        if (in[1][fd / 32] & (1u << (fd % 32))) ev |= POLLOUT;
        if (in[2][fd / 32] & (1u << (fd % 32))) ev |= POLLPRI;
        if (!ev) continue;
        int h = k.hfd(fd);
        if (h < 0) return Ret::fail(EBADF);
        p.push_back({h, ev, 0});
        gfd.push_back(fd);
    }
    // Regular files and devices other than ttys are always ready under XNU select (seltrue). Darwin poll()
    // answers POLLNVAL for them (/dev/urandom: OpenSSL's RAND_poll selects on it before reading, and got
    // EBADF, so lockdownd's first-boot RSA key had no entropy), so they skip the host poll.
    std::vector<char> always(p.size(), 0);
    bool any_ready = false;
    for (size_t i = 0; i < p.size(); i++) {
        struct stat st;
        if (fstat(p[i].fd, &st) == 0 && (S_ISREG(st.st_mode) || (S_ISCHR(st.st_mode) && !isatty(p[i].fd)))) {
            always[i] = 1;
            any_ready = true;
        }
    }
    std::vector<pollfd> q;
    std::vector<size_t> qi;
    for (size_t i = 0; i < p.size(); i++) if (!always[i]) { q.push_back(p[i]); qi.push_back(i); }
    int r = 0;
    if (!q.empty() || !any_ready) r = poll_guest(k, q, any_ready ? 0 : (int)tmo);
    if (r < 0) return Ret::fail(-r);
    for (size_t j = 0; j < q.size(); j++) p[qi[j]].revents = q[j].revents;
    for (size_t i = 0; i < p.size(); i++) if (always[i]) p[i].revents = p[i].events & (POLLIN | POLLOUT);
    std::vector<uint32_t> out[3];
    for (int s = 0; s < 3; s++) out[s].assign(words, 0);
    int count = 0;
    for (size_t i = 0; i < p.size(); i++) {
        int fd = gfd[i];
        short re = p[i].revents;
        if (re & POLLNVAL) return Ret::fail(EBADF);   // closed under us: XNU select fails with EBADF
        if ((p[i].events & POLLIN) && (re & (POLLIN | POLLHUP | POLLERR))) { out[0][fd / 32] |= 1u << (fd % 32); count++; }
        if ((p[i].events & POLLOUT) && (re & (POLLOUT | POLLHUP | POLLERR))) { out[1][fd / 32] |= 1u << (fd % 32); count++; }
        if ((p[i].events & POLLPRI) && (re & POLLPRI)) { out[2][fd / 32] |= 1u << (fd % 32); count++; }
    }
    for (int s = 0; s < 3; s++)
        if (sets[s] && words) k.mem().write(sets[s], out[s].data(), 4 * words);
    return Ret::ok(count);
}

Ret sys_select(Kernel& k, const uint32_t* a) { return select_impl(k, a, -1, false); }

// pselect(nfds, readfds, writefds, exceptfds, timespec*, sigmask*): same fd sets as select,
// timeout is a timespec (sec/nsec). Signal mask is not applied (guest signals are delivered
// through the cooperative scheduler, not host signals), matching poll_guest slicing.
Ret sys_pselect(Kernel& k, const uint32_t* a) {
    int64_t tmo = -1;
    if (a[4]) {
        int32_t tv[2];
        if (!abi64::read_tvs(k.mem(), a[4], tv, 1)) return Ret::fail(EFAULT);
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000000) return Ret::fail(EINVAL);
        tmo = std::min<int64_t>((int64_t)tv[0] * 1000 + tv[1] / 1000000, INT32_MAX);
    }
    return select_impl(k, a, tmo, true);
}

// poll(fds, nfds, timeout_ms): struct pollfd {int fd; short events, revents} as on the host.
Ret sys_poll(Kernel& k, const uint32_t* a) {
    if (a[1] > 10240) return Ret::fail(EINVAL);   // xnu poll: nfds > OPEN_MAX
    std::vector<pollfd> p(a[1]);
    if (a[1] && !k.mem().read(a[0], p.data(), 8 * a[1])) return Ret::fail(EFAULT);
    std::vector<int> g(a[1]);
    for (uint32_t i = 0; i < a[1]; i++) {
        g[i] = p[i].fd;
        p[i].fd = p[i].fd < 0 ? -1 : k.hfd((uint32_t)p[i].fd);
    }
    int r = poll_guest(k, p, (int)a[2]);
    if (r < 0) return Ret::fail(-r);
    for (uint32_t i = 0; i < a[1]; i++) {
        if (g[i] >= 0 && p[i].fd < 0) p[i].revents = POLLNVAL;
        p[i].fd = g[i];
    }
    if (a[1]) k.mem().write(a[0], p.data(), 8 * a[1]);
    return Ret::ok(r);
}

}  // namespace

// SIOCGCONNINFO _IOWR('s', 152, struct so_cinforeq) (xnu-2782 sys/socket.h, LP64 layout, 64 bytes):
// {u32 cid, flags, ifindex; i32 error; u64 src; u32 src_len; u64 dst; u32 dst_len; u32 aux_type; u64 aux_data; u32 aux_len}.
// iOS 8 CFNetwork asks it on every freshly connected TCP socket. Answered as tcp_getconninfo does: state flags,
// outbound interface (en0), pending so_error (peeked), addresses, and struct tcp_info as CIAUX_TCP aux data.
bool conninfo_ioctl(Kernel& k, int hfd, uint32_t req, uint32_t arg, Ret& r) {
    if (req != 0xc0407398 || !k.mem().is64 || hfd < 0) return false;
    struct stat st;
    if (hostio::fstat(hfd, &st) < 0 || !S_ISSOCK(st.st_mode)) return false;
    uint8_t q[64];
    if (!arg || !k.mem().read(arg, q, sizeof q)) { r = Ret::fail(EFAULT); return true; }
    auto u32 = [&](int o) { uint32_t v; memcpy(&v, q + o, 4); return v; };
    auto u64 = [&](int o) { uint64_t v; memcpy(&v, q + o, 8); return v; };
    auto put32 = [&](int o, uint32_t v) { memcpy(q + o, &v, 4); };
    sockaddr_storage src{}, dst{};
    socklen_t sl = sizeof src, dl = sizeof dst;
    bool have_src = hostio::getsockname(hfd, (sockaddr*)&src, &sl) == 0;
    bool connected = hostio::getpeername(hfd, (sockaddr*)&dst, &dl) == 0;
    if (have_src) net::rewrite_local(&src, sl); else sl = 0;
    if (!connected) dl = 0;
    put32(4, connected ? 0x2 /* CIF_CONNECTED */ : 0);
    put32(8, connected ? 2 : 0);   // en0
    put32(12, 0);
    auto addr_out = [&](int po, int lo, const sockaddr_storage& sa, socklen_t len) {
        uint32_t p = (uint32_t)u64(po), cap = u32(lo);
        if (p && cap && len) k.mem().write(p, &sa, std::min<uint32_t>(cap, len));
        put32(lo, len);
    };
    addr_out(16, 24, src, sl);
    addr_out(32, 40, dst, dl);
    put32(44, 1);   // CIAUX_TCP
    uint32_t ap = (uint32_t)u64(48), al = u32(56);
    if (ap && al) {
        uint8_t ti[512] = {};
        socklen_t tl = sizeof ti;
        if (hostio::getsockopt(hfd, IPPROTO_TCP, 0x200 /* TCP_INFO */, ti, &tl) < 0) tl = 0;
        al = std::min<uint32_t>(al, tl);
        if (al) k.mem().write(ap, ti, al);
        put32(56, al);
    }
    k.mem().write(arg, q, sizeof q);
    r = Ret::ok(0);
    return true;
}

void register_bsd_net(SyscallTable& t) {
    t.bsd[27] = sys_recvmsg;
    t.bsd[28] = sys_sendmsg;
    t.bsd[29] = sys_recvfrom;
    t.bsd[30] = sys_accept;
    t.bsd[31] = sys_getpeername;
    t.bsd[32] = sys_getsockname;
    t.bsd[42] = sys_pipe;
    t.bsd[93] = sys_select;
    t.bsd[97] = sys_socket;
    t.bsd[98] = sys_connect;
    t.bsd[104] = sys_bind;
    t.bsd[105] = sys_setsockopt;
    t.bsd[106] = sys_listen;
    t.bsd[118] = sys_getsockopt;
    t.bsd[133] = sys_sendto;
    t.bsd[134] = sys_shutdown;
    t.bsd[135] = sys_socketpair;
    t.bsd[230] = sys_poll;
    t.bsd[394] = sys_pselect;   // pselect$DARWIN_EXTSN
    // *_nocancel
    t.bsd[401] = sys_recvmsg;
    t.bsd[402] = sys_sendmsg;
    t.bsd[403] = sys_recvfrom;
    t.bsd[404] = sys_accept;
    t.bsd[409] = sys_connect;   // connect_nocancel
    t.bsd[407] = sys_select;
    t.bsd[413] = sys_sendto;
    t.bsd[417] = sys_poll;      // poll_nocancel
}

}  // namespace kern
