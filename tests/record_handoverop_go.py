#!/usr/bin/env python3
"""Record and verify `workspaced handover PREFIX` (Go reference values).

Without --binary the script builds ./cmd/workspaced and records the golden.
With --binary it runs that binary (wscore_control) on the same fixtures and
compares the normalized exit/stdout/stderr and the CONTROL.handover record
against --expected.
"""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import time

FAKE_DAEMON = r'''package main

import (
	"encoding/json"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"time"
)

type rec struct {
	OldPID   int    `json:"old_pid"`
	NewPID   int    `json:"new_pid,omitempty"`
	NewExe   string `json:"new_exe,omitempty"`
	InFlight int64  `json:"in_flight"`
	Outcome  string `json:"outcome"`
	Time     string `json:"time"`
}

func main() {
	control := os.Getenv("FAKE_CONTROL")
	newPid, _ := strconv.Atoi(os.Getenv("FAKE_NEW_PID"))
	newExe := os.Getenv("FAKE_NEW_EXE")
	outcome := os.Getenv("FAKE_OUTCOME")
	if outcome == "" {
		outcome = "handed over"
	}
	inFlight, _ := strconv.ParseInt(os.Getenv("FAKE_IN_FLIGHT"), 10, 64)
	ch := make(chan os.Signal, 1)
	signal.Notify(ch, syscall.SIGUSR2)
	if ready := os.Getenv("FAKE_READY"); ready != "" {
		tmp := ready + ".tmp"
		if os.WriteFile(tmp, []byte("ready\n"), 0600) == nil {
			os.Rename(tmp, ready)
		}
	}
	for range ch {
		r := rec{OldPID: os.Getpid(), NewPID: newPid, NewExe: newExe, InFlight: inFlight, Outcome: outcome,
			Time: time.Now().Format(time.RFC3339Nano)}
		body, _ := json.Marshal(r)
		tmp := control + ".handover.tmp"
		if os.WriteFile(tmp, append(body, '\n'), 0600) == nil {
			os.Rename(tmp, control+".handover")
		}
	}
}
'''


def clean_env():
    env = dict(os.environ)
    for key in list(env):
        if key.startswith("BUILD_SNAPSHOTTER_") or key in (
            "NOTIFY_SOCKET",
            "OVERLAYFS_PIPELINE_HANDOVER",
        ):
            del env[key]
    return env


def go_env(out, module_on):
    tmp = out / "gotmp"
    tmp.mkdir(parents=True, exist_ok=True)
    env = clean_env()
    env["GO111MODULE"] = "on" if module_on else "off"
    env["GOTMPDIR"] = str(tmp)
    return env


def build_go(repo, out):
    binary = out / "go-workspaced"
    subprocess.run(
        ["go", "build", "-o", str(binary), "./cmd/workspaced"],
        cwd=repo,
        env=go_env(out, True),
        check=True,
    )
    return binary


def build_fake(out):
    directory = out / "fake"
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "main.go").write_text(FAKE_DAEMON)
    exe = directory / "fakedaemon"
    subprocess.run(
        ["go", "build", "-o", str(exe), "main.go"],
        cwd=directory,
        env=go_env(out, False),
        check=True,
    )
    return exe


def write_config(prefix):
    document = {
        "root": str(prefix / "root"),
        "socket": str(prefix / "s/plugin.sock"),
        "state": str(prefix / "state"),
        "view": str(prefix / "view"),
        "control": str(prefix / "control.sock"),
        "log_file": str(prefix / "audit.jsonl"),
        "log_max_bytes": 4096,
        "log_keep": 1,
        "checkpoint_depth": 2,
        "maintenance_every": 1,
        "lock_timeout_seconds": 1,
        "publication_wait_seconds": 1,
        "sweep_timeout_seconds": 1,
        "reap_interval_seconds": 1,
        "request_timeout_seconds": 1,
        "cleanup_timeout_seconds": 1,
        "max_clients": 1,
        "user_quota": "off",
    }
    path = prefix / "config.json"
    path.write_text(json.dumps(document) + "\n")
    return path


def wait_fake_ready(proc, entry, ready):
    deadline = time.monotonic() + 15
    prefix = entry.encode() + b"\x00daemon\x00"
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"fake daemon exited early: {proc.returncode}")
        try:
            cmdline = pathlib.Path(f"/proc/{proc.pid}/cmdline").read_bytes()
        except OSError:
            cmdline = b""
        if cmdline.startswith(prefix) and ready.exists():
            return
        time.sleep(0.005)
    raise RuntimeError(f"fake daemon pid {proc.pid} did not become ready")


def spawn_daemon(entry, executable, extra_args, ready, extra_env):
    env = clean_env()
    env.update(extra_env)
    env["FAKE_READY"] = str(ready)
    proc = subprocess.Popen(
        [entry, "daemon", *extra_args],
        executable=str(executable),
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    wait_fake_ready(proc, entry, ready)
    return proc


def stop(proc):
    if proc is None:
        return
    try:
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=5)
    except Exception:
        pass


def normalize(text, fixture, pids):
    text = text.replace(str(fixture), "<fixture>")
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r"\bpid=[0-9]+", "pid=<pid>", text)
    text = re.sub(r"\b(request|invocation)=[0-9a-f]{12}\b", r"\1=<id>", text)
    text = re.sub(r'"time":"[^"]*"', '"time":"<time>"', text)
    for pid in sorted({str(p) for p in pids if p}, key=len, reverse=True):
        text = re.sub(r"(?<![0-9])" + re.escape(pid) + r"(?![0-9])", "<pid>", text)
    return text


class Cases:
    def __init__(self, out, binary, staged, fake):
        self.out = out
        self.binary = binary
        self.staged = staged
        self.fake = fake
        self.lines = []
        self.case_count = 0

    def invoke(self, binary, args):
        result = subprocess.run(
            [str(binary), "handover", *args],
            env=clean_env(),
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="surrogateescape",
            timeout=30,
        )
        return result.returncode, result.stdout, result.stderr

    def finish(self, name, code, stdout, stderr, record, fixture, pids):
        stdout = normalize(stdout, fixture, pids)
        stderr = normalize(stderr, fixture, pids)
        if record is not None:
            record = normalize(record, fixture, pids)
        def q(text):
            return repr(text)
        self.lines.append(
            f"[{name}]\nexit={code}\nstdout={q(stdout)}\nstderr={q(stderr)}\n"
            f"record={q(record) if record is not None else '<absent>'}\n"
        )
        self.case_count += 1

    def case_plain(self, name, prepare):
        case = self.out / name
        case.mkdir(parents=True)
        fixture = case / "fixture"
        args, pids = prepare(fixture)
        code, stdout, stderr = self.invoke(self.binary, args)
        self.finish(name, code, stdout, stderr, None, fixture, pids)

    def run(self):
        # 1. bad usage: no argument.
        self.case_plain("bad-usage-empty", lambda fixture: ([], []))
        # 2. bad usage: two arguments.
        def two_args(fixture):
            return (["/fixture/prefix", "/fixture/prefix"], [])
        self.case_plain("bad-usage-two", two_args)
        # 3. non-absolute prefix.
        self.case_plain("non-abs-prefix", lambda fixture: (["prefix"], []))
        # 4. missing entry component.
        def missing_entry(fixture):
            prefix = fixture / "prefix"
            prefix.mkdir(parents=True)
            return ([str(prefix)], [])
        self.case_plain("missing-entry", missing_entry)
        # 5. no daemon runs the entry.
        self.make_and_no_daemon("no-daemon")

        # Daemon cases share the same shape: one fake daemon whose /proc
        # cmdline starts ENTRY daemon.
        def run_with_fixture(name, prepare, with_record=False):
            case = self.out / name
            case.mkdir(parents=True)
            fixture = case / "fixture"
            prefix = fixture / "prefix"
            release = prefix / "releases" / "r"
            release.mkdir(parents=True)
            (prefix / "current").symlink_to(release)
            os.link(self.staged, release / "workspaced")
            entry = str(prefix / "current" / "workspaced")
            control = prefix / "control.sock"
            pid_path = prefix / "control.sock.pid"
            record_path = prefix / "control.sock.handover"
            ready = case / "ready"
            procs = []
            pids = []
            try:
                args = prepare(
                    case=case,
                    fixture=fixture,
                    prefix=prefix,
                    release=release,
                    entry=entry,
                    control=control,
                    pid_path=pid_path,
                    record_path=record_path,
                    ready=ready,
                    procs=procs,
                    pids=pids,
                )
                code, stdout, stderr = self.invoke(self.binary, args)
                record = None
                if with_record and record_path.exists():
                    record = record_path.read_text()
                self.finish(name, code, stdout, stderr, record, fixture, pids)
            finally:
                for proc in reversed(procs):
                    stop(proc)

        def make_daemon(entry, executable, conf, prefix, ready, procs, pids, extra_args=None, extra_env=None,
                        pid_value=None):
            env = {"FAKE_CONTROL": str(prefix / "control.sock")}
            if extra_env:
                env.update(extra_env)
            if extra_args is None:
                extra_args = ["-config", str(conf)]
            proc = spawn_daemon(entry, executable, extra_args, ready, env)
            procs.append(proc)
            pids.append(proc.pid)
            return proc

        # 6. config-missing.
        def prep_config_missing(**kw):
            prefix = kw["prefix"]
            proc = make_daemon(kw["entry"], self.fake, prefix / "missing.json", prefix, kw["ready"],
                               kw["procs"], kw["pids"])
            return [str(prefix)]
        run_with_fixture("config-missing", prep_config_missing)

        # 7. config-parse-error.
        def prep_bad_config(**kw):
            prefix = kw["prefix"]
            bad = prefix / "bad.json"
            bad.write_text("{")
            make_daemon(kw["entry"], self.fake, bad, prefix, kw["ready"], kw["procs"], kw["pids"])
            return [str(prefix)]
        run_with_fixture("config-parse-error", prep_bad_config)

        # 8. config passed as --config=FILE.
        def prep_flag_equals(**kw):
            prefix = kw["prefix"]
            conf = write_config(prefix)
            make_daemon(kw["entry"], self.fake, conf, prefix, kw["ready"], kw["procs"], kw["pids"],
                        extra_args=["--config=" + str(conf)])
            return [str(prefix)]
        run_with_fixture("config-flag-equals", prep_flag_equals)

        # 9. config from the daemon's environment.
        def prep_config_env_real(**kw):
            prefix = kw["prefix"]
            conf = write_config(prefix)
            env = {"FAKE_CONTROL": str(prefix / "control.sock"), "BUILD_SNAPSHOTTER_CONFIG": str(conf)}
            proc = spawn_daemon(kw["entry"], self.fake, [], kw["ready"], env)
            kw["procs"].append(proc)
            kw["pids"].append(proc.pid)
            return [str(prefix)]
        run_with_fixture("config-env", prep_config_env_real)

        # 10. no pid file.
        def prep_pid_missing(**kw):
            prefix = kw["prefix"]
            conf = write_config(prefix)
            make_daemon(kw["entry"], self.fake, conf, prefix, kw["ready"], kw["procs"], kw["pids"])
            return [str(prefix)]
        run_with_fixture("serving-pid-missing", prep_pid_missing)

        # 11. pid file names another pid.
        def prep_pid_mismatch(**kw):
            prefix = kw["prefix"]
            conf = write_config(prefix)
            make_daemon(kw["entry"], self.fake, conf, prefix, kw["ready"], kw["procs"], kw["pids"])
            (prefix / "control.sock.pid").write_text("1\n")
            return [str(prefix)]
        run_with_fixture("serving-pid-mismatch", prep_pid_mismatch)

        # 12. pid file is not an integer.
        def prep_pid_garbage(**kw):
            prefix = kw["prefix"]
            conf = write_config(prefix)
            make_daemon(kw["entry"], self.fake, conf, prefix, kw["ready"], kw["procs"], kw["pids"])
            (prefix / "control.sock.pid").write_text("abc\n")
            return [str(prefix)]
        run_with_fixture("serving-pid-garbage", prep_pid_garbage)

        def prep_record(outcome, new_exe):
            def prepare(**kw):
                prefix = kw["prefix"]
                release = kw["release"]
                conf = write_config(prefix)
                successor = subprocess.Popen(
                    ["sleep", "60"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL)
                kw["procs"].append(successor)
                kw["pids"].append(successor.pid)
                env = {"FAKE_NEW_PID": str(successor.pid),
                       "FAKE_NEW_EXE": str(release / "workspaced") if new_exe is None else new_exe,
                       "FAKE_IN_FLIGHT": "3"}
                if outcome is not None:
                    env["FAKE_OUTCOME"] = outcome
                daemon = make_daemon(kw["entry"], self.fake, conf, prefix, kw["ready"],
                                     kw["procs"], kw["pids"], extra_env=env)
                (prefix / "control.sock.pid").write_text(str(daemon.pid) + "\n")
                return [str(prefix)]
            return prepare
        run_with_fixture("record-success", prep_record(None, None), with_record=True)
        run_with_fixture("record-failed-outcome", prep_record("failed: boom", None), with_record=True)
        run_with_fixture("record-wrong-exe", prep_record(None, "/elsewhere/workspaced"), with_record=True)

        # 16. the serving pid already runs the target: the fake daemon is the
        # release binary path itself, so /proc/PID/exe equals EvalSymlinks(entry).
        case = self.out / "already-runs-target"
        case.mkdir(parents=True)
        fixture = case / "fixture"
        prefix = fixture / "prefix"
        release = prefix / "releases" / "r"
        release.mkdir(parents=True)
        (prefix / "current").symlink_to(release)
        os.link(self.fake, release / "workspaced")
        entry = str(prefix / "current" / "workspaced")
        ready = case / "ready"
        procs = []
        pids = []
        try:
            conf = write_config(prefix)
            env = {"FAKE_CONTROL": str(prefix / "control.sock")}
            daemon = spawn_daemon(entry, release / "workspaced", ["-config", str(conf)], ready, env)
            procs.append(daemon)
            pids.append(daemon.pid)
            (prefix / "control.sock.pid").write_text(str(daemon.pid) + "\n")
            code, stdout, stderr = self.invoke(self.binary, [str(prefix)])
            self.finish("already-runs-target", code, stdout, stderr, None, fixture, pids)
        finally:
            for proc in reversed(procs):
                stop(proc)

    def make_and_no_daemon(self, name):
        case = self.out / name
        case.mkdir(parents=True)
        fixture = case / "fixture"
        prefix = fixture / "prefix"
        release = prefix / "releases" / "r"
        release.mkdir(parents=True)
        (prefix / "current").symlink_to(release)
        os.link(self.staged, release / "workspaced")
        code, stdout, stderr = self.invoke(self.binary, [str(prefix)])
        self.finish(name, code, stdout, stderr, None, fixture, [])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    parser.add_argument("--binary", type=pathlib.Path)
    parser.add_argument("--expected", type=pathlib.Path)
    args = parser.parse_args()
    repo = pathlib.Path(__file__).resolve().parents[1]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    if args.binary is not None:
        binary = args.binary.resolve()
    else:
        binary = build_go(repo, out)
    fake = build_fake(out)
    staged = out / "staged-workspaced"
    shutil.copyfile(binary, staged)
    os.chmod(staged, 0o755)
    cases = Cases(out, binary, staged, fake)
    cases.run()
    recorded = "\n".join(cases.lines)
    args.golden.write_text(recorded)
    if args.expected is not None:
        expected = args.expected.read_text()
        if recorded != expected:
            got_lines = recorded.splitlines()
            want_lines = expected.splitlines()
            for number, (got, want) in enumerate(zip(got_lines, want_lines), 1):
                if got != want:
                    raise SystemExit(
                        f"handoverop differs at line {number}: got {got!r}; want {want!r}"
                    )
            raise SystemExit(
                f"handoverop line count differs: got {len(got_lines)}; want {len(want_lines)}"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
