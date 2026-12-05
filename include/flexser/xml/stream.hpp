// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/stream.hpp — Chunk-Size-Invariant Incremental XML `StreamReader`
// ============================================================================

#include "parser.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flexser::xml {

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
            if (flexser::detail::strip_utf8_bom(sv) > 0) {
                carry_.erase(0, 3u);
                total_consumed_ += 3u;
            }
            return drain_buffer(carry_, false, std::forward<Handler>(on_event));
        }

        if (carry_.empty()) {
            const size_t safe_end = detail::find_complete_xml_prefix(chunk);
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
        const size_t safe_end = is_final ? buf.size() : detail::find_complete_xml_prefix(buf);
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

} // namespace flexser::xml
