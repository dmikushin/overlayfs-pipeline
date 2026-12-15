// Records the two production Go decoder contracts used by the C++ port.
// Run from this directory: go run json_decode_corpus.go > json_decode_corpus.golden
package main

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
)

type projectState struct {
	File  string `json:"file"`
	Epoch int    `json:"epoch"`
	Down  bool   `json:"down"`
}

type config struct {
	Root         string   `json:"root"`
	MinFreeBytes uint64   `json:"min_free_bytes"`
	ProjectPaths []string `json:"project_paths"`
}

func result(consumer string, index int, input string, err error) {
	if err == nil {
		fmt.Printf("%s %02d %s OK\n", consumer, index, hex.EncodeToString([]byte(input)))
		return
	}
	fmt.Printf("%s %02d %s %s\n", consumer, index, hex.EncodeToString([]byte(input)), err)
}

func main() {
	cases := []string{
		"", " ", "[", "{", "[1", "{\"a\":1", "x", "nullx", "[]x", "{}x",
		"\"a\nb\"", "\"a\x01b\"", "\"a\\q\"", "\"a\\u12\"", "\"a\\u12g4\"", "\"a\\uZZZZ\"", "\"a\\\"", "\"a",
		"-", "[-]", "[1.]", "[1.e]", "[1e]", "[1e+]", "[1e-]", "[1ex]", "[01]", "[1..2]", "[1.}]",
		"[tru]", "[fal]", "[nul]", "[true false]", "[1 2]", "[, ]", "[1,]", "{a:1}", "{\"a\"}", "{\"a\" 1}", "{\"a\":}", "{\"a\":1 \"b\":2}", "{\"a\":1,}",
		"[\"a\",]", "[\"a\" \"b\"]", "{\"a\": [}", "{\"a\": \"\\u0000\"}", "[\"\\uD800\"]", "[\"\\uD800\\uDC00\"]", "[\"\\uD800\\uZZZZ\"]",
		"[]", "{}", "true", "false", "\"s\"", "42", "1.5", "null", "[1]", "{\"file\":1}",
		"{\"zzz\":1}", "{\"min_free_bytes\":18446744073709551616}", "{\"down\":1}", "{\"project_paths\":{}}",
	}
	for i, input := range cases {
		var project projectState
		result("project", i, input, json.Unmarshal([]byte(input), &project))

		var cfg config
		decoder := json.NewDecoder(bytes.NewReader([]byte(input)))
		decoder.DisallowUnknownFields()
		result("config", i, input, decoder.Decode(&cfg))
	}
}
