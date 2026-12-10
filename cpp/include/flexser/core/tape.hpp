// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/tape.hpp — Single Authoritative 16-Byte Flat Tape (`TapeNode`)
// ============================================================================

#include "arena.hpp"
#include "macros.hpp"
#include "result.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>

namespace flexser {

enum class Format : uint8_t {
    Auto = 0,
    Xml,
    Json,
    Toml,
    Yaml,
    Ini,
    Env,
    Bencode,
    MsgPack,
    Arrow,
    Properties,
    GitConfig,
    Deb822,
    Csv,
    Json5,
    Hjson,
    Ndjson,
};

enum class NodeKind : uint8_t {
    Null = 0,
    Bool = 1,
    Int = 2,
    Float = 3,
    String = 4,
    Object = 5,
    Array = 6,
    Element = 7,
    Text = 8,
    CData = 9,
    Comment = 10,
    PI = 11,
    Date = 12,
    Time = 13,
    LocalDateTime = 14,
    OffsetDateTime = 15,
    Bytes = 16,
};

struct OverflowSpan {
    uint32_t node_idx;
    uint32_t key_len;
    uint32_t val_len;
};

class Document;
class TapeBuilder;
class DocumentStorage;
namespace core { struct RawTapeEmitter; }

struct alignas(16) TapeNode {
    uint32_t key_or_len;
    uint32_t meta;
    uint32_t val_or_end;
    uint32_t parent;

    static constexpr uint32_t kNullIdx     = 0xFFFFFFFFu;
    static constexpr uint32_t MAX_INLINE_KEY  = 0x3FEu;
    static constexpr uint32_t MAX_INLINE_VAL  = 0x3FFEu;
    static constexpr uint32_t kKeySentinel = 0x3FFu;
    static constexpr uint32_t kValSentinel = 0x3FFFu;

    static constexpr uint32_t kContainerKindMask =
        (1u << static_cast<uint32_t>(NodeKind::Object)) |
        (1u << static_cast<uint32_t>(NodeKind::Array)) |
        (1u << static_cast<uint32_t>(NodeKind::Element));

    [[nodiscard]] FLEXSER_AINLINE NodeKind kind() const noexcept {
        return static_cast<NodeKind>(meta & kKindMask);
    }
    [[nodiscard]] FLEXSER_AINLINE bool is_container() const noexcept {
        return ((kContainerKindMask >> (meta & kKindMask)) & 1u) != 0u;
    }
    [[nodiscard]] FLEXSER_AINLINE bool has_attrs() const noexcept { return (meta & kAttrsOrBoolFlag) != 0; }
    [[nodiscard]] FLEXSER_AINLINE bool bool_val() const noexcept { return (meta & kAttrsOrBoolFlag) != 0; }
    [[nodiscard]] FLEXSER_AINLINE bool has_key_in_arena() const noexcept { return (meta & kKeyArenaFlag) != 0; }
    [[nodiscard]] FLEXSER_AINLINE bool has_val_in_arena() const noexcept { return (meta & kValArenaFlag) != 0; }
    [[nodiscard]] FLEXSER_AINLINE bool has_arena_attrs() const noexcept {
        return kind() == NodeKind::Element && (meta & kValArenaFlag) != 0;
    }

    [[nodiscard]] FLEXSER_AINLINE bool has_key() const noexcept { return raw_key_len() > 0u; }
    [[nodiscard]] FLEXSER_AINLINE bool has_len_overflow() const noexcept {
        return raw_key_len() == kKeySentinel || raw_val_len() == kValSentinel;
    }
    [[nodiscard]] FLEXSER_AINLINE bool might_match_key_len(size_t expected_len) const noexcept {
        const uint32_t kl = raw_key_len();
        return kl == expected_len || (kl == kKeySentinel && expected_len > MAX_INLINE_KEY);
    }
    [[nodiscard]] FLEXSER_AINLINE bool matches_inline_key_len(size_t expected_len) const noexcept {
        return expected_len <= MAX_INLINE_KEY && raw_key_len() == static_cast<uint32_t>(expected_len);
    }

    [[nodiscard]] FLEXSER_AINLINE static TapeNode make_container(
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

    [[nodiscard]] FLEXSER_AINLINE static TapeNode make_leaf(
        NodeKind k, uint32_t parent_idx,
        uint32_t key_off, uint32_t inline_kl,
        uint32_t val_off, uint32_t inline_vl,
        bool bool_true_flag = false, bool key_arena = false, bool val_arena = false) noexcept {
        const uint32_t flags =
            static_cast<uint32_t>(k) |
            (bool_true_flag ? kAttrsOrBoolFlag : 0u) |
            (key_arena ? kKeyArenaFlag : 0u) |
            (val_arena ? kValArenaFlag : 0u) |
            (inline_kl << kKeyLenShift) |
            (inline_vl << kValLenShift);
        return TapeNode{key_off, flags, val_off, parent_idx};
    }

private:
    static constexpr uint32_t kKindMask        = 0x1Fu;
    static constexpr uint32_t kAttrsOrBoolFlag = 0x20u;
    static constexpr uint32_t kKeyArenaFlag    = 0x40u;
    static constexpr uint32_t kValArenaFlag    = 0x80u;
    static constexpr uint32_t kKeyLenShift     = 8u;
    static constexpr uint32_t kValLenShift     = 18u;

    // Private packed-bitfield accessors: raw fields may hold kKeySentinel/kValSentinel
    // on overflow, so all external consumers must resolve lengths via `TapeView::key_len/val_len`.
    [[nodiscard]] FLEXSER_AINLINE uint32_t raw_key_len() const noexcept {
        return (meta >> kKeyLenShift) & kKeySentinel;
    }
    [[nodiscard]] FLEXSER_AINLINE uint32_t raw_val_len() const noexcept {
        return (meta >> kValLenShift) & kValSentinel;
    }

    friend class TapeBuilder;
    friend class DocumentStorage;
    friend struct core::RawTapeEmitter;
};

static_assert(sizeof(TapeNode) == 16, "TapeNode must be strictly 16 bytes");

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
} // namespace flexser
