// SPDX-License-Identifier: GPL-2.0-or-later
//
// marshal_restore_plan / unmarshal_restore_plan (folder_restore_plan.hpp
// states which Go lines each one is).

#include "core/folder_restore_plan.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace ws {
namespace {

// A map as encoding/json marshals it: the keys sorted byte-wise ascending
// (slices.SortFunc with strings.Compare) and each value a string.
json::Value string_map(const std::vector<std::pair<std::string, std::string>> *m) {
    std::vector<std::pair<std::string, std::string>> sorted = *m;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.reserve(sorted.size());
    for (auto &kv : sorted) {
        fields.emplace_back(std::move(kv.first), json::Value::string(std::move(kv.second)));
    }
    return json::Value::object(std::move(fields));
}

json::Value entries(const std::vector<RestorePlanEntry> &v) {
    std::vector<json::Value> items;
    items.reserve(v.size());
    for (const RestorePlanEntry &e : v) {
        items.push_back(json::Value::object({
            {"path", json::Value::string(e.path)},
            {"old_mode", json::Value::string(e.old_mode)},
            {"mode", json::Value::string(e.mode)},
            {"blob", json::Value::string(e.blob)},
            {"status", json::Value::string(e.status)},
        }));
    }
    return json::Value::array(std::move(items));
}

// Go's UnmarshalTypeError type word, by the value's kind (decode.go's value
// switch on the first byte): measured 2026-12-13, go1.27.1.
std::string type_word(const json::Value &v) {
    using K = json::Value::Kind;
    switch (v.kind()) {
    case K::Null:
        return "null";
    case K::Bool:
        return "bool";
    case K::Int:
        return "number";
    case K::String:
        return "string";
    case K::Array:
        return "array";
    case K::Object:
        return "object";
    }
    return "value";
}

std::string type_error(const std::string &field, const json::Value &v, std::string_view go_type) {
    return "json: cannot unmarshal " + type_word(v) + " into Go struct field " + field + " of type " +
           std::string(go_type);
}

// A Go string field: absent or null leaves it empty; a JSON string is the
// value; anything else fails the Unmarshal (a string has no null form).
bool read_string(const json::Value *v, std::string &into, const std::string &field, std::string &error) {
    if (v != nullptr && !v->is_null() && v->kind() != json::Value::Kind::String) {
        error = type_error(field, *v, "string");
        return false;
    }
    into = v != nullptr && v->kind() == json::Value::Kind::String ? v->str() : std::string();
    return true;
}

// A slice element's type error drops the struct's field prefix: measured
// 2026-12-13 (go1.27.1), {"gitlinks":[1]} is "json: cannot unmarshal number
// into restorePlan.gitlinks.0 of type string".
std::string element_type_error(const std::string &field, std::size_t index, const json::Value &v,
                               std::string_view go_type) {
    return "json: cannot unmarshal " + type_word(v) + " into " + field + "." + std::to_string(index) + " of type " +
           std::string(go_type);
}

bool read_strings(const json::Value *v, std::optional<std::vector<std::string>> &into, const std::string &field,
                  std::string &error) {
    if (v == nullptr || v->is_null()) {
        into.reset();
        return true;
    }
    if (!v->is_array()) {
        error = type_error(field, *v, "[]string");
        return false;
    }
    std::vector<std::string> out;
    for (std::size_t i = 0; i < v->array().size(); ++i) {
        const json::Value &item = v->array()[i];
        if (item.kind() != json::Value::Kind::String) {
            error = element_type_error(field, i, item, "string");
            return false;
        }
        out.push_back(item.str());
    }
    into = std::move(out);
    return true;
}

} // namespace

std::string marshal_restore_plan(const RestorePlan &p) {
    // restorePlan's declaration order. encoding/json emits a nil map or slice
    // as null (measured: a zero restorePlan); planRestore fills modes and the
    // four lists, so a plan it wrote carries {} or a list in each.
    const auto list = [](const std::optional<std::vector<std::string>> &v) {
        return v ? json::Value::strings(*v) : json::Value::null();
    };
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("mode", json::Value::string(p.mode));
    fields.emplace_back("head_before", json::Value::string(p.head_before));
    fields.emplace_back("base", json::Value::string(p.base));
    fields.emplace_back("shadow", json::Value::string(p.shadow));
    fields.emplace_back("shadow_taken", json::Value::string(p.shadow_taken));
    fields.emplace_back("modes", p.modes ? string_map(&*p.modes) : json::Value::null());
    fields.emplace_back("I", json::Value::string(p.I));
    fields.emplace_back("I_tree", json::Value::string(p.i_tree));
    fields.emplace_back("W", json::Value::string(p.W));
    fields.emplace_back("W_tree", json::Value::string(p.w_tree));
    fields.emplace_back("M_tree", json::Value::string(p.m_tree));
    fields.emplace_back("head_conflicts", list(p.head_conflicts));
    fields.emplace_back("conflicts", list(p.conflicts));
    fields.emplace_back("head", json::Value::string(p.head));
    fields.emplace_back("T_tree", json::Value::string(p.t_tree));
    fields.emplace_back("index_tree", json::Value::string(p.index_tree));
    fields.emplace_back("entries", p.entries ? entries(*p.entries) : json::Value::null());
    fields.emplace_back("gitlinks", list(p.gitlinks));
    return json::Value::object(std::move(fields)).dump();
}

std::expected<RestorePlan, std::string> unmarshal_restore_plan(std::string_view bytes) {
    auto value = json::parse(bytes);
    if (!value) {
        return std::unexpected(value.error());
    }
    if (!value->is_object()) {
        return std::unexpected("json: cannot unmarshal " + type_word(*value) +
                               " into Go value of type engine.restorePlan");
    }
    const json::Value &o = *value;
    RestorePlan plan;
    std::string error;
    if (!read_string(o.field("mode"), plan.mode, "restorePlan.mode", error) ||
        !read_string(o.field("head_before"), plan.head_before, "restorePlan.head_before", error) ||
        !read_string(o.field("base"), plan.base, "restorePlan.base", error) ||
        !read_string(o.field("shadow"), plan.shadow, "restorePlan.shadow", error) ||
        !read_string(o.field("shadow_taken"), plan.shadow_taken, "restorePlan.shadow_taken", error) ||
        !read_string(o.field("I"), plan.I, "restorePlan.I", error) ||
        !read_string(o.field("I_tree"), plan.i_tree, "restorePlan.I_tree", error) ||
        !read_string(o.field("W"), plan.W, "restorePlan.W", error) ||
        !read_string(o.field("W_tree"), plan.w_tree, "restorePlan.W_tree", error) ||
        !read_string(o.field("M_tree"), plan.m_tree, "restorePlan.M_tree", error) ||
        !read_string(o.field("head"), plan.head, "restorePlan.head", error) ||
        !read_string(o.field("T_tree"), plan.t_tree, "restorePlan.T_tree", error) ||
        !read_string(o.field("index_tree"), plan.index_tree, "restorePlan.index_tree", error) ||
        !read_strings(o.field("head_conflicts"), plan.head_conflicts, "restorePlan.head_conflicts", error) ||
        !read_strings(o.field("conflicts"), plan.conflicts, "restorePlan.conflicts", error) ||
        !read_strings(o.field("gitlinks"), plan.gitlinks, "restorePlan.gitlinks", error)) {
        return std::unexpected(error);
    }
    if (const json::Value *v = o.field("entries"); v != nullptr && !v->is_null()) {
        if (!v->is_array()) {
            return std::unexpected(type_error("restorePlan.entries", *v, "[]engine.rechainEntry"));
        }
        std::vector<RestorePlanEntry> out;
        for (std::size_t i = 0; i < v->array().size(); ++i) {
            const json::Value &item = v->array()[i];
            const std::string at = "restorePlan.entries." + std::to_string(i);
            if (!item.is_object()) {
                return std::unexpected(element_type_error("restorePlan.entries", i, item, "engine.rechainEntry"));
            }
            RestorePlanEntry e;
            // A field of an element also loses the struct's prefix (measured:
            // {"entries":[{"path":true}]} names restorePlan.entries.0.path).
            if (!read_string(item.field("path"), e.path, at + ".path", error) ||
                !read_string(item.field("old_mode"), e.old_mode, at + ".old_mode", error) ||
                !read_string(item.field("mode"), e.mode, at + ".mode", error) ||
                !read_string(item.field("blob"), e.blob, at + ".blob", error) ||
                !read_string(item.field("status"), e.status, at + ".status", error)) {
                return std::unexpected(error);
            }
            out.push_back(std::move(e));
        }
        plan.entries = std::move(out);
    } else {
        plan.entries.reset();
    }
    if (const json::Value *v = o.field("modes"); v != nullptr && !v->is_null()) {
        if (!v->is_object()) {
            return std::unexpected(type_error("restorePlan.modes", *v, "map[string]string"));
        }
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto &kv : v->object()) {
            if (kv.second.kind() != json::Value::Kind::String) {
                // Go decodes a map key by key; an element's type error stops
                // it there, so the field holds the elements before the bad one.
                plan.modes = std::move(out);
                return std::unexpected(type_error("restorePlan.modes", kv.second, "string"));
            }
            out.emplace_back(kv.first, kv.second.str());
        }
        // Go holds a map's iterations sorted; a document's key order is not kept.
        std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        plan.modes = std::move(out);
    } else {
        plan.modes.reset();
    }
    return plan;
}

} // namespace ws
