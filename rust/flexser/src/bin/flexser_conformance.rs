// SPDX-License-Identifier: MIT

//! Differential conformance harness binary for `flexser` (invoked by `conformance/*.py`).

use std::env;
use std::fs;
use std::io::{self, Read};
use std::process::ExitCode;

fn read_wire(path_arg: Option<&str>) -> io::Result<Vec<u8>> {
    match path_arg {
        Some(p) => fs::read(p),
        None => {
            let mut buf = Vec::new();
            io::stdin().lock().read_to_end(&mut buf)?;
            Ok(buf)
        }
    }
}

fn check_pair(name: &str, v: bool, p: bool) -> Result<bool, ()> {
    if v != p {
        eprintln!("{name} validate ({v}) != parse ({p})");
        Err(())
    } else {
        Ok(p)
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 {
        eprintln!(
            "usage: flexser_conformance <json|json-direct|json5|hjson|toml|yaml|xml|ndjson|ini|env|properties|gitconfig|deb822|csv|bencode|msgpack> [path]"
        );
        return ExitCode::from(2);
    }
    let mode = args[1].as_str();
    let Ok(wire) = read_wire(args.get(2).map(String::as_str)) else {
        return ExitCode::from(2);
    };

    let outcome = match mode {
        "json" => Ok(flexser::json::parse(&wire).is_ok()),
        "json-direct" => Ok(flexser::json::validate(&wire).is_ok()),
        "toml" => {
            let v = flexser::toml::validate(&wire).is_ok();
            match flexser::toml::parse(&wire) {
                Ok(doc) => {
                    if !v {
                        eprintln!("toml validate (false) != parse (true)");
                        Err(())
                    } else {
                        println!("{}", flexser::toml::write_typed_json(&doc));
                        Ok(true)
                    }
                }
                Err(err) => {
                    if v {
                        eprintln!("toml validate (true) != parse (false)");
                        Err(())
                    } else {
                        eprintln!("{err}");
                        Ok(false)
                    }
                }
            }
        }
        "yaml" => {
            let v = flexser::yaml::validate(&wire).is_ok();
            match flexser::yaml::parse(&wire) {
                Ok(doc) => {
                    if !v {
                        eprintln!("yaml validate (false) != parse (true)");
                        Err(())
                    } else {
                        println!("{}", flexser::json::write_string(&doc));
                        Ok(true)
                    }
                }
                Err(err) => {
                    if v {
                        eprintln!("yaml validate (true) != parse (false)");
                        Err(())
                    } else {
                        eprintln!("{err}");
                        Ok(false)
                    }
                }
            }
        }
        "json5" => check_pair(
            "json5",
            flexser::json5::validate(&wire).is_ok(),
            flexser::json5::parse(&wire).is_ok(),
        ),
        "hjson" => check_pair(
            "hjson",
            flexser::hjson::validate(&wire).is_ok(),
            flexser::hjson::parse(&wire).is_ok(),
        ),
        "xml" => check_pair(
            "xml",
            flexser::xml::validate(&wire).is_ok(),
            flexser::xml::parse(&wire).is_ok(),
        ),
        "ndjson" => check_pair(
            "ndjson",
            flexser::ndjson::validate(&wire).is_ok(),
            flexser::ndjson::parse(&wire).is_ok(),
        ),
        "ini" => check_pair(
            "ini",
            flexser::ini::validate(&wire).is_ok(),
            flexser::ini::parse(&wire).is_ok(),
        ),
        "env" => check_pair(
            "env",
            flexser::env::validate(&wire).is_ok(),
            flexser::env::parse(&wire).is_ok(),
        ),
        "properties" => check_pair(
            "properties",
            flexser::properties::validate(&wire).is_ok(),
            flexser::properties::parse(&wire).is_ok(),
        ),
        "gitconfig" => check_pair(
            "gitconfig",
            flexser::gitconfig::validate(&wire).is_ok(),
            flexser::gitconfig::parse(&wire).is_ok(),
        ),
        "deb822" => check_pair(
            "deb822",
            flexser::deb822::validate(&wire).is_ok(),
            flexser::deb822::parse(&wire).is_ok(),
        ),
        "csv" => check_pair(
            "csv",
            flexser::csv::validate(&wire).is_ok(),
            flexser::csv::parse(&wire).is_ok(),
        ),
        "bencode" => check_pair(
            "bencode",
            flexser::bencode::validate(&wire).is_ok(),
            flexser::bencode::parse(&wire).is_ok(),
        ),
        "msgpack" => check_pair(
            "msgpack",
            flexser::msgpack::validate(&wire).is_ok(),
            flexser::msgpack::parse(&wire).is_ok(),
        ),
        _ => {
            eprintln!("unsupported conformance mode: {mode}");
            return ExitCode::from(2);
        }
    };

    match outcome {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::from(1),
        Err(()) => ExitCode::from(2),
    }
}
