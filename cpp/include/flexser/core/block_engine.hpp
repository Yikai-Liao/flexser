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
    static constexpr uint8_t kInlineSlots = 8u;
    static constexpr uint8_t kPromoted = 9u;
    struct InlineSlot {
        uint64_t head8;
        uint32_t koff;
        uint32_t klen_flag;
    };
    uint32_t scope_id = 0u;
    uint8_t inline_cnt = 0u;
    InlineSlot slots[kInlineSlots];

    constexpr void init(uint32_t sid, bool force_hashed = false) noexcept {
        scope_id = sid;
        inline_cnt = force_hashed ? kPromoted : 0u;
    }

    [[nodiscard]] FLEXSER_AINLINE bool insert_unique(
        uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const char* src_end, const StringArena& arena,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (inline_cnt == kPromoted) {
            return table.insert_unique(scope_id, koff, klen, karena, src_base, src_end, arena);
        }
        if (inline_cnt < kInlineSlots) [[likely]] {
            const char* kptr = (karena ? arena.base() : src_base) + koff;
            const char* end_guard = karena ? (arena.base() + arena.size()) : src_end;
            const uint64_t head8 = (klen >= 8u)
                ? flexser::detail::load_u64_le(kptr)
                : ((static_cast<size_t>(end_guard - kptr) >= 8u)
                       ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
                       : flexser::detail::pack_first8(kptr, klen));
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                if (slots[i].head8 == head8 && (slots[i].klen_flag >> 1) == klen) [[unlikely]] {
                    if (klen <= 8u) return false;
                    const char* p_old = ((slots[i].klen_flag & 1u) ? arena.base() : src_base) + slots[i].koff;
                    if (std::memcmp(p_old + 8u, kptr + 8u, klen - 8u) == 0) return false;
                }
            }
            slots[inline_cnt++] = InlineSlot{head8, koff, (klen << 1) | static_cast<uint32_t>(karena)};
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
                (void)table.insert_unique(
                    scope_id, slots[i].koff, slots[i].klen_flag >> 1,
                    (slots[i].klen_flag & 1u) != 0u, src_base, src_end, arena);
            }
            inline_cnt = kPromoted;
        }
        return table.insert_unique(scope_id, koff, klen, karena, src_base, src_end, arena);
    }
};

} // namespace flexser::core
