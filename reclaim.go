package main

import (
	"context"
	"os"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
	"github.com/containerd/containerd/v2/core/snapshots"
)

// A request's transient snapshots (build-, ckpt-, arch-, rest-) carry the
// request's id as the first 16 hex digits of their managed id, so the daemon
// can reclaim exactly them once the request has ended, however it ended,
// without waiting for a general sweep.
const requestEnv = "BUILD_SNAPSHOTTER_REQUEST"

var requestID = regexp.MustCompile(`^[0-9a-f]{16}$`)

// snapshotID is the 32-hex id of a new managed snapshot: the request's id
// followed by random digits inside a daemon request, random otherwise.
func snapshotID() string {
	if id := os.Getenv(requestEnv); requestID.MatchString(id) {
		return id + newID()[:16]
	}
	return newID()
}

// inflight counts the snapshot-creating calls the in-process plugin server is
// executing, by key, so the daemon reclaims a request's snapshots only after
// the server has finished creating them (a client killed mid-Prepare does not
// stop the server from completing it).
var inflight = struct {
	sync.Mutex
	cond *sync.Cond
	keys map[string]int
}{keys: map[string]int{}}

func init() { inflight.cond = sync.NewCond(&inflight.Mutex) }

func trackCall(key string) func() {
	inflight.Lock()
	inflight.keys[key]++
	inflight.Unlock()
	return func() {
		inflight.Lock()
		if inflight.keys[key]--; inflight.keys[key] == 0 {
			delete(inflight.keys, key)
		}
		inflight.cond.Broadcast()
		inflight.Unlock()
	}
}

func waitCalls(id string) {
	inflight.Lock()
	defer inflight.Unlock()
	for {
		busy := false
		for key := range inflight.keys {
			if strings.Contains(key, id) {
				busy = true
			}
		}
		if !busy {
			return
		}
		inflight.cond.Wait()
	}
}

// Prepare and View are tracked; under BUILD_SNAPSHOTTER_TEST_FAULT=slow-prepare
// Prepare is held for BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS (default 1), so a
// test can end a client while the server has not yet created the snapshot.
func (b backend) Prepare(ctx context.Context, key, parent string, opts ...snapshots.Opt) ([]mount.Mount, error) {
	defer trackCall(key)()
	if os.Getenv(testFaultEnv) == "slow-prepare" {
		seconds, err := strconv.Atoi(os.Getenv("BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS"))
		if err != nil || seconds < 1 {
			seconds = 1
		}
		time.Sleep(time.Duration(seconds) * time.Second)
	}
	return b.Snapshotter.Prepare(ctx, key, parent, opts...)
}

func (b backend) View(ctx context.Context, key, parent string, opts ...snapshots.Opt) ([]mount.Mount, error) {
	defer trackCall(key)()
	return b.Snapshotter.View(ctx, key, parent, opts...)
}

// reclaimRequest removes the managed snapshots of request id whose lease is
// free, after the server's calls for them have finished.
func reclaimRequest(cfg *Config, id string) {
	waitCalls(id)
	log := logger.With("request", id)
	sn, closeConn, err := dial(cfg)
	if err != nil {
		log.Error("reclaim request snapshots: dial plugin", "error", err)
		return
	}
	defer closeConn()
	ctx, cancel := context.WithTimeout(context.Background(), cfg.cleanupTimeout())
	defer cancel()
	var names []string
	err = sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error {
		if prefix := managedName.FindString(info.Name); prefix != "" && strings.HasPrefix(prefix[strings.IndexByte(prefix, '-')+1:], id) {
			names = append(names, info.Name)
		}
		return nil
	})
	if err != nil {
		log.Error("reclaim request snapshots: list", "error", err)
		return
	}
	for _, name := range names {
		path := leasePath(cfg, name)
		held, lease, err := probeLease(path)
		if err != nil || held {
			log.Warn("request snapshot still leased or lease unreadable; left to the sweep", "snapshot", name, "held", held, "error", err)
			continue
		}
		if err := sn.Remove(ctx, name); err != nil {
			log.Error("reclaim request snapshot failed; left to the sweep", "snapshot", name, "error", err)
		} else {
			log.Info("reclaimed snapshot of an ended request", "snapshot", name)
			_ = os.Remove(path)
		}
		if lease != nil {
			lease.Close()
		}
	}
}
