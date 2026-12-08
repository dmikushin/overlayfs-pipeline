package main

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// stateFormatVersion is the format of the state directory this release
// reads and writes. A release accepts state of its own version or older (it
// may migrate older state); state written by a newer release is refused, so
// an operator cannot roll back onto state the older code would misread.
// Raise it with every incompatible change to what lives under cfg.State.
const stateFormatVersion = 1

func stateFormatFile(cfg *Config) string { return filepath.Join(cfg.State, "format") }

// checkState reports whether this release accepts the state on disk. A
// missing marker in an existing state directory (state older than the
// marker) is format 0 and accepted; a missing state directory is an error,
// never format 0: nothing on disk was checked. It only reads.
func checkState(cfg *Config) (onDisk int, err error) {
	if info, err := os.Stat(cfg.State); err != nil || !info.IsDir() {
		return 0, fmt.Errorf("check-state: no state found at %s (config %s): nothing to check", cfg.State, cfg.path)
	}
	data, err := os.ReadFile(stateFormatFile(cfg))
	if errors.Is(err, fs.ErrNotExist) {
		return 0, nil
	}
	if err != nil {
		return 0, fmt.Errorf("check-state: read %s: %w", stateFormatFile(cfg), err)
	}
	onDisk, err = strconv.Atoi(strings.TrimSpace(string(data)))
	if err != nil || onDisk < 1 {
		return 0, fmt.Errorf("check-state: %s holds %q, not a state format version", stateFormatFile(cfg), strings.TrimSpace(string(data)))
	}
	if onDisk > stateFormatVersion {
		return onDisk, fmt.Errorf("check-state: state %s has format %d, written by a newer release; this release reads format %d or older", cfg.State, onDisk, stateFormatVersion)
	}
	return onDisk, nil
}

// stampState checks the state and records this release's format in it
// (atomic replace), so an older release later refuses it.
func stampState(cfg *Config) error {
	if _, err := os.Stat(cfg.State); errors.Is(err, fs.ErrNotExist) {
		return nil // nothing to stamp; the daemon reports a missing state directory where it uses it
	}
	onDisk, err := checkState(cfg)
	if err != nil || onDisk == stateFormatVersion {
		return err
	}
	tmp := stateFormatFile(cfg) + ".tmp"
	if err := os.WriteFile(tmp, []byte(strconv.Itoa(stateFormatVersion)+"\n"), 0600); err != nil {
		return fmt.Errorf("record state format: %w", err)
	}
	return os.Rename(tmp, stateFormatFile(cfg))
}

// printCheckState is the `check-state` command: exit 0 when this release
// accepts the state on disk, 1 (with the reason) when it does not.
func printCheckState(cfg *Config) error {
	onDisk, err := checkState(cfg)
	if err != nil {
		return err
	}
	fmt.Printf("state %s format %d accepted (this release reads format %d or older)\n", cfg.State, onDisk, stateFormatVersion)
	return nil
}
