// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/bencode.hpp — Declarative BEP-0003 Bencode Specification
// ============================================================================

#include "../core/facade.hpp"
#include "../core/tlv_engine.hpp"

namespace flexser::bencode {

struct BencodeSpec {
    static constexpr Format kFormat = Format::Bencode;
    static constexpr bool kSortedKeys = true;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr char kIntLead  = 'i';
    static constexpr char kListLead = 'l';
    static constexpr char kDictLead = 'd';
    static constexpr char kEndDelim = 'e';
};

using BencodeDialect = core::tlv::DelimitedTlvDialect<BencodeSpec>;
using BencodeEmitter = core::tlv::DelimitedTlvEmitter<BencodeSpec>;

FLEXSER_DEFINE_DIALECT_API_NO_OPTS(BencodeDialect)
FLEXSER_DEFINE_EMITTER_API(BencodeEmitter)

} // namespace flexser::bencode
