#!/usr/bin/env python3
# Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
"""Zero-drift Z3 SMT formal verification of Flexser core engine invariants.

Queries the compiled conformance binary (`flexser_conformance formal-contract`)
for authoritative compile-time margins, sentinel thresholds, and live C++ SWAR
outputs, then proves 13 machine-checked safety and bit-vector equivalence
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
    Concat,
    Extract,
    If,
    Int,
    LShR,
    Not,
    Or,
    SignExt,
    Solver,
    UGE,
    UGT,
    ULE,
    ULT,
    ZeroExt,
    unsat,
)

MASK64 = (1 << 64) - 1
JSON_STOP_BYTES = frozenset(ord(ch) for ch in (" ", "\t", "\n", "\r", ",", "}", "]"))


def load_contract(executable: pathlib.Path) -> dict:
    proc = subprocess.run(
        [str(executable), "formal-contract"],
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    )
    return json.loads(proc.stdout)


def py_swar_non_digit_mask(w: int, k_zero: int, k_gt9: int, k_hi: int) -> int:
    return (((w - k_zero) & MASK64) | ((w + k_gt9) & MASK64)) & k_hi


def py_swar_digit_run8(w: int, k_zero: int, k_gt9: int, k_hi: int) -> int:
    mask = py_swar_non_digit_mask(w, k_zero, k_gt9, k_hi)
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
    """Ensure Python/Z3 bit-level formulas and runtime capacities match the compiled C++ binary."""
    c = contract["constants"]
    k_zero = int(c["SWAR_DIGIT_ZERO_U64"])
    k_gt9 = int(c["SWAR_DIGIT_GT9_U64"])
    k_hi = int(c["SWAR_MSB_MASK_U64"])

    for sample in contract["swar_samples"]:
        w = int(sample["w"])
        assert py_swar_non_digit_mask(w, k_zero, k_gt9, k_hi) == int(sample["non_digit_mask"]), (
            f"swar_non_digit_mask_u64 drift on {w:#x}"
        )
        assert py_swar_digit_run8(w, k_zero, k_gt9, k_hi) == sample["digit_run8"], f"digit_run8 drift on {w:#x}"
        assert py_quote_bs_ctrl_mask(w, ord('"')) == int(sample["dq_mask"]), f"dq_mask drift on {w:#x}"
        assert py_quote_bs_ctrl_mask(w, ord("'")) == int(sample["sq_mask"]), f"sq_mask drift on {w:#x}"
        px0, c0 = py_prefix_xor_64_swar(w, 0)
        px1, c1 = py_prefix_xor_64_swar(w, MASK64)
        assert (px0, c0) == (int(sample["pxor0"]), int(sample["carry0"])), f"pxor0 drift on {w:#x}"
        assert (px1, c1) == (int(sample["pxor1"]), int(sample["carry1"])), f"pxor1 drift on {w:#x}"

    probes = contract["scan_swar_int_probes"]
    assert len(probes) == 256, f"expected 256 scan_swar_int byte probes, got {len(probes)}"
    for idx, pr in enumerate(probes):
        b = pr["b"]
        assert b == idx, f"out-of-order byte probe {b} at {idx}"
        if 0x30 <= b <= 0x39:
            d = b - 0x30
            assert (pr["ok1"], pr["adv1"], pr["val1"]) == (True, 3, 102 + d * 10), (
                f"scan_swar_int word-1 digit mismatch on byte {b:#x}: {pr}"
            )
            assert (pr["ok2"], pr["adv2"], pr["val2"]) == (True, 10, 1234567802 + d * 10), (
                f"scan_swar_int word-2 digit mismatch on byte {b:#x}: {pr}"
            )
        elif b in JSON_STOP_BYTES:
            assert (pr["ok1"], pr["adv1"], pr["val1"]) == (True, 1, 1), (
                f"scan_swar_int word-1 stop mismatch on byte {b:#x}: {pr}"
            )
            assert (pr["ok2"], pr["adv2"], pr["val2"]) == (True, 8, 12345678), (
                f"scan_swar_int word-2 stop mismatch on byte {b:#x}: {pr}"
            )
        else:
            assert not pr["ok1"] and not pr["ok2"], (
                f"scan_swar_int accepted non-digit/non-stop byte {b:#x}: {pr}"
            )

    uf = contract["unescape_fast_probe"]
    init_cap = uf["initial_arena_cap"]
    fast_buf = c["BRACE_UNESCAPE_FAST_BUF_BYTES"]
    assert 0 < fast_buf < init_cap, f"unexpected fast unescape buf size {fast_buf} vs initial arena {init_cap}"
    assert uf["arena_cap_at_exact_threshold"] == init_cap, (
        f"unescape_fast runtime allocation exceeded BRACE_UNESCAPE_FAST_BUF_BYTES ({fast_buf}): "
        f"arena grew to {uf['arena_cap_at_exact_threshold']} at exact threshold {init_cap}"
    )
    assert uf["arena_cap_past_threshold"] == init_cap * 2, (
        f"unescape_fast runtime allocation smaller than BRACE_UNESCAPE_FAST_BUF_BYTES ({fast_buf}): "
        f"expected arena growth to {init_cap * 2}, got {uf['arena_cap_past_threshold']}"
    )

    for tb in contract["brace_tape_bounds"]:
        n, md = tb["len"], tb["max_depth"]
        expected = ((n + min(n, md)) // 2) + 16
        assert tb["reserved"] == expected, f"max_brace_tape_nodes drift on {(n, md)}"

    for mb in contract["markup_tape_bounds"]:
        n = mb["len"]
        expected = (n // 2) + 8
        assert mb["reserved"] == expected, f"max_markup_tape_nodes drift on {n}"

    for zp in contract["rice_zigzag_probes"]:
        v, u, rt = zp["v"], zp["u"], zp["rt"]
        uv = v & 0xFFFFFFFF
        exp_u = ((uv << 1) ^ (0 - (uv >> 31))) & 0xFFFFFFFF
        assert u == exp_u and rt == v, f"rice_zigzag drift on {zp}"

    for mp in contract["mid_side_probes"]:
        l, r = mp["l"], mp["r"]
        exp_m = (l + r) >> 1
        exp_s = l - r
        assert (mp["m"], mp["s"], mp["rl"], mp["rr"]) == (exp_m, exp_s, l, r), f"mid_side drift on {mp}"

    bit_samples = [
        bytes([0xA5, 0x3C, 0xF0, 0x0F, 0x55, 0xAA, 0x12, 0x34]),
        bytes([0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]),
        bytes([0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80]),
    ]
    seen_pairs = set()
    for bp in contract["bit_reader_probes"]:
        si, n1, n2 = bp["s"], bp["n1"], bp["n2"]
        seen_pairs.add((si, n1))
        lsb_w = int.from_bytes(bit_samples[si], "little")
        msb_w = int.from_bytes(bit_samples[si], "big")
        exp_lp0 = 0 if n1 == 0 else (lsb_w & (0xFFFFFFFF if n1 == 32 else ((1 << n1) - 1)))
        exp_lb1 = lsb_w if n1 == 0 else ((lsb_w >> n1) & MASK64)
        exp_lp1 = 0 if n2 == 0 else (exp_lb1 & (0xFFFFFFFF if n2 == 32 else ((1 << n2) - 1)))
        exp_lb2 = exp_lb1 if n2 == 0 else ((exp_lb1 >> n2) & MASK64)
        exp_lrem = exp_lb2 & 0xFFFFFFFF

        exp_mp0 = 0 if n1 == 0 else ((msb_w >> (64 - n1)) & 0xFFFFFFFF)
        exp_mb1 = msb_w if n1 == 0 else ((msb_w << n1) & MASK64)
        exp_mp1 = 0 if n2 == 0 else ((exp_mb1 >> (64 - n2)) & 0xFFFFFFFF)
        exp_mb2 = exp_mb1 if n2 == 0 else ((exp_mb1 << n2) & MASK64)
        exp_mrem = (exp_mb2 >> 32) & 0xFFFFFFFF

        assert (bp["lsb_p0"], bp["lsb_cnt1"], bp["lsb_p1"], bp["lsb_cnt2"], bp["lsb_rem"]) == (
            exp_lp0, 64 - n1, exp_lp1, 64 - n1 - n2, exp_lrem
        ), f"LSB bit_reader drift on {bp}"
        assert (bp["msb_p0"], bp["msb_cnt1"], bp["msb_p1"], bp["msb_cnt2"], bp["msb_rem"]) == (
            exp_mp0, 64 - n1, exp_mp1, 64 - n1 - n2, exp_mrem
        ), f"MSB bit_reader drift on {bp}"
    assert len(seen_pairs) == 3 * 33, f"expected all 3x33 (0..32) bit_reader probes, got {len(seen_pairs)}"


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
        swar_scan = c["SHAPE_SWAR_SCAN_BYTES"]
        safe_zone = c["TEXT_CURSOR_SAFE_ZONE_MARGIN"]
        safe_end = If(sv_len >= margin, sv_len - margin, 0)
        s.add(sv_len >= 0, q >= 0, q < safe_end)
        s.add(wire_len >= 1, wire_len <= max_wire)
        # Quoted/plain scalar scan reads wire_len + quote (+1) + swar_scan + stop/escape (+1);
        # numeric/float safe-zone scanners require wire_len + TEXT_CURSOR_SAFE_ZONE_MARGIN.
        s.add(Or(q + wire_len + 2 + swar_scan > sv_len, q + wire_len + safe_zone > sv_len))

    add_proof("T02_shape_cache_read_ahead_bound", p_shape_margin)

    # 3. BraceDialect typed struct sequence read-ahead coupling against PreFormattedKeys
    def p_brace_field_margin(s: Solver) -> None:
        sv_len = Int("sv_len")
        q = Int("q")
        ent_len = Int("ent_len")
        cursor_margin = c["TEXT_CURSOR_SAFE_ZONE_MARGIN"]
        field_margin = c["BRACE_SAFE_FIELD_MARGIN"]
        max_key = c["MAX_FRAMED_KEY_BYTES"]
        swar_scan = c["BRACE_SWAR_QUOTED_SCAN_BYTES"]
        safe_end = If(sv_len >= cursor_margin, sv_len - cursor_margin, 0)
        field_safe = If(safe_end >= field_margin, safe_end - field_margin, 0)
        s.add(sv_len >= 0, q >= 0, q < field_safe)
        s.add(ent_len >= 1, ent_len <= max_key)
        # ent_len + optional ' ' (+1) + '"' (+1) + BRACE_SWAR_QUOTED_SCAN_BYTES, or +1 + SAFE_ZONE_MARGIN
        s.add(Or(q + ent_len + 2 + swar_scan > sv_len, q + ent_len + 1 + cursor_margin > sv_len))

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

    # 6. brace_runtime.cpp unescape_quoted_to_arena_fast write bounds against core-owned thresholds
    def p_unescape_arena_fast(s: Solver) -> None:
        buf_cap = c["BRACE_UNESCAPE_FAST_BUF_BYTES"]
        prefix_lim = c["BRACE_UNESCAPE_FAST_PREFIX_LIMIT"]
        esc_lim = c["BRACE_UNESCAPE_FAST_ESC_LIMIT"]
        w16_max = c["BRACE_UNESCAPE_FAST_W16_MAX"]
        w8_max = c["BRACE_UNESCAPE_FAST_W8_MAX"]
        w1_lim = c["BRACE_UNESCAPE_FAST_W1_LIMIT"]
        prefix_len = Int("prefix_len")
        wpos_esc = Int("wpos_esc")
        esc_bytes = Int("esc_bytes")
        wpos16 = Int("wpos16")
        wpos8 = Int("wpos8")
        wpos1 = Int("wpos1")
        s.add(prefix_len >= 0, prefix_len < prefix_lim)
        s.add(wpos_esc >= 0, wpos_esc < esc_lim, esc_bytes >= 1, esc_bytes <= 4)
        s.add(wpos16 >= 0, wpos16 <= w16_max)
        s.add(wpos8 >= 0, wpos8 <= w8_max)
        s.add(wpos1 >= 0, wpos1 < w1_lim)
        s.add(
            Or(
                prefix_len > buf_cap,
                wpos_esc + esc_bytes > buf_cap,
                wpos16 + 16 > buf_cap,
                wpos8 + 8 > buf_cap,
                wpos1 + 1 > buf_cap,
            )
        )

    add_proof("T06_unescape_arena_fast_write_bounds", p_unescape_arena_fast)

    # 7. Bit-vector proof over all 2^64 inputs: unified swar_non_digit_mask_u64 (swar_digit_run8 & scan_swar_int)
    def p_swar_digits(s: Solver) -> None:
        w = BitVec("w", 64)
        k_zero = BitVecVal(int(c["SWAR_DIGIT_ZERO_U64"]), 64)
        k_gt9 = BitVecVal(int(c["SWAR_DIGIT_GT9_U64"]), 64)
        k_hi = BitVecVal(int(c["SWAR_MSB_MASK_U64"]), 64)
        m_non_digit = ((w - k_zero) | (w + k_gt9)) & k_hi
        bs = [Extract(8 * i + 7, 8 * i, w) for i in range(8)]
        exact = BitVecVal(8, 4)
        swar = BitVecVal(8, 4)
        for i in range(7, -1, -1):
            is_dig = And(UGE(bs[i], BitVecVal(0x30, 8)), ULE(bs[i], BitVecVal(0x39, 8)))
            exact = If(Not(is_dig), BitVecVal(i, 4), exact)
            swar = If(Extract(8 * i + 7, 8 * i + 7, m_non_digit) == BitVecVal(1, 1), BitVecVal(i, 4), swar)
        s.add(exact != swar)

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

    # 9. Compositional bit-vector proof over all 2^65 states: prefix_xor_64_swar running parity + carry
    def prove_prefix_xor() -> float:
        dt = 0.0

        # 9a: Each Kogge-Stone doubling step `y_next = y ^ (y << s)` combines disjoint windows W(s, i) and W(s, i-s)
        def s_kogge_stone(s: Solver) -> None:
            bad = []
            for idx, shift in enumerate((1, 2, 4, 8, 16, 32)):
                st_in = BitVec(f"ks_in_{idx}", 64)
                st_out = st_in ^ (st_in << BitVecVal(shift, 64))
                for i in range(64):
                    expected_bit = (
                        Extract(i, i, st_in)
                        if i < shift
                        else (Extract(i, i, st_in) ^ Extract(i - shift, i - shift, st_in))
                    )
                    bad.append(Extract(i, i, st_out) != expected_bit)
                    # Verify interval partition [max(0, i - 2*shift + 1), i]
                    lo_2s = max(0, i - 2 * shift + 1)
                    lo_upper = max(0, i - shift + 1)
                    if i < shift:
                        bad.append(BoolVal(lo_2s != lo_upper))
                    else:
                        lo_lower = max(0, (i - shift) - shift + 1)
                        bad.append(BoolVal(lo_2s != lo_lower or lo_upper != (i - shift) + 1))
            # After 6 doublings (width 64), [max(0, i - 64 + 1), i] == [0, i] for all i in 0..63
            for i in range(64):
                bad.append(BoolVal(max(0, i - 64 + 1) != 0))
            s.add(Or(*bad))

        dt += prove_unsat("T09a_prefix_xor_kogge_stone_stages", s_kogge_stone)

        # 9b: Carry broadcast XOR and two's-complement next_carry = 0 - (out >> 63)
        def s_carry(s: Solver) -> None:
            y32 = BitVec("y32", 64)
            c_bit = BitVec("c_bit", 1)
            carry = If(c_bit == BitVecVal(1, 1), BitVecVal(MASK64, 64), BitVecVal(0, 64))
            out = y32 ^ carry
            next_carry = BitVecVal(0, 64) - LShR(out, 63)
            bit_bad = Or(*[Extract(i, i, out) != (Extract(i, i, y32) ^ c_bit) for i in range(64)])
            msb_parity = Extract(63, 63, y32) ^ c_bit
            expected_next = If(msb_parity == BitVecVal(1, 1), BitVecVal(MASK64, 64), BitVecVal(0, 64))
            s.add(Or(bit_bad, next_carry != expected_next))

        dt += prove_unsat("T09b_prefix_xor_carry_propagation", s_carry)
        return dt

    results.append(("T09_prefix_xor_64_swar_exact_parity", prove_prefix_xor()))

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

    # 13. Compositional bit-vector proof: swar_parse_1_to_8_digits_le exact decimal folding for r in 0..8
    def prove_swar_parse_digits() -> float:
        dt = 0.0

        # 13a: Alignment & r==0 guard places [0]*(8-r) + [bs[0]-'0', ..., bs[r-1]-'0'] into bytes 0..7
        def s_align(s: Solver) -> None:
            raw_le = BitVec("raw_le", 64)
            bs = [Extract(8 * i + 7, 8 * i, raw_le) for i in range(8)]
            bad = []
            for r in range(0, 9):
                valid_prefix = (
                    BoolVal(True)
                    if r == 0
                    else And(*[And(UGE(bs[i], BitVecVal(0x30, 8)), ULE(bs[i], BitVecVal(0x39, 8))) for i in range(r)])
                )
                aligned = (
                    BitVecVal(0, 64)
                    if r == 0
                    else ((raw_le & BitVecVal(0x0F0F0F0F0F0F0F0F, 64)) << BitVecVal((8 - r) * 8, 64))
                )
                expected_lanes = [BitVecVal(0, 8) for _ in range(8 - r)] + [bs[i] - BitVecVal(0x30, 8) for i in range(r)]
                bad.append(
                    And(
                        valid_prefix,
                        Or(
                            aligned != Concat(*reversed(expected_lanes)),
                            *[UGT(lane, BitVecVal(9, 8)) for lane in expected_lanes],
                        ),
                    )
                )
            s.add(Or(*bad))

        dt += prove_unsat("T13a_swar_digits_align", s_align)

        # 13b: Stage 1 (* 10) folds 8 nibbles (<=9) into four 16-bit pairs (<=99)
        def s_fold10(s: Solver) -> None:
            ds = [BitVec(f"d_{i}", 8) for i in range(8)]
            for d in ds:
                s.add(ULE(d, BitVecVal(9, 8)))
            v0 = Concat(*reversed(ds))
            v1 = ((v0 & BitVecVal(0x00FF00FF00FF00FF, 64)) * BitVecVal(10, 64)) + (
                LShR(v0, 8) & BitVecVal(0x00FF00FF00FF00FF, 64)
            )
            ps = [ZeroExt(8, ds[2 * k]) * BitVecVal(10, 16) + ZeroExt(8, ds[2 * k + 1]) for k in range(4)]
            s.add(Or(v1 != Concat(*reversed(ps)), *[UGT(p, BitVecVal(99, 16)) for p in ps]))

        dt += prove_unsat("T13b_swar_digits_fold10", s_fold10)

        # 13c: Stage 2 (* 100) folds four 16-bit pairs (<=99) into two 32-bit quads (<=9999)
        def s_fold100(s: Solver) -> None:
            ps = [BitVec(f"p_{i}", 16) for i in range(4)]
            for p in ps:
                s.add(ULE(p, BitVecVal(99, 16)))
            v1 = Concat(*reversed(ps))
            v2 = ((v1 & BitVecVal(0x0000FFFF0000FFFF, 64)) * BitVecVal(100, 64)) + (
                LShR(v1, 16) & BitVecVal(0x0000FFFF0000FFFF, 64)
            )
            qs = [ZeroExt(16, ps[2 * k]) * BitVecVal(100, 32) + ZeroExt(16, ps[2 * k + 1]) for k in range(2)]
            s.add(Or(v2 != Concat(qs[1], qs[0]), UGT(qs[0], BitVecVal(9999, 32)), UGT(qs[1], BitVecVal(9999, 32))))

        dt += prove_unsat("T13c_swar_digits_fold100", s_fold100)

        # 13d: Stage 3 (* 10000) folds two 32-bit quads (<=9999) into exact 64-bit integer (pure QF_BV)
        def s_fold10000_bv(s: Solver) -> None:
            q0 = BitVec("q0", 32)
            q1 = BitVec("q1", 32)
            s.add(ULE(q0, BitVecVal(9999, 32)), ULE(q1, BitVecVal(9999, 32)))
            v2 = Concat(q1, q0)
            v3 = ((v2 & BitVecVal(0x00000000FFFFFFFF, 64)) * BitVecVal(10000, 64)) + LShR(v2, 32)
            expected64 = ZeroExt(32, q0) * BitVecVal(10000, 64) + ZeroExt(32, q1)
            s.add(v3 != expected64)

        dt += prove_unsat("T13d_swar_digits_fold10000_bv", s_fold10000_bv)

        # 13e: Decimal polynomial equivalence across all r in 0..8 (pure QF_LIA, no mixed BV+Int solver)
        def s_fold10000_poly(s: Solver) -> None:
            di = [Int(f"di_{i}") for i in range(8)]
            for d in di:
                s.add(d >= 0, d <= 9)
            poly_bad = []
            for r in range(0, 9):
                lanes = [0] * (8 - r) + di[:r]
                tree_sum = ((lanes[0] * 10 + lanes[1]) * 100 + (lanes[2] * 10 + lanes[3])) * 10000 + (
                    (lanes[4] * 10 + lanes[5]) * 100 + (lanes[6] * 10 + lanes[7])
                )
                r_sum = sum(di[i] * (10 ** (r - 1 - i)) for i in range(r))
                poly_bad.append(tree_sum != r_sum)
            s.add(Or(*poly_bad))

        dt += prove_unsat("T13e_swar_digits_decimal_poly", s_fold10000_poly)
        return dt

    results.append(("T13_swar_parse_digits_0_to_8_exact_decimal", prove_swar_parse_digits()))

    # 14. 64B SIMD numeric-tuple carry-addition dot uniqueness firewall:
    #     For disjoint separator mask `sep` (bit 0 == 1 at '[') and dot mask `dt`,
    #     `(((~sep) + dt) & dt) == 0` holds iff every separator-bounded run has <= 1 dot.
    def p_tuple_dot_firewall(s: Solver) -> None:
        W = 16
        sep = BitVec("sep", W)
        dt = BitVec("dt", W)
        s.add((sep & dt) == BitVecVal(0, W))
        s.add(Extract(0, 0, sep) == BitVecVal(1, 1))
        carry_ok = (((~sep) + dt) & dt) == BitVecVal(0, W)
        dup_pairs = []
        for i in range(1, W):
            for j in range(i + 1, W):
                between_clear = BoolVal(True) if j == i + 1 else (Extract(j - 1, i + 1, sep) == BitVecVal(0, j - i - 1))
                dup_pairs.append(And(Extract(i, i, dt) == BitVecVal(1, 1),
                                     Extract(j, j, dt) == BitVecVal(1, 1),
                                     between_clear))
        has_two_dots = Or(*dup_pairs)
        s.add(carry_ok == has_two_dots)

    add_proof("T14_simd_numeric_tuple_carry_firewall", p_tuple_dot_firewall)

    def p_bit_reservoir_shift(s: Solver) -> None:
        buf = BitVec("bit_buf", 64)

        def lsb_peek(b, n: int):
            if n == 0:
                return BitVecVal(0, 64)
            mask = 0xFFFFFFFF if n == 32 else ((1 << n) - 1)
            return b & BitVecVal(mask, 64)

        def lsb_drop(b, n: int):
            if n == 0:
                return b
            if n == 64:
                return BitVecVal(0, 64)
            assert 1 <= n <= 63
            return LShR(b, n)

        def msb_peek(b, n: int):
            if n == 0:
                return BitVecVal(0, 64)
            assert 1 <= 64 - n <= 63
            return LShR(b, 64 - n)

        def msb_drop(b, n: int):
            if n == 0:
                return b
            if n == 64:
                return BitVecVal(0, 64)
            assert 1 <= n <= 63
            return b << n

        mismatches = []
        for n1 in range(0, 33):
            lb1 = lsb_drop(buf, n1)
            mb1 = msb_drop(buf, n1)
            lp1 = lsb_peek(buf, n1)
            mp1 = msb_peek(buf, n1)
            for n2 in range(0, 33):
                ntot = n1 + n2
                tot_mask = MASK64 if ntot == 64 else ((1 << ntot) - 1)
                lsb_comb = lp1 | (lsb_peek(lb1, n2) << n1)
                lsb_exp = BitVecVal(0, 64) if ntot == 0 else (buf & BitVecVal(tot_mask, 64))
                msb_comb = (mp1 << n2) | msb_peek(mb1, n2)
                msb_exp = BitVecVal(0, 64) if ntot == 0 else LShR(buf, 64 - ntot)
                mismatches.append(lsb_comb != lsb_exp)
                mismatches.append(lsb_drop(lb1, n2) != lsb_drop(buf, ntot))
                mismatches.append(msb_comb != msb_exp)
                mismatches.append(msb_drop(mb1, n2) != msb_drop(buf, ntot))
        s.add(Or(*mismatches))

    add_proof("T15_bit_reservoir_shift_safety", p_bit_reservoir_shift)

    def p_smf_vlq_firewall(s: Solver) -> None:
        assert c["MAX_SMF_VLQ_BYTES"] == 4
        b0, b1, b2, b3 = [BitVec(f"vlq_b{i}", 8) for i in range(4)]
        s.add((b0 & 0x80) != 0, (b1 & 0x80) != 0, (b2 & 0x80) != 0, (b3 & 0x80) == 0)
        v64 = ((ZeroExt(56, b0 & 0x7F) << 21) | (ZeroExt(56, b1 & 0x7F) << 14) |
               (ZeroExt(56, b2 & 0x7F) << 7)  | ZeroExt(56, b3 & 0x7F))
        v32 = BitVecVal(0, 32)
        for bx in (b0, b1, b2, b3):
            v32 = (v32 << 7) | ZeroExt(24, bx & 0x7F)
        s.add(Or(UGT(v64, BitVecVal(c["MAX_SMF_VLQ_VALUE"], 64)), ZeroExt(32, v32) != v64))

    add_proof("T16_smf_vlq_4byte_overflow_firewall", p_smf_vlq_firewall)

    def p_rice_zigzag_bijection(s: Solver) -> None:
        v, u = BitVec("zz_v", 32), BitVec("zz_u", 32)
        enc = lambda x: (x << 1) ^ (BitVecVal(0, 32) - LShR(x, 31))
        dec = lambda y: LShR(y, 1) ^ (BitVecVal(0, 32) - (y & BitVecVal(1, 32)))
        s.add(Or(dec(enc(v)) != v, enc(dec(u)) != u))

    add_proof("T17_rice_zigzag_32bit_total_bijection", p_rice_zigzag_bijection)

    def p_mid_side_33bit(s: Solver) -> None:
        l32, r32 = BitVec("ms_l", 32), BitVec("ms_r", 32)
        l64, r64 = SignExt(32, l32), SignExt(32, r32)
        mid = (l64 + r64) >> 1
        side = l64 - r64
        m2 = (mid << 1) | (side & BitVecVal(1, 64))
        rl64, rr64 = (m2 + side) >> 1, (m2 - side) >> 1
        s.add(Or(rl64 != l64, rr64 != r64, Extract(31, 0, rl64) != l32, Extract(31, 0, rr64) != r32))

    add_proof("T18_flac_mid_side_33bit_exact_bijection", p_mid_side_33bit)

    def p_deflate_huff_bound(s: Solver) -> None:
        p_bits = c["DEFLATE_PRIMARY_BITS"]
        m_bits = c["DEFLATE_MAX_BITS"]
        max_syms = c["DEFLATE_MAX_SYMS"]
        cap = c["DEFLATE_MAX_HUFF_TABLE"]
        k = m_bits - p_bits
        cs = [Int(f"sub_c_{i}") for i in range(1, k + 1)]
        for ci in cs:
            s.add(ci >= 0)
        s.add(sum(cs) <= (1 << p_bits))
        s.add(sum((idx + 1) * cs[idx - 1] for idx in range(1, k + 1)) <= max_syms)
        total_tbl = (1 << p_bits) + sum((1 << idx) * cs[idx - 1] for idx in range(1, k + 1))
        s.add(total_tbl > cap)

    add_proof("T19_deflate_2level_huffman_kraft_bound", p_deflate_huff_bound)

    def p_chunk_bit_reader_firewall(s: Solver) -> None:
        cur_ptr, cur_end, bit_cnt = Int("cur_ptr"), Int("cur_end"), Int("bit_cnt")
        next_crc_hdr = cur_end
        s.add(cur_ptr >= 0, cur_ptr <= cur_end, bit_cnt >= 0, bit_cnt <= 56)
        fast_overread = And(cur_end - cur_ptr >= 8, bit_cnt == 0, cur_ptr + 8 > next_crc_hdr)
        slow_overread = And(cur_ptr < cur_end, cur_ptr + 1 > next_crc_hdr)
        s.add(Or(fast_overread, slow_overread))

    add_proof("T20_virtual_chunk_bit_reader_slice_firewall", p_chunk_bit_reader_firewall)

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
