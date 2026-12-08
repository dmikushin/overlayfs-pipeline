package main

import (
	"cmp"
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// A ticket queue orders competing publishers. Each publisher takes a
// sequence-numbered ticket file and flocks it for as long as it lives; live
// tickets in sequence order are the queue. Tickets whose flock is free belong
// to dead holders and are discarded. Arrival order is service order.
//
// Two kinds of queue use it: the publication reservation of `run -publish`
// (the lowest live ticket owns head) and the landing trains of `train`, where
// a ticket also carries its holder's speculative candidate for the successor.
type ticketQueue struct {
	dir  string // ticket files and the `next` counter
	lock string // file in the lock directory serializing ticket creation, writes and scans
	what string // name used in diagnostics
}

func publicationQueue(cfg *Config) ticketQueue {
	return ticketQueue{filepath.Join(cfg.lockDir(), "publication.queue"), "publication.queue.lock", "publication"}
}

// ticket is one live queue entry; data is what its holder last wrote into the
// ticket file (empty until it writes).
type ticket struct {
	seq  uint64
	data string
}

type heldTicket struct {
	file *os.File
	path string
	seq  uint64
}

func (t *heldTicket) release() {
	if t == nil {
		return
	}
	killPoint("ticket-releasing")
	_ = os.Remove(t.path)
	t.file.Close()
}

func (q ticketQueue) withLock(cfg *Config, fn func() error) error {
	lock, err := lockFile(cfg, q.lock, unix.LOCK_EX, cfg.lockTimeout(), q.what+" queue")
	if err != nil {
		return err
	}
	defer lock.Close()
	return fn()
}

func (q ticketQueue) path(seq uint64) string {
	return filepath.Join(q.dir, fmt.Sprintf("%020d.ticket", seq))
}

// scan returns the live tickets in arrival order, discarding tickets whose
// holders are gone. Must run under the queue lock.
func (q ticketQueue) scan() ([]ticket, error) {
	entries, err := os.ReadDir(q.dir)
	if err != nil {
		return nil, err
	}
	var live []ticket
	for _, entry := range entries {
		seqText, ok := strings.CutSuffix(entry.Name(), ".ticket")
		if !ok {
			continue
		}
		seq, err := strconv.ParseUint(seqText, 10, 64)
		if err != nil {
			continue
		}
		path := filepath.Join(q.dir, entry.Name())
		held, file, err := probeLease(path)
		if err != nil {
			return nil, err
		}
		if !held {
			if file != nil {
				killPoint("ticket-discarding")
				_ = os.Remove(path)
				file.Close()
				logger.Warn("discarded ticket of a dead holder", "queue", q.what, "ticket", seq)
			}
			continue
		}
		data, err := os.ReadFile(path)
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return nil, err
		}
		live = append(live, ticket{seq, string(data)})
	}
	slices.SortFunc(live, func(a, b ticket) int { return cmp.Compare(a.seq, b.seq) })
	return live, nil
}

// enqueue takes a ticket at the end of the queue. Arrival is refused at once
// when publication_queue_max tickets are already live.
func (q ticketQueue) enqueue(cfg *Config) (*heldTicket, error) {
	if err := os.MkdirAll(q.dir, 0700); err != nil {
		return nil, err
	}
	var t *heldTicket
	err := q.withLock(cfg, func() error {
		live, err := q.scan()
		if err != nil {
			return err
		}
		if len(live) >= cfg.PublicationQueueMax {
			return refusal{fmt.Errorf("%s queue full: %d tickets queued, publication_queue_max=%d; retry later", q.what, len(live), cfg.PublicationQueueMax)}
		}
		next, valid, err := atoiFile(filepath.Join(q.dir, "next"))
		if err != nil {
			return err
		}
		if !valid {
			next = 0
		}
		seq := uint64(next)
		if len(live) != 0 && live[len(live)-1].seq >= seq {
			seq = live[len(live)-1].seq + 1
		}
		if err := writeAtomic(filepath.Join(q.dir, "next"), []byte(strconv.FormatUint(seq+1, 10)+"\n")); err != nil {
			return err
		}
		path := q.path(seq)
		file, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR|syscall.O_CLOEXEC, 0600)
		if err != nil {
			return err
		}
		killPoint("ticket-created")
		if err := unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
			file.Close()
			os.Remove(path)
			return err
		}
		t = &heldTicket{file: file, path: path, seq: seq}
		return nil
	})
	return t, err
}

// write replaces the data of the holder's own ticket under the queue lock, so
// a scan never reads a torn record.
func (q ticketQueue) write(cfg *Config, t *heldTicket, data string) error {
	return q.withLock(cfg, func() error {
		if err := t.file.Truncate(0); err != nil {
			return err
		}
		killPoint("ticket-truncated")
		_, err := t.file.WriteAt([]byte(data), 0)
		return err
	})
}

// holders names the pids holding a ticket, for refusals.
func (q ticketQueue) holders(seq uint64) string {
	file, err := os.Open(q.path(seq))
	if err != nil {
		return "unknown"
	}
	defer file.Close()
	return lockHolders(file)
}

// depth counts live tickets, for status.
func (q ticketQueue) depth(cfg *Config) (int, error) {
	if _, err := os.Stat(q.dir); errors.Is(err, os.ErrNotExist) {
		return 0, nil
	}
	depth := 0
	err := q.withLock(cfg, func() error {
		live, err := q.scan()
		depth = len(live)
		return err
	})
	return depth, err
}

// reserve enqueues on the publication queue and waits until this ticket is
// first, so one `run -publish` at a time reads head, builds and publishes.
// The wait is bounded by publication_wait_seconds; the refusal exits 75 and
// names the holder of the first ticket.
func reserve(ctx context.Context, cfg *Config) (*heldTicket, error) {
	q := publicationQueue(cfg)
	t, err := q.enqueue(cfg)
	if err != nil {
		return nil, err
	}
	deadline := time.Now().Add(cfg.publicationWait())
	announced := false
	for {
		var ahead []uint64
		err := q.withLock(cfg, func() error {
			live, err := q.scan()
			for _, other := range live {
				if other.seq < t.seq {
					ahead = append(ahead, other.seq)
				}
			}
			return err
		})
		if err != nil {
			t.release()
			return nil, err
		}
		if len(ahead) == 0 {
			logger.Info("publication reservation acquired", "ticket", t.seq)
			return t, nil
		}
		if !announced {
			logger.Info("waiting for publication reservation", "ticket", t.seq, "ahead", len(ahead))
			announced = true
		}
		if time.Now().After(deadline) || ctx.Err() != nil {
			testPause("reserve-timeout")
			// Name the holder from a fresh scan under the queue lock: the
			// ticket seen above may have been released since.
			holders, changed := "unknown", false
			_ = q.withLock(cfg, func() error {
				live, err := q.scan()
				if err != nil {
					return err
				}
				for _, other := range live {
					if other.seq < t.seq {
						holders = q.holders(other.seq)
						return nil
					}
				}
				changed = true
				return nil
			})
			t.release()
			if changed {
				return nil, refusal{fmt.Errorf("publication queue saturated: waited %s (publication_wait_seconds); the queue changed just now (the publisher ahead finished); retry", cfg.publicationWait())}
			}
			return nil, refusal{fmt.Errorf("publication queue saturated: waited %s (publication_wait_seconds) with %d publishers still ahead; the reservation is held by pids %s", cfg.publicationWait(), len(ahead), holders)}
		}
		time.Sleep(20 * time.Millisecond)
	}
}
