package main

import (
	"encoding/json"
	"testing"
)

// rechainReportJSON marshals a report and returns its raw members, as the caller sees them.
func rechainReportJSON(t *testing.T, report map[string]any) map[string]json.RawMessage {
	t.Helper()
	raw, err := json.Marshal(report)
	if err != nil {
		t.Fatalf("marshal the rechain report: %v", err)
	}
	fields := map[string]json.RawMessage{}
	if err := json.Unmarshal(raw, &fields); err != nil {
		t.Fatalf("unmarshal the rechain report: %v", err)
	}
	return fields
}

// reportLists are the report's lists (folder_rechain.py:634's keys, minus the byte count).
var reportLists = []string{"written", "deleted", "skipped_gitlinks", "deleted_build_outputs",
	"dropped_same_as_new_lower", "touched"}

// The report's lists are [] when the rechain wrote, deleted, skipped, cleaned and touched
// nothing, never null: the Go rechain replaced folder_rechain.py, whose report initialised all
// six as [] (folder_rechain.py:552, :613). A null where a list is promised is what made
// folder_acceptance's keep_no_build_dirs_loses_nothing compare a no-build_dirs project's
// deleted_build_outputs with [] and fail (measured on 2373735, rerun after this fix passes).
func TestRechainReportEmptyListsAreLists(t *testing.T) {
	fields := rechainReportJSON(t, rechainReport(nil, nil, nil, nil, nil, nil, 0))
	for _, key := range reportLists {
		if got := string(fields[key]); got != "[]" {
			t.Errorf("%s = %s, want [] (an empty list, the Python report's contract)", key, got)
		}
	}
	if got := string(fields["deleted_build_bytes"]); got != "0" {
		t.Errorf("deleted_build_bytes = %s, want 0 (the byte count stays a number)", got)
	}
}

// A non-empty report keeps its lists and its byte count as they were built.
func TestRechainReportNonEmptyListsSurvive(t *testing.T) {
	fields := rechainReportJSON(t, rechainReport(
		[]string{"src/f.c"}, []string{"src/a.c"}, []string{"sub"},
		[]string{"obj/f.o", "prog"}, []string{"include/lib.h"}, []string{"src/main.c"}, 27646))
	want := map[string]string{
		"written":                   `["src/f.c"]`,
		"deleted":                   `["src/a.c"]`,
		"skipped_gitlinks":          `["sub"]`,
		"deleted_build_outputs":     `["obj/f.o","prog"]`,
		"dropped_same_as_new_lower": `["include/lib.h"]`,
		"touched":                   `["src/main.c"]`,
		"deleted_build_bytes":       `27646`,
	}
	for key, expect := range want {
		if got := string(fields[key]); got != expect {
			t.Errorf("%s = %s, want %s", key, got, expect)
		}
	}
}
