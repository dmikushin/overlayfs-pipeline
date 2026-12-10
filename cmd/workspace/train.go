package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// Train queues: the ticket queues of the retired landing train (the engine
// no longer verifies or publishes; ordinary Git remotes and their hooks do).
// What remains is read by down (it closes and drains a project's queue),
// status and explain, so a state written by an older release is still
// reported and drained.
const (
	trainPoll   = 50 * time.Millisecond
	trainPrefix = "train-"
	trainSuffix = ".queue"
)

func trainQueue(cfg *Config, name string) ticketQueue {
	return ticketQueue{filepath.Join(cfg.lockDir(), trainPrefix+name+trainSuffix), trainPrefix + name + trainSuffix + ".lock", "train " + name}
}

// trainNames lists the trains that have a queue directory, for status.
func trainNames(cfg *Config) ([]string, error) {
	entries, err := os.ReadDir(cfg.lockDir())
	if err != nil {
		return nil, err
	}
	var names []string
	for _, entry := range entries {
		rest, ok := strings.CutPrefix(entry.Name(), trainPrefix)
		if name, ok2 := strings.CutSuffix(rest, trainSuffix); ok && ok2 && entry.IsDir() {
			names = append(names, name)
		}
	}
	return names, nil
}

// trainClosed is the refusal of a closed train (exit 75).
func trainClosed(name string) error {
	return refusal{fmt.Errorf("train %s is closed: the project is down", name)}
}
