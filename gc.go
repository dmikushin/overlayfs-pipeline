package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"

	"golang.org/x/sys/unix"

	api "github.com/containerd/containerd/api/services/snapshots/v1"
	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/containerd/v2/core/snapshots/proxy"
)

var managedBuildName = regexp.MustCompile(`^build-[0-9a-f]{32}$`)

func manage(ctx context.Context, command string, args []string) error {
	flags := flag.NewFlagSet(command, flag.ContinueOnError)
	socket := flags.String("socket", "", "dedicated snapshot plugin socket")
	state := flags.String("state", "", "lease directory used by managed builds")
	apply := flags.Bool("apply", false, "remove eligible snapshots (requires exclusive access to backend)")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if !absolute(*socket) {
		return fmt.Errorf("%s requires an absolute -socket", command)
	}
	conn, err := connect(*socket)
	if err != nil {
		return err
	}
	defer conn.Close()
	sn := proxy.NewSnapshotter(api.NewSnapshotsClient(conn), "build-overlay")
	if command == "remove" {
		if flags.NArg() != 1 || *apply {
			return fmt.Errorf("remove requires exactly one snapshot name")
		}
		name := flags.Arg(0)
		info, err := sn.Stat(ctx, name)
		if err != nil {
			return err
		}
		if info.Kind != snapshots.KindCommitted {
			return fmt.Errorf("remove refuses non-committed snapshot %q (%s)", name, info.Kind)
		}
		return sn.Remove(ctx, name)
	}
	records := map[string]snapshots.Info{}
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { records[info.Name] = info; return nil }); err != nil {
		return err
	}
	names := make([]string, 0, len(records))
	for name := range records {
		names = append(names, name)
	}
	slices.Sort(names)
	if command == "list" {
		for _, name := range names {
			info := records[name]
			fmt.Printf("%s\t%s\t%s\n", name, info.Kind, info.Parent)
		}
		return nil
	}
	if flags.NArg() == 0 {
		return fmt.Errorf("sweep requires at least one protected snapshot name")
	}
	keep := map[string]bool{}
	var protect func(string) error
	protect = func(name string) error {
		if name == "" || keep[name] {
			return nil
		}
		info, ok := records[name]
		if !ok {
			return fmt.Errorf("protected snapshot or ancestor %q is missing; refusing deletion", name)
		}
		keep[name] = true
		return protect(info.Parent)
	}
	for _, name := range flags.Args() {
		if records[name].Kind != snapshots.KindCommitted {
			return fmt.Errorf("protected root %q is not committed or missing; refusing deletion", name)
		}
		if err := protect(name); err != nil {
			return err
		}
	}
	leases := map[string]*os.File{}
	defer func() {
		for _, lease := range leases {
			lease.Close()
		}
	}()
	for _, name := range names {
		if records[name].Kind == snapshots.KindCommitted {
			continue
		}
		if *state != "" && records[name].Kind == snapshots.KindActive && managedBuildName.MatchString(name) {
			lease, err := os.Open(filepath.Join(*state, name+".lease"))
			if err == nil {
				if err := unix.Flock(int(lease.Fd()), unix.LOCK_EX|unix.LOCK_NB); err == nil {
					leases[name] = lease
					continue
				}
				lease.Close()
			}
		}
		if err := protect(name); err != nil {
			return err
		}
	}
	children := map[string]int{}
	for _, info := range records {
		if info.Parent != "" {
			if _, ok := records[info.Parent]; !ok {
				return fmt.Errorf("snapshot %q has missing parent %q", info.Name, info.Parent)
			}
			children[info.Parent]++
		}
	}
	eligible := len(records) - len(keep)
	var order []string
	for len(order) < eligible {
		progress := false
		for _, name := range names {
			if _, ok := records[name]; !ok || keep[name] || children[name] != 0 {
				continue
			}
			children[records[name].Parent]--
			delete(records, name)
			order = append(order, name)
			progress = true
		}
		if !progress {
			return fmt.Errorf("cannot resolve leaf-first removal order")
		}
	}
	fmt.Printf("keeping=%d eligible=%d apply=%t\n", len(keep), len(order), *apply)
	for _, name := range order {
		if *apply {
			if err := sn.Remove(ctx, name); err != nil {
				return fmt.Errorf("remove snapshot %q: %w", name, err)
			}
			if lease := leases[name]; lease != nil {
				if err := os.Remove(lease.Name()); err != nil {
					return fmt.Errorf("remove lease for reclaimed snapshot %q: %w", name, err)
				}
			}
		}
		fmt.Println(name)
	}
	return nil
}
