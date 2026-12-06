// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/result.hpp — Zero-Overhead Dual-Mode Error Contract (`Result<T>`)
// ----------------------------------------------------------------------------
// Hides manual union lifetime management behind `std::variant<T, Error>` so
// copy/move construction and assignment satisfy strong exception safety while
// compiling cleanly under `-fno-exceptions -fno-rtti`.
// Line/column calculation is deferred strictly to `locate_line_col` on cold
// error paths so hot parsing only tracks a single byte offset.
// ============================================================================

#include "macros.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace flexser {

enum class ErrorCode : uint8_t {
    Ok = 0,
    InvalidUtf8,
    UnexpectedEof,
    InvalidSyntax,
    MismatchedClosingTag,
    MismatchedTag = MismatchedClosingTag,
    UnclosedTag,
    UnclosedQuote,
    UnclosedComment,
    UnclosedCData,
    InvalidEscape,
    UnbufferedEscapeInView,
    InvalidNumber,
    DepthLimitExceeded,
    InputTooLarge,
    MissingRequiredField,
    MissingField = MissingRequiredField,
    TypeMismatch,
    InvalidXPath,
};

[[nodiscard]] constexpr std::string_view error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:                 return "Ok";
        case ErrorCode::InvalidUtf8:        return "InvalidUtf8";
        case ErrorCode::UnexpectedEof:      return "UnexpectedEof";
        case ErrorCode::InvalidSyntax:      return "InvalidSyntax";
        case ErrorCode::MismatchedClosingTag: return "MismatchedClosingTag";
        case ErrorCode::UnclosedComment:    return "UnclosedComment";
        case ErrorCode::UnclosedCData:      return "UnclosedCData";
        case ErrorCode::UnclosedTag:        return "UnclosedTag";
        case ErrorCode::UnclosedQuote:      return "UnclosedQuote";
        case ErrorCode::UnbufferedEscapeInView: return "UnbufferedEscapeInView";
        case ErrorCode::InvalidEscape:      return "InvalidEscape";
        case ErrorCode::InvalidNumber:      return "InvalidNumber";
        case ErrorCode::DepthLimitExceeded: return "DepthLimitExceeded";
        case ErrorCode::InputTooLarge:      return "InputTooLarge";
        case ErrorCode::MissingRequiredField: return "MissingRequiredField";
        case ErrorCode::TypeMismatch:       return "TypeMismatch";
        case ErrorCode::InvalidXPath:       return "InvalidXPath";
    }
    return "Unknown";
}

struct SourceLocation {
    size_t offset = 0;
    size_t line = 1;   // 1-based line number
    size_t column = 1; // 1-based byte column within line
};

// Single authority for converting a byte offset into 1-based `{line, column}`.
[[nodiscard]] inline SourceLocation locate_line_col(std::string_view input, size_t offset) noexcept {
    const size_t limit = offset < input.size() ? offset : input.size();
    size_t line = 1;
    size_t last_nl_plus_1 = 0;
    for (size_t i = 0; i < limit; ++i) {
        if (input[i] == '\n') {
            ++line;
            last_nl_plus_1 = i + 1;
        }
    }
    return SourceLocation{limit, line, (limit - last_nl_plus_1) + 1};
}

struct Error {
    ErrorCode code = ErrorCode::InvalidSyntax;
    size_t offset = 0;
    std::string_view detail{};

    [[nodiscard]] constexpr std::string_view message() const noexcept {
        return detail.empty() ? error_code_name(code) : detail;
    }

    [[nodiscard]] SourceLocation locate(std::string_view input) const noexcept {
        return locate_line_col(input, offset);
    }

    [[nodiscard]] std::string format(std::string_view input = {}) const {
        std::string out;
        out.reserve(96);
        if (!input.empty()) {
            const auto loc = locate(input);
            out += "parse error at ";
            out += std::to_string(loc.line);
            out += ':';
            out += std::to_string(loc.column);
            out += " (byte ";
            out += std::to_string(loc.offset);
            out += "): ";
            out += message();
        } else {
            out += error_code_name(code);
            if (!detail.empty()) {
                out += ": ";
                out += detail;
            }
            out += " (byte ";
            out += std::to_string(offset);
            out += ")";
        }
        return out;
    }
};

#if FLEXSER_HAS_EXCEPTIONS
class ParseException : public std::runtime_error {
public:
    explicit ParseException(Error err)
        : std::runtime_error(err.format()), err_(err) {}
    [[nodiscard]] const Error& error() const noexcept { return err_; }
private:
    Error err_;
};
#endif

namespace detail {
[[noreturn]] inline void fail_result_unwrap(const Error& err) {
#if FLEXSER_HAS_EXCEPTIONS
    throw ParseException(err);
#else
    std::fprintf(stderr, "flexser fatal unwrap on error: %s\n", err.format().c_str());
    std::abort();
#endif
}
} // namespace detail

template <typename T>
class [[nodiscard]] Result {
public:
    Result(T val) noexcept(std::is_nothrow_move_constructible_v<T>)
        : data_(std::in_place_index<0>, std::move(val)) {}

    Result(Error err) noexcept
        : data_(std::in_place_index<1>, err) {}

    Result(const Result&) = default;
    Result(Result&&) noexcept(std::is_nothrow_move_constructible_v<T>) = default;
    Result& operator=(const Result&) = default;
    Result& operator=(Result&&) noexcept(
        std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>) = default;

    [[nodiscard]] constexpr bool has_value() const noexcept { return data_.index() == 0; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }

    [[nodiscard]] T& value() & {
        if (!has_value()) [[unlikely]] detail::fail_result_unwrap(error());
        return *std::get_if<0>(&data_);
    }
    [[nodiscard]] const T& value() const& {
        if (!has_value()) [[unlikely]] detail::fail_result_unwrap(error());
        return *std::get_if<0>(&data_);
    }
    [[nodiscard]] T&& value() && {
        if (!has_value()) [[unlikely]] detail::fail_result_unwrap(error());
        return std::move(*std::get_if<0>(&data_));
    }

    [[nodiscard]] T& operator*() & noexcept { return *std::get_if<0>(&data_); }
    [[nodiscard]] const T& operator*() const& noexcept { return *std::get_if<0>(&data_); }
    [[nodiscard]] T&& operator*() && noexcept { return std::move(*std::get_if<0>(&data_)); }
    [[nodiscard]] T* operator->() noexcept { return std::get_if<0>(&data_); }
    [[nodiscard]] const T* operator->() const noexcept { return std::get_if<0>(&data_); }

    template <typename U>
    [[nodiscard]] T value_or(U&& fallback) const& {
        return has_value() ? *std::get_if<0>(&data_) : static_cast<T>(std::forward<U>(fallback));
    }
    template <typename U>
    [[nodiscard]] T value_or(U&& fallback) && {
        return has_value() ? std::move(*std::get_if<0>(&data_)) : static_cast<T>(std::forward<U>(fallback));
    }

    [[nodiscard]] constexpr const Error& error() const noexcept {
        return *std::get_if<1>(&data_);
    }

private:
    std::variant<T, Error> data_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    constexpr Result() noexcept : ok_(true), err_{} {}
    constexpr Result(Error err) noexcept : ok_(false), err_(err) {}

    [[nodiscard]] constexpr bool has_value() const noexcept { return ok_; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return ok_; }

    void value() const {
        if (!ok_) [[unlikely]] detail::fail_result_unwrap(err_);
    }

    [[nodiscard]] constexpr const Error& error() const noexcept { return err_; }

private:
    bool ok_;
    Error err_;
};

} // namespace flexser
