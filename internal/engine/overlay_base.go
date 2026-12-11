package engine

// The overlay kind of a base (OVERLAY-DESIGN O3): a base made from any
// directory. The client never names a host path; it streams a tar of the
// directory on a request descriptor, and the request declares that tar's byte
// count and sha256. Both are checked before anything is committed: the red team
// measured that a truncated tar reaches a clean EOF, so a length the client
// declares is the only way to tell a cut transfer from a complete one.
//
// Identity: each name has versions N = 1, 2, ...; version N's snapshot is
// <name>.<epoch>.dir-<N>. The version key is opaque to a folder: its record
// carries it verbatim in Generation and, being pinned, keeps its lowers when a
// later version comes. The durable source of a version is
// <projects>/<name>.overlay/<N>.tar, the exact bytes the client sent (the
// design names it .tar.zst; the engine has no compressor, so it stores what it
// received and says so).
//
// Overlay folders have no durability until #116 (rule 4): a store loss marks a
// folder lost with its reason; the base's versions are re-seeded from their
// tars.

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"hash"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// overlayKindName is the kind recorded for an overlay base and for a folder of
// one.
const overlayKindName = "overlay"

// overlayVersion is one version of an overlay base: its number, the snapshot
// key that names it, and what the client declared about its tar.
type overlayVersion struct {
	N      int    `json:"n"`
	Key    string `json:"key"`
	SHA256 string `json:"sha256"`
	Bytes  int64  `json:"bytes"`
}

// overlayVersions is <projects>/<name>.overlay/versions.json: every version
// recorded for the base, oldest first; the last one is the current version.
type overlayVersions struct {
	Versions []overlayVersion `json:"versions"`
}

// current is the newest version, nil when the base has none.
func (v *overlayVersions) current() *overlayVersion {
	if v == nil || len(v.Versions) == 0 {
		return nil
	}
	return &v.Versions[len(v.Versions)-1]
}

// get is the version N, nil when it is not recorded.
func (v *overlayVersions) get(n int) *overlayVersion {
	for i := range v.Versions {
		if v.Versions[i].N == n {
			return &v.Versions[i]
		}
	}
	return nil
}

// overlayBaseDir is where one base keeps its durable sources:
// <projects>/<name>.overlay.
func overlayBaseDir(cfg *Config, name string) string {
	return filepath.Join(cfg.Projects, name+".overlay")
}

func overlayVersionsPath(cfg *Config, name string) string {
	return filepath.Join(overlayBaseDir(cfg, name), "versions.json")
}

// overlayTarPath is version N's durable source.
func overlayTarPath(cfg *Config, name string, n int) string {
	return filepath.Join(overlayBaseDir(cfg, name), fmt.Sprintf("%d.tar", n))
}

// loadOverlayVersions reads the base's versions; a base with none reads as an
// empty list (an overlay record with no versions is a create that was killed
// before its first version was recorded).
func loadOverlayVersions(cfg *Config, name string) (*overlayVersions, error) {
	data, err := os.ReadFile(overlayVersionsPath(cfg, name))
	if errors.Is(err, os.ErrNotExist) {
		return &overlayVersions{}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("project %s: read its overlay versions: %w", name, err)
	}
	var v overlayVersions
	if err := json.Unmarshal(data, &v); err != nil {
		return nil, fmt.Errorf("project %s: parse %s: %w", name, overlayVersionsPath(cfg, name), err)
	}
	return &v, nil
}

// saveOverlayVersions writes the versions atomically: a version is recorded
// only after its tar is on disk (see commitOverlayVersion).
func saveOverlayVersions(cfg *Config, name string, v *overlayVersions) error {
	if err := os.MkdirAll(overlayBaseDir(cfg, name), 0700); err != nil {
		return err
	}
	data, err := json.MarshalIndent(v, "", " ")
	if err != nil {
		return err
	}
	return writeAtomic(overlayVersionsPath(cfg, name), append(data, '\n'))
}

// overlayVersionKey is the snapshot a version N of P is: <name>.<epoch>.dir-<N>.
// The epoch is the project record's, as for a git base's generation.
func overlayVersionKey(p *project, n int) string {
	return fmt.Sprintf("%s.%d.dir-%d", p.name, p.state.Epoch, n)
}

// hashWriter hashes and counts what is written through it.
type hashWriter struct {
	h hash.Hash
	w io.Writer
	n int64
}

func (hw *hashWriter) Write(b []byte) (int, error) {
	n, err := hw.w.Write(b)
	hw.h.Write(b[:n])
	hw.n += int64(n)
	return n, err
}

// receiveOverlayTar streams FD into DST and refuses it unless it is exactly
// DECLARED bytes long and hashes to SHA256 (the request's declaration, hex).
// A truncated transfer is refused here, before anything is spooled into a
// version: the red team's case reads as a clean EOF and would otherwise pass as
// a complete tar. Nothing is committed by this function; the caller records the
// version only after it returns nil.
func receiveOverlayTar(cfg *Config, fd int, declared int64, sha256Hex string, dst *os.File) error {
	if declared <= 0 || len(sha256Hex) != 2*sha256.Size {
		return usageError{errors.New("overlay create: the request must declare the tar's byte count and its sha256")}
	}
	if declared > maxSpoolBytes {
		return usageError{fmt.Errorf("overlay create: the tar declares %d bytes, more than the %d a request may carry", declared, int64(maxSpoolBytes))}
	}
	idle := time.Duration(cfg.RequestTimeoutSeconds) * time.Second
	hw := &hashWriter{h: sha256.New(), w: dst}
	err := readIdle(fd, idle, declared, hw)
	var over errTooLarge
	switch {
	case errors.As(err, &over):
		return usageError{fmt.Errorf("overlay create: the tar is longer than the %d bytes it declares", declared)}
	case errors.Is(err, errIdle):
		return refusal{fmt.Errorf("overlay create: the client sent nothing for %s (request_timeout_seconds); cut off", idle)}
	case err != nil:
		return fmt.Errorf("overlay create: receive the tar: %w", err)
	}
	if hw.n != declared {
		return usageError{fmt.Errorf("overlay create: the tar is truncated: %d of the %d bytes it declares (a cut transfer, not a tar without an end marker)", hw.n, declared)}
	}
	if got := hex.EncodeToString(hw.h.Sum(nil)); !strings.EqualFold(got, sha256Hex) {
		return usageError{fmt.Errorf("overlay create: the tar's sha256 is %s, not the %s the request declared", got, clipClient(sha256Hex))}
	}
	return nil
}

// overlayBase is the overlay kind (baseKind, base_kind.go).
type overlayBase struct{}

func (overlayBase) Kind() string { return overlayKindName }

// Generation is the current version's snapshot key; "" when the base has none.
// A folder created now is seeded from it.
func (overlayBase) Generation(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error) {
	v, err := loadOverlayVersions(p.cfg, p.name)
	if err != nil {
		return "", err
	}
	if cur := v.current(); cur != nil {
		return cur.Key, nil
	}
	return "", nil
}

// Roots is the current version plus every version a folder record of this base
// references: an overlay folder keeps the lowers it was created on, so the
// version it was seeded from is not collectable while the folder lives. A
// folder names that version in its Generation (opaque to the folder kind) and
// the folders of the base are its record's project, of the overlay kind.
func (overlayBase) Roots(ctx context.Context, p *project, records map[string]snapshots.Info) ([]string, error) {
	v, err := loadOverlayVersions(p.cfg, p.name)
	if err != nil {
		return nil, err
	}
	referenced := map[string]bool{}
	for _, id := range projectFolders(p.cfg, p.name) {
		// projectFolders names a create journal "ID (being created)"; the id
		// is the first field, and its folder is a reference too.
		r, err := loadFolder(p.cfg, strings.Fields(id)[0])
		if err != nil || r == nil {
			continue
		}
		if r.Project != p.name || r.Kind != overlayKindName || r.Generation == "" {
			continue
		}
		referenced[r.Generation] = true
	}
	var roots []string
	for _, ver := range v.Versions {
		if cur := v.current(); (cur != nil && ver.N == cur.N) || referenced[ver.Key] {
			roots = append(roots, ver.Key)
		}
	}
	return roots, nil
}

// WarmSize is the stored usage of the current version's snapshot: what a fresh
// folder of this base is seeded from (spaceloop.go's first-time reservation).
func (b overlayBase) WarmSize(ctx context.Context, p *project, records map[string]snapshots.Info) uint64 {
	sn, closeConn, err := dial(p.cfg)
	if err != nil {
		return 0
	}
	defer closeConn()
	rctx, cancel := context.WithTimeout(ctx, p.cfg.readonlyPluginTimeout())
	defer cancel()
	key, err := b.Generation(rctx, p, records)
	if err != nil || key == "" {
		return 0
	}
	for _, name := range []string{key, "flat-" + key} {
		if _, ok := records[name]; ok {
			if usage, err := sn.Usage(rctx, name); err == nil {
				return uint64(max(usage.Size, 0))
			}
		}
	}
	return 0
}
