// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/parser.hpp — Thin Public XML 1.0 Header (Zero `<hwy/highway.h>` Leak)
// ============================================================================

#include "../core/attribute.hpp"
#include "../core/document.hpp"
#include "../core/result.hpp"
#include "../core/serde.hpp"
#include "../core/small_stack.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::xml {

struct ParseOptions {
    bool validate_utf8 = true;
    bool preserve_comments = false;
    bool preserve_whitespace = false;
    bool strict_xml = true;
    bool check_tag_balance = true;
    uint32_t max_depth = 1024;
};

enum class EventKind : uint8_t {
    Eof = 0,
    StartElement,
    EmptyElement,
    EndElement,
    Text,
    CData,
    Comment,
    PI,
    Error,
};

struct PullEvent {
    EventKind kind = EventKind::Eof;
    std::string_view name{};
    std::string_view text{};
    AttributeRange attrs{};
    StringArena* scratch = nullptr;
    bool self_closing = false;
    bool may_have_escape = false;
    mutable bool unescape_cached = false;
    mutable std::string_view cached_unescaped{};

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return kind != EventKind::Eof && kind != EventKind::Error;
    }

    [[nodiscard]] std::string_view unescaped_text() const;

    [[nodiscard]] constexpr AttributeRange attributes() const noexcept { return attrs; }
    [[nodiscard]] Attribute attr(std::string_view key) const noexcept { return attrs.find(key); }
    template <typename T>
    [[nodiscard]] T attr(std::string_view key, T fallback = T{}) const noexcept {
        return attrs.find(key).as<T>(fallback);
    }
};

namespace detail {

struct LexedMarkup;

[[nodiscard]] Result<void> parse_xml_dom_hwy(
    Document& doc, std::string_view raw_input, const ParseOptions& opts);

[[nodiscard]] size_t find_complete_xml_prefix(std::string_view sv) noexcept;

template <typename T>
[[nodiscard]] Result<void> read_xml_direct_impl(
    std::string_view raw_input, T& out, const ParseOptions& opts, bool forbid_views) {
    thread_local Document tls_doc;
    auto r = parse_xml_dom_hwy(tls_doc, raw_input, opts);
    if (!r) {
        tls_doc.trim_scratch_if_huge();
        return r;
    }
    std::string_view sv = raw_input;
    (void)flexser::detail::strip_utf8_bom(sv);
    serde::detail::ViewLifetime life{(forbid_views || tls_doc.owns_input()) ? std::string_view{} : sv};
    auto res = serde::detail::decode_node(tls_doc.root(), out, life);
    tls_doc.trim_scratch_if_huge();
    return res;
}

} // namespace detail

class PullParser {
public:
    explicit PullParser(std::string_view input, bool skip_ws_text = true) noexcept;
    explicit PullParser(std::string_view input, ParseOptions opts) noexcept;

    template <typename S>
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
    explicit PullParser(S&&, bool = true) = delete;

    template <typename S>
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
    explicit PullParser(S&&, ParseOptions) = delete;

    [[nodiscard]] PullEvent next();

    [[nodiscard]] size_t position() const noexcept { return bom_off_ + pos_; }
    [[nodiscard]] bool has_error() const noexcept { return has_err_; }
    [[nodiscard]] const Error& error() const noexcept { return err_; }

private:
    enum class InputPart { Document, FirstFragment, LaterFragment };
    friend class StreamReader;

    PullParser(std::string_view input, ParseOptions opts, InputPart part) noexcept;
    bool try_next_text(PullEvent& out) noexcept;
    PullEvent materialize_markup_event(size_t lt, const detail::LexedMarkup& tok);
    PullEvent fail_ev(ErrorCode c, size_t off, std::string_view msg) noexcept;

    const char* buf_ = nullptr;
    size_t len_ = 0, bom_off_ = 0, pos_ = 0, event_offset_ = 0;
    ParseOptions opts_{};
    bool begins_document_ = true;
    StringArena scratch_;
    flexser::detail::SmallStack<std::string_view, 64> stack_;
    Error err_{ErrorCode::Ok, 0, {}};
    bool has_err_ = false;
};

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return detail::parse_xml_dom_hwy(doc, input, opts);
    }
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = detail::parse_xml_dom_hwy(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return detail::parse_xml_dom_hwy(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, ParseOptions opts = {}) {
    return detail::read_xml_direct_impl<T>(input, out, opts, false);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, ParseOptions opts = {}, bool forbid_views = false) {
    T out{};
    auto r = detail::read_xml_direct_impl<T>(input, out, opts, forbid_views);
    if (!r) return r.error();
    return out;
}

} // namespace flexser::xml
