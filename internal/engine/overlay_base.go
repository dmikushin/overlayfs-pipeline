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
	"strconv"
	"strings"
	"time"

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

// Two maximum-sized transfers fit in the archive budget so an update can
// coexist with its previous full archive. Independently bound the number of
// archive directories and payload files, including interrupted staging files.
const (
	overlayArchiveByteLimit  = 2 * maxSpoolBytes
	overlayArchiveEntryLimit = 4096
)

const (
	overlayStagePrefix = ".overlay-stage-"
	// A nonnumeric suffix keeps leased stages out of sweepAtomicTemps.
	overlayStageSuffix = ".upload"
)

func isOverlayStage(name string) bool {
	return strings.HasPrefix(name, overlayStagePrefix) && strings.HasSuffix(name, overlayStageSuffix)
}

func stageOverlayArchive(cfg *Config, declared, byteLimit int64, entryLimit int) (*os.File, error) {
	lock, err := admitOverlayArchive(cfg, declared, byteLimit, entryLimit)
	if err != nil {
		return nil, err
	}
	defer lock.Close()
	f, err := os.CreateTemp(cfg.Projects, overlayStagePrefix+"*"+overlayStageSuffix)
	if err != nil {
		return nil, err
	}
	// Keep a lease on this name until publication or cleanup. The logical
	// size is the full reservation even while reception is incomplete.
	err = unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB)
	if err == nil {
		err = f.Truncate(declared)
	}
	if err != nil {
		_ = os.Remove(f.Name())
		f.Close()
		return nil, fmt.Errorf("overlay create: reserve archive staging: %w", err)
	}
	return f, nil
}

// Called under the admission lock: no stage can appear without its flock.
func reapOverlayStages(dir string) error {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		if !isOverlayStage(entry.Name()) || !entry.Type().IsRegular() {
			continue
		}
		path := filepath.Join(dir, entry.Name())
		fd, err := unix.Open(path, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return err
		}
		err = unix.Flock(fd, unix.LOCK_EX|unix.LOCK_NB)
		if err == nil {
			err = os.Remove(path)
		} else if errors.Is(err, unix.EWOULDBLOCK) {
			err = nil
		}
		unix.Close(fd)
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("overlay: reclaim staging file %s: %w", path, err)
		}
	}
	return nil
}

func admitOverlayArchive(cfg *Config, declared, byteLimit int64, entryLimit int) (*os.File, error) {
	lock, err := lockFile(cfg, "overlay-archives.lock", unix.LOCK_EX, cfg.lockTimeout(), "overlay archive admission")
	if err != nil {
		return nil, err
	}
	if err := reapOverlayStages(cfg.Projects); err != nil {
		lock.Close()
		return nil, err
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, declared, byteLimit, entryLimit); err != nil {
		lock.Close()
		return nil, err
	}
	return lock, nil
}

// Serialize the stage-to-base move with accounting, so a scan cannot miss a
// file that moves between the two directories. This never waits on a base.
func publishOverlayArchive(cfg *Config, name, stage, tar string) error {
	lock, err := lockFile(cfg, "overlay-archives.lock", unix.LOCK_EX, cfg.lockTimeout(), "overlay archive publication")
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := os.MkdirAll(overlayBaseDir(cfg, name), 0700); err != nil {
		return err
	}
	return os.Rename(stage, tar)
}

func checkOverlayArchiveBudget(dir string, declared, byteLimit int64, entryLimit int) error {
	byteRefusal := refusal{fmt.Errorf("overlay create: the declared %d bytes exceed the remaining overlay archive byte budget under %s (limit %d bytes)", declared, dir, byteLimit)}
	entryRefusal := refusal{fmt.Errorf("overlay create: the overlay archive entry budget under %s is exhausted (limit %d directories and payload files)", dir, entryLimit)}
	if declared <= 0 || declared > byteLimit {
		return byteRefusal
	}
	remaining := byteLimit - declared
	// Reserve a base directory and a staged payload (renamed in place when
	// published). Charge both even for an update or a same-input retry.
	entriesLeft := entryLimit - 2
	if entriesLeft < 0 {
		return entryRefusal
	}
	bases, err := os.Open(dir)
	if err != nil {
		return fmt.Errorf("overlay create: scan archive storage %s: %w", dir, err)
	}
	defer bases.Close()
	for {
		batch, readErr := bases.ReadDir(128)
		if readErr != nil && readErr != io.EOF {
			return fmt.Errorf("overlay create: read archive storage %s: %w", dir, readErr)
		}
		for _, base := range batch {
			if isOverlayStage(base.Name()) {
				info, err := base.Info()
				if errors.Is(err, os.ErrNotExist) {
					continue // an uploader finished cleaning up its stage
				}
				if err != nil {
					return err
				}
				if !info.Mode().IsRegular() {
					return fmt.Errorf("overlay create: staging entry %s is not a regular file", base.Name())
				}
				if info.Size() > remaining {
					return byteRefusal
				}
				remaining -= info.Size()
				entriesLeft -= 2 // stage plus its reserved base directory
				if entriesLeft < 0 {
					return entryRefusal
				}
				continue
			}
			name, ok := strings.CutSuffix(base.Name(), ".overlay")
			if !ok || !projectName.MatchString(name) {
				continue
			}
			path := filepath.Join(dir, base.Name())
			if !base.IsDir() {
				return fmt.Errorf("overlay create: archive storage %s is not a directory", path)
			}
			entriesLeft--
			if entriesLeft < 0 {
				return entryRefusal
			}
			if err := func() error {
				files, err := os.Open(path)
				if errors.Is(err, os.ErrNotExist) {
					return nil // a concurrent purge only removes capacity
				}
				if err != nil {
					return fmt.Errorf("overlay create: scan archive directory %s: %w", path, err)
				}
				defer files.Close()
				for {
					batch, readErr := files.ReadDir(128)
					if readErr != nil && readErr != io.EOF {
						return fmt.Errorf("overlay create: read archive directory %s: %w", path, readErr)
					}
					for _, file := range batch {
						if !strings.HasSuffix(file.Name(), ".tar") && !strings.HasPrefix(file.Name(), ".incoming-") {
							continue
						}
						info, err := file.Info()
						if errors.Is(err, os.ErrNotExist) {
							continue // concurrent removal can only decrease usage
						}
						if err != nil {
							return fmt.Errorf("overlay create: account for archive %s/%s: %w", path, file.Name(), err)
						}
						if !info.Mode().IsRegular() {
							return fmt.Errorf("overlay create: archive %s/%s is not a regular file", path, file.Name())
						}
						if info.Size() > remaining {
							return byteRefusal
						}
						remaining -= info.Size()
						entriesLeft--
						if entriesLeft < 0 {
							return entryRefusal
						}
					}
					if readErr == io.EOF {
						return nil
					}
				}
			}(); err != nil {
				return err
			}
		}
		if readErr == io.EOF {
			return nil
		}
	}
}

// validateOverlayDeclaration rejects invalid transfers before taking archive capacity.
func validateOverlayDeclaration(declared int64, sha256Hex string) error {
	if declared <= 0 || len(sha256Hex) != 2*sha256.Size {
		return usageError{errors.New("overlay create: the request must declare the tar's byte count and its sha256")}
	}
	if declared > maxSpoolBytes {
		return usageError{fmt.Errorf("overlay create: the tar declares %d bytes, more than the %d a request may carry", declared, int64(maxSpoolBytes))}
	}
	if _, err := hex.DecodeString(sha256Hex); err != nil {
		return usageError{errors.New("overlay create: the tar's sha256 must be hexadecimal")}
	}
	return nil
}

func receiveOverlayTar(cfg *Config, fd int, declared int64, sha256Hex string, dst *os.File) error {
	if err := validateOverlayDeclaration(declared, sha256Hex); err != nil {
		return err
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
func (overlayBase) Generation(ctx context.Context, p *project, records map[string]Info) (string, error) {
	v, err := loadOverlayVersions(p.cfg, p.name)
	if err != nil {
		return "", err
	}
	cur := v.current()
	if cur == nil {
		return "", nil
	}
	if info, ok := records[cur.Key]; ok && info.Kind == KindCommitted {
		return cur.Key, nil
	}
	return "", nil
}

// Roots is the current version plus every version a folder record of this base
// references: an overlay folder keeps the lowers it was created on, so the
// version it was seeded from is not collectable while the folder lives. A
// folder names that version in its Generation (opaque to the folder kind) and
// the folders of the base are its record's project, of the overlay kind.
func (overlayBase) Roots(ctx context.Context, p *project, records map[string]Info) ([]string, error) {
	v, err := loadOverlayVersions(p.cfg, p.name)
	if err != nil {
		return nil, err
	}
	referenced, err := overlayPinned(p.cfg, p.name)
	if err != nil {
		// A corrupted folder record may not identify its base. Keep this
		// overlay's snapshots without blocking sweep of unrelated kinds.
		logger.Warn("overlay sweep: keeping snapshots because folder pins could not be read", "project", p.name, "error", err)
		var roots []string
		prefix := p.name + "."
		for key, info := range records {
			if info.Kind == KindCommitted && strings.HasPrefix(strings.TrimPrefix(key, "flat-"), prefix) {
				roots = append(roots, key)
			}
		}
		return roots, nil
	}
	// A version the store no longer has is no root: planSweep refuses a missing
	// root rather than letting the sweep proceed on an empty one, and after a
	// store loss there is nothing there to protect until the restore re-seeds it.
	var roots []string
	for _, ver := range v.Versions {
		if info, ok := records[ver.Key]; !ok || info.Kind != KindCommitted {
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
func (b overlayBase) WarmSize(ctx context.Context, p *project, records map[string]Info) uint64 {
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
//
// "Kept as the tar holds them" is done here, not left to tar: a non-root
// extraction creates each member 0777 & ~umask and restores header bits only
// when the owner may chmod (GNU tar: "could not change access and modification
// times"), so under the service's umask 0027 a 0644 member lands 0640
// (ruling R15, measured). Each member is chmod'ed to its header mode
// explicitly; the mode comes from the archive, applied after every extract,
// so a directory, a regular file or a symlink is covered by the one rule.
// The listing is read in this shell (while, not piped into a subshell), so a
// failed chmod is the script's failure.
//
// The listing is read with --quoting-style=escape, and that changes the bytes
// of a member's name, so its first byte decides which of three shapes a line
// has (measured on GNU tar 1.35): the name is written as one or three octal
// digits per byte (a space "\040", a backslash "\\", a newline "\012"; a
// tab, a quote, a non-ASCII byte and every other control byte likewise), a
// symlink's line ends with " -> TARGET" - its target printed plain, so a
// plain " -> " in it would be taken for the separator - and a directory's
// name ends with "/" that the extraction never takes for a part of a name.
// The line is split at the first " -> " and read as five fields then
// (mode owner size date time NAME, the name to the end of the line, which may
// be empty); the name is decoded the way the quoting encoded it. Handing the
// undecoded name to chmod is what a space or an arrow in it breaks: the
// symlink "abs -> /etc/hostname" is chmod'ed as a file of that name
// (gap: a symlink's mode is 0777 and is not set by this pass).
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
tar --list --verbose --quoting-style=escape --file "$1" | while read -r line; do
	if [ "${line%% *}" = h ]; then
		continue # a hard link's mode is the worker's dash; the file it links has one
	fi
	case $line in
	*' -> '*)
		set -f
		set -- ${line%% -> *}
		set +f
		member=
		;;
	*)
		set -f
		set -- ${line% *}
		set +f
		case $line in
		*' ') member= ;;
		*) member=${line##* } ;;
		esac
		;;
	esac
	decoded=
	while [ -n "$member" ]; do
		case $member in
		\\*)
			member=${member#\\}
			set -f
			set -- ${member%%[!0-7]*}
			set +f
			if [ $# -eq 3 ]; then
				digits=$1
				member=${member#???}
				printf -v byte "\\$digits"
				decoded=$decoded$byte
				continue
			fi
			decoded=$decoded\\
			;;
		esac
		decoded=$decoded${member:0:1}
		member=${member:1}
	done
	chmod -- "${line:1:9}" "$2/$decoded"
done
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
	if cur := v.current(); cur != nil {
		return cur.N + 1, false
	}
	return 1, false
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
// whose content is the killed attempt's. overlaySeedWith is the same with the
// extraction named by EXTRACT (nil: overlayExtractRun), so a test can make the
// extraction fail; overlaySeed is the production call.
func overlaySeed(ctx context.Context, cfg *Config, p *project, key string, n int, sha256Hex string) error {
	return overlaySeedWith(ctx, cfg, p, key, n, sha256Hex, nil)
}

func overlaySeedWith(ctx context.Context, cfg *Config, p *project, key string, n int, sha256Hex string, extract extractFn) error {
	self, err := engineBin()
	if err != nil {
		return err
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return err
	}
	info, statErr := sn.Stat(ctx, key)
	if statErr == nil && info.Kind == KindCommitted {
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
	if extract == nil {
		extract = overlayExtractRun
	}
	if err := extract(ctx, self, cfg, p, key, tar); err != nil {
		return fmt.Errorf("seed version %s of project %s from %s: %w", key, p.name, tar, err)
	}
	return writeAtomic(overlaySeededPath(cfg, p.name, n), []byte(strings.ToLower(sha256Hex)+"\n"))
}

// extractFn runs the seed's extraction of TAR into P's path as snapshot KEY's
// run -commit (overlayExtractRun); an error is the seed's failure.
type extractFn func(ctx context.Context, self string, cfg *Config, p *project, key, tar string) error

// overlayExtractRun is the extraction overlaySeed runs: the engine binary itself
// as `run -commit KEY` over overlayExtract, the script given the tar and the
// project path. SELF is the binary overlaySeed resolved (engineBin).
func overlayExtractRun(ctx context.Context, self string, cfg *Config, p *project, key, tar string) error {
	argv := []string{"run", "-config", cfg.path, "-commit", key, "--",
		"bash", "-euc", overlayExtract, "seed", tar, p.file.Path}
	cmd := sessionCommandContext(ctx, self, argv...)
	// The sandbox sees the tar through OVERLAY_LAND_TAR (isolation.go exposes
	// its directory read-only) and writes the path, which it already exposes.
	cmd.Env = append(scrubEnv(os.Environ()), configEnv+"="+cfg.path,
		"OVERLAY_LAND_PROJECT="+p.name, "OVERLAY_LAND_PATH="+p.file.Path, "OVERLAY_LAND_TAR="+tar)
	cmd.Stdout, cmd.Stderr = buildOutput, buildOutput
	return cmd.Run()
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
func overlayUp(ctx context.Context, cfg *Config, fileFD, tarFD int, declared int64, hash string, seed func(context.Context, *Config, *project, string, int, string) error) (err error) {
	defer func() {
		if tarFD >= 0 {
			_ = unix.Close(tarFD)
		}
	}()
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
	if err := validateOverlayDeclaration(declared, hash); err != nil {
		return err
	}
	// A slow upload must not hold the base lock (0f06683). Stage and reserve
	// capacity outside the base directory so down/purge can run meanwhile.
	tmp, err := stageOverlayArchive(cfg, declared, overlayArchiveByteLimit, overlayArchiveEntryLimit)
	if err != nil {
		return err
	}
	defer tmp.Close()
	defer os.Remove(tmp.Name())
	err = receiveOverlayTar(cfg, tarFD, declared, hash, tmp)
	_ = unix.Close(tarFD)
	tarFD = -1
	if err != nil {
		return err
	}
	if err := validateOverlayTar(tmp.Name()); err != nil {
		return err
	}
	lock, err := upLockWithin(cfg, spec.Project, "bringing up", cfg.lockTimeout())
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := runPurge(cfg, spec.Project); err != nil {
		return err
	}
	p := &project{name: spec.Project, cfg: cfg, file: spec}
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
	n, noop := nextOverlayVersion(v, hash)
	if noop {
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
	if n <= 0 {
		return fmt.Errorf("project %s: overlay version number exhausted", p.name)
	}
	key := overlayVersionKey(p, n)
	// runBuild releases its lease on return. Keep this version pinned until
	// the durable registry names it as a sweep root.
	pin, err := acquireLease(cfg, key, unix.LOCK_SH)
	if err != nil {
		return fmt.Errorf("pin overlay version %q until publication: %w", key, err)
	}
	defer pin.Close()
	tar := overlayTarPath(cfg, p.name, n)
	// The record (identity and kind) first, then the tar, then the seed, then
	// the version: a version is recorded only when its source and its snapshot
	// are both there.
	if err := preparePath(spec.Path); err != nil {
		return err
	}
	if err := p.saveState(); err != nil {
		return err
	}
	killPoint("overlay-record")
	if err := publishOverlayArchive(cfg, p.name, tmp.Name(), tar); err != nil {
		return err
	}
	killPoint("overlay-tar")
	// A version is a snapshot of its own, so an update needs no parent: after a
	// store loss it seeds from its tar alone, and the versions a folder still
	// references come back through the restore (overlayReseed).
	if err := seed(ctx, cfg, p, key, n, strings.ToLower(hash)); err != nil {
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

// reclaimOverlayArchives runs after sweep releases maintenance, so the up lock
// cannot deadlock with a seed or folder create taking shared maintenance.
func reclaimOverlayArchives(ctx context.Context, cfg *Config, sn Snapshotter) error {
	if cfg.Projects == "" {
		return nil
	}
	projects, _, err := loadProjectsForPass(cfg, "overlay archive reclamation")
	if err != nil {
		return err
	}
	var failures []error
	for _, p := range projects {
		if p.state.Kind != overlayKindName {
			continue
		}
		if err := ctx.Err(); err != nil {
			return err
		}
		lock, err := upLock(cfg, p.name, "reclaiming overlay archives")
		if err != nil {
			var busy refusal
			if errors.As(err, &busy) {
				continue
			}
			failures = append(failures, err)
			continue
		}
		err = reclaimOverlayBase(ctx, cfg, sn, p.name)
		lock.Close()
		if err != nil {
			failures = append(failures, fmt.Errorf("project %s: reclaim overlay archives: %w", p.name, err))
		}
	}
	return errors.Join(failures...)
}

// Caller holds the base's up lock, shared with import, restore, purge and
// overlay folder generation selection. Retire the registry entry before its
// files; the orphan scan can finish an interrupted unlink on the next pass.
func reclaimOverlayBase(ctx context.Context, cfg *Config, sn Snapshotter, name string) error {
	p, err := loadProject(cfg, name)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil || p.state.Kind != overlayKindName {
		return err
	}
	pins, err := overlayPinned(cfg, name)
	if err != nil {
		return err
	}
	v, err := loadOverlayVersions(cfg, name)
	if err != nil {
		return err
	}
	cur := v.current()
	retained := make(map[int]bool, len(v.Versions))
	kept := make([]overlayVersion, 0, len(v.Versions))
	last := 0
	for _, ver := range v.Versions {
		if ver.N <= last || ver.Key != overlayVersionKey(p, ver.N) {
			return fmt.Errorf("project %s: invalid overlay version %d", name, ver.N)
		}
		last = ver.N
		if ver.N != cur.N && !pins[ver.Key] {
			_, err := sn.Stat(ctx, ver.Key)
			if isNotFound(err) {
				continue
			}
			if err != nil {
				return err
			}
		}
		kept = append(kept, ver)
	}
	if len(kept) != len(v.Versions) {
		if err := saveOverlayVersions(cfg, name, &overlayVersions{Versions: kept}); err != nil {
			return err
		}
	}
	clear(retained)
	for _, ver := range kept {
		retained[ver.N] = true
	}
	dir := overlayBaseDir(cfg, name)
	entries, err := os.ReadDir(dir)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	for _, entry := range entries {
		// Uploads now stage in Projects, never in this directory. A stage
		// left by an older process is not a recovery input.
		if entry.Type().IsRegular() && strings.HasPrefix(entry.Name(), ".incoming-") {
			if err := os.Remove(filepath.Join(dir, entry.Name())); err != nil && !errors.Is(err, os.ErrNotExist) {
				return err
			}
			continue
		}
		stem, ok := strings.CutSuffix(entry.Name(), ".tar")
		if !ok {
			stem, ok = strings.CutSuffix(entry.Name(), ".seeded")
		}
		n, parseErr := strconv.Atoi(stem)
		if !ok || parseErr != nil || n <= 0 || strconv.Itoa(n) != stem || retained[n] || !entry.Type().IsRegular() {
			continue
		}
		key := overlayVersionKey(p, n)
		if pins[key] {
			continue
		}
		_, err := sn.Stat(ctx, key)
		if err == nil {
			continue
		}
		if !isNotFound(err) {
			return err
		}
		if err := os.Remove(filepath.Join(dir, entry.Name())); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	return nil
}

// overlayPinned is the versions a folder of the base references: a folder's
// record names the version it was created on, opaque to its kind, and that
// version - and its tar - stay while the folder lives.
func overlayPinned(cfg *Config, name string) (map[string]bool, error) {
	referenced := map[string]bool{}
	dir := cfg.folderStateDir()
	entries, err := os.ReadDir(dir)
	if errors.Is(err, os.ErrNotExist) {
		return referenced, nil
	}
	if err != nil {
		return nil, err
	}
	for _, entry := range entries {
		switch filepath.Ext(entry.Name()) {
		case ".json", ".create", ".remove":
		default:
			continue
		}
		path := filepath.Join(dir, entry.Name())
		data, err := os.ReadFile(path)
		if errors.Is(err, os.ErrNotExist) {
			continue // a release or recovery removed the record
		}
		if err != nil {
			return nil, fmt.Errorf("overlay: read folder pin %s: %w", path, err)
		}
		var r folderRecord
		if err := json.Unmarshal(data, &r); err != nil {
			return nil, fmt.Errorf("overlay: parse folder pin %s: %w", path, err)
		}
		if r.Project == name && r.Kind == overlayKindName && r.Generation != "" {
			referenced[r.Generation] = true
		}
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
	return overlayReseedWith(ctx, cfg, p, overlaySeed)
}

func overlayReseedWith(ctx context.Context, cfg *Config, p *project, seed func(context.Context, *Config, *project, string, int, string) error) error {
	v, err := loadOverlayVersions(cfg, p.name)
	if err != nil {
		return err
	}
	pinned, pinErr := overlayPinned(cfg, p.name)
	if pinErr != nil {
		logger.Warn("overlay recovery: restoring all registered versions because folder pins could not be read", "project", p.name, "error", pinErr)
	}
	cur := v.current()
	for _, ver := range v.Versions {
		if pinErr == nil && !pinned[ver.Key] && (cur == nil || ver.Key != cur.Key) {
			continue
		}
		if _, err := os.Stat(overlayTarPath(cfg, p.name, ver.N)); err != nil {
			return fmt.Errorf("project %s: re-seed version %d: its tar %s: %w", p.name, ver.N, overlayTarPath(cfg, p.name, ver.N), err)
		}
		if err := seed(ctx, cfg, p, ver.Key, ver.N, ver.SHA256); err != nil {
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
