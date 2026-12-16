// Read-only APFS container/volume extractor for unencrypted iOS 10.3–12+ restore DMGs.
// Plugs directly into ipsw::BlockDev alongside hfsplus.cpp; runs both on Linux (host analysis)
// and on iOS (inside ClassicTouch libios5s.dylib) with zero external tools.
#include "ipsw.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <zlib.h>

#ifdef __APPLE__
#include <compression.h>
#else
#include <lzfse.h>
#endif

namespace ipsw {
namespace {

inline uint16_t le16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
inline uint32_t le32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline uint64_t le64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
inline uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
inline void setErr(std::string* e, const std::string& m) { if (e) *e = m; }

constexpr uint32_t NX_MAGIC = 0x4253584eu;   // 'NXSB'
constexpr uint32_t APFS_MAGIC = 0x42535041u; // 'APSB'
constexpr uint16_t BTNODE_ROOT = 0x0001;
constexpr uint16_t BTNODE_LEAF = 0x0002;
constexpr uint16_t BTNODE_FIXED_KV_SIZE = 0x0004;

constexpr uint8_t APFS_TYPE_INODE = 3;
constexpr uint8_t APFS_TYPE_XATTR = 4;
constexpr uint8_t APFS_TYPE_FILE_EXTENT = 8;
constexpr uint8_t APFS_TYPE_DIR_REC = 9;

constexpr uint16_t XATTR_DATA_STREAM = 1;
constexpr uint16_t XATTR_DATA_EMBEDDED = 2;
constexpr uint32_t kApfsUFCompressed = 0x20;
constexpr uint64_t INODE_IS_COMPRESSED = 0x20;

enum { S_FMT = 0170000, S_LNK = 0120000, S_DIR = 0040000, S_REG = 0100000 };

bool lzfse_decompress_buf(const uint8_t* src, size_t slen, uint8_t* dst, size_t dlen, size_t* out_len) {
#ifdef __APPLE__
    size_t n = compression_decode_buffer(dst, dlen, src, slen, nullptr, COMPRESSION_LZFSE);
    if (n == 0 && dlen > 0) return false;
    *out_len = n;
    return true;
#else
    std::vector<uint8_t> scratch(lzfse_decode_scratch_size());
    size_t n = lzfse_decode_buffer(dst, dlen, src, slen, scratch.data());
    if (n == 0 && dlen > 0) return false;
    *out_len = n;
    return true;
#endif
}

// Raw LZVN decoder (Apple decmpfs types 7 & 8).
// Wrap raw LZVN payload in an LZFSE 'bvxn' + 'bvx$' container so both Apple libcompression (COMPRESSION_LZFSE)
// and liblzfse decode it natively with zero private API dependencies.
bool lzvn_decompress_buf(const uint8_t* src, size_t slen, uint8_t* dst, size_t dlen, size_t* out_len) {
    // bvxn block header: "bvxn" (4B), n_raw_bytes (u32 LE), n_payload_bytes (u32 LE), payload..., "bvx$" (4B).
    std::vector<uint8_t> wrapped;
    wrapped.reserve(12 + slen + 4);
    wrapped.insert(wrapped.end(), {'b', 'v', 'x', 'n'});
    uint32_t raw_sz = (uint32_t)dlen;
    uint32_t pay_sz = (uint32_t)slen;
    wrapped.insert(wrapped.end(), (uint8_t*)&raw_sz, (uint8_t*)&raw_sz + 4);
    wrapped.insert(wrapped.end(), (uint8_t*)&pay_sz, (uint8_t*)&pay_sz + 4);
    wrapped.insert(wrapped.end(), src, src + slen);
    wrapped.insert(wrapped.end(), {'b', 'v', 'x', '$'});
    return lzfse_decompress_buf(wrapped.data(), wrapped.size(), dst, dlen, out_len);
}

struct Extent {
    uint64_t logical = 0;
    uint64_t length = 0;
    uint64_t phys_block = 0;   // 0 = sparse zeros
};

struct Xattr {
    bool is_stream = false;
    std::vector<uint8_t> inline_data;
    uint64_t stream_oid = 0;
    uint64_t stream_size = 0;
};

struct Inode {
    uint64_t id = 0;
    uint64_t parent_id = 0;
    uint64_t private_id = 0;
    uint64_t internal_flags = 0;
    uint32_t bsd_flags = 0;
    uint32_t uid = 0, gid = 0;
    uint16_t mode = 0;
    uint64_t size = 0;
    uint64_t uncompressed_size = 0;
    bool has_dstream = false;
};

struct DirEntry {
    uint64_t parent_id = 0;
    uint64_t file_id = 0;
    uint8_t dtype = 0;
    std::string name;
};

struct ApfsVol {
    BlockDev* dev = nullptr;
    uint64_t base = 0;
    uint32_t bs = 4096;

    bool read_block(uint64_t blk, uint8_t* out) {
        return dev->read(base + blk * bs, out, bs);
    }

    // Lookup virtual OID in an omap B-tree rooted at physical block `omap_tree_blk`.
    bool omap_lookup(uint64_t omap_tree_blk, uint64_t oid, uint64_t max_xid, uint64_t* out_paddr) {
        uint64_t cur = omap_tree_blk;
        std::vector<uint8_t> buf(bs);
        for (int depth = 0; depth < 16; ++depth) {
            if (!read_block(cur, buf.data())) return false;
            uint16_t flags = le16(&buf[0x20]);
            uint32_t nkeys = le32(&buf[0x24]);
            uint16_t toff = le16(&buf[0x28]), tlen = le16(&buf[0x2a]);
            size_t toc_base = 0x38 + toff;
            size_t key_base = toc_base + tlen;
            size_t val_end = bs - ((flags & BTNODE_ROOT) ? 40 : 0);
            bool fixed = (flags & BTNODE_FIXED_KV_SIZE) != 0;
            bool leaf = (flags & BTNODE_LEAF) != 0;

            auto get_kv = [&](uint32_t i, const uint8_t*& kp, const uint8_t*& vp) -> bool {
                if (fixed) {
                    if (toc_base + (i + 1) * 4 > bs) return false;
                    uint16_t ko = le16(&buf[toc_base + i * 4]);
                    uint16_t vo = le16(&buf[toc_base + i * 4 + 2]);
                    if (key_base + ko + 16 > bs || vo > val_end) return false;
                    kp = &buf[key_base + ko];
                    vp = &buf[val_end - vo];
                    return true;
                } else {
                    if (toc_base + (i + 1) * 8 > bs) return false;
                    uint16_t ko = le16(&buf[toc_base + i * 8]);
                    uint16_t vo = le16(&buf[toc_base + i * 8 + 4]);
                    if (key_base + ko + 16 > bs || vo > val_end) return false;
                    kp = &buf[key_base + ko];
                    vp = &buf[val_end - vo];
                    return true;
                }
            };

            // Binary search for largest key <= (oid, max_xid)
            int lo = 0, hi = (int)nkeys - 1, best = -1;
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                const uint8_t *kp = nullptr, *vp = nullptr;
                if (!get_kv((uint32_t)mid, kp, vp)) return false;
                uint64_t k_oid = le64(kp), k_xid = le64(kp + 8);
                if (k_oid < oid || (k_oid == oid && k_xid <= max_xid)) {
                    best = mid;
                    lo = mid + 1;
                } else {
                    hi = mid - 1;
                }
            }
            if (best < 0) return false;
            const uint8_t *kp = nullptr, *vp = nullptr;
            if (!get_kv((uint32_t)best, kp, vp)) return false;
            if (leaf) {
                uint64_t k_oid = le64(kp);
                if (k_oid != oid) return false;
                // omap_val_t: u32 flags, u32 size, u64 paddr
                *out_paddr = le64(vp + 8);
                return *out_paddr != 0;
            } else {
                cur = le64(vp);
            }
        }
        return false;
    }

    // Walk all leaf records of a virtual B-tree (resolved through vol_omap_tree_blk).
    template <class Fn>
    bool walk_fs_btree(uint64_t root_oid, uint64_t vol_omap_tree_blk, uint64_t xid, Fn&& fn, std::string* err) {
        std::vector<uint64_t> stack;
        stack.push_back(root_oid);
        std::vector<uint8_t> buf(bs);
        while (!stack.empty()) {
            uint64_t oid = stack.back();
            stack.pop_back();
            uint64_t paddr = 0;
            if (!omap_lookup(vol_omap_tree_blk, oid, xid, &paddr)) {
                setErr(err, "APFS omap lookup failed for tree node");
                return false;
            }
            if (!read_block(paddr, buf.data())) {
                setErr(err, "APFS block read failed");
                return false;
            }
            uint16_t flags = le16(&buf[0x20]);
            uint32_t nkeys = le32(&buf[0x24]);
            uint16_t toff = le16(&buf[0x28]), tlen = le16(&buf[0x2a]);
            size_t toc_base = 0x38 + toff;
            size_t key_base = toc_base + tlen;
            size_t val_end = bs - ((flags & BTNODE_ROOT) ? 40 : 0);
            bool fixed = (flags & BTNODE_FIXED_KV_SIZE) != 0;
            bool leaf = (flags & BTNODE_LEAF) != 0;

            if (!leaf) {
                // Push children in reverse so we visit left-to-right
                std::vector<uint64_t> children;
                children.reserve(nkeys);
                for (uint32_t i = 0; i < nkeys; ++i) {
                    uint16_t vo = fixed ? le16(&buf[toc_base + i * 4 + 2]) : le16(&buf[toc_base + i * 8 + 4]);
                    if (vo > val_end || val_end - vo + 8 > bs) { setErr(err, "bad APFS index val"); return false; }
                    children.push_back(le64(&buf[val_end - vo]));
                }
                for (auto it = children.rbegin(); it != children.rend(); ++it) stack.push_back(*it);
            } else {
                for (uint32_t i = 0; i < nkeys; ++i) {
                    if (fixed) { setErr(err, "unexpected fixed-kv leaf in fs tree"); return false; }
                    if (toc_base + (i + 1) * 8 > bs) { setErr(err, "bad APFS leaf toc"); return false; }
                    uint16_t ko = le16(&buf[toc_base + i * 8]);
                    uint16_t kl = le16(&buf[toc_base + i * 8 + 2]);
                    uint16_t vo = le16(&buf[toc_base + i * 8 + 4]);
                    uint16_t vl = le16(&buf[toc_base + i * 8 + 6]);
                    if (key_base + ko + kl > bs || vo > val_end || val_end - vo + vl > bs) {
                        setErr(err, "bad APFS leaf record bounds");
                        return false;
                    }
                    fn(&buf[key_base + ko], kl, &buf[val_end - vo], vl);
                }
            }
        }
        return true;
    }

    bool read_extents(const std::vector<Extent>& exts, uint64_t off, void* dst, size_t len) {
        uint8_t* p = (uint8_t*)dst;
        while (len > 0) {
            // Find extent containing `off` (exts sorted by logical)
            auto it = std::upper_bound(exts.begin(), exts.end(), off,
                                       [](uint64_t o, const Extent& e) { return o < e.logical; });
            if (it == exts.begin()) {
                // Hole before first extent
                size_t take = exts.empty() ? len : (size_t)std::min<uint64_t>(len, exts[0].logical - off);
                memset(p, 0, take);
                p += take; off += take; len -= take;
                continue;
            }
            --it;
            if (off >= it->logical + it->length) {
                // Hole after this extent
                auto nxt = it + 1;
                size_t take = (nxt == exts.end()) ? len : (size_t)std::min<uint64_t>(len, nxt->logical - off);
                memset(p, 0, take);
                p += take; off += take; len -= take;
                continue;
            }
            uint64_t in = off - it->logical;
            size_t take = (size_t)std::min<uint64_t>(len, it->length - in);
            if (it->phys_block == 0) {
                memset(p, 0, take);
            } else {
                if (!dev->read(base + it->phys_block * bs + in, p, take)) return false;
            }
            p += take; off += take; len -= take;
        }
        return true;
    }
};

bool read_xattr_bytes(ApfsVol& vol, const Xattr& x, const std::unordered_map<uint64_t, std::vector<Extent>>& ext_map,
                      std::vector<uint8_t>& out) {
    if (!x.is_stream) {
        out = x.inline_data;
        return true;
    }
    out.resize((size_t)x.stream_size);
    if (out.empty()) return true;
    auto it = ext_map.find(x.stream_oid);
    if (it == ext_map.end()) return false;
    return vol.read_extents(it->second, 0, out.data(), out.size());
}

bool decmpfs_extract(ApfsVol& vol, const std::vector<uint8_t>& hdr, const Xattr* rsrc_xattr,
                     const std::unordered_map<uint64_t, std::vector<Extent>>& ext_map,
                     int fd, uint64_t* written, std::string* why) {
    if (hdr.size() < 16 || memcmp(hdr.data(), "fpmc", 4) != 0) { *why = "bad decmpfs header"; return false; }
    uint32_t type = le32(hdr.data() + 4);
    uint64_t usize = le64(hdr.data() + 8);
    if (usize == 0) return true;

    auto write_all = [&](const uint8_t* p, size_t n) -> bool {
        while (n > 0) {
            ssize_t w = ::write(fd, p, n);
            if (w <= 0) { *why = "write error"; return false; }
            p += w; n -= (size_t)w; *written += (uint64_t)w;
        }
        return true;
    };

    std::vector<uint8_t> tmp;
    auto zlib_blk = [&](const uint8_t* p, size_t n, size_t want) -> bool {
        if (n > 0 && p[0] == 0xff) return write_all(p + 1, n - 1);
        tmp.resize(want);
        uLongf dl = (uLongf)want;
        if (uncompress(tmp.data(), &dl, p, (uLong)n) != Z_OK) { *why = "decmpfs zlib error"; return false; }
        return write_all(tmp.data(), dl);
    };
    auto lzvn_blk = [&](const uint8_t* p, size_t n, size_t want) -> bool {
        if (n > 0 && p[0] == 0x06) return write_all(p + 1, n - 1);
        tmp.resize(want);
        size_t dl = 0;
        if (!lzvn_decompress_buf(p, n, tmp.data(), want, &dl)) { *why = "decmpfs lzvn error"; return false; }
        return write_all(tmp.data(), dl);
    };
    auto lzfse_blk = [&](const uint8_t* p, size_t n, size_t want) -> bool {
        if (n > 0 && p[0] == 0xff) return write_all(p + 1, n - 1);
        tmp.resize(want);
        size_t dl = 0;
        if (!lzfse_decompress_buf(p, n, tmp.data(), want, &dl)) { *why = "decmpfs lzfse error"; return false; }
        return write_all(tmp.data(), dl);
    };

    if (type == 3) return zlib_blk(hdr.data() + 16, hdr.size() - 16, (size_t)usize);
    if (type == 7) return lzvn_blk(hdr.data() + 16, hdr.size() - 16, (size_t)usize);
    if (type == 11) return lzfse_blk(hdr.data() + 16, hdr.size() - 16, (size_t)usize);

    if (type == 4 || type == 8 || type == 12) {
        if (!rsrc_xattr) { *why = "missing com.apple.ResourceFork for decmpfs type " + std::to_string(type); return false; }
        std::vector<uint8_t> rf;
        if (!read_xattr_bytes(vol, *rsrc_xattr, ext_map, rf)) { *why = "failed reading ResourceFork"; return false; }
        if (type == 4) {
            if (rf.size() < 0x108) { *why = "short type 4 rsrc fork"; return false; }
            uint32_t data_off = be32(rf.data());
            if (data_off + 8 > rf.size()) { *why = "bad type 4 data_off"; return false; }
            uint32_t nblk = le32(rf.data() + data_off + 4);
            if ((uint64_t)data_off + 8 + (uint64_t)nblk * 8 > rf.size()) { *why = "bad type 4 block table"; return false; }
            for (uint32_t i = 0; i < nblk; ++i) {
                uint32_t boff = le32(rf.data() + data_off + 8 + i * 8);
                uint32_t blen = le32(rf.data() + data_off + 12 + i * 8);
                uint64_t o = (uint64_t)data_off + 4 + boff;
                if (o + blen > rf.size()) { *why = "bad type 4 chunk"; return false; }
                size_t want = (size_t)std::min<uint64_t>(65536, usize - (uint64_t)i * 65536);
                if (!zlib_blk(&rf[o], blen, want)) return false;
            }
            return true;
        }
        // Types 8 (LZVN) & 12 (LZFSE): table of (nblk + 1) uint32 offsets at offset 0 of ResourceFork.
        uint32_t nblk = (uint32_t)((usize + 65535) / 65536);
        if ((uint64_t)(nblk + 1) * 4 > rf.size()) { *why = "bad type 8/12 offset table"; return false; }
        for (uint32_t i = 0; i < nblk; ++i) {
            uint32_t o0 = le32(rf.data() + i * 4);
            uint32_t o1 = le32(rf.data() + (i + 1) * 4);
            if (o1 < o0 || o1 > rf.size()) { *why = "bad type 8/12 chunk bounds"; return false; }
            size_t want = (size_t)std::min<uint64_t>(65536, usize - (uint64_t)i * 65536);
            if (type == 8) { if (!lzvn_blk(&rf[o0], o1 - o0, want)) return false; }
            else { if (!lzfse_blk(&rf[o0], o1 - o0, want)) return false; }
        }
        return true;
    }

    *why = "unsupported APFS decmpfs type " + std::to_string(type);
    return false;
}

std::string join_path(const std::string& a, const std::string& b) { return a.empty() ? b : a + "/" + b; }

}  // namespace

bool apfs_probe(BlockDev& dev, uint64_t base) {
    uint8_t h[0x30];
    if (!dev.read(base, h, sizeof h)) return false;
    return le32(h + 0x20) == NX_MAGIC;
}

bool apfs_extract(DevPtr dev, uint64_t base, const std::string& outdir, const std::string& manifest_path,
                  ExtractStats* st, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* err) {
    ExtractStats local;
    if (!st) st = &local;

    uint8_t sb0[4096];
    if (!dev->read(base, sb0, sizeof sb0) || le32(sb0 + 0x20) != NX_MAGIC) {
        setErr(err, "no APFS container (NXSB)");
        return false;
    }
    uint32_t bs = le32(sb0 + 0x24);
    if (bs < 4096 || bs > 65536 || (bs & (bs - 1))) {
        setErr(err, "bad APFS block size");
        return false;
    }

    ApfsVol vol;
    vol.dev = dev.get();
    vol.base = base;
    vol.bs = bs;

    // Scan checkpoint descriptor area for the newest NXSB (highest o_xid).
    std::vector<uint8_t> nxsb(bs);
    if (!vol.read_block(0, nxsb.data())) { setErr(err, "APFS NXSB read"); return false; }
    uint64_t best_xid = le64(&nxsb[0x10]);
    uint32_t xp_desc_blocks = le32(&nxsb[0x68]);
    uint64_t xp_desc_base = le64(&nxsb[0x70]);
    if (!(xp_desc_blocks & 0x80000000u) && xp_desc_blocks > 0 && xp_desc_blocks < 4096) {
        std::vector<uint8_t> cand(bs);
        for (uint32_t i = 0; i < xp_desc_blocks; ++i) {
            if (!vol.read_block(xp_desc_base + i, cand.data())) continue;
            if ((le32(&cand[0x18]) & 0xffffu) == 1 && le32(&cand[0x20]) == NX_MAGIC) {
                uint64_t xid = le64(&cand[0x10]);
                if (xid > best_xid) { best_xid = xid; nxsb = cand; }
            }
        }
    }

    uint64_t nx_omap_oid = le64(&nxsb[0xa0]);
    std::vector<uint8_t> nx_omap(bs);
    if (!vol.read_block(nx_omap_oid, nx_omap.data())) { setErr(err, "APFS container omap read"); return false; }
    uint64_t nx_omap_tree = le64(&nx_omap[0x30]);

    // Find first valid APFS volume superblock (APSB)
    std::vector<uint8_t> apsb(bs);
    bool found_vol = false;
    for (int i = 0; i < 100; ++i) {
        uint64_t fs_oid = le64(&nxsb[0xb8 + i * 8]);
        if (!fs_oid) continue;
        uint64_t vpaddr = 0;
        if (!vol.omap_lookup(nx_omap_tree, fs_oid, best_xid, &vpaddr)) continue;
        if (!vol.read_block(vpaddr, apsb.data())) continue;
        if (le32(&apsb[0x20]) == APFS_MAGIC) { found_vol = true; break; }
    }
    if (!found_vol) { setErr(err, "no APFS volume superblock found"); return false; }

    uint64_t vol_omap_oid = le64(&apsb[0x80]);
    uint64_t root_tree_oid = le64(&apsb[0x88]);
    uint64_t vol_xid = le64(&apsb[0x10]);
    std::vector<uint8_t> vol_omap(bs);
    if (!vol.read_block(vol_omap_oid, vol_omap.data())) { setErr(err, "APFS volume omap read"); return false; }
    uint64_t vol_omap_tree = le64(&vol_omap[0x30]);

    std::unordered_map<uint64_t, Inode> inodes;
    std::vector<DirEntry> dirents;
    std::unordered_map<uint64_t, std::vector<Extent>> ext_map;
    std::unordered_map<uint64_t, Xattr> decmp_map, rsrc_map, symlink_map;

    bool ok = vol.walk_fs_btree(root_tree_oid, vol_omap_tree, vol_xid,
        [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
            if (kl < 8) return;
            uint64_t id_type = le64(k);
            uint8_t type = (uint8_t)(id_type >> 60);
            uint64_t oid = id_type & 0x0fffffffffffffffull;
            if (type == APFS_TYPE_INODE && vl >= 0x5c) {
                Inode ino;
                ino.id = oid;
                ino.parent_id = le64(v + 0x00);
                ino.private_id = le64(v + 0x08);
                ino.internal_flags = le64(v + 0x30);
                ino.bsd_flags = le32(v + 0x44);
                ino.uid = le32(v + 0x48);
                ino.gid = le32(v + 0x4c);
                ino.mode = le16(v + 0x50);
                ino.uncompressed_size = le64(v + 0x54);
                // Parse xfields at 0x5c for INO_EXT_TYPE_DSTREAM (8)
                if (vl >= 0x60) {
                    uint16_t nf = le16(v + 0x5c);
                    size_t foff = 0x60;
                    size_t doff = 0x60 + (size_t)nf * 4;
                    if (doff <= vl) {
                        for (uint16_t i = 0; i < nf; ++i) {
                            uint8_t xt = v[foff + i * 4];
                            uint16_t xsz = le16(v + foff + i * 4 + 2);
                            if (doff + xsz > vl) break;
                            if (xt == 8 && xsz >= 40) {
                                ino.size = le64(v + doff);
                                ino.has_dstream = true;
                            }
                            doff += (xsz + 7) & ~(size_t)7;
                        }
                    }
                }
                inodes[oid] = ino;
            } else if (type == APFS_TYPE_DIR_REC && kl >= 12 && vl >= 18) {
                uint32_t nlh = le32(k + 8);
                size_t nlen = nlh & 0x3ffu;
                const char* np = (const char*)(k + 12);
                if (12 + nlen > kl) {
                    // Fallback: unhashed j_drec_key_t (u16 name_len)
                    nlen = le16(k + 8);
                    np = (const char*)(k + 10);
                    if (10 + nlen > kl) return;
                }
                while (nlen > 0 && np[nlen - 1] == '\0') --nlen;
                DirEntry de;
                de.parent_id = oid;
                de.file_id = le64(v);
                de.dtype = (uint8_t)(le16(v + 16) & 0x0f);
                de.name.assign(np, nlen);
                dirents.push_back(std::move(de));
            } else if (type == APFS_TYPE_FILE_EXTENT && kl >= 16 && vl >= 24) {
                Extent ex;
                ex.logical = le64(k + 8);
                ex.length = le64(v) & 0x00ffffffffffffffull;
                ex.phys_block = le64(v + 8);
                ext_map[oid].push_back(ex);
            } else if (type == APFS_TYPE_XATTR && kl >= 10 && vl >= 4) {
                uint16_t nlen = le16(k + 8);
                if (10 + nlen > kl) return;
                size_t slen = nlen;
                while (slen > 0 && k[10 + slen - 1] == 0) --slen;
                std::string xname((const char*)(k + 10), slen);
                if (xname != "com.apple.decmpfs" && xname != "com.apple.ResourceFork" && xname != "com.apple.fs.symlink") return;
                uint16_t xflags = le16(v);
                uint16_t xlen = le16(v + 2);
                if (4 + xlen > vl) return;
                Xattr x;
                if (xflags & XATTR_DATA_STREAM) {
                    if (xlen < 48) return;
                    x.is_stream = true;
                    x.stream_oid = le64(v + 4);
                    x.stream_size = le64(v + 12);
                } else if (xflags & XATTR_DATA_EMBEDDED) {
                    x.is_stream = false;
                    x.inline_data.assign(v + 4, v + 4 + xlen);
                } else {
                    return;
                }
                if (xname == "com.apple.decmpfs") decmp_map[oid] = std::move(x);
                else if (xname == "com.apple.ResourceFork") rsrc_map[oid] = std::move(x);
                else symlink_map[oid] = std::move(x);
            }
        }, err);
    if (!ok) return false;

    for (auto& kv : ext_map) {
        std::sort(kv.second.begin(), kv.second.end(),
                  [](const Extent& a, const Extent& b) { return a.logical < b.logical; });
    }

    // Build directory path map starting from APFS root directory inode id 2.
    std::unordered_map<uint64_t, std::vector<const DirEntry*>> by_parent;
    for (const auto& de : dirents) by_parent[de.parent_id].push_back(&de);

    ::mkdir(outdir.c_str(), 0755);
    FILE* man = manifest_path.empty() ? nullptr : fopen(manifest_path.c_str(), "w");
    auto manifest = [&](const std::string& rel, const Inode& ino) {
        if (man) fprintf(man, "%s\t%o\t%u\t%u\n", rel.c_str(), ino.mode, ino.uid, ino.gid);
    };

    struct FileItem {
        std::string rel;
        const Inode* ino;
        uint64_t sort_blk;
    };
    struct DirFix { std::string path; mode_t mode; };
    std::vector<FileItem> files;
    std::vector<DirFix> dirfix;

    // BFS from root inode 2 to create directories top-down and collect files/symlinks.
    std::vector<std::pair<uint64_t, std::string>> queue;
    queue.push_back({2, ""});
    std::set<uint64_t> visited_dirs;
    visited_dirs.insert(2);

    for (size_t qi = 0; qi < queue.size(); ++qi) {
        uint64_t dir_id = queue[qi].first;
        std::string prefix = queue[qi].second;
        auto pit = by_parent.find(dir_id);
        if (pit == by_parent.end()) continue;
        for (const DirEntry* de : pit->second) {
            if (de->name.empty() || de->name == "." || de->name == "..") continue;
            if (dir_id == 2 && (de->name == ".fseventsd" || de->name == ".Spotlight-V100")) continue;
            auto iit = inodes.find(de->file_id);
            if (iit == inodes.end()) continue;
            const Inode& ino = iit->second;
            std::string rel = join_path(prefix, de->name);
            uint16_t fmt = ino.mode & S_FMT;
            if (fmt == S_DIR || de->dtype == 4) {
                std::string full = outdir + "/" + rel;
                if (::mkdir(full.c_str(), 0755) != 0 && errno != EEXIST) { st->errors++; continue; }
                dirfix.push_back({full, (mode_t)(ino.mode & 07777)});
                manifest(rel, ino);
                st->dirs++;
                if (visited_dirs.insert(ino.id).second) queue.push_back({ino.id, rel});
            } else {
                uint64_t sb = 0;
                auto eit = ext_map.find(ino.private_id);
                if (eit != ext_map.end() && !eit->second.empty()) sb = eit->second[0].phys_block;
                else {
                    auto rit = rsrc_map.find(ino.id);
                    if (rit != rsrc_map.end() && rit->second.is_stream) {
                        auto reit = ext_map.find(rit->second.stream_oid);
                        if (reit != ext_map.end() && !reit->second.empty()) sb = reit->second[0].phys_block;
                    }
                }
                files.push_back({rel, &ino, sb});
            }
        }
    }

    // Sort files by physical block for sequential DMG chunk reads!
    std::sort(files.begin(), files.end(), [](const FileItem& a, const FileItem& b) {
        return a.sort_blk < b.sort_blk;
    });

    uint64_t total_bytes = 0;
    for (const auto& fi : files) {
        total_bytes += fi.ino->size ? fi.ino->size : fi.ino->uncompressed_size;
    }

    std::unordered_map<uint64_t, std::string> first_path;
    std::vector<uint8_t> buf(1 << 20);
    uint64_t done = 0;
    bool cancelled = false;

    for (const auto& fi : files) {
        const Inode& ino = *fi.ino;
        std::string full = outdir + "/" + fi.rel;
        uint16_t fmt = ino.mode & S_FMT;

        if (fmt == S_LNK) {
            std::string tgt;
            auto sit = symlink_map.find(ino.id);
            if (sit != symlink_map.end()) {
                std::vector<uint8_t> raw;
                if (!read_xattr_bytes(vol, sit->second, ext_map, raw)) { st->errors++; continue; }
                tgt.assign((const char*)raw.data(), raw.size());
            } else if (ino.size > 0) {
                tgt.resize((size_t)ino.size, '\0');
                auto eit = ext_map.find(ino.private_id);
                if (eit == ext_map.end() || !vol.read_extents(eit->second, 0, &tgt[0], tgt.size())) {
                    st->errors++;
                    continue;
                }
            }
            while (!tgt.empty() && tgt.back() == '\0') tgt.pop_back();
            ::unlink(full.c_str());
            if (::symlink(tgt.c_str(), full.c_str()) != 0) { st->errors++; continue; }
            st->symlinks++;
            manifest(fi.rel, ino);
            continue;
        }
        if (fmt != S_REG && fmt != 0) continue;

        auto fp = first_path.find(ino.id);
        if (fp != first_path.end()) {
            ::unlink(full.c_str());
            if (::link(fp->second.c_str(), full.c_str()) == 0) {
                st->hardlinks++;
                manifest(fi.rel, ino);
                continue;
            }
        }

        int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) { st->errors++; setErr(err, "cannot create " + full); continue; }

        bool good = true;
        bool compressed = ((ino.bsd_flags & kApfsUFCompressed) || (ino.internal_flags & INODE_IS_COMPRESSED)) &&
                          decmp_map.count(ino.id);
        if (compressed) {
            std::vector<uint8_t> dec_hdr;
            if (!read_xattr_bytes(vol, decmp_map[ino.id], ext_map, dec_hdr)) {
                good = false;
                st->compressed_skipped++;
                setErr(err, fi.rel + ": failed reading decmpfs xattr");
            } else {
                const Xattr* rf = rsrc_map.count(ino.id) ? &rsrc_map[ino.id] : nullptr;
                uint64_t w = 0;
                std::string why;
                if (!decmpfs_extract(vol, dec_hdr, rf, ext_map, fd, &w, &why)) {
                    good = false;
                    st->compressed_skipped++;
                    setErr(err, fi.rel + ": " + why);
                } else {
                    st->compressed++;
                    st->bytes += w;
                    done += w;
                    if (cb && !cb(std::min(done, total_bytes), total_bytes)) {
                        cancelled = true; good = false; setErr(err, "cancelled");
                    }
                }
            }
        } else if (ino.size > 0) {
            auto eit = ext_map.find(ino.private_id);
            std::vector<Extent> empty_ext;
            const auto& exts = (eit != ext_map.end()) ? eit->second : empty_ext;
            uint64_t off = 0;
            while (off < ino.size) {
                size_t take = (size_t)std::min<uint64_t>(buf.size(), ino.size - off);
                if (!vol.read_extents(exts, off, buf.data(), take)) {
                    good = false; setErr(err, "APFS extent read error in " + fi.rel); break;
                }
                if (::write(fd, buf.data(), take) != (ssize_t)take) {
                    good = false; setErr(err, "write error (disk full?)"); break;
                }
                off += take; done += take;
                if (cb && !cb(std::min(done, total_bytes), total_bytes)) {
                    cancelled = true; good = false; setErr(err, "cancelled"); break;
                }
            }
            if (good) st->bytes += ino.size;
        }
        ::fchmod(fd, (mode_t)(ino.mode & 07777));
        ::close(fd);
        if (!good) { st->errors++; if (cancelled) break; continue; }
        st->files++;
        first_path[ino.id] = full;
        manifest(fi.rel, ino);
    }

    if (man) fclose(man);
    for (auto it = dirfix.rbegin(); it != dirfix.rend(); ++it) {
        ::chmod(it->path.c_str(), it->mode | 0500);
    }
    if (cancelled) return false;
    if (st->errors) { if (err && err->empty()) *err = "some APFS files failed"; return false; }
    return true;
}

}  // namespace ipsw
