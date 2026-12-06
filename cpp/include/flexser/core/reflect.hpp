// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/reflect.hpp — Zero-Macro C++20 Reflection & `CompileTimeKeyMap<T>`
// ----------------------------------------------------------------------------
// Supports 0..32 fields on plain C++20 aggregates without registration macros,
// owns the single authoritative `singularize_plural` rule for sequence tags, and
// generates a `consteval` SplitMix64 zero-collision perfect hash map (`O(1)`
// key dispatch + 8-byte speculative quoted-key pattern) for every struct `T`.
// ============================================================================

#include "macros.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <set>
#include <span>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace flexser {

template <size_t N>
struct FixedString {
    char data[N]{};
    consteval FixedString(const char (&str)[N]) noexcept {
        for (size_t i = 0; i < N; ++i) data[i] = str[i];
    }
    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view(data, N - 1);
    }
};

template <typename T>
struct Attr {
    using value_type = T;
    T value{};
    constexpr Attr() = default;
    constexpr Attr(T v) : value(std::move(v)) {}
    constexpr operator const T&() const noexcept { return value; }
    constexpr operator T&() noexcept { return value; }
    [[nodiscard]] constexpr const T& get() const noexcept { return value; }
    [[nodiscard]] constexpr T& get() noexcept { return value; }
    constexpr bool operator==(const Attr&) const = default;
};

template <typename T>
struct Text {
    using value_type = T;
    T value{};
    constexpr Text() = default;
    constexpr Text(T v) : value(std::move(v)) {}
    constexpr operator const T&() const noexcept { return value; }
    constexpr operator T&() noexcept { return value; }
    [[nodiscard]] constexpr const T& get() const noexcept { return value; }
    [[nodiscard]] constexpr T& get() noexcept { return value; }
    constexpr bool operator==(const Text&) const = default;
};

template <FixedString Name, typename T>
struct Rename {
    using value_type = T;
    static constexpr std::string_view wire_name = Name.view();
    T value{};
    constexpr Rename() = default;
    constexpr Rename(T v) : value(std::move(v)) {}
    constexpr operator const T&() const noexcept { return value; }
    constexpr operator T&() noexcept { return value; }
    [[nodiscard]] constexpr const T& get() const noexcept { return value; }
    [[nodiscard]] constexpr T& get() noexcept { return value; }
    constexpr bool operator==(const Rename&) const = default;
};

// First-class lossless semantic C++20 value wrappers shared across all dialects
struct UndefinedVal {
    constexpr bool operator==(const UndefinedVal&) const noexcept = default;
};

struct Decimal {
    std::string digits{};
    bool operator==(const Decimal&) const noexcept = default;
};

struct Symbol {
    std::string name{};
    bool operator==(const Symbol&) const noexcept = default;
};

struct Keyword {
    std::string name{};
    bool operator==(const Keyword&) const noexcept = default;
};

template <typename T>
struct Tagged {
    using value_type = T;
    std::string tag{};
    T value{};
    bool operator==(const Tagged&) const = default;
};

template <typename ArgT = std::string, typename PropT = std::string>
struct Record {
    using arg_type = ArgT;
    using prop_type = PropT;
    std::string name{};
    std::vector<ArgT> args{};
    std::vector<std::pair<std::string, PropT>> props{};
    std::vector<Record> children{};
    bool has_block = false;
    bool operator==(const Record&) const = default;
};

namespace reflect {

template <typename T> struct is_attr : std::false_type {};
template <typename T> struct is_attr<Attr<T>> : std::true_type {};
template <typename T> inline constexpr bool is_attr_v = is_attr<std::remove_cvref_t<T>>::value;

template <typename T> struct is_text : std::false_type {};
template <typename T> struct is_text<Text<T>> : std::true_type {};
template <typename T> inline constexpr bool is_text_v = is_text<std::remove_cvref_t<T>>::value;

template <typename T> struct is_rename : std::false_type {};
template <FixedString N, typename T> struct is_rename<Rename<N, T>> : std::true_type {};
template <typename T> inline constexpr bool is_rename_v = is_rename<std::remove_cvref_t<T>>::value;

template <typename T> struct is_optional : std::false_type {};
template <typename T> struct is_optional<std::optional<T>> : std::true_type {};
template <typename T> inline constexpr bool is_optional_v = is_optional<std::remove_cvref_t<T>>::value;

template <typename T> struct is_std_array : std::false_type {};
template <typename U, size_t N> requires (!std::same_as<std::remove_cv_t<U>, char>)
struct is_std_array<std::array<U, N>> : std::true_type {};
template <typename T> inline constexpr bool is_std_array_v = is_std_array<std::remove_cvref_t<T>>::value;

template <typename T> struct is_std_span : std::false_type {};
template <typename U, size_t E> struct is_std_span<std::span<U, E>> : std::true_type {};
template <typename T> inline constexpr bool is_std_span_v = is_std_span<std::remove_cvref_t<T>>::value;

template <typename T> struct is_tuple_like : std::false_type {};
template <typename... Ts> struct is_tuple_like<std::tuple<Ts...>> : std::true_type {};
template <typename A, typename B> struct is_tuple_like<std::pair<A, B>> : std::true_type {};
template <typename T> inline constexpr bool is_tuple_like_v = is_tuple_like<std::remove_cvref_t<T>>::value;

template <typename T> struct is_tagged : std::false_type {};
template <typename U> struct is_tagged<Tagged<U>> : std::true_type {};
template <typename T> inline constexpr bool is_tagged_v = is_tagged<std::remove_cvref_t<T>>::value;

template <typename T> struct is_record : std::false_type {};
template <typename A, typename P> struct is_record<Record<A, P>> : std::true_type {};
template <typename T> inline constexpr bool is_record_v = is_record<std::remove_cvref_t<T>>::value;

template <typename T>
inline constexpr bool is_semantic_wrapper_v =
    std::same_as<std::remove_cvref_t<T>, UndefinedVal> ||
    std::same_as<std::remove_cvref_t<T>, Decimal> ||
    std::same_as<std::remove_cvref_t<T>, Symbol> ||
    std::same_as<std::remove_cvref_t<T>, Keyword> ||
    is_tagged_v<T> || is_record_v<T>;

// A mutable, iterable sequence with append semantics, including proxy elements.
template <typename T>
concept SequenceContainerLike = requires(T& t, const T& ct, typename T::value_type value) {
    t.clear();
    t.push_back(std::move(value));
    ct.begin();
    ct.end();
    ct.size();
} && (!requires { typename T::key_type; })
  && (!std::is_convertible_v<const T&, std::string_view>);

// Mathematical set container (`std::set`, `std::unordered_set`, `std::multiset`)
template <typename T>
concept SetContainerLike = requires(T& t, const T& ct, typename T::value_type value) {
    typename T::key_type;
    requires std::same_as<typename T::key_type, typename T::value_type>;
    t.clear();
    t.insert(std::move(value));
    ct.begin();
    ct.end();
    ct.size();
};

// String-keyed associative containers, including flat hash maps.
template <typename T>
concept StringMapLike = requires(T& t, const T& ct, typename T::key_type key,
                                 typename T::mapped_type value) {
    requires std::same_as<typename T::key_type, std::string>
          || std::same_as<typename T::key_type, std::string_view>;
    t.clear();
    t[std::move(key)] = std::move(value);
    ct.begin();
    ct.end();
    ct.size();
};

// String-keyed duplicate-key associative containers (`std::multimap`, `std::unordered_multimap`)
template <typename T>
concept StringMultiMapLike = requires(T& t, const T& ct, typename T::key_type key,
                                      typename T::mapped_type value) {
    requires std::same_as<typename T::key_type, std::string>
          || std::same_as<typename T::key_type, std::string_view>;
    requires (!StringMapLike<T>);
    t.clear();
    t.emplace(std::move(key), std::move(value));
    ct.begin();
    ct.end();
    ct.size();
};

template <typename T> struct is_vector : std::bool_constant<SequenceContainerLike<std::remove_cvref_t<T>>> {};
template <typename T> inline constexpr bool is_vector_v = is_vector<T>::value;
template <typename T> struct is_string_map : std::bool_constant<StringMapLike<std::remove_cvref_t<T>>> {};
template <typename T> inline constexpr bool is_string_map_v = is_string_map<T>::value;

// Single authoritative plural-to-singular tag heuristic shared by markup readers & writers.
[[nodiscard]] constexpr std::string_view singularize_plural(std::string_view plural) noexcept {
    if (plural.size() > 3u && plural.ends_with("ies")) {
        // Keep stem untouched when singularization would require synthesizing 'y'.
        return plural;
    }
    if (plural.size() > 3u && (plural.ends_with("ses") || plural.ends_with("xes") || plural.ends_with("zes"))) {
        return plural.substr(0, plural.size() - 2u);
    }
    if (plural.size() > 1u && plural.back() == 's' && plural[plural.size() - 2u] != 's') {
        return plural.substr(0, plural.size() - 1u);
    }
    return plural;
}

namespace detail {

struct AnyField {
    template <typename T>
    operator T() const noexcept;
};

template <typename T, typename IndexSeq, typename = void>
struct CanBraceInit : std::false_type {};

template <typename T, size_t... Is>
struct CanBraceInit<T, std::index_sequence<Is...>,
    std::void_t<decltype(T{(static_cast<void>(Is), AnyField{})...})>> : std::true_type {};

template <typename T, size_t MaxN = 32>
consteval size_t detect_arity() {
    if constexpr (MaxN == 0) {
        return 0;
    } else if constexpr (CanBraceInit<T, std::make_index_sequence<MaxN>>::value) {
        return MaxN;
    } else {
        return detect_arity<T, MaxN - 1>();
    }
}

template <typename T>
struct ExternalHolder { T value; };

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wundefined-var-template" // unevaluated constexpr field-name reflection
#pragma clang diagnostic ignored "-Wundefined-internal" // unevaluated constexpr field-name reflection
#endif

template <typename T>
extern const ExternalHolder<T> kExternalObj;

template <typename T>
struct PtrBox { const T* ptr; };
template <typename T>
PtrBox(const T*) -> PtrBox<T>;

template <auto Box>
consteval std::string_view raw_member_name() noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    std::string_view p = __FUNCSIG__;
    auto end = p.rfind('}');
    if (end == std::string_view::npos) end = p.rfind('>');
    auto dot = p.rfind('.', end);
    auto arrow = p.rfind("->", end);
    auto pos = (arrow != std::string_view::npos && (dot == std::string_view::npos || arrow > dot))
                   ? arrow + 2
                   : dot + 1;
    return p.substr(pos, end - pos);
#elif defined(__clang__)
    std::string_view p = __PRETTY_FUNCTION__;
    auto end = p.rfind('}');
    if (end == std::string_view::npos) end = p.rfind(']');
    auto dot = p.rfind('.', end);
    return p.substr(dot + 1, end - dot - 1);
#else
    std::string_view p = __PRETTY_FUNCTION__;
    auto semi = p.find(';');
    auto end = p.rfind('}', semi);
    auto paren = p.rfind(')', end);
    if (paren != std::string_view::npos && paren > p.rfind('.', end)) end = paren;
    auto col = p.rfind("::", end);
    auto dot = p.rfind('.', end);
    auto pos = (col != std::string_view::npos && (dot == std::string_view::npos || col > dot))
                   ? col + 2
                   : dot + 1;
    return p.substr(pos, end - pos);
#endif
}

template <typename FieldT, auto Box>
consteval std::string_view effective_wire_name() noexcept {
    using Clean = std::remove_cvref_t<FieldT>;
    if constexpr (is_rename_v<Clean>) {
        return Clean::wire_name;
    } else {
        return raw_member_name<Box>();
    }
}

// Clean folded structured-binding tuple extractor supporting `0..32` fields
template <size_t N, typename T>
constexpr auto tie_fields(T&& o) noexcept {
    static_assert(N <= 32, "Flexser aggregate reflection supports up to 32 fields");
    if constexpr (N == 0) { (void)o; return std::tuple<>{}; }
#define FLEXSER_TIE_CASE(K, ...) else if constexpr (N == K) { auto&& [__VA_ARGS__] = o; return std::forward_as_tuple(__VA_ARGS__); }
    FLEXSER_TIE_CASE(1,  f0)
    FLEXSER_TIE_CASE(2,  f0,f1)
    FLEXSER_TIE_CASE(3,  f0,f1,f2)
    FLEXSER_TIE_CASE(4,  f0,f1,f2,f3)
    FLEXSER_TIE_CASE(5,  f0,f1,f2,f3,f4)
    FLEXSER_TIE_CASE(6,  f0,f1,f2,f3,f4,f5)
    FLEXSER_TIE_CASE(7,  f0,f1,f2,f3,f4,f5,f6)
    FLEXSER_TIE_CASE(8,  f0,f1,f2,f3,f4,f5,f6,f7)
    FLEXSER_TIE_CASE(9,  f0,f1,f2,f3,f4,f5,f6,f7,f8)
    FLEXSER_TIE_CASE(10, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9)
    FLEXSER_TIE_CASE(11, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10)
    FLEXSER_TIE_CASE(12, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11)
    FLEXSER_TIE_CASE(13, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12)
    FLEXSER_TIE_CASE(14, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13)
    FLEXSER_TIE_CASE(15, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14)
    FLEXSER_TIE_CASE(16, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15)
    FLEXSER_TIE_CASE(17, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16)
    FLEXSER_TIE_CASE(18, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17)
    FLEXSER_TIE_CASE(19, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18)
    FLEXSER_TIE_CASE(20, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19)
    FLEXSER_TIE_CASE(21, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20)
    FLEXSER_TIE_CASE(22, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21)
    FLEXSER_TIE_CASE(23, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22)
    FLEXSER_TIE_CASE(24, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23)
    FLEXSER_TIE_CASE(25, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24)
    FLEXSER_TIE_CASE(26, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25)
    FLEXSER_TIE_CASE(27, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26)
    FLEXSER_TIE_CASE(28, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26,f27)
    FLEXSER_TIE_CASE(29, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26,f27,f28)
    FLEXSER_TIE_CASE(30, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26,f27,f28,f29)
    FLEXSER_TIE_CASE(31, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26,f27,f28,f29,f30)
    FLEXSER_TIE_CASE(32, f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13,f14,f15,f16,f17,f18,f19,f20,f21,f22,f23,f24,f25,f26,f27,f28,f29,f30,f31)
#undef FLEXSER_TIE_CASE
}

template <typename T, size_t... Is>
consteval std::array<std::string_view, sizeof...(Is)> extract_names_seq(std::index_sequence<Is...>) {
    const auto& h = kExternalObj<T>.value;
    return { effective_wire_name<
        std::tuple_element_t<Is, decltype(tie_fields<sizeof...(Is)>(h))>,
        PtrBox{&std::get<Is>(tie_fields<sizeof...(Is)>(h))}>()... };
}

template <typename T>
consteval auto extract_field_names() {
    constexpr size_t N = detect_arity<T>();
    return extract_names_seq<T>(std::make_index_sequence<N>{});
}

[[nodiscard]] constexpr uint64_t pack_word_ce(std::string_view s, size_t off = 0) noexcept {
    uint64_t w = 0;
    for (size_t i = 0; i < 8u && (off + i) < s.size(); ++i) {
        w |= static_cast<uint64_t>(static_cast<uint8_t>(s[off + i])) << (i * 8u);
    }
    return w;
}

} // namespace detail

template <typename T>
concept ReflectableAggregate =
    std::is_aggregate_v<std::remove_cvref_t<T>> &&
    !std::is_array_v<std::remove_cvref_t<T>> &&
    !is_std_array_v<T> && !is_std_span_v<T> && !is_tuple_like_v<T> &&
    !is_semantic_wrapper_v<T> &&
    !is_attr_v<T> && !is_text_v<T> && !is_rename_v<T> &&
    !is_optional_v<T> && !is_vector_v<T> && !is_string_map_v<T> &&
    !SetContainerLike<std::remove_cvref_t<T>> &&
    !StringMultiMapLike<std::remove_cvref_t<T>>;

template <ReflectableAggregate T>
inline constexpr size_t field_count_v = detail::detect_arity<std::remove_cvref_t<T>>();

template <ReflectableAggregate T>
inline constexpr auto field_names_v = detail::extract_field_names<std::remove_cvref_t<T>>();

template <ReflectableAggregate T, typename Fn>
constexpr void for_each_field(T&& obj, Fn&& fn) {
    using Clean = std::remove_cvref_t<T>;
    constexpr size_t N = field_count_v<Clean>;
    constexpr auto& names = field_names_v<Clean>;
    auto tup = detail::tie_fields<N>(std::forward<T>(obj));
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        (fn(names[Is], std::get<Is>(tup), std::integral_constant<size_t, Is>{}), ...);
    }(std::make_index_sequence<N>{});
}

// ============================================================================
// Breakthrough 2: `CompileTimeKeyMap<T>` — `consteval` O(1) Perfect Key Map
// ============================================================================

struct QuotedKeyToken {
    uint64_t pattern = 0;
    uint64_t mask = 0;
    uint32_t key_len = 0;
};

[[nodiscard]] constexpr QuotedKeyToken make_quoted_key_token(std::string_view k) noexcept {
    QuotedKeyToken tok{};
    tok.key_len = static_cast<uint32_t>(k.size());
    if (k.size() <= 7u) {
        uint64_t w = detail::pack_word_ce(k, 0);
        w |= static_cast<uint64_t>(static_cast<uint8_t>('"')) << (k.size() * 8u);
        const size_t bytes = k.size() + 1u;
        tok.pattern = w;
        tok.mask = (bytes == 8u) ? ~uint64_t{0} : ((uint64_t{1} << (bytes * 8u)) - 1u);
    }
    return tok;
}

template <ReflectableAggregate T>
struct CompileTimeKeyMap {
    using Clean = std::remove_cvref_t<T>;
    static constexpr size_t kFields = field_count_v<Clean>;
    static constexpr auto kNames = field_names_v<Clean>;
    // Also map singularized sequence element names (e.g. `tool` -> `tools` field).
    using TupleT = decltype(detail::tie_fields<kFields>(detail::kExternalObj<Clean>.value));
    static constexpr auto kSingularNames = []() constexpr {
        std::array<std::string_view, kFields ? kFields : 1> s{};
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            ((s[Is] = is_vector_v<std::tuple_element_t<Is, TupleT>>
                          ? singularize_plural(kNames[Is])
                          : kNames[Is]), ...);
        }(std::make_index_sequence<kFields>{});
        return s;
    }();


    static constexpr size_t kMaxEntries = kFields * 2u;
    static constexpr size_t kTableCap = std::bit_ceil(std::max<size_t>(8u, kMaxEntries * 4u));
    static constexpr uint32_t kTableShift = 64u - static_cast<uint32_t>(std::countr_zero(kTableCap));

    struct Slot {
        uint8_t field_plus_1 = 0; // 0 = empty, `1..kFields` = `idx + 1`
        uint8_t len = 0;
        uint64_t first8 = 0;
        uint64_t last8 = 0;
        std::string_view full{};

        [[nodiscard]] constexpr bool matches(size_t size, uint64_t first, uint64_t last) const noexcept {
            return field_plus_1 != 0 && len == size && first8 == first && last8 == last;
        }
    };

    struct Table {
        uint64_t seed = 1ULL;
        bool perfect = true;
        std::array<Slot, kTableCap> slots{};
        std::array<QuotedKeyToken, kFields ? kFields : 1> quoted_tokens{};
    };

    static constexpr uint64_t hash_ce(std::string_view s, uint64_t seed) noexcept {
        const uint64_t w0 = detail::pack_word_ce(s, 0);
        const uint64_t wl = s.size() > 8u ? detail::pack_word_ce(s, s.size() - 8u) : 0ULL;
        return ((w0 ^ (wl * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint64_t>(s.size())) * seed) >> kTableShift;
    }

    static constexpr Table build() {
        Table bt{};
        for (size_t i = 0; i < kFields; ++i) {
            bt.quoted_tokens[i] = make_quoted_key_token(kNames[i]);
        }
        if constexpr (kFields == 0) return bt;

        uint64_t state = 0x9E3779B97F4A7C15ULL;
        for (size_t attempt = 0; attempt < 32768; ++attempt) {
            state += 0x9E3779B97F4A7C15ULL;
            uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            const uint64_t seed = (z ^ (z >> 31)) | 1ULL;

            std::array<Slot, kTableCap> cand{};
            bool ok = true;
            auto insert_key = [&](std::string_view nm, size_t fidx) constexpr -> bool {
                if (nm.empty() || nm.size() > 255u) return false;
                const size_t h = static_cast<size_t>(hash_ce(nm, seed));
                if (cand[h].field_plus_1 != 0) {
                    return cand[h].field_plus_1 == static_cast<uint8_t>(fidx + 1) && cand[h].full == nm;
                }
                cand[h] = Slot{
                    static_cast<uint8_t>(fidx + 1),
                    static_cast<uint8_t>(nm.size()),
                    detail::pack_word_ce(nm, 0),
                    nm.size() > 8u ? detail::pack_word_ce(nm, nm.size() - 8u) : 0ULL,
                    nm
                };
                return true;
            };

            for (size_t i = 0; i < kFields; ++i) {
                if (!insert_key(kNames[i], i)) { ok = false; break; }
            }
            if (ok) {
                for (size_t i = 0; i < kFields; ++i) {
                    if (kSingularNames[i] != kNames[i]) {
                        // Only insert singular alias if it doesn't collide with an explicit field name
                        bool clashes_explicit = false;
                        for (size_t j = 0; j < kFields; ++j) {
                            if (kNames[j] == kSingularNames[i]) { clashes_explicit = true; break; }
                        }
                        if (!clashes_explicit && !insert_key(kSingularNames[i], i)) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            if (ok) {
                bt.seed = seed;
                bt.perfect = true;
                bt.slots = cand;
                return bt;
            }
        }
        bt.perfect = false;
        return bt;
    }

    static constexpr Table kTable = build();

    // Safe O(1) lookup on arbitrary `std::string_view` (does NOT require 8B tail padding!)
    [[nodiscard]] FLEXSER_AINLINE static int lookup(std::string_view key, bool allow_singular = false) noexcept {
        if constexpr (kFields == 0) {
            (void)key; (void)allow_singular;
            return -1;
        } else {
            const size_t len = key.size();
            if constexpr (kTable.perfect) {
                const uint64_t w0 = flexser::detail::pack_first8(key.data(), len);
                const uint64_t wl = len > 8u ? flexser::detail::load_u64_le(key.data() + len - 8u) : 0ULL;
                const size_t h = static_cast<size_t>(
                    ((w0 ^ (wl * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint64_t>(len)) * kTable.seed) >> kTableShift);
                const Slot& s = kTable.slots[h];
                if (!s.matches(len, w0, wl)) [[unlikely]] return -1;
                if (len > 16u && std::memcmp(key.data() + 8u, s.full.data() + 8u, len - 16u) != 0) [[unlikely]] {
                    return -1;
                }
                const int idx = static_cast<int>(s.field_plus_1) - 1;
                if (!allow_singular && !flexser::detail::fast_eq(key, kNames[static_cast<size_t>(idx)])) {
                    return -1;
                }
                return idx;
            } else {
                for (size_t i = 0; i < kFields; ++i) {
                    if (flexser::detail::fast_eq(key, kNames[i]) ||
                        (allow_singular && flexser::detail::fast_eq(key, kSingularNames[i]))) {
                        return static_cast<int>(i);
                    }
                }
                return -1;
            }
        }
    }

    // Ultra-fast padded lookup when `p + 8 <= buf_end` is guaranteed.
    [[nodiscard]] FLEXSER_AINLINE static int lookup_padded(const char* p, size_t len) noexcept {
        if constexpr (kFields == 0) {
            (void)p; (void)len;
            return -1;
        } else if constexpr (kTable.perfect && std::endian::native == std::endian::little) {
            const uint64_t raw = flexser::detail::load_u64_le(p);
            const uint64_t mask = (len >= 8u) ? ~uint64_t{0} : ((uint64_t{1} << (len * 8u)) - 1u);
            const uint64_t w0 = raw & mask;
            const uint64_t wl = len > 8u ? flexser::detail::load_u64_le(p + len - 8u) : 0ULL;
            const size_t h = static_cast<size_t>(
                ((w0 ^ (wl * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint64_t>(len)) * kTable.seed) >> kTableShift);
            const Slot& s = kTable.slots[h];
            if (!s.matches(len, w0, wl)) [[unlikely]] return -1;
            if (len > 16u && std::memcmp(p + 8u, s.full.data() + 8u, len - 16u) != 0) [[unlikely]] return -1;
            const int idx = static_cast<int>(s.field_plus_1) - 1;
            if (s.full.size() != kNames[static_cast<size_t>(idx)].size()) [[unlikely]] return -1;
            return idx;
        } else {
            return lookup(std::string_view(p, len), false);
        }
    }
};

template <ReflectableAggregate T, typename Fn>
FLEXSER_AINLINE auto dispatch_field(T& obj, int field_idx, Fn&& fn) {
    using Clean = std::remove_cvref_t<T>;
    constexpr size_t N = field_count_v<Clean>;
    auto tup = detail::tie_fields<N>(obj);
    using RetT = decltype(fn(std::get<0>(tup), std::integral_constant<size_t, 0>{}));
    RetT res{};
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        (void)((field_idx == static_cast<int>(Is)
              ? (res = fn(std::get<Is>(tup), std::integral_constant<size_t, Is>{}), true)
              : false) || ...);
    }(std::make_index_sequence<N>{});
    return res;
}

} // namespace reflect
} // namespace flexser

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
