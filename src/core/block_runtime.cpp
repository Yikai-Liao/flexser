// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/block_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace flexser::simd {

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

HWY_ATTR BlockLineScan64 scan_block_lines64(const char* first, size_t valid_len) noexcept {
    BlockLineScan64 res{};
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
        const char ch = static_cast<char>(b);
        if (ch == '\n') res.lf |= (uint64_t{1} << i);
        if (ch == ':') res.colon |= (uint64_t{1} << i);
        if (!is_clean_block_byte(ch)) res.clean_block = false;
        if (ch == '!' || ch == '%' || ch == '&' || ch == '*' || ch == '|' || ch == '>' || ch == '?')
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

        res.lf = mask_bits_4x16(d, hn::Eq(v0, v_lf), hn::Eq(v1, v_lf), hn::Eq(v2, v_lf), hn::Eq(v3, v_lf));
        auto dirty_mask = [&](auto v) __attribute__((always_inline)) {
            const auto ok = hn::And(hn::TableLookupBytes(cl_lo, hn::And(v, v_0f)),
                                    hn::TableLookupBytes(cl_hi, hn::ShiftRight<4>(v)));
            return hn::Eq(ok, v_z);
        };
        const auto d_any = hn::Or(hn::Or(dirty_mask(v0), dirty_mask(v1)),
                                  hn::Or(dirty_mask(v2), dirty_mask(v3)));
        if (hn::AllFalse(d, d_any)) [[likely]] {
            res.clean_block = true;
            res.colon = mask_bits_4x16(d, hn::Eq(v0, v_col), hn::Eq(v1, v_col), hn::Eq(v2, v_col), hn::Eq(v3, v_col));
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
            res.lf |= mask_bits_u64(d, hn::Eq(v, v_lf)) << off;
            res.colon |= mask_bits_u64(d, hn::Eq(v, v_col)) << off;
            const auto ok = hn::And(hn::TableLookupBytes(cl_lo, hn::And(v, v_0f)),
                                    hn::TableLookupBytes(cl_hi, hn::ShiftRight<4>(v)));
            any_dirty = hn::Or(any_dirty, hn::Eq(ok, v_z));
        }
        if (hn::AllFalse(d, any_dirty)) [[likely]] {
            res.clean_block = true;
        } else {
            auto any_bytes = hn::Zero(d);
            auto any_graph = hn::MaskFalse(d);
            auto any_bad   = hn::MaskFalse(d);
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

HWY_ATTR size_t find_forbidden_block_ctrl(const char* buf, size_t len) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_20 = hn::Set(d, 0x20u);
    const auto v_09 = hn::Set(d, uint8_t('\t'));
    const auto v_0a = hn::Set(d, uint8_t('\n'));
    const auto v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_7f = hn::Set(d, 0x7Fu);
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        const auto ws = hn::Or(hn::Eq(v, v_0a), hn::Or(hn::Eq(v, v_09), hn::Eq(v, v_0d)));
        const auto bad = hn::Or(hn::Eq(v, v_7f), hn::AndNot(ws, hn::Lt(v, v_20)));
        if (!hn::AllFalse(d, bad)) [[unlikely]] {
            return i + hn::FindKnownFirstTrue(d, bad);
        }
        i += N;
    }
#endif
    for (; i < len; ++i) {
        if (is_forbidden_block_ctrl(static_cast<uint8_t>(buf[i]))) [[unlikely]] return i;
    }
    return len;
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::simd

namespace flexser::core {

namespace {
[[nodiscard]] const OverflowSpan* find_ov(const PodBuffer<OverflowSpan>& ovs, uint32_t idx) noexcept {
    if (ovs.empty()) return nullptr;
    const OverflowSpan* b = ovs.data();
    const OverflowSpan* e = b + ovs.size();
    const auto* it = std::lower_bound(
        b, e, idx, [](const OverflowSpan& s, uint32_t target) { return s.node_idx < target; });
    return (it != e && it->node_idx == idx) ? it : nullptr;
}
} // namespace

uint32_t RawTapeEmitter::resolve_key_len(uint32_t idx) const noexcept {
    const uint32_t kl = tape_base[idx].raw_key_len();
    if (kl != TapeNode::kKeySentinel) [[likely]] return kl;
    const auto* ov = find_ov(tb.overflows(), idx);
    return ov ? ov->key_len : 0u;
}

uint32_t RawTapeEmitter::resolve_val_len(uint32_t idx) const noexcept {
    const uint32_t vl = tape_base[idx].raw_val_len();
    if (vl != TapeNode::kValSentinel) [[likely]] return vl;
    const auto* ov = find_ov(tb.overflows(), idx);
    return ov ? ov->val_len : 0u;
}

std::string_view RawTapeEmitter::node_key_view(uint32_t idx, const char* input_base) const noexcept {
    const TapeNode& n = tape_base[idx];
    const uint32_t klen = resolve_key_len(idx);
    if (klen == 0u) return {};
    const char* p = n.has_key_in_arena() ? (tb.arena().base() + n.key_or_len) : (input_base + n.key_or_len);
    return std::string_view(p, klen);
}

bool RawTapeEmitter::has_open_child_key(
    uint32_t open_obj_idx, std::string_view key, const char* input_base) const noexcept {
    const uint32_t end = cur_idx();
    const size_t tlen = key.size();
    uint32_t cur = open_obj_idx + 1u;
    while (cur < end) {
        const TapeNode& cn = tape_base[cur];
        if (cn.might_match_key_len(tlen) && flexser::detail::fast_eq(node_key_view(cur, input_base), key)) {
            return true;
        }
        cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
    }
    return false;
}

bool RawTapeEmitter::clone_subtree(
    uint32_t src_idx, uint32_t new_parent_idx,
    uint32_t koff, uint32_t klen, bool karena,
    size_t& byte_budget, uint32_t* out_cloned_idx) {
    const uint32_t src_end = tape_base[src_idx].is_container() ? tape_base[src_idx].val_or_end : (src_idx + 1u);
    const uint32_t count = src_end - src_idx;
    const size_t charge = static_cast<size_t>(count) * sizeof(TapeNode);
    if (charge > byte_budget) [[unlikely]] return false;
    byte_budget -= charge;

    ensure_extra(count);
    const uint32_t dst_start = cur_idx();
    if (out_cloned_idx) *out_cloned_idx = dst_start;
    const uint32_t delta = dst_start - src_idx;

    const TapeNode src_root = tape_base[src_idx];
    const uint32_t kp = (klen > TapeNode::kMaxFastKey) ? TapeNode::kKeySentinel : klen;
    if (src_root.is_container()) {
        if (kp == TapeNode::kKeySentinel || src_root.raw_val_len() == TapeNode::kValSentinel) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{dst_start, klen, resolve_val_len(src_idx)});
        }
        *out++ = TapeNode::make_container(
            src_root.kind(), new_parent_idx, koff, kp, src_root.val_or_end + delta,
            karena, src_root.has_attrs(), src_root.raw_val_len(), src_root.has_arena_attrs());
    } else {
        const uint32_t vp = src_root.raw_val_len();
        if (kp == TapeNode::kKeySentinel || vp == TapeNode::kValSentinel) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{dst_start, klen, resolve_val_len(src_idx)});
        }
        *out++ = TapeNode::make_fast_leaf(
            src_root.kind(), new_parent_idx, koff, kp,
            src_root.val_or_end, vp, src_root.bool_val(), karena, src_root.has_val_in_arena());
    }

    for (uint32_t i = 1u; i < count; ++i) {
        const uint32_t s_i = src_idx + i;
        const uint32_t d_i = dst_start + i;
        TapeNode cn = tape_base[s_i];
        cn.parent += delta;
        if (cn.is_container()) cn.val_or_end += delta;
        if (cn.has_len_overflow()) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{d_i, resolve_key_len(s_i), resolve_val_len(s_i)});
        }
        *out++ = cn;
    }
    return true;
}

bool RawTapeEmitter::merge_object_children(
    uint32_t src_obj_idx, uint32_t open_dst_obj_idx,
    ScopeKeyGuard& dst_guard, FastKeyDedupTable& dedup, bool& dedup_init,
    const char* input_base, const char* input_end,
    size_t hint_bytes, size_t& byte_budget) {
    if (tape_base[src_obj_idx].kind() != NodeKind::Object) return false;
    const uint32_t src_end = tape_base[src_obj_idx].val_or_end;
    uint32_t cur = src_obj_idx + 1u;
    while (cur < src_end) {
        const TapeNode cn = tape_base[cur];
        const uint32_t next_cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
        const uint32_t klen = resolve_key_len(cur);
        const bool karena = cn.has_key_in_arena();
        const uint32_t koff = cn.key_or_len;
        const char* kptr = karena ? (tb.arena().base() + koff) : (input_base + koff);
        const char* kend_guard = karena ? (tb.arena().base() + tb.arena().size()) : input_end;
        const std::string_view ksv(kptr, klen);
        bool exists = dst_guard.contains(kptr, klen, kend_guard, dedup);
        if (exists && klen > 8u) {
            exists = has_open_child_key(open_dst_obj_idx, ksv, input_base);
        }
        if (!exists) {
            (void)dst_guard.insert_unique(kptr, klen, kend_guard, dedup, dedup_init, hint_bytes);
            if (!clone_subtree(cur, open_dst_obj_idx, koff, klen, karena, byte_budget)) return false;
        }
        cur = next_cur;
    }
    return true;
}

void RawTapeEmitter::promote_to_staging(
    CoreStagingTree& tree, uint32_t root_tape_idx,
    PodBuffer<uint32_t>& tape_to_staging) {
    const uint32_t total = cur_idx();
    tape_to_staging.clear();
    tape_to_staging.reserve(total + 1u);
    tape_to_staging.set_size(total);
    tape_to_staging[0] = 0u;
    if (root_tape_idx < total) tape_to_staging[root_tape_idx] = 0u;

    for (uint32_t idx = root_tape_idx + 1u; idx < total; ++idx) {
        const TapeNode& n = tape_base[idx];
        const uint32_t klen = resolve_key_len(idx);
        const StagingToken ktok{n.key_or_len, klen, n.has_key_in_arena()};
        const uint32_t pid = tape_to_staging[n.parent];
        const uint32_t sid = tree.append_child(pid, ktok, n.kind());
        tape_to_staging[idx] = sid;
        if (!n.is_container()) {
            StagingNode& sn = tree.nodes()[sid];
            const uint32_t vlen = resolve_val_len(idx);
            if (n.kind() == NodeKind::Bool && vlen == 0u) {
                const StagingToken bt = tree.stored_token(n.bool_val() ? "true" : "false");
                sn.value = bt.offset;
                sn.value_size = bt.size;
                sn.flags |= StagingNode::ValueInArena;
            } else {
                sn.value = n.val_or_end;
                sn.value_size = vlen;
                if (n.has_val_in_arena()) sn.flags |= StagingNode::ValueInArena;
            }
        }
    }
    tb.overflows().clear();
    tb.nodes().set_size(1u);
    tape_base = tb.nodes().data();
    out = tape_base + 1u;
    cap_end = tape_base + tb.nodes().capacity();
}

} // namespace flexser::core
