// SPDX-License-Identifier: MIT

//! Stratified core architecture: Stratum 1 (`core::prim`), Stratum 2 (`core::model` narrow waist,
//! co-located zero-copy `Document` / `StructBatch` / `Validator` / `TapeSlab` targets), read-only
//! compiled XPath, and streaming wire format engines.

pub mod brace_engine;
pub mod error;
pub mod line_engine;
pub mod markup_engine;
pub mod model;
pub(super) mod prim;
pub mod tabular_engine;
pub mod tlv_engine;
pub mod toml_engine;
pub mod xpath;
pub mod yaml_engine;

pub use self::model::{columnar, tape};
