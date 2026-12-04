// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"

#include <expat.h>
#include <vector>

namespace velori::xml::detail {

// Expat processes DTD grammar and encoded input. Its callbacks populate the
// same tape as the SIMD parser and leave external entities unloaded.
class DtdParser {
public:
    DtdParser(TapeBuilder& tape, const ParseOptions& options, size_t raw_size)
        : tape_(tape), options_(options),
          budget_(raw_size + std::min<size_t>(raw_size, 128 * 1024) * 64 + 1024 * 1024) {}

    [[nodiscard]] Result<void> parse(std::string_view input) {
        const std::unique_ptr<std::remove_pointer_t<XML_Parser>, decltype(&XML_ParserFree)>
            parser(XML_ParserCreate(nullptr), &XML_ParserFree);
        if (!parser) return Error{ErrorCode::InputTooLarge, 0, "cannot allocate XML parser"};
        parser_ = parser.get();
        source_ = input;
        if (input.starts_with("\xEF\xBB\xBF")) {
            auto decl = input.substr(3);
            if (decl.starts_with("<?xml")) {
                decl = decl.substr(0, decl.find("?>"));
                const auto name = decl.find("encoding");
                if (name != std::string_view::npos) {
                    const auto first = decl.find_first_of(R"quotes("')quotes", name + 8);
                    if (first != std::string_view::npos) {
                        auto encoding = decl.substr(first + 1);
                        encoding = encoding.substr(0, encoding.find(decl[first]));
                        constexpr std::string_view utf8 = "utf-8";
                        const bool same = encoding.size() == utf8.size() &&
                            std::equal(encoding.begin(), encoding.end(), utf8.begin(), [](char a, char b) {
                                return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b;
                            });
                        if (!same) return Error{ErrorCode::InvalidSyntax, 3 + first, "XML encoding conflicts with the UTF-8 BOM"};
                    }
                }
            }
        }
        XML_SetUserData(parser_, this);
        XML_SetElementHandler(parser_, start_element, end_element);
        XML_SetCharacterDataHandler(parser_, characters);
        XML_SetCdataSectionHandler(parser_, start_cdata, end_cdata);
        XML_SetCommentHandler(parser_, comment);
        XML_SetProcessingInstructionHandler(parser_, processing_instruction);
        XML_SetExternalEntityRefHandler(parser_, skip_external);
        XML_SetParamEntityParsing(parser_, XML_PARAM_ENTITY_PARSING_ALWAYS);
#if defined(XML_DTD) || (defined(XML_GE) && XML_GE == 1)
        XML_SetBillionLaughsAttackProtectionActivationThreshold(parser_, 1024 * 1024);
        XML_SetBillionLaughsAttackProtectionMaximumAmplification(parser_, 64.0f);
#endif
        do {
            const auto size = std::min<size_t>(input.size(), 64 * 1024);
            if (XML_Parse(parser_, input.data(), static_cast<int>(size), size == input.size()) == XML_STATUS_ERROR) {
                if (error_.code != ErrorCode::Ok) return error_;
                const auto offset = byte_index();
                const auto code = XML_GetErrorCode(parser_) == XML_ERROR_AMPLIFICATION_LIMIT_BREACH
                    ? ErrorCode::InputTooLarge : ErrorCode::InvalidSyntax;
                return Error{code, offset < 0 ? 0 : static_cast<size_t>(offset),
                             code == ErrorCode::InputTooLarge ? "XML entity expansion budget exceeded"
                                                             : "malformed XML declaration, entity, or DTD"};
            }
            input.remove_prefix(size);
        } while (!input.empty());
        flush();
        tape_.finish();
        return {};
    }

private:
    int64_t byte_index() const {
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 11)
        return XML_GetCurrentByteIndex64(parser_);
#else
        return XML_GetCurrentByteIndex(parser_);
#endif
    }

    int64_t byte_count() const {
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 11)
        return XML_GetCurrentByteCount64(parser_);
#else
        return XML_GetCurrentByteCount(parser_);
#endif
    }

    static DtdParser& state(void* ptr) { return *static_cast<DtdParser*>(ptr); }

    void stop(ErrorCode code, const char* message) {
        const auto offset = byte_index();
        error_ = Error{code, offset < 0 ? 0 : static_cast<size_t>(offset), message};
        XML_StopParser(parser_, XML_FALSE);
    }

    bool charge(size_t count) {
        if (count > budget_) {
            stop(ErrorCode::InputTooLarge, "XML entity expansion budget exceeded");
            return false;
        }
        budget_ -= count;
        return true;
    }

    uint32_t parent() const { return stack_.empty() ? 0 : stack_.back(); }

    void leaf(NodeKind kind, std::string_view name, std::string_view text) {
        const auto key = tape_.arena().append(name);
        const auto value = tape_.arena().append(text);
        tape_.emit_leaf(kind, parent(), key, static_cast<uint32_t>(name.size()), true,
                        value, static_cast<uint32_t>(text.size()), true);
    }

    void flush() {
        if ((cdata_ || !pending_.empty()) && (cdata_ || options_.preserve_whitespace ||
                pending_.find_first_not_of(" \t\r\n") != std::string::npos)) {
            const auto kind = cdata_ ? NodeKind::CData : NodeKind::Text;
            if (borrowed_) {
                tape_.emit_leaf(kind, parent(), 0, 0, false, static_cast<uint32_t>(pending_offset_),
                                static_cast<uint32_t>(pending_.size()), false);
            } else {
                leaf(kind, {}, pending_);
            }
        }
        pending_.clear();
        borrowed_ = false;
    }

    static void XMLCALL start_element(void* ptr, const char* tag, const char** attrs) {
        auto& p = state(ptr);
        p.flush();
        if (p.stack_.size() >= p.options_.max_depth) {
            p.stop(ErrorCode::DepthLimitExceeded, "XML element depth exceeded");
            return;
        }
        const std::string_view name(tag);
        if (!p.charge(name.size() + sizeof(TapeNode))) return;
        const auto key = p.tape_.arena().append(name);
        uint32_t block = 0, count = 0;
        if (*attrs) {
            size_t size = sizeof(uint32_t);
            for (const char** a = attrs; *a; a += 2) {
                ++count;
                size += 8 + std::strlen(a[0]) + std::strlen(a[1]);
            }
            if (!p.charge(size)) return;
            char* bytes = p.tape_.arena().alloc_raw(size, block);
            std::memcpy(bytes, &count, sizeof(count));
            char* next = bytes + sizeof(count);
            for (const char** a = attrs; *a; a += 2) {
                const auto k = static_cast<uint32_t>(std::strlen(a[0]));
                const auto v = static_cast<uint32_t>(std::strlen(a[1]));
                std::memcpy(next, &k, 4);
                std::memcpy(next + 4, &v, 4);
                std::memcpy(next + 8, a[0], k);
                std::memcpy(next + 8 + k, a[1], v);
                next += 8 + k + v;
            }
            p.tape_.arena().commit_used(block, size);
        }
        p.stack_.push_back(p.tape_.open_container(NodeKind::Element, p.parent(), key,
            static_cast<uint32_t>(name.size()), true, count != 0, 0, count != 0, block));
    }

    static void XMLCALL end_element(void* ptr, const char*) {
        auto& p = state(ptr);
        p.flush();
        p.tape_.close_container(p.stack_.back());
        p.stack_.pop_back();
    }

    static void XMLCALL characters(void* ptr, const char* text, int length) {
        auto& p = state(ptr);
        const auto size = static_cast<size_t>(length);
        if (p.stack_.empty() || !p.charge(size)) return;
        const auto idx = p.byte_index();
        const auto offset = idx < 0 ? p.source_.size() : static_cast<size_t>(idx);
        const bool matches = offset <= p.source_.size() && size <= p.source_.size() - offset
                          && p.source_.substr(offset, size) == std::string_view(text, size)
                          && static_cast<size_t>(p.byte_count()) == size;
        if (p.pending_.empty()) {
            p.pending_offset_ = offset;
            p.borrowed_ = matches;
        } else {
            p.borrowed_ = p.borrowed_ && matches && offset == p.pending_offset_ + p.pending_.size();
        }
        p.pending_.append(text, size);
    }

    static void XMLCALL start_cdata(void* ptr) {
        auto& p = state(ptr);
        p.flush();
        p.cdata_ = true;
    }

    static void XMLCALL end_cdata(void* ptr) {
        auto& p = state(ptr);
        p.flush();
        p.cdata_ = false;
    }

    static void XMLCALL comment(void* ptr, const char* text) {
        auto& p = state(ptr);
        p.flush();
        if (p.options_.preserve_comments && p.charge(std::strlen(text) + sizeof(TapeNode)))
            p.leaf(NodeKind::Comment, {}, text);
    }

    static void XMLCALL processing_instruction(void* ptr, const char* name, const char* text) {
        auto& p = state(ptr);
        p.flush();
        if (p.options_.preserve_comments &&
            p.charge(std::strlen(name) + std::strlen(text) + sizeof(TapeNode)))
            p.leaf(NodeKind::PI, name, text);
    }

    static int XMLCALL skip_external(XML_Parser, const char*, const char*, const char*, const char*) {
        return XML_STATUS_OK;
    }

    TapeBuilder& tape_;
    const ParseOptions& options_;
    size_t budget_;
    XML_Parser parser_ = nullptr;
    std::vector<uint32_t> stack_;
    std::string_view source_;
    std::string pending_;
    size_t pending_offset_ = 0;
    bool borrowed_ = false;
    Error error_{ErrorCode::Ok};
    bool cdata_ = false;
};

[[nodiscard]] inline Result<void> parse_xml_dtd(Document& doc, std::string_view input,
                                                 const ParseOptions& options) {
    TapeBuilder tape(doc, Format::Xml, input.data(), input.size(), input.size() / 32 + 16);
    return DtdParser(tape, options, input.size()).parse(input);
}

} // namespace velori::xml::detail
