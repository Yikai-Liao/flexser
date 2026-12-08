// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/binary_stream.hpp>
#include <flexser/core/serde.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::simd {

HWY_BEFORE_NAMESPACE();

HWY_ATTR void png_unfilter_up_hwy(uint8_t* cur, const uint8_t* prev, size_t len) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    while (i + N <= len) {
        const auto vc = hn::LoadU(d, cur + i);
        const auto vp = hn::LoadU(d, prev + i);
        hn::StoreU(hn::Add(vc, vp), d, cur + i);
        i += N;
    }
#endif
    for (; i < len; ++i) cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
}

HWY_ATTR uint32_t adler32_hwy(const uint8_t* data, size_t len, uint32_t seed) noexcept {
    constexpr uint32_t MOD_ADLER = 65521u;
    uint32_t s1 = seed & 0xFFFFu;
    uint32_t s2 = (seed >> 16) & 0xFFFFu;
    size_t pos = 0;
    while (pos < len) {
        size_t block = std::min<size_t>(len - pos, 5552u);
        pos += block;
        while (block >= 16u) {
            for (int k = 0; k < 16; ++k) { s1 += data[k]; s2 += s1; }
            data += 16u;
            block -= 16u;
        }
        while (block-- > 0u) { s1 += *data++; s2 += s1; }
        s1 %= MOD_ADLER;
        s2 %= MOD_ADLER;
    }
    return (s2 << 16) | s1;
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::simd

namespace flexser::core::binary {

namespace {

constexpr auto CRC32_LUT = []() consteval {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}();

constexpr auto CRC8_FLAC_LUT = []() consteval {
    std::array<uint8_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint8_t c = static_cast<uint8_t>(i);
        for (int k = 0; k < 8; ++k) c = (c & 0x80u) ? static_cast<uint8_t>((c << 1) ^ 0x07u) : static_cast<uint8_t>(c << 1);
        t[i] = c;
    }
    return t;
}();

constexpr auto CRC16_FLAC_LUT = []() consteval {
    std::array<uint16_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint16_t c = static_cast<uint16_t>(i << 8);
        for (int k = 0; k < 8; ++k) c = (c & 0x8000u) ? static_cast<uint16_t>((c << 1) ^ 0x8005u) : static_cast<uint16_t>(c << 1);
        t[i] = c;
    }
    return t;
}();

constexpr uint32_t MD5_K[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
};
constexpr uint8_t MD5_S[64] = {
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
};

void md5_block(const uint8_t blk[64], uint32_t st[4]) noexcept {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {
        m[i] = static_cast<uint32_t>(blk[i * 4]) |
               (static_cast<uint32_t>(blk[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(blk[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(blk[i * 4 + 3]) << 24);
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t f = 0, g = 0;
        if (i < 16u)      { f = (b & c) | ((~b) & d); g = i; }
        else if (i < 32u) { f = (d & b) | ((~d) & c); g = (5u * i + 1u) & 15u; }
        else if (i < 48u) { f = b ^ c ^ d;            g = (3u * i + 5u) & 15u; }
        else              { f = c ^ (b | (~d));       g = (7u * i) & 15u; }
        const uint32_t tmp = d;
        d = c;
        c = b;
        b = b + std::rotl(a + f + MD5_K[i] + m[g], MD5_S[i]);
        a = tmp;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

} // namespace

uint32_t crc32_ieee(const uint8_t* data, size_t len, uint32_t seed) noexcept {
    uint32_t c = ~seed;
    for (size_t i = 0; i < len; ++i) c = CRC32_LUT[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return ~c;
}

uint32_t adler32_simd(const uint8_t* data, size_t len, uint32_t seed) noexcept {
    return flexser::simd::adler32_hwy(data, len, seed);
}

uint8_t crc8_flac(const uint8_t* data, size_t len, uint8_t seed) noexcept {
    uint8_t c = seed;
    for (size_t i = 0; i < len; ++i) c = CRC8_FLAC_LUT[c ^ data[i]];
    return c;
}

uint16_t crc16_flac(const uint8_t* data, size_t len, uint16_t seed) noexcept {
    uint16_t c = seed;
    for (size_t i = 0; i < len; ++i) c = static_cast<uint16_t>((c << 8) ^ CRC16_FLAC_LUT[((c >> 8) ^ data[i]) & 0xFFu]);
    return c;
}

void md5_128(const uint8_t* data, size_t len, uint8_t out16[16]) noexcept {
    uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    size_t off = 0;
    while (off + 64u <= len) {
        md5_block(data + off, st);
        off += 64u;
    }
    uint8_t tail[128]{};
    const size_t rem = len - off;
    if (rem > 0u) std::memcpy(tail, data + off, rem);
    tail[rem] = 0x80u;
    const size_t pad_blocks = (rem >= 56u) ? 2u : 1u;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) tail[pad_blocks * 64u - 8u + i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu);
    md5_block(tail, st);
    if (pad_blocks == 2u) md5_block(tail + 64u, st);
    for (int i = 0; i < 4; ++i) {
        out16[i * 4 + 0] = static_cast<uint8_t>(st[i] & 0xFFu);
        out16[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 8) & 0xFFu);
        out16[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 16) & 0xFFu);
        out16[i * 4 + 3] = static_cast<uint8_t>((st[i] >> 24) & 0xFFu);
    }
}

struct Md5Hasher {
    uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    uint8_t buf[64]{};
    size_t buf_len = 0;
    uint64_t total_len = 0;

    void update(const uint8_t* data, size_t len) noexcept {
        total_len += len;
        size_t off = 0;
        if (buf_len > 0u) {
            const size_t take = std::min<size_t>(64u - buf_len, len);
            std::memcpy(buf + buf_len, data, take);
            buf_len += take;
            off += take;
            if (buf_len == 64u) {
                md5_block(buf, st);
                buf_len = 0;
            }
        }
        while (off + 64u <= len) {
            md5_block(data + off, st);
            off += 64u;
        }
        if (off < len) {
            buf_len = len - off;
            std::memcpy(buf, data + off, buf_len);
        }
    }

    void finish(uint8_t out16[16]) noexcept {
        uint8_t tail[128]{};
        if (buf_len > 0u) std::memcpy(tail, buf, buf_len);
        tail[buf_len] = 0x80u;
        const size_t pad_blocks = (buf_len >= 56u) ? 2u : 1u;
        const uint64_t bit_len = total_len * 8ULL;
        for (int i = 0; i < 8; ++i) tail[pad_blocks * 64u - 8u + i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu);
        md5_block(tail, st);
        if (pad_blocks == 2u) md5_block(tail + 64u, st);
        for (int i = 0; i < 4; ++i) {
            out16[i * 4 + 0] = static_cast<uint8_t>(st[i] & 0xFFu);
            out16[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 8) & 0xFFu);
            out16[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 16) & 0xFFu);
            out16[i * 4 + 3] = static_cast<uint8_t>((st[i] >> 24) & 0xFFu);
        }
    }
};

namespace {

constexpr uint16_t DEFLATE_LEN_BASE[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
};
constexpr uint8_t DEFLATE_LEN_EXTRA[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
};
constexpr uint16_t DEFLATE_DIST_BASE[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
};
constexpr uint8_t DEFLATE_DIST_EXTRA[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
};
constexpr uint8_t DEFLATE_CL_ORDER[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

[[nodiscard]] constexpr uint32_t reverse_bits15(uint32_t v, uint32_t n) noexcept {
    uint32_t r = 0;
    for (uint32_t i = 0; i < n; ++i) { r = (r << 1) | (v & 1u); v >>= 1; }
    return r;
}

// T19: Bounded 2-level Deflate Huffman lookup table (9-bit primary + <=6-bit secondary).
struct DeflateHuffTable {
    std::array<uint32_t, DEFLATE_MAX_HUFF_TABLE> table{};

    [[nodiscard]] bool build(const uint8_t* lengths, size_t num_syms) noexcept {
        uint32_t bl_count[16]{};
        uint32_t max_len = 0, nonzero = 0;
        for (size_t i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l > DEFLATE_MAX_BITS) return false;
            if (l > 0u) {
                ++bl_count[l];
                ++nonzero;
                if (l > max_len) max_len = l;
            }
        }
        table.fill(0u);
        if (nonzero == 0u) return true;

        int kraft_left = 1;
        for (uint32_t b = 1u; b <= DEFLATE_MAX_BITS; ++b) {
            kraft_left <<= 1;
            kraft_left -= static_cast<int>(bl_count[b]);
            if (kraft_left < 0) return false;
        }
        if (kraft_left != 0 && !(nonzero == 1u && max_len == 1u)) return false;

        uint32_t next_code[16]{};
        uint32_t code = 0;
        for (uint32_t b = 1u; b <= DEFLATE_MAX_BITS; ++b) {
            code = (code + bl_count[b - 1u]) << 1;
            next_code[b] = code;
        }

        size_t next_sub = 1u << DEFLATE_PRIMARY_BITS;
        uint8_t sub_max_bits[1u << DEFLATE_PRIMARY_BITS]{};
        for (size_t i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l > DEFLATE_PRIMARY_BITS) {
                const uint32_t rev = reverse_bits15(next_code[l]++, l);
                const uint32_t prim = rev & ((1u << DEFLATE_PRIMARY_BITS) - 1u);
                const uint8_t sb = static_cast<uint8_t>(l - DEFLATE_PRIMARY_BITS);
                if (sb > sub_max_bits[prim]) sub_max_bits[prim] = sb;
            } else if (l > 0u) {
                ++next_code[l];
            }
        }
        for (uint32_t p = 0; p < (1u << DEFLATE_PRIMARY_BITS); ++p) {
            if (sub_max_bits[p] > 0u) {
                const size_t sz = size_t{1} << sub_max_bits[p];
                if (next_sub + sz > DEFLATE_MAX_HUFF_TABLE) return false;
                table[p] = 0x80000000u | (static_cast<uint32_t>(next_sub) << 8) | sub_max_bits[p];
                next_sub += sz;
            }
        }

        code = 0;
        for (uint32_t b = 1u; b <= DEFLATE_MAX_BITS; ++b) {
            code = (code + bl_count[b - 1u]) << 1;
            next_code[b] = code;
        }
        for (size_t i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l == 0u) continue;
            const uint32_t rev = reverse_bits15(next_code[l]++, l);
            const uint32_t entry = (static_cast<uint32_t>(i) << 8) | l;
            if (l <= DEFLATE_PRIMARY_BITS) {
                const uint32_t step = 1u << l;
                for (uint32_t idx = rev; idx < (1u << DEFLATE_PRIMARY_BITS); idx += step) table[idx] = entry;
            } else {
                const uint32_t prim = rev & ((1u << DEFLATE_PRIMARY_BITS) - 1u);
                const uint32_t sub_off = (table[prim] >> 8) & 0xFFFFFu;
                const uint32_t sub_bits = table[prim] & 0xFFu;
                const uint32_t sub_rev = rev >> DEFLATE_PRIMARY_BITS;
                const uint32_t step = 1u << (l - DEFLATE_PRIMARY_BITS);
                for (uint32_t idx = sub_rev; idx < (1u << sub_bits); idx += step) table[sub_off + idx] = entry;
            }
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool decode(VirtualChunkBitReader<true>& br, uint32_t& out_sym) const noexcept {
        br.refill();
        const uint32_t avail = br.bits_available_in_buf();
        if (avail == 0u) return false;
        const uint32_t peek_n = (avail < DEFLATE_MAX_BITS) ? avail : static_cast<uint32_t>(DEFLATE_MAX_BITS);
        const uint32_t w = br.peek_bits(peek_n);
        uint32_t e = table[w & ((1u << DEFLATE_PRIMARY_BITS) - 1u)];
        if ((e & 0x80000000u) != 0u) {
            const uint32_t sub_off = (e >> 8) & 0xFFFFFu;
            const uint32_t sub_bits = e & 0xFFu;
            e = table[sub_off + ((w >> DEFLATE_PRIMARY_BITS) & ((1u << sub_bits) - 1u))];
        }
        const uint32_t bit_len = e & 0xFFu;
        if (bit_len == 0u || bit_len > avail) return false;
        br.drop_bits(bit_len);
        out_sym = e >> 8;
        return true;
    }
};

void write_fixed_lit_huff(BitStreamWriter<true>& bw, uint32_t sym) {
    if (sym <= 143u)      bw.write_bits(reverse_bits15(0x30u + sym, 8u), 8u);
    else if (sym <= 255u) bw.write_bits(reverse_bits15(0x190u + (sym - 144u), 9u), 9u);
    else if (sym <= 279u) bw.write_bits(reverse_bits15(sym - 256u, 7u), 7u);
    else                  bw.write_bits(reverse_bits15(0xC0u + (sym - 280u), 8u), 8u);
}

void find_len_code(uint32_t len, uint32_t& sym, uint32_t& eb, uint32_t& ev) noexcept {
    for (uint32_t i = 28u;; --i) {
        if (len >= DEFLATE_LEN_BASE[i]) {
            sym = 257u + i;
            eb = DEFLATE_LEN_EXTRA[i];
            ev = len - DEFLATE_LEN_BASE[i];
            return;
        }
    }
}

void find_dist_code(uint32_t dist, uint32_t& sym, uint32_t& eb, uint32_t& ev) noexcept {
    for (uint32_t i = 29u;; --i) {
        if (dist >= DEFLATE_DIST_BASE[i]) {
            sym = i;
            eb = DEFLATE_DIST_EXTRA[i];
            ev = dist - DEFLATE_DIST_BASE[i];
            return;
        }
    }
}

} // namespace

bool zlib_decompress_chunks(
    std::span<const ChunkSlice> chunks, std::vector<uint8_t>& out, size_t max_out, Error& err) {
    VirtualChunkBitReader<true> br(chunks);
    uint32_t cmf = 0, flg = 0;
    if (!br.read_bits(8u, cmf) || !br.read_bits(8u, flg)) {
        err = Error{ErrorCode::UnexpectedEof, 0u, "truncated Zlib header"};
        return false;
    }
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u || (((cmf << 8) | flg) % 31u) != 0u || (flg & 0x20u) != 0u) {
        err = Error{ErrorCode::InvalidSyntax, 0u, "invalid Zlib header"};
        return false;
    }

    DeflateHuffTable lit_huff{}, dist_huff{}, cl_huff{};
    bool final_blk = false;
    while (!final_blk) {
        uint32_t bf = 0, bt = 0;
        if (!br.read_bits(1u, bf) || !br.read_bits(2u, bt)) {
            err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "truncated Deflate block header"};
            return false;
        }
        final_blk = (bf != 0u);
        if (bt == 0u) {
            (void)br.align_to_byte(false);
            uint8_t hdr[4];
            if (!br.read_aligned_bytes(hdr, 4u)) {
                err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "truncated stored Deflate block"};
                return false;
            }
            const uint16_t len = static_cast<uint16_t>(hdr[0] | (uint16_t(hdr[1]) << 8));
            const uint16_t nlen = static_cast<uint16_t>(hdr[2] | (uint16_t(hdr[3]) << 8));
            if ((len ^ 0xFFFFu) != nlen) {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "corrupt stored Deflate block length"};
                return false;
            }
            if (out.size() + len > max_out) {
                err = Error{ErrorCode::InputTooLarge, br.total_bytes_consumed(), "Deflate output exceeds limit"};
                return false;
            }
            const size_t old_sz = out.size();
            out.resize(old_sz + len);
            if (len > 0u && !br.read_aligned_bytes(out.data() + old_sz, len)) {
                err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "truncated stored Deflate payload"};
                return false;
            }
            continue;
        }
        if (bt == 3u) {
            err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "reserved Deflate BTYPE=3"};
            return false;
        }
        if (bt == 1u) {
            uint8_t ll[288], dl[32];
            for (size_t i = 0; i <= 143u; ++i) ll[i] = 8u;
            for (size_t i = 144u; i <= 255u; ++i) ll[i] = 9u;
            for (size_t i = 256u; i <= 279u; ++i) ll[i] = 7u;
            for (size_t i = 280u; i <= 287u; ++i) ll[i] = 8u;
            for (size_t i = 0; i < 32u; ++i) dl[i] = 5u;
            (void)lit_huff.build(ll, 288u);
            (void)dist_huff.build(dl, 32u);
        } else {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.read_bits(5u, hlit) || !br.read_bits(5u, hdist) || !br.read_bits(4u, hclen)) {
                err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "truncated dynamic Huffman header"};
                return false;
            }
            hlit += 257u; hdist += 1u; hclen += 4u;
            if (hlit > 286u || hdist > 32u) {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "invalid Deflate HLIT/HDIST"};
                return false;
            }
            uint8_t cl_lens[19]{};
            for (uint32_t i = 0; i < hclen; ++i) {
                uint32_t v = 0;
                if (!br.read_bits(3u, v)) {
                    err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "truncated code-length tree"};
                    return false;
                }
                cl_lens[DEFLATE_CL_ORDER[i]] = static_cast<uint8_t>(v);
            }
            if (!cl_huff.build(cl_lens, 19u)) {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "invalid code-length Huffman tree"};
                return false;
            }
            uint8_t lens[320]{};
            const uint32_t total = hlit + hdist;
            uint32_t idx = 0;
            while (idx < total) {
                uint32_t sym = 0;
                if (!cl_huff.decode(br, sym)) {
                    err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "corrupt dynamic tree stream"};
                    return false;
                }
                if (sym < 16u) {
                    lens[idx++] = static_cast<uint8_t>(sym);
                } else {
                    uint32_t rep = 0, extra = 0;
                    uint8_t fill = 0;
                    if (sym == 16u) {
                        if (idx == 0u || !br.read_bits(2u, extra)) {
                            err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "invalid code 16 repeat"};
                            return false;
                        }
                        rep = 3u + extra; fill = lens[idx - 1u];
                    } else if (sym == 17u) {
                        if (!br.read_bits(3u, extra)) { err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "EOF"}; return false; }
                        rep = 3u + extra;
                    } else {
                        if (!br.read_bits(7u, extra)) { err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "EOF"}; return false; }
                        rep = 11u + extra;
                    }
                    if (idx + rep > total) {
                        err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "dynamic tree length overflow"};
                        return false;
                    }
                    for (uint32_t k = 0; k < rep; ++k) lens[idx++] = fill;
                }
            }
            if (lens[256] == 0u || !lit_huff.build(lens, hlit) || !dist_huff.build(lens + hlit, hdist)) {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "invalid literal/distance Huffman tree"};
                return false;
            }
        }

        for (;;) {
            uint32_t sym = 0;
            if (!lit_huff.decode(br, sym)) {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "corrupt Deflate Huffman symbol"};
                return false;
            }
            if (sym < 256u) {
                if (out.size() >= max_out) {
                    err = Error{ErrorCode::InputTooLarge, br.total_bytes_consumed(), "Deflate output exceeds limit"};
                    return false;
                }
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256u) {
                break;
            } else if (sym <= 285u) {
                const uint32_t li = sym - 257u;
                uint32_t lex = 0, dsym = 0, dex = 0;
                if (!br.read_bits(DEFLATE_LEN_EXTRA[li], lex) || !dist_huff.decode(br, dsym) || dsym >= 30u ||
                    !br.read_bits(DEFLATE_DIST_EXTRA[dsym], dex)) {
                    err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "invalid Deflate LZ77 token"};
                    return false;
                }
                const size_t copy_len = static_cast<size_t>(DEFLATE_LEN_BASE[li] + lex);
                const size_t dist = static_cast<size_t>(DEFLATE_DIST_BASE[dsym] + dex);
                if (dist == 0u || dist > out.size()) {
                    err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "Deflate LZ77 distance out of bounds"};
                    return false;
                }
                if (out.size() + copy_len > max_out) {
                    err = Error{ErrorCode::InputTooLarge, br.total_bytes_consumed(), "Deflate output exceeds limit"};
                    return false;
                }
                const size_t pos = out.size();
                out.resize(pos + copy_len);
                uint8_t* dst = out.data() + pos;
                const uint8_t* src = dst - dist;
                if (dist == 1u) std::memset(dst, *src, copy_len);
                else if (dist >= copy_len) std::memcpy(dst, src, copy_len);
                else for (size_t k = 0; k < copy_len; ++k) dst[k] = src[k];
            } else {
                err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "reserved Deflate literal symbol >= 286"};
                return false;
            }
        }
    }
    (void)br.align_to_byte(false);
    uint8_t adl[4];
    if (!br.read_aligned_bytes(adl, 4u)) {
        err = Error{ErrorCode::UnexpectedEof, br.total_bytes_consumed(), "missing Zlib Adler-32 trailer"};
        return false;
    }
    if (load_be32(adl) != adler32_simd(out.data(), out.size())) {
        err = Error{ErrorCode::InvalidSyntax, br.total_bytes_consumed(), "Zlib Adler-32 checksum mismatch"};
        return false;
    }
    return true;
}

void zlib_compress_bytes(std::span<const uint8_t> raw, flexser::detail::ByteSink& out) {
    out.put_2chars('\x78', '\x9C');
    BitStreamWriter<true> bw(out);
    bw.write_bits(1u, 1u);
    bw.write_bits(1u, 2u);

    constexpr size_t HASH_BITS = 13u;
    constexpr size_t HASH_SZ = size_t{1} << HASH_BITS;
    std::vector<int32_t> head(HASH_SZ, -1);
    std::vector<int32_t> prev(std::min<size_t>(raw.size(), 32768u), -1);

    auto h3 = [&](size_t p) noexcept -> size_t {
        const uint32_t v = (uint32_t(raw[p]) << 16) | (uint32_t(raw[p + 1u]) << 8) | raw[p + 2u];
        return ((v * 0x1E35A7BDu) >> (32u - HASH_BITS)) & (HASH_SZ - 1u);
    };

    size_t pos = 0;
    const size_t n = raw.size();
    while (pos < n) {
        size_t best_len = 0, best_dist = 0;
        if (pos + 3u <= n) {
            const size_t hv = h3(pos);
            int32_t cand = head[hv];
            prev[pos & 32767u] = cand;
            head[hv] = static_cast<int32_t>(pos);
            const size_t max_len = std::min<size_t>(258u, n - pos);
            int chain = 0;
            while (cand >= 0 && (pos - static_cast<size_t>(cand)) <= 32768u && chain++ < 24) {
                const auto cpos = static_cast<size_t>(cand);
                if (raw[cpos + best_len] == raw[pos + best_len] && raw[cpos] == raw[pos]) {
                    size_t l = 1u;
                    while (l < max_len && raw[cpos + l] == raw[pos + l]) ++l;
                    if (l >= 3u && l > best_len) {
                        best_len = l;
                        best_dist = pos - cpos;
                        if (l == max_len) break;
                    }
                }
                const int32_t nxt = prev[cpos & 32767u];
                if (nxt >= cand) break;
                cand = nxt;
            }
        }
        if (best_len >= 3u) {
            uint32_t lsym = 0, leb = 0, lev = 0, dsym = 0, deb = 0, dev = 0;
            find_len_code(static_cast<uint32_t>(best_len), lsym, leb, lev);
            find_dist_code(static_cast<uint32_t>(best_dist), dsym, deb, dev);
            write_fixed_lit_huff(bw, lsym);
            bw.write_bits(lev, leb);
            bw.write_bits(reverse_bits15(dsym, 5u), 5u);
            bw.write_bits(dev, deb);
            for (size_t k = 1u; k < best_len && (pos + k + 3u) <= n; ++k) {
                const size_t hv = h3(pos + k);
                prev[(pos + k) & 32767u] = head[hv];
                head[hv] = static_cast<int32_t>(pos + k);
            }
            pos += best_len;
        } else {
            write_fixed_lit_huff(bw, raw[pos++]);
        }
    }
    write_fixed_lit_huff(bw, 256u);
    bw.flush_zero_padded();
    put_be32(out, adler32_simd(raw.data(), raw.size()));
}

// ============================================================================
// Standard MIDI File 1.0 Core Codec (MThd / MTrk + VLQ + Running Status)
// ============================================================================
namespace {

[[nodiscard]] Result<void> parse_midi_impl(std::string_view input, MidiFile* out) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    const auto* base = reinterpret_cast<const uint8_t*>(input.data());
    const auto* end = base + input.size();
    const uint8_t* p = base;

    if (static_cast<size_t>(end - p) < 14u || load_be32(p) != make_fourcc('M', 'T', 'h', 'd'))
        return Error{ErrorCode::InvalidSyntax, 0u, "missing MIDI 'MThd' header"};
    const uint32_t hdr_len = load_be32(p + 4u);
    if (hdr_len < 6u || static_cast<size_t>(end - (p + 8u)) < hdr_len)
        return Error{ErrorCode::UnexpectedEof, 4u, "invalid or truncated MIDI MThd length"};
    const uint16_t fmt = load_be16(p + 8u);
    const uint16_t ntrks = load_be16(p + 10u);
    const uint16_t div = load_be16(p + 12u);
    if (fmt > 2u || (fmt == 0u && ntrks > 1u) || div == 0u)
        return Error{ErrorCode::InvalidSyntax, 8u, "invalid MIDI format/tracks/division"};
    p += 8u + hdr_len;

    if (out) {
        out->format = fmt;
        out->num_tracks = ntrks;
        out->division = div;
        out->tracks.clear();
        out->tracks.reserve(ntrks);
    }

    uint16_t tracks_seen = 0;
    while (tracks_seen < ntrks) {
        if (static_cast<size_t>(end - p) < 8u)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated MIDI chunk header"};
        const uint32_t tag = load_be32(p);
        const uint32_t clen = load_be32(p + 4u);
        p += 8u;
        if (static_cast<size_t>(end - p) < clen)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated MIDI chunk payload"};
        if (tag != make_fourcc('M', 'T', 'r', 'k')) {
            p += clen;
            continue;
        }
        ++tracks_seen;
        const uint8_t* const trk_end = p + clen;
        MidiTrack* trk = out ? &out->tracks.emplace_back() : nullptr;
        uint8_t running_status = 0u;

        while (p < trk_end) {
            uint32_t delta = 0;
            if (!read_vlq_u32(p, trk_end, delta) || p >= trk_end)
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI VLQ delta-time"};
            uint8_t status = 0;
            const uint8_t b0 = *p;
            if ((b0 & 0x80u) != 0u) {
                ++p;
                status = b0;
                if (b0 < 0xF0u) running_status = b0;
                else running_status = 0u;
            } else {
                if (running_status == 0u)
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "MIDI data byte without running status"};
                status = running_status;
            }

            MidiEvent ev{};
            ev.delta_ticks = delta;
            ev.status = status;

            if (status < 0xF0u) {
                const uint8_t hi = status & 0xF0u;
                const bool one_byte = (hi == 0xC0u || hi == 0xD0u);
                if (p >= trk_end || (*p & 0x80u) != 0u)
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI channel data1"};
                ev.data1 = *p++;
                if (!one_byte) {
                    if (p >= trk_end || (*p & 0x80u) != 0u)
                        return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI channel data2"};
                    ev.data2 = *p++;
                }
            } else if (status == 0xFFu) {
                if (p >= trk_end || (*p & 0x80u) != 0u)
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI Meta event type"};
                ev.data1 = *p++;
                uint32_t mlen = 0;
                if (!read_vlq_u32(p, trk_end, mlen) || static_cast<size_t>(trk_end - p) < mlen)
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI Meta event length"};
                if (trk) ev.payload.assign(p, p + mlen);
                p += mlen;
            } else if (status == 0xF0u || status == 0xF7u) {
                uint32_t slen = 0;
                if (!read_vlq_u32(p, trk_end, slen) || static_cast<size_t>(trk_end - p) < slen)
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid MIDI SysEx length"};
                if (trk) ev.payload.assign(p, p + slen);
                p += slen;
            } else {
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base) - 1u, "unsupported MIDI system status in SMF"};
            }
            if (trk) trk->events.push_back(std::move(ev));
        }
    }
    return {};
}

} // namespace

Result<void> validate_midi_core(std::string_view input) {
    return parse_midi_impl(input, nullptr);
}

Result<void> decode_midi_core(std::string_view input, MidiFile& out) {
    return parse_midi_impl(input, &out);
}

Result<void> parse_midi_dom_core(Document& doc, std::string_view input) {
    MidiFile model{};
    if (auto r = parse_midi_impl(input, &model); !r) return r.error();
    size_t est_nodes = 16u;
    for (const auto& t : model.tracks) est_nodes += 4u + t.events.size() * 6u;
    return emit_model_into_dom<Format::Midi>(doc, input, model, est_nodes);
}

void encode_midi_core(flexser::detail::ByteSink& sink, const MidiFile& midi) {
    sink.put_raw("MThd", 4u);
    put_be32(sink, 6u);
    put_be16(sink, midi.format);
    put_be16(sink, static_cast<uint16_t>(midi.tracks.size()));
    put_be16(sink, midi.division ? midi.division : 480u);

    std::string trk_buf;
    for (const auto& trk : midi.tracks) {
        trk_buf.clear();
        flexser::detail::ByteSink ts(trk_buf, trk.events.size() * 4u + 16u);
        uint8_t running = 0u;
        bool has_eot = false;
        for (size_t i = 0; i < trk.events.size(); ++i) {
            const auto& ev = trk.events[i];
            uint32_t rem_delta = ev.delta_ticks;
            while (rem_delta > MAX_SMF_VLQ_VALUE) {
                write_vlq_u32(ts, MAX_SMF_VLQ_VALUE);
                ts.put_char('\xF7');
                ts.put_char('\x00');
                running = 0u;
                rem_delta -= MAX_SMF_VLQ_VALUE;
            }
            write_vlq_u32(ts, rem_delta);
            if (ev.status < 0xF0u && ev.status >= 0x80u) {
                if (ev.status != running) {
                    ts.put_char(static_cast<char>(ev.status));
                    running = ev.status;
                }
                ts.put_char(static_cast<char>(ev.data1 & 0x7Fu));
                const uint8_t hi = ev.status & 0xF0u;
                if (hi != 0xC0u && hi != 0xD0u) ts.put_char(static_cast<char>(ev.data2 & 0x7Fu));
            } else if (ev.status == 0xFFu) {
                running = 0u;
                ts.put_char('\xFF');
                ts.put_char(static_cast<char>(ev.data1 & 0x7Fu));
                write_vlq_u32(ts, static_cast<uint32_t>(ev.payload.size()));
                if (!ev.payload.empty())
                    ts.put_raw(reinterpret_cast<const char*>(ev.payload.data()), ev.payload.size());
                if (ev.data1 == 0x2Fu && i + 1u == trk.events.size()) has_eot = true;
            } else {
                running = 0u;
                ts.put_char(static_cast<char>(ev.status == 0xF7u ? 0xF7u : 0xF0u));
                write_vlq_u32(ts, static_cast<uint32_t>(ev.payload.size()));
                if (!ev.payload.empty())
                    ts.put_raw(reinterpret_cast<const char*>(ev.payload.data()), ev.payload.size());
            }
        }
        if (!has_eot) ts.put_raw("\x00\xFF\x2F\x00", 4u);
        ts.finish_into_target();

        sink.put_raw("MTrk", 4u);
        put_be32(sink, static_cast<uint32_t>(trk_buf.size()));
        sink.put_sv(trk_buf);
    }
}

void write_midi_dom_core(flexser::detail::ByteSink& sink, const Document& doc) {
    if (auto m = serde::from_document<MidiFile>(doc)) encode_midi_core(sink, *m);
}

// ============================================================================
// W3C PNG Core Codec (Chunk CRC32 + VirtualChunk Zlib + Highway SIMD Filters)
// ============================================================================
namespace {

constexpr uint8_t PNG_SIG[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};

[[nodiscard]] constexpr uint8_t paeth_pred(uint8_t a, uint8_t b, uint8_t c) noexcept {
    const int p = int(a) + int(b) - int(c);
    const int pa = (p >= int(a)) ? (p - int(a)) : (int(a) - p);
    const int pb = (p >= int(b)) ? (p - int(b)) : (int(b) - p);
    const int pc = (p >= int(c)) ? (p - int(c)) : (int(c) - p);
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

[[nodiscard]] constexpr uint8_t png_channels_for_color(uint8_t ct) noexcept {
    switch (ct) {
        case 0: return 1u;
        case 2: return 3u;
        case 3: return 1u;
        case 4: return 2u;
        case 6: return 4u;
        default: return 0u;
    }
}

[[nodiscard]] constexpr bool valid_png_color_depth(uint8_t ct, uint8_t bd) noexcept {
    if (bd != 1u && bd != 2u && bd != 4u && bd != 8u && bd != 16u) return false;
    switch (ct) {
        case 0: return true;
        case 3: return bd <= 8u;
        case 2: case 4: case 6: return bd == 8u || bd == 16u;
        default: return false;
    }
}

[[nodiscard]] bool unfilter_png_image(
    const uint8_t* raw, size_t raw_len, uint32_t h, size_t stride, size_t bpp, uint8_t* dst) noexcept {
    if (raw_len != static_cast<size_t>(h) * (1u + stride)) return false;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* srow = raw + static_cast<size_t>(y) * (1u + stride);
        const uint8_t ft = srow[0];
        if (ft > 4u) return false;
        uint8_t* cur = dst + static_cast<size_t>(y) * stride;
        std::memcpy(cur, srow + 1u, stride);
        const uint8_t* prev = (y > 0u) ? (cur - stride) : nullptr;
        if (ft == 0u) continue;
        if (ft == 1u) {
            for (size_t x = bpp; x < stride; ++x) cur[x] = static_cast<uint8_t>(cur[x] + cur[x - bpp]);
        } else if (ft == 2u) {
            if (prev) flexser::simd::png_unfilter_up_hwy(cur, prev, stride);
        } else if (ft == 3u) {
            for (size_t x = 0; x < stride; ++x) {
                const uint32_t a = (x >= bpp) ? cur[x - bpp] : 0u;
                const uint32_t b = prev ? prev[x] : 0u;
                cur[x] = static_cast<uint8_t>(cur[x] + ((a + b) >> 1));
            }
        } else {
            for (size_t x = 0; x < stride; ++x) {
                const uint8_t a = (x >= bpp) ? cur[x - bpp] : 0u;
                const uint8_t b = prev ? prev[x] : 0u;
                const uint8_t c = (prev && x >= bpp) ? prev[x - bpp] : 0u;
                cur[x] = static_cast<uint8_t>(cur[x] + paeth_pred(a, b, c));
            }
        }
    }
    return true;
}

[[nodiscard]] Result<void> parse_png_impl(std::string_view input, PngImage* out) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    const auto* base = reinterpret_cast<const uint8_t*>(input.data());
    const auto* end = base + input.size();
    if (input.size() < 33u || std::memcmp(base, PNG_SIG, 8u) != 0)
        return Error{ErrorCode::InvalidSyntax, 0u, "invalid PNG 8-byte signature"};

    const uint8_t* p = base + 8u;
    bool saw_ihdr = false, saw_plte = false, saw_iend = false;
    bool in_idat = false, after_idat = false;
    PngImage img{};
    std::vector<ChunkSlice> idats;

    while (p < end) {
        if (saw_iend) return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "trailing bytes after PNG IEND"};
        if (static_cast<size_t>(end - p) < 12u)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated PNG chunk header"};
        const uint32_t clen = load_be32(p);
        const uint32_t ctype = load_be32(p + 4u);
        if (in_idat && ctype != make_fourcc('I', 'D', 'A', 'T')) {
            in_idat = false;
            after_idat = true;
        }
        if (clen > 0x7FFFFFFFu || static_cast<size_t>(end - (p + 8u)) < static_cast<size_t>(clen) + 4u)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated PNG chunk payload"};
        const uint8_t* cdata = p + 8u;
        const uint32_t expected_crc = load_be32(cdata + clen);
        const uint32_t actual_crc = crc32_ieee(p + 4u, 4u + static_cast<size_t>(clen));
        if (actual_crc != expected_crc)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(cdata + clen - base), "PNG chunk CRC-32 mismatch"};

        if (!saw_ihdr) {
            if (ctype != make_fourcc('I', 'H', 'D', 'R') || clen != 13u)
                return Error{ErrorCode::InvalidSyntax, 8u, "PNG must start with 13-byte IHDR"};
            img.width = load_be32(cdata);
            img.height = load_be32(cdata + 4u);
            img.bit_depth = cdata[8];
            img.color_type = cdata[9];
            const uint8_t comp = cdata[10], filt = cdata[11];
            img.interlace = cdata[12];
            img.channels = png_channels_for_color(img.color_type);
            if (img.width == 0u || img.height == 0u || img.width > 32768u || img.height > 32768u ||
                !valid_png_color_depth(img.color_type, img.bit_depth) || comp != 0u || filt != 0u || img.interlace > 1u)
                return Error{ErrorCode::InvalidSyntax, 16u, "invalid PNG IHDR parameters"};
            const uint64_t row_bits = uint64_t(img.width) * img.channels * img.bit_depth;
            img.stride = static_cast<uint32_t>((row_bits + 7ULL) >> 3);
            saw_ihdr = true;
        } else if (ctype == make_fourcc('P', 'L', 'T', 'E')) {
            if (saw_plte || !idats.empty() || clen == 0u || clen > 768u || (clen % 3u) != 0u)
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid PNG PLTE chunk"};
            saw_plte = true;
            if (out) img.palette.assign(cdata, cdata + clen);
        } else if (ctype == make_fourcc('t', 'R', 'N', 'S')) {
            if (!idats.empty())
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "PNG tRNS chunk after IDAT"};
            if (out) img.trns.assign(cdata, cdata + clen);
        } else if (ctype == make_fourcc('t', 'E', 'X', 't')) {
            if (out) {
                const auto* nul = static_cast<const uint8_t*>(std::memchr(cdata, 0, clen));
                if (nul && nul > cdata) {
                    const size_t kw_len = static_cast<size_t>(nul - cdata);
                    img.texts.push_back(PngTextEntry{
                        std::string(reinterpret_cast<const char*>(cdata), kw_len),
                        std::string(reinterpret_cast<const char*>(nul + 1u), clen - kw_len - 1u)});
                }
            }
        } else if (ctype == make_fourcc('I', 'D', 'A', 'T')) {
            if (after_idat)
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "non-consecutive PNG IDAT chunks"};
            in_idat = true;
            idats.push_back(ChunkSlice{cdata, clen});
        } else if (ctype == make_fourcc('I', 'E', 'N', 'D')) {
            if (clen != 0u) return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "non-empty PNG IEND"};
            saw_iend = true;
        } else if ((cdata[-4] & 0x20u) == 0u) {
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "unknown critical PNG chunk"};
        }
        p = cdata + clen + 4u;
    }

    if (!saw_ihdr || !saw_iend || idats.empty() || (img.color_type == 3u && !saw_plte))
        return Error{ErrorCode::InvalidSyntax, input.size(), "incomplete PNG stream (missing IHDR/PLTE/IDAT/IEND)"};

    const size_t pixel_bits = static_cast<size_t>(img.channels) * img.bit_depth;
    const size_t bpp = std::max<size_t>(1u, (pixel_bits + 7u) >> 3);
    uint64_t expected_raw = 0;
    if (img.interlace == 0u) {
        expected_raw = uint64_t(img.height) * (1ULL + img.stride);
    } else {
        constexpr uint32_t X0[7] = {0,4,0,2,0,1,0}, DX[7] = {8,8,4,4,2,2,1};
        constexpr uint32_t Y0[7] = {0,0,4,0,2,0,1}, DY[7] = {8,8,8,4,4,2,2};
        for (int pass = 0; pass < 7; ++pass) {
            if (img.width <= X0[pass] || img.height <= Y0[pass]) continue;
            const uint32_t pw = (img.width - X0[pass] + DX[pass] - 1u) / DX[pass];
            const uint32_t ph = (img.height - Y0[pass] + DY[pass] - 1u) / DY[pass];
            const uint64_t ps = (uint64_t(pw) * pixel_bits + 7ULL) >> 3;
            expected_raw += uint64_t(ph) * (1ULL + ps);
        }
    }
    if (expected_raw > 134217728ULL)
        return Error{ErrorCode::InputTooLarge, 0u, "PNG image dimensions exceed 128 MiB limit"};

    std::vector<uint8_t> raw_scan;
    raw_scan.reserve(static_cast<size_t>(expected_raw));
    if (!zlib_decompress_chunks(idats, raw_scan, static_cast<size_t>(expected_raw), err)) return err;
    if (raw_scan.size() != expected_raw)
        return Error{ErrorCode::InvalidSyntax, input.size(), "PNG decompressed scanline byte count mismatch"};

    std::vector<uint8_t> pix(static_cast<size_t>(img.height) * img.stride, 0u);
    if (img.interlace == 0u) {
        if (!unfilter_png_image(raw_scan.data(), raw_scan.size(), img.height, img.stride, bpp, pix.data()))
            return Error{ErrorCode::InvalidSyntax, 0u, "invalid PNG scanline filter type"};
    } else {
        constexpr uint32_t X0[7] = {0,4,0,2,0,1,0}, DX[7] = {8,8,4,4,2,2,1};
        constexpr uint32_t Y0[7] = {0,0,4,0,2,0,1}, DY[7] = {8,8,8,4,4,2,2};
        size_t roff = 0;
        std::vector<uint8_t> pass_pix;
        for (int pass = 0; pass < 7; ++pass) {
            if (img.width <= X0[pass] || img.height <= Y0[pass]) continue;
            const uint32_t pw = (img.width - X0[pass] + DX[pass] - 1u) / DX[pass];
            const uint32_t ph = (img.height - Y0[pass] + DY[pass] - 1u) / DY[pass];
            const size_t ps = static_cast<size_t>((uint64_t(pw) * pixel_bits + 7ULL) >> 3);
            const size_t rbytes = static_cast<size_t>(ph) * (1u + ps);
            pass_pix.assign(static_cast<size_t>(ph) * ps, 0u);
            if (!unfilter_png_image(raw_scan.data() + roff, rbytes, ph, ps, bpp, pass_pix.data()))
                return Error{ErrorCode::InvalidSyntax, 0u, "invalid Adam7 PNG scanline filter"};
            roff += rbytes;
            if (pixel_bits >= 8u) {
                for (uint32_t py = 0; py < ph; ++py) {
                    const uint32_t dy = Y0[pass] + py * DY[pass];
                    for (uint32_t px = 0; px < pw; ++px) {
                        const uint32_t dx = X0[pass] + px * DX[pass];
                        std::memcpy(pix.data() + size_t(dy) * img.stride + size_t(dx) * bpp,
                                    pass_pix.data() + size_t(py) * ps + size_t(px) * bpp, bpp);
                    }
                }
            } else {
                const uint32_t mask = (1u << pixel_bits) - 1u;
                for (uint32_t py = 0; py < ph; ++py) {
                    const uint32_t dy = Y0[pass] + py * DY[pass];
                    const uint8_t* srow = pass_pix.data() + size_t(py) * ps;
                    uint8_t* drow = pix.data() + size_t(dy) * img.stride;
                    for (uint32_t px = 0; px < pw; ++px) {
                        const uint32_t sbit = px * static_cast<uint32_t>(pixel_bits);
                        const uint8_t val = static_cast<uint8_t>((srow[sbit >> 3] >> (8u - pixel_bits - (sbit & 7u))) & mask);
                        const uint32_t dx = X0[pass] + px * DX[pass];
                        const uint32_t dbit = dx * static_cast<uint32_t>(pixel_bits);
                        drow[dbit >> 3] |= static_cast<uint8_t>(val << (8u - pixel_bits - (dbit & 7u)));
                    }
                }
            }
        }
    }
    if (out) {
        img.pixels = std::move(pix);
        *out = std::move(img);
    }
    return {};
}

void write_png_chunk(flexser::detail::ByteSink& sink, const char type4[4], const uint8_t* data, size_t len) {
    put_be32(sink, static_cast<uint32_t>(len));
    sink.put_raw(type4, 4u);
    if (len > 0u) sink.put_raw(reinterpret_cast<const char*>(data), len);
    uint32_t crc = crc32_ieee(reinterpret_cast<const uint8_t*>(type4), 4u, 0u);
    if (len > 0u) crc = crc32_ieee(data, len, crc);
    put_be32(sink, crc);
}

} // namespace

Result<void> validate_png_core(std::string_view input) {
    return parse_png_impl(input, nullptr);
}

Result<void> decode_png_core(std::string_view input, PngImage& out) {
    return parse_png_impl(input, &out);
}

Result<void> parse_png_dom_core(Document& doc, std::string_view input) {
    PngImage model{};
    if (auto r = parse_png_impl(input, &model); !r) return r.error();
    return emit_model_into_dom<Format::Png>(doc, input, model, 32u + model.texts.size() * 4u);
}

void encode_png_core(flexser::detail::ByteSink& sink, const PngImage& img) {
    sink.put_raw(reinterpret_cast<const char*>(PNG_SIG), 8u);
    const uint8_t ch = png_channels_for_color(img.color_type) ? png_channels_for_color(img.color_type) : img.channels;
    const uint8_t bd = img.bit_depth ? img.bit_depth : 8u;
    const size_t stride = img.stride ? img.stride : static_cast<size_t>((uint64_t(img.width) * ch * bd + 7ULL) >> 3);
    const size_t bpp = std::max<size_t>(1u, (size_t(ch) * bd + 7u) >> 3);

    uint8_t ihdr[13]{};
    ihdr[0] = uint8_t(img.width >> 24); ihdr[1] = uint8_t(img.width >> 16);
    ihdr[2] = uint8_t(img.width >> 8);  ihdr[3] = uint8_t(img.width);
    ihdr[4] = uint8_t(img.height >> 24); ihdr[5] = uint8_t(img.height >> 16);
    ihdr[6] = uint8_t(img.height >> 8);  ihdr[7] = uint8_t(img.height);
    ihdr[8] = bd; ihdr[9] = img.color_type; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
    write_png_chunk(sink, "IHDR", ihdr, 13u);

    if (!img.palette.empty()) write_png_chunk(sink, "PLTE", img.palette.data(), img.palette.size());
    if (!img.trns.empty())    write_png_chunk(sink, "tRNS", img.trns.data(), img.trns.size());
    for (const auto& te : img.texts) {
        std::string tb;
        tb.reserve(te.keyword.size() + 1u + te.text.size());
        tb.append(te.keyword);
        tb.push_back('\0');
        tb.append(te.text);
        write_png_chunk(sink, "tEXt", reinterpret_cast<const uint8_t*>(tb.data()), tb.size());
    }

    std::vector<uint8_t> filtered(static_cast<size_t>(img.height) * (1u + stride), 0u);
    std::vector<uint8_t> cand(stride);
    for (uint32_t y = 0; y < img.height; ++y) {
        const size_t row_off = static_cast<size_t>(y) * stride;
        if (row_off + stride > img.pixels.size()) break;
        const uint8_t* cur = img.pixels.data() + row_off;
        const uint8_t* prev = (y > 0u) ? (cur - stride) : nullptr;
        uint8_t* dst_row = filtered.data() + static_cast<size_t>(y) * (1u + stride);

        size_t best_sad = ~size_t{0};
        uint8_t best_ft = 0u;
        for (uint8_t ft = 0u; ft < 5u; ++ft) {
            size_t sad = 0;
            for (size_t x = 0; x < stride; ++x) {
                const uint8_t a = (x >= bpp) ? cur[x - bpp] : 0u;
                const uint8_t b = prev ? prev[x] : 0u;
                const uint8_t c = (prev && x >= bpp) ? prev[x - bpp] : 0u;
                uint8_t pred = 0u;
                if (ft == 1u) pred = a;
                else if (ft == 2u) pred = b;
                else if (ft == 3u) pred = static_cast<uint8_t>((uint32_t(a) + uint32_t(b)) >> 1);
                else if (ft == 4u) pred = paeth_pred(a, b, c);
                const uint8_t d = static_cast<uint8_t>(cur[x] - pred);
                cand[x] = d;
                sad += static_cast<size_t>(std::abs(static_cast<int>(static_cast<int8_t>(d))));
            }
            if (sad < best_sad) {
                best_sad = sad;
                best_ft = ft;
                dst_row[0] = ft;
                std::memcpy(dst_row + 1u, cand.data(), stride);
            }
        }
        (void)best_ft;
    }

    std::string zbuf;
    flexser::detail::ByteSink zsink(zbuf, filtered.size() / 2u + 64u);
    zlib_compress_bytes(filtered, zsink);
    zsink.finish_into_target();
    write_png_chunk(sink, "IDAT", reinterpret_cast<const uint8_t*>(zbuf.data()), zbuf.size());
    write_png_chunk(sink, "IEND", nullptr, 0u);
}

void write_png_dom_core(flexser::detail::ByteSink& sink, const Document& doc) {
    if (auto m = serde::from_document<PngImage>(doc)) encode_png_core(sink, *m);
}

// ============================================================================
// RFC 9639 FLAC Lossless Audio Core Codec (STREAMINFO/Fixed/LPC/Rice/Mid-Side)
// ============================================================================
namespace {

[[nodiscard]] bool read_flac_utf8(const uint8_t*& p, const uint8_t* end, uint64_t& out) noexcept {
    if (p >= end) return false;
    const uint8_t b0 = *p++;
    if ((b0 & 0x80u) == 0u) { out = b0; return true; }
    if ((b0 & 0xC0u) == 0x80u || b0 == 0xFFu) return false;
    uint32_t cont = 0;
    uint8_t mask = 0x40u;
    while ((b0 & mask) != 0u) { ++cont; mask >>= 1; }
    if (cont == 0u || cont > 6u || static_cast<size_t>(end - p) < cont) return false;
    uint64_t v = b0 & (mask - 1u);
    for (uint32_t i = 0; i < cont; ++i) {
        const uint8_t bx = *p++;
        if ((bx & 0xC0u) != 0x80u) return false;
        v = (v << 6) | static_cast<uint64_t>(bx & 0x3Fu);
    }
    out = v;
    return true;
}

void write_flac_utf8(flexser::detail::ByteSink& s, uint64_t v) {
    if (v < 0x80ULL) { s.put_char(static_cast<char>(v)); return; }
    uint32_t n = 2u;
    if      (v >= (1ULL << 31)) n = 7u;
    else if (v >= (1ULL << 26)) n = 6u;
    else if (v >= (1ULL << 21)) n = 5u;
    else if (v >= (1ULL << 16)) n = 4u;
    else if (v >= (1ULL << 11)) n = 3u;
    uint8_t buf[7]{};
    for (uint32_t i = n - 1u; i >= 1u; --i) {
        buf[i] = static_cast<uint8_t>(0x80u | (v & 0x3Fu));
        v >>= 6;
    }
    buf[0] = (n == 7u) ? 0xFEu : static_cast<uint8_t>(((0xFFu << (8u - n)) & 0xFFu) | v);
    s.put_raw(reinterpret_cast<const char*>(buf), n);
}

[[nodiscard]] bool read_signed_bits_i64(VirtualChunkBitReader<false>& br, uint32_t nbits, int64_t& out) noexcept {
    if (nbits == 0u || nbits > 33u) return false;
    uint64_t raw = 0;
    if (nbits <= 32u) {
        uint32_t lo = 0;
        if (!br.read_bits(nbits, lo)) return false;
        raw = lo;
    } else {
        uint32_t hi = 0, lo = 0;
        if (!br.read_bits(1u, hi) || !br.read_bits(32u, lo)) return false;
        raw = (static_cast<uint64_t>(hi) << 32) | lo;
    }
    const uint64_t sign_bit = uint64_t{1} << (nbits - 1u);
    out = static_cast<int64_t>((raw ^ sign_bit) - sign_bit);
    return true;
}

[[nodiscard]] bool decode_flac_rice_residuals(
    VirtualChunkBitReader<false>& br, uint32_t block_size, uint32_t pred_order,
    int64_t* dst) noexcept {
    uint32_t coding_method = 0, part_order = 0;
    if (!br.read_bits(2u, coding_method) || coding_method > 1u || !br.read_bits(4u, part_order))
        return false;
    const uint32_t param_bits = (coding_method == 0u) ? 4u : 5u;
    const uint32_t esc_code   = (coding_method == 0u) ? 15u : 31u;
    const uint32_t num_parts  = 1u << part_order;
    if ((block_size & (num_parts - 1u)) != 0u) return false;
    const uint32_t part_samples = block_size >> part_order;
    if (part_samples < pred_order) return false;

    uint32_t pos = pred_order;
    for (uint32_t p = 0; p < num_parts; ++p) {
        const uint32_t cnt = (p == 0u) ? (part_samples - pred_order) : part_samples;
        uint32_t k = 0;
        if (!br.read_bits(param_bits, k)) return false;
        if (k == esc_code) {
            uint32_t raw_bps = 0;
            if (!br.read_bits(5u, raw_bps)) return false;
            if (raw_bps == 0u) {
                for (uint32_t i = 0; i < cnt; ++i) dst[pos++] = 0;
            } else {
                for (uint32_t i = 0; i < cnt; ++i) {
                    int64_t sv = 0;
                    if (!read_signed_bits_i64(br, raw_bps, sv)) return false;
                    dst[pos++] = sv;
                }
            }
        } else {
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t q = 0, bit = 0;
                for (;;) {
                    if (!br.read_bits(1u, bit)) return false;
                    if (bit == 1u) break;
                    if (++q > 65536u) return false;
                }
                uint32_t rem = 0;
                if (k > 0u && !br.read_bits(k, rem)) return false;
                if (k >= 32u && q > 0u) return false;
                const uint32_t u = (k == 0u) ? q : ((q << k) | rem);
                dst[pos++] = decode_rice_zigzag(u);
            }
        }
    }
    return true;
}

[[nodiscard]] bool decode_flac_subframe(
    VirtualChunkBitReader<false>& br, uint32_t block_size, uint32_t sub_bps, int64_t* dst) noexcept {
    uint32_t hdr = 0;
    if (!br.read_bits(8u, hdr) || (hdr & 0x80u) != 0u) return false;
    const uint32_t type = (hdr >> 1) & 0x3Fu;
    uint32_t wasted = 0;
    if ((hdr & 1u) != 0u) {
        uint32_t bit = 0;
        for (;;) {
            if (!br.read_bits(1u, bit)) return false;
            ++wasted;
            if (bit == 1u) break;
            if (wasted >= sub_bps) return false;
        }
    }
    if (wasted >= sub_bps) return false;
    const uint32_t eff_bps = sub_bps - wasted;
    const int64_t sample_min = -(int64_t{1} << (eff_bps - 1u));
    const int64_t sample_max = (int64_t{1} << (eff_bps - 1u)) - 1LL;

    if (type == 0u) {
        int64_t val = 0;
        if (!read_signed_bits_i64(br, eff_bps, val)) return false;
        for (uint32_t i = 0; i < block_size; ++i) dst[i] = val;
    } else if (type == 1u) {
        for (uint32_t i = 0; i < block_size; ++i) {
            if (!read_signed_bits_i64(br, eff_bps, dst[i])) return false;
        }
    } else if ((type >= 8u && type <= 12u)) {
        const uint32_t order = type - 8u;
        if (order > block_size) return false;
        for (uint32_t i = 0; i < order; ++i) {
            if (!read_signed_bits_i64(br, eff_bps, dst[i])) return false;
        }
        if (!decode_flac_rice_residuals(br, block_size, order, dst)) return false;
        for (uint32_t i = order; i < block_size; ++i) {
            int64_t pred = 0;
            if (order == 1u)      pred = dst[i - 1u];
            else if (order == 2u) pred = 2 * dst[i - 1u] - dst[i - 2u];
            else if (order == 3u) pred = 3 * dst[i - 1u] - 3 * dst[i - 2u] + dst[i - 3u];
            else if (order == 4u) pred = 4 * dst[i - 1u] - 6 * dst[i - 2u] + 4 * dst[i - 3u] - dst[i - 4u];
            dst[i] += pred;
            if (dst[i] < sample_min || dst[i] > sample_max) return false;
        }
    } else if (type >= 32u) {
        const uint32_t order = (type - 32u) + 1u;
        if (order > block_size) return false;
        for (uint32_t i = 0; i < order; ++i) {
            if (!read_signed_bits_i64(br, eff_bps, dst[i])) return false;
        }
        uint32_t prec_m1 = 0, shift_raw = 0;
        if (!br.read_bits(4u, prec_m1) || prec_m1 == 15u || !br.read_bits(5u, shift_raw)) return false;
        const uint32_t prec = prec_m1 + 1u;
        const int32_t qshift = static_cast<int32_t>((shift_raw ^ 16u) - 16u);
        if (qshift < 0) return false;
        int64_t coeffs[32]{};
        for (uint32_t i = 0; i < order; ++i) {
            if (!read_signed_bits_i64(br, prec, coeffs[i])) return false;
        }
        if (!decode_flac_rice_residuals(br, block_size, order, dst)) return false;
        for (uint32_t i = order; i < block_size; ++i) {
            int64_t sum = 0;
            for (uint32_t j = 0; j < order; ++j) sum += coeffs[j] * dst[i - 1u - j];
            dst[i] += (sum >> qshift);
            if (dst[i] < sample_min || dst[i] > sample_max) return false;
        }
    } else {
        return false;
    }
    if (wasted > 0u) {
        for (uint32_t i = 0; i < block_size; ++i) {
            dst[i] = static_cast<int64_t>(static_cast<uint64_t>(dst[i]) << wasted);
        }
    }
    return true;
}

void compute_flac_pcm_md5(std::span<const int32_t> samples, uint8_t bps, uint8_t out16[16]) {
    const size_t bytes_per_sample = (bps + 7u) / 8u;
    std::vector<uint8_t> buf(samples.size() * bytes_per_sample);
    uint8_t* q = buf.data();
    for (int32_t s : samples) {
        const auto u = static_cast<uint32_t>(s);
        for (size_t b = 0; b < bytes_per_sample; ++b) *q++ = static_cast<uint8_t>((u >> (b * 8u)) & 0xFFu);
    }
    md5_128(buf.data(), buf.size(), out16);
}

[[nodiscard]] Result<void> parse_flac_impl(std::string_view input, FlacAudio* out) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    const auto* base = reinterpret_cast<const uint8_t*>(input.data());
    const auto* end = base + input.size();
    if (input.size() < 42u || load_be32(base) != make_fourcc('f', 'L', 'a', 'C'))
        return Error{ErrorCode::InvalidSyntax, 0u, "missing 'fLaC' stream magic"};

    const uint8_t* p = base + 4u;
    FlacAudio audio{};
    audio.md5.assign(16u, 0u);
    bool saw_streaminfo = false, is_last_meta = false;

    while (!is_last_meta) {
        if (static_cast<size_t>(end - p) < 4u)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated FLAC metadata block header"};
        is_last_meta = (p[0] & 0x80u) != 0u;
        const uint8_t mtype = p[0] & 0x7Fu;
        if (mtype == 127u)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid FLAC metadata block type 127"};
        const uint32_t mlen = load_be24(p + 1u);
        p += 4u;
        if (static_cast<size_t>(end - p) < mlen)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated FLAC metadata block payload"};

        if (!saw_streaminfo) {
            if (mtype != 0u || mlen != 34u)
                return Error{ErrorCode::InvalidSyntax, 4u, "FLAC must begin with 34-byte STREAMINFO"};
            audio.min_block_size = load_be16(p);
            audio.max_block_size = load_be16(p + 2u);
            audio.sample_rate = (uint32_t(p[10]) << 12) | (uint32_t(p[11]) << 4) | (uint32_t(p[12]) >> 4);
            audio.channels = static_cast<uint8_t>(((p[12] >> 1) & 7u) + 1u);
            audio.bits_per_sample = static_cast<uint8_t>((((p[12] & 1u) << 4) | (p[13] >> 4)) + 1u);
            audio.total_samples = (uint64_t(p[13] & 0x0Fu) << 32) | load_be32(p + 14u);
            std::memcpy(audio.md5.data(), p + 18u, 16u);
            if (audio.min_block_size < 16u || audio.max_block_size < audio.min_block_size ||
                audio.sample_rate == 0u || audio.bits_per_sample < 4u || audio.bits_per_sample > 32u)
                return Error{ErrorCode::InvalidSyntax, 8u, "invalid FLAC STREAMINFO parameters"};
            saw_streaminfo = true;
        } else if (mtype == 4u && out && mlen >= 8u) {
            auto rd_le32 = [](const uint8_t* q) noexcept -> uint32_t {
                uint32_t v = 0; std::memcpy(&v, q, 4u); return v;
            };
            const uint8_t* vp = p;
            const uint8_t* const vend = p + mlen;
            const uint32_t vlen = rd_le32(vp); vp += 4u;
            if (static_cast<size_t>(vend - vp) >= vlen + 4u) {
                audio.vendor.assign(reinterpret_cast<const char*>(vp), vlen);
                vp += vlen;
                const uint32_t ncom = rd_le32(vp); vp += 4u;
                for (uint32_t ci = 0; ci < ncom && static_cast<size_t>(vend - vp) >= 4u; ++ci) {
                    const uint32_t cl = rd_le32(vp); vp += 4u;
                    if (static_cast<size_t>(vend - vp) < cl) break;
                    audio.comments.emplace_back(reinterpret_cast<const char*>(vp), cl);
                    vp += cl;
                }
            }
        }
        p += mlen;
    }

    constexpr uint64_t MAX_FLAC_PCM_BYTES = 134217728ULL;
    const size_t bytes_per_sample = (audio.bits_per_sample + 7u) / 8u;
    bool has_nonzero_md5 = false;
    for (uint8_t b : audio.md5) if (b != 0u) { has_nonzero_md5 = true; break; }

    std::vector<int32_t> all_pcm;
    if (out && audio.total_samples > 0u) {
        const uint64_t est_bytes = audio.total_samples * uint64_t(audio.channels) * uint64_t(bytes_per_sample);
        if (est_bytes > MAX_FLAC_PCM_BYTES)
            return Error{ErrorCode::InputTooLarge, 18u, "FLAC decoded PCM exceeds 128 MiB limit"};
        all_pcm.reserve(static_cast<size_t>(audio.total_samples) * audio.channels);
    }

    Md5Hasher md5_hasher{};
    std::vector<uint8_t> frame_md5_buf;
    uint64_t total_frame_samples = 0;
    uint64_t total_pcm_bytes = 0;

    std::array<std::vector<int64_t>, 8> ch_buf{};
    for (uint8_t c = 0; c < audio.channels; ++c) ch_buf[c].resize(std::max<uint32_t>(audio.max_block_size, 65536u));

    while (p < end) {
        const uint8_t* const fstart = p;
        if (static_cast<size_t>(end - p) < 6u)
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(p - base), "truncated FLAC frame header"};
        const uint16_t sync_word = load_be16(p);
        if ((sync_word >> 1) != 0x7FFCu)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid FLAC frame sync code"};
        const uint8_t bs_code = (p[2] >> 4) & 0x0Fu;
        const uint8_t sr_code = p[2] & 0x0Fu;
        const uint8_t ch_code = (p[3] >> 4) & 0x0Fu;
        const uint8_t ss_code = (p[3] >> 1) & 0x07u;
        if (bs_code == 0u || sr_code == 15u || ch_code > 10u || ss_code == 3u || ss_code == 7u || (p[3] & 1u) != 0u)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "reserved bits in FLAC frame header"};
        const uint8_t frame_ch = (ch_code <= 7u) ? static_cast<uint8_t>(ch_code + 1u) : 2u;
        if (frame_ch != audio.channels)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "FLAC frame channel count mismatch"};

        const uint8_t* hp = p + 4u;
        uint64_t frame_or_sample_num = 0;
        if (!read_flac_utf8(hp, end, frame_or_sample_num))
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(p - base), "invalid UTF-8 number in FLAC frame"};

        uint32_t block_size = 0;
        if (bs_code == 1u) block_size = 192u;
        else if (bs_code >= 2u && bs_code <= 5u) block_size = 576u << (bs_code - 2u);
        else if (bs_code == 6u) {
            if (hp >= end) return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp - base), "EOF"};
            block_size = static_cast<uint32_t>(*hp++) + 1u;
        } else if (bs_code == 7u) {
            if (static_cast<size_t>(end - hp) < 2u) return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp - base), "EOF"};
            block_size = static_cast<uint32_t>(load_be16(hp)) + 1u;
            hp += 2u;
        } else {
            block_size = 256u << (bs_code - 8u);
        }

        if (sr_code == 12u) {
            if (hp >= end) return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp - base), "EOF"};
            ++hp;
        } else if (sr_code == 13u || sr_code == 14u) {
            if (static_cast<size_t>(end - hp) < 2u) return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp - base), "EOF"};
            hp += 2u;
        }
        if (hp >= end) return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp - base), "missing FLAC header CRC-8"};
        const uint8_t expected_crc8 = *hp++;
        if (crc8_flac(fstart, static_cast<size_t>((hp - 1u) - fstart)) != expected_crc8)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(hp - 1u - base), "FLAC frame header CRC-8 mismatch"};

        for (uint8_t c = 0; c < frame_ch; ++c) {
            if (ch_buf[c].size() < block_size) ch_buf[c].resize(block_size);
        }

        VirtualChunkBitReader<false> br(hp, static_cast<size_t>(end - hp));
        for (uint8_t c = 0; c < frame_ch; ++c) {
            uint32_t sub_bps = audio.bits_per_sample;
            if ((ch_code == 8u && c == 1u) || (ch_code == 9u && c == 0u) || (ch_code == 10u && c == 1u))
                ++sub_bps;
            if (!decode_flac_subframe(br, block_size, sub_bps, ch_buf[c].data()))
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(hp - base), "corrupt FLAC subframe"};
        }

        if (!br.align_to_byte(true))
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(hp - base), "non-zero padding before FLAC CRC-16"};
        const size_t sub_bytes = br.total_bytes_consumed() - (br.bits_available_in_buf() >> 3);
        uint32_t expected_crc16 = 0;
        if (!br.read_bits(16u, expected_crc16))
            return Error{ErrorCode::UnexpectedEof, static_cast<size_t>(hp + sub_bytes - base), "missing FLAC frame CRC-16"};
        const size_t crc_span_len = static_cast<size_t>(hp - fstart) + sub_bytes;
        if (crc16_flac(fstart, crc_span_len) != static_cast<uint16_t>(expected_crc16))
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(fstart - base) + crc_span_len, "FLAC frame CRC-16 mismatch"};

        if (ch_code == 8u) {
            for (uint32_t i = 0; i < block_size; ++i) ch_buf[1][i] = ch_buf[0][i] - ch_buf[1][i];
        } else if (ch_code == 9u) {
            for (uint32_t i = 0; i < block_size; ++i) ch_buf[0][i] = ch_buf[0][i] + ch_buf[1][i];
        } else if (ch_code == 10u) {
            for (uint32_t i = 0; i < block_size; ++i) {
                int32_t l = 0, r = 0;
                decode_mid_side_i64(ch_buf[0][i], ch_buf[1][i], l, r);
                ch_buf[0][i] = l;
                ch_buf[1][i] = r;
            }
        }

        const uint64_t frame_pcm_bytes = uint64_t(block_size) * uint64_t(frame_ch) * uint64_t(bytes_per_sample);
        if (total_pcm_bytes + frame_pcm_bytes > MAX_FLAC_PCM_BYTES)
            return Error{ErrorCode::InputTooLarge, static_cast<size_t>(fstart - base), "FLAC decoded PCM exceeds 128 MiB limit"};
        if (audio.total_samples > 0u && total_frame_samples + block_size > audio.total_samples)
            return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(fstart - base), "FLAC decoded samples exceed STREAMINFO total_samples"};
        total_frame_samples += block_size;
        total_pcm_bytes += frame_pcm_bytes;

        if (has_nonzero_md5) {
            frame_md5_buf.resize(static_cast<size_t>(frame_pcm_bytes));
            uint8_t* q = frame_md5_buf.data();
            for (uint32_t i = 0; i < block_size; ++i) {
                for (uint8_t c = 0; c < frame_ch; ++c) {
                    const auto u = static_cast<uint32_t>(static_cast<int32_t>(ch_buf[c][i]));
                    for (size_t b = 0; b < bytes_per_sample; ++b) *q++ = static_cast<uint8_t>((u >> (b * 8u)) & 0xFFu);
                }
            }
            md5_hasher.update(frame_md5_buf.data(), frame_md5_buf.size());
        }
        if (out) {
            for (uint32_t i = 0; i < block_size; ++i) {
                for (uint8_t c = 0; c < frame_ch; ++c) all_pcm.push_back(static_cast<int32_t>(ch_buf[c][i]));
            }
        }
        p = fstart + crc_span_len + 2u;
    }

    if (has_nonzero_md5) {
        uint8_t actual_md5[16]{};
        md5_hasher.finish(actual_md5);
        if (std::memcmp(actual_md5, audio.md5.data(), 16u) != 0)
            return Error{ErrorCode::InvalidSyntax, 26u, "FLAC STREAMINFO PCM MD5 signature mismatch"};
    }

    if (out) {
        audio.total_samples = total_frame_samples;
        audio.set_samples_i32(all_pcm);
        *out = std::move(audio);
    }
    return {};
}

void write_signed_bits_i64(BitStreamWriter<false>& bw, int64_t v, uint32_t nbits) {
    if (nbits <= 32u) {
        bw.write_bits(static_cast<uint32_t>(static_cast<uint64_t>(v)), nbits);
    } else {
        const auto u = static_cast<uint64_t>(v);
        bw.write_bits(static_cast<uint32_t>((u >> 32) & 1ULL), 1u);
        bw.write_bits(static_cast<uint32_t>(u & 0xFFFFFFFFULL), 32u);
    }
}

void encode_flac_subframe(BitStreamWriter<false>& bw, const int64_t* src, uint32_t n, uint32_t sub_bps) {
    bool all_same = true;
    for (uint32_t i = 1u; i < n; ++i) {
        if (src[i] != src[0]) { all_same = false; break; }
    }
    if (all_same) {
        bw.write_bits(0u, 8u);
        write_signed_bits_i64(bw, src[0], sub_bps);
        return;
    }

    const uint32_t max_ord = std::min<uint32_t>(4u, n - 1u);
    uint32_t best_ord = 0u;
    uint64_t best_l1 = ~uint64_t{0};
    std::vector<int64_t> best_res(n), cand_res(n);
    bool fits_i32 = true;

    for (uint32_t ord = 0u; ord <= max_ord; ++ord) {
        uint64_t l1 = 0;
        bool ord_ok = true;
        for (uint32_t i = ord; i < n; ++i) {
            int64_t pred = 0;
            if (ord == 1u)      pred = src[i - 1u];
            else if (ord == 2u) pred = 2 * src[i - 1u] - src[i - 2u];
            else if (ord == 3u) pred = 3 * src[i - 1u] - 3 * src[i - 2u] + src[i - 3u];
            else if (ord == 4u) pred = 4 * src[i - 1u] - 6 * src[i - 2u] + 4 * src[i - 3u] - src[i - 4u];
            const int64_t r = src[i] - pred;
            if (r < -2147483647LL || r > 2147483647LL) { ord_ok = false; break; }
            const uint32_t zz = encode_rice_zigzag(static_cast<int32_t>(r));
            cand_res[i] = r;
            l1 += zz;
        }
        if (ord_ok && l1 < best_l1) {
            best_l1 = l1;
            best_ord = ord;
            best_res = cand_res;
        }
    }
    if (best_l1 == ~uint64_t{0}) fits_i32 = false;

    if (!fits_i32) {
        bw.write_bits(1u << 1, 8u);
        for (uint32_t i = 0; i < n; ++i) write_signed_bits_i64(bw, src[i], sub_bps);
        return;
    }

    const uint32_t rcnt = n - best_ord;
    const uint64_t mean_zz = (rcnt > 0u) ? (best_l1 / rcnt) : 0ULL;
    uint32_t k = 0u;
    while (k < 29u && (uint64_t{1} << k) < mean_zz) ++k;
    for (uint32_t i = best_ord; i < n; ++i) {
        const uint32_t zz = encode_rice_zigzag(static_cast<int32_t>(best_res[i]));
        while (k < 30u && (zz >> k) > 16384u) ++k;
    }

    bw.write_bits((8u + best_ord) << 1, 8u);
    for (uint32_t i = 0; i < best_ord; ++i) write_signed_bits_i64(bw, src[i], sub_bps);

    const bool use_5bit = (k >= 14u);
    bw.write_bits(use_5bit ? 1u : 0u, 2u);
    bw.write_bits(0u, 4u);
    bw.write_bits(k, use_5bit ? 5u : 4u);
    for (uint32_t i = best_ord; i < n; ++i) {
        const uint32_t u = encode_rice_zigzag(static_cast<int32_t>(best_res[i]));
        const uint32_t q = (k == 0u) ? u : (u >> k);
        for (uint32_t z = 0; z < q; ++z) bw.write_bits(0u, 1u);
        bw.write_bits(1u, 1u);
        if (k > 0u) bw.write_bits(u & ((1u << k) - 1u), k);
    }
}

} // namespace

Result<void> validate_flac_core(std::string_view input) {
    return parse_flac_impl(input, nullptr);
}

Result<void> decode_flac_core(std::string_view input, FlacAudio& out) {
    return parse_flac_impl(input, &out);
}

Result<void> parse_flac_dom_core(Document& doc, std::string_view input) {
    FlacAudio model{};
    if (auto r = parse_flac_impl(input, &model); !r) return r.error();
    return emit_model_into_dom<Format::Flac>(doc, input, model, 32u + model.comments.size() * 2u);
}

void encode_flac_core(flexser::detail::ByteSink& sink, const FlacAudio& audio) {
    const uint8_t ch = std::clamp<uint8_t>(audio.channels ? audio.channels : 1u, 1u, 8u);
    const uint8_t bps = std::clamp<uint8_t>(audio.bits_per_sample ? audio.bits_per_sample : 16u, 4u, 32u);
    const uint32_t sr = audio.sample_rate ? audio.sample_rate : 44100u;
    const auto samples = audio.samples_i32();
    const uint64_t total_frames = samples.size() / ch;
    const uint32_t max_blk = std::clamp<uint32_t>(audio.max_block_size ? audio.max_block_size : 4096u, 16u, 16384u);
    const uint32_t min_blk = std::clamp<uint32_t>(audio.min_block_size ? audio.min_block_size : max_blk, 16u, max_blk);

    uint8_t md5_bytes[16]{};
    compute_flac_pcm_md5(samples.subspan(0, static_cast<size_t>(total_frames) * ch), bps, md5_bytes);

    sink.put_raw("fLaC", 4u);
    const bool has_vc = !audio.vendor.empty() || !audio.comments.empty();
    sink.put_char(static_cast<char>(has_vc ? 0x00u : 0x80u));
    put_be24(sink, 34u);

    uint8_t si[34]{};
    si[0] = uint8_t(min_blk >> 8); si[1] = uint8_t(min_blk);
    si[2] = uint8_t(max_blk >> 8); si[3] = uint8_t(max_blk);
    si[10] = uint8_t((sr >> 12) & 0xFFu);
    si[11] = uint8_t((sr >> 4) & 0xFFu);
    si[12] = uint8_t(((sr & 0x0Fu) << 4) | (((ch - 1u) & 7u) << 1) | (((bps - 1u) >> 4) & 1u));
    si[13] = uint8_t((((bps - 1u) & 0x0Fu) << 4) | ((total_frames >> 32) & 0x0Fu));
    si[14] = uint8_t(total_frames >> 24); si[15] = uint8_t(total_frames >> 16);
    si[16] = uint8_t(total_frames >> 8);  si[17] = uint8_t(total_frames);
    std::memcpy(si + 18u, md5_bytes, 16u);
    sink.put_raw(reinterpret_cast<const char*>(si), 34u);

    if (has_vc) {
        std::string vcb;
        auto put_le32 = [&](uint32_t v) {
            const char b[4] = {char(v), char(v >> 8), char(v >> 16), char(v >> 24)};
            vcb.append(b, 4u);
        };
        put_le32(static_cast<uint32_t>(audio.vendor.size()));
        vcb.append(audio.vendor);
        put_le32(static_cast<uint32_t>(audio.comments.size()));
        for (const auto& cm : audio.comments) { put_le32(static_cast<uint32_t>(cm.size())); vcb.append(cm); }
        sink.put_char('\x84');
        put_be24(sink, static_cast<uint32_t>(vcb.size()));
        sink.put_sv(vcb);
    }

    std::array<std::vector<int64_t>, 8> ch_data{};
    std::string hbuf, fbuf;
    uint64_t sample_off = 0;
    while (sample_off < total_frames) {
        const auto blk = static_cast<uint32_t>(std::min<uint64_t>(max_blk, total_frames - sample_off));
        for (uint8_t c = 0; c < ch; ++c) {
            ch_data[c].resize(blk);
            for (uint32_t i = 0; i < blk; ++i)
                ch_data[c][i] = samples[(static_cast<size_t>(sample_off) + i) * ch + c];
        }
        uint8_t ch_assign = static_cast<uint8_t>(ch - 1u);
        if (ch == 2u) {
            uint64_t ind_e = 0, ms_e = 0;
            for (uint32_t i = 1u; i < blk; ++i) {
                ind_e += static_cast<uint64_t>(std::abs(ch_data[0][i] - ch_data[0][i - 1u]) +
                                               std::abs(ch_data[1][i] - ch_data[1][i - 1u]));
                int64_t m0, s0, m1, s1;
                encode_mid_side_i64(int32_t(ch_data[0][i - 1u]), int32_t(ch_data[1][i - 1u]), m0, s0);
                encode_mid_side_i64(int32_t(ch_data[0][i]),      int32_t(ch_data[1][i]),      m1, s1);
                ms_e += static_cast<uint64_t>(std::abs(m1 - m0) + std::abs(s1 - s0));
            }
            if (ms_e < ind_e) {
                ch_assign = 10u;
                for (uint32_t i = 0; i < blk; ++i)
                    encode_mid_side_i64(int32_t(ch_data[0][i]), int32_t(ch_data[1][i]), ch_data[0][i], ch_data[1][i]);
            }
        }

        hbuf.clear();
        flexser::detail::ByteSink fs(hbuf, 32u);
        fs.put_2chars('\xFF', '\xF9');
        fs.put_char('\x70');
        fs.put_char(static_cast<char>((ch_assign << 4) | 0x00u));
        write_flac_utf8(fs, sample_off);
        put_be16(fs, static_cast<uint16_t>(blk - 1u));
        fs.finish_into_target();
        const uint8_t hcrc8 = crc8_flac(reinterpret_cast<const uint8_t*>(hbuf.data()), hbuf.size());

        fbuf.clear();
        flexser::detail::ByteSink fs2(fbuf, hbuf.size() + blk * ch * 2u + 16u);
        fs2.put_sv(hbuf);
        fs2.put_char(static_cast<char>(hcrc8));
        BitStreamWriter<false> bw(fs2);
        for (uint8_t c = 0; c < ch; ++c) {
            const uint32_t sbps = (ch_assign == 10u && c == 1u) ? (bps + 1u) : bps;
            encode_flac_subframe(bw, ch_data[c].data(), blk, sbps);
        }
        bw.flush_zero_padded();
        fs2.finish_into_target();

        const uint16_t fcrc16 = crc16_flac(reinterpret_cast<const uint8_t*>(fbuf.data()), fbuf.size());
        sink.put_sv(fbuf);
        put_be16(sink, fcrc16);
        sample_off += blk;
    }
}

void write_flac_dom_core(flexser::detail::ByteSink& sink, const Document& doc) {
    if (auto m = serde::from_document<FlacAudio>(doc)) encode_flac_core(sink, *m);
}

} // namespace flexser::core::binary
