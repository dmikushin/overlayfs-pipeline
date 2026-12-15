// SPDX-License-Identifier: GPL-2.0-or-later
//
// Records Go log/slog TextHandler's representation of each hexadecimal byte
// string from the command line. The resulting lines are the C++ corpus oracle.
package main

import (
	"encoding/hex"
	"fmt"
	"log/slog"
	"os"
)

func main() {
	h := slog.NewTextHandler(os.Stdout, &slog.HandlerOptions{ReplaceAttr: func(_ []string, a slog.Attr) slog.Attr {
		if a.Key == slog.TimeKey {
			return slog.Attr{}
		}
		return a
	}})
	l := slog.New(h)
	for _, encoded := range os.Args[1:] {
		value, err := hex.DecodeString(encoded)
		if err != nil {
			panic(err)
		}
		fmt.Printf("%s\t", encoded)
		l.Error(string(value), "v", string(value))
	}
}
