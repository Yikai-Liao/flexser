// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/block_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace flexser::simd {

HWY_BEFORE_NAMESPACE();

namespace {

[[nodiscard]] constexpr bool is_forbidden_block_ctrl(uint8_t b) noexcept {
    return (b < 0x20u && b != '\t' && b != '\n' && b != '\r') || b == 0x7Fu;
}

} // namespace

HWY_ATTR size_t find_forbidden_block_ctrl(const char* buf, size_t len) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_20 = hn::Set(d, 0x20u);
    const auto v_09 = hn::Set(d, uint8_t('\t'));
    const auto v_0a = hn::Set(d, uint8_t('\n'));
    const auto v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_7f = hn::Set(d, 0x7Fu);
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        const auto ws = hn::Or(hn::Eq(v, v_0a), hn::Or(hn::Eq(v, v_09), hn::Eq(v, v_0d)));
        const auto bad = hn::Or(hn::Eq(v, v_7f), hn::AndNot(ws, hn::Lt(v, v_20)));
        if (!hn::AllFalse(d, bad)) [[unlikely]] {
            return i + hn::FindKnownFirstTrue(d, bad);
        }
        i += N;
    }
#endif
    for (; i < len; ++i) {
        if (is_forbidden_block_ctrl(static_cast<uint8_t>(buf[i]))) [[unlikely]] return i;
    }
    return len;
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::simd

namespace flexser::core {

namespace {
[[nodiscard]] const OverflowSpan* find_ov(const PodBuffer<OverflowSpan>& ovs, uint32_t idx) noexcept {
    if (ovs.empty()) return nullptr;
    const OverflowSpan* b = ovs.data();
    const OverflowSpan* e = b + ovs.size();
    const auto* it = std::lower_bound(
        b, e, idx, [](const OverflowSpan& s, uint32_t target) { return s.node_idx < target; });
    return (it != e && it->node_idx == idx) ? it : nullptr;
}
} // namespace

uint32_t RawTapeEmitter::resolve_key_len(uint32_t idx) const noexcept {
    const uint32_t kl = tape_base[idx].raw_key_len();
    if (kl != TapeNode::kKeySentinel) [[likely]] return kl;
    const auto* ov = find_ov(tb.overflows(), idx);
    return ov ? ov->key_len : 0u;
}

uint32_t RawTapeEmitter::resolve_val_len(uint32_t idx) const noexcept {
    const uint32_t vl = tape_base[idx].raw_val_len();
    if (vl != TapeNode::kValSentinel) [[likely]] return vl;
    const auto* ov = find_ov(tb.overflows(), idx);
    return ov ? ov->val_len : 0u;
}

bool RawTapeEmitter::clone_subtree(
    uint32_t src_idx, uint32_t new_parent_idx,
    uint32_t koff, uint32_t klen, bool karena,
    size_t& byte_budget, uint32_t* out_cloned_idx) {
    const uint32_t src_end = tape_base[src_idx].is_container() ? tape_base[src_idx].val_or_end : (src_idx + 1u);
    const uint32_t count = src_end - src_idx;
    const size_t charge = static_cast<size_t>(count) * sizeof(TapeNode);
    if (charge > byte_budget) [[unlikely]] return false;
    byte_budget -= charge;

    ensure_extra(count);
    const uint32_t dst_start = cur_idx();
    if (out_cloned_idx) *out_cloned_idx = dst_start;
    const uint32_t delta = dst_start - src_idx;

    const TapeNode src_root = tape_base[src_idx];
    const uint32_t kp = (klen > TapeNode::kMaxFastKey) ? TapeNode::kKeySentinel : klen;
    if (src_root.is_container()) {
        if (kp == TapeNode::kKeySentinel || src_root.raw_val_len() == TapeNode::kValSentinel) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{dst_start, klen, resolve_val_len(src_idx)});
        }
        *out++ = TapeNode::make_container(
            src_root.kind(), new_parent_idx, koff, kp, src_root.val_or_end + delta,
            karena, src_root.has_attrs(), src_root.raw_val_len(), src_root.has_arena_attrs());
    } else {
        const uint32_t vp = src_root.raw_val_len();
        if (kp == TapeNode::kKeySentinel || vp == TapeNode::kValSentinel) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{dst_start, klen, resolve_val_len(src_idx)});
        }
        *out++ = TapeNode::make_fast_leaf(
            src_root.kind(), new_parent_idx, koff, kp,
            src_root.val_or_end, vp, src_root.bool_val(), karena, src_root.has_val_in_arena());
    }

    for (uint32_t i = 1u; i < count; ++i) {
        const uint32_t s_i = src_idx + i;
        const uint32_t d_i = dst_start + i;
        TapeNode cn = tape_base[s_i];
        cn.parent += delta;
        if (cn.is_container()) cn.val_or_end += delta;
        if (cn.has_len_overflow()) [[unlikely]] {
            tb.overflows().push_back(OverflowSpan{d_i, resolve_key_len(s_i), resolve_val_len(s_i)});
        }
        *out++ = cn;
    }
    return true;
}

bool RawTapeEmitter::merge_object_children(
    uint32_t src_obj_idx, uint32_t open_dst_obj_idx,
    ScopeKeyGuard& dst_guard, FastKeyDedupTable& dedup, bool& dedup_init,
    const char* input_base, const char* input_end,
    size_t hint_bytes, size_t& byte_budget) {
    if (tape_base[src_obj_idx].kind() != NodeKind::Object) return false;
    const uint32_t src_end = tape_base[src_obj_idx].val_or_end;
    uint32_t cur = src_obj_idx + 1u;
    while (cur < src_end) {
        const TapeNode cn = tape_base[cur];
        const uint32_t next_cur = cn.is_container() ? cn.val_or_end : (cur + 1u);
        const uint32_t klen = resolve_key_len(cur);
        const bool karena = cn.has_key_in_arena();
        const uint32_t koff = cn.key_or_len;
        if (dst_guard.insert_unique(koff, klen, karena, input_base, input_end, tb.arena(), dedup, dedup_init, hint_bytes)) {
            if (!clone_subtree(cur, open_dst_obj_idx, koff, klen, karena, byte_budget)) return false;
        }
        cur = next_cur;
    }
    return true;
}


} // namespace flexser::core

// ============================================================================
// Single-Engine SIMD YAML 1.2 Runtime (Physical Scanners + Automaton + DOM)
// ============================================================================
#include <flexser/core/yaml_engine.hpp>
#include <flexser/formats/yaml.hpp>

namespace flexser::simd {

HWY_BEFORE_NAMESPACE();

HWY_ATTR size_t count_yaml_spaces_hwy(const char* buf, size_t len) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_sp = hn::Set(d, uint8_t(' '));
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        const auto neq = hn::Not(hn::Eq(v, v_sp));
        if (!hn::AllFalse(d, neq)) return i + hn::FindKnownFirstTrue(d, neq);
        i += N;
    }
#endif
    while (i < len && buf[i] == ' ') ++i;
    return i;
}

HWY_ATTR size_t skip_yaml_eol_hwy(const char* buf, size_t len, bool& saw_hi) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_0a = hn::Set(d, uint8_t('\n'));
    const auto v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_80 = hn::Set(d, 0x80u);
    auto acc = hn::Zero(d);
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        const auto hit = hn::Or(hn::Eq(v, v_0a), hn::Eq(v, v_0d));
        if (!hn::AllFalse(d, hit)) {
            if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
            const size_t k = i + hn::FindKnownFirstTrue(d, hit);
            for (; i < k; ++i) {
                if (static_cast<uint8_t>(buf[i]) >= 0x80u) saw_hi = true;
            }
            return k;
        }
        acc = hn::Or(acc, v);
        i += N;
    }
    if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
#endif
    for (; i < len && buf[i] != '\n' && buf[i] != '\r'; ++i) {
        if (static_cast<uint8_t>(buf[i]) >= 0x80u) saw_hi = true;
    }
    return i;
}

HWY_ATTR size_t scan_yaml_quoted_hwy(const char* buf, size_t len, char q, bool& saw_hi) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_q = hn::Set(d, static_cast<uint8_t>(q));
    const auto v_bs = hn::Set(d, static_cast<uint8_t>(q == '"' ? '\\' : q));
    const auto v_0a = hn::Set(d, uint8_t('\n'));
    const auto v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_80 = hn::Set(d, 0x80u);
    auto acc = hn::Zero(d);
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        const auto hit = hn::Or(hn::Or(hn::Eq(v, v_q), hn::Eq(v, v_bs)),
                                hn::Or(hn::Eq(v, v_0a), hn::Eq(v, v_0d)));
        if (!hn::AllFalse(d, hit)) {
            if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
            const size_t k = i + hn::FindKnownFirstTrue(d, hit);
            for (; i < k; ++i) {
                if (static_cast<uint8_t>(buf[i]) >= 0x80u) saw_hi = true;
            }
            return k;
        }
        acc = hn::Or(acc, v);
        i += N;
    }
    if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
#endif
    for (; i < len; ++i) {
        const char c = buf[i];
        if (c == q || (q == '"' && c == '\\') || c == '\n' || c == '\r') return i;
        if (static_cast<uint8_t>(c) >= 0x80u) saw_hi = true;
    }
    return len;
}

HWY_ATTR size_t scan_yaml_plain_hwy(const char* buf, size_t len, bool in_flow, bool& saw_hi) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_0a = hn::Set(d, uint8_t('\n')), v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_col = hn::Set(d, uint8_t(':')), v_hsh = hn::Set(d, uint8_t('#'));
    const auto v_cm = hn::Set(d, uint8_t(',')), v_lb = hn::Set(d, uint8_t('[')), v_rb = hn::Set(d, uint8_t(']'));
    const auto v_lc = hn::Set(d, uint8_t('{')), v_rc = hn::Set(d, uint8_t('}')), v_80 = hn::Set(d, 0x80u);
    auto acc = hn::Zero(d);
    while (i + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + i));
        auto hit = hn::Or(hn::Or(hn::Eq(v, v_0a), hn::Eq(v, v_0d)),
                          hn::Or(hn::Eq(v, v_col), hn::Eq(v, v_hsh)));
        if (in_flow) {
            hit = hn::Or(hit, hn::Or(hn::Eq(v, v_cm),
                  hn::Or(hn::Or(hn::Eq(v, v_lb), hn::Eq(v, v_rb)),
                         hn::Or(hn::Eq(v, v_lc), hn::Eq(v, v_rc)))));
        }
        if (!hn::AllFalse(d, hit)) {
            if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
            const size_t k = i + hn::FindKnownFirstTrue(d, hit);
            for (; i < k; ++i) {
                if (static_cast<uint8_t>(buf[i]) >= 0x80u) saw_hi = true;
            }
            return k;
        }
        acc = hn::Or(acc, v);
        i += N;
    }
    if (!hn::AllFalse(d, hn::Eq(hn::And(acc, v_80), v_80))) saw_hi = true;
#endif
    for (; i < len; ++i) {
        const char c = buf[i];
        if (c == '\n' || c == '\r' || c == ':' || c == '#' ||
            (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}'))) return i;
        if (static_cast<uint8_t>(c) >= 0x80u) saw_hi = true;
    }
    return len;
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::simd

namespace flexser::core::yaml_core {

const char* skip_yaml_to_eol_simd(const char* p, const char* end, bool& saw_non_ascii) noexcept {
    return p + flexser::simd::skip_yaml_eol_hwy(p, static_cast<size_t>(end - p), saw_non_ascii);
}
size_t count_yaml_spaces_simd(const char* p, const char* end) noexcept {
    return flexser::simd::count_yaml_spaces_hwy(p, static_cast<size_t>(end - p));
}
const char* scan_yaml_plain_simd(const char* p, const char* end, bool in_flow, bool& saw_non_ascii) noexcept {
    return p + flexser::simd::scan_yaml_plain_hwy(p, static_cast<size_t>(end - p), in_flow, saw_non_ascii);
}
const char* scan_yaml_quoted_simd(const char* p, const char* end, char q, bool& saw_non_ascii) noexcept {
    return p + flexser::simd::scan_yaml_quoted_hwy(p, static_cast<size_t>(end - p), q, saw_non_ascii);
}

namespace {

[[nodiscard]] constexpr NodeKind classify_yaml_number_kind(std::string_view s) noexcept {
    std::string_view u = s;
    if (!u.empty() && (u.front() == '+' || u.front() == '-')) u.remove_prefix(1u);
    if (u.empty()) return NodeKind::String;
    if (u.size() > 2u && u[0] == '0' && (u[1] == 'x' || u[1] == 'o')) {
        const int base = (u[1] == 'x') ? 16 : 8;
        for (char c : u.substr(2u)) {
            const int d = escape::hex_nibble(c);
            if (d < 0 || d >= base) return NodeKind::String;
        }
        return NodeKind::Int;
    }
    size_t i = 0;
    auto dec = [&]() noexcept {
        const size_t st = i;
        while (i < u.size() && static_cast<uint8_t>(u[i] - '0') <= 9u) ++i;
        return i > st;
    };
    const bool lead = dec();
    if (lead && i == u.size()) return NodeKind::Int;
    bool mant = lead;
    if (i < u.size() && u[i] == '.') {
        if (i == 0 && u.size() == 4u &&
            (u == ".inf" || u == ".Inf" || u == ".INF" || s == ".nan" || s == ".NaN" || s == ".NAN"))
            return NodeKind::Float;
        ++i;
        mant = dec() || mant;
    }
    if (mant && i < u.size() && (u[i] == 'e' || u[i] == 'E')) {
        ++i;
        if (i < u.size() && (u[i] == '+' || u[i] == '-')) ++i;
        mant = dec();
    }
    return (mant && i == u.size()) ? NodeKind::Float : NodeKind::String;
}

constexpr auto YAML_ESC_LUT = []() consteval {
    std::array<uint8_t, 128> t{};
    t.fill(0xFFu);
    t['0'] = '\0'; t['a'] = 0x07u; t['b'] = '\b'; t['t'] = '\t'; t['\t'] = '\t';
    t['n'] = '\n'; t['v'] = 0x0Bu; t['f'] = '\f'; t['r'] = '\r'; t['e'] = 0x1Bu;
    t[' '] = ' ';  t['"'] = '"';   t['/'] = '/';  t['\\'] = '\\';
    return t;
}();

[[nodiscard]] inline bool decode_yaml_dq_escape(
    std::string_view s, size_t& i, std::string& out, bool& escaped_newline) {
    escaped_newline = false;
    if (i >= s.size()) return false;
    const auto c = static_cast<uint8_t>(s[i++]);
    if (c == '\n' || c == '\r') {
        if (c == '\r' && i < s.size() && s[i] == '\n') ++i;
        while (i < s.size() && yaml_ws(s[i])) ++i;
        return escaped_newline = true;
    }
    if (c < 128u && YAML_ESC_LUT[c] != 0xFFu) {
        out.push_back(static_cast<char>(YAML_ESC_LUT[c]));
        return true;
    }
    if (c == 'N' || c == '_') { out.append(c == 'N' ? "\xC2\x85" : "\xC2\xA0", 2u); return true; }
    if (c == 'L' || c == 'P') { out.append(c == 'L' ? "\xE2\x80\xA8" : "\xE2\x80\xA9", 3u); return true; }
    if (c == 'u') {
        char u8[4]; char* ep = u8;
        if (!escape::detail::decode_u16_escape(s.data(), s.size(), i, ep)) return false;
        out.append(u8, static_cast<size_t>(ep - u8));
        return true;
    }
    if (c == 'x' || c == 'U') {
        const size_t digits = (c == 'x') ? 2u : 8u;
        uint32_t cp = 0;
        if (i + digits > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, digits, cp)) return false;
        i += digits;
        char u8[4]; char* ep = u8;
        if (!escape::append_u32_utf8_checked(ep, cp)) return false;
        out.append(u8, static_cast<size_t>(ep - u8));
        return true;
    }
    return false;
}

} // namespace

NodeKind classify_yaml_core_scalar(std::string_view s) noexcept {
    if (s.empty()) return NodeKind::Null;
    if (static_cast<uint8_t>(s.front() - '0') <= 9u) {
        size_t i = 1u;
        while (i < s.size() && static_cast<uint8_t>(s[i] - '0') <= 9u) ++i;
        return (i == s.size()) ? NodeKind::Int : classify_yaml_number_kind(s);
    }
    const char c0 = s.front();
    if (c0 == 'n' || c0 == 'N') return (s.size() == 4u && (s == "null" || s == "Null" || s == "NULL")) ? NodeKind::Null : NodeKind::String;
    if (c0 == 't' || c0 == 'T') return (s.size() == 4u && (s == "true" || s == "True" || s == "TRUE")) ? NodeKind::Bool : NodeKind::String;
    if (c0 == 'f' || c0 == 'F') return (s.size() == 5u && (s == "false" || s == "False" || s == "FALSE")) ? NodeKind::Bool : NodeKind::String;
    if (c0 == '~') return (s.size() == 1u) ? NodeKind::Null : NodeKind::String;
    if (c0 == '+' || c0 == '-' || c0 == '.') return classify_yaml_number_kind(s);
    return NodeKind::String;
}

bool check_yaml_utf8(std::string_view sv, size_t bom, Error& err) noexcept {
    size_t bad = 0;
    if (!sv.empty() && !utf8::validate(sv, &bad)) {
        err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
        return false;
    }
    return true;
}

YamlTlsScratch& tls_yaml_scratch() noexcept {
    thread_local YamlTlsScratch ys{};
    return ys;
}

YamlLexBase::YamlLexBase(std::string_view raw_input, std::string_view body_sv, size_t bom,
                         bool validate_utf8, StringArena& arena, FastKeyDedupTable& dedup,
                         YamlTlsScratch& ys) noexcept
    : raw_input_(raw_input), src_(body_sv), bom_(bom),
      budget_(body_sv.size() + std::min<size_t>(body_sv.size(), 131072u) * 64u + 1048576u),
      validate_utf8_(validate_utf8), arena_(arena), dedup_(dedup),
      scratch_str_(ys.scratch_str), blines_(ys.blines),
      symbols_(ys.symbols), symbol_heads_(ys.symbol_heads), cached_kvs_(ys.cached_kvs) {
    tag_handles_[0] = {"!", "!"};
    tag_handles_[1] = {"!!", "tag:yaml.org,2002:"};
}

Error YamlLexBase::normalize_error(Error e) const noexcept {
    size_t bad = 0;
    if (validate_utf8_ && !src_.empty() && !utf8::validate(src_, &bad))
        return Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in YAML"};
    return e;
}

void YamlLexBase::skip_blank_and_comments() noexcept {
    for (;;) {
        const size_t lh = pos_;
        skip_inline_ws();
        if (eof()) return;
        if (src_[pos_] == '#') { skip_to_eol(); if (!consume_newline()) return; continue; }
        if (yaml_eol(src_[pos_])) { (void)consume_newline(); continue; }
        if (lh == 0 || yaml_eol(src_[lh - 1u])) pos_ = lh;
        return;
    }
}
void YamlLexBase::skip_flow_ws() noexcept {
    for (;;) {
        while (!eof() && (yaml_ws(src_[pos_]) || yaml_eol(src_[pos_]))) ++pos_;
        if (!eof() && src_[pos_] == '#') { skip_to_eol(); continue; }
        return;
    }
}

bool YamlLexBase::check_prolog(Error& err) {
    if (raw_input_.size() >= 2u) {
        const auto b0 = static_cast<uint8_t>(raw_input_[0]), b1 = static_cast<uint8_t>(raw_input_[1]);
        if ((b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu)) {
            err = Error{ErrorCode::InvalidUtf8, 0u, "UTF-16 BOM unsupported"};
            return false;
        }
    }
    const size_t bad_ctrl = simd::find_forbidden_block_ctrl(src_.data(), src_.size());
    if (bad_ctrl < src_.size()) return fail(err, ErrorCode::InvalidSyntax, bad_ctrl, "forbidden control byte");

    bool saw_yaml = false, saw_any = false;
    for (;;) {
        skip_blank_and_comments();
        if (eof()) return !saw_any || fail(err, ErrorCode::InvalidSyntax, pos_, "YAML directives require '---'");
        if (at_doc_marker('-')) {
            pos_ += 3u;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            return true;
        }
        if (!at_line_start() || peek() != '%')
            return !saw_any || fail(err, ErrorCode::InvalidSyntax, pos_, "expected '---' after directives");
        saw_any = true;
        const size_t doff = pos_++, ns = pos_;
        while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
        const std::string_view dn = src_.substr(ns, pos_ - ns);
        if (dn == "YAML") {
            if (saw_yaml) return fail(err, ErrorCode::InvalidSyntax, doff, "duplicate %YAML");
            saw_yaml = true;
            skip_inline_ws();
            const size_t vs = pos_;
            while (!eof() && (static_cast<uint8_t>(peek() - '0') <= 9u || peek() == '.')) ++pos_;
            const std::string_view ver = src_.substr(vs, pos_ - vs);
            if (ver.size() < 3u || ver[0] != '1' || ver[1] != '.' || !finish_line(err, "bad %YAML"))
                return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, vs, "unsupported %YAML") : false;
        } else if (dn == "TAG") {
            skip_inline_ws();
            const size_t hs = pos_;
            if (peek() != '!') return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid %TAG handle");
            for (++pos_; !eof() && !yaml_ws(peek()) && peek() != '!' && !yaml_eol(peek());) ++pos_;
            if (peek() == '!') ++pos_;
            const std::string_view handle = src_.substr(hs, pos_ - hs);
            skip_inline_ws();
            const size_t ps = pos_;
            while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
            const std::string_view prefix = src_.substr(ps, pos_ - ps);
            if (prefix.empty() || !finish_line(err, "bad %TAG"))
                return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, ps, "missing %TAG prefix") : false;
            size_t ti = 0;
            while (ti < num_tag_handles_ && tag_handles_[ti].handle != handle) ++ti;
            if (ti < num_tag_handles_) tag_handles_[ti].prefix = prefix;
            else if (num_tag_handles_ < tag_handles_.size()) tag_handles_[num_tag_handles_++] = {handle, prefix};
        } else {
            skip_to_eol();
            (void)consume_newline();
        }
    }
}

bool YamlLexBase::finish_stream(Error& err) {
    while (!eof()) {
        if (at_doc_marker('.')) {
            pos_ += 3u;
            if (!finish_line(err, "bad '...'")) return false;
        }
        skip_blank_and_comments();
        if (!eof() && !at_doc_marker('.'))
            return fail(err, ErrorCode::InvalidSyntax, pos_, "unexpected trailing content or multi-doc");
    }
    return !validate_utf8_ || !saw_non_ascii_ || check_yaml_utf8(src_, bom_, err);
}


bool YamlLexBase::has_key_colon_ahead(bool in_flow) const noexcept {
    if (eof()) return false;
    const char c0 = src_[pos_];
    if (!in_flow && at_indicator('-')) return false;
    if (!in_flow && at_indicator('?')) return true;
    if (c0 == '[' || c0 == '{' || (!in_flow && (c0 == '|' || c0 == '>')) || (in_flow && c0 == '*')) return false;
    size_t p = pos_;
    if (c0 == '"' || c0 == '\'') {
        const char q = src_[p++];
        while (p < src_.size() && !yaml_eol(src_[p])) {
            if (src_[p] == '\\' && q == '"' && p + 1u < src_.size()) { p += 2u; continue; }
            if (src_[p] == '\'' && q == '\'' && p + 1u < src_.size() && src_[p + 1u] == '\'') { p += 2u; continue; }
            if (src_[p++] == q) {
                while (p < src_.size() && yaml_ws(src_[p])) ++p;
                return p < src_.size() && src_[p] == ':' &&
                       (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || yaml_eol(src_[p + 1u]) ||
                        (in_flow && (src_[p + 1u] == ',' || src_[p + 1u] == ']')));
            }
        }
        return false;
    }
    for (; p < src_.size() && !yaml_eol(src_[p]); ++p) {
        const char c = src_[p];
        if (in_flow && (c == ',' || c == ']' || c == '[' || c == '{' || c == '}')) return false;
        if (c == '#' && p > pos_ && yaml_ws(src_[p - 1u])) return false;
        if (c == ':' && (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || yaml_eol(src_[p + 1u]) ||
                         (in_flow && (src_[p + 1u] == ',' || src_[p + 1u] == ']'))))
            return true;
    }
    return false;
}

bool YamlLexBase::parse_properties(YamlNodeProps& props, bool in_flow, Error& err) {
    for (int iter = 0; iter < 2; ++iter) {
        if (in_flow) skip_flow_ws(); else skip_inline_ws();
        if (peek() == '&' && props.anchor.empty()) {
            const size_t aoff = pos_++, st = pos_;
            while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
                   peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') ++pos_;
            if (pos_ == st) return fail(err, ErrorCode::InvalidSyntax, aoff, "empty YAML anchor");
            props.anchor = src_.substr(st, pos_ - st);
            saw_non_ascii_ = true;
        } else if (peek() == '!' && props.tag.empty()) {
            const size_t toff = pos_++;
            saw_non_ascii_ = true;
            auto store_tag = [&](std::string_view pfx, std::string_view sfx) {
                scratch_str_.assign(pfx); scratch_str_.append(sfx);
                return YamlTagRef{{}, arena_.append(scratch_str_), static_cast<uint32_t>(scratch_str_.size())};
            };
            if (peek() == '<') {
                const size_t us = ++pos_;
                while (!eof() && peek() != '>' && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
                if (peek() != '>' || pos_ == us) return fail(err, ErrorCode::InvalidSyntax, toff, "bad verbatim tag");
                props.tag = YamlTagRef{src_.substr(us, pos_++ - us), 0u, 0u};
            } else {
                const size_t ts = pos_;
                while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
                       peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}' &&
                       !at_indicator(':')) ++pos_;
                const std::string_view rest = src_.substr(ts, pos_ - ts);
                if (rest.empty()) props.tag = YamlTagRef{"!", 0u, 0u};
                else if (rest.front() == '!') {
                    std::string_view pfx = "tag:yaml.org,2002:";
                    for (size_t ti = 0; ti < num_tag_handles_; ++ti)
                        if (tag_handles_[ti].handle == "!!") { pfx = tag_handles_[ti].prefix; break; }
                    props.tag = store_tag(pfx, rest.substr(1u));
                } else if (const size_t b2 = rest.find('!'); b2 != std::string_view::npos) {
                    const std::string_view hname = src_.substr(toff, b2 + 2u);
                    size_t ti = 0;
                    while (ti < num_tag_handles_ && tag_handles_[ti].handle != hname) ++ti;
                    if (ti == num_tag_handles_) return fail(err, ErrorCode::InvalidSyntax, toff, "undeclared %TAG");
                    props.tag = store_tag(tag_handles_[ti].prefix, rest.substr(b2 + 1u));
                } else {
                    props.tag = YamlTagRef{src_.substr(toff, pos_ - toff), 0u, 0u};
                }
            }
        } else break;
    }
    return true;
}

bool YamlLexBase::parse_alias_name(std::string_view& out_name, size_t& out_off, Error& err) {
    out_off = pos_++;
    const size_t st = pos_;
    while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
           peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}' &&
           !at_indicator(':', true)) ++pos_;
    out_name = src_.substr(st, pos_ - st);
    return !out_name.empty() || fail(err, ErrorCode::InvalidSyntax, out_off, "empty YAML alias");
}

uint32_t YamlLexBase::register_symbol(const YamlSymbolRec& rec) {
    if (suppress_symbol_reg_ || rec.name.empty()) return 0xFFFFFFFFu;
    YamlSymbolRec r = rec;
    const auto id = static_cast<uint32_t>(symbols_.size());
    r.def_epoch = id + 1u;
    auto [it, ins] = symbol_heads_.try_emplace(r.name, id);
    if (!ins) {
        r.prev_same_name = it->second;
        it->second = id;
    } else {
        r.prev_same_name = 0xFFFFFFFFu;
    }
    symbols_.push_back(r);
    return id;
}

uint32_t YamlLexBase::find_visible_symbol_id(std::string_view name) const noexcept {
    auto it = symbol_heads_.find(name);
    if (it == symbol_heads_.end()) return 0xFFFFFFFFu;
    uint32_t cur = it->second;
    while (cur < symbols_.size() && symbols_[cur].def_epoch > max_visible_epoch_) {
        cur = symbols_[cur].prev_same_name;
    }
    return (cur < symbols_.size()) ? cur : 0xFFFFFFFFu;
}

YamlSymbolRec* YamlLexBase::find_visible_symbol(std::string_view name) noexcept {
    const uint32_t id = find_visible_symbol_id(name);
    return (id < symbols_.size()) ? &symbols_[id] : nullptr;
}

bool YamlLexBase::apply_scalar_tag(YamlScalarTok& tok, const YamlTagRef& tr, size_t off, Error& err) const noexcept {
    if (tr.empty()) [[likely]] {
        tok.kind = tok.plain_style ? classify_yaml_core_scalar(tok.sv) : NodeKind::String;
        tok.is_merge_key = tok.plain_style && (tok.sv == "<<");
        tok.bool_val = (tok.kind == NodeKind::Bool) && is_yaml_true_sv(tok.sv);
        return true;
    }
    const std::string_view tag = tr.arena_len ? arena_.view(tr.arena_off, tr.arena_len) : tr.direct;
    if (tag == "!" || tag == "tag:yaml.org,2002:str") { tok.kind = NodeKind::String; tok.is_merge_key = false; return true; }
    if (tag == "tag:yaml.org,2002:merge") { tok.kind = NodeKind::String; tok.is_merge_key = (tok.sv == "<<"); return true; }
    if (!tag.starts_with("tag:yaml.org,2002:")) { tok.kind = NodeKind::String; return true; }
    const std::string_view sfx = tag.substr(18u);
    const NodeKind inf = classify_yaml_core_scalar(tok.sv);
    if (sfx == "null" && inf == NodeKind::Null) { tok.kind = NodeKind::Null; return true; }
    if (sfx == "bool" && inf == NodeKind::Bool) { tok.kind = NodeKind::Bool; tok.bool_val = is_yaml_true_sv(tok.sv); return true; }
    if (sfx == "int" && inf == NodeKind::Int) { tok.kind = NodeKind::Int; return true; }
    if (sfx == "float" && (inf == NodeKind::Int || inf == NodeKind::Float)) { tok.kind = NodeKind::Float; return true; }
    return fail(err, ErrorCode::InvalidSyntax, off, "invalid or unsupported YAML core tag");
}

bool YamlLexBase::validate_container_tag(NodeKind kind, const YamlTagRef& tr, size_t off, Error& err) const noexcept {
    if (tr.empty()) [[likely]] return true;
    const std::string_view tag = tr.arena_len ? arena_.view(tr.arena_off, tr.arena_len) : tr.direct;
    if (tag == "!" || !tag.starts_with("tag:yaml.org,2002:") ||
        (kind == NodeKind::Array && tag == "tag:yaml.org,2002:seq") ||
        (kind == NodeKind::Object && tag == "tag:yaml.org,2002:map")) return true;
    return fail(err, ErrorCode::InvalidSyntax, off, "mismatched YAML container tag");
}

bool YamlLexBase::parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, YamlScalarTok& out, Error& err) {
    const size_t q_open = pos_++, raw_start = pos_;
    scratch_str_.clear();
    bool multi_or_esc = false;
    while (!eof()) {
        const char* seg0 = src_.data() + pos_;
        const char* hit = scan_yaml_quoted_simd(seg0, src_.data() + src_.size(), q, saw_non_ascii_);
        if (hit > seg0) {
            if (multi_or_esc) scratch_str_.append(seg0, static_cast<size_t>(hit - seg0));
            pos_ = static_cast<size_t>(hit - src_.data());
            if (eof()) break;
        }
        const char c = src_[pos_];
        if (c == q) {
            if (q == '\'' && pos_ + 1u < src_.size() && src_[pos_ + 1u] == '\'') {
                if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                scratch_str_.push_back('\''); pos_ += 2u; continue;
            }
            const size_t qc = pos_++;
            out = multi_or_esc ? make_arena_tok(raw_start, false)
                               : YamlScalarTok{src_.substr(raw_start, qc - raw_start), NodeKind::String, false, false, false, false, bom_ + raw_start};
            return true;
        }
        if (c == '\\' && q == '"') {
            if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
            ++pos_; bool esc_nl = false;
            if (!decode_yaml_dq_escape(src_, pos_, scratch_str_, esc_nl))
                return fail(err, ErrorCode::InvalidEscape, q_open, "invalid escape in YAML string");
            if (esc_nl && !in_flow && at_doc_end_or_start())
                return fail(err, ErrorCode::InvalidSyntax, pos_, "document marker inside quoted string");
            continue;
        }
        if (yaml_eol(c)) {
            if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
            while (!scratch_str_.empty() && yaml_ws(scratch_str_.back())) scratch_str_.pop_back();
            size_t empty_lines = 0;
            (void)consume_newline();
            for (;;) {
                const size_t ls = pos_;
                skip_inline_ws();
                if (pos_ == ls && at_doc_end_or_start())
                    return fail(err, ErrorCode::UnclosedQuote, q_open, "document marker inside unclosed quote");
                if (!eof() && yaml_eol(src_[pos_])) { ++empty_lines; (void)consume_newline(); continue; }
                if (!in_flow && min_cont_indent > 0 && static_cast<int>(pos_ - ls) < min_cont_indent)
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "under-indented multiline quoted scalar");
                break;
            }
            if (empty_lines == 0) scratch_str_.push_back(' ');
            else scratch_str_.append(empty_lines, '\n');
            continue;
        }
    }
    return fail(err, ErrorCode::UnclosedQuote, q_open, "unclosed YAML quoted scalar");
}

bool YamlLexBase::parse_block_scalar_into(int parent_indent, std::string& out_str, Error& err) {
    const size_t hdr_off = pos_;
    const bool folded = (src_[pos_++] == '>');
    int chomp = 0, exp_ind = 0;
    for (int k = 0; k < 2 && !eof(); ++k) {
        const char c = peek();
        if ((c == '-' || c == '+') && chomp == 0) { chomp = (c == '-') ? -1 : 1; ++pos_; }
        else if (c >= '1' && c <= '9' && exp_ind == 0) { exp_ind = c - '0'; ++pos_; }
        else break;
    }
    skip_inline_ws();
    if (!eof() && !yaml_eol(peek()) && peek() != '#')
        return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid YAML block scalar header");
    if (!eof() && peek() == '#') {
        if (pos_ > hdr_off + 1u && !yaml_ws(src_[pos_ - 1u]))
            return fail(err, ErrorCode::InvalidSyntax, pos_, "missing space before '#' in block header");
        skip_to_eol();
    }
    (void)consume_newline();

    const int min_ind = (exp_ind > 0) ? (std::max(0, parent_indent) + exp_ind) : (parent_indent + 1);
    int content_ind = (exp_ind > 0) ? min_ind : -1, max_lead_sp = 0;
    blines_.clear();
    while (!eof()) {
        const size_t ls = pos_;
        pos_ += count_spaces_fast(pos_);
        const int sp = static_cast<int>(pos_ - ls);
        if (sp == 0 && at_doc_end_or_start()) { pos_ = ls; break; }
        if (eof() || yaml_eol(src_[pos_])) {
            (void)consume_newline();
            if (content_ind < 0 && sp > max_lead_sp) max_lead_sp = sp;
            blines_.push_back({0u, 0u, sp, true, false});
            continue;
        }
        if (sp < min_ind || (content_ind >= 0 && sp < content_ind)) {
            if (src_[pos_] == '\t' && sp < min_ind)
                return fail(err, ErrorCode::InvalidSyntax, pos_, "tab indent in block scalar");
            pos_ = ls;
            break;
        }
        if (content_ind < 0) {
            content_ind = sp;
            if (max_lead_sp > content_ind)
                return fail(err, ErrorCode::InvalidSyntax, ls, "leading blank exceeds block scalar indent");
        }
        const size_t cb = ls + static_cast<size_t>(content_ind);
        skip_to_eol();
        const auto sl_len = static_cast<uint32_t>(pos_ - cb);
        (void)consume_newline();
        blines_.push_back({static_cast<uint32_t>(cb), sl_len, sp, false,
                           (sp > content_ind) || (sl_len > 0u && src_[cb] == '\t')});
    }

    size_t last = blines_.size();
    while (last > 0 && blines_[last - 1u].blank) --last;
    out_str.clear();
    if (last > 0) {
        if (!folded) {
            for (size_t i = 0; i < last; ++i) {
                if (!blines_[i].blank) out_str.append(src_.data() + blines_[i].off, blines_[i].len);
                else if (content_ind > 0 && blines_[i].sp > content_ind)
                    out_str.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
                if (i + 1u < last) out_str.push_back('\n');
            }
        } else {
            for (size_t i = 0; i < last;) {
                if (blines_[i].blank) { out_str.push_back('\n'); ++i; continue; }
                out_str.append(src_.data() + blines_[i].off, blines_[i].len);
                size_t j = i + 1u, bcnt = 0;
                if (j >= last) break;
                while (j < last && blines_[j].blank && !(content_ind > 0 && blines_[j].sp > content_ind)) { ++bcnt; ++j; }
                if (blines_[i].more || (j < last && (blines_[j].more || blines_[j].blank))) out_str.append(bcnt + 1u, '\n');
                else if (bcnt == 0) out_str.push_back(' ');
                else out_str.append(bcnt, '\n');
                i = j;
            }
        }
        if (chomp >= 0) out_str.push_back('\n');
    }
    if (chomp == 1) {
        for (size_t i = last; i < blines_.size(); ++i) {
            if (!folded && content_ind > 0 && blines_[i].sp > content_ind)
                out_str.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
            out_str.push_back('\n');
        }
    }
    (void)hdr_off;
    return true;
}

bool YamlLexBase::parse_block_scalar(int parent_indent, YamlScalarTok& out, Error& err) {
    const size_t hdr_off = pos_;
    if (!parse_block_scalar_into(parent_indent, scratch_str_, err)) return false;
    out = make_arena_tok(hdr_off, false);
    return true;
}

bool YamlLexBase::parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, YamlScalarTok& out, Error& err) {
    const size_t start = pos_;
    const char c0 = peek();
    if (c0 == '@' || c0 == '`' || c0 == ',' || c0 == '[' || c0 == ']' || c0 == '{' || c0 == '}')
        return fail(err, ErrorCode::InvalidSyntax, start, "invalid starting char for YAML plain scalar");

    auto scan_seg = [&](size_t& seg_end, bool& hit_colon) noexcept {
        hit_colon = false;
        const size_t seg_start = pos_;
        while (!eof()) {
            const char* hit = scan_yaml_plain_simd(src_.data() + pos_, src_.data() + src_.size(), in_flow, saw_non_ascii_);
            pos_ = static_cast<size_t>(hit - src_.data());
            if (eof()) break;
            const char c = src_[pos_];
            if (yaml_eol(c)) break;
            if (c == '#' && pos_ > seg_start && yaml_ws(src_[pos_ - 1u])) break;
            if (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}')) break;
            if (at_indicator(':', in_flow)) { hit_colon = true; break; }
            ++pos_;
        }
        seg_end = pos_;
        while (seg_end > seg_start && yaml_ws(src_[seg_end - 1u])) --seg_end;
    };

    size_t first_end = start;
    bool hit_colon = false;
    scan_seg(first_end, hit_colon);
    const std::string_view first_seg = src_.substr(start, first_end - start);
    if (first_seg.empty() || first_seg == "-")
        return fail(err, ErrorCode::InvalidSyntax, start, "invalid empty or '-' YAML plain scalar");
    if (stop_at_colon || hit_colon) {
        out = {first_seg, NodeKind::String, false, true, false, false, bom_ + start};
        return true;
    }

    scratch_str_.clear();
    bool is_multi = false;
    for (;;) {
        const size_t saved = pos_;
        if (!eof() && peek() == '#') break;
        if (!consume_newline()) break;
        size_t empty_lines = 0;
        int next_col = -1;
        for (;;) {
            const size_t lh = pos_;
            pos_ += count_spaces_fast(pos_);
            const int sp = static_cast<int>(pos_ - lh);
            if (!eof() && src_[pos_] == '\t') {
                size_t p = pos_;
                while (p < src_.size() && yaml_ws(src_[p])) ++p;
                if (p < src_.size() && !yaml_eol(src_[p]) && src_[p] != '#') {
                    if (!in_flow && sp < min_cont_indent)
                        return fail(err, ErrorCode::InvalidSyntax, pos_, "tab indent in multiline scalar");
                    skip_inline_ws();
                }
            }
            if ((sp == 0 && at_doc_end_or_start()) || eof() || src_[pos_] == '#') { pos_ = saved; next_col = -1; break; }
            if (yaml_eol(src_[pos_])) { ++empty_lines; (void)consume_newline(); continue; }
            next_col = sp;
            break;
        }
        if (next_col < 0 || (!in_flow && next_col < min_cont_indent) ||
            (in_flow && (peek() == ',' || peek() == '[' || peek() == ']' || peek() == '{' || peek() == '}')) ||
            (!in_flow && (at_indicator('-') || at_indicator('?') || at_indicator(':')))) {
            pos_ = saved;
            break;
        }
        const size_t cs = pos_;
        size_t ce = cs;
        bool cc = false;
        scan_seg(ce, cc);
        if (cc || ce == cs) { pos_ = saved; break; }
        if (!is_multi) { is_multi = true; scratch_str_.assign(first_seg); }
        if (empty_lines == 0) scratch_str_.push_back(' ');
        else scratch_str_.append(empty_lines, '\n');
        scratch_str_.append(src_.substr(cs, ce - cs));
    }

    out = is_multi ? make_arena_tok(start, true)
                   : YamlScalarTok{first_seg, NodeKind::String, false, true, false, false, bom_ + start};
    return true;
}


YamlScalarTok YamlLexBase::make_arena_tok(size_t off, bool plain) {
    const uint32_t aoff = arena_.append(scratch_str_);
    return {arena_.view(aoff, static_cast<uint32_t>(scratch_str_.size())),
            NodeKind::String, true, plain, false, false, bom_ + off};
}

bool YamlLexBase::parse_key_scalar(int map_indent, bool in_flow, YamlScalarTok& ktok, Error& err) {
    if (try_lex_fast_bare_key(in_flow, ktok)) [[likely]] return true;
    if (peek() == '*') {
        std::string_view aname{}; size_t aoff = 0;
        if (!parse_alias_name(aname, aoff, err)) return false;
        const auto* rec = find_visible_symbol(aname);
        if (!rec || rec->open || !rec->is_scalar)
            return fail(err, ErrorCode::InvalidSyntax, aoff, "YAML mapping key must be scalar");
        ktok = rec->scalar_tok;
        ktok.is_merge_key = false;
        ktok.src_off = bom_ + aoff;
        return true;
    }
    const size_t koff = pos_;
    YamlNodeProps kprops{};
    if (!parse_properties(kprops, in_flow, err)) return false;
    if (in_flow) skip_flow_ws(); else skip_inline_ws();

    if (eof() || (!in_flow && (yaml_eol(peek()) || peek() == '#')) ||
        (in_flow && (peek() == ':' || peek() == ',' || peek() == '}'))) {
        ktok = {"", NodeKind::Null, false, true, false, false, bom_ + koff};
    } else if (peek() == '[' || peek() == '{') {
        return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML mapping key must be scalar");
    } else {
        if (!parse_quoted_or_plain(in_flow ? 0 : (map_indent + 1), in_flow, true, ktok, err)) return false;
    }
    if (!apply_scalar_tag(ktok, kprops.tag, koff, err)) return false;
    if (!kprops.anchor.empty()) {
        YamlSymbolRec srec{};
        srec.name = kprops.anchor;
        srec.src_pos = static_cast<uint32_t>(koff);
        srec.is_scalar = true;
        srec.scalar_tok = ktok;
        (void)register_symbol(srec);
    }
    return true;
}

void YamlLexBase::resolve_tok_span(const YamlScalarTok& tok, uint32_t& out_off, uint32_t& out_len, bool& out_arena) const noexcept {
    out_len = static_cast<uint32_t>(tok.sv.size());
    out_arena = tok.in_arena;
    out_off = (out_len == 0u) ? static_cast<uint32_t>(tok.src_off - bom_)
            : static_cast<uint32_t>(tok.sv.data() - (tok.in_arena ? arena_.base() : src_.data()));
}

bool YamlLexBase::try_insert_map_key(ScopeKeyGuard& guard, uint32_t koff, uint32_t klen, bool karena) {
    return guard.insert_unique(koff, klen, karena, src_.data(), src_.data() + src_.size(),
                               arena_, dedup_, dedup_init_, src_.size());
}

bool YamlLexBase::check_and_insert_map_key(
    ScopeKeyGuard& guard, uint32_t koff, uint32_t klen, bool karena, size_t err_off, Error& err) {
    if (!try_insert_map_key(guard, koff, klen, karena)) {
        err = Error{ErrorCode::InvalidSyntax, err_off, "duplicate YAML mapping key"};
        return false;
    }
    return true;
}

bool YamlLexBase::skip_flow_braces(Error& err) {
    int d = 0;
    while (!eof()) {
        const char c = peek();
        if (c == '"' || c == '\'') {
            YamlScalarTok dummy{};
            if (!parse_quoted_scalar(c, 0, true, dummy, err)) return false;
            continue;
        }
        if (c == '#') { skip_to_eol(); continue; }
        ++pos_;
        if (c == '{' || c == '[') ++d;
        else if ((c == '}' || c == ']') && --d == 0) return true;
    }
    return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed '{' in YAML merge");
}

bool YamlLexBase::skip_one_flow_val(Error& err) {
    skip_flow_ws();
    if (peek() == '{' || peek() == '[') return skip_flow_braces(err);
    if (peek() == '"' || peek() == '\'') {
        YamlScalarTok dummy{};
        return parse_quoted_scalar(peek(), 0, true, dummy, err);
    }
    while (!eof() && peek() != ',' && peek() != '}' && peek() != ']') {
        if (peek() == '#' && pos_ > 0u && yaml_ws(src_[pos_ - 1u])) { skip_to_eol(); continue; }
        ++pos_;
    }
    return true;
}

bool YamlLexBase::collect_merge_sources(
    int map_indent, bool in_flow, size_t depth,
    flexser::detail::SmallStack<YamlMergeRef, 16>& merges, Error& err) {
    if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML merge depth exceeded");
    if (in_flow) skip_flow_ws(); else skip_inline_ws();
    const uint32_t snap = current_epoch_snapshot();

    auto push_alias = [&](Error& e) -> bool {
        std::string_view aname{}; size_t aoff = 0;
        if (!parse_alias_name(aname, aoff, e)) return false;
        const uint32_t sid = find_visible_symbol_id(aname);
        if (sid == 0xFFFFFFFFu || symbols_[sid].open || !symbols_[sid].is_object)
            return fail(e, ErrorCode::InvalidSyntax, aoff, "invalid YAML merge target");
        merges.push_unchecked_within_cap(YamlMergeRef{sid, 0u, symbols_[sid].def_epoch});
        return true;
    };

    if (!in_flow && (eof() || yaml_eol(peek()) || peek() == '#')) {
        consume_line_tail();
        int col = -1;
        if (!advance_to_block_token(col, err, map_indent)) return false;
        if (col < 0) return fail(err, ErrorCode::InvalidSyntax, pos_, "empty YAML merge value");
        if (at_indicator('-')) {
            const int seq_ind = col;
            while (!eof()) {
                int ic = -1;
                if (!advance_to_block_token(ic, err, seq_ind)) return false;
                if (ic != seq_ind || at_doc_end_or_start() || peek() != '-') break;
                ++pos_; skip_inline_ws();
                if (peek() != '*' || !push_alias(err))
                    return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, pos_, "expected alias in block merge") : false;
                consume_line_tail();
            }
            return true;
        }
    }
    if (peek() == '*') return push_alias(err);
    if (peek() == '[') {
        ++pos_; skip_flow_ws();
        while (!eof() && peek() != ']') {
            if (peek() == '*') { if (!push_alias(err)) return false; }
            else if (peek() == '{') {
                merges.push_unchecked_within_cap(YamlMergeRef{0xFFFFFFFFu, static_cast<uint32_t>(pos_), snap});
                if (!skip_flow_braces(err)) return false;
            } else return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML merge sequence item must be mapping");
            skip_flow_ws();
            if (peek() == ',') { ++pos_; skip_flow_ws(); }
        }
        return (peek() == ']') ? (++pos_, true) : fail(err, ErrorCode::InvalidSyntax, pos_, "unclosed '[' in YAML merge");
    }
    if (peek() == '{') {
        merges.push_unchecked_within_cap(YamlMergeRef{0xFFFFFFFFu, static_cast<uint32_t>(pos_), snap});
        return skip_flow_braces(err);
    }
    return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML merge target must be mapping or alias");
}

namespace {

class YamlDomParser : public YamlLexBase {
public:
    YamlDomParser(std::string_view raw_input, std::string_view body_sv, size_t bom,
                  bool validate_utf8, TapeBuilder& tb, FastKeyDedupTable& dedup)
        : YamlLexBase(raw_input, body_sv, bom, validate_utf8, tb.arena(), dedup),
          emit_(tb, (body_sv.size() / 3u) + 32u) {}

    [[nodiscard]] Result<void> parse_stream() {
        Error err{};
        if (!check_prolog(err) || !run_root(err) || !finish_stream(err)) return normalize_error(err);
        return {};
    }

private:
    uint32_t reg_dom_anchor(std::string_view name, uint32_t idx, bool open, bool is_obj,
                            bool is_scalar = false, const YamlScalarTok* stok = nullptr) {
        if (name.empty()) return 0xFFFFFFFFu;
        YamlSymbolRec srec{};
        srec.name = name;
        srec.dom_tape_idx = idx;
        srec.open = open;
        srec.is_object = is_obj;
        srec.is_scalar = is_scalar;
        if (stok) srec.scalar_tok = *stok;
        return register_symbol(srec);
    }

    void emit_null(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, size_t off) {
        (void)emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(off), 0u, false, false);
    }

    uint32_t emit_scalar_tok(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, const YamlScalarTok& tok) {
        if (tok.kind == NodeKind::Null)
            return emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena,
                                   static_cast<uint32_t>(tok.src_off - bom_), 0u, false, false);
        uint32_t voff = 0, vlen = 0; bool varena = false;
        resolve_tok_span(tok, voff, vlen, varena);
        return emit_.emit_leaf(tok.kind, parent_idx, koff, klen, karena, voff, vlen, varena, tok.bool_val);
    }

    bool emit_tagged_scalar(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        YamlScalarTok& tok, const YamlNodeProps& props, size_t poff, Error& err) {
        if (!apply_scalar_tag(tok, props.tag, poff, err)) return false;
        const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, tok);
        (void)reg_dom_anchor(props.anchor, lidx, false, false, true, &tok);
        return true;
    }

    bool run_root(Error& err) {
        int col = -1;
        if (!advance_to_block_token(col, err, -1)) return false;
        if (eof() || at_doc_marker('.')) emit_null(0u, 0u, 0u, false, pos_);
        else if (!parse_block_node(0u, 0u, 0u, false, -1, true, 0u, err)) return false;
        emit_.finish();
        return true;
    }

    bool emit_alias_clone(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, Error& err) {
        std::string_view aname{}; size_t aoff = 0;
        if (!parse_alias_name(aname, aoff, err)) return false;
        const auto* rec = find_visible_symbol(aname);
        if (!rec || rec->open)
            return fail(err, ErrorCode::InvalidSyntax, aoff, "invalid or cyclic YAML alias");
        if (rec->dom_tape_idx != 0u) {
            return emit_.clone_subtree(rec->dom_tape_idx, parent_idx, koff, klen, karena, budget_) ||
                   fail(err, ErrorCode::InputTooLarge, aoff, "YAML expansion budget exceeded");
        }
        if (rec->is_scalar) {
            (void)emit_scalar_tok(parent_idx, koff, klen, karena, rec->scalar_tok);
            return true;
        }
        return fail(err, ErrorCode::InvalidSyntax, aoff, "invalid YAML alias");
    }

    bool apply_dom_merges(
        uint32_t map_idx, ScopeKeyGuard& guard,
        const flexser::detail::SmallStack<YamlMergeRef, 16>& merges, size_t depth, Error& err) {
        for (size_t i = 0; i < merges.size(); ++i) {
            const YamlMergeRef m = merges.data()[i];
            if (m.symbol_id != 0xFFFFFFFFu) {
                const uint32_t tidx = symbols_[m.symbol_id].dom_tape_idx;
                if (tidx == 0u || !emit_.merge_object_children(
                        tidx, map_idx, guard, dedup_, dedup_init_,
                        src_.data(), src_.data() + src_.size(), src_.size(), budget_))
                    return fail(err, ErrorCode::InputTooLarge, pos_, "YAML merge expansion budget exceeded");
            } else {
                const size_t saved_pos = pos_;
                const uint32_t saved_ep = max_visible_epoch_;
                const bool saved_sup = suppress_symbol_reg_;
                pos_ = m.inline_pos;
                max_visible_epoch_ = m.active_epoch;
                suppress_symbol_reg_ = true;
                YamlNodeProps p{};
                const bool ok = parse_properties(p, true, err) &&
                                parse_flow_mapping_entries(map_idx, guard, true, depth + 1u, p, err);
                pos_ = saved_pos;
                max_visible_epoch_ = saved_ep;
                suppress_symbol_reg_ = saved_sup;
                if (!ok) return false;
            }
        }
        return true;
    }

    bool parse_flow_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t arr_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = reg_dom_anchor(props.anchor, arr_idx, true, false);
        pos_ = soff + 1u;
        skip_flow_ws();
        if (peek() != ']') {
            for (;;) {
                if (!charge(1u, soff, err)) return false;
                skip_flow_ws();
                if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '['");
                if (peek() == ':' || has_key_colon_ahead(true)) {
                    const uint32_t mp = emit_.emit_container(NodeKind::Object, arr_idx, 0u, 0u, false);
                    uint32_t mk_off = static_cast<uint32_t>(pos_), mk_len = 0;
                    bool mk_arena = false;
                    if (peek() != ':') {
                        YamlScalarTok ktok{};
                        if (!parse_key_scalar(0, true, ktok, err)) return false;
                        skip_flow_ws();
                        if (peek() != ':') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':'");
                        resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    }
                    ++pos_;
                    skip_flow_ws();
                    if (peek() == ',' || peek() == ']') emit_null(mp, mk_off, mk_len, mk_arena, pos_);
                    else if (!parse_flow_node(mp, mk_off, mk_len, mk_arena, depth + 1u, false, err)) return false;
                    emit_.close_container(mp);
                } else if (!parse_flow_node(arr_idx, 0u, 0u, false, depth + 1u, false, err)) {
                    return false;
                }
                skip_flow_ws();
                if (peek() == ']') break;
                if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
                ++pos_; skip_flow_ws();
                if (peek() == ']') break;
            }
        }
        ++pos_;
        emit_.close_container(arr_idx);
        close_symbol(aid, false);
        return true;
    }

    bool parse_flow_mapping_entries(
        uint32_t map_idx, ScopeKeyGuard& guard, bool is_merge_replay,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t moff = pos_;
        if (!validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        pos_ = moff + 1u;
        skip_flow_ws();
        flexser::detail::SmallStack<YamlMergeRef, 16> merges{};
        if (peek() != '}') {
            for (;;) {
                if (!charge(1u, moff, err)) return false;
                skip_flow_ws();
                if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '{'");
                if (at_indicator('?')) { ++pos_; skip_flow_ws(); }
                YamlScalarTok ktok{};
                if (peek() == ':') ktok = {"", NodeKind::Null, false, true, false, false, bom_ + pos_};
                else if (!parse_key_scalar(0, true, ktok, err)) return false;
                skip_flow_ws();
                const bool has_colon = (peek() == ':');
                if (has_colon) { ++pos_; skip_flow_ws(); }

                if (ktok.is_merge_key && has_colon) {
                    if (!collect_merge_sources(-1, true, depth + 1u, merges, err)) return false;
                } else {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    if (!try_insert_map_key(guard, mk_off, mk_len, mk_arena)) {
                        if (!is_merge_replay) {
                            err = Error{ErrorCode::InvalidSyntax, ktok.src_off, "duplicate YAML mapping key"};
                            return false;
                        }
                        if (has_colon && peek() != ',' && peek() != '}' && !skip_one_flow_val(err)) return false;
                    } else {
                        if (!has_colon || peek() == ',' || peek() == '}')
                            emit_null(map_idx, mk_off, mk_len, mk_arena, pos_);
                        else if (!parse_flow_node(map_idx, mk_off, mk_len, mk_arena, depth + 1u, false, err)) return false;
                    }
                }
                skip_flow_ws();
                if (peek() == '}') break;
                if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or '}' in YAML flow mapping");
                ++pos_; skip_flow_ws();
                if (peek() == '}') break;
            }
        }
        ++pos_;
        return apply_dom_merges(map_idx, guard, merges, depth, err);
    }

    bool parse_flow_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = reg_dom_anchor(props.anchor, map_idx, true, true);
        ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        const bool ok = parse_flow_mapping_entries(map_idx, guard, false, depth, props, err);
        emit_.close_container(map_idx);
        close_symbol(aid, true);
        return ok;
    }

    bool parse_flow_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, bool is_key, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_flow_ws();
        if (peek() == '*') return emit_alias_clone(parent_idx, koff, klen, karena, err);
        const size_t foff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, true, err)) return false;
        skip_flow_ws();
        if (peek() == '[') return parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err);
        if (peek() == '{') return parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);

        YamlScalarTok tok{"", NodeKind::Null, false, true, false, false, bom_ + foff};
        if (!eof() && peek() != ',' && peek() != ']' && peek() != '}' && !(is_key && peek() == ':')) {
            if (!parse_quoted_or_plain(0, true, is_key, tok, err)) return false;
        }
        return emit_tagged_scalar(parent_idx, koff, klen, karena, tok, props, foff, err);
    }

    bool parse_block_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int seq_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t seq_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = reg_dom_anchor(props.anchor, seq_idx, true, false);

        while (!eof()) {
            int col = -1;
            if (!advance_to_block_token(col, err, seq_indent)) return false;
            if (col < seq_indent || (col == 0 && at_doc_end_or_start())) break;
            if (col != seq_indent || !at_indicator('-')) {
                if (col > seq_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "unexpected indentation in YAML block sequence");
                break;
            }
            if (!charge(1u, pos_, err)) return false;
            const size_t doff = pos_++;
            skip_inline_ws();
            if (eof() || yaml_eol(peek()) || peek() == '#') {
                consume_line_tail();
                int cc = -1;
                if (!advance_to_block_token(cc, err, seq_indent)) return false;
                if (cc <= seq_indent || (cc == 0 && at_doc_end_or_start()))
                    emit_null(seq_idx, 0u, 0u, false, doff);
                else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) return false;
            } else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) return false;
        }
        emit_.close_container(seq_idx);
        close_symbol(aid, false);
        return true;
    }

    bool parse_block_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t moff = pos_;
        if (!validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = reg_dom_anchor(props.anchor, map_idx, true, true);

        ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        flexser::detail::SmallStack<YamlMergeRef, 16> merges{};

        bool first = true;
        while (!eof()) {
            int col = map_indent;
            if (!first) {
                if (!advance_to_block_token(col, err, map_indent)) return false;
                if (col < map_indent || (col == 0 && at_doc_end_or_start())) break;
                if (col != map_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "bad indentation in YAML block mapping");
            }
            first = false;
            if (!charge(1u, pos_, err)) return false;

            YamlScalarTok ktok{};
            if (at_indicator('?')) {
                const size_t qoff = pos_++;
                skip_inline_ws();
                if (eof() || yaml_eol(peek()) || peek() == '#') {
                    consume_line_tail();
                    int kc = -1;
                    if (!advance_to_block_token(kc, err, map_indent)) return false;
                    if (kc > map_indent) {
                        if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                        consume_line_tail();
                    } else ktok = {"", NodeKind::Null, false, true, false, false, bom_ + qoff};
                } else {
                    if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                    consume_line_tail();
                }
                int vc = -1;
                if (!advance_to_block_token(vc, err, map_indent)) return false;
                if (vc == map_indent && at_indicator(':')) {
                    ++pos_;
                } else {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    if (!check_and_insert_map_key(guard, mk_off, mk_len, mk_arena, ktok.src_off, err)) return false;
                    emit_null(map_idx, mk_off, mk_len, mk_arena, qoff);
                    continue;
                }
            } else {
                if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                skip_inline_ws();
                if (!at_indicator(':')) return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':' after YAML mapping key");
                ++pos_;
            }

            if (ktok.is_merge_key) {
                if (!collect_merge_sources(map_indent, false, depth + 1u, merges, err)) return false;
            } else {
                uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                if (!check_and_insert_map_key(guard, mk_off, mk_len, mk_arena, ktok.src_off, err) ||
                    !parse_mapping_value_after_colon(map_idx, mk_off, mk_len, mk_arena, map_indent, depth + 1u, err)) return false;
            }
        }
        if (!apply_dom_merges(map_idx, guard, merges, depth, err)) return false;
        emit_.close_container(map_idx);
        close_symbol(aid, true);
        return true;
    }

    bool enter_block_map_at(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, int col, size_t depth, const YamlNodeProps& props, size_t eoff, Error& err) {
        if (line_has_tab_indent()) return fail(err, ErrorCode::InvalidSyntax, eoff, "tabs forbidden for YAML indentation");
        return (col > parent_indent)
            ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block mapping");
    }

    bool enter_block_seq_at(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, int col, size_t depth,
        const YamlNodeProps& props, size_t eoff, Error& err) {
        if (line_has_tab_indent()) return fail(err, ErrorCode::InvalidSyntax, eoff, "tabs forbidden for YAML indentation");
        return (col > parent_indent || (allow_indentless_seq && col == parent_indent))
            ? parse_block_sequence(parent_idx, koff, klen, karena, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block sequence");
    }

    bool parse_mapping_value_after_colon(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, Error& err) {
        skip_inline_ws();
        const size_t val_off = pos_;
        if (eof() || yaml_eol(peek()) || peek() == '#') {
            consume_line_tail();
            int vc = -1;
            if (!advance_to_block_token(vc, err, map_indent)) return false;
            if (vc < 0 || vc < map_indent || (vc == 0 && at_doc_end_or_start()) ||
                (vc == map_indent && !at_indicator('-'))) {
                emit_null(parent_idx, koff, klen, karena, val_off);
                return true;
            }
            return parse_block_node(parent_idx, koff, klen, karena, map_indent, true, depth, err);
        }
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, map_indent, depth, err);
    }

    bool parse_after_newline_props(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        consume_line_tail();
        int nc = -1;
        if (!advance_to_block_token(nc, err, parent_indent)) return false;
        if (nc < 0 || nc <= parent_indent || (nc == 0 && at_doc_end_or_start())) {
            if (nc == parent_indent && allow_indentless_seq && at_indicator('-'))
                return parse_block_sequence(parent_idx, koff, klen, karena, nc, depth, props, err);
            YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, bom_ + poff};
            return emit_tagged_scalar(parent_idx, koff, klen, karena, ntok, props, poff, err);
        }
        return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, poff, err);
    }

    bool parse_inline_or_nested_value(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_inline_ws();
        if (peek() == '*')
            return emit_alias_clone(parent_idx, koff, klen, karena, err) && finish_line(err, "trailing chars after YAML alias");
        const size_t poff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        skip_inline_ws();
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(parent_idx, koff, klen, karena, parent_indent, true, depth, props, poff, err);
        if (peek() == '[' || peek() == '{') {
            const bool ok = (peek() == '[')
                ? parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err)
                : parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);
            return ok && finish_line(err, "trailing chars after YAML flow collection");
        }
        YamlScalarTok stok{};
        if (peek() == '|' || peek() == '>') {
            if (!parse_block_scalar(parent_indent, stok, err)) return false;
        } else if (!parse_quoted_or_plain(parent_indent + 1, false, false, stok, err) ||
                   !finish_line(err, "trailing token in YAML scalar")) {
            return false;
        }
        return emit_tagged_scalar(parent_idx, koff, klen, karena, stok, props, poff, err);
    }

    bool parse_block_node_with_props(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        const int col = current_column();
        if (at_indicator('-'))
            return enter_block_seq_at(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, col, depth, props, pos_, err);
        if (has_key_colon_ahead(false))
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, props, pos_, err);
        pos_ = poff;
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    bool parse_block_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        int col = -1;
        if (!advance_to_block_token(col, err, parent_indent)) return false;
        if (col < 0 || at_doc_end_or_start()) {
            emit_null(parent_idx, koff, klen, karena, pos_);
            return true;
        }
        if (has_key_colon_ahead(false))
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, pos_, err);
        if (peek() == '*') {
            const size_t aoff = pos_;
            std::string_view aname{}; size_t dummy = 0;
            if (!parse_alias_name(aname, dummy, err)) return false;
            skip_inline_ws();
            pos_ = aoff;
            if (at_indicator(':'))
                return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, aoff, err);
            if (!emit_alias_clone(parent_idx, koff, klen, karena, err)) return false;
            consume_line_tail();
            return true;
        }
        const size_t saved = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        if (props.anchor.empty() && props.tag.empty())
            return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        skip_inline_ws();
        if (at_indicator(':') || has_key_colon_ahead(false)) {
            pos_ = saved;
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, saved, err);
        }
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        if (at_indicator('-'))
            return enter_block_seq_at(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, col, depth, props, saved, err);
        pos_ = saved;
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    RawTapeEmitter emit_;
};

void write_yaml_dom_scalar(flexser::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) sink.put_raw("null", 4);
    else if (n.kind() == NodeKind::Bool) sink.put_bool(n.as<bool>());
    else if (n.kind() == NodeKind::String) flexser::yaml::detail::put_yaml_scalar(sink, n.text());
    else sink.put_sv(n.text());
}

void write_dom_yaml(flexser::detail::ByteSink& sink, Node node, size_t indent) {
    if (!node.first_child()) {
        sink.put_spaces(indent);
        if (node.is_object() || node.is_element()) sink.put_sv("{}");
        else if (node.is_array()) sink.put_sv("[]");
        else write_yaml_dom_scalar(sink, node);
        sink.put_char('\n');
        return;
    }
    if (node.is_object() || node.is_element()) {
        for (Node c : node.all_children()) {
            sink.put_spaces(indent);
            flexser::yaml::detail::put_yaml_scalar(sink, c.name());
            if (c.is_null()) sink.put_raw(": null\n", 7);
            else if (c.is_container()) {
                if (!c.first_child()) sink.put_raw(c.is_array() ? ": []\n" : ": {}\n", 5);
                else { sink.put_2chars(':', '\n'); write_dom_yaml(sink, c, indent + 2u); }
            } else {
                sink.put_2chars(':', ' '); write_yaml_dom_scalar(sink, c); sink.put_char('\n');
            }
        }
        return;
    }
    for (Node child : node.all_children()) {
        sink.put_spaces(indent);
        sink.put_char('-');
        if (child.is_container() && child.first_child()) { sink.put_char('\n'); write_dom_yaml(sink, child, indent + 2u); }
        else { sink.put_char(' '); write_dom_yaml(sink, child, 0u); }
    }
}

} // namespace

Result<void> validate_yaml_core(std::string_view raw_input, bool validate_utf8) {
    YamlSkipTarget skip{};
    return read_yaml_direct(raw_input, skip, false, validate_utf8);
}

Result<void> parse_yaml_dom_core(Document& doc, std::string_view raw_input, bool validate_utf8) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view body_sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(body_sv);
    tls_yaml_scratch().reset_for_parse();
    auto& scratch = CoreStagingTree::tls_scratch();
    TapeBuilder tape(doc, Format::Yaml, body_sv.data(), body_sv.size(), (body_sv.size() / 3u) + 32u);
    YamlDomParser parser(raw_input, body_sv, bom, validate_utf8, tape, scratch.fast_dedup);
    auto res = parser.parse_stream();
    scratch.fast_dedup.release_if_huge(262144u);
    return res;
}

void write_yaml_dom_core(flexser::detail::ByteSink& sink, const Document& doc) {
    write_dom_yaml(sink, doc.root(), 0u);
}

} // namespace flexser::core::yaml_core
