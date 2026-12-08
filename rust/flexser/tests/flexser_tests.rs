// SPDX-License-Identifier: MIT
//! Integration and red-team regression suite for Flexser native Rust single-engine codecs.

use std::collections::HashSet;
use std::path::Path;

use flexser::{
    ColumnFrameReader, ColumnFrameWriter, ErrorCode, Format, NodeKind, OleanArchive,
    OleanConstKind, OleanExprStep, OleanHints, OleanNat, OleanSafety, detect_format,
    for_each_ndjson_line, from_json_tape, parse, validate, validate_json,
};

#[test]
fn unified_single_engine_text_and_binary_dialects() {
    assert!(validate_json(br#"{"a":[1,true,"ok"],"b":3.5}"#).is_ok());
    let doc = from_json_tape(br#"{"k":"hello"}"#).unwrap();
    assert_eq!(doc.nodes()[0].kind, NodeKind::Object);

    let mut scratch = Vec::new();
    let mut count = 0usize;
    let lines = for_each_ndjson_line(b"{\"x\":1}\n{\"x\":2}\n", &mut scratch, |_, cur| {
        cur.read_object(|_, c| c.skip_value())?;
        count += 1;
        Ok(())
    })
    .unwrap();
    assert_eq!((lines, count), (2, 2));

    assert!(
        parse(
            b"{ // comment\n unquoted: 'val', hex: 0x2a, }",
            Format::Json5
        )
        .is_ok()
    );
    assert!(parse(b"key: quoteless value\nnum: 42\n", Format::Hjson).is_ok());

    assert_eq!(detect_format(b"[pkg]\nname = \"flexser\"\n"), Format::Toml);
    assert!(parse(b"[pkg]\nname = \"flexser\"\nver = 1\n", Format::Auto).is_ok());
    assert_eq!(
        validate(b"[pkg]\nk = 1\nk = 2\n", Format::Toml)
            .unwrap_err()
            .code,
        ErrorCode::DuplicateKey
    );

    assert!(
        parse(
            b"---\nserver:\n  host: localhost\n  ports:\n    - 8080\n",
            Format::Auto
        )
        .is_ok()
    );
    assert!(validate(b"\tbad_tab: 1\n", Format::Yaml).is_err());

    assert!(parse(b"[sec]\na=1\n", Format::Ini).is_ok());
    assert!(parse(b"export PATH=/usr/bin\n", Format::Env).is_ok());
    assert!(parse(b"app.name: flexser\n", Format::Properties).is_ok());
    assert!(
        parse(
            b"Package: flexser\nVersion: 0.1\n\nPackage: leanker\n",
            Format::Deb822
        )
        .is_ok()
    );
    assert!(parse(b"id,name\n1,\"a\"\"b\"\n", Format::Csv).is_ok());
    assert!(
        parse(
            b"<?xml version=\"1.0\"?><root id=\"1\"><item>ok &amp; sound</item></root>",
            Format::Auto
        )
        .is_ok()
    );

    assert!(parse(b"d3:bar4:spam3:fooi42ee", Format::Bencode).is_ok());
    assert!(validate(b"d3:fooi1e3:bari2ee", Format::Bencode).is_err());
    assert!(parse(&[0x81, 0xA2, b'o', b'k', 0x2A], Format::MsgPack).is_ok());

    let midi = b"MThd\x00\x00\x00\x06\x00\x00\x00\x01\x01\xe0MTrk\x00\x00\x00\x04\x00\xff\x2f\x00";
    assert_eq!(detect_format(midi), Format::Midi);
    assert!(parse(midi, Format::Auto).is_ok());

    let mut flac = Vec::from(&b"fLaC\x80\x00\x00\x22"[..]);
    flac.resize(4 + 4 + 34, 0);
    flac[18] = 0x0A;
    flac[19] = 0xC4;
    flac[20] = 0x40;
    assert_eq!(detect_format(&flac), Format::Flac);
    assert!(parse(&flac, Format::Auto).is_ok());

    let mut cw = ColumnFrameWriter::new();
    cw.add_u32_column(7, &[10, 20, 30]);
    let img = cw.finish(*b"TEST", 2);
    let cr = ColumnFrameReader::open(&img, *b"TEST").unwrap();
    assert_eq!(
        cr.section_by_tag(7).unwrap().decode_u32_vec().unwrap(),
        vec![10, 20, 30]
    );
}

#[test]
fn real_lean4_olean_multi_region_if_installed() {
    let base = Path::new("/Users/lyk/.cache/leanker-bench/lean-v4.35.0/lib/lean/Init");
    let p_exp = base.join("Prelude.olean");
    let p_srv = base.join("Prelude.olean.server");
    let p_prv = base.join("Prelude.olean.private");
    if !p_prv.exists() {
        return;
    }
    let b0 = std::fs::read(&p_exp).unwrap();
    let b1 = std::fs::read(&p_srv).unwrap();
    let b2 = std::fs::read(&p_prv).unwrap();

    assert_eq!(detect_format(&b0), Format::Olean);
    assert!(parse(&b0, Format::Auto).is_ok());

    let arch = OleanArchive::open_parts(&[&b0, &b1, &b2]).unwrap();
    assert_eq!(arch.header().version, 2);
    assert!(arch.is_module());
    assert_eq!(arch.constants_len().unwrap(), 2340);

    let mut thms = 0usize;
    for i in 0..arch.constants_len().unwrap() {
        let c = arch.constant_at(i).unwrap();
        let _nm = arch.format_name(c.name_ptr).unwrap();
        if matches!(c.kind, OleanConstKind::Theorem { .. }) {
            thms += 1;
        }
    }
    assert_eq!(thms, 164);
}

#[test]
fn synthetic_chained_three_part_olean_and_large_gmp_mpz() {
    fn make_v2_part(base_addr: u64, uses_gmp: bool) -> Vec<u8> {
        let mut b = Vec::with_capacity(512);
        b.extend_from_slice(b"olean");
        b.push(2);
        b.push(u8::from(uses_gmp));
        let mut ver = [0u8; 33];
        ver[..6].copy_from_slice(b"4.35.0");
        b.extend_from_slice(&ver);
        b.extend_from_slice(&[b'a'; 40]);
        b.extend_from_slice(&base_addr.to_le_bytes());
        b.extend_from_slice(&0u64.to_le_bytes());
        b
    }
    fn push_obj_hdr(buf: &mut Vec<u8>, cs_sz: u16, other: u8, tag: u8) -> usize {
        while (buf.len() & 7) != 0 {
            buf.push(0);
        }
        let off = buf.len();
        buf.extend_from_slice(&0i32.to_le_bytes());
        buf.extend_from_slice(&cs_sz.to_le_bytes());
        buf.push(other);
        buf.push(tag);
        off
    }
    fn push_string(buf: &mut Vec<u8>, base: u64, s: &str) -> u64 {
        let sz = s.len() + 1;
        let off = push_obj_hdr(buf, 0, 0, 249);
        buf.extend_from_slice(&(sz as u64).to_le_bytes());
        buf.extend_from_slice(&(sz as u64).to_le_bytes());
        buf.extend_from_slice(&(s.len() as u64).to_le_bytes());
        buf.extend_from_slice(s.as_bytes());
        buf.push(0);
        while (buf.len() & 7) != 0 {
            buf.push(0);
        }
        base + off as u64
    }
    fn push_name_str(buf: &mut Vec<u8>, base: u64, pre: u64, s: &str) -> u64 {
        let sp = push_string(buf, base, s);
        let off = push_obj_hdr(buf, 24, 2, 1);
        buf.extend_from_slice(&pre.to_le_bytes());
        buf.extend_from_slice(&sp.to_le_bytes());
        base + off as u64
    }
    fn push_array(buf: &mut Vec<u8>, base: u64, elems: &[u64]) -> u64 {
        let off = push_obj_hdr(buf, 0, 0, 246);
        buf.extend_from_slice(&(elems.len() as u64).to_le_bytes());
        buf.extend_from_slice(&(elems.len() as u64).to_le_bytes());
        for &e in elems {
            buf.extend_from_slice(&e.to_le_bytes());
        }
        base + off as u64
    }

    let base0 = 0x1000_0000u64;
    let mut p0 = make_v2_part(base0, true);
    let nm_id = push_name_str(&mut p0, base0, 1, "Id");
    let expr_sort0_off = push_obj_hdr(&mut p0, 24, 1, 3);
    p0.extend_from_slice(&1u64.to_le_bytes());
    p0.extend_from_slice(&0u64.to_le_bytes());
    let expr_sort0 = base0 + expr_sort0_off as u64;
    let empty_arr0 = push_array(&mut p0, base0, &[]);
    let md0_off = push_obj_hdr(&mut p0, 49, 5, 0);
    for _ in 0..5 {
        p0.extend_from_slice(&empty_arr0.to_le_bytes());
    }
    p0.push(1);
    while (p0.len() & 7) != 0 {
        p0.push(0);
    }
    let md0 = base0 + md0_off as u64;
    p0[88..96].copy_from_slice(&md0.to_le_bytes());

    let base1 = 0x2000_0000u64;
    let mut p1 = make_v2_part(base1, true);
    let nlimbs = 8200usize;
    let wrapped_cs_sz = ((24 + nlimbs * 8) & 0xFFFF) as u16;
    let mpz_off = push_obj_hdr(&mut p1, wrapped_cs_sz, 0, 250);
    p1.extend_from_slice(&(nlimbs as i32).to_le_bytes());
    p1.extend_from_slice(&(nlimbs as i32).to_le_bytes());
    p1.extend_from_slice(&0u64.to_le_bytes());
    for i in 0..nlimbs {
        p1.extend_from_slice(&((i as u64) + 1).to_le_bytes());
    }
    let mpz_ptr = base1 + mpz_off as u64;
    let lit_off = push_obj_hdr(&mut p1, 16, 1, 0);
    p1.extend_from_slice(&mpz_ptr.to_le_bytes());
    let lit_ptr = base1 + lit_off as u64;
    let expr_lit_off = push_obj_hdr(&mut p1, 24, 1, 9);
    p1.extend_from_slice(&lit_ptr.to_le_bytes());
    p1.extend_from_slice(&0u64.to_le_bytes());
    let expr_lit = base1 + expr_lit_off as u64;
    let empty_arr1 = push_array(&mut p1, base1, &[]);
    let md1_off = push_obj_hdr(&mut p1, 49, 5, 0);
    for _ in 0..5 {
        p1.extend_from_slice(&empty_arr1.to_le_bytes());
    }
    p1.push(1);
    while (p1.len() & 7) != 0 {
        p1.push(0);
    }
    let md1 = base1 + md1_off as u64;
    p1[88..96].copy_from_slice(&md1.to_le_bytes());

    let base2 = 0x3000_0000u64;
    let mut p2 = make_v2_part(base2, true);
    let expr_const_off = push_obj_hdr(&mut p2, 32, 2, 4);
    p2.extend_from_slice(&nm_id.to_le_bytes());
    p2.extend_from_slice(&1u64.to_le_bytes());
    p2.extend_from_slice(&0u64.to_le_bytes());
    let expr_const = base2 + expr_const_off as u64;

    let expr_app_off = push_obj_hdr(&mut p2, 32, 2, 5);
    p2.extend_from_slice(&expr_const.to_le_bytes());
    p2.extend_from_slice(&expr_lit.to_le_bytes());
    p2.extend_from_slice(&0u64.to_le_bytes());
    let expr_app = base2 + expr_app_off as u64;

    let cv_off = push_obj_hdr(&mut p2, 32, 3, 0);
    p2.extend_from_slice(&nm_id.to_le_bytes());
    p2.extend_from_slice(&1u64.to_le_bytes());
    p2.extend_from_slice(&expr_sort0.to_le_bytes());
    let cv_ptr = base2 + cv_off as u64;

    let tv_off = push_obj_hdr(&mut p2, 32, 3, 0);
    p2.extend_from_slice(&cv_ptr.to_le_bytes());
    p2.extend_from_slice(&expr_app.to_le_bytes());
    p2.extend_from_slice(&1u64.to_le_bytes());
    let tv_ptr = base2 + tv_off as u64;

    let ci_off = push_obj_hdr(&mut p2, 16, 1, 2);
    p2.extend_from_slice(&tv_ptr.to_le_bytes());
    let ci_ptr = base2 + ci_off as u64;

    let hints_off = push_obj_hdr(&mut p2, 16, 0, 2);
    p2.extend_from_slice(&7u32.to_le_bytes());
    p2.extend_from_slice(&0u32.to_le_bytes());
    let hints_ptr = base2 + hints_off as u64;

    let dv_off = push_obj_hdr(&mut p2, 41, 4, 0);
    p2.extend_from_slice(&cv_ptr.to_le_bytes());
    p2.extend_from_slice(&expr_sort0.to_le_bytes());
    p2.extend_from_slice(&hints_ptr.to_le_bytes());
    p2.extend_from_slice(&1u64.to_le_bytes());
    p2.push(1);
    while (p2.len() & 7) != 0 {
        p2.push(0);
    }
    let dv_ptr = base2 + dv_off as u64;
    let ci_def_off = push_obj_hdr(&mut p2, 16, 1, 1);
    p2.extend_from_slice(&dv_ptr.to_le_bytes());
    let ci_def_ptr = base2 + ci_def_off as u64;

    let empty_imp2 = push_array(&mut p2, base2, &[]);
    let consts_arr2 = push_array(&mut p2, base2, &[ci_ptr, ci_def_ptr]);
    let md2_off = push_obj_hdr(&mut p2, 49, 5, 0);
    p2.extend_from_slice(&empty_imp2.to_le_bytes());
    p2.extend_from_slice(&empty_imp2.to_le_bytes());
    p2.extend_from_slice(&consts_arr2.to_le_bytes());
    p2.extend_from_slice(&empty_imp2.to_le_bytes());
    p2.extend_from_slice(&empty_imp2.to_le_bytes());
    p2.push(1);
    while (p2.len() & 7) != 0 {
        p2.push(0);
    }
    let md2 = base2 + md2_off as u64;
    p2[88..96].copy_from_slice(&md2.to_le_bytes());

    let arch = OleanArchive::open_parts(&[&p0, &p1, &p2]).unwrap();
    assert!(arch.is_module());
    assert_eq!(arch.constants_len().unwrap(), 2);

    let c0 = arch.constant_at(0).unwrap();
    assert_eq!(arch.format_name(c0.name_ptr).unwrap(), "Id");
    let OleanConstKind::Theorem { value_ptr, .. } = c0.kind else {
        panic!("expected theorem");
    };
    let mut visited = HashSet::new();
    let mut refs = Vec::new();
    arch.scan_expr_const_refs(value_ptr, &mut visited, |np| {
        refs.push(arch.format_name(np)?);
        Ok(())
    })
    .unwrap();
    assert_eq!(refs, vec!["Id".to_owned()]);

    let OleanExprStep::App(_, arg_p) = arch.read_expr_step(value_ptr).unwrap() else {
        panic!("expected app");
    };
    let OleanExprStep::NatVal(OleanNat::Big(limbs)) = arch.read_expr_step(arg_p).unwrap() else {
        panic!("expected >64KiB GMP bignum");
    };
    assert_eq!(limbs.len(), nlimbs * 2 - 1);
    assert_eq!(limbs[0], 1);

    let c1 = arch.constant_at(1).unwrap();
    assert_eq!(
        c1.kind,
        OleanConstKind::Def {
            value_ptr: expr_sort0,
            hints: OleanHints::Regular(7),
            safety: OleanSafety::Safe,
            all_list_ptr: 1,
        }
    );
}

fn push_png_chunk(out: &mut Vec<u8>, tag: &[u8; 4], payload: &[u8]) {
    out.extend_from_slice(&(payload.len() as u32).to_be_bytes());
    let start = out.len();
    out.extend_from_slice(tag);
    out.extend_from_slice(payload);
    let crc = flexser::core::binary_stream::crc32_ieee(&out[start..]);
    out.extend_from_slice(&crc.to_be_bytes());
}

fn make_stored_zlib(raw: &[u8]) -> Vec<u8> {
    let mut z = Vec::with_capacity(raw.len() + 11);
    z.extend_from_slice(&[0x78, 0x01, 0x01]);
    let len = raw.len() as u16;
    z.extend_from_slice(&len.to_le_bytes());
    z.extend_from_slice(&(!len).to_le_bytes());
    z.extend_from_slice(raw);
    z.extend_from_slice(&flexser::core::binary_stream::adler32(raw).to_be_bytes());
    z
}

fn make_ihdr(width: u32, height: u32, bit_depth: u8, color_type: u8) -> [u8; 13] {
    let mut b = [0u8; 13];
    b[..4].copy_from_slice(&width.to_be_bytes());
    b[4..8].copy_from_slice(&height.to_be_bytes());
    b[8] = bit_depth;
    b[9] = color_type;
    b
}

#[test]
fn bit_reader_all_0_to_32_widths_and_deflate_hdist_31_32() {
    use flexser::core::binary_stream::{VirtualChunkBitReader, adler32, zlib_decompress_chunks};

    const SAMPLES: [[u8; 8]; 3] = [
        [0xA5, 0x3C, 0xF0, 0x0F, 0x55, 0xAA, 0x12, 0x34],
        [0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF],
        [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80],
    ];

    for sample in &SAMPLES {
        let lsb_w = u64::from_le_bytes(*sample);
        let msb_w = u64::from_be_bytes(*sample);
        for n1 in 0..=32u32 {
            let n2 = 32 - n1;
            let slices: [&[u8]; 1] = [sample.as_slice()];
            let mut lsb = VirtualChunkBitReader::new(&slices);
            let mut msb = VirtualChunkBitReader::new(&slices);
            lsb.refill_lsb();
            msb.refill_msb();

            let lp0 = lsb.peek_bits_lsb(n1);
            lsb.drop_bits_lsb(n1);
            let lcnt1 = lsb.bits_available_in_buf();
            let lp1 = lsb.peek_bits_lsb(n2);
            lsb.drop_bits_lsb(n2);
            let lcnt2 = lsb.bits_available_in_buf();
            let lrem = lsb.peek_bits_lsb(32);

            let mp0 = msb.peek_bits_msb(n1);
            msb.drop_bits_msb(n1);
            let mcnt1 = msb.bits_available_in_buf();
            let mp1 = msb.peek_bits_msb(n2);
            msb.drop_bits_msb(n2);
            let mcnt2 = msb.bits_available_in_buf();
            let mrem = msb.peek_bits_msb(32);

            let exp_lp0 = if n1 == 0 {
                0
            } else if n1 == 32 {
                lsb_w as u32
            } else {
                (lsb_w & ((1u64 << n1) - 1)) as u32
            };
            let exp_lb1 = if n1 == 0 { lsb_w } else { lsb_w >> n1 };
            let exp_lp1 = if n2 == 0 {
                0
            } else if n2 == 32 {
                exp_lb1 as u32
            } else {
                (exp_lb1 & ((1u64 << n2) - 1)) as u32
            };
            let exp_lb2 = if n2 == 0 { exp_lb1 } else { exp_lb1 >> n2 };
            let exp_lrem = exp_lb2 as u32;

            let exp_mp0 = if n1 == 0 {
                0
            } else {
                (msb_w >> (64 - n1)) as u32
            };
            let exp_mb1 = if n1 == 0 { msb_w } else { msb_w << n1 };
            let exp_mp1 = if n2 == 0 {
                0
            } else {
                (exp_mb1 >> (64 - n2)) as u32
            };
            let exp_mb2 = if n2 == 0 { exp_mb1 } else { exp_mb1 << n2 };
            let exp_mrem = (exp_mb2 >> 32) as u32;

            assert_eq!(
                (lp0, lcnt1, lp1, lcnt2, lrem),
                (exp_lp0, 64 - n1, exp_lp1, 32, exp_lrem)
            );
            assert_eq!(
                (mp0, mcnt1, mp1, mcnt2, mrem),
                (exp_mp0, 64 - n1, exp_mp1, 32, exp_mrem)
            );

            let split_slices: [&[u8]; 3] = [&sample[..3], &[], &sample[3..]];
            let mut split_lsb = VirtualChunkBitReader::new(&split_slices);
            assert_eq!(split_lsb.read_bits_lsb(n1).unwrap(), exp_lp0);
            assert_eq!(split_lsb.read_bits_lsb(n2).unwrap(), exp_lp1);
            assert_eq!(split_lsb.read_bits_lsb(32).unwrap(), exp_lrem);
        }
    }

    struct LsbWriter {
        out: Vec<u8>,
        buf: u64,
        cnt: u32,
    }
    impl LsbWriter {
        fn write(&mut self, val: u32, n: u32) {
            if n == 0 {
                return;
            }
            let mask = if n == 32 {
                u64::from(u32::MAX)
            } else {
                (1u64 << n) - 1
            };
            self.buf |= (u64::from(val) & mask) << self.cnt;
            self.cnt += n;
            while self.cnt >= 8 {
                self.out.push((self.buf & 0xFF) as u8);
                self.buf >>= 8;
                self.cnt -= 8;
            }
        }
        fn finish_zlib(mut self, raw: &[u8]) -> Vec<u8> {
            if self.cnt > 0 {
                self.out.push((self.buf & 0xFF) as u8);
            }
            self.out.extend_from_slice(&adler32(raw).to_be_bytes());
            self.out
        }
    }

    let build_dyn_zlib = |hlit_count: u32, hdist_count: u32| -> Vec<u8> {
        let mut bw = LsbWriter {
            out: vec![0x78, 0x9C],
            buf: 0,
            cnt: 0,
        };
        bw.write(1, 1);
        bw.write(2, 2);
        bw.write(hlit_count - 257, 5);
        bw.write(hdist_count - 1, 5);
        bw.write(18 - 4, 4);
        for i in 0..18u32 {
            let len = u32::from(i == 2 || i == 17);
            bw.write(len, 3);
        }
        bw.write(0, 1);
        bw.write(1, 1);
        bw.write(127, 7);
        bw.write(1, 1);
        bw.write(106, 7);
        bw.write(0, 1);
        for _ in 257..hlit_count {
            bw.write(0, 1);
        }
        bw.write(0, 1);
        bw.write(1, 1);
        bw.write((hdist_count - 2) - 11, 7);
        bw.write(0, 1);
        for _ in 0..5 {
            bw.write(0, 1);
        }
        bw.write(1, 1);
        bw.finish_zlib(&[0u8; 5])
    };

    for hdist in [30u32, 31, 32] {
        let z = build_dyn_zlib(257, hdist);
        let got = zlib_decompress_chunks(&[z.as_slice()], 16).unwrap();
        assert_eq!(got, vec![0u8; 5]);

        let mut png = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
        push_png_chunk(&mut png, b"IHDR", &make_ihdr(1, 1, 8, 6));
        push_png_chunk(&mut png, b"IDAT", &z);
        push_png_chunk(&mut png, b"IEND", &[]);
        assert!(flexser::formats::png::validate(&png).is_ok());
    }

    let bad_hlit = build_dyn_zlib(287, 32);
    assert!(zlib_decompress_chunks(&[bad_hlit.as_slice()], 16).is_err());
}

#[test]
fn png_consecutive_idat_and_post_idat_plte_trns_redteam() {
    let raw_scanlines = [0u8; 2 * (1 + 2 * 3)];
    let idat_zlib = make_stored_zlib(&raw_scanlines);
    assert!(idat_zlib.len() >= 2);
    let ihdr = make_ihdr(2, 2, 8, 2);

    let mut valid_png = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
    push_png_chunk(&mut valid_png, b"IHDR", &ihdr);
    push_png_chunk(&mut valid_png, b"IDAT", &idat_zlib);
    push_png_chunk(&mut valid_png, b"IEND", &[]);
    assert_eq!(detect_format(&valid_png), Format::Png);
    assert!(flexser::formats::png::validate(&valid_png).is_ok());
    assert!(parse(&valid_png, Format::Auto).is_ok());

    let mut bad_crc = valid_png.clone();
    let corrupt_idx = valid_png.len() - 16;
    bad_crc[corrupt_idx] ^= 0x01;
    assert_eq!(
        flexser::formats::png::validate(&bad_crc).unwrap_err().code,
        ErrorCode::ChecksumMismatch
    );

    let mut consecutive_idats = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
    push_png_chunk(&mut consecutive_idats, b"IHDR", &ihdr);
    push_png_chunk(&mut consecutive_idats, b"IDAT", &idat_zlib[..1]);
    push_png_chunk(&mut consecutive_idats, b"IDAT", &idat_zlib[1..]);
    push_png_chunk(&mut consecutive_idats, b"IEND", &[]);
    assert!(flexser::formats::png::validate(&consecutive_idats).is_ok());

    let mut non_consecutive_idats = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
    push_png_chunk(&mut non_consecutive_idats, b"IHDR", &ihdr);
    push_png_chunk(&mut non_consecutive_idats, b"IDAT", &idat_zlib[..1]);
    push_png_chunk(&mut non_consecutive_idats, b"tEXt", &[b'k', 0, b'v']);
    push_png_chunk(&mut non_consecutive_idats, b"IDAT", &idat_zlib[1..]);
    push_png_chunk(&mut non_consecutive_idats, b"IEND", &[]);
    assert!(flexser::formats::png::validate(&non_consecutive_idats).is_err());

    let mut plte_after_idat = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
    push_png_chunk(&mut plte_after_idat, b"IHDR", &ihdr);
    push_png_chunk(&mut plte_after_idat, b"IDAT", &idat_zlib);
    push_png_chunk(&mut plte_after_idat, b"PLTE", &[0x10, 0x20, 0x30]);
    push_png_chunk(&mut plte_after_idat, b"IEND", &[]);
    assert!(flexser::formats::png::validate(&plte_after_idat).is_err());

    let mut trns_after_idat = Vec::from(&b"\x89PNG\r\n\x1a\n"[..]);
    push_png_chunk(&mut trns_after_idat, b"IHDR", &ihdr);
    push_png_chunk(&mut trns_after_idat, b"IDAT", &idat_zlib);
    push_png_chunk(&mut trns_after_idat, b"tRNS", &[0, 1, 0, 2, 0, 3]);
    push_png_chunk(&mut trns_after_idat, b"IEND", &[]);
    assert!(flexser::formats::png::validate(&trns_after_idat).is_err());
}

#[test]
fn toml_eof_without_newline_trailing_bracket_and_18_level_path() {
    let d1 = flexser::formats::toml::parse(b"port = 42").unwrap();
    let d2 = flexser::formats::toml::parse(b"port = 42\n").unwrap();
    assert_eq!(d1.nodes()[0].kind, NodeKind::Object);
    assert_eq!(d1.string_of(&d1.nodes()[1]), Some("port"));
    assert_eq!(d1.nodes()[2].kind, NodeKind::Int64);
    assert_eq!(d1.nodes()[2].payload as i64, 42);
    assert_eq!(d1.nodes(), d2.nodes());

    assert!(flexser::formats::toml::validate(b"port = 42\n[").is_err());
    assert!(flexser::formats::toml::parse(b"port = 42\n[").is_err());
    assert!(flexser::formats::toml::validate(b"[").is_err());

    let deep_src =
        b"[s01.s02.s03.s04.s05.s06.s07.s08.s09.s10.s11.s12.s13.s14.s15.s16.s17.s18]\nval = 777";
    let deep = flexser::formats::toml::parse(deep_src).unwrap();
    let nodes = deep.nodes();
    for lvl in 0..18usize {
        let obj_idx = lvl * 2;
        let key_idx = obj_idx + 1;
        assert_eq!(nodes[obj_idx].kind, NodeKind::Object);
        assert_eq!(nodes[obj_idx].aux, 1);
        let expected_seg = format!("s{:02}", lvl + 1);
        assert_eq!(deep.string_of(&nodes[key_idx]), Some(expected_seg.as_str()));
    }
    assert_eq!(nodes[36].kind, NodeKind::Object);
    assert_eq!(nodes[36].aux, 1);
    assert_eq!(deep.string_of(&nodes[37]), Some("val"));
    assert_eq!(nodes[38].kind, NodeKind::Int64);
    assert_eq!(nodes[38].payload as i64, 777);
}
