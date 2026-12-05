// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"
#include <flexser/core/block_engine.hpp>
#include <flexser/core/small_stack.hpp>

#include <algorithm>
#include <bit>
#include <cstring>

namespace flexser::core {

namespace {

constexpr auto kBareIdentLut = []() consteval {
    std::array<bool, 256> t{};
    for (size_t c = 0; c < 128; ++c) t[c] = simd::is_ident_char(static_cast<char>(c));
    return t;
}();

[[nodiscard]] constexpr bool block_ws(char c) noexcept {
    return c == ' ' || c == '\t';
}

[[nodiscard]] constexpr bool forbidden_line_ctrl(char c) noexcept {
    const auto b = static_cast<uint8_t>(c);
    return (b < 0x20u && c != '\t') || b == 0x7fu;
}

// ============================================================================
// 1. Single-Pass Sectioned-Table Fast Tape Driver (`[a.b]` + `k = v`)
// ============================================================================
class SectionedTableTapeDriver {
public:
    SectionedTableTapeDriver(std::string_view src, TapeBuilder& tb, FastKeyDedupTable& dedup, bool& out_non_ascii)
        : base_(src.data()), cur_(src.data()), end_(src.data() + src.size()),
          emit_(tb, (src.size() / 4u) + 16u), dedup_(dedup), saw_non_ascii_(out_non_ascii) {}

    [[nodiscard]] bool run() {
        const uint32_t root_idx = emit_.emit_container(NodeKind::Object, 0u, 0u, 0u);
        OpenFrame* rf = stack_.push_uninit_checked(256u);
        rf->tape_idx = root_idx;
        rf->name_off = 0u;
        rf->name_len = 0u;
        rf->name_w0 = 0ULL;
        rf->is_implicit = false;
        rf->guard.init(++next_scope_id_);

        for (;;) {
            if (!skip_ws_and_comments()) return false;
            if (cur_ == end_) break;
            if (*cur_ == '[') {
                ++cur_;
                if (cur_ < end_ && *cur_ == '[') return false; // `[[aot]]` -> staging
                if (!open_table_header()) return false;
            } else if (!parse_kv_line()) {
                return false;
            }
            if (!end_of_line()) return false;
        }

        while (stack_.size() > 1u) {
            emit_.close_container(stack_.pop().tape_idx);
        }
        emit_.close_container(root_idx);
        emit_.commit();
        return true;
    }

private:
    struct alignas(64) OpenFrame {
        uint32_t tape_idx;
        uint32_t name_off;
        uint32_t name_len;
        uint64_t name_w0;
        bool is_implicit;
        ScopeKeyGuard guard;
    };

    FLEXSER_AINLINE void skip_spaces() noexcept {
        while (cur_ < end_ && block_ws(*cur_)) ++cur_;
    }

    [[nodiscard]] FLEXSER_AINLINE bool skip_comment_rest() noexcept {
        while (end_ - cur_ >= 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur_);
            constexpr uint64_t kOnes = 0x0101010101010101ULL;
            constexpr uint64_t kHi   = 0x8080808080808080ULL;
            if ((w & kHi) != 0) saw_non_ascii_ = true;
            const uint64_t lt20 = (w - kOnes * 0x20u) & ~w & kHi;
            const uint64_t eq7f = ((w ^ (kOnes * 0x7fu)) - kOnes) & ~(w ^ (kOnes * 0x7fu)) & kHi;
            if ((lt20 | eq7f) != 0) break;
            cur_ += 8;
        }
        while (cur_ < end_ && *cur_ != '\n' && *cur_ != '\r') {
            const auto b = static_cast<uint8_t>(*cur_);
            if (b >= 0x80u) saw_non_ascii_ = true;
            else if (forbidden_line_ctrl(*cur_)) return false;
            ++cur_;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool skip_ws_and_comments() noexcept {
        while (cur_ < end_) {
            const char c = *cur_;
            if (c == ' ' || c == '\t' || c == '\n') { ++cur_; continue; }
            if (c == '\r') {
                if (cur_ + 1 < end_ && cur_[1] == '\n') { cur_ += 2; continue; }
                return false;
            }
            if (c == '#') { ++cur_; if (!skip_comment_rest()) return false; continue; }
            return true;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool end_of_line() noexcept {
        if (cur_ < end_ && *cur_ == '\n') [[likely]] { ++cur_; return true; }
        skip_spaces();
        if (cur_ < end_ && *cur_ == '#') { ++cur_; if (!skip_comment_rest()) return false; }
        if (cur_ == end_) return true;
        if (*cur_ == '\n') { ++cur_; return true; }
        if (*cur_ == '\r' && cur_ + 1 < end_ && cur_[1] == '\n') { cur_ += 2; return true; }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_clean_quoted(uint32_t& out_off, uint32_t& out_len) noexcept {
        const char q = *cur_++;
        if (end_ - cur_ >= 2 && cur_[0] == q && cur_[1] == q) return false;
        const char* const first = cur_;
        const bool basic = (q == '"');
        constexpr uint64_t kOnes = 0x0101010101010101ULL;
        constexpr uint64_t kHi   = 0x8080808080808080ULL;
        const uint64_t qbytes = kOnes * static_cast<uint8_t>(q);
        auto has_zero = [](uint64_t w) noexcept { return (w - kOnes) & ~w & kHi; };
        for (; end_ - cur_ >= 8; cur_ += 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur_);
            if ((w & kHi) != 0) saw_non_ascii_ = true;
            uint64_t stop = ((w - kOnes * 0x20u) & ~w & kHi) | has_zero(w ^ qbytes) | has_zero(w ^ (kOnes * 0x7fu));
            if (basic) stop |= has_zero(w ^ (kOnes * '\\'));
            if (stop != 0) {
                cur_ += static_cast<size_t>(std::countr_zero(stop) >> 3);
                break;
            }
        }
        for (; cur_ < end_; ++cur_) {
            const char c = *cur_;
            if (c == q) {
                out_off = static_cast<uint32_t>(first - base_);
                out_len = static_cast<uint32_t>(cur_ - first);
                ++cur_;
                return true;
            }
            if (c == '\\' && basic) return false;
            if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
            else if (forbidden_line_ctrl(c)) return false;
        }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_simple_key(uint32_t& out_off, uint32_t& out_len) noexcept {
        if (cur_ == end_) return false;
        if (*cur_ == '"' || *cur_ == '\'') [[unlikely]] {
            if (!read_clean_quoted(out_off, out_len)) return false;
        } else {
            const char* const s = cur_;
            while (cur_ < end_ && kBareIdentLut[static_cast<uint8_t>(*cur_)]) ++cur_;
            if (cur_ == s) return false;
            out_off = static_cast<uint32_t>(s - base_);
            out_len = static_cast<uint32_t>(cur_ - s);
        }
        skip_spaces();
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool insert_key(OpenFrame& f, uint32_t koff, uint32_t klen) {
        return f.guard.insert_unique(
            base_ + koff, klen, end_, dedup_, dedup_init_, static_cast<size_t>(end_ - base_)) == FastBlockStatus::Ok;
    }

    FLEXSER_AINLINE void close_down_to_depth(size_t target_stack_size) noexcept {
        while (stack_.size() > target_stack_size) {
            emit_.close_container(stack_.pop().tape_idx);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool same_frame_key(
        const OpenFrame& f, uint32_t koff, uint32_t klen, uint64_t w0) const noexcept {
        if (f.name_len != klen || f.name_w0 != w0) return false;
        return klen <= 8u || std::memcmp(base_ + f.name_off + 8u, base_ + koff + 8u, klen - 8u) == 0;
    }

    [[nodiscard]] FLEXSER_AINLINE bool open_table_header() {
        size_t depth = 1u;
        if (stack_.size() >= 2u) {
            const OpenFrame& s1 = stack_[1];
            if (s1.name_len > 0u && s1.name_len <= 7u &&
                static_cast<size_t>(end_ - cur_) >= 8u && cur_[s1.name_len] == '.') [[likely]] {
                const uint64_t mask = (uint64_t{1} << (s1.name_len * 8u)) - 1ULL;
                if ((flexser::detail::load_u64_le(cur_) & mask) == s1.name_w0) [[likely]] {
                    cur_ += s1.name_len + 1u;
                    depth = 2u;
                }
            }
        }
        if (depth == 1u) skip_spaces();

        for (;;) {
            if (depth >= 255u) return false;
            if (depth > 1u) skip_spaces();
            uint32_t koff = 0, klen = 0;
            if (!read_simple_key(koff, klen)) return false;
            const bool has_dot = (cur_ < end_ && *cur_ == '.');
            if (has_dot) ++cur_;

            const uint64_t w0 = flexser::detail::pack_first8_fast(base_ + koff, klen, end_);
            if (depth < stack_.size() && same_frame_key(stack_[depth], koff, klen, w0)) {
                if (!has_dot) {
                    if (!stack_[depth].is_implicit) return false;
                    close_down_to_depth(depth + 1u);
                    stack_[depth].is_implicit = false;
                    return cur_ < end_ && *cur_++ == ']';
                }
                ++depth;
                continue;
            }

            close_down_to_depth(depth);
            OpenFrame& parent = stack_.back();
            if (!insert_key(parent, koff, klen)) return false;

            const uint32_t cidx = emit_.emit_container(NodeKind::Object, parent.tape_idx, koff, klen);
            OpenFrame* nf = stack_.push_uninit_checked(256u);
            if (!nf) return false;
            nf->tape_idx = cidx;
            nf->name_off = koff;
            nf->name_len = klen;
            nf->name_w0 = w0;
            nf->is_implicit = has_dot;
            nf->guard.init(++next_scope_id_);
            if (!has_dot) return cur_ < end_ && *cur_++ == ']';
            ++depth;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool parse_kv_line() {
        uint32_t koff = 0, klen = 0;
        if (cur_ < end_ && *cur_ != '"' && *cur_ != '\'') [[likely]] {
            const char* const s = cur_;
            while (cur_ < end_ && kBareIdentLut[static_cast<uint8_t>(*cur_)]) ++cur_;
            if (cur_ == s) return false;
            koff = static_cast<uint32_t>(s - base_);
            klen = static_cast<uint32_t>(cur_ - s);
            if (end_ - cur_ >= 3 && cur_[0] == ' ' && cur_[1] == '=' && cur_[2] == ' ') [[likely]] {
                cur_ += 3;
            } else {
                skip_spaces();
                if (cur_ >= end_ || *cur_ != '=') return false;
                ++cur_;
                skip_spaces();
            }
        } else {
            if (!read_simple_key(koff, klen) || cur_ >= end_ || *cur_ != '=') return false;
            ++cur_;
            skip_spaces();
        }
        if (cur_ == end_) return false;

        OpenFrame& parent = stack_.back();
        if (!insert_key(parent, koff, klen)) return false;

        const char ch = *cur_;
        if (ch == '"' || ch == '\'') [[likely]] {
            uint32_t voff = 0, vlen = 0;
            if (!read_clean_quoted(voff, vlen)) return false;
            emit_.emit_leaf(NodeKind::String, parent.tape_idx, koff, klen, voff, vlen, false);
            return true;
        }
        if (ch == '[' || ch == '{') return false;

        const char* const start = cur_;
        const char* const dstart = start + (ch == '+' || ch == '-');
        const char* dend = dstart;
        while (dend < end_ && static_cast<uint8_t>(*dend - '0') <= 9u) ++dend;
        const auto dcnt = static_cast<size_t>(dend - dstart);
        if (dcnt > 0u && dcnt <= 18u && (dcnt == 1u || *dstart != '0') &&
            (dend == end_ || *dend == '\n' || *dend == '\r' || *dend == ' ' || *dend == '\t' || *dend == '#')) [[likely]] {
            cur_ = dend;
            emit_.emit_leaf(NodeKind::Int, parent.tape_idx, koff, klen,
                            static_cast<uint32_t>(start - base_), static_cast<uint32_t>(dend - start), false);
            return true;
        }

        while (cur_ < end_ && *cur_ != ' ' && *cur_ != '\t' && *cur_ != '\r' && *cur_ != '\n' && *cur_ != '#') ++cur_;
        if (cur_ - start == 10 && end_ - cur_ >= 4 && cur_[0] == ' ' && cur_[3] == ':' &&
            is_valid_ymd_date(std::string_view(start, 10u))) {
            ++cur_;
            while (cur_ < end_ && *cur_ != ' ' && *cur_ != '\t' && *cur_ != '\r' && *cur_ != '\n' && *cur_ != '#') ++cur_;
        }
        if (cur_ == start) return false;
        const std::string_view raw(start, static_cast<size_t>(cur_ - start));
        NodeKind kind = (raw == "true" || raw == "false") ? NodeKind::Bool : classify_rfc3339_temporal(raw);
        if (kind == NodeKind::Null) kind = classify_radix_or_relaxed_number(raw);
        if (kind == NodeKind::Null) return false;
        emit_.emit_leaf(kind, parent.tape_idx, koff, klen,
                        static_cast<uint32_t>(start - base_), static_cast<uint32_t>(raw.size()),
                        (kind == NodeKind::Bool) && (raw.size() == 4u));
        return true;
    }

    const char* const base_;
    const char* cur_;
    const char* const end_;
    RawTapeEmitter emit_;
    FastKeyDedupTable& dedup_;
    bool& saw_non_ascii_;
    flexser::detail::SmallStack<OpenFrame, 32> stack_;
    uint32_t next_scope_id_ = 0;
    bool dedup_init_ = false;
};

HWY_BEFORE_NAMESPACE();
namespace {

[[nodiscard]] constexpr bool is_clean_block_byte(char ch) noexcept {
    const auto b = static_cast<uint8_t>(ch);
    if (b == uint8_t('\n') || b == uint8_t(' ')) return true;
    if ((b >= uint8_t('A') && b <= uint8_t('Z')) ||
        (b >= uint8_t('a') && b <= uint8_t('z')) ||
        (b >= uint8_t('0') && b <= uint8_t('9'))) return true;
    return ch == '$' || ch == '(' || ch == ')' || ch == '+' || ch == '-' ||
           ch == '.' || ch == '/' || ch == ':' || ch == ';' || ch == '<' ||
           ch == '=' || ch == '_' || ch == '~';
}

[[nodiscard]] constexpr bool is_forbidden_block_ctrl(uint8_t b) noexcept {
    return (b < 0x20u && b != '\t' && b != '\n' && b != '\r') || b == 0x7Fu;
}

} // namespace

HWY_ATTR FLEXSER_AINLINE simd::BlockLineScan64 scan_block_lines64_inline(const char* first, size_t valid_len) noexcept {
    simd::BlockLineScan64 res{};
    alignas(64) uint8_t tail[64];
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(first);
    if (valid_len < 64u) {
        std::memset(tail, ' ', 64u);
        if (valid_len > 0u) std::memcpy(tail, first, valid_len);
        ptr = tail;
    }
#if HWY_TARGET == HWY_SCALAR
    res.clean_block = true;
    for (size_t i = 0; i < valid_len; ++i) {
        const uint8_t b = ptr[i];
        const uint64_t bit = uint64_t{1} << i;
        if (b == '\n') res.lf |= bit;
        else if (b == ':') res.colon |= bit;
        if (!is_clean_block_byte(static_cast<char>(b))) res.clean_block = false;
        if (b == '&' || b == '*' || b == '%' || b == '|' || b == '>' || b == '!' || b == '?')
            res.has_graph_or_block = true;
        if (b >= 0x80u) res.has_non_ascii = true;
        if (is_forbidden_block_ctrl(b)) res.has_bad_ctrl = true;
    }
#else
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);

    alignas(16) static constexpr auto kCleanLo = []() consteval {
        std::array<uint8_t, 16> tab{};
        for (unsigned lo = 0; lo < 16u; ++lo) {
            for (unsigned hi = 0; hi < 8u; ++hi) {
                if (is_clean_block_byte(static_cast<char>((hi << 4) | lo))) {
                    tab[lo] |= static_cast<uint8_t>(1u << hi);
                }
            }
        }
        return tab;
    }();
    const auto cl_lo = hn::LoadDup128(d, kCleanLo.data());
    const auto cl_hi = hn::Dup128VecFromValues(d, 1, 2, 4, 8, 16, 32, 64, 128, 0, 0, 0, 0, 0, 0, 0, 0);
    const auto v_0f  = hn::Set(d, 0x0Fu);
    const auto v_z   = hn::Zero(d);
    const auto v_lf  = hn::Set(d, uint8_t('\n'));
    const auto v_col = hn::Set(d, uint8_t(':'));

    alignas(16) static constexpr std::array<uint8_t, 16> kGraphTbl = {
        0xFF, '!', 0xFF, 0xFF, 0xFF, '%', '&', 0xFF,
        0xFF, 0xFF, '*', 0xFF, '|', 0xFF, '>', '?'
    };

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
            const auto tbl  = hn::LoadDup128(d, kGraphTbl.data());
            const auto v_20 = hn::Set(d, 0x20u);
            const auto v_09 = hn::Set(d, uint8_t('\t'));
            const auto v_0d = hn::Set(d, uint8_t('\r'));
            const auto v_7f = hn::Set(d, 0x7Fu);
            const auto v_80 = hn::Set(d, 0x80u);
            const auto any_bytes = hn::Or(hn::Or(v0, v1), hn::Or(v2, v3));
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
        const auto tbl  = hn::LoadDup128(d, kGraphTbl.data());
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


// ============================================================================
// 2. Single-Pass Indented-Block Fast Tape Driver (`- item` / `k: v`)
// ============================================================================
class IndentedBlockTapeDriver {
public:
    IndentedBlockTapeDriver(std::string_view input, TapeBuilder& tb, FastKeyDedupTable& dedup,
                            bool& out_non_ascii, Error& out_err)
        : input_(input), base_(input.data()), buf_end_(input.data() + input.size()),
          emit_(tb, (input.size() / 4u) + 16u), dedup_(dedup),
          saw_non_ascii_(out_non_ascii), err_(out_err) {}

    [[nodiscard]] HWY_ATTR FLEXSER_AINLINE FastBlockStatus run() {
        size_t line_start = 0;
        const size_t total = input_.size();
        bool prev_clean = true;
        uint64_t prev_colon = 0;

        for (size_t blk_off = 0; blk_off < total; blk_off += 64u) {
            const size_t valid = std::min<size_t>(64u, total - blk_off);
            const auto scan = scan_block_lines64_inline(base_ + blk_off, valid);
            if (!scan.clean_block) [[unlikely]] {
                if (scan.has_bad_ctrl) {
                    err_ = Error{ErrorCode::InvalidSyntax, blk_off, "forbidden control character in block stream"};
                    return FastBlockStatus::HardError;
                }
                if (scan.has_non_ascii) saw_non_ascii_ = true;
                if (scan.has_graph_or_block) return FastBlockStatus::Fallback;
            }

            uint64_t lines = scan.lf;
            if (scan.clean_block && prev_clean) [[likely]] {
                TapeNode* __restrict out_reg = emit_.out;
                while (lines != 0) {
                    const size_t rel_e = static_cast<size_t>(std::countr_zero(lines));
                    const size_t nl = blk_off + rel_e;
                    FastBlockStatus st;
                    if (line_start >= blk_off) [[likely]] {
                        st = process_clean_inblock_line(
                            out_reg, line_start, nl - line_start, scan.colon >> (line_start - blk_off));
                    } else if (nl - line_start <= 64u) [[likely]] {
                        const size_t prev_rem = blk_off - line_start;
                        const uint64_t col_st = (prev_colon >> (64u - prev_rem)) | (scan.colon << prev_rem);
                        st = process_clean_inblock_line(out_reg, line_start, nl - line_start, col_st);
                    } else {
                        emit_.out = out_reg;
                        st = process_line(base_ + line_start, base_ + nl);
                        out_reg = emit_.out;
                    }
                    if (st != FastBlockStatus::Ok) [[unlikely]] { emit_.out = out_reg; return st; }
                    line_start = nl + 1u;
                    lines &= lines - 1ULL;
                }
                emit_.out = out_reg;
            } else {
                while (lines != 0) {
                    const size_t nl = blk_off + static_cast<size_t>(std::countr_zero(lines));
                    const auto st = process_line(base_ + line_start, base_ + nl);
                    if (st != FastBlockStatus::Ok) [[unlikely]] return st;
                    line_start = nl + 1u;
                    lines &= lines - 1ULL;
                }
            }
            prev_clean = scan.clean_block;
            prev_colon = scan.colon;
        }
        if (line_start < total) {
            const auto st = process_line(base_ + line_start, buf_end_);
            if (st != FastBlockStatus::Ok) return st;
        }

        if (!root_started_) {
            emit_.emit_leaf(NodeKind::Null, 0u, 0u, 0u, 0u, 0u, false);
        } else {
            close_down_to(-1);
        }
        emit_.commit();
        return FastBlockStatus::Ok;
    }

private:
    struct alignas(64) Frame {
        uint32_t tape_idx;
        int16_t indent;
        uint8_t is_seq;
        bool has_pending_key;
        bool pending_key_arena;
        uint32_t pending_key_off;
        uint32_t pending_key_len;
        ScopeKeyGuard guard;
    };

    FLEXSER_AINLINE void flush_pending_null_to(TapeNode*& __restrict out_p, Frame& f) {
        f.has_pending_key = false;
        emit_.emit_leaf_to(out_p, NodeKind::Null, f.tape_idx, f.pending_key_off, f.pending_key_len,
                           f.pending_key_arena, f.pending_key_off, 0u, false, false);
    }

    [[nodiscard]] FLEXSER_AINLINE FastBlockStatus close_frames_above_to(
        TapeNode*& __restrict out_p, int target_indent, bool for_seq_dash) {
        while (!stack_.empty()) {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (target_indent > top.indent || (for_seq_dash && target_indent == top.indent)) {
                    return FastBlockStatus::Ok;
                }
                flush_pending_null_to(out_p, top);
            }
            if (top.indent > target_indent) {
                emit_.tape_base[top.tape_idx].val_or_end = emit_.cur_idx_at(out_p);
                (void)stack_.pop();
                continue;
            }
            if (top.indent == target_indent) {
                if (top.is_seq && !for_seq_dash) {
                    emit_.tape_base[top.tape_idx].val_or_end = emit_.cur_idx_at(out_p);
                    (void)stack_.pop();
                    continue;
                }
                return FastBlockStatus::Ok;
            }
            return FastBlockStatus::Fallback;
        }
        return FastBlockStatus::Ok;
    }

    void close_down_to(int min_indent) {
        while (!stack_.empty() && stack_.back().indent > min_indent) {
            Frame& top = stack_.back();
            if (top.has_pending_key) flush_pending_null_to(emit_.out, top);
            emit_.close_container(top.tape_idx);
            (void)stack_.pop();
        }
    }

    [[nodiscard]] FLEXSER_AINLINE FastBlockStatus open_frame_to(
        TapeNode*& __restrict out_p, bool is_seq, int indent, size_t off) {
        uint32_t parent_idx = 0u, koff = 0u, klen = 0u;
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
            err_ = Error{ErrorCode::DepthLimitExceeded, off, "block nesting depth exceeded"};
            return FastBlockStatus::HardError;
        }
        const uint32_t cidx = emit_.emit_container_to(
            out_p, is_seq ? NodeKind::Array : NodeKind::Object, parent_idx, koff, klen, karena);
        root_started_ = true;
        dst->tape_idx = cidx;
        dst->indent = static_cast<int16_t>(indent);
        dst->is_seq = is_seq ? 1u : 0u;
        dst->has_pending_key = false;
        dst->pending_key_arena = false;
        dst->pending_key_off = 0u;
        dst->pending_key_len = 0u;
        dst->guard.init(++next_scope_id_);
        return FastBlockStatus::Ok;
    }

    [[nodiscard]] FLEXSER_AINLINE FastBlockStatus register_unique_key(
        Frame& f, const char* key_src_ptr, std::string_view k) {
        const char* const end_guard = (k.data() >= base_ && k.data() <= buf_end_) ? buf_end_ : (k.data() + k.size());
        const auto st = f.guard.insert_unique(k.data(), k.size(), end_guard, dedup_, keys_initialized_, input_.size());
        if (st == FastBlockStatus::HardError) [[unlikely]] {
            err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key_src_ptr - base_),
                         "duplicate mapping key"};
        }
        return st;
    }

    [[nodiscard]] HWY_ATTR FLEXSER_AINLINE FastBlockStatus process_clean_inblock_line(
        TapeNode*& __restrict out_p, size_t line_start, size_t L, uint64_t col_line) {
        if (L == 0u) return FastBlockStatus::Ok;
        const char* const lp = base_ + line_start;
        const char* const end = lp + L;

        size_t ind = 0u;
        bool is_seq_dash = false;
        size_t cur_rel = 0u;

        if (*lp != ' ') {
            if (doc_ended_) [[unlikely]] return FastBlockStatus::Fallback;
            if (L >= 3u && (lp[0] == '-' || lp[0] == '.') && lp[1] == lp[0]) [[unlikely]] {
                emit_.out = out_p; const auto r = process_line(lp, end); out_p = emit_.out; return r;
            }
            is_seq_dash = (*lp == '-') && (L == 1u || lp[1] == ' ');
        } else {
            const uint32_t lead4 = (L >= 4u) ? flexser::detail::load_u32_le(lp) : 0u;
            if (lead4 == 0x20202020u && L > 4u && lp[4] != ' ') [[likely]] {
                if (doc_ended_) [[unlikely]] return FastBlockStatus::Fallback;
                ind = 4u; cur_rel = 4u;
                is_seq_dash = (lp[4] == '-') && (L == 5u || lp[5] == ' ');
            } else if (lead4 == flexser::detail::load_u32_le("  - ") && L > 4u) [[likely]] {
                if (doc_ended_) [[unlikely]] return FastBlockStatus::Fallback;
                ind = 2u; is_seq_dash = true; cur_rel = 4u;
                if (lp[4] == ' ') [[unlikely]] { do { ++cur_rel; } while (cur_rel < L && lp[cur_rel] == ' '); }
            } else {
                do { ++ind; } while (ind < L && lp[ind] == ' ');
                if (ind == L) return FastBlockStatus::Ok;
                if (doc_ended_) [[unlikely]] return FastBlockStatus::Fallback;
                is_seq_dash = (lp[ind] == '-') && (ind + 1u == L || lp[ind + 1u] == ' ');
                cur_rel = ind;
            }
        }

        const int indent = static_cast<int>(ind);
        if (root_started_) [[likely]] {
            const Frame& top0 = stack_.back();
            if (!(!is_seq_dash && top0.indent == indent && !top0.is_seq && !top0.has_pending_key)) {
                const auto cst = close_frames_above_to(out_p, indent, is_seq_dash);
                if (cst != FastBlockStatus::Ok) [[unlikely]] return cst;
                if (stack_.empty()) [[unlikely]] return FastBlockStatus::Fallback;
            }
        }

        if (is_seq_dash) {
            if (!root_started_) {
                const auto ost = open_frame_to(out_p, true, indent, line_start + ind);
                if (ost != FastBlockStatus::Ok) return ost;
            } else {
                Frame& top = stack_.back();
                if (top.has_pending_key) {
                    if (indent < top.indent) return FastBlockStatus::Fallback;
                    const auto ost = open_frame_to(out_p, true, indent, line_start + ind);
                    if (ost != FastBlockStatus::Ok) return ost;
                } else if (!top.is_seq || top.indent != indent) [[unlikely]] {
                    return FastBlockStatus::Fallback;
                }
            }
            if (cur_rel <= ind) {
                cur_rel = ind + 1u;
                while (cur_rel < L && lp[cur_rel] == ' ') ++cur_rel;
            }
            if (cur_rel == L) [[unlikely]] return FastBlockStatus::Fallback;
            if (lp[cur_rel] == '-' && (cur_rel + 1u == L || lp[cur_rel + 1u] == ' ')) [[unlikely]] {
                return FastBlockStatus::Fallback;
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
                const NodeKind kind = classify_yaml_core_scalar(std::string_view(base_ + voff, vlen));
                *out_p++ = TapeNode::make_fast_leaf(kind, stack_.back().tape_idx, 0u, 0u, voff, vlen,
                                                    (kind == NodeKind::Bool) && (vlen == 4u), false, false);
                return FastBlockStatus::Ok;
            }
            emit_.out = out_p; const auto r = process_line(lp, end); out_p = emit_.out; return r;
        }

        const size_t c_rel = static_cast<size_t>(std::countr_zero(cols));
        if (c_rel == cur_rel) [[unlikely]] return FastBlockStatus::Fallback;
        if (c_rel + 1u < L && lp[c_rel + 1u] != ' ') [[unlikely]] {
            emit_.out = out_p; const auto r = process_line(lp, end); out_p = emit_.out; return r;
        }

        size_t key_end_rel = c_rel;
        if (lp[c_rel - 1u] == ' ') [[unlikely]] {
            do { --key_end_rel; } while (key_end_rel > cur_rel && lp[key_end_rel - 1u] == ' ');
        }
        const uint32_t koff = static_cast<uint32_t>(line_start + cur_rel);
        const uint32_t klen = static_cast<uint32_t>(key_end_rel - cur_rel);
        const char* const kptr = lp + cur_rel;
        if ((klen == 2u && kptr[0] == '<' && kptr[1] == '<') || (klen == 1u && kptr[0] == '-')) [[unlikely]] {
            return FastBlockStatus::Fallback;
        }

        if (is_seq_dash) {
            const auto ost = open_frame_to(out_p, false, static_cast<int>(cur_rel), koff);
            if (ost != FastBlockStatus::Ok) [[unlikely]] return ost;
        } else if (!root_started_) [[unlikely]] {
            const auto ost = open_frame_to(out_p, false, indent, koff);
            if (ost != FastBlockStatus::Ok) return ost;
        } else {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (indent <= top.indent) return FastBlockStatus::Fallback;
                const auto ost = open_frame_to(out_p, false, indent, koff);
                if (ost != FastBlockStatus::Ok) return ost;
            } else if (top.is_seq || top.indent != indent) [[unlikely]] {
                return FastBlockStatus::Fallback;
            }
        }

        Frame& top = stack_.back();
        const auto kst = top.guard.insert_unique(kptr, klen, buf_end_, dedup_, keys_initialized_, input_.size());
        if (kst == FastBlockStatus::HardError) [[unlikely]] {
            err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(kptr - base_), "duplicate mapping key"};
        }
        if (kst != FastBlockStatus::Ok) [[unlikely]] return kst;

        size_t vs = c_rel + 2u;
        if (vs < L && lp[vs] != ' ' && lp[L - 1u] != ' ') [[likely]] {
            const uint32_t voff = static_cast<uint32_t>(line_start + vs);
            const uint32_t vlen = static_cast<uint32_t>(L - vs);
            if (vlen == 1u && base_[voff] == '-') [[unlikely]] {
                err_ = Error{ErrorCode::InvalidSyntax, voff, "'-' marker cannot be an inline plain scalar"};
                return FastBlockStatus::HardError;
            }
            const NodeKind kind = classify_yaml_core_scalar(std::string_view(base_ + voff, vlen));
            *out_p++ = TapeNode::make_fast_leaf(kind, top.tape_idx, koff, klen, voff, vlen,
                                                (kind == NodeKind::Bool) && (vlen == 4u), false, false);
            return FastBlockStatus::Ok;
        }

        while (vs < L && lp[vs] == ' ') ++vs;
        if (vs >= L) {
            top.has_pending_key = true;
            top.pending_key_off = koff;
            top.pending_key_len = klen;
            top.pending_key_arena = false;
            return FastBlockStatus::Ok;
        }
        size_t ve = L;
        while (ve > vs && lp[ve - 1u] == ' ') --ve;
        const uint32_t voff = static_cast<uint32_t>(line_start + vs);
        const uint32_t vlen = static_cast<uint32_t>(ve - vs);
        if (vlen == 1u && base_[voff] == '-') [[unlikely]] {
            err_ = Error{ErrorCode::InvalidSyntax, voff, "'-' marker cannot be an inline plain scalar"};
            return FastBlockStatus::HardError;
        }
        const NodeKind kind = classify_yaml_core_scalar(std::string_view(base_ + voff, vlen));
        *out_p++ = TapeNode::make_fast_leaf(kind, top.tape_idx, koff, klen, voff, vlen,
                                            (kind == NodeKind::Bool) && (vlen == 4u), false, false);
        return FastBlockStatus::Ok;
    }

    [[nodiscard]] static bool parse_clean_quoted(
        const char* base, const char*& p, const char* line_end,
        uint32_t& out_off, uint32_t& out_len, std::string_view& out_sv) noexcept {
        if (*p != '"' && *p != '\'') return false;
        const char q = *p++;
        const char* const start = p;
        for (; p < line_end; ++p) {
            const char c = *p;
            if (c == '\\' && q == '"') return false;
            if (c == q) {
                if (q == '\'' && p + 1 < line_end && p[1] == '\'') return false;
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
            if (raw[i] == '#' && (i == 0 || block_ws(raw[i - 1u]))) {
                raw = raw.substr(0, i);
                break;
            }
        }
        while (!raw.empty() && block_ws(raw.back())) raw.remove_suffix(1u);
        return raw;
    }

    [[nodiscard]] FastBlockStatus emit_dirty_value(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, const char* vp, const char* line_end) {
        while (vp < line_end && block_ws(*vp)) ++vp;
        if (vp >= line_end || *vp == '#') {
            emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, static_cast<uint32_t>(vp - base_), 0u, false);
            return FastBlockStatus::Ok;
        }
        if (*vp == '[' || *vp == '{' || *vp == '@' || *vp == '`') return FastBlockStatus::Fallback;
        if (*vp == '"' || *vp == '\'') {
            const char* p = vp;
            uint32_t voff = 0, vlen = 0;
            std::string_view dummy;
            if (!parse_clean_quoted(base_, p, line_end, voff, vlen, dummy)) return FastBlockStatus::Fallback;
            while (p < line_end && block_ws(*p)) ++p;
            if (p < line_end && *p != '#') return FastBlockStatus::Fallback;
            emit_.emit_leaf(NodeKind::String, parent_idx, koff, klen, voff, vlen, false);
            return FastBlockStatus::Ok;
        }
        const std::string_view val = strip_comment_and_rtrim(vp, line_end);
        if (val.empty()) {
            emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, static_cast<uint32_t>(vp - base_), 0u, false);
            return FastBlockStatus::Ok;
        }
        if (val == "-") {
            err_ = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(vp - base_),
                         "'-' marker cannot be an inline plain scalar"};
            return FastBlockStatus::HardError;
        }
        for (size_t i = 0; i < val.size(); ++i) {
            const char ch = val[i];
            if (ch == '[' || ch == ']' || ch == '{' || ch == '}' || ch == ',') return FastBlockStatus::Fallback;
            if (ch == ':' && (i + 1u == val.size() || block_ws(val[i + 1u]))) return FastBlockStatus::Fallback;
        }
        const NodeKind kind = classify_yaml_core_scalar(val);
        emit_.emit_leaf(kind, parent_idx, koff, klen,
                        static_cast<uint32_t>(val.data() - base_), static_cast<uint32_t>(val.size()),
                        (kind == NodeKind::Bool) && (val.size() == 4u));
        return FastBlockStatus::Ok;
    }

    [[nodiscard]] FastBlockStatus try_parse_dirty_head(
        const char* pos, const char* line_end,
        uint32_t& out_koff, uint32_t& out_klen, std::string_view& out_ksv,
        const char*& out_after_colon, bool& is_mapping) noexcept {
        is_mapping = false;
        if (*pos == '"' || *pos == '\'') {
            const char* p = pos;
            if (!parse_clean_quoted(base_, p, line_end, out_koff, out_klen, out_ksv)) return FastBlockStatus::Fallback;
            while (p < line_end && block_ws(*p)) ++p;
            if (p < line_end && *p == ':' && (p + 1 == line_end || block_ws(p[1]))) {
                is_mapping = true;
                out_after_colon = p + 1;
            }
            return FastBlockStatus::Ok;
        }
        for (const char* p = pos; p < line_end; ++p) {
            const char c = *p;
            if (c == '#' && p > pos && block_ws(p[-1])) break;
            if (c == '[' || c == ']' || c == '{' || c == '}') return FastBlockStatus::Fallback;
            if (c == ':' && (p + 1 == line_end || block_ws(p[1]))) {
                const std::string_view trimmed = num::trim_ascii(std::string_view(pos, static_cast<size_t>(p - pos)));
                if (trimmed.empty() || trimmed == "-" || trimmed == "<<") return FastBlockStatus::Fallback;
                out_koff = static_cast<uint32_t>(trimmed.data() - base_);
                out_klen = static_cast<uint32_t>(trimmed.size());
                out_ksv = trimmed;
                out_after_colon = p + 1;
                is_mapping = true;
                return FastBlockStatus::Ok;
            }
        }
        return FastBlockStatus::Ok;
    }

    [[nodiscard]] FastBlockStatus emit_dirty_mapping_entry(
        const char* key_ptr, uint32_t koff, uint32_t klen,
        std::string_view ksv, const char* after_col, const char* line_end) {
        Frame& top = stack_.back();
        const auto kst = register_unique_key(top, key_ptr, ksv);
        if (kst != FastBlockStatus::Ok) return kst;
        const char* vp = after_col;
        while (vp < line_end && block_ws(*vp)) ++vp;
        if (vp == line_end || *vp == '#') {
            top.has_pending_key = true;
            top.pending_key_off = koff;
            top.pending_key_len = klen;
            top.pending_key_arena = false;
            return FastBlockStatus::Ok;
        }
        return emit_dirty_value(top.tape_idx, koff, klen, vp, line_end);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD FastBlockStatus process_line(const char* start, const char* end) {
        if (end > start && end[-1] == '\r') --end;
        const char* pos = start;
        while (pos < end && *pos == ' ') ++pos;
        if (pos == end || *pos == '#') return FastBlockStatus::Ok;
        if (*pos == '\t') return FastBlockStatus::Fallback;

        const int indent = static_cast<int>(pos - start);
        if (indent == 0 && end - pos >= 3 && (pos[0] == '-' || pos[0] == '.')) {
            if ((std::memcmp(pos, "---", 3) == 0 || std::memcmp(pos, "...", 3) == 0) &&
                (end - pos == 3 || block_ws(pos[3]))) {
                if (doc_ended_) return FastBlockStatus::Fallback;
                const char* rem = pos + 3;
                while (rem < end && block_ws(*rem)) ++rem;
                if (rem < end && *rem != '#') return FastBlockStatus::Fallback;
                if (pos[0] == '-') return root_started_ ? FastBlockStatus::Fallback : FastBlockStatus::Ok;
                doc_ended_ = true;
                close_down_to(-1);
                return FastBlockStatus::Ok;
            }
        }
        if (doc_ended_) return FastBlockStatus::Fallback;

        const bool is_seq_dash = (*pos == '-') && (pos + 1 == end || block_ws(pos[1]));
        if (root_started_) {
            const auto cst = close_frames_above_to(emit_.out, indent, is_seq_dash);
            if (cst != FastBlockStatus::Ok) return cst;
            if (stack_.empty()) return FastBlockStatus::Fallback;
        }

        if (is_seq_dash) {
            if (!root_started_) {
                const auto ost = open_frame_to(emit_.out, true, indent, static_cast<size_t>(pos - base_));
                if (ost != FastBlockStatus::Ok) return ost;
            } else {
                Frame& top = stack_.back();
                if (top.has_pending_key) {
                    if (indent < top.indent) return FastBlockStatus::Fallback;
                    const auto ost = open_frame_to(emit_.out, true, indent, static_cast<size_t>(pos - base_));
                    if (ost != FastBlockStatus::Ok) return ost;
                } else if (!top.is_seq || top.indent != indent) {
                    return FastBlockStatus::Fallback;
                }
            }
            const char* item_pos = pos + 1;
            while (item_pos < end && *item_pos == ' ') ++item_pos;
            if (item_pos == end || *item_pos == '#' || *item_pos == '\t') return FastBlockStatus::Fallback;
            if (*item_pos == '-' && (item_pos + 1 == end || block_ws(item_pos[1]))) return FastBlockStatus::Fallback;

            uint32_t koff = 0, klen = 0;
            bool is_map = false;
            std::string_view ksv;
            const char* after_col = nullptr;
            const auto mst = try_parse_dirty_head(item_pos, end, koff, klen, ksv, after_col, is_map);
            if (mst != FastBlockStatus::Ok) return mst;
            if (is_map) {
                const auto ost = open_frame_to(emit_.out, false, static_cast<int>(item_pos - start),
                                               static_cast<size_t>(item_pos - base_));
                if (ost != FastBlockStatus::Ok) return ost;
                return emit_dirty_mapping_entry(item_pos, koff, klen, ksv, after_col, end);
            }
            return emit_dirty_value(stack_.back().tape_idx, 0u, 0u, item_pos, end);
        }

        uint32_t koff = 0, klen = 0;
        bool is_map = false;
        std::string_view ksv;
        const char* after_col = nullptr;
        const auto mst = try_parse_dirty_head(pos, end, koff, klen, ksv, after_col, is_map);
        if (mst != FastBlockStatus::Ok) return mst;
        if (!is_map) return FastBlockStatus::Fallback;

        if (!root_started_) {
            const auto ost = open_frame_to(emit_.out, false, indent, static_cast<size_t>(pos - base_));
            if (ost != FastBlockStatus::Ok) return ost;
        } else {
            Frame& top = stack_.back();
            if (top.has_pending_key) {
                if (indent <= top.indent) return FastBlockStatus::Fallback;
                const auto ost = open_frame_to(emit_.out, false, indent, static_cast<size_t>(pos - base_));
                if (ost != FastBlockStatus::Ok) return ost;
            } else if (top.is_seq || top.indent != indent) {
                return FastBlockStatus::Fallback;
            }
        }
        return emit_dirty_mapping_entry(pos, koff, klen, ksv, after_col, end);
    }

    std::string_view input_;
    const char* base_ = nullptr;
    const char* buf_end_ = nullptr;
    RawTapeEmitter emit_;
    FastKeyDedupTable& dedup_;
    bool& saw_non_ascii_;
    Error& err_;
    flexser::detail::SmallStack<Frame, 16> stack_;
    uint32_t next_scope_id_ = 0;
    bool keys_initialized_ = false;
    bool root_started_ = false;
    bool doc_ended_ = false;
};

HWY_AFTER_NAMESPACE();

} // namespace

bool try_parse_sectioned_table_tape(
    std::string_view sv, TapeBuilder& tb, FastKeyDedupTable& dedup, bool& out_non_ascii) {
    return SectionedTableTapeDriver(sv, tb, dedup, out_non_ascii).run();
}

FastBlockStatus try_parse_indented_block_tape(
    std::string_view sv, TapeBuilder& tb, FastKeyDedupTable& dedup, bool& out_non_ascii, Error& out_err) {
    return IndentedBlockTapeDriver(sv, tb, dedup, out_non_ascii, out_err).run();
}

} // namespace flexser::core

namespace flexser::simd {
BlockLineScan64 scan_block_lines64(const char* first, size_t valid_len) noexcept {
    return flexser::core::scan_block_lines64_inline(first, valid_len);
}
} // namespace flexser::simd
