#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run unmodified upstream fixtures against the Flexser conformance executable."""
import argparse
import datetime
import json
import pathlib
import subprocess
import sys
import xml.etree.ElementTree as ET


def run(exe, mode, path):
    return subprocess.run([exe, mode, path], capture_output=True, text=True, errors="replace")


def comparable_toml(expected, actual):
    if isinstance(expected, list):
        return isinstance(actual, list) and len(expected) == len(actual) and all(
            comparable_toml(e, a) for e, a in zip(expected, actual)
        )
    if not isinstance(actual, dict) or expected.keys() != actual.keys():
        return False
    if set(expected) == {"type", "value"} and isinstance(expected["type"], str):
        if expected["type"] != actual["type"]:
            return False
        a, b = expected["value"], actual["value"]
        kind = expected["type"]
        if kind == "float":
            if a.lower().endswith("nan"):
                return b.lower().endswith("nan")
            return float(a) == float(b)
        if kind in ("datetime", "datetime-local"):
            parse = datetime.datetime.fromisoformat
            def normalized(text):
                return text.replace("z", "Z").replace("t", "T")
            return parse(normalized(a)) == parse(normalized(b))
        if kind == "time-local":
            return datetime.time.fromisoformat(a) == datetime.time.fromisoformat(b)
        return a == b
    return all(comparable_toml(value, actual[key]) for key, value in expected.items())


def record(results, mode, case, passed, detail=""):
    results.setdefault(mode, []).append({"case": str(case), "pass": passed, "detail": detail.strip()})


def json_suite(exe, root, results):
    for prefix, expected in (("y", 0), ("n", 1)):
        for path in sorted((root / "test_parsing").glob(prefix + "_*.json")):
            for mode in ("json", "json-direct"):
                p = run(exe, mode, path)
                record(results, mode, path.name, p.returncode == expected, p.stderr)


def toml_suite(exe, root, results):
    manifest = root / "tests" / "files-toml-1.0.0"
    for entry in manifest.read_text().splitlines():
        path = root / "tests" / entry
        if path.suffix != ".toml":
            continue
        p = run(exe, "toml", path)
        if entry.startswith("invalid/"):
            record(results, "toml", entry, p.returncode == 1, p.stderr)
        elif p.returncode != 0:
            record(results, "toml", entry, False, p.stderr)
        else:
            wanted = json.loads(path.with_suffix(".json").read_bytes())
            try:
                ok = comparable_toml(wanted, json.loads(p.stdout))
            except (ValueError, KeyError, TypeError):
                ok = False
            record(results, "toml", entry, ok, "" if ok else p.stdout)


def yaml_suite(exe, root, results):
    for path in sorted(root.glob("**/in.yaml")):
        case = path.parent.relative_to(root)
        p = run(exe, "yaml", path)
        bad = path.with_name("error").exists()
        record(results, "yaml-syntax", case, p.returncode == (1 if bad else 0), p.stderr)
        expected = path.with_name("in.json")
        if not bad and expected.exists():
            try:
                want = json.loads(expected.read_bytes())
            except ValueError:
                continue  # in.json may be a stream of multiple JSON values
            try:
                ok = p.returncode == 0 and json.loads(p.stdout) == want
            except ValueError:
                ok = False
            record(results, "yaml-json", case, ok, "" if ok else p.stderr or p.stdout)


def xml_suite(exe, manifest, results):
    catalog = ET.parse(manifest).getroot()
    xml_base = "{http://www.w3.org/XML/1998/namespace}base"

    def visit(group, directory, inherited):
        directory = directory / group.get(xml_base, "")
        profile = inherited | group.attrib
        for child in group:
            if child.tag != "TEST":
                visit(child, directory, profile)
                continue
            attributes = profile | child.attrib
            version = attributes.get("VERSION", "1.0")
            if (version != "1.0" or attributes.get("NAMESPACE") == "yes" or
                    attributes.get("RECOMMENDATION", "").startswith("NS")):
                continue
            edition = attributes.get("EDITION", "").split()
            if edition and "5" not in edition:
                continue
            kind = attributes.get("TYPE")
            if kind not in ("valid", "invalid", "not-wf"):
                continue
            path = directory / child.get(xml_base, "") / child.attrib["URI"]
            # The W3C 2013 catalog mislocates this group under namespaces/misc.
            if not path.exists() and directory == manifest.parent / "eduni/namespaces/misc":
                path = manifest.parent / "eduni/misc" / child.attrib["URI"]
            expected = 1 if kind == "not-wf" else 0
            p = run(exe, "xml", path)
            category = "xml-external" if attributes.get("ENTITIES", "none") != "none" else "xml-local"
            record(results, category, child.get("ID", path.name), p.returncode == expected, p.stderr)

    visit(catalog, manifest.parent, {})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=pathlib.Path)
    parser.add_argument("--json", type=pathlib.Path)
    parser.add_argument("--toml", type=pathlib.Path)
    parser.add_argument("--yaml", type=pathlib.Path)
    parser.add_argument("--xml-catalog", type=pathlib.Path, help="expanded XMLTS catalog next to its fixtures")
    parser.add_argument("--output", type=pathlib.Path)
    options = parser.parse_args()
    exe = options.executable.resolve()
    results = {}
    for path, suite in ((options.json, json_suite), (options.toml, toml_suite),
                        (options.yaml, yaml_suite), (options.xml_catalog, xml_suite)):
        if path:
            suite(exe, path, results)
    for name, cases in results.items():
        failures = [case for case in cases if not case["pass"]]
        print(f"{name}: {len(cases) - len(failures)}/{len(cases)}")
        for case in failures[:30]:
            print(f"  FAIL {case['case']} {case['detail'][:110]}")
    if options.output:
        options.output.write_text(json.dumps(results, ensure_ascii=False, indent=2) + "\n")
    return 1 if any(not x["pass"] for cases in results.values() for x in cases) else 0


if __name__ == "__main__":
    sys.exit(main())
