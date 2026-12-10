// SPDX-License-Identifier: MIT

//! Shared zero-copy 16-byte DOM tape, `fearless_simd` scanners, columnar buffers, and streaming engines.

pub mod brace_engine;
pub mod columnar;
pub mod error;
pub mod markup_engine;
pub mod simd_scan;
pub mod tape;
pub mod tlv_engine;
