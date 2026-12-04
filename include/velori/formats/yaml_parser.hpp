// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/simd_scan.hpp"

#include <array>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef VELORI_WITH_FYAML
#include <libfyaml/libfyaml-core.h>
#endif

namespace velori::yaml::detail {

[[nodiscard]] constexpr bool true_scalar(std::string_view s) {
    return s == "true" || s == "True" || s == "TRUE";
}

// Core Schema has already identified the four-byte true or five-byte false spelling.
[[nodiscard]] constexpr bool core_bool_value(NodeKind kind, size_t size) {
    return kind == NodeKind::Bool && size == 4;
}

[[nodiscard]] inline NodeKind core_number_kind(std::string_view s) {
    auto unsigned_part = s;
    if (s.front() == '-' || s.front() == '+') unsigned_part.remove_prefix(1);
    size_t i = 0;
    auto decimal = [&]() {
        const auto start = i;
        while (i < unsigned_part.size() && static_cast<uint8_t>(unsigned_part[i] - '0') <= 9u) ++i;
        return i != start;
    };
    bool mantissa = decimal();
    if (mantissa && i == unsigned_part.size()) return NodeKind::Int;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'o')) {
        const int base = s[1] == 'x' ? 16 : 8;
        for (char c : s.substr(2)) {
            const int digit = escape::hex_nibble(c);
            if (digit < 0 || digit >= base) return NodeKind::String;
        }
        return NodeKind::Int;
    }
    if (i < unsigned_part.size() && unsigned_part[i] == '.') {
        if (i == 0 && unsigned_part.size() == 4 &&
            (unsigned_part == ".inf" || unsigned_part == ".Inf" || unsigned_part == ".INF" ||
             s == ".nan" || s == ".NaN" || s == ".NAN")) return NodeKind::Float;
        ++i;
        mantissa = decimal() || mantissa;
    }
    if (mantissa && i < unsigned_part.size() && (unsigned_part[i] == 'e' || unsigned_part[i] == 'E')) {
        ++i;
        if (i < unsigned_part.size() && (unsigned_part[i] == '+' || unsigned_part[i] == '-')) ++i;
        mantissa = decimal();
    }
    return mantissa && i == unsigned_part.size() ? NodeKind::Float : NodeKind::String;
}

[[nodiscard]] VELORI_AINLINE NodeKind core_kind(std::string_view s) {
    if (s.empty()) return NodeKind::Null;
    switch (s.front()) {
        case '~': case 'n': case 'N':
            return s == "~" || s == "null" || s == "Null" || s == "NULL" ? NodeKind::Null : NodeKind::String;
        case 't': case 'T':
            return true_scalar(s) ? NodeKind::Bool : NodeKind::String;
        case 'f': case 'F':
            return s == "false" || s == "False" || s == "FALSE" ? NodeKind::Bool : NodeKind::String;
        case '+': case '-': case '.':
            break;
        default:
            if (static_cast<uint8_t>(s.front() - '0') > 9) return NodeKind::String;
    }
    return core_number_kind(s);
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t plain_line_breaks(const char* first, size_t size) {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const auto needle = hn::Set(d, uint8_t('\n'));
    const auto* bytes = reinterpret_cast<const uint8_t*>(first);
    const size_t lanes = hn::Lanes(d);
    uint64_t mask = 0;
    for (size_t offset = 0; offset < size; offset += lanes) {
        const auto block = size - offset >= lanes ? hn::LoadU(d, bytes + offset)
            : hn::LoadN(d, bytes + offset, size - offset);
        mask |= simd::mask_bits_u64(d, hn::Eq(block, needle)) << offset;
    }
    return mask;
}

HWY_AFTER_NAMESPACE();

// Plain block records can be emitted in preorder. The event parser owns
// indentation, scalar styles and graph features outside this subset.
class PlainBlockParser {
public:
    PlainBlockParser(TapeBuilder& tape, std::string_view input) : tape_(tape), input_(input) {}

    HWY_ATTR bool parse() {
        const bool sequence_root = input_.starts_with("- ");
        const auto root = tape_.open_container(sequence_root ? NodeKind::Array : NodeKind::Object, 0);
        if (sequence_root) {
            sequence_ = root;
            sequence_indent_ = 0;
        }

        size_t start = 0;
        for (size_t block = 0; block < input_.size(); block += 64) {
            auto lines = plain_line_breaks(input_.data() + block, std::min<size_t>(64, input_.size() - block));
            while (lines) {
                const size_t end = block + std::countr_zero(lines);
                if (!parse_line(root, sequence_root, start, end)) return false;
                start = end + 1;
                lines &= lines - 1;
            }
        }
        if (start < input_.size() && !parse_line(root, sequence_root, start, input_.size())) return false;
        if (sequence_ && !record_) return false;
        finish_sequence();
        if (!sequence_root) tape_.close_container(root);
        tape_.finish();
        return root_fields_ || sequence_root;
    }

private:
    static constexpr bool value_char(char c) {
        return simd::ascii_key_char(c) | (c == '.') | (c == '+');
    }

    VELORI_AINLINE bool parse_line(uint32_t root, bool sequence_root, size_t start, size_t end) {
        if (end > start && end != input_.size() && input_[end - 1] == '\r') --end;
        size_t body = start;
        while (body < end && input_[body] == ' ') ++body;
        if (body == end) return true;
        const size_t indent = body - start;
        if (sequence_ && end - body >= 2 && input_[body] == '-' && input_[body + 1] == ' ') {
            if (!record_) sequence_indent_ = indent;
            if (indent != sequence_indent_ || (!sequence_root && indent == 0)) return false;
            if (record_) tape_.close_container(record_);
            record_ = tape_.open_container(NodeKind::Object, sequence_);
            return field(record_, body + 2, end, false);
        }
        if (record_ && indent == sequence_indent_ + 2) return field(record_, body, end, false);
        if (sequence_root || indent || (sequence_ && !record_)) return false;
        finish_sequence();
        return field(root, body, end, true);
    }

    VELORI_AINLINE bool field(uint32_t parent, size_t start, size_t end, bool root) {
        if (start == end || input_[start] == '-') return false;
        const char* bytes = input_.data();
        const size_t length = simd::ascii_key_prefix({bytes + start, input_.size() - start});
        const size_t colon = start + length;
        if (!length || colon >= end || bytes[colon] != ':' || length > TapeNode::kMaxFastKey)
            return false;

        const size_t value_offset = colon + 2;
        if (colon + 1 == end) {
            if (!root || !remember_root_key({bytes + start, length})) return false;
            sequence_ = tape_.open_container(NodeKind::Array, parent, static_cast<uint32_t>(start),
                                             static_cast<uint32_t>(length));
            return true;
        }
        if (value_offset >= end || bytes[colon + 1] != ' ' ||
            (value_offset + 1 == end && bytes[value_offset] == '-')) return false;
        if (simd::detail::ascii_prefix<value_char>({bytes + value_offset, input_.size() - value_offset}) !=
            end - value_offset) return false;
        const std::string_view key(bytes + start, length);
        if (!(root ? remember_root_key(key) : unique_record_key(parent, key))) return false;
        const std::string_view value(bytes + value_offset, end - value_offset);
        const auto kind = core_kind(value);
        tape_.emit_leaf(kind, parent, static_cast<uint32_t>(start),
            static_cast<uint32_t>(length), false, static_cast<uint32_t>(value_offset),
            static_cast<uint32_t>(value.size()), false, core_bool_value(kind, value.size()));
        return true;
    }

    bool key_equal(uint32_t index, std::string_view key) {
        const auto& node = tape_.nodes()[index];
        return node.raw_key_len() == key.size() &&
            velori::detail::fast_eq({input_.data() + node.key_or_len, key.size()}, key);
    }

    bool remember_root_key(std::string_view key) {
        if (root_fields_ == root_keys_.size() / 2) return false;
        constexpr size_t mask = 511;
        const uint64_t word = key.size() <= 8 ? velori::detail::pack_first8(key.data(), key.size())
                                             : std::hash<std::string_view>{}(key);
        size_t slot = ((word ^ (word >> 32)) * 0x9e3779b97f4a7c15ULL) >> 55;
        for (; root_keys_[slot]; slot = (slot + 1) & mask) {
            if (key_equal(root_keys_[slot], key)) return false;
        }
        root_keys_[slot] = static_cast<uint32_t>(tape_.nodes().size());
        ++root_fields_;
        return true;
    }

    bool unique_record_key(uint32_t parent, std::string_view key) {
        const auto size = tape_.nodes().size();
        // Larger records use the event parser's mapping index.
        if (size - parent > 32) return false;
        for (uint32_t field = parent + 1; field < size; ++field) {
            if (key_equal(field, key)) return false;
        }
        return true;
    }

    void finish_sequence() {
        if (record_) tape_.close_container(record_);
        if (sequence_) tape_.close_container(sequence_);
        record_ = sequence_ = 0;
    }

    TapeBuilder& tape_;
    std::string_view input_;
    std::array<uint32_t, 512> root_keys_{};
    size_t root_fields_ = 0;
    size_t sequence_indent_ = 0;
    uint32_t sequence_ = 0;
    uint32_t record_ = 0;
};

#ifdef VELORI_WITH_FYAML

struct YamlNode {
    NodeKind kind = NodeKind::Null;
    std::string scalar;
    std::vector<uint32_t> children;
    size_t offset = 0;
    bool borrowed = false;
    bool merge = false;
    bool open = false;
};

class EventParser {
public:
    EventParser(TapeBuilder& tape, std::string_view input) : tape_(tape), input_(input) {}
    EventParser(const EventParser&) = delete;
    EventParser& operator=(const EventParser&) = delete;
    ~EventParser() {
        if (event_) fy_parser_event_free(parser_, event_);
        if (parser_) fy_parser_destroy(parser_);
    }

    [[nodiscard]] Result<void> parse() {
        fy_parse_cfg config{};
        config.flags = static_cast<fy_parse_cfg_flags>(FYPCF_QUIET | FYPCF_COLLECT_DIAG | FYPCF_DEFAULT_VERSION_1_2);
        fy_diag_cfg diagnostics{};
        fy_diag_cfg_default(&diagnostics);
        diagnostics.fp = nullptr;
        diagnostics.output_fn = [](fy_diag*, void*, const char*, size_t) {};
        config.diag = fy_diag_create(&diagnostics);
        parser_ = fy_parser_create(&config);
        if (config.diag) fy_diag_unref(config.diag);
        if (!parser_) return Error{ErrorCode::InputTooLarge, 0, "cannot allocate YAML parser"};
        if (fy_parser_set_string(parser_, input_.empty() ? "" : input_.data(), input_.size()) != 0)
            return Error{ErrorCode::InvalidSyntax, 0, "cannot initialize YAML input"};
        if (!next() || event_->type != FYET_STREAM_START || !next()) return error_;
        if (event_->type == FYET_STREAM_END) {
            tape_.emit_leaf(NodeKind::Null, 0, 0, 0, false, 0, 0, false);
            tape_.finish();
            return {};
        }
        if (event_->type != FYET_DOCUMENT_START) return syntax("expected YAML document");
        uint32_t root = 0;
        if (!next() || !read_node(0, root) || !next()) return error_;
        if (event_->type != FYET_DOCUMENT_END) return syntax("expected end of YAML document");
        if (!next()) return error_;
        if (event_->type != FYET_STREAM_END) return syntax("Document holds one YAML document");
        if (!emit(root, 0, {}, 0)) return error_;
        tape_.finish();
        return {};
    }

private:
    struct TapeKey { uint32_t offset = 0, size = 0; bool arena = false; };

    Error syntax(const char* msg, ErrorCode code = ErrorCode::InvalidSyntax) {
        error_ = Error{code, offset(), msg};
        return error_;
    }
    bool fail(const char* msg, ErrorCode code = ErrorCode::InvalidSyntax) {
        syntax(msg, code);
        return false;
    }
    size_t offset() const {
        const auto* mark = event_ ? fy_event_start_mark(event_) : nullptr;
        return mark ? mark->input_pos : last_offset_;
    }

    bool next() {
        last_offset_ = offset();
        if (event_) fy_parser_event_free(parser_, event_);
        event_ = fy_parser_parse(parser_);
        if (!event_) error_ = Error{ErrorCode::InvalidSyntax, last_offset_, "invalid YAML event"};
        return event_ != nullptr;
    }

    static std::string_view token_text(fy_token* token) {
        size_t size = 0;
        if (token) {
            const char* bytes = fy_token_get_text(token, &size);
            if (bytes && size) return {bytes, size};
        }
        return {};
    }

    void anchor(fy_token* name, uint32_t id) {
        if (name) anchors_[std::string(token_text(name))] = id;
    }

    bool scalar(YamlNode& node) {
        const auto& s = event_->scalar;
        const auto text = token_text(s.value);
        node.scalar.assign(text);
        const auto tag = token_text(s.tag);
        const auto style = fy_token_scalar_style(s.value);
        const bool plain = style == FYSS_PLAIN || !s.value;
        node.kind = tag == "!" || (!plain && tag.empty()) ? NodeKind::String : core_kind(node.scalar);
        if (tag == "tag:yaml.org,2002:str") node.kind = NodeKind::String;
        else if (tag == "tag:yaml.org,2002:null" && node.kind != NodeKind::Null) return fail("invalid !!null");
        else if (tag == "tag:yaml.org,2002:bool" && node.kind != NodeKind::Bool) return fail("invalid !!bool");
        else if (tag == "tag:yaml.org,2002:int" && node.kind != NodeKind::Int) return fail("invalid !!int");
        else if (tag == "tag:yaml.org,2002:float") {
            if (node.kind != NodeKind::Int && node.kind != NodeKind::Float) return fail("invalid !!float");
            node.kind = NodeKind::Float;
        } else if (!tag.empty() && tag != "!" && !tag.starts_with("tag:yaml.org,2002:")) {
            node.kind = NodeKind::String;
        }
        node.merge = node.scalar == "<<" && ((plain && tag.empty()) || tag == "tag:yaml.org,2002:merge");
        const auto* mark = s.value ? fy_token_start_mark(s.value) : nullptr;
        const auto first = mark ? mark->input_pos : node.offset;
        const bool sliceable = plain || style == FYSS_SINGLE_QUOTED || style == FYSS_DOUBLE_QUOTED;
        if (sliceable && first <= input_.size() && text.size() <= input_.size() - first &&
            input_.substr(first, text.size()) == text) {
            node.borrowed = true;
            node.offset = first;
        }
        return true;
    }

    bool read_node(size_t depth, uint32_t& id) {
        if (depth > 256) return fail("YAML nesting exceeds 256", ErrorCode::DepthLimitExceeded);
        if (event_->type == FYET_ALIAS) {
            const auto it = anchors_.find(std::string(token_text(event_->alias.anchor)));
            if (it == anchors_.end()) return fail("undefined YAML alias");
            if (nodes_[it->second].open) return fail("cyclic YAML alias");
            id = it->second;
            return true;
        }
        id = static_cast<uint32_t>(nodes_.size());
        nodes_.emplace_back();
        nodes_[id].offset = offset();
        if (event_->type == FYET_SCALAR) {
            anchor(event_->scalar.anchor, id);
            return scalar(nodes_[id]);
        }
        const bool map = event_->type == FYET_MAPPING_START;
        if (!map && event_->type != FYET_SEQUENCE_START) return fail("expected YAML node");
        anchor(map ? event_->mapping_start.anchor : event_->sequence_start.anchor, id);
        nodes_[id].kind = map ? NodeKind::Object : NodeKind::Array;
        nodes_[id].open = true;
        const auto end = map ? FYET_MAPPING_END : FYET_SEQUENCE_END;
        while (next() && event_->type != end) {
            uint32_t child = 0;
            if (!read_node(depth + 1, child)) return false;
            nodes_[id].children.push_back(child);
        }
        nodes_[id].open = false;
        return event_ != nullptr;
    }

    // Resolve merges in precedence order. An explicit key wins, followed by
    // the first mapping in a merge sequence with that key.
    bool mapping(const YamlNode& map, std::vector<std::pair<uint32_t, uint32_t>>& out,
                 std::unordered_set<std::string_view>& names, size_t depth) {
        if (depth > 256) return fail("YAML merge depth exceeded", ErrorCode::DepthLimitExceeded);
        if (map.kind != NodeKind::Object) return fail("YAML merge requires a mapping");
        std::unordered_set<std::string_view> own;
        for (size_t i = 0; i < map.children.size(); i += 2) {
            if (!charge(1)) return false;
            const auto id = map.children[i];
            const auto& key = nodes_[id];
            if (key.kind == NodeKind::Object || key.kind == NodeKind::Array) return fail("YAML mapping key must be scalar");
            if (!own.insert(key.scalar).second) return fail("duplicate YAML mapping key");
            if (!key.merge && names.insert(key.scalar).second) out.emplace_back(id, map.children[i + 1]);
        }
        for (size_t i = 0; i < map.children.size(); i += 2) {
            if (!nodes_[map.children[i]].merge) continue;
            const auto& value = nodes_[map.children[i + 1]];
            if (value.kind == NodeKind::Array) {
                for (const auto child : value.children)
                    if (!mapping(nodes_[child], out, names, depth + 1)) return false;
            } else if (!mapping(value, out, names, depth + 1)) {
                return false;
            }
        }
        return true;
    }

    bool charge(size_t bytes) {
        if (bytes > budget_) return fail("YAML expansion budget exceeded", ErrorCode::InputTooLarge);
        budget_ -= bytes;
        return true;
    }

    TapeKey token(const YamlNode& n) {
        return {n.borrowed ? static_cast<uint32_t>(n.offset) : tape_.arena().append(n.scalar),
                static_cast<uint32_t>(n.scalar.size()), !n.borrowed};
    }

    bool emit_mapping(const YamlNode& map, uint32_t parent, size_t depth) {
        bool small = map.children.size() <= 16;
        for (size_t i = 0; small && i < map.children.size(); i += 2)
            small = !nodes_[map.children[i]].merge;
        if (small) {
            for (size_t i = 0; i < map.children.size(); i += 2) {
                if (!charge(1)) return false;
                const auto& key = nodes_[map.children[i]];
                if (key.kind == NodeKind::Object || key.kind == NodeKind::Array)
                    return fail("YAML mapping key must be scalar");
                for (size_t j = 0; j < i; j += 2) {
                    if (key.scalar == nodes_[map.children[j]].scalar)
                        return fail("duplicate YAML mapping key");
                }
                if (!emit(map.children[i + 1], parent, token(key), depth + 1)) return false;
            }
            return true;
        }
        std::vector<std::pair<uint32_t, uint32_t>> members;
        std::unordered_set<std::string_view> names;
        if (!mapping(map, members, names, 0)) return false;
        for (const auto [k, v] : members) {
            if (!emit(v, parent, token(nodes_[k]), depth + 1)) return false;
        }
        return true;
    }

    bool emit(uint32_t id, uint32_t parent, TapeKey key, size_t depth) {
        const auto& n = nodes_[id];
        if (depth > 256) return fail("YAML alias nesting exceeds 256", ErrorCode::DepthLimitExceeded);
        if (!charge(sizeof(TapeNode) + key.size + n.scalar.size())) return false;
        if (n.kind == NodeKind::Array || n.kind == NodeKind::Object) {
            const auto index = tape_.open_container(n.kind, parent, key.offset, key.size, key.arena);
            if (n.kind == NodeKind::Array) {
                for (const auto child : n.children) if (!emit(child, index, {}, depth + 1)) return false;
            } else if (!emit_mapping(n, index, depth)) {
                return false;
            }
            tape_.close_container(index);
        } else {
            const auto v = token(n);
            tape_.emit_leaf(n.kind, parent, key.offset, key.size, key.arena,
                            v.offset, v.size, v.arena, core_bool_value(n.kind, n.scalar.size()));
        }
        return true;
    }

    TapeBuilder& tape_;
    std::string_view input_;
    fy_parser* parser_ = nullptr;
    fy_event* event_ = nullptr;
    size_t last_offset_ = 0;
    std::vector<YamlNode> nodes_;
    std::unordered_map<std::string, uint32_t> anchors_;
    size_t budget_ = input_.size() + std::min<size_t>(input_.size(), 128 * 1024) * 64 + 1024 * 1024;
    Error error_{};
};

#endif
} // namespace velori::yaml::detail
