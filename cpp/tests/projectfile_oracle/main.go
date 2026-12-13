// SPDX-License-Identifier: GPL-2.0-or-later
//
// Records parseProjectFile verdicts for the C++ differential test.
//
//	go run ./cpp/tests/projectfile_oracle <corpus-dir> <verdicts.jsonl>
//
// The config is the one the C++ test uses: pipeline directories that the
// corpus paths do not overlap, and the prefixes the corpus's absolute paths
// sit under. A path outside those prefixes is refused by both sides the same
// way.

package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"

	"build-snapshotter/internal/engine"
)

func floatText(v *float64) any {
	if v == nil {
		return nil
	}
	return strconv.FormatFloat(*v, 'g', -1, 64)
}

func viewMap(view engine.ProjectFileView) map[string]any {
	return map[string]any{
		"version":            view.Version,
		"project":            view.Project,
		"path":               view.Path,
		"restart":            view.Restart,
		"has_folder":         view.HasFolder,
		"max_upper_bytes":    view.MaxUpperBytes,
		"trash_max_bytes":    view.TrashMaxBytes,
		"build_dirs":         view.BuildDirs,
		"ignored_work":       view.IgnoredWork,
		"idle_reap_hours":    floatText(view.IdleReapHours),
		"lease_idle_seconds": floatText(view.LeaseIdleSeconds),
	}
}

func main() {
	if len(os.Args) != 3 {
		fmt.Fprintln(os.Stderr, "usage: projectfile_oracle CORPUS VERDICTS")
		os.Exit(2)
	}
	cfg := &engine.Config{
		Root:     "/engine/root",
		State:    "/engine/state",
		View:     "/engine/view",
		Projects: "/engine/projects",
		ProjectPaths: []string{
			"/srv", "/tmp", "/home", "/corpus", "/elsewhere", "/x", "/opt", "/git",
		},
	}
	entries, err := os.ReadDir(os.Args[1])
	if err != nil {
		panic(err)
	}
	names := make([]string, 0, len(entries))
	for _, e := range entries {
		if e.Type().IsRegular() {
			names = append(names, e.Name())
		}
	}
	sort.Strings(names)
	out, err := os.Create(os.Args[2])
	if err != nil {
		panic(err)
	}
	defer out.Close()
	enc := json.NewEncoder(out)
	enc.SetEscapeHTML(false)
	for _, name := range names {
		data, err := os.ReadFile(filepath.Join(os.Args[1], name))
		if err != nil {
			panic(err)
		}
		view, err := engine.ParseProjectFileForPort(cfg, data)
		row := map[string]any{"name": name}
		if err != nil {
			row["ok"] = false
			row["error"] = err.Error()
		} else {
			row["ok"] = true
			row["view"] = viewMap(view)
		}
		if err := enc.Encode(row); err != nil {
			panic(err)
		}
	}
}
