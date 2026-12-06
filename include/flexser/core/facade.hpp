// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/facade.hpp — Single Authority for Public Format Namespace Entry Points
// ============================================================================

#include "dialect.hpp"

#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#define FLEXSER_DEFINE_DIALECT_API_NO_OPTS(DialectT)                                               \
    template <typename D = DialectT>                                                               \
    [[nodiscard]] inline Result<void> validate(std::string_view input) {                           \
        if constexpr (requires { D::validate_compiled(input); }) {                                 \
            return D::validate_compiled(input);                                                    \
        } else {                                                                                   \
            return ::flexser::dialect::validate<D>(input);                                         \
        }                                                                                          \
    }                                                                                              \
    template <typename D = DialectT>                                                               \
    [[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input) {          \
        if constexpr (requires { D::parse_dom_compiled(doc, input); }) {                           \
            return D::parse_dom_compiled(doc, input);                                              \
        } else {                                                                                   \
            return ::flexser::dialect::parse_dom_into<D>(doc, input);                              \
        }                                                                                          \
    }                                                                                              \
    class Parser {                                                                                 \
    public:                                                                                        \
        template <typename D = DialectT>                                                           \
        [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input) {             \
            if constexpr (requires { D::parse_dom_compiled(doc, input); }) {                       \
                return D::parse_dom_compiled(doc, input);                                          \
            } else {                                                                               \
                return ::flexser::dialect::parse_dom_into<D>(doc, input);                          \
            }                                                                                      \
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
            std::forward<S>(input), [](Document& d, std::string_view sv) {                         \
                return parse_into(d, sv);                                                          \
            });                                                                                    \
    }                                                                                              \
    template <typename T, typename D = DialectT>                                                   \
    [[nodiscard]] Result<void> read_direct_into(                                                   \
        std::string_view input, T& out, bool forbid_views = false) {                               \
        if constexpr (requires { D::template read_direct_compiled<T>(input, out, forbid_views); }) { \
            return D::template read_direct_compiled<T>(input, out, forbid_views);                  \
        } else {                                                                                   \
            return ::flexser::dialect::read_direct_into<D, T>(input, out, forbid_views);           \
        }                                                                                          \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {       \
        return ::flexser::dialect::read_direct<DialectT, T>(input, forbid_views);                  \
    }

#define FLEXSER_DEFINE_DIALECT_API_OPTS(DialectT, OptsT, DefaultOpts)                              \
    template <typename D = DialectT>                                                               \
    [[nodiscard]] inline Result<void> validate(                                                    \
        std::string_view input, OptsT opts = (DefaultOpts)) {                                      \
        if constexpr (requires { D::validate_compiled(input, opts); }) {                           \
            return D::validate_compiled(input, opts);                                              \
        } else {                                                                                   \
            return ::flexser::dialect::validate<D>(input, opts);                                   \
        }                                                                                          \
    }                                                                                              \
    template <typename D = DialectT>                                                               \
    [[nodiscard]] inline Result<void> parse_into(                                                  \
        Document& doc, std::string_view input, OptsT opts = (DefaultOpts)) {                       \
        if constexpr (requires { D::parse_dom_compiled(doc, input, opts); }) {                     \
            return D::parse_dom_compiled(doc, input, opts);                                        \
        } else {                                                                                   \
            return ::flexser::dialect::parse_dom_into<D>(doc, input, opts);                        \
        }                                                                                          \
    }                                                                                              \
    class Parser {                                                                                 \
    public:                                                                                        \
        template <typename D = DialectT>                                                           \
        [[nodiscard]] Result<void> parse_into(                                                     \
            Document& doc, std::string_view input, OptsT opts = (DefaultOpts)) {                   \
            if constexpr (requires { D::parse_dom_compiled(doc, input, opts); }) {                 \
                return D::parse_dom_compiled(doc, input, opts);                                    \
            } else {                                                                               \
                return ::flexser::dialect::parse_dom_into<D>(doc, input, opts);                    \
            }                                                                                      \
        }                                                                                          \
    };                                                                                             \
    [[nodiscard]] inline Result<Document> parse(                                                   \
        std::string_view input, OptsT opts = (DefaultOpts)) {                                      \
        Document doc;                                                                              \
        auto r = parse_into(doc, input, opts);                                                     \
        if (!r) return r.error();                                                                  \
        return doc;                                                                                \
    }                                                                                              \
    template <typename S>                                                                          \
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>) \
    [[nodiscard]] inline Result<Document> parse(S&& input, OptsT opts = (DefaultOpts)) {           \
        return ::flexser::detail::parse_owned_with(                                                \
            std::forward<S>(input), [&](Document& d, std::string_view sv) {                        \
                return parse_into(d, sv, opts);                                                    \
            });                                                                                    \
    }                                                                                              \
    template <typename T, typename D = DialectT>                                                   \
    [[nodiscard]] Result<void> read_direct_into(                                                   \
        std::string_view input, T& out, OptsT opts = (DefaultOpts), bool forbid_views = false) {   \
        if constexpr (requires { D::template read_direct_compiled<T>(input, out, forbid_views, opts); }) { \
            return D::template read_direct_compiled<T>(input, out, forbid_views, opts);            \
        } else {                                                                                   \
            return ::flexser::dialect::read_direct_into<D, T>(input, out, forbid_views, opts);     \
        }                                                                                          \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] Result<T> read_direct(                                                           \
        std::string_view input, OptsT opts = (DefaultOpts), bool forbid_views = false) {           \
        T out{};                                                                                   \
        auto r = read_direct_into<T>(input, out, opts, forbid_views);                              \
        if (!r) return r.error();                                                                  \
        return out;                                                                                \
    }

#define FLEXSER_DEFINE_EMITTER_API(EmitterT)                                                       \
    template <typename T>                                                                          \
    inline void to_string_into(const T& val, std::string& out) {                                   \
        ::flexser::detail::ByteSink sink(out, 512u);                                               \
        ::flexser::dialect::emit_reflected<EmitterT>(sink, val);                                   \
        sink.finish_into_target();                                                                 \
    }                                                                                              \
    template <typename T>                                                                          \
    [[nodiscard]] inline std::string to_string(const T& val) {                                     \
        ::flexser::detail::ByteSink sink(512u);                                                    \
        ::flexser::dialect::emit_reflected<EmitterT>(sink, val);                                   \
        return sink.to_string();                                                                   \
    }                                                                                              \
    inline void write_string_into(const Document& doc, std::string& out) {                         \
        ::flexser::detail::ByteSink sink(out, doc.raw_input().size() + 128u);                      \
        ::flexser::dialect::write_dom_with<EmitterT>(sink, doc);                                   \
        sink.finish_into_target();                                                                 \
    }                                                                                              \
    [[nodiscard]] inline std::string write_string(const Document& doc) {                           \
        ::flexser::detail::ByteSink sink(doc.raw_input().size() + 128u);                           \
        ::flexser::dialect::write_dom_with<EmitterT>(sink, doc);                                   \
        return sink.to_string();                                                                   \
    }
