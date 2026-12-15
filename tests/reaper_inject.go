// SPDX-License-Identifier: GPL-2.0-or-later
//
// Add and inspect active snapshot records for tests/record_reaper_go.py. This
// standalone helper uses the on-disk store transaction format because Go's
// openMeta is internal to engine and cannot be imported by a command package.
package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"time"
)

type record struct {
	ID      string `json:"id"`
	Name    string `json:"name"`
	Parent  string `json:"parent"`
	Kind    string `json:"kind"`
	Size    int64  `json:"size"`
	Inodes  int64  `json:"inodes"`
	Created int64  `json:"created"`
	Updated int64  `json:"updated"`
}

type document struct {
	Version int      `json:"version"`
	Next    int      `json:"next"`
	Snaps   []record `json:"snaps"`
}

func load(root string) (document, error) {
	var doc document
	body, err := os.ReadFile(filepath.Join(root, "metadata.db"))
	if errors.Is(err, os.ErrNotExist) || len(body) == 0 {
		doc.Version = 1
		return doc, nil
	}
	if err != nil {
		return doc, err
	}
	if err := json.Unmarshal(body, &doc); err != nil {
		return doc, err
	}
	return doc, nil
}

func save(root string, doc document) error {
	body, err := json.Marshal(doc)
	if err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(root, "metadata.db"), body, 0600)
}

func withLock(root string, fn func() error) error {
	if err := os.MkdirAll(root, 0700); err != nil {
		return err
	}
	lock, err := os.OpenFile(filepath.Join(root, "metadata.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := syscall.Flock(int(lock.Fd()), syscall.LOCK_EX); err != nil {
		return err
	}
	defer syscall.Flock(int(lock.Fd()), syscall.LOCK_UN)
	return fn()
}

func add(root, name string) error {
	return withLock(root, func() error {
		doc, err := load(root)
		if err != nil {
			return err
		}
		for _, rec := range doc.Snaps {
			if rec.Name == name {
				return fmt.Errorf("snapshot %q already exists", name)
			}
		}
		doc.Next++
		id := fmt.Sprint(doc.Next)
		if err := os.MkdirAll(filepath.Join(root, "snapshots", id, "fs"), 0755); err != nil {
			return err
		}
		if err := os.Mkdir(filepath.Join(root, "snapshots", id, "work"), 0711); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
		now := time.Now().UTC().UnixNano()
		doc.Snaps = append(doc.Snaps, record{ID: id, Name: name, Kind: "active", Created: now, Updated: now})
		return save(root, doc)
	})
}

func stat(root, name string) error {
	return withLock(root, func() error {
		doc, err := load(root)
		if err != nil {
			return err
		}
		for _, rec := range doc.Snaps {
			if rec.Name == name {
				return nil
			}
		}
		return fmt.Errorf("snapshot: not found")
	})
}

func main() {
	if len(os.Args) != 4 {
		fmt.Fprintln(os.Stderr, "usage: reaper_inject ROOT add|stat NAME")
		os.Exit(2)
	}
	var err error
	switch os.Args[2] {
	case "add":
		err = add(os.Args[1], os.Args[3])
	case "stat":
		err = stat(os.Args[1], os.Args[3])
	default:
		err = fmt.Errorf("unknown operation %q", os.Args[2])
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Println("OK")
}
