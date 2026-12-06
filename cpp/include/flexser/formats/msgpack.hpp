// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/msgpack.hpp — Declarative Binary MessagePack Specification
// ============================================================================

#include "../core/facade.hpp"
#include "../core/tlv_engine.hpp"

#include <cstdint>

namespace flexser::msgpack {

struct MsgPackSpec {
    static constexpr Format kFormat = Format::MsgPack;
    static constexpr core::KeyLenMode kKeyLenMode = core::KeyLenMode::FixStrA0;

    static constexpr uint8_t kPosFixIntMax = 0x7fu;
    static constexpr uint8_t kNegFixIntMin = 0xe0u;
    static constexpr uint8_t kFixMapBase   = 0x80u;
    static constexpr uint8_t kFixMapMask   = 0xf0u;
    static constexpr size_t  kFixMapMax    = 15u;
    static constexpr uint8_t kFixArrBase   = 0x90u;
    static constexpr uint8_t kFixArrMask   = 0xf0u;
    static constexpr size_t  kFixArrMax    = 15u;
    static constexpr uint8_t kFixStrBase   = 0xa0u;
    static constexpr uint8_t kFixStrMask   = 0xe0u;

    static constexpr uint8_t kNilTag     = 0xc0u;
    static constexpr uint8_t kFalseTag   = 0xc2u;
    static constexpr uint8_t kTrueTag    = 0xc3u;
    static constexpr uint8_t kBin8Tag    = 0xc4u;
    static constexpr uint8_t kBin16Tag   = 0xc5u;
    static constexpr uint8_t kBin32Tag   = 0xc6u;
    static constexpr uint8_t kFloat32Tag = 0xcau;
    static constexpr uint8_t kFloat64Tag = 0xcbu;
    static constexpr uint8_t kUint8Tag   = 0xccu;
    static constexpr uint8_t kUint16Tag  = 0xcdu;
    static constexpr uint8_t kUint32Tag  = 0xceu;
    static constexpr uint8_t kUint64Tag  = 0xcfu;
    static constexpr uint8_t kInt8Tag    = 0xd0u;
    static constexpr uint8_t kInt16Tag   = 0xd1u;
    static constexpr uint8_t kInt32Tag   = 0xd2u;
    static constexpr uint8_t kInt64Tag   = 0xd3u;
    static constexpr uint8_t kStr8Tag    = 0xd9u;
    static constexpr uint8_t kStr16Tag   = 0xdau;
    static constexpr uint8_t kStr32Tag   = 0xdbu;
    static constexpr uint8_t kArr16Tag   = 0xdcu;
    static constexpr uint8_t kArr32Tag   = 0xddu;
    static constexpr uint8_t kMap16Tag   = 0xdeu;
    static constexpr uint8_t kMap32Tag   = 0xdfu;

    template <typename Sink>
    [[nodiscard]] static bool parse_extension(
        uint8_t tag, size_t val_off, dialect::ByteCursor& cur, Sink& sink, Error& err) {
        switch (tag) {
            case 0xd4u: case 0xd5u: case 0xd6u: case 0xd7u: case 0xd8u: {
                uint8_t et = 0; dialect::BytesToken b{};
                return cur.read_u8(et, err) && cur.slice_bytes(size_t{1} << (tag - 0xd4u), b, err) && sink.on_bytes(b, err);
            }
            case 0xc7u: { uint8_t n = 0, et = 0; dialect::BytesToken b{}; return cur.read_u8(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc8u: { uint16_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be16(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc9u: { uint32_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be32(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            default:
                err = Error{ErrorCode::InvalidSyntax, val_off, "reserved 0xc1 byte in MessagePack"};
                return false;
        }
    }
};

using MsgPackDialect = core::tlv::BinaryTagDialect<MsgPackSpec>;
using MsgPackEmitter = core::tlv::BinaryTagEmitter<MsgPackSpec>;

FLEXSER_DEFINE_DIALECT_API_NO_OPTS(MsgPackDialect)
FLEXSER_DEFINE_BINARY_EMITTER_API(MsgPackEmitter)

} // namespace flexser::msgpack
