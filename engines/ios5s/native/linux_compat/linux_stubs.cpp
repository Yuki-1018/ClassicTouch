// Headless Linux host shims for Purplish's Apple-framework-backed subsystems.
// Compiled ONLY on non-Apple hosts (Linux x86_64 bring-up/testing harness).
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "audio/aac_host.h"
#include "audio/host_out.h"
#include <dynarmic/interface/A32/a32.h>
#include "kern/host_time.h"
#include "kern/host_vm.h"
#include "kern/seed.h"
#include "kern/vfs.h"
#include "profile/profile.h"
#include "media/camera.h"
#include "net/knowledge.h"
#include "net/maps.h"
#include "net/net.h"
#include "net/siri.h"
#include "net/stocks.h"
#include "net/weather.h"

// ---- Mach monotonic time (24 MHz A7 timebase: numer=125, denom=3 -> 41.6667 ns/tick) ----
extern "C" uint64_t mach_absolute_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return (uint64_t)((__uint128_t)ns * 3 / 125);
}

extern "C" int mach_timebase_info(void* info) {
    if (info) {
        auto* tb = static_cast<kern::HostTimebase*>(info);
        tb->numer = 125;
        tb->denom = 3;
    }
    return 0;
}

extern "C" int _NSGetExecutablePath(char* buf, uint32_t* bufsize) {
    if (!buf || !bufsize || *bufsize == 0) return -1;
    ssize_t n = readlink("/proc/self/exe", buf, *bufsize - 1);
    if (n < 0) return -1;
    buf[n] = '\0';
    *bufsize = (uint32_t)n;
    return 0;
}

// ---- Shared host VM allocation & aliasing via Linux memfd_create ----
namespace kern {
namespace {
struct MemfdRec {
    int fd = -1;
    size_t len = 0;
    uint8_t* base = nullptr;
    off_t base_off = 0;
};
std::mutex g_vm_mu;
std::map<uintptr_t, MemfdRec> g_memfds;

int make_memfd(size_t len) {
    int fd = (int)syscall(SYS_memfd_create, "ios5s-shm", 0);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)len) != 0) { close(fd); return -1; }
    return fd;
}
}  // namespace

// Registered by guest_mem_soft.cpp on Linux when share_range creates a memfd-backed region.
void linux_register_shm(void* base, size_t len, int fd) {
    std::lock_guard<std::mutex> lk(g_vm_mu);
    g_memfds[(uintptr_t)base] = MemfdRec{fd, len, (uint8_t*)base, 0};
}
void linux_unregister_shm(void* base) {
    std::lock_guard<std::mutex> lk(g_vm_mu);
    auto it = g_memfds.find((uintptr_t)base);
    if (it != g_memfds.end()) {
        if (it->second.fd >= 0) close(it->second.fd);
        g_memfds.erase(it);
    }
}

void* host_alloc(size_t len) {
    int fd = make_memfd(len);
    if (fd < 0) return nullptr;
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return nullptr; }
    std::lock_guard<std::mutex> lk(g_vm_mu);
    g_memfds[(uintptr_t)p] = MemfdRec{fd, len, (uint8_t*)p, 0};
    return p;
}

void* host_alias(void* src, size_t len) {
    uintptr_t a = (uintptr_t)src;
    std::lock_guard<std::mutex> lk(g_vm_mu);
    for (auto& kv : g_memfds) {
        uintptr_t b = kv.first;
        if (a >= b && a + len <= b + kv.second.len && kv.second.fd >= 0) {
            off_t off = kv.second.base_off + (off_t)(a - b);
            void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, kv.second.fd, off);
            if (p == MAP_FAILED) return nullptr;
            int dfd = dup(kv.second.fd);
            if (dfd >= 0) g_memfds[(uintptr_t)p] = MemfdRec{dfd, len, (uint8_t*)p, off};
            return p;
        }
    }
    // Fallback: allocate a shared copy if caller passed a non-memfd buffer
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    memcpy(p, src, len);
    return p;
}

void host_unalias(void* p, size_t len) {
    if (!p) return;
    {
        std::lock_guard<std::mutex> lk(g_vm_mu);
        auto it = g_memfds.find((uintptr_t)p);
        if (it != g_memfds.end()) {
            if (it->second.fd >= 0) close(it->second.fd);
            g_memfds.erase(it);
        }
    }
    munmap(p, len);
}

// Minimal overlay seeding (fake /dev/disk0s* + timezone) without CoreFoundation.
static void be16(unsigned char* p, unsigned v) { p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }
static void be32(unsigned char* p, unsigned v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}
static void write_disk(const std::string& path, unsigned long long bytes) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size == 8192) return;
    unsigned char img[8192] = {};
    unsigned char* h = img + 1024;
    be16(h + 0, 0x4858);
    be16(h + 2, 5);
    be32(h + 4, 0x80000100);
    memcpy(h + 8, "10.0", 4);
    unsigned hfs_now = (unsigned)(time(nullptr) + 2082844800u);
    be32(h + 16, hfs_now); be32(h + 20, hfs_now); be32(h + 28, hfs_now);
    be32(h + 40, 8192);
    be32(h + 44, (unsigned)(bytes / 8192));
    be32(h + 48, (unsigned)(bytes / 8192 / 2));
    be32(h + 56, 0x10000); be32(h + 60, 0x10000);
    be32(h + 64, 16);
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(img, 1, sizeof img, f); fclose(f); }
}

#include "kern/seed_lightweight.inc"

void seed_overlay(const std::string& root, const std::string& overlay) {
    (void)root;
    mkdir((overlay + "/dev").c_str(), 0755);
    write_disk(overlay + "/dev/disk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/disk0s2", kDataDiskBytes);
    write_disk(overlay + "/dev/rdisk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/rdisk0s2", kDataDiskBytes);
    mkdir((overlay + "/private").c_str(), 0755);
    mkdir((overlay + "/private/var").c_str(), 0755);
    mkdir((overlay + "/private/var/run").c_str(), 0777);
    mkdir((overlay + "/private/var/tmp").c_str(), 0777);
    mkdir((overlay + "/private/var/log").c_str(), 0777);
    mkdir((overlay + "/private/var/mobile").c_str(), 0755);
    mkdir((overlay + "/private/var/mobile/Library").c_str(), 0755);
    mkdir((overlay + "/private/var/mobile/Library/Preferences").c_str(), 0755);
    mkdir((overlay + "/private/var/mobile/Library/Caches").c_str(), 0755);
    mkdir((overlay + "/private/var/containers").c_str(), 0755);
    mkdir((overlay + "/private/var/containers/Bundle").c_str(), 0755);
    mkdir((overlay + "/private/var/containers/Data").c_str(), 0755);
    mkdir((overlay + "/private/var/containers/Shared").c_str(), 0755);
    mkdir((overlay + "/private/var/db").c_str(), 0755);
    mkdir((overlay + "/private/var/Keychains").c_str(), 0755);
    seed_ios12_lightweight(overlay);
}

}  // namespace kern

// ---- Optional host service stubs (headless Linux) ----
namespace net {
void seed_preferences(const std::string&) {}
void seed_known_network(const std::string&) {}
namespace weather {
Report report(const std::string&, double, double) { return {}; }
}
namespace stocks {
std::string answer(const std::string&) { return {}; }
Quote lookup(const std::string&) { return {}; }
}
namespace maps {
Reply answer(const std::string&, const std::string&) { return {}; }
Reply arpc(const std::string&, const std::string&) { return {}; }
}
namespace knowledge {
Answer lookup(const std::string&) { return {}; }
Answer convert(const std::string&) { return {}; }
Answer quick(const std::string&, double, double, bool) { return {}; }
std::string text_image(const std::string&, bool) { return {}; }
bool image(const std::string&, std::string&, std::string&) { return false; }
}
}  // namespace net

namespace audio::host {
void start(int16_t*, uint32_t, uint32_t, uint64_t, double, uint32_t) {}
void open(uint32_t) {}
void stop() {}
void set_gain(float) {}
void capture_start(int16_t*, uint32_t, uint32_t, uint64_t, double) {}
void capture_stop() {}
bool capture_starting() { return false; }
void prepare_session() {}
void capture_set_boosted_path(bool) {}
void handle_interruption(bool) {}
void handle_media_reset() {}
}  // namespace audio::host

namespace audio::aac {
Decoder* create(const Format&, const Format&, const void*, size_t) { return nullptr; }
int decode(Decoder*, const void*, uint32_t, uint32_t, std::vector<uint8_t>&) { return -1; }
void reset(Decoder*) {}
void destroy(Decoder*) {}
}  // namespace audio::aac

namespace media {
void registerUserClients(std::shared_ptr<gfx::Gfx>) {}
namespace camera {
bool start(bool, int, int) { return false; }
void stop() {}
bool frame(int, int, std::vector<uint8_t>&, std::vector<uint8_t>&) { return false; }
bool jpeg(const uint8_t*, size_t, const uint8_t*, size_t, int, int, bool, float, std::vector<uint8_t>&) { return false; }
}
}  // namespace media

// ---- Dynarmic arm64-patch hooks stubbed for x86_64 Linux harness ----
extern "C" {
size_t dynarmic_jit_reclaim(size_t) { return 0; }
void (*dynarmic_perf_hook)(int, unsigned long long, unsigned long long, unsigned long long) = nullptr;
void dynarmic_jit_pressure_stats(unsigned long long* reclaims, unsigned long long* reclaimed_bytes,
                                 unsigned long long* alloc_failures, unsigned long long* small_chunks,
                                 unsigned long long* bails) {
    if (reclaims) *reclaims = 0;
    if (reclaimed_bytes) *reclaimed_bytes = 0;
    if (alloc_failures) *alloc_failures = 0;
    if (small_chunks) *small_chunks = 0;
    if (bails) *bails = 0;
}
}

namespace Dynarmic::A32 {
struct Jit::SharedSpace {};
Jit::Jit(UserConfig conf, std::shared_ptr<SharedSpace>) : Jit(conf) {}
std::shared_ptr<Jit::SharedSpace> Jit::GetSharedSpace() { return nullptr; }
std::uint32_t& Jit::Tpidrro() { static thread_local std::uint32_t v = 0; return v; }
std::uint32_t& Jit::Tpidrrw() { static thread_local std::uint32_t v = 0; return v; }
void Jit::SetPageTable(void*) {}
std::pair<size_t, size_t> Jit::CodeStats() { return {0, 0}; }
void Jit::ReserveBlockTables(size_t) {}
void Jit::SetSharedCodeRange(std::shared_ptr<SharedSpace>, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {}
void Jit::ParkInSharedCode() {}
void Jit::UnparkFromSharedCode() {}
}  // namespace Dynarmic::A32
