//go:build recorder

package engine

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

type waitGoldenCase struct {
	Args      []string `json:"args"`
	Namespace bool     `json:"namespace,omitempty"`
	Exit      int      `json:"exit,omitempty"`
	Error     string   `json:"error,omitempty"`
}

type workerGoldenCase struct {
	Args      []string `json:"args"`
	Namespace bool     `json:"namespace,omitempty"`
	Setup     string   `json:"setup,omitempty"`
	Exit      int      `json:"exit,omitempty"`
	Error     string   `json:"error,omitempty"`
}

type isolationGoldenCase struct {
	Name       string            `json:"name"`
	Config     json.RawMessage   `json:"config,omitempty"`
	Validation string            `json:"validation"`
	Isolation  json.RawMessage   `json:"isolation,omitempty"`
	Env        map[string]string `json:"env,omitempty"`
	Claims     map[string]string `json:"claims,omitempty"`
	Payload     json.RawMessage   `json:"payload,omitempty"`
	ProbeArgs   []string          `json:"probe_args,omitempty"`
	RootLayout  []string          `json:"root_layout,omitempty"`
	Mounts      json.RawMessage   `json:"mounts,omitempty"`
	ProbeScript string            `json:"probe_script,omitempty"`
	Wait        *waitGoldenCase   `json:"wait,omitempty"`
	Worker      *workerGoldenCase `json:"worker,omitempty"`
}

const workerFixtureRoot = "/dev/shm/isolation-golden/err"

// setupWorkerFixture builds the case's fixture directory; the C++ test builds
// the same layout.
func setupWorkerFixture(t *testing.T, setup string) {
	t.Helper()
	mk := func(path string) {
		if err := os.MkdirAll(path, 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(path, 0755); err != nil {
			t.Fatal(err)
		}
	}
	// A previous case can leave a root-owned read-only file; restoring the
	// fixture root's mode makes RemoveAll possible.
	if err := os.Chmod(workerFixtureRoot, 0755); err == nil {
		if err := os.RemoveAll(workerFixtureRoot); err != nil {
			t.Fatal(err)
		}
	}
	mk(workerFixtureRoot)
	if setup == "" || setup == "none" {
		return
	}
	if setup == "file" {
		path := filepath.Join(workerFixtureRoot, "file")
		if err := os.WriteFile(path, []byte("x"), 0644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(path, 0644); err != nil {
			t.Fatal(err)
		}
		return
	}
	mk(filepath.Join(workerFixtureRoot, "empty"))
	switch setup {
	case "empty", "missing":
	case "symlink":
		mk(filepath.Join(workerFixtureRoot, "target"))
		if err := os.Symlink(filepath.Join(workerFixtureRoot, "target"), filepath.Join(workerFixtureRoot, "link")); err != nil {
			t.Fatal(err)
		}
	case "nonempty":
		mk(filepath.Join(workerFixtureRoot, "nonempty"))
		if err := os.WriteFile(filepath.Join(workerFixtureRoot, "nonempty", "x"), []byte("x"), 0644); err != nil {
			t.Fatal(err)
		}
	case "expose-symlink":
		mk(filepath.Join(workerFixtureRoot, "expose-real"))
		if err := os.Symlink(filepath.Join(workerFixtureRoot, "expose-real"), filepath.Join(workerFixtureRoot, "expose-link")); err != nil {
			t.Fatal(err)
		}
	case "expose-file":
		path := filepath.Join(workerFixtureRoot, "expose-file")
		if err := os.WriteFile(path, []byte("x"), 0644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(path, 0644); err != nil {
			t.Fatal(err)
		}
	case "covered-file":
		mk(filepath.Join(workerFixtureRoot, "covered"))
		if err := os.WriteFile(filepath.Join(workerFixtureRoot, "covered", "file"), []byte("x"), 0644); err != nil {
			t.Fatal(err)
		}
	case "fork", "fork-fail-script", "fork-fail-signal":
		mk(filepath.Join(workerFixtureRoot, "view"))
		mk(filepath.Join(workerFixtureRoot, "lower"))
		mk(filepath.Join(workerFixtureRoot, "upper"))
		mk(filepath.Join(workerFixtureRoot, "work"))
		hello := filepath.Join(workerFixtureRoot, "lower", "hello")
		if err := os.WriteFile(hello, []byte("from-lower\n"), 0644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(hello, 0644); err != nil {
			t.Fatal(err)
		}
		if setup == "fork-fail-script" || setup == "fork-fail-signal" {
			body := "#!/bin/sh\nexit 3\n"
			name := "forkfail"
			if setup == "fork-fail-signal" {
				body = "#!/bin/sh\nkill -TERM $$\n"
				name = "forksig"
			}
			script := filepath.Join(workerFixtureRoot, name)
			if err := os.WriteFile(script, []byte(body), 0755); err != nil {
				t.Fatal(err)
			}
			if err := os.Chmod(script, 0755); err != nil {
				t.Fatal(err)
			}
		}
	default:
		t.Fatalf("unknown worker fixture setup %q", setup)
	}
}

// recordWorker runs Go's binary with the case's full CLI arguments under the
// case's fixture setup and records its exit status and error record.
func recordWorker(t *testing.T, item *isolationGoldenCase) {
	t.Helper()
	worker := os.Getenv("ISOLATION_GO_WORKER")
	if worker == "" {
		t.Fatalf("%s: ISOLATION_GO_WORKER is required to record the worker refusal", item.Name)
	}
	setupWorkerFixture(t, item.Worker.Setup)
	args := []string{"-w"}
	if item.Worker.Namespace {
		args = append(args, "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork")
	}
	args = append(args, worker)
	for _, arg := range item.Worker.Args {
		args = append(args, strings.ReplaceAll(arg, "@FUSE_BIN@", os.Getenv("WS_FUSE_BIN")))
	}
	cmd := exec.Command("/usr/bin/setsid", args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	err := cmd.Run()
	code := 0
	if err != nil {
		var exit *exec.ExitError
		if !errors.As(err, &exit) {
			t.Fatalf("%s: %v", item.Name, err)
		}
		code = exit.ExitCode()
	}
	item.Worker.Exit = code
	item.Worker.Error = normalizeWait(stderr.String())
}

// normalizeWait strips the varying time= and the process's own pid from Go's
// mount-worker-wait error record.
func normalizeWait(text string) string {
	text = strings.TrimRight(text, "\n")
	if rest, ok := strings.CutPrefix(text, "time="); ok {
		if space := strings.IndexByte(rest, ' '); space >= 0 {
			text = rest[space:]
		}
	}
	const marker = "is pid "
	if at := strings.Index(text, marker); at >= 0 {
		start := at + len(marker)
		end := start
		for end < len(text) && text[end] >= '0' && text[end] <= '9' {
			end++
		}
		if end > start && end < len(text) && text[end] == ',' {
			text = text[:start] + "<pid>" + text[end:]
		}
	}
	return text
}

// recordWait runs Go's mount-worker-wait with the case's arguments and records
// its exit status and error record.
func recordWait(t *testing.T, item *isolationGoldenCase) {
	t.Helper()
	worker := os.Getenv("ISOLATION_GO_WORKER")
	if worker == "" {
		t.Fatalf("%s: ISOLATION_GO_WORKER is required to record mount-worker-wait", item.Name)
	}
	args := []string{"-w"}
	if item.Wait.Namespace {
		args = append(args, "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork")
	}
	args = append(args, worker, "mount-worker-wait")
	args = append(args, item.Wait.Args...)
	cmd := exec.Command("/usr/bin/setsid", args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	err := cmd.Run()
	code := 0
	if err != nil {
		var exit *exec.ExitError
		if !errors.As(err, &exit) {
			t.Fatalf("%s: %v", item.Name, err)
		}
		code = exit.ExitCode()
	}
	item.Wait.Exit = code
	item.Wait.Error = normalizeWait(stderr.String())
}

// recordRootLayout runs Go's mount-worker on PAYLOAD under a user, mount and
// PID namespace and records the minimal root layout its command sees.
func recordRootLayout(t *testing.T, item *isolationGoldenCase, goldenDir string) {
	t.Helper()
	worker := os.Getenv("ISOLATION_GO_WORKER")
	if worker == "" {
		t.Fatalf("%s: ISOLATION_GO_WORKER is required to record the minimal root layout", item.Name)
	}
	probe_name := item.ProbeScript
	if probe_name == "" {
		probe_name = "root_layout_probe.sh"
	}
	probe, err := os.ReadFile(filepath.Join(goldenDir, probe_name))
	if err != nil {
		t.Fatal(err)
	}
	var iso isolation
	if err := json.Unmarshal(item.Payload, &iso); err != nil {
		t.Fatalf("%s: %v", item.Name, err)
	}
	if len(iso.Exposes) == 0 {
		t.Fatalf("%s: a layout payload needs an exposed view", item.Name)
	}
	target := iso.Exposes[0].Dir
	for _, ex := range iso.Exposes {
		if !strings.HasPrefix(ex.Dir, "/dev/shm/isolation-golden/") {
			t.Fatalf("%s: expose %s is not under the fixture root", item.Name, ex.Dir)
		}
		if err := os.RemoveAll(ex.Dir); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(ex.Dir, 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(ex.Dir, 0755); err != nil {
			t.Fatal(err)
		}
	}
	mounts := "[]"
	if len(item.Mounts) != 0 {
		mounts = strings.ReplaceAll(string(item.Mounts), "@FUSE_BIN@", os.Getenv("WS_FUSE_BIN"))
		var parsed []struct {
			Type    string   `json:"Type"`
			Options []string `json:"Options"`
		}
		if err := json.Unmarshal([]byte(mounts), &parsed); err != nil {
			t.Fatalf("%s: %v", item.Name, err)
		}
		for _, mount := range parsed {
			if mount.Type != "fuse-overlayfs-fork" {
				continue
			}
			for _, option := range mount.Options {
				key, value, _ := strings.Cut(option, "=")
				if key != "lowerdir" && key != "upperdir" && key != "workdir" {
					continue
				}
				for _, dir := range strings.Split(value, ":") {
					if !strings.HasPrefix(dir, "/dev/shm/isolation-golden/") {
						t.Fatalf("%s: fork fixture %s is not under the fixture root", item.Name, dir)
					}
					if err := os.RemoveAll(dir); err != nil {
						t.Fatal(err)
					}
					if err := os.MkdirAll(dir, 0755); err != nil {
						t.Fatal(err)
					}
					if err := os.Chmod(dir, 0755); err != nil {
						t.Fatal(err)
					}
					if key == "lowerdir" {
						if err := os.WriteFile(filepath.Join(dir, "hello"), []byte("from-lower\n"), 0644); err != nil {
							t.Fatal(err)
						}
						if err := os.Chmod(filepath.Join(dir, "hello"), 0644); err != nil {
							t.Fatal(err)
						}
					}
				}
			}
		}
	}
	args := []string{"-w", "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork", worker, "mount-worker",
		target, mounts, string(item.Payload), "/bin/sh", "-c", string(probe), "sh"}
	args = append(args, item.ProbeArgs...)
	cmd := exec.Command("/usr/bin/setsid", args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		t.Fatalf("%s: Go mount-worker layout: %v: %s", item.Name, err, stderr.String())
	}
	trimmed := strings.TrimRight(string(out), "\n")
	if trimmed == "" {
		item.RootLayout = []string{}
	} else {
		item.RootLayout = strings.Split(trimmed, "\n")
	}
}

var isolationEnvVars = []string{"OVERLAY_LAND_PROJECT", "OVERLAY_LAND_PATH", "OVERLAY_LAND_REPO", "OVERLAY_LAND_MODULES", "OVERLAY_LAND_TAR"}

// writeClaims sets cfg.Projects to exactly the case's claim files: every other
// *.claim is removed so one case cannot leak into the next.
func writeClaims(t *testing.T, projects string, claims map[string]string) {
	if projects == "" {
		if len(claims) != 0 {
			t.Fatal("claims given for a config with no projects directory")
		}
		return
	}
	if err := os.MkdirAll(projects, 0700); err != nil {
		t.Fatal(err)
	}
	stale, err := filepath.Glob(filepath.Join(projects, "*.claim"))
	if err != nil {
		t.Fatal(err)
	}
	for _, file := range stale {
		if err := os.Remove(file); err != nil {
			t.Fatal(err)
		}
	}
	for name, body := range claims {
		if err := os.WriteFile(filepath.Join(projects, name), []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
	}
}

type isolationDecodeCase struct {
	Name  string `json:"name"`
	Input string `json:"input"`
	Error string `json:"error"`
}

func TestIsolationGoRecorder(t *testing.T) {
	path := os.Getenv("ISOLATION_GO_GOLDEN")
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var cases []isolationGoldenCase
	if err := json.Unmarshal(data, &cases); err != nil {
		t.Fatal(err)
	}
	for i := range cases {
		if cases[i].Worker != nil {
			recordWorker(t, &cases[i])
			continue
		}
		if cases[i].Wait != nil {
			recordWait(t, &cases[i])
			continue
		}
		if len(cases[i].Payload) != 0 {
			recordRootLayout(t, &cases[i], filepath.Dir(path))
			continue
		}
		for _, key := range isolationEnvVars {
			t.Setenv(key, cases[i].Env[key])
		}
		var cfg Config
		if err := json.Unmarshal(cases[i].Config, &cfg); err != nil {
			t.Fatalf("%s: %v", cases[i].Name, err)
		}
		writeClaims(t, cfg.Projects, cases[i].Claims)
		if err := cfg.validate(); err != nil {
			cases[i].Validation = err.Error()
			cases[i].Isolation = nil
			continue
		}
		payload, err := json.Marshal(cfg.isolation())
		if err != nil {
			t.Fatalf("%s: %v", cases[i].Name, err)
		}
		cases[i].Validation = ""
		cases[i].Isolation = payload
	}
	encoded, err := json.MarshalIndent(cases, "", "  ")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, append(encoded, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	fmt.Printf("ISOLATION-GOLDEN %s\n", path)

	rows := []isolationDecodeCase{
		{Name: "wrong-network", Input: `{"covers":[],"exposes":null,"network":"no","forbidden":[],"minimal_root":false}`},
		{Name: "number-network", Input: `{"network":1}`},
		{Name: "partial-object", Input: `{"covers":`},
		{Name: "syntax", Input: `xyz`},
		{Name: "top-array", Input: `[1]`},
		{Name: "wrong-covers", Input: `{"covers":"a"}`},
		{Name: "cover-dir-number", Input: `{"covers":[{"dir":5}]}`},
		{Name: "wrong-minimal-root", Input: `{"minimal_root":"x"}`},
		{Name: "expose-number", Input: `{"exposes":[1]}`},
	}
	for i := range rows {
		var iso *isolation
		if err := json.Unmarshal([]byte(rows[i].Input), &iso); err != nil {
			rows[i].Error = err.Error()
		}
	}
	encoded, err = json.MarshalIndent(rows, "", "  ")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(os.Getenv("ISOLATION_GO_ERRORS"), append(encoded, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	fmt.Printf("ISOLATION-ERRORS %s\n", os.Getenv("ISOLATION_GO_ERRORS"))
}
