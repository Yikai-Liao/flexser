// SPDX-License-Identifier: MIT

//! Stratified core architecture: Stratum 1 (`core::prim`), Stratum 2 (`core::model` narrow waist,
//! co-located physical targets, and universal 15-format Quotient-Tree `xpath`), and Stratum 3
//! (`core::wire` domain-blind wire grammar combinators).

pub mod brace_engine;
pub mod error;
pub mod line_engine;
pub mod markup_engine;
pub mod model;
pub(super) mod prim;
pub mod toml_engine;
pub mod wire;
pub mod yaml_engine;

pub use self::model::{columnar, tape, xpath};
