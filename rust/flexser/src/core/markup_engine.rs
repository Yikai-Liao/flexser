// SPDX-License-Identifier: MIT

//! W3C XML 1.0 tag, attribute, entity, and `CDATA` engine synchronized with C++ `core/markup_engine.hpp`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::{Document, NodeKind, ScopeKeyGuard};

/// Validates and parses an XML 1.0 document into `doc` (`validate_only = true` skips DOM construction).
pub fn parse_xml_core(input: &[u8], mut doc: Option<&mut Document>) -> Result<()> {
    let bytes = if input.starts_with(b"\xEF\xBB\xBF") {
        &input[3..]
    } else {
        input
    };
    let text = std::str::from_utf8(bytes).map_err(|_| Error::new(ErrorCode::InvalidUtf8, 0))?;
    let b = text.as_bytes();
    let mut pos = 0usize;
    let mut stack: Vec<(&str, usize, u32)> = Vec::new();
    let mut saw_root = false;

    while pos < b.len() {
        if b[pos] == b'<' {
            if b.get(pos..pos + 4) == Some(b"<!--") {
                let end = text[pos + 4..]
                    .find("-->")
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
                pos += 4 + end + 3;
                continue;
            }
            if b.get(pos..pos + 2) == Some(b"<?") {
                let end = text[pos + 2..]
                    .find("?>")
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
                pos += 2 + end + 2;
                continue;
            }
            if b.get(pos..pos + 9) == Some(b"<![CDATA[") {
                if stack.is_empty() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                }
                let end = text[pos + 9..]
                    .find("]]>")
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
                if let Some(ref mut d) = doc {
                    d.push_str_kind(NodeKind::CData, &text[pos + 9..pos + 9 + end]);
                }
                if let Some(top) = stack.last_mut() {
                    top.2 += 1;
                }
                pos += 9 + end + 3;
                continue;
            }
            if b.get(pos..pos + 2) == Some(b"</") {
                let close_end = text[pos + 2..]
                    .find('>')
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
                let close_name = text[pos + 2..pos + 2 + close_end].trim();
                let Some((open_name, hdr_idx, children)) = stack.pop() else {
                    return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                };
                if open_name != close_name {
                    return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                }
                if let Some(ref mut d) = doc {
                    d.close_container(hdr_idx, children);
                }
                pos += 2 + close_end + 1;
                continue;
            }
            if saw_root && stack.is_empty() {
                return Err(Error::new(ErrorCode::TrailingBytes, pos));
            }
            if stack.len() >= 512 {
                return Err(Error::new(ErrorCode::DepthLimitExceeded, pos));
            }
            pos += 1;
            let name_start = pos;
            while pos < b.len() && !matches!(b[pos], b' ' | b'\t' | b'\r' | b'\n' | b'/' | b'>') {
                pos += 1;
            }
            if pos == name_start {
                return Err(Error::new(ErrorCode::InvalidSyntax, name_start));
            }
            let tag_name = &text[name_start..pos];
            let mut attr_guard = ScopeKeyGuard::new();
            let mut self_closing = false;
            loop {
                while pos < b.len() && matches!(b[pos], b' ' | b'\t' | b'\r' | b'\n') {
                    pos += 1;
                }
                if pos >= b.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, pos));
                }
                if b[pos] == b'>' {
                    pos += 1;
                    break;
                }
                if b.get(pos..pos + 2) == Some(b"/>") {
                    self_closing = true;
                    pos += 2;
                    break;
                }
                let ak_start = pos;
                while pos < b.len() && !matches!(b[pos], b'=' | b' ' | b'\t' | b'\r' | b'\n' | b'>')
                {
                    pos += 1;
                }
                let attr_name = &text[ak_start..pos];
                if attr_name.is_empty() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ak_start));
                }
                attr_guard.insert_unique(attr_name, ak_start)?;
                while pos < b.len() && matches!(b[pos], b' ' | b'\t' | b'\r' | b'\n') {
                    pos += 1;
                }
                if b.get(pos) != Some(&b'=') {
                    return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                }
                pos += 1;
                while pos < b.len() && matches!(b[pos], b' ' | b'\t' | b'\r' | b'\n') {
                    pos += 1;
                }
                let q = *b
                    .get(pos)
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
                if q != b'"' && q != b'\'' {
                    return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                }
                pos += 1;
                let av_start = pos;
                while pos < b.len() && b[pos] != q {
                    pos += 1;
                }
                if pos >= b.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, av_start));
                }
                let _ = decode_xml_entities(&text[av_start..pos], av_start)?;
                pos += 1;
            }
            saw_root = true;
            if let Some(top) = stack.last_mut() {
                top.2 += 1;
            }
            let hdr_idx = if let Some(ref mut d) = doc {
                d.open_element(tag_name)
            } else {
                0
            };
            if self_closing {
                if let Some(ref mut d) = doc {
                    d.close_container(hdr_idx, 0);
                }
            } else {
                stack.push((tag_name, hdr_idx, 0));
            }
        } else {
            let start = pos;
            while pos < b.len() && b[pos] != b'<' {
                pos += 1;
            }
            let raw_txt = &text[start..pos];
            if stack.is_empty() {
                if !raw_txt.trim().is_empty() {
                    return Err(Error::new(ErrorCode::TrailingBytes, start));
                }
            } else {
                let unesc = decode_xml_entities(raw_txt, start)?;
                if !unesc.trim().is_empty() {
                    if let Some(ref mut d) = doc {
                        d.push_str_kind(NodeKind::Text, &unesc);
                    }
                    if let Some(top) = stack.last_mut() {
                        top.2 += 1;
                    }
                }
            }
        }
    }
    if !saw_root || !stack.is_empty() {
        return Err(Error::new(ErrorCode::UnexpectedEof, pos));
    }
    Ok(())
}

fn decode_xml_entities(s: &str, off: usize) -> Result<String> {
    if !s.contains('&') {
        return Ok(s.to_owned());
    }
    let mut out = String::with_capacity(s.len());
    let mut rem = s;
    while let Some(amp) = rem.find('&') {
        out.push_str(&rem[..amp]);
        let after = &rem[amp + 1..];
        let semi = after
            .find(';')
            .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, off))?;
        let ent = &after[..semi];
        match ent {
            "lt" => out.push('<'),
            "gt" => out.push('>'),
            "amp" => out.push('&'),
            "quot" => out.push('"'),
            "apos" => out.push('\''),
            _ if ent.starts_with("#x") => {
                let cp = u32::from_str_radix(&ent[2..], 16)
                    .ok()
                    .and_then(char::from_u32)
                    .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, off))?;
                out.push(cp);
            }
            _ if ent.starts_with('#') => {
                let cp = ent[1..]
                    .parse::<u32>()
                    .ok()
                    .and_then(char::from_u32)
                    .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, off))?;
                out.push(cp);
            }
            _ => return Err(Error::new(ErrorCode::InvalidEscape, off)),
        }
        rem = &after[semi + 1..];
    }
    out.push_str(rem);
    Ok(out)
}
