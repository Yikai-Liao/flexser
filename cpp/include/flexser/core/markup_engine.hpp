// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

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

[[nodiscard]] constexpr size_t max_markup_tape_nodes(size_t len) noexcept {
    return (len / 2u) + 8u;
}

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
    Eof = 0, StartElement, EmptyElement, EndElement, Text, CData, Comment, PI, Error,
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

[[nodiscard]] constexpr bool xml_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] constexpr bool is_valid_xml_char_ref(uint32_t cp) noexcept {
    return cp == 0x9u || cp == 0xAu || cp == 0xDu || (cp >= 0x20u && cp <= 0xD7FFu) ||
           (cp >= 0xE000u && cp <= 0xFFFDu) || (cp >= 0x10000u && cp <= 0x10FFFFu);
}

[[nodiscard]] inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + 32) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline bool valid_enc_name(std::string_view enc) noexcept {
    if (enc.empty() || static_cast<uint8_t>((enc[0] | 0x20) - 'a') >= 26u) return false;
    for (char c : enc.substr(1u)) {
        if (static_cast<uint8_t>((c | 0x20) - 'a') >= 26u &&
            static_cast<uint8_t>(c - '0') > 9u && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

[[nodiscard]] inline std::string_view sniff_xml_decl_encoding(std::string_view sv) noexcept {
    if (!sv.starts_with("<?xml") || sv.size() < 7u || !xml_space(sv[5])) return {};
    const size_t end = sv.find("?>", 5u);
    if (end == std::string_view::npos) return {};
    const std::string_view decl = sv.substr(5u, end - 5u);
    for (size_t pos = decl.find("encoding"); pos != std::string_view::npos; pos = decl.find("encoding", pos + 8u)) {
        if (pos == 0 || !xml_space(decl[pos - 1u])) continue;
        size_t p = pos + 8u;
        while (p < decl.size() && xml_space(decl[p])) ++p;
        if (p >= decl.size() || decl[p++] != '=') continue;
        while (p < decl.size() && xml_space(decl[p])) ++p;
        if (p < decl.size() && (decl[p] == '"' || decl[p] == '\'')) {
            const char q = decl[p++];
            const size_t close = decl.find(q, p);
            if (close != std::string_view::npos) return decl.substr(p, close - p);
        }
    }
    return {};
}

struct LexedMarkup;

[[nodiscard]] Result<void> parse_markup_dom_hwy(
    Document& doc, std::string_view raw_input, const ParseOptions& opts, Format fmt);
[[nodiscard]] Result<void> validate_markup_hwy(
    std::string_view raw_input, const ParseOptions& opts, Format fmt);
[[nodiscard]] size_t find_complete_markup_prefix(std::string_view sv) noexcept;
void put_markup_escaped(flexser::detail::ByteSink& sink, std::string_view s, bool escape_quotes);
[[nodiscard]] std::string write_markup_dom_string(const Document& doc, WriteOptions opts);
void write_markup_dom_into(const Document& doc, std::string& out, WriteOptions opts);
[[nodiscard]] bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept;

struct DirectElemToken {
    std::string_view name{};
    AttributeRange attrs{};
    size_t offset = 0;
    bool self_closing = false;
    bool attrs_in_arena = false;
    bool has_attrs = false;
};

struct DirectChildStep {
    enum class Kind : uint8_t { EndElem = 0, ChildElem = 1, Text = 2, Error = 3 };
    Kind kind = Kind::EndElem;
    DirectElemToken elem{};
    std::string_view text{};
    size_t offset = 0;
    bool text_in_arena = false;
};

class DirectMarkupStream {
public:
    DirectMarkupStream() = default;

    [[nodiscard]] bool open_root(
        std::string_view raw_input, const ParseOptions& opts,
        DirectElemToken& out_root, bool& out_needs_dtd_fallback, Error& err);
    [[nodiscard]] DirectChildStep next_child(std::string_view open_elem_name);
    [[nodiscard]] const DirectChildStep& peek_child(std::string_view open_elem_name);
    [[nodiscard]] bool skip_open_element(const DirectElemToken& elem, Error& err);
    [[nodiscard]] bool finish_after_root(Error& err);
    [[nodiscard]] const Error& error() const noexcept { return err_; }
    [[nodiscard]] std::string_view stripped_view() const noexcept { return std::string_view(buf_, len_); }

private:
    const char* buf_ = nullptr;
    size_t len_ = 0;
    size_t bom_off_ = 0;
    size_t pos_ = 0;
    uint32_t depth_ = 0;
    ParseOptions opts_{};
    StringArena arena_{};
    bool has_peek_ = false;
    DirectChildStep peek_{};
    Error err_{ErrorCode::Ok, 0, {}};
};

class DirectMarkupCursor {
public:
    static constexpr bool kHasAttributes = true;
    static constexpr bool kPluralizeTags = true;

    DirectMarkupCursor(DirectMarkupStream& stream, const DirectElemToken& elem) noexcept
        : stream_(stream), elem_(elem), consumed_(elem.self_closing) {}

    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept { return elem_.offset; }
    [[nodiscard]] constexpr bool is_null() const noexcept { return false; }
    constexpr void consume_null() noexcept {}
    [[nodiscard]] constexpr bool strict_types() const noexcept { return false; }
    [[nodiscard]] constexpr bool allow_singular_tags() const noexcept { return true; }

    [[nodiscard]] bool ensure_closed(Error& err) {
        if (consumed_) return true;
        consumed_ = true;
        return stream_.skip_open_element(elem_, err);
    }

    [[nodiscard]] bool skip(Error& err) { return ensure_closed(err); }
    [[nodiscard]] constexpr bool check_sequence(Error&) const noexcept { return true; }
    [[nodiscard]] constexpr bool check_mapping(Error&) const noexcept { return true; }

    template <typename Fn>
    [[nodiscard]] bool for_each_attribute(Error&, Fn&& fn) {
        if (!elem_.has_attrs) return true;
        for (Attribute a : elem_.attrs) {
            if (!fn(a.name(), a.value(), elem_.attrs_in_arena, elem_.offset)) return false;
        }
        return true;
    }

    template <typename Fn>
    [[nodiscard]] bool for_each_element(Error& err, Fn&& fn) {
        if (consumed_) return true;
        consumed_ = true;
        for (;;) {
            const DirectChildStep step = stream_.next_child(elem_.name);
            if (step.kind == DirectChildStep::Kind::EndElem) return true;
            if (step.kind == DirectChildStep::Kind::Error) { err = stream_.error(); return false; }
            if (step.kind == DirectChildStep::Kind::Text) continue;
            DirectMarkupCursor sub(stream_, step.elem);
            if (!fn(sub) || !sub.ensure_closed(err)) return false;
        }
    }

    template <typename MemberFn, typename TextFn>
    [[nodiscard]] bool for_each_member(Error& err, MemberFn&& on_member, TextFn&& on_text) {
        if (consumed_) return true;
        consumed_ = true;
        for (;;) {
            const DirectChildStep step = stream_.next_child(elem_.name);
            if (step.kind == DirectChildStep::Kind::EndElem) return true;
            if (step.kind == DirectChildStep::Kind::Error) { err = stream_.error(); return false; }
            if (step.kind == DirectChildStep::Kind::Text) {
                if (!on_text(step.text, step.text_in_arena, step.offset)) return false;
                continue;
            }
            DirectMarkupCursor sub(stream_, step.elem);
            if (!on_member(step.elem.name, false, step.elem.offset, sub) || !sub.ensure_closed(err)) return false;
        }
    }

    template <typename ItemFn>
    [[nodiscard]] bool read_plural_or_single(std::string_view wire_name, Error& err, ItemFn&& on_item) {
        const std::string_view sing = reflect::singularize_plural(wire_name);
        if (flexser::detail::fast_eq(elem_.name, wire_name) && sing != wire_name) {
            if (elem_.self_closing) {
                return !elem_.has_attrs ? true : on_item(*this);
            }
            const DirectChildStep& pk = stream_.peek_child(elem_.name);
            if (pk.kind == DirectChildStep::Kind::Error) { err = stream_.error(); return false; }
            if (pk.kind == DirectChildStep::Kind::EndElem && !elem_.has_attrs) {
                (void)stream_.next_child(elem_.name);
                consumed_ = true;
                return true;
            }
            if (pk.kind == DirectChildStep::Kind::ChildElem && flexser::detail::fast_eq(pk.elem.name, sing)) {
                return for_each_element(err, on_item);
            }
        }
        return on_item(*this) && ensure_closed(err);
    }

    [[nodiscard]] bool read_scalar(
        NodeKind& kind, std::string_view& sv, bool& temp_buf, size_t& out_off, Error& err) {
        kind = NodeKind::Element;
        sv = {};
        temp_buf = false;
        out_off = elem_.offset;
        if (consumed_) return true;
        consumed_ = true;
        bool found_text = false;
        for (;;) {
            const DirectChildStep step = stream_.next_child(elem_.name);
            if (step.kind == DirectChildStep::Kind::EndElem) return true;
            if (step.kind == DirectChildStep::Kind::Error) { err = stream_.error(); return false; }
            if (step.kind == DirectChildStep::Kind::Text) {
                if (!found_text) {
                    found_text = true;
                    sv = step.text;
                    temp_buf = step.text_in_arena;
                }
            } else if (!stream_.skip_open_element(step.elem, err)) {
                return false;
            }
        }
    }

private:
    DirectMarkupStream& stream_;
    DirectElemToken elem_{};
    bool consumed_ = false;
};

} // namespace detail

template <typename T>
[[nodiscard]] Result<void> read_markup_direct(
    std::string_view raw_input, T& out, bool forbid_views, const ParseOptions& opts, Format fmt = Format::Xml) {
    detail::DirectMarkupStream stream;
    detail::DirectElemToken root{};
    bool needs_dtd = false;
    Error err{};
    if (!stream.open_root(raw_input, opts, root, needs_dtd, err)) {
        if (!needs_dtd) return err;
        Document dtd_doc;
        if (auto r = detail::parse_markup_dom_hwy(dtd_doc, raw_input, opts, fmt); !r) return r.error();
        std::string_view sv = raw_input;
        (void)flexser::detail::strip_utf8_bom(sv);
        serde::detail::ViewLifetime life{(forbid_views || dtd_doc.owns_input()) ? std::string_view{} : sv};
        return serde::detail::decode_node(dtd_doc.root(), out, life);
    }
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : stream.stripped_view()};
    detail::DirectMarkupCursor cur(stream, root);
    if (!serde::detail::decode_cursor(cur, out, life, err) || !cur.ensure_closed(err) || !stream.finish_after_root(err)) {
        return err;
    }
    return {};
}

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
    bool begins_document_ = true, has_err_ = false;
    StringArena scratch_;
    flexser::detail::SmallStack<std::string_view, 64> stack_;
    Error err_{ErrorCode::Ok, 0, {}};
};

class StreamReader {
public:
    explicit StreamReader(ParseOptions opts = {
        .validate_utf8 = true, .preserve_comments = true, .preserve_whitespace = false,
        .strict_xml = false, .check_tag_balance = false, .max_depth = 1024}) : opts_(opts) {}

    template <typename Handler>
    [[nodiscard]] Result<void> feed(std::string_view chunk, Handler&& on_event) {
        if (chunk.empty()) return {};
        if (!bom_checked_) {
            carry_.append(chunk.data(), chunk.size());
            if (carry_.size() < 3u) return {};
            bom_checked_ = true;
            std::string_view sv(carry_);
            if (flexser::detail::strip_utf8_bom(sv) > 0) { carry_.erase(0, 3u); total_consumed_ += 3u; }
            return drain_buffer(carry_, false, std::forward<Handler>(on_event));
        }
        if (carry_.empty()) {
            const size_t safe_end = detail::find_complete_markup_prefix(chunk);
            if (safe_end > 0) {
                if (auto r = emit_slice(chunk.substr(0, safe_end), on_event); !r) return r;
                total_consumed_ += safe_end;
            }
            if (safe_end < chunk.size()) carry_.assign(chunk.data() + safe_end, chunk.size() - safe_end);
            return {};
        }
        carry_.append(chunk.data(), chunk.size());
        return drain_buffer(carry_, false, std::forward<Handler>(on_event));
    }

    template <typename Handler>
    [[nodiscard]] Result<void> finish(Handler&& on_event) {
        bom_checked_ = true;
        std::string_view sv(carry_);
        if (total_consumed_ == 0 && flexser::detail::strip_utf8_bom(sv) > 0) { carry_.erase(0, 3u); total_consumed_ += 3u; }
        if (!carry_.empty())
            if (auto r = drain_buffer(carry_, true, on_event); !r) return r;
        if (!open_tags_.empty()) return Error{ErrorCode::UnclosedTag, total_consumed_, "unclosed tag at end of stream"};
        if (opts_.strict_xml && !saw_root_) return Error{ErrorCode::InvalidSyntax, total_consumed_, "empty markup stream"};
        return {};
    }

private:
    template <typename Handler>
    [[nodiscard]] Result<void> drain_buffer(std::string& buf, bool is_final, Handler&& on_event) {
        const size_t safe_end = is_final ? buf.size() : detail::find_complete_markup_prefix(buf);
        if (safe_end == 0) return {};
        if (auto r = emit_slice(std::string_view(buf.data(), safe_end), on_event); !r) return r;
        total_consumed_ += safe_end;
        buf.erase(0, safe_end);
        return {};
    }

    template <typename Handler>
    [[nodiscard]] Result<void> emit_slice(std::string_view slice, Handler& on_event) {
        ParseOptions slice_opts = opts_;
        slice_opts.check_tag_balance = false;
        PullParser pp(slice, slice_opts, std::exchange(at_document_start_, false)
            ? PullParser::InputPart::FirstFragment : PullParser::InputPart::LaterFragment);
        while (PullEvent ev = pp.next()) {
            const size_t offset = total_consumed_ + pp.event_offset_;
            if (ev.kind == EventKind::StartElement || ev.kind == EventKind::EmptyElement) {
                if (open_tags_.empty() && saw_root_)
                    return Error{ErrorCode::InvalidSyntax, offset, "multiple root elements in markup stream"};
                saw_root_ = true;
                if (ev.kind == EventKind::StartElement) {
                    if (open_tags_.size() >= opts_.max_depth)
                        return Error{ErrorCode::DepthLimitExceeded, offset, "markup stream depth exceeded"};
                    open_tags_.emplace_back(ev.name);
                }
            } else if (ev.kind == EventKind::EndElement) {
                if (open_tags_.empty() || open_tags_.back() != ev.name)
                    return Error{ErrorCode::MismatchedClosingTag, offset, "mismatched closing tag in markup stream"};
                open_tags_.pop_back();
            } else if ((ev.kind == EventKind::Text || ev.kind == EventKind::CData) && open_tags_.empty()) {
                return Error{ErrorCode::InvalidSyntax, offset, "text/CDATA outside root element"};
            }
            on_event(ev);
        }
        if (pp.has_error()) { Error e = pp.error(); e.offset += total_consumed_; return e; }
        return {};
    }

    ParseOptions opts_{};
    std::string carry_;
    std::vector<std::string> open_tags_;
    size_t total_consumed_ = 0;
    bool bom_checked_ = false, saw_root_ = false, at_document_start_ = true;
};

class Writer {
public:
    explicit Writer(size_t reserve_bytes = 1024) : sink_(reserve_bytes) {}

    void open_tag(std::string_view tag) {
        close_pending();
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
        close_pending();
        write_scalar_val(val, false);
    }

    void close_tag() {
        if (stack_.empty()) return;
        const std::string_view tag = stack_.pop();
        if (in_open_tag_) { sink_.put_2chars('/', '>'); in_open_tag_ = false; }
        else { sink_.put_2chars('<', '/'); sink_.put_sv(tag); sink_.put_char('>'); }
    }

    [[nodiscard]] std::string finish() {
        while (!stack_.empty()) close_tag();
        return sink_.to_string();
    }

private:
    void close_pending() {
        if (in_open_tag_) { sink_.put_char('>'); in_open_tag_ = false; }
    }

    template <typename T>
    void write_scalar_val(const T& val, bool escape_quotes) {
        sink_.put_scalar_or_str<num::FloatStyle::ForceDecimal>(val, [&](std::string_view sv) {
            detail::put_markup_escaped(sink_, sv, escape_quotes);
        });
    }

    flexser::detail::ByteSink sink_;
    flexser::detail::SmallStack<std::string_view, 64> stack_;
    bool in_open_tag_ = false;
};

namespace detail {

template <typename T>
void encode_markup_node(Writer& w, std::string_view tag, const T& raw_val);

template <bool AttrPass, typename F>
void encode_markup_field(Writer& w, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (AttrPass) {
        if constexpr (reflect::is_attr_v<Clean>) {
            if constexpr (reflect::is_optional_v<typename Clean::value_type>) {
                if (field.get().has_value()) w.attr(fname, *field.get());
            } else w.attr(fname, field.get());
        }
    } else if constexpr (!reflect::is_attr_v<Clean>) {
        if constexpr (reflect::is_text_v<Clean>) {
            if constexpr (reflect::is_optional_v<typename Clean::value_type>) {
                if (field.get().has_value()) w.text(*field.get());
            } else w.text(field.get());
        } else if constexpr (reflect::is_optional_v<Clean>) {
            if (field.has_value()) encode_markup_node(w, fname, *field);
        } else if constexpr (reflect::is_vector_v<Clean>) {
            const std::string_view item_tag = reflect::singularize_plural(fname);
            if (item_tag != fname) {
                w.open_tag(fname);
                for (const auto& item : field) encode_markup_node(w, item_tag, item);
                w.close_tag();
            } else for (const auto& item : field) encode_markup_node(w, fname, item);
        } else if constexpr (reflect::is_string_map_v<Clean>) {
            w.open_tag(fname);
            for (const auto& [k, v] : field) encode_markup_node(w, k, v);
            w.close_tag();
        } else encode_markup_node(w, fname, field);
    }
}

template <typename T>
void encode_markup_node(Writer& w, std::string_view tag, const T& raw_val) {
    const auto& val = serde::detail::unwrap_rename(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;
    w.open_tag(tag);
    if constexpr (reflect::is_vector_v<Clean>) {
        const std::string_view item_tag = reflect::singularize_plural(tag);
        const std::string_view sub_tag = (item_tag != tag) ? item_tag : std::string_view("item");
        for (const auto& item : val) encode_markup_node(w, sub_tag, item);
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : val) encode_markup_node(w, k, v);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) { encode_markup_field<true>(w, fn, f); });
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) { encode_markup_field<false>(w, fn, f); });
    } else w.text(val);
    w.close_tag();
}

} // namespace detail
} // namespace flexser::core::markup
