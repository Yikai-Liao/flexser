// SPDX-License-Identifier: MIT

//! Stratum 1 (`core::prim`): domain-blind 64-bit Boolean algebra (`bit64`), vectorized
//! byte-set and 4-plane bitmask kernels (`scan`), RFC 3629 UTF-8 and hex scalar codecs (`utf8`),
//! radix/float/civil-calendar arithmetic (`num`), and endian slice packing (`pack`).
//!
//! `core::prim` is strictly `pub(super)` to `crate::core`, sole owner of `fearless_simd`,
//! and contains zero wire-grammar nouns or target container layouts.

pub(in crate::core) mod bit64;
pub(in crate::core) mod num;
pub(in crate::core) mod pack;
pub(in crate::core) mod scan;
pub(in crate::core) mod utf8;
