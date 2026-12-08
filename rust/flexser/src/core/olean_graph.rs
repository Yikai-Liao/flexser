// SPDX-License-Identifier: MIT

//! Zero-copy Lean 4 `.olean` (`v1`, `v2`, `v3`, and chained 3-part `.olean`/`.server`/`.private`)
//! compacted object-graph engine built over [`CompactedRegionSet`].

use std::collections::HashSet;

use crate::core::binary_stream::{
    CompactedRegionSet, PtrOrScalar, RegionLoc, RegionSegment, read_le32, read_le64,
};
use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::ValueSink;

/// Parsed `.olean` file header (`v1` 64B, `v2` 88B, or `v3` 96B+sections).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OleanHeader {
    /// Header format version (`1`, `2`, or `3`).
    pub version: u8,
    /// `true` if `LeanMPZ` bignums use GMP limb framing (`flags & 1 != 0`).
    pub uses_gmp: bool,
    /// Lean toolchain version string (empty in `v1`).
    pub lean_version: String,
    /// 40-char build git commit hash.
    pub githash: String,
    /// Virtual base address at which byte `0` of this file was compacted.
    pub base_addr: u64,
    /// File byte offset of the 8-byte root pointer slot.
    pub root_slot_offset: usize,
    /// End offset of the compacted object section in this file.
    pub data_end: usize,
}

/// Fast magic predicate for Lean 4 `.olean` (`v1`, `v2`, `v3`) buffers.
#[inline]
pub fn is_olean_bytes(bytes: &[u8]) -> bool {
    (bytes.len() >= 96 && &bytes[..5] == b"olean" && matches!(bytes[5], 2 | 3))
        || (bytes.len() >= 72 && bytes.starts_with(b"oleanfile!!!!!!!"))
}

/// Parses and validates the header of a single `.olean` part.
pub fn parse_olean_header(bytes: &[u8]) -> Result<OleanHeader> {
    if bytes.len() >= 96 && &bytes[..5] == b"olean" {
        let version = bytes[5];
        let flags = bytes[6];
        let uses_gmp = (flags & 1) != 0;
        let lean_version = trim_nul_ascii(&bytes[7..40]);
        let githash = trim_nul_ascii(&bytes[40..80]);
        let base_addr = read_le64(bytes, 80)?;
        match version {
            2 => Ok(OleanHeader {
                version,
                uses_gmp,
                lean_version,
                githash,
                base_addr,
                root_slot_offset: 88,
                data_end: bytes.len(),
            }),
            3 => {
                if bytes.len() < 104 {
                    return Err(Error::new(ErrorCode::UnexpectedEof, 88));
                }
                let data_size = usize::try_from(read_le64(bytes, 88)?)
                    .map_err(|_| Error::new(ErrorCode::InvalidBinaryFrame, 88))?;
                let data_end = 96usize
                    .checked_add(data_size)
                    .ok_or_else(|| Error::new(ErrorCode::InvalidBinaryFrame, 88))?;
                if data_end > bytes.len() || data_size < 8 {
                    return Err(Error::new(ErrorCode::UnexpectedEof, 96));
                }
                Ok(OleanHeader {
                    version,
                    uses_gmp,
                    lean_version,
                    githash,
                    base_addr,
                    root_slot_offset: 96,
                    data_end,
                })
            }
            _ => Err(Error::new(ErrorCode::InvalidBinaryFrame, 5)),
        }
    } else if bytes.len() >= 72 && bytes.starts_with(b"oleanfile!!!!!!!") {
        let githash = trim_nul_ascii(&bytes[16..56]);
        let base_addr = read_le64(bytes, 56)?;
        Ok(OleanHeader {
            version: 1,
            uses_gmp: true,
            lean_version: String::new(),
            githash,
            base_addr,
            root_slot_offset: 64,
            data_end: bytes.len(),
        })
    } else {
        Err(Error::new(ErrorCode::InvalidBinaryFrame, 0))
    }
}

fn trim_nul_ascii(raw: &[u8]) -> String {
    let end = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
    String::from_utf8_lossy(&raw[..end]).into_owned()
}

/// Zero-copy representation of a `Nat` value inside an `.olean` region.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum OleanNat {
    /// Unboxed 63-bit immediate scalar `(raw >> 1)`.
    Small(u64),
    /// Multi-precision non-negative integer in canonical little-endian `u32` limbs.
    Big(Vec<u32>),
}

impl OleanNat {
    /// Converts to `u32` if in range.
    #[inline]
    pub fn to_u32(&self) -> Result<u32> {
        match self {
            Self::Small(v) => {
                u32::try_from(*v).map_err(|_| Error::new(ErrorCode::InvalidNumber, 0))
            }
            Self::Big(limbs) => match limbs.as_slice() {
                [] => Ok(0),
                [x] => Ok(*x),
                _ => Err(Error::new(ErrorCode::InvalidNumber, 0)),
            },
        }
    }

    /// Converts to `u64` if in range.
    #[inline]
    pub fn to_u64(&self) -> Option<u64> {
        match self {
            Self::Small(v) => Some(*v),
            Self::Big(limbs) => match limbs.as_slice() {
                [] => Some(0),
                [lo] => Some(u64::from(*lo)),
                [lo, hi] => Some(u64::from(*lo) | (u64::from(*hi) << 32)),
                _ => None,
            },
        }
    }
}

/// Module import entry from `ModuleData.imports`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OleanImport {
    /// Raw pointer to `module : Name`.
    pub module_name_ptr: u64,
    /// `true` if `runtimeOnly` (`import` skipped by kernel).
    pub runtime_only: bool,
    /// `true` if `import all` was specified.
    pub import_all: bool,
}

/// Reducibility hints on a `DefinitionVal`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OleanHints {
    /// `ReducibilityHints.opaque`.
    Opaque,
    /// `ReducibilityHints.abbrev`.
    Abbrev,
    /// `ReducibilityHints.regular(height)`.
    Regular(u32),
}

/// Definition safety classification on `DefinitionVal`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OleanSafety {
    /// `DefinitionSafety.unsafe`.
    Unsafe,
    /// `DefinitionSafety.safe`.
    Safe,
    /// `DefinitionSafety.partial`.
    Partial,
}

/// Quotient primitive kind on `QuotVal`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OleanQuotKind {
    /// `Quot`.
    Type,
    /// `Quot.mk`.
    Ctor,
    /// `Quot.lift`.
    Lift,
    /// `Quot.ind`.
    Ind,
}

/// Uninterpreted `RecursorRule` pointers (`ctor`, `nfields`, `rhs`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OleanRecRule {
    /// Constructor `Name` pointer.
    pub ctor_name_ptr: u64,
    /// Number of constructor fields (excluding inductive parameters).
    pub nfields: u32,
    /// Reduction RHS `Expr` pointer.
    pub rhs_expr_ptr: u64,
}

/// Variant payload of a `ConstantInfo` entry in `ModuleData.constants`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OleanConstKind {
    /// `ConstantInfo.axiomInfo`.
    Axiom {
        /// Whether marked `unsafe`.
        is_unsafe: bool,
    },
    /// `ConstantInfo.defnInfo`.
    Def {
        /// Body `Expr` pointer.
        value_ptr: u64,
        /// Kernel delta-unfolding hint.
        hints: OleanHints,
        /// Safety mode.
        safety: OleanSafety,
        /// `List Name` pointer of mutual block members.
        all_list_ptr: u64,
    },
    /// `ConstantInfo.thmInfo` (`value_ptr` kept lazy for zero-retention proof streaming!).
    Theorem {
        /// Proof `Expr` pointer (decoded lazily inside worker overlay).
        value_ptr: u64,
        /// `List Name` pointer of mutual block members.
        all_list_ptr: u64,
    },
    /// `ConstantInfo.opaqueInfo`.
    Opaque {
        /// Body `Expr` pointer.
        value_ptr: u64,
        /// Whether marked `unsafe`.
        is_unsafe: bool,
        /// `List Name` pointer of mutual block members.
        all_list_ptr: u64,
    },
    /// `ConstantInfo.quotInfo`.
    Quot {
        /// Quotient primitive tag.
        kind: OleanQuotKind,
    },
    /// `ConstantInfo.inductInfo`.
    Inductive {
        /// Number of uniform parameters.
        num_params: u32,
        /// Number of indices.
        num_indices: u32,
        /// `List Name` pointer of all mutual inductives in this block.
        all_list_ptr: u64,
        /// `List Name` pointer of constructors belonging to this inductive.
        ctors_list_ptr: u64,
        /// Number of nested auxiliary inductives.
        num_nested: u32,
        /// Recursive flag.
        is_rec: bool,
        /// Unsafe flag.
        is_unsafe: bool,
        /// Reflexive flag.
        is_reflexive: bool,
    },
    /// `ConstantInfo.ctorInfo`.
    Constructor {
        /// Parent inductive `Name` pointer.
        induct_name_ptr: u64,
        /// 0-based constructor index.
        cidx: u32,
        /// Number of inductive parameters.
        num_params: u32,
        /// Number of constructor fields.
        num_fields: u32,
        /// Unsafe flag.
        is_unsafe: bool,
    },
    /// `ConstantInfo.recInfo`.
    Recursor {
        /// `List Name` pointer of mutual inductives.
        all_list_ptr: u64,
        /// Number of parameters.
        num_params: u32,
        /// Number of indices.
        num_indices: u32,
        /// Number of motives.
        num_motives: u32,
        /// Number of minor premises.
        num_minors: u32,
        /// `List RecursorRule` pointer.
        rules_list_ptr: u64,
        /// K-like reduction flag.
        k: bool,
        /// Unsafe flag.
        is_unsafe: bool,
    },
}

/// Zero-copy header of a single `ConstantInfo` declaration.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OleanConstEntry {
    /// Constant `Name` pointer.
    pub name_ptr: u64,
    /// `List Name` pointer for universe parameters.
    pub level_params_list_ptr: u64,
    /// Type `Expr` pointer.
    pub type_ptr: u64,
    /// Specific declaration variant.
    pub kind: OleanConstKind,
}

/// One step of a `Name` node inside an `.olean` region.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum OleanNameStep<'a> {
    /// `Name.anonymous`.
    Anon,
    /// `Name.str(prefix_ptr, component_str)`.
    Str(u64, &'a str),
    /// `Name.num(prefix_ptr, nat_val)`.
    Num(u64, OleanNat),
}

/// One step of a universe `Level` node inside an `.olean` region.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OleanLevelStep {
    /// `Level.zero`.
    Zero,
    /// `Level.succ(u_ptr)`.
    Succ(u64),
    /// `Level.max(u_ptr, v_ptr)`.
    Max(u64, u64),
    /// `Level.imax(u_ptr, v_ptr)`.
    IMax(u64, u64),
    /// `Level.param(name_ptr)`.
    Param(u64),
    /// `Level.mvar(name_ptr)`.
    MVar(u64),
}

/// One step of a kernel `Expr` node inside an `.olean` region.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum OleanExprStep<'a> {
    /// `Expr.bvar(deBruijnIndex)`.
    BVar(OleanNat),
    /// `Expr.fvar(name_ptr)`.
    FVar(u64),
    /// `Expr.mvar(name_ptr)`.
    MVar(u64),
    /// `Expr.sort(level_ptr)`.
    Sort(u64),
    /// `Expr.const(name_ptr, levels_list_ptr)`.
    Const(u64, u64),
    /// `Expr.app(fn_ptr, arg_ptr)`.
    App(u64, u64),
    /// `Expr.lam(name_ptr, domain_ptr, body_ptr, binder_info_u8)`.
    Lam(u64, u64, u64, u8),
    /// `Expr.forallE(name_ptr, domain_ptr, body_ptr, binder_info_u8)`.
    ForallE(u64, u64, u64, u8),
    /// `Expr.letE(name_ptr, type_ptr, value_ptr, body_ptr, nondep)`.
    LetE(u64, u64, u64, u64, bool),
    /// `Expr.lit(.natVal n)`.
    NatVal(OleanNat),
    /// `Expr.lit(.strVal s)`.
    StrVal(&'a str),
    /// `Expr.mdata(_, inner_expr_ptr)` (transparent wrapper).
    MData(u64),
    /// `Expr.proj(struct_name_ptr, field_idx, struct_expr_ptr)`.
    Proj(u64, OleanNat, u64),
}

/// Validated zero-copy Lean 4 `.olean` module archive (single-file or chained multi-part `.olean*`).
#[derive(Clone, Debug)]
pub struct OleanArchive<'a> {
    header: OleanHeader,
    regions: CompactedRegionSet<'a>,
    is_module: bool,
    imports_loc: RegionLoc,
    constants_loc: RegionLoc,
}

impl<'a> OleanArchive<'a> {
    /// Opens a single `.olean` buffer.
    #[inline]
    pub fn open_single(bytes: &'a [u8]) -> Result<Self> {
        Self::open_parts(&[bytes])
    }

    /// Opens a chained sequence of `.olean` module parts (e.g. `[exported, server, private]`),
    /// selecting the final part's root `ModuleData` while resolving cross-part pointers across all parts.
    pub fn open_parts(parts: &[&'a [u8]]) -> Result<Self> {
        if parts.is_empty() {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
        }
        let mut segments = Vec::with_capacity(parts.len());
        let mut last_hdr = None;
        let mut last_root_ptr = 0u64;
        for &part in parts {
            let hdr = parse_olean_header(part)?;
            let root_ptr = read_le64(part, hdr.root_slot_offset)?;
            segments.push(RegionSegment {
                base_addr: hdr.base_addr,
                data_start: hdr.root_slot_offset + 8,
                data_end: hdr.data_end,
                bytes: part,
            });
            last_hdr = Some(hdr);
            last_root_ptr = root_ptr;
        }
        let header = last_hdr.expect("non-empty parts");
        let regions = CompactedRegionSet::new(segments)?;
        let PtrOrScalar::Heap(root_loc) = regions.resolve_deref(last_root_ptr)? else {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                header.root_slot_offset,
            ));
        };
        let (tag, num_objs, ptrs, scalars) = regions.read_ctor(root_loc)?;
        if tag != 0 || num_objs < 5 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                root_loc.offset as usize,
            ));
        }
        let imports_ptr = CompactedRegionSet::ctor_slot(ptrs, 0)?;
        let constants_ptr = CompactedRegionSet::ctor_slot(ptrs, 2)?;
        let PtrOrScalar::Heap(imports_loc) = regions.resolve_deref(imports_ptr)? else {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                root_loc.offset as usize,
            ));
        };
        let PtrOrScalar::Heap(constants_loc) = regions.resolve_deref(constants_ptr)? else {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                root_loc.offset as usize,
            ));
        };
        let _ = regions.read_array(imports_loc)?;
        let _ = regions.read_array(constants_loc)?;
        let is_module = scalars.first().copied().unwrap_or(0) != 0;
        Ok(Self {
            header,
            regions,
            is_module,
            imports_loc,
            constants_loc,
        })
    }

    /// Primary header metadata.
    #[inline(always)]
    pub const fn header(&self) -> &OleanHeader {
        &self.header
    }

    /// Whether `ModuleData.isModule` is set (`true` for Lean 4.35+ module-system files).
    #[inline(always)]
    pub const fn is_module(&self) -> bool {
        self.is_module
    }

    /// Underlying validated region set.
    #[inline(always)]
    pub const fn regions(&self) -> &CompactedRegionSet<'a> {
        &self.regions
    }

    /// Computes a dense/hashable 64-bit identity key for any compacted pointer or scalar `raw`.
    #[inline]
    pub fn node_key(&self, raw: u64) -> Result<u64> {
        match self.regions.resolve_deref(raw)? {
            PtrOrScalar::Scalar(s) => Ok((s << 1) | 1),
            PtrOrScalar::Heap(loc) => Ok(loc.compact_key() << 1),
        }
    }

    /// Number of direct module imports in `ModuleData.imports`.
    #[inline]
    pub fn imports_len(&self) -> Result<usize> {
        Ok(self.regions.read_array(self.imports_loc)?.0)
    }

    /// Reads the `idx`-th [`OleanImport`] from `ModuleData.imports`.
    pub fn import_at(&self, idx: usize) -> Result<OleanImport> {
        let (len, slice) = self.regions.read_array(self.imports_loc)?;
        if idx >= len {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, idx));
        }
        let imp_ptr = read_le64(slice, idx * 8)?;
        let PtrOrScalar::Heap(loc) = self.regions.resolve_deref(imp_ptr)? else {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, idx));
        };
        let (tag, num_objs, ptrs, scalars) = self.regions.read_ctor(loc)?;
        if tag != 0 || num_objs < 1 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        let module_name_ptr = CompactedRegionSet::ctor_slot(ptrs, 0)?;
        let (runtime_only, import_all) = if scalars.len() >= 3 {
            // Lean 4.35+ `Import { module, importAll, isExported, isMeta }`
            (false, scalars[0] != 0)
        } else {
            (
                scalars.first().copied().unwrap_or(0) != 0,
                scalars.get(1).copied().unwrap_or(0) != 0,
            )
        };
        Ok(OleanImport {
            module_name_ptr,
            runtime_only,
            import_all,
        })
    }

    /// Number of `ConstantInfo` entries in `ModuleData.constants`.
    #[inline]
    pub fn constants_len(&self) -> Result<usize> {
        Ok(self.regions.read_array(self.constants_loc)?.0)
    }

    /// Decodes the `idx`-th [`OleanConstEntry`] header in O(1) without traversing its expression trees.
    pub fn constant_at(&self, idx: usize) -> Result<OleanConstEntry> {
        let (len, slice) = self.regions.read_array(self.constants_loc)?;
        if idx >= len {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, idx));
        }
        let ci_ptr = read_le64(slice, idx * 8)?;
        let PtrOrScalar::Heap(ci_loc) = self.regions.resolve_deref(ci_ptr)? else {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, idx));
        };
        let (ci_tag, ci_nobjs, ci_ptrs, _) = self.regions.read_ctor(ci_loc)?;
        if ci_nobjs != 1 || ci_tag > 7 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                ci_loc.offset as usize,
            ));
        }
        let val_ptr = CompactedRegionSet::ctor_slot(ci_ptrs, 0)?;
        let PtrOrScalar::Heap(val_loc) = self.regions.resolve_deref(val_ptr)? else {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                ci_loc.offset as usize,
            ));
        };
        let (_, v_nobjs, v_ptrs, v_sc) = self.regions.read_ctor(val_loc)?;
        if v_nobjs < 1 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                val_loc.offset as usize,
            ));
        }
        let cv_ptr = CompactedRegionSet::ctor_slot(v_ptrs, 0)?;
        let PtrOrScalar::Heap(cv_loc) = self.regions.resolve_deref(cv_ptr)? else {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                val_loc.offset as usize,
            ));
        };
        let (cv_tag, cv_nobjs, cv_ptrs, _) = self.regions.read_ctor(cv_loc)?;
        if cv_tag != 0 || cv_nobjs != 3 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                cv_loc.offset as usize,
            ));
        }
        let name_ptr = CompactedRegionSet::ctor_slot(cv_ptrs, 0)?;
        let level_params_list_ptr = CompactedRegionSet::ctor_slot(cv_ptrs, 1)?;
        let type_ptr = CompactedRegionSet::ctor_slot(cv_ptrs, 2)?;

        let kind = match ci_tag {
            0 => OleanConstKind::Axiom {
                is_unsafe: v_sc.first().copied().unwrap_or(0) != 0,
            },
            1 => {
                if v_nobjs < 3 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                let value_ptr = CompactedRegionSet::ctor_slot(v_ptrs, 1)?;
                let hints = self.read_hints(CompactedRegionSet::ctor_slot(v_ptrs, 2)?)?;
                let all_list_ptr = if v_nobjs >= 4 {
                    CompactedRegionSet::ctor_slot(v_ptrs, 3)?
                } else {
                    1
                };
                let safety = match v_sc.first().copied().unwrap_or(1) {
                    0 => OleanSafety::Unsafe,
                    1 => OleanSafety::Safe,
                    2 => OleanSafety::Partial,
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidBinaryFrame,
                            val_loc.offset as usize,
                        ));
                    }
                };
                OleanConstKind::Def {
                    value_ptr,
                    hints,
                    safety,
                    all_list_ptr,
                }
            }
            2 => {
                if v_nobjs < 2 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                let value_ptr = CompactedRegionSet::ctor_slot(v_ptrs, 1)?;
                let all_list_ptr = if v_nobjs >= 3 {
                    CompactedRegionSet::ctor_slot(v_ptrs, 2)?
                } else {
                    1
                };
                OleanConstKind::Theorem {
                    value_ptr,
                    all_list_ptr,
                }
            }
            3 => {
                if v_nobjs < 2 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                let value_ptr = CompactedRegionSet::ctor_slot(v_ptrs, 1)?;
                let all_list_ptr = if v_nobjs >= 3 {
                    CompactedRegionSet::ctor_slot(v_ptrs, 2)?
                } else {
                    1
                };
                let is_unsafe = v_sc.first().copied().unwrap_or(0) != 0;
                OleanConstKind::Opaque {
                    value_ptr,
                    is_unsafe,
                    all_list_ptr,
                }
            }
            4 => {
                let kind = match v_sc.first().copied().unwrap_or(0) {
                    0 => OleanQuotKind::Type,
                    1 => OleanQuotKind::Ctor,
                    2 => OleanQuotKind::Lift,
                    3 => OleanQuotKind::Ind,
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidBinaryFrame,
                            val_loc.offset as usize,
                        ));
                    }
                };
                OleanConstKind::Quot { kind }
            }
            5 => {
                if v_nobjs < 6 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                OleanConstKind::Inductive {
                    num_params: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 1)?)?
                        .to_u32()?,
                    num_indices: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 2)?)?
                        .to_u32()?,
                    all_list_ptr: CompactedRegionSet::ctor_slot(v_ptrs, 3)?,
                    ctors_list_ptr: CompactedRegionSet::ctor_slot(v_ptrs, 4)?,
                    num_nested: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 5)?)?
                        .to_u32()?,
                    is_rec: v_sc.first().copied().unwrap_or(0) != 0,
                    is_unsafe: v_sc.get(1).copied().unwrap_or(0) != 0,
                    is_reflexive: v_sc.get(2).copied().unwrap_or(0) != 0,
                }
            }
            6 => {
                if v_nobjs < 5 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                OleanConstKind::Constructor {
                    induct_name_ptr: CompactedRegionSet::ctor_slot(v_ptrs, 1)?,
                    cidx: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 2)?)?
                        .to_u32()?,
                    num_params: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 3)?)?
                        .to_u32()?,
                    num_fields: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 4)?)?
                        .to_u32()?,
                    is_unsafe: v_sc.first().copied().unwrap_or(0) != 0,
                }
            }
            7 => {
                if v_nobjs < 7 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        val_loc.offset as usize,
                    ));
                }
                OleanConstKind::Recursor {
                    all_list_ptr: CompactedRegionSet::ctor_slot(v_ptrs, 1)?,
                    num_params: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 2)?)?
                        .to_u32()?,
                    num_indices: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 3)?)?
                        .to_u32()?,
                    num_motives: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 4)?)?
                        .to_u32()?,
                    num_minors: self
                        .read_nat(CompactedRegionSet::ctor_slot(v_ptrs, 5)?)?
                        .to_u32()?,
                    rules_list_ptr: CompactedRegionSet::ctor_slot(v_ptrs, 6)?,
                    k: v_sc.first().copied().unwrap_or(0) != 0,
                    is_unsafe: v_sc.get(1).copied().unwrap_or(0) != 0,
                }
            }
            _ => unreachable!(),
        };

        Ok(OleanConstEntry {
            name_ptr,
            level_params_list_ptr,
            type_ptr,
            kind,
        })
    }

    fn read_hints(&self, raw: u64) -> Result<OleanHints> {
        match self.regions.resolve_deref(raw)? {
            PtrOrScalar::Scalar(0) => Ok(OleanHints::Opaque),
            PtrOrScalar::Scalar(1) => Ok(OleanHints::Abbrev),
            PtrOrScalar::Heap(loc) => {
                let (tag, nobjs, _, sc) = self.regions.read_ctor(loc)?;
                if tag == 2 && nobjs == 0 && sc.len() >= 4 {
                    Ok(OleanHints::Regular(read_le32(sc, 0)?))
                } else {
                    Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        loc.offset as usize,
                    ))
                }
            }
            _ => Err(Error::new(ErrorCode::InvalidBinaryFrame, 0)),
        }
    }

    /// Decodes a `RecursorRule` constructor at `rule_ptr`.
    pub fn read_rec_rule(&self, rule_ptr: u64) -> Result<OleanRecRule> {
        let PtrOrScalar::Heap(loc) = self.regions.resolve_deref(rule_ptr)? else {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
        };
        let (tag, nobjs, ptrs, _) = self.regions.read_ctor(loc)?;
        if tag != 0 || nobjs != 3 {
            return Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            ));
        }
        Ok(OleanRecRule {
            ctor_name_ptr: CompactedRegionSet::ctor_slot(ptrs, 0)?,
            nfields: self
                .read_nat(CompactedRegionSet::ctor_slot(ptrs, 1)?)?
                .to_u32()?,
            rhs_expr_ptr: CompactedRegionSet::ctor_slot(ptrs, 2)?,
        })
    }

    /// Iterates a Lean `List α` (`nil = box(0)`, `cons = tag 1, num_objs 2`) with a cycle bound.
    pub fn for_each_list(
        &self,
        mut list_ptr: u64,
        mut f: impl FnMut(u64) -> Result<()>,
    ) -> Result<()> {
        let mut steps = 0usize;
        loop {
            match self.regions.resolve_deref(list_ptr)? {
                PtrOrScalar::Scalar(0) => return Ok(()),
                PtrOrScalar::Heap(loc) => {
                    steps += 1;
                    if steps > 4_000_000 {
                        return Err(Error::new(
                            ErrorCode::CyclicRegionGraph,
                            loc.offset as usize,
                        ));
                    }
                    let (tag, nobjs, ptrs, _) = self.regions.read_ctor(loc)?;
                    if tag == 0 && nobjs == 0 {
                        return Ok(());
                    }
                    if tag != 1 || nobjs != 2 {
                        return Err(Error::new(
                            ErrorCode::InvalidBinaryFrame,
                            loc.offset as usize,
                        ));
                    }
                    f(CompactedRegionSet::ctor_slot(ptrs, 0)?)?;
                    list_ptr = CompactedRegionSet::ctor_slot(ptrs, 1)?;
                }
                _ => return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0)),
            }
        }
    }

    /// Decodes a Lean `Nat` (boxed 63-bit immediate or `LeanMPZ` bignum).
    pub fn read_nat(&self, raw: u64) -> Result<OleanNat> {
        match self.regions.resolve_deref(raw)? {
            PtrOrScalar::Scalar(v) => Ok(OleanNat::Small(v)),
            PtrOrScalar::Heap(loc) => {
                let (neg, limbs) = self.regions.read_mpz_u32_limbs(loc, self.header.uses_gmp)?;
                if neg {
                    return Err(Error::new(ErrorCode::InvalidNumber, loc.offset as usize));
                }
                match limbs.as_slice() {
                    [] => Ok(OleanNat::Small(0)),
                    [lo] => Ok(OleanNat::Small(u64::from(*lo))),
                    [lo, hi] => Ok(OleanNat::Small(u64::from(*lo) | (u64::from(*hi) << 32))),
                    _ => Ok(OleanNat::Big(limbs)),
                }
            }
        }
    }

    /// Reads one `Name` node step without recursive call-stack usage.
    pub fn read_name_step(&self, raw: u64) -> Result<OleanNameStep<'a>> {
        match self.regions.resolve_deref(raw)? {
            PtrOrScalar::Scalar(0) => Ok(OleanNameStep::Anon),
            PtrOrScalar::Heap(loc) => {
                let (tag, nobjs, ptrs, _) = self.regions.read_ctor(loc)?;
                match (tag, nobjs) {
                    (0, 0) => Ok(OleanNameStep::Anon),
                    (1, 2) => {
                        let pre = CompactedRegionSet::ctor_slot(ptrs, 0)?;
                        let sp = CompactedRegionSet::ctor_slot(ptrs, 1)?;
                        let PtrOrScalar::Heap(sloc) = self.regions.resolve_deref(sp)? else {
                            return Err(Error::new(
                                ErrorCode::InvalidBinaryFrame,
                                loc.offset as usize,
                            ));
                        };
                        Ok(OleanNameStep::Str(pre, self.regions.read_string(sloc)?))
                    }
                    (2, 2) => {
                        let pre = CompactedRegionSet::ctor_slot(ptrs, 0)?;
                        let np = CompactedRegionSet::ctor_slot(ptrs, 1)?;
                        Ok(OleanNameStep::Num(pre, self.read_nat(np)?))
                    }
                    _ => Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        loc.offset as usize,
                    )),
                }
            }
            _ => Err(Error::new(ErrorCode::InvalidBinaryFrame, 0)),
        }
    }

    /// Formats a `Name` pointer into dotted string notation (for diagnostics / module resolution).
    pub fn format_name(&self, mut raw: u64) -> Result<String> {
        let mut parts: Vec<String> = Vec::new();
        for _ in 0..4096 {
            match self.read_name_step(raw)? {
                OleanNameStep::Anon => {
                    parts.reverse();
                    return Ok(parts.join("."));
                }
                OleanNameStep::Str(pre, s) => {
                    parts.push(s.to_owned());
                    raw = pre;
                }
                OleanNameStep::Num(pre, n) => {
                    parts.push(
                        n.to_u64()
                            .map_or_else(|| "<big>".to_owned(), |v| v.to_string()),
                    );
                    raw = pre;
                }
            }
        }
        Err(Error::new(ErrorCode::CyclicRegionGraph, 0))
    }

    /// Reads one universe `Level` node step.
    pub fn read_level_step(&self, raw: u64) -> Result<OleanLevelStep> {
        match self.regions.resolve_deref(raw)? {
            PtrOrScalar::Scalar(0) => Ok(OleanLevelStep::Zero),
            PtrOrScalar::Heap(loc) => {
                let (tag, nobjs, ptrs, _) = self.regions.read_ctor(loc)?;
                match (tag, nobjs) {
                    (0, 0) => Ok(OleanLevelStep::Zero),
                    (1, 1) => Ok(OleanLevelStep::Succ(CompactedRegionSet::ctor_slot(
                        ptrs, 0,
                    )?)),
                    (2, 2) => Ok(OleanLevelStep::Max(
                        CompactedRegionSet::ctor_slot(ptrs, 0)?,
                        CompactedRegionSet::ctor_slot(ptrs, 1)?,
                    )),
                    (3, 2) => Ok(OleanLevelStep::IMax(
                        CompactedRegionSet::ctor_slot(ptrs, 0)?,
                        CompactedRegionSet::ctor_slot(ptrs, 1)?,
                    )),
                    (4, 1) => Ok(OleanLevelStep::Param(CompactedRegionSet::ctor_slot(
                        ptrs, 0,
                    )?)),
                    (5, 1) => Ok(OleanLevelStep::MVar(CompactedRegionSet::ctor_slot(
                        ptrs, 0,
                    )?)),
                    _ => Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        loc.offset as usize,
                    )),
                }
            }
            _ => Err(Error::new(ErrorCode::InvalidBinaryFrame, 0)),
        }
    }

    /// Reads one kernel `Expr` node step.
    pub fn read_expr_step(&self, raw: u64) -> Result<OleanExprStep<'a>> {
        let PtrOrScalar::Heap(loc) = self.regions.resolve_deref(raw)? else {
            return Err(Error::new(ErrorCode::InvalidBinaryFrame, 0));
        };
        let (tag, nobjs, ptrs, sc) = self.regions.read_ctor(loc)?;
        match (tag, nobjs) {
            (0, 1) => Ok(OleanExprStep::BVar(
                self.read_nat(CompactedRegionSet::ctor_slot(ptrs, 0)?)?,
            )),
            (1, 1) => Ok(OleanExprStep::FVar(CompactedRegionSet::ctor_slot(ptrs, 0)?)),
            (2, 1) => Ok(OleanExprStep::MVar(CompactedRegionSet::ctor_slot(ptrs, 0)?)),
            (3, 1) => Ok(OleanExprStep::Sort(CompactedRegionSet::ctor_slot(ptrs, 0)?)),
            (4, 2) => Ok(OleanExprStep::Const(
                CompactedRegionSet::ctor_slot(ptrs, 0)?,
                CompactedRegionSet::ctor_slot(ptrs, 1)?,
            )),
            (5, 2) => Ok(OleanExprStep::App(
                CompactedRegionSet::ctor_slot(ptrs, 0)?,
                CompactedRegionSet::ctor_slot(ptrs, 1)?,
            )),
            (6, 3) => {
                let bi = sc.get(8).or_else(|| sc.first()).copied().unwrap_or(0);
                Ok(OleanExprStep::Lam(
                    CompactedRegionSet::ctor_slot(ptrs, 0)?,
                    CompactedRegionSet::ctor_slot(ptrs, 1)?,
                    CompactedRegionSet::ctor_slot(ptrs, 2)?,
                    bi,
                ))
            }
            (7, 3) => {
                let bi = sc.get(8).or_else(|| sc.first()).copied().unwrap_or(0);
                Ok(OleanExprStep::ForallE(
                    CompactedRegionSet::ctor_slot(ptrs, 0)?,
                    CompactedRegionSet::ctor_slot(ptrs, 1)?,
                    CompactedRegionSet::ctor_slot(ptrs, 2)?,
                    bi,
                ))
            }
            (8, 4) => {
                let nondep = sc.get(8).or_else(|| sc.first()).copied().unwrap_or(0) != 0;
                Ok(OleanExprStep::LetE(
                    CompactedRegionSet::ctor_slot(ptrs, 0)?,
                    CompactedRegionSet::ctor_slot(ptrs, 1)?,
                    CompactedRegionSet::ctor_slot(ptrs, 2)?,
                    CompactedRegionSet::ctor_slot(ptrs, 3)?,
                    nondep,
                ))
            }
            (9, 1) => {
                let lit_ptr = CompactedRegionSet::ctor_slot(ptrs, 0)?;
                let PtrOrScalar::Heap(lloc) = self.regions.resolve_deref(lit_ptr)? else {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        loc.offset as usize,
                    ));
                };
                let (ltag, lnobjs, lptrs, _) = self.regions.read_ctor(lloc)?;
                if lnobjs != 1 {
                    return Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        lloc.offset as usize,
                    ));
                }
                let val_p = CompactedRegionSet::ctor_slot(lptrs, 0)?;
                match ltag {
                    0 => Ok(OleanExprStep::NatVal(self.read_nat(val_p)?)),
                    1 => {
                        let PtrOrScalar::Heap(sloc) = self.regions.resolve_deref(val_p)? else {
                            return Err(Error::new(
                                ErrorCode::InvalidBinaryFrame,
                                lloc.offset as usize,
                            ));
                        };
                        Ok(OleanExprStep::StrVal(self.regions.read_string(sloc)?))
                    }
                    _ => Err(Error::new(
                        ErrorCode::InvalidBinaryFrame,
                        lloc.offset as usize,
                    )),
                }
            }
            (10, 2) => Ok(OleanExprStep::MData(CompactedRegionSet::ctor_slot(
                ptrs, 1,
            )?)),
            (11, 3) => Ok(OleanExprStep::Proj(
                CompactedRegionSet::ctor_slot(ptrs, 0)?,
                self.read_nat(CompactedRegionSet::ctor_slot(ptrs, 1)?)?,
                CompactedRegionSet::ctor_slot(ptrs, 2)?,
            )),
            _ => Err(Error::new(
                ErrorCode::InvalidBinaryFrame,
                loc.offset as usize,
            )),
        }
    }

    /// Walks an `Expr` DAG in O(|G|) read-only zero-retention space (without interning expressions),
    /// invoking `on_const(name_ptr)` for every referenced `Expr.const` or `Expr.proj` type name.
    pub fn scan_expr_const_refs(
        &self,
        root_expr_ptr: u64,
        visited: &mut HashSet<u64>,
        mut on_const: impl FnMut(u64) -> Result<()>,
    ) -> Result<()> {
        let mut stack = vec![root_expr_ptr];
        while let Some(ep) = stack.pop() {
            let key = self.node_key(ep)?;
            if !visited.insert(key) {
                continue;
            }
            match self.read_expr_step(ep)? {
                OleanExprStep::BVar(_)
                | OleanExprStep::FVar(_)
                | OleanExprStep::MVar(_)
                | OleanExprStep::Sort(_)
                | OleanExprStep::NatVal(_)
                | OleanExprStep::StrVal(_) => {}
                OleanExprStep::Const(np, _) => on_const(np)?,
                OleanExprStep::App(f, a) => {
                    stack.push(f);
                    stack.push(a);
                }
                OleanExprStep::Lam(_, d, b, _) | OleanExprStep::ForallE(_, d, b, _) => {
                    stack.push(d);
                    stack.push(b);
                }
                OleanExprStep::LetE(_, t, v, b, _) => {
                    stack.push(t);
                    stack.push(v);
                    stack.push(b);
                }
                OleanExprStep::MData(inner) => stack.push(inner),
                OleanExprStep::Proj(sn, _, inner) => {
                    on_const(sn)?;
                    stack.push(inner);
                }
            }
        }
        Ok(())
    }

    /// Projects `.olean` module summary (header, imports, constant count) into a generic [`ValueSink`].
    pub fn project_summary(&self, sink: &mut impl ValueSink) -> Result<()> {
        let obj = sink.begin_object()?;
        sink.on_key("version")?;
        sink.on_i64(i64::from(self.header.version))?;
        sink.on_key("leanVersion")?;
        sink.on_str(&self.header.lean_version)?;
        sink.on_key("gitHash")?;
        sink.on_str(&self.header.githash)?;
        sink.on_key("isModule")?;
        sink.on_bool(self.is_module)?;
        sink.on_key("imports")?;
        let imp_arr = sink.begin_array()?;
        let n_imp = self.imports_len()?;
        for i in 0..n_imp {
            let imp = self.import_at(i)?;
            let nm = self.format_name(imp.module_name_ptr)?;
            sink.on_str(&nm)?;
        }
        sink.end_array(imp_arr, n_imp as u32)?;
        sink.on_key("constantsCount")?;
        let n_const = self.constants_len()?;
        for i in 0..n_const {
            let _ = self.constant_at(i)?;
        }
        sink.on_i64(n_const as i64)?;
        sink.end_object(obj, 6)
    }
}
