package engine

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

type extRun struct {
	Frame    string `json:"frame"`
	FDs      int    `json:"fds"`
	PackLen  int    `json:"pack_len"`
	PackSHA  string `json:"pack_sha256"`
	PackObjs string `json:"pack_objs"`
	Stdout   string `json:"stdout"`
	Stderr   string `json:"stderr"`
	Exit     int    `json:"exit"`
	HeadFile string `json:"head_file"`
}

type extCase struct {
	Name string `json:"name"`
	Run  extRun `json:"run"`
}

func extGit(t *testing.T, dir string, args ...string) string {
	cmd := exec.Command("git", args...)
	cmd.Dir = dir
	cmd.Env = append(os.Environ(), "GIT_AUTHOR_NAME=a", "GIT_AUTHOR_EMAIL=a@b", "GIT_COMMITTER_NAME=a", "GIT_COMMITTER_EMAIL=a@b",
		"GIT_AUTHOR_DATE=1700000000 +0000", "GIT_COMMITTER_DATE=1700000000 +0000")
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("git %v: %v %s", args, err, out)
	}
	return strings.TrimSpace(string(out))
}

func extRepo(t *testing.T, dir string, unborn bool) {
	os.MkdirAll(dir, 0700)
	extGit(t, dir, "init", "-q", "-b", "main")
	if unborn {
		os.WriteFile(filepath.Join(dir, "u"), []byte("unborn staged\n"), 0600)
		extGit(t, dir, "add", "u")
		return
	}
	for i := 0; i < 3; i++ {
		os.WriteFile(filepath.Join(dir, "f"), []byte(strings.Repeat("line\n", i+1)), 0600)
		extGit(t, dir, "add", "f")
		extGit(t, dir, "commit", "-q", "-m", "c"+string(rune('0'+i)))
	}
	extGit(t, dir, "checkout", "-q", "-b", "side", "HEAD~1")
	os.WriteFile(filepath.Join(dir, "s"), []byte("side\n"), 0600)
	extGit(t, dir, "add", "s")
	extGit(t, dir, "commit", "-q", "-m", "side")
	extGit(t, dir, "checkout", "-q", "main")
	os.WriteFile(filepath.Join(dir, "staged"), []byte("staged blob\n"), 0600)
	extGit(t, dir, "add", "staged")
	os.WriteFile(filepath.Join(dir, "f"), []byte("modified staged\n"), 0600)
	extGit(t, dir, "add", "f")
	os.WriteFile(filepath.Join(dir, "ita"), []byte("intent\n"), 0600)
	extGit(t, dir, "add", "-N", "ita")
}

func TestAgentChannelExt(t *testing.T) {
	client := os.Getenv("AGENT_CHANNEL_CLIENT")
	root := os.Getenv("AGENT_CHANNEL_ROOT")
	os.MkdirAll(root, 0700)
	type c struct {
		name  string
		args  []string
		reply string
		repo  string // "", "repo", "unborn", "same" (reuse previous repo)
	}
	head := ""
	cases := []c{
		{"sync-repo", []string{"sync"}, "HEAD", "repo"},
		{"sync-repo-again", []string{"sync"}, `{"exit":0}`, "same"},
		{"explain-symbolic", []string{"explain", "HEAD~1"}, `{"exit":0}`, "repo"},
		{"explain-bad-rev", []string{"explain", "nosuchrev"}, "", "repo"},
		{"explain-missing-oid", []string{"explain", "0123456789012345678901234567890123456789"}, `{"exit":0}`, "repo"},
		{"sync-unborn", []string{"sync"}, `{"exit":0,"folder_head":[]}`, "unborn"},
		{"error-reply", []string{"status"}, `{"exit":3,"error":"refused here","request":"abcdef012345"}`, ""},
		{"exit-only", []string{"ls", "-json"}, `{"exit":7}`, ""},
		{"no-args", []string{}, "", ""},
		{"flag-dashdash", []string{"--", "status"}, `{"exit":0}`, ""},
		{"flag-bogus", []string{"-bogus"}, "", ""},
		{"flag-help", []string{"-h"}, "", ""},
		{"reply-bad-type", []string{"status"}, `{"exit":"x"}`, ""},
		{"reply-exit-fraction", []string{"status"}, `{"exit":1.5}`, ""},
		{"reply-exit-exponent", []string{"status"}, `{"exit":1e3}`, ""},
		{"reply-exit-overflow", []string{"status"}, `{"exit":99999999999999999999}`, ""},
		{"reply-head-bad", []string{"sync"}, `{"exit":0,"folder_head":"x"}`, "repo"},
		{"reply-head-bool", []string{"sync"}, `{"exit":0,"folder_head":[true]}`, "repo"},
		{"reply-head-null", []string{"sync"}, `{"exit":0,"folder_head":[null,"a"]}`, "repo"},
	}
	var got []extCase
	var prev string
	for _, tc := range cases {
		dir := filepath.Join(root, tc.name)
		os.MkdirAll(dir, 0700)
		switch tc.repo {
		case "repo":
			extRepo(t, dir, false)
		case "unborn":
			extRepo(t, dir, true)
		case "same":
			dir = prev
		}
		prev = dir
		socket := filepath.Join(dir, "x.sock")
		os.Remove(socket)
		reply := tc.reply
		if reply == "HEAD" {
			head = extGit(t, dir, "rev-parse", "main", "side")
			hs := strings.Fields(head)
			b, _ := json.Marshal(hs)
			reply = `{"exit":0,"folder_head":` + string(b) + `}`
		}
		var res chan extRun
		var ln *net.UnixListener
		if reply != "" {
			var err error
			ln, err = net.ListenUnix("unix", &net.UnixAddr{Name: socket, Net: "unix"})
			if err != nil {
				t.Fatal(err)
			}
			res = make(chan extRun, 1)
			go func() {
				conn, err := ln.AcceptUnix()
				if err != nil {
					res <- extRun{}
					return
				}
				defer conn.Close()
				req, files, err := readRequest(conn)
				raw, _ := json.Marshal(req)
				r := extRun{Frame: string(raw), FDs: len(files)}
				if err != nil {
					r.Frame = "read-error: " + err.Error()
				}
				if len(files) > 3 {
					data, _ := io.ReadAll(files[3])
					s := sha256.Sum256(data)
					r.PackLen, r.PackSHA = len(data), hex.EncodeToString(s[:])
					if len(data) > 32 {
						v := exec.Command("git", "index-pack", "--stdin", "--strict", "-v")
						v.Dir = t.TempDir()
						exec.Command("git", "init", "-q", v.Dir).Run()
						v.Stdin = bytes.NewReader(data)
						vo, _ := exec.Command("sh", "-c", "true").Output()
						_ = vo
						vp := exec.Command("git", "-C", v.Dir, "verify-pack", "-v", "/dev/stdin")
						_ = vp
						out, _ := exec.Command("sh", "-c", "cd "+v.Dir+" && git index-pack --stdin --strict >/dev/null && for i in .git/objects/pack/*.idx; do git show-index < $i | awk '{print $2}' | sort | tr '\\n' ' '; done").CombinedOutput()
						_ = out
						cmd := exec.Command("sh", "-c", "cd "+v.Dir+" && git index-pack --stdin --strict >/dev/null && for i in .git/objects/pack/*.idx; do git show-index < $i | awk '{print $2}' | sort | tr '\\n' ' '; done")
						cmd.Stdin = bytes.NewReader(data)
						o2, _ := cmd.CombinedOutput()
						r.PackObjs = string(o2)
					}
				}
				for _, f := range files {
					f.Close()
				}
				res <- r
				conn.Write([]byte(reply + "\n"))
			}()
		}
		cmd := exec.Command(client, append([]string{"agent"}, tc.args...)...)
		cmd.Dir = dir
		cmd.Env = append(os.Environ(), "BUILD_SNAPSHOTTER_AGENT="+socket)
		var stdout, stderr bytes.Buffer
		cmd.Stdout, cmd.Stderr = &stdout, &stderr
		err := cmd.Run()
		out := extRun{Stdout: stdout.String(), Stderr: stderr.String()}
		if err != nil {
			if ee, ok := err.(*exec.ExitError); ok {
				out.Exit = ee.ExitCode()
			} else {
				t.Fatal(err)
			}
		}
		if ln != nil {
			ln.Close()
			r := <-res
			out.Frame, out.FDs, out.PackLen, out.PackSHA, out.PackObjs = r.Frame, r.FDs, r.PackLen, r.PackSHA, r.PackObjs
		}
		if data, err := os.ReadFile(filepath.Join(dir, ".git", "overlayfs-pipeline-folder-head")); err == nil {
			out.HeadFile = string(data)
		} else {
			out.HeadFile = "<absent>"
		}
		got = append(got, extCase{tc.name, out})
	}
	data, _ := json.MarshalIndent(got, "", "  ")
	os.WriteFile(filepath.Join(root, "result.json"), append(data, '\n'), 0600)
}
