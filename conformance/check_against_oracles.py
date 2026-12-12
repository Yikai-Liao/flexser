#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Deterministic differential checks against the Python standard library."""
import argparse
import json
import pathlib
import random
import subprocess
from xml.parsers import expat


def status(executable, fmt, wire):
    process = subprocess.run([executable, fmt], input=wire, capture_output=True, timeout=10)
    if process.returncode not in (0, 1):
        raise RuntimeError(f"{fmt} exited {process.returncode}")
    return process.returncode == 0


def json_cases(rng):
    for i in range(320):
        keys = ("name", "items", "literal", "message")
        values = [rng.randrange(-10**20, 10**20), [None, True, i], '"\u1234\n', {"empty": []}]
        pairs = list(zip(keys, values))
        rng.shuffle(pairs)
        wire = json.dumps(dict(pairs), ensure_ascii=rng.choice((False, True))).encode()
        yield wire
        pos = rng.randrange(len(wire))
        replacement = rng.choice([b"", b"]", b",,", b"\x00", b"\v", b"?", b"{"])
        yield wire[:pos] + replacement + wire[pos + 1:]


def xml_cases():
    for i in range(0, 192):
        text = b"x" * i + b'\"literal text with quotes\"'
        root = b'<root>' + text
        yield root + b'<path attribute="number>0" another="1&#10;2"/>tail</root>'
        yield root + b'<path a="x" a="y&amp;z"/></root>'
        yield root + b'<path v="\xc0\xaf"/></root>'
        yield root + b'<![CDATA[&a <b>\r\n]]><!--valid--></root>'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=pathlib.Path)
    executable = parser.parse_args().executable.resolve()
    totals = {"json": 0, "json-direct": 0, "xml": 0}

    def verify(modes, wire, expected):
        for mode in modes:
            assert status(executable, mode, wire) == expected, (mode, wire, expected)
            totals[mode] += 1

    for wire in json_cases(random.Random(20261203)):
        try:
            json.loads(wire)
            expected = True
        except (ValueError, UnicodeError):
            expected = False
        verify(("json", "json-direct"), wire, expected)

    for wire in xml_cases():
        try:
            expat.ParserCreate().Parse(wire, True)
            expected = True
        except expat.ExpatError:
            expected = False
        verify(("xml",), wire, expected)

    for mode, total in totals.items():
        print(f"{mode}: {total}/{total} matched the independent reference parser")


if __name__ == "__main__":
    main()
