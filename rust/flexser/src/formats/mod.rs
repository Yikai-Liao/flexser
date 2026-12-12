// SPDX-License-Identifier: MIT

//! Thin declarative format facades over `crate::core` engines and the Apache Arrow C Data Interface.

pub mod arrow;
pub mod bencode;
pub mod csv;
pub mod deb822;
pub mod env;
pub mod gitconfig;
pub mod hjson;
pub mod ini;
pub mod json;
pub mod json5;
pub mod msgpack;
pub mod ndjson;
pub mod properties;
pub mod toml;
pub mod xml;
pub mod yaml;
