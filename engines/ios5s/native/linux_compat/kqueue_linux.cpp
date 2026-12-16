// Minimal BSD kqueue/kevent implementation on Linux (epoll + eventfd + timerfd)
// tailored for Purplish's kern/bsd_kqueue.cpp and host/api.cpp.
#include <sys/event.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace {

struct KNote {
    uintptr_t ident = 0;
    int16_t filter = 0;
    uint16_t flags = 0;
    uint32_t fflags = 0;
    intptr_t data = 0;
    void* udata = nullptr;
    bool enabled = true;
    int aux_fd = -1;       // eventfd (EVFILT_USER) or timerfd (EVFILT_TIMER)
    bool triggered = false;
    bool always_ready = false;   // regular file / non-epollable fd
};

struct KqObj {
    std::mutex mu;
    int epfd = -1;
    // Key: (filter, ident)
    std::map<std::pair<int16_t, uintptr_t>, std::unique_ptr<KNote>> notes;
    // Per watched fd: active filters for READ/WRITE/SOCK
    std::map<int, uint32_t> fd_events;
    // Map aux_fd -> (filter, ident)
    std::map<int, std::pair<int16_t, uintptr_t>> aux_map;

    ~KqObj() {
        for (auto& kv : notes) {
            if (kv.second->aux_fd >= 0) ::close(kv.second->aux_fd);
        }
    }

    void update_fd_epoll(int fd) {
        uint32_t mask = 0;
        auto it_r = notes.find({EVFILT_READ, (uintptr_t)fd});
        if (it_r != notes.end() && it_r->second->enabled && !it_r->second->always_ready) mask |= EPOLLIN | EPOLLRDHUP;
        auto it_w = notes.find({EVFILT_WRITE, (uintptr_t)fd});
        if (it_w != notes.end() && it_w->second->enabled && !it_w->second->always_ready) mask |= EPOLLOUT;
        auto it_s = notes.find({EVFILT_SOCK, (uintptr_t)fd});
        if (it_s != notes.end() && it_s->second->enabled && !it_s->second->always_ready) mask |= EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP;

        auto prev = fd_events.find(fd);
        uint32_t old = (prev != fd_events.end()) ? prev->second : 0;
        if (mask == old) return;

        epoll_event ev{};
        ev.events = mask;
        ev.data.u64 = (uint64_t)(uint32_t)fd;   // high 32 bits = 0 -> real fd
        if (mask == 0) {
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
            fd_events.erase(fd);
        } else if (old == 0) {
            if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) == 0) {
                fd_events[fd] = mask;
            } else if (errno == EPERM) {
                // Regular file or /dev/null: mark always_ready
                if (it_r != notes.end()) it_r->second->always_ready = true;
                if (it_w != notes.end()) it_w->second->always_ready = true;
            }
        } else {
            if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) == 0) {
                fd_events[fd] = mask;
            } else if (errno == ENOENT) {
                if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) == 0) fd_events[fd] = mask;
            }
        }
    }
};

std::mutex g_kq_mu;
std::map<int, std::shared_ptr<KqObj>> g_kqs;

std::shared_ptr<KqObj> get_kq(int fd) {
    std::lock_guard<std::mutex> lk(g_kq_mu);
    auto it = g_kqs.find(fd);
    return it == g_kqs.end() ? nullptr : it->second;
}

void arm_timer(KNote& kn) {
    if (kn.aux_fd < 0) return;
    uint64_t val = (uint64_t)kn.data;
    uint64_t ns = 0;
    if (kn.fflags & NOTE_SECONDS) ns = val * 1000000000ull;
    else if (kn.fflags & NOTE_USECONDS) ns = val * 1000ull;
    else if (kn.fflags & NOTE_NSECONDS) ns = val;
    else ns = val * 1000000ull;   // default: milliseconds

    itimerspec its{};
    int flags = 0;
    if (kn.fflags & NOTE_ABSOLUTE) {
        flags = TFD_TIMER_ABSTIME;
        if (ns == 0) ns = 1;
        its.it_value.tv_sec = (time_t)(ns / 1000000000ull);
        its.it_value.tv_nsec = (long)(ns % 1000000000ull);
    } else {
        if (ns == 0) ns = 1;
        its.it_value.tv_sec = (time_t)(ns / 1000000000ull);
        its.it_value.tv_nsec = (long)(ns % 1000000000ull);
        if (!(kn.flags & EV_ONESHOT)) its.it_interval = its.it_value;
    }
    timerfd_settime(kn.aux_fd, flags, &its, nullptr);
}

}  // namespace

extern "C" void linux_kqueue_closed(int fd) {
    std::lock_guard<std::mutex> lk(g_kq_mu);
    g_kqs.erase(fd);
}

extern "C" int kqueue(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return -1;
    auto obj = std::make_shared<KqObj>();
    obj->epfd = ep;
    std::lock_guard<std::mutex> lk(g_kq_mu);
    g_kqs[ep] = std::move(obj);
    return ep;
}

extern "C" int kevent(int kqfd, const struct kevent* changelist, int nchanges,
                      struct kevent* eventlist, int nevents,
                      const struct timespec* timeout) {
    auto kq = get_kq(kqfd);
    if (!kq) { errno = EBADF; return -1; }

    int out_n = 0;
    auto emit_receipt = [&](const struct kevent& ch, int err) {
        if (!eventlist || out_n >= nevents) return;
        struct kevent& o = eventlist[out_n++];
        o = ch;
        o.flags = EV_ERROR;
        o.data = err;
    };

    if (nchanges > 0 && changelist) {
        std::lock_guard<std::mutex> lk(kq->mu);
        for (int i = 0; i < nchanges; ++i) {
            const struct kevent& ch = changelist[i];
            auto key = std::make_pair(ch.filter, ch.ident);
            int err = 0;

            if (ch.flags & EV_DELETE) {
                auto it = kq->notes.find(key);
                if (it == kq->notes.end()) {
                    err = ENOENT;
                } else {
                    if (it->second->aux_fd >= 0) {
                        epoll_ctl(kq->epfd, EPOLL_CTL_DEL, it->second->aux_fd, nullptr);
                        kq->aux_map.erase(it->second->aux_fd);
                        ::close(it->second->aux_fd);
                    }
                    kq->notes.erase(it);
                    if (ch.filter == EVFILT_READ || ch.filter == EVFILT_WRITE || ch.filter == EVFILT_SOCK)
                        kq->update_fd_epoll((int)ch.ident);
                }
                if (ch.flags & EV_RECEIPT) emit_receipt(ch, err);
                continue;
            }

            KNote* kn = nullptr;
            auto it = kq->notes.find(key);
            if (ch.flags & EV_ADD) {
                if (it == kq->notes.end()) {
                    auto nk = std::make_unique<KNote>();
                    nk->ident = ch.ident;
                    nk->filter = ch.filter;
                    if (ch.filter == EVFILT_USER) {
                        nk->aux_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                        if (nk->aux_fd >= 0) {
                            epoll_event ev{};
                            ev.events = EPOLLIN;
                            ev.data.u64 = (1ull << 32) | (uint32_t)nk->aux_fd;
                            epoll_ctl(kq->epfd, EPOLL_CTL_ADD, nk->aux_fd, &ev);
                            kq->aux_map[nk->aux_fd] = key;
                        }
                    } else if (ch.filter == EVFILT_TIMER) {
                        nk->aux_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
                        if (nk->aux_fd >= 0) {
                            epoll_event ev{};
                            ev.events = EPOLLIN;
                            ev.data.u64 = (1ull << 32) | (uint32_t)nk->aux_fd;
                            epoll_ctl(kq->epfd, EPOLL_CTL_ADD, nk->aux_fd, &ev);
                            kq->aux_map[nk->aux_fd] = key;
                        }
                    }
                    kn = nk.get();
                    kq->notes[key] = std::move(nk);
                } else {
                    kn = it->second.get();
                }
                kn->flags = ch.flags;
                kn->udata = ch.udata;
                kn->data = ch.data;
                if (ch.filter != EVFILT_USER) kn->fflags = ch.fflags;
                kn->enabled = !(ch.flags & EV_DISABLE);
                if (ch.filter == EVFILT_TIMER && kn->enabled) arm_timer(*kn);
            } else if (it != kq->notes.end()) {
                kn = it->second.get();
            } else {
                err = ENOENT;
            }

            if (kn) {
                if (ch.flags & EV_ENABLE) kn->enabled = true;
                if (ch.flags & EV_DISABLE) kn->enabled = false;
                if (ch.filter == EVFILT_USER) {
                    uint32_t ctrl = ch.fflags & NOTE_FFCTRLMASK;
                    uint32_t val = ch.fflags & NOTE_FFLAGSMASK;
                    if (ctrl == NOTE_FFAND) kn->fflags &= val;
                    else if (ctrl == NOTE_FFOR) kn->fflags |= val;
                    else if (ctrl == NOTE_FFCOPY) kn->fflags = val;
                    if (ch.fflags & NOTE_TRIGGER) {
                        kn->triggered = true;
                        uint64_t one = 1;
                        if (kn->aux_fd >= 0) (void)::write(kn->aux_fd, &one, 8);
                    }
                }
                if (ch.filter == EVFILT_READ || ch.filter == EVFILT_WRITE || ch.filter == EVFILT_SOCK) {
                    kq->update_fd_epoll((int)ch.ident);
                }
            }
            if (ch.flags & EV_RECEIPT) emit_receipt(ch, err);
        }
    }

    if (!eventlist || nevents <= 0 || out_n >= nevents) return out_n;

    // Check always_ready regular-file knotes first
    {
        std::lock_guard<std::mutex> lk(kq->mu);
        for (auto it = kq->notes.begin(); it != kq->notes.end() && out_n < nevents;) {
            KNote* kn = it->second.get();
            if (kn->enabled && kn->always_ready) {
                struct kevent& o = eventlist[out_n++];
                o.ident = kn->ident;
                o.filter = kn->filter;
                o.flags = kn->flags & ~(EV_ADD | EV_ENABLE | EV_DISABLE);
                o.fflags = 0;
                o.data = 1;
                o.udata = kn->udata;
                if (kn->flags & EV_DISPATCH) kn->enabled = false;
                if (kn->flags & EV_ONESHOT) { it = kq->notes.erase(it); continue; }
            }
            ++it;
        }
    }
    if (out_n > 0) return out_n;

    int to_ms = -1;
    if (timeout) {
        long long ms = (long long)timeout->tv_sec * 1000LL + (timeout->tv_nsec + 999999L) / 1000000L;
        to_ms = ms > 0x7fffffffLL ? 0x7fffffff : (ms < 0 ? 0 : (int)ms);
    }

    std::vector<epoll_event> eevs((size_t)(nevents - out_n));
    int n = epoll_wait(kq->epfd, eevs.data(), (int)eevs.size(), to_ms);
    if (n <= 0) return n < 0 ? -1 : out_n;

    std::lock_guard<std::mutex> lk(kq->mu);
    for (int i = 0; i < n && out_n < nevents; ++i) {
        uint64_t tag = eevs[i].data.u64;
        uint32_t evm = eevs[i].events;
        if (tag >> 32) {
            int afd = (int)(tag & 0xffffffffu);
            auto ait = kq->aux_map.find(afd);
            if (ait == kq->aux_map.end()) continue;
            auto nit = kq->notes.find(ait->second);
            if (nit == kq->notes.end()) continue;
            KNote* kn = nit->second.get();
            uint64_t cnt = 0;
            (void)::read(afd, &cnt, 8);
            if (!kn->enabled) continue;
            struct kevent& o = eventlist[out_n++];
            o.ident = kn->ident;
            o.filter = kn->filter;
            o.flags = kn->flags & ~(EV_ADD | EV_ENABLE | EV_DISABLE);
            o.fflags = kn->fflags;
            o.data = (kn->filter == EVFILT_TIMER) ? (intptr_t)(cnt ? cnt : 1) : kn->data;
            o.udata = kn->udata;
            if (kn->filter == EVFILT_USER && (kn->flags & EV_CLEAR)) { kn->triggered = false; kn->fflags = 0; }
            if (kn->flags & EV_DISPATCH) kn->enabled = false;
            if (kn->flags & EV_ONESHOT) {
                epoll_ctl(kq->epfd, EPOLL_CTL_DEL, afd, nullptr);
                kq->aux_map.erase(afd);
                ::close(afd);
                kn->aux_fd = -1;
                kq->notes.erase(nit);
            }
        } else {
            int fd = (int)(tag & 0xffffffffu);
            auto emit_fd = [&](int16_t flt) {
                if (out_n >= nevents) return;
                auto nit = kq->notes.find({flt, (uintptr_t)fd});
                if (nit == kq->notes.end() || !nit->second->enabled) return;
                KNote* kn = nit->second.get();
                struct kevent& o = eventlist[out_n++];
                o.ident = kn->ident;
                o.filter = flt;
                o.flags = kn->flags & ~(EV_ADD | EV_ENABLE | EV_DISABLE);
                if (evm & (EPOLLHUP | EPOLLRDHUP)) o.flags |= EV_EOF;
                o.fflags = 0;
                int avail = 0;
                if (flt == EVFILT_READ && ioctl(fd, FIONREAD, &avail) == 0) o.data = avail;
                else o.data = 1;
                o.udata = kn->udata;
                if (kn->flags & EV_DISPATCH) { kn->enabled = false; kq->update_fd_epoll(fd); }
                if (kn->flags & EV_ONESHOT) { kq->notes.erase(nit); kq->update_fd_epoll(fd); }
            };
            if (evm & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                bool suppress_hup = false;
                if ((evm & ~(EPOLLHUP | EPOLLOUT)) == 0) {
                    // Linux epoll fires EPOLLHUP on an unconnected/unlistening SOCK_STREAM socket; Darwin kqueue does not.
                    int st = 0, acc = 0; socklen_t sl = sizeof(st);
                    struct sockaddr_storage p{}; socklen_t pl = sizeof(p);
                    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &st, &sl) == 0 && st == SOCK_STREAM &&
                        getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &acc, &sl) == 0 && acc == 0 &&
                        getpeername(fd, (struct sockaddr*)&p, &pl) != 0) {
                        suppress_hup = true;
                    }
                }
                if (!suppress_hup) {
                    emit_fd(EVFILT_READ);
                    emit_fd(EVFILT_SOCK);
                }
            }
            if (evm & (EPOLLOUT | EPOLLERR | EPOLLHUP)) {
                emit_fd(EVFILT_WRITE);
            }
        }
    }
    return out_n;
}
