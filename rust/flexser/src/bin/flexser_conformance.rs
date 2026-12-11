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

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 {
        eprintln!(
            "usage: flexser_conformance <json|json-direct|xml|ndjson|bencode|msgpack> [path]"
        );
        return ExitCode::from(2);
    }
    let mode = args[1].as_str();
    let Ok(wire) = read_wire(args.get(2).map(String::as_str)) else {
        return ExitCode::from(2);
    };

    let ok = match mode {
        "json" => flexser::json::parse(&wire).is_ok(),
        "json-direct" => flexser::json::validate(&wire).is_ok(),
        "xml" => {
            let v = flexser::xml::validate(&wire).is_ok();
            let p = flexser::xml::parse(&wire).is_ok();
            if v != p {
                eprintln!("xml validate ({v}) != parse ({p})");
                return ExitCode::from(2);
            }
            p
        }
        "ndjson" => flexser::ndjson::parse(&wire).is_ok(),
        "bencode" => flexser::bencode::parse(&wire).is_ok(),
        "msgpack" => flexser::msgpack::parse(&wire).is_ok(),
        _ => {
            eprintln!("unsupported conformance mode: {mode}");
            return ExitCode::from(2);
        }
    };

    if ok {
        ExitCode::SUCCESS
    } else {
        ExitCode::from(1)
    }
}
