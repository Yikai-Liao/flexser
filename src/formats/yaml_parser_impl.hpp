// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml_parser.hpp — Native Zero-Dependency YAML 1.2.2 Core Schema Engine
// ----------------------------------------------------------------------------
// Two-stage zero-dependency YAML 1.2.2 architecture over `TapeBuilder`:
//   1. `YamlFastTapeEngine`: 64B Highway SIMD newline + single-OR hazard scanner,
//      16B SIMD colon splitter, stack-inline 4-slot 64-bit key dedup (0 hash
//      probes & 0 heap allocs on `<=4`-field maps; lazy TLS hash promotion on
//      wide maps), and pre-reserved unchecked `TapeNode* __restrict` emission.
//   2. `YamlGraphEngine`: Complete YAML 1.2.2 Core Schema recursive Block+Flow
//      graph engine supporting `%YAML`/`%TAG`, `|`/`>` block scalars, multiline
//      folded scalars, Core Schema tags, `&anchor`/`*alias` cycle guards, and
//      `<<` merge precedence.
// ============================================================================

#include <flexser/core/document.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include "../core/simd_hwy_internal.hpp"
#include <flexser/core/small_stack.hpp>
#include <flexser/core/staging.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace flexser::yaml::detail {

[[nodiscard]] constexpr bool yaml_ws(char c) noexcept {
    return c == ' ' || c == '\t';
}

[[nodiscard]] constexpr bool yaml_forbidden_ctrl(uint8_t b) noexcept {
    return (b < 0x20u && b != '\t' && b != '\n' && b != '\r') || b == 0x7Fu;
}

[[nodiscard]] constexpr bool true_scalar(std::string_view s) noexcept {
    return s == "true" || s == "True" || s == "TRUE";
}

[[nodiscard]] inline NodeKind core_number_kind(std::string_view s) noexcept {
    auto u = s;
    if (s.front() == '-' || s.front() == '+') u.remove_prefix(1u);
    size_t i = 0;
    auto dec = [&]() noexcept {
        const size_t st = i;
        while (i < u.size() && static_cast<uint8_t>(u[i] - '0') <= 9u) ++i;
        return i != st;
    };
    bool mant = dec();
    if (mant && i == u.size()) return NodeKind::Int;
    if (s.size() > 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'o')) {
        const int base = (s[1] == 'x') ? 16 : 8;
        for (char c : s.substr(2u)) {
            const int d = escape::hex_nibble(c);
            if (d < 0 || d >= base) return NodeKind::String;
        }
        return NodeKind::Int;
    }
    if (i < u.size() && u[i] == '.') {
        if (i == 0 && u.size() == 4u &&
            (u == ".inf" || u == ".Inf" || u == ".INF" || s == ".nan" || s == ".NaN" || s == ".NAN")) {
            return NodeKind::Float;
        }
        ++i;
        mant = dec() || mant;
    }
    if (mant && i < u.size() && (u[i] == 'e' || u[i] == 'E')) {
        ++i;
        if (i < u.size() && (u[i] == '+' || u[i] == '-')) ++i;
        mant = dec();
    }
    return (mant && i == u.size()) ? NodeKind::Float : NodeKind::String;
}

inline constexpr std::array<uint8_t, 256> kScalarStartClass = []() consteval {
    // 0 = guaranteed String, 1 = '1'..'9' fast decimal, 2 = keyword / signed / zero / dot
    std::array<uint8_t, 256> t{};
    for (int d = '1'; d <= '9'; ++d) t[static_cast<uint8_t>(d)] = 1u;
    for (char c : {'0', '~', 'n', 'N', 't', 'T', 'f', 'F', '+', '-', '.'}) {
        t[static_cast<uint8_t>(c)] = 2u;
    }
    return t;
}();

[[nodiscard]] FLEXSER_AINLINE NodeKind core_kind_slow(std::string_view s) noexcept {
    const char c0 = s.front();
    if (c0 == 'n' || c0 == 'N') {
        if (s.size() != 4u) return NodeKind::String;
        const uint32_t w = flexser::detail::load_u32_le(s.data());
        return (w == flexser::detail::load_u32_le("null") ||
                w == flexser::detail::load_u32_le("Null") ||
                w == flexser::detail::load_u32_le("NULL")) ? NodeKind::Null : NodeKind::String;
    }
    if (c0 == 't' || c0 == 'T') {
        if (s.size() != 4u) return NodeKind::String;
        const uint32_t w = flexser::detail::load_u32_le(s.data());
        return (w == flexser::detail::load_u32_le("true") ||
                w == flexser::detail::load_u32_le("True") ||
                w == flexser::detail::load_u32_le("TRUE")) ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == 'f' || c0 == 'F') {
        if (s.size() != 5u) return NodeKind::String;
        return (s == "false" || s == "False" || s == "FALSE") ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == '~') return s.size() == 1u ? NodeKind::Null : NodeKind::String;
    return core_number_kind(s);
}

[[nodiscard]] FLEXSER_AINLINE NodeKind core_kind(std::string_view s) noexcept {
    if (s.empty()) return NodeKind::Null;
    const uint8_t cls = kScalarStartClass[static_cast<uint8_t>(s.front())];
    if (cls == 0u) [[likely]] return NodeKind::String;
    if (cls == 1u) {
        size_t i = 1u;
        while (i < s.size() && static_cast<uint8_t>(s[i] - '0') <= 9u) ++i;
        return (i == s.size()) ? NodeKind::Int : core_number_kind(s);
    }
    return core_kind_slow(s);
}

[[nodiscard]] inline bool decode_yaml_dq_escape(
    std::string_view s, size_t& i, std::string& out, bool& escaped_newline) {
    escaped_newline = false;
    if (i >= s.size()) return false;
    const char c = s[i++];
    if (c == '\n' || c == '\r') {
        if (c == '\r' && i < s.size() && s[i] == '\n') ++i;
        while (i < s.size() && yaml_ws(s[i])) ++i;
        escaped_newline = true;
        return true;
    }
    switch (c) {
        case '0':  out.push_back('\0'); return true;
        case 'a':  out.push_back('\x07'); return true;
        case 'b':  out.push_back('\b'); return true;
        case 't': case '\t': out.push_back('\t'); return true;
        case 'n':  out.push_back('\n'); return true;
        case 'v':  out.push_back('\x0B'); return true;
        case 'f':  out.push_back('\f'); return true;
        case 'r':  out.push_back('\r'); return true;
        case 'e':  out.push_back('\x1B'); return true;
        case ' ':  out.push_back(' '); return true;
        case '"':  out.push_back('"'); return true;
        case '/':  out.push_back('/'); return true;
        case '\\': out.push_back('\\'); return true;
        case 'N':  out.append("\xC2\x85", 2); return true;
        case '_':  out.append("\xC2\xA0", 2); return true;
        case 'L':  out.append("\xE2\x80\xA8", 3); return true;
        case 'P':  out.append("\xE2\x80\xA9", 3); return true;
        case 'x': {
            uint32_t cp = 0;
            if (i + 2u > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, 2u, cp)) return false;
            i += 2u;
            if (cp <= 0x7Fu) { out.push_back(static_cast<char>(cp)); return true; }
            char u8[4]; char* ep = u8;
            if (!escape::append_u32_utf8_checked(ep, cp)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        case 'u': {
            char u8[4]; char* ep = u8;
            if (!escape::detail::decode_u16_escape(s.data(), s.size(), i, ep)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        case 'U': {
            uint32_t cp = 0;
            if (i + 8u > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, 8u, cp)) return false;
            i += 8u;
            char u8[4]; char* ep = u8;
            if (!escape::append_u32_utf8_checked(ep, cp)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        default: return false;
    }
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] constexpr bool is_yaml_clean_fast_byte(char ch) noexcept {
    const auto b = static_cast<uint8_t>(ch);
    if (b == uint8_t('\n') || b == uint8_t(' ')) return true;
    if ((b >= uint8_t('A') && b <= uint8_t('Z')) ||
        (b >= uint8_t('a') && b <= uint8_t('z')) ||
        (b >= uint8_t('0') && b <= uint8_t('9'))) return true;
    return ch == '$' || ch == '(' || ch == ')' || ch == '+' || ch == '-' ||
           ch == '.' || ch == '/' || ch == ':' || ch == ';' || ch == '<' ||
           ch == '=' || ch == '_' || ch == '~';
}

struct YamlBlockScan64 {
    uint64_t lf = 0;
    uint64_t colon = 0;
    uint64_t sp = 0;
    bool clean_block = false;
    bool has_graph_or_block = false;
    bool has_non_ascii = false;
    bool has_bad_ctrl = false;
};

[[nodiscard]] HWY_ATTR FLEXSER_AINLINE YamlBlockScan64 scan_yaml_block64(
    const char* first, size_t valid_len) noexcept {
    YamlBlockScan64 res{};
    alignas(64) uint8_t tail[64];
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(first);
    if (valid_len < 64u) {
        std::memset(tail, ' ', 64u);
        if (valid_len > 0) std::memcpy(tail, first, valid_len);
        ptr = tail;
    }
#if HWY_TARGET == HWY_SCALAR
    res.clean_block = true;
    for (size_t i = 0; i < valid_len; ++i) {
        const uint8_t b = ptr[i];
        const uint64_t bit = uint64_t{1} << i;
        if (b == '\n') res.lf |= bit;
        else if (b == ':') res.colon |= bit;
        else if (b == ' ') res.sp |= bit;
        if (!is_yaml_clean_fast_byte(static_cast<char>(b))) res.clean_block = false;
        if (b == '&' || b == '*' || b == '%' || b == '|' || b == '>' || b == '!' || b == '?')
            res.has_graph_or_block = true;
        if (b >= 0x80u) res.has_non_ascii = true;
        if (yaml_forbidden_ctrl(b)) res.has_bad_ctrl = true;
    }
#else
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);

    alignas(16) static constexpr auto kCleanLo = []() consteval {
        std::array<uint8_t, 16> tab{};
        for (unsigned lo = 0; lo < 16u; ++lo) {
            for (unsigned hi = 0; hi < 8u; ++hi) {
                if (is_yaml_clean_fast_byte(static_cast<char>((hi << 4) | lo))) {
                    tab[lo] |= static_cast<uint8_t>(1u << hi);
                }
            }
        }
        return tab;
    }();
    const auto cl_lo = hn::LoadDup128(d, kCleanLo.data());
    const auto cl_hi = hn::Dup128VecFromValues(d, 1,2,4,8,16,32,64,128, 0,0,0,0,0,0,0,0);
    const auto v_0f  = hn::Set(d, 0x0Fu);
    const auto v_z   = hn::Zero(d);
    const auto v_lf  = hn::Set(d, uint8_t('\n'));
    const auto v_col = hn::Set(d, uint8_t(':'));
    
    if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16) {
        const auto v0 = hn::LoadU(d, ptr + 0);
        const auto v1 = hn::LoadU(d, ptr + 16);
        const auto v2 = hn::LoadU(d, ptr + 32);
        const auto v3 = hn::LoadU(d, ptr + 48);

        res.lf = simd::mask_bits_4x16(d, hn::Eq(v0, v_lf), hn::Eq(v1, v_lf), hn::Eq(v2, v_lf), hn::Eq(v3, v_lf));

        auto dirty_mask = [&](auto v) __attribute__((always_inline)) {
            const auto ok = hn::And(hn::TableLookupBytes(cl_lo, hn::And(v, v_0f)),
                                    hn::TableLookupBytes(cl_hi, hn::ShiftRight<4>(v)));
            return hn::Eq(ok, v_z);
        };
        const auto d_any = hn::Or(hn::Or(dirty_mask(v0), dirty_mask(v1)),
                                  hn::Or(dirty_mask(v2), dirty_mask(v3)));
        if (hn::AllFalse(d, d_any)) [[likely]] {
            res.clean_block = true;
            res.colon = simd::mask_bits_4x16(d, hn::Eq(v0, v_col), hn::Eq(v1, v_col), hn::Eq(v2, v_col), hn::Eq(v3, v_col));
        } else {
            alignas(16) static constexpr std::array<uint8_t, 16> kGraphTbl = {
                0xFF, '!', 0xFF, 0xFF, 0xFF, '%', '&', 0xFF,
                0xFF, 0xFF, '*', 0xFF, '|', 0xFF, '>', '?'
            };
            const auto tbl = hn::LoadDup128(d, kGraphTbl.data());
            const auto v_20 = hn::Set(d, 0x20u);
            const auto v_09 = hn::Set(d, uint8_t('\t'));
            const auto v_0d = hn::Set(d, uint8_t('\r'));
            const auto v_7f = hn::Set(d, 0x7Fu);
            const auto v_80 = hn::Set(d, 0x80u);
            auto any_bytes = hn::Or(hn::Or(v0, v1), hn::Or(v2, v3));
            auto gmask = [&](auto v) __attribute__((always_inline)) {
                return hn::Eq(v, hn::TableLookupBytes(tbl, hn::And(v, v_0f)));
            };
            auto bmask = [&](auto v) __attribute__((always_inline)) {
                const auto ws = hn::Or(hn::Eq(v, v_lf), hn::Or(hn::Eq(v, v_09), hn::Eq(v, v_0d)));
                return hn::Or(hn::Eq(v, v_7f), hn::AndNot(ws, hn::Lt(v, v_20)));
            };
            if (!hn::AllFalse(d, hn::Or(hn::Or(gmask(v0), gmask(v1)), hn::Or(gmask(v2), gmask(v3)))))
                res.has_graph_or_block = true;
            if (!hn::AllFalse(d, hn::Or(hn::Or(bmask(v0), bmask(v1)), hn::Or(bmask(v2), bmask(v3)))))
                res.has_bad_ctrl = true;
            if (!hn::AllTrue(d, hn::Lt(any_bytes, v_80)))
                res.has_non_ascii = true;
        }
    } else {
        alignas(16) static constexpr std::array<uint8_t, 16> kGraphTbl = {
            0xFF, '!', 0xFF, 0xFF, 0xFF, '%', '&', 0xFF,
            0xFF, 0xFF, '*', 0xFF, '|', 0xFF, '>', '?'
        };
        const auto tbl = hn::LoadDup128(d, kGraphTbl.data());
        const auto v_20 = hn::Set(d, 0x20u);
        const auto v_09 = hn::Set(d, uint8_t('\t'));
        const auto v_0d = hn::Set(d, uint8_t('\r'));
        const auto v_7f = hn::Set(d, 0x7Fu);
        const auto v_80 = hn::Set(d, 0x80u);

        auto any_dirty = hn::MaskFalse(d);
        for (size_t off = 0; off < 64u; off += N) {
            const auto v = hn::LoadU(d, ptr + off);
            res.lf |= simd::mask_bits_u64(d, hn::Eq(v, v_lf)) << off;
            res.colon |= simd::mask_bits_u64(d, hn::Eq(v, v_col)) << off;
                        const auto ok = hn::And(hn::TableLookupBytes(cl_lo, hn::And(v, v_0f)),
                                    hn::TableLookupBytes(cl_hi, hn::ShiftRight<4>(v)));
            any_dirty = hn::Or(any_dirty, hn::Eq(ok, v_z));
        }
        if (hn::AllFalse(d, any_dirty)) [[likely]] {
            res.clean_block = true;
        } else {
            auto any_bytes = hn::Zero(d);
            auto any_graph = hn::MaskFalse(d);
            auto any_bad = hn::MaskFalse(d);
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, ptr + off);
                any_bytes = hn::Or(any_bytes, v);
                any_graph = hn::Or(any_graph, hn::Eq(v, hn::TableLookupBytes(tbl, hn::And(v, v_0f))));
                const auto ws = hn::Or(hn::Eq(v, v_lf), hn::Or(hn::Eq(v, v_09), hn::Eq(v, v_0d)));
                any_bad = hn::Or(any_bad, hn::Or(hn::Eq(v, v_7f), hn::AndNot(ws, hn::Lt(v, v_20))));
            }
            if (!hn::AllFalse(d, any_graph)) res.has_graph_or_block = true;
            if (!hn::AllFalse(d, any_bad)) res.has_bad_ctrl = true;
            if (!hn::AllTrue(d, hn::Lt(any_bytes, v_80))) res.has_non_ascii = true;
        }
    }
    if (valid_len < 64u) {
        const uint64_t m = (valid_len == 0u) ? 0ULL : ((uint64_t{1} << valid_len) - 1u);
        res.lf &= m;
        res.colon &= m;
    }
#endif
    return res;
}

HWY_AFTER_NAMESPACE();

// ============================================================================
// 1. `YamlFastTapeEngine`: Algebraic 64B Bitmask + Unchecked `TapeNode*` Engine
// ============================================================================

enum class FastStatus : uint8_t { Ok = 0, FallbackToFull = 1, HardError = 2 };

class YamlFastTapeEngine {
public:
    struct KeyScratch {
        core::FastKeyDedupTable table;
        void trim_if_huge() noexcept { table.release_if_huge(262144u); }
    };

    static KeyScratch& tls_scratch() noexcept {
        thread_local KeyScratch ks;
        return ks;
    }

    YamlFastTapeEngine(std::string_view input, TapeBuilder& tb, KeyScratch& ks,
                       bool& out_non_ascii, Error& out_err) noexcept
        : input_(input), base_(input.data()), buf_end_(input.data() + input.size()),
          tb_(tb), ks_(ks),
          saw_non_ascii_(out_non_ascii), err_(out_err) {}

    [[nodiscard]] HWY_ATTR FLEXSER_AINLINE FastStatus run() {
        out_ = tb_.reserve_raw_batch((input_.size() / 4u) + 16u);
        tape_base_ = tb_.nodes().data();

        size_t line_start = 0;
        const size_t total = input_.size();
        bool prev_clean = true;
        uint64_t prev_colon = 0;
        for (size_t blk_off = 0; blk_off < total; blk_off += 64u) {
            const size_t valid = std::min<size_t>(64u, total - blk_off);
            const auto scan = scan_yaml_block64(base_ + blk_off, valid);
            if (!scan.clean_block) [[unlikely]] {
                if (scan.has_bad_ctrl) {
                    err_ = Error{ErrorCode::InvalidSyntax, blk_off, "forbidden control character in YAML"};
                    return FastStatus::HardError;
                }
                if (scan.has_non_ascii) saw_non_ascii_ = true;
                if (scan.has_graph_or_block) return FastStatus::FallbackToFull;
            }

            uint64_t lines = scan.lf;
            if (scan.clean_block && prev_clean) [[likely]] {
                TapeNode* __restrict out_reg = out_;
                while (lines != 0) {
                    const size_t rel_e = static_cast<size_t>(std::countr_zero(lines));
                    const size_t nl = blk_off + rel_e;
                    FastStatus st;
                    if (line_start >= blk_off) [[likely]] {
                        st = process_clean_inblock_line(out_reg, blk_off + (line_start - blk_off), nl - line_start, scan.colon >> (line_start - blk_off));
                    } else if (nl - line_start <= 64u) [[likely]] {
                        const size_t prev_rem = blk_off - line_start;
                        const uint64_t col_st = (prev_colon >> (64u - prev_rem)) | (scan.colon << prev_rem);
                        st = process_clean_inblock_line(out_reg, line_start, nl - line_start, col_st);
                    } else {
                        out_ = out_reg;
                        st = process_line(base_ + line_start, base_ + nl);
                        out_reg = out_;
                    }
                    if (st != FastStatus::Ok) [[unlikely]] { out_ = out_reg; return st; }
                    line_start = nl + 1u;
                    lines &= lines - 1ULL;
                }
                out_ = out_reg;
            } else {
                while (lines != 0) {
                    const size_t nl = blk_off + static_cast<size_t>(std::countr_zero(lines));
                    const FastStatus st = process_line(base_ + line_start, base_ + nl);
                    if (st != FastStatus::Ok) [[unlikely]] return st;
                    line_start = nl + 1u;
                    lines &= lines - 1ULL;
                }
            }
            prev_clean = scan.clean_block;
            prev_colon = scan.colon;
        }
        if (line_start < total) {
            const FastStatus st = process_line(base_ + line_start, buf_end_);
            if (st != FastStatus::Ok) return st;
        }

        if (!root_started_) {
            emit_raw_leaf(NodeKind::Null, 0u, 0u, 0u, false, 0u, 0u, false, false);
        } else {
            close_down_to(-1);
        }
        tb_.commit_raw_batch(out_);
        tb_.finish();
        return FastStatus::Ok;
    }

private:
    struct alignas(64) Frame {
        uint32_t tape_idx;
        uint32_t scope_id;
        int16_t indent;
        uint8_t is_seq;
        uint8_t inline_cnt; // 0..4 inline `uint64_t` keys; 5 = promoted to `ks_.table`
        bool has_pending_key;
        bool pending_key_arena;
        uint32_t pending_key_off;
        uint32_t pending_key_len;
        uint64_t inline_kw[4];
    };

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_node_idx() const noexcept {
        return static_cast<uint32_t>(out_ - tape_base_);
    }

    FLEXSER_AINLINE void emit_fast64_leaf(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, uint32_t voff, uint32_t vlen, bool btrue) noexcept {
        *out_p++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, klen, voff, vlen, btrue, false, false);
    }


    FLEXSER_AINLINE void emit_raw_leaf_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base_);
        uint32_t kp = klen, vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb_.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out_p++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, kp, voff, vp, btrue, karena, varena);
    }

    FLEXSER_AINLINE void emit_raw_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        emit_raw_leaf_to(out_, kind, parent_idx, koff, klen, karena, voff, vlen, varena, btrue);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_raw_container_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base_);
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb_.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out_p++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, karena);
        return idx;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_raw_container(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena) {
        return emit_raw_container_to(out_, kind, parent_idx, koff, klen, karena);
    }

    FLEXSER_AINLINE void flush_pending_null_to(TapeNode*& __restrict out_p, Frame& f) {
        f.has_pending_key = false;
        emit_raw_leaf_to(out_p, NodeKind::Null, f.tape_idx, f.pending_key_off, f.pending_key_len,
                         f.pending_key_arena, f.pending_key_off, 0u, false, false);
    }

    [[nodiscard]] FLEXSER_AINLINE FastStatus close_frames_above_to(
        TapeNode*& __restrict out_p, int target_indent, bool for_seq_dash) {
        while (!stack_.empty()) {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (target_indent > top.indent || (for_seq_dash && target_indent == top.indent)) {
                    return FastStatus::Ok;
                }
                flush_pending_null_to(out_p, top);
            }
            if (top.indent > target_indent) {
                tape_base_[top.tape_idx].val_or_end = static_cast<uint32_t>(out_p - tape_base_);
                (void)stack_.pop();
                continue;
            }
            if (top.indent == target_indent) {
                if (top.is_seq && !for_seq_dash) {
                    tape_base_[top.tape_idx].val_or_end = static_cast<uint32_t>(out_p - tape_base_);
                    (void)stack_.pop();
                    continue;
                }
                return FastStatus::Ok;
            }
            return FastStatus::FallbackToFull;
        }
        return FastStatus::Ok;
    }

    [[nodiscard]] FLEXSER_AINLINE FastStatus close_frames_above(int target_indent, bool for_seq_dash) {
        return close_frames_above_to(out_, target_indent, for_seq_dash);
    }

    void close_down_to(int min_indent) {
        while (!stack_.empty() && stack_.back().indent > min_indent) {
            Frame& top = stack_.back();
            if (top.has_pending_key) flush_pending_null_to(out_, top);
            tape_base_[top.tape_idx].val_or_end = cur_node_idx();
            (void)stack_.pop();
        }
    }

    [[nodiscard]] FLEXSER_AINLINE FastStatus open_frame_to(
        TapeNode*& __restrict out_p, bool is_seq, int indent, size_t off) {
        uint32_t parent_idx = 0u;
        uint32_t koff = 0u, klen = 0u;
        bool karena = false;
        if (!stack_.empty()) {
            Frame& top = stack_.back();
            parent_idx = top.tape_idx;
            if (top.has_pending_key) {
                koff = top.pending_key_off;
                klen = top.pending_key_len;
                karena = top.pending_key_arena;
                top.has_pending_key = false;
            }
        }
        Frame* dst = stack_.push_uninit_checked(512u);
        if (!dst) [[unlikely]] {
            err_ = Error{ErrorCode::DepthLimitExceeded, off, "YAML nesting depth exceeded"};
            return FastStatus::HardError;
        }
        const uint32_t cidx = emit_raw_container_to(
            out_p, is_seq ? NodeKind::Array : NodeKind::Object, parent_idx, koff, klen, karena);
        root_started_ = true;
        dst->tape_idx = cidx;
        dst->scope_id = ++next_scope_id_;
        dst->indent = static_cast<int16_t>(indent);
        dst->is_seq = is_seq ? 1u : 0u;
        dst->inline_cnt = 0u;
        dst->has_pending_key = false;
        dst->pending_key_arena = false;
        dst->pending_key_off = 0u;
        dst->pending_key_len = 0u;
        return FastStatus::Ok;
    }

    [[nodiscard]] FLEXSER_AINLINE FastStatus open_frame(bool is_seq, int indent, size_t off) {
        return open_frame_to(out_, is_seq, indent, off);
    }

    // Returns `Ok`, `HardError` (confirmed exact duplicate `<= 8B` key), or `FallbackToFull` (`>8B` collision).
    [[nodiscard]] FLEXSER_AINLINE FastStatus register_unique_key(
        Frame& f, const char* key_src_ptr, std::string_view k, bool from_source_buf = false) {
        if (f.inline_cnt == 5u) {
            const char* end_guard = from_source_buf ? buf_end_
                : ((k.data() >= base_ && k.data() <= buf_end_) ? buf_end_ : (k.data() + k.size()));
            if (!ks_.table.insert_unique(f.scope_id, k.data(), k.size(), end_guard)) [[unlikely]] {
                if (k.size() <= 8u) {
                    err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key_src_ptr - base_),
                                 "duplicate YAML mapping key"};
                    return FastStatus::HardError;
                }
                return FastStatus::FallbackToFull;
            }
            return FastStatus::Ok;
        }
        if (f.inline_cnt < 4u && k.size() <= 7u) [[likely]] {
            const char* end_guard = from_source_buf ? buf_end_
                : ((k.data() >= base_ && k.data() <= buf_end_) ? buf_end_ : (k.data() + k.size()));
            const uint64_t raw = (static_cast<size_t>(end_guard - k.data()) >= 8u)
                ? (flexser::detail::load_u64_le(k.data()) & ((uint64_t{1} << (k.size() * 8u)) - 1ULL))
                : flexser::detail::pack_first8(k.data(), k.size());
            const uint64_t kw = (raw << 8) | static_cast<uint64_t>(k.size());
            for (uint8_t i = 0; i < f.inline_cnt; ++i) {
                if (f.inline_kw[i] == kw) [[unlikely]] {
                    err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key_src_ptr - base_),
                                 "duplicate YAML mapping key"};
                    return FastStatus::HardError;
                }
            }
            f.inline_kw[f.inline_cnt++] = kw;
            return FastStatus::Ok;
        }
        return register_unique_key_hashed(f, key_src_ptr, k);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD FastStatus register_unique_key_hashed(
        Frame& f, const char* key_src_ptr, std::string_view k) {
        if (!keys_initialized_) {
            keys_initialized_ = true;
            ks_.table.reset(std::max<size_t>(256u, std::bit_ceil((input_.size() / 12u) + 64u)));
        }
        if (f.inline_cnt < 5u) {
            for (uint8_t i = 0; i < f.inline_cnt; ++i) {
                const uint64_t kw = f.inline_kw[i];
                const size_t ilen = static_cast<size_t>(kw & 0xFFu);
                char kbuf[8];
                const uint64_t raw = kw >> 8;
                std::memcpy(kbuf, &raw, 8u);
                (void)ks_.table.insert_unique(f.scope_id, kbuf, ilen, kbuf + 8u);
            }
            f.inline_cnt = 5u;
        }
        const char* end_guard = (k.data() >= base_ && k.data() <= buf_end_) ? buf_end_ : (k.data() + k.size());
        if (!ks_.table.insert_unique(f.scope_id, k.data(), k.size(), end_guard)) [[unlikely]] {
            if (k.size() <= 8u) {
                err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key_src_ptr - base_),
                             "duplicate YAML mapping key"};
                return FastStatus::HardError;
            }
            return FastStatus::FallbackToFull;
        }
        return FastStatus::Ok;
    }

    // Zero-hazard clean-line fast path using pre-extracted `col_line` bitmask!
    [[nodiscard]] HWY_ATTR FLEXSER_AINLINE FastStatus process_clean_inblock_line(
        TapeNode*& __restrict out_p, size_t line_start, size_t L, uint64_t col_line) {
        if (L == 0u) return FastStatus::Ok;
        const char* const lp = base_ + line_start;
        const char* const end = lp + L;

        size_t ind = 0u;
        bool is_seq_dash = false;
        size_t cur_rel = 0u;

        if (*lp != ' ') {
            if (doc_ended_) [[unlikely]] return FastStatus::FallbackToFull;
            if (L >= 3u && (lp[0] == '-' || lp[0] == '.') && lp[1] == lp[0]) [[unlikely]] {
                out_ = out_p; const auto r = process_line(lp, end); out_p = out_; return r;
            }
            is_seq_dash = (*lp == '-') && (L == 1u || lp[1] == ' ');
        } else {
            const uint32_t lead4 = (L >= 4u) ? flexser::detail::load_u32_le(lp) : 0u;
            if (lead4 == 0x20202020u && L > 4u && lp[4] != ' ') [[likely]] {
                if (doc_ended_) [[unlikely]] return FastStatus::FallbackToFull;
                ind = 4u;
                cur_rel = 4u;
                is_seq_dash = (lp[4] == '-') && (L == 5u || lp[5] == ' ');
            } else if (lead4 == flexser::detail::load_u32_le("  - ") && L > 4u) [[likely]] {
                if (doc_ended_) [[unlikely]] return FastStatus::FallbackToFull;
                ind = 2u;
                is_seq_dash = true;
                cur_rel = 4u;
                if (lp[4] == ' ') [[unlikely]] { do { ++cur_rel; } while (cur_rel < L && lp[cur_rel] == ' '); }
            } else {
                do { ++ind; } while (ind < L && lp[ind] == ' ');
                if (ind == L) return FastStatus::Ok;
                if (doc_ended_) [[unlikely]] return FastStatus::FallbackToFull;
                is_seq_dash = (lp[ind] == '-') && (ind + 1u == L || lp[ind + 1u] == ' ');
                cur_rel = ind;
            }
        }

        const int indent = static_cast<int>(ind);
        if (root_started_) [[likely]] {
            const Frame& top0 = stack_.back();
            if (!(!is_seq_dash && top0.indent == indent && !top0.is_seq && !top0.has_pending_key)) {
                const FastStatus cst = close_frames_above_to(out_p, indent, is_seq_dash);
                if (cst != FastStatus::Ok) [[unlikely]] return cst;
                if (stack_.empty()) [[unlikely]] return FastStatus::FallbackToFull;
            }
        }

        if (is_seq_dash) {
            if (!root_started_) {
                const FastStatus ost = open_frame_to(out_p, true, indent, line_start + ind);
                if (ost != FastStatus::Ok) return ost;
            } else {
                Frame& top = stack_.back();
                if (top.has_pending_key) {
                    if (indent < top.indent) return FastStatus::FallbackToFull;
                    const FastStatus ost = open_frame_to(out_p, true, indent, line_start + ind);
                    if (ost != FastStatus::Ok) return ost;
                } else if (!top.is_seq || top.indent != indent) [[unlikely]] {
                    return FastStatus::FallbackToFull;
                }
            }
            if (cur_rel <= ind) {
                cur_rel = ind + 1u;
                while (cur_rel < L && lp[cur_rel] == ' ') ++cur_rel;
            }
            if (cur_rel == L) [[unlikely]] return FastStatus::FallbackToFull;
            if (lp[cur_rel] == '-' && (cur_rel + 1u == L || lp[cur_rel + 1u] == ' ')) [[unlikely]] {
                return FastStatus::FallbackToFull;
            }
        }

        const uint64_t lmask = (L == 64u) ? ~uint64_t{0} : ((uint64_t{1} << L) - 1ULL);
        const uint64_t cols = col_line & lmask & ~((uint64_t{1} << cur_rel) - 1ULL);
        if (!std::has_single_bit(cols)) [[unlikely]] {
            if (is_seq_dash && cols == 0ULL) {
                size_t ve = L;
                while (ve > cur_rel && lp[ve - 1u] == ' ') --ve;
                const uint32_t voff = static_cast<uint32_t>(line_start + cur_rel);
                const uint32_t vlen = static_cast<uint32_t>(ve - cur_rel);
                const NodeKind kind = core_kind(std::string_view(base_ + voff, vlen));
                emit_fast64_leaf(out_p, kind, stack_.back().tape_idx, 0u, 0u, voff, vlen,
                                 (kind == NodeKind::Bool) && (vlen == 4u));
                return FastStatus::Ok;
            }
            out_ = out_p; const auto r = process_line(lp, end); out_p = out_; return r;
        }

        const size_t c_rel = static_cast<size_t>(std::countr_zero(cols));
        if (c_rel == cur_rel) [[unlikely]] return FastStatus::FallbackToFull;
        if (c_rel + 1u < L && lp[c_rel + 1u] != ' ') [[unlikely]] {
            out_ = out_p; const auto r = process_line(lp, end); out_p = out_; return r;
        }

        size_t key_end_rel = c_rel;
        if (lp[c_rel - 1u] == ' ') [[unlikely]] {
            do { --key_end_rel; } while (key_end_rel > cur_rel && lp[key_end_rel - 1u] == ' ');
        }
        const uint32_t koff = static_cast<uint32_t>(line_start + cur_rel);
        const uint32_t klen = static_cast<uint32_t>(key_end_rel - cur_rel);
        const char* const kptr = lp + cur_rel;
        if ((klen == 2u && kptr[0] == '<' && kptr[1] == '<') || (klen == 1u && kptr[0] == '-')) [[unlikely]] {
            return FastStatus::FallbackToFull;
        }

        if (is_seq_dash) {
            const FastStatus ost = open_frame_to(out_p, false, static_cast<int>(cur_rel), koff);
            if (ost != FastStatus::Ok) [[unlikely]] return ost;
        } else if (!root_started_) [[unlikely]] {
            const FastStatus ost = open_frame_to(out_p, false, indent, koff);
            if (ost != FastStatus::Ok) return ost;
        } else {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (indent <= top.indent) return FastStatus::FallbackToFull;
                const FastStatus ost = open_frame_to(out_p, false, indent, koff);
                if (ost != FastStatus::Ok) return ost;
            } else if (top.is_seq || top.indent != indent) [[unlikely]] {
                return FastStatus::FallbackToFull;
            }
        }

        Frame& top = stack_.back();
        const FastStatus kst = register_unique_key(top, kptr, std::string_view(kptr, klen), true);
        if (kst != FastStatus::Ok) [[unlikely]] return kst;

        size_t vs = c_rel + 2u;
        if (vs < L && lp[vs] != ' ' && lp[L - 1u] != ' ') [[likely]] {
            const uint32_t voff = static_cast<uint32_t>(line_start + vs);
            const uint32_t vlen = static_cast<uint32_t>(L - vs);
            if (vlen == 1u && base_[voff] == '-') [[unlikely]] {
                err_ = Error{ErrorCode::InvalidSyntax, voff, "YAML '-' marker cannot be an inline plain scalar"};
                return FastStatus::HardError;
            }
            const NodeKind kind = core_kind(std::string_view(base_ + voff, vlen));
            emit_fast64_leaf(out_p, kind, top.tape_idx, koff, klen, voff, vlen,
                             (kind == NodeKind::Bool) && (vlen == 4u));
            return FastStatus::Ok;
        }

        while (vs < L && lp[vs] == ' ') ++vs;
        if (vs >= L) {
            top.has_pending_key = true;
            top.pending_key_off = koff;
            top.pending_key_len = klen;
            top.pending_key_arena = false;
            return FastStatus::Ok;
        }
        size_t ve = L;
        while (ve > vs && lp[ve - 1u] == ' ') --ve;
        const uint32_t voff = static_cast<uint32_t>(line_start + vs);
        const uint32_t vlen = static_cast<uint32_t>(ve - vs);
        if (vlen == 1u && base_[voff] == '-') [[unlikely]] {
            err_ = Error{ErrorCode::InvalidSyntax, voff, "YAML '-' marker cannot be an inline plain scalar"};
            return FastStatus::HardError;
        }
        const NodeKind kind = core_kind(std::string_view(base_ + voff, vlen));
        emit_fast64_leaf(out_p, kind, top.tape_idx, koff, klen, voff, vlen,
                         (kind == NodeKind::Bool) && (vlen == 4u));
        return FastStatus::Ok;
    }

    [[nodiscard]] static bool parse_unquoted_or_clean_quoted(
        const char* base, const char*& p, const char* line_end,
        uint32_t& out_off, uint32_t& out_len, std::string_view& out_sv, bool& is_quoted) noexcept {
        is_quoted = (*p == '"' || *p == '\'');
        if (!is_quoted) return false;
        const char q = *p++;
        const char* const start = p;
        for (; p < line_end; ++p) {
            const char c = *p;
            if (c == '\\' && q == '"') return false; // delegate escapes to YamlGraphEngine
            if (c == q) {
                if (q == '\'' && p + 1 < line_end && p[1] == '\'') return false; // delegate '' to YamlGraphEngine
                out_off = static_cast<uint32_t>(start - base);
                out_len = static_cast<uint32_t>(p - start);
                out_sv = std::string_view(start, out_len);
                ++p;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static std::string_view strip_comment_and_rtrim(const char* vp, const char* line_end) noexcept {
        std::string_view raw(vp, static_cast<size_t>(line_end - vp));
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '#' && (i == 0 || yaml_ws(raw[i - 1u]))) {
                raw = raw.substr(0, i);
                break;
            }
        }
        while (!raw.empty() && yaml_ws(raw.back())) raw.remove_suffix(1u);
        return raw;
    }

    [[nodiscard]] FastStatus emit_dirty_value(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, const char* vp, const char* line_end) {
        while (vp < line_end && yaml_ws(*vp)) ++vp;
        if (vp >= line_end || *vp == '#') {
            emit_raw_leaf(NodeKind::Null, parent_idx, koff, klen, false,
                          static_cast<uint32_t>(vp - base_), 0u, false, false);
            return FastStatus::Ok;
        }
        if (*vp == '[' || *vp == '{' || *vp == '@' || *vp == '`') return FastStatus::FallbackToFull;
        if (*vp == '"' || *vp == '\'') {
            const char* p = vp;
            uint32_t voff = 0, vlen = 0;
            std::string_view dummy;
            bool is_q = false;
            if (!parse_unquoted_or_clean_quoted(base_, p, line_end, voff, vlen, dummy, is_q))
                return FastStatus::FallbackToFull;
            while (p < line_end && yaml_ws(*p)) ++p;
            if (p < line_end && *p != '#') return FastStatus::FallbackToFull;
            emit_raw_leaf(NodeKind::String, parent_idx, koff, klen, false, voff, vlen, false, false);
            return FastStatus::Ok;
        }
        const std::string_view val = strip_comment_and_rtrim(vp, line_end);
        if (val.empty()) {
            emit_raw_leaf(NodeKind::Null, parent_idx, koff, klen, false,
                          static_cast<uint32_t>(vp - base_), 0u, false, false);
            return FastStatus::Ok;
        }
        if (val == "-") {
            err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(vp - base_),
                         "YAML '-' marker cannot be an inline plain scalar"};
            return FastStatus::HardError;
        }
        for (size_t i = 0; i < val.size(); ++i) {
            const char ch = val[i];
            if (ch == '[' || ch == ']' || ch == '{' || ch == '}' || ch == ',') return FastStatus::FallbackToFull;
            if (ch == ':' && (i + 1u == val.size() || yaml_ws(val[i + 1u]))) return FastStatus::FallbackToFull;
        }
        const NodeKind kind = core_kind(val);
        emit_raw_leaf(kind, parent_idx, koff, klen, false,
                      static_cast<uint32_t>(val.data() - base_), static_cast<uint32_t>(val.size()),
                      false, (kind == NodeKind::Bool) && (val.size() == 4u));
        return FastStatus::Ok;
    }

    [[nodiscard]] FastStatus try_parse_dirty_head(
        const char* pos, const char* line_end,
        uint32_t& out_koff, uint32_t& out_klen, std::string_view& out_ksv,
        const char*& out_after_colon, bool& is_mapping) noexcept {
        is_mapping = false;
        if (*pos == '"' || *pos == '\'') {
            const char* p = pos;
            bool is_q = false;
            if (!parse_unquoted_or_clean_quoted(base_, p, line_end, out_koff, out_klen, out_ksv, is_q))
                return FastStatus::FallbackToFull;
            while (p < line_end && yaml_ws(*p)) ++p;
            if (p < line_end && *p == ':' && (p + 1 == line_end || yaml_ws(p[1]))) {
                is_mapping = true;
                out_after_colon = p + 1;
            }
            return FastStatus::Ok;
        }
        for (const char* p = pos; p < line_end; ++p) {
            const char c = *p;
            if (c == '#' && p > pos && yaml_ws(p[-1])) break;
            if (c == '[' || c == ']' || c == '{' || c == '}') return FastStatus::FallbackToFull;
            if (c == ':' && (p + 1 == line_end || yaml_ws(p[1]))) {
                const std::string_view trimmed = num::trim_ascii(std::string_view(pos, static_cast<size_t>(p - pos)));
                if (trimmed.empty() || trimmed == "-" || trimmed == "<<") return FastStatus::FallbackToFull;
                out_koff = static_cast<uint32_t>(trimmed.data() - base_);
                out_klen = static_cast<uint32_t>(trimmed.size());
                out_ksv = trimmed;
                out_after_colon = p + 1;
                is_mapping = true;
                return FastStatus::Ok;
            }
        }
        return FastStatus::Ok;
    }

    [[nodiscard]] FastStatus emit_dirty_mapping_entry(
        const char* key_ptr, uint32_t koff, uint32_t klen,
        std::string_view ksv, const char* after_col, const char* line_end) {
        Frame& top = stack_.back();
        const FastStatus kst = register_unique_key(top, key_ptr, ksv, true);
        if (kst != FastStatus::Ok) return kst;
        const char* vp = after_col;
        while (vp < line_end && yaml_ws(*vp)) ++vp;
        if (vp == line_end || *vp == '#') {
            top.has_pending_key = true;
            top.pending_key_off = koff;
            top.pending_key_len = klen;
            top.pending_key_arena = false;
            return FastStatus::Ok;
        }
        return emit_dirty_value(top.tape_idx, koff, klen, vp, line_end);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD FastStatus process_line(const char* start, const char* end) {
        if (end > start && end[-1] == '\r') --end;
        const char* pos = start;
        while (pos < end && *pos == ' ') ++pos;
        if (pos == end || *pos == '#') return FastStatus::Ok;
        if (*pos == '\t') return FastStatus::FallbackToFull;

        const int indent = static_cast<int>(pos - start);
        if (indent == 0 && end - pos >= 3 && (pos[0] == '-' || pos[0] == '.')) {
            if ((std::memcmp(pos, "---", 3) == 0 || std::memcmp(pos, "...", 3) == 0) &&
                (end - pos == 3 || yaml_ws(pos[3]))) {
                if (doc_ended_) return FastStatus::FallbackToFull;
                const char* rem = pos + 3;
                while (rem < end && yaml_ws(*rem)) ++rem;
                if (rem < end && *rem != '#') return FastStatus::FallbackToFull;
                if (pos[0] == '-') return root_started_ ? FastStatus::FallbackToFull : FastStatus::Ok;
                doc_ended_ = true;
                close_down_to(-1);
                return FastStatus::Ok;
            }
        }
        if (doc_ended_) return FastStatus::FallbackToFull;

        const bool is_seq_dash = (*pos == '-') && (pos + 1 == end || yaml_ws(pos[1]));
        if (root_started_) {
            const FastStatus cst = close_frames_above(indent, is_seq_dash);
            if (cst != FastStatus::Ok) return cst;
            if (stack_.empty()) return FastStatus::FallbackToFull;
        }

        if (is_seq_dash) {
            if (!root_started_) {
                const FastStatus ost = open_frame(true, indent, static_cast<size_t>(pos - base_));
                if (ost != FastStatus::Ok) return ost;
            } else {
                Frame& top = stack_.back();
                if (top.has_pending_key) {
                    if (indent < top.indent) return FastStatus::FallbackToFull;
                    const FastStatus ost = open_frame(true, indent, static_cast<size_t>(pos - base_));
                    if (ost != FastStatus::Ok) return ost;
                } else if (!top.is_seq || top.indent != indent) {
                    return FastStatus::FallbackToFull;
                }
            }
            const char* item_pos = pos + 1;
            while (item_pos < end && *item_pos == ' ') ++item_pos;
            if (item_pos == end || *item_pos == '#' || *item_pos == '\t') return FastStatus::FallbackToFull;
            if (*item_pos == '-' && (item_pos + 1 == end || yaml_ws(item_pos[1]))) return FastStatus::FallbackToFull;

            uint32_t koff = 0, klen = 0;
            bool is_map = false;
            std::string_view ksv;
            const char* after_col = nullptr;
            const FastStatus mst = try_parse_dirty_head(item_pos, end, koff, klen, ksv, after_col, is_map);
            if (mst != FastStatus::Ok) return mst;
            if (is_map) {
                const FastStatus ost = open_frame(false, static_cast<int>(item_pos - start),
                                                  static_cast<size_t>(item_pos - base_));
                if (ost != FastStatus::Ok) return ost;
                return emit_dirty_mapping_entry(item_pos, koff, klen, ksv, after_col, end);
            }
            return emit_dirty_value(stack_.back().tape_idx, 0u, 0u, item_pos, end);
        }

        uint32_t koff = 0, klen = 0;
        bool is_map = false;
        std::string_view ksv;
        const char* after_col = nullptr;
        const FastStatus mst = try_parse_dirty_head(pos, end, koff, klen, ksv, after_col, is_map);
        if (mst != FastStatus::Ok) return mst;
        if (!is_map) return FastStatus::FallbackToFull;

        if (!root_started_) {
            const FastStatus ost = open_frame(false, indent, static_cast<size_t>(pos - base_));
            if (ost != FastStatus::Ok) return ost;
        } else {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (indent <= top.indent) return FastStatus::FallbackToFull;
                const FastStatus ost = open_frame(false, indent, static_cast<size_t>(pos - base_));
                if (ost != FastStatus::Ok) return ost;
            } else if (top.is_seq || top.indent != indent) {
                return FastStatus::FallbackToFull;
            }
        }
        return emit_dirty_mapping_entry(pos, koff, klen, ksv, after_col, end);
    }

    std::string_view input_;
    const char* base_ = nullptr;
    const char* buf_end_ = nullptr;
    TapeBuilder& tb_;
    KeyScratch& ks_;
    bool& saw_non_ascii_;
    Error& err_;
    TapeNode* tape_base_ = nullptr;
    TapeNode* out_ = nullptr;
    flexser::detail::SmallStack<Frame, 16> stack_;
    uint32_t next_scope_id_ = 0;
    bool keys_initialized_ = false;
    bool root_started_ = false;
    bool doc_ended_ = false;
};

// ============================================================================
// 2. `YamlGraphEngine`: Complete YAML 1.2.2 Core Schema Graph Parser -> `TapeBuilder`
// ============================================================================

class YamlGraphEngine {
public:
    YamlGraphEngine(std::string_view src, TapeBuilder& tb)
        : src_(src), tb_(tb),
          budget_(src.size() + std::min<size_t>(src.size(), 128u * 1024u) * 64u + 1024u * 1024u) {
        tag_handles_["!"] = "!";
        tag_handles_["!!"] = "tag:yaml.org,2002:";
    }

    [[nodiscard]] Result<void> parse_into_tape(size_t bom_off) {
        for (size_t i = 0; i < src_.size(); ++i) {
            if (yaml_forbidden_ctrl(static_cast<uint8_t>(src_[i]))) {
                return Error{ErrorCode::InvalidSyntax, bom_off + i, "forbidden control byte in YAML"};
            }
        }
        if (!parse_prolog_and_directives()) { err_.offset += bom_off; return err_; }

        skip_blank_and_comments();
        if (eof() || at_doc_end_marker()) {
            if (at_doc_end_marker()) {
                pos_ += 3u;
                if (!consume_trailing_stream()) { err_.offset += bom_off; return err_; }
            }
            tb_.emit_leaf(NodeKind::Null, 0u, 0u, 0u, false, 0u, 0u, false);
            tb_.finish();
            return {};
        }

        uint32_t root_id = 0;
        if (!parse_block_node(-1, true, 0u, root_id)) { err_.offset += bom_off; return err_; }

        skip_blank_and_comments();
        if (!eof()) {
            if (at_doc_end_marker()) {
                pos_ += 3u;
                if (!consume_trailing_stream()) { err_.offset += bom_off; return err_; }
            } else {
                return Error{ErrorCode::InvalidSyntax, bom_off + pos_, "unexpected trailing content or multi-doc YAML"};
            }
        }

        if (!emit_node(0u, 0u, 0u, false, root_id, 0u)) {
            err_.offset += bom_off;
            return err_;
        }
        tb_.finish();
        return {};
    }

private:
    struct GraphNode {
        NodeKind kind = NodeKind::Null;
        std::string scalar;
        std::vector<uint32_t> children;
        size_t offset = 0;
        bool borrowed = false;
        bool merge_key = false;
        bool open = false;
    };

    struct NodeProps { std::string anchor; std::string resolved_tag; };

    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] char peek(size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }
    bool fail(ErrorCode c, size_t off, const char* msg) noexcept {
        if (err_.code == ErrorCode::Ok) err_ = Error{c, off, msg};
        return false;
    }
    bool charge(size_t bytes, size_t off) noexcept {
        if (bytes > budget_) return fail(ErrorCode::InputTooLarge, off, "YAML expansion budget exceeded");
        budget_ -= bytes;
        return true;
    }
    [[nodiscard]] int current_column() const noexcept {
        size_t p = pos_;
        while (p > 0 && src_[p - 1u] != '\n' && src_[p - 1u] != '\r') --p;
        return static_cast<int>(pos_ - p);
    }
    [[nodiscard]] bool at_line_start() const noexcept {
        return pos_ == 0 || src_[pos_ - 1u] == '\n' || src_[pos_ - 1u] == '\r';
    }
    [[nodiscard]] bool at_marker(const char* m3) const noexcept {
        return at_line_start() && pos_ + 3u <= src_.size() && std::memcmp(src_.data() + pos_, m3, 3) == 0 &&
               (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || src_[pos_ + 3u] == '\n' || src_[pos_ + 3u] == '\r');
    }
    [[nodiscard]] bool at_doc_start_marker() const noexcept { return at_marker("---"); }
    [[nodiscard]] bool at_doc_end_marker() const noexcept { return at_marker("..."); }

    void skip_inline_ws() noexcept { while (!eof() && yaml_ws(src_[pos_])) ++pos_; }
    void skip_to_eol() noexcept { while (!eof() && src_[pos_] != '\n' && src_[pos_] != '\r') ++pos_; }

    bool consume_newline() noexcept {
        if (eof()) return false;
        if (src_[pos_] == '\r') { ++pos_; if (!eof() && src_[pos_] == '\n') ++pos_; return true; }
        if (src_[pos_] == '\n') { ++pos_; return true; }
        return false;
    }

    void skip_blank_and_comments() noexcept {
        for (;;) {
            const size_t lh = pos_;
            while (!eof() && yaml_ws(src_[pos_])) ++pos_;
            if (eof()) return;
            if (src_[pos_] == '#') { skip_to_eol(); if (!consume_newline()) return; continue; }
            if (src_[pos_] == '\n' || src_[pos_] == '\r') { (void)consume_newline(); continue; }
            if (lh == 0 || src_[lh - 1u] == '\n' || src_[lh - 1u] == '\r') pos_ = lh;
            return;
        }
    }

    bool advance_to_block_token(int& out_col, int min_tab_free_indent = 0) {
        skip_blank_and_comments();
        if (eof()) { out_col = -1; return true; }
        if (at_line_start()) {
            const size_t ls = pos_;
            while (!eof() && src_[pos_] == ' ') ++pos_;
            if (!eof() && src_[pos_] == '\t') {
                const int sp = static_cast<int>(pos_ - ls);
                size_t p = pos_;
                while (p < src_.size() && yaml_ws(src_[p])) ++p;
                if (p < src_.size() && src_[p] != '\n' && src_[p] != '\r' && src_[p] != '#') {
                    if (sp <= min_tab_free_indent || src_[p] == '-' || src_[p] == '?' || src_[p] == ':') {
                        return fail(ErrorCode::InvalidSyntax, pos_, "tabs cannot be used for YAML block indentation");
                    }
                }
            }
            out_col = static_cast<int>(pos_ - ls);
            return true;
        }
        skip_inline_ws();
        out_col = current_column();
        return true;
    }

    bool parse_prolog_and_directives() {
        bool saw_yaml = false, saw_any = false;
        for (;;) {
            skip_blank_and_comments();
            if (eof()) return !saw_any || fail(ErrorCode::InvalidSyntax, pos_, "YAML directives require '---'");
            if (at_doc_start_marker()) {
                pos_ += 3u; skip_inline_ws();
                if (!eof() && src_[pos_] == '#') skip_to_eol();
                return true;
            }
            if (at_line_start() && peek() == '%') {
                saw_any = true;
                const size_t doff = pos_++;
                const size_t ns = pos_;
                while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                const std::string_view dn = src_.substr(ns, pos_ - ns);
                if (dn == "YAML") {
                    if (saw_yaml) return fail(ErrorCode::InvalidSyntax, doff, "duplicate %YAML directive");
                    saw_yaml = true;
                    skip_inline_ws();
                    const size_t vs = pos_;
                    while (!eof() && ((peek() >= '0' && peek() <= '9') || peek() == '.')) ++pos_;
                    const std::string_view ver = src_.substr(vs, pos_ - vs);
                    if (ver.size() < 3u || ver[0] != '1' || ver[1] != '.') return fail(ErrorCode::InvalidSyntax, vs, "unsupported %YAML version");
                    skip_inline_ws();
                    if (!eof() && peek() == '#') skip_to_eol();
                    if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "trailing garbage on %YAML");
                } else if (dn == "TAG") {
                    skip_inline_ws();
                    const size_t hs = pos_;
                    if (peek() != '!') return fail(ErrorCode::InvalidSyntax, pos_, "invalid %TAG handle");
                    ++pos_;
                    while (!eof() && !yaml_ws(peek()) && peek() != '!' && peek() != '\n' && peek() != '\r') ++pos_;
                    if (peek() == '!') ++pos_;
                    const std::string_view handle = src_.substr(hs, pos_ - hs);
                    skip_inline_ws();
                    const size_t ps = pos_;
                    while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                    const std::string_view prefix = src_.substr(ps, pos_ - ps);
                    if (prefix.empty()) return fail(ErrorCode::InvalidSyntax, ps, "missing %TAG prefix");
                    tag_handles_[std::string(handle)] = std::string(prefix);
                    skip_inline_ws();
                    if (!eof() && peek() == '#') skip_to_eol();
                    if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "trailing garbage on %TAG");
                } else {
                    skip_to_eol();
                    (void)consume_newline();
                }
                continue;
            }
            return !saw_any || fail(ErrorCode::InvalidSyntax, pos_, "expected '---' after YAML directives");
        }
    }

    bool consume_trailing_stream() {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "invalid characters after '...'");
        for (;;) {
            skip_blank_and_comments();
            if (eof()) return true;
            if (at_doc_end_marker()) {
                pos_ += 3u; skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "bad '...'");
                continue;
            }
            return fail(ErrorCode::InvalidSyntax, pos_, "Document holds one YAML document");
        }
    }

    uint32_t alloc_node(NodeKind k, size_t off) {
        const auto id = static_cast<uint32_t>(nodes_.size());
        GraphNode n{}; n.kind = k; n.offset = off;
        nodes_.push_back(std::move(n));
        return id;
    }

    bool parse_properties(NodeProps& props, bool in_flow) {
        for (int iter = 0; iter < 2; ++iter) {
            skip_inline_ws();
            if (in_flow) {
                while (!eof() && (peek() == '\n' || peek() == '\r' || peek() == '#')) {
                    if (peek() == '#') skip_to_eol();
                    (void)consume_newline();
                    skip_inline_ws();
                }
            }
            if (peek() == '&' && props.anchor.empty()) {
                const size_t aoff = pos_++, st = pos_;
                while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
                       peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') ++pos_;
                if (pos_ == st) return fail(ErrorCode::InvalidSyntax, aoff, "empty YAML anchor name");
                props.anchor.assign(src_.substr(st, pos_ - st));
                continue;
            }
            if (peek() == '!' && props.resolved_tag.empty()) {
                const size_t toff = pos_++;
                if (peek() == '<') {
                    ++pos_;
                    const size_t us = pos_;
                    while (!eof() && peek() != '>' && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                    if (peek() != '>' || pos_ == us) return fail(ErrorCode::InvalidSyntax, toff, "malformed verbatim tag");
                    props.resolved_tag.assign(src_.substr(us, pos_ - us));
                    ++pos_;
                } else {
                    const size_t ts = pos_;
                    while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
                           peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') {
                        if (peek() == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                              src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) break;
                        ++pos_;
                    }
                    const std::string_view rest = src_.substr(ts, pos_ - ts);
                    if (rest.empty()) props.resolved_tag = "!";
                    else if (rest.front() == '!') {
                        auto it = tag_handles_.find("!!");
                        props.resolved_tag = (it != tag_handles_.end() ? it->second : "tag:yaml.org,2002:") + std::string(rest.substr(1u));
                    } else {
                        const size_t b2 = rest.find('!');
                        if (b2 != std::string_view::npos) {
                            auto it = tag_handles_.find("!" + std::string(rest.substr(0, b2 + 1u)));
                            if (it == tag_handles_.end()) return fail(ErrorCode::InvalidSyntax, toff, "undeclared YAML %TAG handle");
                            props.resolved_tag = it->second + std::string(rest.substr(b2 + 1u));
                        } else {
                            props.resolved_tag = "!" + std::string(rest);
                        }
                    }
                }
                continue;
            }
            break;
        }
        return true;
    }

    bool apply_scalar_tag(GraphNode& n, bool plain_style, const std::string& tag, size_t off) {
        if (tag == "!") { n.kind = NodeKind::String; return true; }
        if (tag.empty()) {
            n.kind = plain_style ? core_kind(n.scalar) : NodeKind::String;
            n.merge_key = plain_style && (n.scalar == "<<");
            return true;
        }
        if (tag == "tag:yaml.org,2002:str") { n.kind = NodeKind::String; return true; }
        if (tag == "tag:yaml.org,2002:merge") { n.kind = NodeKind::String; n.merge_key = (n.scalar == "<<"); return true; }
        const NodeKind inf = core_kind(n.scalar);
        if (tag == "tag:yaml.org,2002:null")  return inf == NodeKind::Null ? (n.kind = NodeKind::Null, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!null");
        if (tag == "tag:yaml.org,2002:bool")  return inf == NodeKind::Bool ? (n.kind = NodeKind::Bool, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!bool");
        if (tag == "tag:yaml.org,2002:int")   return inf == NodeKind::Int ? (n.kind = NodeKind::Int, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!int");
        if (tag == "tag:yaml.org,2002:float") return (inf == NodeKind::Int || inf == NodeKind::Float) ? (n.kind = NodeKind::Float, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!float");
        if (tag.starts_with("tag:yaml.org,2002:")) return fail(ErrorCode::InvalidSyntax, off, "unsupported YAML core tag");
        n.kind = NodeKind::String;
        return true;
    }

    bool parse_alias_node(uint32_t& out_id) {
        const size_t aoff = pos_++, st = pos_;
        while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
               peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') {
            if (peek() == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                                  src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == '}')) break;
            ++pos_;
        }
        const std::string_view name = src_.substr(st, pos_ - st);
        if (name.empty()) return fail(ErrorCode::InvalidSyntax, aoff, "empty YAML alias");
        const auto it = anchors_.find(std::string(name));
        if (it == anchors_.end()) return fail(ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
        if (nodes_[it->second].open) return fail(ErrorCode::InvalidSyntax, aoff, "cyclic YAML alias");
        out_id = it->second;
        return true;
    }

    bool parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, GraphNode& node) {
        const size_t q_open = pos_++, raw_start = pos_;
        std::string out;
        bool multi_or_esc = false;
        while (!eof()) {
            const char c = src_[pos_];
            if (c == q) {
                if (q == '\'' && pos_ + 1u < src_.size() && src_[pos_ + 1u] == '\'') {
                    if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                    out.push_back('\''); pos_ += 2u; continue;
                }
                const size_t qc = pos_++;
                if (!multi_or_esc) {
                    node.scalar.assign(src_.substr(raw_start, qc - raw_start));
                    node.borrowed = true; node.offset = raw_start;
                } else {
                    node.scalar = std::move(out); node.borrowed = false;
                }
                return true;
            }
            if (c == '\\' && q == '"') {
                if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                ++pos_;
                bool esc_nl = false;
                if (!decode_yaml_dq_escape(src_, pos_, out, esc_nl)) return fail(ErrorCode::InvalidEscape, q_open, "invalid escape in YAML string");
                if (esc_nl && !in_flow && (at_doc_start_marker() || at_doc_end_marker()))
                    return fail(ErrorCode::InvalidSyntax, pos_, "document marker inside quoted string");
                continue;
            }
            if (c == '\n' || c == '\r') {
                if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                while (!out.empty() && yaml_ws(out.back())) out.pop_back();
                size_t empty_lines = 0;
                (void)consume_newline();
                for (;;) {
                    const size_t ls = pos_;
                    while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                    if (pos_ == ls && (at_doc_start_marker() || at_doc_end_marker()))
                        return fail(ErrorCode::UnclosedQuote, q_open, "document marker inside unclosed quote");
                    if (!eof() && (src_[pos_] == '\n' || src_[pos_] == '\r')) { ++empty_lines; (void)consume_newline(); continue; }
                    if (!in_flow && min_cont_indent > 0 && static_cast<int>(pos_ - ls) < min_cont_indent)
                        return fail(ErrorCode::InvalidSyntax, pos_, "under-indented multiline YAML quoted scalar");
                    break;
                }
                if (empty_lines == 0) out.push_back(' '); else out.append(empty_lines, '\n');
                continue;
            }
            if (multi_or_esc) out.push_back(c);
            ++pos_;
        }
        return fail(ErrorCode::UnclosedQuote, q_open, "unclosed YAML quoted scalar");
    }

    bool parse_block_scalar(int parent_indent, GraphNode& node) {
        const size_t hdr_off = pos_;
        const bool folded = (src_[pos_++] == '>');
        int chomp = 0, exp_ind = 0;
        for (int k = 0; k < 2 && !eof(); ++k) {
            const char c = peek();
            if ((c == '-' || c == '+') && chomp == 0) { chomp = (c == '-') ? -1 : 1; ++pos_; }
            else if (c >= '1' && c <= '9' && exp_ind == 0) { exp_ind = c - '0'; ++pos_; }
            else break;
        }
        skip_inline_ws();
        if (!eof() && peek() != '\n' && peek() != '\r' && peek() != '#')
            return fail(ErrorCode::InvalidSyntax, pos_, "invalid YAML block scalar header");
        if (!eof() && peek() == '#') {
            if (pos_ > hdr_off + 1u && !yaml_ws(src_[pos_ - 1u]))
                return fail(ErrorCode::InvalidSyntax, pos_, "missing space before '#' in block header");
            skip_to_eol();
        }
        (void)consume_newline();

        const int base_ind = (parent_indent < 0) ? 0 : parent_indent;
        const int min_ind = (exp_ind > 0) ? (base_ind + exp_ind) : (parent_indent + 1);
        int content_ind = (exp_ind > 0) ? min_ind : -1, max_lead_sp = 0;
        struct BLine { std::string_view text; int sp = 0; bool blank = false, more = false; };
        std::vector<BLine> lines;

        while (!eof()) {
            const size_t ls = pos_;
            while (!eof() && src_[pos_] == ' ') ++pos_;
            const int sp = static_cast<int>(pos_ - ls);
            if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = ls; break; }
            if (eof() || src_[pos_] == '\n' || src_[pos_] == '\r') {
                (void)consume_newline();
                if (content_ind < 0 && sp > max_lead_sp) max_lead_sp = sp;
                lines.push_back(BLine{{}, sp, true, false});
                continue;
            }
            if (sp < min_ind || (content_ind >= 0 && sp < content_ind)) {
                if (src_[pos_] == '\t' && sp < min_ind) return fail(ErrorCode::InvalidSyntax, pos_, "tab indent in block scalar");
                pos_ = ls; break;
            }
            if (content_ind < 0) {
                content_ind = sp;
                if (max_lead_sp > content_ind) return fail(ErrorCode::InvalidSyntax, ls, "leading blank exceeds block scalar indent");
            }
            const size_t cb = ls + static_cast<size_t>(content_ind);
            skip_to_eol();
            const std::string_view sl = src_.substr(cb, pos_ - cb);
            (void)consume_newline();
            lines.push_back(BLine{sl, sp, false, (sp > content_ind) || (!sl.empty() && sl.front() == '\t')});
        }

        size_t last = lines.size();
        while (last > 0 && lines[last - 1u].blank) --last;
        std::string out;
        if (last == 0) {
            if (chomp == 1) out.append(lines.size(), '\n');
        } else if (!folded) {
            for (size_t i = 0; i < last; ++i) {
                if (lines[i].blank) {
                    if (content_ind > 0 && lines[i].sp > content_ind) out.append(static_cast<size_t>(lines[i].sp - content_ind), ' ');
                } else out.append(lines[i].text);
                if (i + 1u < last) out.push_back('\n');
            }
            if (chomp >= 0) out.push_back('\n');
            if (chomp == 1) {
                for (size_t i = last; i < lines.size(); ++i) {
                    if (content_ind > 0 && lines[i].sp > content_ind) out.append(static_cast<size_t>(lines[i].sp - content_ind), ' ');
                    out.push_back('\n');
                }
            }
        } else {
            for (size_t i = 0; i < last;) {
                if (lines[i].blank) { out.push_back('\n'); ++i; continue; }
                out.append(lines[i].text);
                const bool pm = lines[i].more;
                size_t j = i + 1u, bcnt = 0;
                if (j >= last) break;
                while (j < last && lines[j].blank && !(content_ind > 0 && lines[j].sp > content_ind)) { ++bcnt; ++j; }
                const bool nm = (j < last) && (lines[j].more || lines[j].blank);
                if (pm || nm) out.append(bcnt + 1u, '\n');
                else if (bcnt == 0) out.push_back(' ');
                else out.append(bcnt, '\n');
                i = j;
            }
            if (chomp >= 0) out.push_back('\n');
            if (chomp == 1) out.append(lines.size() - last, '\n');
        }
        node.scalar = std::move(out);
        node.borrowed = false;
        return true;
    }

    bool parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, GraphNode& node) {
        const size_t start = pos_;
        const char c0 = peek();
        if (c0 == '@' || c0 == '`' || c0 == ',' || c0 == '[' || c0 == ']' || c0 == '{' || c0 == '}')
            return fail(ErrorCode::InvalidSyntax, start, "invalid starting character for YAML plain scalar");

        auto scan_seg = [&](size_t& seg_end, bool& hit_colon) noexcept {
            hit_colon = false;
            const size_t seg_start = pos_;
            while (!eof()) {
                const char c = src_[pos_];
                if (c == '\n' || c == '\r') break;
                if (c == '#' && pos_ > seg_start && yaml_ws(src_[pos_ - 1u])) break;
                if (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}')) break;
                if (c == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                 src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                                 (in_flow && (src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == ']' || src_[pos_ + 1u] == '}')))) {
                    hit_colon = true; break;
                }
                ++pos_;
            }
            seg_end = pos_;
            while (seg_end > seg_start && yaml_ws(src_[seg_end - 1u])) --seg_end;
        };

        size_t first_end = start;
        bool hit_colon = false;
        scan_seg(first_end, hit_colon);
        const std::string_view first_seg = src_.substr(start, first_end - start);
        if (first_seg.empty() || first_seg == "-")
            return fail(ErrorCode::InvalidSyntax, start, "invalid empty or '-' YAML plain scalar");
        if (stop_at_colon || hit_colon) {
            node.scalar.assign(first_seg); node.borrowed = true; node.offset = start; return true;
        }

        std::string folded;
        bool is_multi = false;
        for (;;) {
            const size_t saved = pos_;
            if (!eof() && peek() == '#') break;
            if (!consume_newline()) break;
            size_t empty_lines = 0;
            int next_col = -1;
            for (;;) {
                const size_t lh = pos_;
                while (!eof() && src_[pos_] == ' ') ++pos_;
                const int sp = static_cast<int>(pos_ - lh);
                if (!eof() && src_[pos_] == '\t') {
                    size_t p = pos_;
                    while (p < src_.size() && yaml_ws(src_[p])) ++p;
                    if (p < src_.size() && src_[p] != '\n' && src_[p] != '\r' && src_[p] != '#') {
                        if (!in_flow && sp < min_cont_indent) return fail(ErrorCode::InvalidSyntax, pos_, "tab indent in multiline scalar");
                        while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                    }
                }
                if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = saved; next_col = -1; break; }
                if (eof()) { pos_ = saved; next_col = -1; break; }
                if (src_[pos_] == '\n' || src_[pos_] == '\r') { ++empty_lines; (void)consume_newline(); continue; }
                if (src_[pos_] == '#') { pos_ = saved; next_col = -1; break; }
                next_col = sp; break;
            }
            if (next_col < 0 || (!in_flow && next_col < min_cont_indent)) { pos_ = saved; break; }
            if (in_flow && (peek() == ',' || peek() == '[' || peek() == ']' || peek() == '{' || peek() == '}')) { pos_ = saved; break; }
            if (!in_flow && (peek() == '-' || peek() == '?' || peek() == ':') &&
                (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                pos_ = saved; break;
            }
            const size_t cs = pos_;
            size_t ce = cs;
            bool cc = false;
            scan_seg(ce, cc);
            if (cc || ce == cs) { pos_ = saved; break; }
            if (!is_multi) { is_multi = true; folded.assign(first_seg); }
            if (empty_lines == 0) folded.push_back(' '); else folded.append(empty_lines, '\n');
            folded.append(src_.substr(cs, ce - cs));
        }

        if (!is_multi) { node.scalar.assign(first_seg); node.borrowed = true; node.offset = start; }
        else { node.scalar = std::move(folded); node.borrowed = false; }
        return true;
    }

    void skip_flow_ws() noexcept {
        for (;;) {
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!consume_newline()) break;
        }
    }

    bool parse_flow_sequence(size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML flow depth exceeded");
        const size_t ooff = pos_++;
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:seq" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, ooff, "tag mismatch on YAML sequence");
        const uint32_t id = alloc_node(NodeKind::Array, ooff);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        skip_flow_ws();
        if (peek() == ']') { ++pos_; nodes_[id].open = false; out_id = id; return true; }
        for (;;) {
            skip_flow_ws();
            if (eof()) return fail(ErrorCode::UnexpectedEof, ooff, "unclosed YAML '['");
            if (peek() == ']') { ++pos_; break; }
            if (peek() == ',') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected ',' in YAML flow sequence");
            uint32_t eid = 0;
            if (!parse_flow_node(depth + 1u, false, eid)) return false;
            skip_flow_ws();
            if (peek() == ':') {
                ++pos_; skip_flow_ws();
                uint32_t vid = (peek() == ',' || peek() == ']') ? alloc_node(NodeKind::Null, pos_) : 0u;
                if (vid == 0u && !parse_flow_node(depth + 1u, false, vid)) return false;
                const uint32_t pm = alloc_node(NodeKind::Object, nodes_[eid].offset);
                nodes_[pm].children.push_back(eid);
                nodes_[pm].children.push_back(vid);
                eid = pm;
                skip_flow_ws();
            }
            nodes_[id].children.push_back(eid);
            if (peek() == ',') { ++pos_; skip_flow_ws(); if (peek() == ']') { ++pos_; break; } continue; }
            if (peek() == ']') { ++pos_; break; }
            return fail(ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_flow_mapping(size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML flow depth exceeded");
        const size_t ooff = pos_++;
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:map" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, ooff, "tag mismatch on YAML mapping");
        const uint32_t id = alloc_node(NodeKind::Object, ooff);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        skip_flow_ws();
        if (peek() == '}') { ++pos_; nodes_[id].open = false; out_id = id; return true; }
        for (;;) {
            skip_flow_ws();
            if (eof()) return fail(ErrorCode::UnexpectedEof, ooff, "unclosed YAML '{'");
            if (peek() == '}') { ++pos_; break; }
            if (peek() == ',') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected ',' in YAML flow mapping");
            bool exp_q = false;
            if (peek() == '?' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                exp_q = true; ++pos_; skip_flow_ws();
            }
            uint32_t kid = (peek() == ':') ? alloc_node(NodeKind::String, pos_) : 0u;
            if (kid == 0u && !parse_flow_node(depth + 1u, true, kid)) return false;
            skip_flow_ws();
            uint32_t vid = 0;
            if (peek() == ':') {
                ++pos_; skip_flow_ws();
                if (peek() == ',' || peek() == '}') vid = alloc_node(NodeKind::Null, pos_);
                else if (!parse_flow_node(depth + 1u, false, vid)) return false;
            } else if (exp_q || peek() == ',' || peek() == '}') {
                vid = alloc_node(NodeKind::Null, pos_);
            } else return fail(ErrorCode::InvalidSyntax, pos_, "expected ':' in YAML flow mapping");
            nodes_[id].children.push_back(kid);
            nodes_[id].children.push_back(vid);
            skip_flow_ws();
            if (peek() == ',') { ++pos_; skip_flow_ws(); if (peek() == '}') { ++pos_; break; } continue; }
            if (peek() == '}') { ++pos_; break; }
            return fail(ErrorCode::InvalidSyntax, pos_, "expected ',' or '}' in YAML flow mapping");
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_flow_node(size_t depth, bool is_key, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        skip_inline_ws();
        if (peek() == '*') return parse_alias_node(out_id);
        NodeProps props{};
        const size_t poff = pos_;
        if (!parse_properties(props, true)) return false;
        skip_inline_ws();
        if (peek() == '[') return parse_flow_sequence(depth, props, out_id);
        if (peek() == '{') return parse_flow_mapping(depth, props, out_id);
        const uint32_t id = alloc_node(NodeKind::Null, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), 0, true, nodes_[id])) return false;
        } else if (peek() != ',' && peek() != ']' && peek() != '}' && !(is_key && peek() == ':')) {
            if (!parse_plain_scalar(0, true, is_key, nodes_[id])) return false;
        }
        if (!apply_scalar_tag(nodes_[id], plain, props.resolved_tag, poff)) return false;
        out_id = id;
        return true;
    }

    [[nodiscard]] bool starts_block_mapping_at_pos() const noexcept {
        if (eof()) return false;
        const char c0 = src_[pos_];
        if (c0 == '?' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                          src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) return true;
        if (c0 == '[' || c0 == '{' || c0 == '|' || c0 == '>') return false;
        size_t p = pos_;
        if (c0 == '"' || c0 == '\'') {
            const char q = src_[p++];
            while (p < src_.size() && src_[p] != '\n' && src_[p] != '\r') {
                if (src_[p] == '\\' && q == '"' && p + 1u < src_.size()) { p += 2u; continue; }
                if (src_[p] == '\'' && q == '\'' && p + 1u < src_.size() && src_[p + 1u] == '\'') { p += 2u; continue; }
                if (src_[p] == q) {
                    ++p;
                    while (p < src_.size() && yaml_ws(src_[p])) ++p;
                    return p < src_.size() && src_[p] == ':' &&
                           (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || src_[p + 1u] == '\n' || src_[p + 1u] == '\r');
                }
                ++p;
            }
            return false;
        }
        while (p < src_.size() && src_[p] != '\n' && src_[p] != '\r') {
            if (src_[p] == '#' && p > pos_ && yaml_ws(src_[p - 1u])) return false;
            if (src_[p] == ':' && (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) ||
                                   src_[p + 1u] == '\n' || src_[p + 1u] == '\r')) return true;
            ++p;
        }
        return false;
    }

    bool parse_block_sequence(int seq_indent, size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:seq" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, pos_, "tag mismatch on YAML block sequence");
        const uint32_t id = alloc_node(NodeKind::Array, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        for (;;) {
            int col = -1;
            if (!advance_to_block_token(col, seq_indent)) return false;
            if (col != seq_indent || eof() || at_doc_end_marker() || at_doc_start_marker()) break;
            if (peek() != '-' || !(pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                   src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) break;
            ++pos_;
            while (!eof() && yaml_ws(src_[pos_])) ++pos_;
            uint32_t eid = 0;
            if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                if (!eof() && peek() == '#') skip_to_eol();
                (void)consume_newline();
                int nc = -1;
                if (!advance_to_block_token(nc, seq_indent)) return false;
                if (nc <= seq_indent || eof() || at_doc_end_marker()) eid = alloc_node(NodeKind::Null, pos_);
                else if (!parse_block_node(seq_indent, false, depth + 1u, eid)) return false;
            } else if (!parse_block_node(seq_indent, false, depth + 1u, eid)) return false;
            nodes_[id].children.push_back(eid);
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_block_mapping(int map_indent, size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:map" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, pos_, "tag mismatch on YAML block mapping");
        const uint32_t id = alloc_node(NodeKind::Object, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        bool first = true;
        for (;;) {
            int col = map_indent;
            if (!first) {
                if (!advance_to_block_token(col, map_indent)) return false;
                if (col != map_indent || eof() || at_doc_end_marker() || at_doc_start_marker()) break;
            }
            first = false;
            if (!starts_block_mapping_at_pos()) break;

            uint32_t kid = 0, vid = 0;
            if (peek() == '?' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                ++pos_; skip_inline_ws();
                if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                    if (!eof() && peek() == '#') skip_to_eol();
                    (void)consume_newline();
                    int kc = -1;
                    if (!advance_to_block_token(kc, map_indent)) return false;
                    if (kc > map_indent) { if (!parse_block_node(map_indent, false, depth + 1u, kid)) return false; }
                    else kid = alloc_node(NodeKind::String, pos_);
                } else if (!parse_block_node(map_indent, false, depth + 1u, kid)) return false;
                int vc = -1;
                if (!advance_to_block_token(vc, map_indent)) return false;
                if (vc == map_indent && peek() == ':' &&
                    (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                    ++pos_;
                    if (!parse_mapping_value_after_colon(map_indent, depth + 1u, vid)) return false;
                } else vid = alloc_node(NodeKind::Null, pos_);
            } else {
                if (!parse_inline_mapping_key(map_indent, kid)) return false;
                skip_inline_ws();
                if (peek() != ':') return fail(ErrorCode::InvalidSyntax, pos_, "expected ':' after YAML key");
                ++pos_;
                if (!parse_mapping_value_after_colon(map_indent, depth + 1u, vid)) return false;
            }
            nodes_[id].children.push_back(kid);
            nodes_[id].children.push_back(vid);
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_inline_mapping_key(int map_indent, uint32_t& out_key_id) {
        if (peek() == '*') return parse_alias_node(out_key_id);
        NodeProps kprops{};
        const size_t poff = pos_;
        if (!parse_properties(kprops, false)) return false;
        skip_inline_ws();
        if (peek() == '[' || peek() == '{') return fail(ErrorCode::InvalidSyntax, pos_, "YAML mapping key must be scalar");
        const uint32_t kid = alloc_node(NodeKind::String, pos_);
        if (!kprops.anchor.empty()) anchors_[kprops.anchor] = kid;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), map_indent + 1, false, nodes_[kid])) return false;
        } else if (peek() != ':') {
            if (!parse_plain_scalar(map_indent + 1, false, true, nodes_[kid])) return false;
        }
        if (!apply_scalar_tag(nodes_[kid], plain, kprops.resolved_tag, poff)) return false;
        out_key_id = kid;
        return true;
    }

    bool parse_mapping_value_after_colon(int map_indent, size_t depth, uint32_t& out_val_id) {
        skip_inline_ws();
        if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            int nc = -1;
            if (!advance_to_block_token(nc, map_indent)) return false;
            if (eof() || at_doc_end_marker() || at_doc_start_marker() || nc < map_indent) {
                out_val_id = alloc_node(NodeKind::Null, pos_); return true;
            }
            if (nc == map_indent) {
                if (peek() == '-' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                      src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r'))
                    return parse_block_node(map_indent, true, depth, out_val_id);
                out_val_id = alloc_node(NodeKind::Null, pos_); return true;
            }
            return parse_block_node(map_indent, true, depth, out_val_id);
        }
        return parse_inline_or_nested_value(map_indent, depth, out_val_id);
    }

    bool parse_inline_or_nested_value(int parent_indent, size_t depth, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        skip_inline_ws();
        if (peek() == '*') {
            if (!parse_alias_node(out_id)) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "trailing text after alias");
            (void)consume_newline();
            return true;
        }
        NodeProps props{};
        const size_t poff = pos_;
        if (!parse_properties(props, false)) return false;
        skip_inline_ws();
        if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            int nc = -1;
            if (!advance_to_block_token(nc, parent_indent)) return false;
            if (!eof() && !at_doc_end_marker() && !at_doc_start_marker() &&
                (nc > parent_indent ||
                 (nc == parent_indent && peek() == '-' &&
                  (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')))) {
                return parse_block_node_with_props(parent_indent, true, depth, props, poff, out_id);
            }
            const uint32_t nid = alloc_node(NodeKind::Null, poff);
            if (!props.anchor.empty()) anchors_[props.anchor] = nid;
            if (!apply_scalar_tag(nodes_[nid], true, props.resolved_tag, poff)) return false;
            out_id = nid;
            return true;
        }
        return finish_inline_scalar_or_flow(parent_indent, depth, props, poff, out_id);
    }

    bool finish_inline_scalar_or_flow(int parent_indent, size_t depth, const NodeProps& props, size_t poff, uint32_t& out_id) {
        if (peek() == '[' || peek() == '{') {
            const bool ok = (peek() == '[') ? parse_flow_sequence(depth, props, out_id) : parse_flow_mapping(depth, props, out_id);
            if (!ok) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "trailing content after flow collection");
            (void)consume_newline();
            return true;
        }
        if (peek() == '|' || peek() == '>') {
            const uint32_t bid = alloc_node(NodeKind::String, pos_);
            if (!props.anchor.empty()) anchors_[props.anchor] = bid;
            if (!parse_block_scalar(parent_indent, nodes_[bid]) || !apply_scalar_tag(nodes_[bid], false, props.resolved_tag, poff)) return false;
            out_id = bid;
            return true;
        }
        const uint32_t sid = alloc_node(NodeKind::Null, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = sid;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), parent_indent + 1, false, nodes_[sid])) return false;
        } else if (!parse_plain_scalar(parent_indent + 1, false, false, nodes_[sid])) return false;
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected trailing tokens after YAML scalar");
        (void)consume_newline();
        if (!apply_scalar_tag(nodes_[sid], plain, props.resolved_tag, poff)) return false;
        out_id = sid;
        return true;
    }

    bool parse_block_node(int parent_indent, bool allow_indentless_seq, size_t depth, uint32_t& out_id) {
        int col = -1;
        if (!advance_to_block_token(col, parent_indent < 0 ? 0 : parent_indent)) return false;
        if (eof()) { out_id = alloc_node(NodeKind::Null, pos_); return true; }
        if (peek() == '*') {
            if (starts_block_mapping_at_pos()) return parse_block_mapping(col, depth, {}, out_id);
            if (!parse_alias_node(out_id)) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            return true;
        }
        NodeProps props{};
        const size_t poff = pos_;
        if (peek() == '&' || peek() == '!') {
            const size_t saved = pos_;
            if (!parse_properties(props, false)) return false;
            skip_inline_ws();
            if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                if (!eof() && peek() == '#') skip_to_eol();
                (void)consume_newline();
                int nc = -1;
                if (!advance_to_block_token(nc, parent_indent < 0 ? 0 : parent_indent)) return false;
                if (eof() || (nc < col && !(allow_indentless_seq && nc == parent_indent))) {
                    const uint32_t nid = alloc_node(NodeKind::Null, poff);
                    if (!props.anchor.empty()) anchors_[props.anchor] = nid;
                    if (!apply_scalar_tag(nodes_[nid], true, props.resolved_tag, poff)) return false;
                    out_id = nid;
                    return true;
                }
                return parse_block_node_with_props(parent_indent, allow_indentless_seq, depth, props, poff, out_id);
            }
            if (starts_block_mapping_at_pos()) { pos_ = saved; return parse_block_mapping(col, depth, {}, out_id); }
        }
        return parse_block_node_with_props(parent_indent, allow_indentless_seq, depth, props, poff, out_id);
    }

    bool parse_block_node_with_props(
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const NodeProps& props, size_t poff, uint32_t& out_id) {
        const int col = current_column();
        if (peek() == '-' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                              src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
            if (col > parent_indent || (allow_indentless_seq && col == parent_indent))
                return parse_block_sequence(col, depth, props, out_id);
            return fail(ErrorCode::InvalidSyntax, pos_, "under-indented YAML block sequence");
        }
        if (starts_block_mapping_at_pos()) {
            return (col > parent_indent) ? parse_block_mapping(col, depth, props, out_id)
                                         : fail(ErrorCode::InvalidSyntax, pos_, "under-indented YAML block mapping");
        }
        return finish_inline_scalar_or_flow(parent_indent, depth, props, poff, out_id);
    }

    bool collect_merged_members(
        const GraphNode& map, std::vector<std::pair<uint32_t, uint32_t>>& out_pairs,
        std::unordered_set<std::string_view>& seen_names, size_t depth) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, map.offset, "YAML merge depth exceeded");
        if (map.kind != NodeKind::Object) return fail(ErrorCode::InvalidSyntax, map.offset, "YAML '<<' merge requires mapping");
        std::unordered_set<std::string_view> own_keys;
        for (size_t i = 0; i < map.children.size(); i += 2u) {
            if (!charge(1u, map.offset)) return false;
            const uint32_t kid = map.children[i];
            const GraphNode& kn = nodes_[kid];
            if (kn.kind == NodeKind::Object || kn.kind == NodeKind::Array)
                return fail(ErrorCode::InvalidSyntax, kn.offset, "YAML mapping key must be scalar");
            if (!own_keys.insert(kn.scalar).second)
                return fail(ErrorCode::InvalidSyntax, kn.offset, "duplicate YAML mapping key");
            if (!kn.merge_key && seen_names.insert(kn.scalar).second)
                out_pairs.emplace_back(kid, map.children[i + 1u]);
        }
        for (size_t i = 0; i < map.children.size(); i += 2u) {
            if (!nodes_[map.children[i]].merge_key) continue;
            const GraphNode& mv = nodes_[map.children[i + 1u]];
            if (mv.kind == NodeKind::Array) {
                for (uint32_t eid : mv.children)
                    if (!collect_merged_members(nodes_[eid], out_pairs, seen_names, depth + 1u)) return false;
            } else if (!collect_merged_members(mv, out_pairs, seen_names, depth + 1u)) return false;
        }
        return true;
    }

    void materialize_span(const GraphNode& n, uint32_t& out_off, uint32_t& out_len, bool& out_arena) {
        out_len = static_cast<uint32_t>(n.scalar.size());
        if (n.borrowed) { out_off = static_cast<uint32_t>(n.offset); out_arena = false; return; }
        out_arena = true;
        out_off = n.scalar.empty() ? static_cast<uint32_t>(tb_.arena().size()) : tb_.arena().append(n.scalar);
    }

    bool emit_node(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, uint32_t id, size_t depth) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, nodes_[id].offset, "YAML alias nesting exceeds 256");
        const GraphNode& n = nodes_[id];
        if (!charge(sizeof(TapeNode) + n.scalar.size(), n.offset)) return false;

        if (n.kind == NodeKind::Array) {
            const uint32_t cidx = tb_.open_container(NodeKind::Array, parent_idx, koff, klen, karena);
            for (uint32_t cid : n.children) {
                if (!emit_node(cidx, 0u, 0u, false, cid, depth + 1u)) return false;
            }
            tb_.close_container(cidx);
            return true;
        }
        if (n.kind == NodeKind::Object) {
            const uint32_t cidx = tb_.open_container(NodeKind::Object, parent_idx, koff, klen, karena);
            bool simple = (n.children.size() <= 16u);
            for (size_t i = 0; simple && i < n.children.size(); i += 2u) simple = !nodes_[n.children[i]].merge_key;
            if (simple) {
                for (size_t i = 0; i < n.children.size(); i += 2u) {
                    if (!charge(1u, n.offset)) return false;
                    const GraphNode& kn = nodes_[n.children[i]];
                    if (kn.kind == NodeKind::Object || kn.kind == NodeKind::Array)
                        return fail(ErrorCode::InvalidSyntax, kn.offset, "YAML mapping key must be scalar");
                    for (size_t j = 0; j < i; j += 2u) {
                        if (kn.scalar == nodes_[n.children[j]].scalar)
                            return fail(ErrorCode::InvalidSyntax, kn.offset, "duplicate YAML mapping key");
                    }
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    materialize_span(kn, mk_off, mk_len, mk_arena);
                    if (!emit_node(cidx, mk_off, mk_len, mk_arena, n.children[i + 1u], depth + 1u)) return false;
                }
            } else {
                std::vector<std::pair<uint32_t, uint32_t>> members;
                std::unordered_set<std::string_view> seen;
                if (!collect_merged_members(n, members, seen, 0u)) return false;
                for (const auto [kid, vid] : members) {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    materialize_span(nodes_[kid], mk_off, mk_len, mk_arena);
                    if (!emit_node(cidx, mk_off, mk_len, mk_arena, vid, depth + 1u)) return false;
                }
            }
            tb_.close_container(cidx);
            return true;
        }
        if (n.kind == NodeKind::Null) {
            tb_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(n.offset), 0u, false);
            return true;
        }
        uint32_t voff = 0, vlen = 0; bool varena = false;
        materialize_span(n, voff, vlen, varena);
        tb_.emit_leaf(n.kind, parent_idx, koff, klen, karena, voff, vlen, varena,
                      (n.kind == NodeKind::Bool) && (n.scalar.size() == 4u));
        return true;
    }

    std::string_view src_;
    TapeBuilder& tb_;
    size_t pos_ = 0;
    size_t budget_ = 0;
    std::vector<GraphNode> nodes_;
    std::unordered_map<std::string, uint32_t> anchors_;
    std::unordered_map<std::string, std::string> tag_handles_;
    Error err_{ErrorCode::Ok, 0, {}};
};

} // namespace flexser::yaml::detail
