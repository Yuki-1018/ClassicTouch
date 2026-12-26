// Orchestration: ipsw (path or URL) -> outdir/rootfs + outdir/DeviceTree.bin.
#include "ipsw.h"
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace ipsw {

namespace {
bool starts(const std::string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }
std::string plist_after(const std::string& x, size_t from, const char* key) {   // <key>K</key> <string>V</string>
    size_t k = x.find(std::string("<key>") + key + "</key>", from);
    if (k == std::string::npos) return "";
    size_t a = x.find("<string>", k), z = x.find("</string>", k);
    if (a == std::string::npos || z == std::string::npos) return "";
    return x.substr(a + 8, z - a - 8);
}
}

bool extract_dmg(const std::string& dmg, const Keys& keys, const std::string& outdir, ExtractStats* stats,
                 const std::function<bool(const char*, uint64_t, uint64_t)>& progress, std::string* perr) {
    std::string err;
    ::mkdir(outdir.c_str(), 0755);
    std::string rootdir = outdir + "/rootfs";
    bool ok = false;
    {
        DevPtr f = open_file(dmg, &err), cur = f;
        if (f && is_encrcdsa(*f)) {
            if (keys.rootfs.size() != 36) err = "the rootfs is encrypted: need the 36-byte rootfs key";
            else cur = open_encrcdsa(f, keys.rootfs.data(), &err);
        }
        std::vector<DmgPart> parts;
        DevPtr udif = cur ? open_udif(cur, &parts, &err) : nullptr;
        uint64_t raw_base = 0;
        if (!udif && cur) {   // raw image, no koly (iOS 12 root dmg): scan for APFS/HFS+ at block offsets
            for (uint64_t off = 0; off <= (8ull << 20); off += 512)
                if (apfs_probe(*cur, off) || hfs_probe(*cur, off)) { raw_base = off; udif = cur; err.clear(); break; }
        }
        if (udif) {
            uint64_t base = ~0ull;
            bool is_apfs = false;
            if (hfs_probe(*udif, raw_base)) base = raw_base;
            else if (apfs_probe(*udif, raw_base)) { base = raw_base; is_apfs = true; }
            else {
                for (auto& p : parts) {
                    if (hfs_probe(*udif, p.first_byte)) { base = p.first_byte; break; }
                    if (apfs_probe(*udif, p.first_byte)) { base = p.first_byte; is_apfs = true; break; }
                }
            }
            if (base == ~0ull) err = "no HFS+ or APFS volume found in the dmg (wrong key?)";
            else if (is_apfs) ok = apfs_extract(udif, base, rootdir, outdir + "/rootfs.manifest.tsv", stats,
                                                [&](uint64_t d, uint64_t t) { return !progress || progress("decrypt+extract", d, t); }, &err);
            else ok = hfs_extract(udif, base, rootdir, outdir + "/rootfs.manifest.tsv", stats,
                                  [&](uint64_t d, uint64_t t) { return !progress || progress("decrypt+extract", d, t); }, &err);
        }
    }
    if (!ok) {   // surface image magic for opaque failures
        DevPtr f = open_file(dmg, nullptr);
        uint8_t h[64] = {0};
        if (f) f->read(0, h, sizeof h);
        fprintf(stderr, "extract_dmg head:");
        for (int i = 0; i < 32; i++) fprintf(stderr, " %02x", h[i]);
        fprintf(stderr, "\n");
    }
    if (!ok && perr) *perr = err.empty() ? "extract failed" : err;
    return ok;
}

BuildResult build_root(const BuildOptions& o) {
    BuildResult R;
    auto fail = [&](const std::string& m) { R.ok = false; R.error = m; return R; };
    auto prog = [&](const char* s, uint64_t d, uint64_t t) { return !o.progress || o.progress(s, d, t); };
    std::string err;
    ::mkdir(o.outdir.c_str(), 0755);

    DevPtr src = (starts(o.ipsw, "http://") || starts(o.ipsw, "https://")) ? open_http(o.ipsw, &err) : open_file(o.ipsw, &err);
    if (!src) return fail(err);
    Zip zip;
    if (!zip.open(src, &err)) return fail(err);

    // Which dmg is the root filesystem: BuildManifest (iOS 4+) or Restore.plist (iOS 3).
    std::string os_dmg;
    std::vector<uint8_t> raw;
    if (auto* e = zip.find("BuildManifest.plist")) {
        if (zip.read_all(*e, &raw, &err)) {
            std::string x(raw.begin(), raw.end());
            // "<key>OS</key>" also appears in Info/VariantContents before the
            // Manifest dict; taking the next Path from there yields the
            // AppleLogo im4p, not the root dmg. Anchor at Manifest first.
            size_t m = x.find("<key>Manifest</key>");
            size_t k = m == std::string::npos ? std::string::npos : x.find("<key>OS</key>", m);
            if (k != std::string::npos) os_dmg = plist_after(x, k, "Path");
            if (os_dmg.size() < 4 || os_dmg.compare(os_dmg.size() - 4, 4, ".dmg") != 0) os_dmg.clear();
        }
    }
    if (os_dmg.empty())
        if (auto* e = zip.find("Restore.plist"))
            if (zip.read_all(*e, &raw, &err)) {
                std::string x(raw.begin(), raw.end());
                size_t k = x.find("<key>SystemRestoreImages</key>");
                if (k != std::string::npos) os_dmg = plist_after(x, k, "User");
            }
    if (os_dmg.empty()) {   // iPhone OS 1.x: Restore.plist names it differently; the rootfs is the largest dmg
        uint64_t best = 0;
        for (auto& e : zip.entries())
            if (e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".dmg") == 0 && e.name.find('/') == std::string::npos &&
                e.usize > best) { best = e.usize; os_dmg = e.name; }
    }
    if (os_dmg.empty()) return fail("cannot find the root filesystem dmg in the IPSW");
    const ZipEntry* de = zip.find(os_dmg);
    if (!de) return fail("IPSW has no " + os_dmg);
    R.os_dmg = os_dmg;

    // DeviceTree: img3 (iOS 2+), im4p (A7+), or 8900-wrapped img2 (iPhone OS 1.x)
    const ZipEntry* dt = nullptr;
    bool dt_img2 = false, dt_im4p = false;
    for (auto& e : zip.entries()) {
        size_t s = e.name.rfind('/');
        std::string b = s == std::string::npos ? e.name : e.name.substr(s + 1);
        bool i3 = b.size() > 5 && b.compare(b.size() - 5, 5, ".img3") == 0, i2 = b.size() > 5 && b.compare(b.size() - 5, 5, ".img2") == 0;
        bool i4 = b.size() > 5 && b.compare(b.size() - 5, 5, ".im4p") == 0;
        if (starts(e.name, "Firmware/all_flash/") && starts(b, "DeviceTree.") && (i3 || i2 || i4) &&
            (o.board.empty() || b.find(o.board) != std::string::npos)) { dt = &e; dt_img2 = i2; dt_im4p = i4; break; }
    }
    if (!dt) return fail("no DeviceTree in the IPSW" + (o.board.empty() ? std::string() : " for board " + o.board));
    R.devicetree = dt->name;

    // 1. DeviceTree (tiny)
    {
        std::vector<uint8_t> img, pay;
        if (!zip.read_all(*dt, &img, &err) ||
            !(dt_img2 ? img2_payload(img, &pay, &err)
              : dt_im4p ? im4p_payload(img, o.keys.dt_key, o.keys.dt_iv, &pay, &err)
                        : img3_payload(img, o.keys.dt_key, o.keys.dt_iv, &pay, &err))) return fail(err);
        std::string p = o.outdir + "/DeviceTree.bin";
        FILE* f = fopen(p.c_str(), "wb");
        if (!f || fwrite(pay.data(), 1, pay.size(), f) != pay.size()) { if (f) fclose(f); return fail("cannot write " + p); }
        fclose(f);
        if (!prog("devicetree", 1, 1)) return fail("cancelled");
    }

    // 2. dmg: stream-inflate straight from the source into a temp file (the IPSW itself is never stored).
    std::string tmpdir = o.tmpdir.empty() ? o.outdir + "/.tmp" : o.tmpdir;
    ::mkdir(tmpdir.c_str(), 0755);
    std::string dmg = tmpdir + "/root.dmg";
    if (!zip.extract(*de, dmg, [&](uint64_t d, uint64_t t) { return prog("unzip", d, t); }, &err)) {
        if (!o.keep_dmg) { ::unlink(dmg.c_str()); ::rmdir(tmpdir.c_str()); }
        return fail(err);
    }

    bool ok = extract_dmg(dmg, o.keys, o.outdir, &R.stats, o.progress, &err);
    if (!o.keep_dmg) { ::unlink(dmg.c_str()); ::rmdir(tmpdir.c_str()); }
    if (!ok) return fail(err.empty() ? "extract failed" : err);
    R.ok = true;
    return R;
}

} // namespace ipsw
