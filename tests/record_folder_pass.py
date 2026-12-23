#!/usr/bin/env python3
"""Record the daemon's folder maintenance passes and compare Go with C++.

The recorder runs the real Go daemon and the real C++ daemon on the same
fixture under `strace -f -ttt -e trace=execve -s 4096 -v -o FILE`.  Each
daemon is stopped by its own PID so strace flushes the trace before it is
read.  The measured passes are:

  order 0  start                                  the immediate daemon pass
  order 1  folder lease reply                     one successful non-ls reply
  order 2  folder unlease reply                   a pass held on a FIFO
  order 3  coalesced folder replies                two replies sent while order 2
                                                  runs produce one more pass

For every pass the golden records the child's argv, the difference between the
child's environment and the daemon's own environment (volatile values masked),
the full daemon log line with error= and output= preserved, and the trigger
that caused the pass.  The trigger is read from the run itself: the client
request-finish records in the daemon log between the previous pass's execve
timestamp and this pass's (strace -ttt) name the reply that kicked it, and
two or more name a coalesced kick.  While the FIFO holds a tick child the
recorder observes the child's session (setsid) and stdin (/dev/null).

The golden also carries the deny rows Go shows for a stop cancel during a
tick, read from Go's own exec settings by tests/folder_pass_probe (the error
text is "signal: terminated"), which the C++ FolderPass unit tests assert
against this golden.  Expected values come only from Go; verify mode compares
the C++ daemon's normalized result with the committed Go golden.
"""
import argparse
from datetime import datetime
import fcntl
import hashlib
import json
import os
import pathlib
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

COALESCED_REPLIES = 2
EXPECTED_PASSES = 4
LOG_NEEDLE = 'msg="folder pass failed; retried next period"'

VOLATILE_ENV = {
    "_", "PWD", "OLDPWD", "SHLVL", "INVOCATION_ID", "SYSTEMD_EXEC_PID",
    "JOURNAL_STREAM", "MANAGERPID", "MANAGERPIDFDID", "TMUX", "TMUX_PANE",
    "CLAUDECODE", "CLAUDE_CODE_SESSION_ID", "MEMORY_PRESSURE_WATCH",
    "TERM_PROGRAM_VERSION", "COLORTERM", "DBUS_SESSION_BUS_ADDRESS",
    "XDG_RUNTIME_DIR",
}


def folder_record(base: pathlib.Path, folder_id: str) -> dict:
    store = base / "store" / folder_id
    (store / "upper").mkdir(parents=True, exist_ok=True)
    # Nobody serves the folder, so a pass must find its snapshot current: the
    # state of an empty upper as overlayUpperState (overlay_snapshot.go) digests it.
    st = (store / "upper").lstat()
    state = hashlib.sha256(('"%s" %d %o %d %d %d %d\n%d\n' % (
        store / "upper", st.st_ino, st.st_mode, st.st_nlink, st.st_rdev, st.st_size, st.st_mtime_ns, st.st_ctime_ns)).encode()).hexdigest()
    return {
        "snapshot": {"dir": str(base / "snapshots" / folder_id / "1"), "taken": "2026-12-01T00:00:00Z", "state": state,
                     "entries": 0, "copied_bytes": 0, "reflinked_bytes": 0, "paused_us": 0, "mapped_flushed": True},
        "id": folder_id, "project": "p", "owner_uid": os.geteuid(),
        "owner_gid": os.getegid(), "kind": "overlay", "generation": "",
        "lowers": [], "view": "", "views": 0, "mount": "", "parent": "",
        "path_in_container": "", "store": str(store), "max_upper_bytes": 0,
        "trash_max_bytes": 0, "created": "", "git": None,
    }


def make_fixture(base: pathlib.Path) -> pathlib.Path:
    for part in ("root", "state/folders", "view", "projects", "src"):
        (base / part).mkdir(parents=True, exist_ok=True)
    # The daemon refuses a socket directory that is not 0700.
    (base / "socket").mkdir(mode=0o700, exist_ok=True)
    (base / "state/format_version").write_text("1\n")
    config = {
        "root": str(base / "root"), "state": str(base / "state"),
        "view": str(base / "view"), "projects": str(base / "projects"),
        "project_paths": [str(base / "src")],
        "socket": str(base / "socket/plugin.sock"),
        "control": str(base / "socket/control.sock"),
        "log_file": str(base / "audit.jsonl"), "log_max_bytes": 4096,
        "log_keep": 2, "checkpoint_depth": 2, "maintenance_every": 1,
        "lock_timeout_seconds": 30, "publication_wait_seconds": 5,
        "sweep_timeout_seconds": 5, "reap_interval_seconds": 60,
        "request_timeout_seconds": 60, "cleanup_timeout_seconds": 5,
        "max_clients": 2, "max_clients_per_uid": 2, "min_free_bytes": 0,
        "max_backend_bytes": 0, "user_quota": "off",
    }
    path = base / "config.json"
    path.write_text(json.dumps(config) + "\n")
    # A valid overlay folder with its upper present and its snapshot current is
    # a tick entry without a job; it
    # exists so `folder lease`/`unlease` succeed on the fixture.
    (base / "state/folders/bad.json").write_text("{}\n")
    (base / "state/folders/leased.json").write_text(
        json.dumps(folder_record(base, "leased")) + "\n")
    return path


def parse_quoted(text: str, pos: int) -> tuple[str, int]:
    assert text[pos] == '"'
    pos += 1
    start = pos
    while text[pos] != '"':
        if text[pos] == "\\":
            pos += 2
        else:
            pos += 1
    raw = text[start:pos]
    out = []
    i = 0
    while i < len(raw):
        c = raw[i]
        if c != "\\":
            out.append(c)
            i += 1
            continue
        i += 1
        e = raw[i]
        simple = {"n": "\n", "t": "\t", "r": "\r", "v": "\v", "f": "\f",
                  "a": "\a", "b": "\b", "\\": "\\", '"': '"', "'": "'"}
        if e in simple:
            out.append(simple[e])
            i += 1
        elif e == "x":
            out.append(chr(int(raw[i + 1:i + 3], 16)))
            i += 3
        elif e in "01234567":
            j = i
            while j < len(raw) and j < i + 3 and raw[j] in "01234567":
                j += 1
            out.append(chr(int(raw[i:j], 8)))
            i = j
        else:
            out.append(e)
            i += 1
    return "".join(out), pos + 1


def parse_array(text: str, pos: int) -> tuple[list[str], int]:
    assert text[pos] == "["
    pos += 1
    out = []
    while True:
        while pos < len(text) and text[pos] in " ,":
            pos += 1
        if text[pos] == "]":
            return out, pos + 1
        if text[pos] == '"':
            value, pos = parse_quoted(text, pos)
            out.append(value)
        else:
            start = pos
            while pos < len(text) and text[pos] not in ",]":
                pos += 1
            out.append(text[start:pos].strip())


def parse_execve_line(line: str):
    match = re.match(r"^(\d+)\s+([0-9]+\.[0-9]+)\s+execve\(", line)
    if not match:
        return None
    pos = match.end()
    path, pos = parse_quoted(line, pos)
    assert line[pos] == ","
    pos += 1
    while line[pos] == " ":
        pos += 1
    argv, pos = parse_array(line, pos)
    if line[pos] == ",":
        pos += 1
        while line[pos] == " ":
            pos += 1
    if line[pos] == "[":
        env, pos = parse_array(line, pos)
    else:
        env = []
    return float(match.group(2)), int(match.group(1)), path, argv, env


class TraceTail:
    def __init__(self, path: pathlib.Path):
        self.path = path
        self.offset = 0
        self.pending = b""
        self.events: list[tuple[float, int, str, list[str], list[str]]] = []
        self.lock = threading.Lock()

    def poll(self):
        with self.lock:
            try:
                with self.path.open("rb") as stream:
                    stream.seek(self.offset)
                    data = stream.read()
                    self.offset = stream.tell()
            except FileNotFoundError:
                return list(self.events)
            self.pending += data
            while b"\n" in self.pending:
                raw, self.pending = self.pending.split(b"\n", 1)
                event = parse_execve_line(raw.decode("utf-8", "replace"))
                if event is not None:
                    self.events.append(event)
            return list(self.events)

    def tick_events(self):
        with self.lock:
            out = []
            for event in self.events:
                words = event[3]
                if len(words) >= 6 and words[1:] == ["folder", "-config", words[3], "-op", "tick"]:
                    out.append(event)
            return out


class Scenario:
    def __init__(self, label: str, binary: pathlib.Path, out: pathlib.Path,
                 repo: pathlib.Path):
        self.label = label
        self.binary = binary.resolve()
        # Equal-length fixture directory names: the daemon truncates a pass
        # output to its last 2000 bytes, and a path length difference would
        # move that cut between Go and C++.
        self.base = (out / ("g0" if label == "go" else "c0")).resolve()
        self.repo = repo
        shutil.rmtree(self.base, ignore_errors=True)
        self.base.mkdir(parents=True)
        self.config = make_fixture(self.base)
        # The FIFO's content when the recorder unblocks the held pass: a valid
        # silent folder record, so the pass's output stays the bad record's.
        self.slow_record = json.dumps(folder_record(self.base, "slow")) + "\n"
        self.trace_path = self.base / "execve.strace"
        self.log_path = self.base / "daemon.stderr"
        self.control = self.base / "socket/control.sock"
        self.tail = TraceTail(self.trace_path)
        self.proc = None
        self.daemon_pid = None
        self.req_index = 0
        self.fifo_writer = None
        self.lock_fd = None
        self.requests: dict[str, str] = {}
        self.child = None

    def log_text(self) -> str:
        try:
            return self.log_path.read_text(errors="replace")
        except FileNotFoundError:
            return ""

    def warning_lines(self) -> list[str]:
        return [line for line in self.log_text().splitlines() if LOG_NEEDLE in line]

    def wait_for(self, predicate, what: str, seconds: float = 120.0):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            value = predicate()
            if value:
                return value
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(
                    f"{self.label} tracer exited {self.proc.returncode} while waiting for "
                    f"{what}\n{self.log_text()[-4000:]}")
            time.sleep(0.005)
        raise RuntimeError(
            f"{self.label} did not reach {what} within {seconds}s\n{self.log_text()[-4000:]}")

    def find_daemon_pid(self):
        wanted_binary = str(self.binary)
        wanted_config = str(self.config)
        for entry in pathlib.Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            try:
                raw = (entry / "cmdline").read_bytes()
            except (FileNotFoundError, PermissionError, ProcessLookupError):
                continue
            words = [part.decode("utf-8", "replace")
                     for part in raw.rstrip(b"\0").split(b"\0") if part]
            if not words or words[0] != wanted_binary:
                continue
            if wanted_config not in words:
                continue
            if self.label == "go":
                if words[1:4] == ["daemon", "-config", wanted_config]:
                    return int(entry.name)
            elif words[1] == "--control":
                return int(entry.name)
        return None

    def tick_child_pids(self) -> list[int]:
        if self.daemon_pid is None:
            return []
        pids: set[int] = set()
        task_dir = pathlib.Path(f"/proc/{self.daemon_pid}/task")
        try:
            tasks = list(task_dir.iterdir())
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            tasks = []
        for task in tasks:
            try:
                children = (task / "children").read_text().split()
            except (FileNotFoundError, PermissionError, ProcessLookupError):
                continue
            pids.update(int(child) for child in children if child.isdigit())
        if not pids:
            # Fallback when task children files are unavailable.
            for entry in pathlib.Path("/proc").iterdir():
                if not entry.name.isdigit():
                    continue
                try:
                    stat = (entry / "stat").read_text()
                    ppid = int(stat.rsplit(")", 1)[1].split()[1])
                except (FileNotFoundError, PermissionError, ProcessLookupError, ValueError):
                    continue
                if ppid == self.daemon_pid:
                    pids.add(int(entry.name))
        found = []
        for pid in sorted(pids):
            try:
                raw = pathlib.Path(f"/proc/{pid}/cmdline").read_bytes()
            except (FileNotFoundError, PermissionError, ProcessLookupError):
                continue
            words = [part.decode("utf-8", "replace")
                     for part in raw.rstrip(b"\0").split(b"\0") if part]
            if words[1:] == ["folder", "-config", str(self.config), "-op", "tick"]:
                found.append(pid)
        return found

    def start(self):
        command = ([str(self.binary), "daemon", "-config", str(self.config)]
                   if self.label == "go" else
                   [str(self.binary), "--control", str(self.control),
                    "--config", str(self.config)])
        err = self.log_path.open("wb")
        self._err = err
        traced = ["systemd-run", "--user", "--scope", "--quiet",
                  "--property=Delegate=yes",
                  "strace", "-f", "-ttt", "-e", "trace=execve", "-s", "4096", "-v",
                  "-o", str(self.trace_path), *command]
        self.proc = subprocess.Popen(
            traced, cwd=self.repo, stdout=subprocess.DEVNULL, stderr=err,
            env=os.environ | {"FOLDER_PASS_TEST_ENV": "kept"})
        self.wait_for(
            lambda: 'msg="daemon listening"' in self.log_text(), "ready line")
        self.daemon_pid = self.wait_for(self.find_daemon_pid, "daemon pid")
        self.wait_for(
            lambda: len(self.warning_lines()) >= 1, "start pass to finish and log")

    def request(self, argv: list[str]) -> dict:
        self.req_index += 1
        files, fds = [], []
        for i in range(3):
            path = self.base / f"req-{self.req_index}-{i}"
            path.write_bytes(b"")
            fds.append(os.open(str(path), os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o600))
            files.append(path)
        try:
            client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            client.settimeout(30)
            client.connect(str(self.control))
            message = json.dumps({"argv": argv}).encode() + b"\n"
            client.sendmsg([message], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                        struct.pack(f"{len(fds)}i", *fds))])
            data = b""
            while b"\n" not in data:
                chunk = client.recv(65536)
                if not chunk:
                    break
                data += chunk
            client.close()
        finally:
            for fd in fds:
                os.close(fd)
        reply = json.loads(data.split(b"\n", 1)[0])
        if reply.get("exit") != 0:
            raise RuntimeError(
                f"{self.label} request {argv} failed: {reply} stderr="
                f"{files[2].read_text(errors='replace')}")
        request_id = reply.get("request")
        if request_id:
            op = ""
            if "-op" in argv:
                at = argv.index("-op")
                if at + 1 < len(argv):
                    op = argv[at + 1]
            self.requests[request_id] = f"folder {op} reply" if op else f"{argv[0]} reply"
        return reply

    def finished_requests(self) -> list[tuple[float, str]]:
        """The daemon's client request-finish records with their wall clock."""
        out = []
        for line in self.log_text().splitlines():
            if 'msg="client request finished"' not in line:
                continue
            time_match = re.search(r"\btime=([^ ]+)", line)
            request_match = re.search(r"\brequest=([0-9a-f]+)", line)
            if time_match and request_match:
                out.append((datetime.fromisoformat(time_match.group(1)).timestamp(),
                            request_match.group(1)))
        return out

    def observe_child(self, pid: int) -> dict:
        """The tick child's session (setsid) and stdin as /proc reports them."""
        stat = pathlib.Path(f"/proc/{pid}/stat").read_text()
        fields = stat.rsplit(")", 1)[1].split()
        session = int(fields[3])
        stdin = os.readlink(f"/proc/{pid}/fd/0")
        return {"setsid": session == pid, "stdin": stdin}

    def fifo_open_path(self, tick_pid: int) -> bool:
        fd_dir = pathlib.Path(f"/proc/{tick_pid}/fd")
        try:
            entries = list(fd_dir.iterdir())
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            return False
        for entry in entries:
            try:
                target = os.readlink(entry)
            except (FileNotFoundError, PermissionError, ProcessLookupError):
                continue
            if target == str(self.slow_path):
                return True
        return False

    def cleanup_fixture(self) -> None:
        if self.fifo_writer is not None:
            try:
                os.close(self.fifo_writer)
            except OSError:
                pass
            self.fifo_writer = None
        if self.lock_fd is not None:
            try:
                os.close(self.lock_fd)
            except OSError:
                pass
            self.lock_fd = None
        try:
            os.unlink(self.slow_path)
        except FileNotFoundError:
            pass

    def run_sequence(self) -> None:
        self.slow_path = self.base / "state/folders/slow.json"
        try:
            self.start()
            holder = str(os.getpid())

            # Pass 1: one successful non-ls folder reply.
            self.request(["folder", "-op", "lease", "-id", "leased", "-pid", holder])
            self.wait_for(lambda: len(self.warning_lines()) >= 2,
                          "lease reply pass to finish and log")

            # Pass 2: hold the folder lock so the daemon's folderHostProcs runs
            # without the FIFO present; create the FIFO before the reply kicks
            # the pass, so the tick child blocks reading it.
            locks = self.base / "state/locks"
            locks.mkdir(parents=True, exist_ok=True)
            lock_fd = os.open(locks / "folder-leased", os.O_CREAT | os.O_RDWR, 0o600)
            fcntl.flock(lock_fd, fcntl.LOCK_EX)
            self.lock_fd = lock_fd
            started_before = self.log_text().count('msg="client request started"')
            outcome: dict[str, object] = {}

            def unlease():
                try:
                    outcome["reply"] = self.request(
                        ["folder", "-op", "unlease", "-id", "leased", "-pid", holder])
                except Exception as error:
                    outcome["error"] = error

            thread = threading.Thread(target=unlease, daemon=True)
            thread.start()
            self.wait_for(
                lambda: self.log_text().count('msg="client request started"') > started_before,
                "unlease request child to start")
            os.mkfifo(self.slow_path)
            self.fifo_writer = os.open(self.slow_path, os.O_RDWR)
            os.close(lock_fd)
            self.lock_fd = None
            thread.join(timeout=60)
            if "error" in outcome:
                raise outcome["error"]
            if not outcome:
                raise RuntimeError(f"{self.label} unlease request did not finish")

            # The pass child blocks on the FIFO.  Once it holds the FIFO open,
            # unlink the name so the coalesced requests' folderHostProcs does
            # not read it, and send two successful non-ls replies.
            tick = self.wait_for(lambda: self.tick_child_pids(), "blocked tick child")[0]
            self.wait_for(lambda: self.fifo_open_path(tick), "tick child to open the FIFO")
            self.child = self.observe_child(tick)
            os.unlink(self.slow_path)
            self.request(["folder", "-op", "lease", "-id", "leased", "-pid", holder])
            self.request(["folder", "-op", "unlease", "-id", "leased", "-pid", holder])
            if len(self.warning_lines()) != 2:
                raise RuntimeError(
                    f"{self.label} FIFO-held pass completed before it was unblocked")

            with os.fdopen(self.fifo_writer, "wb", closefd=True) as writer:
                self.fifo_writer = None
                writer.write(self.slow_record.encode())
            self.wait_for(lambda: len(self.warning_lines()) >= 4,
                          "coalesced pass to finish and log")
            # A non-coalescing pending count would start further passes at once.
            settle = time.monotonic() + 1.0
            while time.monotonic() < settle:
                if len(self.warning_lines()) > 4 or self.tick_child_pids():
                    raise RuntimeError(
                        f"{self.label} did not coalesce: logs={len(self.warning_lines())} "
                        f"children={self.tick_child_pids()}")
                time.sleep(0.005)
        finally:
            self.cleanup_fixture()
            self.stop()

    def stop(self):
        self.cleanup_fixture()
        if self.daemon_pid is None:
            self.daemon_pid = self.find_daemon_pid()
        if self.daemon_pid is not None:
            try:
                os.kill(self.daemon_pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        if self.proc is not None:
            try:
                self.proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                try:
                    if self.daemon_pid is not None:
                        os.kill(self.daemon_pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                self.proc.wait(timeout=5)
        if getattr(self, "_err", None) is not None:
            self._err.close()


def normalize_argv(argv: list[str], binary: pathlib.Path, config: pathlib.Path,
                   base: pathlib.Path) -> list[str]:
    out = []
    for word in argv:
        if word == str(binary):
            out.append("<self>")
        elif word == str(config):
            out.append("<config>")
        else:
            out.append(word.replace(str(base), "<fixture>"))
    return out


def mask_env_value(key: str, value: str, base: pathlib.Path) -> str:
    value = value.replace(str(base), "<fixture>")
    if key in VOLATILE_ENV or re.fullmatch(r"[0-9]+", value) or re.fullmatch(r"[0-9a-f]{12,}", value):
        return "<masked>"
    if "/home/" in value or value.startswith("/dev/shm/"):
        return "<masked>"
    return value


def env_diff(daemon_env: dict[str, str], child_env: dict[str, str],
             base: pathlib.Path) -> list[str]:
    diff = []
    for key in sorted(set(daemon_env) | set(child_env)):
        in_daemon = key in daemon_env
        in_child = key in child_env
        if in_daemon and not in_child:
            diff.append(f"-{key}={mask_env_value(key, daemon_env[key], base)}")
        elif in_child and not in_daemon:
            diff.append(f"+{key}={mask_env_value(key, child_env[key], base)}")
        elif daemon_env[key] != child_env[key]:
            diff.append(f"~{key}={mask_env_value(key, daemon_env[key], base)}"
                        f"->{mask_env_value(key, child_env[key], base)}")
    return diff


def normalize_log(line: str, base: pathlib.Path) -> str:
    line = line.replace(str(base), "<fixture>")
    line = re.sub(r"time=[^ ]+", "time=<time>", line)
    line = re.sub(r"\b(invocation|request)=[0-9a-f]+",
                  lambda m: m.group(1) + "=<id>", line)
    line = re.sub(r"\bpid=[0-9]+", "pid=<pid>", line)
    return line


def record_scenario(label: str, binary: pathlib.Path, out: pathlib.Path,
                    repo: pathlib.Path) -> dict:
    scenario = Scenario(label, binary, out, repo)
    scenario.run_sequence()
    scenario.tail.poll()
    ticks = scenario.tail.tick_events()
    warnings = scenario.warning_lines()
    if len(ticks) != EXPECTED_PASSES:
        raise RuntimeError(
            f"{label} recorded {len(ticks)} tick passes, expected {EXPECTED_PASSES}\n"
            + json.dumps([t[3] for t in ticks], indent=2))
    if len(warnings) != len(ticks):
        raise RuntimeError(
            f"{label} recorded {len(warnings)} failure log lines, expected "
            f"{len(ticks)}\n" + "\n".join(warnings))
    if scenario.child is None:
        raise RuntimeError(f"{label} did not observe the held tick child")
    events = scenario.tail.events
    if not events:
        raise RuntimeError(f"{label} trace has no execve event")
    daemon_env = dict(item.split("=", 1) for item in events[0][4] if "=" in item)
    finished = scenario.finished_requests()
    passes = []
    for order, ((stamp, pid, path, argv, env_list), warning) in enumerate(zip(ticks, warnings)):
        # The trigger is the client request(s) whose finish record fell
        # between the previous pass's execve and this one's; no request since
        # the previous pass is the 60-second ticker, and none before the first
        # pass is the daemon's start pass.
        previous = ticks[order - 1][0] if order > 0 else None
        window = [rid for at, rid in finished if at <= stamp and (previous is None or at > previous)]
        if not window:
            trigger = "start" if order == 0 else "ticker"
        elif len(window) == 1:
            trigger = scenario.requests.get(window[0], "folder request reply")
        else:
            trigger = "coalesced folder replies"
        child_env = dict(item.split("=", 1) for item in env_list if "=" in item)
        passes.append({
            "order": order,
            "trigger": trigger,
            "argv": normalize_argv(argv, scenario.binary, scenario.config, scenario.base),
            "env_diff": env_diff(daemon_env, child_env, scenario.base),
            "log": normalize_log(warning, scenario.base),
        })
    return {"coalesced_replies": COALESCED_REPLIES, "passes": passes,
            "child": scenario.child}


def run_go_probe(out: pathlib.Path, repo: pathlib.Path) -> dict:
    probe = out / "folder_pass_probe_go"
    subprocess.run(["go", "build", "-o", str(probe), "./tests/folder_pass_probe"],
                   cwd=repo, env=os.environ | {"GO111MODULE": "on"}, check=True)
    result = subprocess.run([str(probe)], check=True, capture_output=True, text=True)
    return json.loads(result.stdout)


def compare(golden: dict, actual: dict) -> list[str]:
    problems = []
    if golden.get("coalesced_replies") != actual.get("coalesced_replies"):
        problems.append("coalesced_replies differs")
    if golden.get("child") != actual.get("child"):
        problems.append(f"child differs\n  golden={json.dumps(golden.get('child'))}"
                        f"\n  actual={json.dumps(actual.get('child'))}")
    gpasses, apasses = golden.get("passes", []), actual.get("passes", [])
    if len(gpasses) != len(apasses):
        problems.append(f"pass count differs: golden={len(gpasses)} actual={len(apasses)}")
    for index, (want, got) in enumerate(zip(gpasses, apasses)):
        for field in ("order", "trigger", "argv", "env_diff", "log"):
            if want.get(field) != got.get(field):
                problems.append(
                    f"pass {index} {field} differs\n  golden={json.dumps(want.get(field))}"
                    f"\n  actual={json.dumps(got.get(field))}")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=pathlib.Path)
    parser.add_argument("--cpp", type=pathlib.Path, required=True)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    parser.add_argument("--verify", action="store_true",
                        help="run only the C++ daemon and compare with the golden")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    repo = args.repo.resolve() if args.repo else pathlib.Path(__file__).resolve().parents[1]

    if args.verify:
        cpp_record = record_scenario("cpp", args.cpp, out, repo)
        expected = json.loads(args.golden.read_text())
        problems = compare(expected, cpp_record)
        if problems:
            raise SystemExit("folder pass verify differs from golden:\n" + "\n".join(problems))
        cases = len(expected["passes"]) + 1
        print(f"folder_pass cases go-equal={cases}/{cases}")
        print(f"folder_pass out={out}")
        return 0

    if args.repo is None:
        raise SystemExit("--repo is required to record from Go")
    go_binary = out / "workspaced-go"
    subprocess.run(["go", "build", "-o", str(go_binary), "./cmd/workspaced"],
                   cwd=repo, env=os.environ | {"GO111MODULE": "on"}, check=True)
    go_record = record_scenario("go", go_binary, out, repo)
    probe = run_go_probe(out, repo)
    if probe["child"] != go_record["child"]:
        raise RuntimeError("folder pass probe and Go daemon disagree on the tick child: "
                           f"{probe['child']} vs {go_record['child']}")
    go_record["stop_cancel"] = probe["stop_cancel"]
    cpp_record = record_scenario("cpp", args.cpp, out, repo)
    problems = compare(go_record, cpp_record)
    if problems:
        raise SystemExit("folder pass C++ differs from Go:\n" + "\n".join(problems))
    args.golden.write_text(json.dumps(go_record, indent=2, sort_keys=True) + "\n")
    cases = len(go_record["passes"]) + 1
    print(f"folder_pass cases go-equal={cases}/{cases}")
    print(f"folder_pass golden={args.golden}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
