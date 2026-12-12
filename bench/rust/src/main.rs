// SPDX-License-Identifier: MIT
#![forbid(unsafe_code)]

//! Foundry `benchkit.ipc.v1` benchmark worker for pure-Rust `flexser` against
//! `serde_json` and `quick-xml` across JSON, XML/SVG, TOML, YAML, MessagePack,
//! and the Apache Arrow C Data Interface.

mod benchkit_sdk;

use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::sync::{Mutex, OnceLock};

use benchkit_sdk::{CaseDef, Kernel, VerifyResult, black_box, fnv1a64, run_cli};
use flexser::arrow::{ColumnBuffer, StructBatch, export_to_c, import_scoped_view};
use flexser::{Document, Node, NodeKind};
use quick_xml::events::Event;
use quick_xml::reader::Reader as XmlReader;

fn mix64(mut x: u64) -> u64 {
    x = x.wrapping_add(0x9e37_79b9_7f4a_7c15);
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    x ^ (x >> 31)
}

type FixtureMap = BTreeMap<(&'static str, u64), &'static [u8]>;

fn intern_fixture(
    tag: &'static str,
    seed: u64,
    build: impl FnOnce(u64) -> Vec<u8>,
) -> &'static [u8] {
    static CACHE: OnceLock<Mutex<FixtureMap>> = OnceLock::new();
    let mutex = CACHE.get_or_init(|| Mutex::new(BTreeMap::new()));
    let mut guard = mutex.lock().expect("fixture cache mutex poisoned");
    if let Some(&slice) = guard.get(&(tag, seed)) {
        return slice;
    }
    let leaked: &'static [u8] = Box::leak(build(seed).into_boxed_slice());
    guard.insert((tag, seed), leaked);
    leaked
}

fn make_records_json(seed: u64) -> Vec<u8> {
    let bias = seed % 997;
    let mut s = String::with_capacity(160_000);
    s.push_str("{\"jobs\":[");
    for i in 0..2000_u64 {
        if i > 0 {
            s.push(',');
        }
        let id = i + bias;
        let score = 0.125 + (i as f64);
        let active = ((id & 1) == 0).to_string();
        let _ = write!(
            s,
            "{{\"id\":{id},\"name\":\"gateway-canary\",\"score\":{score:.3},\"active\":{active}}}"
        );
    }
    s.push_str("]}");
    s.into_bytes()
}

fn make_pretty_catalog_json(seed: u64) -> Vec<u8> {
    let bias = (seed % 509) as i64;
    let mut s = String::with_capacity(120_000);
    s.push_str("{\n  \"areaNames\": {\n");
    for i in 0..24_i64 {
        let sep = if i + 1 < 24 { "," } else { "" };
        let _ = writeln!(
            s,
            "    \"area_{i}\": \"Orchestra Section {}\"{sep}",
            i + bias
        );
    }
    s.push_str("  },\n  \"events\": [\n");
    for i in 0..180_i64 {
        let sep = if i + 1 < 180 { "," } else { "" };
        let free = if (i + bias) % 3 == 0 { "true" } else { "false" };
        let _ = writeln!(
            s,
            "    {{\n      \"id\": {},\n      \"name\": \"Symphony Gala Concert #{i}\",\n      \"subTopicIds\": [{}, {}],\n      \"free\": {free}\n    }}{sep}",
            100_000 + bias + i,
            (i + bias) % 17,
            (i + 3) % 29
        );
    }
    s.push_str("  ],\n  \"performances\": [\n");
    for i in 0..300_i64 {
        let sep = if i + 1 < 300 { "," } else { "" };
        let p1 = 4500 + ((i + bias) % 10) * 500;
        let p2 = 8500 + ((i + bias) % 10) * 500;
        let _ = writeln!(
            s,
            "    {{\n      \"eventId\": {},\n      \"id\": {},\n      \"venueCode\": \"HALL_{}\",\n      \"start\": {},\n      \"prices\": [\n        {{ \"seatCategoryId\": 1, \"amount\": {p1} }},\n        {{ \"seatCategoryId\": 2, \"amount\": {p2} }}\n      ]\n    }}{sep}",
            100_000 + bias + (i % 180),
            900_000 + bias + i,
            i % 12,
            1_735_689_600_000_i64 + i * 3_600_000
        );
    }
    s.push_str("  ]\n}\n");
    s.into_bytes()
}

fn make_geometry_json(seed: u64) -> Vec<u8> {
    let shift = ((seed % 197) as f64) * 0.01;
    let mut s = String::with_capacity(110_000);
    s.push_str("{\"type\":\"FeatureCollection\",\"features\":[");
    for f in 0..24_i32 {
        if f > 0 {
            s.push(',');
        }
        let _ = write!(
            s,
            "{{\"type\":\"Feature\",\"properties\":{{\"name\":\"Region_{f}\"}},\"geometry\":{{\"type\":\"Polygon\",\"coordinates\":[["
        );
        for pt in 0..140_i32 {
            if pt > 0 {
                s.push(',');
            }
            let lon = -141.001_234 + shift + f64::from(f) * 0.45 + f64::from(pt) * 0.013_579;
            let lat =
                41.676_543 + shift + f64::from(f) * 0.25 + (f64::from(pt) * 0.1).sin() * 2.345_678;
            let _ = write!(s, "[{lon:.6},{lat:.6}]");
        }
        s.push_str("]]}}");
    }
    s.push_str("]}");
    s.into_bytes()
}

fn make_feed_json(seed: u64) -> Vec<u8> {
    let bias = seed % 991;
    let mut s = String::with_capacity(170_000);
    s.push_str("{\"statuses\":[");
    for i in 0..450_u64 {
        if i > 0 {
            s.push(',');
        }
        let id = 1_800_000_000_000 + bias + i;
        let item_no = i + bias;
        let uid = 500_000 + i;
        let verified = if (i & 3) == 0 { "true" } else { "false" };
        let followers = 1200 + i * 7;
        let retweets = ((i + bias) * 13) % 500;
        let fav = if (i & 1) == 0 { "true" } else { "false" };
        let _ = write!(
            s,
            "{{\"id\":{id},\"text\":\"高速解析器基准 #Flexser Line 1\\nLine 2 with \\\"quoted\\\" & \\\\backslash\\\\ and 日本語 — item {item_no}\",\"source\":\"<span class=\\\"app\\\">Flexser Client</span>\",\"user\":{{\"id\":{uid},\"screen_name\":\"engineer_{i}\",\"bio\":\"Systems & SIMD Engine\",\"verified\":{verified},\"followers_count\":{followers}}},\"retweet_count\":{retweets},\"favorited\":{fav}}}"
        );
    }
    s.push_str("]}");
    s.into_bytes()
}

fn make_svg_xml(seed: u64) -> Vec<u8> {
    let bias = seed % 503;
    let mut s = String::with_capacity(195_000);
    s.push_str("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 800 600\">\n");
    for i in 0..1500_u64 {
        let _ = writeln!(
            s,
            "<path id=\"line-{}\" fill=\"none\" stroke=\"#36455c\" stroke-width=\"2\" d=\"M10 15 C 32 17, 12 88, 120 55 S 250 30, 260 40 Z\"/>",
            i + bias
        );
    }
    s.push_str("</svg>\n");
    s.into_bytes()
}

fn make_toml_cluster(seed: u64) -> (Vec<u8>, Vec<u8>) {
    let bias = (seed % 499) as i64;
    let mut toml_wire = String::with_capacity(38_000);
    let mut eq_json = String::with_capacity(32_000);
    eq_json.push_str("{\"nodes\":{");
    for i in 0..600_i64 {
        let port = 8000 + bias + (i & 63);
        let _ = writeln!(
            toml_wire,
            "[nodes.node_{i}]\nhost = \"10.0.24.11\"\nport = {port}"
        );
        if i > 0 {
            eq_json.push(',');
        }
        let _ = write!(
            eq_json,
            "\"node_{i}\":{{\"host\":\"10.0.24.11\",\"port\":{port}}}"
        );
    }
    eq_json.push_str("}}");
    (toml_wire.into_bytes(), eq_json.into_bytes())
}

fn make_yaml_services(seed: u64) -> (Vec<u8>, Vec<u8>) {
    let bias = (seed % 499) as i64;
    let mut yaml_wire = String::with_capacity(32_000);
    let mut eq_json = String::with_capacity(30_000);
    yaml_wire.push_str("services:\n");
    eq_json.push_str("{\"services\":[");
    for i in 0..600_i64 {
        let port = 8000 + bias + (i & 63);
        let _ = writeln!(
            yaml_wire,
            "  - name: node_{i}\n    port: {port}\n    ready: true"
        );
        if i > 0 {
            eq_json.push(',');
        }
        let _ = write!(
            eq_json,
            "{{\"name\":\"node_{i}\",\"port\":{port},\"ready\":true}}"
        );
    }
    eq_json.push_str("]}");
    (yaml_wire.into_bytes(), eq_json.into_bytes())
}

fn make_msgpack_records(seed: u64) -> (Vec<u8>, Vec<u8>) {
    let json_bytes = make_records_json(seed);
    let doc = flexser::json::parse(&json_bytes).expect("records JSON fixture must parse");
    let mp_bytes = flexser::msgpack::write_bytes(&doc);
    (mp_bytes, json_bytes)
}

fn count_flexser_values(node: Node<'_, '_>) -> usize {
    match node.kind() {
        NodeKind::Object | NodeKind::Array => {
            1 + node.children().map(count_flexser_values).sum::<usize>()
        }
        _ => 1,
    }
}

fn count_serde_values(val: &serde_json::Value) -> usize {
    match val {
        serde_json::Value::Array(items) => 1 + items.iter().map(count_serde_values).sum::<usize>(),
        serde_json::Value::Object(map) => 1 + map.values().map(count_serde_values).sum::<usize>(),
        _ => 1,
    }
}

struct JsonDomReadKernel {
    use_flexser: bool,
    raw: &'static [u8],
    doc: Document<'static>,
    last_serde: Option<serde_json::Value>,
    expected_vals: usize,
    last_metric: usize,
}

impl JsonDomReadKernel {
    fn new(col: &str, raw: &'static [u8]) -> Result<Self, String> {
        let oracle: serde_json::Value =
            serde_json::from_slice(raw).map_err(|e| format!("serde_json oracle failed: {e}"))?;
        let expected_vals = count_serde_values(&oracle);
        Ok(Self {
            use_flexser: col.starts_with("flexser/"),
            raw,
            doc: Document::new(),
            last_serde: None,
            expected_vals,
            last_metric: 0,
        })
    }
}

impl Kernel for JsonDomReadKernel {
    fn run_batch(&mut self, batch: usize) {
        for _ in 0..batch {
            if self.use_flexser {
                flexser::json::parse_into(
                    &mut self.doc,
                    black_box(self.raw),
                    flexser::json::ParseOptions::default(),
                )
                .expect("flexser::json::parse_into failed");
                self.last_metric = black_box(self.doc.node_count());
            } else {
                let v: serde_json::Value = serde_json::from_slice(black_box(self.raw))
                    .expect("serde_json::from_slice failed");
                self.last_metric = black_box(match &v {
                    serde_json::Value::Object(m) => m.len(),
                    serde_json::Value::Array(a) => a.len(),
                    _ => 1,
                });
                self.last_serde = Some(v);
            }
        }
    }

    fn verify(&mut self, _batch: usize) -> VerifyResult {
        let got_vals = if self.use_flexser {
            match self.doc.root() {
                Some(r) => count_flexser_values(r),
                None => 0,
            }
        } else {
            match &self.last_serde {
                Some(v) => count_serde_values(v),
                None => 0,
            }
        };
        if got_vals != self.expected_vals {
            return VerifyResult {
                ok: false,
                digest: 0,
                aux: BTreeMap::new(),
                peak_extra_bytes: None,
                error: format!(
                    "DOM value count mismatch: got {got_vals}, expected {}",
                    self.expected_vals
                ),
            };
        }
        VerifyResult {
            ok: true,
            digest: fnv1a64(self.raw) ^ mix64(got_vals as u64),
            aux: BTreeMap::new(),
            peak_extra_bytes: None,
            error: String::new(),
        }
    }
}

struct JsonValidateKernel {
    use_flexser: bool,
    raw: &'static [u8],
    last_ok: bool,
}

impl JsonValidateKernel {
    fn new(col: &str, seed: u64) -> Self {
        let raw = intern_fixture("records_json", seed, make_records_json);
        Self {
            use_flexser: col.starts_with("flexser/"),
            raw,
            last_ok: false,
        }
    }
}

impl Kernel for JsonValidateKernel {
    fn run_batch(&mut self, batch: usize) {
        for _ in 0..batch {
            let ok = if self.use_flexser {
                flexser::json::validate(black_box(self.raw)).is_ok()
            } else {
                serde_json::from_slice::<serde::de::IgnoredAny>(black_box(self.raw)).is_ok()
            };
            self.last_ok = black_box(ok);
        }
    }

    fn verify(&mut self, _batch: usize) -> VerifyResult {
        if !self.last_ok {
            return VerifyResult {
                ok: false,
                digest: 0,
                aux: BTreeMap::new(),
                peak_extra_bytes: None,
                error: "JSON validation returned false".into(),
            };
        }
        let edge_sum = if self.use_flexser {
            let Ok(doc) = flexser::json::parse(self.raw) else {
                return VerifyResult {
                    ok: false,
                    digest: 0,
                    aux: BTreeMap::new(),
                    peak_extra_bytes: None,
                    error: "flexser::json::parse verification failed".into(),
                };
            };
            let jobs = doc.root().and_then(|r| r.get("jobs")).expect("jobs array");
            let n = jobs.len();
            let first = jobs
                .at(0)
                .and_then(|j| j.get("id"))
                .and_then(Node::as_i64)
                .unwrap_or(0);
            let last = jobs
                .at(n.saturating_sub(1))
                .and_then(|j| j.get("id"))
                .and_then(Node::as_i64)
                .unwrap_or(0);
            (first as u64) + (last as u64) + (n as u64)
        } else {
            let v: serde_json::Value =
                serde_json::from_slice(self.raw).expect("serde_json verification failed");
            let arr = v["jobs"].as_array().expect("jobs array");
            let first = arr.first().and_then(|j| j["id"].as_u64()).unwrap_or(0);
            let last = arr.last().and_then(|j| j["id"].as_u64()).unwrap_or(0);
            first + last + (arr.len() as u64)
        };
        VerifyResult {
            ok: true,
            digest: fnv1a64(self.raw) ^ mix64(edge_sum),
            aux: BTreeMap::new(),
            peak_extra_bytes: None,
            error: String::new(),
        }
    }
}

struct JsonWriteKernel {
    use_flexser: bool,
    src_raw: &'static [u8],
    doc: Document<'static>,
    sval: serde_json::Value,
    expected_vals: usize,
    last_out: String,
}

impl JsonWriteKernel {
    fn new(col: &str, src_raw: &'static [u8]) -> Result<Self, String> {
        let mut doc = Document::new();
        flexser::json::parse_into(&mut doc, src_raw, flexser::json::ParseOptions::default())
            .map_err(|e| format!("flexser prep parse failed: {e}"))?;
        let sval: serde_json::Value =
            serde_json::from_slice(src_raw).map_err(|e| format!("serde_json prep failed: {e}"))?;
        let expected_vals = count_serde_values(&sval);
        Ok(Self {
            use_flexser: col.starts_with("flexser/"),
            src_raw,
            doc,
            sval,
            expected_vals,
            last_out: String::new(),
        })
    }
}

impl Kernel for JsonWriteKernel {
    fn run_batch(&mut self, batch: usize) {
        for _ in 0..batch {
            let s = if self.use_flexser {
                flexser::json::write_string(black_box(&self.doc))
            } else {
                serde_json::to_string(black_box(&self.sval)).expect("serde_json::to_string failed")
            };
            self.last_out = black_box(s);
        }
    }

    fn verify(&mut self, _batch: usize) -> VerifyResult {
        let parsed: serde_json::Value = match serde_json::from_str(&self.last_out) {
            Ok(v) => v,
            Err(e) => {
                return VerifyResult {
                    ok: false,
                    digest: 0,
                    aux: BTreeMap::new(),
                    peak_extra_bytes: None,
                    error: format!("serialized JSON invalid: {e}"),
                };
            }
        };
        let got_vals = count_serde_values(&parsed);
        if got_vals != self.expected_vals {
            return VerifyResult {
                ok: false,
                digest: 0,
                aux: BTreeMap::new(),
                peak_extra_bytes: None,
                error: format!(
                    "roundtrip node count mismatch: got {got_vals}, expected {}",
                    self.expected_vals
                ),
            };
        }
        VerifyResult {
            ok: true,
            digest: fnv1a64(self.src_raw) ^ mix64(got_vals as u64),
            aux: BTreeMap::new(),
            peak_extra_bytes: None,
            error: String::new(),
        }
    }
}

struct XmlSvgKernel {
    use_flexser: bool,
    seed: u64,
    raw: &'static [u8],
    doc: Document<'static>,
    last_paths: usize,
    first_id_matches: bool,
}

impl XmlSvgKernel {
    fn new(col: &str, seed: u64) -> Self {
        let raw = intern_fixture("svg_xml", seed, make_svg_xml);
        Self {
            use_flexser: col.starts_with("flexser/"),
            seed,
            raw,
            doc: Document::new(),
            last_paths: 0,
            first_id_matches: false,
        }
    }
}

impl Kernel for XmlSvgKernel {
    fn run_batch(&mut self, batch: usize) {
        let expected_first = format!("line-{}", self.seed % 503);
        for _ in 0..batch {
            if self.use_flexser {
                flexser::xml::parse_into(
                    &mut self.doc,
                    black_box(self.raw),
                    flexser::xml::ParseOptions::default(),
                )
                .expect("flexser::xml::parse_into failed");
                let root = self.doc.root().expect("svg root");
                let mut count = 0_usize;
                let mut first_ok = false;
                for child in root.children() {
                    if child.is_element() {
                        if count == 0 {
                            first_ok = child.attr("id").is_some_and(|v| v == expected_first);
                        }
                        count += 1;
                    }
                }
                self.last_paths = black_box(count);
                self.first_id_matches = first_ok;
            } else {
                let mut reader = XmlReader::from_reader(black_box(self.raw));
                let mut count = 0_usize;
                let mut first_ok = false;
                loop {
                    match reader.read_event().expect("quick-xml read_event failed") {
                        Event::Empty(e) | Event::Start(e) => {
                            if e.name().as_ref() == b"path" {
                                if count == 0 {
                                    for attr in e.attributes().flatten() {
                                        if attr.key.as_ref() == b"id" {
                                            first_ok =
                                                attr.value.as_ref() == expected_first.as_bytes();
                                        }
                                    }
                                }
                                count += 1;
                            }
                        }
                        Event::Eof => break,
                        _ => {}
                    }
                }
                self.last_paths = black_box(count);
                self.first_id_matches = first_ok;
            }
        }
    }

    fn verify(&mut self, _batch: usize) -> VerifyResult {
        if self.last_paths != 1500 || !self.first_id_matches {
            return VerifyResult {
                ok: false,
                digest: 0,
                aux: BTreeMap::new(),
                peak_extra_bytes: None,
                error: format!(
                    "SVG mismatch: paths={} first_id_ok={}",
                    self.last_paths, self.first_id_matches
                ),
            };
        }
        VerifyResult {
            ok: true,
            digest: fnv1a64(self.raw) ^ mix64(1500 ^ (self.seed % 503)),
            aux: BTreeMap::new(),
            peak_extra_bytes: None,
            error: String::new(),
        }
    }
}

#[derive(Clone, Copy)]
enum DialectKind {
    Toml,
    Yaml,
    MsgPackArrow,
}

struct MultiDialectKernel {
    kind: DialectKind,
    use_flexser: bool,
    seed: u64,
    wire: &'static [u8],
    eq_json: &'static [u8],
    doc: Document<'static>,
    last_count: usize,
    last_first_num: i64,
}

impl MultiDialectKernel {
    fn new(kind: DialectKind, col: &str, seed: u64) -> Self {
        let (wire, eq_json) = match kind {
            DialectKind::Toml => {
                let w = intern_fixture("toml_wire", seed, |s| make_toml_cluster(s).0);
                let j = intern_fixture("toml_json", seed, |s| make_toml_cluster(s).1);
                (w, j)
            }
            DialectKind::Yaml => {
                let w = intern_fixture("yaml_wire", seed, |s| make_yaml_services(s).0);
                let j = intern_fixture("yaml_json", seed, |s| make_yaml_services(s).1);
                (w, j)
            }
            DialectKind::MsgPackArrow => {
                let w = intern_fixture("mp_wire", seed, |s| make_msgpack_records(s).0);
                let j = intern_fixture("records_json", seed, make_records_json);
                (w, j)
            }
        };
        Self {
            kind,
            use_flexser: col.starts_with("flexser/"),
            seed,
            wire,
            eq_json,
            doc: Document::new(),
            last_count: 0,
            last_first_num: -1,
        }
    }
}

impl Kernel for MultiDialectKernel {
    fn run_batch(&mut self, batch: usize) {
        for _ in 0..batch {
            if !self.use_flexser {
                let v: serde_json::Value = serde_json::from_slice(black_box(self.eq_json))
                    .expect("serde_json reference parse failed");
                match self.kind {
                    DialectKind::Toml => {
                        let nodes = v["nodes"].as_object().expect("nodes object");
                        self.last_count = nodes.len();
                        self.last_first_num = nodes["node_0"]["port"].as_i64().unwrap_or(-1);
                    }
                    DialectKind::Yaml => {
                        let svcs = v["services"].as_array().expect("services array");
                        self.last_count = svcs.len();
                        self.last_first_num = svcs[0]["port"].as_i64().unwrap_or(-1);
                    }
                    DialectKind::MsgPackArrow => {
                        let jobs = v["jobs"].as_array().expect("jobs array");
                        self.last_count = jobs.len();
                        self.last_first_num = jobs[0]["id"].as_i64().unwrap_or(-1);
                    }
                }
                black_box((self.last_count, self.last_first_num));
                continue;
            }

            match self.kind {
                DialectKind::Toml => {
                    flexser::toml::parse_into(&mut self.doc, black_box(self.wire))
                        .expect("flexser::toml::parse_into failed");
                    let nodes = self
                        .doc
                        .root()
                        .and_then(|r| r.get("nodes"))
                        .expect("toml nodes table");
                    self.last_count = nodes.len();
                    self.last_first_num = nodes
                        .get("node_0")
                        .and_then(|n| n.get("port"))
                        .and_then(Node::as_i64)
                        .unwrap_or(-1);
                }
                DialectKind::Yaml => {
                    flexser::yaml::parse_into(&mut self.doc, black_box(self.wire))
                        .expect("flexser::yaml::parse_into failed");
                    let svcs = self
                        .doc
                        .root()
                        .and_then(|r| r.get("services"))
                        .expect("yaml services seq");
                    self.last_count = svcs.len();
                    self.last_first_num = svcs
                        .at(0)
                        .and_then(|n| n.get("port"))
                        .and_then(Node::as_i64)
                        .unwrap_or(-1);
                }
                DialectKind::MsgPackArrow => {
                    flexser::msgpack::parse_into(&mut self.doc, black_box(self.wire))
                        .expect("flexser::msgpack::parse_into failed");
                    let jobs = self
                        .doc
                        .root()
                        .and_then(|r| r.get("jobs"))
                        .expect("msgpack jobs seq");
                    let n = jobs.len();
                    let mut ids = Vec::with_capacity(n);
                    let mut scores = Vec::with_capacity(n);
                    let mut names = Vec::with_capacity(n);
                    for item in jobs.children() {
                        ids.push(item.get("id").and_then(Node::as_i64).unwrap_or(0));
                        scores.push(item.get("score").and_then(Node::as_f64).unwrap_or(0.0));
                        names.push(item.get("name").and_then(Node::as_str).unwrap_or(""));
                    }
                    let batch_buf = StructBatch::new(vec![
                        ("id", ColumnBuffer::Int64(ids)),
                        ("score", ColumnBuffer::Float64(scores)),
                        (
                            "name",
                            ColumnBuffer::from_strings(&names).expect("utf8 column"),
                        ),
                    ])
                    .expect("StructBatch::new");
                    let (schema, array) = export_to_c(batch_buf);
                    let view = import_scoped_view(&schema, &array).expect("import_scoped_view");
                    self.last_count = view.num_rows();
                    self.last_first_num = view
                        .i64_column("id")
                        .and_then(|s| s.first().copied())
                        .unwrap_or(-1);
                }
            }
            black_box((self.last_count, self.last_first_num));
        }
    }

    fn verify(&mut self, _batch: usize) -> VerifyResult {
        let (exp_count, exp_first) = match self.kind {
            DialectKind::Toml | DialectKind::Yaml => (600_usize, 8000 + ((self.seed % 499) as i64)),
            DialectKind::MsgPackArrow => (2000_usize, (self.seed % 997) as i64),
        };
        if self.last_count != exp_count || self.last_first_num != exp_first {
            return VerifyResult {
                ok: false,
                digest: 0,
                aux: BTreeMap::new(),
                peak_extra_bytes: None,
                error: format!(
                    "multi_dialect mismatch: got ({}, {}), expected ({exp_count}, {exp_first})",
                    self.last_count, self.last_first_num
                ),
            };
        }
        let digest = mix64(
            (self.last_count as u64)
                ^ ((self.last_first_num as u64) << 16)
                ^ self.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15),
        );
        VerifyResult {
            ok: true,
            digest,
            aux: BTreeMap::new(),
            peak_extra_bytes: None,
            error: String::new(),
        }
    }
}

fn json_cols() -> Vec<String> {
    vec!["flexser/serial".into(), "serde-json/serial".into()]
}

fn xml_cols() -> Vec<String> {
    vec!["flexser/serial".into(), "quick-xml/serial".into()]
}

fn main() {
    let sample_cat = intern_fixture("catalog_json", 1, make_pretty_catalog_json);
    let sample_geo = intern_fixture("geo_json", 1, make_geometry_json);
    let sample_feed = intern_fixture("feed_json", 1, make_feed_json);
    let sample_rec = intern_fixture("records_json", 1, make_records_json);
    let sample_svg = intern_fixture("svg_xml", 1, make_svg_xml);
    let sample_toml = intern_fixture("toml_wire", 1, |s| make_toml_cluster(s).0);
    let sample_yaml = intern_fixture("yaml_wire", 1, |s| make_yaml_services(s).0);
    let sample_mp = intern_fixture("mp_wire", 1, |s| make_msgpack_records(s).0);

    let cases = vec![
        CaseDef {
            id: "json_read/dom_catalog@serial".into(),
            operation: "json_read".into(),
            axes: BTreeMap::from([("workload".into(), "dom_catalog".into())]),
            work_units: sample_cat.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                let raw = intern_fixture("catalog_json", seed, make_pretty_catalog_json);
                Ok(Box::new(JsonDomReadKernel::new(col, raw)?))
            }),
        },
        CaseDef {
            id: "json_read/dom_geometry@serial".into(),
            operation: "json_read".into(),
            axes: BTreeMap::from([("workload".into(), "dom_geometry".into())]),
            work_units: sample_geo.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                let raw = intern_fixture("geo_json", seed, make_geometry_json);
                Ok(Box::new(JsonDomReadKernel::new(col, raw)?))
            }),
        },
        CaseDef {
            id: "json_read/dom_utf8_feed@serial".into(),
            operation: "json_read".into(),
            axes: BTreeMap::from([("workload".into(), "dom_utf8_feed".into())]),
            work_units: sample_feed.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                let raw = intern_fixture("feed_json", seed, make_feed_json);
                Ok(Box::new(JsonDomReadKernel::new(col, raw)?))
            }),
        },
        CaseDef {
            id: "json_read/validate_records@serial".into(),
            operation: "json_read".into(),
            axes: BTreeMap::from([("workload".into(), "validate_records".into())]),
            work_units: sample_rec.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| Ok(Box::new(JsonValidateKernel::new(col, seed)))),
        },
        CaseDef {
            id: "json_write/dom_catalog@serial".into(),
            operation: "json_write".into(),
            axes: BTreeMap::from([("workload".into(), "dom_catalog".into())]),
            work_units: sample_cat.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                let raw = intern_fixture("catalog_json", seed, make_pretty_catalog_json);
                Ok(Box::new(JsonWriteKernel::new(col, raw)?))
            }),
        },
        CaseDef {
            id: "json_write/dom_utf8_feed@serial".into(),
            operation: "json_write".into(),
            axes: BTreeMap::from([("workload".into(), "dom_utf8_feed".into())]),
            work_units: sample_feed.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                let raw = intern_fixture("feed_json", seed, make_feed_json);
                Ok(Box::new(JsonWriteKernel::new(col, raw)?))
            }),
        },
        CaseDef {
            id: "xml_markup/svg_strict_dom@serial".into(),
            operation: "xml_markup".into(),
            axes: BTreeMap::from([("workload".into(), "svg_strict_dom".into())]),
            work_units: sample_svg.len() as u64,
            unit: "bytes".into(),
            columns: xml_cols(),
            prepare: Box::new(|col, seed| Ok(Box::new(XmlSvgKernel::new(col, seed)))),
        },
        CaseDef {
            id: "multi_dialect/toml_dom@serial".into(),
            operation: "multi_dialect".into(),
            axes: BTreeMap::from([("workload".into(), "toml_dom".into())]),
            work_units: sample_toml.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                Ok(Box::new(MultiDialectKernel::new(
                    DialectKind::Toml,
                    col,
                    seed,
                )))
            }),
        },
        CaseDef {
            id: "multi_dialect/yaml_dom@serial".into(),
            operation: "multi_dialect".into(),
            axes: BTreeMap::from([("workload".into(), "yaml_dom".into())]),
            work_units: sample_yaml.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                Ok(Box::new(MultiDialectKernel::new(
                    DialectKind::Yaml,
                    col,
                    seed,
                )))
            }),
        },
        CaseDef {
            id: "multi_dialect/msgpack_arrow_bridge@serial".into(),
            operation: "multi_dialect".into(),
            axes: BTreeMap::from([("workload".into(), "msgpack_arrow_bridge".into())]),
            work_units: sample_mp.len() as u64,
            unit: "bytes".into(),
            columns: json_cols(),
            prepare: Box::new(|col, seed| {
                Ok(Box::new(MultiDialectKernel::new(
                    DialectKind::MsgPackArrow,
                    col,
                    seed,
                )))
            }),
        },
    ];

    std::process::exit(run_cli(&cases, "rustc", "-C opt-level=3 -C lto=thin"));
}
