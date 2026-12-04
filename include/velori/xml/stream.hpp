// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/stream.hpp — Chunk-Size-Invariant Incremental XML `StreamReader`
// ----------------------------------------------------------------------------
// Reuses `xml::detail` scanners (`find_end2`, `find_end3`, `skip_doctype`,
// `find_tag_gt`) so chunk boundary detection shares a single lexical authority
// with `xml::parse` and `PullParser` across arbitrary `1B .. 64KiB+` network reads.
// ============================================================================

#include "parser.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace velori::xml {

class StreamReader {
public:
    explicit StreamReader(ParseOptions opts = {.validate_utf8 = true, .preserve_comments = true, .preserve_whitespace = false, .strict_xml = false, .check_tag_balance = false, .max_depth = 1024}) : opts_(opts) {}

    template <typename Handler>
    [[nodiscard]] Result<void> feed(std::string_view chunk, Handler&& on_event) {
        if (chunk.empty()) return Result<void>{};
        if (!bom_checked_) {
            carry_.append(chunk.data(), chunk.size());
            if (carry_.size() < 3u) return Result<void>{};
            bom_checked_ = true;
            std::string_view sv(carry_);
            if (velori::detail::strip_utf8_bom(sv) > 0) {
                carry_.erase(0, 3u);
                total_consumed_ += 3u;
            }
            return drain_buffer(carry_, false, std::forward<Handler>(on_event));
        }

        if (carry_.empty()) {
            const size_t safe_end = find_complete_prefix(chunk);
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
        if (total_consumed_ == 0 && velori::detail::strip_utf8_bom(sv) > 0) {
            carry_.erase(0, 3u);
            total_consumed_ += 3u;
        }
        if (!carry_.empty()) {
            auto r = drain_buffer(carry_, true, on_event);
            if (!r) return r;
        }
        if (!open_tags_.empty()) {
            return Error{ErrorCode::UnclosedTag, total_consumed_, "unclosed XML tag at end of stream"};
        }
        if (opts_.strict_xml && !saw_root_) {
            return Error{ErrorCode::InvalidSyntax, total_consumed_, "empty XML stream"};
        }
        return Result<void>{};
    }

private:
    template <typename Handler>
    [[nodiscard]] Result<void> drain_buffer(std::string& buf, bool is_final, Handler&& on_event) {
        const size_t safe_end = is_final ? buf.size() : find_complete_prefix(buf);
        if (safe_end == 0) return Result<void>{};
        auto r = emit_slice(std::string_view(buf.data(), safe_end), on_event);
        if (!r) return r;
        total_consumed_ += safe_end;
        buf.erase(0, safe_end);
        return Result<void>{};
    }

    // Emit complete markup and text spans. Text before the next '<' is held as one event.
    [[nodiscard]] static size_t find_complete_prefix(std::string_view sv) noexcept {
        const char* const p = sv.data();
        const size_t n = sv.size();
        size_t pos = 0;
        size_t last_safe = 0;

        while (pos < n) {
            if (p[pos] != '<') {
                const size_t rel = simd::find_char(p + pos, n - pos, '<');
                const size_t text_end = pos + rel;
                if (text_end < n) {
                    last_safe = text_end;
                    pos = text_end;
                } else {
                    // Hold incomplete inter-tag text until its closing `<` arrives (or `finish()`),
                    // guaranteeing exact chunk-size-invariant event isomorphism across 1B..64KiB chunks!
                    break;
                }
            }

            // `p[pos] == '<'`
            if (pos + 1u >= n) break;
            const char c1 = p[pos + 1u];
            size_t next = std::string_view::npos;
            if (c1 == '!') {
                if (pos + 4u <= n && p[pos + 2u] == '-' && p[pos + 3u] == '-') {
                    next = detail::find_end3(p, n, pos + 4u, '-', '-', '>');
                } else if (pos + 9u <= n && std::memcmp(p + pos + 2u, "[CDATA[", 7) == 0) {
                    next = detail::find_end3(p, n, pos + 9u, ']', ']', '>');
                } else if (pos + 9u <= n && (std::memcmp(p + pos + 2u, "DOCTYPE", 7) == 0 ||
                                             std::memcmp(p + pos + 2u, "doctype", 7) == 0)) {
                    next = detail::skip_doctype(p, n, pos + 9u);
                } else if (n - pos < 9u) {
                    break; // Wait for more bytes to disambiguate `<!`
                } else {
                    return pos + 2u; // Let `emit_slice` report syntax error
                }
            } else if (c1 == '?') {
                next = detail::find_end2(p, n, pos + 2u, '?', '>');
            } else {
                bool dummy = false;
                next = detail::find_tag_gt(p, n, pos + 1u, dummy);
                if (next != std::string_view::npos) ++next;
            }

            if (next == std::string_view::npos) break;
            pos = next;
            last_safe = pos;
        }
        return last_safe;
    }

    template <typename Handler>
    [[nodiscard]] Result<void> emit_slice(std::string_view slice, Handler& on_event) {
        ParseOptions slice_opts = opts_;
        slice_opts.check_tag_balance = false; // Cross-chunk tag stack is maintained by `StreamReader::open_tags_`!
        const auto part = std::exchange(at_document_start_, false)
            ? PullParser::InputPart::FirstFragment : PullParser::InputPart::LaterFragment;
        PullParser pp(slice, slice_opts, part);
        while (PullEvent ev = pp.next()) {
            const size_t offset = total_consumed_ + pp.event_offset_;
            if (ev.kind == EventKind::StartElement || ev.kind == EventKind::EmptyElement) {
                if (open_tags_.empty() && saw_root_) {
                    return Error{ErrorCode::InvalidSyntax, offset, "multiple root elements in XML stream"};
                }
                saw_root_ = true;
                if (ev.kind == EventKind::StartElement) {
                    if (open_tags_.size() >= opts_.max_depth) {
                        return Error{ErrorCode::DepthLimitExceeded, offset, "XML stream depth exceeded"};
                    }
                    open_tags_.emplace_back(ev.name);
                }
            } else if (ev.kind == EventKind::EndElement) {
                if (open_tags_.empty() || open_tags_.back() != ev.name) {
                    return Error{ErrorCode::MismatchedClosingTag, offset, "mismatched closing tag in XML stream"};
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

} // namespace velori::xml
