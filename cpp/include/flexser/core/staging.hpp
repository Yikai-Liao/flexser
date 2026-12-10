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

struct RawTapeEmitter;

inline constexpr uint64_t MAP_KEY_HASHED_TOP_BYTE = 0xFFULL;

[[nodiscard]] FLEXSER_AINLINE uint64_t make_map_key_tag(const char* p, size_t len) noexcept {
    if (len == 0u) return 0x80ULL << 56;
    if (len < 8u) return flexser::detail::pack_first8(p, len) | ((0x80ULL | len) << 56);
    if (len == 8u) {
        const uint64_t w = flexser::detail::load_u64_le(p);
        if ((w & (1ULL << 63)) == 0ULL) return w;
    }
    return (stria::Hash<std::string_view>{}(std::string_view(p, len)) & 0x00FFFFFFFFFFFFFFULL) |
           (MAP_KEY_HASHED_TOP_BYTE << 56);
}

[[nodiscard]] FLEXSER_AINLINE uint64_t make_map_key_tag_unchecked(const char* p, size_t len) noexcept {
    if (len == 0u) return 0x80ULL << 56;
    if (len <= 8u) {
        const uint64_t w = flexser::detail::load_u64_le(p);
        if (len < 8u) return (w & ((1ULL << (len * 8u)) - 1ULL)) | ((0x80ULL | len) << 56);
        if ((w & (1ULL << 63)) == 0ULL) return w;
    }
    return (stria::Hash<std::string_view>{}(std::string_view(p, len)) & 0x00FFFFFFFFFFFFFFULL) |
           (MAP_KEY_HASHED_TOP_BYTE << 56);
}

struct OrderedReuseSlot {
    uintptr_t pair_ptr = 0;
    uint64_t tag = 0;
    uint64_t bracket_w0 = 0;
    uint64_t bracket_w1 = 0;
    uint32_t key_len = 0;
    uint32_t gen = 0;

    static FLEXSER_AINLINE OrderedReuseSlot make(uintptr_t ptr, uint64_t t, const char* k, size_t len) noexcept {
        OrderedReuseSlot s{ptr, t, 0ULL, 0ULL, static_cast<uint32_t>(len), 0u};
        if (len <= 15u) {
            alignas(8) char tmp[16]{};
            if (len > 0u) std::memcpy(tmp, k, len);
            tmp[len] = ']';
            s.bracket_w0 = flexser::detail::load_u64_le(tmp);
            s.bracket_w1 = flexser::detail::load_u64_le(tmp + 8u);
        }
        return s;
    }

    [[nodiscard]] FLEXSER_AINLINE bool matches_inline_key(const char* k, size_t len) const noexcept {
        if (len != key_len || len > 15u) return false;
        if (len == 0u) return true;
        if (len <= 8u) {
            const uint64_t m = (len == 8u) ? ~0ULL : ((1ULL << (len * 8u)) - 1ULL);
            return ((flexser::detail::load_u64_le(k) ^ bracket_w0) & m) == 0ULL;
        }
        const size_t rem = len - 8u;
        const uint64_t m1 = ((1ULL << (rem * 8u)) - 1ULL);
        return flexser::detail::load_u64_le(k) == bracket_w0 &&
               ((flexser::detail::load_u64_le(k + 8u) ^ bracket_w1) & m1) == 0ULL;
    }

    [[nodiscard]] FLEXSER_AINLINE bool matches_bracket_unchecked(const char* bk0) const noexcept {
        if (key_len == 0u || key_len > 15u) return false;
        const size_t total = static_cast<size_t>(key_len) + 1u;
        if (total <= 8u) {
            const uint64_t m0 = (total == 8u) ? ~0ULL : ((1ULL << (total * 8u)) - 1ULL);
            return ((flexser::detail::load_u64_le(bk0) ^ bracket_w0) & m0) == 0ULL;
        }
        const size_t rem = total - 8u;
        const uint64_t m1 = (rem == 8u) ? ~0ULL : ((1ULL << (rem * 8u)) - 1ULL);
        return flexser::detail::load_u64_le(bk0) == bracket_w0 &&
               ((flexser::detail::load_u64_le(bk0 + 8u) ^ bracket_w1) & m1) == 0ULL;
    }
};

struct MapReuseScratch {
    stria::flat_map<uint64_t, uint32_t> key_map;
    PodBuffer<OrderedReuseSlot> slots;
    PodBuffer<uint32_t> wire_order;
    const void* cached_map = nullptr;
    const void* cached_first_val = nullptr;
    size_t cached_size = 0;
    uint64_t cached_first_tag = 0;
    uint32_t gen = 1u;
    bool wire_valid = false;
    bool in_use = false;

    void step_generation() noexcept {
        if (++gen == 0u) [[unlikely]] {
            for (size_t i = 0; i < slots.size(); ++i) slots[i].gen = 0u;
            gen = 1u;
        }
    }

    template <typename MapT>
    [[nodiscard]] bool init_from_map(MapT& map) {
        const size_t n = map.size();
        step_generation();
        const auto fit = map.begin();
        const std::string_view fksv(fit->first);
        const uint64_t ftag = make_map_key_tag(fksv.data(), fksv.size());
        const void* fv = &fit->second;
        if (cached_map == &map && cached_size == n &&
            cached_first_val == fv && cached_first_tag == ftag) [[likely]] {
            if (!wire_valid) wire_order.clear();
            return true;
        }
        cached_map = nullptr;
        wire_valid = false;
        wire_order.clear();
        wire_order.reserve(n);
        slots.clear();
        slots.reserve(n);
        key_map.clear();
        key_map.reserve(n);
        for (auto& kv : map) {
            const std::string_view ksv(kv.first);
            const uint64_t tag = make_map_key_tag(ksv.data(), ksv.size());
            const uint32_t idx = slots.push_back(
                OrderedReuseSlot::make(reinterpret_cast<uintptr_t>(&kv), tag, ksv.data(), ksv.size()));
            if (!key_map.emplace(tag, idx).second) [[unlikely]] {
                map.clear();
                return false;
            }
        }
        cached_map = &map;
        cached_size = n;
        cached_first_val = fv;
        cached_first_tag = ftag;
        return true;
    }

    template <typename PairPtr>
    [[nodiscard]] FLEXSER_AINLINE PairPtr predict_bracket_pair(
        size_t& wire_cursor, const char* bk0, const char* buf_end,
        size_t& out_klen, OrderedReuseSlot*& out_slot, uint32_t& out_idx) noexcept {
        if (!wire_valid || wire_cursor >= wire_order.size()) return nullptr;
        const uint32_t idx = wire_order[wire_cursor];
        OrderedReuseSlot& sl = slots[idx];
        if (sl.gen == gen) { wire_valid = false; return nullptr; }
        auto* pair_p = reinterpret_cast<PairPtr>(sl.pair_ptr);
        const size_t avail = static_cast<size_t>(buf_end - bk0);
        const bool ok = (sl.key_len <= 15u && avail >= 16u)
            ? sl.matches_bracket_unchecked(bk0)
            : (avail > sl.key_len && bk0[sl.key_len] == ']' &&
               std::memcmp(bk0, std::string_view(pair_p->first).data(), sl.key_len) == 0);
        if (!ok) { wire_valid = false; return nullptr; }
        ++wire_cursor;
        out_klen = sl.key_len;
        out_slot = &sl;
        out_idx = idx;
        return pair_p;
    }

    template <typename PairPtr>
    [[nodiscard]] FLEXSER_AINLINE PairPtr lookup_pair(
        size_t& wire_cursor, const char* k0, size_t klen, bool in_safe_zone,
        bool& out_dup, OrderedReuseSlot*& out_slot, uint32_t& out_idx) {
        if (wire_valid && wire_cursor < wire_order.size()) {
            const uint32_t idx = wire_order[wire_cursor];
            OrderedReuseSlot& sl = slots[idx];
            auto* pair_p = reinterpret_cast<PairPtr>(sl.pair_ptr);
            const bool match = (sl.key_len <= 15u && in_safe_zone)
                ? sl.matches_inline_key(k0, klen)
                : (sl.key_len == klen && std::string_view(pair_p->first) == std::string_view(k0, klen));
            if (match) [[likely]] {
                ++wire_cursor;
                out_slot = &sl;
                out_idx = idx;
                out_dup = (sl.gen == gen);
                return pair_p;
            }
            wire_valid = false;
        }
        const uint64_t tag = in_safe_zone ? make_map_key_tag_unchecked(k0, klen) : make_map_key_tag(k0, klen);
        auto it = key_map.find(tag);
        if (it == key_map.end()) return nullptr;
        OrderedReuseSlot& sl = slots[it->second];
        auto* pair_p = reinterpret_cast<PairPtr>(sl.pair_ptr);
        if ((tag >> 56) == MAP_KEY_HASHED_TOP_BYTE &&
            std::string_view(pair_p->first) != std::string_view(k0, klen)) [[unlikely]] {
            return nullptr;
        }
        out_slot = &sl;
        out_idx = it->second;
        out_dup = (sl.gen == gen);
        return pair_p;
    }

    FLEXSER_AINLINE void mark_slot_visited(
        OrderedReuseSlot* rv, uint32_t slot_idx, size_t& visited_unique, size_t map_sz) noexcept {
        if (rv->gen != gen) {
            rv->gen = gen;
            ++visited_unique;
            if (!wire_valid && wire_order.size() + 1u == visited_unique) {
                wire_order.push_back(slot_idx);
                if (wire_order.size() == map_sz) wire_valid = true;
            }
        }
    }

    template <typename MapT>
    void erase_unvisited(MapT& map, size_t visited_unique) {
        cached_map = nullptr;
        wire_valid = false;
        if (visited_unique == 0u) { map.clear(); return; }
        if (visited_unique >= map.size()) return;
        if constexpr (requires { map.erase(map.begin()); }) {
            for (auto it = map.begin(); it != map.end();) {
                const std::string_view ksv(it->first);
                auto f = key_map.find(make_map_key_tag(ksv.data(), ksv.size()));
                if (f == key_map.end() || slots[f->second].gen != gen) {
                    if constexpr (std::is_void_v<decltype(map.erase(it))>) map.erase(it++);
                    else it = map.erase(it);
                } else ++it;
            }
        }
    }

    static MapReuseScratch& tls() noexcept;
};

class ScopedKeyTable {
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
            const uint64_t w = flexser::detail::pack_first8_bounded(kptr, klen, end_guard);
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
            if (static_cast<uint32_t>(packed >> 32) == table && flexser::detail::bytes_eq(key_at(cid), key)) return cid;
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
        ScopedKeyTable key_dedup;

        void trim_if_huge() noexcept {
            nodes.shrink_if_huge(131072u);
            keys.release_if_huge(262144u);
            key_dedup.release_if_huge(262144u);
        }
    };

    static Scratch& tls_scratch() noexcept;

    CoreStagingTree(std::string_view src, StringArena& arena, Scratch& scratch,
                    NodeKind root_kind = NodeKind::Object, uint8_t root_state = 0);

    [[nodiscard]] PodBuffer<StagingNode>& nodes() noexcept { return nodes_; }
    [[nodiscard]] const PodBuffer<StagingNode>& nodes() const noexcept { return nodes_; }
    [[nodiscard]] StringArena& arena() noexcept { return arena_; }
    [[nodiscard]] std::string_view source() const noexcept { return src_; }

    [[nodiscard]] FLEXSER_AINLINE StagingToken source_token(size_t off, size_t len) const noexcept {
        return StagingToken{static_cast<uint32_t>(off), static_cast<uint32_t>(len), false};
    }
    [[nodiscard]] FLEXSER_AINLINE StagingToken stored_token(std::string_view text) {
        return StagingToken{arena_.append(text), static_cast<uint32_t>(text.size()), true};
    }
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
            if (base[c].key_size == text.size() && flexser::detail::bytes_eq(key_at(c), text)) {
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
