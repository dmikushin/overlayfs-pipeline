// SPDX-License-Identifier: GPL-2.0-or-later
//
// Project-file decode (ruling R14). libyaml parses the document; the schema
// on top is yaml.v3's KnownFields decode of projectFile / folderSpec
// (internal/engine/project.go parseProjectFile). Scanner errors use yaml.v3's
// "yaml: line N: ..." form, which is libyaml's problem text with the same
// line adjustment yaml.v3's parser.fail applies. Type and duplicate-key
// errors are yaml.v3's sentences, with " in type <Go type>" already removed
// the way unknownFieldNotType does, so the text is what parseProjectFile
// returns after that rewrite.

#include "core/project.hpp"

#include <yaml.h>

#include "core/project_claim.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <vector>

namespace ws {
namespace {

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text) { return Fail{errno_value, std::move(text)}; }

std::string go_quote(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            constexpr char hex[] = "0123456789abcdef";
            out += "\\x";
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xf]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string value_suffix(std::string_view tag, std::string_view value) {
    if (tag == "!!seq" || tag == "!!map") {
        return {};
    }
    if (value.size() > 10) {
        return " `" + std::string(value.substr(0, 7)) + "...`";
    }
    return " `" + std::string(value) + "`";
}

std::string type_error(int line, std::string_view tag, std::string_view value, std::string_view into) {
    return "line " + std::to_string(line) + ": cannot unmarshal " + std::string(tag) + value_suffix(tag, value) +
           " into " + std::string(into);
}

// unmarshal_errors joins the decoder's errors the way join_problems joins a
// schema refusal (project.go decodeError): at most kMaxProblems lines, each as
// yaml.v3 wrote it, then "and N more", the whole text (header and each line's
// two-space indent included) measured as JSON against kProblemsBudget --
// which is the whole project.go message's budget, so the header is measured
// the same way Go measures it. A line that would take the text past the
// budget ends the list, and a first line over the budget on its own is listed
// cut. Every unknown or repeated key is an error, so the client's file must
// not set the size of the refusal.
std::string unmarshal_errors(const std::vector<std::string> &errors) {
    constexpr std::string_view kHeader = "yaml: unmarshal errors:";
    constexpr std::string_view kSep = "\n  ";
    constexpr std::string_view kCut = "...(cut)";
    // Go's decodeError measures its own text; the "project file: " prefix is
    // added by the caller and is not counted.
    std::string text = "project file: ";
    text += kHeader;
    std::size_t size = json_size(kHeader);
    std::size_t listed = 0;
    for (; listed < errors.size() && listed < kMaxProblems; ++listed) {
        const std::size_t cost = json_size(kSep) + json_size(errors[listed]);
        if (size + cost > kProblemsBudget) {
            break;
        }
        text += kSep;
        text += errors[listed];
        size += cost;
    }
    if (listed == 0 && !errors.empty()) {
        // The first line alone is over the budget: it is listed cut to it.
        text += kSep;
        text += cut_json(errors[0], kProblemsBudget - size - json_size(kSep) - kCut.size());
        text += kCut;
        listed = 1;
    }
    if (errors.size() > listed) {
        text += kSep;
        text += "and " + std::to_string(errors.size() - listed) + " more";
    }
    return text;
}

enum class Kind { Null, Bool, Int, Float, Str };

struct Scalar {
    std::string value;
    int line = 1;
    yaml_scalar_style_t style = YAML_PLAIN_SCALAR_STYLE;
    Kind kind = Kind::Str;
    int64_t i = 0;
    double f = 0;
    bool null = false;
};

int line_of(const yaml_node_t *node) { return static_cast<int>(node->start_mark.line) + 1; }

bool parse_i64_base(std::string_view text, int base, int64_t &out) {
    if (text.empty()) {
        return false;
    }
    std::size_t i = 0;
    int sign = 1;
    if (text[0] == '+' || text[0] == '-') {
        sign = text[0] == '-' ? -1 : 1;
        i = 1;
    }
    if (i >= text.size()) {
        return false;
    }
    int64_t value = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        int digit = -1;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'z') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'Z') {
            digit = c - 'A' + 10;
        }
        if (digit < 0 || digit >= base) {
            return false;
        }
        value = value * base + digit;
    }
    out = sign * value;
    return true;
}

Scalar resolve_plain(std::string value, int line) {
    Scalar out;
    out.value = value;
    out.line = line;
    out.style = YAML_PLAIN_SCALAR_STYLE;
    static const std::map<std::string, Kind> words = {
        {"true", Kind::Bool}, {"True", Kind::Bool}, {"TRUE", Kind::Bool},
        {"false", Kind::Bool}, {"False", Kind::Bool}, {"FALSE", Kind::Bool},
        {"", Kind::Null}, {"~", Kind::Null}, {"null", Kind::Null}, {"Null", Kind::Null}, {"NULL", Kind::Null},
        {".nan", Kind::Float}, {".NaN", Kind::Float}, {".NAN", Kind::Float},
        {".inf", Kind::Float}, {".Inf", Kind::Float}, {".INF", Kind::Float},
        {"+.inf", Kind::Float}, {"+.Inf", Kind::Float}, {"+.INF", Kind::Float},
        {"-.inf", Kind::Float}, {"-.Inf", Kind::Float}, {"-.INF", Kind::Float},
    };
    if (auto it = words.find(value); it != words.end()) {
        out.kind = it->second;
        out.null = it->second == Kind::Null;
        if (value.find("nan") != std::string::npos || value.find("NaN") != std::string::npos ||
            value.find("NAN") != std::string::npos) {
            out.f = std::numeric_limits<double>::quiet_NaN();
        } else if (value.find("inf") != std::string::npos || value.find("Inf") != std::string::npos ||
                   value.find("INF") != std::string::npos) {
            out.f = value.starts_with('-') ? -std::numeric_limits<double>::infinity()
                                           : std::numeric_limits<double>::infinity();
        }
        return out;
    }
    std::string plain;
    plain.reserve(value.size());
    for (char c : value) {
        if (c != '_') {
            plain.push_back(c);
        }
    }
    auto as_float = [&] {
        char *end = nullptr;
        const double f = std::strtod(plain.c_str(), &end);
        if (end != plain.c_str() && *end == '\0') {
            out.kind = Kind::Float;
            out.f = f;
            return true;
        }
        return false;
    };
    if (!plain.empty() && (plain[0] == '.' || (plain.size() > 1 && (plain[0] == '+' || plain[0] == '-') && plain[1] == '.'))) {
        if (as_float()) {
            return out;
        }
    }
    int64_t iv = 0;
    const auto take_int = [&](std::string_view body, int base, int sign) {
        if (!parse_i64_base(body, base, iv)) {
            return false;
        }
        out.kind = Kind::Int;
        out.i = sign * iv;
        return true;
    };
    // strconv.ParseInt(plain, 0, 64): 0x hex, 0 octal (8/9 invalid, not decimal),
    // else decimal. 0b is yaml.v3's extra after that parse fails.
    if (plain.starts_with("0x") || plain.starts_with("0X") || plain.starts_with("-0x") || plain.starts_with("+0x") ||
        plain.starts_with("-0X") || plain.starts_with("+0X")) {
        const int sign = plain[0] == '-' ? -1 : 1;
        const auto body = plain.substr(plain.find('x') != std::string::npos ? plain.find('x') + 1 : plain.find('X') + 1);
        if (take_int(body, 16, sign)) {
            return out;
        }
    } else if (plain.starts_with("0b") || plain.starts_with("0B") || plain.starts_with("-0b") ||
               plain.starts_with("+0b") || plain.starts_with("-0B") || plain.starts_with("+0B")) {
        const int sign = plain[0] == '-' ? -1 : 1;
        const auto mark = plain.find('b') != std::string::npos ? plain.find('b') : plain.find('B');
        if (take_int(plain.substr(mark + 1), 2, sign)) {
            return out;
        }
    } else if (plain.starts_with("0o") || plain.starts_with("0O") || plain.starts_with("-0o") ||
               plain.starts_with("+0o") || plain.starts_with("-0O") || plain.starts_with("+0O")) {
        const int sign = plain[0] == '-' ? -1 : 1;
        const auto mark = plain.find('o') != std::string::npos ? plain.find('o') : plain.find('O');
        if (take_int(plain.substr(mark + 1), 8, sign)) {
            return out;
        }
    } else if (plain.size() > 1 && (plain[0] == '0' || ((plain[0] == '+' || plain[0] == '-') && plain.size() > 2 && plain[1] == '0')) &&
               plain.find_first_of("xXbBoO.") == std::string::npos) {
        const int sign = plain[0] == '-' ? -1 : 1;
        const auto body = (plain[0] == '+' || plain[0] == '-') ? plain.substr(1) : plain;
        if (body.find_first_not_of("01234567") == std::string::npos && take_int(body, 8, sign)) {
            return out;
        }
    } else if (plain.find_first_not_of("+-0123456789") == std::string::npos && take_int(plain, 10, 1)) {
        return out;
    }
    bool floatish = false;
    for (char c : plain) {
        if (c == '.' || c == 'e' || c == 'E') {
            floatish = true;
        }
    }
    if (floatish && as_float()) {
        return out;
    }
    out.kind = Kind::Str;
    return out;
}

Scalar scalar_of(const yaml_node_t *node) {
    const std::string value(reinterpret_cast<const char *>(node->data.scalar.value), node->data.scalar.length);
    const int line = line_of(node);
    if (node->data.scalar.style != YAML_PLAIN_SCALAR_STYLE) {
        Scalar out;
        out.value = value;
        out.line = line;
        out.style = node->data.scalar.style;
        out.kind = Kind::Str;
        return out;
    }
    Scalar out = resolve_plain(value, line);
    out.style = node->data.scalar.style;
    return out;
}

std::string tag_of(const yaml_node_t *node, const Scalar *scalar) {
    if (node->type == YAML_SEQUENCE_NODE) {
        return "!!seq";
    }
    if (node->type == YAML_MAPPING_NODE) {
        return "!!map";
    }
    if (scalar == nullptr) {
        return "!!str";
    }
    switch (scalar->kind) {
    case Kind::Null:
        return "!!null";
    case Kind::Bool:
        return "!!bool";
    case Kind::Int:
        return "!!int";
    case Kind::Float:
        return "!!float";
    case Kind::Str:
        return "!!str";
    }
    return "!!str";
}

const yaml_node_t *node_at(yaml_document_t *doc, int index) {
    if (index <= 0) {
        return nullptr;
    }
    return yaml_document_get_node(doc, index);
}

std::optional<int64_t> as_int(const Scalar &scalar) {
    if (scalar.kind == Kind::Int) {
        return scalar.i;
    }
    if (scalar.kind == Kind::Float && scalar.f <= static_cast<double>(INT64_MAX) &&
        scalar.f >= static_cast<double>(INT64_MIN)) {
        return static_cast<int64_t>(scalar.f);
    }
    return std::nullopt;
}

std::optional<double> as_float(const Scalar &scalar) {
    if (scalar.kind == Kind::Float) {
        return scalar.f;
    }
    if (scalar.kind == Kind::Int) {
        return static_cast<double>(scalar.i);
    }
    return std::nullopt;
}

std::string parser_error(const yaml_parser_t &parser) {
    int line = 0;
    if (parser.context_mark.line != 0) {
        line = static_cast<int>(parser.context_mark.line);
        if (parser.error == YAML_SCANNER_ERROR) {
            ++line;
        }
    } else if (parser.problem_mark.line != 0) {
        line = static_cast<int>(parser.problem_mark.line);
        if (parser.error == YAML_SCANNER_ERROR) {
            ++line;
        }
    }
    const char *problem = parser.problem != nullptr ? parser.problem : "unknown problem parsing YAML content";
    if (line != 0) {
        return "project file: yaml: line " + std::to_string(line) + ": " + problem;
    }
    return std::string("project file: yaml: ") + problem;
}

} // namespace

std::expected<ProjectFile, IoError> decode_project_yaml(std::string_view data) {
    if (data.empty()) {
        return fail(EINVAL, "project file: EOF");
    }
    yaml_parser_t parser;
    if (yaml_parser_initialize(&parser) == 0) {
        return fail(ENOMEM, "project file: yaml: parser initialization failed");
    }
    yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char *>(data.data()), data.size());
    yaml_document_t document;
    const int loaded = yaml_parser_load(&parser, &document);
    if (loaded == 0) {
        const bool scanner = parser.error == YAML_SCANNER_ERROR;
        const std::string problem = parser.problem != nullptr ? parser.problem : "";
        const std::string err = parser_error(parser);
        yaml_parser_delete(&parser);
        if (scanner && problem.find("end") != std::string::npos && data.find(':') == std::string_view::npos) {
            return fail(EINVAL, "project file: EOF");
        }
        return fail(EINVAL, err);
    }
    yaml_node_t *root = yaml_document_get_root_node(&document);
    if (root == nullptr) {
        // A comment-only stream is EOF. An explicit "---" is a null document,
        // which yaml.v3 decodes as the zero struct.
        const bool only_ws = data.find_first_not_of(" \t\r\n") == std::string_view::npos ||
                             (data.find('#') != std::string_view::npos && data.find(':') == std::string_view::npos &&
                              data.find("---") == std::string_view::npos);
        yaml_document_delete(&document);
        yaml_parser_delete(&parser);
        if (only_ws || data.find("---") == std::string_view::npos) {
            return fail(EINVAL, "project file: EOF");
        }
        return ProjectFile{};
    }
    if (root->type == YAML_SCALAR_NODE && scalar_of(root).null) {
        yaml_document_delete(&document);
        yaml_parser_delete(&parser);
        return ProjectFile{};
    }
    if (root->type != YAML_MAPPING_NODE) {
        const Scalar *scalar = nullptr;
        Scalar held;
        if (root->type == YAML_SCALAR_NODE) {
            held = scalar_of(root);
            scalar = &held;
        }
        const std::string err = unmarshal_errors({type_error(line_of(root), tag_of(root, scalar),
                                                             scalar != nullptr ? scalar->value : std::string{},
                                                             "engine.projectFile")});
        yaml_document_delete(&document);
        yaml_parser_delete(&parser);
        return fail(EINVAL, err);
    }
    std::vector<std::string> errors;
    std::map<std::string, int> seen;
    ProjectFile file;
    const auto pairs = root->data.mapping.pairs;
    for (yaml_node_pair_t *pair = pairs.start; pair < pairs.top; ++pair) {
        const yaml_node_t *key_node = node_at(&document, pair->key);
        const yaml_node_t *value_node = node_at(&document, pair->value);
        if (key_node == nullptr || key_node->type != YAML_SCALAR_NODE) {
            errors.push_back("line " + std::to_string(key_node != nullptr ? line_of(key_node) : 1) +
                             ": cannot unmarshal !!map into string");
            continue;
        }
        const Scalar key = scalar_of(key_node);
        if (key.value == "<<") {
            continue;
        }
        if (auto it = seen.find(key.value); it != seen.end()) {
            errors.push_back("line " + std::to_string(key.line) + ": mapping key " + go_quote(key.value) +
                             " already defined at line " + std::to_string(it->second));
            continue;
        }
        seen.emplace(key.value, key.line);
        const auto reject_type = [&](std::string_view into) {
            Scalar held;
            const Scalar *scalar = nullptr;
            if (value_node != nullptr && value_node->type == YAML_SCALAR_NODE) {
                held = scalar_of(value_node);
                scalar = &held;
            }
            errors.push_back(type_error(value_node != nullptr ? line_of(value_node) : key.line,
                                        value_node != nullptr ? tag_of(value_node, scalar) : std::string("!!null"),
                                        scalar != nullptr ? scalar->value : std::string{}, into));
        };
        const auto need_scalar = [&](std::string_view into) -> const Scalar * {
            if (value_node == nullptr || value_node->type != YAML_SCALAR_NODE) {
                reject_type(into);
                return nullptr;
            }
            return nullptr;
        };
        (void)need_scalar;
        if (key.value == "version") {
            if (value_node == nullptr || value_node->type != YAML_SCALAR_NODE) {
                reject_type("int");
                continue;
            }
            const Scalar scalar = scalar_of(value_node);
            if (auto n = as_int(scalar)) {
                file.version = static_cast<int>(*n);
            } else {
                errors.push_back(type_error(scalar.line, tag_of(value_node, &scalar), scalar.value, "int"));
            }
        } else if (key.value == "project" || key.value == "path" || key.value == "restart") {
            if (value_node == nullptr || value_node->type != YAML_SCALAR_NODE) {
                reject_type("string");
                continue;
            }
            const Scalar scalar = scalar_of(value_node);
            const std::string text = scalar.null ? std::string{} : scalar.value;
            if (key.value == "project") {
                file.project = text;
            } else if (key.value == "path") {
                file.path = text;
            } else {
                file.restart = text;
            }
        } else if (key.value == "folder") {
            if (value_node == nullptr || (value_node->type == YAML_SCALAR_NODE && scalar_of(value_node).null)) {
                continue;
            }
            if (value_node->type != YAML_MAPPING_NODE) {
                reject_type("engine.folderSpec");
                continue;
            }
            file.has_folder = true;
            std::map<std::string, int> folder_seen;
            const auto inner = value_node->data.mapping.pairs;
            for (yaml_node_pair_t *item = inner.start; item < inner.top; ++item) {
                const yaml_node_t *ik = node_at(&document, item->key);
                const yaml_node_t *iv = node_at(&document, item->value);
                if (ik == nullptr || ik->type != YAML_SCALAR_NODE) {
                    errors.push_back(type_error(ik != nullptr ? line_of(ik) : line_of(value_node), "!!map", {}, "string"));
                    continue;
                }
                const Scalar ikey = scalar_of(ik);
                if (ikey.value == "<<") {
                    continue;
                }
                if (auto it = folder_seen.find(ikey.value); it != folder_seen.end()) {
                    errors.push_back("line " + std::to_string(ikey.line) + ": mapping key " + go_quote(ikey.value) +
                                     " already defined at line " + std::to_string(it->second));
                    continue;
                }
                folder_seen.emplace(ikey.value, ikey.line);
                const auto take_string = [&](std::string &dest) {
                    if (iv == nullptr || iv->type != YAML_SCALAR_NODE) {
                        Scalar held;
                        const Scalar *sc = nullptr;
                        if (iv != nullptr && iv->type == YAML_SCALAR_NODE) {
                            held = scalar_of(iv);
                            sc = &held;
                        }
                        errors.push_back(type_error(iv != nullptr ? line_of(iv) : ikey.line,
                                                    iv != nullptr ? tag_of(iv, sc) : std::string("!!null"),
                                                    sc != nullptr ? sc->value : std::string{}, "string"));
                        return;
                    }
                    const Scalar sc = scalar_of(iv);
                    dest = sc.null ? std::string{} : sc.value;
                };
                const auto take_list = [&](std::vector<std::string> &dest) {
                    if (iv != nullptr && iv->type == YAML_SCALAR_NODE && scalar_of(iv).null) {
                        return;
                    }
                    if (iv == nullptr || iv->type != YAML_SEQUENCE_NODE) {
                        Scalar held;
                        const Scalar *sc = nullptr;
                        if (iv != nullptr && iv->type == YAML_SCALAR_NODE) {
                            held = scalar_of(iv);
                            sc = &held;
                        }
                        errors.push_back(type_error(iv != nullptr ? line_of(iv) : ikey.line,
                                                    iv != nullptr ? tag_of(iv, sc) : std::string("!!null"),
                                                    sc != nullptr ? sc->value : std::string{}, "[]string"));
                        return;
                    }
                    const auto items = iv->data.sequence.items;
                    for (yaml_node_item_t *id = items.start; id < items.top; ++id) {
                        const yaml_node_t *elem = node_at(&document, *id);
                        if (elem == nullptr || elem->type != YAML_SCALAR_NODE) {
                            errors.push_back(type_error(elem != nullptr ? line_of(elem) : line_of(iv),
                                                        elem != nullptr ? tag_of(elem, nullptr) : std::string("!!null"), {},
                                                        "string"));
                            continue;
                        }
                        const Scalar sc = scalar_of(elem);
                        dest.push_back(sc.null ? std::string{} : sc.value);
                    }
                };
                const auto take_float = [&](std::optional<double> &dest) {
                    if (iv == nullptr || (iv->type == YAML_SCALAR_NODE && scalar_of(iv).null)) {
                        dest = std::nullopt;
                        return;
                    }
                    if (iv->type != YAML_SCALAR_NODE) {
                        errors.push_back(type_error(line_of(iv), tag_of(iv, nullptr), {}, "float64"));
                        return;
                    }
                    const Scalar sc = scalar_of(iv);
                    if (auto f = as_float(sc)) {
                        dest = *f;
                    } else {
                        errors.push_back(type_error(sc.line, tag_of(iv, &sc), sc.value, "float64"));
                    }
                };
                if (ikey.value == "max_upper_bytes") {
                    take_string(file.folder.max_upper_bytes);
                } else if (ikey.value == "trash_max_bytes") {
                    take_string(file.folder.trash_max_bytes);
                } else if (ikey.value == "build_dirs") {
                    take_list(file.folder.build_dirs);
                } else if (ikey.value == "ignored_work") {
                    take_list(file.folder.ignored_work);
                } else if (ikey.value == "idle_reap_hours") {
                    take_float(file.folder.idle_reap_hours);
                } else if (ikey.value == "lease_idle_seconds") {
                    take_float(file.folder.lease_idle_seconds);
                } else {
                    errors.push_back("line " + std::to_string(ikey.line) + ": field " + ikey.value + " not found");
                }
            }
        } else {
            errors.push_back("line " + std::to_string(key.line) + ": field " + key.value + " not found");
        }
    }
    yaml_document_delete(&document);
    yaml_parser_delete(&parser);
    if (!errors.empty()) {
        return fail(EINVAL, unmarshal_errors(errors));
    }
    return file;
}

} // namespace ws
