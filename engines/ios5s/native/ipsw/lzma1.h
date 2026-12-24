// Self-contained LZMA1 (.lzma / LZMA_ALONE) decoder in pure C++17 (no external liblzma dependency).
// Supports both fixed-size and EOS-marker streaming headers (size == UINT64_MAX, as used by checkra1n
// strap.tar.lzma and cydia.tar.lzma).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ipsw {

inline bool lzma1_decompress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, std::string* err = nullptr) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!src || src_len < 18) return fail("lzma: truncated header");

    const uint8_t props = src[0];
    if (props >= 9 * 5 * 5) return fail("lzma: invalid properties byte");
    const uint32_t lc = props % 9;
    const uint32_t rem = props / 9;
    const uint32_t lp = rem % 5;
    const uint32_t pb = rem / 5;

    uint32_t dict_size = 0;
    memcpy(&dict_size, src + 1, 4);
    if (dict_size < 4096) dict_size = 4096;
    if (dict_size > (256u << 20)) return fail("lzma: dictionary too large");

    uint64_t out_size = 0;
    memcpy(&out_size, src + 5, 8);
    const bool has_size = (out_size != ~0ull);
    if (has_size && out_size > (512ull << 20)) return fail("lzma: output too large");

    if (src[13] != 0) return fail("lzma: corrupt range coder init byte");
    uint32_t range = 0xFFFFFFFFu;
    uint32_t code = ((uint32_t)src[14] << 24) | ((uint32_t)src[15] << 16) |
                    ((uint32_t)src[16] << 8) | (uint32_t)src[17];
    size_t pos = 18;

    auto normalize = [&]() {
        if (range < (1u << 24)) {
            range <<= 8;
            code = (code << 8) | (pos < src_len ? src[pos++] : 0u);
        }
    };
    auto decode_bit = [&](uint16_t& prob) -> uint32_t {
        uint32_t bound = (range >> 11) * prob;
        if (code < bound) {
            range = bound;
            prob = (uint16_t)(prob + ((2048u - prob) >> 5));
            normalize();
            return 0;
        } else {
            range -= bound;
            code -= bound;
            prob = (uint16_t)(prob - (prob >> 5));
            normalize();
            return 1;
        }
    };
    auto decode_direct = [&](uint32_t nbits) -> uint32_t {
        uint32_t v = 0;
        for (uint32_t i = 0; i < nbits; i++) {
            range >>= 1;
            code -= range;
            uint32_t t = 0u - (code >> 31);
            code += range & t;
            v = (v << 1) | (t + 1u);
            normalize();
        }
        return v;
    };
    auto decode_tree = [&](uint16_t* probs, uint32_t bits) -> uint32_t {
        uint32_t m = 1;
        for (uint32_t i = 0; i < bits; i++) m = (m << 1) | decode_bit(probs[m]);
        return m - (1u << bits);
    };
    auto decode_tree_rev = [&](uint16_t* probs, uint32_t bits) -> uint32_t {
        uint32_t m = 1, sym = 0;
        for (uint32_t i = 0; i < bits; i++) {
            uint32_t b = decode_bit(probs[m]);
            m = (m << 1) | b;
            sym |= (b << i);
        }
        return sym;
    };

    constexpr uint32_t kNumStates = 12;
    constexpr uint32_t kNumPosStatesMax = 16;
    constexpr uint32_t kNumLenToPosStates = 4;

    struct LenDecoder {
        uint16_t choice = 1024, choice2 = 1024;
        uint16_t low[kNumPosStatesMax][8];
        uint16_t mid[kNumPosStatesMax][8];
        uint16_t high[256];
        LenDecoder() {
            for (auto& r : low) for (auto& v : r) v = 1024;
            for (auto& r : mid) for (auto& v : r) v = 1024;
            for (auto& v : high) v = 1024;
        }
    };
    auto decode_len = [&](LenDecoder& ld, uint32_t ps) -> uint32_t {
        if (decode_bit(ld.choice) == 0) return decode_tree(ld.low[ps], 3);
        if (decode_bit(ld.choice2) == 0) return 8u + decode_tree(ld.mid[ps], 3);
        return 16u + decode_tree(ld.high, 8);
    };

    uint16_t is_match[kNumStates][kNumPosStatesMax];
    uint16_t is_rep[kNumStates];
    uint16_t is_rep_g0[kNumStates];
    uint16_t is_rep_g1[kNumStates];
    uint16_t is_rep_g2[kNumStates];
    uint16_t is_rep0_long[kNumStates][kNumPosStatesMax];
    uint16_t pos_slot[kNumLenToPosStates][64];
    uint16_t pos_decoders[115];
    uint16_t align_dec[16];
    for (auto& r : is_match) for (auto& v : r) v = 1024;
    for (auto& v : is_rep) v = 1024;
    for (auto& v : is_rep_g0) v = 1024;
    for (auto& v : is_rep_g1) v = 1024;
    for (auto& v : is_rep_g2) v = 1024;
    for (auto& r : is_rep0_long) for (auto& v : r) v = 1024;
    for (auto& r : pos_slot) for (auto& v : r) v = 1024;
    for (auto& v : pos_decoders) v = 1024;
    for (auto& v : align_dec) v = 1024;

    LenDecoder len_dec, rep_len_dec;
    std::vector<uint16_t> lit_probs(0x300u << (lc + lp), 1024);

    out.clear();
    if (has_size) out.reserve((size_t)out_size);
    else out.reserve(std::min<size_t>(src_len * 4, 128u << 20));

    const uint32_t pb_mask = (1u << pb) - 1u;
    const uint32_t lp_mask = (1u << lp) - 1u;
    uint32_t state = 0;
    uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;

    while (!has_size || out.size() < out_size) {
        const uint32_t ps = (uint32_t)out.size() & pb_mask;
        if (decode_bit(is_match[state][ps]) == 0) {
            const uint8_t prev = out.empty() ? 0 : out.back();
            const uint32_t lit_state = (((uint32_t)out.size() & lp_mask) << lc) | (prev >> (8u - lc));
            uint16_t* probs = &lit_probs[lit_state * 0x300u];
            uint32_t sym = 1;
            if (state >= 7) {
                if ((size_t)rep0 >= out.size()) return fail("lzma: invalid rep0 in literal");
                uint32_t match_byte = out[out.size() - 1u - rep0];
                do {
                    uint32_t match_bit = (match_byte >> 7) & 1u;
                    match_byte <<= 1;
                    uint32_t bit = decode_bit(probs[((1u + match_bit) << 8) + sym]);
                    sym = (sym << 1) | bit;
                    if (match_bit != bit) break;
                } while (sym < 0x100u);
            }
            while (sym < 0x100u) sym = (sym << 1) | decode_bit(probs[sym]);
            out.push_back((uint8_t)(sym & 0xFFu));
            state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
        } else {
            uint32_t len = 0;
            if (decode_bit(is_rep[state]) != 0) {
                if (decode_bit(is_rep_g0[state]) == 0) {
                    if (decode_bit(is_rep0_long[state][ps]) == 0) {
                        state = state < 7 ? 9 : 11;
                        if ((size_t)rep0 >= out.size()) return fail("lzma: invalid short rep0");
                        out.push_back(out[out.size() - 1u - rep0]);
                        continue;
                    }
                } else {
                    uint32_t dist;
                    if (decode_bit(is_rep_g1[state]) == 0) {
                        dist = rep1;
                    } else {
                        if (decode_bit(is_rep_g2[state]) == 0) {
                            dist = rep2;
                        } else {
                            dist = rep3;
                            rep3 = rep2;
                        }
                        rep2 = rep1;
                    }
                    rep1 = rep0;
                    rep0 = dist;
                }
                len = 2u + decode_len(rep_len_dec, ps);
                state = state < 7 ? 8 : 11;
            } else {
                rep3 = rep2;
                rep2 = rep1;
                rep1 = rep0;
                len = 2u + decode_len(len_dec, ps);
                state = state < 7 ? 7 : 10;
                const uint32_t pslot = decode_tree(pos_slot[len - 2u < kNumLenToPosStates ? len - 2u : kNumLenToPosStates - 1u], 6);
                if (pslot >= 4) {
                    const uint32_t num_direct = (pslot >> 1) - 1u;
                    rep0 = (2u | (pslot & 1u)) << num_direct;
                    if (pslot < 14) {
                        rep0 += decode_tree_rev(&pos_decoders[rep0 - pslot], num_direct);
                    } else {
                        rep0 += decode_direct(num_direct - 4u) << 4;
                        rep0 += decode_tree_rev(align_dec, 4);
                    }
                } else {
                    rep0 = pslot;
                }
                if (rep0 == 0xFFFFFFFFu) {
                    // End-of-stream marker
                    break;
                }
            }
            if ((size_t)rep0 >= out.size() || out.size() + len > (512ull << 20))
                return fail("lzma: match distance out of bounds");
            for (uint32_t i = 0; i < len; i++) {
                out.push_back(out[out.size() - 1u - rep0]);
            }
        }
    }
    return true;
}

}  // namespace ipsw
