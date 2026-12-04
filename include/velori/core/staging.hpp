// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/staging.hpp — `GenerationKeyTable`, `CoreStagingTree` & `StagingValueCursor`
// ----------------------------------------------------------------------------
// Shared by formats whose sections/keys or anchors can reopen out-of-order:
//   - `GenerationKeyTable`: O(1) `gen_` counter reset (zero `memset`) + 2-load
//     64-bit mixing across arbitrary key lengths.
//   - `CoreStagingTree`: 32B flat node arena with unchecked raw `TapeNode*`
//     batch DOM materialization (`emit_tape`) AND zero-Tape `StagingValueCursor`
//     plugging directly into `serde::detail::decode_cursor`.
// ============================================================================

#include "arena.hpp"
#include "document.hpp"
#include "macros.hpp"
#include "result.hpp"
#include "serde.hpp"
#include "tape.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace velori::core {

// Ultra-fast 16-byte O(1)-reset key deduplication table for streaming parsers.
// Keys `<= 8` bytes are stored inline inside `word` (`0` side allocations, `0` pointer
// chases, 100% exact match). Keys `> 8` bytes store a 64-bit SplitMix64 fingerprint
// (guaranteed zero false negatives; any match delegates to the full fallback engine).
class FastKeyDedupTable {
public:
    struct alignas(16) Slot {
        uint64_t word = 0;
        uint32_t gen = 0;
        uint32_t meta = 0; // bit 31: is_long; bits 4..30: scope_id; bits 0..3: len (0..8)
    };
    static_assert(sizeof(Slot) == 16);

    void reset(size_t min_pow2 = 256) {
        const size_t cap = std::bit_ceil(min_pow2 < 64u ? 64u : min_pow2);
        count_ = 0;
        if (slots_.size() < cap) {
            slots_.assign(cap, Slot{});
            mask_ = cap - 1u;
            max_load_ = cap >> 1;
            shift_ = 64u - static_cast<uint32_t>(std::countr_zero(cap));
            gen_ = 1u;
            return;
        }
        if (++gen_ == 0u) [[unlikely]] {
            for (auto& s : slots_) s.gen = 0u;
            gen_ = 1u;
        }
    }

    void release_if_huge(size_t max_slots = 262144u) noexcept {
        if (slots_.capacity() > max_slots) {
            std::vector<Slot>().swap(slots_);
            mask_ = 0;
            max_load_ = 0;
            shift_ = 64u;
            gen_ = 1u;
            count_ = 0;
        }
    }

    [[nodiscard]] VELORI_AINLINE bool insert_unique(
        uint32_t scope_id, const char* kptr, size_t klen, const char* buf_end) {
        if (count_ >= max_load_) [[unlikely]] {
            grow();
        }
        uint64_t word = 0;
        uint32_t meta = 0;
        if (klen <= 8u) [[likely]] {
            if (static_cast<size_t>(buf_end - kptr) >= 8u) [[likely]] {
                const uint64_t raw = velori::detail::load_u64_le(kptr);
                const uint64_t m = (klen == 8u) ? ~uint64_t{0} : ((uint64_t{1} << (klen * 8u)) - 1ULL);
                word = raw & m;
            } else {
                word = velori::detail::pack_first8(kptr, klen);
            }
            meta = (scope_id << 4u) | static_cast<uint32_t>(klen);
        } else {
            const uint64_t w0 = velori::detail::load_u64_le(kptr);
            const uint64_t wl = velori::detail::load_u64_le(kptr + klen - 8u);
            uint64_t h = (w0 ^ (wl * 0x9E3779B97F4A7C15ULL) ^ klen) * 0xBF58476D1CE4E5B9ULL;
            word = h ^ (h >> 30);
            meta = 0x80000000u | (scope_id << 4u) | static_cast<uint32_t>(klen & 0xFu);
        }
        Slot* __restrict const slots = slots_.data();
        const size_t mask = mask_;
        const uint32_t gen = gen_;
        size_t idx = static_cast<size_t>(((word ^ (word >> 32) ^ meta) * 0x9E3779B97F4A7C15ULL) >> shift_);
        while (slots[idx].gen == gen) {
            if (slots[idx].meta == meta && slots[idx].word == word) [[unlikely]] {
                return false;
            }
            idx = (idx + 1u) & mask;
        }
        slots[idx] = Slot{word, gen, meta};
        ++count_;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool contains_key(
        uint32_t scope_id, const char* kptr, size_t klen, const char* buf_end) const noexcept {
        if (slots_.empty()) return false;
        uint64_t word = 0;
        uint32_t meta = 0;
        if (klen <= 8u) [[likely]] {
            word = velori::detail::pack_first8_fast(kptr, klen, buf_end);
            meta = (scope_id << 4u) | static_cast<uint32_t>(klen);
        } else {
            const uint64_t w0 = velori::detail::load_u64_le(kptr);
            const uint64_t wl = velori::detail::load_u64_le(kptr + klen - 8u);
            uint64_t h = (w0 ^ (wl * 0x9E3779B97F4A7C15ULL) ^ klen) * 0xBF58476D1CE4E5B9ULL;
            word = h ^ (h >> 30);
            meta = 0x80000000u | (scope_id << 4u) | static_cast<uint32_t>(klen & 0xFu);
        }
        const size_t mask = slots_.size() - 1u;
        size_t idx = static_cast<size_t>(((word ^ (word >> 32) ^ meta) * 0x9E3779B97F4A7C15ULL) >> shift_);
        while (slots_[idx].gen == gen_) {
            if (slots_[idx].meta == meta && slots_[idx].word == word) return true;
            idx = (idx + 1u) & mask;
        }
        return false;
    }

private:
    void grow() {
        const size_t old_n = slots_.size();
        const uint32_t old_gen = gen_;
        std::vector<Slot> old_slots = std::move(slots_);
        const size_t new_n = old_n * 2u;
        slots_.assign(new_n, Slot{});
        mask_ = new_n - 1u;
        max_load_ = new_n >> 1;
        shift_ = 64u - static_cast<uint32_t>(std::countr_zero(new_n));
        gen_ = 1u;
        count_ = 0;
        const size_t mask = new_n - 1u;
        for (size_t i = 0; i < old_n; ++i) {
            const Slot& s = old_slots[i];
            if (s.gen != old_gen) continue;
            size_t idx = static_cast<size_t>(((s.word ^ (s.word >> 32) ^ s.meta) * 0x9E3779B97F4A7C15ULL) >> shift_);
            while (slots_[idx].gen == gen_) idx = (idx + 1u) & mask;
            slots_[idx] = Slot{s.word, gen_, s.meta};
            ++count_;
        }
    }

    std::vector<Slot> slots_;
    size_t mask_ = 0;
    size_t max_load_ = 0;
    size_t count_ = 0;
    uint32_t shift_ = 64u;
    uint32_t gen_ = 1u;
};

class GenerationKeyTable {
public:
    struct alignas(16) Slot {
        uint32_t gen = 0;
        uint32_t table = 0;
        uint32_t child = 0;
        uint32_t tag = 0;
    };
    static_assert(sizeof(Slot) == 16);

    void reset(size_t min_pow2 = 256) {
        const size_t cap = std::bit_ceil(min_pow2 < 64u ? 64u : min_pow2);
        count_ = 0;
        if (slots_.size() < cap) {
            slots_.assign(cap, Slot{});
            gen_ = 1u;
            return;
        }
        if (++gen_ == 0u) [[unlikely]] {
            for (auto& s : slots_) s.gen = 0u;
            gen_ = 1u;
        }
    }

    void release_if_huge(size_t max_slots = 262144u) noexcept {
        if (slots_.capacity() > max_slots) {
            std::vector<Slot>().swap(slots_);
            gen_ = 1u;
            count_ = 0;
        }
    }

    [[nodiscard]] static VELORI_AINLINE uint64_t hash_key(uint32_t scope, std::string_view k) noexcept {
        const size_t n = k.size();
        const uint64_t w = (n <= 8u)
            ? velori::detail::pack_first8(k.data(), n)
            : (velori::detail::load_u64_le(k.data()) ^
               (velori::detail::load_u64_le(k.data() + n - 8u) * 0x9E3779B97F4A7C15ULL));
        uint64_t z = w ^ ((static_cast<uint64_t>(scope) + (n << 16)) * 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    template <typename KeyAtFn>
    [[nodiscard]] VELORI_AINLINE size_t find_slot(
        uint32_t table, std::string_view key, uint64_t h, KeyAtFn&& key_at) const noexcept {
        const size_t mask = slots_.size() - 1u;
        const uint32_t tag = static_cast<uint32_t>(h >> 32) | 1u;
        size_t slot = static_cast<size_t>(h) & mask;
        while (slots_[slot].gen == gen_) {
            const Slot& s = slots_[slot];
            if (s.tag == tag && s.table == table && velori::detail::fast_eq(key_at(s.child), key)) {
                return slot;
            }
            slot = (slot + 1u) & mask;
        }
        return slot;
    }

    [[nodiscard]] VELORI_AINLINE uint32_t child_at_slot(size_t slot) const noexcept {
        return slots_[slot].gen == gen_ ? slots_[slot].child : 0u;
    }

    template <typename KeyAtFn>
    void insert_at(size_t slot, uint32_t table, uint32_t child, uint64_t h, KeyAtFn&& key_at) {
        if ((count_ + 1u) * 2u >= slots_.size()) [[unlikely]] {
            grow_and_rehash(key_at);
            slot = find_slot(table, key_at(child), h, key_at);
        }
        slots_[slot] = Slot{gen_, table, child, static_cast<uint32_t>(h >> 32) | 1u};
        ++count_;
    }

    template <typename KeyAtFn>
    [[nodiscard]] VELORI_AINLINE bool insert_unique_only(
        uint32_t scope, uint32_t key_id, std::string_view key, KeyAtFn&& key_at) {
        if ((count_ + 1u) * 2u >= slots_.size()) [[unlikely]] {
            grow_and_rehash(key_at);
        }
        const uint64_t h = hash_key(scope, key);
        const size_t slot = find_slot(scope, key, h, key_at);
        if (slots_[slot].gen == gen_) return false;
        slots_[slot] = Slot{gen_, scope, key_id, static_cast<uint32_t>(h >> 32) | 1u};
        ++count_;
        return true;
    }

private:
    template <typename KeyAtFn>
    void grow_and_rehash(KeyAtFn&& key_at) {
        const size_t old_n = slots_.size();
        const uint32_t old_gen = gen_;
        std::vector<Slot> old_slots = std::move(slots_);
        slots_.assign(old_n * 2u, Slot{});
        gen_ = 1u;
        count_ = 0;
        const size_t mask = slots_.size() - 1u;
        for (size_t i = 0; i < old_n; ++i) {
            const Slot& item = old_slots[i];
            if (item.gen != old_gen) continue;
            const uint64_t h = hash_key(item.table, key_at(item.child));
            size_t slot = static_cast<size_t>(h) & mask;
            while (slots_[slot].gen == gen_) slot = (slot + 1u) & mask;
            slots_[slot] = Slot{gen_, item.table, item.child, static_cast<uint32_t>(h >> 32) | 1u};
            ++count_;
        }
    }

    std::vector<Slot> slots_;
    uint32_t gen_ = 1u;
    size_t count_ = 0;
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

    enum Flags : uint8_t {
        KeyInArena   = 1u << 0,
        ValueInArena = 1u << 1,
    };

    [[nodiscard]] VELORI_AINLINE bool key_in_arena() const noexcept { return (flags & KeyInArena) != 0; }
    [[nodiscard]] VELORI_AINLINE bool value_in_arena() const noexcept { return (flags & ValueInArena) != 0; }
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

    static Scratch& tls_scratch() noexcept {
        thread_local Scratch sc;
        return sc;
    }

    CoreStagingTree(std::string_view src, StringArena& arena, Scratch& scratch,
                    NodeKind root_kind = NodeKind::Object, uint8_t root_state = 0)
        : src_(src), arena_(arena), nodes_(scratch.nodes), keys_(scratch.keys) {
        nodes_.clear();
        nodes_.reserve((src.size() / 24u) + 32u);
        keys_.reset(std::max<size_t>(256u, std::bit_ceil((src.size() / 40u) + 64u)));
        StagingNode root{};
        root.kind = root_kind;
        root.state = root_state;
        (void)nodes_.push_back(root);
    }

    [[nodiscard]] PodBuffer<StagingNode>& nodes() noexcept { return nodes_; }
    [[nodiscard]] const PodBuffer<StagingNode>& nodes() const noexcept { return nodes_; }
    [[nodiscard]] StringArena& arena() noexcept { return arena_; }
    [[nodiscard]] std::string_view source() const noexcept { return src_; }

    [[nodiscard]] VELORI_AINLINE StagingToken source_token(size_t off, size_t len) const noexcept {
        return StagingToken{static_cast<uint32_t>(off), static_cast<uint32_t>(len), false};
    }

    [[nodiscard]] VELORI_AINLINE StagingToken stored_token(std::string_view text) {
        return StagingToken{arena_.append(text), static_cast<uint32_t>(text.size()), true};
    }

    [[nodiscard]] VELORI_AINLINE std::string_view view_token(StagingToken tok) const noexcept {
        return tok.arena ? arena_.view(tok.offset, tok.size)
                         : std::string_view(src_.data() + tok.offset, tok.size);
    }

    [[nodiscard]] VELORI_AINLINE std::string_view key_at(uint32_t id) const noexcept {
        const StagingNode& n = nodes_[id];
        return n.key_in_arena() ? arena_.view(n.key, n.key_size)
                                : std::string_view(src_.data() + n.key, n.key_size);
    }

    [[nodiscard]] VELORI_AINLINE std::string_view val_at(uint32_t id) const noexcept {
        const StagingNode& n = nodes_[id];
        return n.value_in_arena() ? arena_.view(n.value, n.value_size)
                                  : std::string_view(src_.data() + n.value, n.value_size);
    }

    struct ProbeResult {
        uint32_t child = 0;
        size_t slot = kUnprobed;
        uint64_t hash = 0;
    };

    [[nodiscard]] VELORI_AINLINE ProbeResult probe_key(uint32_t parent_id, StagingToken key) const noexcept {
        const StagingNode& parent = nodes_[parent_id];
        if (!parent.first) return {};
        const std::string_view text = view_token(key);
        if (parent.small_width == kIndexedWidth) {
            const uint64_t h = GenerationKeyTable::hash_key(parent_id, text);
            const size_t slot = keys_.find_slot(parent_id, text, h, [this](uint32_t id) { return key_at(id); });
            return ProbeResult{keys_.child_at_slot(slot), slot, h};
        }
        const StagingNode* base = nodes_.data();
        for (uint32_t c = parent.first; c != 0u; c = base[c].next) {
            if (base[c].key_size == text.size() && velori::detail::fast_eq(key_at(c), text)) {
                return ProbeResult{c, kUnprobed, 0};
            }
        }
        return {};
    }

    [[nodiscard]] VELORI_AINLINE uint32_t link_raw(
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
                                size_t hint_slot = kUnprobed, uint64_t hint_hash = 0) {
        auto key_fn = [this](uint32_t id) { return key_at(id); };
        StagingNode& p = nodes_[parent_id];
        if (p.small_width == kIndexedWidth) {
            const uint64_t h = (hint_slot != kUnprobed) ? hint_hash : GenerationKeyTable::hash_key(parent_id, key_at(child_id));
            const size_t slot = (hint_slot != kUnprobed) ? hint_slot : keys_.find_slot(parent_id, key_at(child_id), h, key_fn);
            keys_.insert_at(slot, parent_id, child_id, h, key_fn);
            return;
        }
        if (++p.small_width < kIndexedWidth) return;
        for (uint32_t item = p.first; item != 0u; item = nodes_[item].next) {
            const std::string_view k = key_at(item);
            const uint64_t h = GenerationKeyTable::hash_key(parent_id, k);
            const size_t s = keys_.find_slot(parent_id, k, h, key_fn);
            keys_.insert_at(s, parent_id, item, h, key_fn);
        }
    }

    [[nodiscard]] VELORI_AINLINE uint32_t append_child(
        uint32_t parent_id, StagingToken key, NodeKind kind, uint8_t state = 0) {
        const uint32_t id = link_raw(parent_id, key, kind, state);
        if (nodes_[parent_id].kind == NodeKind::Object) {
            register_indexed_child(parent_id, id);
        }
        return id;
    }

    // Single-allocation unchecked `TapeNode*` preorder materialization (`0` capacity branches!).
    void emit_tape(TapeBuilder& tape, uint32_t root_id = 0u) const {
        TapeNode* const base_out = tape.nodes().data();
        TapeNode* out = tape.reserve_raw_batch(nodes_.size() + 2u);
        TapeNode* const new_base = tape.nodes().data();
        (void)base_out;
        emit_node_raw(tape, new_base, out, root_id, 0u);
        tape.commit_raw_batch(out);
        tape.finish();
    }

private:
    void emit_node_raw(TapeBuilder& tape, TapeNode* __restrict tape_base,
                       TapeNode*& __restrict out, uint32_t id, uint32_t parent_tape_idx) const {
        const StagingNode* const sbase = nodes_.data();
        const StagingNode& n = sbase[id];
        const auto cur_idx = static_cast<uint32_t>(out - tape_base);
        uint32_t k_pack = n.key_size;
        if (k_pack > TapeNode::kMaxFastKey) [[unlikely]] {
            k_pack = TapeNode::kKeySentinel;
            tape.overflows().push_back(OverflowSpan{cur_idx, n.key_size, n.value_size});
        }
        if (n.kind == NodeKind::Object || n.kind == NodeKind::Array) {
            *out++ = TapeNode::make_container(n.kind, parent_tape_idx, n.key, k_pack, cur_idx + 1u, n.key_in_arena());
            for (uint32_t c = n.first; c != 0u; c = sbase[c].next) {
                const StagingNode& cn = sbase[c];
                if (cn.kind == NodeKind::Object || cn.kind == NodeKind::Array) {
                    emit_node_raw(tape, tape_base, out, c, cur_idx);
                } else {
                    const auto leaf_idx = static_cast<uint32_t>(out - tape_base);
                    uint32_t ck = cn.key_size;
                    uint32_t cv = cn.value_size;
                    if (ck > TapeNode::kMaxFastKey || cv > TapeNode::kMaxFastVal) [[unlikely]] {
                        if (ck > TapeNode::kMaxFastKey) ck = TapeNode::kKeySentinel;
                        if (cv > TapeNode::kMaxFastVal) cv = TapeNode::kValSentinel;
                        tape.overflows().push_back(OverflowSpan{leaf_idx, cn.key_size, cn.value_size});
                    }
                    const bool bval = (cn.kind == NodeKind::Bool) && cn.value_size > 0u &&
                                      (val_at(c)[0] == 't' || val_at(c)[0] == 'T' ||
                                       val_at(c)[0] == '1' || val_at(c)[0] == 'y' || val_at(c)[0] == 'o');
                    *out++ = TapeNode::make_fast_leaf(
                        cn.kind, cur_idx, cn.key, ck, cn.value, cv, bval, cn.key_in_arena(), cn.value_in_arena());
                }
            }
            tape_base[cur_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
        } else {
            uint32_t v_pack = n.value_size;
            if (v_pack > TapeNode::kMaxFastVal) [[unlikely]] {
                if (k_pack != TapeNode::kKeySentinel) {
                    tape.overflows().push_back(OverflowSpan{cur_idx, n.key_size, n.value_size});
                }
                v_pack = TapeNode::kValSentinel;
            }
            const bool bval = (n.kind == NodeKind::Bool) && n.value_size > 0u &&
                              (val_at(id)[0] == 't' || val_at(id)[0] == 'T');
            *out++ = TapeNode::make_fast_leaf(
                n.kind, parent_tape_idx, n.key, k_pack, n.value, v_pack, bval, n.key_in_arena(), n.value_in_arena());
        }
    }

    std::string_view src_;
    StringArena& arena_;
    PodBuffer<StagingNode>& nodes_;
    GenerationKeyTable& keys_;
};

// Zero-Tape `ValueCursor` adapter over `CoreStagingTree` (`from_toml<T>`, `from_ini<T>`).
class StagingValueCursor {
public:
    static constexpr bool kHasAttributes = false;
    static constexpr bool kPluralizeTags = false;

    StagingValueCursor(const CoreStagingTree& tree, uint32_t id, size_t bom = 0) noexcept
        : tree_(tree), id_(id), bom_(bom) {}

    [[nodiscard]] VELORI_AINLINE size_t offset() const noexcept {
        const StagingNode& n = tree_.nodes()[id_];
        return bom_ + ((!n.key_in_arena() && n.key_size > 0) ? n.key : (!n.value_in_arena() ? n.value : 0u));
    }
    [[nodiscard]] VELORI_AINLINE bool is_null() const noexcept { return tree_.nodes()[id_].kind == NodeKind::Null; }
    VELORI_AINLINE void consume_null() noexcept {}
    [[nodiscard]] constexpr bool strict_types() const noexcept { return false; }
    [[nodiscard]] constexpr bool allow_singular_tags() const noexcept { return false; }
    [[nodiscard]] constexpr bool skip(Error&) noexcept { return true; }

    [[nodiscard]] VELORI_AINLINE bool check_sequence(Error& err) const noexcept {
        if (tree_.nodes()[id_].kind == NodeKind::Array) return true;
        err = Error{ErrorCode::TypeMismatch, offset(), "expected sequence"};
        return false;
    }

    [[nodiscard]] VELORI_AINLINE bool check_mapping(Error& err) const noexcept {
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
            const size_t koff = bom_ + (cn.key_in_arena() ? 0u : cn.key);
            if (!on_member(tree_.key_at(c), cn.key_in_arena(), koff, sub)) return false;
        }
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool read_scalar(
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

} // namespace velori::core
