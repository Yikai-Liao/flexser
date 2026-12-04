// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/tape.hpp — Single Authoritative 16-Byte Flat Tape (`TapeNode`)
// ----------------------------------------------------------------------------
// Encapsulates all bitfield layout rules privately inside `TapeNode` and
// `TapeBuilder` so format parsers, query engines, and writers never hand-roll shifts.
// Sealed-tape invariant: all escaped text and escaped element attributes are
// materialized once during parsing into `StringArena`, so `Document` is 100%
// immutable and thread-safe on `const` reads with zero `const_cast` or `mutable`.
// ============================================================================

#include "arena.hpp"
#include "macros.hpp"
#include "result.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace velori {

enum class Format : uint8_t {
    Auto = 0,
    Xml,
    Json,
    Toml,
    Yaml,
    Ini,
    Env,
};

enum class NodeKind : uint8_t {
    Null = 0,
    Bool,
    Int,
    Float,
    String,
    Object,
    Array,
    Element,
    Text,
    CData,
    Comment,
    PI,
    Date,
    Time,
    LocalDateTime,
    OffsetDateTime,
};

struct OverflowSpan {
    uint32_t node_idx;
    uint32_t key_len;
    uint32_t val_len;
};

class Document;
class TapeBuilder;

struct alignas(16) TapeNode {
    uint32_t key_or_len; // Key offset in input (or `StringArena` if `has_key_in_arena()`)
    uint32_t meta;       // Encapsulated bitfield: kind, flags, 10-bit key_len, 14-bit val_or_attr_len
    uint32_t val_or_end; // Container: post-order `subtree_end` index; Leaf: value offset (or `arena_attrs_off` if `has_arena_attrs()`!)
    uint32_t parent;     // Parent node index (`0xFFFFFFFF` for sentinel root)

    static constexpr uint32_t kNullIdx    = 0xFFFFFFFFu;
    static constexpr uint32_t kMaxFastKey  = 0x3FEu;  // 1022 (`0x3FF` = overflow marker)
    static constexpr uint32_t kMaxFastVal  = 0x3FFEu; // 16382 (`0x3FFF` = overflow marker)
    static constexpr uint32_t kKeySentinel = 0x3FFu;
    static constexpr uint32_t kValSentinel = 0x3FFFu;

    [[nodiscard]] VELORI_AINLINE NodeKind kind() const noexcept {
        return static_cast<NodeKind>(meta & kKindMask);
    }
    [[nodiscard]] VELORI_AINLINE bool is_container() const noexcept {
        const NodeKind k = kind();
        return k == NodeKind::Element || k == NodeKind::Object || k == NodeKind::Array;
    }
    [[nodiscard]] VELORI_AINLINE bool has_attrs() const noexcept { return (meta & kAttrsOrBoolFlag) != 0; }
    [[nodiscard]] VELORI_AINLINE bool bool_val() const noexcept { return (meta & kAttrsOrBoolFlag) != 0; }
    [[nodiscard]] VELORI_AINLINE bool has_key_in_arena() const noexcept { return (meta & kKeyArenaFlag) != 0; }
    [[nodiscard]] VELORI_AINLINE bool has_val_in_arena() const noexcept { return (meta & kValArenaFlag) != 0; }
    // For `NodeKind::Element`: when `has_arena_attrs()` is true, `key_or_len` still points to the
    // element tag name in source input, while `kValArenaFlag` indicates that pre-unescaped binary
    // attribute records live in `StringArena` starting at byte offset `arena_attrs_offset` stored
    // in `OverflowSpan::val_len` (since `val_or_end` holds `subtree_end`)!
    [[nodiscard]] VELORI_AINLINE bool has_arena_attrs() const noexcept {
        return kind() == NodeKind::Element && (meta & kValArenaFlag) != 0;
    }

    [[nodiscard]] VELORI_AINLINE uint32_t raw_key_len() const noexcept {
        return (meta >> kKeyLenShift) & kKeySentinel;
    }
    [[nodiscard]] VELORI_AINLINE uint32_t raw_val_len() const noexcept {
        return (meta >> kValLenShift) & kValSentinel;
    }
    [[nodiscard]] VELORI_AINLINE bool has_len_overflow() const noexcept {
        return raw_key_len() == kKeySentinel || raw_val_len() == kValSentinel;
    }
    [[nodiscard]] VELORI_AINLINE bool might_match_key_len(size_t expected_len) const noexcept {
        const uint32_t kl = raw_key_len();
        return kl == expected_len || (kl == kKeySentinel && expected_len > kMaxFastKey);
    }
    [[nodiscard]] VELORI_AINLINE bool matches_fast_key_len(size_t expected_len) const noexcept {
        return expected_len <= kMaxFastKey && raw_key_len() == static_cast<uint32_t>(expected_len);
    }

    // Named zero-overhead factory methods (only called by `TapeBuilder` & fast parsers)
    [[nodiscard]] VELORI_AINLINE static TapeNode make_container(
        NodeKind k, uint32_t parent_idx, uint32_t key_off, uint32_t packed_kl,
        uint32_t provisional_end, bool key_arena = false, bool has_attrs = false,
        uint32_t packed_attr_len = 0, bool arena_attrs = false) noexcept {
        const uint32_t flags =
            static_cast<uint32_t>(k) |
            (has_attrs ? kAttrsOrBoolFlag : 0u) |
            (key_arena ? kKeyArenaFlag : 0u) |
            (arena_attrs ? kValArenaFlag : 0u) |
            (packed_kl << kKeyLenShift) |
            (packed_attr_len << kValLenShift);
        return TapeNode{key_off, flags, provisional_end, parent_idx};
    }

    [[nodiscard]] VELORI_AINLINE static TapeNode make_fast_leaf(
        NodeKind k, uint32_t parent_idx,
        uint32_t key_off, uint32_t fast_kl,
        uint32_t val_off, uint32_t fast_vl,
        bool bool_true_flag = false, bool key_arena = false, bool val_arena = false) noexcept {
        const uint32_t flags =
            static_cast<uint32_t>(k) |
            (bool_true_flag ? kAttrsOrBoolFlag : 0u) |
            (key_arena ? kKeyArenaFlag : 0u) |
            (val_arena ? kValArenaFlag : 0u) |
            (fast_kl << kKeyLenShift) |
            (fast_vl << kValLenShift);
        return TapeNode{key_off, flags, val_off, parent_idx};
    }

private:
    static constexpr uint32_t kKindMask        = 0x0Fu;
    static constexpr uint32_t kAttrsOrBoolFlag = 0x10u;
    static constexpr uint32_t kKeyArenaFlag    = 0x20u;
    static constexpr uint32_t kValArenaFlag    = 0x40u;
    static constexpr uint32_t kKeyLenShift     = 8u;
    static constexpr uint32_t kValLenShift     = 18u;

    friend class TapeBuilder;
    friend class DocumentStorage;
};

static_assert(sizeof(TapeNode) == 16, "TapeNode must be strictly 16 bytes");

// Helper functions to pack/read pre-unescaped element attributes in `StringArena`
// Format in `StringArena`: `[uint32_t count]` followed by `count` entries of:
//   `[uint32_t name_len][uint32_t val_len][name bytes][unescaped val bytes]`
namespace detail {

struct ArenaAttrRecord {
    std::string_view name;
    std::string_view value;
};

[[nodiscard]] inline uint32_t read_arena_attr_count(const char* arena_base, uint32_t block_off) noexcept {
    uint32_t cnt = 0;
    std::memcpy(&cnt, arena_base + block_off, sizeof(uint32_t));
    return cnt;
}

[[nodiscard]] inline ArenaAttrRecord step_arena_attr(const char* arena_base, uint32_t& cursor_off) noexcept {
    uint32_t nlen = 0, vlen = 0;
    std::memcpy(&nlen, arena_base + cursor_off, sizeof(uint32_t));
    std::memcpy(&vlen, arena_base + cursor_off + 4u, sizeof(uint32_t));
    cursor_off += 8u;
    std::string_view nm(arena_base + cursor_off, nlen);
    cursor_off += nlen;
    std::string_view vl(arena_base + cursor_off, vlen);
    cursor_off += vlen;
    return ArenaAttrRecord{nm, vl};
}

} // namespace detail
} // namespace velori
