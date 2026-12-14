// SPDX-License-Identifier: GPL-2.0-or-later
//
// plan.json: the restore's plan a rerun reads back (internal/engine/
// folder_restore_go.go restorePlan, written by planRestore into
// <plan>.tmp/plan.json with os.WriteFile 0600 and then renamed whole into the
// plan directory; read back by runRestoreGoWith with json.Unmarshal).
//
// Measured reasons kept, not re-decided:
// - encoding/json's Marshal of the struct emits the fields in declaration
//   order, no spaces, a map's keys sorted, and a nil map or slice as null
//   (measured 2026-12-13, go1.27.1, probe on this host: a zero restorePlan
//   marshals "modes":null,"head_conflicts":null,...; planRestore fills
//   modes from the record and head_conflicts/conflicts/gitlinks/entries with
//   empty-or-more values). There is no trailing newline: os.WriteFile writes
//   exactly the Marshal bytes.
// - A rerun Unmarshals the file into the same struct: a field absent keeps
//   the zero value, null is the zero value, and a value of the wrong type
//   fails the whole read (runRestoreGoWith returns the error).

#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/json_go.hpp"

namespace ws {

/// rechainEntry (folder_rechain_go.go:23): one path of the plan's difference.
struct RestorePlanEntry {
    std::string path;
    std::string old_mode;
    std::string mode;
    std::string blob;
    std::string status;
    bool operator==(const RestorePlanEntry &) const = default;
};

/// restorePlan (folder_restore_go.go:39) in declaration order: the JSON's
/// field order is this order, which marshal_restore_plan relies on.
struct RestorePlan {
    std::string mode;
    std::string head_before;
    std::string base;
    std::string shadow;
    std::string shadow_taken;
    /// nil overlaps an empty map: both marshal as {}
    std::optional<std::vector<std::pair<std::string, std::string>>> modes;
    std::string I;
    std::string i_tree;
    std::string W;
    std::string w_tree;
    std::string m_tree;
    /// nil overlaps an empty slice: both marshal as []
    std::optional<std::vector<std::string>> head_conflicts;
    std::optional<std::vector<std::string>> conflicts;
    std::string head;
    std::string t_tree;
    std::string index_tree;
    std::optional<std::vector<RestorePlanEntry>> entries;
    std::optional<std::vector<std::string>> gitlinks;
};

/// encoding/json's Marshal of PLAN: the plan.json bytes, no newline.
std::string marshal_restore_plan(const RestorePlan &plan);

/// encoding/json's Unmarshal of BYTES into a zero restorePlan, as
/// runRestoreGoWith reads the plan (json.Unmarshal(b, &p) with p zero). There
/// is no field-merging argument: a field the document omits stays the zero
/// value, and a map's keys come back sorted, as encoding/json holds a map.
/// A null is nil; a wrong type is an error carrying Go's UnmarshalTypeError
/// text where the checker knows the type, and the parser's text for a
/// document that is not JSON.
std::expected<RestorePlan, std::string> unmarshal_restore_plan(std::string_view bytes);

} // namespace ws
