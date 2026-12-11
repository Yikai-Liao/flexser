// SPDX-License-Identifier: MIT

//! Strict W3C XML 1.0 Fifth Edition streaming validator and zero-copy 16-byte [`Document`]
//! tape parser with `ScopedKeyTable` duplicate-attribute rejection.

use fearless_simd::Level;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::{scan_xml_text_until_lt, strip_utf8_bom, validate_utf8_at};
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, ScopedKeyTable, TapeNode};

/// Configurable structural limits for strict XML 1.0 parsing.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MarkupParseOptions {
    /// Maximum nested XML element depth.
    pub max_depth: usize,
    /// Retain XML comments (`<!-- ... -->`) in the DOM tape.
    pub preserve_comments: bool,
    /// Retain XML processing instructions (`<?target ...?>`) in the DOM tape.
    pub preserve_pis: bool,
}

impl Default for MarkupParseOptions {
    #[inline]
    fn default() -> Self {
        Self {
            max_depth: 512,
            preserve_comments: false,
            preserve_pis: false,
        }
    }
}

#[inline(always)]
const fn is_xml_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r')
}

#[inline(always)]
fn skip_xml_ws(src: &[u8], mut pos: usize) -> usize {
    while pos < src.len() && is_xml_ws(src[pos]) {
        pos += 1;
    }
    pos
}

#[inline(always)]
const fn is_xml_char_u32(cp: u32) -> bool {
    cp == 0x09
        || cp == 0x0A
        || cp == 0x0D
        || (cp >= 0x20 && cp <= 0xD7FF)
        || (cp >= 0xE000 && cp <= 0xFFFD)
        || (cp >= 0x10000 && cp <= 0x10FFFF)
}

#[inline]
const fn is_xml_name_start(c: char) -> bool {
    let u = c as u32;
    c == ':'
        || c == '_'
        || c.is_ascii_alphabetic()
        || (u >= 0xC0 && u <= 0xD6)
        || (u >= 0xD8 && u <= 0xF6)
        || (u >= 0xF8 && u <= 0x2FF)
        || (u >= 0x370 && u <= 0x37D)
        || (u >= 0x37F && u <= 0x1FFF)
        || (u >= 0x200C && u <= 0x200D)
        || (u >= 0x2070 && u <= 0x218F)
        || (u >= 0x2C00 && u <= 0x2FEF)
        || (u >= 0x3001 && u <= 0xD7FF)
        || (u >= 0xF900 && u <= 0xFDCF)
        || (u >= 0xFDF0 && u <= 0xFFFD)
        || (u >= 0x10000 && u <= 0xEFFFF)
}

#[inline]
const fn is_xml_name_char(c: char) -> bool {
    let u = c as u32;
    is_xml_name_start(c)
        || c == '-'
        || c == '.'
        || c.is_ascii_digit()
        || u == 0xB7
        || (u >= 0x0300 && u <= 0x036F)
        || (u >= 0x203F && u <= 0x2040)
}

#[inline]
fn validate_xml_chars(bytes: &[u8], base_off: usize) -> Result<&str> {
    let s = validate_utf8_at(bytes, base_off)?;
    for (rel, ch) in s.char_indices() {
        if !is_xml_char_u32(ch as u32) {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + rel,
                "disallowed XML 1.0 control or non-character codepoint",
            ));
        }
    }
    Ok(s)
}

fn scan_xml_name(src: &[u8], start: usize) -> Result<usize> {
    if start >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            start,
            "unexpected EOF expecting XML Name",
        ));
    }
    let b0 = src[start];
    if b0 < 0x80 {
        if !(b0.is_ascii_alphabetic() || b0 == b'_' || b0 == b':') {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                start,
                "invalid XML NameStartChar",
            ));
        }
        let mut p = start + 1;
        while p < src.len() {
            let b = src[p];
            if b < 0x80 {
                if b.is_ascii_alphanumeric() || matches!(b, b'_' | b':' | b'-' | b'.') {
                    p += 1;
                } else {
                    return Ok(p);
                }
            } else {
                break;
            }
        }
        if p >= src.len() {
            return Ok(p);
        }
        let tail = validate_utf8_at(&src[p..], p)?;
        for (rel, ch) in tail.char_indices() {
            if !is_xml_name_char(ch) {
                return Ok(p + rel);
            }
        }
        return Ok(src.len());
    }

    let tail = validate_utf8_at(&src[start..], start)?;
    let mut chars = tail.char_indices();
    let Some((_, first)) = chars.next() else {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            start,
            "empty XML Name",
        ));
    };
    if !is_xml_name_start(first) {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            start,
            "invalid non-ASCII XML NameStartChar",
        ));
    }
    for (rel, ch) in chars {
        if !is_xml_name_char(ch) {
            return Ok(start + rel);
        }
    }
    Ok(src.len())
}

fn decode_xml_reference(src: &[u8], amp_pos: usize, out: Option<&mut Vec<u8>>) -> Result<usize> {
    let semi_rel = src[amp_pos + 1..]
        .iter()
        .take(32)
        .position(|&b| b == b';')
        .ok_or_else(|| {
            Error::new(
                ErrorCode::InvalidEscape,
                amp_pos,
                "unterminated XML entity or character reference",
            )
        })?;
    let body = &src[amp_pos + 1..amp_pos + 1 + semi_rel];
    if body.is_empty() {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            amp_pos,
            "empty XML entity reference",
        ));
    }
    if body[0] == b'#' {
        let cp: u32 = if body.len() >= 2 && body[1] == b'x' {
            if body.len() == 2 {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    amp_pos,
                    "empty hex XML character reference",
                ));
            }
            let mut v = 0u32;
            for &b in &body[2..] {
                let nib = match b {
                    b'0'..=b'9' => (b - b'0') as u32,
                    b'a'..=b'f' => (b - b'a' + 10) as u32,
                    b'A'..=b'F' => (b - b'A' + 10) as u32,
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidEscape,
                            amp_pos,
                            "invalid hex digit in XML character reference",
                        ));
                    }
                };
                v = v.saturating_mul(16).saturating_add(nib);
            }
            v
        } else {
            if body.len() == 1 {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    amp_pos,
                    "empty decimal XML character reference",
                ));
            }
            let mut v = 0u32;
            for &b in &body[1..] {
                if !b.is_ascii_digit() {
                    return Err(Error::new(
                        ErrorCode::InvalidEscape,
                        amp_pos,
                        "invalid decimal digit in XML character reference",
                    ));
                }
                v = v.saturating_mul(10).saturating_add((b - b'0') as u32);
            }
            v
        };
        if !is_xml_char_u32(cp) {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                amp_pos,
                "XML character reference resolves to disallowed codepoint",
            ));
        }
        if let Some(buf) = out {
            let ch = char::from_u32(cp).ok_or_else(|| {
                Error::new(
                    ErrorCode::InvalidEscape,
                    amp_pos,
                    "invalid Unicode scalar in XML character reference",
                )
            })?;
            let mut tmp = [0u8; 4];
            buf.extend_from_slice(ch.encode_utf8(&mut tmp).as_bytes());
        }
    } else {
        let rep: u8 = match body {
            b"amp" => b'&',
            b"lt" => b'<',
            b"gt" => b'>',
            b"quot" => b'"',
            b"apos" => b'\'',
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    amp_pos,
                    "undeclared XML general entity reference",
                ));
            }
        };
        if let Some(buf) = out {
            buf.push(rep);
        }
    }
    Ok(amp_pos + 1 + semi_rel + 1)
}

fn unescape_xml_text(
    src: &[u8],
    start: usize,
    end: usize,
    mut out: Option<&mut Vec<u8>>,
) -> Result<()> {
    let mut cur = start;
    while cur < end {
        match src[cur] {
            b'&' => {
                cur = decode_xml_reference(src, cur, out.as_deref_mut())?;
            }
            b'\r' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b'\n');
                }
                cur += 1;
                if cur < end && src[cur] == b'\n' {
                    cur += 1;
                }
            }
            _ => {
                let seg = cur;
                while cur < end && src[cur] != b'&' && src[cur] != b'\r' {
                    cur += 1;
                }
                if let Some(buf) = out.as_deref_mut() {
                    buf.extend_from_slice(&src[seg..cur]);
                }
            }
        }
    }
    Ok(())
}

fn unescape_xml_attr(
    src: &[u8],
    start: usize,
    end: usize,
    mut out: Option<&mut Vec<u8>>,
) -> Result<()> {
    let mut cur = start;
    while cur < end {
        match src[cur] {
            b'&' => {
                cur = decode_xml_reference(src, cur, out.as_deref_mut())?;
            }
            b'\r' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b' ');
                }
                cur += 1;
                if cur < end && src[cur] == b'\n' {
                    cur += 1;
                }
            }
            b'\t' | b'\n' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b' ');
                }
                cur += 1;
            }
            _ => {
                let seg = cur;
                while cur < end && !matches!(src[cur], b'&' | b'\r' | b'\n' | b'\t') {
                    cur += 1;
                }
                if let Some(buf) = out.as_deref_mut() {
                    buf.extend_from_slice(&src[seg..cur]);
                }
            }
        }
    }
    Ok(())
}

fn parse_xml_decl(src: &[u8], decl_start: usize) -> Result<usize> {
    let mut pos = decl_start + 5;
    if pos >= src.len() || !is_xml_ws(src[pos]) {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            pos,
            "missing whitespace after '<?xml'",
        ));
    }
    pos = skip_xml_ws(src, pos);

    let parse_pseudo_attr = |p: usize| -> Result<(&[u8], &[u8], usize)> {
        let ne = scan_xml_name(src, p)?;
        let eq = skip_xml_ws(src, ne);
        if eq >= src.len() || src[eq] != b'=' {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                eq,
                "expected '=' in XML declaration",
            ));
        }
        let qp = skip_xml_ws(src, eq + 1);
        if qp >= src.len() || (src[qp] != b'"' && src[qp] != b'\'') {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                qp,
                "expected quote in XML declaration",
            ));
        }
        let q = src[qp];
        let rel_end = src[qp + 1..].iter().position(|&b| b == q).ok_or_else(|| {
            Error::new(
                ErrorCode::UnclosedQuote,
                qp,
                "unclosed quote in XML declaration",
            )
        })?;
        let ve = qp + 1 + rel_end;
        Ok((&src[p..ne], &src[qp + 1..ve], ve + 1))
    };

    let (k1, v1, after_v1) = parse_pseudo_attr(pos)?;
    if k1 != b"version" || v1 != b"1.0" {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            pos,
            "XML declaration requires version=\"1.0\"",
        ));
    }
    pos = after_v1;
    let mut stage = 1u8;

    loop {
        let ws_start = pos;
        pos = skip_xml_ws(src, pos);
        if pos + 2 <= src.len() && &src[pos..pos + 2] == b"?>" {
            return Ok(pos + 2);
        }
        if pos >= src.len() {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                decl_start,
                "unclosed XML declaration",
            ));
        }
        if pos == ws_start {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "missing whitespace between XML declaration pseudo-attributes",
            ));
        }
        let (k, v, next_pos) = parse_pseudo_attr(pos)?;
        if k == b"encoding" && stage < 2 {
            if v.is_empty()
                || !v[0].is_ascii_alphabetic()
                || !v[1..]
                    .iter()
                    .all(|&b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-'))
            {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "invalid encoding name in XML declaration",
                ));
            }
            stage = 2;
        } else if k == b"standalone" && stage < 3 {
            if v != b"yes" && v != b"no" {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "standalone must be 'yes' or 'no' in XML declaration",
                ));
            }
            stage = 3;
        } else {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "unexpected or out-of-order pseudo-attribute in XML declaration",
            ));
        }
        pos = next_pos;
    }
}

#[derive(Clone, Copy)]
struct RawAttrRange {
    ns: usize,
    ne: usize,
    vs: usize,
    ve: usize,
}

#[derive(Clone, Copy)]
struct OpenElem {
    node_idx: u32,
    ns: usize,
    ne: usize,
}

fn run_xml_parser<'a>(
    raw: &'a [u8],
    mut doc: Option<&mut Document<'a>>,
    opts: MarkupParseOptions,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Xml, (raw.len() / 2) + 8);
    }

    let level = Level::new();
    let mut pos = bom;
    let mut stack: Vec<OpenElem> = Vec::with_capacity(32);
    let mut attr_keys = ScopedKeyTable::new();
    let mut attr_ranges: Vec<RawAttrRange> = Vec::with_capacity(16);
    let mut saw_root = false;
    let mut closed_root = false;

    if pos + 5 <= raw.len()
        && &raw[pos..pos + 2] == b"<?"
        && raw[pos + 2..pos + 5].eq_ignore_ascii_case(b"xml")
        && (pos + 5 == raw.len() || is_xml_ws(raw[pos + 5]) || raw[pos + 5] == b'?')
    {
        pos = parse_xml_decl(raw, pos)?;
    }

    while pos < raw.len() {
        if raw[pos] != b'<' {
            let (rel_lt, has_amp_or_cr) = scan_xml_text_until_lt(level, &raw[pos..]);
            let text_end = pos + rel_lt;
            let slice = &raw[pos..text_end];
            if stack.is_empty() {
                for (i, &b) in slice.iter().enumerate() {
                    if !is_xml_ws(b) {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            pos + i,
                            "character data outside root XML element",
                        ));
                    }
                }
            } else {
                let _ = validate_xml_chars(slice, pos)?;
                if let Some(bad) = slice.windows(3).position(|w| w == b"]]>") {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos + bad,
                        "literal ']]>' is forbidden in XML character data",
                    ));
                }
                let parent = stack.last().expect("in element").node_idx;
                if !has_amp_or_cr {
                    if let Some(d) = doc.as_deref_mut() {
                        d.push_leaf(
                            NodeKind::Text,
                            parent,
                            RawSpan::default(),
                            RawSpan {
                                off: pos as u32,
                                len: (text_end - pos) as u32,
                                in_arena: false,
                            },
                            false,
                        );
                    }
                } else if let Some(d) = doc.as_deref_mut() {
                    let a_off = d.arena_mut().len() as u32;
                    unescape_xml_text(raw, pos, text_end, Some(d.arena_mut()))?;
                    let a_len = (d.arena_mut().len() as u32) - a_off;
                    d.push_leaf(
                        NodeKind::Text,
                        parent,
                        RawSpan::default(),
                        RawSpan {
                            off: a_off,
                            len: a_len,
                            in_arena: true,
                        },
                        false,
                    );
                } else {
                    unescape_xml_text(raw, pos, text_end, None)?;
                }
            }
            pos = text_end;
            continue;
        }

        if pos + 1 >= raw.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                pos,
                "dangling '<' at end of XML input",
            ));
        }

        match raw[pos + 1] {
            b'!' => {
                if raw[pos..].starts_with(b"<!--") {
                    let body_start = pos + 4;
                    let rel_dash = raw[body_start..]
                        .windows(2)
                        .position(|w| w == b"--")
                        .ok_or_else(|| {
                            Error::new(ErrorCode::UnclosedComment, pos, "unclosed XML comment")
                        })?;
                    let close_pos = body_start + rel_dash;
                    if close_pos + 3 > raw.len() || raw[close_pos + 2] != b'>' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            close_pos,
                            "'--' is not permitted inside an XML comment",
                        ));
                    }
                    let _ = validate_xml_chars(&raw[body_start..close_pos], body_start)?;
                    if opts.preserve_comments
                        && let (Some(d), Some(top)) = (doc.as_deref_mut(), stack.last())
                    {
                        d.push_leaf(
                            NodeKind::Comment,
                            top.node_idx,
                            RawSpan::default(),
                            RawSpan {
                                off: body_start as u32,
                                len: (close_pos - body_start) as u32,
                                in_arena: false,
                            },
                            false,
                        );
                    }
                    pos = close_pos + 3;
                } else if raw[pos..].starts_with(b"<![CDATA[") {
                    if stack.is_empty() {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            pos,
                            "CDATA section outside root XML element",
                        ));
                    }
                    let body_start = pos + 9;
                    let rel_end = raw[body_start..]
                        .windows(3)
                        .position(|w| w == b"]]>")
                        .ok_or_else(|| {
                            Error::new(ErrorCode::UnclosedCData, pos, "unclosed XML CDATA section")
                        })?;
                    let body_end = body_start + rel_end;
                    let body = &raw[body_start..body_end];
                    let _ = validate_xml_chars(body, body_start)?;
                    if let Some(d) = doc.as_deref_mut() {
                        let parent = stack.last().expect("in element").node_idx;
                        let span = if body.contains(&b'\r') {
                            let a_off = d.arena_mut().len() as u32;
                            let mut c = 0usize;
                            while c < body.len() {
                                if body[c] == b'\r' {
                                    d.arena_mut().push(b'\n');
                                    c += if c + 1 < body.len() && body[c + 1] == b'\n' {
                                        2
                                    } else {
                                        1
                                    };
                                } else {
                                    d.arena_mut().push(body[c]);
                                    c += 1;
                                }
                            }
                            let a_len = (d.arena_mut().len() as u32) - a_off;
                            RawSpan {
                                off: a_off,
                                len: a_len,
                                in_arena: true,
                            }
                        } else {
                            RawSpan {
                                off: body_start as u32,
                                len: body.len() as u32,
                                in_arena: false,
                            }
                        };
                        d.push_leaf(NodeKind::CData, parent, RawSpan::default(), span, false);
                    }
                    pos = body_end + 3;
                } else {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos,
                        "unsupported or malformed '<!' markup declaration",
                    ));
                }
            }
            b'?' => {
                let target_start = pos + 2;
                let target_end = scan_xml_name(raw, target_start)?;
                let target = &raw[target_start..target_end];
                if target.eq_ignore_ascii_case(b"xml") {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos,
                        "XML declaration is only permitted at document start",
                    ));
                }
                let mut p = target_end;
                if p + 2 <= raw.len() && &raw[p..p + 2] == b"?>" {
                    pos = p + 2;
                    continue;
                }
                if p >= raw.len() || !is_xml_ws(raw[p]) {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        p,
                        "expected whitespace or '?>' after PI target",
                    ));
                }
                p = skip_xml_ws(raw, p);
                let rel_close = raw[p..]
                    .windows(2)
                    .position(|w| w == b"?>")
                    .ok_or_else(|| {
                        Error::new(
                            ErrorCode::InvalidSyntax,
                            pos,
                            "unclosed XML processing instruction",
                        )
                    })?;
                let data_end = p + rel_close;
                let _ = validate_xml_chars(&raw[p..data_end], p)?;
                if opts.preserve_pis
                    && let (Some(d), Some(top)) = (doc.as_deref_mut(), stack.last())
                {
                    d.push_leaf(
                        NodeKind::PI,
                        top.node_idx,
                        RawSpan {
                            off: target_start as u32,
                            len: (target_end - target_start) as u32,
                            in_arena: false,
                        },
                        RawSpan {
                            off: p as u32,
                            len: (data_end - p) as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
                pos = data_end + 2;
            }
            b'/' => {
                let ns = pos + 2;
                let ne = scan_xml_name(raw, ns)?;
                let gt = skip_xml_ws(raw, ne);
                if gt >= raw.len() || raw[gt] != b'>' {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        gt,
                        "expected '>' closing XML end-tag",
                    ));
                }
                let Some(open) = stack.pop() else {
                    return Err(Error::new(
                        ErrorCode::MismatchedClosingTag,
                        pos,
                        "closing XML tag with no open element",
                    ));
                };
                if raw[open.ns..open.ne] != raw[ns..ne] {
                    return Err(Error::new(
                        ErrorCode::MismatchedClosingTag,
                        ns,
                        "closing XML tag name does not match open element",
                    ));
                }
                if let Some(d) = doc.as_deref_mut() {
                    d.close_container(open.node_idx);
                }
                if stack.is_empty() {
                    closed_root = true;
                }
                pos = gt + 1;
            }
            _ => {
                if closed_root {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos,
                        "multiple root elements are forbidden in XML 1.0",
                    ));
                }
                if stack.len() >= opts.max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        pos,
                        "XML element nesting exceeds max_depth",
                    ));
                }
                saw_root = true;
                let ns = pos + 1;
                let ne = scan_xml_name(raw, ns)?;
                let mut p = ne;
                attr_keys.reset();
                attr_ranges.clear();
                let mut needs_arena_attrs = false;

                loop {
                    let ws_before = p;
                    p = skip_xml_ws(raw, p);
                    if p >= raw.len() {
                        return Err(Error::new(
                            ErrorCode::UnexpectedEof,
                            p,
                            "unclosed XML start-tag",
                        ));
                    }
                    if raw[p] == b'>' || (raw[p] == b'/' && p + 1 < raw.len() && raw[p + 1] == b'>')
                    {
                        break;
                    }
                    if p == ws_before {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            p,
                            "missing required whitespace before XML attribute",
                        ));
                    }
                    let ans = p;
                    let ane = scan_xml_name(raw, ans)?;
                    if !attr_keys.insert_unique(raw, ans, ane - ans) {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            ans,
                            "duplicate XML attribute on element",
                        ));
                    }
                    let eq = skip_xml_ws(raw, ane);
                    if eq >= raw.len() || raw[eq] != b'=' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            eq,
                            "expected '=' after XML attribute name",
                        ));
                    }
                    let qp = skip_xml_ws(raw, eq + 1);
                    if qp >= raw.len() || (raw[qp] != b'"' && raw[qp] != b'\'') {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            qp,
                            "expected quoted XML attribute value",
                        ));
                    }
                    let q = raw[qp];
                    let vs = qp + 1;
                    let mut vp = vs;
                    let mut attr_escaped = false;
                    while vp < raw.len() && raw[vp] != q {
                        let b = raw[vp];
                        if b == b'<' {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                vp,
                                "'<' is forbidden inside XML attribute values",
                            ));
                        }
                        if matches!(b, b'&' | b'\r' | b'\n' | b'\t') {
                            attr_escaped = true;
                        }
                        vp += 1;
                    }
                    if vp >= raw.len() {
                        return Err(Error::new(
                            ErrorCode::UnclosedQuote,
                            qp,
                            "unclosed XML attribute quote",
                        ));
                    }
                    let ve = vp;
                    let _ = validate_xml_chars(&raw[vs..ve], vs)?;
                    if attr_escaped {
                        needs_arena_attrs = true;
                        if doc.is_none() {
                            unescape_xml_attr(raw, vs, ve, None)?;
                        }
                    }
                    attr_ranges.push(RawAttrRange {
                        ns: ans,
                        ne: ane,
                        vs,
                        ve,
                    });
                    p = ve + 1;
                }

                let self_closing = raw[p] == b'/';
                let attr_span_end = p;
                pos = p + if self_closing { 2 } else { 1 };

                let parent = stack.last().map_or(TapeNode::NULL_IDX, |e| e.node_idx);
                let has_attrs = !attr_ranges.is_empty();
                let elem_idx = if let Some(d) = doc.as_deref_mut() {
                    let (attr_meta, arena_attrs) = if has_attrs && needs_arena_attrs {
                        let block_off = d.arena_mut().len() as u32;
                        d.arena_mut()
                            .extend_from_slice(&(attr_ranges.len() as u32).to_le_bytes());
                        let mut val_scratch = Vec::new();
                        for ar in &attr_ranges {
                            val_scratch.clear();
                            unescape_xml_attr(raw, ar.vs, ar.ve, Some(&mut val_scratch))?;
                            let nlen = (ar.ne - ar.ns) as u32;
                            let vlen = val_scratch.len() as u32;
                            d.arena_mut().extend_from_slice(&nlen.to_le_bytes());
                            d.arena_mut().extend_from_slice(&vlen.to_le_bytes());
                            d.arena_mut().extend_from_slice(&raw[ar.ns..ar.ne]);
                            d.arena_mut().extend_from_slice(&val_scratch);
                        }
                        (block_off, true)
                    } else if has_attrs {
                        ((attr_span_end - ne) as u32, false)
                    } else {
                        (0, false)
                    };
                    let idx = d.push_container(
                        NodeKind::Element,
                        parent,
                        RawSpan {
                            off: ns as u32,
                            len: (ne - ns) as u32,
                            in_arena: false,
                        },
                        has_attrs,
                        attr_meta,
                        arena_attrs,
                    );
                    if self_closing {
                        d.close_container(idx);
                    }
                    idx
                } else {
                    0
                };

                if self_closing {
                    if stack.is_empty() {
                        closed_root = true;
                    }
                } else {
                    stack.push(OpenElem {
                        node_idx: elem_idx,
                        ns,
                        ne,
                    });
                }
            }
        }
    }

    if let Some(unclosed) = stack.last() {
        return Err(Error::new(
            ErrorCode::UnclosedTag,
            unclosed.ns,
            "unclosed XML element at end of input",
        ));
    }
    if !saw_root {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            raw.len(),
            "XML document lacks a root element",
        ));
    }
    Ok(())
}

/// Validates strict W3C XML 1.0 Fifth Edition well-formedness without building a DOM tape.
pub fn validate_xml(raw: &[u8], opts: MarkupParseOptions) -> Result<()> {
    run_xml_parser(raw, None, opts)
}

/// Parses strict W3C XML 1.0 Fifth Edition markup into `doc`.
pub fn parse_xml_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: MarkupParseOptions,
) -> Result<()> {
    run_xml_parser(raw, Some(doc), opts)
}

fn push_escaped_xml_text(s: &str, attr_mode: bool, out: &mut String) {
    for ch in s.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' if attr_mode => out.push_str("&quot;"),
            '\n' if attr_mode => out.push_str("&#10;"),
            '\r' if attr_mode => out.push_str("&#13;"),
            '\t' if attr_mode => out.push_str("&#9;"),
            _ => out.push(ch),
        }
    }
}

/// Serializes an XML [`Node`] subtree to canonical XML 1.0 markup.
pub fn write_node_xml(node: Node<'_, '_>, out: &mut String) {
    match node.kind() {
        NodeKind::Element => {
            out.push('<');
            out.push_str(node.name());
            for (k, v) in node.attributes() {
                out.push(' ');
                out.push_str(k);
                out.push_str("=\"");
                push_escaped_xml_text(v, true, out);
                out.push('"');
            }
            if node.is_empty() {
                out.push_str("/>");
            } else {
                out.push('>');
                for ch in node.children() {
                    write_node_xml(ch, out);
                }
                out.push_str("</");
                out.push_str(node.name());
                out.push('>');
            }
        }
        NodeKind::Text => push_escaped_xml_text(node.text(), false, out),
        NodeKind::CData => {
            out.push_str("<![CDATA[");
            out.push_str(node.text());
            out.push_str("]]>");
        }
        NodeKind::Comment => {
            out.push_str("<!--");
            out.push_str(node.text());
            out.push_str("-->");
        }
        NodeKind::PI => {
            out.push_str("<?");
            out.push_str(node.name());
            let body = node.text();
            if !body.is_empty() {
                out.push(' ');
                out.push_str(body);
            }
            out.push_str("?>");
        }
        _ => push_escaped_xml_text(node.text(), false, out),
    }
}
