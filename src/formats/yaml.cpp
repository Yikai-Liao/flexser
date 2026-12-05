// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/yaml.hpp>
#include "yaml_parser_impl.hpp"

namespace flexser::yaml {
namespace detail {

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    if (raw_input.starts_with("\xFF\xFE") || raw_input.starts_with("\xFE\xFF")) {
        return Error{ErrorCode::InvalidUtf8, 0, "UTF-16 BOM unsupported in YAML stream"};
    }

    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);

    {
        YamlFastTapeEngine::KeyScratch ks{std::move(dedup)};
        TapeBuilder tape(doc, Format::Yaml, sv.data(), sv.size(), (sv.size() / 2u) + 8u);
        bool saw_non_ascii = false;
        Error fast_err{};
        const auto st = YamlFastTapeEngine(sv, tape, ks, saw_non_ascii, fast_err).run();
        ks.trim_if_huge();
        dedup = std::move(ks.table);
        if (st == FastStatus::Ok) [[likely]] {
            if (validate_utf8 && saw_non_ascii) [[unlikely]] {
                size_t bad = 0;
                if (!utf8::validate(sv, &bad)) {
                    return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
                }
            }
            return {};
        }
        if (st == FastStatus::HardError) {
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
    return YamlGraphEngine(sv, full_tape).parse_into_tape(bom);
}

} // namespace detail

Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8) {
    thread_local core::FastKeyDedupTable tls_dedup;
    return detail::parse_into_scratch(doc, raw_input, validate_utf8, tls_dedup);
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_yaml(sink, doc.root(), 0u);
    return sink.to_string();
}

} // namespace flexser::yaml
