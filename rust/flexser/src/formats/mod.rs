// SPDX-License-Identifier: MIT

//! Thin declarative format bindings built over `crate::core` (`<= 260` lines each, zero SIMD imports).

pub mod arrow;
pub mod bencode;
pub mod csv;
pub mod deb822;
pub mod env;
pub mod flac;
pub mod gitconfig;
pub mod hjson;
pub mod ini;
pub mod json;
pub mod json5;
pub mod midi;
pub mod msgpack;
pub mod ndjson;
pub mod olean;
pub mod png;
pub mod properties;
pub mod toml;
pub mod xml;
pub mod yaml;
