// SPDX-License-Identifier: GPL-2.0-or-later
// jsondiff records encoding/json's decode result for the C++ shared decoder.
package main

import (
	"bufio"
	"bytes"
	"encoding/base64"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strings"

	"build-snapshotter/internal/engine"
)

// fsReadRequest is copied verbatim from internal/engine/fsread.go because that
// type is intentionally private to the helper.
type fsReadRequest struct {
	Group      string          `json:"group"`
	ConfigPath string          `json:"config_path"`
	Config     json.RawMessage `json:"config,omitempty"`
}

type result struct {
	OK    bool            `json:"ok,omitempty"`
	Value json.RawMessage `json:"value,omitempty"`
	Error string          `json:"error,omitempty"`
}

type line struct {
	Config result `json:"config"`
	FsRead result `json:"fsread"`
}

func decoded[T any](in []byte) result {
	var value T
	if err := json.Unmarshal(in, &value); err != nil {
		return result{Error: err.Error()}
	}
	out, err := json.Marshal(value)
	if err != nil {
		panic(err)
	}
	return result{OK: true, Value: out}
}

func decodedFsRead(in []byte) result {
	var request fsReadRequest
	if err := json.NewDecoder(bytes.NewReader(in)).Decode(&request); err != nil {
		// fsReadRequest is private to engine; its local copy only records Go's
		// behavior, so restore the production type name in diagnostic bytes.
		return result{Error: "read the request on stdin: " + strings.ReplaceAll(err.Error(), "main.fsReadRequest", "engine.fsReadRequest")}
	}
	if request.Group != "config" && request.Group != "format" {
		return result{Error: fmt.Sprintf("unknown group %q", request.Group)}
	}
	// Record the production decoder's three fields. Config is the RawMessage
	// token the helper passes to Config; its bytes are represented as a string
	// so the outer differential record remains valid JSON.
	out, err := json.Marshal(struct {
		Group      string `json:"group"`
		ConfigPath string `json:"config_path"`
		Config     string `json:"config"`
	}{request.Group, request.ConfigPath, string(request.Config)})
	if err != nil {
		panic(err)
	}
	return result{OK: true, Value: out}
}

func decode(in []byte) line {
	return line{Config: decoded[engine.Config](in), FsRead: decodedFsRead(in)}
}

func main() {
	corpus := flag.String("corpus", "", "JSONL corpus; each line is a base64-encoded input")
	flag.Parse()
	if *corpus == "" {
		fmt.Fprintln(os.Stderr, "jsondiff: --corpus is required")
		os.Exit(2)
	}
	file, err := os.Open(*corpus)
	if err != nil {
		fmt.Fprintln(os.Stderr, "jsondiff:", err)
		os.Exit(2)
	}
	defer file.Close()

	scanner := bufio.NewScanner(file)
	// A 10,001-deep input is over 20 KiB. Keep this deliberate bound above the
	// generated deepest sample rather than Scanner's unrelated 64 KiB default.
	scanner.Buffer(make([]byte, 4096), 4<<20)
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for scanner.Scan() {
		in, err := base64.StdEncoding.DecodeString(scanner.Text())
		if err != nil {
			fmt.Fprintln(os.Stderr, "jsondiff: bad corpus base64:", err)
			os.Exit(2)
		}
		encoded, err := json.Marshal(decode(in))
		if err != nil {
			panic(err)
		}
		// json.Marshal canonically compacts each successful decoded value and
		// escapes the outer record; do not add any source-dependent metadata.
		if bytes.IndexByte(encoded, '\n') >= 0 {
			panic("jsondiff: encoded result contains newline")
		}
		fmt.Fprintln(out, string(encoded))
	}
	if err := scanner.Err(); err != nil {
		fmt.Fprintln(os.Stderr, "jsondiff:", err)
		os.Exit(2)
	}
}
