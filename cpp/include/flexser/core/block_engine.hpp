// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/block_engine.hpp — Format-Agnostic Block, Section & Tape DAG Primitives
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. ScopeKeyGuard: 4-slot 64-bit SWAR inline key deduplication with
//          automatic promotion to FastKeyDedupTable for O(1) duplicate checks.
//       2. RawTapeEmitter: bounds-checked pre-reserved TapeNode* writer with
//          zero-recursion flat subtree cloning (clone_subtree), priority-aware
//          mapping inheritance (merge_object_children), and linear mid-stream
//          promotion to CoreStagingTree (promote_to_staging) when non-contiguous
//          section reopening occurs.
//   - Caller obligations: Format grammars (TOML, YAML, INI, KDL, HCL) drive
//     their own lexical/structural rules and invoke ScopeKeyGuard /
//     RawTapeEmitter / shape_cache.hpp primitives directly.
//   - Failure semantics: Clone/merge operations enforce explicit byte budgets
//     against exponential DAG expansion and return false on overflow.
// ============================================================================

#include "document.hpp"
#include "shape_cache.hpp"
#include "simd_scan.hpp"
#include "staging.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace flexser::core {

enum class KeyCheckResult : uint8_t {
    Unique = 0,
    DuplicateExact = 1,
    PossibleLongDuplicate = 2,
};

struct ScopeKeyGuard {
    static constexpr uint8_t kPromoted = 5u;
    uint32_t scope_id = 0u;
    uint8_t inline_cnt = 0u;
    uint64_t inline_kw[4]{};

    constexpr void init(uint32_t sid, bool force_hashed = false) noexcept {
        scope_id = sid;
        inline_cnt = force_hashed ? kPromoted : 0u;
    }

    [[nodiscard]] FLEXSER_AINLINE bool contains(
        const char* kptr, size_t klen, const char* end_guard,
        const FastKeyDedupTable& table) const noexcept {
        if (inline_cnt == kPromoted) {
            return table.contains_key(scope_id, kptr, klen, end_guard);
        }
        if (klen > 7u || inline_cnt == 0u) return false;
        const uint64_t raw = (static_cast<size_t>(end_guard - kptr) >= 8u)
            ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
            : flexser::detail::pack_first8(kptr, klen);
        const uint64_t kw = (raw << 8) | static_cast<uint64_t>(klen);
        for (uint8_t i = 0; i < inline_cnt; ++i) {
            if (inline_kw[i] == kw) return true;
        }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE KeyCheckResult insert_unique(
        const char* kptr, size_t klen, const char* end_guard,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (inline_cnt == kPromoted) {
            if (!table.insert_unique(scope_id, kptr, klen, end_guard)) [[unlikely]] {
                return (klen <= 8u) ? KeyCheckResult::DuplicateExact
                                    : KeyCheckResult::PossibleLongDuplicate;
            }
            return KeyCheckResult::Unique;
        }
        if (inline_cnt < 4u && klen <= 7u) [[likely]] {
            const uint64_t raw = (static_cast<size_t>(end_guard - kptr) >= 8u)
                ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
                : flexser::detail::pack_first8(kptr, klen);
            const uint64_t kw = (raw << 8) | static_cast<uint64_t>(klen);
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                if (inline_kw[i] == kw) [[unlikely]] return KeyCheckResult::DuplicateExact;
            }
            inline_kw[inline_cnt++] = kw;
            return KeyCheckResult::Unique;
        }
        return insert_unique_cold(kptr, klen, end_guard, table, table_initialized, hint_input_bytes);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD KeyCheckResult insert_unique_cold(
        const char* kptr, size_t klen, const char* end_guard,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (!table_initialized) {
            table_initialized = true;
            table.reset(std::max<size_t>(256u, std::bit_ceil((hint_input_bytes / 16u) + 64u)));
        }
        if (inline_cnt < kPromoted) {
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                const uint64_t kw = inline_kw[i];
                const size_t ilen = static_cast<size_t>(kw & 0xFFu);
                char kbuf[8];
                const uint64_t raw = kw >> 8;
                std::memcpy(kbuf, &raw, 8u);
                (void)table.insert_unique(scope_id, kbuf, ilen, kbuf + 8u);
            }
            inline_cnt = kPromoted;
        }
        if (!table.insert_unique(scope_id, kptr, klen, end_guard)) [[unlikely]] {
            return (klen <= 8u) ? KeyCheckResult::DuplicateExact
                                : KeyCheckResult::PossibleLongDuplicate;
        }
        return KeyCheckResult::Unique;
    }
};

struct RawTapeEmitter {
    TapeBuilder& tb;
    TapeNode* tape_base = nullptr;
    TapeNode* out = nullptr;
    TapeNode* cap_end = nullptr;

    explicit RawTapeEmitter(TapeBuilder& builder, size_t initial_extra)
        : tb(builder) {
        out = tb.reserve_raw_batch(initial_extra);
        tape_base = tb.nodes().data();
        cap_end = tape_base + tb.nodes().capacity();
    }

    FLEXSER_NOINLINE_COLD void grow_extra(size_t extra) {
        tb.commit_raw_batch(out);
        const size_t step = std::max<size_t>(extra, (tb.nodes().size() >> 1) + 128u);
        out = tb.reserve_raw_batch(step);
        tape_base = tb.nodes().data();
        cap_end = tape_base + tb.nodes().capacity();
    }

    FLEXSER_AINLINE void ensure_extra(size_t extra = 1u) {
        if (static_cast<size_t>(cap_end - out) < extra) [[unlikely]] {
            grow_extra(extra);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_idx() const noexcept {
        return static_cast<uint32_t>(out - tape_base);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena = false) {
        ensure_extra(1u);
        const auto idx = static_cast<uint32_t>(out - tape_base);
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, karena);
        return idx;
    }

    FLEXSER_AINLINE uint32_t emit_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        ensure_extra(1u);
        const auto idx = static_cast<uint32_t>(out - tape_base);
        uint32_t kp = klen;
        uint32_t vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, kp, voff, vp, btrue, karena, varena);
        return idx;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena = false) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base);
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out_p++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, karena);
        return idx;
    }

    FLEXSER_AINLINE void emit_leaf_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base);
        uint32_t kp = klen;
        uint32_t vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out_p++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, kp, voff, vp, btrue, karena, varena);
    }

    FLEXSER_AINLINE void close_container_to(const TapeNode* out_p, uint32_t container_idx) noexcept {
        tape_base[container_idx].val_or_end = static_cast<uint32_t>(out_p - tape_base);
    }

    FLEXSER_AINLINE void close_container(uint32_t container_idx) noexcept {
        tape_base[container_idx].val_or_end = cur_idx();
    }

    FLEXSER_AINLINE void finish() noexcept {
        tb.commit_raw_batch(out);
        tb.finish();
    }

    [[nodiscard]] uint32_t resolve_key_len(uint32_t idx) const noexcept;
    [[nodiscard]] uint32_t resolve_val_len(uint32_t idx) const noexcept;
    [[nodiscard]] std::string_view node_key_view(uint32_t idx, const char* input_base) const noexcept;
    [[nodiscard]] bool has_open_child_key(uint32_t open_obj_idx, std::string_view key, const char* input_base) const noexcept;

    [[nodiscard]] bool clone_subtree(
        uint32_t src_idx, uint32_t new_parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        size_t& byte_budget, uint32_t* out_cloned_idx = nullptr);

    [[nodiscard]] bool merge_object_children(
        uint32_t src_obj_idx, uint32_t open_dst_obj_idx,
        ScopeKeyGuard& dst_guard, FastKeyDedupTable& dedup, bool& dedup_init,
        const char* input_base, const char* input_end,
        size_t hint_bytes, size_t& byte_budget);

    void promote_to_staging(
        CoreStagingTree& tree, uint32_t root_tape_idx,
        PodBuffer<uint32_t>& tape_to_staging);
};

} // namespace flexser::core
