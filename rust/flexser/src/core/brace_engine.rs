// SPDX-License-Identifier: MIT

//! Shared iterative explicit-stack delimited-tree engine (`BraceSpec`) powering strict RFC 8259
//! `JSON`, `NDJSON`, ECMA-51 `JSON5`, and `Hjson` over zero-DOM validation and the 16-byte
//! zero-copy [`Document`] tape.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{DocCursor, ValueCursor, WalkEvent, WalkOrder};
use crate::core::prim::num::{format_i64, format_u64};
use crate::core::prim::scan::{ByteSet, Lut16, find_in_set, skip_in_set};
use crate::core::prim::utf8::{check_utf8_at, decode_hex2_at, decode_utf16_pair_at, strip_bom};

const NL_LUT: Lut16 = Lut16::from_set(ByteSet::byte(b'\n'));
const ASCII_WS4_LUT: Lut16 = Lut16::from_set(ByteSet::from_bytes(b" \t\r\n"));
const DQUOTE_STOP_LUT: Lut16 =
    Lut16::from_set(ByteSet::range(0x00, 0x1F).union(ByteSet::two(b'"', b'\\')));
const SQUOTE_STOP_LUT: Lut16 =
    Lut16::from_set(ByteSet::range(0x00, 0x1F).union(ByteSet::two(b'\'', b'\\')));

#[inline(always)]
fn find_quoted_stop(bytes: &[u8], quote_byte: u8) -> usize {
    if quote_byte == b'\'' {
        find_in_set(bytes, &SQUOTE_STOP_LUT)
    } else {
        find_in_set(bytes, &DQUOTE_STOP_LUT)
    }
}
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode};

/// Configurable structural limits for brace-delimited text parsers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BraceParseOptions {
    /// Maximum nested container depth (`Object` / `Array`).
    pub max_depth: usize,
}

impl Default for BraceParseOptions {
    #[inline]
    fn default() -> Self {
        Self { max_depth: 512 }
    }
}

/// Object member key lexical grammar for a [`BraceSpec`] dialect.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BraceKeyMode {
    /// Double-quoted RFC 8259 string keys only (`"key"`).
    DoubleQuotedOnly,
    /// Double/single-quoted strings or ECMAScript identifier names (`key`, `$k`, `\u0061`).
    EcmaIdentOrQuoted,
    /// Double/single-quoted strings or Hjson quoteless keys (`my key`).
    HjsonQuoteless,
}

/// Declarative dialect specification parameterizing the shared brace engine.
#[derive(Clone, Copy, Debug)]
pub struct BraceSpec {
    /// Target [`Format`] recorded on parsed [`Document`]s.
    pub format: Format,
    /// Strip optional leading UTF-8 BOM (`0xEF 0xBB 0xBF`).
    pub strip_utf8_bom: bool,
    /// Allow `// ...` single-line comments.
    pub slash_line_comment: bool,
    /// Allow `/* ... */` block comments.
    pub slash_block_comment: bool,
    /// Allow `# ...` single-line comments.
    pub hash_comment: bool,
    /// Allow `\x0B` and `\x0C` ASCII vertical-tab / form-feed whitespace.
    pub vtab_ff_ws: bool,
    /// Allow ECMA-262 Unicode whitespace and line terminators (`U+00A0`, `U+2028`, `U+2029`, ...).
    pub unicode_ws: bool,
    /// Allow single-quoted `'...'` string literals.
    pub allow_single_quote: bool,
    /// Enable ECMA-51 JSON5 string escapes (`\'`, `\xXX`, `\v`, `\0`, line continuations).
    pub json5_escapes: bool,
    /// Allow raw unescaped `\t` (`0x09`) inside quoted string literals.
    pub allow_raw_tab: bool,
    /// Allow leading `+` sign on numbers.
    pub allow_plus_num: bool,
    /// Allow `0x`/`0X` hexadecimal integer literals.
    pub allow_hex_num: bool,
    /// Allow leading decimal point numbers (`.5`).
    pub allow_leading_dot_num: bool,
    /// Allow trailing decimal point numbers (`5.`).
    pub allow_trailing_dot_num: bool,
    /// Allow `Infinity`, `-Infinity`, `+Infinity`, and `NaN` numeric literals.
    pub allow_inf_nan_num: bool,
    /// Allow trailing comma before `}` or `]`.
    pub allow_trailing_comma: bool,
    /// Object member key lexical mode.
    pub key_mode: BraceKeyMode,
    /// Allow newline as element/member separator without `,`.
    pub allow_newline_sep: bool,
    /// Allow top-level Hjson object members without surrounding `{ ... }`.
    pub allow_braceless_root: bool,
    /// Allow Hjson `'''...'''` dedented multiline strings.
    pub allow_triple_single_multiline: bool,
    /// Allow Hjson quoteless string values running to end of line.
    pub allow_quoteless_strings: bool,
}

impl BraceSpec {
    #[inline(always)]
    const fn is_strict_json(self) -> bool {
        !self.slash_line_comment
            && !self.slash_block_comment
            && !self.hash_comment
            && !self.vtab_ff_ws
            && !self.unicode_ws
            && !self.allow_single_quote
            && !self.json5_escapes
            && !self.allow_raw_tab
            && !self.allow_trailing_comma
            && matches!(self.key_mode, BraceKeyMode::DoubleQuotedOnly)
            && !self.allow_newline_sep
            && !self.allow_braceless_root
            && !self.allow_triple_single_multiline
            && !self.allow_quoteless_strings
    }
}

/// Strict RFC 8259 JSON specification.
pub const JSON_SPEC: BraceSpec = BraceSpec {
    format: Format::Json,
    strip_utf8_bom: false,
    slash_line_comment: false,
    slash_block_comment: false,
    hash_comment: false,
    vtab_ff_ws: false,
    unicode_ws: false,
    allow_single_quote: false,
    json5_escapes: false,
    allow_raw_tab: false,
    allow_plus_num: false,
    allow_hex_num: false,
    allow_leading_dot_num: false,
    allow_trailing_dot_num: false,
    allow_inf_nan_num: false,
    allow_trailing_comma: false,
    key_mode: BraceKeyMode::DoubleQuotedOnly,
    allow_newline_sep: false,
    allow_braceless_root: false,
    allow_triple_single_multiline: false,
    allow_quoteless_strings: false,
};

/// Declarative ECMA-51 JSON5 specification synchronized with C++ `json5::Json5Spec`.
pub const JSON5_SPEC: BraceSpec = BraceSpec {
    format: Format::Json5,
    strip_utf8_bom: true,
    slash_line_comment: true,
    slash_block_comment: true,
    hash_comment: false,
    vtab_ff_ws: true,
    unicode_ws: true,
    allow_single_quote: true,
    json5_escapes: true,
    allow_raw_tab: false,
    allow_plus_num: true,
    allow_hex_num: true,
    allow_leading_dot_num: true,
    allow_trailing_dot_num: true,
    allow_inf_nan_num: true,
    allow_trailing_comma: true,
    key_mode: BraceKeyMode::EcmaIdentOrQuoted,
    allow_newline_sep: false,
    allow_braceless_root: false,
    allow_triple_single_multiline: false,
    allow_quoteless_strings: false,
};

/// Declarative Hjson specification synchronized with C++ `hjson::HjsonSpec`.
pub const HJSON_SPEC: BraceSpec = BraceSpec {
    format: Format::Hjson,
    strip_utf8_bom: true,
    slash_line_comment: true,
    slash_block_comment: true,
    hash_comment: true,
    vtab_ff_ws: false,
    unicode_ws: false,
    allow_single_quote: true,
    json5_escapes: false,
    allow_raw_tab: true,
    allow_plus_num: false,
    allow_hex_num: false,
    allow_leading_dot_num: false,
    allow_trailing_dot_num: false,
    allow_inf_nan_num: false,
    allow_trailing_comma: true,
    key_mode: BraceKeyMode::HjsonQuoteless,
    allow_newline_sep: true,
    allow_braceless_root: true,
    allow_triple_single_multiline: true,
    allow_quoteless_strings: true,
};

trait BraceSink {
    fn needs_unescape_buf(&self) -> bool;
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>>;
    fn open_container(&mut self, kind: NodeKind, parent: u32, key: RawSpan) -> u32;
    fn close_container(&mut self, idx: u32);
    fn emit_leaf(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
    );
}

struct ValidateBraceSink;

impl BraceSink for ValidateBraceSink {
    #[inline(always)]
    fn needs_unescape_buf(&self) -> bool {
        false
    }

    #[inline(always)]
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>> {
        None
    }

    #[inline(always)]
    fn open_container(&mut self, _kind: NodeKind, _parent: u32, _key: RawSpan) -> u32 {
        0
    }

    #[inline(always)]
    fn close_container(&mut self, _idx: u32) {}

    #[inline(always)]
    fn emit_leaf(
        &mut self,
        _kind: NodeKind,
        _parent: u32,
        _key: RawSpan,
        _val: RawSpan,
        _bool_val: bool,
    ) {
    }
}

struct TapeBraceSink<'doc, 'a> {
    doc: &'doc mut Document<'a>,
}

impl BraceSink for TapeBraceSink<'_, '_> {
    #[inline(always)]
    fn needs_unescape_buf(&self) -> bool {
        true
    }

    #[inline(always)]
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>> {
        Some(self.doc.arena_mut())
    }

    #[inline(always)]
    fn open_container(&mut self, kind: NodeKind, parent: u32, key: RawSpan) -> u32 {
        self.doc.push_container(kind, parent, key, false, 0, false)
    }

    #[inline(always)]
    fn close_container(&mut self, idx: u32) {
        self.doc.close_container(idx);
    }

    #[inline(always)]
    fn emit_leaf(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
    ) {
        self.doc.push_leaf(kind, parent, key, val, bool_val);
    }
}

#[derive(Clone, Copy)]
enum StackFrame {
    Object { node_idx: u32, braceless: bool },
    Array { node_idx: u32 },
}

/// Returns `(byte_len, is_line_terminator)` if `bytes` begins with ECMA-262 Unicode whitespace.
#[inline]
fn unicode_ws_len(bytes: &[u8]) -> (usize, bool) {
    if bytes.len() >= 2 && bytes[0] == 0xC2 && bytes[1] == 0xA0 {
        return (2, false);
    }
    if bytes.len() >= 3 {
        match (bytes[0], bytes[1], bytes[2]) {
            (0xE1, 0x9A, 0x80)
            | (0xE2, 0x80, 0x80..=0x8A)
            | (0xE2, 0x80, 0xAF)
            | (0xE2, 0x81, 0x9F)
            | (0xE3, 0x80, 0x80)
            | (0xEF, 0xBB, 0xBF) => return (3, false),
            (0xE2, 0x80, 0xA8 | 0xA9) => return (3, true),
            _ => {}
        }
    }
    (0, false)
}

#[inline]
fn skip_trivia(
    src: &[u8],
    mut pos: usize,
    base_off: usize,
    spec: BraceSpec,
) -> Result<(usize, bool)> {
    if spec.is_strict_json() {
        return Ok(((pos + skip_in_set(&src[pos..], &ASCII_WS4_LUT)), false));
    }
    let mut saw_nl = false;
    while pos < src.len() {
        let b = src[pos];
        match b {
            b' ' | b'\t' => pos += 1,
            b'\n' | b'\r' => {
                saw_nl = true;
                pos += 1;
            }
            0x0B | 0x0C if spec.vtab_ff_ws => pos += 1,
            b'#' if spec.hash_comment => {
                let start = pos;
                let rel = find_in_set(&src[pos..], &NL_LUT);
                let _ = check_utf8_at(&src[start..start + rel], base_off + start)?;
                pos += rel;
            }
            b'/' if pos + 1 < src.len() && src[pos + 1] == b'/' && spec.slash_line_comment => {
                let start = pos;
                pos += 2;
                let comment_start = pos;
                while pos < src.len() {
                    if matches!(src[pos], b'\n' | b'\r') {
                        break;
                    }
                    if spec.unicode_ws
                        && pos + 3 <= src.len()
                        && src[pos] == 0xE2
                        && src[pos + 1] == 0x80
                        && matches!(src[pos + 2], 0xA8 | 0xA9)
                    {
                        break;
                    }
                    pos += 1;
                }
                let _ = check_utf8_at(&src[comment_start..pos], base_off + comment_start)?;
                let _ = start;
            }
            b'/' if pos + 1 < src.len() && src[pos + 1] == b'*' && spec.slash_block_comment => {
                let open_pos = pos;
                pos += 2;
                let body_start = pos;
                let mut closed = false;
                while pos + 1 < src.len() {
                    if src[pos] == b'*' && src[pos + 1] == b'/' {
                        let _ = check_utf8_at(&src[body_start..pos], base_off + body_start)?;
                        pos += 2;
                        closed = true;
                        break;
                    }
                    if matches!(src[pos], b'\n' | b'\r')
                        || (spec.unicode_ws
                            && pos + 3 <= src.len()
                            && src[pos] == 0xE2
                            && src[pos + 1] == 0x80
                            && matches!(src[pos + 2], 0xA8 | 0xA9))
                    {
                        saw_nl = true;
                    }
                    pos += 1;
                }
                if !closed {
                    let _ = check_utf8_at(&src[body_start..], base_off + body_start)?;
                    return Err(Error::new(
                        ErrorCode::UnclosedComment,
                        base_off + open_pos,
                        "unclosed '/*' block comment",
                    ));
                }
            }
            0x80..=0xFF if spec.unicode_ws => {
                let (ulen, is_lt) = unicode_ws_len(&src[pos..]);
                if ulen > 0 {
                    if is_lt {
                        saw_nl = true;
                    }
                    pos += ulen;
                } else {
                    break;
                }
            }
            _ => break,
        }
    }
    Ok((pos, saw_nl))
}

/// ECMA-51 JSON5 Section 5 permits raw ASCII control characters other than LF (`0x0A`) and
/// CR (`0x0D`) inside string literals, while Hjson permits raw horizontal tabs (`0x09`).
#[inline]
fn is_allowed_raw_ctrl(b: u8, spec: BraceSpec) -> bool {
    (b == b'\t' && spec.allow_raw_tab)
        || (spec.json5_escapes && b < 0x20 && b != b'\n' && b != b'\r')
}

fn scan_quoted_string<S: BraceSink>(
    src: &[u8],
    quote_pos: usize,
    base_off: usize,
    spec: BraceSpec,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    let quote_byte = src[quote_pos];
    let start = quote_pos + 1;
    let mut scan_from = start;
    let hit = loop {
        let rel = find_quoted_stop(&src[scan_from..], quote_byte);
        let h = scan_from + rel;
        if h >= src.len() {
            let _ = check_utf8_at(&src[start..], base_off + start)?;
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + quote_pos,
                "unclosed string literal",
            ));
        }
        let b = src[h];
        if b < 0x20 && is_allowed_raw_ctrl(b, spec) {
            scan_from = h + 1;
            continue;
        }
        break h;
    };

    let b = src[hit];
    if b == quote_byte {
        let _ = check_utf8_at(&src[start..hit], base_off + start)?;
        return Ok((
            RawSpan {
                off: (base_off + start) as u32,
                len: (hit - start) as u32,
                in_arena: false,
            },
            hit + 1,
        ));
    }
    if b < 0x20 {
        let _ = check_utf8_at(&src[start..hit], base_off + start)?;
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + hit,
            "unescaped control character in string literal",
        ));
    }

    let _ = check_utf8_at(&src[start..hit], base_off + start)?;
    let arena_start = if sink.needs_unescape_buf() {
        let arena = sink.unescape_scratch().expect("arena available");
        let off = arena.len() as u32;
        arena.extend_from_slice(&src[start..hit]);
        off
    } else {
        0
    };

    let mut cur = hit;
    loop {
        if cur >= src.len() {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + quote_pos,
                "unclosed string literal",
            ));
        }
        let esc_pos = cur;
        cur += 1;
        if cur >= src.len() {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + esc_pos,
                "unterminated escape at end of string literal",
            ));
        }
        let esc = src[cur];
        cur += 1;
        let mut utf8_buf = [0u8; 4];
        let mut single_buf = [0u8; 1];
        let decoded: &[u8] = match esc {
            b'"' => b"\"",
            b'\'' if spec.allow_single_quote => b"'",
            b'\\' => b"\\",
            b'/' => b"/",
            b'b' => b"\x08",
            b'f' => b"\x0C",
            b'n' => b"\n",
            b'r' => b"\r",
            b't' => b"\t",
            b'v' if spec.json5_escapes => b"\x0B",
            b'0' if spec.json5_escapes => {
                if cur < src.len() && src[cur].is_ascii_digit() {
                    return Err(Error::new(
                        ErrorCode::InvalidEscape,
                        base_off + esc_pos,
                        "octal escape sequences are forbidden in JSON5",
                    ));
                }
                b"\0"
            }
            b'1'..=b'9' if spec.json5_escapes => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    base_off + esc_pos,
                    "numeric escape sequences \\1..\\9 are forbidden in JSON5",
                ));
            }
            b'x' if spec.json5_escapes => {
                let byte_val = decode_hex2_at(&src[cur..], base_off + cur)?;
                cur += 2;
                let ch = char::from(byte_val);
                ch.encode_utf8(&mut utf8_buf).as_bytes()
            }
            b'\n' if spec.json5_escapes => b"",
            b'\r' if spec.json5_escapes => {
                if cur < src.len() && src[cur] == b'\n' {
                    cur += 1;
                }
                b""
            }
            0xE2 if spec.json5_escapes
                && cur + 1 < src.len()
                && src[cur] == 0x80
                && matches!(src[cur + 1], 0xA8 | 0xA9) =>
            {
                cur += 2;
                b""
            }
            b'u' => {
                let (encoded, consumed) = decode_utf16_pair_at(
                    &src[cur..],
                    base_off + cur,
                    base_off + esc_pos,
                    &mut utf8_buf,
                )?;
                cur += consumed;
                encoded
            }
            other if spec.json5_escapes => {
                if other < 0x80 {
                    single_buf[0] = other;
                    &single_buf
                } else {
                    let tail = check_utf8_at(&src[cur - 1..], base_off + cur - 1)?;
                    let first_ch = tail.chars().next().expect("non-empty UTF-8");
                    cur += first_ch.len_utf8() - 1;
                    first_ch.encode_utf8(&mut utf8_buf).as_bytes()
                }
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    base_off + esc_pos,
                    "unknown escape sequence in string literal",
                ));
            }
        };
        if !decoded.is_empty()
            && let Some(arena) = sink.unescape_scratch()
        {
            arena.extend_from_slice(decoded);
        }

        let seg_start = cur;
        let mut s_from = seg_start;
        let next_hit = loop {
            let rel = find_quoted_stop(&src[s_from..], quote_byte);
            let nh = s_from + rel;
            if nh >= src.len() {
                let _ = check_utf8_at(&src[seg_start..], base_off + seg_start)?;
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    base_off + quote_pos,
                    "unclosed string literal",
                ));
            }
            let nb = src[nh];
            if nb < 0x20 && is_allowed_raw_ctrl(nb, spec) {
                s_from = nh + 1;
                continue;
            }
            break nh;
        };
        let _ = check_utf8_at(&src[seg_start..next_hit], base_off + seg_start)?;
        let nb = src[next_hit];
        if nb < 0x20 {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + next_hit,
                "unescaped control character in string literal",
            ));
        }
        if let Some(arena) = sink.unescape_scratch() {
            arena.extend_from_slice(&src[seg_start..next_hit]);
        }
        if nb == quote_byte {
            let arena_len = sink
                .unescape_scratch()
                .map_or(0u32, |a| (a.len() as u32) - arena_start);
            return Ok((
                RawSpan {
                    off: arena_start,
                    len: arena_len,
                    in_arena: true,
                },
                next_hit + 1,
            ));
        }
        cur = next_hit;
    }
}

fn scan_triple_single_multiline<S: BraceSink>(
    src: &[u8],
    open_pos: usize,
    base_off: usize,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    let mut line_bol = open_pos;
    while line_bol > 0 && src[line_bol - 1] != b'\n' {
        line_bol -= 1;
    }
    let indent_col = open_pos - line_bol;
    let mut cur = open_pos + 3;

    let ws_start = cur;
    while cur < src.len() && matches!(src[cur], b' ' | b'\t') {
        cur += 1;
    }
    let mut at_line_start = false;
    if cur < src.len() && src[cur] == b'\r' {
        cur += 1;
        if cur < src.len() && src[cur] == b'\n' {
            cur += 1;
        }
        at_line_start = true;
    } else if cur < src.len() && src[cur] == b'\n' {
        cur += 1;
        at_line_start = true;
    } else {
        cur = ws_start;
    }

    let content_start = cur;
    let Some(close_rel) = src[content_start..].windows(3).position(|w| w == b"'''") else {
        let _ = check_utf8_at(&src[content_start..], base_off + content_start)?;
        return Err(Error::new(
            ErrorCode::UnclosedQuote,
            base_off + open_pos,
            "unterminated ''' multiline Hjson string",
        ));
    };
    let close_pos = content_start + close_rel;
    let body = &src[content_start..close_pos];
    let _ = check_utf8_at(body, base_off + content_start)?;

    if !at_line_start && !body.contains(&b'\n') && !body.contains(&b'\r') {
        return Ok((
            RawSpan {
                off: (base_off + content_start) as u32,
                len: body.len() as u32,
                in_arena: false,
            },
            close_pos + 3,
        ));
    }

    if !sink.needs_unescape_buf() {
        return Ok((RawSpan::default(), close_pos + 3));
    }

    let arena = sink.unescape_scratch().expect("arena available");
    let arena_start = arena.len();
    let mut p = content_start;
    while p < close_pos {
        if at_line_start {
            let mut col = 0usize;
            while col < indent_col && p < close_pos && matches!(src[p], b' ' | b'\t') {
                p += 1;
                col += 1;
            }
            at_line_start = false;
            continue;
        }
        let b = src[p];
        p += 1;
        if b == b'\r' {
            if p < close_pos && src[p] == b'\n' {
                p += 1;
            }
            arena.push(b'\n');
            at_line_start = true;
        } else if b == b'\n' {
            arena.push(b'\n');
            at_line_start = true;
        } else {
            arena.push(b);
        }
    }

    let mut trim_end = arena.len();
    while trim_end > arena_start && matches!(arena[trim_end - 1], b' ' | b'\t') {
        trim_end -= 1;
    }
    if trim_end == arena_start || arena[trim_end - 1] == b'\n' {
        if trim_end > arena_start && arena[trim_end - 1] == b'\n' {
            trim_end -= 1;
        }
        arena.truncate(trim_end);
    }

    let arena_len = (arena.len() - arena_start) as u32;
    Ok((
        RawSpan {
            off: arena_start as u32,
            len: arena_len,
            in_arena: true,
        },
        close_pos + 3,
    ))
}

#[inline]
const fn is_ascii_ecma_start(b: u8) -> bool {
    b.is_ascii_alphabetic() || b == b'_' || b == b'$'
}

#[inline]
const fn is_ascii_ecma_cont(b: u8) -> bool {
    is_ascii_ecma_start(b) || b.is_ascii_digit()
}

fn scan_ecma_ident_key<S: BraceSink>(
    src: &[u8],
    start: usize,
    base_off: usize,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    let mut pos = start;
    let b0 = src[pos];
    if b0 != b'\\' && !is_ascii_ecma_start(b0) && (b0 < 0x80 || unicode_ws_len(&src[pos..]).0 != 0)
    {
        if b0 >= 0x80 {
            let _ = check_utf8_at(&src[pos..(pos + 4).min(src.len())], base_off + pos)?;
        }
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + pos,
            "invalid unquoted JSON5 identifier key start",
        ));
    }

    let mut has_escape = false;
    let mut scratch = Vec::new();
    let mut utf8_buf = [0u8; 4];

    while pos < src.len() {
        let b = src[pos];
        if is_ascii_ecma_cont(b) {
            if has_escape {
                scratch.push(b);
            }
            pos += 1;
            continue;
        }
        if b >= 0x80 && unicode_ws_len(&src[pos..]).0 == 0 {
            let tail = check_utf8_at(&src[pos..], base_off + pos)?;
            let ch = tail.chars().next().expect("non-empty UTF-8");
            if !ch.is_alphanumeric()
                && ch != '_'
                && ch != '$'
                && ch != '\u{200C}'
                && ch != '\u{200D}'
            {
                break;
            }
            if has_escape {
                scratch.extend_from_slice(ch.encode_utf8(&mut utf8_buf).as_bytes());
            }
            pos += ch.len_utf8();
            continue;
        }
        if b != b'\\' {
            break;
        }
        if !has_escape {
            let _ = check_utf8_at(&src[start..pos], base_off + start)?;
            scratch.extend_from_slice(&src[start..pos]);
            has_escape = true;
        }
        let esc_pos = pos;
        if pos + 2 > src.len() || src[pos + 1] != b'u' {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                base_off + esc_pos,
                "expected \\uXXXX escape in JSON5 identifier key",
            ));
        }
        pos += 2;
        let (encoded, consumed) = decode_utf16_pair_at(
            &src[pos..],
            base_off + pos,
            base_off + esc_pos,
            &mut utf8_buf,
        )?;
        pos += consumed;
        let decoded_str = std::str::from_utf8(encoded).unwrap_or("");
        let Some(ch) = decoded_str.chars().next() else {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                base_off + esc_pos,
                "empty decoded char in JSON5 identifier key",
            ));
        };
        let valid_ch = if scratch.is_empty() {
            ch.is_alphabetic() || ch == '_' || ch == '$'
        } else {
            ch.is_alphanumeric() || ch == '_' || ch == '$' || ch == '\u{200C}' || ch == '\u{200D}'
        };
        if !valid_ch {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + esc_pos,
                "escaped codepoint is not a valid JSON5 identifier character",
            ));
        }
        scratch.extend_from_slice(encoded);
    }

    if !has_escape {
        if pos == start {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + start,
                "empty JSON5 identifier key",
            ));
        }
        let _ = check_utf8_at(&src[start..pos], base_off + start)?;
        return Ok((
            RawSpan {
                off: (base_off + start) as u32,
                len: (pos - start) as u32,
                in_arena: false,
            },
            pos,
        ));
    }

    if scratch.is_empty() {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + start,
            "empty JSON5 identifier key",
        ));
    }
    let span = if let Some(arena) = sink.unescape_scratch() {
        let off = arena.len() as u32;
        arena.extend_from_slice(&scratch);
        RawSpan {
            off,
            len: scratch.len() as u32,
            in_arena: true,
        }
    } else {
        RawSpan::default()
    };
    Ok((span, pos))
}

fn scan_hjson_quoteless_key(src: &[u8], start: usize, base_off: usize) -> Result<(RawSpan, usize)> {
    let mut pos = start;
    while pos < src.len() {
        let b = src[pos];
        if b == b':' {
            break;
        }
        if (b < 0x20 && b != b'\t') || matches!(b, b',' | b'[' | b']' | b'{' | b'}' | b'\n' | b'\r')
        {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + pos,
                "invalid character in Hjson quoteless key",
            ));
        }
        pos += 1;
    }
    if pos >= src.len() || src[pos] != b':' {
        let _ = check_utf8_at(&src[start..pos], base_off + start)?;
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + start,
            "expected ':' after Hjson key",
        ));
    }
    let mut len = pos - start;
    while len > 0 && matches!(src[start + len - 1], b' ' | b'\t') {
        len -= 1;
    }
    if len == 0 {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + start,
            "empty Hjson quoteless key",
        ));
    }
    if let Some(tab_rel) = src[start..start + len].iter().position(|&c| c == b'\t') {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + start + tab_rel,
            "invalid tab character inside Hjson quoteless key",
        ));
    }
    let _ = check_utf8_at(&src[start..start + len], base_off + start)?;
    Ok((
        RawSpan {
            off: (base_off + start) as u32,
            len: len as u32,
            in_arena: false,
        },
        pos,
    ))
}

#[inline]
fn is_num_stop_at(src: &[u8], pos: usize, spec: BraceSpec) -> bool {
    if pos >= src.len() {
        return true;
    }
    let b = src[pos];
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | b',' | b'}' | b']')
        || (spec.vtab_ff_ws && matches!(b, 0x0B | 0x0C))
        || (b == b'#' && spec.hash_comment)
        || (b == 0x2F
            && pos + 1 < src.len()
            && ((src[pos + 1] == 0x2F && spec.slash_line_comment)
                || (src[pos + 1] == 0x2A && spec.slash_block_comment)))
        || (spec.unicode_ws && b >= 0x80 && unicode_ws_len(&src[pos..]).0 > 0)
}

fn scan_brace_number(
    src: &[u8],
    start: usize,
    base_off: usize,
    spec: BraceSpec,
) -> Result<(NodeKind, RawSpan, usize)> {
    let mut pos = start;
    if src[pos] == b'-' || (spec.allow_plus_num && src[pos] == b'+') {
        pos += 1;
        if pos >= src.len() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + start,
                "incomplete sign in number",
            ));
        }
    }

    if spec.allow_inf_nan_num {
        if src[pos..].starts_with(b"Infinity") && is_num_stop_at(src, pos + 8, spec) {
            pos += 8;
            return Ok((
                NodeKind::Float,
                RawSpan {
                    off: (base_off + start) as u32,
                    len: (pos - start) as u32,
                    in_arena: false,
                },
                pos,
            ));
        }
        if src[pos..].starts_with(b"NaN") && is_num_stop_at(src, pos + 3, spec) {
            pos += 3;
            return Ok((
                NodeKind::Float,
                RawSpan {
                    off: (base_off + start) as u32,
                    len: (pos - start) as u32,
                    in_arena: false,
                },
                pos,
            ));
        }
    }

    if spec.allow_hex_num
        && pos + 2 <= src.len()
        && src[pos] == b'0'
        && (src[pos + 1] == b'x' || src[pos + 1] == b'X')
    {
        pos += 2;
        let hex_start = pos;
        while pos < src.len() && src[pos].is_ascii_hexdigit() {
            pos += 1;
        }
        if pos == hex_start || !is_num_stop_at(src, pos, spec) {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + start,
                "malformed hexadecimal integer literal",
            ));
        }
        return Ok((
            NodeKind::Int,
            RawSpan {
                off: (base_off + start) as u32,
                len: (pos - start) as u32,
                in_arena: false,
            },
            pos,
        ));
    }

    let mut is_float = false;
    let mut had_int_digits = false;

    if spec.allow_leading_dot_num && src[pos] == b'.' {
        is_float = true;
    } else {
        match src[pos] {
            b'0' => {
                had_int_digits = true;
                pos += 1;
                if pos < src.len() && src[pos].is_ascii_digit() {
                    return Err(Error::new(
                        ErrorCode::InvalidNumber,
                        base_off + start,
                        "leading zero not permitted in number",
                    ));
                }
            }
            b'1'..=b'9' => {
                had_int_digits = true;
                pos += 1;
                while pos < src.len() && src[pos].is_ascii_digit() {
                    pos += 1;
                }
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidNumber,
                    base_off + pos,
                    "expected digit in number",
                ));
            }
        }
    }

    if pos < src.len() && src[pos] == b'.' {
        is_float = true;
        pos += 1;
        let frac_start = pos;
        while pos < src.len() && src[pos].is_ascii_digit() {
            pos += 1;
        }
        if pos == frac_start && (!spec.allow_trailing_dot_num || !had_int_digits) {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + pos,
                "expected fractional digit after '.' in number",
            ));
        }
    }

    if pos < src.len() && (src[pos] == b'e' || src[pos] == b'E') {
        is_float = true;
        pos += 1;
        if pos < src.len() && (src[pos] == b'+' || src[pos] == b'-') {
            pos += 1;
        }
        if pos >= src.len() || !src[pos].is_ascii_digit() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + pos,
                "expected exponent digit in number",
            ));
        }
        pos += 1;
        while pos < src.len() && src[pos].is_ascii_digit() {
            pos += 1;
        }
    }

    if !spec.is_strict_json() && !is_num_stop_at(src, pos, spec) {
        return Err(Error::new(
            ErrorCode::InvalidNumber,
            base_off + pos,
            "unexpected trailing character in number",
        ));
    }

    let kind = if is_float {
        NodeKind::Float
    } else {
        NodeKind::Int
    };
    Ok((
        kind,
        RawSpan {
            off: (base_off + start) as u32,
            len: (pos - start) as u32,
            in_arena: false,
        },
        pos,
    ))
}

#[inline]
fn followed_by_hjson_scalar_end(src: &[u8], mut p: usize) -> bool {
    while p < src.len() && matches!(src[p], b' ' | b'\t') {
        p += 1;
    }
    if p >= src.len() {
        return true;
    }
    let b = src[p];
    matches!(b, b',' | b']' | b'}' | b'\n' | b'\r' | b'#')
        || (b == b'/' && p + 1 < src.len() && matches!(src[p + 1], b'/' | b'*'))
}

fn scan_hjson_bare_scalar(
    src: &[u8],
    start: usize,
    base_off: usize,
) -> Result<(NodeKind, RawSpan, bool, usize)> {
    let b0 = src[start];
    if matches!(b0, b',' | b':' | b']' | b'}') {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + start,
            "unexpected punctuation in Hjson value",
        ));
    }
    if src[start..].starts_with(b"null") && followed_by_hjson_scalar_end(src, start + 4) {
        return Ok((
            NodeKind::Null,
            RawSpan {
                off: (base_off + start) as u32,
                len: 4,
                in_arena: false,
            },
            false,
            start + 4,
        ));
    }
    if src[start..].starts_with(b"true") && followed_by_hjson_scalar_end(src, start + 4) {
        return Ok((NodeKind::Bool, RawSpan::default(), true, start + 4));
    }
    if src[start..].starts_with(b"false") && followed_by_hjson_scalar_end(src, start + 5) {
        return Ok((NodeKind::Bool, RawSpan::default(), false, start + 5));
    }
    if (b0 == b'-' || b0.is_ascii_digit())
        && let Ok((nkind, nspan, nend)) = scan_brace_number(src, start, base_off, JSON_SPEC)
        && followed_by_hjson_scalar_end(src, nend)
    {
        return Ok((nkind, nspan, false, nend));
    }

    let mut pos = start;
    while pos < src.len() && !matches!(src[pos], b'\n' | b'\r') {
        pos += 1;
    }
    let mut slen = pos - start;
    while slen > 0 && matches!(src[start + slen - 1], b' ' | b'\t') {
        slen -= 1;
    }
    let _ = check_utf8_at(&src[start..start + slen], base_off + start)?;
    Ok((
        NodeKind::String,
        RawSpan {
            off: (base_off + start) as u32,
            len: slen as u32,
            in_arena: false,
        },
        false,
        pos,
    ))
}

fn parse_object_key<S: BraceSink>(
    src: &[u8],
    pos: usize,
    base_off: usize,
    spec: BraceSpec,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    if pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + pos,
            "unexpected EOF expecting object key",
        ));
    }
    let b = src[pos];
    let (key_span, after_key) = if b == b'"' || (spec.allow_single_quote && b == b'\'') {
        if spec.allow_triple_single_multiline && src[pos..].starts_with(b"'''") {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + pos,
                "multiline ''' string is not permitted as an object key",
            ));
        }
        scan_quoted_string(src, pos, base_off, spec, sink)?
    } else {
        match spec.key_mode {
            BraceKeyMode::DoubleQuotedOnly => {
                if b >= 0x80 {
                    let _ = check_utf8_at(&src[pos..(pos + 4).min(src.len())], base_off + pos)?;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    base_off + pos,
                    "expected double-quoted JSON object key",
                ));
            }
            BraceKeyMode::EcmaIdentOrQuoted => scan_ecma_ident_key(src, pos, base_off, sink)?,
            BraceKeyMode::HjsonQuoteless => scan_hjson_quoteless_key(src, pos, base_off)?,
        }
    };

    let (colon_pos, _) = skip_trivia(src, after_key, base_off, spec)?;
    if colon_pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + colon_pos,
            "unexpected EOF expecting ':' after object key",
        ));
    }
    if src[colon_pos] != b':' {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + colon_pos,
            "expected ':' after object key",
        ));
    }
    let (val_pos, _) = skip_trivia(src, colon_pos + 1, base_off, spec)?;
    Ok((key_span, val_pos))
}

fn looks_like_braceless_root(
    src: &[u8],
    pos: usize,
    base_off: usize,
    spec: BraceSpec,
) -> Result<bool> {
    if pos >= src.len() {
        return Ok(false);
    }
    let b = src[pos];
    if b == b'{'
        || b == b'['
        || (spec.allow_triple_single_multiline && src[pos..].starts_with(b"'''"))
    {
        return Ok(false);
    }
    let after_key = if b == b'"' || (spec.allow_single_quote && b == b'\'') {
        let mut probe_sink = ValidateBraceSink;
        match scan_quoted_string(src, pos, base_off, spec, &mut probe_sink) {
            Ok((_, next)) => next,
            Err(_) => return Ok(false),
        }
    } else {
        match scan_hjson_quoteless_key(src, pos, base_off) {
            Ok((_, next)) => next,
            Err(_) => return Ok(false),
        }
    };
    let (colon_pos, _) = skip_trivia(src, after_key, base_off, spec)?;
    Ok(colon_pos < src.len() && src[colon_pos] == b':')
}

fn parse_brace_unit<S: BraceSink>(
    src: &[u8],
    origin: (usize, u32),
    spec: BraceSpec,
    opts: BraceParseOptions,
    sink: &mut S,
    stack: &mut Vec<StackFrame>,
) -> Result<()> {
    let (base_off, initial_parent) = origin;
    stack.clear();
    let (mut pos, _) = skip_trivia(src, 0, base_off, spec)?;
    if pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + pos,
            "empty input",
        ));
    }

    let mut current_parent = initial_parent;
    let mut pending_key = RawSpan::default();

    if spec.allow_braceless_root && looks_like_braceless_root(src, pos, base_off, spec)? {
        let obj_idx = sink.open_container(NodeKind::Object, current_parent, RawSpan::default());
        stack.push(StackFrame::Object {
            node_idx: obj_idx,
            braceless: true,
        });
        let (kspan, next_pos) = parse_object_key(src, pos, base_off, spec, sink)?;
        pending_key = kspan;
        current_parent = obj_idx;
        pos = next_pos;
    }

    'parse_value: loop {
        if pos >= src.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                base_off + pos,
                "unexpected EOF expecting value",
            ));
        }
        let b = src[pos];
        match b {
            b'{' => {
                if stack.len() >= opts.max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        base_off + pos,
                        "object nesting exceeds max_depth",
                    ));
                }
                let obj_idx = sink.open_container(NodeKind::Object, current_parent, pending_key);
                let (p_after, _) = skip_trivia(src, pos + 1, base_off, spec)?;
                pos = p_after;
                if pos >= src.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        base_off + pos,
                        "unclosed '{' object",
                    ));
                }
                if src[pos] == b'}' {
                    pos += 1;
                    sink.close_container(obj_idx);
                } else {
                    stack.push(StackFrame::Object {
                        node_idx: obj_idx,
                        braceless: false,
                    });
                    let (kspan, next_pos) = parse_object_key(src, pos, base_off, spec, sink)?;
                    pending_key = kspan;
                    current_parent = obj_idx;
                    pos = next_pos;
                    continue 'parse_value;
                }
            }
            b'[' => {
                if stack.len() >= opts.max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        base_off + pos,
                        "array nesting exceeds max_depth",
                    ));
                }
                let arr_idx = sink.open_container(NodeKind::Array, current_parent, pending_key);
                let (p_after, _) = skip_trivia(src, pos + 1, base_off, spec)?;
                pos = p_after;
                if pos >= src.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        base_off + pos,
                        "unclosed '[' array",
                    ));
                }
                if src[pos] == b']' {
                    pos += 1;
                    sink.close_container(arr_idx);
                } else {
                    stack.push(StackFrame::Array { node_idx: arr_idx });
                    pending_key = RawSpan::default();
                    current_parent = arr_idx;
                    continue 'parse_value;
                }
            }
            b'\'' if spec.allow_triple_single_multiline && src[pos..].starts_with(b"'''") => {
                let (vspan, next_pos) = scan_triple_single_multiline(src, pos, base_off, sink)?;
                sink.emit_leaf(NodeKind::String, current_parent, pending_key, vspan, false);
                pos = next_pos;
            }
            b'"' => {
                let (vspan, next_pos) = scan_quoted_string(src, pos, base_off, spec, sink)?;
                sink.emit_leaf(NodeKind::String, current_parent, pending_key, vspan, false);
                pos = next_pos;
            }
            b'\'' if spec.allow_single_quote => {
                let (vspan, next_pos) = scan_quoted_string(src, pos, base_off, spec, sink)?;
                sink.emit_leaf(NodeKind::String, current_parent, pending_key, vspan, false);
                pos = next_pos;
            }
            _ if spec.allow_quoteless_strings => {
                let (vkind, vspan, vbool, next_pos) = scan_hjson_bare_scalar(src, pos, base_off)?;
                sink.emit_leaf(vkind, current_parent, pending_key, vspan, vbool);
                pos = next_pos;
            }
            b't' => {
                if src.len() - pos < 4
                    || &src[pos..pos + 4] != b"true"
                    || !is_num_stop_at(src, pos + 4, spec)
                {
                    let code = if b"true".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'true' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Bool,
                    current_parent,
                    pending_key,
                    RawSpan::default(),
                    true,
                );
                pos += 4;
            }
            b'f' => {
                if src.len() - pos < 5
                    || &src[pos..pos + 5] != b"false"
                    || !is_num_stop_at(src, pos + 5, spec)
                {
                    let code = if b"false".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'false' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Bool,
                    current_parent,
                    pending_key,
                    RawSpan::default(),
                    false,
                );
                pos += 5;
            }
            b'n' => {
                if src.len() - pos < 4
                    || &src[pos..pos + 4] != b"null"
                    || !is_num_stop_at(src, pos + 4, spec)
                {
                    let code = if b"null".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'null' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Null,
                    current_parent,
                    pending_key,
                    RawSpan {
                        off: (base_off + pos) as u32,
                        len: 4,
                        in_arena: false,
                    },
                    false,
                );
                pos += 4;
            }
            b'-' | b'0'..=b'9' => {
                let (nkind, nspan, next_pos) = scan_brace_number(src, pos, base_off, spec)?;
                sink.emit_leaf(nkind, current_parent, pending_key, nspan, false);
                pos = next_pos;
            }
            b'+' if spec.allow_plus_num => {
                let (nkind, nspan, next_pos) = scan_brace_number(src, pos, base_off, spec)?;
                sink.emit_leaf(nkind, current_parent, pending_key, nspan, false);
                pos = next_pos;
            }
            b'.' if spec.allow_leading_dot_num => {
                let (nkind, nspan, next_pos) = scan_brace_number(src, pos, base_off, spec)?;
                sink.emit_leaf(nkind, current_parent, pending_key, nspan, false);
                pos = next_pos;
            }
            b'I' | b'N' if spec.allow_inf_nan_num => {
                let (nkind, nspan, next_pos) = scan_brace_number(src, pos, base_off, spec)?;
                sink.emit_leaf(nkind, current_parent, pending_key, nspan, false);
                pos = next_pos;
            }
            _ => {
                if b >= 0x80 {
                    let _ = check_utf8_at(&src[pos..(pos + 4).min(src.len())], base_off + pos)?;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    base_off + pos,
                    "unexpected byte in value",
                ));
            }
        }

        loop {
            let Some(&frame) = stack.last() else {
                let (end_pos, _) = skip_trivia(src, pos, base_off, spec)?;
                if end_pos != src.len() {
                    if src[end_pos] >= 0x80 {
                        let _ = check_utf8_at(
                            &src[end_pos..(end_pos + 4).min(src.len())],
                            base_off + end_pos,
                        )?;
                    }
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        base_off + end_pos,
                        "trailing data after top-level value",
                    ));
                }
                return Ok(());
            };

            let (next_p, saw_nl) = skip_trivia(src, pos, base_off, spec)?;
            pos = next_p;

            match frame {
                StackFrame::Object {
                    node_idx,
                    braceless,
                } => {
                    if braceless && pos >= src.len() {
                        stack.pop();
                        sink.close_container(node_idx);
                        return Ok(());
                    }
                    if pos >= src.len() {
                        return Err(Error::new(
                            ErrorCode::UnexpectedEof,
                            base_off + pos,
                            "unexpected EOF inside open object",
                        ));
                    }
                    if !braceless && src[pos] == b'}' {
                        pos += 1;
                        stack.pop();
                        sink.close_container(node_idx);
                        continue;
                    }
                    if src[pos] == b',' {
                        let (after_c, _) = skip_trivia(src, pos + 1, base_off, spec)?;
                        pos = after_c;
                        if spec.allow_trailing_comma {
                            if braceless && pos >= src.len() {
                                stack.pop();
                                sink.close_container(node_idx);
                                return Ok(());
                            }
                            if !braceless && pos < src.len() && src[pos] == b'}' {
                                pos += 1;
                                stack.pop();
                                sink.close_container(node_idx);
                                continue;
                            }
                        }
                        let (kspan, next_pos) = parse_object_key(src, pos, base_off, spec, sink)?;
                        pending_key = kspan;
                        current_parent = node_idx;
                        pos = next_pos;
                        continue 'parse_value;
                    }
                    if spec.allow_newline_sep && saw_nl {
                        let (kspan, next_pos) = parse_object_key(src, pos, base_off, spec, sink)?;
                        pending_key = kspan;
                        current_parent = node_idx;
                        pos = next_pos;
                        continue 'parse_value;
                    }
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        base_off + pos,
                        "expected ',' or '}' in object",
                    ));
                }
                StackFrame::Array { node_idx } => {
                    if pos >= src.len() {
                        return Err(Error::new(
                            ErrorCode::UnexpectedEof,
                            base_off + pos,
                            "unexpected EOF inside open array",
                        ));
                    }
                    if src[pos] == b']' {
                        pos += 1;
                        stack.pop();
                        sink.close_container(node_idx);
                        continue;
                    }
                    if src[pos] == b',' {
                        let (after_c, _) = skip_trivia(src, pos + 1, base_off, spec)?;
                        pos = after_c;
                        if pos >= src.len() {
                            return Err(Error::new(
                                ErrorCode::UnexpectedEof,
                                base_off + pos,
                                "unexpected EOF after ',' in array",
                            ));
                        }
                        if src[pos] == b']' {
                            if spec.allow_trailing_comma {
                                pos += 1;
                                stack.pop();
                                sink.close_container(node_idx);
                                continue;
                            }
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                base_off + pos,
                                "trailing comma not allowed in JSON array",
                            ));
                        }
                        pending_key = RawSpan::default();
                        current_parent = node_idx;
                        continue 'parse_value;
                    }
                    if spec.allow_newline_sep && saw_nl {
                        pending_key = RawSpan::default();
                        current_parent = node_idx;
                        continue 'parse_value;
                    }
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        base_off + pos,
                        "expected ',' or ']' in array",
                    ));
                }
            }
        }
    }
}

/// Validates input against any [`BraceSpec`] dialect without constructing a DOM tape.
pub fn validate_brace(raw: &[u8], spec: BraceSpec, opts: BraceParseOptions) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (sv, bom) = if spec.strip_utf8_bom {
        strip_bom(raw)
    } else {
        (raw, 0)
    };
    let mut sink = ValidateBraceSink;
    let mut stack = Vec::with_capacity(32);
    parse_brace_unit(
        sv,
        (bom, TapeNode::NULL_IDX),
        spec,
        opts,
        &mut sink,
        &mut stack,
    )
}

/// Parses input against any [`BraceSpec`] dialect into `doc` using 16-byte zero-copy spans.
pub fn parse_brace_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    spec: BraceSpec,
    opts: BraceParseOptions,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (sv, bom) = if spec.strip_utf8_bom {
        strip_bom(raw)
    } else {
        (raw, 0)
    };
    let est = (raw.len() / 2) + 8;
    doc.reset_for_input(raw, spec.format, est);
    let mut sink = TapeBraceSink { doc };
    let mut stack = Vec::with_capacity(32);
    parse_brace_unit(
        sv,
        (bom, TapeNode::NULL_IDX),
        spec,
        opts,
        &mut sink,
        &mut stack,
    )
}

/// Validates strict RFC 8259 JSON without constructing a DOM tape.
#[inline]
pub fn validate_json(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    validate_brace(raw, JSON_SPEC, opts)
}

/// Parses strict RFC 8259 JSON into `doc` using single-node-per-KV 16-byte zero-copy spans.
#[inline]
pub fn parse_json_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    parse_brace_into(doc, raw, JSON_SPEC, opts)
}

/// Validates ECMA-51 JSON5 without constructing a DOM tape.
#[inline]
pub fn validate_json5(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    validate_brace(raw, JSON5_SPEC, opts)
}

/// Parses ECMA-51 JSON5 into `doc` using 16-byte zero-copy spans.
#[inline]
pub fn parse_json5_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    parse_brace_into(doc, raw, JSON5_SPEC, opts)
}

/// Validates Hjson without constructing a DOM tape.
#[inline]
pub fn validate_hjson(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    validate_brace(raw, HJSON_SPEC, opts)
}

/// Parses Hjson into `doc` using 16-byte zero-copy spans.
#[inline]
pub fn parse_hjson_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    parse_brace_into(doc, raw, HJSON_SPEC, opts)
}

/// Calls `on_line(line_bytes, abs_byte_offset)` for every non-blank line in an NDJSON stream.
pub fn for_each_ndjson_line<F>(raw: &[u8], mut on_line: F) -> Result<()>
where
    F: FnMut(&[u8], usize) -> Result<()>,
{
    Document::check_input_size(raw.len())?;
    let (sv, bom) = strip_bom(raw);
    let mut pos = 0usize;
    while pos < sv.len() {
        let rel_nl = find_in_set(&sv[pos..], &NL_LUT);
        let mut line = &sv[pos..pos + rel_nl];
        let line_off = bom + pos;
        pos += if pos + rel_nl < sv.len() {
            rel_nl + 1
        } else {
            rel_nl
        };
        if line.last() == Some(&b'\r') {
            line = &line[..line.len() - 1];
        }
        if skip_in_set(line, &ASCII_WS4_LUT) == line.len() {
            continue;
        }
        on_line(line, line_off)?;
    }
    Ok(())
}

/// Validates an NDJSON byte stream without allocating a DOM tape.
pub fn validate_ndjson(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    let mut sink = ValidateBraceSink;
    let mut stack = Vec::with_capacity(32);
    for_each_ndjson_line(raw, |line, line_off| {
        parse_brace_unit(
            line,
            (line_off, TapeNode::NULL_IDX),
            JSON_SPEC,
            opts,
            &mut sink,
            &mut stack,
        )
    })
}

/// Parses an NDJSON stream into `doc` as a root [`NodeKind::Array`] of zero-copy JSON records.
pub fn parse_ndjson_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let est = (raw.len() / 2) + 16;
    doc.reset_for_input(raw, Format::Ndjson, est);
    let root_idx = doc.push_container(
        NodeKind::Array,
        TapeNode::NULL_IDX,
        RawSpan::default(),
        false,
        0,
        false,
    );
    let mut stack = Vec::with_capacity(32);
    {
        let mut sink = TapeBraceSink { doc };
        for_each_ndjson_line(raw, |line, line_off| {
            parse_brace_unit(
                line,
                (line_off, root_idx),
                JSON_SPEC,
                opts,
                &mut sink,
                &mut stack,
            )
        })?;
    }
    doc.close_container(root_idx);
    Ok(())
}

/// Writes an RFC 8259 escaped JSON string literal (including quotes) into `out`.
pub fn write_escaped_json_str(s: &str, out: &mut String) {
    out.push('"');
    let bytes = s.as_bytes();
    let mut pos = 0usize;
    while pos < bytes.len() {
        let rel = find_in_set(&bytes[pos..], &DQUOTE_STOP_LUT);
        if rel > 0 {
            out.push_str(&s[pos..pos + rel]);
            pos += rel;
            if pos >= bytes.len() {
                break;
            }
        }
        let b = bytes[pos];
        match b {
            b'"' => out.push_str("\\\""),
            b'\\' => out.push_str("\\\\"),
            b'\x08' => out.push_str("\\b"),
            b'\x0C' => out.push_str("\\f"),
            b'\n' => out.push_str("\\n"),
            b'\r' => out.push_str("\\r"),
            b'\t' => out.push_str("\\t"),
            _ => {
                const HEX: &[u8; 16] = b"0123456789abcdef";
                let esc = [
                    b'\\',
                    b'u',
                    b'0',
                    b'0',
                    HEX[(b >> 4) as usize],
                    HEX[(b & 0x0F) as usize],
                ];
                out.push_str(std::str::from_utf8(&esc).expect("ASCII hex escape"));
            }
        }
        pos += 1;
    }
    out.push('"');
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum BraceWriteStyle {
    Json,
    Json5,
    Hjson,
}

#[inline]
fn is_bare_json5_key(k: &str) -> bool {
    let b = k.as_bytes();
    !b.is_empty() && is_ascii_ecma_start(b[0]) && b[1..].iter().all(|&c| is_ascii_ecma_cont(c))
}

#[inline]
fn needs_json_int_rewrite(t: &str, style: BraceWriteStyle) -> bool {
    let mag = t.strip_prefix(['+', '-']).unwrap_or(t);
    let leading_zero =
        mag.len() > 1 && mag.starts_with('0') && !mag.starts_with("0x") && !mag.starts_with("0X");
    leading_zero
        || t.contains(['_', 'o', 'O', 'b', 'B'])
        || (style != BraceWriteStyle::Json5 && (t.starts_with('+') || t.contains(['x', 'X'])))
}

#[inline]
fn needs_json_float_rewrite(t: &str, style: BraceWriteStyle) -> bool {
    let mag = t.strip_prefix(['+', '-']).unwrap_or(t);
    let leading_zero = mag.len() > 1 && mag.starts_with('0') && !mag.starts_with("0.");
    leading_zero
        || t.contains('_')
        || (style != BraceWriteStyle::Json5
            && (t.starts_with(['+', '.'])
                || t.starts_with("-.")
                || t.ends_with('.')
                || t.contains(".e")
                || t.contains(".E")))
}

#[inline]
fn is_simple_hjson_key(k: &str) -> bool {
    let b = k.as_bytes();
    if b.is_empty() || matches!(b[0], b' ' | b'\t') || matches!(b[b.len() - 1], b' ' | b'\t') {
        return false;
    }
    b.iter().all(|&c| {
        c == b' '
            || (c > 0x20
                && !matches!(
                    c,
                    b',' | b':' | b'[' | b']' | b'{' | b'}' | b'#' | b'/' | b'"' | b'\''
                ))
    })
}

#[inline]
fn is_canonical_json_int(b: &[u8]) -> bool {
    let digits = if b.first() == Some(&b'-') { &b[1..] } else { b };
    if digits.is_empty() || (digits.len() > 1 && digits[0] == b'0') {
        return false;
    }
    digits.iter().all(u8::is_ascii_digit)
}

#[inline]
fn is_canonical_json_float(b: &[u8]) -> bool {
    let s = if b.first() == Some(&b'-') { &b[1..] } else { b };
    if s.is_empty()
        || !s[0].is_ascii_digit()
        || (s.len() > 1 && s[0] == b'0' && s[1].is_ascii_digit())
        || s[s.len() - 1] == b'.'
    {
        return false;
    }
    for (i, &c) in s.iter().enumerate() {
        match c {
            b'0'..=b'9' | b'+' | b'-' | b'e' | b'E' => {}
            b'.' => {
                if i + 1 >= s.len() || !s[i + 1].is_ascii_digit() {
                    return false;
                }
            }
            _ => return false,
        }
    }
    true
}

fn write_cursor_styled(cursor: &mut DocCursor<'_>, style: BraceWriteStyle, out: &mut String) {
    let sep = if style == BraceWriteStyle::Hjson {
        "\n"
    } else {
        ","
    };
    while let Some(ev) = cursor.next_event() {
        match ev {
            WalkEvent::BeginMap { empty, .. } => {
                if empty {
                    out.push_str("{}");
                } else {
                    out.push_str(if style == BraceWriteStyle::Hjson {
                        "{\n"
                    } else {
                        "{"
                    });
                }
            }
            WalkEvent::MapKey { key, index, .. } => {
                if index > 0 {
                    out.push_str(sep);
                }
                match style {
                    BraceWriteStyle::Json => {
                        write_escaped_json_str(key, out);
                        out.push(':');
                    }
                    BraceWriteStyle::Json5 => {
                        if is_bare_json5_key(key) {
                            out.push_str(key);
                        } else {
                            write_escaped_json_str(key, out);
                        }
                        out.push(':');
                    }
                    BraceWriteStyle::Hjson => {
                        if is_simple_hjson_key(key) {
                            out.push_str(key);
                        } else {
                            write_escaped_json_str(key, out);
                        }
                        out.push_str(": ");
                    }
                }
            }
            WalkEvent::EndMap { empty } => {
                if !empty {
                    out.push_str(if style == BraceWriteStyle::Hjson {
                        "\n}"
                    } else {
                        "}"
                    });
                }
            }
            WalkEvent::BeginSeq { empty, .. } => {
                if empty {
                    out.push_str("[]");
                } else {
                    out.push_str(if style == BraceWriteStyle::Hjson {
                        "[\n"
                    } else {
                        "["
                    });
                }
            }
            WalkEvent::SeqItem { index } => {
                if index > 0 {
                    out.push_str(sep);
                }
            }
            WalkEvent::EndSeq { empty } => {
                if !empty {
                    out.push_str(if style == BraceWriteStyle::Hjson {
                        "\n]"
                    } else {
                        "]"
                    });
                }
            }
            WalkEvent::BeginElem { .. } | WalkEvent::EndElem { .. } => {}
            WalkEvent::Scalar(n) => match n.kind() {
                NodeKind::Null => out.push_str("null"),
                NodeKind::Bool => out.push_str(if n.as_bool() == Some(true) {
                    "true"
                } else {
                    "false"
                }),
                NodeKind::Int => {
                    let t = n.text();
                    if is_canonical_json_int(t.as_bytes()) || !needs_json_int_rewrite(t, style) {
                        out.push_str(t);
                    } else if let Some(iv) = n.as_i64() {
                        let mut nbuf = [0_u8; 24];
                        out.push_str(
                            std::str::from_utf8(format_i64(iv, &mut nbuf)).expect("ASCII i64"),
                        );
                    } else if let Some(uv) = n.as_u64() {
                        let mut nbuf = [0_u8; 24];
                        out.push_str(
                            std::str::from_utf8(format_u64(uv, &mut nbuf)).expect("ASCII u64"),
                        );
                    } else if let Some(fv) = n.as_f64() {
                        if fv.is_finite() {
                            use std::fmt::Write as _;
                            let _ = write!(out, "{fv:.0}");
                        } else {
                            out.push_str("null");
                        }
                    } else {
                        out.push('0');
                    }
                }
                NodeKind::Float => {
                    let t = n.text();
                    if is_canonical_json_float(t.as_bytes()) {
                        out.push_str(t);
                    } else if let Some(fv) = n.as_f64() {
                        if !fv.is_finite() {
                            if style == BraceWriteStyle::Json5 {
                                if fv.is_nan() {
                                    out.push_str("NaN");
                                } else if fv.is_sign_negative() {
                                    out.push_str("-Infinity");
                                } else {
                                    out.push_str("Infinity");
                                }
                            } else {
                                out.push_str("null");
                            }
                        } else if needs_json_float_rewrite(t, style) {
                            use std::fmt::Write as _;
                            if fv.fract() == 0.0 && fv.abs() < 1e16 {
                                let _ = write!(out, "{fv:.1}");
                            } else {
                                let _ = write!(out, "{fv}");
                            }
                        } else {
                            out.push_str(t);
                        }
                    } else {
                        out.push_str(t);
                    }
                }
                _ => write_escaped_json_str(n.text(), out),
            },
        }
    }
}

fn write_node_styled(node: Node<'_, '_>, style: BraceWriteStyle, out: &mut String) {
    let mut cursor = DocCursor::new(node, WalkOrder::Source, true);
    write_cursor_styled(&mut cursor, style, out);
}

/// Serializes any [`Node`] subtree to compact RFC 8259 JSON text using [`DocCursor`].
#[inline]
pub fn write_node_json(node: Node<'_, '_>, out: &mut String) {
    write_node_styled(node, BraceWriteStyle::Json, out);
}

/// Serializes any [`Node`] subtree to ECMA-51 JSON5 text using [`DocCursor`].
#[inline]
pub fn write_node_json5(node: Node<'_, '_>, out: &mut String) {
    write_node_styled(node, BraceWriteStyle::Json5, out);
}

/// Serializes any [`Node`] subtree to canonical Hjson text using [`DocCursor`].
#[inline]
pub fn write_node_hjson(node: Node<'_, '_>, out: &mut String) {
    write_node_styled(node, BraceWriteStyle::Hjson, out);
}

/// Serializes a [`Document`] as Newline-Delimited JSON (`\n` after each record), reusing one [`DocCursor`].
pub fn write_doc_ndjson(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    let mut cursor = DocCursor::new(root, WalkOrder::Source, true);
    if root.is_array() {
        for item in root.children() {
            cursor.reset(item, WalkOrder::Source, true);
            write_cursor_styled(&mut cursor, BraceWriteStyle::Json, out);
            out.push('\n');
        }
    } else {
        write_cursor_styled(&mut cursor, BraceWriteStyle::Json, out);
        out.push('\n');
    }
}
