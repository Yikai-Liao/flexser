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
//          zero-recursion flat subtree cloning (clone_subtree) and priority-aware
//          mapping inheritance (merge_object_children).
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
        uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const char* src_end, const StringArena& arena,
        const FastKeyDedupTable& table) const noexcept {
        if (inline_cnt == kPromoted) {
            return table.contains_key(scope_id, koff, klen, karena, src_base, src_end, arena);
        }
        if (klen > 7u || inline_cnt == 0u) return false;
        const char* kptr = (karena ? arena.base() : src_base) + koff;
        const char* end_guard = karena ? (arena.base() + arena.size()) : src_end;
        const uint64_t raw = (static_cast<size_t>(end_guard - kptr) >= 8u)
            ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
            : flexser::detail::pack_first8(kptr, klen);
        const uint64_t kw = (raw << 8) | static_cast<uint64_t>(klen);
        for (uint8_t i = 0; i < inline_cnt; ++i) {
            if (inline_kw[i] == kw) return true;
        }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool insert_unique(
        uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const char* src_end, const StringArena& arena,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (inline_cnt == kPromoted) {
            return table.insert_unique(scope_id, koff, klen, karena, src_base, src_end, arena);
        }
        if (inline_cnt < 4u && klen <= 7u) [[likely]] {
            const char* kptr = (karena ? arena.base() : src_base) + koff;
            const char* end_guard = karena ? (arena.base() + arena.size()) : src_end;
            const uint64_t raw = (static_cast<size_t>(end_guard - kptr) >= 8u)
                ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
                : flexser::detail::pack_first8(kptr, klen);
            const uint64_t kw = (raw << 8) | static_cast<uint64_t>(klen);
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                if (inline_kw[i] == kw) [[unlikely]] return false;
            }
            inline_kw[inline_cnt++] = kw;
            return true;
        }
        return insert_unique_cold(koff, klen, karena, src_base, src_end, arena, table, table_initialized, hint_input_bytes);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD bool insert_unique_cold(
        uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const char* src_end, const StringArena& arena,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (!table_initialized) {
            table_initialized = true;
            table.reset(std::max<size_t>(256u, std::bit_ceil((hint_input_bytes / 16u) + 64u)));
        }
        if (inline_cnt < kPromoted) {
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                const uint64_t kw = inline_kw[i];
                table.insert_short_word(scope_id, kw >> 8, static_cast<uint32_t>(kw & 0xFFu));
            }
            inline_cnt = kPromoted;
        }
        return table.insert_unique(scope_id, koff, klen, karena, src_base, src_end, arena);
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

    FLEXSER_AINLINE void close_container(uint32_t container_idx) noexcept {
        tape_base[container_idx].val_or_end = cur_idx();
    }

    FLEXSER_AINLINE void finish() noexcept {
        tb.commit_raw_batch(out);
        tb.finish();
    }

    [[nodiscard]] uint32_t resolve_key_len(uint32_t idx) const noexcept;
    [[nodiscard]] uint32_t resolve_val_len(uint32_t idx) const noexcept;

    [[nodiscard]] bool clone_subtree(
        uint32_t src_idx, uint32_t new_parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        size_t& byte_budget, uint32_t* out_cloned_idx = nullptr);

    [[nodiscard]] bool merge_object_children(
        uint32_t src_obj_idx, uint32_t open_dst_obj_idx,
        ScopeKeyGuard& dst_guard, FastKeyDedupTable& dedup, bool& dedup_init,
        const char* input_base, const char* input_end,
        size_t hint_bytes, size_t& byte_budget);
};

} // namespace flexser::core
