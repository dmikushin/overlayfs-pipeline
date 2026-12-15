// Records Go 1.27 encoding/json v2 decoder errors for the C++ JSON corpus.
// Run from this directory: go run json_decode_corpus.go > json_decode_corpus.golden
package main

import (
	"encoding/hex"
	"encoding/json"
	"fmt"
)

type projectState struct {
	File string `json:"file"`
	Epoch int `json:"epoch"`
	Down bool `json:"down"`
}

type config struct { Root string `json:"root"` }

func main() {
	cases := []string{
		"", " ", "[", "{", "[1", "{\"a\":1", "x", "nullx", "[]x", "{}x",
		"\"a\nb\"", "\"a\x01b\"", "\"a\\q\"", "\"a\\u12\"", "\"a\\u12g4\"", "\"a\\uZZZZ\"", "\"a\\\"", "\"a",
		"-", "[-]", "[1.]", "[1.e]", "[1e]", "[1e+]", "[1e-]", "[1ex]", "[01]", "[1..2]", "[1.}]",
		"[tru]", "[fal]", "[nul]", "[true false]", "[1 2]", "[, ]", "[1,]", "{a:1}", "{\"a\"}", "{\"a\" 1}", "{\"a\":}", "{\"a\":1 \"b\":2}", "{\"a\":1,}",
		"[\"a\",]", "[\"a\" \"b\"]", "{\"a\": [}", "{\"a\": \"\\u0000\"}", "[\"\\uD800\"]", "[\"\\uD800\\uDC00\"]", "[\"\\uD800\\uZZZZ\"]",
		"[]", "{}", "true", "false", "\"s\"", "42", "1.5", "null", "[1]", "{\"file\":1}",
	}
	for i, in := range cases {
		var p projectState
		err := json.Unmarshal([]byte(in), &p)
		if err == nil { fmt.Printf("project %02d %s OK\n", i, hex.EncodeToString([]byte(in))) } else { fmt.Printf("project %02d %s %s\n", i, hex.EncodeToString([]byte(in)), err) }
		var c config
		err = json.Unmarshal([]byte(in), &c)
		if err == nil { fmt.Printf("config %02d %s OK\n", i, hex.EncodeToString([]byte(in))) } else { fmt.Printf("config %02d %s %s\n", i, hex.EncodeToString([]byte(in)), err) }
	}
}
