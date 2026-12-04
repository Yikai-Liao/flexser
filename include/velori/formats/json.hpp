// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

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
        : tape_(doc, Format::Json, cursor.source().input.data(), cursor.source().input.size(), cursor.remaining() / 2u + 16u),
          source_(cursor.source()), err_(err) {}

    using Container = uint32_t;
    struct Span { uint32_t offset = 0, size = 0; bool in_arena = false; };

    using Key = Span;

    [[nodiscard]] bool key(JsonString member, Key& key) { return resolve(member, key); }

    [[nodiscard]] Container open(NodeKind kind, const Key& key, Container parent) {
        return tape_.open_container(kind, parent, key.offset, key.size, key.in_arena);
    }

    void close(Container child) { tape_.close_container(child); }
    void finish() { tape_.finish(); }

    [[nodiscard]] VELORI_AINLINE bool string(JsonString token, const Key& key, Container parent) {
        Span value;
        if (!resolve(token, value)) return false;
        tape_.emit_leaf(NodeKind::String, parent, key.offset, key.size, key.in_arena,
                        value.offset, value.size, value.in_arena);
        return true;
    }

    void scalar(NodeKind kind, uint32_t offset, std::string_view raw, const Key& key, Container parent) {
        tape_.emit_leaf(kind, parent, key.offset, key.size, key.in_arena, offset,
                        static_cast<uint32_t>(raw.size()), false, kind == NodeKind::Bool && raw.front() == 't');
    }

private:
    [[nodiscard]] VELORI_AINLINE bool resolve(JsonString token, Span& span) {
        const auto raw = source_.bytes(token);
        const auto size = static_cast<uint32_t>(raw.size());
        const char* first = source_.first_escape(raw);
        if (!first) [[likely]] {
            span = {token.open + 1u, size, false};
            return true;
        }

        auto& arena = tape_.arena();
        char* dest = arena.alloc_raw(size + 4u, span.offset);
        size_t written = 0;
        if (!escape::detail::unescape_backslash_from(raw.data(), size, first, dest, written, true)) [[unlikely]] {
            err_ = Error{ErrorCode::InvalidEscape, token.open, "invalid JSON string escape"};
            return false;
        }
        arena.commit_used(span.offset, written);
        span.size = static_cast<uint32_t>(written);
        span.in_arena = true;
        return true;
    }

    TapeBuilder tape_;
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
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, ParseOptions opts = {}) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, [&](detail::JsonCursor& cur, Error& err) {
            return detail::read_json_direct_value(cur, out, err);
        });
    });
}

[[nodiscard]] inline Result<void> validate(std::string_view input, ParseOptions opts = {}) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, detail::skip_json_value);
    });
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, ParseOptions opts = {}) {
    T out{};
    auto r = read_direct_into(raw_input, out, opts);
    if (!r) return r.error();
    return out;
}

inline void write_escaped_json_string(std::string& out, std::string_view s) {
    velori::detail::ByteSink sink(s.size() + 16u);
    sink.put_json_quoted(s);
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
