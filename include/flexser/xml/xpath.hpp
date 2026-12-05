// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/xpath.hpp — Thin Public XPath Header (Compiled in `libflexser`)
// ============================================================================

#include "../core/document.hpp"
#include "../core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::xml {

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
    std::string tag{};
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
    [[nodiscard]] static Result<CompiledXPath> compile(std::string_view expr);
    [[nodiscard]] std::vector<XPathHit> eval(const Document& doc) const;
    [[nodiscard]] constexpr bool is_count_query() const noexcept { return is_count_expr_; }
    [[nodiscard]] size_t eval_count(const Document& doc) const { return count(doc); }
    [[nodiscard]] size_t count(const Document& doc) const;

private:
    [[nodiscard]] static Result<void> parse_quoted_literal(
        std::string_view expr, size_t& pos, std::string& out_lit);
    [[nodiscard]] static Result<void> parse_predicate(
        std::string_view expr, size_t& pos, XPathPredicate& pred);
    [[nodiscard]] static bool matches_tag(
        const Document& doc, uint32_t idx, const TapeNode& tn, const XPathStep& st) noexcept;
    [[nodiscard]] static bool matches_non_positional_preds(
        const Document& doc, uint32_t idx, const XPathStep& st) noexcept;
    template <typename HitFn>
    static void visit_single_descendant_step(
        const Document& doc, const XPathStep& st, HitFn&& on_hit);
    static void step_from_node(
        const Document& doc, uint32_t ctx_idx, const XPathStep& st, std::vector<uint32_t>& out);

    std::vector<XPathStep> steps_{};
    bool is_count_expr_ = false;
};

[[nodiscard]] Result<std::vector<XPathHit>> xpath(const Document& doc, std::string_view expr);
[[nodiscard]] Result<size_t> xpath_count(const Document& doc, std::string_view expr);

} // namespace flexser::xml
