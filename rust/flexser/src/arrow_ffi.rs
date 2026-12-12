// SPDX-License-Identifier: MIT

//! Internal C-ABI mechanics for Apache Arrow C Data Interface (`ArrowSchema` + `ArrowArray`),
//! isolated from `#[forbid(unsafe_code)] pub mod core;` with explicit `// SAFETY:` invariants.

use std::ffi::{CStr, CString, c_char, c_void};
use std::ptr;

use crate::core::columnar::{ColumnBuffer, ColumnView, NamedColumn, RecordBatchView, StructBatch};
use crate::core::error::{Error, ErrorCode, Result};

/// Standard ABI-stable Apache Arrow C Data Interface schema descriptor.
#[repr(C)]
pub struct ArrowSchema {
    /// Null-terminated type format string (`"+s"`, `"l"`, `"g"`, `"u"`, ...).
    pub format: *const c_char,
    /// Optional null-terminated field name.
    pub name: *const c_char,
    /// Optional binary metadata key-value pairs.
    pub metadata: *const c_char,
    /// Bitmask of `ARROW_FLAG_*`.
    pub flags: i64,
    /// Number of child schemas.
    pub n_children: i64,
    /// Pointer to `n_children` child `*mut ArrowSchema` pointers.
    pub children: *mut *mut ArrowSchema,
    /// Optional dictionary schema.
    pub dictionary: *mut ArrowSchema,
    /// Mandatory producer release callback (`None` marks released).
    pub release: Option<unsafe extern "C" fn(*mut ArrowSchema)>,
    /// Opaque producer-owned allocation pointer.
    pub private_data: *mut c_void,
}

impl Default for ArrowSchema {
    fn default() -> Self {
        Self {
            format: ptr::null(),
            name: ptr::null(),
            metadata: ptr::null(),
            flags: 0,
            n_children: 0,
            children: ptr::null_mut(),
            dictionary: ptr::null_mut(),
            release: None,
            private_data: ptr::null_mut(),
        }
    }
}

/// Standard ABI-stable Apache Arrow C Data Interface array descriptor.
#[repr(C)]
pub struct ArrowArray {
    /// Logical element/row count.
    pub length: i64,
    /// Null count (`0` for non-null columns).
    pub null_count: i64,
    /// Logical starting element offset.
    pub offset: i64,
    /// Number of buffers in `buffers`.
    pub n_buffers: i64,
    /// Number of child arrays in `children`.
    pub n_children: i64,
    /// Pointer to `n_buffers` raw buffer pointers.
    pub buffers: *mut *const c_void,
    /// Pointer to `n_children` child `*mut ArrowArray` pointers.
    pub children: *mut *mut ArrowArray,
    /// Optional dictionary array.
    pub dictionary: *mut ArrowArray,
    /// Mandatory producer release callback (`None` marks released).
    pub release: Option<unsafe extern "C" fn(*mut ArrowArray)>,
    /// Opaque producer-owned allocation pointer.
    pub private_data: *mut c_void,
}

impl Default for ArrowArray {
    fn default() -> Self {
        Self {
            length: 0,
            null_count: 0,
            offset: 0,
            n_buffers: 0,
            n_children: 0,
            buffers: ptr::null_mut(),
            children: ptr::null_mut(),
            dictionary: ptr::null_mut(),
            release: None,
            private_data: ptr::null_mut(),
        }
    }
}

/// RAII owner invoking [`ArrowSchema::release`] on drop.
pub struct ScopedArrowSchema(pub ArrowSchema);

impl Drop for ScopedArrowSchema {
    fn drop(&mut self) {
        if let Some(rel) = self.0.release {
            // SAFETY: `self.0` owns an unreleased `ArrowSchema` adhering to the C Data Interface.
            unsafe { rel(&mut self.0) };
        }
    }
}

/// RAII owner invoking [`ArrowArray::release`] on drop.
pub struct ScopedArrowArray(pub ArrowArray);

impl Drop for ScopedArrowArray {
    fn drop(&mut self) {
        if let Some(rel) = self.0.release {
            // SAFETY: `self.0` owns an unreleased `ArrowArray` adhering to the C Data Interface.
            unsafe { rel(&mut self.0) };
        }
    }
}

struct SchemaHolder {
    _names: Box<[CString]>,
    child_vals: Box<[ArrowSchema]>,
    child_ptrs: Box<[*mut ArrowSchema]>,
}

struct ArrayHolder {
    _columns: Vec<NamedColumn>,
    root_bufs: [*const c_void; 1],
    _child_bufs: Box<[[*const c_void; 3]]>,
    child_vals: Box<[ArrowArray]>,
    child_ptrs: Box<[*mut ArrowArray]>,
}

unsafe extern "C" fn noop_release_schema(s: *mut ArrowSchema) {
    if !s.is_null() {
        // SAFETY: `s` was verified non-null and points to a child `ArrowSchema`.
        unsafe { (*s).release = None };
    }
}

unsafe extern "C" fn release_root_schema(s: *mut ArrowSchema) {
    if s.is_null() {
        return;
    }
    // SAFETY: `s` was allocated by `export_batch_to_c` with `SchemaHolder` in `private_data`.
    unsafe {
        if (*s).release.is_none() {
            return;
        }
        for i in 0..((*s).n_children.max(0) as usize) {
            let ch = *(*s).children.add(i);
            if !ch.is_null()
                && let Some(r) = (*ch).release
            {
                r(ch);
            }
        }
        if !(*s).private_data.is_null() {
            drop(Box::from_raw((*s).private_data as *mut SchemaHolder));
            (*s).private_data = ptr::null_mut();
        }
        (*s).release = None;
    }
}

unsafe extern "C" fn noop_release_array(a: *mut ArrowArray) {
    if !a.is_null() {
        // SAFETY: `a` was verified non-null and points to a child `ArrowArray`.
        unsafe { (*a).release = None };
    }
}

unsafe extern "C" fn release_root_array(a: *mut ArrowArray) {
    if a.is_null() {
        return;
    }
    // SAFETY: `a` was allocated by `export_batch_to_c` with `ArrayHolder` in `private_data`.
    unsafe {
        if (*a).release.is_none() {
            return;
        }
        for i in 0..((*a).n_children.max(0) as usize) {
            let ch = *(*a).children.add(i);
            if !ch.is_null()
                && let Some(r) = (*ch).release
            {
                r(ch);
            }
        }
        if !(*a).private_data.is_null() {
            drop(Box::from_raw((*a).private_data as *mut ArrayHolder));
            (*a).private_data = ptr::null_mut();
        }
        (*a).release = None;
    }
}

pub(crate) fn export_batch_to_c(batch: StructBatch) -> (ScopedArrowSchema, ScopedArrowArray) {
    let (nrows, cols) = batch.into_parts();
    let n = cols.len();
    let names: Box<[CString]> = cols
        .iter()
        .map(|c| CString::new(c.name.as_str()).expect("NUL-free name"))
        .collect();
    let child_s_vals: Box<[ArrowSchema]> = cols
        .iter()
        .enumerate()
        .map(|(i, c)| ArrowSchema {
            format: c.buffer.arrow_format_cstr().as_ptr() as *const c_char,
            name: names[i].as_ptr(),
            release: Some(noop_release_schema),
            ..ArrowSchema::default()
        })
        .collect();
    let mut sh = Box::new(SchemaHolder {
        _names: names,
        child_vals: child_s_vals,
        child_ptrs: vec![ptr::null_mut(); n].into_boxed_slice(),
    });
    for i in 0..n {
        sh.child_ptrs[i] = &mut sh.child_vals[i];
    }
    let sh_raw = Box::into_raw(sh);
    // SAFETY: `sh_raw` is a valid heap-pinned `SchemaHolder` owned until `release_root_schema`.
    let schema = unsafe {
        ArrowSchema {
            format: c"+s".as_ptr(),
            name: c"".as_ptr(),
            n_children: n as i64,
            children: if n > 0 {
                (*sh_raw).child_ptrs.as_mut_ptr()
            } else {
                ptr::null_mut()
            },
            release: Some(release_root_schema),
            private_data: sh_raw as *mut c_void,
            ..ArrowSchema::default()
        }
    };

    let mut child_bufs: Box<[[*const c_void; 3]]> = vec![[ptr::null(); 3]; n].into_boxed_slice();
    let mut child_a_vals: Box<[ArrowArray]> = (0..n).map(|_| ArrowArray::default()).collect();
    for (i, c) in cols.iter().enumerate() {
        let nb: i64 = match &c.buffer {
            ColumnBuffer::Int64(v) => {
                child_bufs[i] = [ptr::null(), v.as_ptr() as *const c_void, ptr::null()];
                2
            }
            ColumnBuffer::Float64(v) => {
                child_bufs[i] = [ptr::null(), v.as_ptr() as *const c_void, ptr::null()];
                2
            }
            ColumnBuffer::Utf8 { offsets, data } => {
                child_bufs[i] = [
                    ptr::null(),
                    offsets.as_ptr() as *const c_void,
                    data.as_ptr() as *const c_void,
                ];
                3
            }
        };
        child_a_vals[i] = ArrowArray {
            length: nrows as i64,
            n_buffers: nb,
            buffers: child_bufs[i].as_mut_ptr(),
            release: Some(noop_release_array),
            ..ArrowArray::default()
        };
    }
    let mut ah = Box::new(ArrayHolder {
        _columns: cols,
        root_bufs: [ptr::null()],
        _child_bufs: child_bufs,
        child_vals: child_a_vals,
        child_ptrs: vec![ptr::null_mut(); n].into_boxed_slice(),
    });
    for i in 0..n {
        ah.child_ptrs[i] = &mut ah.child_vals[i];
    }
    let ah_raw = Box::into_raw(ah);
    // SAFETY: `ah_raw` is a valid heap-pinned `ArrayHolder` owned until `release_root_array`.
    let array = unsafe {
        ArrowArray {
            length: nrows as i64,
            n_buffers: 1,
            buffers: (*ah_raw).root_bufs.as_mut_ptr(),
            n_children: n as i64,
            children: if n > 0 {
                (*ah_raw).child_ptrs.as_mut_ptr()
            } else {
                ptr::null_mut()
            },
            release: Some(release_root_array),
            private_data: ah_raw as *mut c_void,
            ..ArrowArray::default()
        }
    };
    (ScopedArrowSchema(schema), ScopedArrowArray(array))
}

pub(crate) unsafe fn import_batch_view_from_c<'a>(
    schema: &'a ArrowSchema,
    array: &'a ArrowArray,
) -> Result<RecordBatchView<'a>> {
    if schema.release.is_none() || array.release.is_none() {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "released ArrowSchema or ArrowArray",
        ));
    }
    // SAFETY: `schema.format` was checked non-null and is a C string per Arrow C Data Interface.
    if schema.format.is_null() || unsafe { CStr::from_ptr(schema.format) } != c"+s" {
        return Err(Error::new(
            ErrorCode::TypeMismatch,
            0,
            "expected Arrow struct format '+s'",
        ));
    }
    if schema.n_children < 0
        || schema.n_children != array.n_children
        || array.length < 0
        || array.offset < 0
        || array.null_count < 0
    {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "invalid Arrow root metadata",
        ));
    }
    let ncols = schema.n_children as usize;
    if ncols > 0 && (schema.children.is_null() || array.children.is_null()) {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "null Arrow children pointer",
        ));
    }
    let (nrows, root_off) = (array.length as usize, array.offset as usize);
    let mut cols = Vec::with_capacity(ncols);

    for ci in 0..ncols {
        // SAFETY: `children` is non-null and `ci < ncols` matches `n_children`.
        let (csp, cap) = unsafe { (*schema.children.add(ci), *array.children.add(ci)) };
        if csp.is_null() || cap.is_null() {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                ci,
                "null child ArrowSchema/Array",
            ));
        }
        // SAFETY: `csp` and `cap` were checked non-null above.
        let (cs, ca) = unsafe { (&*csp, &*cap) };
        if cs.release.is_none()
            || ca.release.is_none()
            || cs.format.is_null()
            || cs.name.is_null()
            || ca.length < 0
            || ca.offset < 0
            || ca.length < array.length
            || (array.offset as u64) > ((ca.length - array.length) as u64)
        {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                ci,
                "invalid child Arrow bounds",
            ));
        }
        if ca.null_count != 0 {
            return Err(Error::new(
                ErrorCode::TypeMismatch,
                ci,
                "null values in non-null view",
            ));
        }
        // SAFETY: `cs.name` and `cs.format` were checked non-null above.
        let (name_c, fmt) = unsafe {
            (
                CStr::from_ptr(cs.name),
                CStr::from_ptr(cs.format).to_bytes(),
            )
        };
        let name = name_c
            .to_str()
            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, ci, "non-UTF8 field name"))?;
        let eff_off = root_off
            .checked_add(ca.offset as usize)
            .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, ci, "offset overflow"))?;
        let need_end = eff_off
            .checked_add(nrows)
            .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, ci, "length overflow"))?;

        let view = match fmt {
            b"l" => {
                if ca.n_buffers != 2 || ca.buffers.is_null() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "bad 'l' buffers"));
                }
                // SAFETY: `ca.buffers` has `n_buffers == 2`.
                let p = unsafe { *ca.buffers.add(1) } as *const i64;
                if need_end > 0 && (p.is_null() || !p.is_aligned()) {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "bad i64 ptr"));
                }
                let slice = if nrows == 0 {
                    &[]
                } else {
                    // SAFETY: `p` is non-null, aligned, and covers `eff_off..eff_off + nrows`.
                    unsafe { std::slice::from_raw_parts(p.add(eff_off), nrows) }
                };
                ColumnView::Int64(slice)
            }
            b"g" => {
                if ca.n_buffers != 2 || ca.buffers.is_null() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "bad 'g' buffers"));
                }
                // SAFETY: `ca.buffers` has `n_buffers == 2`.
                let p = unsafe { *ca.buffers.add(1) } as *const f64;
                if need_end > 0 && (p.is_null() || !p.is_aligned()) {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "bad f64 ptr"));
                }
                let slice = if nrows == 0 {
                    &[]
                } else {
                    // SAFETY: `p` is non-null, aligned, and covers `eff_off..eff_off + nrows`.
                    unsafe { std::slice::from_raw_parts(p.add(eff_off), nrows) }
                };
                ColumnView::Float64(slice)
            }
            b"u" => {
                if ca.n_buffers != 3 || ca.buffers.is_null() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "bad 'u' buffers"));
                }
                // SAFETY: `ca.buffers` has `n_buffers == 3`.
                let (op, dp) = unsafe {
                    (
                        *ca.buffers.add(1) as *const i32,
                        *ca.buffers.add(2) as *const u8,
                    )
                };
                if op.is_null() || !op.is_aligned() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        ci,
                        "bad UTF-8 offsets",
                    ));
                }
                // SAFETY: `op` is non-null, aligned, and covers `nrows + 1` offsets at `eff_off`.
                let offs = unsafe { std::slice::from_raw_parts(op.add(eff_off), nrows + 1) };
                if offs[0] < 0 || offs.windows(2).any(|w| w[1] < w[0]) {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        ci,
                        "non-monotonic offsets",
                    ));
                }
                let byte_end = *offs.last().unwrap_or(&0) as usize;
                if byte_end > 0 && dp.is_null() {
                    return Err(Error::new(ErrorCode::InvalidSyntax, ci, "null UTF-8 data"));
                }
                let data = if byte_end == 0 {
                    &[]
                } else {
                    // SAFETY: `dp` is non-null and covers `byte_end` bytes.
                    unsafe { std::slice::from_raw_parts(dp, byte_end) }
                };
                if let Err(e) = std::str::from_utf8(&data[offs[0] as usize..byte_end]) {
                    return Err(Error::new(
                        ErrorCode::InvalidUtf8,
                        ci + e.valid_up_to(),
                        "invalid UTF-8",
                    ));
                }
                ColumnView::Utf8 {
                    offsets: offs,
                    data,
                }
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::TypeMismatch,
                    ci,
                    "unsupported Arrow child format",
                ));
            }
        };
        cols.push((name, view));
    }
    Ok(RecordBatchView::new(nrows, cols))
}
