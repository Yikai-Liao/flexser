// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/serde.hpp — Unified Pull-Cursor Deserializer (`ValueCursor` + `Node`)
// ----------------------------------------------------------------------------
// Single authority for C++20 reflection, container, optional, wrapper (`Attr`,
// `Text`, `Rename`), and `ViewLifetime` (`ErrorCode::UnbufferedEscapeInView`)
// deserialization across BOTH materialized `Document`/`Node` trees AND zero-Tape
// streaming value cursors with zero virtual calls and zero function-pointer tables.
// ============================================================================

#include "document.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::serde {

namespace detail {

struct ViewLifetime {
    // Engaged (`has_value()`) when decoding from a transient/rvalue source:
    //   - `*borrowed` is the caller buffer that outlives the operation (or empty if rvalue!).
    std::optional<std::string_view> borrowed;

    [[nodiscard]] FLEXSER_AINLINE bool allows(std::string_view value, bool in_temp_arena = false) const noexcept {
        if (!borrowed) return true; // Retained `const Document&` owns both `input` and `arena`!
        if (in_temp_arena) return false;
        if (value.empty()) return true;
        const auto base = reinterpret_cast<uintptr_t>(borrowed->data());
        const auto pos = reinterpret_cast<uintptr_t>(value.data());
        return pos >= base && pos - base <= borrowed->size()
            && value.size() <= borrowed->size() - (pos - base);
    }
};

template <typename F>
constexpr decltype(auto) unwrap_rename(F&& field) noexcept {
    using Clean = std::remove_cvref_t<F>;
    if constexpr (reflect::is_rename_v<Clean>) {
        return (field.get());
    } else {
        return (std::forward<F>(field));
    }
}

template <typename F>
constexpr decltype(auto) unwrap_all(F&& field) noexcept {
    using Clean = std::remove_cvref_t<F>;
    if constexpr (reflect::is_rename_v<Clean> || reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        return unwrap_all(field.get());
    } else {
        return (std::forward<F>(field));
    }
}

template <typename T>
[[nodiscard]] FLEXSER_AINLINE bool decode_strict_number(std::string_view value, size_t offset, T& out, Error& err) {
    if (num::detail::read_strict_number(value, out)) return true;
    err = Error{ErrorCode::TypeMismatch, offset, "numeric scalar does not match target type or range"};
    return false;
}

template <typename T>
[[nodiscard]] FLEXSER_AINLINE bool decode_scalar_leaf(
    NodeKind kind, std::string_view sv, bool temp_buf, size_t err_offset,
    bool strict_types, T& raw_out, const ViewLifetime& lifetime, Error& err) {
    auto& out = unwrap_all(raw_out);
    using Clean = std::remove_cvref_t<decltype(out)>;

    if constexpr (reflect::is_optional_v<Clean>) {
        if (kind == NodeKind::Null) { out.reset(); return true; }
        typename Clean::value_type inner{};
        if (!decode_scalar_leaf(kind, sv, temp_buf, err_offset, strict_types, inner, lifetime, err)) return false;
        out = std::move(inner);
        return true;
    } else if constexpr (std::same_as<Clean, UndefinedVal>) {
        if (kind != NodeKind::Undefined && kind != NodeKind::Null) {
            err = Error{ErrorCode::TypeMismatch, err_offset, "expected undefined"};
            return false;
        }
        out = UndefinedVal{};
        return true;
    } else if constexpr (std::same_as<Clean, Decimal>) {
        out.digits.assign(sv.data(), sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, Symbol>) {
        out.name.assign(sv.data(), sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, Keyword>) {
        out.name.assign(sv.data(), sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, std::vector<std::byte>> || std::same_as<Clean, std::vector<uint8_t>>) {
        using Elem = typename Clean::value_type;
        const auto* p = reinterpret_cast<const Elem*>(sv.data());
        out.assign(p, p + sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, std::span<const std::byte>> || std::same_as<Clean, std::span<const uint8_t>>) {
        if (!lifetime.allows(sv, temp_buf)) {
            err = Error{ErrorCode::UnbufferedEscapeInView, err_offset, "byte span requires a retained Document"};
            return false;
        }
        using Elem = typename Clean::element_type;
        out = Clean(reinterpret_cast<Elem*>(sv.data()), sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, std::string_view>) {
        if (strict_types && kind != NodeKind::String && kind != NodeKind::Text && kind != NodeKind::CData) {
            err = Error{ErrorCode::TypeMismatch, err_offset, "expected string scalar"};
            return false;
        }
        if (!lifetime.allows(sv, temp_buf)) {
            err = Error{ErrorCode::UnbufferedEscapeInView, err_offset, "string_view requires a retained Document"};
            return false;
        }
        out = sv.empty() ? std::string_view{} : sv;
        return true;
    } else if constexpr (std::same_as<Clean, std::string>) {
        if (strict_types && kind != NodeKind::String && kind != NodeKind::Text && kind != NodeKind::CData) {
            err = Error{ErrorCode::TypeMismatch, err_offset, "expected string scalar"};
            return false;
        }
        out.assign(sv.data(), sv.size());
        return true;
    } else if constexpr (std::same_as<Clean, bool>) {
        if (strict_types) {
            if (kind != NodeKind::Bool) {
                err = Error{ErrorCode::TypeMismatch, err_offset, "expected boolean scalar"};
                return false;
            }
            out = (sv == "true");
            return true;
        }
        const auto parsed = num::parse_bool(sv);
        if (!parsed) {
            err = Error{ErrorCode::TypeMismatch, err_offset, "failed to parse boolean field"};
            return false;
        }
        out = *parsed;
        return true;
    } else if constexpr (std::is_arithmetic_v<Clean>) {
        if (strict_types) {
            if (kind != NodeKind::Int && !(std::is_floating_point_v<Clean> && kind == NodeKind::Float)) {
                err = Error{ErrorCode::TypeMismatch, err_offset, "numeric kind mismatch"};
                return false;
            }
            return decode_strict_number(sv, err_offset, out, err);
        }
        const auto parsed = num::parse_scalar<Clean>(sv);
        if (!parsed) {
            err = Error{ErrorCode::TypeMismatch, err_offset, "failed to parse scalar field value"};
            return false;
        }
        out = *parsed;
        return true;
    } else {
        err = Error{ErrorCode::TypeMismatch, err_offset, "unsupported scalar target"};
        return false;
    }
}

template <typename FieldT>
[[nodiscard]] FLEXSER_AINLINE bool accept_attr_kv(
    std::string_view attr_val, bool temp_buf, size_t err_offset,
    FieldT& raw_field, const ViewLifetime& lifetime, Error& err) {
    auto& field = unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean>) {
        return decode_scalar_leaf(NodeKind::String, attr_val, temp_buf, err_offset, false, field.get(), lifetime, err);
    } else if constexpr (!reflect::is_text_v<Clean> && !reflect::ReflectableAggregate<Clean> &&
                         !reflect::is_vector_v<Clean> && !reflect::is_string_map_v<Clean>) {
        return decode_scalar_leaf(NodeKind::String, attr_val, temp_buf, err_offset, false, field, lifetime, err);
    } else {
        return true;
    }
}

template <typename Cursor, typename T>
[[nodiscard]] bool decode_cursor(Cursor& cur, T& raw_out, const ViewLifetime& lifetime, Error& err);

template <typename Cursor, typename FieldT>
[[nodiscard]] bool decode_member_field(
    Cursor& child_cur, std::string_view field_wire_name,
    FieldT& raw_field, const ViewLifetime& lifetime, Error& err) {
    auto& field = unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        return decode_cursor(child_cur, field.get(), lifetime, err);
    } else if constexpr (reflect::is_vector_v<Clean> && Cursor::kPluralizeTags) {
        using ElemT = typename Clean::value_type;
        return child_cur.read_plural_or_single(field_wire_name, err, [&](auto& item_cur) -> bool {
            ElemT elem{};
            if (!decode_cursor(item_cur, elem, lifetime, err)) return false;
            field.push_back(std::move(elem));
            return true;
        });
    } else if constexpr (reflect::is_vector_v<Clean>) {
        return decode_cursor(child_cur, field, lifetime, err);
    } else {
        return decode_cursor(child_cur, field, lifetime, err);
    }
}

template <typename Cursor, typename T>
[[nodiscard]] bool decode_cursor(Cursor& cur, T& raw_out, const ViewLifetime& lifetime, Error& err) {
    auto& out = unwrap_rename(raw_out);
    using Clean = std::remove_cvref_t<decltype(out)>;

    if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        return decode_cursor(cur, out.get(), lifetime, err);
    } else if (cur.is_null()) {
        if constexpr (reflect::is_optional_v<Clean>) {
            cur.consume_null();
            out.reset();
            return true;
        } else {
            err = Error{cur.strict_types() ? ErrorCode::TypeMismatch : ErrorCode::MissingField,
                        cur.offset(), "unexpected null or missing node"};
            return false;
        }
    } else if constexpr (reflect::is_optional_v<Clean>) {
        typename Clean::value_type inner{};
        if (!decode_cursor(cur, inner, lifetime, err)) return false;
        out = std::move(inner);
        return true;
    } else if constexpr (reflect::is_tagged_v<Clean>) {
        if constexpr (requires { cur.raw_node(); }) {
            Node n = cur.raw_node();
            if (!n.is_tagged()) {
                err = Error{ErrorCode::TypeMismatch, cur.offset(), "expected tagged node"};
                return false;
            }
            out.tag = std::string(n.tag());
            Node inner = n.tagged_value();
            if (inner) {
                Cursor sub(inner);
                return decode_cursor(sub, out.value, lifetime, err);
            }
            return true;
        }
        return false;
    } else if constexpr (reflect::is_record_v<Clean>) {
        if constexpr (requires { cur.raw_node(); }) {
            Node n = cur.raw_node();
            if (!n.is_record()) {
                err = Error{ErrorCode::TypeMismatch, cur.offset(), "expected record node"};
                return false;
            }
            out.name = std::string(n.name());
            out.args.clear();
            out.props.clear();
            out.children.clear();
            out.has_block = n.has_block();
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                const auto nm = c.name();
                if (nm == flexser::detail::kRecordBlockKey) {
                    for (Node bc = c.first_child(); bc; bc = bc.next_sibling()) {
                        Clean child_rec{};
                        Cursor bcur(bc);
                        if (!decode_cursor(bcur, child_rec, lifetime, err)) return false;
                        out.children.push_back(std::move(child_rec));
                    }
                } else if (nm.empty()) {
                    typename Clean::arg_type aval{};
                    Cursor acur(c);
                    if (!decode_cursor(acur, aval, lifetime, err)) return false;
                    out.args.push_back(std::move(aval));
                } else {
                    typename Clean::prop_type pval{};
                    Cursor pcur(c);
                    if (!decode_cursor(pcur, pval, lifetime, err)) return false;
                    out.props.emplace_back(std::string(nm), std::move(pval));
                }
            }
            return true;
        }
        return false;
    } else if constexpr (reflect::is_tuple_like_v<Clean>) {
        if (!cur.check_sequence(err)) return false;
        constexpr size_t N = std::tuple_size_v<Clean>;
        size_t idx = 0;
        const bool ok = cur.for_each_element(err, [&](auto& elem_cur) -> bool {
            if (idx >= N) {
                err = Error{ErrorCode::TypeMismatch, cur.offset(), "tuple arity exceeded"};
                return false;
            }
            bool step_ok = false;
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                (void)((idx == Is ? (step_ok = decode_cursor(elem_cur, std::get<Is>(out), lifetime, err), true) : false) || ...);
            }(std::make_index_sequence<N>{});
            ++idx;
            return step_ok;
        });
        if (!ok) return false;
        if (idx != N) {
            err = Error{ErrorCode::TypeMismatch, cur.offset(), "tuple arity mismatch"};
            return false;
        }
        return true;
    } else if constexpr (reflect::SetContainerLike<Clean>) {
        using ElemT = typename Clean::value_type;
        if (!cur.check_sequence(err)) return false;
        out.clear();
        return cur.for_each_element(err, [&](auto& elem_cur) -> bool {
            ElemT elem{};
            if (!decode_cursor(elem_cur, elem, lifetime, err)) return false;
            out.insert(std::move(elem));
            return true;
        });
    } else if constexpr (reflect::StringMultiMapLike<Clean>) {
        using MappedT = typename Clean::mapped_type;
        using KeyT = typename Clean::key_type;
        if (!cur.check_mapping(err)) return false;
        out.clear();
        return cur.for_each_member(
            err,
            [&](std::string_view k, bool k_temp, size_t koff, auto& val_cur) -> bool {
                if constexpr (std::same_as<KeyT, std::string_view>) {
                    if (!lifetime.allows(k, k_temp)) {
                        err = Error{ErrorCode::UnbufferedEscapeInView, koff, "key view requires a retained Document"};
                        return false;
                    }
                }
                MappedT mv{};
                if (!decode_cursor(val_cur, mv, lifetime, err)) return false;
                out.emplace(KeyT(k.empty() ? std::string_view{} : k), std::move(mv));
                return true;
            },
            [](std::string_view, bool, size_t) noexcept { return true; });
    } else if constexpr (reflect::is_std_array_v<Clean>) {
        if (!cur.check_sequence(err)) return false;
        size_t idx = 0;
        constexpr size_t N = std::tuple_size_v<Clean>;
        const bool ok = cur.for_each_element(err, [&](auto& elem_cur) -> bool {
            if (idx >= N) {
                err = Error{ErrorCode::TypeMismatch, cur.offset(), "fixed std::array length exceeded"};
                return false;
            }
            return decode_cursor(elem_cur, out[idx++], lifetime, err);
        });
        if (!ok) return false;
        if (idx != N) {
            err = Error{ErrorCode::TypeMismatch, cur.offset(), "fixed std::array length mismatch"};
            return false;
        }
        return true;
    } else if constexpr (reflect::SequenceContainerLike<Clean>) {
        using ElemT = typename Clean::value_type;
        if (!cur.check_sequence(err)) return false;
        out.clear();
        return cur.for_each_element(err, [&](auto& elem_cur) -> bool {
            ElemT elem{};
            if (!decode_cursor(elem_cur, elem, lifetime, err)) return false;
            out.push_back(std::move(elem));
            return true;
        });
    } else if constexpr (reflect::StringMapLike<Clean>) {
        using MappedT = typename Clean::mapped_type;
        using KeyT = typename Clean::key_type;
        if (!cur.check_mapping(err)) return false;
        const size_t map_off = cur.offset();
        out.clear();

        auto insert_kv = [&](std::string_view k, bool k_temp, size_t koff, MappedT&& val) -> bool {
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!lifetime.allows(k, k_temp)) {
                    err = Error{ErrorCode::UnbufferedEscapeInView, koff, "key view requires a retained Document"};
                    return false;
                }
            }
            out[KeyT(k.empty() ? std::string_view{} : k)] = std::move(val);
            return true;
        };

        if constexpr (Cursor::kHasAttributes) {
            const bool attr_ok = cur.for_each_attribute(err, [&](std::string_view k, std::string_view v, bool temp, size_t off) -> bool {
                if constexpr (reflect::ReflectableAggregate<MappedT> || reflect::is_vector_v<MappedT> || reflect::is_string_map_v<MappedT>) {
                    err = Error{ErrorCode::TypeMismatch, off, "cannot decode attribute into composite map value"};
                    return false;
                } else {
                    MappedT mv{};
                    return decode_scalar_leaf(NodeKind::String, v, temp, off, false, mv, lifetime, err) &&
                           insert_kv(k, temp, off, std::move(mv));
                }
            });
            if (!attr_ok) return false;
        }

        return cur.for_each_member(
            err,
            [&](std::string_view k, bool k_temp, size_t koff, auto& val_cur) -> bool {
                MappedT mv{};
                return decode_cursor(val_cur, mv, lifetime, err) &&
                       insert_kv(k, k_temp, koff ? koff : map_off, std::move(mv));
            },
            [](std::string_view, bool, size_t) noexcept { return true; });
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        if (!cur.check_mapping(err)) return false;
        using KeyMap = reflect::CompileTimeKeyMap<Clean>;
        const size_t obj_off = cur.offset();

        reflect::for_each_field(out, [](std::string_view, auto& f, auto) {
            auto& uf = unwrap_rename(f);
            if constexpr (reflect::is_vector_v<std::remove_cvref_t<decltype(uf)>>) uf.clear();
        });

        if constexpr (Cursor::kHasAttributes) {
            const bool attr_ok = cur.for_each_attribute(err, [&](std::string_view k, std::string_view v, bool temp, size_t off) -> bool {
                const int fidx = KeyMap::lookup(k, false);
                if (fidx < 0) return true;
                return reflect::dispatch_field(out, fidx, [&](auto& fref, auto) {
                    return accept_attr_kv(v, temp, off, fref, lifetime, err);
                });
            });
            if (!attr_ok) return false;
        }

        std::string_view first_text{};
        bool first_text_temp = false;
        bool saw_text = false;
        size_t text_off = obj_off;

        const bool members_ok = cur.for_each_member(
            err,
            [&](std::string_view k, bool /*k_temp*/, size_t /*koff*/, auto& val_cur) -> bool {
                const int fidx = KeyMap::lookup(k, cur.allow_singular_tags());
                if (fidx < 0) return val_cur.skip(err);
                return reflect::dispatch_field(out, fidx, [&](auto& fref, auto ic) {
                    return decode_member_field(val_cur, KeyMap::kNames[ic.value], fref, lifetime, err);
                });
            },
            [&](std::string_view txt, bool txt_temp, size_t off) noexcept {
                if (!saw_text) {
                    saw_text = true;
                    first_text = txt;
                    first_text_temp = txt_temp;
                    text_off = off;
                }
                return true;
            });
        if (!members_ok) return false;

        if (saw_text) {
            bool ok_txt = true;
            reflect::for_each_field(out, [&](std::string_view, auto& f, auto) {
                if (!ok_txt) return;
                auto& uf = unwrap_rename(f);
                using UClean = std::remove_cvref_t<decltype(uf)>;
                if constexpr (reflect::is_text_v<UClean>) {
                    ok_txt = decode_scalar_leaf(NodeKind::Text, first_text, first_text_temp,
                                                text_off, false, uf.get(), lifetime, err);
                }
            });
            if (!ok_txt) return false;
        }
        return true;
    } else {
        NodeKind kind = NodeKind::Null;
        std::string_view sv{};
        bool temp_buf = false;
        size_t off = cur.offset();
        if (!cur.read_scalar(kind, sv, temp_buf, off, err)) return false;
        return decode_scalar_leaf(kind, sv, temp_buf, off, cur.strict_types(), out, lifetime, err);
    }
}

// ============================================================================
// `NodeValueCursor`: Zero-Overhead `ValueCursor` Adapter Over `flexser::Node`
// ============================================================================

class NodeValueCursor {
public:
    static constexpr bool kHasAttributes = true;
    static constexpr bool kPluralizeTags = true;

    explicit NodeValueCursor(Node n) noexcept : node_(n.is_ref() ? n.deref() : n) {}
    [[nodiscard]] Node raw_node() const noexcept { return node_; }

    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept { return node_.byte_offset(); }
    [[nodiscard]] FLEXSER_AINLINE bool is_null() const noexcept { return !node_ || node_.is_null(); }
    FLEXSER_AINLINE void consume_null() noexcept {}
    [[nodiscard]] FLEXSER_AINLINE bool strict_types() const noexcept { return node_ && node_.format() == Format::Json; }
    [[nodiscard]] FLEXSER_AINLINE bool allow_singular_tags() const noexcept { return node_.kind() == NodeKind::Element; }
    [[nodiscard]] FLEXSER_AINLINE bool skip(Error&) noexcept { return true; }

    [[nodiscard]] FLEXSER_AINLINE bool check_sequence(Error& err) const noexcept {
        if (node_.is_array() || node_.is_tuple() || node_.is_set() || node_.is_element()) return true;
        err = Error{ErrorCode::TypeMismatch, offset(), "expected sequence"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool check_mapping(Error& err) const noexcept {
        if (node_.is_object() || node_.is_record() || node_.is_element()) return true;
        err = Error{ErrorCode::TypeMismatch, offset(), "expected mapping"};
        return false;
    }

    template <typename Fn>
    [[nodiscard]] bool for_each_element(Error&, Fn&& fn) {
        const bool is_elem = (node_.kind() == NodeKind::Element);
        for (Node c = node_.first_child(); c; c = c.next_sibling()) {
            if (is_elem && c.kind() != NodeKind::Element) continue;
            NodeValueCursor sub(c);
            if (!fn(sub)) return false;
        }
        return true;
    }

    template <typename Fn>
    [[nodiscard]] bool for_each_attribute(Error&, Fn&& fn) {
        if (!node_.has_attrs()) return true;
        const size_t off = offset();
        const bool temp = node_.attrs_in_arena();
        for (Attribute a : node_.attributes()) {
            if (!fn(a.name(), a.value(), temp, off)) return false;
        }
        return true;
    }

    template <typename MemberFn, typename TextFn>
    [[nodiscard]] bool for_each_member(Error&, MemberFn&& on_member, TextFn&& on_text) {
        const bool is_elem = (node_.kind() == NodeKind::Element);
        const size_t off = offset();
        for (Node c = node_.first_child(); c; c = c.next_sibling()) {
            const NodeKind ck = c.kind();
            if (ck == NodeKind::Text || ck == NodeKind::CData) {
                if (!on_text(c.text(), c.val_in_arena(), off)) return false;
                continue;
            }
            if (ck == NodeKind::Comment || ck == NodeKind::PI) continue;
            const std::string_view cname = c.name();
            if (is_elem && cname.empty()) continue;
            NodeValueCursor sub(c);
            if (!on_member(cname, c.key_in_arena(), c.byte_offset(), sub)) return false;
        }
        return true;
    }

    template <typename ItemFn>
    [[nodiscard]] bool read_plural_or_single(std::string_view wire_name, Error& err, ItemFn&& on_item) {
        if (!node_.is_element()) return for_each_element(err, on_item);
        const std::string_view cname = node_.name();
        const std::string_view sing = reflect::singularize_plural(wire_name);
        if (flexser::detail::fast_eq(cname, wire_name) && sing != wire_name) {
            Node fc = node_.first_child();
            while (fc && fc.kind() != NodeKind::Element) fc = fc.next_sibling();
            if (fc && flexser::detail::fast_eq(fc.name(), sing)) {
                for (Node it = node_.first_child(); it; it = it.next_sibling()) {
                    if (it.kind() != NodeKind::Element) continue;
                    NodeValueCursor sub(it);
                    if (!on_item(sub)) return false;
                }
                return true;
            }
            if (!fc && !node_.has_attrs() && node_.text().empty()) return true;
        }
        return on_item(*this);
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_scalar(
        NodeKind& kind, std::string_view& sv, bool& temp_buf, size_t& out_off, Error& err) {
        if (node_.is_object() || node_.is_array()) {
            err = Error{ErrorCode::TypeMismatch, offset(), "expected scalar, got container"};
            return false;
        }
        kind = node_.kind();
        sv = node_.text();
        temp_buf = node_.val_in_arena();
        out_off = offset();
        return true;
    }

private:
    Node node_;
};

template <typename T>
[[nodiscard]] Result<void> decode_node(Node node, T& out, const ViewLifetime& lifetime) {
    Error err{};
    NodeValueCursor cur(node);
    if (!decode_cursor(cur, out, lifetime, err)) return err;
    return {};
}

} // namespace detail

template <typename T>
[[nodiscard]] Result<T> from_node(Node n) {
    T out{};
    auto r = detail::decode_node(n, out, {});
    if (!r) return r.error();
    return out;
}

template <typename T>
[[nodiscard]] Result<T> from_document(const Document& doc) {
    return ::flexser::serde::from_node<T>(doc.root());
}

template <typename T>
[[nodiscard]] Result<T> from_document(const Document&& doc) {
    T out{};
    detail::ViewLifetime lifetime{doc.owns_input() ? std::string_view{} : doc.raw_input()};
    auto r = detail::decode_node(doc.root(), out, lifetime);
    if (!r) return r.error();
    return out;
}

} // namespace flexser::serde
