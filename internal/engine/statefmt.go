package engine

import (
	"fmt"
	"os"
	"strconv"
)

// checkState reports whether this release accepts the state on disk: its
// own format, or an older one (the daemon migrates it at its start, see
// migrateState); a newer or unreadable format is refused. A missing state
// directory is an error, never a format: nothing on disk was checked. It
// only reads.
func checkState(cfg *Config) (onDisk int, err error) {
	if info, err := os.Stat(cfg.State); err != nil || !info.IsDir() {
		return 0, fmt.Errorf("check-state: no state found at %s (config %s): nothing to check", cfg.State, cfg.path)
	}
	v, _, err := readStateFormat(cfg)
	if err != nil {
		return 0, err
	}
	if v > stateFormatVersion {
		return v, unsupportedFormat(strconv.Itoa(v))
	}
	return v, nil
}

// printCheckState is the `check-state` command (install.sh --rollback runs
// it with the target release): exit 0 when this release accepts the state
// on disk, 1 (with the reason) when it does not.
func printCheckState(cfg *Config) error {
	onDisk, err := checkState(cfg)
	if err != nil {
		return err
	}
	fmt.Fprintf(clientStdout, "state %s format %d accepted (this release reads format %d and migrates older ones)\n", cfg.State, onDisk, stateFormatVersion)
	return nil
}
