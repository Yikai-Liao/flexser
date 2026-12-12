// SPDX-License-Identifier: MIT

//! Universal 15-format read-only compiled XPath 1.0 query engine over the 16-byte [`Document`]
//! tape via the Named-Array Quotient-Tree Isomorphism (`Proposal 0001`), applying predicates
//! strictly in written left-to-right order with zero arena mutation.

use std::borrow::Cow;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::tape::{Document, Node, NodeKind, TapeNode};

/// Navigation axis of a compiled [`XPathStep`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum XPathAxis {
    /// Direct child elements (`/tag` or `child::tag`).
    Child,
    /// Transitive descendant elements (`//tag` or `descendant::tag`).
    Descendant,
    /// Context node itself (`.` or `self::tag`).
    SelfAxis,
    /// Immediate parent element (`..` or `parent::tag`).
    Parent,
    /// Transitive ancestor elements (`ancestor::tag`).
    Ancestor,
    /// Subsequent sibling elements under the same parent (`following-sibling::tag`).
    FollowingSibling,
}

/// Filter predicate attached to an [`XPathStep`], applied in written left-to-right order.
#[derive(Clone, Debug, PartialEq, Eq)]
enum Predicate {
    /// 1-based positional filter (`[1]`, `[2]`, ...).
    Position(usize),
    /// Attribute presence check (`[@id]`, `[@*]`).
    AttrExists(String),
    /// Exact attribute value match (`[@id='b1']`).
    AttrEquals { key: String, val: String },
    /// Substring attribute value match (`[contains(@id, 'b')]`).
    AttrContains { key: String, val: String },
    /// Exact text/value match (`[.='Rust']`, `[text()='Rust']`).
    TextEquals(String),
    /// Substring text/value match (`[contains(., 'Rust')]`).
    TextContains(String),
    /// Direct child element text match (`[author='Tolkien']`).
    ChildTextEquals { key: String, val: String },
}

#[derive(Clone, Debug)]
struct XPathStep {
    axis: XPathAxis,
    tag: String,
    select_attr: bool,
    attr_name: String,
    predicates: Vec<Predicate>,
}

/// Single matched principal node or attribute hit returned by [`CompiledXPath::eval`].
#[derive(Clone, Copy, Debug)]
pub struct XPathHit<'doc, 'a> {
    /// Matched principal [`Node`] (or owning node when `is_attribute` is `true`).
    pub node: Node<'doc, 'a>,
    /// Borrowed attribute value slice when `is_attribute` is `true` (`""` for node hits).
    pub attr_value: &'doc str,
    /// `true` when the query ended with an `@attr` selector.
    pub is_attribute: bool,
}

impl<'doc> XPathHit<'doc, '_> {
    /// Logical XPath string-value of this hit across all 15 DOM formats (`attr_value` for `@attr`
    /// hits, concatenated character data for XML `Element`s, and scalar text for leaf/container nodes).
    #[inline]
    #[must_use]
    pub fn string_value(&self) -> Cow<'doc, str> {
        if self.is_attribute {
            Cow::Borrowed(self.attr_value)
        } else {
            node_string_value(self.node)
        }
    }
}

/// Pre-compiled read-only XPath query reusable across multiple [`Document`]s.
#[derive(Clone, Debug)]
pub struct CompiledXPath {
    steps: Vec<XPathStep>,
    is_count_expr: bool,
}

impl CompiledXPath {
    /// Compiles an XPath expression, returning [`ErrorCode::InvalidXPath`] on malformed syntax.
    pub fn compile(raw_expr: &str) -> Result<Self> {
        let mut expr = raw_expr.trim();
        if expr.is_empty() {
            return Err(Error::new(
                ErrorCode::InvalidXPath,
                0,
                "empty XPath expression",
            ));
        }
        let mut is_count_expr = false;
        if expr.starts_with("count(") && expr.ends_with(')') {
            is_count_expr = true;
            expr = expr[6..expr.len() - 1].trim();
            if expr.is_empty() {
                return Err(Error::new(
                    ErrorCode::InvalidXPath,
                    6,
                    "empty count() XPath argument",
                ));
            }
        }

        let bytes = expr.as_bytes();
        let n = bytes.len();
        let mut pos = 0usize;
        let mut steps: Vec<XPathStep> = Vec::new();

        while pos < n {
            if steps.last().is_some_and(|prev| prev.select_attr) {
                return Err(Error::new(
                    ErrorCode::InvalidXPath,
                    pos,
                    "XPath steps after '@attribute' selector are invalid",
                ));
            }

            let mut axis = XPathAxis::Child;
            if expr[pos..].starts_with("//") {
                axis = XPathAxis::Descendant;
                pos += 2;
            } else if bytes[pos] == b'/' {
                axis = XPathAxis::Child;
                pos += 1;
            } else if !steps.is_empty() {
                return Err(Error::new(
                    ErrorCode::InvalidXPath,
                    pos,
                    "expected '/' between XPath steps",
                ));
            }
            if pos >= n {
                return Err(Error::new(
                    ErrorCode::InvalidXPath,
                    pos,
                    "trailing '/' in XPath expression",
                ));
            }

            let next_slash = expr[pos..].find('/').map_or(n, |r| pos + r);
            let next_bracket = expr[pos..].find('[').map_or(n, |r| pos + r);
            if let Some(rel_cc) = expr[pos..].find("::") {
                let cc = pos + rel_cc;
                if cc < next_slash && cc < next_bracket {
                    axis = match &expr[pos..cc] {
                        "child" => XPathAxis::Child,
                        "descendant" => XPathAxis::Descendant,
                        "self" => XPathAxis::SelfAxis,
                        "parent" => XPathAxis::Parent,
                        "ancestor" => XPathAxis::Ancestor,
                        "following-sibling" => XPathAxis::FollowingSibling,
                        _ => {
                            return Err(Error::new(
                                ErrorCode::InvalidXPath,
                                pos,
                                "unsupported XPath axis",
                            ));
                        }
                    };
                    pos = cc + 2;
                    if pos >= n {
                        return Err(Error::new(
                            ErrorCode::InvalidXPath,
                            pos,
                            "missing node test after XPath axis",
                        ));
                    }
                }
            }

            let mut select_attr = false;
            let mut attr_name = String::new();
            let mut tag = String::new();

            if bytes[pos] == b'@' {
                if !matches!(axis, XPathAxis::Child | XPathAxis::Descendant) {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        pos,
                        "unsupported axis before '@attribute' selector",
                    ));
                }
                select_attr = true;
                pos += 1;
                let ns = pos;
                while pos < n && bytes[pos] != b'/' && bytes[pos] != b'[' {
                    pos += 1;
                }
                let raw_attr = expr[ns..pos].trim();
                if raw_attr.is_empty() {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        ns,
                        "empty '@attribute' selector in XPath",
                    ));
                }
                attr_name.push_str(raw_attr);
            } else if expr[pos..].starts_with("..") {
                axis = XPathAxis::Parent;
                tag.push('*');
                pos += 2;
            } else if bytes[pos] == b'.' {
                axis = XPathAxis::SelfAxis;
                tag.push('*');
                pos += 1;
            } else {
                let ts = pos;
                while pos < n && bytes[pos] != b'/' && bytes[pos] != b'[' {
                    pos += 1;
                }
                let raw_t = expr[ts..pos].trim();
                if raw_t.is_empty() {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        ts,
                        "missing XPath step node test",
                    ));
                }
                if raw_t == "text()" || raw_t == "node()" {
                    tag.push('*');
                } else {
                    tag.push_str(raw_t);
                }
            }

            let mut predicates = Vec::new();
            while pos < n && bytes[pos] == b'[' {
                let pred_off = pos;
                pos += 1;
                let (pred, after_close) = parse_predicate(expr, pos)?;
                if select_attr
                    && !matches!(
                        pred,
                        Predicate::Position(_)
                            | Predicate::TextEquals(_)
                            | Predicate::TextContains(_)
                    )
                {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        pred_off,
                        "element-only predicate cannot be applied to an '@attribute' selector",
                    ));
                }
                predicates.push(pred);
                pos = after_close;
            }

            steps.push(XPathStep {
                axis,
                tag,
                select_attr,
                attr_name,
                predicates,
            });
        }

        Ok(Self {
            steps,
            is_count_expr,
        })
    }

    /// Returns `true` if this query was wrapped in `count(...)`.
    #[inline]
    pub const fn is_count(&self) -> bool {
        self.is_count_expr
    }

    /// Evaluates the compiled query read-only against `doc` without mutating its arena.
    pub fn eval<'doc, 'a>(&self, doc: &'doc Document<'a>) -> Vec<XPathHit<'doc, 'a>> {
        let mut hits = Vec::new();
        if self.steps.is_empty() || doc.node_count() == 0 {
            return hits;
        }

        let mut current: Vec<u32> = vec![TapeNode::NULL_IDX];
        let mut next_nodes: Vec<u32> = Vec::new();

        for st in &self.steps {
            if st.select_attr {
                if st.axis == XPathAxis::Descendant {
                    next_nodes.clear();
                    let wild_desc = XPathStep {
                        axis: XPathAxis::Descendant,
                        tag: String::from("*"),
                        select_attr: false,
                        attr_name: String::new(),
                        predicates: Vec::new(),
                    };
                    for &idx in &current {
                        if idx == TapeNode::NULL_IDX {
                            if is_unnamed_root(doc, 0) && doc.nodes()[0].kind() == NodeKind::Object
                            {
                                next_nodes.push(0);
                            }
                        } else if is_principal(doc, idx) {
                            next_nodes.push(idx);
                        }
                        step_from_node(doc, idx, &wild_desc, &mut next_nodes);
                    }
                    next_nodes.sort_unstable();
                    next_nodes.dedup();
                    std::mem::swap(&mut current, &mut next_nodes);
                }

                let mut local_attrs: Vec<XPathHit<'doc, 'a>> = Vec::new();
                for &raw_idx in &current {
                    let idx = if raw_idx == TapeNode::NULL_IDX {
                        if is_unnamed_root(doc, 0) && doc.nodes()[0].kind() == NodeKind::Object {
                            0
                        } else {
                            continue;
                        }
                    } else {
                        raw_idx
                    };
                    let nd = doc.node_at(idx);
                    local_attrs.clear();
                    if st.attr_name == "*" {
                        for_each_node_attr(doc, idx, |v| {
                            local_attrs.push(XPathHit {
                                node: nd,
                                attr_value: v,
                                is_attribute: true,
                            });
                        });
                    } else if let Some(v) = node_attr(doc, idx, &st.attr_name) {
                        local_attrs.push(XPathHit {
                            node: nd,
                            attr_value: v,
                            is_attribute: true,
                        });
                    }
                    for pred in &st.predicates {
                        match pred {
                            Predicate::Position(k) => {
                                if let Some(&picked) = local_attrs.get(k - 1) {
                                    local_attrs.clear();
                                    local_attrs.push(picked);
                                } else {
                                    local_attrs.clear();
                                }
                            }
                            Predicate::TextEquals(val) => {
                                local_attrs.retain(|h| h.attr_value == val.as_str());
                            }
                            Predicate::TextContains(val) => {
                                local_attrs.retain(|h| h.attr_value.contains(val.as_str()));
                            }
                            _ => {}
                        }
                        if local_attrs.is_empty() {
                            break;
                        }
                    }
                    hits.extend_from_slice(&local_attrs);
                }
                return hits;
            }

            next_nodes.clear();
            for &ctx_idx in &current {
                step_from_node(doc, ctx_idx, st, &mut next_nodes);
            }
            if current.len() > 1 || matches!(st.axis, XPathAxis::Ancestor | XPathAxis::Parent) {
                next_nodes.sort_unstable();
                next_nodes.dedup();
            }
            std::mem::swap(&mut current, &mut next_nodes);
            if current.is_empty() {
                break;
            }
        }

        hits.reserve(current.len());
        for idx in current {
            if idx != TapeNode::NULL_IDX {
                hits.push(XPathHit {
                    node: doc.node_at(idx),
                    attr_value: "",
                    is_attribute: false,
                });
            }
        }
        hits
    }

    /// Returns the number of matching nodes or attributes in `doc`.
    #[inline]
    pub fn count(&self, doc: &Document<'_>) -> usize {
        self.eval(doc).len()
    }
}

fn parse_quoted_literal(s: &str, base_off: usize) -> Result<String> {
    let trimmed = s.trim();
    let bytes = trimmed.as_bytes();
    if bytes.len() < 2 || (bytes[0] != b'\'' && bytes[0] != b'"') {
        return Err(Error::new(
            ErrorCode::InvalidXPath,
            base_off,
            "expected quoted string literal in XPath predicate",
        ));
    }
    let q = bytes[0];
    let Some(rel_end) = bytes[1..].iter().position(|&b| b == q) else {
        return Err(Error::new(
            ErrorCode::InvalidXPath,
            base_off,
            "unclosed string literal in XPath predicate",
        ));
    };
    if !trimmed[1 + rel_end + 1..].trim().is_empty() {
        return Err(Error::new(
            ErrorCode::InvalidXPath,
            base_off + 1 + rel_end + 1,
            "unexpected tokens after quoted literal in XPath predicate",
        ));
    }
    Ok(String::from(&trimmed[1..1 + rel_end]))
}

fn find_predicate_close(expr: &str, start: usize) -> Result<usize> {
    let bytes = expr.as_bytes();
    let mut p = start;
    let mut quote: u8 = 0;
    while p < bytes.len() {
        let b = bytes[p];
        if quote != 0 {
            if b == quote {
                quote = 0;
            }
        } else if b == b'\'' || b == b'"' {
            quote = b;
        } else if b == b']' {
            return Ok(p);
        }
        p += 1;
    }
    Err(Error::new(
        ErrorCode::InvalidXPath,
        start,
        "unclosed '[' in XPath predicate",
    ))
}

fn parse_predicate(expr: &str, pos: usize) -> Result<(Predicate, usize)> {
    let close = find_predicate_close(expr, pos)?;
    let body = expr[pos..close].trim();
    if body.is_empty() {
        return Err(Error::new(
            ErrorCode::InvalidXPath,
            pos,
            "empty XPath predicate",
        ));
    }
    if body.as_bytes()[0].is_ascii_digit() {
        let idx = body.parse::<usize>().map_err(|_| {
            Error::new(
                ErrorCode::InvalidXPath,
                pos,
                "invalid positional index in XPath predicate",
            )
        })?;
        if idx == 0 {
            return Err(Error::new(
                ErrorCode::InvalidXPath,
                pos,
                "XPath positional indices are 1-based",
            ));
        }
        return Ok((Predicate::Position(idx), close + 1));
    }
    if body.starts_with("contains(") && body.ends_with(')') {
        let args = body[9..body.len() - 1].trim();
        let Some(comma) = args.find(',') else {
            return Err(Error::new(
                ErrorCode::InvalidXPath,
                pos,
                "malformed contains() XPath predicate",
            ));
        };
        let lhs = args[..comma].trim();
        let val = parse_quoted_literal(&args[comma + 1..], pos + comma + 1)?;
        if let Some(attr) = lhs.strip_prefix('@') {
            return Ok((
                Predicate::AttrContains {
                    key: String::from(attr.trim()),
                    val,
                },
                close + 1,
            ));
        }
        if lhs == "." || lhs == "text()" {
            return Ok((Predicate::TextContains(val), close + 1));
        }
        return Err(Error::new(
            ErrorCode::InvalidXPath,
            pos,
            "unsupported first argument in XPath contains()",
        ));
    }
    if let Some(eq) = body.find('=') {
        let lhs = body[..eq].trim();
        let val = parse_quoted_literal(&body[eq + 1..], pos + eq + 1)?;
        if let Some(attr) = lhs.strip_prefix('@') {
            return Ok((
                Predicate::AttrEquals {
                    key: String::from(attr.trim()),
                    val,
                },
                close + 1,
            ));
        }
        if lhs == "." || lhs == "text()" {
            return Ok((Predicate::TextEquals(val), close + 1));
        }
        if lhs.is_empty() {
            return Err(Error::new(
                ErrorCode::InvalidXPath,
                pos,
                "missing left-hand side in XPath equality predicate",
            ));
        }
        return Ok((
            Predicate::ChildTextEquals {
                key: String::from(lhs),
                val,
            },
            close + 1,
        ));
    }
    if let Some(attr) = body.strip_prefix('@') {
        let key = attr.trim();
        if key.is_empty() {
            return Err(Error::new(
                ErrorCode::InvalidXPath,
                pos,
                "empty attribute name in XPath predicate",
            ));
        }
        return Ok((Predicate::AttrExists(String::from(key)), close + 1));
    }
    Err(Error::new(
        ErrorCode::InvalidXPath,
        pos,
        "unsupported XPath predicate syntax",
    ))
}

#[inline]
fn is_unnamed_root(doc: &Document<'_>, idx: u32) -> bool {
    if idx != 0 {
        return false;
    }
    let Some(&n0) = doc.nodes().first() else {
        return false;
    };
    !n0.has_key() && matches!(n0.kind(), NodeKind::Object | NodeKind::Array)
}

#[inline]
fn is_carrier(doc: &Document<'_>, idx: u32) -> bool {
    if idx == 0 {
        return false;
    }
    let tn = doc.nodes()[idx as usize];
    tn.kind() == NodeKind::Array && tn.has_key()
}

#[inline]
fn is_principal(doc: &Document<'_>, idx: u32) -> bool {
    !is_unnamed_root(doc, idx)
        && !is_carrier(doc, idx)
        && !matches!(
            doc.nodes()[idx as usize].kind(),
            NodeKind::Text | NodeKind::CData | NodeKind::Comment | NodeKind::PI
        )
}

#[inline]
fn eff_key<'doc>(doc: &'doc Document<'_>, idx: u32) -> Option<&'doc str> {
    let tn = doc.nodes()[idx as usize];
    if tn.has_key() {
        Some(doc.node_at(idx).key())
    } else {
        let p = tn.parent_idx();
        (p != TapeNode::NULL_IDX && is_carrier(doc, p)).then(|| doc.node_at(p).key())
    }
}

#[inline]
fn logical_parent_ctx(doc: &Document<'_>, idx: u32) -> u32 {
    let nodes = doc.nodes();
    let mut p = nodes[idx as usize].parent_idx();
    if p != TapeNode::NULL_IDX && is_carrier(doc, p) {
        p = nodes[p as usize].parent_idx();
    }
    if p == 0 && is_unnamed_root(doc, 0) {
        TapeNode::NULL_IDX
    } else {
        p
    }
}

fn for_each_logical_child(doc: &Document<'_>, ctx_idx: u32, mut f: impl FnMut(u32)) {
    let nodes = doc.nodes();
    let (mut cur, end) = if ctx_idx == TapeNode::NULL_IDX {
        if is_unnamed_root(doc, 0) {
            (1_u32, nodes[0].val_or_end())
        } else {
            (0_u32, nodes.len() as u32)
        }
    } else if nodes[ctx_idx as usize].is_container() {
        (ctx_idx + 1, nodes[ctx_idx as usize].val_or_end())
    } else {
        return;
    };

    while cur < end {
        let cn = nodes[cur as usize];
        let next_cur = if cn.is_container() {
            cn.val_or_end()
        } else {
            cur + 1
        };
        if is_carrier(doc, cur) {
            let mut inner = cur + 1;
            let inner_end = cn.val_or_end();
            while inner < inner_end {
                let icn = nodes[inner as usize];
                if is_principal(doc, inner) {
                    f(inner);
                }
                inner = if icn.is_container() {
                    icn.val_or_end()
                } else {
                    inner + 1
                };
            }
        } else if is_principal(doc, cur) {
            f(cur);
        }
        cur = next_cur;
    }
}

fn node_attr<'doc>(doc: &'doc Document<'_>, idx: u32, key: &str) -> Option<&'doc str> {
    let nd = doc.node_at(idx);
    match nd.kind() {
        NodeKind::Element => nd.attr(key),
        NodeKind::Object => {
            for ch in nd.children() {
                if !ch.is_container() && !ch.is_null() && ch.key().strip_prefix('@') == Some(key) {
                    return Some(ch.text());
                }
            }
            for ch in nd.children() {
                if !ch.is_container() && !ch.is_null() && ch.key() == key {
                    return Some(ch.text());
                }
            }
            None
        }
        _ => None,
    }
}

fn for_each_node_attr<'doc>(doc: &'doc Document<'_>, idx: u32, mut f: impl FnMut(&'doc str)) {
    let nd = doc.node_at(idx);
    match nd.kind() {
        NodeKind::Element => {
            for (_, v) in nd.attributes() {
                f(v);
            }
        }
        NodeKind::Object => {
            for ch in nd.children() {
                if !ch.is_container() && !ch.is_null() {
                    f(ch.text());
                }
            }
        }
        _ => {}
    }
}

fn node_string_value<'doc>(node: Node<'doc, '_>) -> Cow<'doc, str> {
    match node.kind() {
        NodeKind::Null | NodeKind::Comment | NodeKind::PI => Cow::Borrowed(""),
        NodeKind::Element => {
            let mut first_slice: Option<&'doc str> = None;
            let mut owned = String::new();
            for ch in node.children() {
                match ch.kind() {
                    NodeKind::Text | NodeKind::CData => {
                        let s = ch.text();
                        if let Some(prev) = first_slice.take() {
                            owned.push_str(prev);
                            owned.push_str(s);
                        } else if !owned.is_empty() {
                            owned.push_str(s);
                        } else {
                            first_slice = Some(s);
                        }
                    }
                    NodeKind::Element => {
                        let sub = node_string_value(ch);
                        if !sub.is_empty() {
                            if let Some(prev) = first_slice.take() {
                                owned.push_str(prev);
                            }
                            owned.push_str(&sub);
                        }
                    }
                    _ => {}
                }
            }
            if !owned.is_empty() {
                Cow::Owned(owned)
            } else {
                Cow::Borrowed(first_slice.unwrap_or(""))
            }
        }
        NodeKind::Object | NodeKind::Array => {
            let mut first_slice: Option<&'doc str> = None;
            let mut owned = String::new();
            for ch in node.children() {
                let sub = node_string_value(ch);
                if !sub.is_empty() {
                    if let Some(prev) = first_slice.take() {
                        owned.push_str(prev);
                        owned.push_str(&sub);
                    } else if !owned.is_empty() {
                        owned.push_str(&sub);
                    } else {
                        match sub {
                            Cow::Borrowed(b) => first_slice = Some(b),
                            Cow::Owned(o) => owned = o,
                        }
                    }
                }
            }
            if !owned.is_empty() {
                Cow::Owned(owned)
            } else {
                Cow::Borrowed(first_slice.unwrap_or(""))
            }
        }
        _ => Cow::Borrowed(node.text()),
    }
}

#[inline]
fn matches_tag(doc: &Document<'_>, idx: u32, tag: &str) -> bool {
    if !is_principal(doc, idx) {
        return false;
    }
    tag == "*" || tag.is_empty() || eff_key(doc, idx) == Some(tag)
}

fn matches_predicate(doc: &Document<'_>, idx: u32, pred: &Predicate) -> bool {
    let nd = doc.node_at(idx);
    match pred {
        Predicate::Position(_) => true,
        Predicate::AttrExists(k) => {
            if k == "*" {
                let mut any = false;
                for_each_node_attr(doc, idx, |_| any = true);
                any
            } else {
                node_attr(doc, idx, k).is_some()
            }
        }
        Predicate::AttrEquals { key, val } => node_attr(doc, idx, key) == Some(val.as_str()),
        Predicate::AttrContains { key, val } => {
            node_attr(doc, idx, key).is_some_and(|av| av.contains(val.as_str()))
        }
        Predicate::TextEquals(val) => node_string_value(nd).as_ref() == val.as_str(),
        Predicate::TextContains(val) => node_string_value(nd).contains(val.as_str()),
        Predicate::ChildTextEquals { key, val } => {
            let mut matched = false;
            for_each_logical_child(doc, idx, |ch_idx| {
                if !matched
                    && matches_tag(doc, ch_idx, key)
                    && node_string_value(doc.node_at(ch_idx)).as_ref() == val.as_str()
                {
                    matched = true;
                }
            });
            matched
        }
    }
}

fn step_from_node(doc: &Document<'_>, ctx_idx: u32, st: &XPathStep, out: &mut Vec<u32>) {
    let nodes = doc.nodes();
    let mut cands: Vec<u32> = Vec::new();

    match st.axis {
        XPathAxis::SelfAxis => {
            if ctx_idx != TapeNode::NULL_IDX && matches_tag(doc, ctx_idx, &st.tag) {
                cands.push(ctx_idx);
            }
        }
        XPathAxis::Parent => {
            if ctx_idx != TapeNode::NULL_IDX {
                let p = logical_parent_ctx(doc, ctx_idx);
                if p != TapeNode::NULL_IDX && matches_tag(doc, p, &st.tag) {
                    cands.push(p);
                }
            }
        }
        XPathAxis::Ancestor => {
            if ctx_idx != TapeNode::NULL_IDX {
                let mut p = logical_parent_ctx(doc, ctx_idx);
                while p != TapeNode::NULL_IDX {
                    if matches_tag(doc, p, &st.tag) {
                        cands.push(p);
                    }
                    p = logical_parent_ctx(doc, p);
                }
            }
        }
        XPathAxis::Child => {
            for_each_logical_child(doc, ctx_idx, |cur| {
                if matches_tag(doc, cur, &st.tag) {
                    cands.push(cur);
                }
            });
        }
        XPathAxis::FollowingSibling => {
            if ctx_idx != TapeNode::NULL_IDX {
                let par = logical_parent_ctx(doc, ctx_idx);
                let mut past_self = false;
                for_each_logical_child(doc, par, |cur| {
                    if past_self {
                        if matches_tag(doc, cur, &st.tag) {
                            cands.push(cur);
                        }
                    } else if cur == ctx_idx {
                        past_self = true;
                    }
                });
            }
        }
        XPathAxis::Descendant => {
            let (start, end) = if ctx_idx == TapeNode::NULL_IDX {
                (0u32, nodes.len() as u32)
            } else if nodes[ctx_idx as usize].is_container() {
                (ctx_idx + 1, nodes[ctx_idx as usize].val_or_end())
            } else {
                (0, 0)
            };
            for cur in start..end {
                if matches_tag(doc, cur, &st.tag) {
                    cands.push(cur);
                }
            }
        }
    }

    for pred in &st.predicates {
        if cands.is_empty() {
            break;
        }
        match pred {
            Predicate::Position(k) => {
                if let Some(&picked) = cands.get(k - 1) {
                    cands.clear();
                    cands.push(picked);
                } else {
                    cands.clear();
                }
            }
            _ => cands.retain(|&cand| matches_predicate(doc, cand, pred)),
        }
    }

    out.extend_from_slice(&cands);
}

/// Compiles and evaluates an XPath expression read-only over `doc`.
#[inline]
pub fn xpath<'doc, 'a>(doc: &'doc Document<'a>, expr: &str) -> Result<Vec<XPathHit<'doc, 'a>>> {
    let compiled = CompiledXPath::compile(expr)?;
    Ok(compiled.eval(doc))
}

/// Compiles and returns the match count of an XPath expression over `doc`.
#[inline]
pub fn xpath_count(doc: &Document<'_>, expr: &str) -> Result<usize> {
    let compiled = CompiledXPath::compile(expr)?;
    Ok(compiled.count(doc))
}
