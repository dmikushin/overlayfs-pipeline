package engine

// Folder leases (design amendment S5): a sandbox that works in a folder holds
// it through a lease the service records in the folder's record. While a
// live lease exists, `folder release` refuses and the folder pass does not
// reap the folder. A lease is live while its holder process exists (the same
// pid with the same start time, read from /proc) and was renewed within the
// project's folder.lease_idle_seconds; otherwise it is free and the next
// lease, release or reap treats it as absent.

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// defaultLeaseIdleSeconds: a lease not renewed for that long expires.
const defaultLeaseIdleSeconds = 300.0

type folderLease struct {
	PID   int    `json:"pid"`
	Start uint64 `json:"start"` // /proc/<pid>/stat starttime (clock ticks since boot)
	UID   int    `json:"uid"`
	Label string `json:"label,omitempty"`
	At    string `json:"at"`
	// Renewed: unix nanoseconds of the last lease or renewal.
	Renewed int64 `json:"renewed"`
}

func (p *project) folderLeaseIdle() time.Duration {
	s := defaultLeaseIdleSeconds
	if f := p.file.Folder; f != nil && f.LeaseIdleSeconds != nil {
		s = *f.LeaseIdleSeconds
	}
	return time.Duration(s * float64(time.Second))
}

// procStart returns the start time and the real uid of process pid, from
// /proc; ok is false when the process does not exist.
func procStart(pid int) (start uint64, uid int, ok bool) {
	if table, set := os.LookupEnv(hostProcsEnv); set {
		for _, e := range strings.Split(table, ",") {
			var p, u int
			var st uint64
			if n, _ := fmt.Sscanf(e, "%d:%d:%d", &p, &st, &u); n == 3 && p == pid {
				return st, u, true
			}
		}
		return 0, 0, false
	}
	return readProcStart(pid)
}

// readProcStart reads process pid in this process's /proc.
func readProcStart(pid int) (start uint64, uid int, ok bool) {
	data, err := os.ReadFile("/proc/" + strconv.Itoa(pid) + "/stat")
	if err != nil {
		return 0, 0, false
	}
	// The command name may hold spaces and parentheses: the fields after it
	// start past the last ')'. starttime is field 22, the 20th after it.
	i := strings.LastIndexByte(string(data), ')')
	if i < 0 {
		return 0, 0, false
	}
	fields := strings.Fields(string(data[i+1:]))
	if len(fields) < 20 {
		return 0, 0, false
	}
	start, err = strconv.ParseUint(fields[19], 10, 64)
	if err != nil {
		return 0, 0, false
	}
	var st syscall.Stat_t
	if err := syscall.Stat("/proc/"+strconv.Itoa(pid), &st); err != nil {
		return 0, 0, false
	}
	return start, int(st.Uid), true
}

// leaseLive: why the lease no longer holds ("" when it is live).
func leaseLive(l *folderLease, idle time.Duration) string {
	if l == nil {
		return "no lease"
	}
	start, _, ok := procStart(l.PID)
	if !ok {
		return fmt.Sprintf("holder pid %d no longer exists", l.PID)
	}
	if start != l.Start {
		return fmt.Sprintf("holder pid %d was reused by another process (start %d, leased by start %d)", l.PID, start, l.Start)
	}
	if idle > 0 {
		if since := time.Since(time.Unix(0, l.Renewed)); since > idle {
			return fmt.Sprintf("not renewed for %s (lease_idle_seconds %.0f)", since.Round(time.Second), idle.Seconds())
		}
	}
	return ""
}

func (l *folderLease) holder() string {
	return fmt.Sprintf("pid %d (uid %d, label %q, leased %s)", l.PID, l.UID, l.Label, l.At)
}

// liveLease returns the record's lease when it is live, nil otherwise.
func liveLease(cfg *Config, r *folderRecord) *folderLease {
	if r.Lease == nil {
		return nil
	}
	idle := mustLeaseIdle(cfg, r)
	if leaseLive(r.Lease, idle) != "" {
		return nil
	}
	return r.Lease
}

func leaseView(cfg *Config, r *folderRecord) map[string]any {
	if r.Lease == nil {
		return nil
	}
	idle := mustLeaseIdle(cfg, r)
	v := map[string]any{"pid": r.Lease.PID, "start": r.Lease.Start, "uid": r.Lease.UID, "label": r.Lease.Label,
		"at": r.Lease.At, "renewed": time.Unix(0, r.Lease.Renewed).UTC().Format(time.RFC3339Nano),
		"idle_seconds": idle.Seconds()}
	if why := leaseLive(r.Lease, idle); why != "" {
		v["live"] = false
		v["expired"] = why
	} else {
		v["live"] = true
	}
	return v
}

// folderLeaseCommand: lease (or renew) folder id for holder pid. The holder
// must be a process of the caller (the operator may name any). A live lease
// of another holder refuses; the same holder renews.
func folderLeaseCommand(cfg *Config, uid int, id string, pid int, label string, asJSON bool) error {
	if pid <= 0 {
		return usageError{fmt.Errorf("folder lease %s needs -pid", id)}
	}
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	start, puid, ok := procStart(pid)
	if !ok {
		return usageError{fmt.Errorf("folder lease %s refused: holder pid %d does not exist", id, pid)}
	}
	if uid != os.Geteuid() && puid != uid {
		return usageError{fmt.Errorf("folder lease %s refused: holder pid %d belongs to uid %d, not to the caller (uid %d)", id, pid, puid, uid)}
	}
	now := time.Now()
	if l := liveLease(cfg, r); l != nil {
		if l.PID != pid || l.Start != start {
			return usageError{fmt.Errorf("folder lease %s refused: it is leased by %s", id, l.holder())}
		}
		l.Renewed = now.UnixNano()
		if label != "" {
			l.Label = label
		}
	} else {
		if r.Lease != nil {
			logger.Info("folder lease: previous lease is free", "folder", id, "holder_pid", r.Lease.PID, "reason", leaseLive(r.Lease, mustLeaseIdle(cfg, r)))
		}
		r.Lease = &folderLease{PID: pid, Start: start, UID: puid, Label: label, At: now.UTC().Format(time.RFC3339), Renewed: now.UnixNano()}
		logger.Info("folder leased", "folder", id, "holder_pid", pid, "holder_uid", puid, "label", label)
	}
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	if asJSON {
		return json.NewEncoder(os.Stdout).Encode(map[string]any{"id": id, "lease": leaseView(cfg, r)})
	}
	fmt.Fprintf(os.Stdout, "leased %s by %s\n", id, r.Lease.holder())
	return nil
}

func mustLeaseIdle(cfg *Config, r *folderRecord) time.Duration {
	if p, err := loadProject(cfg, r.Project); err == nil {
		return p.folderLeaseIdle()
	}
	return time.Duration(defaultLeaseIdleSeconds * float64(time.Second))
}

// folderUnleaseCommand: drop the lease. A live lease is dropped only by its
// holder (pid given) or the operator; a free lease by anyone allowed.
func folderUnleaseCommand(cfg *Config, uid int, id string, pid int) error {
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	if r.Lease == nil {
		fmt.Fprintf(os.Stdout, "%s has no lease\n", id)
		return nil
	}
	if l := liveLease(cfg, r); l != nil && l.PID != pid && uid != os.Geteuid() {
		return usageError{fmt.Errorf("folder unlease %s refused: it is leased by %s, not by pid %d", id, l.holder(), pid)}
	}
	logger.Info("folder unleased", "folder", id, "holder_pid", r.Lease.PID, "by_pid", pid)
	r.Lease = nil
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	fmt.Fprintf(os.Stdout, "unleased %s\n", id)
	return nil
}

// A request runs as the init of its own PID namespace with its own /proc
// (supervisor.go), where a holder's pid names nothing. The daemon, in the
// host's PID namespace, therefore reads the processes a folder request may
// ask about (the -pid of a lease and the holder of every recorded lease) and
// passes them in hostProcsEnv as "pid:start:uid" entries; procStart then
// answers from that table. Without it (the daemon's own passes, an
// operator's direct call) procStart reads /proc.
const hostProcsEnv = "BUILD_SNAPSHOTTER_HOST_PROCS"

// folderHostProcs: the hostProcsEnv value for a folder request with argv.
func folderHostProcs(cfg *Config, argv []string) string {
	var pids []int
	for i := 0; i+1 < len(argv); i++ {
		if argv[i] == "-pid" {
			if p, err := strconv.Atoi(argv[i+1]); err == nil {
				pids = append(pids, p)
			}
		}
	}
	files, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	for _, file := range files {
		var r struct {
			Lease *folderLease `json:"lease"`
		}
		if data, err := os.ReadFile(file); err == nil && json.Unmarshal(data, &r) == nil && r.Lease != nil {
			pids = append(pids, r.Lease.PID)
		}
	}
	var out []string
	for _, p := range pids {
		if start, uid, ok := readProcStart(p); ok {
			out = append(out, fmt.Sprintf("%d:%d:%d", p, start, uid))
		}
	}
	return strings.Join(out, ",")
}
