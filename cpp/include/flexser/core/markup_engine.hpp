// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/markup_engine.hpp — Shared Tag/Attribute Markup Engine (`core::markup`)
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions: 64B Highway SIMD tag/attribute scanning, fused text
//     entity/control-char detection, zero-copy `PullParser`, chunk-size-invariant
//     `StreamReader`, `Writer` state machine, and two-pass `@attr` + child/plural
//     reflection serializer (`encode_markup_node`).
//   - Caller/Format obligations: Supply `Format` tag and an optional prologue/DTD
//     fallback callback (`PrologueFallbackFn`) for legacy encodings or DTD subsets.
//   - Failure semantics: Returns `Error{code, byte_offset}` on malformed tags,
//     mismatched closing tags, depth overflow, or invalid UTF-8/characters.
// ============================================================================

#include "attribute.hpp"
#include "byte_sink.hpp"
#include "document.hpp"
#include "reflect.hpp"
#include "result.hpp"
#include "serde.hpp"
#include "small_stack.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace flexser::core::markup {

struct ParseOptions {
    bool validate_utf8 = true;
    bool preserve_comments = false;
    bool preserve_whitespace = false;
    bool strict_xml = true;
    bool check_tag_balance = true;
    uint32_t max_depth = 1024;
};

struct WriteOptions {
    bool pretty = false;
    uint8_t indent_spaces = 2;
    bool xml_declaration = false;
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

using PrologueFallbackFn = Result<void> (*)(
    Document& doc, std::string_view raw_input, const ParseOptions& opts,
    bool (*valid_name_fn)(std::string_view) noexcept,
    Result<void> (*char_check_fn)(std::string_view, const ParseOptions&));

[[nodiscard]] Result<void> parse_markup_dom_hwy(
    Document& doc, std::string_view raw_input, const ParseOptions& opts,
    Format fmt, PrologueFallbackFn fallback_fn);

[[nodiscard]] size_t find_complete_markup_prefix(std::string_view sv) noexcept;
void put_markup_escaped(flexser::detail::ByteSink& sink, std::string_view s, bool escape_quotes);
[[nodiscard]] std::string write_markup_dom_string(const Document& doc, WriteOptions opts);
void write_markup_dom_into(const Document& doc, std::string& out, WriteOptions opts);
[[nodiscard]] bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept;

} // namespace detail

class StreamReader;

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

class StreamReader {
public:
    explicit StreamReader(ParseOptions opts = {
        .validate_utf8 = true, .preserve_comments = true, .preserve_whitespace = false,
        .strict_xml = false, .check_tag_balance = false, .max_depth = 1024}) : opts_(opts) {}

    template <typename Handler>
    [[nodiscard]] Result<void> feed(std::string_view chunk, Handler&& on_event) {
        if (chunk.empty()) return Result<void>{};
        if (!bom_checked_) {
            carry_.append(chunk.data(), chunk.size());
            if (carry_.size() < 3u) return Result<void>{};
            bom_checked_ = true;
            std::string_view sv(carry_);
            if (flexser::detail::strip_utf8_bom(sv) > 0) {
                carry_.erase(0, 3u);
                total_consumed_ += 3u;
            }
            return drain_buffer(carry_, false, std::forward<Handler>(on_event));
        }
        if (carry_.empty()) {
            const size_t safe_end = detail::find_complete_markup_prefix(chunk);
            if (safe_end > 0) {
                auto r = emit_slice(chunk.substr(0, safe_end), on_event);
                if (!r) return r;
                total_consumed_ += safe_end;
            }
            if (safe_end < chunk.size()) {
                carry_.assign(chunk.data() + safe_end, chunk.size() - safe_end);
            }
            return Result<void>{};
        }
        carry_.append(chunk.data(), chunk.size());
        return drain_buffer(carry_, false, std::forward<Handler>(on_event));
    }

    template <typename Handler>
    [[nodiscard]] Result<void> finish(Handler&& on_event) {
        bom_checked_ = true;
        std::string_view sv(carry_);
        if (total_consumed_ == 0 && flexser::detail::strip_utf8_bom(sv) > 0) {
            carry_.erase(0, 3u);
            total_consumed_ += 3u;
        }
        if (!carry_.empty()) {
            auto r = drain_buffer(carry_, true, on_event);
            if (!r) return r;
        }
        if (!open_tags_.empty()) {
            return Error{ErrorCode::UnclosedTag, total_consumed_, "unclosed tag at end of stream"};
        }
        if (opts_.strict_xml && !saw_root_) {
            return Error{ErrorCode::InvalidSyntax, total_consumed_, "empty markup stream"};
        }
        return Result<void>{};
    }

private:
    template <typename Handler>
    [[nodiscard]] Result<void> drain_buffer(std::string& buf, bool is_final, Handler&& on_event) {
        const size_t safe_end = is_final ? buf.size() : detail::find_complete_markup_prefix(buf);
        if (safe_end == 0) return Result<void>{};
        auto r = emit_slice(std::string_view(buf.data(), safe_end), on_event);
        if (!r) return r;
        total_consumed_ += safe_end;
        buf.erase(0, safe_end);
        return Result<void>{};
    }

    template <typename Handler>
    [[nodiscard]] Result<void> emit_slice(std::string_view slice, Handler& on_event) {
        ParseOptions slice_opts = opts_;
        slice_opts.check_tag_balance = false;
        const auto part = std::exchange(at_document_start_, false)
            ? PullParser::InputPart::FirstFragment : PullParser::InputPart::LaterFragment;
        PullParser pp(slice, slice_opts, part);
        while (PullEvent ev = pp.next()) {
            const size_t offset = total_consumed_ + pp.event_offset_;
            if (ev.kind == EventKind::StartElement || ev.kind == EventKind::EmptyElement) {
                if (open_tags_.empty() && saw_root_) {
                    return Error{ErrorCode::InvalidSyntax, offset, "multiple root elements in markup stream"};
                }
                saw_root_ = true;
                if (ev.kind == EventKind::StartElement) {
                    if (open_tags_.size() >= opts_.max_depth) {
                        return Error{ErrorCode::DepthLimitExceeded, offset, "markup stream depth exceeded"};
                    }
                    open_tags_.emplace_back(ev.name);
                }
            } else if (ev.kind == EventKind::EndElement) {
                if (open_tags_.empty() || open_tags_.back() != ev.name) {
                    return Error{ErrorCode::MismatchedClosingTag, offset, "mismatched closing tag in markup stream"};
                }
                open_tags_.pop_back();
            } else if ((ev.kind == EventKind::Text || ev.kind == EventKind::CData) && open_tags_.empty()) {
                return Error{ErrorCode::InvalidSyntax, offset, "text/CDATA outside root element"};
            }
            on_event(ev);
        }
        if (pp.has_error()) {
            Error e = pp.error();
            e.offset += total_consumed_;
            return e;
        }
        return Result<void>{};
    }

    ParseOptions opts_{};
    std::string carry_;
    std::vector<std::string> open_tags_;
    size_t total_consumed_ = 0;
    bool bom_checked_ = false;
    bool saw_root_ = false;
    bool at_document_start_ = true;
};

class Writer {
public:
    explicit Writer(size_t reserve_bytes = 1024) : sink_(reserve_bytes) {}

    void open_tag(std::string_view tag) {
        close_pending_open_bracket();
        sink_.put_char('<');
        sink_.put_sv(tag);
        in_open_tag_ = true;
        (void)stack_.push_checked(tag, 4096u);
    }

    template <typename T>
    void attr(std::string_view name, const T& val) {
        if (!in_open_tag_) return;
        sink_.put_char(' ');
        sink_.put_sv(name);
        sink_.put_2chars('=', '"');
        write_scalar_val(val, true);
        sink_.put_char('"');
    }

    template <typename T>
    void text(const T& val) {
        close_pending_open_bracket();
        write_scalar_val(val, false);
    }

    void close_tag() {
        if (stack_.empty()) return;
        const std::string_view tag = stack_.pop();
        if (in_open_tag_) {
            sink_.put_2chars('/', '>');
            in_open_tag_ = false;
        } else {
            sink_.put_2chars('<', '/');
            sink_.put_sv(tag);
            sink_.put_char('>');
        }
    }

    [[nodiscard]] std::string finish() {
        while (!stack_.empty()) close_tag();
        return sink_.to_string();
    }

private:
    void close_pending_open_bracket() {
        if (in_open_tag_) {
            sink_.put_char('>');
            in_open_tag_ = false;
        }
    }

    template <typename T>
    void write_scalar_val(const T& val, bool escape_quotes) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (std::is_same_v<Clean, bool>) {
            sink_.put_bool(val);
        } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
            sink_.put_i64(static_cast<int64_t>(val));
        } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
            sink_.put_u64(static_cast<uint64_t>(val));
        } else if constexpr (std::is_floating_point_v<Clean>) {
            sink_.put_f64(val);
        } else {
            detail::put_markup_escaped(sink_, std::string_view(val), escape_quotes);
        }
    }

    flexser::detail::ByteSink sink_;
    flexser::detail::SmallStack<std::string_view, 64> stack_;
    bool in_open_tag_ = false;
};

namespace detail {

template <typename T>
void encode_markup_node(Writer& w, std::string_view tag, const T& val);

template <typename F>
void encode_markup_attr_pass(Writer& w, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean>) {
        using Inner = typename Clean::value_type;
        if constexpr (reflect::is_optional_v<Inner>) {
            if (field.get().has_value()) w.attr(fname, *field.get());
        } else {
            w.attr(fname, field.get());
        }
    }
}

template <typename F>
void encode_markup_child_pass(Writer& w, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean>) {
        return;
    } else if constexpr (reflect::is_text_v<Clean>) {
        using Inner = typename Clean::value_type;
        if constexpr (reflect::is_optional_v<Inner>) {
            if (field.get().has_value()) w.text(*field.get());
        } else {
            w.text(field.get());
        }
    } else if constexpr (reflect::is_optional_v<Clean>) {
        if (field.has_value()) encode_markup_node(w, fname, *field);
    } else if constexpr (reflect::is_vector_v<Clean>) {
        const std::string_view item_tag = reflect::singularize_plural(fname);
        if (item_tag != fname) {
            w.open_tag(fname);
            for (const auto& item : field) encode_markup_node(w, item_tag, item);
            w.close_tag();
        } else {
            for (const auto& item : field) encode_markup_node(w, fname, item);
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        w.open_tag(fname);
        for (const auto& [k, v] : field) encode_markup_node(w, k, v);
        w.close_tag();
    } else {
        encode_markup_node(w, fname, field);
    }
}

template <typename T>
void encode_markup_node(Writer& w, std::string_view tag, const T& raw_val) {
    const auto& val = serde::detail::unwrap_rename(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;
    if constexpr (reflect::is_vector_v<Clean>) {
        w.open_tag(tag);
        const std::string_view item_tag = reflect::singularize_plural(tag);
        const std::string_view sub_tag = (item_tag != tag) ? item_tag : std::string_view("item");
        for (const auto& item : val) encode_markup_node(w, sub_tag, item);
        w.close_tag();
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        w.open_tag(tag);
        for (const auto& [k, v] : val) encode_markup_node(w, k, v);
        w.close_tag();
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        w.open_tag(tag);
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
            encode_markup_attr_pass(w, fn, f);
        });
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
            encode_markup_child_pass(w, fn, f);
        });
        w.close_tag();
    } else {
        w.open_tag(tag);
        w.text(val);
        w.close_tag();
    }
}

} // namespace detail

} // namespace flexser::core::markup
