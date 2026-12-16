// SPDX-License-Identifier: GPL-2.0-or-later

package main

import (
	"bufio"
	"encoding/hex"
	"fmt"
	"os"
	"strconv"
)

func main() {
	s := bufio.NewScanner(os.Stdin)
	for s.Scan() {
		b, err := hex.DecodeString(s.Text())
		if err != nil {
			panic(err)
		}
		fmt.Println(strconv.Quote(string(b)))
	}
	if err := s.Err(); err != nil {
		panic(err)
	}
}
