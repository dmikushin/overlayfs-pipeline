// SPDX-License-Identifier: GPL-2.0-or-later
//
// Records Go time.Duration.String for each nanosecond value on the command
// line. The resulting lines (ns<TAB>text) are the C++ duration_text oracle:
//
//	go run main.go <ns>... > ../../cpp/tests/goldens/go_duration.golden
package main

import (
	"fmt"
	"os"
	"strconv"
	"time"
)

func main() {
	for _, arg := range os.Args[1:] {
		ns, err := strconv.ParseInt(arg, 10, 64)
		if err != nil {
			panic(err)
		}
		fmt.Printf("%d\t%s\n", ns, time.Duration(ns).String())
	}
}
