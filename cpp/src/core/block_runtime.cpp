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

[[nodiscard]] constexpr bool is_forbidden_block_ctrl(uint8_t b) noexcept {
    return (b < 0x20u && b != '\t' && b != '\n' && b != '\r') || b == 0x7Fu;
}

} // namespace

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


} // namespace flexser::core
