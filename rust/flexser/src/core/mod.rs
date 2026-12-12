// SPDX-License-Identifier: MIT

//! Shared zero-copy 16-byte DOM tape, `fearless_simd` scanners, columnar buffers,
//! escape decoders, read-only compiled XPath, and streaming format engines.

pub mod brace_engine;
pub mod columnar;
pub mod error;
pub mod escape;
pub mod line_engine;
pub mod markup_engine;
pub mod simd_scan;
pub mod tabular_engine;
pub mod tape;
pub mod tlv_engine;
pub mod toml_engine;
pub mod xpath;
pub mod yaml_engine;
