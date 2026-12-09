package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// Config is the only source of paths, thresholds and operational settings.
// The binary has no built-in deployment paths: every command except
// mount-worker loads a config file named by -config or by
// $BUILD_SNAPSHOTTER_CONFIG, and `init` writes one.
type Config struct {
	// Root is the dedicated OverlayFS backend directory owned by `serve`.
	Root string `json:"root"`
	// Socket is the plugin's Unix socket; its directory must be private.
	Socket string `json:"socket"`
	// State holds publication head, leases, locks and counters.
	State string `json:"state"`
	// View is the stable absolute path at which every build sees its tree.
	View string `json:"view"`
	// LogFile receives JSON audit records; empty disables the file log.
	LogFile string `json:"log_file"`
	// PreviousLogFile is where the audit log was before log_file moved
	// (provision.sh records it): explain and logs read its history too.
	PreviousLogFile string `json:"previous_log_file,omitempty"`
	LogMaxBytes     int64  `json:"log_max_bytes"`
	LogKeep         int    `json:"log_keep"`
	// MigrationsLogMaxBytes bounds <state>/format_migrations.log (B6, slice
	// b6-gaps): past it the journal is rotated to format_migrations.log.1
	// (one generation kept) by identity.go:journalFormat, so a migration step
	// that keeps failing cannot grow it without bound. 0: 1 MiB.
	MigrationsLogMaxBytes int64 `json:"migrations_log_max_bytes,omitempty"`
	// VerifyLogMaxBytes bounds the output kept for each rejected candidate
	// (its last bytes; 0: 1 MiB); VerifyLogKeep is how many rejection logs a
	// project keeps (0: 20).
	VerifyLogMaxBytes int64 `json:"verify_log_max_bytes,omitempty"`
	VerifyLogKeep     int   `json:"verify_log_keep,omitempty"`
	// ServiceMemoryMaxBytes caps the daemon's own memory (and its
	// maintenance children's): memory.max of its leaf <service>/daemon (no
	// memory.high: see limitDaemonLeaf); 0: 16 GiB. Jobs are capped by their own
	// cgroups (Q x reservation); the unit's MemoryMax is only a host backstop.
	ServiceMemoryMaxBytes int64 `json:"service_memory_max_bytes,omitempty"`
	// LineMaxBytes bounds the incomplete last line an asyncWriter (ops.go)
	// keeps in memory while a child prints without newlines; past it the
	// writer flushes what it has as one line with a truncation marker.
	// 0: 1 MiB.
	LineMaxBytes int64 `json:"line_max_bytes,omitempty"`
	// CheckpointDepth: a build whose parent chain reaches this many layers
	// first flattens the parent into flat-<parent>.
	CheckpointDepth int `json:"checkpoint_depth"`
	// MinFreeBytes must stay available on the backend filesystem (and in the
	// user quota, when one is enforced) before a build is admitted.
	MinFreeBytes uint64 `json:"min_free_bytes"`
	// DefaultReservationBytes is the reservation of a landing, exec or
	// worktree whose kind was never measured for its project, when the warm
	// tree is smaller or unknown (B3); 0: 1 GiB. A landing's or exec's
	// memory.max is Q times its reservation.
	DefaultReservationBytes uint64 `json:"default_reservation_bytes,omitempty"`
	// DefaultWorktreeReservationBytes is the same for a worktree never
	// measured for its project; 0: 256 MiB. A worktree is booked for its
	// whole life, so this is per registered worktree.
	DefaultWorktreeReservationBytes uint64 `json:"default_worktree_reservation_bytes,omitempty"`
	// MaxBackendBytes caps the sum of snapshot usage; 0 disables the cap.
	MaxBackendBytes uint64 `json:"max_backend_bytes"`
	// UserQuota: "auto" checks the user quota when the backend mount has a
	// quota option (fail closed if unreadable), "required" always checks,
	// "off" never checks.
	UserQuota string `json:"user_quota"`
	// MaintenanceEvery schedules a sweep on every Nth admission.
	MaintenanceEvery int `json:"maintenance_every"`
	// MaintenanceMinIntervalSeconds rate-limits sweeps forced by low space.
	MaintenanceMinIntervalSeconds int `json:"maintenance_min_interval_seconds"`
	// MaintenanceIntervalSeconds is the cadence of the serving process's
	// background sweep (maintenance.go); 0 means the default, 300.
	MaintenanceIntervalSeconds int `json:"maintenance_interval_seconds,omitempty"`
	// LockTimeoutSeconds bounds every wait for the maintenance lock.
	LockTimeoutSeconds int `json:"lock_timeout_seconds"`
	// PublicationWaitSeconds bounds how long a -publish build waits for the
	// publication reservation, and each wait of a train landing for a
	// speculation slot or for the landings in front of it.
	PublicationWaitSeconds int `json:"publication_wait_seconds"`
	// PublicationQueueMax refuses a new publisher at once when this many are
	// already queued for the reservation or for one landing train.
	PublicationQueueMax int `json:"publication_queue_max"`
	// SpeculationDepth is how many landings at the front of a train verify
	// at once, each on top of the candidates in front of it.
	SpeculationDepth int `json:"speculation_depth"`
	// CleanupTimeoutSeconds bounds RPCs issued while unwinding a failure.
	CleanupTimeoutSeconds int `json:"cleanup_timeout_seconds"`
	// Protect lists snapshot names every sweep keeps, with their ancestry.
	Protect []string `json:"protect"`
	// Projects holds one bare canonical repository <project>.git and one
	// settings file <project>.env per project served by `daemon`; empty
	// disables the project commands (land, exec, seed, project).
	Projects string `json:"projects,omitempty"`
	// Control is the daemon's control socket for clients; builds never see its
	// directory, and no project may name or mount it.
	Control string `json:"control"`
	// AllowedMounts are the directories under which a project file may
	// declare landing.mounts (host directories its builds read).
	AllowedMounts []string `json:"allowed_mounts,omitempty"`
	// ProjectPaths are the directories under which a project file may put
	// its build path (landing.path).
	ProjectPaths []string `json:"project_paths,omitempty"`
	// WorktreeLayers holds, per project, the source-layer chains of worktree
	// mode (flat bases and delta layers, owned by the service and readable by
	// its group) and the registry of worktrees using them; empty disables the
	// worktree section of project files.
	WorktreeLayers string `json:"worktree_layers,omitempty"`
	// ShadowRoot holds, per project, the service-private repository
	// <project>.shadow.git of worktree engine state (agents' unpublished
	// commits; mode 0700). Empty: beside the store (<dir of root>/shadow)
	// when the store is on disk, else the projects directory.
	ShadowRoot string `json:"shadow_root,omitempty"`
	// Folders is where agent folders are mounted (folder.go); empty:
	// <directory of control>/folders, /run/<name>/folders under the unit.
	Folders string `json:"folders,omitempty"`
	// FuseOverlayfs is the fork's binary the service mounts folders with;
	// empty: bin/fuse-overlayfs of the release (install.sh lays the fork
	// there, beside build-snapshotter).
	FuseOverlayfs string `json:"fuse_overlayfs,omitempty"`
	// MaxClients caps the daemon's open client connections; more are
	// refused with exit 75 at once.
	MaxClients int `json:"max_clients"`
	// MaxClientsPerUID caps how many of the max_clients connections one
	// peer uid holds at once (0: min(64, max_clients)), so one client
	// cannot make the service answer "busy" to every other.
	MaxClientsPerUID int `json:"max_clients_per_uid,omitempty"`
	// ReadOnlyClients is a pool kept beside max_clients for the read-only
	// commands (status, ps, logs, config, list, head, project), so they
	// answer while every other slot is taken (0: 16).
	ReadOnlyClients int `json:"read_only_clients,omitempty"`
	// RequestTimeoutSeconds bounds how long a client may take to send its
	// request line.
	RequestTimeoutSeconds int `json:"request_timeout_seconds"`
	// ReapIntervalSeconds is how often the daemon's reaper removes managed
	// transient snapshots whose lease is free (it also runs at start and after
	// every request).
	ReapIntervalSeconds int `json:"reap_interval_seconds"`
	// WorktreeReapIntervalSeconds is the period of each client's reaper timer
	// (deploy/provision.sh renders it into <name>-reap@.timer) and of the
	// daemon's registration watch (reaper.go): a registration whose mountpoint
	// is absent and mounted in no mount namespace for 2 periods is listed as
	// stale-registration (status, worktree ls); 0: 60.
	WorktreeReapIntervalSeconds int `json:"worktree_reap_interval_seconds,omitempty"`
	// SweepTimeoutSeconds bounds one sweep: past it the sweep stops removing,
	// releases the maintenance lock everything else waits for, and exits 75.
	SweepTimeoutSeconds int `json:"sweep_timeout_seconds"`
	// ReadonlyPluginTimeoutSeconds bounds each plugin call (Walk, Stat,
	// Usage) of the read-only commands status, list and ps; past it they fail
	// naming the operation. 0 (a config written before the key existed)
	// means 10; a large store whose Walk takes longer raises it.
	ReadonlyPluginTimeoutSeconds int `json:"readonly_plugin_timeout_seconds"`
	// RestoreTimeoutSeconds bounds one project's restore after a store loss
	// (its seed): past it the restore is killed, the project stays gated
	// with that error, and the next maintenance round retries it. 0 (a
	// config written before the key existed) means 1800.
	RestoreTimeoutSeconds int `json:"restore_timeout_seconds"`
	// MaxAttempts bounds a landing's rebuilds (its line moved, or a landing
	// in front was rejected); past it the landing exits 75.
	MaxAttempts int `json:"max_attempts"`
	// ModulePinRetentionSeconds keeps a submodule commit pinned in a mirror
	// this long after it was last received, even when the published tip no
	// longer uses it (landings in flight still may).
	ModulePinRetentionSeconds int `json:"module_pin_retention_seconds"`
	// QuotaBytes is the service's configured user quota (provision.sh -q);
	// the unit re-applies it at start. With user_quota=required a limit of 0
	// read while this is set fails closed (a tmpfs quota is lost at reboot).
	QuotaBytes uint64 `json:"quota_bytes,omitempty"`
	path       string
}

const configEnv = "BUILD_SNAPSHOTTER_CONFIG"

func (c *Config) lockTimeout() time.Duration {
	return time.Duration(c.LockTimeoutSeconds) * time.Second
}

func (c *Config) publicationWait() time.Duration {
	return time.Duration(c.PublicationWaitSeconds) * time.Second
}

func (c *Config) readonlyPluginTimeout() time.Duration {
	if c.ReadonlyPluginTimeoutSeconds == 0 {
		return 10 * time.Second
	}
	return time.Duration(c.ReadonlyPluginTimeoutSeconds) * time.Second
}

func (c *Config) restoreTimeout() time.Duration {
	if c.RestoreTimeoutSeconds == 0 {
		return 1800 * time.Second
	}
	return time.Duration(c.RestoreTimeoutSeconds) * time.Second
}

func (c *Config) cleanupTimeout() time.Duration {
	return time.Duration(c.CleanupTimeoutSeconds) * time.Second
}

func (c *Config) maxClientsPerUID() int {
	if c.MaxClientsPerUID > 0 {
		return min(c.MaxClientsPerUID, c.MaxClients)
	}
	return min(64, c.MaxClients)
}

func (c *Config) readOnlyClients() int {
	if c.ReadOnlyClients > 0 {
		return c.ReadOnlyClients
	}
	return 16
}

func (c *Config) leaseDir() string { return filepath.Join(c.State, "leases") }
func (c *Config) verifyLogMaxBytes() int64 {
	if c.VerifyLogMaxBytes > 0 {
		return c.VerifyLogMaxBytes
	}
	return 1 << 20
}

// migrationsLogMaxBytes is the bound of <state>/format_migrations.log (0: 1 MiB).
func (c *Config) migrationsLogMaxBytes() int64 {
	if c.MigrationsLogMaxBytes > 0 {
		return c.MigrationsLogMaxBytes
	}
	return 1 << 20
}

func (c *Config) verifyLogKeep() int {
	if c.VerifyLogKeep > 0 {
		return c.VerifyLogKeep
	}
	return 20
}

// lineMaxBytes is the bound of one pending line in every asyncWriter (ops.go).
func (c *Config) lineMaxBytes() int {
	if c.LineMaxBytes > 0 {
		return int(c.LineMaxBytes)
	}
	return defaultLineMaxBytes
}

// shadowRepo is project NAME's private repository of worktree engine state
// (shadow_root, see Config.ShadowRoot).
func (c *Config) shadowRepo(name string) string {
	root := c.ShadowRoot
	if root == "" {
		root = c.Projects
		var fs unix.Statfs_t
		if c.Root != "" && unix.Statfs(c.Root, &fs) == nil && fs.Type != unix.TMPFS_MAGIC {
			root = filepath.Join(filepath.Dir(c.Root), "shadow")
		}
	}
	return filepath.Join(root, name+".shadow.git")
}

func (c *Config) lockDir() string    { return filepath.Join(c.State, "locks") }
func (c *Config) mountDir() string   { return filepath.Join(c.State, "mnt") }
func (c *Config) maintLock() string  { return filepath.Join(c.lockDir(), "maintenance.lock") }
func (c *Config) pausedFile() string { return filepath.Join(c.State, "paused") }

func configFlag(flags *flag.FlagSet) *string {
	return flags.String("config", "", "pipeline config file (default $"+configEnv+")")
}

func loadConfig(path string) (*Config, error) {
	if path == "" {
		path = os.Getenv(configEnv)
	}
	if path == "" {
		return nil, usageError{fmt.Errorf("no config: pass -config or set $%s (create one with `init`)", configEnv)}
	}
	data, err := readConfigFile(path)
	if err != nil {
		return nil, err
	}
	return parseConfig(path, data)
}

// readConfigFile reads the config file (the fs-read group "config").
func readConfigFile(path string) ([]byte, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("config loader: read %s: %w", path, err)
	}
	return data, nil
}

// parseConfig parses and validates the config file's bytes.
func parseConfig(path string, data []byte) (*Config, error) {
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	var cfg Config
	if err := decoder.Decode(&cfg); err != nil {
		return nil, fmt.Errorf("config loader: parse %s: %w", path, err)
	}
	cfg.path = path
	if err := cfg.validate(); err != nil {
		return nil, fmt.Errorf("config loader: %s: %w", path, err)
	}
	return &cfg, nil
}

// serviceMemoryMax is the daemon's own memory ceiling (service_memory_max_bytes, 0: 16 GiB).
func (c *Config) serviceMemoryMax() uint64 {
	if c.ServiceMemoryMaxBytes == 0 {
		return 16 << 30
	}
	return uint64(c.ServiceMemoryMaxBytes)
}

func (c *Config) defaultReservation() uint64 {
	if c.DefaultReservationBytes == 0 {
		return 1 << 30
	}
	return c.DefaultReservationBytes
}

func (c *Config) defaultWorktreeReservation() uint64 {
	if c.DefaultWorktreeReservationBytes == 0 {
		return 256 << 20
	}
	return c.DefaultWorktreeReservationBytes
}

func (c *Config) worktreeReapInterval() int {
	if c.WorktreeReapIntervalSeconds == 0 {
		return 60
	}
	return c.WorktreeReapIntervalSeconds
}

func (c *Config) validate() error {
	var problems []string
	paths := map[string]string{"root": c.Root, "socket": c.Socket, "state": c.State, "view": c.View}
	for _, key := range []string{"root", "socket", "state", "view"} {
		if !absolute(paths[key]) {
			problems = append(problems, fmt.Sprintf("%s must be an absolute canonical path other than /, got %q", key, paths[key]))
		}
	}
	if !absolute(c.Control) {
		problems = append(problems, fmt.Sprintf("control must be an absolute canonical path other than /, got %q", c.Control))
	}
	for _, prefix := range c.AllowedMounts {
		if !absolute(prefix) {
			problems = append(problems, fmt.Sprintf("allowed_mounts entry %q must be an absolute canonical path other than /", prefix))
		}
	}
	for _, prefix := range c.ProjectPaths {
		if !absolute(prefix) {
			problems = append(problems, fmt.Sprintf("project_paths entry %q must be an absolute canonical path other than /", prefix))
		}
	}
	if c.Projects != "" && !absolute(c.Projects) {
		problems = append(problems, fmt.Sprintf("projects must be absolute or empty, got %q", c.Projects))
	}
	if c.ShadowRoot != "" && !absolute(c.ShadowRoot) {
		problems = append(problems, fmt.Sprintf("shadow_root must be absolute or empty, got %q", c.ShadowRoot))
	}
	if c.WorktreeLayers != "" && !absolute(c.WorktreeLayers) {
		problems = append(problems, fmt.Sprintf("worktree_layers must be absolute or empty, got %q", c.WorktreeLayers))
	}
	if c.PreviousLogFile != "" && !absolute(c.PreviousLogFile) {
		problems = append(problems, fmt.Sprintf("previous_log_file must be absolute or empty, got %q", c.PreviousLogFile))
	}
	if c.LogFile != "" && !absolute(c.LogFile) {
		problems = append(problems, fmt.Sprintf("log_file must be absolute or empty, got %q", c.LogFile))
	}
	// No configured path may lie inside (or equal) another configured
	// directory: the backend, the build view and the state are disjoint, and
	// the socket and audit log live outside all three.
	dirs := []string{"root", "state", "view", "projects", "worktree_layers"}
	paths["log_file"] = c.LogFile
	paths["projects"] = c.Projects
	paths["worktree_layers"] = c.WorktreeLayers
	paths["control"] = c.Control
	for _, inner := range []string{"root", "state", "view", "socket", "log_file", "projects", "worktree_layers", "control"} {
		for _, outer := range dirs {
			a, b := paths[inner], paths[outer]
			if inner == outer || a == "" || b == "" {
				continue
			}
			if a == b || strings.HasPrefix(a, b+"/") {
				problems = append(problems, fmt.Sprintf("%s %q must not be inside or equal to %s %q", inner, a, outer, b))
			}
		}
	}
	if c.LogMaxBytes < 4096 {
		problems = append(problems, "log_max_bytes must be at least 4096")
	}
	if c.VerifyLogMaxBytes < 0 || c.VerifyLogKeep < 0 {
		problems = append(problems, "verify_log_max_bytes and verify_log_keep must not be negative (0: default)")
	}
	if c.ServiceMemoryMaxBytes != 0 && c.ServiceMemoryMaxBytes < 1<<30 {
		problems = append(problems, "service_memory_max_bytes must be at least 1 GiB (0: 16 GiB)")
	}
	if c.LineMaxBytes < 0 {
		problems = append(problems, "line_max_bytes must not be negative (0: default, 1 MiB)")
	}
	if c.LogKeep < 1 {
		problems = append(problems, "log_keep must be at least 1")
	}
	if c.MigrationsLogMaxBytes < 0 {
		problems = append(problems, "migrations_log_max_bytes must not be negative (0: default)")
	}
	if c.CheckpointDepth < 2 {
		problems = append(problems, "checkpoint_depth must be at least 2")
	}
	switch c.UserQuota {
	case "auto", "required", "off":
	default:
		problems = append(problems, fmt.Sprintf("user_quota must be auto, required or off, got %q", c.UserQuota))
	}
	if c.MaintenanceEvery < 1 {
		problems = append(problems, "maintenance_every must be at least 1")
	}
	if c.MaintenanceIntervalSeconds < 0 {
		problems = append(problems, "maintenance_interval_seconds must not be negative (0: the default, 300)")
	}
	if c.MaintenanceMinIntervalSeconds < 0 {
		problems = append(problems, "maintenance_min_interval_seconds must not be negative")
	}
	if c.LockTimeoutSeconds < 1 {
		problems = append(problems, "lock_timeout_seconds must be at least 1")
	}
	if c.PublicationQueueMax < 1 {
		problems = append(problems, "publication_queue_max must be at least 1")
	}
	if c.SpeculationDepth < 1 {
		problems = append(problems, "speculation_depth must be at least 1")
	}
	if c.PublicationWaitSeconds < 1 {
		problems = append(problems, "publication_wait_seconds must be at least 1")
	}
	if c.MaxClients < 1 {
		problems = append(problems, "max_clients must be at least 1")
	}
	if c.MaxClientsPerUID < 0 || c.ReadOnlyClients < 0 {
		problems = append(problems, "max_clients_per_uid and read_only_clients must not be negative")
	}
	if c.ModulePinRetentionSeconds < 1 {
		problems = append(problems, "module_pin_retention_seconds must be at least 1")
	}
	if c.MaxAttempts < 1 {
		problems = append(problems, "max_attempts must be at least 1")
	}
	if c.ReadonlyPluginTimeoutSeconds < 0 {
		problems = append(problems, "readonly_plugin_timeout_seconds must not be negative (0 means 10)")
	}
	if c.SweepTimeoutSeconds < 1 {
		problems = append(problems, "sweep_timeout_seconds must be at least 1")
	}
	if c.RestoreTimeoutSeconds < 0 {
		problems = append(problems, "restore_timeout_seconds must not be negative (0 means 1800)")
	}
	if c.ReapIntervalSeconds < 1 {
		problems = append(problems, "reap_interval_seconds must be at least 1")
	}
	if c.WorktreeReapIntervalSeconds < 0 {
		problems = append(problems, "worktree_reap_interval_seconds must not be negative (0: 60)")
	}
	if c.RequestTimeoutSeconds < 1 {
		problems = append(problems, "request_timeout_seconds must be at least 1")
	}
	if c.CleanupTimeoutSeconds < 1 {
		problems = append(problems, "cleanup_timeout_seconds must be at least 1")
	}
	for _, name := range c.Protect {
		if name == "" {
			problems = append(problems, "protect must not contain empty names")
		}
	}
	if len(problems) != 0 {
		return errors.New(strings.Join(problems, "; "))
	}
	return nil
}

// initPipeline writes a new config and creates the private directories it
// names. It refuses to overwrite an existing config or reuse a non-empty view.
func initPipeline(args []string) error {
	flags := flag.NewFlagSet("init", flag.ContinueOnError)
	out := flags.String("config", "", "path of the config file to create (required)")
	cfg := Config{}
	flags.StringVar(&cfg.Root, "root", "", "backend directory (required)")
	flags.StringVar(&cfg.Socket, "socket", "", "plugin socket path inside a private directory (required)")
	flags.StringVar(&cfg.State, "state", "", "publication/lease state directory (required)")
	flags.StringVar(&cfg.View, "view", "", "stable build mount path (required)")
	flags.StringVar(&cfg.Projects, "projects", "", "directory of canonical project repositories and settings (empty: none)")
	flags.StringVar(&cfg.WorktreeLayers, "worktree-layers", "", "directory of worktree source-layer chains, readable by the service's group (empty: no worktree mode)")
	flags.StringVar(&cfg.LogFile, "log-file", "", "JSON audit log path (empty: stderr only)")
	flags.Int64Var(&cfg.LogMaxBytes, "log-max-bytes", 16<<20, "rotate the audit log at this size")
	flags.IntVar(&cfg.LogKeep, "log-keep", 4, "rotated audit logs to keep")
	flags.Int64Var(&cfg.MigrationsLogMaxBytes, "migrations-log-max-bytes", 0, "bound of <state>/format_migrations.log (0: 1 MiB)")
	flags.Int64Var(&cfg.VerifyLogMaxBytes, "verify-log-max-bytes", 0, "bytes of output kept per rejected candidate (0: 1 MiB)")
	flags.IntVar(&cfg.VerifyLogKeep, "verify-log-keep", 0, "rejection logs kept per project (0: 20)")
	flags.Int64Var(&cfg.LineMaxBytes, "line-max-bytes", 0, "bound of one pending output line held in memory while a child prints without newlines (0: 1 MiB)")
	flags.IntVar(&cfg.CheckpointDepth, "checkpoint-depth", 24, "flatten a parent chain of this many layers")
	flags.Uint64Var(&cfg.MinFreeBytes, "min-free-bytes", 1<<30, "free bytes required to admit a build")
	flags.Uint64Var(&cfg.DefaultReservationBytes, "default-reservation-bytes", 1<<30, "reservation of a landing or exec never measured for its project (B3)")
	flags.Uint64Var(&cfg.DefaultWorktreeReservationBytes, "default-worktree-reservation-bytes", 256<<20, "reservation of a worktree never measured for its project (B3)")
	flags.Uint64Var(&cfg.MaxBackendBytes, "max-backend-bytes", 0, "cap on total snapshot usage; 0 disables")
	flags.StringVar(&cfg.UserQuota, "user-quota", "auto", "auto, required or off")
	flags.IntVar(&cfg.MaintenanceEvery, "maintenance-every", 8, "sweep on every Nth admission")
	flags.IntVar(&cfg.MaintenanceMinIntervalSeconds, "maintenance-min-interval", 60, "seconds between sweeps forced by low space")
	flags.IntVar(&cfg.MaintenanceIntervalSeconds, "maintenance-interval", 300, "seconds between background sweeps of the serving process")
	flags.IntVar(&cfg.LockTimeoutSeconds, "lock-timeout", 600, "seconds to wait for the maintenance lock")
	flags.IntVar(&cfg.PublicationWaitSeconds, "publication-wait", 3600, "seconds a -publish build waits for the publisher in front of it")
	flags.IntVar(&cfg.PublicationQueueMax, "publication-queue-max", 32, "publishers allowed to queue for the reservation or one landing train")
	flags.IntVar(&cfg.SpeculationDepth, "speculation-depth", 8, "landings at the front of a train verified at once, stacked")
	flags.IntVar(&cfg.CleanupTimeoutSeconds, "cleanup-timeout", 30, "seconds allowed for failure-path RPCs")
	flags.IntVar(&cfg.MaxClients, "max-clients", 256, "client connections the daemon serves at once")
	flags.IntVar(&cfg.MaxClientsPerUID, "max-clients-per-uid", 0, "of max_clients, connections one peer uid holds at once (0: min(64, max_clients))")
	flags.IntVar(&cfg.ReadOnlyClients, "read-only-clients", 0, "connections kept beside max_clients for read-only commands (0: 16)")
	flags.IntVar(&cfg.RequestTimeoutSeconds, "request-timeout", 10, "seconds a client may take to send its request")
	flags.IntVar(&cfg.ModulePinRetentionSeconds, "module-pin-retention", 7*24*3600, "seconds a submodule commit the published tip does not use stays pinned")
	flags.IntVar(&cfg.MaxAttempts, "max-attempts", 32, "rebuilds one landing may make before it gives up (exit 75)")
	flags.IntVar(&cfg.ReadonlyPluginTimeoutSeconds, "readonly-plugin-timeout", 10, "seconds each plugin call of status, list and ps may take before it fails naming the operation")
	flags.IntVar(&cfg.SweepTimeoutSeconds, "sweep-timeout", 60, "seconds one sweep may hold the maintenance lock before it stops removing (exit 75)")
	flags.Uint64Var(&cfg.QuotaBytes, "quota-bytes", 0, "the service's configured user quota (0: none configured)")
	flags.IntVar(&cfg.RestoreTimeoutSeconds, "restore-timeout", 1800, "seconds one project's restore (its seed) may run after a store loss before it is killed and retried later")
	flags.IntVar(&cfg.ReapIntervalSeconds, "reap-interval", 60, "seconds between the daemon's removals of abandoned transient snapshots")
	flags.IntVar(&cfg.WorktreeReapIntervalSeconds, "worktree-reap-interval", 60, "period of the clients' reaper timers and of the daemon's registration watch (stale-registration after 2 periods without mountpoint)")
	var protect, projectPaths, allowedMounts stringList
	flags.Var(&protect, "protect", "snapshot name every sweep keeps (repeatable)")
	flags.Var(&projectPaths, "project-path", "directory under which project build paths may lie (repeatable)")
	flags.Var(&allowedMounts, "allowed-mount", "directory under which project files may declare landing.mounts (repeatable)")
	flags.StringVar(&cfg.Control, "control", defaultControl, "the daemon's control socket for clients")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	cfg.Protect = protect
	cfg.ProjectPaths = projectPaths
	cfg.AllowedMounts = allowedMounts
	if flags.NArg() != 0 || !absolute(*out) {
		return usageError{errors.New("init requires an absolute -config path and no positional arguments")}
	}
	if err := cfg.validate(); err != nil {
		return usageError{err}
	}
	for _, dir := range []string{cfg.Root, filepath.Dir(cfg.Socket), cfg.State, cfg.leaseDir(), cfg.lockDir(), cfg.mountDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			return fmt.Errorf("init: create %s: %w", dir, err)
		}
	}
	if cfg.Projects != "" {
		if err := os.MkdirAll(cfg.Projects, 0750); err != nil {
			return fmt.Errorf("init: create projects %s: %w", cfg.Projects, err)
		}
	}
	if cfg.WorktreeLayers != "" {
		if err := os.MkdirAll(cfg.WorktreeLayers, 0750); err != nil {
			return fmt.Errorf("init: create worktree layers %s: %w", cfg.WorktreeLayers, err)
		}
		// setgid: layers stay in this directory's group (the clients' group),
		// whatever the service's primary group is.
		if err := os.Chmod(cfg.WorktreeLayers, 0750|os.ModeSetgid); err != nil {
			return fmt.Errorf("init: chmod worktree layers %s: %w", cfg.WorktreeLayers, err)
		}
	}
	if err := os.MkdirAll(cfg.View, 0755); err != nil {
		return fmt.Errorf("init: create view %s: %w", cfg.View, err)
	}
	if entries, err := os.ReadDir(cfg.View); err != nil || len(entries) != 0 {
		return fmt.Errorf("init: view %s must be an empty directory (err=%v)", cfg.View, err)
	}
	if cfg.LogFile != "" {
		// 0750: the group (the clients) reads the audit log (explain, logs).
		if err := os.MkdirAll(filepath.Dir(cfg.LogFile), 0750); err != nil {
			return fmt.Errorf("init: create log directory: %w", err)
		}
	}
	if err := migrateState(&cfg); err != nil { // a new state: records this release's format
		return fmt.Errorf("init: %w", err)
	}
	// R7: the store's identity, compared by the daemon at every start.
	if err := writeStoreID(&cfg); err != nil {
		return fmt.Errorf("init: %w", err)
	}
	data, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	file, err := os.OpenFile(*out, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return fmt.Errorf("init: create config %s (refusing to overwrite): %w", *out, err)
	}
	_, werr := file.Write(append(data, '\n'))
	if err := errors.Join(werr, file.Sync(), file.Close()); err != nil {
		return fmt.Errorf("init: write config %s: %w", *out, err)
	}
	fmt.Fprintln(clientStdout, *out)
	return nil
}

type stringList []string

func (s *stringList) String() string     { return strings.Join(*s, ",") }
func (s *stringList) Set(v string) error { *s = append(*s, v); return nil }
