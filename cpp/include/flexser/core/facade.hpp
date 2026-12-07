// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "dialect.hpp"

#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::core::facade_detail {

template <typename D, typename... Opts>
[[nodiscard]] inline Result<void> validate_dispatch(std::string_view input, Opts... opts) {
    if constexpr (requires { D::validate_compiled(input, opts...); })
        return D::validate_compiled(input, opts...);
    else return ::flexser::dialect::validate<D>(input, opts...);
}

template <typename D, typename... Opts>
[[nodiscard]] inline Result<void> parse_into_dispatch(Document& doc, std::string_view input, Opts... opts) {
    if constexpr (requires { D::parse_dom_compiled(doc, input, opts...); })
        return D::parse_dom_compiled(doc, input, opts...);
    else return ::flexser::dialect::parse_dom_into<D>(doc, input, opts...);
}

template <typename D, typename T, typename... Opts>
[[nodiscard]] inline Result<void> read_direct_dispatch(
    std::string_view input, T& out, bool forbid_views, Opts... opts) {
    if constexpr (requires { D::template read_direct_compiled<T>(input, out, forbid_views, opts...); })
        return D::template read_direct_compiled<T>(input, out, forbid_views, opts...);
    else return ::flexser::dialect::read_direct_into<D, T>(input, out, forbid_views, opts...);
}

} // namespace flexser::core::facade_detail

#define FLEXSER_DEFINE_DIALECT_API_NO_OPTS(DialectT)                                               \
    [[nodiscard]] inline Result<void> validate(std::string_view input) {                           \
        return ::flexser::core::facade_detail::validate_dispatch<DialectT>(input);                 \
    }                                                                                              \
    [[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input) {          \
        return ::flexser::core::facade_detail::parse_into_dispatch<DialectT>(doc, input);          \
    }                                                                                              \
    struct Parser {                                                                                \
        [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input) {             \
            return ::flexser::core::facade_detail::parse_into_dispatch<DialectT>(doc, input);      \
        }                                                                                          \
    };                                                                                             \
    [[nodiscard]] inline Result<Document> parse(std::string_view input) {                          \
        Document doc;                                                                              \
        auto r = parse_into(doc, input);                                                           \
        if (!r) return r.error();                                                                  \
        return doc;                                                                                \
    }                                                                                              \
    template <typename S>                                                                          \
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>) \
    [[nodiscard]] inline Result<Document> parse(S&& input) {                                       \
        return ::flexser::detail::parse_owned_with(                                                \
            std::forward<S>(input), [](Document& d, std::string_view sv) { return parse_into(d, sv); }); \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) { \
        return ::flexser::core::facade_detail::read_direct_dispatch<DialectT, T>(input, out, forbid_views); \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {       \
        T out{};                                                                                   \
        auto r = read_direct_into<T>(input, out, forbid_views);                                    \
        if (!r) return r.error();                                                                  \
        return out;                                                                                \
    }

#define FLEXSER_DEFINE_DIALECT_API_OPTS(DialectT, OptsT, DefaultOpts)                              \
    [[nodiscard]] inline Result<void> validate(std::string_view input, OptsT opts = (DefaultOpts)) { \
        return ::flexser::core::facade_detail::validate_dispatch<DialectT>(input, opts);           \
    }                                                                                              \
    [[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, OptsT opts = (DefaultOpts)) { \
        return ::flexser::core::facade_detail::parse_into_dispatch<DialectT>(doc, input, opts);    \
    }                                                                                              \
    struct Parser {                                                                                \
        [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, OptsT opts = (DefaultOpts)) { \
            return ::flexser::core::facade_detail::parse_into_dispatch<DialectT>(doc, input, opts); \
        }                                                                                          \
    };                                                                                             \
    [[nodiscard]] inline Result<Document> parse(std::string_view input, OptsT opts = (DefaultOpts)) { \
        Document doc;                                                                              \
        auto r = parse_into(doc, input, opts);                                                     \
        if (!r) return r.error();                                                                  \
        return doc;                                                                                \
    }                                                                                              \
    template <typename S>                                                                          \
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>) \
    [[nodiscard]] inline Result<Document> parse(S&& input, OptsT opts = (DefaultOpts)) {           \
        return ::flexser::detail::parse_owned_with(                                                \
            std::forward<S>(input), [&](Document& d, std::string_view sv) { return parse_into(d, sv, opts); }); \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<void> read_direct_into(                                                   \
        std::string_view input, T& out, OptsT opts = (DefaultOpts), bool forbid_views = false) {   \
        return ::flexser::core::facade_detail::read_direct_dispatch<DialectT, T>(input, out, forbid_views, opts); \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<T> read_direct(                                                           \
        std::string_view input, OptsT opts = (DefaultOpts), bool forbid_views = false) {           \
        T out{};                                                                                   \
        auto r = read_direct_into<T>(input, out, opts, forbid_views);                              \
        if (!r) return r.error();                                                                  \
        return out;                                                                                \
    }

#define FLEXSER_DEFINE_CUSTOM_WRITER_API(DomFn, ReflFn)                                            \
    inline void write_string_into(const Document& doc, std::string& out) {                         \
        ::flexser::detail::ByteSink sink(out, doc.raw_input().size() + 64u);                       \
        DomFn(sink, doc);                                                                          \
        sink.finish_into_target();                                                                 \
    }                                                                                              \
    [[nodiscard]] inline std::string write_string(const Document& doc) {                           \
        ::flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);                            \
        DomFn(sink, doc);                                                                          \
        return sink.to_string();                                                                   \
    }                                                                                              \
    template <typename T>                                                                          \
    inline void to_string_into(const T& val, std::string& out) {                                   \
        ::flexser::detail::ByteSink sink(out, 256u);                                               \
        ReflFn(sink, val);                                                                         \
        sink.finish_into_target();                                                                 \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] inline std::string to_string(const T& val) {                                     \
        ::flexser::detail::ByteSink sink(256u);                                                    \
        ReflFn(sink, val);                                                                         \
        return sink.to_string();                                                                   \
    }

#define FLEXSER_DEFINE_EMITTER_API(EmitterT)                                                       \
    FLEXSER_DEFINE_CUSTOM_WRITER_API(::flexser::dialect::write_dom_with<EmitterT>,                 \
                                     ::flexser::dialect::emit_reflected<EmitterT>)
