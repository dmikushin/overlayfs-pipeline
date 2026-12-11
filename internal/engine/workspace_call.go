package engine

// workspaceCall runs one client request through the daemon's control socket
// (call, daemon.go) and returns what the request printed on its standard
// output and its exit status. The output goes to a temporary file that is read
// here and then deleted: call takes *os.File descriptors, and a pipe would need
// a reader goroutine to avoid a short-buffer deadlock.

import (
	"context"
	"os"
)

func workspaceCall(ctx context.Context, argv []string) (out string, code int, err error) {
	tmp, err := os.CreateTemp("", "workspace-")
	if err != nil {
		return "", 0, err
	}
	defer os.Remove(tmp.Name())
	defer tmp.Close()
	code, err = call(ctx, argv, os.Stdin, tmp, os.Stderr)
	if err != nil {
		return "", code, err
	}
	if _, serr := tmp.Seek(0, 0); serr != nil {
		return "", code, serr
	}
	data, rerr := os.ReadFile(tmp.Name())
	if rerr != nil {
		return "", code, rerr
	}
	return string(data), code, nil
}
