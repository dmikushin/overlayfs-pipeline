// SPDX-License-Identifier: GPL-2.0-or-later
package main

import (
	"archive/tar"
	"bytes"
	"os"
	"time"
)

func main() {
	var out bytes.Buffer
	tw := tar.NewWriter(&out)
	entries := []struct {
		name string
		body string
		mode int64
		uid  int
		mtime time.Time
		pax map[string]string
	}{
		{"zero", "", 0644, 0, time.Unix(0, 0), nil},
		{"boundary", string(bytes.Repeat([]byte{'b'}, 512)), 0755, 42, time.Unix(1700000000, 0), nil},
		{"dir/" + string(bytes.Repeat([]byte{'n'}, 105)), "pax", 0600, 1000, time.Unix(1700000001, 0), map[string]string{"OVERLAY.commit": "0123456789012345678901234567890123456789"}},
		{string(bytes.Repeat([]byte{'x'}, 101)), "long", 0640, 7, time.Unix(1700000002, 0), nil},
	}
	for _, e := range entries {
		if err := tw.WriteHeader(&tar.Header{Name: e.name, Mode: e.mode, Size: int64(len(e.body)), Typeflag: tar.TypeReg, Uid: e.uid, ModTime: e.mtime, PAXRecords: e.pax}); err != nil { panic(err) }
		if _, err := tw.Write([]byte(e.body)); err != nil { panic(err) }
	}
	if err := tw.Close(); err != nil { panic(err) }
	if _, err := os.Stdout.Write(out.Bytes()); err != nil { panic(err) }
}
