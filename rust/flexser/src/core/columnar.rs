// SPDX-License-Identifier: MIT

//! Zero-copy 8-byte aligned Little-Endian columnar binary frame (`ColumnFrameWriter` /
//! `ColumnFrameReader`) for `mmap`-ready environment and proof blob storage.

use crate::core::error::{Error, ErrorCode, Result};

const FRAME_HEAD_BYTES: usize = 16;
const DIR_ENTRY_BYTES: usize = 24;

/// Appends named/tagged byte and `u32` columns into a single 8-byte aligned binary image.
#[derive(Debug, Default)]
pub struct ColumnFrameWriter {
    sections: Vec<(u32, u32, Vec<u8>)>,
}

impl ColumnFrameWriter {
    /// Creates an empty columnar frame writer.
    #[inline]
    pub fn new() -> Self {
        Self {
            sections: Vec::new(),
        }
    }

    /// Adds a raw byte section (`tag`, element `count`, `payload`).
    pub fn add_bytes_section(&mut self, tag: u32, count: u32, payload: Vec<u8>) {
        self.sections.push((tag, count, payload));
    }

    /// Encodes a `u32` column in canonical Little-Endian order.
    pub fn add_u32_column(&mut self, tag: u32, values: &[u32]) {
        let mut bytes = Vec::with_capacity(values.len() * 4);
        for &v in values {
            bytes.extend_from_slice(&v.to_le_bytes());
        }
        self.sections.push((tag, values.len() as u32, bytes));
    }

    /// Adds a variable-length byte payload column together with its `count + 1` sentinel `u32` offsets column.
    pub fn add_varbytes_columns(
        &mut self,
        payload_tag: u32,
        offsets_tag: u32,
        records: &[&[u8]],
    ) -> Result<()> {
        let total: usize = records.iter().map(|r| r.len()).sum();
        let _ =
            u32::try_from(total).map_err(|_| Error::new(ErrorCode::InvalidColumnarFrame, total))?;
        let mut payload = Vec::with_capacity(total);
        let mut offsets = Vec::with_capacity(records.len() + 1);
        for rec in records {
            offsets.push(payload.len() as u32);
            payload.extend_from_slice(rec);
        }
        offsets.push(payload.len() as u32);
        self.add_bytes_section(payload_tag, records.len() as u32, payload);
        self.add_u32_column(offsets_tag, &offsets);
        Ok(())
    }

    /// Finalizes the complete binary image prefixed with `magic` and `version`.
    pub fn finish(self, magic: [u8; 4], version: u32) -> Vec<u8> {
        let sec_count = self.sections.len();
        let dir_bytes = sec_count * DIR_ENTRY_BYTES;
        let mut data_offset = (FRAME_HEAD_BYTES + dir_bytes + 7) & !7;
        let mut directory = Vec::with_capacity(dir_bytes);

        for (tag, count, payload) in &self.sections {
            directory.extend_from_slice(&tag.to_le_bytes());
            directory.extend_from_slice(&count.to_le_bytes());
            directory.extend_from_slice(&(data_offset as u64).to_le_bytes());
            directory.extend_from_slice(&(payload.len() as u64).to_le_bytes());
            data_offset = (data_offset + payload.len() + 7) & !7;
        }

        let mut out = Vec::with_capacity(data_offset);
        out.extend_from_slice(&magic);
        out.extend_from_slice(&version.to_le_bytes());
        out.extend_from_slice(&(sec_count as u32).to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&directory);
        while (out.len() & 7) != 0 {
            out.push(0);
        }
        for (_, _, payload) in self.sections {
            out.extend_from_slice(&payload);
            while (out.len() & 7) != 0 {
                out.push(0);
            }
        }
        out
    }
}

/// Bounds-checked zero-copy reader over a binary columnar frame (`&[u8]` or `mmap`).
#[derive(Clone, Copy, Debug)]
pub struct ColumnFrameReader<'a> {
    buf: &'a [u8],
    version: u32,
    section_count: usize,
}

/// Metadata + zero-copy byte slice of one section in a [`ColumnFrameReader`].
#[derive(Clone, Copy, Debug)]
pub struct SectionView<'a> {
    /// Application-defined column tag.
    pub tag: u32,
    /// Logical element count recorded by the writer.
    pub count: u32,
    /// Zero-copy slice into the backing buffer.
    pub bytes: &'a [u8],
}

impl<'a> SectionView<'a> {
    /// Reads the `idx`-th Little-Endian `u32` from this column in O(1) with bounds checking.
    #[inline(always)]
    pub fn read_u32(&self, idx: usize) -> Result<u32> {
        let start = idx
            .checked_mul(4)
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, 0))?;
        let slice = self
            .bytes
            .get(start..start + 4)
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, start))?;
        let mut arr = [0u8; 4];
        arr.copy_from_slice(slice);
        Ok(u32::from_le_bytes(arr))
    }

    /// Returns the `idx`-th variable-length byte slice in O(1) using a `count + 1` sentinel `offsets` column.
    #[inline]
    pub fn slice_by_offsets(&self, offsets: &SectionView<'_>, idx: usize) -> Result<&'a [u8]> {
        if idx >= self.count as usize || offsets.count as usize != (self.count as usize) + 1 {
            return Err(Error::new(ErrorCode::InvalidColumnarFrame, idx));
        }
        let start = offsets.read_u32(idx)? as usize;
        let end = offsets.read_u32(idx + 1)? as usize;
        if start > end || end > self.bytes.len() {
            return Err(Error::new(ErrorCode::InvalidColumnarFrame, start));
        }
        Ok(&self.bytes[start..end])
    }

    /// Decodes the entire column into a `Vec<u32>` verifying exact `count * 4` byte length.
    pub fn decode_u32_vec(&self) -> Result<Vec<u32>> {
        let expected = (self.count as usize)
            .checked_mul(4)
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, 0))?;
        if self.bytes.len() != expected {
            return Err(Error::new(
                ErrorCode::InvalidColumnarFrame,
                self.bytes.len(),
            ));
        }
        let mut out = Vec::with_capacity(self.count as usize);
        for &chunk in self.bytes.as_chunks::<4>().0 {
            out.push(u32::from_le_bytes(chunk));
        }
        Ok(out)
    }
}

impl<'a> ColumnFrameReader<'a> {
    /// Validates the header + entire section directory up front (untrusted input safe).
    pub fn open(buf: &'a [u8], expected_magic: [u8; 4]) -> Result<Self> {
        if buf.len() < FRAME_HEAD_BYTES || buf[..4] != expected_magic {
            return Err(Error::new(ErrorCode::InvalidColumnarFrame, 0));
        }
        let version = read_u32_at(buf, 4)?;
        let section_count = read_u32_at(buf, 8)? as usize;
        let dir_end = section_count
            .checked_mul(DIR_ENTRY_BYTES)
            .and_then(|n| n.checked_add(FRAME_HEAD_BYTES))
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, 8))?;
        if dir_end > buf.len() {
            return Err(Error::new(ErrorCode::InvalidColumnarFrame, 8));
        }
        let reader = Self {
            buf,
            version,
            section_count,
        };
        for i in 0..section_count {
            let _ = reader.section_at(i)?;
        }
        Ok(reader)
    }

    /// Format version stored in the frame header.
    #[inline(always)]
    pub const fn version(&self) -> u32 {
        self.version
    }

    /// Number of sections in the frame.
    #[inline(always)]
    pub const fn section_count(&self) -> usize {
        self.section_count
    }

    /// Retrieves the `idx`-th section in O(1) verifying byte range bounds.
    pub fn section_at(&self, idx: usize) -> Result<SectionView<'a>> {
        if idx >= self.section_count {
            return Err(Error::new(ErrorCode::InvalidColumnarFrame, idx));
        }
        let base = FRAME_HEAD_BYTES + idx * DIR_ENTRY_BYTES;
        let tag = read_u32_at(self.buf, base)?;
        let count = read_u32_at(self.buf, base + 4)?;
        let offset = usize::try_from(read_u64_at(self.buf, base + 8)?)
            .map_err(|_| Error::new(ErrorCode::InvalidColumnarFrame, base + 8))?;
        let len = usize::try_from(read_u64_at(self.buf, base + 16)?)
            .map_err(|_| Error::new(ErrorCode::InvalidColumnarFrame, base + 16))?;
        let end = offset
            .checked_add(len)
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, base + 16))?;
        let bytes = self
            .buf
            .get(offset..end)
            .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, offset))?;
        Ok(SectionView { tag, count, bytes })
    }

    /// Finds the first section matching `tag`.
    pub fn section_by_tag(&self, tag: u32) -> Result<SectionView<'a>> {
        for i in 0..self.section_count {
            let sec = self.section_at(i)?;
            if sec.tag == tag {
                return Ok(sec);
            }
        }
        Err(Error::new(ErrorCode::InvalidColumnarFrame, 0))
    }
}

#[inline(always)]
fn read_u32_at(buf: &[u8], pos: usize) -> Result<u32> {
    let s = buf
        .get(pos..pos + 4)
        .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, pos))?;
    let mut a = [0u8; 4];
    a.copy_from_slice(s);
    Ok(u32::from_le_bytes(a))
}

#[inline(always)]
fn read_u64_at(buf: &[u8], pos: usize) -> Result<u64> {
    let s = buf
        .get(pos..pos + 8)
        .ok_or_else(|| Error::new(ErrorCode::InvalidColumnarFrame, pos))?;
    let mut a = [0u8; 8];
    a.copy_from_slice(s);
    Ok(u64::from_le_bytes(a))
}
