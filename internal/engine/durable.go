package engine

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"syscall"

	"golang.org/x/sys/unix"
)

// gitFsync is core.fsync of every repository the engine creates or owns:
// without it git (2.55 measured with strace) makes no fsync for update-ref
// or commit-tree, so a published line can be lost or corrupted when the
// host resets uncleanly. Component names as git 2.55 accepts them.
const gitFsync = "reference,loose-object,pack"

// gitFsyncCovers reports whether a core.fsync value covers references,
// loose objects and packs (directly or through an aggregate).
func gitFsyncCovers(value string) bool {
	set := map[string]bool{}
	for _, c := range strings.Split(value, ",") {
		c = strings.TrimSpace(c)
		switch c {
		case "all", "committed":
			set["reference"], set["loose-object"], set["pack"] = true, true, true
		case "objects", "added":
			set["loose-object"], set["pack"] = true, true
		case "derived-metadata":
		default:
			set[c] = true
		}
	}
	return set["reference"] && set["loose-object"] && set["pack"]
}

// repoHasFsync reads the repository's own core.fsync (the repository's
// config file only: the service's global config is not relied upon).
func repoHasFsync(repo string) bool {
	cmd := exec.Command("git", "config", "--file", filepath.Join(repo, "config"), "--get", "core.fsync")
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	out, err := cmd.Output()
	return err == nil && gitFsyncCovers(strings.TrimSpace(string(out)))
}

// setGitFsync writes core.fsync into the repository's config.
func setGitFsync(repo string) error {
	cmd := exec.Command("git", "config", "--file", filepath.Join(repo, "config"), "core.fsync", gitFsync)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	if out, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("set core.fsync=%s in %s: %w: %s", gitFsync, repo, err, strings.TrimSpace(string(out)))
	}
	return nil
}

// engineRepos lists the repositories the engine owns under its projects
// directory: canonical <name>.git and the submodule mirrors under
// <name>.modules (exec's private repositories are short-lived and get the
// setting when created).
func engineRepos(cfg *Config) []string {
	if cfg.Projects == "" {
		return nil
	}
	repos, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.git"))
	modules, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.modules"))
	for _, top := range modules {
		_ = filepath.WalkDir(top, func(dir string, d os.DirEntry, err error) error {
			if err != nil || !d.IsDir() || !strings.HasSuffix(dir, ".git") {
				return nil
			}
			repos = append(repos, dir)
			return filepath.SkipDir
		})
	}
	var kept []string
	for _, repo := range repos {
		if info, err := os.Stat(filepath.Join(repo, "config")); err == nil && info.Mode().IsRegular() {
			kept = append(kept, repo)
		}
	}
	slices.Sort(kept)
	return kept
}

// reposWithoutFsync lists the engine's repositories whose core.fsync does
// not cover references, loose objects and packs.
func reposWithoutFsync(cfg *Config) []string {
	var missing []string
	for _, repo := range engineRepos(cfg) {
		if !repoHasFsync(repo) {
			missing = append(missing, repo)
		}
	}
	return missing
}

// enforceGitFsync sets core.fsync in every engine repository that lacks it;
// it runs at daemon start and every maintenance period.
func enforceGitFsync(cfg *Config) {
	for _, repo := range reposWithoutFsync(cfg) {
		if err := setGitFsync(repo); err != nil {
			logger.Error("durability: repository without core.fsync not repaired; retried next period", "repo", repo, "error", err)
			continue
		}
		logger.Warn("durability: core.fsync was missing and is now set", "repo", repo, "core.fsync", gitFsync)
	}
}

// fsyncRef flushes a loose ref file and its directory after update-ref (git
// fsyncs the lock file it renames, not the directory that records the
// rename). A ref that is not loose (packed) needs no extra flush: packed-refs
// is written by git with core.fsync=reference.
func fsyncRef(repo, ref string) error {
	path := filepath.Join(repo, filepath.FromSlash(ref))
	for _, p := range []string{path, filepath.Dir(path)} {
		fd, err := unix.Open(p, unix.O_RDONLY|unix.O_CLOEXEC, 0)
		if errors.Is(err, unix.ENOENT) && p == path {
			continue
		}
		if err != nil {
			return fmt.Errorf("fsync %s: %w", p, err)
		}
		err = unix.Fsync(fd)
		unix.Close(fd)
		if err != nil {
			return fmt.Errorf("fsync %s: %w", p, err)
		}
	}
	return nil
}

// mountTarget is the mount point of the filesystem holding path, read from
// /proc/self/mountinfo by mount id.
func mountTarget(path string) (string, error) {
	var stx unix.Statx_t
	if err := unix.Statx(unix.AT_FDCWD, path, 0, unix.STATX_MNT_ID, &stx); err != nil {
		return "", err
	}
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return "", err
	}
	id := fmt.Sprint(stx.Mnt_id)
	for _, line := range strings.Split(string(data), "\n") {
		if fields := strings.Fields(line); len(fields) > 4 && fields[0] == id {
			return fields[4], nil
		}
	}
	return "", fmt.Errorf("mount id %s not found in /proc/self/mountinfo", id)
}

// quotaState is status's one-line account of the store's user quota (B9):
// "96 GiB" when a limit is enforced, otherwise why it is not.
func quotaState(cfg *Config) string {
	target, err := mountTarget(cfg.Root)
	if err != nil {
		return fmt.Sprintf("unknown, the mount of %s cannot be read: %v", cfg.Root, err)
	}
	enabled, err := mountHasQuota(cfg.Root)
	if err != nil {
		return fmt.Sprintf("unknown, the mount options of %s cannot be read: %v", target, err)
	}
	if !enabled {
		return fmt.Sprintf("not enforced, %s has no usrquota", target)
	}
	limit, _, err := userQuota(cfg.Root)
	if err != nil {
		return fmt.Sprintf("unknown, the user quota on %s cannot be read: %v", target, err)
	}
	if limit == 0 {
		return fmt.Sprintf("not enforced, no limit for uid %d on %s (the unit applies it with setquota at start)", os.Getuid(), target)
	}
	return fmt.Sprintf("%s GiB", strconv.FormatFloat(float64(limit)/(1<<30), 'f', -1, 64))
}

// checkQuotaMount is the B9 precondition provision.sh and the unit's
// ExecStartPre run: the filesystem holding the store must be mounted with
// usrquota, otherwise setquota fails (quietly, under the unit's "-") and
// every admission is refused with 75. It prints the fstab line that adds
// the option.
func checkQuotaMount(args []string) error {
	if len(args) != 1 {
		return usageError{errors.New("check-quota-mount PATH")}
	}
	path := args[0]
	enabled, err := mountHasQuota(path)
	if err != nil {
		return fmt.Errorf("check-quota-mount: read the mount options of %s: %w", path, err)
	}
	if enabled {
		return nil
	}
	line, err := fstabWithQuota(path)
	if err != nil {
		return fmt.Errorf("check-quota-mount: %s is not mounted with usrquota, and its fstab line cannot be derived: %w", path, err)
	}
	// Plain lines (not a log record): the journal and provision.sh's caller
	// read the fstab line as it is to be pasted.
	fmt.Fprintf(os.Stderr, "check-quota-mount: %s is not mounted with usrquota, so the service's quota cannot be applied (setquota fails) "+
		"and every build would be refused with 75; %s:\n%s\n", path, quotaRemedy(path, line), line)
	return exitStatus(1)
}

// quotaRemedy says how usrquota gets onto the mount of the fstab LINE. tmpfs
// cannot enable quota on remount (the kernel refuses: "tmpfs: Cannot enable
// quota on remount", activation rehearsal N3), so there the option must be
// among the ones it is mounted with.
func quotaRemedy(path, line string) string {
	if fields := strings.Fields(line); len(fields) > 2 && fields[2] == "tmpfs" {
		return fmt.Sprintf("tmpfs cannot enable usrquota by a remount (the kernel refuses), so it must be among the options %s is mounted with: "+
			"put this line in /etc/fstab (or the option in its mount unit's Options=); it takes effect at its next mount, for /dev/shm the next boot "+
			"(systemd itself mounts /dev/shm with usrquota when the kernel supports tmpfs quotas)", path)
	}
	return fmt.Sprintf("add this line to /etc/fstab and remount %s (mount -o remount %s)", path, path)
}

// fstabWithQuota renders the fstab line of the mount holding path with
// usrquota added to its options.
func fstabWithQuota(path string) (string, error) {
	var stx unix.Statx_t
	if err := unix.Statx(unix.AT_FDCWD, path, 0, unix.STATX_MNT_ID, &stx); err != nil {
		return "", err
	}
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return "", err
	}
	id := fmt.Sprint(stx.Mnt_id)
	for _, line := range strings.Split(string(data), "\n") {
		fields := strings.Fields(line)
		if len(fields) < 10 || fields[0] != id {
			continue
		}
		sep := slices.Index(fields[6:], "-")
		if sep < 0 || 6+sep+3 >= len(fields) {
			return "", fmt.Errorf("malformed mountinfo line %q", line)
		}
		fstype, source := fields[6+sep+1], fields[6+sep+2]
		var opts []string
		for _, opt := range strings.Split(fields[5]+","+fields[6+sep+3], ",") {
			if opt != "" && opt != "rw" && !slices.Contains(opts, opt) {
				opts = append(opts, opt)
			}
		}
		opts = append(opts, "usrquota")
		return fmt.Sprintf("%s %s %s %s 0 0", source, fields[4], fstype, strings.Join(opts, ",")), nil
	}
	return "", fmt.Errorf("mount id %s not found in /proc/self/mountinfo", id)
}
