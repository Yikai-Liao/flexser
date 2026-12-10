// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "internal.hpp"

namespace flexser::core::markup {
namespace detail {

size_t find_complete_markup_prefix(std::string_view sv) noexcept {
    const char* const p = sv.data();
    const size_t n = sv.size();
    size_t pos = 0;
    size_t last_safe = 0;

    while (pos < n) {
        if (p[pos] != '<') {
            const size_t rel = simd::find_byte(p + pos, n - pos, '<');
            const size_t text_end = pos + rel;
            if (text_end < n) {
                last_safe = text_end;
                pos = text_end;
            } else {
                break;
            }
        }
        if (pos + 1u >= n) break;
        const char c1 = p[pos + 1u];
        size_t next = std::string_view::npos;
        if (c1 == '!') {
            if (pos + 4u <= n && p[pos + 2u] == '-' && p[pos + 3u] == '-') {
                next = find_end3(p, n, pos + 4u, '-', '-', '>');
            } else if (pos + 9u <= n && std::memcmp(p + pos + 2u, "[CDATA[", 7) == 0) {
                next = find_end3(p, n, pos + 9u, ']', ']', '>');
            } else if (pos + 9u <= n && (std::memcmp(p + pos + 2u, "DOCTYPE", 7) == 0 ||
                                         std::memcmp(p + pos + 2u, "doctype", 7) == 0)) {
                next = skip_doctype(p, n, pos + 9u);
            } else if (n - pos < 9u) {
                break;
            } else {
                return pos + 2u;
            }
        } else if (c1 == '?') {
            next = find_end2(p, n, pos + 2u, '?', '>');
        } else {
            bool dummy = false;
            next = find_tag_gt_shared(p, n, pos + 1u, dummy);
            if (next != std::string_view::npos) ++next;
        }
        if (next == std::string_view::npos) break;
        pos = next;
        last_safe = pos;
    }
    return last_safe;
}

void put_markup_escaped(flexser::detail::ByteSink& sink, std::string_view s, bool escape_quotes) {
    const char* p = s.data();
    size_t rem = s.size();
    while (rem > 0) {
        const size_t safe = escape_quotes
                                ? simd::find_byte4(p, rem, '&', '<', '>', '"')
                                : simd::find_byte4(p, rem, '&', '<', '>', '&');
        if (safe > 0) {
            sink.put_raw(p, safe);
            p += safe;
            rem -= safe;
            if (rem == 0) return;
        }
        switch (*p++) {
            case '&': sink.put_raw("&amp;", 5);  break;
            case '<': sink.put_raw("&lt;", 4);   break;
            case '>': sink.put_raw("&gt;", 4);   break;
            case '"': sink.put_raw("&quot;", 6); break;
            default: break;
        }
        --rem;
    }
}

namespace {
void write_node_impl(flexser::detail::ByteSink& sink, Node n, const WriteOptions& opts, size_t depth) {
        if (!n) return;
        const NodeKind k = n.kind();
        if (opts.pretty && depth > 0 && (k == NodeKind::Element || k == NodeKind::Comment || k == NodeKind::PI)) {
            sink.put_spaces(depth * opts.indent_spaces);
        }

        switch (k) {
            case NodeKind::Element: {
                const std::string_view tag = n.name();
                sink.put_char('<');
                sink.put_sv(tag);
                if (n.has_attrs()) {
                    for (Attribute a : n.attributes()) {
                        sink.put_char(' ');
                        sink.put_sv(a.name());
                        sink.put_2chars('=', '"');
                        put_markup_escaped(sink, a.value(), true);
                        sink.put_char('"');
                    }
                }
                Node fc = n.first_child();
                if (!fc) {
                    sink.put_2chars('/', '>');
                    if (opts.pretty) sink.put_char('\n');
                    return;
                }
                sink.put_char('>');
                const bool single_inline_text =
                    !fc.next_sibling() && (fc.kind() == NodeKind::Text || fc.kind() == NodeKind::CData);
                if (opts.pretty && !single_inline_text) sink.put_char('\n');

                for (Node c = fc; c; c = c.next_sibling()) {
                    write_node_impl(sink, c, opts, single_inline_text ? 0 : (depth + 1));
                }

                if (opts.pretty && !single_inline_text) sink.put_spaces(depth * opts.indent_spaces);
                sink.put_2chars('<', '/');
                sink.put_sv(tag);
                sink.put_char('>');
                if (opts.pretty) sink.put_char('\n');
                break;
            }
            case NodeKind::Text:
                put_markup_escaped(sink, n.text(), false);
                break;
            case NodeKind::CData:
                sink.put_raw("<![CDATA[", 9);
                sink.put_sv(n.text());
                sink.put_raw("]]>", 3);
                break;
            case NodeKind::Comment:
                sink.put_raw("<!--", 4);
                sink.put_sv(n.text());
                sink.put_raw("-->", 3);
                if (opts.pretty) sink.put_char('\n');
                break;
            case NodeKind::PI:
                sink.put_2chars('<', '?');
                sink.put_sv(n.name());
                if (!n.text().empty()) {
                    sink.put_char(' ');
                    sink.put_sv(n.text());
                }
                sink.put_2chars('?', '>');
                if (opts.pretty) sink.put_char('\n');
                break;
            default: {
                const std::string_view key = n.name().empty() ? std::string_view("item") : n.name();
                sink.put_char('<');
                sink.put_sv(key);
                if (n.is_null()) {
                    sink.put_2chars('/', '>');
                } else if (n.is_container()) {
                    sink.put_char('>');
                    for (Node c = n.first_child(); c; c = c.next_sibling()) {
                        write_node_impl(sink, c, opts, depth + 1);
                    }
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                } else {
                    sink.put_char('>');
                    put_markup_escaped(sink, n.text(), false);
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                }
                if (opts.pretty) sink.put_char('\n');
                break;
            }
        }
    }
} // namespace

} // namespace detail

std::string_view PullEvent::unescaped_text() const {
        if (!may_have_escape || !scratch) return text;
        if (unescape_cached) return cached_unescaped;
        unescape_cached = true;
        if (simd::find_byte2(text.data(), text.size(), '&', '\r') >= text.size()) {
            cached_unescaped = text;
            return text;
        }
        uint32_t off = 0;
        char* dst = scratch->alloc_raw(text.size() + 4u, off);
        size_t ulen = 0;
        (void)detail::unescape_xml_into(text.data(), text.size(), dst, ulen, false, false);
        scratch->commit_used(off, ulen);
        cached_unescaped = scratch->view(off, static_cast<uint32_t>(ulen));
        return cached_unescaped;
    }

PullParser::PullParser(std::string_view input, bool skip_ws_text) noexcept
    : PullParser(input, ParseOptions{.validate_utf8 = false, .preserve_comments = true,
                                     .preserve_whitespace = !skip_ws_text, .strict_xml = false,
                                     .check_tag_balance = true, .max_depth = 1024}) {}

PullParser::PullParser(std::string_view input, ParseOptions opts) noexcept
    : PullParser(input, opts, InputPart::Document) {}

PullParser::PullParser(std::string_view input, ParseOptions opts, InputPart part) noexcept
    : opts_(opts), begins_document_(part != InputPart::LaterFragment) {
    if (part == InputPart::Document) bom_off_ = flexser::detail::strip_utf8_bom(input);
    buf_ = input.data();
    len_ = input.size();
    if (auto result = detail::check_xml_characters(input, opts_); !result) {
        const auto& e = result.error();
        (void)fail_ev(e.code, e.offset, e.message());
    }
}

PullEvent PullParser::next() {
        if (has_err_) return PullEvent{EventKind::Error};
        scratch_.clear();
        while (pos_ < len_) {
            event_offset_ = pos_;
            if (buf_[pos_] != '<') {
                PullEvent tev{};
                if (try_next_text(tev)) return tev;
                continue;
            }
            const size_t lt = pos_;
            detail::LexedMarkup tok{};
            Error lex_err{};
            if (!detail::lex_xml_construct_shared(buf_, len_, lt, opts_, tok, lex_err, begins_document_))
                return fail_ev(lex_err.code, lex_err.offset, lex_err.message());
            pos_ = tok.next_pos;
            if (tok.kind == EventKind::Eof) continue;
            return materialize_markup_event(lt, tok);
        }
        if (opts_.check_tag_balance && !stack_.empty())
            return fail_ev(ErrorCode::UnclosedTag, len_, "unclosed XML tag at EOF");
        return PullEvent{EventKind::Eof};
    }

bool PullParser::try_next_text(PullEvent& out) noexcept {
        const size_t ts = pos_;
        pos_ += simd::find_byte(buf_ + pos_, len_ - pos_, '<');
        const std::string_view text(buf_ + ts, pos_ - ts);
        if (opts_.strict_xml && text.find("]]>") != std::string_view::npos) {
            out = fail_ev(ErrorCode::InvalidSyntax, ts, "']]>' is forbidden in XML character data");
            return true;
        }
        size_t p = ts;
        if (!opts_.preserve_whitespace) {
            while (p < pos_ && static_cast<uint8_t>(buf_[p]) <= 0x20u) ++p;
        }
        if (p == pos_) return false;
        if (opts_.check_tag_balance && stack_.empty()) {
            out = fail_ev(ErrorCode::InvalidSyntax, ts, "text outside root element");
            return true;
        }
        out = PullEvent{EventKind::Text, {}, text, AttributeRange{}, &scratch_, false, true, false, {}};
        return true;
    }

PullEvent PullParser::materialize_markup_event(size_t lt, const detail::LexedMarkup& tok) {
        const std::string_view nm(buf_ + tok.name_off, tok.name_len);
        if (tok.kind == EventKind::EndElement) {
            if (opts_.check_tag_balance) {
                if (stack_.empty() || !flexser::detail::bytes_eq(stack_.pop(), nm))
                    return fail_ev(ErrorCode::MismatchedClosingTag, lt, "mismatched closing tag");
            }
            return PullEvent{EventKind::EndElement, nm, {}, AttributeRange{}, &scratch_, false, false, false, {}};
        }
        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            AttributeRange ar{};
            if (tok.has_attrs) {
                if (tok.has_amp_cr) {
                    uint32_t boff = 0;
                    if (!detail::pack_escaped_attrs_to_arena(scratch_, buf_ + tok.span_off, tok.span_len, opts_.strict_xml, boff))
                        return fail_ev(ErrorCode::InvalidSyntax, tok.span_off, "invalid attribute escape");
                    ar = AttributeRange(scratch_.base(), boff);
                } else {
                    ar = AttributeRange(std::string_view(buf_ + tok.span_off, tok.span_len));
                }
            }
            const bool sc = (tok.kind == EventKind::EmptyElement);
            if (!sc && opts_.check_tag_balance && !stack_.push_checked(nm, opts_.max_depth))
                return fail_ev(ErrorCode::DepthLimitExceeded, lt, "max_depth exceeded");
            return PullEvent{tok.kind, nm, {}, ar, &scratch_, sc, false, false, {}};
        }
        return PullEvent{tok.kind, nm, std::string_view(buf_ + tok.span_off, tok.span_len),
                         AttributeRange{}, &scratch_, false, false, false, {}};
    }

PullEvent PullParser::fail_ev(ErrorCode c, size_t off, std::string_view msg) noexcept {
        err_ = Error{c, bom_off_ + off, msg};
        has_err_ = true;
        pos_ = len_;
        return PullEvent{EventKind::Error};
    }

namespace detail {

std::string write_markup_dom_string(const Document& doc, WriteOptions opts) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 128u);
    if (opts.xml_declaration) sink.put_sv("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    for (Node c = doc.virtual_root().first_child(); c; c = c.next_sibling()) {
        write_node_impl(sink, c, opts, 0);
    }
    return sink.to_string();
}

void write_markup_dom_into(const Document& doc, std::string& out, WriteOptions opts) {
    out = write_markup_dom_string(doc, opts);
}

} // namespace detail

} // namespace flexser::core::markup
