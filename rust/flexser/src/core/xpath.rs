// SPDX-License-Identifier: MIT

//! Read-only compiled XPath 1.0 query engine over the 16-byte [`Document`] tape,
//! synchronized with C++ `core/xpath.{hpp,cpp}` (`zero` arena mutation).

use std::borrow::Cow;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::{Document, Node, NodeKind, TapeNode};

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

/// Kind of filter predicate attached to an [`XPathStep`].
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
    /// Exact element text match (`[.='Rust']`, `[text()='Rust']`).
    TextEquals(String),
    /// Substring element text match (`[contains(., 'Rust')]`).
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

/// Single matched element or attribute hit returned by [`CompiledXPath::eval`].
#[derive(Clone, Copy, Debug)]
pub struct XPathHit<'doc, 'a> {
    /// Matched element [`Node`] (or owning element when `is_attribute` is `true`).
    pub node: Node<'doc, 'a>,
    /// Borrowed attribute value slice when `is_attribute` is `true` (`""` for element hits).
    pub attr_value: &'doc str,
    /// `true` when the query ended with an `@attr` selector.
    pub is_attribute: bool,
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
        let mut steps = Vec::new();

        while pos < n {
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
                }
            }

            let mut select_attr = false;
            let mut attr_name = String::new();
            let mut tag = String::new();

            if pos < n && bytes[pos] == b'@' {
                select_attr = true;
                pos += 1;
                let ns = pos;
                while pos < n && bytes[pos] != b'/' && bytes[pos] != b'[' {
                    pos += 1;
                }
                if pos == ns {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        ns,
                        "empty '@attribute' selector in XPath",
                    ));
                }
                attr_name.push_str(expr[ns..pos].trim());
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
                if pos == ts {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        ts,
                        "missing XPath step node test",
                    ));
                }
                let raw_t = expr[ts..pos].trim();
                if raw_t.is_empty() {
                    return Err(Error::new(
                        ErrorCode::InvalidXPath,
                        ts,
                        "empty XPath step node test",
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
                pos += 1;
                let (pred, after_close) = parse_predicate(expr, pos)?;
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
                        if idx != TapeNode::NULL_IDX
                            && doc.nodes()[idx as usize].kind() == NodeKind::Element
                        {
                            next_nodes.push(idx);
                        }
                        step_from_node(doc, idx, &wild_desc, &mut next_nodes);
                    }
                    next_nodes.sort_unstable();
                    next_nodes.dedup();
                    std::mem::swap(&mut current, &mut next_nodes);
                }
                for &idx in &current {
                    if idx == TapeNode::NULL_IDX {
                        continue;
                    }
                    let nd = node_at(doc, idx);
                    if st.attr_name == "*" {
                        for (_, v) in nd.attributes() {
                            hits.push(XPathHit {
                                node: nd,
                                attr_value: v,
                                is_attribute: true,
                            });
                        }
                    } else if let Some(v) = nd.attr(&st.attr_name) {
                        hits.push(XPathHit {
                            node: nd,
                            attr_value: v,
                            is_attribute: true,
                        });
                    }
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
                    node: node_at(doc, idx),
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
fn node_at<'doc, 'a>(doc: &'doc Document<'a>, idx: u32) -> Node<'doc, 'a> {
    doc.node_at(idx)
}

fn element_text<'doc>(node: Node<'doc, '_>) -> Cow<'doc, str> {
    if !node.is_element() {
        return Cow::Borrowed(node.text());
    }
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
                let sub = element_text(ch);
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

fn matches_step_filters(doc: &Document<'_>, idx: u32, st: &XPathStep) -> bool {
    let tn = doc.nodes()[idx as usize];
    if tn.kind() != NodeKind::Element {
        return false;
    }
    let nd = node_at(doc, idx);
    if st.tag != "*" && !st.tag.is_empty() && nd.name() != st.tag {
        return false;
    }
    for pred in &st.predicates {
        match pred {
            Predicate::Position(_) => {}
            Predicate::AttrExists(k) => {
                if k == "*" {
                    if !tn.has_attrs() {
                        return false;
                    }
                } else if nd.attr(k).is_none() {
                    return false;
                }
            }
            Predicate::AttrEquals { key, val } => {
                if nd.attr(key) != Some(val.as_str()) {
                    return false;
                }
            }
            Predicate::AttrContains { key, val } => {
                let Some(av) = nd.attr(key) else {
                    return false;
                };
                if !av.contains(val.as_str()) {
                    return false;
                }
            }
            Predicate::TextEquals(val) => {
                if element_text(nd).as_ref() != val.as_str() {
                    return false;
                }
            }
            Predicate::TextContains(val) => {
                if !element_text(nd).contains(val.as_str()) {
                    return false;
                }
            }
            Predicate::ChildTextEquals { key, val } => {
                let Some(ch) = nd.get(key) else {
                    return false;
                };
                if element_text(ch).as_ref() != val.as_str() {
                    return false;
                }
            }
        }
    }
    true
}

fn step_from_node(doc: &Document<'_>, ctx_idx: u32, st: &XPathStep, out: &mut Vec<u32>) {
    let nodes = doc.nodes();
    let mut pos_target = 0usize;
    for p in &st.predicates {
        if let Predicate::Position(k) = *p {
            pos_target = k;
        }
    }
    let mut seen = 0usize;
    let mut consider = |cand: u32| -> bool {
        if !matches_step_filters(doc, cand, st) {
            return true;
        }
        seen += 1;
        if pos_target == 0 || seen == pos_target {
            out.push(cand);
            if pos_target != 0 {
                return false;
            }
        }
        true
    };

    match st.axis {
        XPathAxis::SelfAxis => {
            if ctx_idx != TapeNode::NULL_IDX {
                let _ = consider(ctx_idx);
            }
        }
        XPathAxis::Parent => {
            if ctx_idx != TapeNode::NULL_IDX {
                let p = nodes[ctx_idx as usize].parent_idx();
                if p != TapeNode::NULL_IDX {
                    let _ = consider(p);
                }
            }
        }
        XPathAxis::Ancestor => {
            if ctx_idx != TapeNode::NULL_IDX {
                let mut p = nodes[ctx_idx as usize].parent_idx();
                while p != TapeNode::NULL_IDX {
                    if !consider(p) {
                        break;
                    }
                    p = nodes[p as usize].parent_idx();
                }
            }
        }
        XPathAxis::Child => {
            if ctx_idx == TapeNode::NULL_IDX {
                if !nodes.is_empty() {
                    let _ = consider(0);
                }
            } else if nodes[ctx_idx as usize].is_container() {
                let end = nodes[ctx_idx as usize].val_or_end();
                let mut cur = ctx_idx + 1;
                while cur < end && consider(cur) {
                    let cn = nodes[cur as usize];
                    cur = if cn.is_container() {
                        cn.val_or_end()
                    } else {
                        cur + 1
                    };
                }
            }
        }
        XPathAxis::FollowingSibling => {
            if ctx_idx != TapeNode::NULL_IDX {
                let par = nodes[ctx_idx as usize].parent_idx();
                if par != TapeNode::NULL_IDX && nodes[par as usize].is_container() {
                    let end = nodes[par as usize].val_or_end();
                    let cn0 = nodes[ctx_idx as usize];
                    let mut cur = if cn0.is_container() {
                        cn0.val_or_end()
                    } else {
                        ctx_idx + 1
                    };
                    while cur < end && consider(cur) {
                        let cn = nodes[cur as usize];
                        cur = if cn.is_container() {
                            cn.val_or_end()
                        } else {
                            cur + 1
                        };
                    }
                }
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
            let mut cur = start;
            while cur < end && consider(cur) {
                cur += 1;
            }
        }
    }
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
