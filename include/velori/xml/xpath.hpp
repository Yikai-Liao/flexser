// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/xpath.hpp — Stateless Compiled XPath Evaluator Over Sealed 16B Tape
// ----------------------------------------------------------------------------
// Unifies `eval` and `count` single-step fast paths into a single visitor
// (`visit_descendant_step`), decomposes axis evaluation cleanly (`CC <= 20`),
// and operates 100% statelessly on `const Document` without mutating caches.
// ============================================================================

#include "../core/document.hpp"
#include "../core/result.hpp"
#include "../core/simd_scan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace velori::xml {

enum class XPathAxis : uint8_t {
    Child = 0,
    Descendant,
    Self,
    Parent,
    Ancestor,
    FollowingSibling,
};

enum class PredicateKind : uint8_t {
    AttrExists = 0,
    AttrEquals,
    AttrContains,
    TextEquals,
    TextContains,
    ChildTextEquals,
    Position,
};

struct XPathPredicate {
    PredicateKind kind = PredicateKind::AttrExists;
    std::string key{};
    std::string val{};
    size_t pos_1based = 0;
};

struct XPathStep {
    XPathAxis axis = XPathAxis::Child;
    std::string tag{}; // `"*"` or `""` matches any element
    uint64_t tag_w0 = 0;
    std::vector<XPathPredicate> predicates{};
    bool select_attr = false;
    std::string attr_name{};
};

struct XPathHit {
    Node node{};
    std::string_view attr_value{};
    bool is_attribute = false;

    [[nodiscard]] std::string_view value() const noexcept {
        return is_attribute ? attr_value : node.text();
    }
};

class CompiledXPath {
public:
    [[nodiscard]] static Result<CompiledXPath> compile(std::string_view expr) {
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

            // Check explicit axis prefix (`descendant::`, `ancestor::`, `parent::`, `following-sibling::`, `child::`, `self::`)
            const size_t dbl_colon = expr.find("::", pos);
            const size_t next_slash = expr.find('/', pos);
            const size_t next_brack = expr.find('[', pos);
            if (dbl_colon != std::string_view::npos && dbl_colon < next_slash && dbl_colon < next_brack) {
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
                ++pos;
                const size_t ns = pos;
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
                if (step.tag != "*") {
                    step.tag_w0 = velori::detail::pack_first8(step.tag.data(), step.tag.size());
                }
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

    [[nodiscard]] std::vector<XPathHit> eval(const Document& doc) const {
        std::vector<XPathHit> hits;
        if (steps_.empty() || doc.node_count() <= 1u) return hits;

        // Fast single-step `//tag[pred]` direct flat-tape sweep!
        if (steps_.size() == 1u && steps_[0].axis == XPathAxis::Descendant && !steps_[0].select_attr) {
            hits.reserve(32u);
            visit_single_descendant_step(doc, steps_[0], [&](uint32_t idx) {
                hits.push_back(XPathHit{Node(&doc, idx), {}, false});
            });
            return hits;
        }

        std::vector<uint32_t> current{0u};
        std::vector<uint32_t> next_nodes;

        for (size_t si = 0; si < steps_.size(); ++si) {
            const XPathStep& st = steps_[si];
            if (st.select_attr) {
                auto collect = [&](Node nd) {
                    if (st.attr_name == "*") {
                        for (Attribute a : nd.attributes()) hits.push_back({nd, a.value(), true});
                    } else if (Attribute a = nd.attr(st.attr_name)) {
                        hits.push_back({nd, a.value(), true});
                    }
                };
                if (st.axis == XPathAxis::Descendant) {
                    std::vector<uint32_t> owners;
                    for (const auto idx : current) {
                        const Node root(&doc, idx);
                        if (root.is_element()) owners.push_back(idx);
                        for (Node n : root.descendants())
                            if (n.is_element()) owners.push_back(n.raw_index());
                    }
                    std::sort(owners.begin(), owners.end());
                    owners.erase(std::unique(owners.begin(), owners.end()), owners.end());
                    for (auto idx : owners) collect(Node(&doc, idx));
                } else {
                    for (auto idx : current) collect(Node(&doc, idx));
                }
                return hits;
            }
            next_nodes.clear();
            for (uint32_t ctx_idx : current) {
                step_from_node(doc, ctx_idx, st, next_nodes);
            }
            // Deduplicate & keep document order across multi-context axes
            if (current.size() > 1u || st.axis == XPathAxis::Ancestor || st.axis == XPathAxis::Parent) {
                std::sort(next_nodes.begin(), next_nodes.end());
                next_nodes.erase(std::unique(next_nodes.begin(), next_nodes.end()), next_nodes.end());
            }
            current.swap(next_nodes);
            if (current.empty()) break;
        }

        hits.reserve(current.size());
        for (uint32_t idx : current) {
            hits.push_back(XPathHit{Node(&doc, idx), {}, false});
        }
        return hits;
    }

    [[nodiscard]] constexpr bool is_count_query() const noexcept { return is_count_expr_; }
    [[nodiscard]] size_t eval_count(const Document& doc) const { return count(doc); }
    [[nodiscard]] size_t count(const Document& doc) const {
        if (steps_.empty() || doc.node_count() <= 1u) return 0;
        if (steps_.size() == 1u && steps_[0].axis == XPathAxis::Descendant && !steps_[0].select_attr) {
            size_t total = 0;
            visit_single_descendant_step(doc, steps_[0], [&](uint32_t) { ++total; });
            return total;
        }
        return eval(doc).size();
    }

private:
    [[nodiscard]] static Result<void> parse_quoted_literal(
        std::string_view expr, size_t& pos, std::string& out_lit) {
        const size_t n = expr.size();
        while (pos < n && static_cast<uint8_t>(expr[pos]) <= 0x20u) ++pos;
        if (pos >= n || (expr[pos] != '\'' && expr[pos] != '"')) {
            return Error{ErrorCode::InvalidXPath, pos, "expected quoted string literal in XPath predicate"};
        }
        const char q = expr[pos++];
        const size_t q_end = expr.find(q, pos);
        if (q_end == std::string_view::npos) {
            return Error{ErrorCode::InvalidXPath, pos, "unclosed string literal in XPath predicate"};
        }
        out_lit.assign(expr.substr(pos, q_end - pos));
        pos = q_end + 1u;
        return Result<void>{};
    }

    [[nodiscard]] static Result<void> parse_predicate(
        std::string_view expr, size_t& pos, XPathPredicate& pred) {
        const size_t close = expr.find(']', pos);
        if (close == std::string_view::npos) {
            return Error{ErrorCode::InvalidXPath, pos, "unclosed '[' in XPath predicate"};
        }
        std::string_view body = num::trim_ascii(expr.substr(pos, close - pos));
        if (body.empty()) return Error{ErrorCode::InvalidXPath, pos, "empty XPath predicate"};

        if (static_cast<uint8_t>(body[0] - '0') <= 9u) {
            const auto p = num::parse_u64(body);
            if (!p || *p == 0) return Error{ErrorCode::InvalidXPath, pos, "invalid positional index"};
            pred.kind = PredicateKind::Position;
            pred.pos_1based = static_cast<size_t>(*p);
            pos = close + 1u;
            return Result<void>{};
        }

        if (body.starts_with("contains(") && body.ends_with(')')) {
            std::string_view args = num::trim_ascii(body.substr(9u, body.size() - 10u));
            const size_t comma = args.find(',');
            if (comma == std::string_view::npos) return Error{ErrorCode::InvalidXPath, pos, "malformed contains()"};
            const std::string_view lhs = num::trim_ascii(args.substr(0, comma));
            size_t rpos = comma + 1u;
            auto lr = parse_quoted_literal(args, rpos, pred.val);
            if (!lr) return lr;
            if (lhs.starts_with('@')) {
                pred.kind = PredicateKind::AttrContains;
                pred.key.assign(lhs.substr(1u));
            } else {
                pred.kind = PredicateKind::TextContains;
            }
            pos = close + 1u;
            return Result<void>{};
        }

        if (body.starts_with('@')) {
            const size_t eq = body.find('=');
            if (eq == std::string_view::npos) {
                pred.kind = PredicateKind::AttrExists;
                pred.key.assign(num::trim_ascii(body.substr(1u)));
            } else {
                pred.kind = PredicateKind::AttrEquals;
                pred.key.assign(num::trim_ascii(body.substr(1u, eq - 1u)));
                size_t rpos = eq + 1u;
                auto lr = parse_quoted_literal(body, rpos, pred.val);
                if (!lr) return lr;
            }
            pos = close + 1u;
            return Result<void>{};
        }

        const size_t eq = body.find('=');
        if (eq != std::string_view::npos) {
            std::string_view lhs = num::trim_ascii(body.substr(0, eq));
            size_t rpos = eq + 1u;
            auto lr = parse_quoted_literal(body, rpos, pred.val);
            if (!lr) return lr;
            if (lhs == "." || lhs == "text()") {
                pred.kind = PredicateKind::TextEquals;
            } else {
                pred.kind = PredicateKind::ChildTextEquals;
                pred.key.assign(lhs);
            }
            pos = close + 1u;
            return Result<void>{};
        }

        return Error{ErrorCode::InvalidXPath, pos, "unsupported XPath predicate syntax"};
    }

    [[nodiscard]] static bool matches_tag(
        const Document& doc, uint32_t idx, const TapeNode& tn, const XPathStep& st) noexcept {
        if (tn.kind() != NodeKind::Element) return false;
        if (st.tag == "*" || st.tag.empty()) return true;
        const size_t tlen = st.tag.size();
        if (tn.matches_fast_key_len(tlen) && !tn.has_key_in_arena()) [[likely]] {
            const char* kp = core::TapeView{doc}.input_base() + tn.key_or_len;
            if (tlen <= 8u) {
                return velori::detail::pack_first8_fast(kp, tlen, core::TapeView{doc}.input_end()) == st.tag_w0;
            }
            return velori::detail::load_u64_le(kp) == st.tag_w0 &&
                   std::memcmp(kp + 8u, st.tag.data() + 8u, tlen - 8u) == 0;
        }
        return velori::detail::fast_eq(core::TapeView{doc}.node_key(idx), st.tag);
    }

    [[nodiscard]] static bool matches_non_positional_preds(
        const Document& doc, uint32_t idx, const XPathStep& st) noexcept {
        if (st.predicates.empty()) return true;
        const Node nd(&doc, idx);
        for (const auto& p : st.predicates) {
            switch (p.kind) {
                case PredicateKind::Position:
                    break;
                case PredicateKind::AttrExists:
                    if (p.key == "*" ? !nd.has_attrs() : !static_cast<bool>(nd.attr(p.key))) return false;
                    break;
                case PredicateKind::AttrEquals: {
                    const Attribute a = nd.attr(p.key);
                    if (!a || !velori::detail::fast_eq(a.value(), p.val)) return false;
                    break;
                }
                case PredicateKind::AttrContains: {
                    const Attribute a = nd.attr(p.key);
                    if (!a || a.value().find(p.val) == std::string_view::npos) return false;
                    break;
                }
                case PredicateKind::TextEquals:
                    if (!velori::detail::fast_eq(nd.text(), p.val)) return false;
                    break;
                case PredicateKind::TextContains:
                    if (nd.text().find(p.val) == std::string_view::npos) return false;
                    break;
                case PredicateKind::ChildTextEquals: {
                    const Node ch = nd.child(p.key);
                    if (!ch || !velori::detail::fast_eq(ch.text(), p.val)) return false;
                    break;
                }
            }
        }
        return true;
    }

    // Unified single-step `//tag[pred]` flat-tape sweep shared by `eval` and `count`!
    template <typename HitFn>
    static void visit_single_descendant_step(
        const Document& doc, const XPathStep& st, HitFn&& on_hit) {
        const TapeNode* const nodes = core::TapeView{doc}.raw_nodes();
        const auto total = static_cast<uint32_t>(doc.node_count());
        size_t pos_target = 0;
        for (const auto& p : st.predicates) {
            if (p.kind == PredicateKind::Position) pos_target = p.pos_1based;
        }
        size_t seen = 0;
        for (uint32_t i = 1u; i < total; ++i) {
            const TapeNode& tn = nodes[i];
            if (!matches_tag(doc, i, tn, st)) continue;
            if (!matches_non_positional_preds(doc, i, st)) continue;
            ++seen;
            if (pos_target != 0 && seen != pos_target) continue;
            on_hit(i);
            if (pos_target != 0) return;
        }
    }

    static void step_from_node(
        const Document& doc, uint32_t ctx_idx, const XPathStep& st, std::vector<uint32_t>& out) {
        const TapeNode* const nodes = core::TapeView{doc}.raw_nodes();
        size_t pos_target = 0;
        for (const auto& p : st.predicates) {
            if (p.kind == PredicateKind::Position) pos_target = p.pos_1based;
        }
        size_t seen = 0;
        auto consider = [&](uint32_t cand) -> bool {
            if (!matches_tag(doc, cand, nodes[cand], st)) return true;
            if (!matches_non_positional_preds(doc, cand, st)) return true;
            ++seen;
            if (pos_target == 0 || seen == pos_target) {
                out.push_back(cand);
                if (pos_target != 0) return false;
            }
            return true;
        };

        switch (st.axis) {
            case XPathAxis::Self:
                if (ctx_idx != 0u) (void)consider(ctx_idx);
                break;
            case XPathAxis::Parent: {
                if (ctx_idx != 0u) {
                    const uint32_t p = nodes[ctx_idx].parent;
                    if (p != 0u && p != TapeNode::kNullIdx) (void)consider(p);
                }
                break;
            }
            case XPathAxis::Ancestor: {
                uint32_t p = (ctx_idx != 0u) ? nodes[ctx_idx].parent : TapeNode::kNullIdx;
                while (p != 0u && p != TapeNode::kNullIdx) {
                    if (!consider(p)) break;
                    p = nodes[p].parent;
                }
                break;
            }
            case XPathAxis::FollowingSibling: {
                if (ctx_idx == 0u) break;
                const uint32_t par = nodes[ctx_idx].parent;
                if (par == TapeNode::kNullIdx) break;
                const uint32_t end = nodes[par].val_or_end;
                uint32_t cur = nodes[ctx_idx].is_container() ? nodes[ctx_idx].val_or_end : (ctx_idx + 1u);
                while (cur < end) {
                    if (!consider(cur)) break;
                    cur = nodes[cur].is_container() ? nodes[cur].val_or_end : (cur + 1u);
                }
                break;
            }
            case XPathAxis::Child: {
                if (!nodes[ctx_idx].is_container()) break;
                const uint32_t end = nodes[ctx_idx].val_or_end;
                uint32_t cur = ctx_idx + 1u;
                while (cur < end) {
                    if (!consider(cur)) break;
                    cur = nodes[cur].is_container() ? nodes[cur].val_or_end : (cur + 1u);
                }
                break;
            }
            case XPathAxis::Descendant: {
                if (!nodes[ctx_idx].is_container()) break;
                const uint32_t end = nodes[ctx_idx].val_or_end;
                for (uint32_t cur = ctx_idx + 1u; cur < end; ++cur) {
                    if (!consider(cur)) break;
                }
                break;
            }
        }
    }

    std::vector<XPathStep> steps_{};
    bool is_count_expr_ = false;
};

[[nodiscard]] inline Result<std::vector<XPathHit>> xpath(const Document& doc, std::string_view expr) {
    auto cx = CompiledXPath::compile(expr);
    if (!cx) return cx.error();
    return cx->eval(doc);
}

[[nodiscard]] inline Result<size_t> xpath_count(const Document& doc, std::string_view expr) {
    auto cx = CompiledXPath::compile(expr);
    if (!cx) return cx.error();
    return cx->count(doc);
}

} // namespace velori::xml
