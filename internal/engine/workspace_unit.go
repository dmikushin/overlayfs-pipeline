package engine

// The caller's own systemd user manager: the Workspace CLI runs in the host's
// namespaces as the caller (folder.go's comment above userManager explains why
// the daemon's version differs), so `systemctl --user` reaches it directly.

import (
	"context"
	"errors"
	"fmt"
	"os"
	"strings"
)

// systemdVerb is the systemctl subcommand this code runs. A test replaces it
// with a fixture: the Go tests run where no user manager may answer, and the
// Python fixture they compare with needs the same one.
var systemdVerb = func(ctx context.Context, verb string, args ...string) (string, int, error) {
	return workspaceSystemctl(ctx, append([]string{verb}, args...)...)
}

// workspaceUnitShow queries the unit as the Python client's unit_show did:
// a failed query is not evidence of a stop (SPEC §4 `ps`), except that systemd
// does not know the unit at all.
var workspaceUnitShow = func(ctx context.Context, unit string) (map[string]string, error) {
	out, code, err := systemdVerb(ctx, "show", "-p", "ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState", unit)
	if err != nil {
		return nil, err
	}
	fields := map[string]string{}
	for _, line := range strings.Split(out, "\n") {
		if k, v, ok := strings.Cut(line, "="); ok {
			fields[k] = v
		}
	}
	if code != 0 && fields["LoadState"] != "not-found" {
		return nil, fmt.Errorf("workspace: cannot inspect unit %s: systemctl exited %d: %s", unit, code, strings.TrimSpace(out))
	}
	if fields["LoadState"] != "not-found" && fields["ActiveState"] == "" {
		return nil, fmt.Errorf("workspace: cannot inspect unit %s: systemctl returned no ActiveState", unit)
	}
	return fields, nil
}

// workspaceStopUnit stops the unit and returns once it has exited: `systemctl
// stop` waits for the stop job, and the state is confirmed here, so a detach
// never happens while the sandbox can still write.
func workspaceStopUnit(ctx context.Context, unit string) (map[string]string, error) {
	stopOut, stopCode, stopErr := systemdVerb(ctx, "stop", unit)
	st, err := workspaceUnitShow(ctx, unit)
	if err != nil {
		return nil, err
	}
	if st["LoadState"] == "not-found" ||
		(st["ActiveState"] == "inactive" || st["ActiveState"] == "failed") && st["MainPID"] == "0" {
		return st, nil
	}
	return nil, fmt.Errorf("workspace: cannot confirm unit %s stopped (state %s, pid %s, stop exit %d: %s): %v",
		unit, st["ActiveState"], st["MainPID"], stopCode, strings.TrimSpace(stopOut), stopErr)
}

// workspaceSystemctl runs `systemctl --user ARGS` for the caller and returns
// its combined output and exit status.
func workspaceSystemctl(ctx context.Context, args ...string) (string, int, error) {
	return workspaceUserTool(ctx, "systemctl", append([]string{"--user"}, args...)...)
}

// workspaceUserTool runs NAME ARGS in the caller's own environment (as the
// Python tool's user_env did), filling a missing XDG_RUNTIME_DIR or bus address
// in from the uid's runtime directory, and returns its combined output and exit
// status.
func workspaceUserTool(ctx context.Context, name string, args ...string) (string, int, error) {
	run := fmt.Sprintf("/run/user/%d", os.Getuid())
	env := scrubEnv(os.Environ())
	setDefault := func(k, v string) {
		if os.Getenv(k) != "" {
			return
		}
		for i, kv := range env {
			if strings.HasPrefix(kv, k+"=") {
				env[i] = k + "=" + v
				return
			}
		}
		env = append(env, k+"="+v)
	}
	setDefault("XDG_RUNTIME_DIR", run)
	setDefault("DBUS_SESSION_BUS_ADDRESS", "unix:path="+run+"/bus")
	cmd := sessionCommand(name, args...)
	cmd.Env = env
	cmd.Dir = "/"
	out, err := cmd.CombinedOutput()
	if ctx.Err() != nil {
		return string(out), -1, ctx.Err()
	}
	if err == nil {
		return string(out), 0, nil
	}
	var exit interface{ ExitCode() int }
	if errors.As(err, &exit) {
		return string(out), exit.ExitCode(), nil
	}
	return string(out), -1, err
}
