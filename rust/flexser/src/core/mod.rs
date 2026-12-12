// SPDX-License-Identifier: MIT

//! Shared zero-copy 16-byte DOM tape, domain-blind `core::prim` stratum,
//! columnar buffers, read-only compiled XPath, and streaming format engines.

pub mod brace_engine;
pub mod columnar;
pub mod error;
pub mod line_engine;
pub mod markup_engine;
pub(super) mod prim;
pub mod tabular_engine;
pub mod tape;
pub mod tlv_engine;
pub mod toml_engine;
pub mod xpath;
pub mod yaml_engine;
