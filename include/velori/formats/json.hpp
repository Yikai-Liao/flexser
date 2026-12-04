// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json.hpp — Unchecked `TapeNode*` Batch JSON DOM & Direct Serde API
// ----------------------------------------------------------------------------
// Exploits the exact structural token bound `N_nodes <= (N_tokens + 3) / 2` to
// pre-reserve `TapeNode` storage once and emit every container/leaf through a
// raw `__restrict` pointer with zero per-node capacity checks or aliasing reloads.
// ============================================================================

#include "../core/document.hpp"
#include "json_direct.hpp"
#include "json_reader.hpp"
#include "json_writer.hpp"

#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::json {
namespace detail {

class JsonTapeWriter {
public:
    JsonTapeWriter(Document& doc, const JsonCursor& cursor, Error& err)
        : tape_(doc, Format::Json, cursor.source().input.data(), cursor.source().input.size(),
                (cursor.remaining() / 2u) + 8u),
          out_(tape_.reserve_raw_batch((cursor.remaining() / 2u) + 8u)),
          base_(tape_.nodes().data()),
          source_(cursor.source()),
          err_(err) {}

    using Container = uint32_t;
    struct Span { uint32_t offset = 0, size = 0; bool in_arena = false; };
    using Key = Span;

    [[nodiscard]] VELORI_AINLINE bool key(JsonString member, Key& key) { return resolve(member, key); }

    [[nodiscard]] VELORI_AINLINE Container open(NodeKind kind, const Key& key, Container parent) {
        const auto idx = static_cast<uint32_t>(out_ - base_);
        uint32_t k_pack = key.size;
        if (k_pack > TapeNode::kMaxFastKey) [[unlikely]] {
            k_pack = TapeNode::kKeySentinel;
            tape_.overflows().push_back(OverflowSpan{idx, key.size, 0u});
        }
        *out_++ = TapeNode::make_container(kind, parent, key.offset, k_pack, idx + 1u, key.in_arena);
        return idx;
    }

    VELORI_AINLINE void close(Container child) noexcept {
        base_[child].val_or_end = static_cast<uint32_t>(out_ - base_);
    }

    VELORI_AINLINE void finish() noexcept {
        tape_.commit_raw_batch(out_);
        tape_.finish();
    }

    [[nodiscard]] VELORI_AINLINE bool string(JsonString token, const Key& key, Container parent) {
        Span value;
        if (!resolve(token, value)) return false;
        emit_raw_leaf(NodeKind::String, parent, key, value.offset, value.size, value.in_arena, false);
        return true;
    }

    VELORI_AINLINE void scalar(NodeKind kind, uint32_t offset, std::string_view raw, const Key& key, Container parent) {
        emit_raw_leaf(kind, parent, key, offset, static_cast<uint32_t>(raw.size()), false,
                      kind == NodeKind::Bool && raw.front() == 't');
    }

private:
    VELORI_AINLINE void emit_raw_leaf(
        NodeKind kind, uint32_t parent, const Span& k,
        uint32_t voff, uint32_t vlen, bool v_arena, bool bval) {
        const auto idx = static_cast<uint32_t>(out_ - base_);
        uint32_t k_pack = k.size;
        uint32_t v_pack = vlen;
        if (k_pack > TapeNode::kMaxFastKey || v_pack > TapeNode::kMaxFastVal) [[unlikely]] {
            if (k_pack > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
            if (v_pack > TapeNode::kMaxFastVal) v_pack = TapeNode::kValSentinel;
            tape_.overflows().push_back(OverflowSpan{idx, k.size, vlen});
        }
        *out_++ = TapeNode::make_fast_leaf(kind, parent, k.offset, k_pack, voff, v_pack, bval, k.in_arena, v_arena);
    }

    [[nodiscard]] VELORI_AINLINE bool resolve(JsonString token, Span& span) {
        const auto size = token.close - token.open - 1u;
        if (!source_.has_backslash) [[likely]] {
            span = {token.open + 1u, size, false};
            return true;
        }
        const char* raw_p = source_.input.data() + token.open + 1u;
        const auto* first = static_cast<const char*>(std::memchr(raw_p, '\\', size));
        if (!first) [[likely]] {
            span = {token.open + 1u, size, false};
            return true;
        }
        auto& arena = tape_.arena();
        char* dest = arena.alloc_raw(size + 4u, span.offset);
        size_t written = 0;
        if (!escape::detail::unescape_backslash_from(raw_p, size, first, dest, written, true)) [[unlikely]] {
            err_ = Error{ErrorCode::InvalidEscape, token.open, "invalid JSON string escape"};
            return false;
        }
        arena.commit_used(span.offset, written);
        span.size = static_cast<uint32_t>(written);
        span.in_arena = true;
        return true;
    }

    TapeBuilder tape_;
    TapeNode* __restrict out_ = nullptr;
    TapeNode* const base_ = nullptr;
    const JsonSource source_;
    Error& err_;
};

[[nodiscard]] inline Result<void> build_json_dom(
    Document& doc, std::string_view input, ParseOptions opts, JsonScratch& scratch) {
    return read_json_input(input, opts, scratch, [&](JsonCursor& cur, Error& err) {
        JsonTapeWriter writer(doc, cur, err);
        if (!walk_json_value(cur, writer, err)) return false;
        if (cur.empty()) writer.finish();
        return true;
    });
}

[[nodiscard]] inline Result<void> parse_tls_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
    return with_json_scratch([&](JsonScratch& scratch) { return build_json_dom(doc, input, opts, scratch); });
}

} // namespace detail

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return detail::build_json_dom(doc, input, opts, scratch_);
    }
private:
    detail::JsonScratch scratch_;
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = detail::parse_tls_into(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return detail::parse_tls_into(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view input, T& out, ParseOptions opts = {}, bool forbid_views = false) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, [&](detail::JsonCursor& cur, Error& err) {
            return detail::read_json_direct_value(cur, out, err, forbid_views);
        });
    });
}

[[nodiscard]] inline Result<void> validate(std::string_view input, ParseOptions opts = {}) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, detail::skip_json_value);
    });
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, ParseOptions opts = {}, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into(raw_input, out, opts, forbid_views);
    if (!r) return r.error();
    return out;
}

inline void write_escaped_json_string(std::string& out, std::string_view s) {
    velori::detail::ByteSink sink(s.size() + 16u);
    sink.put_double_quoted(s);
    out.append(sink.view());
}

template <typename T>
void to_string_into(const T& val, std::string& out) {
    velori::detail::ByteSink sink(out, 512u);
    detail::write_json_val(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(512u);
    detail::write_json_val(sink, val);
    return sink.to_string();
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    detail::write_dom_node_json(sink, doc.root());
    return sink.to_string();
}

} // namespace velori::json
