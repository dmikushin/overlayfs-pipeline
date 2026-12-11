package engine

// The overlay kind of a base (OVERLAY-DESIGN O3): a base made from any
// directory. The client never names a host path; it streams a tar of the
// directory on a request descriptor, and the request declares that tar's byte
// count and sha256. Both are checked before anything is committed: the red team
// measured that a truncated tar reaches a clean EOF, so a length the client
// declares is the only way to tell a cut transfer from a complete one.
//
// Identity: each name has versions N = 1, 2, ...; version N's snapshot is
// <name>.<epoch>.dir-<N> and holds exactly the tar the client sent for it - a
// version is not a layer over the one before it, so a member the new tar drops
// is gone from the new version. The version key is opaque to a folder: its
// record carries it verbatim in Generation, and that version's snapshot and tar
// stay while the folder lives. The durable source of a version is
// <projects>/<name>.overlay/<N>.tar, the exact bytes the client sent (the
// design names it .tar.zst; the engine has no compressor, so it stores what it
// received and says so); <N>.seeded carries the sha256 the snapshot was made
// from, which is how a retry tells its own snapshot from a killed attempt's.
//
// Overlay folders have no durability until #116 (rule 4): a store loss marks a
// folder lost with its reason; the versions the base references are re-seeded
// from their tars.

import (
	"archive/tar"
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
	"golang.org/x/sys/unix"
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

// overlaySeededPath is the proof that version N's snapshot was seeded from tar
// N with the sha256 it holds: written after the commit, read before a snapshot
// is reused. A committed snapshot without it cannot be proven to be the input a
// retry carries, so it is seeded again rather than reused.
func overlaySeededPath(cfg *Config, name string, n int) string {
	return filepath.Join(overlayBaseDir(cfg, name), fmt.Sprintf("%d.seeded", n))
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

// Generation is the current version's snapshot key; "" when the base has none
// or when the store no longer holds that version. The store answers, not the
// versions list: after a store loss the base has no generation to be used from,
// the restore policy is told so (missingRuntime) and re-seeds it from the tars
// (overlayReseed). A folder created now is seeded from the generation.
func (overlayBase) Generation(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error) {
	v, err := loadOverlayVersions(p.cfg, p.name)
	if err != nil {
		return "", err
	}
	cur := v.current()
	if cur == nil {
		return "", nil
	}
	if info, ok := records[cur.Key]; ok && info.Kind == snapshots.KindCommitted {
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
	referenced, err := overlayPinned(p.cfg, p.name)
	if err != nil {
		return nil, err
	}
	// A version the store no longer has is no root: planSweep refuses a missing
	// root rather than letting the sweep proceed on an empty one, and after a
	// store loss there is nothing there to protect until the restore re-seeds it.
	var roots []string
	for _, ver := range v.Versions {
		if info, ok := records[ver.Key]; !ok || info.Kind != snapshots.KindCommitted {
			continue
		}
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

// overlayExtract is the seed's script: it unpacks the version's tar into the
// project's path inside the same run -commit sandbox a git seed uses. Modes are
// kept as the tar holds them; the owner is squashed to the build user
// (--no-same-owner), which is what the design asks of a base's members.
const overlayExtract = `
mkdir -p -- "$2"
# The build's working directory is the view, and run -commit captures the view;
# the project path is only a writable bind of the host directory. The git seed
# binds the view onto the path for the same reason (project.go:sourceCheckout):
# without it the extraction lands on the host path and the committed version is
# an empty tree - measured on the pair, the review's blocker. With it, what the
# tar extracts is the snapshot.
mount --bind "$PWD" "$2"
# A seed over a view that already holds something (a re-seed of a version whose
# snapshot went) starts from the tar alone: a member the new tar dropped must not
# survive, and a file that replaced a directory cannot be extracted over it.
find "$2" -mindepth 1 -delete
tar --extract --file "$1" --directory "$2" --no-same-owner
`

// validateOverlayTar refuses a tar whose members are not what an overlay base
// takes: regular files, directories and symlinks, at relative paths that stay
// inside the tree. Everything else is named, with its member path, before
// anything is extracted.
func validateOverlayTar(path string) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	tr := tar.NewReader(f)
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return usageError{fmt.Errorf("overlay create: read the tar: %v", err)}
		}
		switch h.Typeflag {
		case tar.TypeReg, tar.TypeRegA, tar.TypeDir, tar.TypeSymlink:
		default:
			return usageError{fmt.Errorf("overlay create: %s holds %q, which is not a regular file, a directory or a symlink; a base takes only those", path, h.Name)}
		}
		if !filepath.IsLocal(h.Name) {
			return usageError{fmt.Errorf("overlay create: %s holds %q, a path that leaves the tree", path, h.Name)}
		}
	}
}

// nextOverlayVersion is the version a create with HASH becomes: the current one
// when the hash is its own (a no-op, as a git up on the same tip), else the
// next number. There is no rebase: a folder created on an older version keeps
// its lowers, and moving a container to the new version means creating it
// again.
func nextOverlayVersion(v *overlayVersions, hash string) (n int, noop bool) {
	if cur := v.current(); cur != nil && strings.EqualFold(cur.SHA256, hash) {
		return cur.N, true
	}
	return len(v.Versions) + 1, false
}

// overlaySeed commits the snapshot KEY from version N's tar through run -commit
// as a snapshot of its own: a version is the tar the client sent, not a layer
// over the version before it. A full archive laid on its predecessor would keep
// every member the new tar dropped (a removed file stays visible through the
// lower, a directory replaced by a file is still a directory) - the review's
// case. Each version is therefore extracted into a fresh snapshot and costs its
// own tree; what a version shares with the one before it is the client's
// decision, not the store's.
//
// A snapshot already committed is reused only when it is proven to be this
// input: the seed writes <N>.seeded with the tar's sha256 after the commit, and
// a committed snapshot without a matching marker - a seed killed before its
// marker, or a retry that brought a different tar for the same number - is
// removed and seeded again. Without that proof the retry would record a version
// whose content is the killed attempt's.
func overlaySeed(ctx context.Context, cfg *Config, p *project, key string, n int, sha256Hex string) error {
	self, err := engineBin()
	if err != nil {
		return err
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return err
	}
	info, statErr := sn.Stat(ctx, key)
	if statErr == nil && info.Kind == snapshots.KindCommitted {
		if overlaySeededFrom(cfg, p.name, n, sha256Hex) {
			closeConn()
			return nil
		}
		if rerr := sn.Remove(ctx, key); rerr != nil {
			closeConn()
			return fmt.Errorf("seed version %s of project %s: a snapshot of another input is there and was not removed: %w", key, p.name, rerr)
		}
	}
	closeConn()
	tar := overlayTarPath(cfg, p.name, n)
	if p.file.Path == "" {
		return usageError{fmt.Errorf("project %s declares no path", p.name)}
	}
	argv := []string{"run", "-config", cfg.path, "-commit", key, "--",
		"bash", "-euc", overlayExtract, "seed", tar, p.file.Path}
	cmd := sessionCommandContext(ctx, self, argv...)
	// The sandbox sees the tar through OVERLAY_LAND_TAR (isolation.go exposes
	// its directory read-only) and writes the path, which it already exposes.
	cmd.Env = append(scrubEnv(os.Environ()), configEnv+"="+cfg.path,
		"OVERLAY_LAND_PROJECT="+p.name, "OVERLAY_LAND_PATH="+p.file.Path, "OVERLAY_LAND_TAR="+tar)
	cmd.Stdout, cmd.Stderr = buildOutput, buildOutput
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("seed version %s of project %s from %s: %w", key, p.name, tar, err)
	}
	return writeAtomic(overlaySeededPath(cfg, p.name, n), []byte(strings.ToLower(sha256Hex)+"\n"))
}

// overlaySeededFrom reports whether version N's snapshot is proven to be
// SHA256HEX's tar: the marker the seed writes after its commit, read back.
func overlaySeededFrom(cfg *Config, name string, n int, sha256Hex string) bool {
	seeded, err := os.ReadFile(overlaySeededPath(cfg, name, n))
	return err == nil && strings.EqualFold(strings.TrimSpace(string(seeded)), sha256Hex)
}

// overlayUp is `up` for an overlay base: receive the client's tar (its declared
// length and sha256 checked before anything is recorded), refuse it unless its
// members are what a base takes, and make it a version - a no-op when the hash
// is the current version's. Unlike a git up it names no repository and moves no
// published line.
func overlayUp(ctx context.Context, cfg *Config, fileFD, tarFD int, declared int64, hash string) (err error) {
	if _, err := projectsDir(cfg); err != nil {
		return err
	}
	file := os.NewFile(uintptr(fileFD), "project-file")
	data, err := io.ReadAll(io.LimitReader(file, maxRequest+1))
	file.Close()
	if err != nil {
		return fmt.Errorf("up: read the project file: %w", err)
	}
	if len(data) > maxRequest {
		return usageError{fmt.Errorf("up: project file larger than %d bytes", maxRequest)}
	}
	spec, err := parseProjectFile(cfg, data)
	if err != nil {
		return err
	}
	if err := preparePath(spec.Path); err != nil {
		return err
	}
	p := &project{name: spec.Project, cfg: cfg, file: spec}
	// The tar is received before the project is locked: the client's stream can
	// be slow, and nothing of it is recorded until both checks pass.
	if err := os.MkdirAll(overlayBaseDir(cfg, spec.Project), 0700); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(overlayBaseDir(cfg, spec.Project), ".incoming-")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	err = receiveOverlayTar(cfg, tarFD, declared, hash, tmp)
	// The request's tar descriptor is this process's once it is read to its end.
	unix.Close(tarFD)
	if err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := validateOverlayTar(tmp.Name()); err != nil {
		return err
	}
	lock, err := upLock(cfg, spec.Project, "bringing up")
	if err != nil {
		return err
	}
	defer lock.Close()
	state, err := stateLock(cfg, spec.Project, unix.LOCK_EX)
	if err != nil {
		return err
	}
	defer state.Close()
	old, oldErr := loadProject(cfg, spec.Project)
	if oldErr != nil && !errors.Is(oldErr, os.ErrNotExist) {
		// A record that will not read is not an absent base: bringing one up
		// over it would overwrite what is there with a fresh identity.
		return fmt.Errorf("project %s: read its record: %w", spec.Project, oldErr)
	}
	if oldErr == nil && old.state.Kind != "" && old.state.Kind != overlayKindName {
		return usageError{fmt.Errorf("project %s is a %s base; up -kind overlay does not convert a base of another kind", spec.Project, old.state.Kind)}
	}
	v, err := loadOverlayVersions(cfg, spec.Project)
	if err != nil {
		return err
	}
	if n, noop := nextOverlayVersion(v, hash); noop {
		fmt.Fprintf(clientStdout, "project %s is up to date (version %d, sha256 %s)\n", p.name, n, hash)
		return nil
	}
	owner := 0
	epoch := 1
	if oldErr == nil {
		owner, epoch = old.state.Owner, old.state.Epoch
	} else if uid, client := peerUID(); client {
		owner = uid
	}
	p.state = projectState{File: string(data), Epoch: epoch, Down: false, Owner: owner, Kind: overlayKindName}
	n := len(v.Versions) + 1
	key := overlayVersionKey(p, n)
	tar := overlayTarPath(cfg, p.name, n)
	// The record (identity and kind) first, then the tar, then the seed, then
	// the version: a version is recorded only when its source and its snapshot
	// are both there.
	if err := p.saveState(); err != nil {
		return err
	}
	killPoint("overlay-record")
	if err := os.Rename(tmp.Name(), tar); err != nil {
		return err
	}
	killPoint("overlay-tar")
	// A version is a snapshot of its own, so an update needs no parent: after a
	// store loss it seeds from its tar alone, and the versions a folder still
	// references come back through the restore (overlayReseed).
	if err := overlaySeed(ctx, cfg, p, key, n, strings.ToLower(hash)); err != nil {
		// This attempt's version goes and the record goes back to what it was:
		// a failed update leaves the base as it found it.
		_ = os.Remove(tar)
		_ = os.Remove(overlaySeededPath(cfg, p.name, n))
		if old != nil {
			if rerr := old.saveState(); rerr != nil {
				return fmt.Errorf("%w; and the previous record could not be restored: %v", err, rerr)
			}
		} else if rerr := os.Remove(p.recordPath()); rerr != nil && !errors.Is(rerr, os.ErrNotExist) {
			return fmt.Errorf("%w; and the record of this attempt could not be removed: %v", err, rerr)
		}
		return err
	}
	killPoint("overlay-seeded")
	v.Versions = append(v.Versions, overlayVersion{Key: key})
	v.Versions[len(v.Versions)-1] = overlayVersion{N: n, Key: key, SHA256: strings.ToLower(hash), Bytes: declared}
	if err := saveOverlayVersions(cfg, p.name, v); err != nil {
		return err
	}
	killPoint("overlay-version")
	fmt.Fprintf(clientStdout, "project %s is up (version %d, sha256 %s)\n", p.name, n, strings.ToLower(hash))
	return nil
}

// overlayPinned is the versions a folder of the base references: a folder's
// record names the version it was created on, opaque to its kind, and that
// version - and its tar - stay while the folder lives.
func overlayPinned(cfg *Config, name string) (map[string]bool, error) {
	referenced := map[string]bool{}
	for _, id := range projectFolders(cfg, name) {
		// projectFolders names a create journal "ID (being created)"; the id
		// is the first field, and its folder is a reference too.
		r, err := loadFolder(cfg, strings.Fields(id)[0])
		if err != nil || r == nil {
			continue
		}
		if r.Project != name || r.Kind != overlayKindName || r.Generation == "" {
			continue
		}
		referenced[r.Generation] = true
	}
	return referenced, nil
}

// overlayReseed re-seeds the versions the base references from their own tars
// after a store loss: the current version and every version a folder of the
// base was created on. Each is seeded as a snapshot of its own (overlaySeed),
// so what comes back is the tar the client sent, not a layer of it; a version
// nothing references is not restored - its tar is what a sweep may reclaim, and
// nothing can be sitting on a snapshot that is gone. The tars are the source:
// one that is missing is named rather than papered over. overlaySeed leaves a
// snapshot that survived alone, so a partial loss only costs the versions that
// went.
func overlayReseed(ctx context.Context, cfg *Config, p *project) error {
	v, err := loadOverlayVersions(cfg, p.name)
	if err != nil {
		return err
	}
	pinned, err := overlayPinned(cfg, p.name)
	if err != nil {
		return err
	}
	cur := v.current()
	for _, ver := range v.Versions {
		if !pinned[ver.Key] && (cur == nil || ver.Key != cur.Key) {
			continue
		}
		if _, err := os.Stat(overlayTarPath(cfg, p.name, ver.N)); err != nil {
			return fmt.Errorf("project %s: re-seed version %d: its tar %s: %w", p.name, ver.N, overlayTarPath(cfg, p.name, ver.N), err)
		}
		if err := overlaySeed(ctx, cfg, p, ver.Key, ver.N, ver.SHA256); err != nil {
			return err
		}
	}
	return nil
}

// overlayPurgePaths is what an overlay base's purge removes: its versions and
// tars, beside the project record and the paths every kind shares. The
// canonical repository and mirrors of the git kind do not exist here.
func (overlayBase) PurgePaths(cfg *Config, p *project) []string {
	return []string{p.recordPath(), overlayBaseDir(cfg, p.name), claimPath(cfg, p.name),
		cfg.shadowRepo(p.name), cfg.shadowRepo(p.name) + ".lock", cfg.folderPrivate(p.name)}
}
