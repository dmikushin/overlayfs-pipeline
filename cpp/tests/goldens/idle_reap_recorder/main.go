// Probe that recorded idle-reap.golden.
//
// Run, from this directory, with the toolchain the golden names:
//
//	go run idle_reap_probe.go > idle-reap.golden
//
// go1.27.1-X:nodwarf5. For each idle_hours float64 it prints two lines:
//
//	json <016x bits> <encoding/json Marshal>
//	slog <016x bits> <the attribute's text in slog's JSON handler line>
//
// folder_shadow.go prints idle_hours through encoding/json (the folderTick
// map) and logs it through slog's JSON handler (folderReap, folderTickAfter),
// so both texts are what cpp format_idle and the audit line must equal. A value
// encoding/json refuses (Inf, NaN) is printed as `refused <the error>` and a
// slog one as a quoted "!ERROR:json: unsupported value: ..." string, which is
// slog's own text, not a number.
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log/slog"
	"math"
	"strings"
	"time"
)

func slogText(v float64) string {
	var rec bytes.Buffer
	h := slog.NewJSONHandler(&rec, nil)
	r := slog.NewRecord(time.Time{}, slog.LevelInfo, "m", 0)
	r.Add("idle_hours", v)
	if err := h.Handle(nil, r); err != nil {
		panic(err)
	}
	line := rec.String()
	at := strings.Index(line, `"idle_hours":`)
	if at < 0 {
		panic(line)
	}
	value := line[at+len(`"idle_hours":`):]
	return strings.TrimSuffix(value, "}\n")
}

func main() {
	fmt.Println("# recorded by cpp/tests/goldens/idle_reap_probe.go")
	fmt.Println("# toolchain go1.27.1-X:nodwarf5")
	idles := []float64{
		// An idle folder: the stamp 1 ms behind now, 24.99999999972222 h.
		math.Float64frombits(0x4038fffffffece94),
		// The same hour as the test computes it, stamp + idle*3.6e12 ns.
		math.Float64frombits(0x4038fffffffece95),
		0, 1.5, 25, 0.1, 1e-7, 1e-6, 1e21, 1e20, 123456789012345678901.0,
		math.Copysign(0, -1), math.SmallestNonzeroFloat64, 1.7976931348623157e308,
		math.Inf(1), math.Inf(-1), math.NaN(),
	}
	want := make([]float64, 0, len(idles))
	for _, v := range idles {
		if b, err := json.Marshal(v); err == nil {
			fmt.Printf("json %016x %s\n", math.Float64bits(v), b)
		} else {
			fmt.Printf("json %016x refused %s\n", math.Float64bits(v), err)
		}
		fmt.Printf("slog %016x %s\n", math.Float64bits(v), slogText(v))
		want = append(want, v)
	}
	// Each idle as it comes back from the tick: the stamp is int64(v * 3600.0 *
	// 1000000000.0) nanoseconds, and the entry prints int64(nanoseconds) /
	// (3600.0 * 1000000000.0), which is reaper.cpp idle_hours. The test computes
	// the same round trip, so it compares the text of what the printed line
	// holds, not of the value it started from. 3.6e12 is not that double.
	fmt.Println("# round trip: the idle the printed line holds after stamp + idle * 3600.0 * 1e9 ns")
	for _, v := range want {
		nanos := int64(v * 3600.0 * 1000000000.0)
		back := float64(nanos) / (3600.0 * 1000000000.0)
		if b, err := json.Marshal(back); err == nil {
			fmt.Printf("roundtrip %016x %s\n", math.Float64bits(back), b)
		} else {
			fmt.Printf("roundtrip %016x refused %s\n", math.Float64bits(back), err)
		}
	}
}
