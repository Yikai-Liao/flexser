// SPDX-License-Identifier: MIT

//! Unified line, section, stanza, and indented-block engine synchronized with
//! C++ `core/{line_engine,section_engine,yaml_engine}.hpp`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::{ScopeKeyGuard, ValueSink};

/// Dialect mode for line/section key-value formats.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LineDialectKind {
    /// `[section]` + `k = v` (`INI`, `GitConfig`).
    Ini {
        /// Allows `[sec "sub"]` subsection headers (`GitConfig`).
        allow_subsection: bool,
    },
    /// `[table.path]` + typed `k = v` (`TOML 1.0`).
    Toml,
    /// `export K=V` or `K=V` (`.env`).
    Env,
    /// `k = v` or `k: v` (`Java .properties`).
    Properties,
    /// Blank-line separated `Field: Value` stanzas (`deb822`).
    Deb822,
}

/// Parses a line/section/stanza configuration stream into `sink`.
pub fn parse_line_dialect(
    input: &[u8],
    kind: LineDialectKind,
    sink: &mut impl ValueSink,
) -> Result<()> {
    let text = std::str::from_utf8(if input.starts_with(b"\xEF\xBB\xBF") {
        &input[3..]
    } else {
        input
    })
    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, 0))?;

    if kind == LineDialectKind::Deb822 {
        return parse_deb822(text, sink);
    }
    if kind == LineDialectKind::Toml {
        return parse_toml(text, sink);
    }

    let root = sink.begin_object()?;
    let mut root_pairs = 0u32;
    let mut root_guard = ScopeKeyGuard::new();
    let mut sec_tok: Option<(usize, u32, ScopeKeyGuard)> = None;
    let mut seen_sections = ScopeKeyGuard::new();

    for (line_idx, raw_line) in text.lines().enumerate() {
        let trimmed = raw_line.trim();
        if trimmed.is_empty()
            || trimmed.starts_with('#')
            || (matches!(
                kind,
                LineDialectKind::Ini { .. } | LineDialectKind::Properties
            ) && (trimmed.starts_with(';')
                || (kind == LineDialectKind::Properties && trimmed.starts_with('!'))))
        {
            continue;
        }
        if matches!(kind, LineDialectKind::Ini { .. } | LineDialectKind::Toml)
            && trimmed.starts_with('[')
        {
            if !trimmed.ends_with(']') {
                return Err(Error::new(ErrorCode::InvalidSyntax, line_idx));
            }
            if let Some((stok, spairs, _)) = sec_tok.take() {
                sink.end_object(stok, spairs)?;
            }
            let sec_name = trimmed[1..trimmed.len() - 1].trim();
            if sec_name.is_empty() {
                return Err(Error::new(ErrorCode::InvalidSyntax, line_idx));
            }
            if kind == LineDialectKind::Toml {
                seen_sections.insert_unique(sec_name, line_idx)?;
            }
            sink.on_key(sec_name)?;
            root_pairs += 1;
            let stok = sink.begin_object()?;
            sec_tok = Some((stok, 0, ScopeKeyGuard::new()));
            continue;
        }

        let work = if kind == LineDialectKind::Env {
            trimmed
                .strip_prefix("export ")
                .map(str::trim_start)
                .unwrap_or(trimmed)
        } else {
            trimmed
        };
        let sep_pos = if kind == LineDialectKind::Properties {
            work.find(['=', ':'])
        } else {
            work.find('=')
        }
        .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, line_idx))?;

        let key = work[..sep_pos].trim().trim_matches('"');
        if key.is_empty() {
            return Err(Error::new(ErrorCode::InvalidSyntax, line_idx));
        }
        let val_raw = strip_inline_comment(work[sep_pos + 1..].trim(), kind);

        if let Some((_, ref mut spairs, ref mut sguard)) = sec_tok {
            if kind == LineDialectKind::Toml {
                sguard.insert_unique(key, line_idx)?;
            }
            sink.on_key(key)?;
            emit_typed_scalar(val_raw, kind, line_idx, sink)?;
            *spairs += 1;
        } else {
            if kind == LineDialectKind::Toml {
                root_guard.insert_unique(key, line_idx)?;
            }
            sink.on_key(key)?;
            emit_typed_scalar(val_raw, kind, line_idx, sink)?;
            root_pairs += 1;
        }
    }

    if let Some((stok, spairs, _)) = sec_tok.take() {
        sink.end_object(stok, spairs)?;
    }
    sink.end_object(root, root_pairs)
}

fn strip_inline_comment(s: &str, kind: LineDialectKind) -> &str {
    if matches!(kind, LineDialectKind::Properties) || s.starts_with('"') || s.starts_with('\'') {
        return s;
    }
    match s.find(" #") {
        Some(idx) => s[..idx].trim_end(),
        None => s,
    }
}

fn emit_typed_scalar(
    raw: &str,
    kind: LineDialectKind,
    off: usize,
    sink: &mut impl ValueSink,
) -> Result<()> {
    if (raw.starts_with('"') && raw.ends_with('"') && raw.len() >= 2)
        || (raw.starts_with('\'') && raw.ends_with('\'') && raw.len() >= 2)
    {
        return sink.on_str(&raw[1..raw.len() - 1]);
    }
    if matches!(kind, LineDialectKind::Env | LineDialectKind::Properties) {
        return sink.on_str(raw);
    }
    if raw == "true" {
        return sink.on_bool(true);
    }
    if raw == "false" {
        return sink.on_bool(false);
    }
    if kind == LineDialectKind::Toml && raw.starts_with('[') && raw.ends_with(']') {
        let arr = sink.begin_array()?;
        let inner = raw[1..raw.len() - 1].trim();
        let mut cnt = 0u32;
        if !inner.is_empty() {
            for item in inner.split(',') {
                let it = item.trim();
                if !it.is_empty() {
                    emit_typed_scalar(it, kind, off, sink)?;
                    cnt += 1;
                }
            }
        }
        return sink.end_array(arr, cnt);
    }
    let clean = if kind == LineDialectKind::Toml {
        raw.replace('_', "")
    } else {
        raw.to_owned()
    };
    if let Ok(iv) = clean.parse::<i64>() {
        return sink.on_i64(iv);
    }
    if let Ok(fv) = clean.parse::<f64>()
        && fv.is_finite()
    {
        return sink.on_f64(fv);
    }
    if kind == LineDialectKind::Toml {
        if raw.contains('-') || raw.contains(':') {
            return sink.on_str(raw);
        }
        return Err(Error::new(ErrorCode::InvalidSyntax, off));
    }
    sink.on_str(raw)
}

fn parse_deb822(text: &str, sink: &mut impl ValueSink) -> Result<()> {
    let arr = sink.begin_array()?;
    let mut stanzas = 0u32;
    let mut cur_obj: Option<(usize, u32, String, String)> = None;

    for (idx, line) in text.lines().enumerate() {
        if line.trim_start().starts_with('#') {
            continue;
        }
        if line.trim().is_empty() {
            if let Some((otok, mut pairs, last_k, last_v)) = cur_obj.take() {
                if !last_k.is_empty() {
                    sink.on_key(&last_k)?;
                    sink.on_str(&last_v)?;
                    pairs += 1;
                }
                sink.end_object(otok, pairs)?;
                stanzas += 1;
            }
            continue;
        }
        if line.starts_with([' ', '\t']) {
            let Some((_, _, _, ref mut last_v)) = cur_obj else {
                return Err(Error::new(ErrorCode::InvalidSyntax, idx));
            };
            last_v.push('\n');
            last_v.push_str(line.trim());
        } else {
            let colon = line
                .find(':')
                .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, idx))?;
            let key = line[..colon].trim().to_owned();
            let val = line[colon + 1..].trim().to_owned();
            if let Some((_, ref mut pairs, ref mut lk, ref mut lv)) = cur_obj {
                sink.on_key(lk)?;
                sink.on_str(lv)?;
                *pairs += 1;
                *lk = key;
                *lv = val;
            } else {
                let otok = sink.begin_object()?;
                cur_obj = Some((otok, 0, key, val));
            }
        }
    }
    if let Some((otok, mut pairs, last_k, last_v)) = cur_obj.take() {
        if !last_k.is_empty() {
            sink.on_key(&last_k)?;
            sink.on_str(&last_v)?;
            pairs += 1;
        }
        sink.end_object(otok, pairs)?;
        stanzas += 1;
    }
    sink.end_array(arr, stanzas)
}

/// Parses YAML 1.2 block/flow mappings & sequences into `sink` (rejecting block tab indentation).
pub fn parse_yaml_dialect(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    let text = std::str::from_utf8(if input.starts_with(b"\xEF\xBB\xBF") {
        &input[3..]
    } else {
        input
    })
    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, 0))?;
    let mut lines: Vec<(usize, usize, &str)> = Vec::new();
    for (idx, raw) in text.lines().enumerate() {
        if raw.starts_with('\t') {
            return Err(Error::new(ErrorCode::InvalidSyntax, idx));
        }
        let indent = raw.bytes().take_while(|&b| b == b' ').count();
        if raw.as_bytes().get(indent) == Some(&b'\t') {
            return Err(Error::new(ErrorCode::InvalidSyntax, idx));
        }
        let body = raw[indent..].trim_end();
        if body.is_empty() || body.starts_with('#') || body == "---" || body == "..." {
            continue;
        }
        lines.push((idx, indent, body));
    }
    if lines.is_empty() {
        return sink.on_null();
    }
    let mut pos = 0usize;
    parse_yaml_node(&lines, &mut pos, lines[0].1, sink)
}

fn parse_yaml_node(
    lines: &[(usize, usize, &str)],
    pos: &mut usize,
    base_indent: usize,
    sink: &mut impl ValueSink,
) -> Result<()> {
    let (line_no, _, first) = lines[*pos];
    if first.starts_with('{') || first.starts_with('[') {
        let spec = crate::core::brace_engine::BraceSpec {
            slash_comments: false,
            hash_comments: true,
            single_quotes: true,
            triple_single_multiline: false,
            trailing_comma: true,
            newline_sep: false,
            braceless_root: false,
            quoteless_strings: false,
            extended_numbers: true,
            key_mode: crate::core::brace_engine::BraceKeyMode::HjsonKey,
            reject_duplicate_keys: true,
        };
        *pos += 1;
        return crate::core::brace_engine::parse_brace_dialect(first.as_bytes(), &spec, sink);
    }
    if first.starts_with("- ") || first == "-" {
        let arr = sink.begin_array()?;
        let mut count = 0u32;
        while *pos < lines.len()
            && lines[*pos].1 == base_indent
            && (lines[*pos].2.starts_with("- ") || lines[*pos].2 == "-")
        {
            let item = lines[*pos].2.strip_prefix('-').unwrap_or("").trim();
            *pos += 1;
            if item.is_empty() {
                if *pos < lines.len() && lines[*pos].1 > base_indent {
                    let child_ind = lines[*pos].1;
                    parse_yaml_node(lines, pos, child_ind, sink)?;
                } else {
                    sink.on_null()?;
                }
            } else {
                emit_yaml_scalar(item, sink)?;
            }
            count += 1;
        }
        return sink.end_array(arr, count);
    }
    if let Some(colon) = first.find(':') {
        let obj = sink.begin_object()?;
        let mut guard = ScopeKeyGuard::new();
        let mut pairs = 0u32;
        let _ = colon;
        while *pos < lines.len() && lines[*pos].1 == base_indent {
            let (lno, _, cur) = lines[*pos];
            let Some(cidx) = cur.find(':') else {
                return Err(Error::new(ErrorCode::InvalidSyntax, lno));
            };
            let k = cur[..cidx].trim().trim_matches(['"', '\'']);
            if k.is_empty() {
                return Err(Error::new(ErrorCode::InvalidSyntax, lno));
            }
            guard.insert_unique(k, lno)?;
            let rest = cur[cidx + 1..].trim();
            sink.on_key(k)?;
            *pos += 1;
            if rest.is_empty() {
                if *pos < lines.len() && lines[*pos].1 > base_indent {
                    let child_ind = lines[*pos].1;
                    parse_yaml_node(lines, pos, child_ind, sink)?;
                } else {
                    sink.on_null()?;
                }
            } else {
                emit_yaml_scalar(rest, sink)?;
            }
            pairs += 1;
        }
        return sink.end_object(obj, pairs);
    }
    *pos += 1;
    let _ = line_no;
    emit_yaml_scalar(first, sink)
}

fn emit_yaml_scalar(raw: &str, sink: &mut impl ValueSink) -> Result<()> {
    let s = match raw.find(" #") {
        Some(i) if !raw.starts_with(['"', '\'']) => raw[..i].trim_end(),
        _ => raw,
    };
    if (s.starts_with('"') && s.ends_with('"') && s.len() >= 2)
        || (s.starts_with('\'') && s.ends_with('\'') && s.len() >= 2)
    {
        return sink.on_str(&s[1..s.len() - 1]);
    }
    match s {
        "null" | "~" => sink.on_null(),
        "true" => sink.on_bool(true),
        "false" => sink.on_bool(false),
        _ => {
            if let Ok(iv) = s.parse::<i64>() {
                return sink.on_i64(iv);
            }
            if let Ok(fv) = s.parse::<f64>()
                && fv.is_finite()
            {
                return sink.on_f64(fv);
            }
            sink.on_str(s)
        }
    }
}

const MAX_TOML_DEPTH: usize = 256;

#[derive(Clone, Copy, PartialEq, Eq)]
enum TomlTableState {
    Implicit,
    Header,
    Dotted,
    Inline,
}

enum TomlNode {
    Table {
        state: TomlTableState,
        fields: Vec<(String, usize)>,
    },
    ArrayOfTables {
        items: Vec<usize>,
    },
    Scalar(TomlScalar),
}

enum TomlScalar {
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(String),
    Array(Vec<TomlScalar>),
    InlineTable(Vec<(String, TomlScalar)>),
}

struct TomlArena {
    nodes: Vec<TomlNode>,
}

impl TomlArena {
    fn new() -> Self {
        Self {
            nodes: vec![TomlNode::Table {
                state: TomlTableState::Implicit,
                fields: Vec::new(),
            }],
        }
    }

    fn alloc(&mut self, node: TomlNode) -> usize {
        let id = self.nodes.len();
        self.nodes.push(node);
        id
    }

    fn find_field(&self, table_id: usize, key: &str) -> Option<usize> {
        let TomlNode::Table { fields, .. } = &self.nodes[table_id] else {
            return None;
        };
        fields.iter().find(|(k, _)| k == key).map(|(_, id)| *id)
    }

    fn push_field(&mut self, table_id: usize, key: String, child_id: usize) {
        if let TomlNode::Table { fields, .. } = &mut self.nodes[table_id] {
            fields.push((key, child_id));
        }
    }

    fn emit_node(&self, id: usize, sink: &mut impl ValueSink) -> Result<()> {
        match &self.nodes[id] {
            TomlNode::Table { fields, .. } => {
                let obj = sink.begin_object()?;
                for (k, child) in fields {
                    sink.on_key(k)?;
                    self.emit_node(*child, sink)?;
                }
                sink.end_object(obj, fields.len() as u32)
            }
            TomlNode::ArrayOfTables { items } => {
                let arr = sink.begin_array()?;
                for &item in items {
                    self.emit_node(item, sink)?;
                }
                sink.end_array(arr, items.len() as u32)
            }
            TomlNode::Scalar(val) => Self::emit_scalar(val, sink),
        }
    }

    fn emit_scalar(val: &TomlScalar, sink: &mut impl ValueSink) -> Result<()> {
        match val {
            TomlScalar::Bool(b) => sink.on_bool(*b),
            TomlScalar::Int(i) => sink.on_i64(*i),
            TomlScalar::Float(f) => sink.on_f64(*f),
            TomlScalar::Str(s) => sink.on_str(s),
            TomlScalar::Array(items) => {
                let arr = sink.begin_array()?;
                for it in items {
                    Self::emit_scalar(it, sink)?;
                }
                sink.end_array(arr, items.len() as u32)
            }
            TomlScalar::InlineTable(fields) => {
                let obj = sink.begin_object()?;
                for (k, v) in fields {
                    sink.on_key(k)?;
                    Self::emit_scalar(v, sink)?;
                }
                sink.end_object(obj, fields.len() as u32)
            }
        }
    }
}

struct TomlCursor<'a> {
    text: &'a str,
    bytes: &'a [u8],
    pos: usize,
}

impl<'a> TomlCursor<'a> {
    const fn new(text: &'a str) -> Self {
        Self {
            text,
            bytes: text.as_bytes(),
            pos: 0,
        }
    }

    #[inline]
    const fn rem(&self) -> usize {
        self.bytes.len() - self.pos
    }

    #[inline]
    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() && matches!(self.bytes[self.pos], b' ' | b'\t') {
            self.pos += 1;
        }
    }

    fn skip_newline(&mut self) -> bool {
        if self.pos < self.bytes.len() && self.bytes[self.pos] == b'\n' {
            self.pos += 1;
            return true;
        }
        if self.rem() >= 2 && self.bytes[self.pos] == b'\r' && self.bytes[self.pos + 1] == b'\n' {
            self.pos += 2;
            return true;
        }
        false
    }

    fn skip_comment(&mut self) -> Result<bool> {
        if self.pos >= self.bytes.len() || self.bytes[self.pos] != b'#' {
            return Ok(false);
        }
        self.pos += 1;
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b'\n' {
                break;
            }
            if b == b'\r' {
                if self.rem() >= 2 && self.bytes[self.pos + 1] == b'\n' {
                    break;
                }
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
            if (b < 0x20 && b != b'\t') || b == 0x7F {
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
            self.pos += 1;
        }
        Ok(true)
    }

    fn skip_ws_and_lines(&mut self) -> Result<()> {
        loop {
            self.skip_ws();
            let _ = self.skip_comment()?;
            if !self.skip_newline() {
                break;
            }
        }
        Ok(())
    }

    fn expect_end_of_statement(&mut self) -> Result<()> {
        self.skip_ws();
        let _ = self.skip_comment()?;
        if self.pos == self.bytes.len() || self.skip_newline() {
            return Ok(());
        }
        Err(Error::new(ErrorCode::InvalidSyntax, self.pos))
    }

    fn read_key_segment(&mut self) -> Result<String> {
        self.skip_ws();
        if self.pos >= self.bytes.len() {
            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
        }
        match self.bytes[self.pos] {
            b'"' => self.read_quoted_string(b'"', false),
            b'\'' => self.read_quoted_string(b'\'', false),
            b if b.is_ascii_alphanumeric() || b == b'_' || b == b'-' => {
                let start = self.pos;
                while self.pos < self.bytes.len() {
                    let c = self.bytes[self.pos];
                    if c.is_ascii_alphanumeric() || c == b'_' || c == b'-' {
                        self.pos += 1;
                    } else {
                        break;
                    }
                }
                Ok(self.text[start..self.pos].to_owned())
            }
            _ => Err(Error::new(ErrorCode::InvalidSyntax, self.pos)),
        }
    }

    fn read_dotted_path(&mut self, base_depth: usize) -> Result<Vec<String>> {
        if base_depth + 1 > MAX_TOML_DEPTH {
            return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
        }
        let mut segs = vec![self.read_key_segment()?];
        loop {
            self.skip_ws();
            if self.pos < self.bytes.len() && self.bytes[self.pos] == b'.' {
                self.pos += 1;
                if base_depth + segs.len() + 1 > MAX_TOML_DEPTH {
                    return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
                }
                segs.push(self.read_key_segment()?);
            } else {
                break;
            }
        }
        Ok(segs)
    }

    fn read_hex_scalar(&mut self, digits: usize) -> Result<char> {
        if self.rem() < digits {
            return Err(Error::new(ErrorCode::InvalidEscape, self.pos));
        }
        let slice = &self.text[self.pos..self.pos + digits];
        if !slice.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(Error::new(ErrorCode::InvalidEscape, self.pos));
        }
        let code = u32::from_str_radix(slice, 16)
            .map_err(|_| Error::new(ErrorCode::InvalidEscape, self.pos))?;
        let ch =
            char::from_u32(code).ok_or_else(|| Error::new(ErrorCode::InvalidEscape, self.pos))?;
        self.pos += digits;
        Ok(ch)
    }

    fn read_quoted_string(&mut self, delim: u8, allow_multiline: bool) -> Result<String> {
        let triple = [delim, delim, delim];
        let is_basic = delim == b'"';
        let multiline =
            if allow_multiline && self.rem() >= 3 && self.bytes[self.pos..self.pos + 3] == triple {
                self.pos += 3;
                let _ = self.skip_newline();
                true
            } else {
                self.pos += 1;
                false
            };
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            if multiline {
                if self.rem() >= 3 && self.bytes[self.pos..self.pos + 3] == triple {
                    self.pos += 3;
                    for _ in 0..2 {
                        if self.pos < self.bytes.len() && self.bytes[self.pos] == delim {
                            out.push(char::from(delim));
                            self.pos += 1;
                        } else {
                            break;
                        }
                    }
                    return Ok(out);
                }
                if self.bytes[self.pos] == b'\r' {
                    if self.rem() >= 2 && self.bytes[self.pos + 1] == b'\n' {
                        out.push('\n');
                        self.pos += 2;
                        continue;
                    }
                    return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                }
                if self.bytes[self.pos] == b'\n' {
                    out.push('\n');
                    self.pos += 1;
                    continue;
                }
            } else if self.bytes[self.pos] == delim {
                self.pos += 1;
                return Ok(out);
            }

            let b = self.bytes[self.pos];
            if is_basic && b == 0x5C {
                self.pos += 1;
                if self.pos >= self.bytes.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
                }
                if multiline && matches!(self.bytes[self.pos], b' ' | b'\t' | b'\r' | b'\n') {
                    self.skip_ws();
                    if !self.skip_newline() {
                        return Err(Error::new(ErrorCode::InvalidEscape, self.pos));
                    }
                    while self.pos < self.bytes.len() {
                        if matches!(self.bytes[self.pos], b' ' | b'\t') {
                            self.pos += 1;
                        } else if !self.skip_newline() {
                            break;
                        }
                    }
                    continue;
                }
                let esc = self.bytes[self.pos];
                self.pos += 1;
                match esc {
                    b'b' => out.push(char::from(8)),
                    b't' => out.push('\t'),
                    b'n' => out.push('\n'),
                    b'f' => out.push(char::from(12)),
                    b'r' => out.push('\r'),
                    b'"' => out.push('"'),
                    0x5C => out.push(char::from(0x5C)),
                    b'u' => out.push(self.read_hex_scalar(4)?),
                    b'U' => out.push(self.read_hex_scalar(8)?),
                    _ => return Err(Error::new(ErrorCode::InvalidEscape, self.pos - 1)),
                }
                continue;
            }
            if (b < 0x20 && b != b'\t') || b == 0x7F {
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
            let ch = self.text[self.pos..].chars().next().unwrap();
            out.push(ch);
            self.pos += ch.len_utf8();
        }
        Err(Error::new(ErrorCode::UnexpectedEof, self.pos))
    }

    fn read_value(&mut self, depth: usize) -> Result<TomlScalar> {
        if depth > MAX_TOML_DEPTH {
            return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
        }
        self.skip_ws();
        if self.pos >= self.bytes.len() {
            return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
        }
        let voff = self.pos;
        match self.bytes[self.pos] {
            b'"' => Ok(TomlScalar::Str(self.read_quoted_string(b'"', true)?)),
            b'\'' => Ok(TomlScalar::Str(self.read_quoted_string(b'\'', true)?)),
            b'[' => {
                self.pos += 1;
                let mut items = Vec::new();
                loop {
                    self.skip_ws_and_lines()?;
                    if self.pos >= self.bytes.len() {
                        return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
                    }
                    if self.bytes[self.pos] == b']' {
                        self.pos += 1;
                        return Ok(TomlScalar::Array(items));
                    }
                    items.push(self.read_value(depth + 1)?);
                    self.skip_ws_and_lines()?;
                    if self.pos < self.bytes.len() && self.bytes[self.pos] == b',' {
                        self.pos += 1;
                    } else if self.pos < self.bytes.len() && self.bytes[self.pos] == b']' {
                        self.pos += 1;
                        return Ok(TomlScalar::Array(items));
                    } else {
                        return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                    }
                }
            }
            b'{' => {
                self.pos += 1;
                let mut fields: Vec<(String, TomlScalar)> = Vec::new();
                loop {
                    self.skip_ws();
                    if self.pos >= self.bytes.len() {
                        return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
                    }
                    if self.bytes[self.pos] == b'}' {
                        self.pos += 1;
                        return Ok(TomlScalar::InlineTable(fields));
                    }
                    let k = self.read_key_segment()?;
                    if fields.iter().any(|(ek, _)| ek == &k) {
                        return Err(Error::new(ErrorCode::DuplicateKey, self.pos));
                    }
                    self.skip_ws();
                    if self.pos >= self.bytes.len() || self.bytes[self.pos] != b'=' {
                        return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                    }
                    self.pos += 1;
                    let v = self.read_value(depth + 1)?;
                    fields.push((k, v));
                    self.skip_ws();
                    if self.pos < self.bytes.len() && self.bytes[self.pos] == b',' {
                        self.pos += 1;
                    } else if self.pos < self.bytes.len() && self.bytes[self.pos] == b'}' {
                        self.pos += 1;
                        return Ok(TomlScalar::InlineTable(fields));
                    } else {
                        return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                    }
                }
            }
            _ => {
                let start = self.pos;
                while self.pos < self.bytes.len()
                    && !matches!(
                        self.bytes[self.pos],
                        b' ' | b'\t' | b'\r' | b'\n' | b',' | b']' | b'}' | b'#'
                    )
                {
                    self.pos += 1;
                }
                if self.pos > start + 9
                    && self.bytes[start + 4] == b'-'
                    && self.bytes[start + 7] == b'-'
                    && self.rem() >= 3
                    && self.bytes[self.pos] == b' '
                    && self.bytes[self.pos + 1].is_ascii_digit()
                {
                    self.pos += 1;
                    while self.pos < self.bytes.len()
                        && !matches!(
                            self.bytes[self.pos],
                            b' ' | b'\t' | b'\r' | b'\n' | b',' | b']' | b'}' | b'#'
                        )
                    {
                        self.pos += 1;
                    }
                }
                parse_toml_bare_scalar(&self.text[start..self.pos], voff)
            }
        }
    }
}

fn valid_underscore_digits(s: &str, radix: u32) -> bool {
    let b = s.as_bytes();
    if b.is_empty() || b[0] == b'_' || b[b.len() - 1] == b'_' {
        return false;
    }
    let is_d = |c: u8| match radix {
        16 => c.is_ascii_hexdigit(),
        8 => matches!(c, b'0'..=b'7'),
        2 => matches!(c, b'0' | b'1'),
        _ => c.is_ascii_digit(),
    };
    for (i, &c) in b.iter().enumerate() {
        if c == b'_' && (!is_d(b[i - 1]) || !is_d(b[i + 1])) {
            return false;
        }
    }
    true
}

fn parse_toml_bare_scalar(raw: &str, off: usize) -> Result<TomlScalar> {
    if raw.is_empty() {
        return Err(Error::new(ErrorCode::InvalidSyntax, off));
    }
    match raw {
        "true" => return Ok(TomlScalar::Bool(true)),
        "false" => return Ok(TomlScalar::Bool(false)),
        "inf" | "+inf" => return Ok(TomlScalar::Float(f64::INFINITY)),
        "-inf" => return Ok(TomlScalar::Float(f64::NEG_INFINITY)),
        "nan" | "+nan" | "-nan" => return Ok(TomlScalar::Float(f64::NAN)),
        _ => {}
    }
    let rb = raw.as_bytes();
    if (rb.len() >= 10 && rb[4] == b'-' && rb[7] == b'-' && rb[..4].iter().all(u8::is_ascii_digit))
        || (rb.len() >= 8
            && rb[2] == b':'
            && rb[5] == b':'
            && rb[..2].iter().all(u8::is_ascii_digit))
    {
        return Ok(TomlScalar::Str(raw.to_owned()));
    }
    if let Some((radix, body)) = raw
        .strip_prefix("0x")
        .map(|s| (16, s))
        .or_else(|| raw.strip_prefix("0o").map(|s| (8, s)))
        .or_else(|| raw.strip_prefix("0b").map(|s| (2, s)))
    {
        if !valid_underscore_digits(body, radix) {
            return Err(Error::new(ErrorCode::InvalidNumber, off));
        }
        let clean = body.replace('_', "");
        let v = i64::from_str_radix(&clean, radix)
            .map_err(|_| Error::new(ErrorCode::InvalidNumber, off))?;
        return Ok(TomlScalar::Int(v));
    }

    let unsigned = raw.strip_prefix(['+', '-']).unwrap_or(raw);
    if !raw.contains(['.', 'e', 'E']) {
        if !valid_underscore_digits(unsigned, 10)
            || (unsigned.len() > 1 && unsigned.starts_with('0'))
        {
            return Err(Error::new(ErrorCode::InvalidSyntax, off));
        }
        let clean = raw.replace('_', "");
        let iv = clean
            .parse::<i64>()
            .map_err(|_| Error::new(ErrorCode::InvalidNumber, off))?;
        return Ok(TomlScalar::Int(iv));
    }

    let ub = unsigned.as_bytes();
    if ub.is_empty()
        || ub[0] == b'.'
        || ub[ub.len() - 1] == b'.'
        || ub[0] == b'_'
        || ub[ub.len() - 1] == b'_'
    {
        return Err(Error::new(ErrorCode::InvalidNumber, off));
    }
    for i in 0..ub.len() {
        if (ub[i] == b'.' || ub[i] == b'_')
            && (i == 0
                || i + 1 >= ub.len()
                || !ub[i - 1].is_ascii_digit()
                || !ub[i + 1].is_ascii_digit())
        {
            return Err(Error::new(ErrorCode::InvalidNumber, off));
        }
    }
    let clean = raw.replace('_', "");
    let fv = clean
        .parse::<f64>()
        .map_err(|_| Error::new(ErrorCode::InvalidNumber, off))?;
    Ok(TomlScalar::Float(fv))
}

fn parse_toml(text: &str, sink: &mut impl ValueSink) -> Result<()> {
    let mut lx = TomlCursor::new(text);
    let mut arena = TomlArena::new();
    let mut cur_table = 0usize;
    let mut cur_depth = 0usize;

    loop {
        lx.skip_ws_and_lines()?;
        if lx.pos >= lx.bytes.len() {
            break;
        }
        let stmt_off = lx.pos;
        if lx.bytes[lx.pos] == b'[' {
            lx.pos += 1;
            let is_aot = if lx.pos < lx.bytes.len() && lx.bytes[lx.pos] == b'[' {
                lx.pos += 1;
                true
            } else {
                false
            };
            let segs = lx.read_dotted_path(0)?;
            lx.skip_ws();
            if lx.pos >= lx.bytes.len() || lx.bytes[lx.pos] != b']' {
                return Err(Error::new(ErrorCode::InvalidSyntax, lx.pos));
            }
            lx.pos += 1;
            if is_aot {
                if lx.pos >= lx.bytes.len() || lx.bytes[lx.pos] != b']' {
                    return Err(Error::new(ErrorCode::InvalidSyntax, lx.pos));
                }
                lx.pos += 1;
            }
            lx.expect_end_of_statement()?;

            let mut parent = 0usize;
            for seg in &segs[..segs.len() - 1] {
                if let Some(cid) = arena.find_field(parent, seg) {
                    match &arena.nodes[cid] {
                        TomlNode::Table { state, .. } if *state != TomlTableState::Inline => {
                            parent = cid
                        }
                        TomlNode::ArrayOfTables { items } => parent = *items.last().unwrap(),
                        _ => return Err(Error::new(ErrorCode::InvalidSyntax, stmt_off)),
                    }
                } else {
                    let nid = arena.alloc(TomlNode::Table {
                        state: TomlTableState::Implicit,
                        fields: Vec::new(),
                    });
                    arena.push_field(parent, seg.clone(), nid);
                    parent = nid;
                }
            }
            let leaf = &segs[segs.len() - 1];
            if is_aot {
                if let Some(cid) = arena.find_field(parent, leaf) {
                    if !matches!(arena.nodes[cid], TomlNode::ArrayOfTables { .. }) {
                        return Err(Error::new(ErrorCode::DuplicateKey, stmt_off));
                    }
                    let elem = arena.alloc(TomlNode::Table {
                        state: TomlTableState::Header,
                        fields: Vec::new(),
                    });
                    if let TomlNode::ArrayOfTables { items } = &mut arena.nodes[cid] {
                        items.push(elem);
                    }
                    cur_table = elem;
                } else {
                    let elem = arena.alloc(TomlNode::Table {
                        state: TomlTableState::Header,
                        fields: Vec::new(),
                    });
                    let aot = arena.alloc(TomlNode::ArrayOfTables { items: vec![elem] });
                    arena.push_field(parent, leaf.clone(), aot);
                    cur_table = elem;
                }
            } else if let Some(cid) = arena.find_field(parent, leaf) {
                match &mut arena.nodes[cid] {
                    TomlNode::Table { state, .. } if *state == TomlTableState::Implicit => {
                        *state = TomlTableState::Header;
                        cur_table = cid;
                    }
                    _ => return Err(Error::new(ErrorCode::DuplicateKey, stmt_off)),
                }
            } else {
                let nid = arena.alloc(TomlNode::Table {
                    state: TomlTableState::Header,
                    fields: Vec::new(),
                });
                arena.push_field(parent, leaf.clone(), nid);
                cur_table = nid;
            }
            cur_depth = segs.len();
            continue;
        }

        let ksegs = lx.read_dotted_path(cur_depth)?;
        lx.skip_ws();
        if lx.pos >= lx.bytes.len() || lx.bytes[lx.pos] != b'=' {
            return Err(Error::new(ErrorCode::InvalidSyntax, lx.pos));
        }
        lx.pos += 1;
        let val = lx.read_value(cur_depth + ksegs.len())?;
        lx.expect_end_of_statement()?;

        let mut parent = cur_table;
        for seg in &ksegs[..ksegs.len() - 1] {
            if let Some(cid) = arena.find_field(parent, seg) {
                match &arena.nodes[cid] {
                    TomlNode::Table {
                        state: TomlTableState::Dotted | TomlTableState::Implicit,
                        ..
                    } => parent = cid,
                    _ => return Err(Error::new(ErrorCode::DuplicateKey, stmt_off)),
                }
            } else {
                let nid = arena.alloc(TomlNode::Table {
                    state: TomlTableState::Dotted,
                    fields: Vec::new(),
                });
                arena.push_field(parent, seg.clone(), nid);
                parent = nid;
            }
        }
        let leaf_key = &ksegs[ksegs.len() - 1];
        if arena.find_field(parent, leaf_key).is_some() {
            return Err(Error::new(ErrorCode::DuplicateKey, stmt_off));
        }
        let vid = if let TomlScalar::InlineTable(entries) = val {
            let tid = arena.alloc(TomlNode::Table {
                state: TomlTableState::Inline,
                fields: Vec::with_capacity(entries.len()),
            });
            for (ik, iv) in entries {
                let cid = arena.alloc(TomlNode::Scalar(iv));
                arena.push_field(tid, ik, cid);
            }
            tid
        } else {
            arena.alloc(TomlNode::Scalar(val))
        };
        arena.push_field(parent, leaf_key.clone(), vid);
    }

    arena.emit_node(0, sink)
}
