package engine

import (
	"archive/tar"
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"

	"golang.org/x/sys/unix"
)

func TestGitUpDoesNotPublishBeforeSubmodulesAreAvailable(t *testing.T) {
	if root := os.Getenv("BS_TEST_MODULE_IMPORT_ROOT"); root != "" {
		cfg := &Config{Projects: filepath.Join(root, "projects"), State: filepath.Join(root, "state")}
		p := &project{cfg: cfg, name: "fixture", repo: filepath.Join(cfg.Projects, "fixture.git"), file: &projectFile{Path: filepath.Join(root, "checkout")}}
		objects, err := os.Open(os.Getenv("BS_TEST_MODULE_IMPORT_OBJECTS"))
		must(t, err)
		modules, err := os.Open(os.Getenv("BS_TEST_MODULE_IMPORT_MODULES"))
		must(t, err)
		_, err = fastForwardGitSource(cfg, p, objects, modules, os.Getenv("BS_TEST_MODULE_IMPORT_TIP"))
		must(t, err)
		return
	}
	cfg := overlayBaseTestConfig(t)
	src := t.TempDir()
	git := func(args ...string) string {
		t.Helper()
		cmd := exec.Command("git", append([]string{"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid"}, args...)...)
		out, err := cmd.CombinedOutput()
		if err != nil {
			t.Fatalf("git %v: %v: %s", args, err, out)
		}
		return strings.TrimSpace(string(out))
	}
	git("init", "-q")
	git("commit", "-qm", "base", "--allow-empty")
	old := git("rev-parse", "HEAD")
	repo := filepath.Join(cfg.Projects, "fixture.git")
	if err := createGitSourceRepository(&project{repo: repo, cfg: cfg, name: "fixture", file: &projectFile{}}, packOf(t, filepath.Join(src, ".git"), old+"\n", "--revs"), nil, old); err != nil {
		t.Fatal(err)
	}
	git("update-index", "--add", "--cacheinfo", "160000,"+old+",module")
	git("commit", "-qm", "add submodule")
	tip := git("rev-parse", "HEAD")
	file, err := os.CreateTemp(t.TempDir(), "project-*.yml")
	must(t, err)
	defer file.Close()
	_, err = fmt.Fprintf(file, "version: 1\nproject: fixture\npath: %s\n", filepath.Join(filepath.Dir(cfg.Projects), "checkout"))
	must(t, err)
	_, err = file.Seek(0, 0)
	must(t, err)
	pack := packOf(t, filepath.Join(src, ".git"), tip+"\n", "--revs")
	fileFD, err := unix.Dup(int(file.Fd()))
	must(t, err)
	packFD, err := unix.Dup(int(pack.Fd()))
	must(t, err)
	err = up(context.Background(), cfg, fileFD, packFD, -1, tip)
	if err == nil || !strings.Contains(err.Error(), "submodule module") {
		t.Fatalf("up = %v, want refusal for missing submodule", err)
	}
	got, err := gitText(repo, "rev-parse", "--verify", publishedRef)
	must(t, err)
	if got != old {
		t.Errorf("published = %s, want previous tip %s after the submodule refusal", got, old)
	}
	if !testHooksBuilt || t.Failed() {
		return
	}
	p := &project{cfg: cfg, name: "fixture", repo: repo, file: &projectFile{Path: filepath.Join(filepath.Dir(cfg.Projects), "checkout")}}
	modulePack := packOf(t, filepath.Join(src, ".git"), old+"\n", "--revs")
	info, err := modulePack.Stat()
	must(t, err)
	stream, err := os.CreateTemp(t.TempDir(), "modules")
	must(t, err)
	defer stream.Close()
	tw := tar.NewWriter(stream)
	must(t, tw.WriteHeader(&tar.Header{Name: "module.pack", Mode: 0600, Size: info.Size(), PAXRecords: map[string]string{"OVERLAY.commit": old}}))
	_, err = io.Copy(tw, modulePack)
	must(t, err)
	must(t, tw.Close())
	dir := t.TempDir()
	marker := filepath.Join(dir, "modules-ref-created.killed")
	cmd := exec.Command(os.Args[0], "-test.run=^TestGitUpDoesNotPublishBeforeSubmodulesAreAvailable$")
	cmd.Env = append(os.Environ(), "BS_TEST_MODULE_IMPORT_ROOT="+filepath.Dir(cfg.Projects),
		"BS_TEST_MODULE_IMPORT_OBJECTS="+pack.Name(), "BS_TEST_MODULE_IMPORT_MODULES="+stream.Name(),
		"BS_TEST_MODULE_IMPORT_TIP="+tip, testHookPrefix+"KILL_AT=modules-ref-created", testHookPrefix+"KILL_ONCE="+dir)
	out, err := cmd.CombinedOutput()
	var exit *exec.ExitError
	if !errors.As(err, &exit) || exit.ProcessState.Sys().(syscall.WaitStatus).Signal() != syscall.SIGKILL {
		t.Fatalf("module import child = %v, want SIGKILL: %s", err, out)
	}
	_, err = os.Stat(marker)
	must(t, err)
	got, err = gitText(repo, "rev-parse", "--verify", publishedRef)
	must(t, err)
	if got != old {
		t.Fatalf("published = %s, want previous tip %s after interrupted submodule import", got, old)
	}
	objects, err := os.Open(pack.Name())
	must(t, err)
	modules, err := os.Open(stream.Name())
	must(t, err)
	advanced, err := fastForwardGitSource(cfg, p, objects, modules, tip)
	must(t, err)
	got, err = gitText(repo, "rev-parse", "--verify", publishedRef)
	must(t, err)
	if !advanced || got != tip {
		t.Fatalf("retry advanced=%v published=%s, want new tip %s", advanced, got, tip)
	}
	must(t, p.checkModules(repo, tip, ""))
}

func gitUpModuleFixture(t *testing.T) (cfg *Config, src, module, tip string) {
	t.Helper()
	cfg = overlayBaseTestConfig(t)
	src = t.TempDir()
	git := func(args ...string) string {
		t.Helper()
		out, err := exec.Command("git", append([]string{"-C", src, "-c", "user.name=F", "-c", "user.email=f@x.invalid"}, args...)...).CombinedOutput()
		if err != nil {
			t.Fatalf("git %v: %v: %s", args, err, out)
		}
		return strings.TrimSpace(string(out))
	}
	git("init", "-q")
	git("commit", "-qm", "base", "--allow-empty")
	module = git("rev-parse", "HEAD")
	git("update-index", "--add", "--cacheinfo", "160000,"+module+",module")
	git("commit", "-qm", "add submodule")
	tip = git("rev-parse", "HEAD")
	return
}

func gitUpWithModuleStream(t *testing.T, cfg *Config, src, tip string, modules *os.File) error {
	t.Helper()
	file, err := os.CreateTemp(t.TempDir(), "p-*.yml")
	must(t, err)
	defer file.Close()
	_, err = fmt.Fprintf(file, "version: 1\nproject: fixture\npath: %s\n", filepath.Join(filepath.Dir(cfg.Projects), "checkout"))
	must(t, err)
	_, err = file.Seek(0, 0)
	must(t, err)
	pack := packOf(t, filepath.Join(src, ".git"), tip+"\n", "--revs")
	fileFD, err := unix.Dup(int(file.Fd()))
	must(t, err)
	packFD, err := unix.Dup(int(pack.Fd()))
	must(t, err)
	modFD := -1
	if modules != nil {
		modFD, err = unix.Dup(int(modules.Fd()))
		must(t, err)
	}
	return up(context.Background(), cfg, fileFD, packFD, modFD, tip)
}

func gitUpModuleStream(t *testing.T, src, commit string) *os.File {
	t.Helper()
	pack := packOf(t, filepath.Join(src, ".git"), commit+"\n", "--revs")
	info, err := pack.Stat()
	must(t, err)
	f, err := os.CreateTemp(t.TempDir(), "mods")
	must(t, err)
	t.Cleanup(func() { f.Close() })
	tw := tar.NewWriter(f)
	must(t, tw.WriteHeader(&tar.Header{Name: "module.pack", Mode: 0600, Size: info.Size(), PAXRecords: map[string]string{"OVERLAY.commit": commit}}))
	_, err = io.Copy(tw, pack)
	must(t, err)
	must(t, tw.Close())
	_, err = f.Seek(0, 0)
	must(t, err)
	return f
}

func TestGitUpFreshRefusesMissingSubmoduleWithoutPublishing(t *testing.T) {
	cfg, src, _, tip := gitUpModuleFixture(t)
	err := gitUpWithModuleStream(t, cfg, src, tip, nil)
	if err == nil || !strings.Contains(err.Error(), "submodule module") {
		t.Fatalf("fresh up without the module = %v, want submodule refusal", err)
	}
	if _, err := os.Stat(filepath.Join(cfg.Projects, "fixture.git")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("canonical repository stat after refusal = %v, want not exist", err)
	}
}

func TestGitUpFreshPublishesWithCompleteSubmoduleMirrors(t *testing.T) {
	cfg, src, module, tip := gitUpModuleFixture(t)
	upErr := gitUpWithModuleStream(t, cfg, src, tip, gitUpModuleStream(t, src, module))
	// The fixture has no snapshotter: up can publish but cannot seed.
	repo := filepath.Join(cfg.Projects, "fixture.git")
	got, err := gitText(repo, "rev-parse", "--verify", publishedRef)
	if err != nil || got != tip {
		t.Fatalf("published=%q (%v), want %s; up returned %v", got, err, tip, upErr)
	}
	p := &project{cfg: cfg, name: "fixture", repo: repo}
	must(t, p.checkModules(repo, tip, ""))
}

func TestGitUpSameTipRepairsSubmoduleMirrorsWithoutAdvancing(t *testing.T) {
	cfg, src, module, tip := gitUpModuleFixture(t)
	repo := filepath.Join(cfg.Projects, "fixture.git")
	// Seed a tip whose mirror lacks the module, as an older publication could.
	pack := func() *os.File { return packOf(t, filepath.Join(src, ".git"), tip+"\n", "--revs") }
	must(t, createGitSourceRepository(&project{repo: repo, cfg: cfg, name: "fixture", file: &projectFile{}}, pack(), nil, tip))
	p := &project{cfg: cfg, name: "fixture", repo: repo, file: &projectFile{Path: filepath.Join(filepath.Dir(cfg.Projects), "checkout")}}
	advanced, err := fastForwardGitSource(cfg, p, pack(), nil, tip)
	if err == nil || !strings.Contains(err.Error(), "submodule module") || advanced {
		t.Fatalf("same tip without the module: advanced=%v err=%v, want refusal", advanced, err)
	}
	advanced, err = fastForwardGitSource(cfg, p, pack(), gitUpModuleStream(t, src, module), tip)
	if err != nil || advanced {
		t.Fatalf("same tip with the module: advanced=%v err=%v, want repaired without advancing", advanced, err)
	}
	got, err := gitText(repo, "rev-parse", "--verify", publishedRef)
	must(t, err)
	if got != tip {
		t.Fatalf("published after mirror repair = %s, want unchanged tip %s", got, tip)
	}
	must(t, p.checkModules(repo, tip, ""))
}
