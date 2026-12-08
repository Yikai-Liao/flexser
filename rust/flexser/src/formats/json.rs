// SPDX-License-Identifier: MIT

//! Declarative RFC 8259 JSON specification & fast-cursor facade (`formats/json.hpp`).

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::json_cursor::JsonCursor;
use crate::core::tape::{Document, NodeKind};

/// Zero-DOM single-pass RFC 8259 syntax and UTF-8 validation.
pub fn validate_json(input: &[u8]) -> Result<()> {
    let mut scratch = Vec::new();
    let mut cur = JsonCursor::new(input, &mut scratch);
    cur.skip_value()?;
    cur.finish()
}

/// Parses RFC 8259 JSON into a flat 16-byte preorder [`Document`] tape.
pub fn from_json_tape(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    let mut scratch = Vec::new();
    let mut cur = JsonCursor::new(input, &mut scratch);
    emit_value(&mut cur, &mut doc)?;
    cur.finish()?;
    Ok(doc)
}

fn emit_value(cur: &mut JsonCursor<'_, '_>, doc: &mut Document) -> Result<()> {
    match cur.peek_ws()? {
        b'n' => {
            cur.read_null()?;
            doc.push_scalar(NodeKind::Null, 0, 0);
            Ok(())
        }
        b't' | b'f' => {
            let v = cur.read_bool()?;
            doc.push_scalar(NodeKind::Bool, 0, u64::from(v));
            Ok(())
        }
        b'"' => {
            let s = cur.read_str()?;
            doc.push_string(s.as_str());
            Ok(())
        }
        b'-' | b'0'..=b'9' => {
            let (i_opt, flt) = cur.read_number_f64()?;
            if let Some(iv) = i_opt {
                doc.push_scalar(NodeKind::Int64, 0, iv as u64);
            } else {
                doc.push_scalar(NodeKind::Float64, 0, flt.to_bits());
            }
            Ok(())
        }
        b'[' => {
            let header = doc.open_container(NodeKind::Array);
            let mut count = 0u32;
            cur.read_array(|c| {
                count += 1;
                emit_value(c, doc)
            })?;
            doc.close_container(header, count);
            Ok(())
        }
        b'{' => {
            let header = doc.open_container(NodeKind::Object);
            let mut pairs = 0u32;
            cur.read_object(|k, c| {
                pairs += 1;
                doc.push_string(k);
                emit_value(c, doc)
            })?;
            doc.close_container(header, pairs);
            Ok(())
        }
        _ => Err(Error::new(ErrorCode::InvalidSyntax, cur.position())),
    }
}
