// SPDX-License-Identifier: GPL-2.0-or-later
//
// This file is copied by run.sh into a private copy of internal/engine. It is
// package engine deliberately: the wire peer uses the production request
// reader from daemon.go, exactly as the folder agent channel does.
package engine

import (
    "bytes"
    "encoding/json"
    "net"
    "os"
    "os/exec"
    "path/filepath"
    "strconv"
    "sync"
    "syscall"
    "testing"
    "time"
)

type agentChannelRun struct {
    Frame  string `json:"frame"`
    FDs    int    `json:"fds"`
    Stdout string `json:"stdout"`
    Stderr string `json:"stderr"`
    Exit   int    `json:"exit"`
}

type agentChannelCase struct {
    Name string `json:"name"`
    Run  agentChannelRun `json:"run"`
}

func TestAgentChannelTranscript(t *testing.T) {
    client := os.Getenv("AGENT_CHANNEL_CLIENT")
    root := os.Getenv("AGENT_CHANNEL_ROOT")
    if client == "" || root == "" { t.Fatal("AGENT_CHANNEL_CLIENT and AGENT_CHANNEL_ROOT are required") }
    if err := os.MkdirAll(root, 0700); err != nil { t.Fatal(err) }
    cases := []struct { name string; args []string; mode string; env bool; tmpdir string }{
        {"status", []string{"status"}, "reply", true, ""},
        {"sync-outside-repo", []string{"sync"}, "reply", true, ""},
        {"sync-outside-repo-tmpfile-refusal", []string{"sync"}, "none", true, "/nonexistent"},
        {"unset-agent-env", []string{"status"}, "none", false, ""},
        {"socket-missing", []string{"status"}, "none", true, ""},
        {"close-after-accept", []string{"status"}, "close", true, ""},
        {"reset-after-accept", []string{"status"}, "reset", true, ""},
        {"malformed-reply", []string{"status"}, "malformed", true, ""},
    }
    var got []agentChannelCase
    for _, tc := range cases {
        dir := filepath.Join(root, tc.name)
        if err := os.MkdirAll(dir, 0700); err != nil { t.Fatal(err) }
        socket := filepath.Join(dir, "a.sock")
        var frames chan agentChannelRun
        var done func()
        if tc.mode != "none" || tc.name == "socket-missing" {
            if tc.name != "socket-missing" { frames, done = agentChannelServer(t, socket, tc.mode) }
        }
        cmd := exec.Command(client, append([]string{"agent"}, tc.args...)...)
        cmd.Dir = dir
        cmd.Env = append(os.Environ(), "BUILD_SNAPSHOTTER_CONTROL=/never-used")
        if tc.env { cmd.Env = append(cmd.Env, "BUILD_SNAPSHOTTER_AGENT="+socket) }
        if tc.tmpdir != "" { cmd.Env = append(cmd.Env, "TMPDIR="+tc.tmpdir) }
        var stdout, stderr bytes.Buffer
        cmd.Stdout, cmd.Stderr = &stdout, &stderr
        err := cmd.Run()
        out := agentChannelRun{Stdout: stdout.String(), Stderr: stderr.String(), Exit: 0}
        if err != nil { if ee, ok := err.(*exec.ExitError); ok { out.Exit = ee.ExitCode() } else { t.Fatal(err) } }
        if done != nil { done(); frame := <-frames; out.Frame, out.FDs = frame.Frame, frame.FDs }
        got = append(got, agentChannelCase{Name: tc.name, Run: out})
    }
    data, err := json.MarshalIndent(got, "", "  ")
    if err != nil { t.Fatal(err) }
    if err := os.WriteFile(filepath.Join(root, "result.json"), append(data, '\n'), 0600); err != nil { t.Fatal(err) }
}

func agentChannelServer(t *testing.T, socket, mode string) (chan agentChannelRun, func()) {
    t.Helper()
    ln, err := net.ListenUnix("unix", &net.UnixAddr{Name: socket, Net: "unix"})
    if err != nil { t.Fatal(err) }
    result := make(chan agentChannelRun, 1)
    var once sync.Once
    done := func() { once.Do(func() { _ = ln.Close() }) }
    go func() {
        conn, err := ln.AcceptUnix()
        if err != nil { result <- agentChannelRun{}; return }
        defer conn.Close()
        // Consume the full SCM_RIGHTS request before closing. Closing with the
        // client's queued request unread makes Linux report a reset to one
        // client and EOF to the other, which is a peer artifact, not behavior
        // of either production client.
        req, files, err := readRequest(conn)
        for _, f := range files { defer f.Close() }
        if mode == "close" { result <- agentChannelRun{}; return }
        if mode == "reset" {
            raw, socketErr := conn.SyscallConn()
            if socketErr != nil { t.Errorf("SyscallConn: %v", socketErr); result <- agentChannelRun{}; return }
            controlErr := raw.Control(func(fd uintptr) {
                _ = syscall.SetsockoptLinger(int(fd), syscall.SOL_SOCKET, syscall.SO_LINGER, &syscall.Linger{Onoff: 1, Linger: 0})
            })
            if controlErr != nil { t.Errorf("reset socket: %v", controlErr) }
            result <- agentChannelRun{}
            return
        }
        // readRequest is the production server-side framing implementation.
        raw, _ := json.Marshal(req)
        frame := agentChannelRun{Frame: string(raw), FDs: len(files)}
        if err != nil { frame.Frame = "read-error: " + err.Error() }
        result <- frame
        if mode == "malformed" { _, _ = conn.Write([]byte("{not json}\n")); return }
        _, _ = conn.Write([]byte(`{"exit":0,"request":"000000000000"}` + "\n"))
    }()
    return result, func() { done(); time.Sleep(time.Millisecond) }
}

func init() { _ = strconv.IntSize }
