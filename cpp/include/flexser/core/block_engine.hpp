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

} // namespace flexser::core
