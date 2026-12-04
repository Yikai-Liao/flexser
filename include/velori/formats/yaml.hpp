// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml.hpp — Native Zero-Dependency YAML 1.2.2 Parser & `ByteSink` Writer
// ----------------------------------------------------------------------------
// Drives both `yaml::parse` (`Document`) and zero-malloc `from_yaml<T>` (reusing
// a thread-local `Document` scratch + unified `serde::detail::decode_node`).
// ============================================================================

#include "../core/document.hpp"
#include "../core/serde.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"
#include "yaml_parser.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::yaml {

[[nodiscard]] inline Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, detail::YamlFastTapeEngine::KeyScratch& ks) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    if (raw_input.starts_with("\xFF\xFE") || raw_input.starts_with("\xFE\xFF")) {
        return Error{ErrorCode::InvalidUtf8, 0, "UTF-16 BOM unsupported in YAML stream"};
    }

    std::string_view sv = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(sv);

    {
        TapeBuilder tape(doc, Format::Yaml, sv.data(), sv.size(), (sv.size() / 2u) + 8u);
        bool saw_non_ascii = false;
        Error fast_err{};
        const auto st = detail::YamlFastTapeEngine(sv, tape, ks, saw_non_ascii, fast_err).run();
        ks.trim_if_huge();
        if (st == detail::FastStatus::Ok) [[likely]] {
            if (validate_utf8 && saw_non_ascii) [[unlikely]] {
                size_t bad = 0;
                if (!utf8::validate(sv, &bad)) {
                    return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
                }
            }
            return {};
        }
        if (st == detail::FastStatus::HardError) {
            fast_err.offset += bom;
            return fast_err;
        }
    }

    if (validate_utf8) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
        }
    }
    TapeBuilder full_tape(doc, Format::Yaml, sv.data(), sv.size(), (sv.size() / 24u) + 32u);
    return detail::YamlGraphEngine(sv, full_tape).parse_into_tape(bom);
}

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    return parse_into_scratch(doc, raw_input, validate_utf8, detail::YamlFastTapeEngine::tls_scratch());
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    thread_local Document tls_doc;
    auto r = parse_into(tls_doc, raw_input, validate_utf8);
    if (!r) {
        tls_doc.trim_scratch_if_huge();
        return r;
    }
    std::string_view sv = raw_input;
    (void)velori::detail::strip_utf8_bom(sv);
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : sv};
    auto res = serde::detail::decode_node(tls_doc.root(), out, life);
    tls_doc.trim_scratch_if_huge();
    return res;
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, bool validate_utf8 = true, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<T>(raw_input, out, validate_utf8, forbid_views);
    if (!r) return r.error();
    return out;
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return parse_into_scratch(doc, input, validate_utf8, ks_);
    }
private:
    detail::YamlFastTapeEngine::KeyScratch ks_;
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, bool validate_utf8 = true) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    velori::detail::cfg::write_dom_yaml(sink, doc.root(), 0u);
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_yaml_value(sink, val, 0u);
    return sink.to_string();
}

} // namespace velori::yaml
