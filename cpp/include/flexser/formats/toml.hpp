// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include <flexser/core/block_engine.hpp>
#include <flexser/core/facade.hpp>
#include <flexser/core/line_engine.hpp>
#include <flexser/core/shape_cache.hpp>
#include <flexser/core/staging.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::toml {

namespace detail {

[[nodiscard]] Result<void> validate_toml(std::string_view raw_input, bool validate_utf8);
[[nodiscard]] Result<void> parse_toml_staging(
    std::string_view sv, size_t bom, bool validate_utf8, core::CoreStagingTree& tree);
[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);
[[nodiscard]] bool check_toml_utf8(std::string_view sv, size_t bom, Error& err) noexcept;
void write_dom_toml_doc(flexser::detail::ByteSink& sink, const Document& doc);

template <typename T>
void encode_toml_doc(flexser::detail::ByteSink& sink, const T& val) {
    flexser::detail::cfg::encode_hierarchical_table<true>(sink, val);
}

template <typename T>
[[nodiscard]] bool try_drain_toml_direct(
    std::string_view sv, size_t bom, bool forbid_views, bool validate_utf8,
    T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        const auto win = dsl::SafeInputWindow<core::SAFE_SHAPE_READ_MARGIN>::from_stripped(sv, bom);
        const char* const base = win.base;
        const char* const end = win.end;
        const char* const safe_end = win.safe_end;
        const char* p = base;
        while (p < end && *p == '\n') ++p;
        if (p >= end) return false;

        bool saw_non_ascii = false;
        bool deopt = false;
        dialect::DirectSink<T> sink(out, forbid_views);

        if (*p != '[') {
            bool matched = false;
            const bool ok = sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error&) {
                matched = core::try_decode_flat_struct_scope(
                    p, safe_end, saw_non_ascii, "", " = ", "\n", root_obj,
                    [&](const char*& q, const char* lim) noexcept {
                        while (q < lim && *q == '\n') ++q;
                        return q == lim;
                    }, end);
                return matched;
            }, err);
            if (!ok || !matched || p != end) return false;
            if (validate_utf8 && saw_non_ascii && !check_toml_utf8(sv, bom, err)) { hard_err = true; return false; }
            return true;
        }

        const bool ok = sink.template enter_object<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& root_obj, Error& re) -> bool {
            while (p < end) {
                while (p < end && *p == '\n') ++p;
                if (p >= end) break;
                if (p + 3 >= end || *p != '[') { deopt = true; return false; }
                const size_t hdr_off = bom + static_cast<size_t>(p - base);

                if (p[1] == '[') {
                    const char* const s0 = p + 2u;
                    const char* q = s0;
                    while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                    const auto slen = static_cast<size_t>(q - s0);
                    if (slen == 0u || slen > 22u || q + 2 >= end || q[0] != ']' || q[1] != ']' || q[2] != '\n') {
                        deopt = true; return false;
                    }
                    const std::string_view name(s0, slen);
                    p = q + 3u;
                    char aot_hdr[32];
                    aot_hdr[0] = '['; aot_hdr[1] = '[';
                    std::memcpy(aot_hdr + 2u, s0, slen);
                    aot_hdr[2u + slen] = ']'; aot_hdr[3u + slen] = ']'; aot_hdr[4u + slen] = '\n';
                    const size_t aot_hlen = slen + 5u;

                    bool sec_done = false;
                    const dialect::StringToken ktok{name, dialect::StringOrigin::InputBorrowed, hdr_off + 2u};
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_array<false>(0u, hdr_off, [&](auto& arr, Error&) {
                            sec_done = core::try_drain_shaped_struct_seq(
                                p, safe_end, saw_non_ascii, "", " = ", "\n", arr,
                                [&](const char*& rq, const char* lim) noexcept -> core::ShapedSeqStep {
                                    if (rq < lim && *rq != '\n') return core::ShapedSeqStep::Stop;
                                    while (rq < lim && *rq == '\n') ++rq;
                                    if (rq == lim) return core::ShapedSeqStep::FinishedContainer;
                                    if (static_cast<size_t>(lim - rq) >= aot_hlen &&
                                        std::memcmp(rq, aot_hdr, aot_hlen) == 0) [[likely]] {
                                        rq += aot_hlen;
                                        return core::ShapedSeqStep::Continue;
                                    }
                                    return (*rq == '[') ? core::ShapedSeqStep::FinishedContainer : core::ShapedSeqStep::Stop;
                                }, end);
                            return sec_done;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !sec_done) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                    continue;
                }

                const char* const s0_start = p + 1u;
                const char* q = s0_start;
                while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                const auto s0_len = static_cast<size_t>(q - s0_start);
                if (s0_len == 0u || s0_len > 24u || q >= end) { deopt = true; return false; }
                const std::string_view s0(s0_start, s0_len);
                const dialect::StringToken ktok{s0, dialect::StringOrigin::InputBorrowed, hdr_off + 1u};

                if (*q == '.') {
                    const char* const s1 = ++q;
                    while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                    if (q == s1 || q + 1 >= end || q[0] != ']' || q[1] != '\n') { deopt = true; return false; }
                    bool map_ok = false;
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) -> bool {
                        using SubTarget = std::remove_cvref_t<typename std::remove_cvref_t<decltype(sub_sink)>::target_type>;
                        if constexpr (!std::is_void_v<SubTarget> && reflect::StringMapLike<SubTarget>) {
                            char pbuf[32];
                            pbuf[0] = '[';
                            std::memcpy(pbuf + 1u, s0.data(), s0_len);
                            pbuf[1u + s0_len] = '.';
                            const char* const before_map = p;
                            const bool r = sub_sink.template enter_object<false>(0u, hdr_off, [&](auto& map_scope, Error& me) {
                                return core::try_drain_keyed_struct_map(
                                    p, safe_end, end, saw_non_ascii, std::string_view(pbuf, s0_len + 2u), " = ", bom, base, map_scope, me);
                            }, se);
                            map_ok = r && (p > before_map);
                            return r;
                        }
                        deopt = true;
                        return false;
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !map_ok) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                } else if (q + 1 < end && q[0] == ']' && q[1] == '\n') {
                    p = q + 2u;
                    bool sec_ok = false;
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_object<false>(0u, hdr_off, [&](auto& sub_obj, Error&) {
                            sec_ok = core::try_decode_flat_struct_scope(
                                p, safe_end, saw_non_ascii, "", " = ", "\n", sub_obj,
                                [&](const char*& rq, const char* lim) noexcept {
                                    if (rq < lim && *rq != '\n') return false;
                                    while (rq < lim && *rq == '\n') ++rq;
                                    return rq == lim || *rq == '[';
                                }, end);
                            return sec_ok;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !sec_ok) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                } else {
                    deopt = true;
                    return false;
                }
            }
            return p == end;
        }, err);

        if (!ok) {
            if (!deopt && err.code != ErrorCode::Ok) hard_err = true;
            return false;
        }
        if (validate_utf8 && saw_non_ascii && !check_toml_utf8(sv, bom, err)) { hard_err = true; return false; }
        return true;
    }
    return false;
}

} // namespace detail

struct TomlDialect {
    static constexpr Format kFormat = Format::Toml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return detail::validate_toml(raw_input, validate_utf8);
    }

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return detail::parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
    }

    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        Error err{};
        if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
        std::string_view sv = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        bool hard_err = false;
        if (detail::try_drain_toml_direct(sv, bom, forbid_views, validate_utf8, out, hard_err, err)) return {};
        if (hard_err) return err;
        StringArena arena{};
        auto& scratch = core::CoreStagingTree::tls_scratch();
        core::CoreStagingTree tree(sv, arena, scratch, NodeKind::Object, 2u);
        auto res = detail::parse_toml_staging(sv, bom, validate_utf8, tree);
        if (res) res = core::decode_staging_tree(tree, out, bom, forbid_views);
        scratch.trim_if_huge();
        return res;
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(TomlDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(detail::write_dom_toml_doc, detail::encode_toml_doc)

} // namespace flexser::toml
