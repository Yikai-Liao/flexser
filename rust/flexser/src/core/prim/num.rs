// SPDX-License-Identifier: MIT

//! Domain-blind integer, floating-point, and civil-calendar conversions (Hinnant 1970-01-01 epoch).

/// Positional integer radix.
#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(in crate::core) enum Radix {
    /// Base 2 (`0`..=`1`).
    Bin = 2,
    /// Base 8 (`0`..=`7`).
    Oct = 8,
    /// Base 10 (`0`..=`9`).
    Dec = 10,
    /// Base 16 (`0`..=`9`, `a`..=`f`, `A`..=`F`).
    Hex = 16,
}

/// Exact parsed integer value without intermediate heap allocation.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(in crate::core) enum ParsedNum {
    /// Signed 64-bit integer.
    I64(i64),
    /// Unsigned 64-bit integer (`> i64::MAX`).
    U64(u64),
}

/// Parses a signed or unsigned integer in `radix`, optionally permitting interior single `_` separators.
pub(in crate::core) fn parse_int(
    bytes: &[u8],
    radix: Radix,
    allow_underscore: bool,
) -> Option<ParsedNum> {
    if bytes.is_empty() {
        return None;
    }
    let (neg, digits) = match bytes[0] {
        b'-' => (true, &bytes[1..]),
        b'+' => (false, &bytes[1..]),
        _ => (false, bytes),
    };
    if digits.is_empty() || digits[0] == b'_' || digits[digits.len() - 1] == b'_' {
        return None;
    }
    let base = u64::from(radix as u8);
    let mut acc = 0_u64;
    let mut prev_us = false;
    for &b in digits {
        if allow_underscore && b == b'_' {
            if prev_us {
                return None;
            }
            prev_us = true;
            continue;
        }
        prev_us = false;
        let d = match b {
            b'0'..=b'9' => b - b'0',
            b'a'..=b'f' => b - b'a' + 10,
            b'A'..=b'F' => b - b'A' + 10,
            _ => return None,
        };
        if u64::from(d) >= base {
            return None;
        }
        acc = acc.checked_mul(base)?.checked_add(u64::from(d))?;
    }
    if neg {
        if acc <= 9_223_372_036_854_775_807 {
            Some(ParsedNum::I64(-(acc as i64)))
        } else if acc == 9_223_372_036_854_775_808 {
            Some(ParsedNum::I64(i64::MIN))
        } else {
            None
        }
    } else if acc <= i64::MAX as u64 {
        Some(ParsedNum::I64(acc as i64))
    } else {
        Some(ParsedNum::U64(acc))
    }
}

/// Parses an arbitrary-width integer in `radix` into IEEE-754 `f64` (exact single rounding up to
/// 64 bits, overflowing cleanly to `f64` magnitude above `u64::MAX` for ECMA-51 wide hex literals).
pub(in crate::core) fn parse_radix_f64(
    bytes: &[u8],
    radix: Radix,
    allow_underscore: bool,
) -> Option<f64> {
    if let Some(exact) = parse_int(bytes, radix, allow_underscore) {
        return Some(match exact {
            ParsedNum::I64(v) => v as f64,
            ParsedNum::U64(v) => v as f64,
        });
    }
    if bytes.is_empty() {
        return None;
    }
    let (neg, digits) = match bytes[0] {
        b'-' => (true, &bytes[1..]),
        b'+' => (false, &bytes[1..]),
        _ => (false, bytes),
    };
    if digits.is_empty() || digits[0] == b'_' || digits[digits.len() - 1] == b'_' {
        return None;
    }
    let base = radix as u8;
    let base_f = f64::from(base);
    let mut acc = 0.0_f64;
    let mut prev_us = false;
    for &b in digits {
        if allow_underscore && b == b'_' {
            if prev_us {
                return None;
            }
            prev_us = true;
            continue;
        }
        prev_us = false;
        let d = match b {
            b'0'..=b'9' => b - b'0',
            b'a'..=b'f' => b - b'a' + 10,
            b'A'..=b'F' => b - b'A' + 10,
            _ => return None,
        };
        if d >= base {
            return None;
        }
        acc = acc * base_f + f64::from(d);
    }
    Some(if neg { -acc } else { acc })
}

/// Parses an IEEE-754 `f64` from ASCII `bytes`, optionally stripping valid interior single `_` separators.
pub(in crate::core) fn parse_f64(bytes: &[u8], allow_underscore: bool) -> Option<f64> {
    if bytes.is_empty() {
        return None;
    }
    if !allow_underscore || !bytes.contains(&b'_') {
        return std::str::from_utf8(bytes).ok()?.parse::<f64>().ok();
    }
    let mut stack = [0_u8; 128];
    let mut out_len = 0_usize;
    for (i, &b) in bytes.iter().enumerate() {
        if b == b'_' {
            if i == 0
                || i + 1 == bytes.len()
                || !bytes[i - 1].is_ascii_digit()
                || !bytes[i + 1].is_ascii_digit()
            {
                return None;
            }
            continue;
        }
        if out_len >= stack.len() {
            return None;
        }
        stack[out_len] = b;
        out_len += 1;
    }
    std::str::from_utf8(&stack[..out_len])
        .ok()?
        .parse::<f64>()
        .ok()
}

/// Formats `val` in base-10 ASCII into `buf` without heap allocation.
#[inline]
#[must_use]
pub(in crate::core) fn format_u64(mut val: u64, buf: &mut [u8; 24]) -> &[u8] {
    if val == 0 {
        buf[23] = b'0';
        return &buf[23..];
    }
    let mut i = 24_usize;
    while val > 0 {
        i -= 1;
        buf[i] = b'0' + (val % 10) as u8;
        val /= 10;
    }
    &buf[i..]
}

/// Formats signed `val` in base-10 ASCII into `buf` without heap allocation.
#[inline]
#[must_use]
pub(in crate::core) fn format_i64(val: i64, buf: &mut [u8; 24]) -> &[u8] {
    let neg = val < 0;
    let mag = val.unsigned_abs();
    let digits = format_u64(mag, buf).len();
    let start = 24 - digits;
    if neg {
        buf[start - 1] = b'-';
        &buf[start - 1..]
    } else {
        &buf[start..]
    }
}

/// Converts a Gregorian `(year, month, day)` date to days since `1970-01-01` (Hinnant algorithm),
/// returning `None` for out-of-range months or invalid leap-year days.
#[must_use]
pub(in crate::core) const fn ymd_to_epoch_days(year: i16, month: u8, day: u8) -> Option<i32> {
    if month < 1 || month > 12 || day < 1 {
        return None;
    }
    let is_leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    let max_day = match month {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 => {
            if is_leap {
                29
            } else {
                28
            }
        }
        _ => return None,
    };
    if day > max_day {
        return None;
    }
    let y = (year as i32) - if month <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u32;
    let m = month as u32;
    let doy = (153 * (if m > 2 { m - 3 } else { m + 9 }) + 2) / 5 + (day as u32) - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    Some(era * 146_097 + (doe as i32) - 719_468)
}

/// Converts days since `1970-01-01` back into Gregorian `(year, month, day)`.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 calendar inverse consumed by core::model::TemporalVal formatting in Proposal 0001"
    )
)]
#[must_use]
pub(in crate::core) const fn epoch_days_to_ymd(days: i32) -> (i16, u8, u8) {
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u32;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = (yoe as i32) + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = y + if m <= 2 { 1 } else { 0 };
    (year as i16, m as u8, d as u8)
}

#[cfg(test)]
mod tests {
    use super::{
        ParsedNum, Radix, epoch_days_to_ymd, format_i64, format_u64, parse_f64, parse_int,
        ymd_to_epoch_days,
    };

    #[test]
    fn numbers_and_hinnant_calendar_roundtrip() {
        assert_eq!(
            parse_int(b"-9223372036854775808", Radix::Dec, false),
            Some(ParsedNum::I64(i64::MIN))
        );
        assert_eq!(
            parse_int(b"18446744073709551615", Radix::Dec, false),
            Some(ParsedNum::U64(u64::MAX))
        );
        assert_eq!(
            parse_int(b"dead_beef", Radix::Hex, true),
            Some(ParsedNum::I64(0xDEAD_BEEF))
        );
        assert_eq!(parse_int(b"1__2", Radix::Dec, true), None);
        assert_eq!(parse_f64(b"1_000.25", true), Some(1000.25));
        assert_eq!(parse_f64(b"1_.5", true), None);

        let mut buf = [0_u8; 24];
        assert_eq!(format_i64(i64::MIN, &mut buf), b"-9223372036854775808");
        assert_eq!(format_u64(0, &mut buf), b"0");

        assert_eq!(ymd_to_epoch_days(1970, 1, 1), Some(0));
        assert_eq!(ymd_to_epoch_days(2024, 2, 29), Some(19_782));
        assert_eq!(ymd_to_epoch_days(2023, 2, 29), None);
        assert_eq!(epoch_days_to_ymd(19_782), (2024, 2, 29));
    }
}
