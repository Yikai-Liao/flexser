// SPDX-License-Identifier: MIT

//! Domain-blind `ByteSet`, exact `16x16` nibble-LUT `Lut16`, 4-plane shared-load `BytePlan4`,
//! and leaf-kernel `fearless_simd` scanners (`M = 1` outside `core::prim`).

use fearless_simd::prelude::*;
use fearless_simd::{Level, Simd, dispatch, u8x16};

/// Immutable 256-bit set over all byte values `0x00..=0xFF` supporting `const` Boolean algebra.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(in crate::core) struct ByteSet([u64; 4]);

impl ByteSet {
    /// Empty byte set containing no bytes.
    pub(in crate::core) const EMPTY: Self = Self([0; 4]);

    /// Singleton set `{b}`.
    #[inline]
    #[must_use]
    pub(in crate::core) const fn byte(b: u8) -> Self {
        let mut w = [0_u64; 4];
        w[(b >> 6) as usize] = 1_u64 << (b & 63);
        Self(w)
    }

    /// Two-element set `{a, b}`.
    #[inline]
    #[must_use]
    pub(in crate::core) const fn two(a: u8, b: u8) -> Self {
        Self::byte(a).union(Self::byte(b))
    }

    /// Inclusive byte range `[lo..=hi]` (empty if `lo > hi`).
    #[must_use]
    pub(in crate::core) const fn range(lo: u8, hi: u8) -> Self {
        if lo > hi {
            return Self::EMPTY;
        }
        let mut w = [0_u64; 4];
        let mut b = lo as u16;
        while b <= hi as u16 {
            w[(b >> 6) as usize] |= 1_u64 << (b & 63);
            b += 1;
        }
        Self(w)
    }

    /// Set constructed from an arbitrary byte slice at `const` or runtime.
    #[must_use]
    pub(in crate::core) const fn from_bytes(bytes: &[u8]) -> Self {
        let mut w = [0_u64; 4];
        let mut i = 0;
        while i < bytes.len() {
            let b = bytes[i];
            w[(b >> 6) as usize] |= 1_u64 << (b & 63);
            i += 1;
        }
        Self(w)
    }

    /// Set union `self | other`.
    #[inline]
    #[must_use]
    pub(in crate::core) const fn union(self, other: Self) -> Self {
        Self([
            self.0[0] | other.0[0],
            self.0[1] | other.0[1],
            self.0[2] | other.0[2],
            self.0[3] | other.0[3],
        ])
    }

    /// Set complement over `0x00..=0xFF`.
    #[cfg_attr(
        not(test),
        expect(
            dead_code,
            reason = "Stratum 1 ByteSet Boolean complement consumed by core::wire ByteSet algebra in Proposal 0001"
        )
    )]
    #[inline]
    #[must_use]
    pub(in crate::core) const fn invert(self) -> Self {
        Self([!self.0[0], !self.0[1], !self.0[2], !self.0[3]])
    }

    /// Tests whether `b` is a member of `self` in `O(1)`.
    #[inline(always)]
    #[must_use]
    pub(in crate::core) const fn contains(&self, b: u8) -> bool {
        ((self.0[(b >> 6) as usize] >> (b & 63)) & 1) != 0
    }

    #[inline]
    const fn count(&self) -> u32 {
        self.0[0].count_ones()
            + self.0[1].count_ones()
            + self.0[2].count_ones()
            + self.0[3].count_ones()
    }
}

#[derive(Clone, Copy)]
enum LutStrategy {
    Empty,
    Full,
    Single(u8),
    Pair(u8, u8),
    BelowPlusTwo {
        limit: u8,
        a: u8,
        b: u8,
    },
    Nibble1 {
        lo: [u8; 16],
        hi: [u8; 16],
    },
    Nibble2 {
        lo_a: [u8; 16],
        hi_a: [u8; 16],
        lo_b: [u8; 16],
        hi_b: [u8; 16],
    },
}

/// Precompiled SIMD search/classification table for any 256-bit [`ByteSet`].
#[derive(Clone, Copy)]
pub(in crate::core) struct Lut16 {
    set: ByteSet,
    strat: LutStrategy,
}

const fn factor_nibble_planes(set: ByteSet) -> ([u8; 16], [u8; 16], [u8; 16], [u8; 16], usize) {
    let mut rows = [0_u16; 16];
    let mut hi = 0_usize;
    while hi < 16 {
        let mut mask = 0_u16;
        let mut lo = 0_usize;
        while lo < 16 {
            if set.contains(((hi << 4) | lo) as u8) {
                mask |= 1_u16 << lo;
            }
            lo += 1;
        }
        rows[hi] = mask;
        hi += 1;
    }

    let mut classes = [0_u16; 16];
    let mut num_classes = 0_usize;
    let mut row_class = [usize::MAX; 16];

    hi = 0;
    while hi < 16 {
        let r = rows[hi];
        if r != 0 {
            let mut found = usize::MAX;
            let mut c = 0_usize;
            while c < num_classes {
                if classes[c] == r {
                    found = c;
                    break;
                }
                c += 1;
            }
            if found == usize::MAX {
                classes[num_classes] = r;
                row_class[hi] = num_classes;
                num_classes += 1;
            } else {
                row_class[hi] = found;
            }
        }
        hi += 1;
    }

    let mut lo_a = [0_u8; 16];
    let mut hi_a = [0_u8; 16];
    let mut lo_b = [0_u8; 16];
    let mut hi_b = [0_u8; 16];

    hi = 0;
    while hi < 16 {
        let c = row_class[hi];
        if c < 8 {
            hi_a[hi] = 1_u8 << c;
        } else if c < 16 {
            hi_b[hi] = 1_u8 << (c - 8);
        }
        hi += 1;
    }

    let mut c = 0_usize;
    while c < num_classes {
        let r = classes[c];
        let mut lo = 0_usize;
        while lo < 16 {
            if ((r >> lo) & 1) != 0 {
                if c < 8 {
                    lo_a[lo] |= 1_u8 << c;
                } else {
                    lo_b[lo] |= 1_u8 << (c - 8);
                }
            }
            lo += 1;
        }
        c += 1;
    }

    (lo_a, hi_a, lo_b, hi_b, num_classes)
}

impl Lut16 {
    /// Compiles any [`ByteSet`] at `const` or runtime into an exact SIMD lookup representation.
    #[must_use]
    pub(in crate::core) const fn from_set(set: ByteSet) -> Self {
        let n = set.count();
        if n == 0 {
            return Self {
                set,
                strat: LutStrategy::Empty,
            };
        }
        if n == 256 {
            return Self {
                set,
                strat: LutStrategy::Full,
            };
        }
        if n <= 2 {
            let mut elems = [0_u8; 2];
            let mut k = 0_usize;
            let mut b = 0_u16;
            while b < 256 {
                if set.contains(b as u8) {
                    elems[k] = b as u8;
                    k += 1;
                }
                b += 1;
            }
            let strat = if n == 1 {
                LutStrategy::Single(elems[0])
            } else {
                LutStrategy::Pair(elems[0], elems[1])
            };
            return Self { set, strat };
        }

        // Detect `{x | x < limit} U {a, b}` (such as `< 0x20 | quote | backslash`).
        let mut prefix_len = 0_u16;
        while prefix_len < 256 && set.contains(prefix_len as u8) {
            prefix_len += 1;
        }
        if prefix_len >= 8 && prefix_len < 255 && n <= (prefix_len as u32) + 2 {
            let limit = prefix_len as u8;
            let mut extra = [0_u8; 2];
            let mut ek = 0_usize;
            let mut b = prefix_len;
            let mut ok = true;
            while b < 256 {
                if set.contains(b as u8) {
                    if ek < 2 {
                        extra[ek] = b as u8;
                        ek += 1;
                    } else {
                        ok = false;
                        break;
                    }
                }
                b += 1;
            }
            if ok {
                let a = if ek >= 1 { extra[0] } else { 0 };
                let b_val = if ek >= 2 { extra[1] } else { a };
                return Self {
                    set,
                    strat: LutStrategy::BelowPlusTwo { limit, a, b: b_val },
                };
            }
        }

        let (lo_a, hi_a, lo_b, hi_b, num_classes) = factor_nibble_planes(set);
        let strat = if num_classes <= 8 {
            LutStrategy::Nibble1 { lo: lo_a, hi: hi_a }
        } else {
            LutStrategy::Nibble2 {
                lo_a,
                hi_a,
                lo_b,
                hi_b,
            }
        };
        Self { set, strat }
    }

    /// Underlying [`ByteSet`].
    #[cfg_attr(
        not(test),
        expect(
            dead_code,
            reason = "Stratum 1 Lut16 set projection consumed by core::wire::ReadScan tail checks in Proposal 0001"
        )
    )]
    #[inline]
    #[must_use]
    pub(in crate::core) const fn set(&self) -> ByteSet {
        self.set
    }
}

/// Four-plane shared-load 64-byte SIMD classifier (`active_planes` bitmask `0b0001..=0b1111`).
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 4-plane 64B classifier consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[derive(Clone, Copy)]
pub(in crate::core) struct BytePlan4 {
    planes: [Lut16; 4],
}

impl BytePlan4 {
    /// Compiles four [`ByteSet`] planes into a shared-load 64-byte bitmask classifier.
    #[cfg_attr(
        not(test),
        expect(
            dead_code,
            reason = "Stratum 1 4-plane 64B compiler consumed by core::wire::ReadScan in Proposal 0001"
        )
    )]
    #[must_use]
    pub(in crate::core) const fn compile(sets: [ByteSet; 4]) -> Self {
        Self {
            planes: [
                Lut16::from_set(sets[0]),
                Lut16::from_set(sets[1]),
                Lut16::from_set(sets[2]),
                Lut16::from_set(sets[3]),
            ],
        }
    }
}

#[inline(always)]
fn eval_lut16<S: Simd>(simd: S, chunk: u8x16<S>, lut: &Lut16) -> u64 {
    match &lut.strat {
        LutStrategy::Empty => 0,
        LutStrategy::Full => 0xFFFF,
        LutStrategy::Single(b0) => chunk.simd_eq(u8x16::splat(simd, *b0)).to_bitmask(),
        LutStrategy::Pair(b0, b1) => (chunk.simd_eq(u8x16::splat(simd, *b0))
            | chunk.simd_eq(u8x16::splat(simd, *b1)))
        .to_bitmask(),
        LutStrategy::BelowPlusTwo { limit, a, b } => {
            let mut m =
                chunk.simd_lt(u8x16::splat(simd, *limit)) | chunk.simd_eq(u8x16::splat(simd, *a));
            if *b != *a {
                m |= chunk.simd_eq(u8x16::splat(simd, *b));
            }
            m.to_bitmask()
        }
        LutStrategy::Nibble1 { lo, hi } => {
            let v_0f = u8x16::splat(simd, 0x0F);
            let hit = u8x16::from_slice(simd, lo).swizzle_dyn_within_blocks(chunk & v_0f)
                & u8x16::from_slice(simd, hi).swizzle_dyn_within_blocks(chunk >> 4);
            (!hit.simd_eq(u8x16::splat(simd, 0))).to_bitmask()
        }
        LutStrategy::Nibble2 {
            lo_a,
            hi_a,
            lo_b,
            hi_b,
        } => {
            let v_0f = u8x16::splat(simd, 0x0F);
            let lo_n = chunk & v_0f;
            let hi_n = chunk >> 4;
            let hit_a = u8x16::from_slice(simd, lo_a).swizzle_dyn_within_blocks(lo_n)
                & u8x16::from_slice(simd, hi_a).swizzle_dyn_within_blocks(hi_n);
            let hit_b = u8x16::from_slice(simd, lo_b).swizzle_dyn_within_blocks(lo_n)
                & u8x16::from_slice(simd, hi_b).swizzle_dyn_within_blocks(hi_n);
            (!(hit_a | hit_b).simd_eq(u8x16::splat(simd, 0))).to_bitmask()
        }
    }
}

#[inline(always)]
fn masks64_4_simd<S: Simd>(
    simd: S,
    block: &[u8; 64],
    plan: &BytePlan4,
    active_planes: u8,
) -> [u64; 4] {
    let c0 = u8x16::from_slice(simd, &block[..16]);
    let c1 = u8x16::from_slice(simd, &block[16..32]);
    let c2 = u8x16::from_slice(simd, &block[32..48]);
    let c3 = u8x16::from_slice(simd, &block[48..64]);
    let mut out = [0_u64; 4];
    for (p, slot) in out.iter_mut().enumerate() {
        if ((active_planes >> p) & 1) != 0 {
            let lut = &plan.planes[p];
            *slot = eval_lut16(simd, c0, lut)
                | (eval_lut16(simd, c1, lut) << 16)
                | (eval_lut16(simd, c2, lut) << 32)
                | (eval_lut16(simd, c3, lut) << 48);
        }
    }
    out
}

#[inline(always)]
fn scan_single_simd<S: Simd>(simd: S, hay: &[u8], b0: u8) -> usize {
    let lanes = S::u8s::LEN;
    let v0 = S::u8s::splat(simd, b0);
    let mut off = 0_usize;
    while off + lanes <= hay.len() {
        let m = S::u8s::from_slice(simd, &hay[off..off + lanes])
            .simd_eq(v0)
            .to_bitmask();
        if m != 0 {
            return off + m.trailing_zeros() as usize;
        }
        off += lanes;
    }
    while off < hay.len() {
        if hay[off] == b0 {
            return off;
        }
        off += 1;
    }
    off
}

#[inline(always)]
fn scan_pair_simd<S: Simd>(simd: S, hay: &[u8], b0: u8, b1: u8) -> usize {
    let lanes = S::u8s::LEN;
    let v0 = S::u8s::splat(simd, b0);
    let v1 = S::u8s::splat(simd, b1);
    let mut off = 0_usize;
    while off + lanes <= hay.len() {
        let chunk = S::u8s::from_slice(simd, &hay[off..off + lanes]);
        let m = (chunk.simd_eq(v0) | chunk.simd_eq(v1)).to_bitmask();
        if m != 0 {
            return off + m.trailing_zeros() as usize;
        }
        off += lanes;
    }
    while off < hay.len() {
        let x = hay[off];
        if x == b0 || x == b1 {
            return off;
        }
        off += 1;
    }
    off
}

#[inline(always)]
fn scan_below_plus2_simd<S: Simd>(simd: S, hay: &[u8], limit: u8, a: u8, b: u8) -> usize {
    let lanes = S::u8s::LEN;
    let v_lim = S::u8s::splat(simd, limit);
    let va = S::u8s::splat(simd, a);
    let vb = S::u8s::splat(simd, b);
    let mut off = 0_usize;
    while off + lanes <= hay.len() {
        let chunk = S::u8s::from_slice(simd, &hay[off..off + lanes]);
        let m = (chunk.simd_lt(v_lim) | chunk.simd_eq(va) | chunk.simd_eq(vb)).to_bitmask();
        if m != 0 {
            return off + m.trailing_zeros() as usize;
        }
        off += lanes;
    }
    while off < hay.len() {
        let x = hay[off];
        if x < limit || x == a || x == b {
            return off;
        }
        off += 1;
    }
    off
}

#[inline(always)]
fn find_or_skip_simd<S: Simd>(simd: S, hay: &[u8], lut: &Lut16, invert: bool) -> usize {
    let mut off = 0_usize;
    while off + 16 <= hay.len() {
        let chunk = u8x16::from_slice(simd, &hay[off..off + 16]);
        let raw_m = eval_lut16(simd, chunk, lut);
        let m = if invert { raw_m ^ 0xFFFF } else { raw_m };
        if m != 0 {
            return off + m.trailing_zeros() as usize;
        }
        off += 16;
    }
    while off < hay.len() {
        if lut.set.contains(hay[off]) != invert {
            return off;
        }
        off += 1;
    }
    off
}

#[inline(never)]
fn find_or_skip_nibble(hay: &[u8], lut: &Lut16, invert: bool) -> usize {
    dispatch!(Level::new(), simd => find_or_skip_simd(simd, hay, lut, invert))
}

#[inline(always)]
fn find_seq_simd<S: Simd>(simd: S, hay: &[u8], needle: &[u8]) -> Option<usize> {
    let lanes = S::u8s::LEN;
    let first = needle[0];
    let last_idx = needle.len() - 1;
    let last = needle[last_idx];
    let limit = hay.len() - last_idx;
    let vf = S::u8s::splat(simd, first);
    let vl = S::u8s::splat(simd, last);
    let mut off = 0_usize;
    while off + lanes <= limit {
        let c_first = S::u8s::from_slice(simd, &hay[off..off + lanes]);
        let c_last = S::u8s::from_slice(simd, &hay[off + last_idx..off + last_idx + lanes]);
        let mut m = (c_first.simd_eq(vf) & c_last.simd_eq(vl)).to_bitmask();
        while m != 0 {
            let pos = off + m.trailing_zeros() as usize;
            if hay[pos..pos + needle.len()] == *needle {
                return Some(pos);
            }
            m &= m - 1;
        }
        off += lanes;
    }
    while off < limit {
        if hay[off] == first
            && hay[off + last_idx] == last
            && hay[off..off + needle.len()] == *needle
        {
            return Some(off);
        }
        off += 1;
    }
    None
}

#[inline(always)]
fn find_stop_with_witness_simd<S: Simd>(
    simd: S,
    bytes: &[u8],
    stop_lut: &Lut16,
    witness_lut: &Lut16,
) -> (usize, bool) {
    let mut off = 0_usize;
    let mut saw_witness = false;
    while off + 16 <= bytes.len() {
        let chunk = u8x16::from_slice(simd, &bytes[off..off + 16]);
        let stop_m = eval_lut16(simd, chunk, stop_lut);
        let wit_m = eval_lut16(simd, chunk, witness_lut);
        if stop_m != 0 {
            let hit = stop_m.trailing_zeros();
            if (wit_m & crate::core::prim::bit64::mask_before(hit)) != 0 {
                saw_witness = true;
            }
            return (off + hit as usize, saw_witness);
        }
        if wit_m != 0 {
            saw_witness = true;
        }
        off += 16;
    }
    while off < bytes.len() {
        let b = bytes[off];
        if stop_lut.set.contains(b) {
            break;
        }
        if witness_lut.set.contains(b) {
            saw_witness = true;
        }
        off += 1;
    }
    (off, saw_witness)
}

#[inline(always)]
fn validate_utf8_simd<S: Simd>(simd: S, bytes: &[u8]) -> core::result::Result<(), usize> {
    let lanes = S::u8s::LEN;
    let v_80 = S::u8s::splat(simd, 0x80);
    let mut off = 0_usize;
    while off + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[off..off + lanes]);
        if (!chunk.simd_lt(v_80)).to_bitmask() != 0 {
            return std::str::from_utf8(&bytes[off..])
                .map(|_| ())
                .map_err(|e| off + e.valid_up_to());
        }
        off += lanes;
    }
    while off < bytes.len() {
        if bytes[off] >= 0x80 {
            return std::str::from_utf8(&bytes[off..])
                .map(|_| ())
                .map_err(|e| off + e.valid_up_to());
        }
        off += 1;
    }
    Ok(())
}

/// Classifies up to 4 planes (`active_planes` bit `k` enables plane `k`) over a 64-byte block.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 4-plane 64B mask kernel consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[inline]
#[must_use]
pub(in crate::core) fn masks64_4(
    block: &[u8; 64],
    plan: &BytePlan4,
    active_planes: u8,
) -> [u64; 4] {
    dispatch!(Level::new(), simd => masks64_4_simd(simd, block, plan, active_planes))
}

#[inline(always)]
fn find_single(hay: &[u8], b0: u8) -> usize {
    if hay.len() < 16 {
        let mut i = 0_usize;
        while i < hay.len() {
            if hay[i] == b0 {
                return i;
            }
            i += 1;
        }
        return i;
    }
    dispatch!(Level::new(), simd => scan_single_simd(simd, hay, b0))
}

#[inline(always)]
fn find_pair(hay: &[u8], b0: u8, b1: u8) -> usize {
    if hay.len() < 16 {
        let mut i = 0_usize;
        while i < hay.len() {
            let x = hay[i];
            if x == b0 || x == b1 {
                return i;
            }
            i += 1;
        }
        return i;
    }
    dispatch!(Level::new(), simd => scan_pair_simd(simd, hay, b0, b1))
}

#[inline(always)]
fn find_below_plus2(hay: &[u8], limit: u8, a: u8, b: u8) -> usize {
    if hay.len() < 16 {
        let mut i = 0_usize;
        while i < hay.len() {
            let x = hay[i];
            if x < limit || x == a || x == b {
                return i;
            }
            i += 1;
        }
        return i;
    }
    dispatch!(Level::new(), simd => scan_below_plus2_simd(simd, hay, limit, a, b))
}

/// Returns the index of the first byte in `hay` belonging to `lut` (or `hay.len()` if none).
#[inline(always)]
#[must_use]
pub(in crate::core) fn find_in_set(hay: &[u8], lut: &Lut16) -> usize {
    match &lut.strat {
        LutStrategy::Empty => hay.len(),
        LutStrategy::Full => 0,
        LutStrategy::Single(b0) => find_single(hay, *b0),
        LutStrategy::Pair(b0, b1) => find_pair(hay, *b0, *b1),
        LutStrategy::BelowPlusTwo { limit, a, b } => find_below_plus2(hay, *limit, *a, *b),
        LutStrategy::Nibble1 { .. } | LutStrategy::Nibble2 { .. } => {
            if hay.len() < 16 {
                let mut i = 0_usize;
                while i < hay.len() {
                    if lut.set.contains(hay[i]) {
                        return i;
                    }
                    i += 1;
                }
                return i;
            }
            find_or_skip_nibble(hay, lut, false)
        }
    }
}

/// Returns the index of the first byte in `hay` NOT belonging to `lut` (or `hay.len()` if all).
#[inline(always)]
#[must_use]
pub(in crate::core) fn skip_in_set(hay: &[u8], lut: &Lut16) -> usize {
    let set = lut.set;
    let low_only = (set.0[1] | set.0[2] | set.0[3]) == 0;
    let mask0 = set.0[0];
    let prefix = hay.len().min(16);
    let mut i = 0_usize;
    if low_only {
        while i < prefix {
            let b = hay[i];
            if b >= 64 || ((mask0 >> b) & 1) == 0 {
                return i;
            }
            i += 1;
        }
    } else {
        while i < prefix {
            if !set.contains(hay[i]) {
                return i;
            }
            i += 1;
        }
    }
    if hay.len() <= 16 {
        return i;
    }
    16 + find_or_skip_nibble(&hay[16..], lut, true)
}

/// Finds the first occurrence of single-byte or multi-byte `needle` in `hay`.
#[inline]
#[must_use]
pub(in crate::core) fn find_seq(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() {
        return Some(0);
    }
    if hay.len() < needle.len() {
        return None;
    }
    let first = needle[0];
    if needle.len() == 1 {
        let lut = Lut16 {
            set: ByteSet::byte(first),
            strat: LutStrategy::Single(first),
        };
        let idx = find_in_set(hay, &lut);
        return (idx < hay.len()).then_some(idx);
    }
    let last_idx = needle.len() - 1;
    let last = needle[last_idx];
    let limit = hay.len() - last_idx;
    if limit < 16 {
        let mut off = 0_usize;
        while off < limit {
            if hay[off] == first
                && hay[off + last_idx] == last
                && hay[off..off + needle.len()] == *needle
            {
                return Some(off);
            }
            off += 1;
        }
        return None;
    }
    dispatch!(Level::new(), simd => find_seq_simd(simd, hay, needle))
}

/// Domain-blind two-plane search: advances to the first byte in `stop_lut` while recording whether
/// any byte in `witness_lut` occurred strictly before that stop position.
#[inline(always)]
#[must_use]
pub(in crate::core) fn find_stop_with_witness(
    bytes: &[u8],
    stop_lut: &Lut16,
    witness_lut: &Lut16,
) -> (usize, bool) {
    if bytes.len() < 16 {
        let mut i = 0_usize;
        let mut saw_witness = false;
        while i < bytes.len() {
            let b = bytes[i];
            if stop_lut.set.contains(b) {
                break;
            }
            if witness_lut.set.contains(b) {
                saw_witness = true;
            }
            i += 1;
        }
        return (i, saw_witness);
    }
    dispatch!(Level::new(), simd => find_stop_with_witness_simd(simd, bytes, stop_lut, witness_lut))
}

/// Validates `bytes` as strict RFC 3629 UTF-8, returning `Err(valid_up_to)` on malformed input.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 zero-DOM UTF-8 byte validator consumed by core::model::Validator in Proposal 0001"
    )
)]
#[inline]
pub(in crate::core) fn validate_utf8(bytes: &[u8]) -> core::result::Result<(), usize> {
    if bytes.len() < 32 {
        return std::str::from_utf8(bytes)
            .map(|_| ())
            .map_err(|e| e.valid_up_to());
    }
    dispatch!(Level::new(), simd => validate_utf8_simd(simd, bytes))
}

#[cfg(test)]
mod tests {
    use super::{
        BytePlan4, ByteSet, Lut16, find_in_set, find_seq, find_stop_with_witness, masks64_4,
        skip_in_set, validate_utf8,
    };

    #[test]
    fn lut16_is_exact_across_all_strategies_including_16_row_adversarial_sets() {
        let mut all_bytes = [0_u8; 256];
        for (i, slot) in all_bytes.iter_mut().enumerate() {
            *slot = i as u8;
        }

        // 16 distinct high-nibble rows (forces Nibble2 exact 2-pass factorization).
        let mut adv = ByteSet::EMPTY;
        for hi in 0..16_u8 {
            adv = adv.union(ByteSet::byte((hi << 4) | hi));
        }
        let sets = [
            ByteSet::EMPTY,
            ByteSet::EMPTY.invert(),
            ByteSet::byte(b'\n'),
            ByteSet::two(b'"', b'\\'),
            ByteSet::range(0x00, 0x1F).union(ByteSet::two(b'"', b'\\')),
            ByteSet::from_bytes(b" \t\r\n,:;{}[]"),
            adv,
        ];

        let plan = BytePlan4::compile([sets[2], sets[4], sets[5], sets[6]]);
        for b0 in 0..4 {
            let block: &[u8; 64] = all_bytes[b0 * 64..(b0 + 1) * 64].try_into().unwrap();
            let masks = masks64_4(block, &plan, 0b1111);
            for (pi, &set_idx) in [2_usize, 4, 5, 6].iter().enumerate() {
                let mut exp = 0_u64;
                for (lane, &byte) in block.iter().enumerate() {
                    if sets[set_idx].contains(byte) {
                        exp |= 1_u64 << lane;
                    }
                }
                assert_eq!(masks[pi], exp);
            }
        }

        for set in sets {
            let lut = Lut16::from_set(set);
            assert_eq!(lut.set(), set);
            let exp_find = all_bytes
                .iter()
                .position(|&b| set.contains(b))
                .unwrap_or(256);
            let exp_skip = all_bytes
                .iter()
                .position(|&b| !set.contains(b))
                .unwrap_or(256);
            assert_eq!(find_in_set(&all_bytes, &lut), exp_find);
            assert_eq!(skip_in_set(&all_bytes, &lut), exp_skip);
        }

        assert_eq!(
            find_seq(b"0123456789abcdef0123456789]]>tail", b"]]>"),
            Some(26)
        );
        assert_eq!(
            validate_utf8(b"pure ascii 64-byte vector sweep 0123456789abcdef0123456789abcd"),
            Ok(())
        );
        assert_eq!(validate_utf8(b"bad \xFF byte"), Err(4));

        let sl = Lut16::from_set(ByteSet::byte(b'<'));
        let wl = Lut16::from_set(ByteSet::two(b'&', b'\r'));
        let hay = b"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdefa&b<tag>";
        assert_eq!(find_stop_with_witness(hay, &sl, &wl), (67, true));
    }
}
