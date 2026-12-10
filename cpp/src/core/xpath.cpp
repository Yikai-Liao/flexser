// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/core/xpath.hpp>
#include <flexser/core/simd_scan.hpp>

#include <algorithm>
#include <cstring>

namespace flexser::core::xpath {

Result<CompiledXPath> CompiledXPath::compile(std::string_view expr) {
    expr = num::trim_ascii(expr);
    if (expr.empty()) return Error{ErrorCode::InvalidXPath, 0, "empty XPath expression"};
    CompiledXPath out{};
    if (expr.starts_with("count(") && expr.ends_with(')')) {
        out.is_count_expr_ = true;
        expr = num::trim_ascii(expr.substr(6u, expr.size() - 7u));
        if (expr.empty()) return Error{ErrorCode::InvalidXPath, 6, "empty count() XPath argument"};
    }
    size_t pos = 0;
    const size_t n = expr.size();
    while (pos < n) {
        XPathStep step{};
        if (expr.substr(pos).starts_with("//")) {
            step.axis = XPathAxis::Descendant;
            pos += 2u;
        } else if (expr[pos] == '/') {
            step.axis = XPathAxis::Child;
            pos += 1u;
        } else if (!out.steps_.empty()) {
            return Error{ErrorCode::InvalidXPath, pos, "expected '/' between XPath steps"};
        }
        if (pos >= n) return Error{ErrorCode::InvalidXPath, pos, "trailing '/' in XPath"};

        const size_t dbl_colon = expr.find("::", pos);
        if (dbl_colon != std::string_view::npos && dbl_colon < expr.find('/', pos) && dbl_colon < expr.find('[', pos)) {
            const std::string_view ax = expr.substr(pos, dbl_colon - pos);
            if (ax == "child") step.axis = XPathAxis::Child;
            else if (ax == "descendant") step.axis = XPathAxis::Descendant;
            else if (ax == "self") step.axis = XPathAxis::Self;
            else if (ax == "parent") step.axis = XPathAxis::Parent;
            else if (ax == "ancestor") step.axis = XPathAxis::Ancestor;
            else if (ax == "following-sibling") step.axis = XPathAxis::FollowingSibling;
            else return Error{ErrorCode::InvalidXPath, pos, "unsupported XPath axis"};
            pos = dbl_colon + 2u;
        }

        if (pos < n && expr[pos] == '@') {
            step.select_attr = true;
            const size_t ns = ++pos;
            while (pos < n && expr[pos] != '/' && expr[pos] != '[') ++pos;
            if (pos == ns) return Error{ErrorCode::InvalidXPath, ns, "empty '@attribute' selector"};
            step.attr_name.assign(expr.substr(ns, pos - ns));
        } else if (expr.substr(pos, 2u) == "..") {
            step.axis = XPathAxis::Parent;
            step.tag = "*";
            pos += 2u;
        } else if (expr[pos] == '.') {
            step.axis = XPathAxis::Self;
            step.tag = "*";
            ++pos;
        } else {
            const size_t ts = pos;
            while (pos < n && expr[pos] != '/' && expr[pos] != '[') ++pos;
            if (pos == ts) return Error{ErrorCode::InvalidXPath, ts, "missing step node test"};
            std::string_view raw_t = num::trim_ascii(expr.substr(ts, pos - ts));
            if (raw_t == "text()" || raw_t == "node()") raw_t = "*";
            step.tag.assign(raw_t);
            if (step.tag != "*") step.tag_w0 = flexser::detail::pack_first8(step.tag.data(), step.tag.size());
        }

        while (pos < n && expr[pos] == '[') {
            ++pos;
            XPathPredicate pred{};
            auto pr = parse_predicate(expr, pos, pred);
            if (!pr) return pr.error();
            step.predicates.push_back(std::move(pred));
        }
        out.steps_.push_back(std::move(step));
    }
    return out;
}

std::vector<XPathHit> CompiledXPath::eval(const Document& doc) const {
    std::vector<XPathHit> hits;
    if (steps_.empty() || doc.node_count() <= 1u) return hits;
    std::vector<uint32_t> current{0u}, next_nodes;

    for (const XPathStep& st : steps_) {
        if (st.select_attr) {
            if (st.axis == XPathAxis::Descendant) {
                next_nodes.clear();
                const XPathStep elem_st{XPathAxis::Descendant, "*"};
                for (uint32_t idx : current) {
                    if (idx != 0u && Node(&doc, idx).is_element()) next_nodes.push_back(idx);
                    step_from_node(doc, idx, elem_st, next_nodes);
                }
                std::sort(next_nodes.begin(), next_nodes.end());
                next_nodes.erase(std::unique(next_nodes.begin(), next_nodes.end()), next_nodes.end());
                current.swap(next_nodes);
            }
            for (uint32_t idx : current) {
                const Node nd(&doc, idx);
                if (st.attr_name == "*") {
                    for (Attribute a : nd.attributes()) hits.push_back({nd, a.value(), true});
                } else if (Attribute a = nd.attr(st.attr_name)) {
                    hits.push_back({nd, a.value(), true});
                }
            }
            return hits;
        }
        next_nodes.clear();
        for (uint32_t ctx_idx : current) step_from_node(doc, ctx_idx, st, next_nodes);
        if (current.size() > 1u || st.axis == XPathAxis::Ancestor || st.axis == XPathAxis::Parent) {
            std::sort(next_nodes.begin(), next_nodes.end());
            next_nodes.erase(std::unique(next_nodes.begin(), next_nodes.end()), next_nodes.end());
        }
        current.swap(next_nodes);
        if (current.empty()) break;
    }
    hits.reserve(current.size());
    for (uint32_t idx : current) hits.push_back({Node(&doc, idx), {}, false});
    return hits;
}

Result<void> CompiledXPath::parse_quoted_literal(std::string_view expr, size_t& pos, std::string& out_lit) {
    while (pos < expr.size() && static_cast<uint8_t>(expr[pos]) <= 0x20u) ++pos;
    if (pos >= expr.size() || (expr[pos] != '\'' && expr[pos] != '"'))
        return Error{ErrorCode::InvalidXPath, pos, "expected quoted string literal in XPath predicate"};
    const char q = expr[pos++];
    const size_t q_end = expr.find(q, pos);
    if (q_end == std::string_view::npos)
        return Error{ErrorCode::InvalidXPath, pos, "unclosed string literal in XPath predicate"};
    out_lit.assign(expr.substr(pos, q_end - pos));
    pos = q_end + 1u;
    return {};
}

Result<void> CompiledXPath::parse_predicate(std::string_view expr, size_t& pos, XPathPredicate& pred) {
    const size_t close = expr.find(']', pos);
    if (close == std::string_view::npos) return Error{ErrorCode::InvalidXPath, pos, "unclosed '[' in XPath predicate"};
    const std::string_view body = num::trim_ascii(expr.substr(pos, close - pos));
    if (body.empty()) return Error{ErrorCode::InvalidXPath, pos, "empty XPath predicate"};

    if (static_cast<uint8_t>(body[0] - '0') <= 9u) {
        const auto p = num::parse_u64(body);
        if (!p || *p == 0) return Error{ErrorCode::InvalidXPath, pos, "invalid positional index"};
        pred.kind = PredicateKind::Position;
        pred.pos_1based = static_cast<size_t>(*p);
        pos = close + 1u;
        return {};
    }
    if (body.starts_with("contains(") && body.ends_with(')')) {
        const std::string_view args = num::trim_ascii(body.substr(9u, body.size() - 10u));
        const size_t comma = args.find(',');
        if (comma == std::string_view::npos) return Error{ErrorCode::InvalidXPath, pos, "malformed contains()"};
        const std::string_view lhs = num::trim_ascii(args.substr(0, comma));
        size_t rpos = comma + 1u;
        if (auto lr = parse_quoted_literal(args, rpos, pred.val); !lr) return lr;
        pred.kind = lhs.starts_with('@') ? PredicateKind::AttrContains : PredicateKind::TextContains;
        if (lhs.starts_with('@')) pred.key.assign(lhs.substr(1u));
        pos = close + 1u;
        return {};
    }
    const size_t eq = body.find('=');
    if (body.starts_with('@') && eq == std::string_view::npos) {
        pred.kind = PredicateKind::AttrExists;
        pred.key.assign(num::trim_ascii(body.substr(1u)));
        pos = close + 1u;
        return {};
    }
    if (eq != std::string_view::npos) {
        const std::string_view lhs = num::trim_ascii(body.substr(0, eq));
        size_t rpos = eq + 1u;
        if (auto lr = parse_quoted_literal(body, rpos, pred.val); !lr) return lr;
        if (lhs.starts_with('@')) {
            pred.kind = PredicateKind::AttrEquals;
            pred.key.assign(num::trim_ascii(lhs.substr(1u)));
        } else if (lhs == "." || lhs == "text()") {
            pred.kind = PredicateKind::TextEquals;
        } else {
            pred.kind = PredicateKind::ChildTextEquals;
            pred.key.assign(lhs);
        }
        pos = close + 1u;
        return {};
    }
    return Error{ErrorCode::InvalidXPath, pos, "unsupported XPath predicate syntax"};
}

bool CompiledXPath::matches_tag(const Document& doc, uint32_t idx, const TapeNode& tn, const XPathStep& st) noexcept {
    if (tn.kind() != NodeKind::Element) return false;
    if (st.tag == "*" || st.tag.empty()) return true;
    const size_t tlen = st.tag.size();
    if (tn.matches_inline_key_len(tlen) && !tn.has_key_in_arena()) [[likely]] {
        const char* kp = core::TapeView{doc}.input_base() + tn.key_or_len;
        if (tlen <= 8u) return flexser::detail::pack_first8_bounded(kp, tlen, core::TapeView{doc}.input_end()) == st.tag_w0;
        return flexser::detail::load_u64_le(kp) == st.tag_w0 && std::memcmp(kp + 8u, st.tag.data() + 8u, tlen - 8u) == 0;
    }
    return flexser::detail::bytes_eq(core::TapeView{doc}.node_key(idx), st.tag);
}

bool CompiledXPath::matches_non_positional_preds(const Document& doc, uint32_t idx, const XPathStep& st) noexcept {
    if (st.predicates.empty()) return true;
    const Node nd(&doc, idx);
    for (const auto& p : st.predicates) {
        switch (p.kind) {
            case PredicateKind::Position: break;
            case PredicateKind::AttrExists:
                if (p.key == "*" ? !nd.has_attrs() : !static_cast<bool>(nd.attr(p.key))) return false;
                break;
            case PredicateKind::AttrEquals: {
                const Attribute a = nd.attr(p.key);
                if (!a || !flexser::detail::bytes_eq(a.value(), p.val)) return false;
                break;
            }
            case PredicateKind::AttrContains: {
                const Attribute a = nd.attr(p.key);
                if (!a || a.value().find(p.val) == std::string_view::npos) return false;
                break;
            }
            case PredicateKind::TextEquals:
                if (!flexser::detail::bytes_eq(nd.text(), p.val)) return false;
                break;
            case PredicateKind::TextContains:
                if (nd.text().find(p.val) == std::string_view::npos) return false;
                break;
            case PredicateKind::ChildTextEquals: {
                const Node ch = nd.child(p.key);
                if (!ch || !flexser::detail::bytes_eq(ch.text(), p.val)) return false;
                break;
            }
        }
    }
    return true;
}

void CompiledXPath::step_from_node(const Document& doc, uint32_t ctx_idx, const XPathStep& st, std::vector<uint32_t>& out) {
    const TapeNode* const nodes = core::TapeView{doc}.raw_nodes();
    size_t pos_target = 0, seen = 0;
    for (const auto& p : st.predicates)
        if (p.kind == PredicateKind::Position) pos_target = p.pos_1based;
    auto consider = [&](uint32_t cand) -> bool {
        if (!matches_tag(doc, cand, nodes[cand], st) || !matches_non_positional_preds(doc, cand, st)) return true;
        if (++seen == pos_target || pos_target == 0) {
            out.push_back(cand);
            if (pos_target != 0) return false;
        }
        return true;
    };

    switch (st.axis) {
        case XPathAxis::Self:
            if (ctx_idx != 0u) (void)consider(ctx_idx);
            break;
        case XPathAxis::Parent:
            if (ctx_idx != 0u && nodes[ctx_idx].parent != 0u && nodes[ctx_idx].parent != TapeNode::kNullIdx)
                (void)consider(nodes[ctx_idx].parent);
            break;
        case XPathAxis::Ancestor:
            for (uint32_t p = (ctx_idx != 0u) ? nodes[ctx_idx].parent : 0u; p != 0u && p != TapeNode::kNullIdx; p = nodes[p].parent)
                if (!consider(p)) break;
            break;
        case XPathAxis::FollowingSibling:
        case XPathAxis::Child: {
            const uint32_t par = (st.axis == XPathAxis::Child) ? ctx_idx : (ctx_idx ? nodes[ctx_idx].parent : TapeNode::kNullIdx);
            if (par == TapeNode::kNullIdx || !nodes[par].is_container()) break;
            const uint32_t end = nodes[par].val_or_end;
            uint32_t cur = (st.axis == XPathAxis::Child) ? (ctx_idx + 1u)
                         : (nodes[ctx_idx].is_container() ? nodes[ctx_idx].val_or_end : (ctx_idx + 1u));
            while (cur < end && consider(cur))
                cur = nodes[cur].is_container() ? nodes[cur].val_or_end : (cur + 1u);
            break;
        }
        case XPathAxis::Descendant: {
            const uint32_t end = (ctx_idx == 0u) ? static_cast<uint32_t>(doc.node_count())
                               : (nodes[ctx_idx].is_container() ? nodes[ctx_idx].val_or_end : 0u);
            for (uint32_t cur = ctx_idx + 1u; cur < end && consider(cur); ++cur) {}
            break;
        }
    }
}

Result<std::vector<XPathHit>> xpath(const Document& doc, std::string_view expr) {
    auto cx = CompiledXPath::compile(expr);
    if (!cx) return cx.error();
    return cx->eval(doc);
}

Result<size_t> xpath_count(const Document& doc, std::string_view expr) {
    auto cx = CompiledXPath::compile(expr);
    if (!cx) return cx.error();
    return cx->count(doc);
}

} // namespace flexser::core::xpath
