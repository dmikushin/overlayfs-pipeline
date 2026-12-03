package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"slices"
	"syscall"

	api "github.com/containerd/containerd/api/services/snapshots/v1"
	"github.com/containerd/containerd/v2/contrib/snapshotservice"
	"github.com/containerd/containerd/v2/core/mount"
	"github.com/containerd/containerd/v2/plugins/snapshots/overlay"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
)

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := dispatch(ctx, os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, "build-snapshotter:", err)
		var exit *exec.ExitError
		if errors.As(err, &exit) && exit.ExitCode() > 0 {
			os.Exit(exit.ExitCode())
		}
		os.Exit(1)
	}
}

func dispatch(ctx context.Context, args []string) error {
	if len(args) == 0 {
		return errors.New("expected serve, head or run; use <command> -h for options")
	}
	command, args := args[0], args[1:]
	if command == "list" || command == "sweep" || command == "remove" {
		return manage(ctx, command, args)
	}
	if command == "mount-worker" {
		return mounted(ctx, args)
	}
	flags := flag.NewFlagSet(command, flag.ContinueOnError)
	var state, socket, root, path, generation, commit string
	var publish bool
	switch command {
	case "serve":
		flags.StringVar(&root, "root", "", "absolute path to dedicated OverlayFS backend storage")
		flags.StringVar(&socket, "socket", "", "absolute path to a new Unix socket in a private directory")
	case "head", "run":
		flags.StringVar(&state, "state", "", "absolute path to publication state; one directory per build tree")
		if command == "run" {
			flags.StringVar(&socket, "socket", "", "absolute path to the dedicated plugin Unix socket (not the containerd socket)")
			flags.StringVar(&path, "path", "", "absolute path to an existing empty mount directory")
			flags.StringVar(&generation, "generation", "", "committed parent; defaults to current head")
			flags.BoolVar(&publish, "publish", false, "commit and publish only after the command exits zero")
			flags.StringVar(&commit, "commit", "", "commit a named snapshot without updating head (requires explicit -generation, empty for seed)")
		}
	default:
		return fmt.Errorf("unknown command %q", command)
	}
	if err := flags.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if command == "serve" {
		if flags.NArg() != 0 || !absolute(root) || !absolute(socket) {
			return errors.New("serve requires absolute -root and -socket, and no positional arguments")
		}
		return serve(ctx, root, socket)
	}
	if !absolute(state) {
		return errors.New("expected an absolute, canonical -state path")
	}
	if command == "head" {
		if flags.NArg() != 0 {
			return errors.New("head takes no positional arguments")
		}
		head, err := readHead(state)
		if err == nil {
			fmt.Println(head)
		}
		return err
	}
	if !absolute(socket) || !absolute(path) || flags.NArg() == 0 {
		return errors.New("run requires absolute -socket and -path, followed by -- command [args...]")
	}
	if commit != "" && publish {
		return errors.New("-commit and -publish are mutually exclusive")
	}
	return runBuild(ctx, state, socket, path, generation, commit, publish, flags.Args())
}

func absolute(path string) bool {
	return filepath.IsAbs(path) && filepath.Clean(path) == path && path != "/"
}

func serve(ctx context.Context, root, socket string) error {
	dir, err := os.Stat(filepath.Dir(socket))
	if err != nil {
		return fmt.Errorf("inspect socket directory: %w", err)
	}
	if !dir.IsDir() || dir.Mode().Perm()&0077 != 0 || int(dir.Sys().(*syscall.Stat_t).Uid) != os.Geteuid() {
		return errors.New("socket directory must be private and owned by the plugin user")
	}
	// Acquire the socket before opening the backend. Never unlink another server's socket.
	listener, err := net.Listen("unix", socket)
	if err != nil {
		return fmt.Errorf("listen on plugin socket: %w", err)
	}
	defer listener.Close()
	backend, err := overlay.NewSnapshotter(root)
	if err != nil {
		return fmt.Errorf("open OverlayFS backend: %w", err)
	}
	defer backend.Close()
	server := grpc.NewServer()
	api.RegisterSnapshotsServer(server, snapshotservice.FromSnapshotter(backend))
	go func() { <-ctx.Done(); server.GracefulStop() }()
	return server.Serve(listener)
}

func connect(socket string) (*grpc.ClientConn, error) {
	return grpc.NewClient("unix://"+socket, grpc.WithTransportCredentials(insecure.NewCredentials()))
}

func execute(ctx context.Context, path string, mounts []mount.Mount, args []string, leases ...*os.File) error {
	payload, err := json.Marshal(mounts)
	if err != nil {
		return err
	}
	executable, err := os.Executable()
	if err != nil {
		return err
	}
	// PID namespace ensures background children cannot outlive a completed build.
	cmd := exec.CommandContext(ctx, "unshare", append([]string{"--user", "--map-root-user", "--mount", "--propagation", "private", "--pid", "--fork", "--kill-child", executable, "mount-worker", path, string(payload)}, args...)...)
	// Linux delivers Pdeathsig when the creating OS thread exits. Keep
	// that thread alive until unshare has reaped the namespace worker.
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
	cmd.ExtraFiles = leases
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	return cmd.Run()
}

func mounted(ctx context.Context, args []string) error {
	if len(args) < 3 || !absolute(args[0]) {
		return errors.New("invalid mount-worker arguments")
	}
	path := args[0]
	resolved, err := filepath.EvalSymlinks(path)
	if err != nil {
		return err
	}
	if resolved != path {
		return errors.New("mount path cannot contain symlinks")
	}
	entries, err := os.ReadDir(path)
	if err != nil {
		return err
	}
	if len(entries) != 0 {
		return errors.New("mount path must be empty")
	}
	var mounts []mount.Mount
	if err := json.Unmarshal([]byte(args[1]), &mounts); err != nil {
		return err
	}
	// The mount worker always runs in a user namespace, unlike the RPC server.
	for i := range mounts {
		if mounts[i].Type == "overlay" && !slices.Contains(mounts[i].Options, "userxattr") {
			mounts[i].Options = append(mounts[i].Options, "userxattr")
		}
	}
	if err := mount.All(mounts, path); err != nil {
		return fmt.Errorf("mount snapshot at %s: %w", path, err)
	}
	// The namespace ends before execute returns; manual unmounting here would race descendants.
	cmd := exec.CommandContext(ctx, args[2], args[3:]...)
	cmd.Dir = path
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	return cmd.Run()
}
