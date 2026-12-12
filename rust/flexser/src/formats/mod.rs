// SPDX-License-Identifier: MIT

//! Thin declarative format facades over `crate::core` and the Apache Arrow C Data Interface.

pub mod arrow;
#[forbid(unsafe_code)]
pub mod bencode;
#[forbid(unsafe_code)]
pub mod csv;
#[forbid(unsafe_code)]
pub mod deb822;
#[forbid(unsafe_code)]
pub mod env;
#[forbid(unsafe_code)]
pub mod gitconfig;
#[forbid(unsafe_code)]
pub mod hjson;
#[forbid(unsafe_code)]
pub mod ini;
#[forbid(unsafe_code)]
pub mod json;
#[forbid(unsafe_code)]
pub mod json5;
#[forbid(unsafe_code)]
pub mod msgpack;
#[forbid(unsafe_code)]
pub mod ndjson;
#[forbid(unsafe_code)]
pub mod properties;
#[forbid(unsafe_code)]
pub mod toml;
#[forbid(unsafe_code)]
pub mod xml;
#[forbid(unsafe_code)]
pub mod yaml;
