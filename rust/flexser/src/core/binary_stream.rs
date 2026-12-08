// SPDX-License-Identifier: MIT

//! Binary Chunk, Virtual Bitstream, Media Checksums & Compacted Pointer-Graph Region Plane
//! synchronized with C++ `core/binary_stream.hpp` (`T15`..`T20`) plus zero-copy multi-region
//! relocatable pointer-graph traversal (`CompactedRegionSet`) for Lean 4 `.olean` v1/v2/v3.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::{Document, NodeKind, ValueSink};

/// Maximum bytes in a 7-bit SMF 1.0 Variable-Length Quantity (`T16`).
pub const MAX_SMF_VLQ_BYTES: usize = 4;
/// Maximum value representable in a 4-byte SMF 1.0 VLQ (`0x0FFF_FFFF`, `T16`).
pub const MAX_SMF_VLQ_VALUE: u32 = 0x0FFF_FFFF;

/// Lean 4 runtime tag ceiling for constructor objects (`m_tag <= 243`).
pub const LEAN_MAX_CTOR_TAG: u8 = 243;
/// Lean 4 runtime tag for `Array Object` (`lean_array_object`).
pub const LEAN_TAG_ARRAY: u8 = 246;
/// Lean 4 runtime tag for `ByteArray` / `ScalarArray` (`lean_sarray_object`).
pub const LEAN_TAG_SARRAY: u8 = 248;
/// Lean 4 runtime tag for UTF-8 `String` (`lean_string_object`).
pub const LEAN_TAG_STRING: u8 = 249;
/// Lean 4 runtime tag for multi-precision integer (`mpz_object`).
pub const LEAN_TAG_MPZ: u8 = 250;
/// Lean 4 runtime tag for `Thunk` (`lean_thunk_object`).
pub const LEAN_TAG_THUNK: u8 = 251;
/// Lean 4 runtime tag for `Task` (`lean_task_object`).
pub const LEAN_TAG_TASK: u8 = 252;

/// Packs a 4-character ASCII FourCC into big-endian `u32`.
#[inline(always)]
pub const fn make_fourcc(tag: [u8; 4]) -> u32 {
    u32::from_be_bytes(tag)
}

/// Loads a big-endian `u16` at `pos`.
#[inline(always)]
pub fn read_be16(buf: &[u8], pos: usize) -> Result<u16> {
    let s = buf
        .get(pos..pos + 2)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(u16::from_be_bytes([s[0], s[1]]))
}

/// Loads a big-endian `u24` at `pos`.
#[inline(always)]
pub fn read_be24(buf: &[u8], pos: usize) -> Result<u32> {
    let s = buf
        .get(pos..pos + 3)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(((s[0] as u32) << 16) | ((s[1] as u32) << 8) | (s[2] as u32))
}

/// Loads a big-endian `u32` at `pos`.
#[inline(always)]
pub fn read_be32(buf: &[u8], pos: usize) -> Result<u32> {
    let s = buf
        .get(pos..pos + 4)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(u32::from_be_bytes([s[0], s[1], s[2], s[3]]))
}

/// Loads a little-endian `u16` at `pos`.
#[inline(always)]
pub fn read_le16(buf: &[u8], pos: usize) -> Result<u16> {
    let s = buf
        .get(pos..pos + 2)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(u16::from_le_bytes([s[0], s[1]]))
}

/// Loads a little-endian `u32` at `pos`.
#[inline(always)]
pub fn read_le32(buf: &[u8], pos: usize) -> Result<u32> {
    let s = buf
        .get(pos..pos + 4)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

/// Loads a little-endian `i32` at `pos`.
#[inline(always)]
pub fn read_le_i32(buf: &[u8], pos: usize) -> Result<i32> {
    let s = buf
        .get(pos..pos + 4)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    Ok(i32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

/// Loads a little-endian `u64` at `pos`.
#[inline(always)]
pub fn read_le64(buf: &[u8], pos: usize) -> Result<u64> {
    let s = buf
        .get(pos..pos + 8)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
    let mut a = [0u8; 8];
    a.copy_from_slice(s);
    Ok(u64::from_le_bytes(a))
}

/// Total 32-bit signed -> unsigned ZigZag bijection (`T17`).
#[inline(always)]
pub const fn encode_rice_zigzag(v: i32) -> u32 {
    let u = v as u32;
    let sign_mask = 0u32.wrapping_sub(u >> 31);
    (u << 1) ^ sign_mask
}

/// Total 32-bit unsigned -> signed ZigZag bijection (`T17`).
#[inline(always)]
pub const fn decode_rice_zigzag(u: u32) -> i32 {
    ((u >> 1) ^ 0u32.wrapping_sub(u & 1)) as i32
}

/// 33-bit-safe Mid-Side stereo decorrelation (`T18`).
#[inline(always)]
pub const fn encode_mid_side_i64(left: i32, right: i32) -> (i64, i64) {
    let l = left as i64;
    let r = right as i64;
    ((l + r) >> 1, l - r)
}

/// 33-bit-safe Mid-Side stereo exact integer reconstruction (`T18`).
#[inline(always)]
pub const fn decode_mid_side_i64(mid: i64, side: i64) -> (i32, i32) {
    let m2 = (mid * 2) + (side & 1);
    (((m2 + side) >> 1) as i32, ((m2 - side) >> 1) as i32)
}

/// Reads a 4-byte-capped 7-bit Big-Endian VLQ (`T16`).
#[inline]
pub fn read_vlq_u32(buf: &[u8], pos: &mut usize) -> Result<u32> {
    let mut v = 0u32;
    for _ in 0..MAX_SMF_VLQ_BYTES {
        let b = *buf
            .get(*pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
        *pos += 1;
        v = (v << 7) | u32::from(b & 0x7F);
        if (b & 0x80) == 0 {
            return Ok(v);
        }
    }
    Err(Error::new(ErrorCode::InvalidNumber, *pos))
}

/// Chunk-clamped MSB/LSB bit reservoir preventing cross-chunk overreads (`T15`/`T20`).
pub struct VirtualChunkBitReader<'a> {
    chunks: &'a [&'a [u8]],
    chunk_idx: usize,
    byte_pos: usize,
    bytes_read: usize,
    bit_buf: u64,
    bit_count: u32,
}

impl<'a> VirtualChunkBitReader<'a> {
    /// Creates a bit reader over discontiguous payload slices `chunks`.
    #[inline]
    pub const fn new(chunks: &'a [&'a [u8]]) -> Self {
        Self {
            chunks,
            chunk_idx: 0,
            byte_pos: 0,
            bytes_read: 0,
            bit_buf: 0,
            bit_count: 0,
        }
    }

    /// Number of buffered bits currently available in the 64-bit reservoir (`0..=64`).
    #[inline(always)]
    pub const fn bits_available_in_buf(&self) -> u32 {
        self.bit_count
    }

    /// Total chunk payload bytes pulled into the reservoir or read aligned so far.
    #[inline(always)]
    pub const fn total_bytes_consumed(&self) -> usize {
        self.bytes_read
    }

    #[inline]
    fn advance_empty_slices(&mut self) {
        while let Some(s) = self.chunks.get(self.chunk_idx) {
            if self.byte_pos < s.len() {
                break;
            }
            self.chunk_idx += 1;
            self.byte_pos = 0;
        }
    }

    /// Refills the 64-bit LSB-first reservoir, clamping 8-byte loads strictly to the active chunk (`T20`).
    #[inline]
    pub fn refill_lsb(&mut self) {
        if self.bit_count > 56 {
            return;
        }
        self.advance_empty_slices();
        if self.bit_count == 0
            && let Some(cur) = self.chunks.get(self.chunk_idx)
            && let Some(eight) = cur.get(self.byte_pos..self.byte_pos + 8)
        {
            let mut a = [0u8; 8];
            a.copy_from_slice(eight);
            self.bit_buf = u64::from_le_bytes(a);
            self.byte_pos += 8;
            self.bytes_read += 8;
            self.bit_count = 64;
            return;
        }
        while self.bit_count <= 56 {
            self.advance_empty_slices();
            let Some(cur) = self.chunks.get(self.chunk_idx) else {
                break;
            };
            self.bit_buf |= u64::from(cur[self.byte_pos]) << self.bit_count;
            self.byte_pos += 1;
            self.bytes_read += 1;
            self.bit_count += 8;
        }
    }

    /// Refills the 64-bit MSB-first reservoir, clamping 8-byte loads strictly to the active chunk (`T20`).
    #[inline]
    pub fn refill_msb(&mut self) {
        if self.bit_count > 56 {
            return;
        }
        self.advance_empty_slices();
        if self.bit_count == 0
            && let Some(cur) = self.chunks.get(self.chunk_idx)
            && let Some(eight) = cur.get(self.byte_pos..self.byte_pos + 8)
        {
            let mut a = [0u8; 8];
            a.copy_from_slice(eight);
            self.bit_buf = u64::from_be_bytes(a);
            self.byte_pos += 8;
            self.bytes_read += 8;
            self.bit_count = 64;
            return;
        }
        while self.bit_count <= 56 {
            self.advance_empty_slices();
            let Some(cur) = self.chunks.get(self.chunk_idx) else {
                break;
            };
            self.bit_buf |= u64::from(cur[self.byte_pos]) << (56 - self.bit_count);
            self.byte_pos += 1;
            self.bytes_read += 1;
            self.bit_count += 8;
        }
    }

    /// Shift-safe LSB-first peek for `0 <= n <= 32` (`T15`).
    #[inline(always)]
    pub const fn peek_bits_lsb(&self, n: u32) -> u32 {
        if n == 0 {
            0
        } else if n >= 32 {
            self.bit_buf as u32
        } else {
            (self.bit_buf & ((1u64 << n) - 1)) as u32
        }
    }

    /// Shift-safe MSB-first peek for `0 <= n <= 32` (`T15`).
    #[inline(always)]
    pub const fn peek_bits_msb(&self, n: u32) -> u32 {
        if n == 0 {
            0
        } else if n >= 32 {
            (self.bit_buf >> 32) as u32
        } else {
            (self.bit_buf >> (64 - n)) as u32
        }
    }

    /// Shift-safe LSB-first drop for `0 <= n <= 64` (`T15`).
    #[inline(always)]
    pub fn drop_bits_lsb(&mut self, n: u32) {
        if n == 0 {
            return;
        }
        self.bit_count = self.bit_count.saturating_sub(n);
        if n >= 64 {
            self.bit_buf = 0;
        } else {
            self.bit_buf >>= n;
        }
    }

    /// Shift-safe MSB-first drop for `0 <= n <= 64` (`T15`).
    #[inline(always)]
    pub fn drop_bits_msb(&mut self, n: u32) {
        if n == 0 {
            return;
        }
        self.bit_count = self.bit_count.saturating_sub(n);
        if n >= 64 {
            self.bit_buf = 0;
        } else {
            self.bit_buf <<= n;
        }
    }

    /// Reads `0 <= n <= 32` LSB-first bits (`T15`/`T20`).
    pub fn read_bits_lsb(&mut self, n: u32) -> Result<u32> {
        if n > 32 {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, self.bytes_read));
        }
        if n == 0 {
            return Ok(0);
        }
        if self.bit_count < n {
            self.refill_lsb();
        }
        if self.bit_count < n {
            return Err(Error::new(ErrorCode::UnexpectedEof, self.bytes_read));
        }
        let out = self.peek_bits_lsb(n);
        self.drop_bits_lsb(n);
        Ok(out)
    }

    /// Reads `0 <= n <= 32` MSB-first bits (`T15`/`T20`).
    pub fn read_bits_msb(&mut self, n: u32) -> Result<u32> {
        if n > 32 {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, self.bytes_read));
        }
        if n == 0 {
            return Ok(0);
        }
        if self.bit_count < n {
            self.refill_msb();
        }
        if self.bit_count < n {
            return Err(Error::new(ErrorCode::UnexpectedEof, self.bytes_read));
        }
        let out = self.peek_bits_msb(n);
        self.drop_bits_msb(n);
        Ok(out)
    }

    /// Discards remaining sub-byte bits in an LSB-first reservoir to reach the next byte boundary.
    #[inline]
    pub fn align_to_byte_lsb(&mut self) {
        let rem = self.bit_count & 7;
        if rem != 0 {
            self.drop_bits_lsb(rem);
        }
    }

    /// Reads `dst.len()` byte-aligned bytes from an LSB-first reservoir and remaining chunks.
    pub fn read_aligned_bytes_lsb(&mut self, dst: &mut [u8]) -> Result<()> {
        if (self.bit_count & 7) != 0 {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, self.bytes_read));
        }
        let mut idx = 0usize;
        while idx < dst.len() && self.bit_count >= 8 {
            dst[idx] = self.peek_bits_lsb(8) as u8;
            self.drop_bits_lsb(8);
            idx += 1;
        }
        while idx < dst.len() {
            self.advance_empty_slices();
            let Some(cur) = self.chunks.get(self.chunk_idx) else {
                return Err(Error::new(ErrorCode::UnexpectedEof, self.bytes_read));
            };
            let take = (dst.len() - idx).min(cur.len() - self.byte_pos);
            dst[idx..idx + take].copy_from_slice(&cur[self.byte_pos..self.byte_pos + take]);
            self.byte_pos += take;
            self.bytes_read += take;
            idx += take;
        }
        Ok(())
    }
}

/// Computes IEEE 802.3 CRC-32 (`0xEDB88320`) over `bytes`.
pub fn crc32_ieee(bytes: &[u8]) -> u32 {
    let mut crc = 0xFFFF_FFFFu32;
    for &b in bytes {
        crc ^= u32::from(b);
        for _ in 0..8 {
            let mask = 0u32.wrapping_sub(crc & 1);
            crc = (crc >> 1) ^ (0xEDB8_8320 & mask);
        }
    }
    !crc
}

/// Computes RFC 1950 Adler-32 over `bytes`.
pub fn adler32(bytes: &[u8]) -> u32 {
    const MOD_ADLER: u32 = 65_521;
    let mut a = 1u32;
    let mut b = 0u32;
    for chunk in bytes.chunks(5552) {
        for &x in chunk {
            a += u32::from(x);
            b += a;
        }
        a %= MOD_ADLER;
        b %= MOD_ADLER;
    }
    (b << 16) | a
}

const DEFLATE_PRIMARY_BITS: u32 = 9;
const DEFLATE_MAX_BITS: u32 = 15;
const DEFLATE_MAX_HUFF_TABLE: usize = 4096;

const DEFLATE_LEN_BASE: [u16; 29] = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131,
    163, 195, 227, 258,
];
const DEFLATE_LEN_EXTRA: [u8; 29] = [
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
];
const DEFLATE_DIST_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
    2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
];
const DEFLATE_DIST_EXTRA: [u8; 30] = [
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13,
    13,
];
const DEFLATE_CL_ORDER: [usize; 19] = [
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
];

#[inline]
const fn reverse_bits15(mut v: u32, n: u32) -> u32 {
    let mut r = 0u32;
    let mut i = 0u32;
    while i < n {
        r = (r << 1) | (v & 1);
        v >>= 1;
        i += 1;
    }
    r
}

/// Bounded 2-level Deflate Huffman lookup table (`T19`: 9-bit primary + `<= 6`-bit secondary).
struct DeflateHuffTable {
    table: [u32; DEFLATE_MAX_HUFF_TABLE],
}

impl DeflateHuffTable {
    const fn new() -> Self {
        Self {
            table: [0u32; DEFLATE_MAX_HUFF_TABLE],
        }
    }

    fn build(&mut self, lengths: &[u8]) -> bool {
        let mut bl_count = [0u32; 16];
        let mut max_len = 0u32;
        let mut nonzero = 0u32;
        for &l in lengths {
            let lu = u32::from(l);
            if lu > DEFLATE_MAX_BITS {
                return false;
            }
            if lu > 0 {
                bl_count[lu as usize] += 1;
                nonzero += 1;
                if lu > max_len {
                    max_len = lu;
                }
            }
        }
        self.table.fill(0);
        if nonzero == 0 {
            return true;
        }
        let mut kraft_left = 1i32;
        for &cnt in &bl_count[1..=DEFLATE_MAX_BITS as usize] {
            kraft_left <<= 1;
            kraft_left -= cnt as i32;
            if kraft_left < 0 {
                return false;
            }
        }
        if kraft_left != 0 && !(nonzero == 1 && max_len == 1) {
            return false;
        }

        let mut next_code = [0u32; 16];
        let mut code = 0u32;
        for b in 1..=DEFLATE_MAX_BITS as usize {
            code = (code + bl_count[b - 1]) << 1;
            next_code[b] = code;
        }

        let prim_sz = 1usize << DEFLATE_PRIMARY_BITS;
        let mut next_sub = prim_sz;
        let mut sub_max_bits = [0u8; 1 << DEFLATE_PRIMARY_BITS];
        for &l in lengths {
            let lu = u32::from(l);
            if lu > DEFLATE_PRIMARY_BITS {
                let c = next_code[lu as usize];
                next_code[lu as usize] += 1;
                let rev = reverse_bits15(c, lu) as usize;
                let prim = rev & (prim_sz - 1);
                let sb = (lu - DEFLATE_PRIMARY_BITS) as u8;
                if sb > sub_max_bits[prim] {
                    sub_max_bits[prim] = sb;
                }
            } else if lu > 0 {
                next_code[lu as usize] += 1;
            }
        }
        for (p, &sb) in sub_max_bits.iter().enumerate() {
            if sb > 0 {
                let sz = 1usize << sb;
                if next_sub + sz > DEFLATE_MAX_HUFF_TABLE {
                    return false;
                }
                self.table[p] = 0x8000_0000 | ((next_sub as u32) << 8) | u32::from(sb);
                next_sub += sz;
            }
        }

        code = 0;
        for b in 1..=DEFLATE_MAX_BITS as usize {
            code = (code + bl_count[b - 1]) << 1;
            next_code[b] = code;
        }
        for (i, &l) in lengths.iter().enumerate() {
            let lu = u32::from(l);
            if lu == 0 {
                continue;
            }
            let c = next_code[lu as usize];
            next_code[lu as usize] += 1;
            let rev = reverse_bits15(c, lu) as usize;
            let entry = ((i as u32) << 8) | lu;
            if lu <= DEFLATE_PRIMARY_BITS {
                let step = 1usize << lu;
                let mut idx = rev;
                while idx < prim_sz {
                    self.table[idx] = entry;
                    idx += step;
                }
            } else {
                let prim = rev & (prim_sz - 1);
                let sub_off = ((self.table[prim] >> 8) & 0xFFFFF) as usize;
                let sub_bits = self.table[prim] & 0xFF;
                let sub_rev = rev >> DEFLATE_PRIMARY_BITS;
                let step = 1usize << (lu - DEFLATE_PRIMARY_BITS);
                let sub_lim = 1usize << sub_bits;
                let mut idx = sub_rev;
                while idx < sub_lim {
                    self.table[sub_off + idx] = entry;
                    idx += step;
                }
            }
        }
        true
    }

    #[inline]
    fn decode(&self, br: &mut VirtualChunkBitReader<'_>) -> Option<u32> {
        br.refill_lsb();
        let avail = br.bits_available_in_buf();
        if avail == 0 {
            return None;
        }
        let peek_n = avail.min(DEFLATE_MAX_BITS);
        let w = br.peek_bits_lsb(peek_n) as usize;
        let prim_mask = (1usize << DEFLATE_PRIMARY_BITS) - 1;
        let mut e = self.table[w & prim_mask];
        if (e & 0x8000_0000) != 0 {
            let sub_off = ((e >> 8) & 0xFFFFF) as usize;
            let sub_bits = e & 0xFF;
            e = self.table[sub_off + ((w >> DEFLATE_PRIMARY_BITS) & ((1usize << sub_bits) - 1))];
        }
        let bit_len = e & 0xFF;
        if bit_len == 0 || bit_len > avail {
            return None;
        }
        br.drop_bits_lsb(bit_len);
        Some(e >> 8)
    }
}

/// Decompresses a Zlib-wrapped RFC 1950/1951 Deflate stream across discontiguous `chunks`
/// up to `max_out` bytes, verifying dynamic Huffman bounds (`hlit <= 286`, `hdist <= 32`) and Adler-32.
pub fn zlib_decompress_chunks(chunks: &[&[u8]], max_out: usize) -> Result<Vec<u8>> {
    let mut br = VirtualChunkBitReader::new(chunks);
    let cmf = br.read_bits_lsb(8)?;
    let flg = br.read_bits_lsb(8)?;
    if (cmf & 0x0F) != 8
        || (cmf >> 4) > 7
        || !((cmf << 8) | flg).is_multiple_of(31)
        || (flg & 0x20) != 0
    {
        return Err(Error::new(ErrorCode::InvalidSyntax, 0));
    }

    let mut out = Vec::new();
    let mut lit_huff = DeflateHuffTable::new();
    let mut dist_huff = DeflateHuffTable::new();
    let mut cl_huff = DeflateHuffTable::new();
    let mut final_blk = false;

    while !final_blk {
        let bf = br.read_bits_lsb(1)?;
        let bt = br.read_bits_lsb(2)?;
        final_blk = bf != 0;
        if bt == 0 {
            br.align_to_byte_lsb();
            let mut hdr = [0u8; 4];
            br.read_aligned_bytes_lsb(&mut hdr)?;
            let len = u16::from_le_bytes([hdr[0], hdr[1]]);
            let nlen = u16::from_le_bytes([hdr[2], hdr[3]]);
            if (len ^ 0xFFFF) != nlen {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    br.total_bytes_consumed(),
                ));
            }
            let len_usize = len as usize;
            if out.len().saturating_add(len_usize) > max_out {
                return Err(Error::new(
                    ErrorCode::InvalidBinaryFrame,
                    br.total_bytes_consumed(),
                ));
            }
            let old_sz = out.len();
            out.resize(old_sz + len_usize, 0);
            if len_usize > 0 {
                br.read_aligned_bytes_lsb(&mut out[old_sz..])?;
            }
            continue;
        }
        if bt == 3 {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                br.total_bytes_consumed(),
            ));
        }
        if bt == 1 {
            let mut ll = [0u8; 288];
            ll[..=143].fill(8);
            ll[144..=255].fill(9);
            ll[256..=279].fill(7);
            ll[280..=287].fill(8);
            let dl = [5u8; 32];
            let _ = lit_huff.build(&ll);
            let _ = dist_huff.build(&dl);
        } else {
            let hlit = br.read_bits_lsb(5)? as usize + 257;
            let hdist = br.read_bits_lsb(5)? as usize + 1;
            let hclen = br.read_bits_lsb(4)? as usize + 4;
            if hlit > 286 || hdist > 32 {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    br.total_bytes_consumed(),
                ));
            }
            let mut cl_lens = [0u8; 19];
            for &ord in DEFLATE_CL_ORDER.iter().take(hclen) {
                cl_lens[ord] = br.read_bits_lsb(3)? as u8;
            }
            if !cl_huff.build(&cl_lens) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    br.total_bytes_consumed(),
                ));
            }
            let mut lens = [0u8; 320];
            let total = hlit + hdist;
            let mut idx = 0usize;
            while idx < total {
                let sym = cl_huff.decode(&mut br).ok_or_else(|| {
                    Error::new(ErrorCode::InvalidSyntax, br.total_bytes_consumed())
                })?;
                if sym < 16 {
                    lens[idx] = sym as u8;
                    idx += 1;
                } else {
                    let (rep, fill) = if sym == 16 {
                        if idx == 0 {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                br.total_bytes_consumed(),
                            ));
                        }
                        let extra = br.read_bits_lsb(2)? as usize;
                        (3 + extra, lens[idx - 1])
                    } else if sym == 17 {
                        let extra = br.read_bits_lsb(3)? as usize;
                        (3 + extra, 0)
                    } else {
                        let extra = br.read_bits_lsb(7)? as usize;
                        (11 + extra, 0)
                    };
                    if idx + rep > total {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            br.total_bytes_consumed(),
                        ));
                    }
                    lens[idx..idx + rep].fill(fill);
                    idx += rep;
                }
            }
            if lens[256] == 0
                || !lit_huff.build(&lens[..hlit])
                || !dist_huff.build(&lens[hlit..total])
            {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    br.total_bytes_consumed(),
                ));
            }
        }

        loop {
            let sym = lit_huff
                .decode(&mut br)
                .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, br.total_bytes_consumed()))?;
            if sym < 256 {
                if out.len() >= max_out {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        br.total_bytes_consumed(),
                    ));
                }
                out.push(sym as u8);
            } else if sym == 256 {
                break;
            } else if sym <= 285 {
                let li = (sym - 257) as usize;
                let lex = br.read_bits_lsb(u32::from(DEFLATE_LEN_EXTRA[li]))?;
                let dsym = dist_huff.decode(&mut br).ok_or_else(|| {
                    Error::new(ErrorCode::InvalidSyntax, br.total_bytes_consumed())
                })? as usize;
                if dsym >= 30 {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        br.total_bytes_consumed(),
                    ));
                }
                let dex = br.read_bits_lsb(u32::from(DEFLATE_DIST_EXTRA[dsym]))?;
                let copy_len = usize::from(DEFLATE_LEN_BASE[li]) + lex as usize;
                let dist = usize::from(DEFLATE_DIST_BASE[dsym]) + dex as usize;
                if dist == 0 || dist > out.len() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        br.total_bytes_consumed(),
                    ));
                }
                if out.len().saturating_add(copy_len) > max_out {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        br.total_bytes_consumed(),
                    ));
                }
                let start = out.len();
                if dist == 1 {
                    let b = out[start - 1];
                    out.resize(start + copy_len, b);
                } else {
                    out.reserve(copy_len);
                    for i in 0..copy_len {
                        let b = out[start + i - dist];
                        out.push(b);
                    }
                }
            } else {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    br.total_bytes_consumed(),
                ));
            }
        }
    }

    br.align_to_byte_lsb();
    let mut adl = [0u8; 4];
    br.read_aligned_bytes_lsb(&mut adl)?;
    if u32::from_be_bytes(adl) != adler32(&out) {
        return Err(Error::new(
            ErrorCode::ChecksumMismatch,
            br.total_bytes_consumed(),
        ));
    }
    Ok(out)
}

#[inline]
const fn png_channels_for_color(color_type: u8) -> Option<(u8, bool)> {
    match color_type {
        0 => Some((1, true)),
        2 => Some((3, false)),
        3 => Some((1, false)),
        4 => Some((2, false)),
        6 => Some((4, false)),
        _ => None,
    }
}

#[inline]
const fn valid_png_color_depth(color_type: u8, bit_depth: u8) -> bool {
    match color_type {
        0 => matches!(bit_depth, 1 | 2 | 4 | 8 | 16),
        2 | 4 | 6 => matches!(bit_depth, 8 | 16),
        3 => matches!(bit_depth, 1 | 2 | 4 | 8),
        _ => false,
    }
}

/// Validates and projects a PNG byte stream (`\x89PNG\r\n\x1a\n`, chunk ordering, consecutive `IDAT`s,
/// CRC-32, Zlib/Deflate stream, Adler-32, and scanline filter headers) into `sink`.
pub fn parse_png_core(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    if input.len() < 33 || !input.starts_with(b"\x89PNG\r\n\x1a\n") {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
    }
    let mut pos = 8usize;
    let mut saw_ihdr = false;
    let mut saw_plte = false;
    let mut saw_iend = false;
    let mut in_idat = false;
    let mut after_idat = false;
    let mut idats: Vec<&[u8]> = Vec::new();

    let mut width = 0u32;
    let mut height = 0u32;
    let mut bit_depth = 0u8;
    let mut color_type = 0u8;
    let mut interlace = 0u8;
    let mut channels = 0u8;
    let mut stride = 0usize;

    while pos < input.len() {
        if saw_iend {
            return Err(Error::new(ErrorCode::InvalidSyntax, pos));
        }
        if input.len() - pos < 12 {
            return Err(Error::new(ErrorCode::UnexpectedEof, pos));
        }
        let clen_u32 = read_be32(input, pos)?;
        let ctype = &input[pos + 4..pos + 8];
        if in_idat && ctype != b"IDAT" {
            in_idat = false;
            after_idat = true;
        }
        if clen_u32 > 0x7FFF_FFFF {
            return Err(Error::new(ErrorCode::UnexpectedEof, pos));
        }
        let clen = clen_u32 as usize;
        let data_start = pos + 8;
        if input.len() - data_start < clen + 4 {
            return Err(Error::new(ErrorCode::UnexpectedEof, pos));
        }
        let data_end = data_start + clen;
        let crc_expected = read_be32(input, data_end)?;
        let crc_actual = crc32_ieee(&input[pos + 4..data_end]);
        if crc_actual != crc_expected {
            return Err(Error::new(ErrorCode::ChecksumMismatch, data_end));
        }

        if !saw_ihdr {
            if ctype != b"IHDR" || clen != 13 {
                return Err(Error::new(ErrorCode::InvalidSyntax, 8));
            }
            width = read_be32(input, data_start)?;
            height = read_be32(input, data_start + 4)?;
            bit_depth = input[data_start + 8];
            color_type = input[data_start + 9];
            let comp = input[data_start + 10];
            let filt = input[data_start + 11];
            interlace = input[data_start + 12];
            let Some((ch, _)) = png_channels_for_color(color_type) else {
                return Err(Error::new(ErrorCode::InvalidSyntax, 16));
            };
            channels = ch;
            if width == 0
                || height == 0
                || width > 32_768
                || height > 32_768
                || !valid_png_color_depth(color_type, bit_depth)
                || comp != 0
                || filt != 0
                || interlace > 1
            {
                return Err(Error::new(ErrorCode::InvalidSyntax, 16));
            }
            let row_bits = (width as usize) * (channels as usize) * (bit_depth as usize);
            stride = row_bits.div_ceil(8);
            saw_ihdr = true;
        } else if ctype == b"IHDR" {
            return Err(Error::new(ErrorCode::InvalidSyntax, pos));
        } else if ctype == b"PLTE" {
            if saw_plte || !idats.is_empty() || clen == 0 || clen > 768 || !clen.is_multiple_of(3) {
                return Err(Error::new(ErrorCode::InvalidSyntax, pos));
            }
            saw_plte = true;
        } else if ctype == b"tRNS" {
            if !idats.is_empty() {
                return Err(Error::new(ErrorCode::InvalidSyntax, pos));
            }
        } else if ctype == b"IDAT" {
            if after_idat {
                return Err(Error::new(ErrorCode::InvalidSyntax, pos));
            }
            in_idat = true;
            idats.push(&input[data_start..data_end]);
        } else if ctype == b"IEND" {
            if clen != 0 {
                return Err(Error::new(ErrorCode::InvalidSyntax, pos));
            }
            saw_iend = true;
        } else if (ctype[0] & 0x20) == 0 {
            return Err(Error::new(ErrorCode::InvalidSyntax, pos));
        }
        pos = data_end + 4;
    }

    if !saw_ihdr || !saw_iend || idats.is_empty() || (color_type == 3 && !saw_plte) {
        return Err(Error::new(ErrorCode::InvalidSyntax, input.len()));
    }

    let pixel_bits = (channels as usize) * (bit_depth as usize);
    const X0: [u32; 7] = [0, 4, 0, 2, 0, 1, 0];
    const DX: [u32; 7] = [8, 8, 4, 4, 2, 2, 1];
    const Y0: [u32; 7] = [0, 0, 4, 0, 2, 0, 1];
    const DY: [u32; 7] = [8, 8, 8, 4, 4, 2, 2];

    let expected_raw = if interlace == 0 {
        (height as usize)
            .checked_mul(1 + stride)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, 0))?
    } else {
        let mut total = 0usize;
        for pass in 0..7 {
            if width <= X0[pass] || height <= Y0[pass] {
                continue;
            }
            let pw = (width - X0[pass]).div_ceil(DX[pass]) as usize;
            let ph = (height - Y0[pass]).div_ceil(DY[pass]) as usize;
            let ps = (pw * pixel_bits).div_ceil(8);
            total = total
                .checked_add(ph * (1 + ps))
                .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, 0))?;
        }
        total
    };
    if expected_raw > (128 << 20) {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
    }

    let raw_scan = zlib_decompress_chunks(&idats, expected_raw)?;
    if raw_scan.len() != expected_raw {
        return Err(Error::new(ErrorCode::InvalidSyntax, input.len()));
    }
    if interlace == 0 {
        let row_bytes = 1 + stride;
        for y in 0..height as usize {
            if raw_scan[y * row_bytes] > 4 {
                return Err(Error::new(ErrorCode::InvalidSyntax, 0));
            }
        }
    } else {
        let mut roff = 0usize;
        for pass in 0..7 {
            if width <= X0[pass] || height <= Y0[pass] {
                continue;
            }
            let pw = (width - X0[pass]).div_ceil(DX[pass]) as usize;
            let ph = (height - Y0[pass]).div_ceil(DY[pass]) as usize;
            let ps = (pw * pixel_bits).div_ceil(8);
            let row_bytes = 1 + ps;
            for y in 0..ph {
                if raw_scan[roff + y * row_bytes] > 4 {
                    return Err(Error::new(ErrorCode::InvalidSyntax, 0));
                }
            }
            roff += ph * row_bytes;
        }
    }

    let obj = sink.begin_object()?;
    sink.on_key("width")?;
    sink.on_i64(i64::from(width))?;
    sink.on_key("height")?;
    sink.on_i64(i64::from(height))?;
    sink.on_key("bit_depth")?;
    sink.on_i64(i64::from(bit_depth))?;
    sink.on_key("color_type")?;
    sink.on_i64(i64::from(color_type))?;
    sink.end_object(obj, 4)
}

/// Validates and projects a Standard MIDI File (`MThd` + `MTrk` chunks) into `sink`.
pub fn parse_midi_core(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    if input.len() < 14 || &input[..4] != b"MThd" || read_be32(input, 4)? != 6 {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
    }
    let fmt = read_be16(input, 8)?;
    let ntrks = read_be16(input, 10)? as usize;
    let division = read_be16(input, 12)?;
    if fmt > 2 || division == 0 {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, 8));
    }
    let obj = sink.begin_object()?;
    sink.on_key("format")?;
    sink.on_i64(i64::from(fmt))?;
    sink.on_key("division")?;
    sink.on_i64(i64::from(division))?;
    sink.on_key("tracks")?;
    let arr = sink.begin_array()?;
    let mut pos = 14usize;
    for _ in 0..ntrks {
        if input.get(pos..pos + 4) != Some(b"MTrk") {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, pos));
        }
        let tlen = read_be32(input, pos + 4)? as usize;
        let tend = (pos + 8)
            .checked_add(tlen)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, pos))?;
        let slice = input
            .get(pos + 8..tend)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos + 8))?;
        sink.on_bytes(slice)?;
        pos = tend;
    }
    if pos != input.len() {
        return Err(Error::new(ErrorCode::TrailingBytes, pos));
    }
    sink.end_array(arr, ntrks as u32)?;
    sink.end_object(obj, 3)
}

/// Validates and projects a FLAC stream (`fLaC` + metadata blocks, `STREAMINFO` first) into `sink`.
pub fn parse_flac_core(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    if input.len() < 42 || &input[..4] != b"fLaC" {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
    }
    let mut pos = 4usize;
    let first_hdr = input[pos];
    if (first_hdr & 0x7F) != 0 || read_be24(input, pos + 1)? != 34 {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, pos));
    }
    let sr_ch_bps = read_be32(input, pos + 14)?;
    let sample_rate = sr_ch_bps >> 12;
    let channels = ((sr_ch_bps >> 9) & 0x7) + 1;
    let bps = ((sr_ch_bps >> 4) & 0x1F) + 1;
    if sample_rate == 0 {
        return Err(Error::new(ErrorCode::InvalidBinaryFrame, pos + 14));
    }
    loop {
        let hdr = *input
            .get(pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, pos))?;
        let is_last = (hdr & 0x80) != 0;
        let blen = read_be24(input, pos + 1)? as usize;
        let bend = (pos + 4)
            .checked_add(blen)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, pos))?;
        if bend > input.len() {
            return Err(Error::new(ErrorCode::UnexpectedEof, pos + 4));
        }
        pos = bend;
        if is_last {
            break;
        }
    }
    let obj = sink.begin_object()?;
    sink.on_key("sampleRate")?;
    sink.on_i64(i64::from(sample_rate))?;
    sink.on_key("channels")?;
    sink.on_i64(i64::from(channels))?;
    sink.on_key("bitsPerSample")?;
    sink.on_i64(i64::from(bps))?;
    sink.on_key("frames")?;
    sink.on_bytes(&input[pos..])?;
    sink.end_object(obj, 4)
}

/// Descriptor of one memory-mappable compacted object region slice (`[base_addr, base_addr + bytes.len())`).
#[derive(Clone, Copy, Debug)]
pub struct RegionSegment<'a> {
    /// Logical virtual base address recorded when the region was compacted.
    pub base_addr: u64,
    /// Byte offset inside `bytes` where compacted heap objects begin (after file header & root slot).
    pub data_start: usize,
    /// Effective byte end of compacted object data inside `bytes`.
    pub data_end: usize,
    /// Backing zero-copy buffer for this region.
    pub bytes: &'a [u8],
}

/// Validated `(region_index, byte_offset)` location of a heap object inside a [`CompactedRegionSet`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct RegionLoc {
    /// Index into `CompactedRegionSet::segments`.
    pub seg_idx: u16,
    /// 8-byte-aligned byte offset within that segment's `bytes`.
    pub offset: u32,
}

impl RegionLoc {
    /// Compact dense/hash key uniquely identifying this object across all segments in the set.
    #[inline(always)]
    pub const fn compact_key(self) -> u64 {
        ((self.seg_idx as u64) << 32) | ((self.offset >> 3) as u64)
    }
}

/// Classification of a 64-bit word inside a Lean compacted object region.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PtrOrScalar {
    /// Immediate unboxed scalar (`(raw & 1) == 1`, value `raw >> 1`).
    Scalar(u64),
    /// Relocated 8-byte-aligned heap object location.
    Heap(RegionLoc),
}

/// Decoded 8-byte `lean_object` header (`m_rc: i32, m_cs_sz: u16, m_other: u8, m_tag: u8`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CompactObjHeader {
    /// Compacted small-object byte size (`0` or `1` for big objects; unreliable for `>= 64 KiB` MPZ).
    pub cs_sz: u16,
    /// `num_objs` for constructors (`tag <= 243`) or `elem_size` for `LeanScalarArray`.
    pub other: u8,
    /// Object tag (`0..=243` constructor, `246` array, `248` sarray, `249` string, `250` mpz, ...).
    pub tag: u8,
}

/// Zero-copy multi-segment pointer-relocating reader for chained compacted object regions
/// (such as Lean 4.35 `[Foo.olean, Foo.olean.server, Foo.olean.private]`).
#[derive(Clone, Debug)]
pub struct CompactedRegionSet<'a> {
    segments: Vec<RegionSegment<'a>>,
}

impl<'a> CompactedRegionSet<'a> {
    /// Validates that all `segments` have 8-byte aligned bounds, `<= 4 GiB` segment lengths,
    /// and strictly non-overlapping `[base_addr, base_addr + data_end)` intervals.
    pub fn new(mut segments: Vec<RegionSegment<'a>>) -> Result<Self> {
        if segments.is_empty() || segments.len() > u16::MAX as usize {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
        }
        for seg in &segments {
            if (seg.base_addr & 7) != 0
                || seg.data_end < 8
                || seg.data_start > seg.data_end
                || seg.data_end > seg.bytes.len()
                || u32::try_from(seg.data_end).is_err()
                || seg.base_addr.checked_add(seg.data_end as u64).is_none()
            {
                return Err(Error::new(ErrorCode::InvalidBinaryFrame, seg.data_start));
            }
        }
        segments.sort_by_key(|s| s.base_addr);
        for i in 1..segments.len() {
            let prev = &segments[i - 1];
            let curr = &segments[i];
            let prev_end = prev
                .base_addr
                .checked_add(prev.data_end as u64)
                .ok_or_else(|| Error::new(ErrorCode::InvalidRegionPointer, 0))?;
            if prev_end > curr.base_addr {
                return Err(Error::new(ErrorCode::InvalidRegionPointer, i));
            }
        }
        Ok(Self { segments })
    }

    /// Classifies a 64-bit word as an unboxed scalar (`odd`) or validated heap [`RegionLoc`] (`even`).
    #[inline]
    pub fn classify(&self, raw: u64) -> Result<PtrOrScalar> {
        if (raw & 1) == 1 {
            return Ok(PtrOrScalar::Scalar(raw >> 1));
        }
        Ok(PtrOrScalar::Heap(self.resolve_ptr(raw)?))
    }

    /// Resolves an even 8-byte-aligned compacted virtual pointer `raw` to a bounds-checked [`RegionLoc`].
    #[inline]
    pub fn resolve_ptr(&self, raw: u64) -> Result<RegionLoc> {
        if (raw & 7) != 0 {
            return Err(Error::new(ErrorCode::InvalidRegionPointer, raw as usize));
        }
        let idx = match self.segments.len() {
            1 => 0,
            2 => usize::from(raw >= self.segments[1].base_addr),
            3 => {
                if raw >= self.segments[2].base_addr {
                    2
                } else {
                    usize::from(raw >= self.segments[1].base_addr)
                }
            }
            _ => {
                let p = self.segments.partition_point(|s| s.base_addr <= raw);
                if p == 0 {
                    return Err(Error::new(ErrorCode::InvalidRegionPointer, 0));
                }
                p - 1
            }
        };
        let seg = &self.segments[idx];
        if raw < seg.base_addr {
            return Err(Error::new(ErrorCode::InvalidRegionPointer, 0));
        }
        let off64 = raw - seg.base_addr;
        if off64 < seg.data_start as u64 || off64 > (seg.data_end - 8) as u64 {
            return Err(Error::new(ErrorCode::InvalidRegionPointer, off64 as usize));
        }
        Ok(RegionLoc {
            seg_idx: idx as u16,
            offset: off64 as u32,
        })
    }

    /// Unwraps single-field `LeanThunk` (`251`) or `LeanTask` (`252`) indirections if present.
    #[inline]
    pub fn resolve_deref(&self, mut raw: u64) -> Result<PtrOrScalar> {
        for _ in 0..8 {
            match self.classify(raw)? {
                PtrOrScalar::Scalar(s) => return Ok(PtrOrScalar::Scalar(s)),
                PtrOrScalar::Heap(loc) => {
                    let hdr = self.read_header(loc)?;
                    if hdr.tag == LEAN_TAG_THUNK || hdr.tag == LEAN_TAG_TASK {
                        let b = self.seg_bytes(loc);
                        let off = loc.offset as usize;
                        raw = read_le64(b, off + 8)?;
                    } else {
                        return Ok(PtrOrScalar::Heap(loc));
                    }
                }
            }
        }
        Err(Error::new(ErrorCode::CyclicRegionGraph, 0))
    }

    #[inline(always)]
    fn seg_bytes(&self, loc: RegionLoc) -> &'a [u8] {
        &self.segments[loc.seg_idx as usize].bytes[..self.segments[loc.seg_idx as usize].data_end]
    }

    /// Reads the 8-byte [`CompactObjHeader`] at `loc`.
    #[inline(always)]
    pub fn read_header(&self, loc: RegionLoc) -> Result<CompactObjHeader> {
        let b = self.seg_bytes(loc);
        let off = loc.offset as usize;
        let s = b
            .get(off..off + 8)
            .ok_or_else(|| Error::new(ErrorCode::InvalidRegionPointer, off))?;
        let cs_sz = u16::from_le_bytes([s[4], s[5]]);
        Ok(CompactObjHeader {
            cs_sz,
            other: s[6],
            tag: s[7],
        })
    }

    /// Decodes a constructor object (`tag <= 243`), returning `(tag, num_objs, ptr_table_bytes, scalar_tail_bytes)`.
    #[inline]
    pub fn read_ctor(&self, loc: RegionLoc) -> Result<(u8, usize, &'a [u8], &'a [u8])> {
        let hdr = self.read_header(loc)?;
        if hdr.tag > LEAN_MAX_CTOR_TAG {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        let b = self.seg_bytes(loc);
        let off = loc.offset as usize;
        let num_objs = hdr.other as usize;
        let ptrs_start = off + 8;
        let ptrs_end = ptrs_start
            .checked_add(num_objs * 8)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?;
        let obj_end = if hdr.cs_sz as usize >= 8 + num_objs * 8 {
            off.checked_add(hdr.cs_sz as usize)
                .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?
                .min(b.len())
        } else {
            ptrs_end
        };
        let ptrs = b
            .get(ptrs_start..ptrs_end)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, ptrs_start))?;
        let scalars = b
            .get(ptrs_end..obj_end)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, ptrs_end))?;
        Ok((hdr.tag, num_objs, ptrs, scalars))
    }

    /// Reads the `idx`-th 64-bit pointer slot from a constructor's `ptrs` slice (`num_objs * 8` bytes).
    #[inline(always)]
    pub fn ctor_slot(ptrs: &[u8], idx: usize) -> Result<u64> {
        read_le64(ptrs, idx * 8)
    }

    /// Decodes a `LeanArray` (`tag == 246`), returning `(elem_count, elem_ptrs_le_bytes)`.
    #[inline]
    pub fn read_array(&self, loc: RegionLoc) -> Result<(usize, &'a [u8])> {
        let hdr = self.read_header(loc)?;
        if hdr.tag != LEAN_TAG_ARRAY {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        let b = self.seg_bytes(loc);
        let off = loc.offset as usize;
        let len = usize::try_from(read_le64(b, off + 8)?)
            .map_err(|_| Error::new(ErrorCode::InvalidBinaryFrame, off + 8))?;
        let data_start = off + 24;
        let byte_len = len
            .checked_mul(8)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off + 8))?;
        let data_end = data_start
            .checked_add(byte_len)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, data_start))?;
        let slice = b
            .get(data_start..data_end)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, data_start))?;
        Ok((len, slice))
    }

    /// Decodes a `LeanString` (`tag == 249`), returning a zero-copy validated UTF-8 `&'a str`.
    #[inline]
    pub fn read_string(&self, loc: RegionLoc) -> Result<&'a str> {
        let hdr = self.read_header(loc)?;
        if hdr.tag != LEAN_TAG_STRING {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        let b = self.seg_bytes(loc);
        let off = loc.offset as usize;
        let sz_with_nul = usize::try_from(read_le64(b, off + 8)?)
            .map_err(|_| Error::new(ErrorCode::InvalidBinaryFrame, off + 8))?;
        if sz_with_nul == 0 {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, off + 8));
        }
        let str_len = sz_with_nul - 1;
        let data_start = off + 32;
        let data_end = data_start
            .checked_add(sz_with_nul)
            .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, data_start))?;
        let raw = b
            .get(data_start..data_end)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, data_start))?;
        if raw[str_len] != 0 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                data_start + str_len,
            ));
        }
        std::str::from_utf8(&raw[..str_len])
            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, data_start))
    }

    /// Decodes a `LeanMPZ` (`tag == 250`) into canonical little-endian `u32` limbs without trusting `m_cs_sz`.
    pub fn read_mpz_u32_limbs(&self, loc: RegionLoc, uses_gmp: bool) -> Result<(bool, Vec<u32>)> {
        let hdr = self.read_header(loc)?;
        if hdr.tag != LEAN_TAG_MPZ {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        let b = self.seg_bytes(loc);
        let off = loc.offset as usize;
        if uses_gmp {
            let mp_size = read_le_i32(b, off + 12)?;
            let neg = mp_size < 0;
            let nlimbs = mp_size.unsigned_abs() as usize;
            let data_start = off + 24;
            let data_end = data_start
                .checked_add(
                    nlimbs
                        .checked_mul(8)
                        .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?,
                )
                .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?;
            let raw = b
                .get(data_start..data_end)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, data_start))?;
            let mut out = Vec::with_capacity(nlimbs * 2);
            for &chunk in raw.as_chunks::<8>().0 {
                let v = u64::from_le_bytes(chunk);
                out.push(v as u32);
                out.push((v >> 32) as u32);
            }
            while out.last() == Some(&0) {
                out.pop();
            }
            Ok((neg && !out.is_empty(), out))
        } else {
            let sign_byte = *b
                .get(off + 8)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, off + 8))?;
            let neg = sign_byte != 0;
            let nlimbs = usize::try_from(read_le64(b, off + 16)?)
                .map_err(|_| Error::new(ErrorCode::InvalidBinaryFrame, off + 16))?;
            let data_start = off + 32;
            let data_end = data_start
                .checked_add(
                    nlimbs
                        .checked_mul(4)
                        .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?,
                )
                .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, off))?;
            let raw = b
                .get(data_start..data_end)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, data_start))?;
            let mut out = Vec::with_capacity(nlimbs);
            for &chunk in raw.as_chunks::<4>().0 {
                out.push(u32::from_le_bytes(chunk));
            }
            while out.last() == Some(&0) {
                out.pop();
            }
            Ok((neg && !out.is_empty(), out))
        }
    }
}

/// Projects any `ValueSink`-compatible core binary parser into a [`Document`].
pub fn build_binary_doc(
    input: &[u8],
    f: fn(&[u8], &mut crate::core::tape::TapeSink<'_>) -> Result<()>,
) -> Result<Document> {
    let mut doc = Document::new();
    let mut sink = crate::core::tape::TapeSink::new(&mut doc);
    f(input, &mut sink)?;
    if doc.nodes().is_empty() {
        doc.push_scalar(NodeKind::Null, 0, 0);
    }
    Ok(doc)
}
