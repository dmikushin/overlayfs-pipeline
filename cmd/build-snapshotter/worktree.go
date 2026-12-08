package main

// Worktree mode (COMPOSE-DESIGN.md, "Two modes in one service"): agents'
// development trees are fuse-overlayfs mounts that the CLIENT makes as itself
// (squash_to_uid/gid of the caller) over a chain of source layers the SERVICE
// owns: a flat base (export of a commit of the canonical repository) plus one
// delta layer per commit, each verified against `git ls-tree` before it is
// marked complete, and a registry of the worktrees using them, so gc removes
// only unused layers. The logic lives in worktree.py, installed next to the
// binary (taken over from overlay-worktree's `wt`); this file only wires it:
//
//	worktree ...   client side, never through the daemon: runs
//	               `worktree.py client ...` as the caller
//	wtchain ...    service side, a client command the daemon runs as the
//	               service: `worktree.py service ...` with the project's
//	               settings in the environment
import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

const peerUIDEnv = "BUILD_SNAPSHOTTER_PEER_UID"

var (
	worktreeName = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,63}\z`)
	chainID      = regexp.MustCompile(`^[0-9a-f]{16}$`)
	// Operations a client may request; extend (the published line's deltas),
	// gc -apply and compact are run by the daemon itself or an operator.
	wtchainClientOps = regexp.MustCompile(`^(info|ensure|register|unregister|release|list|gc|verify|rechain|switch|event|seen|stale|gitstate|gitread|gitinfo|shadow|shadowinfo|shadowget)$`)
	wtchainOps       = regexp.MustCompile(`^(info|ensure|register|unregister|release|list|gc|verify|extend|compact|dedup|rechain|switch|event|recover|seen|stale|gitstate|gitread|gitinfo|shadowgc|trashbytes|shadow|shadowinfo|shadowget)$`)
	// A client's worktree events the service records in its own log (the
	// record; the client's audit.jsonl is the user's copy).
	clientEvent = regexp.MustCompile(`^(trash-evicted|worktree-lost|trash-bytes|upper-bytes|discard-parked|discard-expired|discard-restored)$`)
	trashEntry  = regexp.MustCompile(`^[0-9]{1,24}-[0-9]{1,10}$`)
	// eventEntry: a trash entry, or "unregistered" with worktree-lost (the
	// owner's pass ended the registration: the service lists it as lost).
	eventEntry = regexp.MustCompile(`^([0-9]{1,24}-[0-9]{1,10}|unregistered)$`)
	// An absolute path without control characters or "..": where the
	// owner's reaper timer finds this worktree's upper.
	uppersPath = regexp.MustCompile(`^(/[^/\x00-\x1f]+)+$`)
	// op seen: the worktree names an owner pass found in -uppers, and why
	// the pass failed (then nothing is marked seen).
	seenNames   = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,63}(,[A-Za-z0-9][A-Za-z0-9._-]{0,63})*$`) // bounded by the 64 KiB request
	seenFailure = regexp.MustCompile(`^[ -~]{1,512}$`)
)

// worktreeNameProblem says why NAME cannot name a worktree ("" when it can).
// The daemon is the authority (red-team finding 7): an agent may call wtchain
// through the socket without the client. The client derives paths and refs
// from the name (<name>.orphan-*, <name>.reaping-PID, <name>.reaping.json,
// .<name>.lock, <name>.rechain, refs/heads/<name>, refs/worktree/<name>,
// refs/overlayfs-pipeline/lost/<name>/...): a name that looks like one of
// them, or that git refuses as a ref component, is refused. worktree.py's
// name_problem applies the same rules.
func worktreeNameProblem(name string) string {
	if !worktreeName.MatchString(name) {
		return "use [A-Za-z0-9._-], at most 64 characters, starting with a letter or digit"
	}
	for _, part := range []string{".orphan-", ".reaping", ".rechain"} {
		if strings.Contains(name, part) {
			return fmt.Sprintf("it contains %q, reserved for the reaper's own entries", part)
		}
	}
	// git check-ref-format(1) on refs/heads/<name>, for the characters the
	// pattern allows: no "..", no component ending ".lock" or ".".
	switch {
	case strings.HasSuffix(name, ".json"):
		return `it ends with ".json", reserved for journal files`
	case strings.Contains(name, ".."):
		return `".." is not a valid git ref (git check-ref-format)`
	case strings.HasSuffix(name, ".lock"):
		return `it ends with ".lock", not a valid git ref (git check-ref-format)`
	case strings.HasSuffix(name, "."):
		return `it ends with ".", not a valid git ref (git check-ref-format)`
	}
	return ""
}

// wtchainNameProblem: the name rules of one wtchain operation. With
// LEGACY (-legacy-name, the owner's ruling of 2026-12-08) an op that takes a
// worktree away (unregister) accepts a name an older client created that the
// rules now refuse, so its registration does not pin its chain forever; it
// still has to match the pattern (no separators, no leading dot). Every other
// op refuses such a name.
func wtchainNameProblem(op, name string, legacy bool) string {
	switch {
	case legacy && op != "unregister":
		return fmt.Sprintf("-legacy-name is accepted only with -op unregister, not %q", op)
	case legacy && name == "":
		return "-legacy-name needs -name"
	case name == "" && op == "release":
		return "-op release needs -name (the worktree whose held rechain registration is dropped)"
	case name == "":
		return ""
	case legacy:
		if !worktreeName.MatchString(name) {
			return fmt.Sprintf("invalid worktree name %q: use [A-Za-z0-9._-], at most 64 characters, starting with a letter or digit", name)
		}
		return ""
	}
	if why := worktreeNameProblem(name); why != "" {
		return fmt.Sprintf("invalid worktree name %q: %s", name, why)
	}
	return ""
}

// checkWtchainRequest: the socket's check of wtchain's -name (red-team finding 7).
func checkWtchainRequest(vals map[string]string, seen map[string]bool) error {
	if why := wtchainNameProblem(vals["op"], vals["name"], seen["legacy-name"]); why != "" {
		return fmt.Errorf("refused: %s", why)
	}
	return nil
}

func worktreeScript() (string, error) {
	self, err := os.Executable()
	if err != nil {
		return "", err
	}
	script := filepath.Join(filepath.Dir(self), "worktree.py")
	if _, err := os.Stat(script); err != nil {
		return "", fmt.Errorf("worktree.py is installed next to the binary: %w", err)
	}
	return script, nil
}

// worktreeClient replaces this process with the client side of worktree mode.
func worktreeClient(args []string) error {
	script, err := worktreeScript()
	if err != nil {
		return err
	}
	self, err := os.Executable()
	if err != nil {
		return err
	}
	commit, _ := releaseID()
	env := append(scrubEnv(os.Environ()), "BUILD_SNAPSHOTTER="+self, "OVERLAYFS_PIPELINE_RELEASE="+commit)
	return syscall.Exec("/usr/bin/python3", append([]string{"python3", script, "client"}, args...), env)
}

// wtchain runs one service-side operation of worktree mode as the service.
func wtchain(cfg *Config, name, op, base, wtName, chain string, apply, legacyName bool, event, bytes, entry, uppers, names, failed, at string) error {
	if !wtchainOps.MatchString(op) {
		return usageError{fmt.Errorf("wtchain: -op %q must match %s", op, wtchainOps)}
	}
	if why := wtchainNameProblem(op, wtName, legacyName); why != "" {
		return usageError{fmt.Errorf("wtchain: %s", why)}
	}
	if legacyName {
		logger.Warn("worktree legacy name accepted (-legacy-name)", "project", name, "op", op, "name", wtName,
			"peer_uid", os.Getenv(peerUIDEnv), "pid", os.Getpid(), "ppid", os.Getppid(), "cmdline", os.Args)
	}
	if op == "event" {
		if !clientEvent.MatchString(event) || wtName == "" {
			return usageError{fmt.Errorf("wtchain -op event needs -name and -event matching %s", clientEvent)}
		}
		uid := os.Getenv(peerUIDEnv)
		logger.Info("worktree client event", "project", name, "peer_uid", uid, "name", wtName, "event", event,
			"entry", entry, "bytes", bytes)
		if event == "worktree-lost" && entry == "unregistered" {
			// The service's list of lost worktrees (lossrecord's loss record
			// extended to worktrees): `worktree ls` lists each once its
			// registration is gone; kept 30 days.
			if err := recordWorktreeLost(cfg, name, uid, wtName); err != nil {
				return fmt.Errorf("wtchain: record the lost worktree %s: %w", wtName, err)
			}
		}
		if strings.HasPrefix(event, "discard-") {
			return recordDiscarded(cfg, name, uid, bytes)
		}
		if event != "trash-bytes" {
			return nil
		}
		// The trash bytes are also recorded per worktree by the service
		// (info and list return them): the one report of slices trash and
		// spaceloop.
		op = "trashbytes"
	}
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	if p.file.Worktree == nil {
		if op == "extend" || op == "compact" || op == "recover" || op == "gc" && apply {
			return nil // nothing to maintain for a project without worktree mode
		}
		return usageError{fmt.Errorf("project %s declares no worktree section", name)}
	}
	cmd, err := wtchainCommand(cfg, p, op, base, wtName, chain, apply, uppers, at, bytes)
	if err != nil {
		return err
	}
	if names != "" {
		cmd.Args = append(cmd.Args, "--names", names)
	}
	if failed != "" {
		cmd.Args = append(cmd.Args, "--failed", failed)
	}
	// R5: the FUSE mounts under the worktree root in every mount namespace.
	// The daemon's maintenance scans before it enters the request
	// supervisor (whose /proc shows only its own PID namespace) and passes
	// the file; an operator's direct call scans here. A client's request
	// gets none: worktree.py then knows only its own namespace's mounts and
	// treats that as incomplete.
	if os.Getenv(mountScanEnv) == "" && os.Getenv(peerUIDEnv) == "" {
		path, err := writeMountScan(filepath.Join(cfg.WorktreeLayers, name), p.file.Worktree.Root)
		if err != nil {
			return err
		}
		defer os.Remove(path)
		cmd.Env = append(cmd.Env, mountScanEnv+"="+path)
	}
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	logger.Info("worktree chain operation", "project", name, "op", op, "base", base, "name", wtName, "peer_uid", os.Getenv(peerUIDEnv))
	return cmd.Run()
}

// wtchainCommand is `worktree.py service OP` for project P with the
// project's settings in the environment (the last entry is WTP_PEER_UID).
func wtchainCommand(cfg *Config, p *project, op, base, wtName, chain string, apply bool, uppers, at, bytes string) (*exec.Cmd, error) {
	name, w := p.name, p.file.Worktree
	script, err := worktreeScript()
	if err != nil {
		return nil, err
	}
	uid := os.Getenv(peerUIDEnv)
	if uid == "" {
		uid = strconv.Itoa(os.Getuid()) // an operator's direct call
	}
	pid := os.Getenv(peerPIDEnv)
	if pid == "" {
		pid = strconv.Itoa(os.Getppid())
	}
	quota := uint64(0)
	if w.Quota != "" {
		quota, _ = parseSize(w.Quota)
	}
	shadowMax := uint64(0)
	if w.ShadowMaxBytes != "" {
		shadowMax, _ = parseSize(w.ShadowMaxBytes)
	}
	discardHours := ""
	if w.DiscardHours != nil {
		discardHours = strconv.FormatFloat(*w.DiscardHours, 'f', -1, 64)
	}
	lastSweep := ""
	if info, err := os.Stat(filepath.Join(cfg.State, "maintenance.stamp")); err == nil {
		lastSweep = strconv.FormatFloat(float64(info.ModTime().UnixNano())/1e9, 'f', 3, 64)
	}
	shadowWorktreeMax := uint64(0)
	if w.ShadowWorktreeMaxBytes != "" {
		shadowWorktreeMax, _ = parseSize(w.ShadowWorktreeMaxBytes)
	}
	trashMax := uint64(0)
	if w.TrashMaxBytes != "" {
		trashMax, _ = parseSize(w.TrashMaxBytes)
	}
	maxUpper := ""
	if w.MaxUpperBytes == "0" {
		maxUpper = "0"
	} else if w.MaxUpperBytes != "" {
		n, _ := parseSize(w.MaxUpperBytes)
		maxUpper = strconv.FormatUint(n, 10)
	}
	args := []string{script, "service", op}
	if uppers != "" && (!uppersPath.MatchString(uppers) || strings.Contains(uppers, "/../") || strings.HasSuffix(uppers, "/..")) {
		return nil, usageError{fmt.Errorf("wtchain: -uppers %q must be an absolute path", uppers)}
	}
	for _, kv := range [][2]string{{"--base", base}, {"--name", wtName}, {"--chain", chain}, {"--uppers", uppers}, {"--at", at}, {"--bytes", bytes}} {
		if kv[1] != "" {
			args = append(args, kv[0], kv[1])
		}
	}
	if apply {
		args = append(args, "--apply")
	}
	cmd := exec.Command("/usr/bin/python3", args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	cmd.Env = append(scrubEnv(os.Environ()), "WTP_PROJECT="+name, "WTP_REPO="+p.repo, "WTP_PRIVATE_REPO="+cfg.shadowRepo(name), "WTP_SHADOW_MAX_BYTES="+strconv.FormatUint(shadowMax, 10), "WTP_SHADOW_WORKTREE_MAX_BYTES="+strconv.FormatUint(shadowWorktreeMax, 10), "WTP_REF="+publishedRef,
		"WTP_LAYERS="+filepath.Join(cfg.WorktreeLayers, name), "WTP_ROOT="+w.Root, "WTP_NAME="+w.Name,
		"WTP_QUOTA="+strconv.FormatUint(quota, 10),
		"WTP_MIN_FREE="+strconv.FormatUint(cfg.MinFreeBytes, 10), "WTP_LOCK_TIMEOUT="+strconv.Itoa(cfg.LockTimeoutSeconds),
		"WTP_PRIVATE_LOCK_WAIT="+testHook("PRIVATE_LOCK_WAIT"),
		"WTP_IDLE_REAP_HOURS="+strconv.FormatFloat(w.idleReapHours(), 'f', -1, 64), "WTP_DURABLE_REFS="+jsonList(w.DurableRefs),
		"WTP_REAP_INTERVAL="+strconv.Itoa(cfg.worktreeReapInterval()), "WTP_TRASH_HOURS="+strconv.FormatFloat(w.TrashHours, 'f', -1, 64), "WTP_TRASH_MAX_BYTES="+strconv.FormatUint(trashMax, 10),
		"WTP_MAX_UPPER_BYTES="+maxUpper,
		"WTP_DISCARD_HOURS="+discardHours, "WTP_LAST_SWEEP="+lastSweep,
		"WTP_STORE_LOSSES_FILE="+lossJournalPath(cfg), "WTP_WORKTREES_LOST_FILE="+worktreesLostPath(cfg), "WTP_PROJECT_STATE="+readTrim(runtimeStatePath(cfg, name)),
		// Test builds only: the free space worktree admission and import
		// planning see (always empty in a release).
		"WTP_TEST_FREE_BYTES="+testHookFile(cfg, "FREE_BYTES"),
		"WTP_PEER_PID="+pid, "WTP_PEER_UID="+uid)
	return cmd, nil
}

const mountScanEnv = "WTP_MOUNT_SCAN"

// fuseMount is one FUSE mount under a worktree root as some mount namespace
// shows it; Lowers is the lowerdir of the fuse-overlayfs process serving that
// path, when one is found.
type fuseMount struct {
	Mountpoint string   `json:"mountpoint"`
	UID        int      `json:"uid"`
	Lowers     []string `json:"lowers,omitempty"`
}

// scanFuseMounts reads the mountinfo of every mount namespace (one process
// per namespace, as worktree.py's copies_elsewhere does: a namespace whose
// ns link is unreadable is told apart by its mountinfo) and returns the FUSE
// mounts at or below ROOT, with the lowerdir of the fuse-overlayfs serving
// each path. It must run in the host's PID namespace. complete is false when
// some namespace may have been missed: /proc hides other users' processes
// (hidepid), or a process's mountinfo could not be read for any reason other
// than the process being gone.
func scanFuseMounts(root string) (_ []fuseMount, complete bool, _ error) {
	complete = !procHidesPids()
	entries, err := os.ReadDir("/proc")
	if err != nil {
		return nil, false, err
	}
	seen := map[string]bool{}
	type key struct {
		mp  string
		uid int
	}
	found := map[key]bool{}
	lowers := map[string][]string{}
	for _, e := range entries {
		pid := e.Name()
		if _, err := strconv.Atoi(pid); err != nil {
			continue
		}
		if cmdline, err := os.ReadFile("/proc/" + pid + "/cmdline"); err == nil {
			if mp, l := fuseOverlayfsArgs(cmdline); mp != "" {
				lowers[filepath.Clean(mp)] = l
			}
		}
		text, err := os.ReadFile("/proc/" + pid + "/mountinfo")
		if err != nil {
			// Gone (ENOENT, ESRCH) or a zombie (EINVAL: it holds no
			// namespace any more, measured); anything else leaves its
			// namespace unknown.
			if !errors.Is(err, fs.ErrNotExist) && !errors.Is(err, syscall.ESRCH) && !errors.Is(err, syscall.EINVAL) {
				complete = false
			}
			continue
		}
		ns, err := os.Readlink("/proc/" + pid + "/ns/mnt")
		if err != nil {
			ns = string(text)
		}
		if seen[ns] {
			continue
		}
		seen[ns] = true
		for _, line := range strings.Split(string(text), "\n") {
			f := strings.Fields(line)
			sep := slices.Index(f, "-")
			if sep < 5 || sep+3 >= len(f) || !strings.HasPrefix(f[sep+1], "fuse") || f[sep+1] == "fusectl" {
				continue
			}
			mp := unescapeMountinfo(f[4])
			if mp != root && !strings.HasPrefix(mp, root+"/") {
				continue
			}
			uid := -1
			for _, opt := range strings.Split(f[sep+3], ",") {
				if v, ok := strings.CutPrefix(opt, "user_id="); ok {
					uid, _ = strconv.Atoi(v)
				}
			}
			found[key{mp, uid}] = true
		}
	}
	out := []fuseMount{}
	for k := range found {
		out = append(out, fuseMount{Mountpoint: k.mp, UID: k.uid, Lowers: lowers[k.mp]})
	}
	slices.SortFunc(out, func(a, b fuseMount) int { return strings.Compare(a.Mountpoint, b.Mountpoint) })
	return out, complete, nil
}

// procHidesPids reports whether this process's /proc is mounted with hidepid
// (any value but 0/off): then other users' processes, and the namespaces only
// they hold, are not listed at all.
func procHidesPids() bool {
	text, err := os.ReadFile("/proc/self/mountinfo")
	return err != nil || hidepidIn(string(text))
}

// hidepidIn reports whether mountinfo TEXT mounts /proc with hidepid.
func hidepidIn(text string) bool {
	for _, line := range strings.Split(text, "\n") {
		f := strings.Fields(line)
		sep := slices.Index(f, "-")
		if sep < 5 || sep+3 >= len(f) || f[4] != "/proc" || f[sep+1] != "proc" {
			continue
		}
		for _, opt := range strings.Split(f[sep+3], ",") {
			if v, ok := strings.CutPrefix(opt, "hidepid="); ok && v != "0" && v != "off" {
				return true
			}
		}
	}
	return false
}

// fuseOverlayfsArgs returns the mountpoint and lowerdir (top first) of a
// fuse-overlayfs command line, or "" when it is not one.
func fuseOverlayfsArgs(cmdline []byte) (string, []string) {
	args := strings.Split(strings.TrimRight(string(cmdline), "\x00"), "\x00")
	if len(args) < 2 || !strings.HasPrefix(filepath.Base(args[0]), "fuse-overlayfs") {
		return "", nil
	}
	var lowers []string
	mp := ""
	for i := 1; i < len(args); i++ {
		if args[i] == "-o" && i+1 < len(args) {
			i++
			for _, opt := range strings.Split(args[i], ",") {
				if v, ok := strings.CutPrefix(opt, "lowerdir="); ok {
					lowers = strings.Split(v, ":")
				}
			}
		} else if !strings.HasPrefix(args[i], "-") {
			mp = args[i]
		}
	}
	return mp, lowers
}

// writeMountScan writes the scan of ROOT into DIR (the project's layers,
// which the service owns) and returns the file's path.
func writeMountScan(dir, root string) (string, error) {
	mounts, complete, err := scanFuseMounts(filepath.Clean(root))
	if err != nil {
		return "", fmt.Errorf("scan FUSE mounts under %s: %w", root, err)
	}
	if !complete {
		logger.Warn("worktree mount scan incomplete (hidepid on /proc, or a mountinfo unreadable): gc removes no chain", "root", root)
	}
	data, err := json.Marshal(map[string]any{"complete": complete, "mounts": mounts})
	if err != nil {
		return "", err
	}
	// Beside the project's layer store, in worktree_layers itself: creating
	// the store here would bypass worktree.py's setgid check of its parent
	// (release1_layers_setgid).
	f, err := os.CreateTemp(filepath.Dir(dir), ".mount-scan-"+filepath.Base(dir)+"-*.json")
	if err != nil {
		return "", err
	}
	defer f.Close()
	if _, err := f.Write(data); err != nil {
		os.Remove(f.Name())
		return "", err
	}
	return f.Name(), nil
}

// flagValue returns the value of -name (or --name, or -name=value) in args,
// "" when absent. args are read as flags up to "--" or the first non-flag
// argument; a flag's value is the argument after it, never itself read as a
// flag name (so in "-op event -event X" the lookup of "event" is "X", not
// the "-event" that follows -op's value).
func flagValue(args []string, name string) string {
	return parseFlags(args)[name]
}

// parseFlags reads the leading flags of a request's arguments (after the
// command) into name -> value. A flag that some request schema declares
// boolean takes no value (its entry is ""); any other flag takes the next
// argument, unless that argument is itself a flag (an operator's boolean the
// schemas do not know).
func parseFlags(args []string) map[string]string {
	out := map[string]string{}
	for i := 0; i < len(args); i++ {
		arg := args[i]
		if arg == "--" || !strings.HasPrefix(arg, "-") || arg == "-" {
			break
		}
		name := strings.TrimPrefix(strings.TrimPrefix(arg, "-"), "-")
		if n, v, ok := strings.Cut(name, "="); ok {
			out[n] = v
			continue
		}
		if !schemaBool(name) && i+1 < len(args) && (schemaValue(name) || !strings.HasPrefix(args[i+1], "-")) {
			out[name] = args[i+1]
			i++
			continue
		}
		out[name] = ""
	}
	return out
}

func schemaBool(name string) bool {
	for _, s := range requestSchemas {
		if slices.Contains(s.bools, name) {
			return true
		}
	}
	return false
}

func schemaValue(name string) bool {
	for _, s := range requestSchemas {
		if _, ok := s.values[name]; ok {
			return true
		}
	}
	return false
}

// worktreeMaintenance coalesces maintenance per project: while a run is in
// progress for a project, further requests only mark it pending, and the
// running one repeats once; so landings cannot pile up goroutines behind a
// stuck project.
var worktreeMaintenance = struct {
	sync.Mutex
	running, pending map[string]bool
}{running: map[string]bool{}, pending: map[string]bool{}}

// extendWorktreeChain appends the published line's new commits to the
// project's worktree chain, compacts it and collects unused layers, as the
// service, after a landing and every reap interval. Each step is bounded
// (publication_wait_seconds; the chain lock itself waits at most
// lock_timeout_seconds) and ends with the daemon; failures are logged and the
// next round retries.
func extendWorktreeChain(ctx context.Context, cfg *Config, self, name string) {
	if name == "" {
		return
	}
	m := &worktreeMaintenance
	m.Lock()
	if m.running[name] {
		m.pending[name] = true
		m.Unlock()
		return
	}
	m.running[name] = true
	m.Unlock()
	for {
		maintainWorktreeChain(ctx, cfg, self, name)
		m.Lock()
		if !m.pending[name] || ctx.Err() != nil {
			delete(m.running, name)
			delete(m.pending, name)
			m.Unlock()
			return
		}
		delete(m.pending, name)
		m.Unlock()
	}
}

func maintainWorktreeChain(ctx context.Context, cfg *Config, self, name string) {
	// recover first: it finishes or undoes what a killed layer build, dedup
	// or gc left (R4, without a journal: each is idempotent and this pass is
	// the automatic rerun). gc -apply removes only chains and layers no
	// registered worktree uses.
	for _, op := range [][]string{{"recover"}, {"extend"}, {"compact"}, {"gc", "-apply"}, {"shadowgc"}} {
		if ctx.Err() != nil {
			return
		}
		out, err, timedOut := runMaintenanceStep(ctx, cfg, self, name, op)
		if err == nil && op[0] == "recover" && strings.Contains(string(out), "recover: killed_op=") {
			// A store operation was killed: what recover found is the record.
			logger.Warn("worktree store recovered", "project", name, "output", strings.TrimSpace(string(out)))
		}
		if err != nil {
			var exit *exec.ExitError
			switch {
			case timedOut:
				logger.Error("worktree chain maintenance timed out", "project", name, "op", op[0], "bound", cfg.publicationWait().String())
			case errors.As(err, &exit):
				logger.Error("worktree chain maintenance failed", "project", name, "op", op[0], "exit", exit.ExitCode(), "output", string(out))
			default:
				logger.Error("worktree chain maintenance failed", "project", name, "op", op[0], "error", err)
			}
			// gc still runs: it frees space that a refused extend or
			// compact may need on the next round.
		}
	}
	// The end of a round is the point R4 tests wait for (after a restart,
	// the first round is the automatic rerun).
	logger.Info("worktree chain maintenance round finished", "project", name)
}

// runMaintenanceStep runs one wtchain step under the request supervisor, as
// the daemon runs client requests: the step and every descendant (python,
// git) live in their own PID namespace, which the kernel ends when the
// supervisor dies. At the deadline (publication_wait_seconds) or when the
// daemon stops, the supervisor gets SIGTERM, passes it on and kills the whole
// namespace after cleanup_timeout_seconds; the supervisor itself dies with
// this thread (parent-death SIGTERM), so nothing of a step outlives it or
// keeps the chain lock.
func runMaintenanceStep(ctx context.Context, cfg *Config, self, name string, op []string) ([]byte, error, bool) {
	cctx, cancel := context.WithTimeout(ctx, cfg.publicationWait())
	defer cancel()
	argv := append([]string{"request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), "0",
		self, "wtchain", "-config", cfg.path, "-project", name, "-op"}, op...)
	cmd := exec.CommandContext(cctx, self, argv...)
	cmd.Env = append(os.Environ(), peerUIDEnv+"="+strconv.Itoa(os.Getuid()))
	// The mounts of every namespace, scanned here: inside the supervisor
	// /proc shows only the step's own PID namespace (R5).
	if p, err := loadProject(cfg, name); err == nil && p.file.Worktree != nil {
		scan, err := writeMountScan(filepath.Join(cfg.WorktreeLayers, name), p.file.Worktree.Root)
		if err != nil {
			return nil, err, false
		}
		defer os.Remove(scan)
		cmd.Env = append(cmd.Env, mountScanEnv+"="+scan)
	}
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = cfg.cleanupTimeout() + 5*time.Second
	// A session of its own: its kill(0) cannot reach the daemon.
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	out, err := cmd.CombinedOutput()
	return out, err, cctx.Err() == context.DeadlineExceeded
}

// startWorktreeMaintenance runs recover, extend, compact and gc for every project with
// a worktree section at the daemon's start and every reap_interval_seconds, so a chain left behind by a
// refused or failed post-landing run catches up without the next landing.
func startWorktreeMaintenance(ctx context.Context, cfg *Config, self string) {
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.ReapIntervalSeconds) * time.Second)
		defer ticker.Stop()
		// The first round runs at once: the daemon's start is when a killed
		// store operation is recovered.
		for first := true; ; first = false {
			if !first {
				select {
				case <-ctx.Done():
					return
				case <-ticker.C:
				}
			}
			names, err := projectNames(cfg)
			if err != nil {
				logger.Error("worktree maintenance: list projects", "error", err)
				continue
			}
			for _, name := range names {
				p, err := loadProject(cfg, name)
				if err != nil || p.file.Worktree == nil {
					continue
				}
				// Each project on its own (coalesced per project): a stuck
				// project, or its pending repeat, never delays another
				// (review4_maintenance_bounded under load).
				go extendWorktreeChain(ctx, cfg, self, name)
			}
		}
	}()
}

func jsonList(list []string) string {
	if list == nil {
		list = []string{}
	}
	data, _ := json.Marshal(list)
	return string(data)
}

// discardedDir holds one file per project and client uid: the bytes that
// uid's parked discards (`worktree remove --discard`) of that project hold,
// as its client last measured them; `status` sums them.
func discardedDir(cfg *Config) string { return filepath.Join(cfg.State, "discarded") }

func recordDiscarded(cfg *Config, project, uid, bytes string) error {
	if _, err := strconv.ParseUint(uid, 10, 32); err != nil {
		return fmt.Errorf("wtchain event: peer uid %q is not a number", uid)
	}
	n, err := strconv.ParseUint(bytes, 10, 64)
	if err != nil {
		return usageError{fmt.Errorf("wtchain event discard-*: -bytes %q is not the parked byte count: %v", bytes, err)}
	}
	if err := os.MkdirAll(discardedDir(cfg), 0o700); err != nil {
		return fmt.Errorf("record parked discard bytes: %w", err)
	}
	return writeAtomic(filepath.Join(discardedDir(cfg), project+"-"+uid), []byte(strconv.FormatUint(n, 10)+"\n"))
}

// discardedBytes sums the parked discard bytes recorded for every project
// and uid.
func discardedBytes(cfg *Config) (total uint64, records int, err error) {
	entries, err := os.ReadDir(discardedDir(cfg))
	if errors.Is(err, os.ErrNotExist) {
		return 0, 0, nil
	} else if err != nil {
		return 0, 0, err
	}
	for _, e := range entries {
		n, _, err := atoiFile(filepath.Join(discardedDir(cfg), e.Name()))
		if err != nil {
			return 0, 0, err
		}
		total += uint64(n)
		records++
	}
	return total, records, nil
}
