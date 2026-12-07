// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/staging.hpp — `stria`-Backed Map Reuse, Key Dedup & `CoreStagingTree`
// ============================================================================

#include "arena.hpp"
#include "document.hpp"
#include "macros.hpp"
#include "result.hpp"
#include "serde.hpp"
#include "tape.hpp"

#include <stria/flat_map.hpp>
#include <stria/flat_set.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace flexser::core {

inline constexpr uint64_t MAP_KEY_HASHED_TOP_BYTE = 0xFFULL;

[[nodiscard]] constexpr bool is_hashed_map_key_tag(uint64_t tag) noexcept {
    return (tag >> 56) == MAP_KEY_HASHED_TOP_BYTE;
}

[[nodiscard]] FLEXSER_AINLINE uint64_t hash_long_map_key_tag(const char* p, size_t len) noexcept {
    uint64_t h = flexser::detail::load_u64_le(p) ^ (static_cast<uint64_t>(len) * 0x9E3779B97F4A7C15ULL);
    if (len > 8u) {
        const char* const end = p + len;
        for (const char* cur = p + 8u; cur + 8u < end; cur += 8u) {
            h = (h ^ flexser::detail::load_u64_le(cur)) * 0xBF58476D1CE4E5B9ULL;
        }
        h ^= flexser::detail::load_u64_le(end - 8u) * 0x94D049BB133111EBULL;
    }
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    return (h & 0x00FFFFFFFFFFFFFFULL) | (MAP_KEY_HASHED_TOP_BYTE << 56);
}

[[nodiscard]] FLEXSER_AINLINE uint64_t make_map_key_tag(const char* p, size_t len) noexcept {
    if (len == 0u) return 0x8000000000000000ULL;
    if (len < 8u) return flexser::detail::pack_first8(p, len) | ((0x80ULL | len) << 56);
    if (len == 8u) {
        const uint64_t w = flexser::detail::load_u64_le(p);
        if ((w & (1ULL << 63)) == 0ULL) [[likely]] return w;
    }
    return hash_long_map_key_tag(p, len);
}

[[nodiscard]] FLEXSER_AINLINE uint64_t make_map_key_tag_fast(const char* p, size_t len) noexcept {
    if (len == 0u) [[unlikely]] return 0x8000000000000000ULL;
    if (len <= 8u) [[likely]] {
        const uint64_t w = flexser::detail::load_u64_le(p);
        if (len < 8u) return (w & ((1ULL << (len * 8u)) - 1ULL)) | ((0x80ULL | len) << 56);
        if ((w & (1ULL << 63)) == 0ULL) [[likely]] return w;
    }
    return hash_long_map_key_tag(p, len);
}

struct ReuseVal {
    uintptr_t pair_ptr = 0;
    uint32_t gen = 0;
};

struct OrderedReuseSlot {
    uint64_t tag = 0;
    uint64_t raw_w0 = 0;
    uint32_t key_len = 0;
    uint32_t slot_idx = 0;
};

struct MapReuseScratch {
    stria::flat_map<uint64_t, uint32_t> key_to_slot;
    PodBuffer<ReuseVal> slots;
    PodBuffer<OrderedReuseSlot> wire_slots;
    const void* cached_map = nullptr;
    const void* cached_first_val = nullptr;
    size_t cached_size = 0;
    uint64_t cached_first_tag = 0;
    uint32_t wire_cursor = 0;
    uint32_t gen = 1u;
    bool recording_wire = false;
    bool in_use = false;

    static MapReuseScratch& tls() noexcept;
};

class FastKeyDedupTable {
public:
    struct ScopedKey {
        uint64_t w = 0;
        uint32_t scope_id = 0;
        uint32_t len = 0;
        constexpr bool operator==(const ScopedKey&) const noexcept = default;
    };

    struct ScopedKeyHash {
        [[nodiscard]] FLEXSER_AINLINE size_t operator()(const ScopedKey& k) const noexcept {
            const uint64_t meta = (static_cast<uint64_t>(k.scope_id) << 32) | k.len;
            const uint64_t x = (k.w ^ (meta * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL;
            return static_cast<size_t>(x ^ (x >> 31));
        }
    };

    struct LongSpan {
        uint32_t scope_id = 0;
        uint32_t off = 0;
        uint32_t len = 0;
        bool in_arena = false;
    };

    void reset(size_t min_cap = 256) {
        short_set_.clear();
        long_map_.clear();
        if (short_set_.capacity() < min_cap) short_set_.reserve(min_cap);
    }
    void release_if_huge(size_t max_slots = 262144u) noexcept {
        if (short_set_.capacity() > max_slots) short_set_ = ShortSet{};
        if (long_map_.capacity() > max_slots) long_map_ = LongMap{};
    }

    FLEXSER_AINLINE void insert_short_word(uint32_t scope_id, uint64_t w, uint32_t len) {
        (void)short_set_.insert(ScopedKey{w, scope_id, len});
    }

    [[nodiscard]] FLEXSER_AINLINE bool insert_unique(
        uint32_t scope_id, uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const char* src_end, const StringArena& arena) {
        if (klen <= 8u) [[likely]] {
            const char* kptr = (karena ? arena.base() : src_base) + koff;
            const char* end_guard = karena ? (arena.base() + arena.size()) : src_end;
            const uint64_t w = flexser::detail::pack_first8_fast(kptr, klen, end_guard);
            return short_set_.insert(ScopedKey{w, scope_id, klen}).second;
        }
        return insert_long_cold(scope_id, koff, klen, karena, src_base, arena);
    }

private:
    [[nodiscard]] bool insert_long_cold(
        uint32_t scope_id, uint32_t koff, uint32_t klen, bool karena,
        const char* src_base, const StringArena& arena);

    using ShortSet = stria::flat_set<ScopedKey, ScopedKeyHash>;
    using LongMap = stria::flat_map<uint64_t, LongSpan>;
    ShortSet short_set_;
    LongMap long_map_;
};

class GenerationKeyTable {
public:
    void reset(size_t min_cap = 256) {
        map_.clear();
        if (map_.capacity() < min_cap) map_.reserve(min_cap);
    }
    void release_if_huge(size_t max_slots = 262144u) noexcept {
        if (map_.capacity() > max_slots) map_ = stria::flat_map<uint64_t, uint64_t>{};
    }

    [[nodiscard]] static FLEXSER_AINLINE uint64_t hash_key(uint32_t scope, std::string_view k) noexcept {
        return stria::Hash<std::string_view>{}(k) ^ (static_cast<uint64_t>(scope) * 0x9E3779B97F4A7C15ULL);
    }

    template <typename KeyAtFn>
    [[nodiscard]] FLEXSER_AINLINE uint32_t find_child(
        uint32_t table, std::string_view key, uint64_t h, KeyAtFn&& key_at) const noexcept {
        for (uint64_t q = h;; ++q) {
            auto it = map_.find(q);
            if (it == map_.end()) return 0u;
            const uint64_t packed = it->second;
            const auto cid = static_cast<uint32_t>(packed);
            if (static_cast<uint32_t>(packed >> 32) == table && flexser::detail::fast_eq(key_at(cid), key)) return cid;
        }
    }

    void insert_child(uint32_t table, uint32_t child, uint64_t h) {
        const uint64_t packed = (static_cast<uint64_t>(table) << 32) | child;
        for (uint64_t q = h;; ++q) {
            if (map_.try_emplace(q, packed).second) return;
        }
    }

private:
    stria::flat_map<uint64_t, uint64_t> map_;
};

struct ScopeKeyGuard;

struct RawTapeEmitter {
    TapeBuilder& tb;
    TapeNode* tape_base = nullptr;
    TapeNode* out = nullptr;
    TapeNode* cap_end = nullptr;

    explicit RawTapeEmitter(TapeBuilder& builder, size_t initial_extra) : tb(builder) {
        out = tb.reserve_raw_batch(initial_extra);
        tape_base = tb.nodes().data();
        cap_end = tape_base + tb.nodes().capacity();
    }

    FLEXSER_NOINLINE_COLD void grow_extra(size_t extra) {
        tb.commit_raw_batch(out);
        out = tb.reserve_raw_batch(std::max<size_t>(extra, (tb.nodes().size() >> 1) + 128u));
        tape_base = tb.nodes().data();
        cap_end = tape_base + tb.nodes().capacity();
    }

    FLEXSER_AINLINE void ensure_extra(size_t extra = 1u) {
        if (static_cast<size_t>(cap_end - out) < extra) [[unlikely]] grow_extra(extra);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_idx() const noexcept {
        return static_cast<uint32_t>(out - tape_base);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena = false) {
        ensure_extra(1u);
        const auto idx = cur_idx();
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, karena);
        return idx;
    }

    FLEXSER_AINLINE uint32_t emit_leaf(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        ensure_extra(1u);
        const auto idx = cur_idx();
        uint32_t kp = klen, vp = vlen;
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
        uint32_t src_idx, uint32_t new_parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t& byte_budget, uint32_t* out_cloned_idx = nullptr);
    [[nodiscard]] bool merge_object_children(
        uint32_t src_obj_idx, uint32_t open_dst_obj_idx, ScopeKeyGuard& dst_guard,
        FastKeyDedupTable& dedup, bool& dedup_init, const char* input_base, const char* input_end,
        size_t hint_bytes, size_t& byte_budget);
};

struct StagingToken {
    uint32_t offset = 0;
    uint32_t size = 0;
    bool arena = false;
};

struct StagingNode {
    uint32_t key = 0;
    uint32_t key_size = 0;
    uint32_t value = 0;
    uint32_t value_size = 0;
    uint32_t first = 0;
    uint32_t last = 0;
    uint32_t next = 0;
    NodeKind kind = NodeKind::Null;
    uint8_t state = 0;
    uint8_t flags = 0;
    uint8_t small_width = 0;

    enum Flags : uint8_t { KeyInArena = 1u << 0, ValueInArena = 1u << 1 };
    [[nodiscard]] FLEXSER_AINLINE bool key_in_arena() const noexcept { return (flags & KeyInArena) != 0; }
    [[nodiscard]] FLEXSER_AINLINE bool value_in_arena() const noexcept { return (flags & ValueInArena) != 0; }
};
static_assert(sizeof(StagingNode) == 32);

class CoreStagingTree {
public:
    static constexpr uint8_t kIndexedWidth = 5u;
    static constexpr size_t kUnprobed = static_cast<size_t>(-1);

    struct Scratch {
        PodBuffer<StagingNode> nodes;
        GenerationKeyTable keys;
        FastKeyDedupTable fast_dedup;

        void trim_if_huge() noexcept {
            nodes.shrink_if_huge(131072u);
            keys.release_if_huge(262144u);
            fast_dedup.release_if_huge(262144u);
        }
    };

    static Scratch& tls_scratch() noexcept;

    CoreStagingTree(std::string_view src, StringArena& arena, Scratch& scratch,
                    NodeKind root_kind = NodeKind::Object, uint8_t root_state = 0);

    [[nodiscard]] PodBuffer<StagingNode>& nodes() noexcept { return nodes_; }
    [[nodiscard]] const PodBuffer<StagingNode>& nodes() const noexcept { return nodes_; }
    [[nodiscard]] StringArena& arena() noexcept { return arena_; }
    [[nodiscard]] std::string_view source() const noexcept { return src_; }

    [[nodiscard]] FLEXSER_AINLINE std::string_view view_token(StagingToken tok) const noexcept {
        return tok.arena ? arena_.view(tok.offset, tok.size) : std::string_view(src_.data() + tok.offset, tok.size);
    }
    [[nodiscard]] FLEXSER_AINLINE std::string_view key_at(uint32_t id) const noexcept {
        const StagingNode& n = nodes_[id];
        return n.key_in_arena() ? arena_.view(n.key, n.key_size) : std::string_view(src_.data() + n.key, n.key_size);
    }
    [[nodiscard]] FLEXSER_AINLINE std::string_view val_at(uint32_t id) const noexcept {
        const StagingNode& n = nodes_[id];
        return n.value_in_arena() ? arena_.view(n.value, n.value_size) : std::string_view(src_.data() + n.value, n.value_size);
    }

    struct ProbeResult { uint32_t child = 0; size_t slot = kUnprobed; uint64_t hash = 0; };

    [[nodiscard]] FLEXSER_AINLINE ProbeResult probe_key(uint32_t parent_id, StagingToken key) const noexcept {
        const StagingNode& parent = nodes_[parent_id];
        if (!parent.first) return {};
        const std::string_view text = view_token(key);
        if (parent.small_width == kIndexedWidth) {
            const uint64_t h = GenerationKeyTable::hash_key(parent_id, text);
            const uint32_t cid = keys_.find_child(parent_id, text, h, [this](uint32_t id) { return key_at(id); });
            return ProbeResult{cid, 0u, h};
        }
        const StagingNode* base = nodes_.data();
        for (uint32_t c = parent.first; c != 0u; c = base[c].next) {
            if (base[c].key_size == text.size() && flexser::detail::fast_eq(key_at(c), text)) {
                return ProbeResult{c, kUnprobed, 0};
            }
        }
        return {};
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t link_raw(
        uint32_t parent_id, StagingToken key, NodeKind kind, uint8_t state = 0) {
        StagingNode child{};
        child.key = key.offset;
        child.key_size = key.size;
        child.kind = kind;
        child.state = state;
        child.flags = key.arena ? StagingNode::KeyInArena : 0u;
        const uint32_t id = nodes_.push_back(child);
        StagingNode& p = nodes_[parent_id];
        if (p.last != 0u) nodes_[p.last].next = id;
        else p.first = id;
        p.last = id;
        return id;
    }

    void register_indexed_child(uint32_t parent_id, uint32_t child_id,
                                size_t hint_slot = kUnprobed, uint64_t hint_hash = 0);

    [[nodiscard]] FLEXSER_AINLINE uint32_t append_child(
        uint32_t parent_id, StagingToken key, NodeKind kind, uint8_t state = 0) {
        const uint32_t id = link_raw(parent_id, key, kind, state);
        if (nodes_[parent_id].kind == NodeKind::Object) register_indexed_child(parent_id, id);
        return id;
    }

    void emit_tape(TapeBuilder& tape, uint32_t root_id = 0u) const;

private:
    void emit_node_raw(RawTapeEmitter& emit, uint32_t id, uint32_t parent_tape_idx) const;

    std::string_view src_;
    StringArena& arena_;
    PodBuffer<StagingNode>& nodes_;
    GenerationKeyTable& keys_;
};

class StagingValueCursor {
public:
    static constexpr bool kHasAttributes = false;
    static constexpr bool kPluralizeTags = false;

    StagingValueCursor(const CoreStagingTree& tree, uint32_t id, size_t bom = 0) noexcept
        : tree_(tree), id_(id), bom_(bom) {}

    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept {
        const StagingNode& n = tree_.nodes()[id_];
        return bom_ + ((!n.key_in_arena() && n.key_size > 0) ? n.key : (!n.value_in_arena() ? n.value : 0u));
    }
    [[nodiscard]] FLEXSER_AINLINE bool is_null() const noexcept { return tree_.nodes()[id_].kind == NodeKind::Null; }
    FLEXSER_AINLINE void consume_null() noexcept {}
    [[nodiscard]] constexpr bool strict_types() const noexcept { return false; }
    [[nodiscard]] constexpr bool allow_singular_tags() const noexcept { return false; }
    [[nodiscard]] constexpr bool skip(Error&) noexcept { return true; }

    [[nodiscard]] FLEXSER_AINLINE bool check_sequence(Error& err) const noexcept {
        if (tree_.nodes()[id_].kind == NodeKind::Array) return true;
        err = Error{ErrorCode::TypeMismatch, offset(), "expected sequence"};
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool check_mapping(Error& err) const noexcept {
        if (tree_.nodes()[id_].kind == NodeKind::Object) return true;
        err = Error{ErrorCode::TypeMismatch, offset(), "expected mapping"};
        return false;
    }

    template <typename Fn>
    [[nodiscard]] bool for_each_element(Error&, Fn&& fn) {
        const auto* base = tree_.nodes().data();
        for (uint32_t c = base[id_].first; c != 0u; c = base[c].next) {
            StagingValueCursor sub(tree_, c, bom_);
            if (!fn(sub)) return false;
        }
        return true;
    }

    template <typename MemberFn, typename TextFn>
    [[nodiscard]] bool for_each_member(Error&, MemberFn&& on_member, TextFn&&) {
        const auto* base = tree_.nodes().data();
        for (uint32_t c = base[id_].first; c != 0u; c = base[c].next) {
            const StagingNode& cn = base[c];
            StagingValueCursor sub(tree_, c, bom_);
            if (!on_member(tree_.key_at(c), cn.key_in_arena(), bom_ + (cn.key_in_arena() ? 0u : cn.key), sub))
                return false;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_scalar(
        NodeKind& kind, std::string_view& sv, bool& temp_buf, size_t& out_off, Error& err) {
        const StagingNode& n = tree_.nodes()[id_];
        if (n.kind == NodeKind::Object || n.kind == NodeKind::Array) {
            err = Error{ErrorCode::TypeMismatch, offset(), "expected scalar, got container"};
            return false;
        }
        kind = n.kind;
        sv = tree_.val_at(id_);
        temp_buf = n.value_in_arena();
        out_off = offset();
        return true;
    }

private:
    const CoreStagingTree& tree_;
    uint32_t id_;
    size_t bom_;
};

template <typename T>
[[nodiscard]] Result<void> decode_staging_tree(
    const CoreStagingTree& tree, T& out, size_t bom, bool forbid_views) {
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : tree.source()};
    Error err{};
    StagingValueCursor cur(tree, 0u, bom);
    if (!serde::detail::decode_cursor(cur, out, life, err)) return err;
    return {};
}

} // namespace flexser::core
