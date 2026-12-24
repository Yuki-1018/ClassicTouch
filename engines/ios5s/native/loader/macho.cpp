#include <sys/stat.h>
#include "loader/macho.h"

#include <fcntl.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "mem/guest_mem.h"
#include "kern/stats.h"
#ifdef IOS_USER_VFS_EXTERN
#include <cerrno>
#include "kern/hostio.h"
#include "kern/vfsops.h"
#endif
#include "profile/profile.h"

namespace loader {
namespace {

constexpr uint32_t MH_MAGIC = 0xfeedface;
constexpr uint32_t FAT_MAGIC_BE = 0xcafebabe;
constexpr uint32_t CPU_TYPE_ARM = 12;
constexpr uint32_t CPU_SUBTYPE_ARM_V7 = 9;
constexpr uint32_t LC_SEGMENT = 0x1;
constexpr uint32_t LC_THREAD = 0x4;       // iPhone OS 1.x dyld (xnu load_threadstate takes both)
constexpr uint32_t LC_UNIXTHREAD = 0x5;
constexpr uint32_t LC_LOAD_DYLINKER = 0xe;
constexpr uint32_t LC_MAIN = 0x80000028;
constexpr uint32_t MH_MAGIC_64 = 0xfeedfacf;
constexpr uint32_t CPU_TYPE_ARM64 = 0x0100000c;
constexpr uint32_t LC_SEGMENT_64 = 0x19;
constexpr uint32_t LC_CODE_SIGNATURE = 0x1d;
constexpr uint32_t MH_PIE = 0x200000;
constexpr uint64_t kWin = 1ull << 32;   // 64-bit task window (kern/abi64.h)
uint64_t le64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

uint32_t be32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint32_t le32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

// Matches iOS 12 dyld3::hash_rank (dyld @ 0x52610): SHA1 < SHA256_TRUNC < SHA256 < SHA384.
uint32_t cdhash_rank(uint8_t hash_type) {
    switch (hash_type) {
    case 1: return 1;  // CS_HASHTYPE_SHA1
    case 3: return 2;  // CS_HASHTYPE_SHA256_TRUNCATED
    case 2: return 3;  // CS_HASHTYPE_SHA256
    case 4: return 4;  // CS_HASHTYPE_SHA384
    default: return 0;
    }
}

bool cdhash_of_blob(const uint8_t* sb, size_t dsz, uint8_t out[20]) {
    if (dsz < 12 || be32(sb) != 0xfade0cc0u) return false;  // CSMAGIC_EMBEDDED_SIGNATURE
    uint32_t cnt = be32(sb + 8);
    if ((dsz - 12) / 8 < cnt) return false;
    const uint8_t* best = nullptr;
    uint32_t best_len = 0, best_rank = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t slot = be32(sb + 12 + i * 8);
        uint32_t boff = be32(sb + 12 + i * 8 + 4);
        if (slot != 0 && (slot < 0x1000u || slot >= 0x1005u)) continue;  // CSSLOT_CODEDIRECTORY / ALTERNATE
        if ((size_t)boff + 40 > dsz) continue;
        const uint8_t* cd = sb + boff;
        if (be32(cd) != 0xfade0c02u) continue;  // CSMAGIC_CODEDIRECTORY
        uint32_t clen = be32(cd + 4);
        if (clen < 40 || (size_t)boff + clen > dsz) continue;
        uint32_t r = cdhash_rank(cd[37]);
        if (r > best_rank) { best = cd; best_len = clen; best_rank = r; }
    }
    if (!best) return false;
    uint8_t hash_type = best[37];
    if (hash_type == 1) {
        CC_SHA1(best, (CC_LONG)best_len, out);
        return true;
    }
    if (hash_type == 2 || hash_type == 3) {
        uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(best, (CC_LONG)best_len, digest);
        memcpy(out, digest, 20);
        return true;
    }
    if (hash_type == 4) {
        uint8_t digest[CC_SHA384_DIGEST_LENGTH];
        CC_SHA384(best, (CC_LONG)best_len, digest);
        memcpy(out, digest, 20);
        return true;
    }
    return false;
}

struct CdHashEntry { bool valid = false; std::array<uint8_t, 20> hash{}; };
std::mutex g_cdhash_mu;
std::unordered_map<std::string, CdHashEntry> g_cdhash_cache;

void cache_cdhash(const std::string& path, bool want64, bool valid, const uint8_t h[20]) {
    CdHashEntry e;
    e.valid = valid;
    if (valid) memcpy(e.hash.data(), h, 20);
    std::lock_guard<std::mutex> lk(g_cdhash_mu);
    g_cdhash_cache[(want64 ? "64:" : "32:") + path] = e;
}

#ifdef IOS_USER_VFS_EXTERN
// Web: `path` is a guest path (kern::Vfs::resolve); files open through the vfs, handles go
// through hostio. These shadow the host calls below for the loader only.
int open(const char* p, int) {
    int h = kern::vfsops::open(p, "/", 0, 0, 0, nullptr);
    if (h < 0) { errno = -h; return -1; }
    return h;
}
using kern::hostio::close;
using kern::hostio::lseek;
using kern::hostio::pread;
#endif

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    off_t n = lseek(fd, 0, SEEK_END);
    out.resize((size_t)n);
    bool ok = pread(fd, out.data(), (size_t)n, 0) == n;
    if (stats::on && ok) stats::fd_read(fd, 0, n);
    close(fd);
    return ok;
}

uint8_t vmprot(uint32_t p) { return (uint8_t)(p & 7); }

}  // namespace

static bool load_macho64(mem::GuestMem& m, const uint8_t* h, size_t size, Image& out, std::string& err, uint32_t slide);

bool has_arm64_slice(const std::string& path, bool* has_arm32) {
    if (has_arm32) *has_arm32 = false;
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    uint8_t hdr[8 + 20 * 16] = {};
    ssize_t n = pread(fd, hdr, sizeof hdr, 0);
    close(fd);
    if (n < 8) return false;
    if (be32(hdr) == FAT_MAGIC_BE) {
        bool a64 = false;
        uint32_t cnt = std::min<uint32_t>(be32(hdr + 4), 16);
        for (uint32_t i = 0; i < cnt && 8 + (i + 1) * 20 <= (uint32_t)n; i++) {
            uint32_t ct = be32(hdr + 8 + i * 20);
            if (ct == CPU_TYPE_ARM64) a64 = true;
            if (ct == CPU_TYPE_ARM && has_arm32) *has_arm32 = true;
        }
        return a64;
    }
    if (le32(hdr) == MH_MAGIC && le32(hdr + 4) == CPU_TYPE_ARM && has_arm32) *has_arm32 = true;
    return le32(hdr) == MH_MAGIC_64 && le32(hdr + 4) == CPU_TYPE_ARM64;
}

bool load_macho(mem::GuestMem& m, const std::string& path, Image& out, std::string& err, bool want64, uint32_t slide64) {
    std::vector<uint8_t> f;
    if (!read_file(path, f) || f.size() < 28) { err = "cannot read " + path; return false; }
    size_t off = 0, size = f.size();
    if (want64 && be32(f.data()) == FAT_MAGIC_BE) {
        uint32_t n = be32(&f[4]);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* a = &f[8 + i * 20];
            if (be32(a) == CPU_TYPE_ARM64) {
                off = be32(a + 8); size = be32(a + 12);
                if (off + size > f.size()) { err = "fat slice past EOF"; return false; }
                bool ok = load_macho64(m, &f[off], size, out, err, slide64);
                if (ok) cache_cdhash(path, true, out.has_cdhash, out.cdhash);
                return ok;
            }
        }
        // no arm64 slice: fall through to the 32-bit one
    }
    if (want64 && le32(f.data()) == MH_MAGIC_64) {
        bool ok = load_macho64(m, f.data(), f.size(), out, err, slide64);
        if (ok) cache_cdhash(path, true, out.has_cdhash, out.cdhash);
        return ok;
    }
    if (be32(f.data()) == FAT_MAGIC_BE) {
        uint32_t n = be32(&f[4]);
        // Slice: the device's subtype (armv7 / armv7s), else armv7, else the first ARM one.
        const uint32_t want = profile::dev().cpu_subtype;
        auto rank = [want](uint32_t sub) { return sub == want ? 2 : sub == CPU_SUBTYPE_ARM_V7 ? 1 : 0; };
        bool found = false;
        int best = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* a = &f[8 + i * 20];
            int r = rank(be32(a + 4));
            if (be32(a) == CPU_TYPE_ARM && (!found || (r > 0 && r >= best))) {
                off = be32(a + 8); size = be32(a + 12); found = true; best = r;
            }
        }
        if (!found) { err = "no ARM slice in fat file"; return false; }
    }
    const uint8_t* h = &f[off];
    if (le32(h) != MH_MAGIC || le32(h + 4) != CPU_TYPE_ARM) { err = "not a 32-bit ARM Mach-O"; return false; }
    uint32_t ncmds = le32(h + 16);
    const uint8_t* lc = h + 28;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd = le32(lc), cmdsize = le32(lc + 4);
        if (cmd == LC_SEGMENT) {
            char name[17] = {};
            memcpy(name, lc + 8, 16);
            uint32_t vmaddr = le32(lc + 24), vmsize = le32(lc + 28);
            uint32_t fileoff = le32(lc + 32), filesize = le32(lc + 36);
            uint32_t initprot = le32(lc + 44);
            if (vmsize && initprot) {  // __PAGEZERO has prot 0: leave unmapped
                if (!m.map(vmaddr, vmsize, vmprot(initprot))) { err = "map failed"; return false; }
                if (filesize) {
                    if (fileoff + filesize > size) { err = "segment past EOF"; return false; }
                    m.write(vmaddr, h + fileoff, filesize);
                }
                if (fileoff == 0 && filesize) out.mach_header = vmaddr;
                out.end = std::max(out.end, vmaddr + vmsize);
                if ((initprot & 4) && !out.text_hi) { out.text_lo = vmaddr; out.text_hi = vmaddr + vmsize; }
            }
            if (!strcmp(name, "__DATA")) {   // section_32: sectname[16] segname[16] addr size ...
                uint32_t nsects = le32(lc + 48);
                for (uint32_t s = 0; s < nsects && 56 + (s + 1) * 68 <= cmdsize; s++) {
                    const uint8_t* sc = lc + 56 + s * 68;
                    if (!strncmp((const char*)sc, "__all_image_info", 16)) { out.all_image_info = le32(sc + 32); out.all_image_info_size = le32(sc + 36); }
                }
            }
        } else if (cmd == LC_UNIXTHREAD || cmd == LC_THREAD) {
            // flavor, count, then ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr
            out.entry = le32(lc + 16 + 15 * 4);
        } else if (cmd == LC_MAIN) {
            uint64_t entryoff;
            memcpy(&entryoff, lc + 8, 8);
            out.entry = (uint32_t)entryoff;  // fixed up below with mach_header
            out.has_main = true;
        } else if (cmd == LC_LOAD_DYLINKER) {
            out.dylinker = (const char*)(lc + le32(lc + 8));
        } else if (cmd == LC_CODE_SIGNATURE && cmdsize >= 16) {
            uint32_t doff = le32(lc + 8), dsz = le32(lc + 12);
            if ((uint64_t)doff + dsz <= size) out.has_cdhash = cdhash_of_blob(h + doff, dsz, out.cdhash);
        }
        lc += cmdsize;
    }
    if (out.has_main) out.entry += out.mach_header;
    cache_cdhash(path, false, out.has_cdhash, out.cdhash);
    return true;
}

// arm64 Mach-O at window offsets (vmaddr - 4 GB + slide). LC_SEGMENT_64, LC_UNIXTHREAD (ARM_THREAD_STATE64), LC_MAIN.
static bool load_macho64(mem::GuestMem& m, const uint8_t* h, size_t size, Image& out, std::string& err, uint32_t slide) {
    if (size < 32 || le32(h) != MH_MAGIC_64 || le32(h + 4) != CPU_TYPE_ARM64) { err = "not an arm64 Mach-O"; return false; }
    const uint32_t filetype = le32(h + 12);
    const uint64_t dylinker_bias = (filetype == 7 /* MH_DYLINKER */) ? (kWin + 0x20000000ull) : 0;
    if (!(le32(h + 24) & MH_PIE)) slide = 0;
    out.is64 = true;
    uint32_t ncmds = le32(h + 16);
    const uint8_t* lc = h + 32;
    uint64_t entry = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (lc + 8 > h + size) { err = "load commands past EOF"; return false; }
        uint32_t cmd = le32(lc), cmdsize = le32(lc + 4);
        if (cmd == LC_SEGMENT_64) {
            char name[17] = {};
            memcpy(name, lc + 8, 16);
            uint64_t vmaddr = le64(lc + 24), vmsize = le64(lc + 32), fileoff = le64(lc + 40), filesize = le64(lc + 48);
            uint32_t initprot = le32(lc + 60);
            if (vmsize && initprot) {   // __PAGEZERO (prot 0, the whole low 4 GB): left unmapped
                uint64_t va = vmaddr + slide + (dylinker_bias && vmaddr < kWin ? dylinker_bias : 0);
                if (va < kWin || va + vmsize > 2 * kWin) { err = "arm64 segment outside the 4-8 GB window"; return false; }
                uint32_t o = (uint32_t)(va - kWin);
                if (!m.map(o, (uint32_t)vmsize, vmprot(initprot))) { err = "map failed"; return false; }
                if (filesize) {
                    if (fileoff + filesize > size) { err = "segment past EOF"; return false; }
                    m.write(o, h + fileoff, (size_t)filesize);
                }
                if (fileoff == 0 && filesize) out.mach_header = o;
                out.end = std::max<uint32_t>(out.end, (uint32_t)(o + vmsize));
                if ((initprot & 4) && !out.text_hi) { out.text_lo = o; out.text_hi = (uint32_t)(o + vmsize); }
            }
            if (!strcmp(name, "__DATA")) {   // section_64: sectname[16] segname[16] addr(8) size(8) ...
                uint32_t nsects = le32(lc + 64);
                for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80 <= cmdsize; s++) {
                    const uint8_t* sc = lc + 72 + s * 80;
                    if (!strncmp((const char*)sc, "__all_image_info", 16)) {
                        uint64_t sa = le64(sc + 32);
                        out.all_image_info = (uint32_t)(sa + (dylinker_bias && sa < kWin ? dylinker_bias : 0) + slide - kWin);
                        out.all_image_info_size = (uint32_t)le64(sc + 40);
                    }
                }
            }
        } else if (cmd == LC_UNIXTHREAD || cmd == LC_THREAD) {
            // flavor (ARM_THREAD_STATE64 = 6), count, then x0-x28, fp, lr, sp, pc, cpsr
            uint64_t pc = le64(lc + 16 + 32 * 8);
            entry = pc + (dylinker_bias && pc < kWin ? dylinker_bias : 0) + slide;
        } else if (cmd == LC_MAIN) {
            entry = le64(lc + 8);   // offset from the mach header, fixed up below
            out.has_main = true;
        } else if (cmd == LC_LOAD_DYLINKER) {
            out.dylinker = (const char*)(lc + le32(lc + 8));
        } else if (cmd == LC_CODE_SIGNATURE && cmdsize >= 16) {
            uint32_t doff = le32(lc + 8), dsz = le32(lc + 12);
            if ((uint64_t)doff + dsz <= size) out.has_cdhash = cdhash_of_blob(h + doff, dsz, out.cdhash);
        }
        lc += cmdsize;
    }
    out.entry = out.has_main ? (uint32_t)(out.mach_header + entry) : (uint32_t)(entry - kWin);
    return true;
}

bool macho_cdhash(const std::string& path, uint8_t out[20], bool want64) {
    const std::string key = (want64 ? "64:" : "32:") + path;
    {
        std::lock_guard<std::mutex> lk(g_cdhash_mu);
        auto it = g_cdhash_cache.find(key);
        if (it != g_cdhash_cache.end()) {
            if (it->second.valid) memcpy(out, it->second.hash.data(), 20);
            return it->second.valid;
        }
    }
    bool valid = false;
    uint8_t hash[20] = {};
    int fd = open(path.c_str(), O_RDONLY);
    if (fd >= 0) {
        uint8_t fh[4096];
        ssize_t n = pread(fd, fh, sizeof fh, 0);
        if (n >= 32) {
            off_t slice_off = 0;
            uint32_t magic = le32(fh);
            if (be32(fh) == FAT_MAGIC_BE) {
                uint32_t cnt = be32(fh + 4);
                bool picked = false;
                for (uint32_t i = 0; i < cnt && 8 + (i + 1) * 20 <= (size_t)n; i++) {
                    uint32_t ct = be32(fh + 8 + i * 20);
                    if ((want64 && ct == CPU_TYPE_ARM64) || (!want64 && ct == CPU_TYPE_ARM)) {
                        slice_off = be32(fh + 8 + i * 20 + 8);
                        picked = true;
                        break;
                    }
                    if (!picked) slice_off = be32(fh + 8 + i * 20 + 8);
                }
                n = pread(fd, fh, 32, slice_off);
                magic = n >= 32 ? le32(fh) : 0;
            }
            if (magic == MH_MAGIC_64 || magic == MH_MAGIC) {
                uint32_t ncmds = le32(fh + 16), scmds = le32(fh + 20);
                size_t hsz = (magic == MH_MAGIC_64) ? 32 : 28;
                if (scmds > 0 && scmds <= 1024 * 1024) {
                    std::vector<uint8_t> cmds(scmds);
                    if (pread(fd, cmds.data(), scmds, slice_off + (off_t)hsz) == (ssize_t)scmds) {
                        size_t pos = 0;
                        for (uint32_t i = 0; i < ncmds && pos + 8 <= scmds; i++) {
                            uint32_t cmd = le32(cmds.data() + pos), csz = le32(cmds.data() + pos + 4);
                            if (csz < 8) break;
                            if (cmd == LC_CODE_SIGNATURE && pos + 16 <= scmds) {
                                uint32_t doff = le32(cmds.data() + pos + 8), dsz = le32(cmds.data() + pos + 12);
                                if (dsz >= 12 && dsz <= 4 * 1024 * 1024) {
                                    std::vector<uint8_t> sb(dsz);
                                    if (pread(fd, sb.data(), dsz, slice_off + (off_t)doff) == (ssize_t)dsz)
                                        valid = cdhash_of_blob(sb.data(), dsz, hash);
                                }
                                break;
                            }
                            pos += csz;
                        }
                    }
                }
            }
        }
        close(fd);
    }
    cache_cdhash(path, want64, valid, hash);
    if (valid) memcpy(out, hash, 20);
    return valid;
}

// Executable cache mappings: GuestMem::sc_text_lo/hi (one contiguous text range on iOS 6).
static void note_sc_text(uint64_t addr, uint64_t sz, uint32_t initprot) {
    if (!(initprot & 4) || !sz || addr + sz > 0xffffffffull) return;
    uint32_t lo = mem::GuestMem::sc_text_lo.load(), hi = mem::GuestMem::sc_text_hi.load();
    if (!hi || addr < lo) mem::GuestMem::sc_text_lo = (uint32_t)addr;
    if (addr + sz > hi) mem::GuestMem::sc_text_hi = (uint32_t)(addr + sz);
}

uint32_t map_shared_cache(mem::GuestMem& m, const std::string& path, std::string& err, uint32_t* hi) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) { err = "cannot open " + path; return 0; }
    uint8_t hdr[0x200];
    if (pread(fd, hdr, sizeof hdr, 0) != (ssize_t)sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
        err = "bad shared cache header"; close(fd); return 0;
    }
    uint32_t mo = le32(hdr + 16), mc = le32(hdr + 20);
    uint32_t base = 0;
    if (!strncmp((const char*)hdr, "dyld_v1   arm64", 15)) {
        // arm64 cache: one contiguous range above 4 GB. Map the file privately at window offsets, then protect.
        uint64_t lo = ~0ull, hi64 = 0;
        for (uint32_t i = 0; i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr = le64(e), sz = le64(e + 8);
            lo = std::min(lo, addr); hi64 = std::max(hi64, addr + sz);
        }
        if (!mc || lo < kWin || hi64 > 2 * kWin) { err = "arm64 cache outside the window"; close(fd); return 0; }

        // iOS 10+ arm64 shared caches encode slide_info v2 rebase chains in the upper bits of pointers
        // inside mapping[1] (DATA). Even with slide=0, XNU clears those delta bits on page-in
        // (vm_shared_region_slide_page_v2). Build a single shared file-backed unslid copy of mapping[1]
        // once so all guest tasks map it MAP_PRIVATE with zero per-process RAM duplication.
        int rebased_data_fd = -1;
        uint64_t slide_off = le64(hdr + 0x38), slide_sz = le64(hdr + 0x40);
        if (mc >= 2 && slide_off > 0 && slide_sz >= 40) {
            uint32_t sver = 0;
            if (pread(fd, &sver, 4, (off_t)slide_off) == 4 && sver == 2) {
                const uint8_t* dmap = hdr + mo + 32 * 1;
                uint64_t data_sz = le64(dmap + 8), data_fo = le64(dmap + 16);
                static std::mutex sc_mu;
                static std::unordered_map<std::string, int> sc_fds;
                std::lock_guard<std::mutex> lk(sc_mu);
                auto it = sc_fds.find(path);
                if (it != sc_fds.end()) {
                    rebased_data_fd = it->second;
                } else {
                    struct stat st{};
                    fstat(fd, &st);
                    const char* tmpdir = getenv("TMPDIR");
                    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
                    char cname[512];
                    snprintf(cname, sizeof cname, "%s/ios5s_sc_v2_%llu_%llu.bin",
                             tmpdir, (unsigned long long)st.st_size, (unsigned long long)slide_off);
                    struct stat cst{};
                    int cfd = (stat(cname, &cst) == 0 && (uint64_t)cst.st_size == data_sz)
                              ? open(cname, O_RDONLY) : -1;
                    if (cfd < 0) {
                        std::vector<uint8_t> si(slide_sz);
                        if (pread(fd, si.data(), slide_sz, (off_t)slide_off) == (ssize_t)slide_sz) {
                            uint32_t ps = le32(si.data() + 4);
                            uint32_t pso = le32(si.data() + 8), psc = le32(si.data() + 12);
                            uint32_t peo = le32(si.data() + 16), pec = le32(si.data() + 20);
                            uint64_t dmask = le64(si.data() + 24), vadd = le64(si.data() + 32);
                            if (ps == 4096 && dmask != 0 && (uint64_t)pso + (uint64_t)psc * 2 <= slide_sz &&
                                (uint64_t)peo + (uint64_t)pec * 2 <= slide_sz) {
                                int dshift = __builtin_ctzll(dmask) - 2;
                                uint64_t vmask = ~dmask;
                                std::string tmpname = std::string(cname) + ".tmp";
                                int wfd = open(tmpname.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
                                if (wfd >= 0) {
                                    constexpr uint64_t kBatchPages = 256; // 1 MB chunks
                                    std::vector<uint8_t> buf(kBatchPages * ps);
                                    uint64_t npages = (data_sz + ps - 1) / ps;
                                    bool ok = true;
                                    auto rebase_chain = [&](uint8_t* pg, uint32_t off) {
                                        while (off + 8 <= ps) {
                                            uint64_t val;
                                            memcpy(&val, pg + off, 8);
                                            uint64_t delta = (val & dmask) >> dshift;
                                            uint64_t nv = val & vmask;
                                            if (nv != 0) nv += vadd;
                                            memcpy(pg + off, &nv, 8);
                                            if (delta == 0) break;
                                            off += (uint32_t)delta;
                                        }
                                    };
                                    for (uint64_t p0 = 0; p0 < npages && ok; p0 += kBatchPages) {
                                        uint64_t cnt = std::min<uint64_t>(kBatchPages, npages - p0);
                                        size_t bytes = (size_t)std::min<uint64_t>(cnt * ps, data_sz - p0 * ps);
                                        if (pread(fd, buf.data(), bytes, (off_t)(data_fo + p0 * ps)) != (ssize_t)bytes) { ok = false; break; }
                                        for (uint64_t j = 0; j < cnt; ++j) {
                                            uint64_t p = p0 + j;
                                            if (p >= psc) break;
                                            uint16_t entry = (uint16_t)(si[pso + 2 * p] | (si[pso + 2 * p + 1] << 8));
                                            if (entry == 0x4000) continue;
                                            uint8_t* pg = buf.data() + j * ps;
                                            if (entry & 0x8000) {
                                                uint32_t idx = entry & 0x3fff;
                                                while (idx < pec) {
                                                    uint16_t ex = (uint16_t)(si[peo + 2 * idx] | (si[peo + 2 * idx + 1] << 8));
                                                    rebase_chain(pg, (uint32_t)(ex & 0x3fff) * 4);
                                                    if (ex & 0x8000) break;
                                                    ++idx;
                                                }
                                            } else {
                                                rebase_chain(pg, (uint32_t)(entry & 0x3fff) * 4);
                                            }
                                        }
                                        size_t done = 0;
                                        while (done < bytes) {
                                            ssize_t wr = write(wfd, buf.data() + done, bytes - done);
                                            if (wr <= 0) { ok = false; break; }
                                            done += (size_t)wr;
                                        }
                                    }
                                    close(wfd);
                                    if (ok && rename(tmpname.c_str(), cname) == 0) {
                                        cfd = open(cname, O_RDONLY);
                                        fprintf(stderr, "[load64] unslid dyld_shared_cache slide_info v2 (%u pages) -> %s\n", psc, cname);
                                    } else {
                                        unlink(tmpname.c_str());
                                    }
                                }
                            }
                        }
                    }
                    if (cfd >= 0) {
                        sc_fds[path] = cfd;
                        rebased_data_fd = cfd;
                    }
                }
            }
        }

        for (uint32_t i = 0; i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr = le64(e), sz = le64(e + 8), fo = le64(e + 16);
            uint32_t o = (uint32_t)(addr - kWin);
            int use_fd = (i == 1 && rebased_data_fd >= 0) ? rebased_data_fd : fd;
            int64_t use_fo = (i == 1 && rebased_data_fd >= 0) ? 0 : (int64_t)fo;
            if (!m.map_private_file(o, (uint32_t)sz, mem::R | mem::W, use_fd, use_fo)) {
                if (!m.map(o, (uint32_t)sz, mem::R | mem::W)) { err = "map cache failed"; close(fd); return 0; }
                mem::GuestSpan buf(m, o, sz, false, true);
                ssize_t got = pread(use_fd, buf.data(), sz, (off_t)use_fo);
                buf.done(got);
                if (got != (ssize_t)sz) { err = "short cache read"; close(fd); return 0; }
            }
            m.protect(o, (uint32_t)sz, vmprot(le32(e + 28)));
        }
        if (hi && (uint32_t)(hi64 - kWin) > *hi) *hi = (uint32_t)(hi64 - kWin);
        close(fd);
        return (uint32_t)(lo - kWin);
    }
    // Preferred: map the whole cache file MAP_PRIVATE (clean pages file-backed, only patched or
    // written pages dirty). Needs one constant addr - file offset delta, 16K-congruent, no gaps.
    // IOSUSER_CACHE_ANON=1 forces the old pread into anonymous memory.
    if (mc > 0 && !getenv("IOSUSER_CACHE_ANON")) {
        uint64_t a0, s0, f0;
        memcpy(&a0, hdr + mo, 8); memcpy(&s0, hdr + mo + 8, 8); memcpy(&f0, hdr + mo + 16, 8);
        bool ok = f0 == 0 && (a0 & 0x3fff) == 0;
        uint64_t next_addr = a0, next_fo = 0;
        for (uint32_t i = 0; ok && i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr, sz, fo;
            memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8); memcpy(&fo, e + 16, 8);
            ok = addr == next_addr && fo == next_fo;
            next_addr = addr + sz; next_fo = fo + sz;
        }
        struct stat st;
        if (ok && fstat(fd, &st) == 0 && (uint64_t)st.st_size >= next_fo && next_addr <= 0xffffffffull &&
            m.map_private_file((uint32_t)a0, (uint32_t)(next_addr - a0), mem::R | mem::W, fd, 0)) {
            uint32_t top = (uint32_t)a0;
            for (uint32_t i = 0; i < mc; i++) {
                const uint8_t* e = hdr + mo + 32 * i;
                uint64_t addr, sz;
                memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8);
                m.protect((uint32_t)addr, (uint32_t)sz, vmprot(le32(e + 28)));
                note_sc_text(addr, sz, le32(e + 28));
                if (addr + sz > top) top = (uint32_t)(addr + sz);
            }
            if (hi && top > *hi) *hi = top;
            close(fd);
            return (uint32_t)a0;
        }
    }
    for (uint32_t i = 0; i < mc; i++) {
        const uint8_t* e = hdr + mo + 32 * i;
        uint64_t addr, sz, fo;
        memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8); memcpy(&fo, e + 16, 8);
        uint32_t initprot = le32(e + 28);
        note_sc_text(addr, sz, initprot);
        if (!m.map((uint32_t)addr, (uint32_t)sz, vmprot(initprot))) { err = "map cache failed"; close(fd); return 0; }
        mem::GuestSpan buf(m, (uint32_t)addr, sz, false, true);
        ssize_t got = pread(fd, buf.data(), sz, (off_t)fo);
        buf.done(got);
        if (got != (ssize_t)sz) { err = "short cache read"; close(fd); return 0; }
        if (stats::on) stats::fd_read(fd, (int64_t)fo, (int64_t)sz);
        if (i == 0) base = (uint32_t)addr;
        if (hi && addr + sz > *hi) *hi = (uint32_t)(addr + sz);
    }
    close(fd);
    return base;
}

uint32_t build_stack(mem::GuestMem& m, uint32_t top, uint32_t size, uint32_t mh,
                     const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                     const std::vector<std::string>& apple) {
    m.map(top - size, size, mem::R | mem::W);
    // Strings at the top.
    uint32_t p = top - 16;
    auto put = [&](const std::string& s) {
        p -= (uint32_t)s.size() + 1;
        m.write(p, s.c_str(), s.size() + 1);
        return p;
    };
    std::vector<uint32_t> a, e, ap;
    put(argv.empty() ? std::string() : argv[0]);  // exec path copy, like XNU
    for (auto& s : argv) a.push_back(put(s));
    for (auto& s : envp) e.push_back(put(s));
    for (auto& s : apple) ap.push_back(put(s));
    p &= ~15u;
    std::vector<uint32_t> words;
    words.push_back(mh);
    words.push_back((uint32_t)argv.size());
    for (auto v : a) words.push_back(v);
    words.push_back(0);
    for (auto v : e) words.push_back(v);
    words.push_back(0);
    for (auto v : ap) words.push_back(v);
    words.push_back(0);
    uint32_t sp = (p - (uint32_t)words.size() * 4) & ~15u;
    m.write(sp, words.data(), words.size() * 4);
    return sp;
}

uint32_t build_stack64(mem::GuestMem& m, uint32_t top, uint32_t size, uint32_t mh,
                       const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                       const std::vector<std::string>& apple) {
    m.map(top - size, size, mem::R | mem::W);
    uint32_t p = top - 16;
    auto put = [&](const std::string& s) {
        p -= (uint32_t)s.size() + 1;
        m.write(p, s.c_str(), s.size() + 1);
        return p;
    };
    auto va = [](uint32_t o) { return kWin + o; };
    std::vector<uint64_t> a, e, ap;
    put(argv.empty() ? std::string() : argv[0]);
    for (auto& s : argv) a.push_back(va(put(s)));
    for (auto& s : envp) e.push_back(va(put(s)));
    for (auto& s : apple) ap.push_back(va(put(s)));
    p &= ~15u;
    std::vector<uint64_t> words;
    words.push_back(va(mh));
    words.push_back(argv.size());
    for (auto v : a) words.push_back(v);
    words.push_back(0);
    for (auto v : e) words.push_back(v);
    words.push_back(0);
    for (auto v : ap) words.push_back(v);
    words.push_back(0);
    uint32_t sp = (p - (uint32_t)words.size() * 8) & ~15u;
    m.write(sp, words.data(), words.size() * 8);
    return sp;
}

}  // namespace loader
