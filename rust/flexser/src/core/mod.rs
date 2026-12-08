// SPDX-License-Identifier: MIT

//! Shared Flexser single-engine primitives synchronized with C++ `cpp/include/flexser/core/`.

pub mod binary_stream;
pub mod brace_engine;
pub mod columnar;
pub mod error;
pub mod json_cursor;
pub mod markup_engine;
pub mod olean_graph;
pub mod section_engine;
pub(crate) mod simd_scan;
pub mod tabular_engine;
pub mod tape;
pub mod tlv_engine;
