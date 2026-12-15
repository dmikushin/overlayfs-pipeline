// Probe that recorded json-parity.golden.
//
// Run, from this directory, with the toolchain the golden names:
//
//	go run json_parity_probe.go > json-parity.golden
//
// go1.27.1-X:nodwarf5. `go env GOEXPERIMENT` prints only nodwarf5, which is a
// deviation from the default. jsonv2 is on by default in this release (the
// version string lists deviations, not defaults): slog and encoding/json both
// emit the raw UTF-8 bytes of U+FFFD for an invalid byte, not the \ufffd escape.
// A CESU-8 surrogate is three invalid bytes, so three U+FFFD. encoding/json
// still HTML-escapes & < >; slog does not. Floats are jsonwire.AppendFloat
// (strconv shortest, 'f' below 1e21, 'e' otherwise, one leading zero stripped
// from a negative exponent).
package main

import (
	"encoding/json"
	"fmt"
	"log/slog"
	"math"
)

type buf struct{ b []byte }

func (w *buf) Write(p []byte) (int, error) {
	w.b = append(w.b, p...)
	return len(p), nil
}

func slogString(s string) string {
	var w buf
	slog.New(slog.NewJSONHandler(&w, nil)).Info("m", "s", s)
	// The record is one line. The value of "s" is the last JSON string before }\n.
	line := string(w.b)
	key := `"s":`
	i := len(line) - 1
	for i >= 0 && line[i] != ':' {
		i--
	}
	// the value starts at the quote after "s":
	start := len(line) - len("}\n")
	for start > 0 && line[start] != '"' {
		start--
	}
	_ = key
	// Find `"s":` and take the JSON string that follows, which may contain escapes.
	at := indexLast(line, `"s":`)
	return line[at+len(`"s":`) : len(line)-2]
}

func indexLast(s, sub string) int {
	at := -1
	for i := 0; i+len(sub) <= len(s); i++ {
		if s[i:i+len(sub)] == sub {
			at = i
		}
	}
	return at
}

func main() {
	fmt.Println("# recorded by cpp/tests/goldens/json_parity_probe.go")
	fmt.Println("# toolchain go1.27.1-X:nodwarf5, jsonv2 default on")
	inputs := []struct {
		name string
		raw  string
	}{
		{"invalid-utf8", string([]byte{0xff, 0xfe})},
		{"surrogate", string([]byte{0xed, 0xa0, 0x80})},
		{"html", "<>&\""},
		{"u2028", "a\u2028b"},
		{"u2029", "a\u2029b"},
		{"overlong", string([]byte{0xc0, 0x80})},
	}
	for _, in := range inputs {
		js, err := json.Marshal(in.raw)
		if err != nil {
			panic(err)
		}
		fmt.Printf("slog %s %x %x\n", in.name, in.raw, slogString(in.raw))
		fmt.Printf("json %s %x %x\n", in.name, in.raw, js)
	}
	floats := []float64{1e-7, 5e20, 123456789.123456789, 1e21, 1e-100, 2.5e-10, 0.25, 0, 1, -0.1, 1.5, 1e6, 1e-6, math.Float64frombits(0x444b1ae4d6e2ef4f), 1.0000000000000002, -1e21, 1e20, 9.9e-7, math.Copysign(0, -1)}
	for _, f := range floats {
		b, err := json.Marshal(f)
		if err != nil {
			panic(err)
		}
		fmt.Printf("float %016x %s\n", math.Float64bits(f), b)
	}
}
