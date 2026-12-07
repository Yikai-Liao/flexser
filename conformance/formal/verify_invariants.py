#!/usr/bin/env python3
# Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
"""Zero-drift Z3 SMT formal verification of Flexser core engine invariants.

Queries the compiled conformance binary (`flexser_conformance formal-contract`)
for authoritative compile-time margins, sentinel thresholds, and live C++ SWAR
outputs, then proves 12 machine-checked safety and bit-vector equivalence
theorems across the full state space.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import time
from typing import Callable

from z3 import (
    And,
    BitVec,
    BitVecVal,
    BoolVal,
    Extract,
    If,
    Int,
    LShR,
    Not,
    Or,
    Solver,
    UGE,
    UGT,
    ULE,
    ULT,
    unsat,
)

MASK64 = (1 << 64) - 1


def load_contract(executable: pathlib.Path) -> dict:
    proc = subprocess.run(
        [str(executable), "formal-contract"],
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    )
    return json.loads(proc.stdout)


def py_swar_digit_run8(w: int) -> int:
    k_zero = 0x3030303030303030
    k_gt9 = 0x4646464646464646
    k_hi = 0x8080808080808080
    mask = (((w - k_zero) & MASK64) | ((w + k_gt9) & MASK64)) & k_hi
    if mask == 0:
        return 8
    return ((mask & -mask).bit_length() - 1) >> 3


def py_quote_bs_ctrl_mask(w: int, qbyte: int) -> int:
    k_one = 0x0101010101010101
    k_20 = 0x2020202020202020
    k_hi = 0x8080808080808080
    xq = w ^ (k_one * qbyte)
    xb = w ^ (k_one * ord("\\"))
    mq = ((xq - k_one) & MASK64) & (~xq & MASK64)
    mb = ((xb - k_one) & MASK64) & (~xb & MASK64)
    mc = ((w - k_20) & MASK64) & (~w & MASK64)
    return (mq | mb | mc) & k_hi


def py_prefix_xor_64_swar(bits: int, carry: int) -> tuple[int, int]:
    x = bits & MASK64
    x ^= (x << 1) & MASK64
    x ^= (x << 2) & MASK64
    x ^= (x << 4) & MASK64
    x ^= (x << 8) & MASK64
    x ^= (x << 16) & MASK64
    x ^= (x << 32) & MASK64
    x ^= carry & MASK64
    next_carry = (0 - (x >> 63)) & MASK64
    return x, next_carry


def verify_cpp_model_anchor(contract: dict) -> None:
    """Ensure Python/Z3 bit-level formulas match the compiled C++ binary bit-for-bit."""
    for sample in contract["swar_samples"]:
        w = int(sample["w"])
        assert py_swar_digit_run8(w) == sample["digit_run8"], f"digit_run8 drift on {w:#x}"
        assert py_quote_bs_ctrl_mask(w, ord('"')) == int(sample["dq_mask"]), f"dq_mask drift on {w:#x}"
        assert py_quote_bs_ctrl_mask(w, ord("'")) == int(sample["sq_mask"]), f"sq_mask drift on {w:#x}"
        px0, c0 = py_prefix_xor_64_swar(w, 0)
        px1, c1 = py_prefix_xor_64_swar(w, MASK64)
        assert (px0, c0) == (int(sample["pxor0"]), int(sample["carry0"])), f"pxor0 drift on {w:#x}"
        assert (px1, c1) == (int(sample["pxor1"]), int(sample["carry1"])), f"pxor1 drift on {w:#x}"

    for tb in contract["brace_tape_bounds"]:
        n, md = tb["len"], tb["max_depth"]
        expected = ((n + min(n, md)) // 2) + 16
        assert tb["reserved"] == expected, f"max_brace_tape_nodes drift on {(n, md)}"


def prove_unsat(name: str, build_negation: Callable[[Solver], None]) -> float:
    t0 = time.perf_counter()
    solver = Solver()
    build_negation(solver)
    res = solver.check()
    dt_ms = (time.perf_counter() - t0) * 1000.0
    if res != unsat:
        model = solver.model() if str(res) == "sat" else None
        raise AssertionError(f"[FORMAL FAIL] {name}: solver returned {res}, counterexample={model}")
    return dt_ms


def run_all_proofs(contract: dict) -> list[tuple[str, float]]:
    c = contract["constants"]
    results: list[tuple[str, float]] = []

    def add_proof(name: str, fn: Callable[[Solver], None]) -> None:
        results.append((name, prove_unsat(name, fn)))

    # 1. SafeInputWindow<Margin>: BOM stripping + clamping never underflows or exceeds end
    def p_safe_window(s: Solver) -> None:
        raw_len = Int("raw_len")
        bom = Int("bom")
        margin = Int("margin")
        sv_len = raw_len - bom
        safe_off = If(sv_len >= margin, sv_len - margin, 0)
        s.add(raw_len >= 0, Or(bom == 0, And(bom == 3, raw_len >= 3)))
        s.add(margin >= 1)
        s.add(Or(sv_len < 0, safe_off < 0, safe_off > sv_len, And(safe_off > 0, safe_off + margin > sv_len)))

    add_proof("T01_safe_input_window_no_underflow", p_safe_window)

    # 2. RuntimeStructShape read-ahead coupling against SAFE_SHAPE_READ_MARGIN
    def p_shape_margin(s: Solver) -> None:
        sv_len = Int("sv_len")
        q = Int("q")
        wire_len = Int("wire_len")
        margin = c["SAFE_SHAPE_READ_MARGIN"]
        max_wire = c["SHAPE_MAX_WIRE_PREFIX"]
        swar_scan = c["SWAR_QUOTED_SCAN_BYTES"]
        safe_end = If(sv_len >= margin, sv_len - margin, 0)
        s.add(sv_len >= 0, q >= 0, q < safe_end)
        s.add(wire_len >= 1, wire_len <= max_wire)
        # q += wire_len; quote lead (+1); 64B SWAR scan reads up to +64
        s.add(q + wire_len + 1 + swar_scan > sv_len)

    add_proof("T02_shape_cache_read_ahead_bound", p_shape_margin)

    # 3. BraceDialect typed struct sequence read-ahead coupling against PreFormattedKeys
    def p_brace_field_margin(s: Solver) -> None:
        sv_len = Int("sv_len")
        q = Int("q")
        ent_len = Int("ent_len")
        cursor_margin = c["TEXT_CURSOR_SAFE_ZONE_MARGIN"]
        field_margin = c["BRACE_SAFE_FIELD_MARGIN"]
        max_key = c["MAX_FRAMED_KEY_BYTES"]
        swar_scan = c["SWAR_QUOTED_SCAN_BYTES"]
        safe_end = If(sv_len >= cursor_margin, sv_len - cursor_margin, 0)
        field_safe = If(safe_end >= field_margin, safe_end - field_margin, 0)
        s.add(sv_len >= 0, q >= 0, q < field_safe)
        s.add(ent_len >= 1, ent_len <= max_key)
        # ent_len + optional ' ' (+1) + '"' (+1) + 64B SWAR scan
        s.add(q + ent_len + 2 + swar_scan > sv_len)

    add_proof("T03_brace_struct_seq_field_margin", p_brace_field_margin)

    # 4. Brace DOM TapeNode batch reservation covers arbitrary unclosed + closed inputs
    def p_brace_tape_cap(s: Solver) -> None:
        n = Int("input_len")
        md = Int("max_depth")
        d = Int("unclosed_containers")
        s.add(n >= 0, md >= 0, d >= 0, d <= md, d <= n)
        unclosed_bound = If(n < md, n, md)
        reserved = ((n + unclosed_bound) / 2) + 16
        # Root node (1) + d unclosed 1-byte containers + (n - d)/2 closed nodes
        emitted = 1 + d + ((n - d) / 2)
        s.add(emitted > reserved)

    add_proof("T04_brace_dom_tape_batch_capacity", p_brace_tape_cap)

    # 5. XML Markup DOM TapeNode batch reservation ((len / 2) + 8)
    def p_xml_tape_cap(s: Solver) -> None:
        n = Int("input_len")
        elems = Int("elems")
        texts = Int("texts")
        s.add(n >= 0, elems >= 0, texts >= 0)
        s.add(3 * elems + texts <= n, texts <= elems + 1)
        s.add(1 + elems + texts > (n / 2) + 8)

    add_proof("T05_xml_dom_tape_batch_capacity", p_xml_tape_cap)

    # 6. brace_runtime.cpp unescape_quoted_to_arena_fast 2048B write bounds
    def p_unescape_arena_fast(s: Solver) -> None:
        buf_cap = c["BRACE_UNESCAPE_FAST_BUF_BYTES"]
        wpos_esc = Int("wpos_esc")
        esc_bytes = Int("esc_bytes")
        wpos16 = Int("wpos16")
        wpos8 = Int("wpos8")
        wpos1 = Int("wpos1")
        s.add(wpos_esc >= 0, wpos_esc < 1980, esc_bytes >= 1, esc_bytes <= 4)
        s.add(wpos16 >= 0, wpos16 <= 2016)
        s.add(wpos8 >= 0, wpos8 <= 2032)
        s.add(wpos1 >= 0, wpos1 < 2040)
        s.add(Or(wpos_esc + esc_bytes > buf_cap, wpos16 + 16 > buf_cap, wpos8 + 8 > buf_cap, wpos1 + 1 > buf_cap))

    add_proof("T06_unescape_arena_fast_write_bounds", p_unescape_arena_fast)

    # 7. Bit-vector proof over all 2^64 inputs: swar_digit_run8 & scan_swar_int masks
    def p_swar_digits(s: Solver) -> None:
        w = BitVec("w", 64)
        k_zero = BitVecVal(0x3030303030303030, 64)
        k_gt9 = BitVecVal(0x4646464646464646, 64)
        k_nine = BitVecVal(0x3939393939393939, 64)
        k_hi = BitVecVal(0x8080808080808080, 64)
        m_run = ((w - k_zero) | (w + k_gt9)) & k_hi
        m_int = (w | (w - k_zero) | (k_nine - w)) & k_hi
        bs = [Extract(8 * i + 7, 8 * i, w) for i in range(8)]
        exact = BitVecVal(8, 4)
        swar1 = BitVecVal(8, 4)
        swar2 = BitVecVal(8, 4)
        for i in range(7, -1, -1):
            is_dig = And(UGE(bs[i], BitVecVal(0x30, 8)), ULE(bs[i], BitVecVal(0x39, 8)))
            exact = If(Not(is_dig), BitVecVal(i, 4), exact)
            swar1 = If(Extract(8 * i + 7, 8 * i + 7, m_run) == BitVecVal(1, 1), BitVecVal(i, 4), swar1)
            swar2 = If(Extract(8 * i + 7, 8 * i + 7, m_int) == BitVecVal(1, 1), BitVecVal(i, 4), swar2)
        s.add(Or(exact != swar1, exact != swar2))

    add_proof("T07_swar_digit_masks_2pow64_equivalence", p_swar_digits)

    # 8. Bit-vector proof over all 2^64 inputs: quote_bs_ctrl_mask_u64 ('"' and '\'')
    def p_swar_quotes(s: Solver) -> None:
        w = BitVec("w", 64)
        k_one = BitVecVal(0x0101010101010101, 64)
        k_20 = BitVecVal(0x2020202020202020, 64)
        k_hi = BitVecVal(0x8080808080808080, 64)
        bs = [Extract(8 * i + 7, 8 * i, w) for i in range(8)]
        mismatches = []
        for qch in (ord('"'), ord("'")):
            xq = w ^ (k_one * BitVecVal(qch, 64))
            xb = w ^ (k_one * BitVecVal(ord("\\"), 64))
            mask = (((xq - k_one) & ~xq) | ((xb - k_one) & ~xb) | ((w - k_20) & ~w)) & k_hi
            exact = BitVecVal(8, 4)
            swar = BitVecVal(8, 4)
            for i in range(7, -1, -1):
                stop = Or(bs[i] == BitVecVal(qch, 8), bs[i] == BitVecVal(ord("\\"), 8), ULT(bs[i], BitVecVal(0x20, 8)))
                exact = If(stop, BitVecVal(i, 4), exact)
                swar = If(Extract(8 * i + 7, 8 * i + 7, mask) == BitVecVal(1, 1), BitVecVal(i, 4), swar)
            mismatches.append(exact != swar)
        s.add(Or(*mismatches))

    add_proof("T08_swar_quote_bs_ctrl_2pow64_equivalence", p_swar_quotes)

    # 9. Bit-vector proof over all 2^65 states: prefix_xor_64_swar running parity + carry
    def p_prefix_xor(s: Solver) -> None:
        x = BitVec("x", 64)
        c_bit = BitVec("c_bit", 1)
        carry = If(c_bit == BitVecVal(1, 1), BitVecVal(MASK64, 64), BitVecVal(0, 64))
        y = x ^ (x << 1)
        y = y ^ (y << 2)
        y = y ^ (y << 4)
        y = y ^ (y << 8)
        y = y ^ (y << 16)
        y = y ^ (y << 32)
        y = y ^ carry
        next_carry = BitVecVal(0, 64) - LShR(y, 63)
        acc = c_bit
        bad = BoolVal(False)
        for i in range(64):
            acc = acc ^ Extract(i, i, x)
            bad = Or(bad, Extract(i, i, y) != acc)
        expected_next = If(acc == BitVecVal(1, 1), BitVecVal(MASK64, 64), BitVecVal(0, 64))
        s.add(Or(bad, next_carry != expected_next))

    add_proof("T09_prefix_xor_64_swar_exact_parity", p_prefix_xor)

    # 10. Bit-vector proof: LinePrefixCont 1..8B SWAR mask matches exact byte equality
    def p_line_prefix_cont(s: Solver) -> None:
        q_word = BitVec("q_word", 64)
        pat_word = BitVec("pat_word", 64)
        mismatches = []
        for length in range(1, 9):
            mask0 = BitVecVal(MASK64 if length == 8 else ((1 << (length * 8)) - 1), 64)
            w0 = pat_word & mask0
            swar_match = ((q_word ^ w0) & mask0) == BitVecVal(0, 64)
            byte_match = And(*[Extract(8 * i + 7, 8 * i, q_word) == Extract(8 * i + 7, 8 * i, pat_word) for i in range(length)])
            mismatches.append(swar_match != byte_match)
        s.add(Or(*mismatches))

    add_proof("T10_line_prefix_cont_swar_equivalence", p_line_prefix_cont)

    # 11. TapeNode 16-byte bitfield packing & sentinel roundtrip non-interference
    def p_tape_bitfields(s: Solver) -> None:
        kind = BitVec("kind", 32)
        bflag = BitVec("bflag", 1)
        karena = BitVec("karena", 1)
        varena = BitVec("varena", 1)
        kl = BitVec("kl", 32)
        vl = BitVec("vl", 32)
        s.add(ULE(kind, 16), ULE(kl, c["TAPE_KEY_SENTINEL"]), ULE(vl, c["TAPE_VAL_SENTINEL"]))
        meta = (
            kind
            | If(bflag == 1, BitVecVal(0x20, 32), BitVecVal(0, 32))
            | If(karena == 1, BitVecVal(0x40, 32), BitVecVal(0, 32))
            | If(varena == 1, BitVecVal(0x80, 32), BitVecVal(0, 32))
            | (kl << 8)
            | (vl << 18)
        )
        out_kind = meta & BitVecVal(0x1F, 32)
        out_kl = LShR(meta, 8) & BitVecVal(c["TAPE_KEY_SENTINEL"], 32)
        out_vl = LShR(meta, 18) & BitVecVal(c["TAPE_VAL_SENTINEL"], 32)
        s.add(Or(
            c["TAPE_NODE_BYTES"] != 16,
            c["TAPE_MAX_FAST_KEY"] + 1 != c["TAPE_KEY_SENTINEL"],
            c["TAPE_MAX_FAST_VAL"] + 1 != c["TAPE_VAL_SENTINEL"],
            out_kind != kind,
            out_kl != kl,
            out_vl != vl,
        ))

    add_proof("T11_tape_node_bitfield_non_interference", p_tape_bitfields)

    # 12. Arrow C-ABI import_view_from_c 64-bit signed/unsigned slice bounds safety
    def p_arrow_bounds(s: Solver) -> None:
        arr_len = BitVec("arr_len", 64)
        arr_off = BitVec("arr_off", 64)
        cap_len = BitVec("cap_len", 64)
        cap_off = BitVec("cap_off", 64)
        row = BitVec("row", 64)
        # Guards enforced in arrow.hpp:import_view_from_c
        s.add(arr_len >= 0, arr_off >= 0, cap_len >= 0, cap_off >= 0)
        s.add(cap_len >= arr_len)
        s.add(ULE(arr_off, cap_len - arr_len))
        s.add(ULT(row, arr_len))
        # Within child buffer of logical length cap_len (starting at cap_off), relative index is arr_off + row
        s.add(Or(UGT(arr_off + row, cap_len), ULT(arr_off + row, arr_off)))

    add_proof("T12_arrow_c_abi_slice_bounds_safety", p_arrow_bounds)

    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=pathlib.Path, help="Path to flexser_conformance binary")
    args = parser.parse_args()

    exe = args.executable.resolve()
    contract = load_contract(exe)
    verify_cpp_model_anchor(contract)
    results = run_all_proofs(contract)

    total_ms = sum(dt for _, dt in results)
    for name, dt in results:
        print(f"[UNSAT] {name} ({dt:.1f} ms)")
    print(f"formal: {len(results)}/{len(results)} Z3 invariants proven against {exe.name} in {total_ms:.1f} ms")
    return 0


if __name__ == "__main__":
    sys.exit(main())
