// Jailbreak = a Cydia bootstrap unpacked into the phone's overlay (never into rootfs/: Erase iPhone undoes it).
// No kernel patches: ios-user has no code-signing checks and setuid() is not restricted, so the files are all
// a jailbreak needs. Bootstrap: Legacy-iOS-Kit's freeze.tar.gz (Cydia 1.1.30, apt, dpkg, bash, coreutils...), the
// one it installs for its iOS 6 jailbreaks. Pinned to a commit and checked by SHA-256.
#include "ipsw.h"
#include "lzma1.h"
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>

namespace ipsw {

const Bootstrap& cydia_bootstrap_ios6() {
    static const Bootstrap b = {
        "https://raw.githubusercontent.com/LukeZGD/Legacy-iOS-Kit/4b0a582f4d53e105be373b495734c8ed639fd634/resources/jailbreak/freeze.tar.gz",
        "15ed578226ffe74371ff7c3d2665a99f181c5597ed1aee5d95a9ef5da17a836f",
        8225876,
    };
    return b;
}

const Bootstrap& cydia_bootstrap_arm64_core() {
    static const Bootstrap b = {
        "https://assets.checkra.in/loader/ios/core/3bda4c4ddb50d7c89eec6260f42f7ba91535de64/strap.tar.lzma",
        "d18b3fdd82e3b9f188ccff1a3fcb9a67eb1eda2c42164f109cff0c1973f01708",
        14458876,
    };
    return b;
}

const Bootstrap& cydia_bootstrap_arm64_cydia() {
    static const Bootstrap b = {
        "https://assets.checkra.in/loader/ios/cydia/0d1e4d2daec4c4b528e918df6c20281d24a90950/cydia.tar.lzma",
        "400abcb7cf3586ae6ebbba17eeea2b2b06c35523383fa45c2d7bcad19f6b0712",
        1355948,
    };
    return b;
}

const Bootstrap& cydia_bootstrap_arm64_status() {
    static const Bootstrap b = {
        "https://assets.checkra.in/loader/ios/cydia/0d1e4d2daec4c4b528e918df6c20281d24a90950/cydia.status",
        "c62e5fa64435e92293b61efcd73572ce8c0aca1a2c344df41f8124f6d7b575ff",
        3318,
    };
    return b;
}

static std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

static bool sha256_file(const std::string& path, std::string* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    std::vector<uint8_t> buf(1 << 20);
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) CC_SHA256_Update(&c, buf.data(), (CC_LONG)n);
    fclose(f);
    uint8_t md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(md, &c);
    *out = hex(md, sizeof md);
    return true;
}

bool fetch_bootstrap(const Bootstrap& b, const std::string& src, const std::string& dest,
                     const std::function<bool(uint64_t, uint64_t)>& progress, std::string* err) {
    std::string have;
    if (sha256_file(dest, &have) && have == b.sha256) return true;   // cached
    std::string from = src.empty() ? b.url : src;
    DevPtr dev = from.rfind("http", 0) == 0 ? open_http(from, err) : open_file(from, err);
    if (!dev) {
        // Fallback to plain GET when a CDN/proxy ignores Range: bytes=0-0 (common on small metadata files).
        if (from.rfind("http", 0) == 0) {
            std::string body;
            long code = http_fetch(from, &body, "ClassicTouch/1.0");
            if (code == 200 && body.size() == b.size) {
                uint8_t md[CC_SHA256_DIGEST_LENGTH];
                CC_SHA256(body.data(), (CC_LONG)body.size(), md);
                if (hex(md, sizeof md) != b.sha256) { if (err) *err = "bootstrap: SHA-256 mismatch"; return false; }
                std::string part = dest + ".part";
                FILE* f = fopen(part.c_str(), "wb");
                if (!f) { if (err) *err = "bootstrap: cannot write " + part + ": " + strerror(errno); return false; }
                bool wok = fwrite(body.data(), 1, body.size(), f) == body.size() && fflush(f) == 0;
                fclose(f);
                if (!wok) { unlink(part.c_str()); if (err) *err = "bootstrap: write failed"; return false; }
                if (rename(part.c_str(), dest.c_str()) != 0) { if (err) *err = "bootstrap: " + std::string(strerror(errno)); return false; }
                if (progress) progress(b.size, b.size);
                return true;
            }
        }
        return false;
    }
    uint64_t total = dev->size();
    if (total != b.size) { *err = "bootstrap: unexpected size " + std::to_string(total); return false; }
    std::string part = dest + ".part";
    FILE* f = fopen(part.c_str(), "wb");
    if (!f) { *err = "bootstrap: cannot write " + part + ": " + strerror(errno); return false; }
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    std::vector<uint8_t> buf(1 << 20);
    for (uint64_t off = 0; off < total;) {
        size_t n = (size_t)std::min<uint64_t>(buf.size(), total - off);
        if (!dev->read(off, buf.data(), n)) { fclose(f); unlink(part.c_str()); *err = "bootstrap: download failed"; return false; }
        CC_SHA256_Update(&c, buf.data(), (CC_LONG)n);
        fwrite(buf.data(), 1, n, f);
        off += n;
        if (progress && !progress(off, total)) { fclose(f); unlink(part.c_str()); *err = "cancelled"; return false; }
    }
    bool wok = fflush(f) == 0;
    fclose(f);
    uint8_t md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(md, &c);
    if (!wok) { unlink(part.c_str()); *err = "bootstrap: write failed"; return false; }
    if (hex(md, sizeof md) != b.sha256) { unlink(part.c_str()); *err = "bootstrap: SHA-256 mismatch"; return false; }
    if (rename(part.c_str(), dest.c_str()) != 0) { *err = "bootstrap: " + std::string(strerror(errno)); return false; }
    return true;
}

// ---- guest paths over two layers (overlay wins, rootfs below) ----
namespace {
struct Layers {
    std::string root, ov;
    // lstat of the guest path in the top layer that has it. 0 = none, else the S_IFMT bits.
    mode_t kind(const std::string& g, std::string* host = nullptr) const {
        struct stat st;
        if (lstat((ov + g).c_str(), &st) == 0) { if (host) *host = ov + g; return st.st_mode & S_IFMT; }
        if (lstat((root + g).c_str(), &st) == 0) { if (host) *host = root + g; return st.st_mode & S_IFMT; }
        return 0;
    }
};

std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> v;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string c = p.substr(i, j - i);
        if (!c.empty() && c != ".") {
            if (c == "..") { if (!v.empty()) v.pop_back(); }
            else v.push_back(c);
        }
        i = j + 1;
    }
    return v;
}

// Guest directory path with every symlink resolved through the layers ("" = /). False on a loop or a non-directory.
bool resolve_dir(const Layers& L, const std::string& guest, std::string* out) {
    std::vector<std::string> todo = split(guest), done;
    for (int hops = 0; !todo.empty();) {
        std::string comp = todo.front();
        todo.erase(todo.begin());
        std::string cur;
        for (auto& c : done) cur += "/" + c;
        std::string cand = cur + "/" + comp, host;
        mode_t k = L.kind(cand, &host);
        if (k == S_IFLNK) {
            if (++hops > 40) return false;
            char t[1024];
            ssize_t n = readlink(host.c_str(), t, sizeof t - 1);
            if (n <= 0) return false;
            t[n] = 0;
            std::string rest;
            for (auto& c : todo) rest += "/" + c;
            todo = split((t[0] == '/' ? std::string(t) : cur + "/" + t) + rest);
            done.clear();
            continue;
        }
        if (k != 0 && k != S_IFDIR) return false;
        done.push_back(comp);
    }
    out->clear();
    for (auto& c : done) *out += "/" + c;
    return true;
}

bool mkdirs_ov(const Layers& L, const std::string& g) {   // g resolved: real directories in one layer or none
    std::string cur;
    for (auto& c : split(g)) {
        cur += "/" + c;
        struct stat st;
        if (lstat((L.ov + cur).c_str(), &st) == 0) { if (!S_ISDIR(st.st_mode)) return false; continue; }
        if (mkdir((L.ov + cur).c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
    return true;
}

uint64_t octal(const char* p, size_t n) {
    if ((uint8_t)p[0] & 0x80) {   // base-256 (GNU, big files)
        uint64_t v = 0;
        for (size_t i = 1; i < n; i++) v = v << 8 | (uint8_t)p[i];
        return v;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n && p[i]; i++) if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (p[i] - '0');
    return v;
}

// Tar member name -> clean relative guest path ("" = skip). Rejects absolute names and "..".
bool clean_name(const std::string& n, std::string* out) {
    if (!n.empty() && n[0] == '/') return false;
    out->clear();
    size_t i = 0;
    while (i <= n.size()) {
        size_t j = n.find('/', i);
        if (j == std::string::npos) j = n.size();
        std::string c = n.substr(i, j - i);
        if (c == "..") return false;
        if (!c.empty() && c != ".") *out += "/" + c;
        i = j + 1;
    }
    return true;
}

// The app container may refuse S_ISUID (login, su, cydo): the emulator then takes the mark from
// <overlay>/.ios-user-suid, host inode numbers one per line (kern/vfs.cpp Vfs::is_setuid).
static void note_setuid(const std::string& overlay, const std::string& path, mode_t mode) {
    struct stat st;
    if (!(mode & S_ISUID) || stat(path.c_str(), &st) != 0 || (st.st_mode & S_ISUID)) return;
    if (FILE* f = fopen((overlay + "/.ios-user-suid").c_str(), "a")) { fprintf(f, "%llu\n", (unsigned long long)st.st_ino); fclose(f); }
}

bool write_file(const std::string& path, const uint8_t* p, size_t n, mode_t mode) {
    unlink(path.c_str());
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) { close(fd); return false; }
        off += (size_t)w;
    }
    close(fd);
    if (chmod(path.c_str(), mode & 07777) != 0) chmod(path.c_str(), mode & 0777);   // setuid may be refused: cydo runs anyway
    return true;
}

} // namespace

void repair_setuid_marks(const std::string& tarball, const std::string& overlay) {
    const std::string done = overlay + "/.ios-user-suid-bootstrap";
    struct stat st;
    if (!overlay_jailbroken(overlay) || stat(done.c_str(), &st) == 0) return;
    gzFile gz = gzopen(tarball.c_str(), "rb");
    if (!gz) return;
    std::vector<uint8_t> tar, buf(1 << 20);
    int n;
    while ((n = gzread(gz, buf.data(), (unsigned)buf.size())) > 0) tar.insert(tar.end(), buf.begin(), buf.begin() + n);
    gzclose(gz);
    if (n < 0) return;
    std::set<uint64_t> have;
    {
        std::ifstream f(overlay + "/.ios-user-suid");
        uint64_t ino;
        while (f >> ino) have.insert(ino);
    }
    std::string longname;
    for (size_t off = 0; off + 512 <= tar.size();) {
        const char* h = (const char*)&tar[off];
        if (!h[0]) break;
        uint64_t size = octal(h + 124, 12);
        char type = h[156];
        size_t data = off + 512;
        if (data + size > tar.size()) break;
        off = data + ((size + 511) & ~(uint64_t)511);
        std::string name = longname.empty() ? std::string(h, strnlen(h, 100)) : longname;
        if (longname.empty() && !memcmp(h + 257, "ustar", 5) && h[345]) name = std::string(h + 345, strnlen(h + 345, 155)) + "/" + name;
        if (type == 'L') { longname.assign((const char*)&tar[data], strnlen((const char*)&tar[data], (size_t)size)); continue; }
        if (type == 'x') {
            std::string recs((const char*)&tar[data], (size_t)size);
            size_t p = recs.find(" path=");
            if (p != std::string::npos) longname = recs.substr(p + 6, recs.find('\n', p) - p - 6);
            continue;
        }
        longname.clear();
        mode_t mode = (mode_t)octal(h + 100, 8);
        std::string rel;
        if (!(mode & S_ISUID) || (type != '0' && type != '\0' && type != '7' && type != '1') || !clean_name(name, &rel) || rel.empty()) continue;
        if (stat((overlay + rel).c_str(), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & S_ISUID)) continue;
        if (have.insert((uint64_t)st.st_ino).second) {
            if (FILE* f = fopen((overlay + "/.ios-user-suid").c_str(), "a")) { fprintf(f, "%llu\n", (unsigned long long)st.st_ino); fclose(f); }
            fprintf(stderr, "[jailbreak] set-user-ID mark: %s\n", rel.c_str());
        }
    }
    write_file(done, nullptr, 0, 0644);
}

bool overlay_jailbroken(const std::string& overlay) {
    struct stat st;
    return lstat((overlay + "/Applications/Cydia.app/Info.plist").c_str(), &st) == 0;
}

bool queue_substrate_safe_mode(const std::string& overlay) {
    // /var is a symlink to private/var in rootfs; the overlay keeps the real path. Folders the overlay lacks are
    // made host-owned like any rootfs copy-up; a booted overlay already has Preferences.
    std::string dir = overlay + "/private/var/mobile/Library/Preferences";
    std::string p;
    for (size_t i = overlay.size() + 1; i <= dir.size(); i++)
        if (i == dir.size() || dir[i] == '/') { p = dir.substr(0, i); mkdir(p.c_str(), 0755); }
    int fd = open((dir + "/com.saurik.mobilesubstrate.dat").c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) return false;
    close(fd);
    return true;
}

// Unpack one tar into the overlay. replace: a later package over the bootstrap (symlinks replace files).
static std::string unpack_tar(const std::vector<uint8_t>& tar, const Layers& L, const JailbreakOptions& o, JailbreakResult& R,
                              bool replace, const std::function<void(uint64_t, uint64_t)>& progress) {
    std::vector<uint8_t> buf(1 << 20);
    std::string longname, longlink;
    size_t off = 0;
    while (off + 512 <= tar.size()) {
        const char* h = (const char*)&tar[off];
        if (!h[0]) break;   // end-of-archive block
        uint64_t size = octal(h + 124, 12);
        char type = h[156];
        size_t data = off + 512;
        if (data + size > tar.size()) return "tar: truncated";
        off = data + ((size + 511) & ~(uint64_t)511);
        if (progress) progress(off, tar.size());
        std::string name = longname.empty() ? std::string(h, strnlen(h, 100)) : longname;
        std::string link = longlink.empty() ? std::string(h + 157, strnlen(h + 157, 100)) : longlink;
        if (longname.empty() && !memcmp(h + 257, "ustar", 5) && h[345]) name = std::string(h + 345, strnlen(h + 345, 155)) + "/" + name;
        if (type == 'L' || type == 'K') {
            std::string s((const char*)&tar[data], (size_t)size);
            s.resize(strnlen(s.c_str(), s.size()));
            (type == 'L' ? longname : longlink) = s;
            continue;
        }
        if (type == 'x' || type == 'g') {   // pax: path / linkpath records only
            std::string recs((const char*)&tar[data], (size_t)size);
            for (size_t i = 0; i < recs.size();) {
                size_t sp = recs.find(' ', i);
                if (sp == std::string::npos) break;
                size_t len = (size_t)atol(recs.c_str() + i);
                if (!len || i + len > recs.size()) break;
                std::string kv = recs.substr(sp + 1, i + len - sp - 2);
                if (type == 'x' && kv.rfind("path=", 0) == 0) longname = kv.substr(5);
                if (type == 'x' && kv.rfind("linkpath=", 0) == 0) longlink = kv.substr(9);
                i += len;
            }
            continue;
        }
        longname.clear();
        longlink.clear();
        mode_t mode = (mode_t)octal(h + 100, 8);

        std::string rel;
        if (!clean_name(name, &rel)) { R.skipped++; continue; }
        if (rel.empty()) continue;
        if (rel == "/dev" || rel.rfind("/dev/", 0) == 0) { R.skipped++; continue; }   // devfs is the emulator's
        // Patcyh needs firmware >= 8.3: on iOS 6 Cydia's first run asks to remove it. Legacy-iOS-Kit drops it below
        // 8.3 too (its files, its dpkg/info, its status entry: below).
        if (rel.find("patcyh") != std::string::npos) { R.skipped++; continue; }
        size_t slash = rel.rfind('/');
        std::string parent, base = rel.substr(slash + 1);
        if (!resolve_dir(L, rel.substr(0, slash), &parent) || !mkdirs_ov(L, parent)) {
            R.skipped++;
            continue;
        }
        std::string g = parent + "/" + base, host = o.overlay + g;
        mode_t have = L.kind(g);
        switch (type) {
            case '5':   // directory: keep what the layers have (a rootfs symlink like /var stays a symlink)
                if (have == S_IFLNK || (have && have != S_IFDIR)) { R.skipped++; break; }
                if (!mkdirs_ov(L, g)) { R.errors++; break; }
                chmod(host.c_str(), (mode & 07777) | 0700);
                R.dirs++;
                break;
            case '2':   // symlink: verbatim (never followed here: /usr/lib/_ncurses -> /usr/lib is a guest path)
                if (have && !(replace && have != S_IFDIR)) { R.skipped++; break; }
                if (replace) unlink(host.c_str());   // overlay copy only; a rootfs file is shadowed by the link
                if (symlink(link.c_str(), host.c_str()) != 0) { R.errors++; break; }
                R.symlinks++;
                break;
            case '1': {   // hard link: a copy of the earlier member
                std::string lrel, lpar;
                if (!clean_name(link, &lrel) || lrel.empty()) { R.errors++; break; }
                size_t ls = lrel.rfind('/');
                if (have == S_IFDIR || have == S_IFLNK || !resolve_dir(L, lrel.substr(0, ls), &lpar)) { R.skipped++; break; }
                std::string src;
                if (L.kind(lpar + lrel.substr(ls), &src) != S_IFREG) { R.errors++; break; }
                FILE* f = fopen(src.c_str(), "rb");
                std::vector<uint8_t> d;
                if (f) { int c; while ((c = fread(buf.data(), 1, buf.size(), f)) > 0) d.insert(d.end(), buf.begin(), buf.begin() + c); fclose(f); }
                struct stat ss;
                stat(src.c_str(), &ss);
                if (!f || !write_file(host, d.data(), d.size(), ss.st_mode)) { R.errors++; break; }
                note_setuid(o.overlay, host, ss.st_mode);
                R.files++;
                break;
            }
            case '0': case '\0': case '7':
                if (have == S_IFDIR || have == S_IFLNK) { R.skipped++; break; }
                if (!write_file(host, &tar[data], (size_t)size, mode)) { R.errors++; break; }
                note_setuid(o.overlay, host, mode);
                R.files++;
                R.bytes += size;
                break;
            default:
                R.skipped++;
        }
    }
    return "";
}

JailbreakResult install_bootstrap(const JailbreakOptions& o) {
    JailbreakResult R;
    auto fail = [&](const std::string& e) { R.error = e; return R; };
    Layers L{o.rootfs, o.overlay};
    struct stat st;
    if (stat((o.rootfs + "/sbin/launchd").c_str(), &st) != 0) return fail("no rootfs at " + o.rootfs);
    if (stat(o.overlay.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("no overlay at " + o.overlay);

    // gunzip into memory (the bootstrap is ~25 MB unpacked).
    gzFile gz = gzopen(o.tarball.c_str(), "rb");
    if (!gz) return fail("cannot open " + o.tarball);
    std::vector<uint8_t> tar;
    std::vector<uint8_t> buf(1 << 20);
    int n;
    while ((n = gzread(gz, buf.data(), (unsigned)buf.size())) > 0) tar.insert(tar.end(), buf.begin(), buf.begin() + n);
    int zerr = 0;
    const char* zmsg = gzerror(gz, &zerr);
    gzclose(gz);
    if (n < 0 || (zerr != Z_OK && zerr != Z_STREAM_END)) return fail(std::string("gunzip: ") + (zmsg ? zmsg : "error"));

    if (std::string e = unpack_tar(tar, L, o, R, false, o.progress); !e.empty()) return fail(e);
    if (R.files == 0) return fail("tar: no files");

    // APT 0.7 Strict (lib) 0.7.25.3-16 over the bootstrap's -14 (32-bit iOS 6 only, when embedded).
#if defined(__has_embed) && __has_embed("bootstrap/apt7-lib_0.7.25.3-16.tar.gz")
    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
        static const unsigned char kApt[] = {
#embed "bootstrap/apt7-lib_0.7.25.3-16.tar.gz"
        };
#pragma clang diagnostic pop
        std::vector<uint8_t> apt;
        z_stream z{};
        if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) return fail("apt7-lib: inflate");
        z.next_in = (Bytef*)kApt;
        z.avail_in = sizeof kApt;
        std::vector<uint8_t> chunk(1 << 20);
        int zr;
        do {
            z.next_out = chunk.data();
            z.avail_out = (uInt)chunk.size();
            zr = inflate(&z, Z_NO_FLUSH);
            apt.insert(apt.end(), chunk.data(), chunk.data() + (chunk.size() - z.avail_out));
        } while (zr == Z_OK);
        inflateEnd(&z);
        if (zr != Z_STREAM_END) return fail("apt7-lib: gunzip");
        if (std::string e = unpack_tar(apt, L, o, R, true, nullptr); !e.empty()) return fail("apt7-lib: " + e);
    }
#endif
    {   // dpkg's status: drop com.saurik.patcyh's stanza, apt7-lib is -16 (stanzas end at a blank line)
        std::string dir;
        if (resolve_dir(L, "/private/var/lib/dpkg", &dir)) {
            std::string path = o.overlay + dir + "/status";
            std::ifstream in(path, std::ios::binary);
            std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()), out;
            for (size_t i = 0; i < s.size();) {
                size_t e = s.find("\n\n", i);
                e = e == std::string::npos ? s.size() : e + 2;
                std::string st = s.substr(i, e - i);
                if (st.rfind("Package: apt7-lib\n", 0) == 0) {
                    auto set = [&](const std::string& from, const std::string& to) {
                        size_t p = st.find(from);
                        if (p != std::string::npos) st.replace(p, from.size(), to);
                    };
                    set("\nInstalled-Size: 2028\n", "\nInstalled-Size: 1660\n");
                    set("\nVersion: 0.7.25.3-14\n", "\nVersion: 0.7.25.3-16\n");
                }
                if (st.rfind("Package: com.saurik.patcyh\n", 0) != 0) out += st;
                i = e;
            }
            if (in && out != s) { in.close(); write_file(path, (const uint8_t*)out.data(), out.size(), 0644); }
        }
    }

    // No stashing: Cydia's first run would otherwise move /Applications, /usr/share, ... into /var/stash, which here
    // copies whole rootfs trees up into the overlay.
    write_file(o.overlay + "/.cydia_no_stash", nullptr, 0, 0644);
    // Cydia's first run (Version 0) adds BigBoss, apt.modmyi.com, cydia.zodttd.com and ultrasn0w; the last three
    // are gone and stay as failing repos. It imports /var/lib/cydia/metadata.plist into its preferences once, then
    // deletes it: a Version 1 list there skips those defaults. ModMyi and ZodTTD live on as saurik's mirrors;
    // apt.saurik.com is always written by Cydia itself.
    static const char kSources[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>Version</key><integer>1</integer>\n"
        "\t<key>Sources</key>\n\t<dict>\n"
        "\t\t<key>deb:http://apt.thebigboss.org/repofiles/cydia/:stable</key>\n"
        "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>http://apt.thebigboss.org/repofiles/cydia/</string>"
        "<key>Distribution</key><string>stable</string><key>Sections</key><array><string>main</string></array></dict>\n"
        "\t\t<key>deb:http://modmyi.saurik.com/:stable</key>\n"
        "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>http://modmyi.saurik.com/</string>"
        "<key>Distribution</key><string>stable</string><key>Sections</key><array><string>main</string></array></dict>\n"
        "\t\t<key>deb:http://zodttd.saurik.com/repo/cydia/:stable</key>\n"
        "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>http://zodttd.saurik.com/repo/cydia/</string>"
        "<key>Distribution</key><string>stable</string><key>Sections</key><array><string>main</string></array></dict>\n"
        "\t\t<key>deb:https://lukezgd.github.io/repo/:./</key>\n"
        "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>https://lukezgd.github.io/repo/</string>"
        "<key>Distribution</key><string>./</string><key>Sections</key><array/></dict>\n"
        "\t\t<key>deb:http://cydia.invoxiplaygames.uk/:./</key>\n"
        "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>http://cydia.invoxiplaygames.uk/</string>"
        "<key>Distribution</key><string>./</string><key>Sections</key><array/></dict>\n"
        "\t</dict>\n</dict>\n</plist>\n";
    std::string meta_dir;
    if (resolve_dir(L, "/private/var/lib/cydia", &meta_dir) && mkdirs_ov(L, meta_dir))
        write_file(o.overlay + meta_dir + "/metadata.plist", (const uint8_t*)kSources, sizeof(kSources) - 1, 0644);
    // The Home screen icon comes from Cydia's own boot job (no /var/lib/cydia/firmware.ver yet: it runs uicache),
    // started by the syslogd wrapper (apprt/ios/guest/syslogd-wrap.c). installd's app cache is left alone.
    R.ok = R.errors == 0;
    if (!R.ok) R.error = std::to_string(R.errors) + " bootstrap files could not be written";
    return R;
}

static bool read_whole_file(const std::string& path, std::vector<uint8_t>& out, std::string* err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    fseeko(f, 0, SEEK_END);
    off_t sz = ftello(f);
    fseeko(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (256ll << 20)) { fclose(f); if (err) *err = "invalid file size: " + path; return false; }
    out.resize((size_t)sz);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    if (!ok && err) *err = "read failed: " + path;
    return ok;
}

JailbreakResult install_bootstrap_arm64(const Arm64JailbreakOptions& o) {
    JailbreakResult R;
    auto fail = [&](const std::string& e) { R.error = e; return R; };
    struct stat st;
    if (stat((o.rootfs + "/sbin/launchd").c_str(), &st) != 0) return fail("no rootfs at " + o.rootfs);
    mkdir(o.overlay.c_str(), 0755);
    if (stat(o.overlay.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("cannot create overlay at " + o.overlay);
    std::string cache = o.cache_dir.empty() ? (o.overlay + "/.jb-cache") : o.cache_dir;
    mkdir(cache.c_str(), 0755);

    std::string err;
    const std::string core_path = cache + "/strap-arm64.tar.lzma";
    const std::string cydia_path = cache + "/cydia-arm64.tar.lzma";
    const std::string status_path = cache + "/cydia-arm64.status";

    auto dl_cb = [&](const char* stage) {
        return [&, stage](uint64_t d, uint64_t t) -> bool {
            return !o.progress || o.progress(stage, d, t);
        };
    };
    if (!fetch_bootstrap(cydia_bootstrap_arm64_core(), "", core_path, dl_cb("Downloading Bootstrap (Elucubratus arm64)..."), &err))
        return fail(err);
    if (!fetch_bootstrap(cydia_bootstrap_arm64_cydia(), "", cydia_path, dl_cb("Downloading Cydia (arm64)..."), &err))
        return fail(err);
    if (!fetch_bootstrap(cydia_bootstrap_arm64_status(), "", status_path, dl_cb("Downloading Cydia metadata..."), &err))
        return fail(err);

    Layers L{o.rootfs, o.overlay};
    JailbreakOptions jo;
    jo.rootfs = o.rootfs;
    jo.overlay = o.overlay;

    // 1. Decompress & unpack core Elucubratus arm64 bootstrap
    {
        if (o.progress && !o.progress("Extracting Bootstrap (arm64)...", 0, 100)) return fail("cancelled");
        std::vector<uint8_t> lz, tar;
        if (!read_whole_file(core_path, lz, &err)) return fail(err);
        if (!lzma1_decompress(lz.data(), lz.size(), tar, &err)) return fail("core bootstrap: " + err);
        lz.clear(); lz.shrink_to_fit();
        bool cancelled = false;
        std::string e = unpack_tar(tar, L, jo, R, true, [&](uint64_t d, uint64_t t) {
            if (!cancelled && o.progress && !o.progress("Extracting Bootstrap (arm64)...", d, t)) cancelled = true;
        });
        if (cancelled) return fail("cancelled");
        if (!e.empty()) return fail("core bootstrap: " + e);
    }

    // 2. Decompress & unpack arm64 Cydia.app + cydo
    {
        if (o.progress && !o.progress("Installing Cydia (arm64)...", 0, 100)) return fail("cancelled");
        std::vector<uint8_t> lz, tar;
        if (!read_whole_file(cydia_path, lz, &err)) return fail(err);
        if (!lzma1_decompress(lz.data(), lz.size(), tar, &err)) return fail("cydia: " + err);
        lz.clear(); lz.shrink_to_fit();
        bool cancelled = false;
        std::string e = unpack_tar(tar, L, jo, R, true, [&](uint64_t d, uint64_t t) {
            if (!cancelled && o.progress && !o.progress("Installing Cydia (arm64)...", d, t)) cancelled = true;
        });
        if (cancelled) return fail("cancelled");
        if (!e.empty()) return fail("cydia: " + e);
    }

    if (o.progress) o.progress("Configuring Cydia & dpkg...", 90, 100);

    // 3. Merge cydia.status into dpkg/status (Elucubratus stores dpkg DB in /Library/dpkg/status)
    {
        std::vector<uint8_t> cstat;
        if (read_whole_file(status_path, cstat, &err)) {
            std::string dpkg_dir;
            if (!resolve_dir(L, "/Library/dpkg", &dpkg_dir) || !mkdirs_ov(L, dpkg_dir)) {
                dpkg_dir = "/Library/dpkg";
                mkdirs_ov(L, dpkg_dir);
            }
            std::string sp = o.overlay + dpkg_dir + "/status";
            std::ifstream in(sp, std::ios::binary);
            std::string cur((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            if (cur.find("Package: cydia\n") == std::string::npos) {
                if (!cur.empty() && cur.back() != '\n') cur += '\n';
                if (!cur.empty() && (cur.size() < 2 || cur[cur.size() - 2] != '\n')) cur += '\n';
                cur.append(reinterpret_cast<const char*>(cstat.data()), cstat.size());
                write_file(sp, reinterpret_cast<const uint8_t*>(cur.data()), cur.size(), 0644);
            }
        }
    }

    // 4. Prevent Cydia stashing & configure working arm64 apt repos (Bingner Elucubratus + BigBoss)
    write_file(o.overlay + "/.cydia_no_stash", nullptr, 0, 0644);
    write_file(o.overlay + "/.installed_unc0ver", nullptr, 0, 0644);
    {
        std::string apt_dir;
        if (resolve_dir(L, "/private/etc/apt/sources.list.d", &apt_dir) && mkdirs_ov(L, apt_dir)) {
            static const char kAptSources[] =
                "deb https://apt.bingner.com/ ios/1443.00 main\n"
                "deb http://apt.thebigboss.org/repofiles/cydia/ stable main\n";
            write_file(o.overlay + apt_dir + "/cydia.list",
                       reinterpret_cast<const uint8_t*>(kAptSources), sizeof(kAptSources) - 1, 0644);
        }
        std::string meta_dir;
        if (resolve_dir(L, "/private/var/lib/cydia", &meta_dir) && mkdirs_ov(L, meta_dir)) {
            static const char kArm64Meta[] =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n"
                "\t<key>Version</key><integer>1</integer>\n"
                "\t<key>Sources</key>\n\t<dict>\n"
                "\t\t<key>deb:https://apt.bingner.com/:ios/1443.00</key>\n"
                "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>https://apt.bingner.com/</string>"
                "<key>Distribution</key><string>ios/1443.00</string><key>Sections</key><array><string>main</string></array></dict>\n"
                "\t\t<key>deb:http://apt.thebigboss.org/repofiles/cydia/:stable</key>\n"
                "\t\t<dict><key>Type</key><string>deb</string><key>URI</key><string>http://apt.thebigboss.org/repofiles/cydia/</string>"
                "<key>Distribution</key><string>stable</string><key>Sections</key><array><string>main</string></array></dict>\n"
                "\t</dict>\n</dict>\n</plist>\n";
            write_file(o.overlay + meta_dir + "/metadata.plist",
                       reinterpret_cast<const uint8_t*>(kArm64Meta), sizeof(kArm64Meta) - 1, 0644);
        }
    }

    // 5. One-shot LaunchDaemon to register /Applications/Cydia.app with LaunchServices on first boot
    {
        std::string ld_dir = "/System/Library/LaunchDaemons";
        if (mkdirs_ov(L, ld_dir)) {
            static const char kUicachePlist[] =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n"
                "\t<key>Label</key><string>com.classictouch.uicache</string>\n"
                "\t<key>ProgramArguments</key><array>\n"
                "\t\t<string>/bin/sh</string>\n"
                "\t\t<string>-c</string>\n"
                "\t\t<string>if [ ! -f /var/lib/cydia/.uicache_done ]; then sleep 4; /usr/bin/uicache -p /Applications/Cydia.app &amp;&amp; touch /var/lib/cydia/.uicache_done; fi</string>\n"
                "\t</array>\n"
                "\t<key>RunAtLoad</key><true/>\n"
                "\t<key>UserName</key><string>root</string>\n"
                "</dict>\n</plist>\n";
            write_file(o.overlay + ld_dir + "/com.classictouch.uicache.plist",
                       reinterpret_cast<const uint8_t*>(kUicachePlist), sizeof(kUicachePlist) - 1, 0644);
        }
    }

    if (o.progress) o.progress("Bootstrap & Cydia ready", 100, 100);
    R.ok = (R.files > 0 && R.errors == 0 && overlay_jailbroken(o.overlay));
    if (!R.ok && R.error.empty()) {
        R.error = R.errors ? (std::to_string(R.errors) + " bootstrap files could not be written")
                           : "Cydia.app missing after bootstrap unpack";
    }
    return R;
}

} // namespace ipsw
