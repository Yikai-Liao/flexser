// SPDX-License-Identifier: BSD-2-Clause

//! Zero-dependency Rust std-only worker SDK speaking `benchkit.ipc.v1`.

use std::collections::BTreeMap;
pub use std::hint::black_box;
use std::io::{self, BufRead, Write};
use std::sync::atomic::{Ordering, compiler_fence};
use std::time::Instant;

#[allow(dead_code, reason = "SDK hash helper available to benchmark workers")]
pub fn fnv1a64(bytes: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in bytes {
        h ^= u64::from(b);
        h = h.wrapping_mul(0x100000001b3);
    }
    h
}

pub struct VerifyResult {
    pub ok: bool,
    pub digest: u64,
    pub aux: BTreeMap<String, f64>,
    pub peak_extra_bytes: Option<u64>,
    pub error: String,
}

pub trait Kernel {
    fn restore(&mut self, _batch: usize) {}
    fn run_batch(&mut self, batch: usize);
    fn verify(&mut self, batch: usize) -> VerifyResult;
}

pub type PrepareFn = Box<dyn Fn(&str, u64) -> Result<Box<dyn Kernel>, String>>;

pub struct CaseDef {
    pub id: String,
    pub operation: String,
    pub axes: BTreeMap<String, String>,
    pub work_units: u64,
    pub unit: String,
    pub columns: Vec<String>,
    pub prepare: PrepareFn,
}

#[derive(Clone)]
enum JsonVal {
    Str(String),
    U64(u64),
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

fn parse_str(bytes: &[u8], i: &mut usize) -> Result<String, String> {
    if *i >= bytes.len() || bytes[*i] != b'"' {
        return Err("expected '\"'".into());
    }
    *i += 1;
    let mut out = Vec::new();
    while *i < bytes.len() {
        let b = bytes[*i];
        *i += 1;
        if b == b'"' {
            return String::from_utf8(out).map_err(|e| e.to_string());
        }
        if b == b'\\' {
            if *i >= bytes.len() {
                return Err("unterminated escape".into());
            }
            let e = bytes[*i];
            *i += 1;
            match e {
                b'"' | b'\\' | b'/' => out.push(e),
                b'b' => out.push(0x08),
                b'f' => out.push(0x0c),
                b'n' => out.push(b'\n'),
                b'r' => out.push(b'\r'),
                b't' => out.push(b'\t'),
                b'u' => {
                    if *i + 4 > bytes.len() {
                        return Err("short \\u escape".into());
                    }
                    let hex = std::str::from_utf8(&bytes[*i..*i + 4]).map_err(|e| e.to_string())?;
                    *i += 4;
                    let code = u32::from_str_radix(hex, 16).map_err(|e| e.to_string())?;
                    let ch = char::from_u32(code).ok_or("invalid unicode scalar")?;
                    let mut buf = [0u8; 4];
                    out.extend_from_slice(ch.encode_utf8(&mut buf).as_bytes());
                }
                _ => return Err("invalid escape".into()),
            }
        } else {
            out.push(b);
        }
    }
    Err("unterminated string".into())
}

fn skip_ws(bytes: &[u8], i: &mut usize) {
    while *i < bytes.len() && matches!(bytes[*i], b' ' | b'\t' | b'\r' | b'\n') {
        *i += 1;
    }
}

fn parse_flat_json(line: &str) -> Result<BTreeMap<String, JsonVal>, String> {
    let bytes = line.as_bytes();
    let mut i = 0;
    skip_ws(bytes, &mut i);
    if i >= bytes.len() || bytes[i] != b'{' {
        return Err("expected '{'".into());
    }
    i += 1;
    let mut map = BTreeMap::new();
    skip_ws(bytes, &mut i);
    if i < bytes.len() && bytes[i] == b'}' {
        return Ok(map);
    }
    while i < bytes.len() {
        skip_ws(bytes, &mut i);
        let key = parse_str(bytes, &mut i)?;
        skip_ws(bytes, &mut i);
        if i >= bytes.len() || bytes[i] != b':' {
            return Err("expected ':'".into());
        }
        i += 1;
        skip_ws(bytes, &mut i);
        if i >= bytes.len() {
            return Err("unexpected EOF".into());
        }
        if bytes[i] == b'"' {
            map.insert(key, JsonVal::Str(parse_str(bytes, &mut i)?));
        } else if bytes[i].is_ascii_digit() {
            let start = i;
            while i < bytes.len() && bytes[i].is_ascii_digit() {
                i += 1;
            }
            if i < bytes.len() && matches!(bytes[i], b'.' | b'e' | b'E') {
                return Err(format!("expected integer in field {key}"));
            }
            let num_str = std::str::from_utf8(&bytes[start..i]).map_err(|e| e.to_string())?;
            let val = num_str
                .parse::<u64>()
                .map_err(|_| format!("u64 overflow in {key}"))?;
            map.insert(key, JsonVal::U64(val));
        } else {
            return Err(format!("unsupported JSON value in field {key}"));
        }
        skip_ws(bytes, &mut i);
        if i < bytes.len() && bytes[i] == b',' {
            i += 1;
            continue;
        }
        if i < bytes.len() && bytes[i] == b'}' {
            return Ok(map);
        }
        return Err("expected ',' or '}'".into());
    }
    Err("unterminated JSON object".into())
}

fn req_str(m: &BTreeMap<String, JsonVal>, key: &str) -> Result<String, String> {
    match m.get(key) {
        Some(JsonVal::Str(s)) => Ok(s.clone()),
        _ => Err(format!("missing or non-string field: {key}")),
    }
}

fn req_u64(m: &BTreeMap<String, JsonVal>, key: &str, default: Option<u64>) -> Result<u64, String> {
    match (m.get(key), default) {
        (Some(JsonVal::U64(v)), _) => Ok(*v),
        (None, Some(d)) => Ok(d),
        _ => Err(format!("missing or non-u64 field: {key}")),
    }
}

pub fn run_cli(cases: &[CaseDef], compiler: &str, flags: &str) -> i32 {
    let worker = std::env::args().any(|a| a == "--worker");
    if !worker {
        for c in cases {
            for col in &c.columns {
                let mut k = match (c.prepare)(col, 1) {
                    Ok(k) => k,
                    Err(e) => {
                        eprintln!("[FAIL] {}: {e}", c.id);
                        return 1;
                    }
                };
                k.restore(1);
                compiler_fence(Ordering::SeqCst);
                let t0 = Instant::now();
                compiler_fence(Ordering::SeqCst);
                k.run_batch(1);
                compiler_fence(Ordering::SeqCst);
                let ns = t0.elapsed().as_nanos().max(1);
                let vr = k.verify(1);
                if !vr.ok {
                    eprintln!("[FAIL] {} ({col}): {}", c.id, vr.error);
                    return 1;
                }
                println!("[OK] {} [{col}] {ns} ns digest={:016x}", c.id, vr.digest);
            }
        }
        return 0;
    }

    let stdin = io::stdin();
    let mut stdout = io::stdout();
    let mut prepared: Option<(usize, Box<dyn Kernel>)> = None;

    for line_res in stdin.lock().lines() {
        let line = match line_res {
            Ok(l) if !l.trim().is_empty() => l,
            Ok(_) => continue,
            Err(_) => break,
        };
        let response: Result<String, String> = (|| {
            let req = parse_flat_json(&line)?;
            let action = req_str(&req, "action")?;
            match action.as_str() {
                "info" => Ok(format!(
                    "{{\"language\":\"rust\",\"compiler\":\"{}\",\"flags\":\"{}\",\"isa\":\"{}\"}}",
                    json_escape(compiler),
                    json_escape(flags),
                    std::env::consts::ARCH
                )),
                "list" => {
                    let items: Vec<String> = cases
                        .iter()
                        .map(|c| {
                            let axes: Vec<String> = c
                                .axes
                                .iter()
                                .map(|(k, v)| format!("\"{}\":\"{}\"", json_escape(k), json_escape(v)))
                                .collect();
                            let cols: Vec<String> =
                                c.columns.iter().map(|col| format!("\"{}\"", json_escape(col))).collect();
                            format!(
                                "{{\"id\":\"{}\",\"operation\":\"{}\",\"axes\":{{{}}},\"work_units\":{},\"unit\":\"{}\",\"columns\":[{}]}}",
                                json_escape(&c.id),
                                json_escape(&c.operation),
                                axes.join(","),
                                c.work_units,
                                json_escape(&c.unit),
                                cols.join(",")
                            )
                        })
                        .collect();
                    Ok(format!("{{\"cases\":[{}]}}", items.join(",")))
                }
                "prepare" => {
                    let cid = req_str(&req, "case_id")?;
                    let col = req_str(&req, "column")?;
                    let seed = req_u64(&req, "seed", Some(1))?;
                    if seed == 0 {
                        return Err("seed must be >= 1".into());
                    }
                    let idx = cases
                        .iter()
                        .position(|c| c.id == cid)
                        .ok_or_else(|| format!("Unknown case_id: {cid}"))?;
                    if !cases[idx].columns.iter().any(|allowed| allowed == &col) {
                        return Err(format!("Unsupported column: {col}"));
                    }
                    let kernel = (cases[idx].prepare)(&col, seed)?;
                    let wu = cases[idx].work_units;
                    prepared = Some((idx, kernel));
                    Ok(format!(
                        "{{\"id\":\"{}\",\"work_units\":{wu},\"ready\":true}}",
                        json_escape(&cid)
                    ))
                }
                "batch" => {
                    let (idx, kernel) = prepared.as_mut().ok_or("batch before prepare")?;
                    let cid = req_str(&req, "case_id")?;
                    if cid != cases[*idx].id {
                        return Err("batch case_id does not match prepared case".into());
                    }
                    let batch_u64 = req_u64(&req, "batch", None)?;
                    if batch_u64 < 1 {
                        return Err("batch must be >= 1".into());
                    }
                    let batch = batch_u64 as usize;
                    kernel.restore(batch);
                    compiler_fence(Ordering::SeqCst);
                    let t0 = Instant::now();
                    compiler_fence(Ordering::SeqCst);
                    kernel.run_batch(batch);
                    compiler_fence(Ordering::SeqCst);
                    let elapsed_ns = t0.elapsed().as_nanos().max(1);
                    let vr = kernel.verify(batch);
                    if !vr.ok {
                        return Err(format!("Verification failed: {}", vr.error));
                    }
                    let mut aux = Vec::with_capacity(vr.aux.len());
                    for (k, v) in &vr.aux {
                        if !v.is_finite() {
                            return Err(format!("Non-finite aux metric: {k}"));
                        }
                        aux.push(format!("\"{}\":{v}", json_escape(k)));
                    }
                    let peb = match vr.peak_extra_bytes {
                        Some(b) => format!(",\"resources\":{{\"peak_extra_bytes\":{b}}}"),
                        None => String::new(),
                    };
                    Ok(format!(
                        "{{\"elapsed_ns\":{elapsed_ns},\"batch\":{batch},\"work_units_per_call\":{},\"digest\":\"{:016x}\",\"verified\":true{peb},\"aux\":{{{}}}}}",
                        cases[*idx].work_units,
                        vr.digest,
                        aux.join(",")
                    ))
                }
                other => Err(format!("Unknown action: {other}")),
            }
        })();

        match response {
            Ok(json) => {
                let _ = writeln!(stdout, "{json}");
                let _ = stdout.flush();
            }
            Err(err) => {
                let _ = writeln!(stdout, "{{\"error\":\"{}\"}}", json_escape(&err));
                let _ = stdout.flush();
                return 1;
            }
        }
    }
    0
}
