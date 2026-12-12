// SPDX-License-Identifier: MIT

//! Domain-blind fixed-width slice extraction and endian integer decoding.

/// Byte order for fixed-width multi-byte integer conversion.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(in crate::core) enum Endian {
    /// Little-endian byte order.
    Little,
    /// Network / big-endian byte order.
    Big,
}

/// Copies `N` bytes starting at `src[at..at + N]` without panicking on short input.
#[inline]
#[must_use]
pub(in crate::core) fn read_array<const N: usize>(src: &[u8], at: usize) -> Option<[u8; N]> {
    let end = at.checked_add(N)?;
    src.get(at..end)?.try_into().ok()
}

/// Reads an unsigned 16-bit integer from `src[at..at + 2]` in `endian` order.
#[inline]
#[must_use]
pub(in crate::core) fn read_u16(src: &[u8], at: usize, endian: Endian) -> Option<u16> {
    let b = read_array::<2>(src, at)?;
    Some(match endian {
        Endian::Little => u16::from_le_bytes(b),
        Endian::Big => u16::from_be_bytes(b),
    })
}

/// Reads an unsigned 32-bit integer from `src[at..at + 4]` in `endian` order.
#[inline]
#[must_use]
pub(in crate::core) fn read_u32(src: &[u8], at: usize, endian: Endian) -> Option<u32> {
    let b = read_array::<4>(src, at)?;
    Some(match endian {
        Endian::Little => u32::from_le_bytes(b),
        Endian::Big => u32::from_be_bytes(b),
    })
}

/// Reads an unsigned 64-bit integer from `src[at..at + 8]` in `endian` order.
#[inline]
#[must_use]
pub(in crate::core) fn read_u64(src: &[u8], at: usize, endian: Endian) -> Option<u64> {
    let b = read_array::<8>(src, at)?;
    Some(match endian {
        Endian::Little => u64::from_le_bytes(b),
        Endian::Big => u64::from_be_bytes(b),
    })
}

#[cfg(test)]
mod tests {
    use super::{Endian, read_array, read_u16, read_u32, read_u64};

    #[test]
    fn endian_reads_handle_bounds_and_byte_order() {
        let buf = [0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0];
        assert_eq!(read_array::<3>(&buf, 6), None);
        assert_eq!(read_u16(&buf, 0, Endian::Big), Some(0x1234));
        assert_eq!(read_u16(&buf, 0, Endian::Little), Some(0x3412));
        assert_eq!(read_u32(&buf, 0, Endian::Big), Some(0x1234_5678));
        assert_eq!(read_u64(&buf, 0, Endian::Big), Some(0x1234_5678_9ABC_DEF0));
    }
}
