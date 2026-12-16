package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"
)

type listValue []string

func (l *listValue) String() string     { return strings.Join(*l, ",") }
func (l *listValue) Set(s string) error { *l = append(*l, s); return nil }

func main() {
	f := flag.NewFlagSet("goflag", flag.ContinueOnError)
	var out strings.Builder
	f.SetOutput(&out)
	if os.Getenv("CUSTOM") != "" {
		f.Usage = func() { fmt.Fprintln(f.Output(), "custom usage") }
	}
	b := f.Bool("b", false, "boolean flag")
	s := f.String("s", "", "string flag")
	i := f.Int("i", -7, "integer flag")
	i64 := f.Int64("i64", -9, "int64 flag")
	u := f.Uint("u", 11, "unsigned flag")
	d := f.Duration("d", 1500*time.Millisecond, "duration flag")
	verbose := f.Bool("verbose", true, "be `loud` verbose")
	name := f.String("name", "x y", "the `NAME` to use\nsecond line")
	count := f.Int("count", 0, "count of things")
	timeout := f.Duration("timeout", 0, "timeout `wait`")
	size := f.Uint("size", 0, "size")
	zi64 := f.Int64("zi64", 0, "zero int64")
	var list listValue
	f.Var(&list, "list", "list items")
	err := f.Parse(os.Args[1:])
	var defs strings.Builder
	f.SetOutput(&defs)
	fmt.Fprintf(&defs, "Usage of %s:\n", "goflag")
	f.PrintDefaults()
	r := map[string]any{"ok": err == nil, "error": "", "args": f.Args(), "usage": out.String(), "defaults": defs.String(),
		"b": strconv.FormatBool(*b), "s": *s, "i": strconv.Itoa(*i), "i64": strconv.FormatInt(*i64, 10), "u": strconv.FormatUint(uint64(*u), 10),
		"d": d.String(), "verbose": strconv.FormatBool(*verbose), "name": *name, "count": strconv.Itoa(*count), "timeout": timeout.String(),
		"size": strconv.FormatUint(uint64(*size), 10), "zi64": strconv.FormatInt(*zi64, 10), "list": list.String()}
	if err != nil {
		r["error"] = err.Error()
	}
	json.NewEncoder(os.Stdout).Encode(r)
}
