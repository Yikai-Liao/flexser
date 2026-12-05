// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/document.hpp — Sealed Thread-Safe `Document`, `Node` & `TapeBuilder`
// ----------------------------------------------------------------------------
// Maintains two strict architectural invariants:
//   1. Once `parse()` completes, `Document` has ZERO mutable state (`const`
//      queries are 100% lock-free thread-safe and never reallocate `arena_`).
//   2. `Node` is a 16-byte Null-Object value handle (`{const DocumentStorage*, idx}`)
//      that eliminates pointer-chasing and null-check pyramids.
// ============================================================================

#include "arena.hpp"
#include "attribute.hpp"
#include "macros.hpp"
#include "numbers.hpp"
#include "result.hpp"
#include "tape.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser {

class Document;
class DocumentStorage;
class TapeBuilder;

class Node {
public:
    constexpr Node() noexcept = default;
    Node(const Document* doc, uint32_t idx) noexcept;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return doc_ != nullptr && idx_ != TapeNode::kNullIdx;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return valid(); }
    [[nodiscard]] constexpr bool empty() const noexcept { return !valid(); }
    [[nodiscard]] constexpr bool is_null() const noexcept {
        return !valid() || kind() == NodeKind::Null;
    }

    [[nodiscard]] NodeKind kind() const noexcept;
    [[nodiscard]] bool is_element() const noexcept { return valid() && kind() == NodeKind::Element; }
    [[nodiscard]] bool is_object() const noexcept { return valid() && kind() == NodeKind::Object; }
    [[nodiscard]] bool is_array() const noexcept { return valid() && kind() == NodeKind::Array; }
    [[nodiscard]] bool is_bool() const noexcept { return valid() && kind() == NodeKind::Bool; }
    [[nodiscard]] bool is_int() const noexcept { return valid() && kind() == NodeKind::Int; }
    [[nodiscard]] bool is_float() const noexcept { return valid() && kind() == NodeKind::Float; }
    [[nodiscard]] bool is_decimal() const noexcept { return valid() && kind() == NodeKind::Decimal; }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || is_float() || is_decimal(); }
    [[nodiscard]] bool is_bytes() const noexcept { return valid() && kind() == NodeKind::Bytes; }
    [[nodiscard]] bool is_symbol() const noexcept { return valid() && kind() == NodeKind::Symbol; }
    [[nodiscard]] bool is_keyword() const noexcept { return valid() && kind() == NodeKind::Keyword; }
    [[nodiscard]] bool is_set() const noexcept { return valid() && kind() == NodeKind::Set; }
    [[nodiscard]] bool is_tuple() const noexcept { return valid() && kind() == NodeKind::Tuple; }
    [[nodiscard]] bool is_tagged() const noexcept { return valid() && kind() == NodeKind::Tagged; }
    [[nodiscard]] bool is_record() const noexcept { return valid() && kind() == NodeKind::RecordNode; }
    [[nodiscard]] bool is_ref() const noexcept { return valid() && kind() == NodeKind::Ref; }
    [[nodiscard]] bool is_undefined() const noexcept { return valid() && kind() == NodeKind::Undefined; }
    [[nodiscard]] bool is_string() const noexcept {
        if (!valid()) return false;
        const NodeKind k = kind();
        return k == NodeKind::String || k == NodeKind::Text || k == NodeKind::CData;
    }
    [[nodiscard]] bool is_text() const noexcept {
        if (!valid()) return false;
        const NodeKind k = kind();
        return k == NodeKind::Text || k == NodeKind::CData;
    }
    [[nodiscard]] bool is_container() const noexcept;

    [[nodiscard]] std::string_view name() const noexcept;
    [[nodiscard]] std::string_view key() const noexcept { return name(); }
    [[nodiscard]] Format format() const noexcept;
    [[nodiscard]] std::string_view local_name() const noexcept {
        const auto n = name();
        const auto pos = n.find(':');
        return pos == std::string_view::npos ? n : n.substr(pos + 1u);
    }
    [[nodiscard]] std::string_view prefix() const noexcept {
        const auto n = name();
        const auto pos = n.find(':');
        return pos == std::string_view::npos ? std::string_view{} : n.substr(0, pos);
    }
    [[nodiscard]] std::string_view text() const noexcept;
    [[nodiscard]] std::span<const std::byte> as_bytes() const noexcept {
        const auto sv = text();
        return std::span<const std::byte>(reinterpret_cast<const std::byte*>(sv.data()), sv.size());
    }
    [[nodiscard]] std::string_view as_str(std::string_view fallback = {}) const noexcept {
        if (!valid() || kind() == NodeKind::Null || kind() == NodeKind::Undefined) return fallback;
        return text();
    }
    // Lossless accessors for Tagged, Ref, RecordNode, and duplicate-key maps
    [[nodiscard]] std::string_view tag() const noexcept;
    [[nodiscard]] Node tagged_value() const noexcept;
    [[nodiscard]] uint32_t ref_target_index() const noexcept;
    [[nodiscard]] Node deref(uint32_t max_hops = 64u) const noexcept;
    [[nodiscard]] size_t args_count() const noexcept;
    [[nodiscard]] Node arg(size_t idx) const noexcept;
    [[nodiscard]] Node prop(std::string_view key_name) const noexcept;
    [[nodiscard]] size_t props_count() const noexcept;
    [[nodiscard]] bool has_block() const noexcept { return is_record() && static_cast<bool>(child(detail::kRecordBlockKey)); }
    [[nodiscard]] Node block() const noexcept { return is_record() ? child(detail::kRecordBlockKey) : Node{}; }
    [[nodiscard]] size_t count_named(std::string_view key_name) const noexcept;
    [[nodiscard]] std::string inner_text() const;
    [[nodiscard]] bool has_attrs() const noexcept;
    [[nodiscard]] bool key_in_arena() const noexcept;
    [[nodiscard]] bool val_in_arena() const noexcept;
    [[nodiscard]] bool attrs_in_arena() const noexcept;
    [[nodiscard]] size_t byte_offset() const noexcept;

    template <typename T>
    [[nodiscard]] std::optional<T> try_as() const noexcept;

    template <typename T>
    [[nodiscard]] T as(T fallback = T{}) const noexcept {
        return try_as<T>().value_or(fallback);
    }

    [[nodiscard]] Node parent() const noexcept;
    [[nodiscard]] Node first_child() const noexcept;
    [[nodiscard]] Node next_sibling() const noexcept;
    [[nodiscard]] Node child(std::string_view target_name) const noexcept;
    [[nodiscard]] Node next_sibling(std::string_view target_name) const noexcept;
    [[nodiscard]] Node at(size_t array_idx) const noexcept;
    [[nodiscard]] size_t size() const noexcept;

    [[nodiscard]] bool contains(std::string_view key_name) const noexcept {
        return static_cast<bool>(child(key_name));
    }
    [[nodiscard]] Node operator[](std::string_view key) const noexcept { return child(key); }
    template <std::integral Idx>
    [[nodiscard]] Node operator[](Idx array_idx) const noexcept { return at(static_cast<size_t>(array_idx)); }

    [[nodiscard]] AttributeRange attributes() const noexcept;
    [[nodiscard]] Attribute attr(std::string_view attr_name) const noexcept {
        return attributes().find(attr_name);
    }
    [[nodiscard]] bool has_attr(std::string_view attr_name) const noexcept {
        return static_cast<bool>(attr(attr_name));
    }
    template <typename T>
    [[nodiscard]] T attr(std::string_view attr_name, T fallback = T{}) const noexcept {
        return attr(attr_name).as<T>(fallback);
    }
    template <typename T>
    [[nodiscard]] std::optional<T> try_attr(std::string_view attr_name) const noexcept {
        return attr(attr_name).try_as<T>();
    }

    class ChildRange;
    class DescendantRange {
    public:
        struct Iter {
            const DocumentStorage* doc = nullptr;
            uint32_t cur = TapeNode::kNullIdx;
            uint32_t end = TapeNode::kNullIdx;
            std::string_view filter{};
            uint64_t filter_w0 = 0;

            void skip_non_matching() noexcept;
            [[nodiscard]] Node operator*() const noexcept { return doc ? Node(*doc, cur) : Node{}; }
            Iter& operator++() noexcept {
                ++cur;
                skip_non_matching();
                return *this;
            }
            [[nodiscard]] bool operator==(const Iter& o) const noexcept { return cur == o.cur; }
            [[nodiscard]] bool operator!=(const Iter& o) const noexcept { return cur != o.cur; }
        };
        [[nodiscard]] Iter begin() const noexcept {
            Iter it{doc_, start_, end_, filter_, filter_w0_};
            it.skip_non_matching();
            return it;
        }
        [[nodiscard]] Iter end() const noexcept { return Iter{doc_, end_, end_, filter_, filter_w0_}; }

    private:
        friend class Node;
        const DocumentStorage* doc_ = nullptr;
        uint32_t start_ = TapeNode::kNullIdx;
        uint32_t end_ = TapeNode::kNullIdx;
        std::string_view filter_{};
        uint64_t filter_w0_ = 0;
    };

    [[nodiscard]] ChildRange children(std::string_view tag_filter = {}) const noexcept;
    [[nodiscard]] ChildRange all_children() const noexcept;
    [[nodiscard]] DescendantRange descendants(std::string_view tag_filter = {}) const noexcept;
    [[nodiscard]] bool is_ancestor_of(Node other) const noexcept;

    [[nodiscard]] constexpr uint32_t raw_index() const noexcept { return idx_; }
    [[nodiscard]] const Document* document() const noexcept;

    [[nodiscard]] constexpr bool operator==(const Node& o) const noexcept {
        return doc_ == o.doc_ && idx_ == o.idx_;
    }
    [[nodiscard]] constexpr bool operator!=(const Node& o) const noexcept { return !(*this == o); }

private:
    friend class Document;
    constexpr Node(const DocumentStorage& storage, uint32_t idx) noexcept
        : doc_(&storage), idx_(idx) {}
    const DocumentStorage* doc_ = nullptr;
    uint32_t idx_ = TapeNode::kNullIdx;
};

class Node::ChildRange {
public:
    struct Iter {
        Node cur{};
        std::string_view filter{};
        bool only_elements_or_keyed = false;

        [[nodiscard]] Node operator*() const noexcept { return cur; }
        Iter& operator++() noexcept {
            if (!filter.empty()) {
                cur = cur.next_sibling(filter);
            } else {
                cur = cur.next_sibling();
                if (only_elements_or_keyed) {
                    while (cur && ((cur.kind() != NodeKind::Element && cur.name().empty()) ||
                                   cur.name() == detail::kRecordBlockKey)) {
                        cur = cur.next_sibling();
                    }
                }
            }
            return *this;
        }
        [[nodiscard]] bool operator==(const Iter& o) const noexcept { return cur == o.cur; }
        [[nodiscard]] bool operator!=(const Iter& o) const noexcept { return cur != o.cur; }
    };

    [[nodiscard]] Iter begin() const noexcept { return Iter{first_, filter_, filter_unnamed_}; }
    [[nodiscard]] Iter end() const noexcept { return Iter{Node{}, filter_, filter_unnamed_}; }

private:
    friend class Node;
    Node first_{};
    std::string_view filter_{};
    bool filter_unnamed_ = false;
};

namespace core { struct TapeView; }

// Holds the sealed tape and referenced bytes at a stable address.
class DocumentStorage {
    const Document* owner_ = nullptr;
    [[nodiscard]] const OverflowSpan* find_overflow(uint32_t idx) const noexcept {
        if (overflow_.empty()) return nullptr;
        const OverflowSpan* b = overflow_.data();
        // A contiguous run from the first record can be indexed by node distance.
        const size_t offset = static_cast<size_t>(idx - b->node_idx);
        if (offset < overflow_.size() && b[offset].node_idx == idx &&
            (offset == 0 || b[offset - 1].node_idx < idx)) {
            return b + offset;
        }
        const OverflowSpan* e = b + overflow_.size();
        const auto* it = std::lower_bound(
            b, e, idx, [](const OverflowSpan& s, uint32_t target) { return s.node_idx < target; });
        return (it != e && it->node_idx == idx) ? it : nullptr;
    }

    [[nodiscard]] uint32_t resolve_key_len(uint32_t idx, const TapeNode& n) const noexcept {
        const uint32_t kl = n.raw_key_len();
        if (kl != TapeNode::kKeySentinel) [[likely]] return kl;
        const auto* ov = find_overflow(idx);
        return ov ? ov->key_len : 0u;
    }

    [[nodiscard]] uint32_t resolve_val_len(uint32_t idx, const TapeNode& n) const noexcept {
        const uint32_t vl = n.raw_val_len();
        if (vl != TapeNode::kValSentinel) [[likely]] return vl;
        const auto* ov = find_overflow(idx);
        return ov ? ov->val_len : 0u;
    }

    [[nodiscard]] std::string_view node_key(uint32_t idx) const noexcept {
        const TapeNode& n = nodes_[idx];
        const uint32_t klen = resolve_key_len(idx, n);
        if (klen == 0u) return {};
        const char* base = n.has_key_in_arena() ? arena_.base() : input_;
        return std::string_view(base + n.key_or_len, klen);
    }

    [[nodiscard]] std::string_view leaf_value(uint32_t idx) const noexcept {
        const TapeNode& n = nodes_[idx];
        const uint32_t vlen = resolve_val_len(idx, n);
        if (vlen == 0u) {
            if (n.kind() == NodeKind::Bool) return n.bool_val() ? "true" : "false";
            return {};
        }
        const char* base = n.has_val_in_arena() ? arena_.base() : input_;
        return std::string_view(base + n.val_or_end, vlen);
    }

    [[nodiscard]] AttributeRange element_attributes(uint32_t idx) const noexcept {
        const TapeNode& n = nodes_[idx];
        if (n.kind() != NodeKind::Element || !n.has_attrs()) return AttributeRange{};
        if (n.has_arena_attrs()) [[unlikely]] {
            const auto* ov = find_overflow(idx);
            return ov ? AttributeRange(arena_.base(), ov->val_len) : AttributeRange{};
        }
        const uint32_t klen = resolve_key_len(idx, n);
        const uint32_t alen = resolve_val_len(idx, n);
        return AttributeRange(std::string_view(input_ + n.key_or_len + klen, alen));
    }

    [[nodiscard]] const TapeNode* raw_nodes() const noexcept { return nodes_.data(); }
    [[nodiscard]] const char* input_base() const noexcept { return input_; }
    [[nodiscard]] const char* input_end() const noexcept { return input_ ? input_ + input_len_ : nullptr; }

    PodBuffer<TapeNode> nodes_;
    StringArena arena_;
    PodBuffer<OverflowSpan> overflow_;
    std::unique_ptr<char[]> owned_storage_;
    const char* input_ = nullptr;
    size_t input_len_ = 0;
    Format format_ = Format::Auto;
    size_t owned_len_ = 0;

    friend class Node;
    friend class Document;
    friend class TapeBuilder;
};

class Document {
public:
    Document() noexcept = default;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    Document(Document&& other) noexcept { *this = std::move(other); }
    Document& operator=(Document&& other) noexcept {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            if (storage_) storage_->owner_ = this;
        }
        return *this;
    }

    // Attaches the bytes before building the tape. Moves transfer the whole block.
    void attach_owned_input(std::string&& buf) {
        auto& storage = ensure_storage();
        const size_t n = buf.size();
        storage.owned_storage_ = std::make_unique<char[]>(n + 16u);
        if (n > 0) std::memcpy(storage.owned_storage_.get(), buf.data(), n);
        storage.input_ = storage.owned_storage_.get();
        storage.input_len_ = n;
        storage.owned_len_ = n;
    }

    [[nodiscard]] bool owns_input() const noexcept {
        return storage_ && storage_->owned_storage_ != nullptr;
    }

    // Retained as a zero-cost no-op for API familiarity; `Document` is already
    // sealed and 100% immutable immediately upon `parse()` completion.
    void materialize_escapes() const noexcept {}
    void build_name_index() const noexcept {}
    [[nodiscard]] constexpr bool has_name_index() const noexcept { return true; }

    [[nodiscard]] Format format() const noexcept {
        return storage_ ? storage_->format_ : Format::Auto;
    }
    [[nodiscard]] size_t node_count() const noexcept {
        return storage_ ? storage_->nodes_.size() : 0u;
    }
    [[nodiscard]] size_t memory_bytes_used() const noexcept {
        if (!storage_) return 0;
        const auto& s = *storage_;
        return s.nodes_.size() * sizeof(TapeNode) + s.arena_.size()
             + s.overflow_.size() * sizeof(OverflowSpan);
    }
    [[nodiscard]] size_t memory_bytes_allocated() const noexcept {
        if (!storage_) return 0;
        const auto& s = *storage_;
        return s.nodes_.capacity() * sizeof(TapeNode) + s.arena_.capacity()
             + s.overflow_.capacity() * sizeof(OverflowSpan);
    }
    [[nodiscard]] std::string_view raw_input() const noexcept {
        return storage_ && storage_->input_ ? std::string_view(storage_->input_, storage_->input_len_)
                                            : std::string_view{};
    }
    void trim_scratch_if_huge() noexcept {
        if (!storage_) return;
        storage_->nodes_.shrink_if_huge(262144u);
        storage_->arena_.shrink_if_huge(4u * 1024u * 1024u);
        storage_->overflow_.shrink_if_huge(32768u);
    }

    // Returns the semantic document root:
    //   - XML: the root `<Element>` child of sentinel node `0`
    //   - JSON / TOML / YAML / INI / .env: the top-level value node (`1`)
    [[nodiscard]] Node root() const noexcept {
        if (node_count() <= 1u) return Node{};
        if (format() == Format::Xml) {
            uint32_t cur = 1u;
            const auto n = static_cast<uint32_t>(node_count());
            while (cur < n) {
                const TapeNode& tn = storage_->nodes_[cur];
                if (tn.kind() == NodeKind::Element) return Node(*storage_, cur);
                cur = tn.is_container() ? tn.val_or_end : (cur + 1u);
            }
            return Node(*storage_, 0u);
        }
        return Node(*storage_, 1u);
    }

    [[nodiscard]] Node virtual_root() const noexcept {
        return node_count() == 0 ? Node{} : Node(*storage_, 0u);
    }

    [[nodiscard]] Node operator[](std::string_view key) const noexcept {
        const Node r = root();
        if (!r) return Node{};
        if (format() == Format::Xml && detail::fast_eq(r.name(), key)) return r;
        return r.child(key);
    }
    template <std::integral Idx>
    [[nodiscard]] Node operator[](Idx idx) const noexcept { return root().at(static_cast<size_t>(idx)); }

private:
    DocumentStorage& ensure_storage() {
        if (!storage_) {
            storage_ = std::make_unique<DocumentStorage>();
            storage_->owner_ = this;
        }
        return *storage_;
    }
    [[nodiscard]] const TapeNode* raw_nodes() const noexcept {
        return storage_ ? storage_->raw_nodes() : nullptr;
    }
    [[nodiscard]] const char* input_base() const noexcept { return raw_input().data(); }
    [[nodiscard]] const char* input_end() const noexcept {
        return storage_ ? storage_->input_end() : nullptr;
    }
    [[nodiscard]] std::string_view node_key(uint32_t idx) const noexcept {
        return storage_->node_key(idx);
    }
    [[nodiscard]] std::string_view leaf_value(uint32_t idx) const noexcept {
        return storage_->leaf_value(idx);
    }
    [[nodiscard]] const char* arena_base() const noexcept {
        return storage_ ? storage_->arena_.base() : nullptr;
    }
    [[nodiscard]] bool has_overflows() const noexcept {
        return storage_ && !storage_->overflow_.empty();
    }

    std::unique_ptr<DocumentStorage> storage_;
    friend class Node;
    friend class TapeBuilder;
    friend struct core::TapeView;
};

namespace core {
struct TapeView {
    const Document& doc;
    [[nodiscard]] FLEXSER_AINLINE Format format() const noexcept { return doc.format(); }
    [[nodiscard]] FLEXSER_AINLINE size_t count() const noexcept { return doc.node_count(); }
    [[nodiscard]] FLEXSER_AINLINE bool has_overflows() const noexcept { return doc.has_overflows(); }
    [[nodiscard]] FLEXSER_AINLINE const TapeNode* raw_nodes() const noexcept { return doc.raw_nodes(); }
    [[nodiscard]] FLEXSER_AINLINE const char* input_base() const noexcept { return doc.input_base(); }
    [[nodiscard]] FLEXSER_AINLINE const char* input_end() const noexcept { return doc.input_end(); }
    [[nodiscard]] FLEXSER_AINLINE const char* arena_base() const noexcept { return doc.arena_base(); }
    [[nodiscard]] FLEXSER_AINLINE std::string_view node_key(uint32_t idx) const noexcept { return doc.node_key(idx); }
    [[nodiscard]] FLEXSER_AINLINE std::string_view leaf_value(uint32_t idx) const noexcept { return doc.leaf_value(idx); }
};
} // namespace core

inline Node::Node(const Document* doc, uint32_t idx) noexcept
    : doc_(doc ? doc->storage_.get() : nullptr), idx_(idx) {}

inline const Document* Node::document() const noexcept {
    return doc_ ? doc_->owner_ : nullptr;
}

class TapeBuilder {
public:
    TapeBuilder(Document& doc, Format fmt, const char* input, size_t input_len, size_t estimated_nodes = 0)
        : doc_(doc.ensure_storage()) {
        doc_.nodes_.clear();
        doc_.arena_.clear();
        doc_.overflow_.clear();
        if (doc_.owned_storage_) {
            // BOM stripping can advance the view into the owned allocation.
            const auto start = reinterpret_cast<uintptr_t>(doc_.owned_storage_.get());
            const auto pos = reinterpret_cast<uintptr_t>(input);
            if (pos < start || pos - start > doc_.owned_len_) {
                doc_.owned_storage_.reset();
                doc_.owned_len_ = 0;
            }
        }
        doc_.input_ = input;
        doc_.input_len_ = input_len;
        doc_.format_ = fmt;
        const size_t cap = estimated_nodes > 0 ? estimated_nodes : ((input_len / 24u) + 16u);
        doc_.nodes_.reserve(cap);
        // Node 0 = virtual document root sentinel
        doc_.nodes_.push_back(TapeNode::make_container(NodeKind::Object, TapeNode::kNullIdx, 0, 0, 1));
    }

    [[nodiscard]] static constexpr bool check_input_size(size_t len, Error& out_err) noexcept {
        if (len > kMaxDocumentBytes) [[unlikely]] {
            out_err = Error{ErrorCode::InputTooLarge, kMaxDocumentBytes, "document exceeds 4 GiB 32-bit tape limit"};
            return false;
        }
        return true;
    }

    [[nodiscard]] StringArena& arena() noexcept { return doc_.arena_; }
    [[nodiscard]] PodBuffer<TapeNode>& nodes() noexcept { return doc_.nodes_; }
    [[nodiscard]] PodBuffer<OverflowSpan>& overflows() noexcept { return doc_.overflow_; }
    // Borrows the key bytes from the input or arena.
    [[nodiscard]] std::string_view key(uint32_t node) const noexcept { return doc_.node_key(node); }

    [[nodiscard]] FLEXSER_AINLINE TapeNode* reserve_raw_batch(size_t extra_nodes) {
        doc_.nodes_.ensure_extra(extra_nodes);
        return doc_.nodes_.data() + doc_.nodes_.size();
    }

    FLEXSER_AINLINE void commit_raw_batch(TapeNode* end_ptr) noexcept {
        doc_.nodes_.set_size(static_cast<size_t>(end_ptr - doc_.nodes_.data()));
    }

    // An empty container is complete on insertion. close_container extends its span.
    [[nodiscard]] FLEXSER_AINLINE uint32_t open_container(
        NodeKind kind, uint32_t parent_idx,
        uint32_t key_off = 0, uint32_t key_len = 0, bool key_arena = false,
        bool has_attrs = false, uint32_t attr_span_len = 0,
        bool arena_attrs = false, uint32_t arena_attrs_off = 0) {
        const auto idx = static_cast<uint32_t>(doc_.nodes_.size());
        uint32_t k_pack = key_len;
        uint32_t a_pack = attr_span_len;
        if (arena_attrs) {
            if (key_len > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
            // Store `arena_attrs_off` cleanly in `overflow_` while keeping `kValSentinel` clear unless needed
            doc_.overflow_.push_back(OverflowSpan{idx, key_len, arena_attrs_off});
            a_pack = 0u;
        } else if (key_len > TapeNode::kMaxFastKey || attr_span_len > TapeNode::kMaxFastVal) [[unlikely]] {
            if (key_len > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
            if (attr_span_len > TapeNode::kMaxFastVal) a_pack = TapeNode::kValSentinel;
            doc_.overflow_.push_back(OverflowSpan{idx, key_len, attr_span_len});
        }
        doc_.nodes_.push_back(TapeNode::make_container(
            kind, parent_idx, key_off, k_pack, idx + 1u, key_arena, has_attrs, a_pack, arena_attrs));
        return idx;
    }

    FLEXSER_AINLINE void close_container(uint32_t container_idx) noexcept {
        doc_.nodes_[container_idx].val_or_end = static_cast<uint32_t>(doc_.nodes_.size());
    }

    FLEXSER_AINLINE uint32_t emit_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t key_off, uint32_t key_len, bool key_arena,
        uint32_t val_off, uint32_t val_len, bool val_arena,
        bool bool_true_flag = false) {
        const auto idx = static_cast<uint32_t>(doc_.nodes_.size());
        uint32_t k_pack = key_len;
        uint32_t v_pack = val_len;
        if (key_len > TapeNode::kMaxFastKey || val_len > TapeNode::kMaxFastVal) [[unlikely]] {
            if (key_len > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
            if (val_len > TapeNode::kMaxFastVal) v_pack = TapeNode::kValSentinel;
            doc_.overflow_.push_back(OverflowSpan{idx, key_len, val_len});
        }
        doc_.nodes_.push_back(TapeNode::make_fast_leaf(
            kind, parent_idx, key_off, k_pack, val_off, v_pack, bool_true_flag, key_arena, val_arena));
        return idx;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container(
        NodeKind kind, uint32_t parent_idx,
        uint32_t key_off = 0, uint32_t key_len = 0, bool key_arena = false) {
        return open_container(kind, parent_idx, key_off, key_len, key_arena);
    }

    FLEXSER_AINLINE uint32_t emit_keyed_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t key_off, uint32_t key_len, bool key_arena,
        uint32_t val_off, uint32_t val_len, bool val_arena = false,
        bool bool_true_flag = false) {
        return emit_leaf(kind, parent_idx, key_off, key_len, key_arena, val_off, val_len, val_arena, bool_true_flag);
    }

    FLEXSER_AINLINE uint32_t emit_ref(
        uint32_t parent_idx, uint32_t key_off, uint32_t key_len, bool key_arena, uint32_t target_node_idx) {
        const auto idx = static_cast<uint32_t>(doc_.nodes_.size());
        uint32_t k_pack = key_len;
        if (key_len > TapeNode::kMaxFastKey) [[unlikely]] {
            k_pack = TapeNode::kKeySentinel;
            doc_.overflow_.push_back(OverflowSpan{idx, key_len, 0u});
        }
        doc_.nodes_.push_back(TapeNode::make_fast_leaf(
            NodeKind::Ref, parent_idx, key_off, k_pack, target_node_idx, 0u, false, key_arena, false));
        return idx;
    }

    FLEXSER_AINLINE void finish() noexcept {
        doc_.nodes_[0].val_or_end = static_cast<uint32_t>(doc_.nodes_.size());
    }

private:
    DocumentStorage& doc_;
};

using DocumentBuilder = TapeBuilder;

// Single-authority helper for `parse(std::string&&)`: ALWAYS attaches `owned` to `Document`
// BEFORE invoking `parse_into`, guaranteeing zero dangling views even on `<=15B` SSO strings.
namespace detail {

template <typename ParseIntoFn>
[[nodiscard]] inline Result<Document> parse_owned_with(std::string&& src, ParseIntoFn&& fn) {
    Document doc;
    doc.attach_owned_input(std::move(src));
    auto r = fn(doc, doc.raw_input());
    if (!r) return r.error();
    return doc;
}

} // namespace detail

// ============================================================================
// Inline `Node` Implementation
// ============================================================================

inline Format Node::format() const noexcept { return valid() ? doc_->format_ : Format::Auto; }

inline NodeKind Node::kind() const noexcept {
    return valid() ? doc_->nodes_[idx_].kind() : NodeKind::Null;
}

inline bool Node::is_container() const noexcept {
    return valid() && doc_->nodes_[idx_].is_container();
}

inline std::string_view Node::tag() const noexcept {
    if (!is_tagged()) return {};
    const TapeNode& n = doc_->nodes_[idx_];
    if (idx_ + 1u >= n.val_or_end) return {};
    return doc_->leaf_value(idx_ + 1u);
}

inline Node Node::tagged_value() const noexcept {
    if (!is_tagged()) return Node{};
    const TapeNode& n = doc_->nodes_[idx_];
    if (idx_ + 2u >= n.val_or_end) return Node{};
    return Node(*doc_, idx_ + 2u);
}

inline uint32_t Node::ref_target_index() const noexcept {
    if (!is_ref()) return TapeNode::kNullIdx;
    return doc_->nodes_[idx_].val_or_end;
}

inline Node Node::deref(uint32_t max_hops) const noexcept {
    if (!valid()) return Node{};
    uint32_t cur = idx_;
    const auto total = static_cast<uint32_t>(doc_->nodes_.size());
    for (uint32_t hop = 0; hop <= max_hops; ++hop) {
        if (cur == 0u || cur >= total) return Node{};
        const TapeNode& n = doc_->nodes_[cur];
        if (n.kind() != NodeKind::Ref) return Node(*doc_, cur);
        cur = n.val_or_end;
    }
    return Node{};
}

inline size_t Node::args_count() const noexcept {
    if (!is_record()) return 0u;
    size_t cnt = 0;
    for (Node c = first_child(); c; c = c.next_sibling()) {
        if (c.name().empty()) ++cnt;
    }
    return cnt;
}

inline Node Node::arg(size_t idx) const noexcept {
    if (!is_record()) return Node{};
    size_t pos = 0;
    for (Node c = first_child(); c; c = c.next_sibling()) {
        if (c.name().empty()) {
            if (pos == idx) return c;
            ++pos;
        }
    }
    return Node{};
}

inline Node Node::prop(std::string_view key_name) const noexcept {
    if (!is_record() || key_name == detail::kRecordBlockKey) return Node{};
    Node last{};
    for (Node c = child(key_name); c; c = c.next_sibling(key_name)) {
        last = c;
    }
    return last;
}

inline size_t Node::props_count() const noexcept {
    if (!is_record()) return 0u;
    size_t cnt = 0;
    for (Node c = first_child(); c; c = c.next_sibling()) {
        const auto nm = c.name();
        if (!nm.empty() && nm != detail::kRecordBlockKey) ++cnt;
    }
    return cnt;
}

inline size_t Node::count_named(std::string_view key_name) const noexcept {
    size_t cnt = 0;
    for (Node c = child(key_name); c; c = c.next_sibling(key_name)) ++cnt;
    return cnt;
}

inline std::string_view Node::name() const noexcept {
    return valid() ? doc_->node_key(idx_) : std::string_view{};
}

inline bool Node::has_attrs() const noexcept {
    return is_element() && doc_->nodes_[idx_].has_attrs();
}

inline bool Node::key_in_arena() const noexcept {
    return valid() && doc_->nodes_[idx_].has_key_in_arena();
}

inline bool Node::attrs_in_arena() const noexcept {
    return is_element() && doc_->nodes_[idx_].has_arena_attrs();
}

inline bool Node::val_in_arena() const noexcept {
    if (!valid()) return false;
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return n.has_val_in_arena();
    if (n.kind() == NodeKind::Element) {
        const uint32_t end = n.val_or_end;
        uint32_t c = idx_ + 1u;
        while (c < end) {
            const TapeNode& cn = doc_->nodes_[c];
            if (cn.kind() == NodeKind::Text || cn.kind() == NodeKind::CData) return cn.has_val_in_arena();
            c = cn.is_container() ? cn.val_or_end : (c + 1u);
        }
    }
    return false;
}

inline size_t Node::byte_offset() const noexcept {
    if (!valid()) return 0;
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.has_key_in_arena() && n.raw_key_len() > 0) return n.key_or_len;
    if (!n.is_container() && !n.has_val_in_arena()) return n.val_or_end;
    return n.key_or_len;
}

inline std::string_view Node::text() const noexcept {
    if (!valid()) return {};
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) {
        return doc_->leaf_value(idx_);
    }
    if (n.kind() == NodeKind::Element) {
        const uint32_t end = n.val_or_end;
        uint32_t c = idx_ + 1u;
        while (c < end) {
            const TapeNode& cn = doc_->nodes_[c];
            if (cn.kind() == NodeKind::Text || cn.kind() == NodeKind::CData) {
                return doc_->leaf_value(c);
            }
            c = cn.is_container() ? cn.val_or_end : (c + 1u);
        }
    }
    return {};
}

inline std::string Node::inner_text() const {
    if (!valid()) return {};
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return std::string(doc_->leaf_value(idx_));
    std::string out;
    const uint32_t end = n.val_or_end;
    for (uint32_t i = idx_ + 1u; i < end; ++i) {
        const NodeKind k = doc_->nodes_[i].kind();
        if (k == NodeKind::Text || k == NodeKind::CData) {
            out += doc_->leaf_value(i);
        }
    }
    return out;
}

template <typename T>
inline std::optional<T> Node::try_as() const noexcept {
    if (!valid()) return std::nullopt;
    const TapeNode& n = doc_->nodes_[idx_];
    if (n.kind() == NodeKind::Null) return std::nullopt;
    if constexpr (std::is_same_v<T, bool>) {
        if (n.kind() == NodeKind::Bool) return n.bool_val();
    }
    return num::parse_scalar<T>(text());
}

inline Node Node::parent() const noexcept {
    if (!valid()) return Node{};
    const uint32_t p = doc_->nodes_[idx_].parent;
    return p == TapeNode::kNullIdx ? Node{} : Node(*doc_, p);
}

inline Node Node::first_child() const noexcept {
    if (!valid()) return Node{};
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container() || idx_ + 1u >= n.val_or_end) return Node{};
    return Node(*doc_, idx_ + 1u);
}

inline Node Node::next_sibling() const noexcept {
    if (!valid() || idx_ == 0u) return Node{};
    const TapeNode& n = doc_->nodes_[idx_];
    const uint32_t p = n.parent;
    if (p == TapeNode::kNullIdx) return Node{};
    const uint32_t parent_end = doc_->nodes_[p].val_or_end;
    const uint32_t next = n.is_container() ? n.val_or_end : (idx_ + 1u);
    return next < parent_end ? Node(*doc_, next) : Node{};
}

inline Node Node::child(std::string_view target_name) const noexcept {
    if (!valid()) return Node{};
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return Node{};
    const uint32_t end = n.val_or_end;
    const size_t tlen = target_name.size();
    uint32_t cur = idx_ + 1u;
    while (cur < end) {
        const TapeNode& cn = doc_->nodes_[cur];
        if (cn.might_match_key_len(tlen)) {
            if (detail::fast_eq(doc_->node_key(cur), target_name)) {
                return Node(*doc_, cur);
            }
        }
        cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
    }
    return Node{};
}

inline Node Node::next_sibling(std::string_view target_name) const noexcept {
    if (!valid() || idx_ == 0u) return Node{};
    const TapeNode& self = doc_->nodes_[idx_];
    const uint32_t p = self.parent;
    if (p == TapeNode::kNullIdx) return Node{};
    const uint32_t end = doc_->nodes_[p].val_or_end;
    const size_t tlen = target_name.size();
    uint32_t cur = self.is_container() ? self.val_or_end : (idx_ + 1u);
    while (cur < end) {
        const TapeNode& cn = doc_->nodes_[cur];
        if (cn.might_match_key_len(tlen)) {
            if (detail::fast_eq(doc_->node_key(cur), target_name)) {
                return Node(*doc_, cur);
            }
        }
        cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
    }
    return Node{};
}

inline Node Node::at(size_t array_idx) const noexcept {
    if (!valid()) return Node{};
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return Node{};
    const uint32_t end = n.val_or_end;
    uint32_t cur = idx_ + 1u;
    size_t pos = 0;
    while (cur < end) {
        if (pos == array_idx) return Node(*doc_, cur);
        ++pos;
        const TapeNode& cn = doc_->nodes_[cur];
        cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
    }
    return Node{};
}

inline size_t Node::size() const noexcept {
    if (!valid()) return 0;
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return 0;
    const uint32_t end = n.val_or_end;
    uint32_t cur = idx_ + 1u;
    size_t cnt = 0;
    while (cur < end) {
        ++cnt;
        const TapeNode& cn = doc_->nodes_[cur];
        cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
    }
    return cnt;
}

inline AttributeRange Node::attributes() const noexcept {
    return valid() ? doc_->element_attributes(idx_) : AttributeRange{};
}

inline Node::ChildRange Node::children(std::string_view tag_filter) const noexcept {
    ChildRange r{};
    r.filter_ = tag_filter;
    r.filter_unnamed_ = tag_filter.empty();
    if (!tag_filter.empty()) {
        r.first_ = child(tag_filter);
    } else {
        Node c = first_child();
        while (c && ((c.kind() != NodeKind::Element && c.name().empty()) ||
                     c.name() == detail::kRecordBlockKey)) {
            c = c.next_sibling();
        }
        r.first_ = c;
    }
    return r;
}

inline Node::ChildRange Node::all_children() const noexcept {
    ChildRange r{};
    r.first_ = first_child();
    r.filter_unnamed_ = false;
    return r;
}

inline void Node::DescendantRange::Iter::skip_non_matching() noexcept {
    if (!doc || cur >= end) return;
    const TapeNode* base = doc->raw_nodes();
    const char* in_base = doc->input_base();
    const char* in_end  = doc->input_end();
    const size_t flen   = filter.size();
    while (cur < end) {
        const TapeNode& cn = base[cur];
        if (cn.kind() == NodeKind::Element) {
            if (flen == 0) return;
            if (cn.matches_fast_key_len(flen) && !cn.has_key_in_arena()) {
                const char* kp = in_base + cn.key_or_len;
                if (flen <= 8u) {
                    if (detail::pack_first8_fast(kp, flen, in_end) == filter_w0) return;
                } else if (detail::load_u64_le(kp) == filter_w0 &&
                           std::memcmp(kp + 8u, filter.data() + 8u, flen - 8u) == 0) {
                    return;
                }
            } else if (detail::fast_eq(doc->node_key(cur), filter)) {
                return;
            }
        }
        ++cur;
    }
}

inline Node::DescendantRange Node::descendants(std::string_view tag_filter) const noexcept {
    DescendantRange r{};
    if (!valid()) return r;
    const TapeNode& n = doc_->nodes_[idx_];
    if (!n.is_container()) return r;
    r.doc_ = doc_;
    r.start_ = idx_ + 1u;
    r.end_ = n.val_or_end;
    r.filter_ = tag_filter;
    r.filter_w0_ = detail::pack_first8(tag_filter.data(), tag_filter.size());
    return r;
}

inline bool Node::is_ancestor_of(Node other) const noexcept {
    if (!valid() || !other.valid() || doc_ != other.doc_) return false;
    const TapeNode& n = doc_->nodes_[idx_];
    return n.is_container() && idx_ < other.idx_ && other.idx_ < n.val_or_end;
}

} // namespace flexser
