// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#include "../core/simd_hwy_internal.hpp"
#include <velori/formats/json.hpp>

#include <bit>
#include <cstring>

namespace velori::json {
namespace detail {

namespace {

[[nodiscard]] VELORI_AINLINE uint32_t* unpack_bits_4way(
    uint32_t* __restrict out, uint64_t bits, uint32_t base_idx) noexcept {
    if (bits == 0) return out;
    uint32_t* const next_out = out + static_cast<uint32_t>(std::popcount(bits));
    while (bits != 0) {
        out[0] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[1] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[2] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[3] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out += 4;
    }
    return next_out;
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint32_t* store_json_offsets(
    uint32_t* __restrict out, uint64_t bits, uint32_t base) noexcept {
#if HWY_ARCH_X86 && HWY_TARGET <= HWY_AVX3_DL
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 64> d8;
    const hn::FixedTag<uint32_t, 16> d32;
    const auto count = std::popcount(bits);
    const auto offsets = hn::Compress(hn::Iota(d8, 0),
        hn::LoadMaskBits(d8, reinterpret_cast<const uint8_t*>(&bits)));
    const auto starts = hn::Set(d32, base);
    hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<0>(offsets))), d32, out);
    hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<1>(offsets))), d32, out + 16);
    if (count > 32) {
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<2>(offsets))), d32, out + 32);
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<3>(offsets))), d32, out + 48);
    }
    return out + count;
#else
    return unpack_bits_4way(out, bits, base);
#endif
}

[[nodiscard]] HWY_ATTR Stage1Result extract_json_tokens_hwy(
    const char* buf, size_t len, uint32_t* __restrict out_start) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    uint32_t* __restrict out = out_start;
    uint64_t prev_in_q = 0, prev_esc = 0, prev_scalar = 0, any_bs = 0, ctrl_in_q = 0;
    bool has_non_ascii = false;
    size_t idx = 0;

#if HWY_TARGET != HWY_SCALAR
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_dq   = hn::Set(d, uint8_t('"'));
    const auto v_bs   = hn::Set(d, uint8_t('\\'));
    const auto v_sp   = hn::Set(d, uint8_t(' '));
    const auto v_ctrl = hn::Set(d, 0x20u);
    const auto v_80   = hn::Set(d, 0x80u);
    const auto v_0f   = hn::Set(d, 0x0Fu);
    const auto v_zero = hn::Zero(d);
    const auto lut_lo = hn::Dup128VecFromValues(d, 16,0,0,0,0,0,0,0,0,32, 33,2,4,40, 0,0);
    const auto lut_hi = hn::Dup128VecFromValues(d, 32,0,20,1,0,10,0,10, 0,0,0,0,0,0,0,0);
    auto v_any_bytes = v_zero;

    auto classify_64 = [&](const uint8_t* ptr, uint64_t valid_mask) __attribute__((always_inline)) -> uint64_t {
        uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
        if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16) {
            const auto v0 = hn::LoadU(d, ptr + 0);
            const auto v1 = hn::LoadU(d, ptr + 16);
            const auto v2 = hn::LoadU(d, ptr + 32);
            const auto v3 = hn::LoadU(d, ptr + 48);
            v_any_bytes = hn::Or(v_any_bytes, hn::Or(hn::Or(v0, v1), hn::Or(v2, v3)));

            dq = simd::mask_bits_4x16(d, hn::Eq(v0, v_dq), hn::Eq(v1, v_dq), hn::Eq(v2, v_dq), hn::Eq(v3, v_dq));

            const auto m_bs0 = hn::Eq(v0, v_bs), m_bs1 = hn::Eq(v1, v_bs);
            const auto m_bs2 = hn::Eq(v2, v_bs), m_bs3 = hn::Eq(v3, v_bs);
            if (!hn::AllFalse(d, hn::Or(hn::Or(m_bs0, m_bs1), hn::Or(m_bs2, m_bs3)))) [[unlikely]] {
                bs = simd::mask_bits_4x16(d, m_bs0, m_bs1, m_bs2, m_bs3);
            }

            const auto c0 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v0, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v0)));
            const auto c1 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v1, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v1)));
            const auto c2 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v2, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v2)));
            const auto c3 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v3, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v3)));

            st = simd::mask_bits_4x16(
                d, hn::Ne(hn::And(c0, v_0f), v_zero), hn::Ne(hn::And(c1, v_0f), v_zero),
                hn::Ne(hn::And(c2, v_0f), v_zero), hn::Ne(hn::And(c3, v_0f), v_zero));

            const auto lt0 = hn::Lt(v0, v_ctrl), lt1 = hn::Lt(v1, v_ctrl);
            const auto lt2 = hn::Lt(v2, v_ctrl), lt3 = hn::Lt(v3, v_ctrl);
            if (hn::AllFalse(d, hn::Or(hn::Or(lt0, lt1), hn::Or(lt2, lt3)))) [[likely]] {
                const auto sp0 = hn::Eq(v0, v_sp), sp1 = hn::Eq(v1, v_sp);
                const auto sp2 = hn::Eq(v2, v_sp), sp3 = hn::Eq(v3, v_sp);
                if (!hn::AllFalse(d, hn::Or(hn::Or(sp0, sp1), hn::Or(sp2, sp3)))) {
                    ws = simd::mask_bits_4x16(d, sp0, sp1, sp2, sp3);
                }
            } else {
                ws = simd::mask_bits_4x16(d, hn::Gt(c0, v_0f), hn::Gt(c1, v_0f), hn::Gt(c2, v_0f), hn::Gt(c3, v_0f));
                if ((dq | prev_in_q) != 0) {
                    ctrl = simd::mask_bits_4x16(d, lt0, lt1, lt2, lt3);
                }
            }
        } else {
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, ptr + off);
                v_any_bytes = hn::Or(v_any_bytes, v);
                dq |= simd::mask_bits_u64(d, hn::Eq(v, v_dq)) << off;
                const auto m_bs = hn::Eq(v, v_bs);
                if (!hn::AllFalse(d, m_bs)) [[unlikely]] bs |= simd::mask_bits_u64(d, m_bs) << off;
                const auto c = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v, v_0f)),
                                       hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v)));
                st |= simd::mask_bits_u64(d, hn::Ne(hn::And(c, v_0f), v_zero)) << off;
                ws |= simd::mask_bits_u64(d, hn::Gt(c, v_0f)) << off;
                const auto m_lt = hn::Lt(v, v_ctrl);
                if (!hn::AllFalse(d, m_lt)) ctrl |= simd::mask_bits_u64(d, m_lt) << off;
            }
        }
        dq &= valid_mask;
        bs &= valid_mask;
        st &= valid_mask;
        ctrl &= valid_mask;
        any_bs |= bs;
        const uint64_t udq = simd::unescaped_mask64(dq, bs, prev_esc);
        const uint64_t inq = simd::prefix_xor_64(udq, prev_in_q);
        ctrl_in_q |= (ctrl & (inq & ~udq));
        const uint64_t scalar = valid_mask & ~(st | ws | inq | udq);
        const uint64_t starts = scalar & ~((scalar << 1) | prev_scalar);
        prev_scalar = scalar >> 63;
        return udq | (st & ~inq) | starts;
    };

    for (; idx + 64u <= len; idx += 64u) {
        const uint64_t bits = classify_64(reinterpret_cast<const uint8_t*>(buf + idx), ~uint64_t{0});
        out = store_json_offsets(out, bits, static_cast<uint32_t>(idx));
    }
    if (idx < len) {
        alignas(64) uint8_t tail[64]{};
        const size_t rem = len - idx;
        std::memcpy(tail, buf + idx, rem);
        const uint64_t valid = (uint64_t{1} << rem) - 1u;
        uint64_t bits = classify_64(tail, valid);
        while (bits != 0) {
            *out++ = static_cast<uint32_t>(idx) + static_cast<uint32_t>(std::countr_zero(bits));
            bits &= bits - 1ULL;
        }
    }
    has_non_ascii = !hn::AllTrue(d, hn::Lt(v_any_bytes, v_80));
#else
    for (; idx < len; idx += 64u) {
        const size_t rem = (len - idx < 64u) ? (len - idx) : 64u;
        const uint64_t valid_mask = (rem == 64u) ? ~uint64_t{0} : ((uint64_t{1} << rem) - 1u);
        uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
        for (size_t i = 0; i < rem; ++i) {
            const auto b = static_cast<uint8_t>(buf[idx + i]);
            const uint64_t bit = uint64_t{1} << i;
            if (b == '"') dq |= bit;
            else if (b == '\\') bs |= bit;
            else if (b == '{' || b == '}' || b == '[' || b == ']' || b == ':' || b == ',') st |= bit;
            if (is_json_whitespace(static_cast<char>(b))) ws |= bit;
            if (b < 0x20u) ctrl |= bit;
            if (b >= 0x80u) has_non_ascii = true;
        }
        any_bs |= bs;
        const uint64_t udq = simd::unescaped_mask64(dq, bs, prev_esc);
        const uint64_t inq = simd::prefix_xor_64_swar(udq, prev_in_q);
        ctrl_in_q |= (ctrl & (inq & ~udq));
        const uint64_t scalar = valid_mask & ~(st | ws | inq | udq);
        const uint64_t starts = scalar & ~((scalar << 1) | prev_scalar);
        prev_scalar = scalar >> 63;
        uint64_t bits = udq | (st & ~inq) | starts;
        while (bits != 0) {
            *out++ = static_cast<uint32_t>(idx) + static_cast<uint32_t>(std::countr_zero(bits));
            bits &= bits - 1ULL;
        }
    }
#endif
    out[0] = out[1] = static_cast<uint32_t>(len);
    return Stage1Result{
        static_cast<size_t>(out - out_start),
        any_bs != 0,
        prev_in_q != 0,
        ctrl_in_q != 0,
        has_non_ascii
    };
}

HWY_AFTER_NAMESPACE();

class JsonTapeWriter {
public:
    JsonTapeWriter(Document& doc, const JsonCursor& cursor, Error& err)
        : tape_(doc, Format::Json, cursor.source().input.data(), cursor.source().input.size(),
                (cursor.remaining() / 2u) + 8u),
          out_(tape_.reserve_raw_batch((cursor.remaining() / 2u) + 8u)),
          base_(tape_.nodes().data()),
          source_(cursor.source()),
          err_(err) {}

    using Container = uint32_t;
    struct Span { uint32_t offset = 0, size = 0; bool in_arena = false; };
    using Key = Span;

    [[nodiscard]] VELORI_AINLINE bool key(JsonString member, Key& key) { return resolve(member, key); }

    [[nodiscard]] VELORI_AINLINE Container open(NodeKind kind, const Key& key, Container parent) {
        const auto idx = static_cast<uint32_t>(out_ - base_);
        uint32_t k_pack = key.size;
        if (k_pack > TapeNode::kMaxFastKey) [[unlikely]] {
            k_pack = TapeNode::kKeySentinel;
            tape_.overflows().push_back(OverflowSpan{idx, key.size, 0u});
        }
        *out_++ = TapeNode::make_container(kind, parent, key.offset, k_pack, idx + 1u, key.in_arena);
        return idx;
    }

    VELORI_AINLINE void close(Container child) noexcept {
        base_[child].val_or_end = static_cast<uint32_t>(out_ - base_);
    }

    VELORI_AINLINE void finish() noexcept {
        tape_.commit_raw_batch(out_);
        tape_.finish();
    }

    [[nodiscard]] VELORI_AINLINE bool string(JsonString token, const Key& key, Container parent) {
        Span value;
        if (!resolve(token, value)) return false;
        emit_raw_leaf(NodeKind::String, parent, key, value.offset, value.size, value.in_arena, false);
        return true;
    }

    VELORI_AINLINE void scalar(NodeKind kind, uint32_t offset, std::string_view raw, const Key& key, Container parent) {
        emit_raw_leaf(kind, parent, key, offset, static_cast<uint32_t>(raw.size()), false,
                      kind == NodeKind::Bool && raw.front() == 't');
    }

private:
    VELORI_AINLINE void emit_raw_leaf(
        NodeKind kind, uint32_t parent, const Span& k,
        uint32_t voff, uint32_t vlen, bool v_arena, bool bval) {
        const auto idx = static_cast<uint32_t>(out_ - base_);
        uint32_t k_pack = k.size;
        uint32_t v_pack = vlen;
        if (k_pack > TapeNode::kMaxFastKey || v_pack > TapeNode::kMaxFastVal) [[unlikely]] {
            if (k_pack > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
            if (v_pack > TapeNode::kMaxFastVal) v_pack = TapeNode::kValSentinel;
            tape_.overflows().push_back(OverflowSpan{idx, k.size, vlen});
        }
        *out_++ = TapeNode::make_fast_leaf(kind, parent, k.offset, k_pack, voff, v_pack, bval, k.in_arena, v_arena);
    }

    [[nodiscard]] VELORI_AINLINE bool resolve(JsonString token, Span& span) {
        const auto size = token.close - token.open - 1u;
        if (!source_.has_backslash) [[likely]] {
            span = {token.open + 1u, size, false};
            return true;
        }
        const char* raw_p = source_.input.data() + token.open + 1u;
        const auto* first = static_cast<const char*>(std::memchr(raw_p, '\\', size));
        if (!first) [[likely]] {
            span = {token.open + 1u, size, false};
            return true;
        }
        auto& arena = tape_.arena();
        char* dest = arena.alloc_raw(size + 4u, span.offset);
        size_t written = 0;
        if (!escape::detail::unescape_backslash_from(raw_p, size, first, dest, written, true)) [[unlikely]] {
            err_ = Error{ErrorCode::InvalidEscape, token.open, "invalid JSON string escape"};
            return false;
        }
        arena.commit_used(span.offset, written);
        span.size = static_cast<uint32_t>(written);
        span.in_arena = true;
        return true;
    }

    TapeBuilder tape_;
    TapeNode* __restrict out_ = nullptr;
    TapeNode* const base_ = nullptr;
    const JsonSource source_;
    Error& err_;
};

} // namespace

Stage1Result extract_json_tokens(
    const char* buf, size_t len, uint32_t* __restrict out_start) noexcept {
    return extract_json_tokens_hwy(buf, len, out_start);
}

JsonScratch& tls_json_scratch() noexcept {
    thread_local JsonScratch sc;
    return sc;
}

Result<void> build_json_dom(
    Document& doc, std::string_view input, ParseOptions opts, JsonScratch& scratch) {
    return read_json_input(input, opts, scratch, [&](JsonCursor& cur, Error& err) {
        JsonTapeWriter writer(doc, cur, err);
        if (!walk_json_value(cur, writer, err)) return false;
        if (cur.empty()) writer.finish();
        return true;
    });
}

Result<void> parse_tls_into(Document& doc, std::string_view input, ParseOptions opts) {
    return with_json_scratch([&](JsonScratch& scratch) { return build_json_dom(doc, input, opts, scratch); });
}

void write_dom_node_json(velori::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) { sink.put_raw("null", 4); return; }
    switch (n.kind()) {
        case NodeKind::Bool:   sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<int64_t>()) sink.put_i64(*value);
            else if (const auto value = n.try_as<uint64_t>()) sink.put_u64(*value);
            else sink.put_sv("null");
            break;
        case NodeKind::Float:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<double>()) sink.put_f64<num::FloatStyle::Shortest>(*value);
            else sink.put_sv("null");
            break;
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime:
        case NodeKind::String:
        case NodeKind::Text:
        case NodeKind::CData:  sink.put_double_quoted(n.text()); break;
        case NodeKind::Array: {
            sink.put_char('[');
            bool first = true;
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (!first) sink.put_char(',');
                first = false;
                write_dom_node_json(sink, c);
            }
            sink.put_char(']');
            break;
        }
        case NodeKind::Object:
        case NodeKind::Element: {
            sink.put_char('{');
            bool first = true;
            if (n.has_attrs()) {
                for (Attribute a : n.attributes()) {
                    if (!first) sink.put_char(',');
                    first = false;
                    sink.put_double_quoted(a.name());
                    sink.put_char(':');
                    sink.put_double_quoted(a.value());
                }
            }
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (n.is_element() && c.name().empty()) continue;
                if (!first) sink.put_char(',');
                first = false;
                sink.put_double_quoted(c.name());
                sink.put_char(':');
                write_dom_node_json(sink, c);
            }
            sink.put_char('}');
            break;
        }
        default:
            sink.put_raw("null", 4);
            break;
    }
}

} // namespace detail

Result<void> validate(std::string_view input, ParseOptions opts) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, detail::skip_json_value);
    });
}

void write_escaped_json_string(std::string& out, std::string_view s) {
    velori::detail::ByteSink sink(s.size() + 16u);
    sink.put_double_quoted(s);
    out.append(sink.view());
}

std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    detail::write_dom_node_json(sink, doc.root());
    return sink.to_string();
}

} // namespace velori::json
