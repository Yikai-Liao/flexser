// SPDX-License-Identifier: MIT

//! Total Boolean algebra over `GF(2)^64`: cumulative XOR parity, carry-propagating
//! odd-run follower clearing, bit-index range masks, and set-bit iteration.

/// Computes cumulative inclusive prefix-XOR over `edges`, XORed with incoming `*carry`
/// (`0` or `u64::MAX`), and updates `*carry` to `0` or `u64::MAX` from bit 63.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 GF(2)^64 quote-parity kernel consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[inline]
#[must_use]
pub(in crate::core) fn prefix_xor64(edges: u64, carry: &mut u64) -> u64 {
    let mut x = edges;
    x ^= x << 1;
    x ^= x << 2;
    x ^= x << 4;
    x ^= x << 8;
    x ^= x << 16;
    x ^= x << 32;
    let out = x ^ *carry;
    *carry = 0_u64.wrapping_sub(out >> 63);
    out
}

/// Clears every bit in `targets` whose position is immediately preceded by an odd number of
/// consecutive `1` bits in `marks`, propagating parity carry (`0` or `1`) across 64-bit words.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 escape-parity kernel consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[inline]
#[must_use]
pub(in crate::core) fn clear_odd_preceded64(targets: u64, marks: u64, odd_carry: &mut u64) -> u64 {
    const EVEN_BITS: u64 = 0x5555_5555_5555_5555;
    const ODD_BITS: u64 = 0xAAAA_AAAA_AAAA_AAAA;

    let c_in = *odd_carry & 1;
    let a = marks | EVEN_BITS;
    let b = !marks & EVEN_BITS;
    let (s1, o1) = a.overflowing_add(b);
    let (sum, o2) = s1.overflowing_add(c_in);
    *odd_carry = u64::from(o1 | o2);
    let odd_followers = sum ^ marks ^ ODD_BITS;
    targets & !odd_followers
}

/// Returns a mask with bits `[0..bit)` set (`0` when `bit == 0`, `u64::MAX` when `bit >= 64`).
#[inline]
#[must_use]
pub(in crate::core) const fn mask_before(bit: u32) -> u64 {
    if bit == 0 {
        0
    } else if bit >= 64 {
        u64::MAX
    } else {
        (1_u64 << bit) - 1
    }
}

/// Returns a mask with bits `[bit..64)` set (`u64::MAX` when `bit == 0`, `0` when `bit >= 64`).
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 suffix bitmask helper consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[inline]
#[must_use]
pub(in crate::core) const fn mask_from(bit: u32) -> u64 {
    !mask_before(bit)
}

/// Branch-light ascending iterator over set bit indices (`0..64`) of a `u64` bitmask.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 set-bit iterator consumed by core::wire::ReadScan in Proposal 0001"
    )
)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(in crate::core) struct SetBits64(pub(in crate::core) u64);

impl Iterator for SetBits64 {
    type Item = u32;

    #[inline]
    fn next(&mut self) -> Option<u32> {
        let m = self.0;
        if m == 0 {
            return None;
        }
        let bit = m.trailing_zeros();
        self.0 = m & (m - 1);
        Some(bit)
    }
}

#[cfg(test)]
mod tests {
    use super::{SetBits64, clear_odd_preceded64, mask_before, mask_from, prefix_xor64};

    #[test]
    fn prefix_xor_and_range_masks_preserve_algebraic_identities() {
        for b in 0..=65 {
            assert_eq!(mask_before(b) ^ mask_from(b), u64::MAX);
            assert_eq!(mask_before(b) & mask_from(b), 0);
        }
        let mut carry = 0;
        let p0 = prefix_xor64(0b0100_1001_0010, &mut carry);
        assert_eq!(p0, 0b0011_1000_1110);
        assert_eq!(carry, 0);
        let p1 = prefix_xor64(1_u64 << 63, &mut carry);
        assert_eq!(p1, 1_u64 << 63);
        assert_eq!(carry, u64::MAX);
        let p2 = prefix_xor64(1, &mut carry);
        assert_eq!(p2, 0);
        assert_eq!(carry, 0);
    }

    #[test]
    fn clear_odd_preceded_matches_serial_automaton_across_boundaries() {
        let mut rng: u64 = 0x243F_6A88_85A3_08D3;
        let mut next_u64 = || {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            rng
        };

        let mut samples = vec![
            (0_u64, 0_u64),
            (u64::MAX, u64::MAX),
            (u64::MAX, 1_u64 << 63),
            (u64::MAX, 0b0000_1110),
        ];
        for _ in 0..2048 {
            samples.push((next_u64(), next_u64() & next_u64()));
        }

        let mut word_carry = 0_u64;
        let mut ref_odd = false;
        for (targets, marks) in samples {
            let got = clear_odd_preceded64(targets, marks, &mut word_carry);
            let mut expected = 0_u64;
            for i in 0..64 {
                if ((targets >> i) & 1) != 0 && !ref_odd {
                    expected |= 1_u64 << i;
                }
                if ((marks >> i) & 1) != 0 {
                    ref_odd = !ref_odd;
                } else {
                    ref_odd = false;
                }
            }
            assert_eq!(got, expected);
            assert_eq!(word_carry != 0, ref_odd);
        }

        let collected: Vec<u32> = SetBits64(0b1010_0001).collect();
        assert_eq!(collected, vec![0, 5, 7]);
    }
}
