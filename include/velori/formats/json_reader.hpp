// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/small_stack.hpp"
#include "../core/utf8_dfa.hpp"
#include "json_scan.hpp"

namespace velori::json::detail {

struct JsonString {
    uint32_t open = 0;
    uint32_t close = 0;
};

// Borrowed source bytes and lexical facts remain fixed as the cursor advances.
struct JsonSource {
    std::string_view input;
    bool has_backslash;

    [[nodiscard]] VELORI_AINLINE std::string_view bytes(JsonString token) const noexcept {
        return {input.data() + token.open + 1u, token.close - token.open - 1u};
    }

    [[nodiscard]] VELORI_AINLINE const char* first_escape(std::string_view bytes) const noexcept {
        return has_backslash ? static_cast<const char*>(std::memchr(bytes.data(), '\\', bytes.size())) : nullptr;
    }

    [[nodiscard]] VELORI_AINLINE bool validate_string(JsonString token, Error& err) const {
        if (!has_backslash) return true;
        const auto raw = bytes(token);
        if (escape::validate_json_escapes(raw.data(), raw.size())) return true;
        err = Error{ErrorCode::InvalidEscape, token.open, "invalid JSON string escape"};
        return false;
    }
};

template <typename Read>
[[nodiscard]] Result<void> with_json_scratch(Read read) {
    // A custom typed container can call a parser from push_back or assignment.
    // The active cursor's offsets are leased until its entire root is consumed.
    struct Lease {
        JsonScratch& spare = tls_json_scratch();
        JsonScratch active = std::move(spare);

        ~Lease() {
            active.release_if_oversized();
            if (active.offsets.capacity() > spare.offsets.capacity()) spare = std::move(active);
        }
    } lease;
    return read(lease.active);
}

// Cursor over indexed JSON tokens. Container and member boundaries are consumed
// here so tape construction, typed reads and skipped values follow the same rules.
class JsonCursor {
public:
    JsonCursor(std::string_view input, const uint32_t* first, size_t count,
               bool has_backslash, uint32_t max_depth)
        : source_{input, has_backslash}, current_(first), end_(first + count), remaining_depth_(max_depth) {}

    [[nodiscard]] const JsonSource& source() const noexcept { return source_; }
    [[nodiscard]] size_t remaining() const noexcept { return static_cast<size_t>(end_ - current_); }

    [[nodiscard]] VELORI_AINLINE bool empty() const noexcept { return current_ == end_; }
    [[nodiscard]] VELORI_AINLINE uint32_t offset() const noexcept { return current_[0]; }
    [[nodiscard]] VELORI_AINLINE char peek() const noexcept { return empty() ? '\0' : source_.input[current_[0]]; }

    [[nodiscard]] VELORI_AINLINE bool take(char value) noexcept {
        if (empty() || source_.input[offset()] != value) return false;
        ++current_;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool fail(Error& err, ErrorCode code, const char* message) const {
        err = Error{code, offset(), message};
        return false;
    }

    [[nodiscard]] VELORI_AINLINE bool open(char opener, Error& err) {
        if (peek() != opener) [[unlikely]]
            return fail(err, ErrorCode::TypeMismatch, "unexpected JSON container type");
        if (remaining_depth_ == 0) [[unlikely]]
            return fail(err, ErrorCode::DepthLimitExceeded, "JSON nesting exceeds max_depth");
        --remaining_depth_;
        ++current_;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool close(char closer) noexcept {
        if (!take(closer)) return false;
        ++remaining_depth_;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool require_close(char closer, Error& err) {
        return close(closer) || fail(err, empty() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected JSON separator or closing delimiter");
    }

    [[nodiscard]] VELORI_AINLINE bool member_key(JsonString& key, Error& err) {
        // The two EOF entries keep this lookahead within the index allocation.
        if (current_ + 2 >= end_ || source_.input[current_[0]] != '"' || source_.input[current_[2]] != ':') [[unlikely]]
            return fail(err, ErrorCode::InvalidSyntax, "expected JSON object member");
        key = {current_[0], current_[1]};
        current_ += 3;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE JsonString string_token() noexcept {
        const JsonString token{current_[0], current_[1]};
        current_ += 2;
        return token;
    }

    [[nodiscard]] VELORI_AINLINE std::string_view scalar() const noexcept {
        const uint32_t start = current_[0];
        uint32_t stop = current_[1];
        while (stop > start && is_json_whitespace(source_.input[stop - 1u])) --stop;
        return std::string_view(source_.input.data() + start, stop - start);
    }
    // Advance after the caller has accepted the current unquoted scalar.
    VELORI_AINLINE void advance_scalar() noexcept { ++current_; }

    template <typename ReadMember>
    [[nodiscard]] VELORI_AINLINE bool read_members(Error& err, ReadMember read_member) {
        if (close('}')) return true;
        do {
            JsonString key;
            if (!member_key(key, err) || !read_member(key)) return false;
        } while (take(','));
        return require_close('}', err);
    }

private:
    JsonSource source_;
    const uint32_t* current_;
    const uint32_t* end_;
    uint32_t remaining_depth_;
};

// Visit one value in source order. Open initializes an empty container. Close
// runs after visiting a nonempty container's children. Key and string callbacks validate escapes.
template <typename Visitor>
[[nodiscard]] bool walk_json_value(JsonCursor& cursor, Visitor& visitor, Error& err) {
    auto cur = cursor;
    using Container = typename Visitor::Container;
    struct Frame { [[no_unique_address]] Container container; char closer; };
    velori::detail::SmallStack<Frame, 32> stack;
    // The visitor's value-initialized handle denotes the virtual root.
    Frame frame{};
    for (;;) {
        typename Visitor::Key key{};
        if (frame.closer == '}') {
            JsonString token;
            if (!cur.member_key(token, err) || !visitor.key(token, key)) return false;
        }
        const char ch = cur.peek();
        if (ch == '{' || ch == '[') {
            if (!cur.open(ch, err)) return false;
            const bool object = ch == '{';
            const Frame child{visitor.open(object ? NodeKind::Object : NodeKind::Array, key, frame.container),
                              object ? '}' : ']'};
            if (!cur.close(child.closer)) {
                stack.push_unchecked_within_cap(frame);
                frame = child;
                continue;
            }
        } else if (ch == '"') {
            if (!visitor.string(cur.string_token(), key, frame.container)) return false;
        } else {
            const auto raw = cur.scalar();
            const auto kind = classify_json_scalar(raw);
            if (kind == NodeKind::Text) [[unlikely]] {
                const bool number = ch == '-' || static_cast<uint8_t>(ch - '0') <= 9u;
                return cur.fail(err, cur.empty() && frame.closer ? ErrorCode::UnexpectedEof
                                    : number ? ErrorCode::InvalidNumber : ErrorCode::InvalidSyntax,
                                "invalid RFC 8259 JSON scalar");
            }
            visitor.scalar(kind, cur.offset(), raw, key, frame.container);
            cur.advance_scalar();
        }
        while (frame.closer && !cur.take(',')) {
            if (!cur.require_close(frame.closer, err)) return false;
            visitor.close(frame.container);
            frame = stack.pop();
        }
        if (!frame.closer) {
            cursor = cur;
            return true;
        }
    }
}

[[nodiscard]] inline bool skip_json_value(JsonCursor& cur, Error& err) {
    struct Validate {
        const JsonSource& source;
        Error& err;
        struct Container {};
        struct Key {};
        [[nodiscard]] bool key(JsonString token, Key&) const { return source.validate_string(token, err); }
        [[nodiscard]] Container open(NodeKind, Key, Container) const { return {}; }
        void close(Container) const {}
        [[nodiscard]] bool string(JsonString token, Key, Container) const { return source.validate_string(token, err); }
        void scalar(NodeKind, uint32_t, std::string_view, Key, Container) const {}
    } visitor{cur.source(), err};
    return walk_json_value(cur, visitor, err);
}

// Admit the input once, then require a consumer to read exactly one root.
// All errors reported by the consumer use offsets in the BOM-stripped input.
template <typename ReadRoot>
[[nodiscard]] Result<void> read_json_input(std::string_view input, ParseOptions opts,
                                          JsonScratch& scratch, ReadRoot read_root) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    const auto bom = velori::detail::strip_utf8_bom(input);
    scratch.offsets.reserve(input.size() + 64u);
    auto* offsets = scratch.offsets.data();
    const auto scan = extract_json_tokens(input.data(), input.size(), offsets);
    if (opts.validate_utf8 && scan.has_non_ascii) [[unlikely]] {
        size_t bad = 0;
        if (!utf8::validate(input, &bad))
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in JSON"};
    }
    if (scan.unclosed_quote) [[unlikely]]
        return Error{ErrorCode::UnclosedQuote, bom + input.size(), "unclosed quote in JSON"};
    if (scan.control_in_string) [[unlikely]]
        return Error{ErrorCode::InvalidSyntax, bom, "unescaped ASCII control character inside JSON string"};

    JsonCursor cur(input, offsets, scan.count, scan.has_backslash, opts.max_depth);
    if (!read_root(cur, err)) [[unlikely]] {
        err.offset += bom;
        return err;
    }
    if (!cur.empty()) [[unlikely]]
        return Error{ErrorCode::InvalidSyntax, bom + cur.offset(), "trailing tokens after JSON root"};
    return {};
}

} // namespace velori::json::detail
