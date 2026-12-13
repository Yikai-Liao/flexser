// SPDX-License-Identifier: MIT

//! Domain-blind binary ([`EmitBytes`]) and UTF-8 text ([`EmitText`]) wire emitters and standalone
//! [`walk_node`] cursor traversal over [`DocCursor`] (`ValueCursor<'c>`).

use crate::core::model::{DocCursor, Node, ValueCursor, WalkEvent, WalkOrder};
use crate::core::prim::num::{format_i64, format_u64};
use crate::core::prim::pack::Endian;
use crate::core::prim::scan::{ByteSet, Lut16, find_in_set};

const COMMA_DQUOTE_CRLF_LUT: Lut16 =
    Lut16::from_set(ByteSet::from_bytes(&[b',', 0x22, b'\r', b'\n']));

/// Walks `node` via [`DocCursor`] in `order`, invoking `on_event` for each preorder event.
pub fn walk_node(
    node: Node<'_, '_>,
    order: WalkOrder,
    project_elements: bool,
    mut on_event: impl FnMut(WalkEvent<'_>),
) {
    let mut cursor = DocCursor::new(node, order, project_elements);
    while let Some(ev) = cursor.next_event() {
        on_event(ev);
    }
}

/// Binary and byte-stream wire writer wrapping a reusable `Vec<u8>` buffer.
pub struct EmitBytes<'o> {
    out: &'o mut Vec<u8>,
}

impl<'o> EmitBytes<'o> {
    /// Wraps `out` for byte-stream wire emission.
    #[inline]
    pub fn new(out: &'o mut Vec<u8>) -> Self {
        Self { out }
    }

    /// Appends a single byte.
    #[inline]
    pub fn push_byte(&mut self, b: u8) {
        self.out.push(b);
    }

    /// Appends a raw byte slice.
    #[inline]
    pub fn push_slice(&mut self, bytes: &[u8]) {
        self.out.extend_from_slice(bytes);
    }

    /// Appends `val` formatted as canonical base-10 ASCII without intermediate heap allocation.
    #[inline]
    pub fn push_ascii_u64(&mut self, val: u64) {
        let mut nbuf = [0_u8; 24];
        self.out.extend_from_slice(format_u64(val, &mut nbuf));
    }

    /// Appends signed `val` formatted as canonical base-10 ASCII without intermediate heap allocation.
    #[inline]
    pub fn push_ascii_i64(&mut self, val: i64) {
        let mut nbuf = [0_u8; 24];
        self.out.extend_from_slice(format_i64(val, &mut nbuf));
    }

    /// Appends an unsigned 16-bit integer in `endian` byte order.
    #[inline]
    pub fn push_u16(&mut self, val: u16, endian: Endian) {
        let b = match endian {
            Endian::Little => val.to_le_bytes(),
            Endian::Big => val.to_be_bytes(),
        };
        self.out.extend_from_slice(&b);
    }

    /// Appends an unsigned 32-bit integer in `endian` byte order.
    #[inline]
    pub fn push_u32(&mut self, val: u32, endian: Endian) {
        let b = match endian {
            Endian::Little => val.to_le_bytes(),
            Endian::Big => val.to_be_bytes(),
        };
        self.out.extend_from_slice(&b);
    }

    /// Appends an unsigned 64-bit integer in `endian` byte order.
    #[inline]
    pub fn push_u64(&mut self, val: u64, endian: Endian) {
        let b = match endian {
            Endian::Little => val.to_le_bytes(),
            Endian::Big => val.to_be_bytes(),
        };
        self.out.extend_from_slice(&b);
    }

    /// Appends a 1-byte `tag` followed by an unsigned 16-bit integer in `endian` byte order.
    #[inline]
    pub fn push_tag_u16(&mut self, tag: u8, val: u16, endian: Endian) {
        self.out.push(tag);
        self.push_u16(val, endian);
    }

    /// Appends a 1-byte `tag` followed by an unsigned 32-bit integer in `endian` byte order.
    #[inline]
    pub fn push_tag_u32(&mut self, tag: u8, val: u32, endian: Endian) {
        self.out.push(tag);
        self.push_u32(val, endian);
    }

    /// Appends a 1-byte `tag` followed by an unsigned 64-bit integer in `endian` byte order.
    #[inline]
    pub fn push_tag_u64(&mut self, tag: u8, val: u64, endian: Endian) {
        self.out.push(tag);
        self.push_u64(val, endian);
    }
}

/// UTF-8 wire writer wrapping a reusable `String` buffer with SIMD byte-set helpers.
pub struct EmitText<'o> {
    out: &'o mut String,
}

impl<'o> EmitText<'o> {
    /// Wraps `out` for UTF-8 text emission.
    #[inline]
    pub fn new(out: &'o mut String) -> Self {
        Self { out }
    }

    /// Tests whether `s` contains any of the four byte values `{a, b, c, d}`.
    #[inline]
    #[must_use]
    pub fn contains_any_4(s: &str, a: u8, b: u8, c: u8, d: u8) -> bool {
        let bytes = s.as_bytes();
        if (a, b, c, d) == (b',', 0x22, b'\r', b'\n') {
            find_in_set(bytes, &COMMA_DQUOTE_CRLF_LUT) < bytes.len()
        } else {
            bytes.iter().any(|&x| x == a || x == b || x == c || x == d)
        }
    }

    /// Appends a single 7-bit ASCII byte (`< 0x80`).
    #[inline]
    pub fn push_ascii(&mut self, b: u8) {
        debug_assert!(b < 0x80);
        self.out.push(b as char);
    }

    /// Appends an unescaped UTF-8 string slice.
    #[inline]
    pub fn push_str(&mut self, s: &str) {
        self.out.push_str(s);
    }

    /// Wraps `s` in ASCII `quote` delimiters with interior `quote` bytes doubled (`""` or `''`).
    pub fn push_doubled_quoted(&mut self, s: &str, quote: u8) {
        debug_assert!(quote < 0x80);
        let qch = quote as char;
        self.out.push(qch);
        for (i, part) in s.split(qch).enumerate() {
            if i > 0 {
                self.out.push(qch);
                self.out.push(qch);
            }
            self.out.push_str(part);
        }
        self.out.push(qch);
    }
}
