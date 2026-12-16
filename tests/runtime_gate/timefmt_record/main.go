// SPDX-License-Identifier: GPL-2.0-or-later
//
// Records Go's own time text for the fixed instants the restore series and
// the daemon audit log use:
//   - encoding/json's time.Time.MarshalJSON (Storeloss.go restoreRecord, the
//     persisted series): RFC3339Nano in the value's zone;
//   - slog.TextHandler's time.Time value: RFC3339Milli in the value's zone;
//   - slog.JSONHandler's time.Time attribute: RFC3339Nano in the value's zone.
//
// The fixed instants in time.Local are given as Unix seconds and nanoseconds
// so the C++ test feeds the same epoch values; TZ is set by the caller.
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log/slog"
	"os"
	"strings"
	"time"
)

type restoreRecord struct {
	Since    time.Time `json:"since"`
	Failed   string    `json:"failed,omitempty"`
	Attempts int       `json:"attempts"`
	Next     time.Time `json:"next"`
}

func dropTimeLevelMsg(_ []string, a slog.Attr) slog.Attr {
	if a.Key == "time" || a.Key == "level" || a.Key == "msg" {
		return slog.Attr{}
	}
	return a
}

func textNext(t time.Time) string {
	var buf bytes.Buffer
	slog.New(slog.NewTextHandler(&buf, &slog.HandlerOptions{ReplaceAttr: dropTimeLevelMsg})).Warn("m", "next", t)
	return strings.TrimSuffix(buf.String(), "\n")
}

func jsonNext(t time.Time) string {
	var buf bytes.Buffer
	slog.New(slog.NewJSONHandler(&buf, &slog.HandlerOptions{ReplaceAttr: dropTimeLevelMsg})).Warn("m", "next", t)
	return strings.TrimSuffix(buf.String(), "\n")
}

func marshalTime(t time.Time) string {
	b, err := json.Marshal(t)
	if err != nil {
		panic(err)
	}
	var s string
	if err := json.Unmarshal(b, &s); err != nil {
		panic(err)
	}
	return s
}

func marshalRecord(since time.Time, failed string, attempts int, next time.Time) string {
	b, err := json.Marshal(restoreRecord{Since: since, Failed: failed, Attempts: attempts, Next: next})
	if err != nil {
		panic(err)
	}
	return string(b)
}

func main() {
	localFull := time.Date(2026, 12, 16, 12, 41, 27, 964944010, time.Local)
	localNext := time.Date(2026, 12, 16, 13, 41, 30, 971961766, time.Local)
	localNoFrac := time.Date(2026, 12, 16, 13, 41, 30, 0, time.Local)
	localTrimmed := time.Date(2026, 12, 16, 12, 41, 27, 123000000, time.Local)
	utc := time.Date(2026, 12, 8, 10, 0, 0, 0, time.UTC)
	fixed := time.Date(2026, 12, 8, 10, 0, 0, 500000000, time.FixedZone("test", 2*3600))

	type instant struct {
		Name    string `json:"name"`
		UnixSec int64  `json:"unix_sec"`
		Nanos   int    `json:"nanos"`
		Offset  int    `json:"offset"`
		JSON    string `json:"json"`
		Text    string `json:"text"`
		JSONLog string `json:"json_attr"`
	}
	rows := []instant{}
	for _, t := range []struct {
		name string
		t    time.Time
	}{
		{"local_full", localFull},
		{"local_next", localNext},
		{"local_no_fraction", localNoFrac},
		{"local_trailing_zero", localTrimmed},
		{"utc", utc},
		{"fixed_plus2", fixed},
	} {
		_, off := t.t.Zone()
		rows = append(rows, instant{
			Name:    t.name,
			UnixSec: t.t.Unix(),
			Nanos:   t.t.Nanosecond(),
			Offset:  off,
			JSON:    marshalTime(t.t),
			Text:    textNext(t.t),
			JSONLog: jsonNext(t.t),
		})
	}
	out := map[string]any{
		"restore_record_local": marshalRecord(localFull,
			"the restore of missing did not end within restore_timeout_seconds=2 and was killed: ", 1, localNext) + "\n",
		"restore_record_utc": marshalRecord(utc, "generation missing", 2,
			time.Date(2026, 12, 8, 11, 0, 0, 0, time.UTC)) + "\n",
		"instants": rows,
	}
	enc := json.NewEncoder(os.Stdout)
	enc.SetIndent("", " ")
	if err := enc.Encode(out); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
