#!/usr/bin/env python3
"""Isolated integration tests for the service (workspaced) and the workspace program.

Usage: integration_test.py BINARY [--containerd] [--via-daemon] [-k SCENARIO]

Every scenario creates its own config, backend, socket, state and view under
a private /dev/shm/bs-* directory, starts its own `serve`, stops it, and the
directory is removed afterwards. Nothing outside that directory is touched.
"""
import hashlib
import re
import shlex
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import socket
import traceback

# The harness runs with the unit's umask (deploy/overlayfs-pipeline.service
# UMask=0027), set here and again before each scenario, so a caller's umask
# (0077 after a host reset) does not change what the clients and fixtures the
# harness starts create. The daemon sets 0027 itself (main.go serviceUmask);
# what other uids must reach (release_dir) gets its mode explicitly.
HARNESS_UMASK = 0o027
os.umask(HARNESS_UMASK)

# `integration_test.py -guard DIR` is the fixture guard's own process (the
# fixture guard section below, spotted here before argv[1] is read as a binary).
# `integration_test.py -guard DIR` is the fixture guard's own process (the
# fixture guard section below, spotted here before argv[1] is read as a binary).
is_guard = len(sys.argv) == 3 and sys.argv[1] == '-guard'
binary = None if is_guard else Path(sys.argv[1]).resolve(strict=True)
# The scenarios drive test hooks: the binary must be the test build
# (go build -tags testhooks); a release build has none (hooks_release.go).
_version = '' if is_guard else subprocess.run([binary, '-version'], capture_output=True, text=True).stdout
if 'testhooks=on' not in _version and not is_guard:
    sys.exit(f'integration_test: {binary} is not a test build (-version: {_version.strip() or "none"}); '
             'build it with `go build -tags testhooks`')
sys.path.insert(0, str(Path(__file__).resolve().parent / 'tests'))
import scratch_paths  # noqa: E402  (host paths: $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch)
# BS_TEST_ROOT: where the scenarios' private bs-* directories go (default /dev/shm).
TEST_ROOT = os.environ.get('BS_TEST_ROOT', '/dev/shm')
only = sys.argv[sys.argv.index('-k') + 1] if '-k' in sys.argv else None
if is_guard:
    only = None
# --via-daemon: every Pipeline runs `daemon` instead of `serve`, and its CLI
# calls of the client commands go through the control socket.
via_daemon = '--via-daemon' in sys.argv[2:]
# What --via-daemon changed in the running scenario: CLI calls routed through
# the control socket, and Pipeline servers started as `daemon` instead of
# `serve`. A scenario of the via pass that did neither ran exactly as in the
# direct pass (flake-analysis: 289 of 351 via logs routed nothing), so the pass
# fails it unless it is marked @via_identical, which the pass skips and counts.
routed = []
daemon_starts = []
# The daemon's line once its start succeeded. Matched with the closing quote and
# the space: its refusing lines start with the same words
# (`msg="daemon listening (refusing: start failed ...)"`, daemon.go runStart and
# refuseAll), and a plain substring let a scenario go on against a daemon that
# refuses every request with 75 (folder-all5: "starting since").
LISTENING = 'msg="daemon listening" '
REFUSING = 'msg="daemon listening (refusing'
CLIENT_COMMANDS = {'status', 'list', 'head', 'sweep'}


def client_form(args):
    """The daemon serves only the read-only form of sweep (without -apply or -everything)."""
    if args[0] == 'sweep':
        return not {'-apply', '-everything'} & set(args)
    return args[0] in CLIENT_COMMANDS
servers = []
# Every daemon runs in a delegated cgroup of its own (ENGINE-GOALS B3 (a):
# landings and execs run in per-job cgroups below it), as the unit's
# Delegate=yes gives the service; systemd-run --scope execs the command
# itself, so the Popen pid is the daemon's.
# Every daemon also runs under a hard memory ceiling (incident 2026-12-09:
# processes named build-snapshott reached 421 GB and 367 GB anon and the
# user.slice OOM killer took the agents' tmux scope with them). The harness
# re-executes itself in a delegated scope H of its own and then owns H's
# cgroup tree:
#   H/harness  this process, its clients and builds, and every daemon started
#              without a cgroup of its own (non-delegated on purpose)
#   H/d-<n>    one delegated daemon (as the unit's Delegate=yes gives the
#              service: it moves itself to H/d-<n>/daemon, jobs below)
# each with memory.max = MEMORY_MAX and memory.swap.max = 0. A daemon killed
# at its limit shows as "oom" in that cgroup's memory.events.local (systemd's
# scope Result does not: measured "success" for an OOM-killed process in a
# Delegate=yes scope). @memory_max raises the limit for a scenario that needs
# more, BS_TEST_MEMORY_MAX changes the default ('max': none). Without systemd-run, the
# fallback is GOMEMLIMIT (soft: nothing is killed).
MEMORY_MAX = os.environ.get('BS_TEST_MEMORY_MAX', '8G')
if shutil.which('systemd-run') and not os.environ.get('BS_TEST_HARNESS_SCOPE') and __name__ == '__main__' and not is_guard and \
        subprocess.run(['systemd-run', '--user', '--scope', '--quiet', '-p', 'Delegate=yes', 'true'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    os.environ['BS_TEST_HARNESS_SCOPE'] = '1'
    os.execvp('systemd-run', ['systemd-run', '--user', '--scope', '--quiet', '--collect', '-p', 'Delegate=yes',
                              '--unit', f'overlayfs-pipeline-test-harness-{os.getpid()}-{time.time_ns()}.scope',
                              sys.executable, *sys.argv])


def memory_bytes(text):
    """A systemd-style size (digits with K, M, G or T) in bytes."""
    shift = {'K': 10, 'M': 20, 'G': 30, 'T': 40}.get(text[-1:], 0)
    return int(text[:-1] if shift else text) << shift


def _harness_tree():
    """H, once this process sits in H/harness with the memory controller on for H's children; None when H is not ours."""
    if not os.environ.get('BS_TEST_HARNESS_SCOPE'):
        return None
    if os.environ.get('BS_TEST_HARNESS_NESTED'):
        # A run the harness started inside its own H/harness (a0_incident_rm_rf
        # in its mount namespace): already under H/harness's memory.max, and
        # H/harness holds the outer process, so no child tree can be made there
        # (a cgroup with processes cannot enable controllers: EBUSY).
        return None
    own = Path('/sys/fs/cgroup' + open('/proc/self/cgroup').read().strip().split('::')[-1])
    try:
        (own / 'harness').mkdir(exist_ok=True)
        (own / 'harness' / 'cgroup.procs').write_text(str(os.getpid()))
        (own / 'cgroup.subtree_control').write_text('+memory')
    except OSError as e:
        sys.exit(f'integration_test: cannot set up the memory-limited cgroups under {own}: {e}')
    return own


HARNESS_TREE = _harness_tree()

if HARNESS_TREE is None:
    if MEMORY_MAX != 'max':
        os.environ.setdefault('GOMEMLIMIT', f'{memory_bytes(MEMORY_MAX)}B')
memory_cgroups = []  # cgroups of the running scenario: H/harness and its daemons'


def limit_cgroup(cg):
    """memory.max = MEMORY_MAX and no swap on cg, which joins the scenario's watched cgroups."""
    (cg / 'memory.max').write_text('max' if MEMORY_MAX == 'max' else str(memory_bytes(MEMORY_MAX)))
    (cg / 'memory.swap.max').write_text('0')
    memory_cgroups.append((cg, oom_events(cg)))


def oom_events(cg):
    """'oom' of cg's memory.events.local: times cg's own memory.max invoked the OOM killer."""
    try:
        for line in open(cg / 'memory.events.local'):
            if line.startswith('oom '):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def memory_killed():
    """The scenario's cgroups whose own memory.max killed a process; forgets them and removes the daemons' ones."""
    # A delegated daemon caps its own leaf d-<n>/daemon (service_memory_max_bytes): a kill there counts too; its
    # jobs' cgroups (d-<n>/job-*) do not: a job ended at its own limit is the engine's verdict, not a setup error.
    killed = [f'{cg} (MemoryMax={MEMORY_MAX})' for cg, before in memory_cgroups if oom_events(cg) > before]
    killed += [f'{cg}/daemon (the daemon\'s own memory.max={(cg / "daemon" / "memory.max").read_text().strip()}, service_memory_max_bytes)'
               for cg, _ in memory_cgroups if cg.name.startswith('d-') and oom_events(cg / 'daemon') > 0]
    for cg, _ in memory_cgroups:
        if cg.name.startswith('d-'):
            for sub in sorted(cg.rglob('*'), key=lambda p: -len(p.parts)):
                if sub.is_dir():
                    try:
                        sub.rmdir()
                    except OSError:
                        pass
            try:
                cg.rmdir()
            except OSError:
                pass  # a daemon still runs in it
    memory_cgroups.clear()
    return killed


def delegated_scope(cmd):
    """cmd in a cgroup of its own below H, capped, with the memory controller available (Delegate=yes);
    the shell execs cmd, so the Popen pid is the daemon's."""
    if HARNESS_TREE is None:
        return [str(c) for c in cmd]
    cg = HARNESS_TREE / f'd-{len(memory_cgroups)}-{time.monotonic_ns()}'
    cg.mkdir()
    limit_cgroup(cg)
    return ['/bin/sh', '-c', 'echo $$ > "$0/cgroup.procs" && exec "$@"', str(cg)] + [str(c) for c in cmd]


def memory_setup_error(name):
    """The setup error of scenario NAME when one of its daemons was OOM-killed
    at its MemoryMax (None otherwise); consumes the scenario's cgroups."""
    oom = memory_killed()
    if oom:
        return (f'SETUP ERROR: {name}: a daemon was killed at its memory limit in {", ".join(oom)} '
                f'(raise the harness limit with @memory_max)')
    return None


class Pipeline:
    def __init__(self, tmp, **settings):
        self.root = Path(tmp)
        self.root.mkdir(exist_ok=True)
        self.view = self.root / 'view'
        self.state = self.root / 'state'
        self.socket = self.root / 'run' / 'plugin.sock'
        self.backend = self.root / 'backend'
        self.log = self.root / 'log' / 'audit.jsonl'
        self.config = self.root / 'pipeline.json'
        self.serve_err = self.root / 'serve.err'
        self.env = dict(os.environ, CCACHE_DIR=str(self.root / 'cache'),
                        CCACHE_CONFIGPATH=str(self.root / 'ccache.conf'))
        self.env.pop('BUILD_SNAPSHOTTER_CONFIG', None)
        (self.root / 'ccache.conf').touch()
        flags = ['-config', self.config, '-root', self.backend, '-socket', self.socket,
                 '-state', self.state, '-view', self.view, '-log-file', self.log,
                 '-min-free-bytes', str(1 << 20), '-lock-timeout', '5', '-control', self.root / 'run-control' / 'control.sock']
        for key, value in settings.items():
            flags += ['-' + key.replace('_', '-'), str(value)]
        good(self.cli('init', *flags, config=False))
        self.plugin = None

    def cli(self, *args, background=False, config=True, **kwargs):
        env = self.env
        # Writing forms are operator-only: run locally, as an operator would with sudo -u.
        if via_daemon and config and client_form(args):
            config, env = False, dict(env, BUILD_SNAPSHOTTER_CONTROL=str(self.control))
            routed.append(args[0])
        cmd = [binary, args[0], *(['-config', self.config] if config else []), *args[1:]]
        if background:
            return subprocess.Popen(cmd, env=env, **kwargs)
        return subprocess.run(cmd, env=env, text=True, capture_output=True, **kwargs)

    @property
    def control(self):
        return self.root / 'run-control' / 'control.sock'

    def start(self, **env):
        served = self.serve_err.read_text().count(LISTENING if via_daemon else 'msg=serving') if self.serve_err.exists() else 0
        server = [binary, 'serve', '-config', self.config]
        if via_daemon:
            self.control.parent.mkdir(exist_ok=True)
            server = delegated_scope([binary, 'daemon', '-config', self.config])
            daemon_starts.append(self.config)
        with open(self.serve_err, 'a') as err:
            self.plugin = subprocess.Popen(server, stderr=err, env=dict(os.environ, **env))
        servers.append(self.plugin)
        deadline = time.monotonic() + 3
        while self.serve_err.read_text().count(LISTENING if via_daemon else 'msg=serving') == served:
            assert self.plugin.poll() is None, f'serve exited: {self.plugin.returncode} {self.serve_err.read_text()}'
            assert time.monotonic() < deadline, 'serve did not bind'
            time.sleep(0.01)
        return self

    def stop(self):
        if self.plugin and self.plugin.poll() is None:
            self.plugin.terminate()
            self.plugin.wait()

    def build(self, script, *flags, background=False, **kwargs):
        return self.cli('run', *flags, '--', 'sh', '-ec', script, background=background, **kwargs)

    def head(self):
        return good(self.cli('head')).strip()

    def names(self):
        return {line.split('\t')[0] for line in good(self.cli('list')).splitlines()}

    def kinds(self):
        return dict(line.split('\t')[:2] for line in good(self.cli('list')).splitlines())

    def status(self):
        return json.loads(good(self.cli('status', '-json')))

    def records(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()]


def good(result):
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    return result.stdout


def refused(result, text, code=75):
    assert result.returncode == code and text in result.stderr, (result.returncode, result.stdout, result.stderr)


scenarios = []


def scenario(fn):
    scenarios.append(fn)
    return fn


def via_identical(fn):
    """--via-daemon changes nothing in FN: it starts no Pipeline server and makes no client call through
    Pipeline.cli (it talks to a Daemon of its own in both modes, or to no service at all). The via pass
    skips it and reports it as skipped instead of running a copy of the direct pass."""
    fn.via_identical = True
    return fn


@via_identical
@scenario
def fixture_project_file_matches_the_accepted_schema(tmp):
    """The project file this harness writes (project_yml) is one the engine accepts, and the file `.up` writes to
    prove a retired section is refused differs from it in that key only. The engine decodes the file itself
    (parseProjectFile); its Go test of this fixture shape runs here, so a change on either side fails at this
    scenario instead of in the up of every scenario with the engine's own "project file: ..." words."""
    path = '/dev/shm/pipeline/agents/p'
    tree = project_yml('p', path)
    keys = [line.split(':', 1)[0] for line in tree.splitlines() if ':' in line]
    assert keys == ['version', 'project', 'path'], keys
    assert 'path: %s\n' % path in tree, tree
    print("PASS: the harness writes the project file the engine's keys name", flush=True)
    for retired in ('landing', 'worktree', 'sandbox'):
        # The file `.up` writes as "the retired section is refused" differs from the accepted one in that key only.
        bad = project_yml('p', path).replace('path:', retired + ':', 1)
        assert bad != tree and retired + ':' in bad, bad
        print('PASS: the fixture differs from the retired-%s file in that key only' % retired, flush=True)
    r = subprocess.run(['go', 'test', '-count=1', '-run', '^TestFixtureProjectFileIsAccepted$', './internal/engine'],
                       cwd=Path(__file__).resolve().parent, capture_output=True, text=True,
                       env=dict(os.environ, GO111MODULE='on'))
    assert r.returncode == 0, (r.stdout + r.stderr)[-800:]
    print("PASS: TestFixtureProjectFileIsAccepted accepts it with the engine's own decoder", flush=True)


def memory_max(limit):
    """A scenario whose daemons need more than the default MemoryMax raises it
    here, explicitly: the daemon's admission books every job's reservation
    against its own cgroup's memory.max."""
    def mark(fn):
        fn.memory_max = limit
        return fn
    return mark


GATES = ['gate', 'gate2', 'gate3', 'gate4'] + [f'g{i}' for i in range(5, 16)]
# The fixture project's build: a plain sh script, no build system. A source
# target src/X.c is checked (no BROKEN) and copied to build/src/X.c.out; `all`
# builds every source (each printed, as a build prints its progress); a gate waits for its flag in the test I/O directory
# once (its output then exists, as a build system would skip it); failgate
# waits and fails; anything else is an unknown target.
BUILD_SCRIPT = '''#!/bin/sh
set -eu
io={tmp}
[ $# -gt 0 ] || set -- all
for t in "$@"; do
    case $t in
    all) set -- src/*.c; for s in "$@"; do "$0" "$s"; done ;;
    src/*.c)
        if grep -q BROKEN "$t"; then echo "build: $t is BROKEN" >&2; exit 1; fi
        mkdir -p build/src; cp "$t" "build/$t.out"; echo "build: $t -> build/$t.out" ;;
    noisy) head -c 209715200 /dev/zero | tr '\\0' x >&2; echo >&2 ;;
    failgate) touch "$io/failgate.started"; sh -c "while [ ! -e $io/failgate ]; do sleep 0.05; done"; exit 1 ;;
    {gates})
        if [ ! -e "build/$t" ]; then
            # the waiting process names its flag (tests find it by that)
            touch "$io/$t.started"; sh -c "while [ ! -e $io/$t ]; do sleep 0.05; done"; mkdir -p build; touch "build/$t"
        fi ;;
    *) echo "build: unknown target $t" >&2; exit 1 ;;
    esac
done
'''


def workspace_binary():
    """The user's program (cmd/workspace) beside the one under test, as install.sh builds the two; a release
    directory holds it already, so there the sibling under test is taken."""
    for cand in (binary.parent / 'workspace', binary.parent / 'bin' / 'workspace'):
        if cand.is_file():
            return cand
    sys.exit(f'integration_test: no workspace program beside {binary} (build cmd/workspace into the same '
             'directory as cmd/workspaced, as install.sh does)')


def service_binary():
    """The workspaced beside the binary under test, the program the daemon's and the service's commands
    belong to (R3 split, 1a20cef): the client commands answer "run workspace X" from a workspaced without
    a config, so every service-side invocation here runs this program. Falls back to BINARY when no
    workspaced sits beside it (a lone testhooks build)."""
    sibling = Path(binary).parent / 'workspaced'
    return sibling if sibling.exists() else Path(binary)


def release_dir(tmp):
    """A release-like directory: the two programs and their scripts side by side, as install.sh lays them out
    (workspaced and workspace; a0_incident_rm_rf runs this suite again on such a release)."""
    release = Path(tmp) / 'release'
    release.mkdir()
    release.chmod(0o755)  # other uids run the release's files (holders_lockfile_service_owned)
    here = Path(__file__).resolve().parent
    for name, src in (('workspaced', binary), ('workspace', workspace_binary())):
        (release / name).write_bytes(src.read_bytes())
        (release / name).chmod(0o755)
    # The fork, as the release lays it out: every build view is mounted by it (forkmount.go).
    # The source: next to the binary under test (a build directory), or bin/ of a release
    # (a0_incident_rm_rf runs this suite again on the binary of a release_dir()), else the
    # harness's fork WT_FUSE (negative-controls builds `bs` alone into the mutant's tree).
    fork = next((p for p in (binary.parent / 'fuse-overlayfs', binary.parent / 'bin' / 'fuse-overlayfs') if p.exists()), Path(WT_FUSE))
    (release / 'bin').mkdir()
    (release / 'bin' / 'fuse-overlayfs').write_bytes(fork.read_bytes())
    (release / 'bin' / 'fuse-overlayfs').chmod(0o755)
    return release / 'workspaced'


class Daemon:
    """`daemon` of a disposable pipeline on a disposable control socket, and clients for it."""

    def __init__(self, p, bs, env=None, delegated=True, refusing=False):
        """Returns once the daemon logs that its start succeeded (LISTENING). REFUSING=True: a scenario that
        starts a daemon meant to refuse (a failing start, a newer state format) returns once either line is logged."""
        self.p, self.bs = p, bs
        self.control = p.root / 'run-control' / 'control.sock'
        self.control.parent.mkdir(exist_ok=True)
        self.err = p.root / 'daemon.err'
        before = self.err.read_text() if self.err.exists() else ''
        listened, refusals = before.count(LISTENING), before.count(REFUSING)
        with open(self.err, 'a') as err:
            self.proc = subprocess.Popen((delegated_scope([bs, 'daemon', '-config', p.config]) if delegated else [bs, 'daemon', '-config', p.config]), stderr=err,
                                         env=dict(os.environ, **(env or {})))
        servers.append(self.proc)
        deadline = time.monotonic() + 5
        while (text := self.err.read_text()).count(LISTENING) == listened:
            if refusing and text.count(REFUSING) > refusals:
                break
            assert self.proc.poll() is None, f'daemon exited: {self.proc.returncode} {text}'
            assert time.monotonic() < deadline, ('daemon did not listen' + (
                f'; it refuses every request: {[l for l in text.splitlines() if REFUSING in l][-1][-600:]}' if text.count(REFUSING) > refusals else ''))
            time.sleep(0.01)
        self.env = {k: v for k, v in p.env.items() if k != 'BUILD_SNAPSHOTTER_CONFIG'}
        self.env['BUILD_SNAPSHOTTER_CONTROL'] = str(self.control)

    # `up` books a workspace container in the workspace program (R3: "up is the workspace program's command");
    # `down` stays the service's (it stops a project as workspaced's own operator command, and the kill-point
    # scenarios measure its journal on the service side), and `ps` is the service's inventory too.
    CLIENT_PROGRAMS = {'up': 'workspace', 'config': 'workspace', 'explain': 'workspace',
                       'status': 'workspace', 'list': 'workspace', 'head': 'workspace', 'sweep': 'workspace',
                       'folder': 'workspace'}
    # workspaced keeps answering these without a config (unsplitClientCommands, internal/engine/main.go:219).

    def client(self, *args, background=False, cwd=None, env=None, **kwargs):
        program = workspace_binary() if args and args[0] in self.CLIENT_PROGRAMS else self.bs
        cmd = [program, *args]
        env = dict(self.env, **(env or {}))
        if background:
            return subprocess.Popen(cmd, env=env, cwd=cwd, **kwargs)
        return subprocess.run(cmd, env=env, cwd=cwd, text=True, capture_output=True, **kwargs)

    def raw(self, argv, extra=0):
        """Send a request as any client could, bypassing the CLI's own routing."""
        import socket
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock, open(os.devnull, 'r+b') as null:
            sock.connect(str(self.control))
            socket.send_fds(sock, [json.dumps({'argv': argv}).encode() + b'\n'], [null.fileno()] * (3 + extra))
            return json.loads(sock.makefile().readline())

    def raw_fds(self, argv, fds):
        """Send a request with the given descriptors (beyond stdio) and return the open socket."""
        import socket
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(str(self.control))
        socket.send_fds(sock, [json.dumps({'argv': argv}).encode() + b'\n'], fds)
        return sock

    def stop(self):
        self.proc.terminate()
        self.proc.wait()


def processes_mentioning(text):
    """Pids whose command line contains text (read from /proc; nothing is signalled)."""
    pids = []
    for entry in Path('/proc').iterdir():
        try:
            if entry.name.isdigit() and text.encode() in (entry / 'cmdline').read_bytes():
                pids.append(int(entry.name))
        except OSError:
            pass
    return pids


SEED_SCRIPT = '''#!/usr/bin/env bash
# Fixture project's seed: build everything.
set -euo pipefail
{extra}
tools/build.sh all
'''

VERIFY_SCRIPT = r'''#!/usr/bin/env bash
# Fixture project's verify: builds the landing's targets (all when none) and
# compares each named source's output with the source; the cover check rejects a
# change whose diff contains COVERFAIL; a change that turns a non-empty file
# into an empty one is refused, naming the files.
set -euo pipefail
printf '%s\0' "$@" > {tmp}/verify.args
tools/build.sh "$@"
for s in "$@"; do
    case $s in src/*.c) cmp -s "$s" "build/$s.out" || {{ echo "verify: build/$s.out differs from $s" >&2; exit 1; }} ;; esac
done
printf '%s %s\n' "$PIPELINE_BASE" "$PIPELINE_CANDIDATE" >> {tmp}/cover.calls
if git diff "$PIPELINE_BASE" "$PIPELINE_CANDIDATE" | grep -q COVERFAIL; then
    echo "cover: the change contains COVERFAIL" >&2
    exit 1
fi
empty=$(git hash-object -t blob --stdin </dev/null)
emptied=$(git diff --raw --no-renames --no-abbrev "$PIPELINE_BASE" "$PIPELINE_CANDIDATE" |
    awk -v e="$empty" -F'\t' '{{ split($1, f, " "); if (f[5] == "M" && f[3] != e && f[4] == e) print $2 }}')
if [ -n "$emptied" ]; then
    echo "refused: the change turns non-empty files into empty ones: $emptied" >&2
    exit 1
fi
'''


def project_yml(name, path, extra=''):
    """The fixture's project file: the engine only supplies workspaces, so a project declares its path and
    nothing about how it builds or verifies (ordinary Git remotes and their hooks own that)."""
    return f'''version: 1
project: {name}
path: {path}
{extra}'''


class ProjectFixture:
    """A pipeline with a projects directory and a daemon; projects declared by overlayfs-pipeline.yml and brought up by clients."""

    def __init__(self, tmp, daemon_env=None, **settings):
        self.tmp = Path(tmp)
        self.tmp.mkdir(parents=True, exist_ok=True)
        self.bs = release_dir(self.tmp)
        self.projects = self.tmp / 'projects'
        settings.setdefault('maintenance_every', 1)
        self.p = Pipeline(self.tmp, projects=self.projects, project_path=self.tmp, **settings)
        self.genv = dict(self.p.env, GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t',
                         GIT_COMMITTER_EMAIL='t@t', GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1')
        self.d = Daemon(self.p, self.bs, daemon_env)
        self.d.env.update({k: v for k, v in self.genv.items() if k.startswith('GIT_')})
        self.name = 'p'
        self.canonical, self.warm = self.add_project('p')
        self.user = self.tmp / 'user'
        subprocess.run(['git', 'clone', '-q', self.canonical, self.user], env=self.genv, check=True)
        self.branch = 0

    def git(self, where, *args, check=True):
        r = subprocess.run(['git', '-C', where, *args], env=self.genv, text=True, capture_output=True)
        if check:
            assert r.returncode == 0, (args, r.stderr)
        return r.stdout.strip()

    def source(self, name, seed_extra='', files=None):
        """The project's own repository: sources, its sh build, seed and verify scripts, overlayfs-pipeline.yml."""
        src = self.tmp / f'src-{name}'
        subprocess.run(['git', 'init', '-q', '-b', 'main', src], env=self.genv, check=True)
        (src / 'src').mkdir()
        (src / 'tools').mkdir()
        (src / 'src/a.c').write_text('a1\n')
        (src / 'src/b.c').write_text('b1\n')
        (src / 'BRIEF.md').write_text('brief\n')
        (src / '.gitignore').write_text('build/\n')
        for script, text in (('pipeline-seed.sh', SEED_SCRIPT.format(extra=seed_extra)), ('pipeline-verify.sh', VERIFY_SCRIPT.format(tmp=self.io(name))),
                             ('build.sh', BUILD_SCRIPT.format(tmp=self.io(name), gates='|'.join(GATES)))):
            (src / 'tools' / script).write_text(text)
            (src / 'tools' / script).chmod(0o755)
        for path, text in (files or {}).items():
            (src / path).write_text(text)
        self.git(src, 'add', '-A')
        self.git(src, 'commit', '-qm', 'base')
        return src

    def yml(self, name, limits=''):
        path = self.tmp / ('warm' if name == 'p' else f'warm-{name}')
        file = self.tmp / f'{name}.yml'
        file.write_text(project_yml(name, path, limits))
        return file, path

    def add_project(self, name, seed_extra='', files=None, background=False, **kwargs):
        """Create the project's repository and bring it up (`up -f FILE --source REPO`)."""
        src = self.source(name, seed_extra, files)
        file, path = self.yml(name)
        if background:
            return self.d.client('up', '-f', str(file), '--source', str(src), background=True, **kwargs)
        good(self.d.client('up', '-f', str(file), '--source', str(src)))
        return self.projects / f'{name}.git', path

    def main(self):
        return self.git(self.canonical, 'rev-parse', 'refs/heads/published')

    def advance(self, path, text, msg, name=None):
        """Commit PATH=TEXT in the project's own repository and move the project forward to it (`up --source`):
        the published line fast-forwards and up checks the new tip out. Returns the client's result."""
        name = name or self.name
        src = self.tmp / f'src-{name}'
        (src / path).write_text(text)
        self.git(src, 'add', '--', path)
        self.git(src, 'commit', '-qm', msg, '--', path)
        return self.d.client('up', '-f', str(self.tmp / f'{name}.yml'), '--source', str(src))

    def show(self, path, rev='refs/heads/published'):
        return self.git(self.canonical, 'show', f'{rev}:{path}') + '\n'


    def io(self, name=None):
        """The project's test I/O directory (its testio cache volume): what its builds may write for the test to see."""
        return self.tmp / 'io' / (name or self.name)


    def epoch(self):
        record = self.projects / f'{self.name}.json'
        if not record.exists():
            record = self.projects / f'{self.name}.state'
        return json.loads(record.read_text())['epoch']

    def snap(self, oid):
        return f'{self.name}.{self.epoch()}.git-{oid}'


def project_fixture(tmp, daemon_env=None, **settings):
    return ProjectFixture(tmp, daemon_env, **settings)


def seeded(f):
    return f.main()


@scenario
def compose_path_only(tmp):
    """Workspace-only projects: up with a top-level path checks out the source of the published commit into a
    snapshot without running any project code; the retired landing: section is refused; up --source
    fast-forwards an existing project and checks out the new tip; a rewind is refused; land and exec are gone."""
    f = project_fixture(tmp)
    tip = f.main()
    snap = f.snap(tip)
    assert snap in f.p.names(), (snap, f.p.names())
    archive = f.tmp / 'gen.tar'
    good(f.p.cli('archive', '-o', archive, snap))
    names = subprocess.run(['tar', '-tf', archive], capture_output=True, text=True, check=True).stdout.split()
    norm = {n.removeprefix('./').rstrip('/') for n in names}
    assert {'src/a.c', 'src/b.c', 'tools/pipeline-seed.sh', '.git'} <= norm, sorted(norm)[:40]
    assert not any(n.startswith('build') for n in norm), ('a project script ran in the service', sorted(norm))
    print('PASS: up checked out the source of the published commit and ran no project script', flush=True)

    bad = f.tmp / 'legacy.yml'
    bad.write_text(f'version: 1\nproject: p\nlanding:\n  path: {f.warm}\n  seed: tools/pipeline-seed.sh\n  verify: tools/pipeline-verify.sh\n')
    r = f.d.client('up', '-f', str(bad))
    assert r.returncode == 2 and 'field landing not found' in r.stderr, (r.returncode, r.stderr[-400:])
    bad.write_text(project_yml('p', '/etc/elsewhere'))
    r = f.d.client('up', '-f', str(bad))
    assert r.returncode == 2 and 'not under an allowed prefix' in r.stderr, (r.returncode, r.stderr[-400:])
    for gone in ('land', 'exec'):
        reply = f.d.raw([gone, '-project', 'p'])
        assert reply['exit'] == 2, (gone, reply)
    print('PASS: the landing: section, a path outside project_paths, land and exec are refused', flush=True)

    file = f.tmp / 'p.yml'
    src = f.tmp / 'src-p'
    (src / 'src/a.c').write_text('a2\n')
    f.git(src, 'commit', '-qam', 'next')
    nxt = f.git(src, 'rev-parse', 'HEAD')
    r = good(f.d.client('up', '-f', str(file), '--source', str(src)))
    assert f.main() == nxt and f.snap(nxt) in f.p.names(), (r, f.main(), nxt)
    archive = f.tmp / 'gen2.tar'
    good(f.p.cli('archive', '-o', archive, f.snap(nxt)))
    out = subprocess.run(['tar', '-xOf', archive, './src/a.c'], capture_output=True, text=True)
    if out.returncode != 0:
        out = subprocess.run(['tar', '-xOf', archive, 'src/a.c'], capture_output=True, text=True, check=True)
    assert out.stdout == 'a2\n', out.stdout
    r = good(f.d.client('up', '-f', str(file), '--source', str(src)))
    assert 'up to date' in r, r
    print('PASS: up --source fast-forwards an existing project and checks out its new tip; again is a no-op', flush=True)

    f.git(src, 'reset', '-q', '--hard', tip)
    r = f.d.client('up', '-f', str(file), '--source', str(src))
    assert r.returncode == 2 and 'only a fast-forward' in r.stderr and f.main() == nxt, (r.returncode, r.stderr[-400:])
    print('PASS: a rewind of the published line is refused', flush=True)
    f.d.stop()


def wait_for(predicate, what, seconds=15):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, what
        time.sleep(0.05)


@scenario
def review_r3_client_cannot_write(tmp):
    """R3: clients cannot move named roots, apply sweeps, remove, pause or resume; read-only queries stay."""
    f = project_fixture(tmp)
    tip = seeded(f)
    good(f.p.cli('run', '-commit', 'decoy', '--', 'true'))
    for argv in (['root', 'p.refs.heads.main', 'decoy'], ['sweep', '-apply'], ['remove', '-apply', f.snap(tip)],
                 ['pause', '-reason', 'x'], ['resume']):
        reply = f.d.raw(argv)
        assert reply['exit'] == 2, (argv, reply)
    good(f.d.client('sweep'))
    good(f.d.client('status'))
    assert f.snap(tip) in f.p.names() and not f.p.state.joinpath('paused').exists()
    print('PASS: R3 root NAME SNAPSHOT, sweep -apply, remove, pause and resume are refused through the socket; queries work', flush=True)


@scenario
@via_identical
def review_r5_supervisor(tmp):
    """R5: the request supervisor leaves no descendant behind, on SIGTERM and after a normal exit."""
    import signal
    mark = f'r5sup-{os.getpid()}-{Path(tmp).name}'
    stray = f'trap "" TERM; while :; do sleep 0.2; done # {mark}'
    try:
        sup = subprocess.Popen([binary, 'request-supervisor', '1', '0', 'sh', '-c',
                                f"trap '' TERM; setsid sh -c '{stray}' & sleep 600 # {mark}"])
        servers.append(sup)
        wait_for(lambda: len(processes_mentioning(mark)) >= 2, 'stray processes did not start')
        sup.send_signal(signal.SIGTERM)
        assert sup.wait(10) == 128 + signal.SIGKILL, sup.returncode  # the command ignored SIGTERM and was killed
        assert not processes_mentioning(mark), ('descendants survived SIGTERM of the supervisor', processes_mentioning(mark))
        sup = subprocess.Popen([binary, 'request-supervisor', '1', '0', 'sh', '-c', f"setsid sh -c '{stray}' & sleep 0.3; exit 3 # {mark}"])
        assert sup.wait(10) == 3, sup.returncode
        assert not processes_mentioning(mark), ('a descendant survived the command\'s exit', processes_mentioning(mark))
    finally:
        for pid in processes_mentioning(mark):
            try:
                os.kill(pid, 9)
            except ProcessLookupError:
                pass
    print('PASS: R5 request-supervisor kills a setsid descendant ignoring SIGTERM, on SIGTERM and after the command exits; status relayed', flush=True)


def idle_peers(control, count):
    import socket
    peers = []
    for _ in range(count):
        peer = socket.socket(socket.AF_UNIX)
        peer.connect(str(control))
        peer.sendall(b'{')
        peers.append(peer)
    return peers


@scenario
@via_identical
def review_r6_daemon_lifetime(tmp):
    """R6: idle peers do not keep a stopped daemon alive, and running out of descriptors does not stop it."""
    import resource
    import signal
    # 120 idle peers of one uid: above labels' default per-uid cap (64), which
    # would refuse this test's own status; the cap is not what this tests.
    f = project_fixture(tmp, max_clients_per_uid=200)
    peers = idle_peers(f.d.control, 120)
    try:
        good(f.d.client('status', '-json'))
        # Barrier: every peer is accepted (the daemon holds a socket for
        # each) before the SIGTERM, whatever the load.
        def held():
            n = 0
            for fd in os.listdir(f'/proc/{f.d.proc.pid}/fd'):
                try:
                    n += os.readlink(f'/proc/{f.d.proc.pid}/fd/{fd}').startswith('socket:')
                except OSError:
                    pass
            return n
        wait_for(lambda: held() >= 120, 'the daemon did not accept the 120 peers', 30)
        f.d.proc.send_signal(signal.SIGTERM)
        try:
            code = f.d.proc.wait(5)
        except subprocess.TimeoutExpired:
            raise AssertionError('daemon still running 5 s after SIGTERM while 120 idle peers are connected')
    finally:
        for peer in peers:
            peer.close()
    assert code == 0, (code, f.d.err.read_text()[-1500:])
    # A daemon limited to 64 descriptors and flooded with 100 peers keeps running.
    f.d.control.unlink(missing_ok=True)
    err = f.tmp / 'daemon-emfile.err'
    with open(err, 'w') as out:
        daemon = subprocess.Popen(delegated_scope([f.bs, 'daemon', '-config', f.p.config]), stderr=out,
                                  preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64)))
    servers.append(daemon)
    wait_for(lambda: LISTENING in err.read_text(), 'daemon did not listen')
    import socket
    peers = []
    try:
        for _ in range(100):
            peer = socket.socket(socket.AF_UNIX)
            peer.connect(str(f.d.control))
            peers.append(peer)
        time.sleep(0.5)
        assert daemon.poll() is None, ('daemon exited when it ran out of descriptors', err.read_text()[-500:])
    finally:
        for peer in peers:
            peer.close()
    wait_for(lambda: f.d.client('status').returncode == 0, 'daemon does not serve after the flood')
    daemon.terminate()
    daemon.wait()
    print('PASS: R6 SIGTERM stops the daemon despite idle peers; EMFILE on accept does not stop it', flush=True)


@scenario
@via_identical
def review_r6_request_limits(tmp):
    """R6: request-line deadline, connection cap and descriptor count."""
    import socket
    f = project_fixture(tmp, max_clients=4, request_timeout=3)
    idle = idle_peers(f.d.control, 1)[0]
    idle.settimeout(8)
    started = time.monotonic()
    data = idle.recv(4096)
    assert time.monotonic() - started < 6 and (data == b'' or b'"exit":2' in data), data
    idle.close()

    def dropped(peer):
        """The daemon answered or closed PEER: past request_timeout_seconds, or refused at accept."""
        try:
            return peer.recv(1, socket.MSG_PEEK | socket.MSG_DONTWAIT) is not None
        except BlockingIOError:
            return False
    # The cap holds only while the 4 peers are unread connections, i.e. for
    # request_timeout_seconds (3) after their accept. A status client that
    # starts later finds them dropped and is served (fullgate2 under load:
    # rc 0 in a 25 s run; reproduced by a 3.5 s stall before the status).
    # So the check counts only when no peer was dropped before the status
    # was answered; otherwise the attempt measured nothing and is repeated.
    for attempt in range(5):
        peers = idle_peers(f.d.control, 4)
        try:
            r = f.d.client('status')
            lost = sum(dropped(peer) for peer in peers)
        finally:
            for peer in peers:
                peer.close()
        if not lost:
            break
        print(f'R6 attempt {attempt + 1}: {lost} of the 4 peers were dropped before the status was answered '
              f'(status rc {r.returncode}); the cap was not in force, repeating', flush=True)
    assert not lost, 'in 5 attempts the status never arrived while the 4 peers were held (request_timeout_seconds=3)'
    assert r.returncode == 75 and 'busy' in r.stderr, (r.returncode, r.stderr)
    wait_for(lambda: f.d.client('status').returncode == 0, 'daemon does not serve after the peers left')
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['status'], [null.fileno()] * 6)
        reply = json.loads(sock.makefile().readline())
        sock.close()
    assert reply['exit'] == 2, reply
    print('PASS: R6 an idle peer is dropped after request_timeout_seconds; max_clients refuses with 75; extra descriptors refused', flush=True)


@scenario
@via_identical
def review_r9_release_manifest(tmp):
    """R9: activating an existing release verifies its content against the manifest written at install, and a
    tampered release is refused before current moves, so no daemon is asked for a handover (on this host the
    running daemon belongs to the operator's own installation and must be left alone)."""
    install = Path(__file__).resolve().parent / 'install.sh'
    prefix = Path(tmp) / 'prefix'
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    release = next((prefix / 'releases').iterdir())  # found on disk: the build's own noise shares stdout
    # The first activation of this fresh tree cannot hand over (the old release it replaces is not under this
    # prefix): install.sh says so and keeps current. What it installed is what this scenario needs.
    ok = r.returncode == 0 or ('the handover of a running daemon failed' in r.stderr and (prefix / 'current').exists())
    assert ok, (r.returncode, r.stderr[-400:])
    assert (release / 'workspaced').is_file() and (release / 'workspace').is_file(), sorted(os.listdir(release))
    victim = release / 'workspace'
    victim.chmod(0o755)
    with open(victim, 'ab') as f:
        f.write(b'\n# tampered\n')  # a binary: appended bytes, not read and re-encoded
    if (prefix / 'current').exists():
        (prefix / 'current').unlink()
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    assert r.returncode != 0 and 'workspace' in r.stderr and 'SHA256SUMS' in r.stderr, (r.returncode, r.stderr)
    assert not (prefix / 'current').exists(), 'a tampered release was activated'
    print('PASS: R9 --activate refuses a release whose files differ from its manifest', flush=True)


@scenario
@via_identical
def install_ships_fork_fuse(tmp):
    """Rehearsal B5: install.sh builds the fork at the submodule commit HEAD records, with the invoking user's cmake
    and ninja (root never builds the fork) from `git archive` of the private submodule store, and copies it, as root,
    into a root-owned prefix's release as bin/fuse-overlayfs (sum in bin/SHA256SUMS). Without cmake or ninja it fails
    naming it. The binary mounts with lockfile= (the distro build lacks it) and is also installed as
    PREFIX/fuse-overlayfs-<fork12>. A tampered bin/fuse-overlayfs, or a changed PREFIX/fuse-overlayfs-<fork12>, is
    refused by --activate."""
    here = Path(__file__).resolve().parent
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for a root-owned prefix')
    ienv = {'HOME': str(Path.home()), 'PATH': '/usr/bin:/bin', 'GOCACHE': os.environ.get('GOCACHE', str(Path(tmp) / 'gocache')),
            'GOTMPDIR': os.environ.get('GOTMPDIR', '/dev/shm'), 'TMPDIR': os.environ.get('TMPDIR', '/dev/shm'),
            'OVERLAYFS_PIPELINE_SCRATCH': str(Path(tmp) / 'scratch')}
    # No cmake for the caller: the fork cannot be built, and install.sh says so, naming it, before anything runs.
    # A PATH keeping only the shell's own tools: the caller's cmake and ninja are not there.
    notools = Path(tmp) / 'notools'
    notools.mkdir()
    for tool in ('bash', 'sh', 'git', 'mktemp', 'mkdir', 'awk', 'install', 'ls', 'head', 'cmp', 'readlink',
                 'mv', 'ln', 'rm', 'cat', 'chmod', 'date', 'tar', 'basename', 'dirname', 'sed', 'id'):
        found = shutil.which(tool)
        if found:
            (notools / tool).symlink_to(found)
    userprefix = Path(tmp) / 'userprefix'
    r = subprocess.run([here / 'install.sh', userprefix], text=True, capture_output=True,
                       env=dict(ienv, PATH=str(notools)))
    assert r.returncode == 1 and 'no cmake for user' in r.stderr and not list((userprefix / 'releases').glob('*')), (r.returncode, r.stderr[-500:])
    print('PASS: install.sh without a cmake for the user fails naming it, nothing installed', flush=True)
    # The fork is built only from a clean submodule checkout at the recorded commit (a clone of this checkout).
    co = Path(tmp) / 'checkout'
    subprocess.run(['git', 'clone', '-q', '--shared', here, co], check=True)
    subprocess.run(['git', '-C', co, 'checkout', '-q', '--detach', subprocess.run(['git', '-C', here, 'rev-parse', 'HEAD'],
                    capture_output=True, text=True, check=True).stdout.strip()], check=True)
    (co / 'third_party' / 'fuse-overlayfs').rmdir()
    subprocess.run(['git', 'clone', '-q', '--shared', here / 'third_party' / 'fuse-overlayfs', co / 'third_party' / 'fuse-overlayfs'], check=True)
    fork_head = subprocess.run(['git', '-C', here, 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'], capture_output=True, text=True, check=True).stdout.split()[2]
    subprocess.run(['git', '-C', co / 'third_party' / 'fuse-overlayfs', 'checkout', '-q', '--detach', fork_head + '~1'], check=True)
    r = subprocess.run([co / 'install.sh', Path(tmp) / 'p1'], text=True, capture_output=True, env=ienv)
    assert r.returncode == 1 and 'is not at the recorded commit' in r.stderr, (r.returncode, r.stderr[-500:])
    subprocess.run(['git', '-C', co / 'third_party' / 'fuse-overlayfs', 'checkout', '-q', '--detach', fork_head], check=True)
    with open(co / 'third_party' / 'fuse-overlayfs' / 'src' / 'main.cpp', 'a') as fh:
        fh.write('// local change\n')
    r = subprocess.run([co / 'install.sh', Path(tmp) / 'p2'], text=True, capture_output=True, env=ienv)
    assert r.returncode == 1 and 'has local changes' in r.stderr, (r.returncode, r.stderr[-500:])
    print('PASS: install.sh refuses a fork checkout off the recorded commit and one with local changes', flush=True)

    prefix = Path(tmp) / 'overlayfs-pipeline-selftest-prefix'
    subprocess.run(['sudo', '-n', 'install', '-d', '-m', '0755', '-o', 'root', '-g', 'root', prefix], check=True)
    try:
        # The calling user's cmake and ninja, as install.sh documents (PATH): the harness runs with a bare PATH
        # (ienv), so the system's tools are named here.
        r = subprocess.run([here / 'install.sh', prefix], text=True, capture_output=True, env=ienv)
        missing = [tool for tool in ('cmake', 'ninja') if not shutil.which(tool, path=ienv['PATH'])]
        if r.returncode != 0 and missing:
            # The release needs the submodules' build tools; a host without them cannot build it, and the
            # scenario says what was not shown instead of failing on the environment. With the tools there,
            # a failed build is a failure: a SKIP here once hid that the fork did not compile at all.
            print(f'SKIP: install_ships_fork_fuse: no {" and ".join(missing)} on {ienv["PATH"]}, no release was built', flush=True)
            return
        assert r.returncode == 0, (r.returncode, [l for l in r.stderr.splitlines() if l.startswith('install:')][-1:], r.stdout[-1500:])
        # The last line: install.sh's build prints to stdout too (cmake, ninja).
        release = Path(r.stdout.splitlines()[-1].strip()).parent
        fuse = release / 'bin' / 'fuse-overlayfs'
        st = fuse.stat()
        # Root's, and never writable by another user. (Asked for 0555; install.sh's own
        # `chmod -R go+rX,go-w` turns it into group/other r-x, and 0755 was measured here; the release
        # stays root-owned, and --activate's SHA256SUMS check, not the mode, refuses a later change.)
        assert st.st_uid == 0 and stat.S_IMODE(st.st_mode) & 0o022 == 0, (st.st_uid, oct(st.st_mode))
        subprocess.run(['sha256sum', '--quiet', '--strict', '-c', 'SHA256SUMS'], cwd=release / 'bin', check=True)
        recorded = subprocess.run(['git', '-C', here, 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'], capture_output=True,
                                  text=True, check=True).stdout.split()[2]
        assert not list((Path(tmp) / 'scratch').glob('install-build.*')), list((Path(tmp) / 'scratch').iterdir())
        print(f'PASS: install.sh into a root-owned prefix, the fork built by CMake as the caller: bin/fuse-overlayfs (root, 0555) for the submodule commit {recorded[:12]}, listed in bin/SHA256SUMS; its private build directory is gone', flush=True)

        work = Path(tmp) / 'mount'
        for d in ('low', 'up', 'work', 'm'):
            (work / d).mkdir(parents=True)
        (work / 'low' / 'f').write_text('lower\n')
        lock = work / 'mount.lock'
        r = subprocess.run([fuse, '-o', f'lowerdir={work}/low,upperdir={work}/up,workdir={work}/work,lockfile={lock}', work / 'm'],
                           capture_output=True, text=True)
        assert r.returncode == 0, (r.returncode, r.stderr[-500:])
        try:
            assert (work / 'm' / 'f').read_text() == 'lower\n' and Path(f'{lock}.alive').exists(), sorted(os.listdir(work))
        finally:
            subprocess.run(['fusermount3', '-u', work / 'm'], check=True)
        print('PASS: the release\'s bin/fuse-overlayfs mounts with lockfile= (PATH.alive held) and serves the lower', flush=True)
        assert (release / 'bin' / 'FORK_COMMIT').read_text().strip() == recorded and \
            'FORK_COMMIT' in (release / 'bin' / 'SHA256SUMS').read_text()
        stable = prefix / f'fuse-overlayfs-{recorded[:12]}'
        assert stable.stat().st_uid == 0 and stat.S_IMODE(stable.stat().st_mode) == 0o555 and stable.read_bytes() == fuse.read_bytes()

        # PREFIX/fuse-overlayfs-<fork12> changed after install: --activate refuses the release.
        subprocess.run(['sudo', '-n', 'sh', '-c', 'echo tampered >> "$1"', 'tamper', stable], check=True)
        r = subprocess.run([here / 'install.sh', '--activate', prefix], text=True, capture_output=True, env=ienv)
        assert r.returncode == 1 and 'differs from' in r.stderr and not (prefix / 'current').exists(), (r.returncode, r.stderr[-500:])
        subprocess.run(['sudo', '-n', 'install', '-m', '0555', fuse, stable], check=True)
        print('PASS: install.sh --activate refuses a release whose PREFIX/fuse-overlayfs-<fork12> differs from its bin/', flush=True)
        # Activating an installed release builds nothing: a checkout whose fork submodule has local changes may do it.
        r = subprocess.run([co / 'install.sh', '--activate', prefix], text=True, capture_output=True, env=ienv)
        assert r.returncode == 0 and 'already exists' in r.stderr and os.readlink(prefix / 'current') == f'releases/{release.name}', \
            (r.returncode, r.stderr[-500:])
        subprocess.run(['sudo', '-n', 'rm', prefix / 'current'], check=True)
        print('PASS: --activate of an installed release does not check the fork checkout', flush=True)

        # Tampered: --activate refuses it and current is not made.
        subprocess.run(['sudo', '-n', 'sh', '-c', 'echo tampered >> "$1"', 'tamper', fuse], check=True)
        r = subprocess.run([here / 'install.sh', '--activate', prefix], text=True, capture_output=True, env=ienv)
        assert r.returncode == 1 and 'bin does not match its SHA256SUMS' in r.stderr and 'fuse-overlayfs: FAILED' in r.stderr \
            and not (prefix / 'current').exists(), (r.returncode, r.stderr[-800:])
        print('PASS: install.sh --activate refuses a release whose bin/fuse-overlayfs was changed after install', flush=True)
    finally:
        subprocess.run(['sudo', '-n', 'rm', '-rf', '--one-file-system', prefix], check=True)


def fake_releases(tmp, *ids):
    """PREFIX/releases/<id> for each id: the binary under test and its scripts with a SHA256SUMS, as install.sh lays them out."""
    prefix = Path(tmp) / 'prefix'
    src = release_dir(Path(tmp) / 'src')
    for rid in ids:
        rel = prefix / 'releases' / rid
        shutil.copytree(src.parent, rel)
        # As install.sh: SHA256SUMS over the release's files, bin/SHA256SUMS over the fork binary.
        for d in (rel, rel / 'bin'):
            names = sorted(f.name for f in d.iterdir() if f.is_file())
            sums = subprocess.run(['sha256sum', '--', *names], cwd=d, text=True, capture_output=True, check=True).stdout
            (d / 'SHA256SUMS').write_text(sums)
    return prefix


@scenario
def review_o7_rollback(tmp):
    """O7: install.sh --rollback re-points current to the previous (or named) release without a source tree, after the target accepted the state on disk; an unknown release and state of a newer format are refused, current unchanged."""
    install = Path(__file__).resolve().parent / 'install.sh'
    A, B = 'aaaaaaaaaaaa', 'bbbbbbbbbbbb'
    Path(tmp, 'src').mkdir()
    prefix = fake_releases(tmp, A, B)
    (prefix / 'current').symlink_to(f'releases/{A}')
    p = Pipeline(Path(tmp) / 'p')

    def rollback(*args):
        return subprocess.run([install, '--rollback', *args, '--config', p.config, '--unit', 'none', prefix], text=True, capture_output=True)

    # A runs and writes state: the daemon records its state format, a build commits a snapshot.
    d = Daemon(p, prefix / 'current' / 'workspaced')
    good(p.build('echo one > f', '-commit', 'one'))
    head = p.head()
    d.stop()
    assert (p.state / 'format_version').read_text().strip() == '1', list(p.state.iterdir())

    r = rollback(B)
    assert r.returncode == 0, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}' and os.readlink(prefix / 'previous') == f'releases/{A}', r.stderr
    assert f'{A} -> {B}' in r.stderr and 'restart' in r.stderr and 'in flight' in r.stderr, r.stderr
    d = Daemon(p, prefix / 'current' / 'workspaced')
    r2 = d.client('ps')
    assert r2.returncode == 0, (r2.returncode, r2.stderr)
    assert p.head() == head, (p.head(), head)
    d.stop()
    print('PASS: O7 --rollback B: current A -> B, previous -> A, says restart and cut requests; B serves and reads the state A wrote', flush=True)

    # Unknown releases: refused, nothing moves.
    for bad in ('0123456789ab', '../releases', 'cccccccccccc'):
        r = rollback(bad)
        assert r.returncode != 0 and 'unknown release' in r.stderr, (bad, r.returncode, r.stderr)
        assert os.readlink(prefix / 'current') == f'releases/{B}' and os.readlink(prefix / 'previous') == f'releases/{A}', bad
    print('PASS: O7 --rollback to an unknown release is refused; current and previous unchanged', flush=True)

    # State of a newer format (written by a release newer than A): the rollback is refused.
    (p.state / 'format_version').write_text('2\n')
    r = rollback()
    assert r.returncode != 0 and 'format 2' in r.stderr and 'does not accept the state' in r.stderr, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}', 'an incompatible rollback moved current'
    print('PASS: O7 --rollback onto state of a newer format is refused naming both versions; current unchanged', flush=True)

    (p.state / 'format_version').write_text('1\n')
    # A state directory that does not exist is no answer: refused, never read as format 0.
    cfg = json.loads(Path(p.config).read_text())
    absent = Path(tmp) / 'absent.json'
    absent.write_text(json.dumps(dict(cfg, state=str(Path(tmp) / 'no-state'))))
    r = subprocess.run([install, '--rollback', A, '--config', absent, '--unit', 'none', prefix], text=True, capture_output=True)
    assert r.returncode != 0 and 'no state found' in r.stderr, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}'
    print('PASS: O7 --rollback with no state directory is refused (no state found), not read as format 0', flush=True)

    # check-state only reads: it creates no audit log and no lock (as root those would lock the service out).
    fresh = Path(tmp) / 'freshlog'
    quiet = Path(tmp) / 'quiet.json'
    quiet.write_text(json.dumps(dict(cfg, log_file=str(fresh / 'audit.jsonl'))))
    r = subprocess.run([prefix / 'current' / 'workspaced', 'check-state', '-config', quiet], text=True, capture_output=True)
    assert r.returncode == 0 and not fresh.exists(), (r.returncode, r.stderr, fresh.exists() and list(fresh.iterdir()))
    print('PASS: O7 check-state creates nothing (no audit log, no lock)', flush=True)

    # A release from before check-state: refused in one sentence naming that.
    C = 'cccccccccccc'
    shutil.copytree(prefix / 'releases' / B, prefix / 'releases' / C)
    old = prefix / 'releases' / C / 'workspaced'
    old.chmod(0o755)
    old.write_text('#!/bin/sh\necho \'time=x level=ERROR msg="unknown command \\"check-state\\"" component=workspaced exit=2\' >&2\nexit 2\n')
    sums = subprocess.run(['sha256sum', '--', *sorted(f.name for f in old.parent.iterdir() if f.is_file() and f.name != 'SHA256SUMS')],
                          cwd=old.parent, text=True, capture_output=True, check=True).stdout
    (old.parent / 'SHA256SUMS').chmod(0o644)
    (old.parent / 'SHA256SUMS').write_text(sums)
    r = rollback(C)
    assert r.returncode != 0 and 'predates check-state' in r.stderr and 'does not accept' not in r.stderr, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}'
    print('PASS: O7 --rollback to a release from before check-state is refused naming that', flush=True)

    # A failed restart switches current and previous back.
    r = subprocess.run([install, '--rollback', A, '--config', p.config, '--unit', 'overlayfs-pipeline-selftest-nonexistent', prefix],
                       text=True, capture_output=True)
    assert r.returncode != 0 and 'switched back' in r.stderr and 'in flight' in r.stderr, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}' and os.readlink(prefix / 'previous') == f'releases/{A}', r.stderr
    print('PASS: O7 a failed restart switches current and previous back and says so', flush=True)

    # No argument: back to previous; previous then names the release rolled back from.
    r = rollback()
    assert r.returncode == 0 and f'{B} -> {A}' in r.stderr, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{A}' and os.readlink(prefix / 'previous') == f'releases/{B}'
    print('PASS: O7 --rollback without a release returns to previous and records the one left', flush=True)

    # --activate runs `workspaced handover PREFIX` after switching current and reports what it found:
    # with no daemon under this prefix (a7a1909's test assumed a live daemon of this release there, which
    # --activate then fails on: on a host without one it succeeds and says "nothing handed over", so a
    # mutant of the activation path passed through that step).
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    assert r.returncode == 0 and 'nothing handed over' in r.stderr, (r.returncode, r.stderr[-600:])
    print('PASS: O7 --activate with no daemon under the prefix hands nothing over and says so', flush=True)


@scenario
@via_identical
def review_s3_descriptor_fragments(tmp):
    """S3: descriptors sent in many fragments of one request are capped per request, not per message."""
    import socket
    f = project_fixture(tmp)
    pid = f.d.proc.pid
    before = len(os.listdir(f'/proc/{pid}/fd'))
    sock = socket.socket(socket.AF_UNIX)
    sock.connect(str(f.d.control))
    closed = False
    with open(os.devnull, 'r+b') as null:
        for _ in range(30):
            try:
                socket.send_fds(sock, [b' '], [null.fileno()] * 4)
            except (BrokenPipeError, ConnectionResetError):
                closed = True
                break
    sock.settimeout(3)
    try:
        data = sock.recv(4096)
        closed = closed or data == b'' or b'"exit":2' in data
    except socket.timeout:
        pass
    except ConnectionResetError:
        closed = True
    held = len(os.listdir(f'/proc/{pid}/fd')) - before
    sock.close()
    assert closed and held < 8, (f'daemon kept the connection open={not closed} holding {held} more descriptors after 30 fragments')
    print('PASS: S3 a request whose fragments carry more than 4 descriptors in total is rejected at once', flush=True)


@scenario
@via_identical
def review_s4_unread_reply(tmp):
    """S4: a client that never reads its reply does not keep a handler or its slot."""
    f = project_fixture(tmp, max_clients=1)
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['status'], [null.fileno()] * 3)
    try:
        time.sleep(0.5)
        wait_for(lambda: f.d.client('status').returncode == 0, 'the slot of a client that never read its reply stays taken', 10)
    finally:
        sock.close()
    print('PASS: S4 the reply to a client that never reads does not block the handler (one-line replies fit the socket buffer)', flush=True)


@scenario
@via_identical
def review_s5_supervisor_killed(tmp):
    """S5: when the request supervisor itself is killed, nothing of its request remains, forking descendants included."""
    import signal
    mark = f's5-{os.getpid()}-{Path(tmp).name}'
    stray = f'trap "" TERM; while :; do sleep 0.2; done # {mark}'
    forker = f'trap "" TERM; while :; do (sleep 30; true {mark}) & sleep 0.01; done # {mark}'
    try:
        sup = subprocess.Popen([binary, 'request-supervisor', '30', '0', 'sh', '-c',
                                f"setsid sh -c '{stray}' & setsid sh -c '{forker}' & sleep 600 # {mark}"])
        servers.append(sup)
        wait_for(lambda: len(processes_mentioning(mark)) >= 6, 'request processes did not start')
        sup.send_signal(signal.SIGKILL)
        sup.wait()
        deadline = time.monotonic() + 5
        while processes_mentioning(mark) and time.monotonic() < deadline:
            time.sleep(0.1)
        left = processes_mentioning(mark)
        assert not left, f'{len(left)} processes of the request survived SIGKILL of its supervisor'
    finally:
        for _ in range(50):
            pids = processes_mentioning(mark)
            if not pids:
                break
            for pid in pids:  # only this scenario's own marker
                try:
                    os.kill(pid, 9)
                except ProcessLookupError:
                    pass
            time.sleep(0.05)
    print('PASS: S5 SIGKILL of the supervisor ends its whole request, a forking descendant ignoring SIGTERM included', flush=True)


@scenario
@via_identical
def review_t3_unread_error_reply(tmp):
    """T3: an oversized invalid request from a client that never reads does not pin a handler."""
    f = project_fixture(tmp, max_clients=1, request_timeout=1)
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['<' * 60000], [null.fileno()] * 3)
    try:
        wait_for(lambda: f.d.client('status').returncode == 0, 'a client that never reads its error reply keeps the only slot', 8)
    finally:
        sock.close()
    print('PASS: T3 the error reply is bounded and written with a deadline; the slot is freed', flush=True)


@scenario
@via_identical
def harness_defaults_follow_checkout(tmp):
    """The harness's host paths (fork binary, upstream build, BS_DISK_TMP) default under the checkout, or under
    $OVERLAYFS_PIPELINE_SCRATCH: a checkout in another directory names no path of this host."""
    checkout = Path(tmp) / 'elsewhere' / 'checkout'
    (checkout / 'tests').mkdir(parents=True)
    shutil.copy(Path(__file__).resolve().parent / 'tests' / 'scratch_paths.py', checkout / 'tests')
    sub = '0123456789abcdef0123456789abcdef01234567'
    genv = dict(os.environ, GIT_CONFIG_GLOBAL='/dev/null', GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t',
                GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@t')
    for argv in (['init', '-q'], ['update-index', '--add', '--cacheinfo', f'160000,{sub},third_party/fuse-overlayfs'],
                 ['commit', '-qm', 'x']):
        subprocess.run(['git', '-C', checkout, *argv], check=True, env=genv)
    env = {k: v for k, v in os.environ.items() if k not in ('OVERLAYFS_PIPELINE_SCRATCH', 'BS_DISK_TMP')}

    def defaults(**extra):
        out = subprocess.run([sys.executable, checkout / 'tests' / 'scratch_paths.py'], capture_output=True, text=True,
                             env=dict(env, **extra), check=True).stdout
        return dict(line.split('=', 1) for line in out.splitlines())
    d = defaults()
    scratch = checkout / '.scratch'
    assert d == {'scratch_root': str(scratch), 'fork_binary': f'{scratch}/fuse-build/fuse-overlayfs-{sub[:12]}',
                 'upstream_fuse': f'{scratch}/worktree/fuse-upstream-9afb0e41dae1', 'xuid_fuse_log': f'{scratch}/worktree/xuid-fuse.log',
                 'selftest_work': f'{scratch}/service/selftest', 'disk_tmp': str(scratch)}, d
    other = Path(tmp) / 'scratch-root'
    d = defaults(OVERLAYFS_PIPELINE_SCRATCH=str(other))
    assert d['fork_binary'] == f'{other}/fuse-build/fuse-overlayfs-{sub[:12]}' and d['disk_tmp'] == str(other), d
    print('PASS: the harness defaults resolve under the checkout (CHECKOUT/.scratch) or $OVERLAYFS_PIPELINE_SCRATCH', flush=True)


@scenario
@via_identical
def plugin_readiness_exchange(tmp):
    """A start attempt counts the plugin server as serving only once it answers a Stat that needs its store open, within
    request_timeout_seconds. A server that accepts and never answers (test hook PLUGIN_SILENT): the daemon stays up,
    keeps the control socket and answers 75 naming the missing answer within the bound; a healthy server passes."""
    f = project_fixture(tmp, request_timeout=2, reap_interval=1)
    good(f.d.client('status'))
    f.d.stop()
    started = time.monotonic()
    restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_PLUGIN_SILENT': '1'}, refusing=True)
    wait_for(lambda: 'did not answer a Stat within request_timeout_seconds=2' in f.d.client('status').stderr,
             'the daemon did not name a plugin server that never answers', 10)
    elapsed = time.monotonic() - started
    r = f.d.client('status')
    assert r.returncode == 75 and 'did not answer a Stat' in r.stderr, (r.returncode, r.stderr[-400:])
    assert f.d.proc.poll() is None and f.d.control.exists()
    assert elapsed < 2 + 3, elapsed  # the bound plus one retry period and slack
    print(f'PASS: a plugin server that accepts and never answers: status 75 naming it after {elapsed:.1f}s (request_timeout_seconds=2); the daemon stays up', flush=True)
    f.d.stop()
    restart_daemon(f)
    r = f.d.client('status')
    assert r.returncode == 0, (r.returncode, r.stderr[-400:])
    print('PASS: a healthy plugin server answers the readiness Stat: status serves', flush=True)


@scenario
@via_identical
def plugin_slow_store_open(tmp):
    """A store that opens slower than request_timeout_seconds (test hook STORE_OPEN_DELAY_SECONDS): the attempt's
    readiness wait times out, its plugin server is stopped and waited for before the attempt counts as failed, so
    nothing serves behind the 75 refusals and no second server starts beside it (each attempt's server opens the store
    alone); once the store opens in time, a later attempt serves, exactly once."""
    f = project_fixture(tmp, request_timeout=2, reap_interval=2)
    good(f.d.client('status'))
    f.d.stop()
    hooks = f.p.config.parent / 'test-hooks'
    hooks.mkdir(exist_ok=True)
    (hooks / 'STORE_OPEN_DELAY_SECONDS').write_text('4\n')
    start = f.p.root.joinpath('daemon.err').read_text().count('\n') if (f.p.root / 'daemon.err').exists() else 0
    restart_daemon(f, refusing=True)
    wait_for(lambda: 'did not answer a Stat within request_timeout_seconds=2' in f.d.client('status').stderr,
             'a slow store open was not refused with its cause', 15)
    wait_for(lambda: f.d.err.read_text().count('plugin server stopped before it opened the metadata store') >= 1,
             'the timed-out server was not stopped', 10)
    log = '\n'.join(f.d.err.read_text().splitlines()[start:])
    assert 'msg=serving' not in log, 'a server served behind the refusals'
    print('PASS: a store slower than request_timeout_seconds: 75 naming it, the attempt\'s server stopped before it served', flush=True)
    (hooks / 'STORE_OPEN_DELAY_SECONDS').unlink()
    wait_for(lambda: f.d.client('status').returncode == 0, 'a later attempt did not serve', 40)
    log = '\n'.join(f.d.err.read_text().splitlines()[start:])
    delayed, stopped = log.count('test hook: store open delayed'), log.count('plugin server stopped before it opened the metadata store')
    assert log.count('msg=serving') == 1 and delayed >= 1 and stopped == delayed, (log.count('msg=serving'), delayed, stopped)
    good(f.d.client('status'))
    print(f'PASS: {delayed} delayed attempt(s), each server stopped ({stopped}); the next attempt served once', flush=True)


@scenario
@via_identical
def review_t4_truncated_descriptors(tmp):
    """T4: a request whose descriptors exceed the control buffer in one message is refused, not truncated and accepted."""
    f = project_fixture(tmp)
    file, path = f.yml('p')
    with open(os.devnull, 'r+b') as null, open(file, 'rb') as project_file:
        # up takes at most 6 descriptors; the kernel would drop the seventh and leave an acceptable request.
        sock = f.d.raw_fds(['up', '-file-fd', '3'], [null.fileno()] * 3 + [project_file.fileno()] + [null.fileno()] * 3)
        reply = json.loads(sock.makefile().readline())
        sock.close()
    assert reply['exit'] == 2, ('an up request carrying 7 descriptors in one message was accepted', reply)
    print('PASS: T4 seven descriptors in one message are refused', flush=True)


@scenario
@via_identical
def review_u1_truncated_fds_closed(tmp):
    """U1: descriptors of a refused truncated request are closed, not kept by the daemon."""
    import socket
    f = project_fixture(tmp)
    fd_dir = Path(f'/proc/{f.d.proc.pid}/fd')

    def devnulls():
        count = 0
        for entry in fd_dir.iterdir():
            try:
                count += os.readlink(entry) == '/dev/null'
            except OSError:
                pass
        return count
    good(f.d.client('status'))
    before = devnulls()
    with open(os.devnull, 'r+b') as null:
        for _ in range(2):
            with socket.socket(socket.AF_UNIX) as peer:
                peer.settimeout(5)
                peer.connect(str(f.d.control))
                socket.send_fds(peer, [b'{"argv":["status"]}\n'], [null.fileno()] * 7)
                assert json.loads(peer.makefile().readline())['exit'] == 2
                assert peer.recv(1) == b''
    time.sleep(0.2)
    kept = devnulls() - before
    assert kept <= 0, f'the daemon kept {kept} descriptors of two refused 7-descriptor requests'
    print('PASS: U1 the descriptors of refused truncated requests are closed', flush=True)


def pause_env(tmp, name):
    return {'BUILD_SNAPSHOTTER_TEST_PAUSE': f'{name}:{tmp}'}


def reached(tmp, name):
    return (Path(tmp) / f'{name}.reached').exists()


def release(tmp, name):
    (Path(tmp) / f'{name}.release').touch()


@scenario
def review_w1c_seed_kept_until_active(tmp):
    """W1c: a sweep between a new epoch's seed and its activation does not remove the seeded snapshot."""
    release(tmp, 'up-seeded')  # the fixture's own up passes
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'up-seeded'))
    file = f.tmp / 'changed.yml'
    file.write_text(project_yml('p', f.tmp / 'new-path'))
    (f.tmp / 'up-seeded.release').unlink()
    (f.tmp / 'up-seeded.reached').unlink(missing_ok=True)
    proc = f.d.client('up', '-f', str(file), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(lambda: reached(tmp, 'up-seeded') or proc.poll() is not None, 'up did not pause between seed and activation', 30)
        good(f.p.cli('sweep', '-apply'))
    finally:
        release(tmp, 'up-seeded')
    out, err = proc.communicate(timeout=60)
    assert proc.returncode == 0, err[-600:]
    generation = good(f.p.cli('generation', '-project', 'p')).strip()
    assert generation == f.snap(f.main()) and generation in f.p.names(), (generation, f.p.names())
    print('PASS: W1c the new epoch\'s seed stays pinned until its epoch is recorded; a sweep in between keeps it', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_w3_symlinked_path(tmp):
    """W3: a build path that is, or runs through, a symlink is refused; nothing is created or chmodded through it."""
    f = project_fixture(tmp, maintenance_every=1000)
    mode = f.projects.stat().st_mode & 0o777
    link = f.tmp / 'linked'
    link.symlink_to(f.projects)
    for path in (link, link / 'sub'):
        file = f.tmp / 'q.yml'
        src = f.source(f'q{len(str(path))}')
        file.write_text(project_yml(f'q{len(str(path))}', path))
        r = f.d.client('up', '-f', str(file), '--source', str(src))
        assert r.returncode != 0 and 'symlink' in r.stderr, (path, r.returncode, r.stderr[-400:])
        assert f.projects.stat().st_mode & 0o777 == mode and not (f.projects / 'sub').exists(), oct(f.projects.stat().st_mode)
    pre = f.tmp / 'pre-existing'
    pre.mkdir(mode=0o755)
    pre.chmod(0o755)
    src = f.source('pre')
    file = f.tmp / 'pre.yml'
    file.write_text(project_yml('pre', pre))
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    assert pre.stat().st_mode & 0o777 == 0o700, oct(pre.stat().st_mode)
    print('PASS: W3 a symlink anywhere in the build path is refused; the target is untouched; an existing build path becomes 0700', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_w4_reserved_names(tmp):
    """W4: project names that collide with snapshot prefixes (flat-, build-, ckpt-, arch-, rest-) are refused before anything runs."""
    f = project_fixture(tmp, maintenance_every=1000)
    for name in ('flat-p', 'build-' + '0' * 32, 'ckpt-x', 'arch-x', 'rest-x'):
        file = f.tmp / 'r.yml'
        file.write_text(project_yml(name, f.tmp / f'warm-{name}'))
        r = f.d.client('up', '-f', str(file), '--source', str(f.tmp / 'src-p'))
        assert r.returncode == 2 and 'reserved' in r.stderr, (name, r.returncode, r.stderr[-300:])
        assert not (f.projects / f'{name}.git').exists(), name
    print('PASS: W4 names with a snapshot prefix are refused before any repository is created', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_y1_up_behind_maintenance(tmp):
    """Y1: up waits behind a long maintenance hold after its seed instead of failing; a no-op up needs no maintenance lock."""
    import fcntl
    release(tmp, 'up-seeded')  # the fixture's own up passes
    f = project_fixture(tmp, maintenance_every=1000, lock_timeout=2, publication_wait=60, daemon_env=pause_env(tmp, 'up-seeded'))
    (Path(tmp) / 'up-seeded.release').unlink()
    (Path(tmp) / 'up-seeded.reached').unlink(missing_ok=True)
    file, path = f.yml('p')
    with (f.p.state / 'locks' / 'maintenance.lock').open('a') as maint:
        fcntl.flock(maint, fcntl.LOCK_EX)  # a long sweep
        started = time.monotonic()
        try:
            r = f.d.client('up', '-f', str(file), timeout=15)
        except subprocess.TimeoutExpired:
            raise AssertionError('a no-op up did not finish within 15 s')
        assert r.returncode == 0 and 'up to date' in r.stdout and time.monotonic() - started < 2, \
            ('a no-op up waited for the maintenance lock', r.returncode, r.stderr[-300:])
        fcntl.flock(maint, fcntl.LOCK_UN)
    changed = f.tmp / 'changed.yml'
    changed.write_text(project_yml('p', f.tmp / 'new-path'))
    up = f.d.client('up', '-f', str(changed), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(lambda: reached(tmp, 'up-seeded') or up.poll() is not None, 'up did not seed', 30)
        with (f.p.state / 'locks' / 'maintenance.lock').open('a') as maint:
            fcntl.flock(maint, fcntl.LOCK_EX)  # a long sweep starts after the seed
            release(tmp, 'up-seeded')
            time.sleep(5)  # longer than lock_timeout_seconds
            assert up.poll() is None, ('up gave up behind the maintenance lock after seeding', up.returncode, up.stderr.read()[-400:])
            fcntl.flock(maint, fcntl.LOCK_UN)
    finally:
        release(tmp, 'up-seeded')
    out, err = up.communicate(timeout=60)
    assert up.returncode == 0 and f.epoch() == 2 and 'seeded true' in out, (up.returncode, out, err[-400:])
    assert good(f.p.cli('generation', '-project', 'p')).strip() == f.snap(f.main())
    print('PASS: Y1 a no-op up takes no maintenance lock; an up that seeded waits behind a long hold and activates its seed', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_z2_sweep_hung_git(tmp):
    """Z2: a git subprocess that hangs while a sweep derives project generations ends with the sweep's bound."""
    f = project_fixture(tmp, maintenance_every=1000, sweep_timeout=2)
    fake = f.tmp / 'fakebin'
    fake.mkdir()
    (fake / 'git').write_text('#!/bin/sh\nfor a; do [ "$a" = rev-list ] && exec sleep 60; done\nexec /usr/bin/git "$@"\n')
    (fake / 'git').chmod(0o755)
    started = time.monotonic()
    sweep = subprocess.Popen([binary, 'sweep', '-config', f.p.config, '-apply'], env=dict(f.p.env, PATH=f'{fake}:{os.environ["PATH"]}'),
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    servers.append(sweep)
    try:
        code = sweep.wait(15)
    except subprocess.TimeoutExpired:
        sweep.kill()
        sweep.wait()
        raise AssertionError('a sweep with a hung git did not end within 15 s (bound 2 s)')
    took = time.monotonic() - started
    # sweep_timeout_seconds=2 is the bound; the assert is relative to it.
    assert code != 0 and took < 2 * 2 + 1, (code, took, sweep.stderr.read()[-300:])
    print(f'PASS: Z2 a hung git ends with the sweep bound ({took:.1f}s, exit {code})', flush=True)
    f.d.stop()


def submodule_source(f, name):
    """A project repository with submodule lib (and lib's own submodule deep) whose recorded URLs are unreachable ssh:
    only the client's .git/modules has their objects, as for a developer whose clone came from gitea."""
    genv = dict(f.genv, GIT_ALLOW_PROTOCOL='file:ssh')
    def git(where, *args):
        r = subprocess.run(['git', '-c', 'protocol.file.allow=always', '-C', where, *args], env=genv, text=True, capture_output=True)
        assert r.returncode == 0, (args, r.stderr)
        return r.stdout.strip()
    deep = f.tmp / f'{name}-deep-origin'
    subprocess.run(['git', 'init', '-q', '-b', 'main', deep], env=genv, check=True)
    (deep / 'deep.txt').write_text('deep1\n')
    git(deep, 'add', '-A')
    git(deep, 'commit', '-qm', 'deep')
    lib = f.tmp / f'{name}-lib-origin'
    subprocess.run(['git', 'init', '-q', '-b', 'main', lib], env=genv, check=True)
    (lib / 'lib.txt').write_text('lib1\n')
    git(lib, 'add', '-A')
    git(lib, 'commit', '-qm', 'lib')
    git(lib, 'submodule', 'add', '-q', f'file://{deep}', 'deep')
    git(lib, 'config', '-f', '.gitmodules', 'submodule.deep.url', 'ssh://git@unreachable.invalid/deep.git')
    git(lib, 'commit', '-qam', 'deep submodule')
    src = f.source(name)
    git(src, 'submodule', 'add', '-q', f'file://{lib}', 'lib')
    git(src, '-c', f'url.file://{deep}.insteadOf=ssh://git@unreachable.invalid/deep.git', 'submodule', 'update', '-q', '--init', '--recursive')
    git(src, 'config', '-f', '.gitmodules', 'submodule.lib.url', 'ssh://git@unreachable.invalid/lib.git')
    git(src, 'commit', '-qam', 'lib submodule')
    # The origins go away: the client's .git/modules is the only copy, as on a developer's machine.
    shutil.rmtree(lib)
    shutil.rmtree(deep)
    return src, git


@scenario
@via_identical
def review_p4_daemon_signals(tmp):
    """P4: a daemon detached from any terminal survives SIGHUP and says why it stops on SIGTERM; every exit is logged."""
    import signal
    p = Pipeline(tmp, maintenance_every=1000)
    (p.root / 'run-control').mkdir(exist_ok=True)
    out = p.root / 'daemon.out'
    with open(out, 'w') as o, open(os.devnull) as null:
        d = subprocess.Popen(delegated_scope([binary, 'daemon', '-config', p.config]), stdin=null, stdout=o, stderr=o, start_new_session=True)
    servers.append(d)
    wait_for(lambda: LISTENING in out.read_text(), 'daemon did not listen', 10)
    d.send_signal(signal.SIGHUP)
    time.sleep(1)
    assert d.poll() is None, ('SIGHUP stopped the daemon', d.returncode, out.read_text()[-300:])
    assert 'SIGHUP' in p.log.read_text(), 'SIGHUP was not logged'
    d.send_signal(signal.SIGTERM)
    d.wait(30)
    log = p.log.read_text()
    assert d.returncode == 0 and 'daemon stopping' in log and 'terminated' in log and 'daemon stopped' in log, (d.returncode, log[-600:], out.read_text()[-1500:], sorted(os.listdir(p.log.parent)))
    print('PASS: P4 a detached daemon ignores SIGHUP (logged) and logs why and when it stops', flush=True)


@scenario
@via_identical
def review_s4_slow_modules_stream(tmp):
    """S4 (round 14): a client that stalls its submodule stream holds no project lock; it is cut off after the idle deadline."""
    f = project_fixture(tmp, maintenance_every=1000, request_timeout=6)
    file = f.tmp / 'p-current.yml'
    file.write_text(project_yml('p', f.warm))
    r, w = os.pipe()
    with open(file, 'rb') as project_file, open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['up', '-file-fd', '3', '-objects-fd', '4', '-modules-fd', '5', '-tip', f.main()],
                           [null.fileno()] * 3 + [project_file.fileno(), null.fileno(), r])
    os.close(r)
    os.write(w, b'x' * 100)  # then silence
    try:
        time.sleep(1)
        started = time.monotonic()
        down = f.d.client('down', 'p', timeout=30)
        took = time.monotonic() - started
        # request_timeout=6 is the idle deadline; down must be far quicker.
        assert down.returncode == 0 and took < 6 / 2, ('a stalled submodule stream held the project lock', down.returncode, took)
        reply = json.loads(sock.makefile().readline())
        assert reply['exit'] != 0, reply
    finally:
        os.close(w)
        sock.close()
    print('PASS: S4 a stalled submodule stream holds no lock and is cut off', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_x20_client_flags(tmp):
    """Round 20: the daemon leaves the client's descriptors as it found them: O_NONBLOCK of the project file, objects and modules
    pipes of an up request is the same before and after."""
    import fcntl
    f = project_fixture(tmp, maintenance_every=1000)
    file, path = f.yml('p')
    data = file.read_bytes()
    pipes = [os.pipe() for _ in range(3)]
    before = [fcntl.fcntl(r, fcntl.F_GETFL) for r, _ in pipes]
    os.write(pipes[0][1], data)
    for _, w in pipes:
        os.close(w)
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['up', '-file-fd', '3', '-objects-fd', '4', '-modules-fd', '5', '-tip', f.main()],
                           [null.fileno()] * 3 + [r for r, _ in pipes])
        reply = json.loads(sock.makefile().readline())
        sock.close()
    after = [fcntl.fcntl(r, fcntl.F_GETFL) for r, _ in pipes]
    for r, _ in pipes:
        os.close(r)
    assert reply['exit'] == 0, reply
    assert before == after, ('the daemon changed the flags of the client\'s descriptors', [oct(b) for b in before], [oct(a) for a in after])
    print('PASS: round 20 the client\'s descriptors keep their flags', flush=True)
    f.d.stop()


# The fork's fuse-overlayfs the harness mounts with ($WT_TEST_FUSE, default the build for the submodule commit).
WT_FUSE = os.environ.get('WT_TEST_FUSE', scratch_paths.fork_binary())


# ------------------------------------------------- release review round 1
@scenario
@via_identical
def release1_worktree_claims(tmp):
    """M1: a claim file that still holds an entry the retired worktree mode wrote ("worktree:<pattern>:<root>") is
    refused at load, naming the file and the entry, so an operator rewrites it at activation: neither a new project's
    up nor an existing project's up acts on the entry, and an up once the entry is removed proceeds. A project file
    with a worktree: section is refused as an unknown key."""
    f = project_fixture(tmp)
    agents = f.tmp / 'pp' / 'agents'
    agents.mkdir(parents=True)
    projects = Path(json.loads(Path(f.p.config).read_text())['projects'])
    claim = projects / 'a.claim'
    entry = f'worktree:w-{{name}}-src:{agents}'
    claim.write_text(json.dumps([str(agents / 'other'), entry]))
    file, _ = f.yml('p')
    for path in (agents / 'other', agents.parent / 'p2'):
        file.write_text(project_yml('p', path))
        r = f.d.client('up', '-f', str(file))
        assert r.returncode == 2 and 'holds' in r.stderr and 'retired worktree mode' in r.stderr \
            and 'a.claim' in r.stderr and entry in r.stderr, (path, r.returncode, r.stderr[-600:])
    print('PASS: an up refuses a claim file holding a retired worktree-mode entry, naming the file and the entry, for a new path and for a path the file already names', flush=True)
    # Once the entry is removed the same up passes the refusal: the plain
    # path it names is the claim itself, so up now refuses it as an overlap,
    # which is the claim check working without the retired entry.
    claim.write_text(json.dumps([str(agents / 'other')]))
    file.write_text(project_yml('p', agents / 'other'))
    r = f.d.client('up', '-f', str(file))
    assert r.returncode == 2 and 'overlaps the claim of project a' in r.stderr and 'retired worktree mode' not in r.stderr, \
        (r.returncode, r.stderr[-600:])
    print('PASS: once the entry is removed the same up passes the retired-entry refusal and is refused as an overlapping claim', flush=True)
    claim.unlink()
    good(f.d.client('up', '-f', str(file)))
    print('PASS: with the claim file gone the same up proceeds', flush=True)
    wyml = f.tmp / 'w.yml'
    wyml.write_text(f'version: 1\nproject: w\npath: {agents.parent / "w"}\nworktree:\n  root: {agents}\n  name: w-{{name}}-src\n')
    r = f.d.client('up', '-f', str(wyml), '--source', str(f.source('w')))
    assert r.returncode == 2 and 'field worktree not found' in r.stderr, (r.returncode, r.stderr[-300:])
    print('PASS: a project file with a worktree: section is refused as an unknown key', flush=True)
    f.d.stop()


# ------------------------------------------------- exec -commit (unpublished candidates)


# ------------------------------------------------- rejected candidates keep their verify output


# ------------------------------------------------- one request id; explain and logs of one request (I2)


# ------------------------------------------------- infrastructure failures during verify are not verdicts


# ------------------------------------------------- space round


# Project names, and build systems, artefacts or tools of particular projects:
# the engine and its documents name none of them (I4).
DENY = ('openhrs', 'hampson', 'ns-nvrtc', 'nvrtc', 'nmcensus', 'cmake', 'ninja', r'\.obj\b', 'ccache')
# The build systems a DEPENDENCY is built with are install glue, not the engine's: the deny list guards against the
# engine choosing a project's build system (the self-test fixture builds with sh), and install.sh builds the
# bubblewrap fork -- a submodule of this tree -- with cmake and ninja since f18ff24, necessarily by name. A line of a
# shell script that names cmake or ninja as an invocation or binary (at the start, after "$", "=", "/") is exempt
# when the file builds that dependency: install.sh, or a script that names third_party/. A Go source, a document or
# an installation that names the engine's own build with one is not.
DEP_BUILD = re.compile(r'third_party/|\$bwrapbuild|\$forkbuild')
DEP_BUILDERS = {'install.sh'}


def tracked_documents(here):
    """Every tracked Markdown document outside the fuse fork (the fork has its own upstream docs) and outside
    examples/ (an example project names its own build tools; the engine does not)."""
    out = subprocess.run(['git', '-C', here, 'ls-files', '-z', '--', '*.md'], text=True, capture_output=True, check=True).stdout
    return sorted(here / n for n in out.split('\0') if n and not n.startswith(('third_party/', 'examples/')) and (here / n).is_file())


def deny_exempt(path, line):
    if not (path.name in DEP_BUILDERS or path.suffix == '.sh' and DEP_BUILD.search(path.read_text())):
        return False
    if line.lstrip().startswith('#'):
        return True  # a comment of that same build (install.sh's header says what bin/ is built with)
    # As a tool of its own (cmake=, command -v cmake, "$cmake", -G Ninja, "$ninja" -C ...), not as the name of the
    # generator (CMAKE_BUILD_TYPE) or inside a longer word.
    return re.search(r'(^|[\s"$/])(cmake|ninja)(=|\s|"|$)', line.strip(), re.IGNORECASE) is not None


def deny_hits(paths):
    return [f'{p.name}:{i}: {line.strip()[:100]}' for p in paths
            for i, line in enumerate(p.read_text().splitlines(), 1)
            if any(re.search(d, line.lower()) for d in DENY) and not deny_exempt(p, line)]


@scenario
@via_identical
def engine_has_no_project_identifiers(tmp):
    """The engine is universal: no engine source (Go, the folder_*.py helpers, install.sh, deploy/*.sh, deploy/*.service) and no tracked document names a project, a build system (cmake, ninja, ccache), a platform artefact (.obj) or a project's tool. A guard for a deny-list; it does not replace the review."""
    here = Path(__file__).resolve().parent
    sources = sorted(list(here.rglob('*.go')) + [here / 'install.sh'] +
                     list((here / 'deploy').glob('*.sh')) + list((here / 'deploy').glob('*.service')) +
                     tracked_documents(here))
    found = deny_hits(sources)
    assert not found, found
    print(f'PASS: no project identifier ({", ".join(DENY)}) in {len(sources)} engine sources and documents', flush=True)
    # Negative control: a Go file outside internal/engine/ naming a build system is caught.
    probe = Path(tmp) / 'probe.go'
    probe.write_text('package main // cmake ccache\n')
    hit = deny_hits([probe])
    assert hit and 'probe.go' in hit[0], hit
    print(f'PASS: a deny-listed identifier in a Go file is caught regardless of directory ({hit[0][:60]}...)', flush=True)


# The repository's root: what belongs there and what a reader finds first.
# Go sources live under internal/engine/ only (R3: the engine is a library;
# cmd/ holds the two main packages, each a few lines); a *.go file anywhere
# else (the root included) is a layout violation.
ROOT_ENTRIES = {'.gitignore', '.gitmodules', 'README.md', 'WORKSPACE-SPEC.md', 'cmd', 'examples', 'go.mod', 'go.sum', 'install.sh', 'integration_test.py',
                'cpp', 'deploy', 'internal', 'skills', 'tests', 'third_party'}
GO_PACKAGE_DIR = 'internal/engine'  # the only directory allowed to hold Go library sources
# The two programs are each one file that calls the engine: they hold no logic to drift.
GO_MAIN_SOURCES = ('cmd/workspaced/main.go', 'cmd/workspace/main.go')
# The C++ port is compared with the Go engine by recorders and probes written in Go. They are test material: only the
# two test directories may hold them, and no program of a release is built from them (install.sh builds GO_MAIN_SOURCES).
GO_TEST_DIRS = ('tests/', 'cpp/tests/')
README_SECTIONS = ('What it is', 'Architecture', 'Install', 'Quick start', 'Project file reference', 'Operations',
                   'Limits and threat model', 'Development', 'Repository layout')


def layout_problems(here):
    """Every violation of the repository layout rules in the checkout at `here` (empty: the layout holds)."""
    def git(*args):
        return [n for n in subprocess.run(['git', '-C', here, *args, '-z'], text=True, capture_output=True,
                                          check=True).stdout.split('\0') if n]
    tracked = git('ls-files')
    present = tracked + git('ls-files', '--others', '--exclude-standard')
    problems = []
    for top in sorted({n.split('/')[0] for n in present}):
        if top not in ROOT_ENTRIES:
            problems.append(f'unexpected root entry {top}')
    for n in present:
        if not n.endswith('.go') or n.startswith((GO_PACKAGE_DIR + '/', *GO_TEST_DIRS)) or n in GO_MAIN_SOURCES:
            continue
        problems.append(f'Go source outside {GO_PACKAGE_DIR}/ (or {", ".join(GO_MAIN_SOURCES)}): {n}')
    for n in tracked:
        if '__pycache__' in n.split('/') or n.split('/')[0] == 'review':
            problems.append(f'tracked {n}')
    readme = here / 'README.md'
    if not readme.is_file():
        problems.append('README.md is missing')
    else:
        headings = {l.lstrip('#').strip() for l in readme.read_text().splitlines() if l.startswith('## ')}
        problems += [f'README.md lacks the section "## {h}"' for h in README_SECTIONS if h not in headings]
    problems += [f'project identifier in {h}' for h in deny_hits(tracked_documents(here))]
    return problems


@scenario
@via_identical
def repo_layout(tmp):
    """The repository root holds only the expected entries, README.md has every required section, no __pycache__ or review/ is tracked, and no document names a project from DENY; each rule is shown to fail on a disposable clone."""
    here = Path(__file__).resolve().parent
    problems = layout_problems(here)
    assert not problems, problems
    print('PASS: repository layout: root entries, README sections, nothing stray tracked, documents generic', flush=True)
    # Negative controls on a disposable clone of HEAD plus the working tree's state of this file's rules.
    clone = Path(tmp) / 'clone'
    subprocess.run(['git', 'clone', '-q', '--no-checkout', here, clone], check=True)
    subprocess.run(['git', '-C', clone, 'checkout', '-q', 'HEAD'], check=True)
    for rel in ('README.md', '.gitignore'):  # the rules are checked against the working tree, not only HEAD
        (clone / rel).write_bytes((here / rel).read_bytes())
    git = lambda *a: subprocess.run(['git', '-C', clone, *a], check=True, capture_output=True)
    assert not layout_problems(clone), layout_problems(clone)
    # The harness's default scratch root (tests/scratch_paths.py: CHECKOUT/.scratch) is ignored, not a stray entry.
    (clone / '.scratch' / 'fuse-build').mkdir(parents=True)
    (clone / '.scratch' / 'fuse-build' / 'fuse-overlayfs').write_bytes(b'x')
    assert not layout_problems(clone), layout_problems(clone)
    cases = []
    (clone / 'stray.txt').write_text('x\n')
    cases.append(('stray root entry', 'unexpected root entry stray.txt'))
    (clone / 'stray.go').write_text('package main\n')
    cases.append(('Go source in the root', 'Go source outside '))
    (clone / 'cmd' / 'helper').mkdir()
    (clone / 'cmd' / 'helper' / 'main.go').write_text('package main // cmake ccache\n')
    cases.append(('Go source in another cmd subdirectory', 'cmd/helper/main.go'))
    (clone / 'internal' / 'helper').mkdir()
    (clone / 'internal' / 'helper' / 'x.go').write_text('package helper\n')
    cases.append(('Go source in another internal subdirectory', 'internal/helper/x.go'))
    (clone / 'cpp' / 'core' / 'x.go').write_text('package core\n')
    cases.append(('Go source in the C++ port outside its tests', 'cpp/core/x.go'))
    (clone / 'review').mkdir()
    (clone / 'review' / 'r.md').write_text('review\n')
    git('add', '-f', 'review/r.md')
    cases.append(('tracked review/', 'tracked review/r.md'))
    (clone / 'tests' / '__pycache__').mkdir()
    (clone / 'tests' / '__pycache__' / 'x.pyc').write_bytes(b'\0')
    git('add', '-f', 'tests/__pycache__/x.pyc')
    cases.append(('tracked __pycache__', 'tracked tests/__pycache__/x.pyc'))
    text = (clone / 'README.md').read_text()
    (clone / 'README.md').write_text(text.replace('## Operations', '## Ops') + '\nBuilt with ninja.\n')
    cases.append(('missing section', 'README.md lacks the section "## Operations"'))
    cases.append(('deny-listed name', 'project identifier in README.md'))
    problems = layout_problems(clone)
    for what, expect in cases:
        # The Go-source rule names the allowed places in its message, so the case
        # matches the offending path, not a prefix.
        assert any(p.startswith(expect) or expect in p for p in problems), (what, problems)
    (clone / 'README.md').unlink()
    assert 'README.md is missing' in layout_problems(clone)
    print(f'PASS: repository layout negative controls: {len(cases) + 1} violations each reported', flush=True)


def r4_daemon_killing(f, point):
    """Restart the daemon so its requests die at POINT once; returns reached()."""
    env, reached = r4_once(f, point)
    f.d.stop()
    restart_daemon(f, env)
    return reached

def r4_backdate_temps(f, *dirs):
    old = time.time() - 120
    for d in dirs:
        for x in Path(d).rglob('.*'):
            if x.is_file() and re.fullmatch(r'\..+-\d+', x.name):
                os.utime(x, (old, old))

def r4_temps(*dirs):
    return [x for d in dirs if Path(d).is_dir() for x in Path(d).rglob('.*') if x.is_file() and re.fullmatch(r'\..+-\d+', x.name)]

def r4_store_verifies(f):
    s = f.p.status()
    assert s['backend_dirs'] == s['records'], s

@scenario
def review_r4_project_kill_points(tmp):
    """R4: up (new project and existing), claim, createVolumeSourceRepository, down and its release killed at each exported point end,
    after a daemon restart and one round, in one terminal state: a new project rolled back (name free, up works again);
    an existing one up or down as its record says; a killed down's release finished."""
    # The exported daemon-project family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-project')) == {'up-journaled', 'canonical-staged', 'down-state-saved', 'up-state-saved', 'up-canonical', 'down-released-one'}, ('daemon-project', set(kill_points('daemon-project')) ^ {'up-journaled', 'canonical-staged', 'down-state-saved', 'up-state-saved', 'up-canonical', 'down-released-one'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    projects = f.projects
    for i, point in enumerate(('up-journaled', 'up-canonical', 'canonical-staged', 'atomic-temp:n4.claim')):
        name = f'n{i + 1}' if point != 'atomic-temp:n4.claim' else 'n4'
        src = f.source(name)
        file, _ = f.yml(name)
        reached = r4_daemon_killing(f, point)
        r = f.d.client('up', '-f', str(file), '--source', str(src))
        assert r.returncode != 0 and reached(), (point, r.returncode, r.stderr[-300:])
        r4_backdate_temps(f, projects)
        r4_restart(f)
        left = lambda: [x for x in (projects / f'{name}.git', projects / f'{name}.git.new', projects / f'{name}.claim',
                                    projects / f'{name}.json', f.p.state / 'ups' / f'{name}.json') if x.exists()] + r4_temps(projects)
        wait_for(lambda: not left(), f'{point}: not rolled back: {left()}', 10)
        good(f.d.client('up', '-f', str(file), '--source', str(src)))
        print(f'PASS: up of a new project killed at {point}: rolled back by the automatic passes; up works again', flush=True)
    good(f.d.client('down', 'p'))
    reached = r4_daemon_killing(f, 'up-state-saved')
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    r4_restart(f)
    assert re.search(r'^p\tup\t', good(f.d.client('ps')), re.M)
    good(f.advance('src/a.c', 'after up kill\n', 'after up kill'))
    assert f.show('src/a.c') == 'after up kill\n' and f.snap(f.main()) in f.p.names()
    print('PASS: up killed after its record: ps shows the project up; up moves the project forward', flush=True)
    reached = r4_daemon_killing(f, 'down-state-saved')
    r = f.d.client('down', 'p')
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    r4_restart(f)
    assert re.search(r'^p\tdown\t', good(f.d.client('ps')), re.M)
    print('PASS: down killed after its record: ps shows the project down after a restart', flush=True)
    good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
    good(f.advance('src/b.c', 'more\n', 'more'))
    # Only down -purge releases snapshots (a plain down deletes nothing).
    # (-purge is refused through the control socket: the CLI runs it.)
    r4_cli(f, 'down-released-one', 'down', '-project', 'p', '-purge')
    assert (f.p.state / 'releases' / 'p').exists()
    r4_restart(f)
    mine = lambda: [n for n in f.p.names() if n.startswith('p.') or n.startswith('flat-p.')]
    wait_for(lambda: not (f.p.state / 'releases' / 'p').exists() and not mine(), f'down-released-one: release not finished: {mine()}', 15)
    r4_store_verifies(f)
    print('PASS: down killed while releasing: the round releases the rest; the store verifies', flush=True)
    f.d.stop()

@scenario
def review_r4_store_kill_points(tmp):
    """R4: the daemon's control socket, sweep, remove, builds and single-file records killed at each exported point end,
    after a daemon restart and one round, with no mount point, temporary or stale lease left and a store whose records
    match its directories."""
    # The exported daemon-store family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-store')) == {'transient-close', 'control-removed', 'remove-snapshot-removed', 'prune-lease-removed', 'atomic-temp:<base>', 'sweep-removed', 'build-lease-left'}, ('daemon-store', set(kill_points('daemon-store')) ^ {'transient-close', 'control-removed', 'remove-snapshot-removed', 'prune-lease-removed', 'atomic-temp:<base>', 'sweep-removed', 'build-lease-left'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    env, reached = r4_once(f, 'control-removed')
    f.d.stop()
    proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, **env), capture_output=True, text=True)
    assert proc.returncode == -9 and reached(), proc.stderr[-300:]
    restart_daemon(f)
    print('PASS: daemon killed after removing its stale socket: the next start listens', flush=True)

    # daemon-pins' one point (b123e73 left receiveModules' update-ref of a submodule's mirror; the collection beside
    # it went): the up that stores a submodule's commit is killed there, and the up after the restart stores it.
    r4_daemon_killing(f, 'modules-ref-created')
    sub = f.source('pins')
    inner = f.tmp / 'sub-pins'
    subprocess.run(['git', 'init', '-q', '-b', 'main', str(inner)], env=f.genv, check=True)
    (inner / 's.c').write_text('s\n')
    f.git(inner, 'add', '-A')
    f.git(inner, 'commit', '-qm', 'inner')
    subprocess.run(['git', '-C', str(sub), '-c', 'protocol.file.allow=always', 'submodule', 'add', str(inner), 'sub'],
                   env=f.genv, check=True)
    f.git(sub, 'commit', '-qm', 'pins')
    pins_file, _ = f.yml('pins')
    r = f.d.client('up', '-f', str(pins_file), '--source', str(sub))
    assert r.returncode != 0, (r.returncode, r.stderr[-300:])
    r4_restart(f)
    good(f.d.client('up', '-f', str(pins_file), '--source', str(sub)))
    print("PASS: an up killed after a submodule mirror's ref was created is finished by the next up", flush=True)

    for name in ('x1', 'x2', 'x3'):
        good(f.p.build('true', '-commit', name))
    r4_cli(f, 'sweep-removed', 'sweep', '-apply')
    r4_restart(f)
    r4_store_verifies(f)
    print('PASS: sweep killed after a removal: records match directories after the restart', flush=True)
    good(f.p.build('true', '-commit', 'y'))
    r4_cli(f, 'remove-snapshot-removed', 'remove', '-apply', 'y')
    r4_restart(f)
    assert 'y' not in f.p.names()
    r4_store_verifies(f)
    print('PASS: remove killed after the snapshot went: removed; the store verifies', flush=True)

    for n, point in enumerate(('atomic-temp:admissions', 'build-lease-left')):
        r4_cli(f, point, 'run', '-commit', f'k{n}', '--', 'true')
        r4_backdate_temps(f, f.p.state)
        old = time.time() - 120
        for lease in (f.p.state / 'leases').glob('*.lease'):
            os.utime(lease, (old, old))
        r4_restart(f)
        mnt = f.p.state / 'mnt'
        wait_for(lambda: not r4_temps(f.p.state) and not (mnt.is_dir() and any(mnt.iterdir())),
                 f'{point}: left {r4_temps(f.p.state)} {list(mnt.iterdir()) if mnt.is_dir() else []}', 10)
        wait_for(lambda: not [l for l in (f.p.state / 'leases').glob('build-*')], f'{point}: build lease left', 10)
        good(f.p.build('true', '-commit', f'k{n}b'))
        r4_store_verifies(f)
        print(f'PASS: run -commit killed at {point}: no temporary, mount point or lease left; a build works', flush=True)
    f.d.stop()
    env, reached = r4_once(f, 'atomic-temp:p.json')
    proc = subprocess.Popen([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, **env), stderr=subprocess.DEVNULL)
    proc.wait(60)
    assert proc.returncode == -9 and reached(), proc.returncode
    r4_backdate_temps(f, f.p.state)
    restart_daemon(f)
    wait_for(lambda: not r4_temps(f.p.state), f'runtime record temporary left: {r4_temps(f.p.state)}', 10)
    json.loads((f.p.state / 'runtime' / 'p.json').read_text())
    print('PASS: the daemon killed writing a runtime record: the temporary is swept, the record parses', flush=True)
    good(f.p.build('true', '-commit', 'z'))
    good(f.p.cli('archive', '-o', str(f.tmp / 'z0.tar'), 'z'))
    for point, args in (('atomic-temp:head', ('restore', '-i', str(f.tmp / 'z0.tar'), '-head', 'zh')),
                        ('atomic-temp:maintenance.stamp', ('sweep', '-apply')),
                        ('transient-close', ('archive', '-o', str(f.tmp / 'z.tar'), 'z'))):
        r4_cli(f, point, *args)
        r4_backdate_temps(f, f.p.state)
        old = time.time() - 120
        for lease in (f.p.state / 'leases').glob('*.lease'):
            os.utime(lease, (old, old))
        r4_restart(f)
        mnt = f.p.state / 'mnt'
        wait_for(lambda: not r4_temps(f.p.state) and not (mnt.is_dir() and any(mnt.iterdir()))
                 and not list((f.p.state / 'leases').glob('arch-*')),
                 f'{point}: {r4_temps(f.p.state)} {list(mnt.iterdir()) if mnt.is_dir() else []}', 10)
        r4_store_verifies(f)
        print(f'PASS: {args[0]} killed at {point}: no temporary, mount point or lease left; the store verifies', flush=True)
    stale = f.p.state / 'leases' / 'gone-0123.lease'
    stale.write_text('')
    r4_cli(f, 'prune-lease-removed', 'sweep', '-apply')
    r4_restart(f)
    assert not stale.exists()
    r4_store_verifies(f)
    print('PASS: sweep killed after pruning a lease: pruned; the store verifies', flush=True)
    f.d.stop()

@scenario
@via_identical
def review_r4_log_kill_points(tmp):
    """R4: an audit-log rotation killed after its shifts ends in one terminal state: every rotated log kept exactly once."""
    # The exported daemon-rejection family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-rejection')) == {'log-rotating'}, ('daemon-rejection', set(kill_points('daemon-rejection')) ^ {'log-rotating'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    f.d.stop()
    p = Pipeline(Path(tmp) / 'rot', log_max_bytes=4096, log_keep=3)
    log = p.log
    log.parent.mkdir(parents=True, exist_ok=True)
    log.write_text('CURRENT\n' + 'x' * 5000)
    Path(f'{log}.1').write_text('ONE\n')
    Path(f'{log}.2').write_text('TWO\n')
    Path(f'{log}.3').write_text('THREE\n')
    env, reached = r4_once(f, 'log-rotating')
    r = subprocess.run([binary, 'resume', '-config', p.config], env=dict(p.env, **env), capture_output=True, text=True)
    # The rotation runs in the audit-append helper (slice-auditbound): the helper dies at the point, the command
    # counts its record dropped and goes on.
    assert reached() and 'exit 137' in r.stderr and 'audit record dropped' in r.stderr, (r.returncode, r.stderr[-300:])
    good(p.cli('resume'))
    got = [Path(f'{log}.{i}').read_text().splitlines()[0] for i in (1, 2, 3)]
    assert got == ['CURRENT', 'ONE', 'TWO'], got
    print('PASS: audit-log rotation killed after its shifts: the next process finishes it without shifting again', flush=True)

@scenario
def review_r4_existing_up_kill_points(tmp):
    """R4: an up of an existing (down) project killed at each exported point is rolled forward by one round of the
    daemon, with no operator command: the project is up, has a generation and up moves it forward;
    a down issued after the killed up supersedes it (the round leaves the project down)."""
    # The exported daemon-up-existing family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-up-existing')) == {'up-seeded'}, ('daemon-up-existing', set(kill_points('daemon-up-existing')) ^ {'up-seeded'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    record = lambda: json.loads((f.projects / 'p.json').read_text())
    for i, point in enumerate(('up-journaled', 'up-seeded', 'up-state-saved')):
        good(f.d.client('down', 'p'))
        reached = r4_daemon_killing(f, point)
        r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
        assert r.returncode != 0 and reached(), (point, r.returncode, r.stderr[-300:])
        r4_restart(f)

        def done():
            g = f.p.cli('generation', '-project', 'p')
            return (not record().get('down') and g.returncode == 0 and g.stdout.strip()
                    and not (f.p.state / 'ups' / 'p.json').exists())
        wait_for(done, f'{point}: not rolled forward: record={record()}', 30)
        good(f.advance('src/a.c', f'up {i}\n', f'up {i}'))
        assert f.show('src/a.c') == f'up {i}\n' and f.snap(f.main()) in f.p.names()
        print(f'PASS: up of an existing project killed at {point}: one round brought it up (generation); up moves it forward', flush=True)
    f.d.stop()
    # A down after the killed up supersedes it: rounds only at start here, so the down lands before any round.
    c = json.loads(Path(f.p.config).read_text())
    c['reap_interval_seconds'] = 3600
    Path(f.p.config).write_text(json.dumps(c))
    restart_daemon(f)
    good(f.d.client('down', 'p'))
    reached = r4_daemon_killing(f, 'up-journaled')
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    assert (f.p.state / 'ups' / 'p.json').exists()
    good(f.d.client('down', 'p'))
    r4_restart(f)
    assert record().get('down') and not (f.p.state / 'ups' / 'p.json').exists(), record()
    print('PASS: a down after a killed up supersedes it: the round leaves the project down', flush=True)
    f.d.stop()

@scenario
@via_identical
def review_r7_restore_state_persists(tmp):
    """R7: a project's restore series survives a daemon restart: killed when a restore started (kill point restore-started), the next daemon resumes with attempt 2; a failed restore's error and retry time are kept, so after a restart a folder create still ends with 75 restoring-failed and the source checkout's error."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=600)
    qfile = policy_project(f, 'q', 'unless-stopped')
    warms = [f.tmp / 'warm-q', f.warm]
    state = f.p.state / 'restore' / 'q.json'
    # q's restore fails while its path is a symlink (preparePath refuses one; nothing of the project runs in a
    # restore, so the failure is made in its input).
    create = lambda: f.d.raw(['folder', '-op', 'create', '-project', 'q'])
    lose_store(f, warms)
    elsewhere = f.tmp / 'elsewhere'
    elsewhere.mkdir()
    (f.tmp / 'warm-q').symlink_to(elsewhere)
    restart_daemon(f)
    last = {}
    try:
        wait_for(lambda: 'restoring-failed' in (last.update(create()) or last.get('error') or ''), 'the restore did not fail', 120)
    except AssertionError:
        raise AssertionError(f'the restore did not fail: last reply {last}')
    f.d.proc.kill()
    f.d.proc.wait()
    restart_daemon(f)
    reply = create()
    assert reply['exit'] == 75 and 'restoring-failed' in reply.get('error', '') and 'symlink' in reply.get('error', ''), reply
    rec = json.loads(state.read_text())
    assert rec['attempts'] == 1 and 'symlink' in rec['failed'], rec
    print('PASS: after a restart the failed restore\'s error and attempt count are kept; a folder create ends with 75 restoring-failed', flush=True)
    (f.tmp / 'warm-q').unlink()
    good(f.d.client('up', '-f', str(qfile)))
    # The series ends before up answers: the next request is not refused restoring-failed.
    reply = create()
    assert 'restoring' not in reply.get('error', ''), reply
    assert generation_back(f, 'q')
    assert not state.exists()
    print('PASS: up ends the series; its state file is gone', flush=True)
    lose_store(f, warms)
    step, = kill_points('restore')
    killed_daemon(f, step)
    # Restores run one at a time by project name, and the fixture's project p
    # restores too (restart policy unless-stopped is the default): the kill
    # point is reached in p's restore.
    state_p = f.p.state / 'restore' / 'p.json'
    assert json.loads(state_p.read_text())['attempts'] == 1, state_p.read_text()
    restart_daemon(f)
    wait_for(lambda: generation_back(f, 'q') and generation_back(f, 'p'), 'the resumed restore did not complete', 120)
    assert re.search(r'restoring the project.*project=p .*attempt=2\b', f.d.err.read_text()), 'the resumed restore was not attempt 2'
    wait_for(lambda: not state.exists() and not state_p.exists(), 'the restored series left its state file', 30)
    print('PASS: killed at restore-started; the next daemon resumed with attempt 2 and restored', flush=True)
    f.d.stop()

@scenario
@via_identical
def review_r7_boot_reset(tmp):
    """R7: per-boot state (lease files, mount points, the admission counter) is reset when the boot id changes, also when the store kept its id (a store on disk across a reboot), and kept within one boot; killed at boot-reset and boot-id the next start completes the reset."""
    f = project_fixture(tmp, maintenance_every=1000)
    store_id = (f.p.backend / '.store-id').read_text()

    def dead_boot_entries():
        f.d.stop()
        (f.p.state / 'leases').mkdir(exist_ok=True)
        (f.p.state / 'leases' / 'dead-boot-lease').write_text('')
        (f.p.state / 'mnt').mkdir(exist_ok=True)
        (f.p.state / 'mnt' / 'dead-boot-mount').mkdir(exist_ok=True)
        (f.p.state / 'admissions').write_text('7\n')

    def left():
        return [p.name for p in ((f.p.state / 'leases' / 'dead-boot-lease'), (f.p.state / 'mnt' / 'dead-boot-mount'),
                                 (f.p.state / 'admissions')) if p.exists()]
    # glm LR-2: no boot id recorded (the first start of this version): a lease
    # a live process holds survives, whatever the boot id.
    f.d.stop()
    (f.p.state / 'boot-id').unlink()
    (f.p.state / 'leases').mkdir(exist_ok=True)
    live = f.p.state / 'leases' / 'live-lease'
    holder = subprocess.Popen([sys.executable, '-c', 'import fcntl,sys; f=open(sys.argv[1],"w"); fcntl.flock(f, fcntl.LOCK_SH); print("held", flush=True); sys.stdin.read()', str(live)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    assert holder.stdout.readline().strip() == 'held'
    restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_BOOT_ID': 'first-start-boot'})
    assert live.exists(), 'the first start removed a lease a live process holds'
    assert (f.p.state / 'boot-id').read_text().strip() == 'first-start-boot'
    holder.stdin.close()
    holder.wait()
    print('PASS: first start (no boot id): a live lease is kept; the boot id is recorded', flush=True)
    dead_boot_entries()
    # The mount point's transient is alive in this boot (its lease held):
    # the recovery round (sweepMountPoints, slice r4-daemon) removes only the
    # mount points of dead transients, and this check is about the boot reset.
    mount_lease = f.p.state / 'leases' / 'dead-boot-mount.lease'
    holder = subprocess.Popen([sys.executable, '-c', 'import fcntl,sys; f=open(sys.argv[1],"w"); fcntl.flock(f, fcntl.LOCK_SH); print("held", flush=True); sys.stdin.read()', str(mount_lease)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    assert holder.stdout.readline().strip() == 'held'
    restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_BOOT_ID': 'first-start-boot'})
    assert len(left()) == 3, left()
    holder.stdin.close()
    holder.wait()
    mount_lease.unlink()
    print('PASS: same boot: lease, mount point and admission counter kept', flush=True)
    for i, step in enumerate([None] + kill_points('store-boot')):
        boot = f'test-boot-{i}'
        dead_boot_entries()
        if step:
            killed_daemon(f, step, {'BUILD_SNAPSHOTTER_TEST_BOOT_ID': boot})
        restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_BOOT_ID': boot})
        assert left() == [], (step, left())
        assert (f.p.state / 'boot-id').read_text().strip() == boot and (f.p.backend / '.store-id').read_text() == store_id
        # The service's record of the project (`workspaced project`); the workspace program has no such word.
        good(subprocess.run([str(binary), 'project', '-config', str(f.p.config), '-project', 'p'],
                            capture_output=True, text=True, env=f.d.env))
        assert generation_back(f, 'p')
        print(f'PASS: new boot (killed at {step}), store id kept: the dead boot\'s lease and mount point cleared', flush=True)
    f.d.stop()

@scenario
def s4_verify_kill_points(tmp):
    """S4: a build (here up's source checkout) killed at each exported point of family verify-folder
    (kill_points('verify-folder')) ends, after the automatic pass, in one state: no active snapshot, build lease,
    fork daemon or mount; the store verifies; up again checks the published tip out."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    for point in kill_points('verify-folder'):
        text = f'{point}\n'
        reached = r4_daemon_killing(f, point)
        r = f.advance('src/a.c', text, point)
        assert r.returncode != 0 and reached(), (point, r.returncode, r.stderr[-600:])
        old = time.time() - 120
        for lease in (f.p.state / 'leases').glob('*.lease'):
            os.utime(lease, (old, old))
        r4_restart(f)
        wait_for(lambda: not [n for n in f.p.names() if n.startswith('build-')] and not list((f.p.state / 'leases').glob('build-*')),
                 f'{point}: left {f.p.names()} {list((f.p.state / "leases").glob("build-*"))}', 15)
        assert fork_daemons(f) == [] and fuse_mounts_under(f.tmp) == [], (point, fork_daemons(f), fuse_mounts_under(f.tmp))
        r4_store_verifies(f)
        good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
        assert f.show('src/a.c') == text and f.snap(f.main()) in f.p.names(), (point, f.p.names())
        print(f'PASS: source checkout killed at {point}: nothing left after the pass; up again checks the tip out', flush=True)
    f.d.stop()


FORK_LAYERS = '/.overlayfs-pipeline/layers'


def fork_daemons(f):
    """Pids of fork daemons serving a verification folder of fixture F: their -o names the minimal root's layer directory,
    their environment the fixture's config (scenarios run in parallel)."""
    mine = []
    for pid in processes_mentioning(FORK_LAYERS):
        try:
            if str(f.p.config).encode() in Path(f'/proc/{pid}/environ').read_bytes():
                mine.append(pid)
        except OSError:
            pass
    return mine

def fuse_mounts_under(root):
    """FUSE mount points below ROOT in this namespace."""
    out = []
    for line in Path('/proc/self/mountinfo').read_text().splitlines():
        left, right = line.split(' - ', 1)
        if right.startswith('fuse') and left.split()[4].startswith(str(root)):
            out.append(left.split()[4])
    return out


# -- R4 / I5 / B6 artefacts ---------------------------------------------------
HERE = Path(__file__).resolve().parent
# Every family of kill points and the scenario that kills at each of its
# points (it reads its points from `journal-points`, never from a copy).
# A family with several names has a scenario for each kind of folder.
KILL_DRIVERS = {'store-recovery': 'review_r7_recovery_kill_points',
                'store-boot': 'review_r7_boot_reset', 'store-adoption': 'review_r7_loss_journal',
                'restore': 'review_r7_restore_state_persists',
                'daemon-purge': 'review_r4_daemon_kill_points', 'daemon-project': 'review_r4_project_kill_points',
                'daemon-up-existing': 'review_r4_existing_up_kill_points', 'daemon-store': 'review_r4_store_kill_points',
                'daemon-rejection': 'review_r4_log_kill_points',
                'daemon-archive': 'r4_archive_kill_points',
                'folder-rechain': 'folder_rechain_kill_points',
                'folder-create': 'folder_create_kill_points',
                'verify-folder': 's4_verify_kill_points',
                'folder-remove': ('folder_remove_kill_points', 'overlay_folder_kill_points'),
                'folder-restore': ('folder_restore_kill_points', 'overlay_folder_kill_points'),
                'overlay-up': 'overlay_up_kill_points',
                # The one point left of daemon-pins after b123e73 deleted collectPins: receiveModules'
                # update-ref of a submodule's mirror (R4 store points, as the family was when it was written).
                'daemon-pins': 'review_r4_store_kill_points'}


def journal_points():
    """`workspaced journal-points` (I5): one kill point per line,
    FAMILY TAB POINT TAB ENV TAB SITE[,SITE...]."""
    r = subprocess.run([binary, 'journal-points'], capture_output=True, text=True)
    assert r.returncode == 0, ('journal-points', r.returncode, r.stderr[-300:])
    out = []
    for line in r.stdout.splitlines():
        family, point, env, sites = line.split('\t')
        out.append((family, point, env, frozenset(sites.split(','))))
    return out


def kill_points(family):
    """The exported points of FAMILY, in export order; a family without points is an error."""
    points = [p for fam, p, _, _ in journal_points() if fam == family]
    assert points, f'journal-points exports no point of family {family}'
    return points


def _py_sites(path, visit):
    """Run VISIT(node, site) over every node of the Python file PATH; SITE is
    file:Class.method (nested functions belong to their outermost method)."""
    import ast
    tree = ast.parse(path.read_text())

    def walk(node, cls, func):
        for child in ast.iter_child_nodes(node):
            if isinstance(child, ast.ClassDef):
                walk(child, child.name, None)
            elif isinstance(child, (ast.FunctionDef, ast.AsyncFunctionDef)):
                walk(child, cls, func or child.name)
            else:
                visit(child, f'{path.name}:' + (f'{cls}.' if cls and func else '') + (func or ''))
                walk(child, cls, func)
    walk(tree, None, None)
    return tree


def _go_sites(pattern):
    """(file:func, match) for every match of PATTERN in the engine's Go sources (not tests)."""
    out = []
    for go in sorted(HERE.rglob('*.go')):
        if go.name.endswith('_test.go'):
            continue
        func = ''
        for line in go.read_text().splitlines():
            m = re.match(r'func (?:\([^)]*\) )?(\w+)', line)
            if m:
                func = m.group(1)
            for hit in re.finditer(pattern, line):
                out.append((f'{go.name}:{func}', hit))
    return out


def source_kill_hooks():
    """The kill hooks found in the engine's source: {(env, point): {site}}."""
    import ast
    hooks = {}

    def add(env, point, site):
        hooks.setdefault((env, point), set()).add(site)

    for site, m in _go_sites(r'storeKillPoint\("([\w-]+)"\)'):
        add('BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT', m.group(1), site)
    # killPoint (slice r4-daemon); "atomic-temp:" + base is one hook, exported as atomic-temp:<base>.
    for site, m in _go_sites(r'killPoint\("([\w:.-]+)"(\s*\+)?'):
        add('BUILD_SNAPSHOTTER_TEST_KILL_AT', m.group(1) + ('<base>' if m.group(2) else ''), site)
    return hooks


def source_destructive_sites():
    """Every engine function that unlinks, removes a tree, renames aside,
    collects garbage, unregisters, or overwrites config or metadata, derived
    from the source (never from the engine's export): {site: {kinds}}."""
    sites = {}
    go_kinds = {'os.Remove(': 'unlink', 'os.RemoveAll(': 'rmtree', 'os.Rename(': 'rename', 'os.WriteFile(': 'overwrite',
                'writeAtomic(': 'overwrite', '.Remove(ctx': 'gc', 'safeRemove(': 'gc'}
    for site, m in _go_sites(r'os\.Remove\(|os\.RemoveAll\(|os\.Rename\(|os\.WriteFile\(|writeAtomic\(|\.Remove\(ctx|safeRemove\('):
        if not site.endswith(':'):
            sites.setdefault(site, set()).add(go_kinds[m.group(0)])
    return sites


def list_rows(path, fields):
    """The rows of a reviewer-signed list, whatever its signature covers: [[field...]]."""
    rows = [line.split('\t') for line in path.read_text().splitlines() if line.strip() and not line.startswith('#')]
    assert all(len(r) == fields for r in rows), f'{path.name}: not {fields} tab-separated fields: {[r for r in rows if len(r) != fields][:3]}'
    return rows


def signed_list(path, fields):
    """The entries of a reviewer-signed list: (signer, [fields...]). An
    unsigned or empty list is a failure, so R4 and B6 cannot pass by default;
    so is one whose last signature does not cover its rows."""
    assert path.exists(), f'{path.name} is missing; R4/B6 are undecidable without it'
    rows = list_rows(path, fields)
    signer, text, block, said = '', [], [], []
    for line in path.read_text().splitlines():
        if line.startswith('# signed-by:'):
            signer, said, block, below = line.split(':', 1)[1].strip(), block, [], len(text)
        elif line.startswith('#'):
            block.append(line[1:].strip())
        elif line.strip():
            text.append(line)
    if not signer:
        return signer, rows
    # The last signature covers the rows it states, and all of them stand above it: `rows=N sha256=HEX` on its
    # signed-by line (HEX: the start, 12 digits or more, of the digest of the rows), or, in the signatures made
    # before that form, the first "N rows" of the block it ends. Only the first form notices a changed row.
    digest = hashlib.sha256('\n'.join(text).encode()).hexdigest()
    now = f'rows={len(rows)} sha256={digest[:12]}'
    assert below == len(rows), f'{path.name}: {len(rows) - below} rows stand below the last signature ({signer}): not signed'
    exact = re.search(r'\brows=(\d+) sha256=([0-9a-f]{12,64})$', signer)
    if exact:
        assert int(exact[1]) == len(rows) and digest.startswith(exact[2]), \
            f'{path.name}: the last signature ({signer}) is not of these rows; they are {now}'
        signer = signer[:exact.start()].strip()
    else:
        # From the last "Signed by" on: notes of unsigned slices before it state counts of their own.
        start = max((i for i, l in enumerate(said) if re.match(r'(Re-)?[Ss]igned by ', l)), default=0)
        count = re.search(r'\b(\d+) rows\b', ' '.join(said[start:]))
        assert count, f'{path.name}: the last signature ({signer}) does not say how many rows it covers; they are {now}'
        assert int(count[1]) == len(rows), \
            f'{path.name}: the last signature ({signer}) covers {count[1]} rows, the file has {len(rows)}; they are {now}'
    return signer, rows


@scenario
@via_identical
def r4_signature_covers_its_rows(tmp):
    """signed_list refuses a list whose rows its last signature does not cover: a row below the signature, a row added above it, a row changed under a digest, a signature without a count."""
    path = Path(tmp) / 'list.txt'

    def read(*lines):
        path.write_text('\n'.join(lines) + '\n')
        try:
            return signed_list(path, 2)[0]
        except AssertionError as e:
            return 'refused: ' + str(e)
    a, b = 'a\t1', 'b\t2'
    counted = ('# Slice x (unsigned): 9 rows', '# Signed by the R review (main 12): 2 rows for', '# 2 functions.', '# signed-by: R 1')
    assert read(a, b, *counted) == 'R 1', read(a, b, *counted)
    assert read(a, b, a, *counted).endswith('covers 2 rows, the file has 3; they are ' + read(a, b, a, *counted).rsplit('are ', 1)[1])
    assert '1 rows stand below' in read(a, *counted, b)
    assert 'does not say how many rows' in read(a, b, '# Signed by R.', '# signed-by: R 1')
    digest = read(a, b, '# signed-by: R 1').rsplit('are ', 1)[1]
    exact = '# signed-by: R 1 ' + digest
    assert read(a, b, exact) == 'R 1', read(a, b, exact)
    assert 'is not of these rows' in read(a, 'b\t3', exact) and 'is not of these rows' in read(a, b, a, exact)
    assert read(a, b, exact, '# a note') == 'R 1'
    assert read(a, b) == ''
    print('PASS: R4: a signature covers exactly the rows it states', flush=True)


@scenario
@via_identical
def r4_journal_points_exported(tmp):
    """I5/R4: `journal-points` exports exactly the kill hooks found in the engine's source (point, env and the function it is in), and every exported family has a scenario that kills at each of its exported points."""
    import inspect
    exported = journal_points()
    have = {(env, point): set(sites) for _, point, env, sites in exported}
    assert len(have) == len(exported), 'a kill point is exported twice'
    found = source_kill_hooks()
    assert found, 'no kill hook found in the source: the derivation is broken'
    missing = {k: v for k, v in found.items() if have.get(k) != v}
    extra = {k: v for k, v in have.items() if k not in found}
    assert not missing and not extra, f'source hooks not exported as found: {missing}; exported without a hook: {extra}'
    families = {fam for fam, *_ in exported}
    assert families == set(KILL_DRIVERS), (families, set(KILL_DRIVERS))
    by_name = {fn.__name__: fn for fn in scenarios}
    # A family is killed through kill_points('<family>') (the kill-point drivers) or, for a point of its own that
    # is not a whole driver (daemon-pins: modules-ref-created, killed by the up in review_r4_store_kill_points),
    # by a kill at that point's name.
    for family, driver in ((f, d) for f, ds in KILL_DRIVERS.items() for d in ([ds] if isinstance(ds, str) else ds)):
        src = inspect.getsource(by_name[driver])
        assert f"kill_points('{family}')" in src or any(f"'{p}'" in src for p in kill_points(family)), \
            f'{driver} does not kill at the exported {family} points'
    print(f'PASS: I5: journal-points exports {len(exported)} kill points in {len(families)} families, exactly the hooks in the source; '
          f'each family is killed at every point by its scenario', flush=True)


@scenario
@via_identical
def r4_destructive_inventory(tmp):
    """R4: every destructive call site derived from the source (unlink, rmtree, rename aside, gc, unregister, overwrite of config or metadata) is in the reviewer-signed tests/destructive-inventory.txt, and every function the inventory lists is covered by an exported kill point or is declared idempotent with its recovery pass."""
    derived = source_destructive_sites()
    assert 'storeloss.go:recoverStore' in derived, sorted(derived)[:20]
    print(f'R4: {len(derived)} destructive functions derived from the source:', flush=True)
    for site in sorted(derived):
        print(f'  {site}\t{",".join(sorted(derived[site]))}', flush=True)
    signer, rows = signed_list(HERE / 'tests/destructive-inventory.txt', 3)
    listed = {r[0]: r for r in rows}
    covered = set().union(*(sites for *_, sites in journal_points()))
    absent = sorted(set(derived) - set(listed))
    # A `journal:` row (SITE, KINDS, 'journal:' + the site of the hook that kills it) is covered like `journal`; a
    # `none:` row declares that no recovery exists (the scenario reports it, the row is the record).
    bad = sorted(s for s, (_, _, guard) in listed.items()
                 if not (guard == 'journal' and s in covered) and not guard.startswith(('idempotent:', 'journal:', 'none:')))
    assert signer and rows, f'tests/destructive-inventory.txt is not signed by a reviewer (signed-by: {signer!r}, {len(rows)} entries)'
    assert not absent, f'{len(absent)} destructive functions in the source are not in the inventory: {absent}'
    assert not bad, f'{len(bad)} inventory functions without an exported kill point or a declared recovery: {bad}'
    print(f'PASS: R4: {len(listed)} inventory functions signed by {signer} cover the {len(derived)} derived ones; each is journaled or idempotent', flush=True)


def b6_match(path, pattern):
    """B6 table matcher: fnmatch-like, but `*` and `?` never cross `/` and
    `**` does, so a row for a directory's entries (`layers/*`) does not also
    match everything below them and hide the deeper rows (signing review
    signed-lists, finding 4)."""
    import functools

    @functools.lru_cache(maxsize=None)
    def compile_(pat):
        out, i = [], 0
        while i < len(pat):
            c = pat[i]
            if pat.startswith('**', i):
                out.append('.*'); i += 2; continue
            if c == '*':
                out.append('[^/]*')
            elif c == '?':
                out.append('[^/]')
            elif c == '[' and ']' in pat[i + 2:]:
                j = pat.index(']', i + 2)
                body = pat[i + 1:j]
                out.append('[' + ('^' + body[1:] if body.startswith('!') else body) + ']')
                i = j + 1
                continue
            else:
                out.append(re.escape(c))
            i += 1
        return re.compile(''.join(out) + r'\Z')
    return compile_(pattern).match(path) is not None


@scenario
@via_identical
def b6_lifecycle_table(tmp):
    """B6: every path and mount the engine creates over a folder's whole life matches the reviewer-signed
    tests/lifecycle-table.txt (pattern, owner, lifetime, reclaim). The signature is checked last, so an unsigned
    table still shows which paths its rows cover."""
    rows = list_rows(HERE / 'tests/lifecycle-table.txt', 4)
    # tests/folder_acceptance.py --only b6life runs a folder's life against a service of the disposable users of
    # $FOLDER_SVC (sudo; $FOLDER_FUSE and $FOLDER_BWRAP as folder_create_kill_points): create, commit, rechain,
    # shadow and tick, restore after a store loss, release, idle reap; a picture after each step. Every path and
    # mount any picture saw must match a row.
    fuse, bwrap = os.environ.get('FOLDER_FUSE', ''), os.environ.get('FOLDER_BWRAP', '')
    assert fuse and bwrap, 'b6_lifecycle_table needs $FOLDER_FUSE (the fork binary) and $FOLDER_BWRAP (bwrap.so, libbwrap.so.0) for the folder life'
    life_tmp = Path(tmp) / 'b6life'
    life_tmp.mkdir()
    tree = release_dir(life_tmp).parent
    if not (tree / 'bs').exists():
        # Absolute: the release tree holds workspaced and workspace, not bs, so a target of
        # binary.name dangles (measured: `env: .../bin/bs: No such file or directory`).
        (tree / 'bs').symlink_to(binary)
    root = os.environ.get('FOLDER_ROOT', '/dev/shm/slice-folder/acc-it-b6-%d' % os.getpid())
    lives = (('folder life', 'folder_acceptance.py', ['--only', 'b6life', '--idle-reap-hours', '0.005', '--root', root]),)
    for what, script, args in lives:
        out = life_tmp / (args[1] + '.json')
        # This run's daemon unit names, as in folder_kill_driver ($FOLDER_UNIT_TAG): a parallel lane over the same
        # users then claims its own unit instead of colliding on <svc>-acc-daemon.service.
        r = subprocess.run([sys.executable, str(HERE / 'tests' / script), '--tree', str(tree), '--fuse', fuse, '--bwrap', bwrap,
                            '--picture-out', str(out)] + args, capture_output=True, text=True,
                           env=dict(os.environ, FOLDER_UNIT_TAG=f'life-{os.getpid()}-{time.monotonic_ns()}'))
        assert r.returncode == 0 and out.exists(), (what, r.returncode, r.stdout[-2000:], r.stderr[-1000:])
        life = json.loads(out.read_text())
        seen = sorted(life['seen']) + sorted(life['mounts'])
        steps = {**life['seen'], **life['mounts']}
        loose = [p for p in seen if not any(b6_match(p, row[0]) for row in rows)]
        for p in loose[:200]:
            print(f'  outside the table ({what}, first seen after {steps[p]}): {p}', flush=True)
        print(f'B6: {what}: {len(life["seen"])} paths {len(life["mounts"])} mounts; unmatched {len(loose)}', flush=True)
        assert not loose, f'{len(loose)} paths or mounts of the {what} outside the lifecycle table, e.g. {loose[:5]}'
        print(f'PASS: B6: every one of {len(life["seen"])} paths and {len(life["mounts"])} mounts of the {what} is in a row of the table', flush=True)
    signer, rows = signed_list(HERE / 'tests/lifecycle-table.txt', 4)
    assert signer and rows, f'tests/lifecycle-table.txt is not signed by a reviewer (signed-by: {signer!r}, {len(rows)} entries)'
    print(f'PASS: B6: the lifecycle table is signed by {signer}', flush=True)


def lose_store(f, extra=()):
    """A reboot of the store's tmpfs: the daemon dies, every mount under the
    fixture goes, the backend, view and warm trees (and EXTRA) are emptied;
    the state, the projects and the canonical repositories stay."""
    f.d.proc.kill()
    f.d.proc.wait()
    with open('/proc/self/mountinfo') as fh:
        points = sorted((l.split()[4] for l in fh if l.split()[4].startswith(str(f.tmp) + '/')), key=len, reverse=True)
    for mp in points:
        subprocess.run(['fusermount3', '-u', '-z', mp], capture_output=True)
        subprocess.run(['umount', '-l', mp], capture_output=True)
    for d in [f.p.backend, f.p.view, *extra]:
        subprocess.run(['rm', '-rf', str(d)], check=True)
    f.p.view.mkdir()


def restart_daemon(f, env=None, refusing=False):
    f.d = Daemon(f.p, f.bs, env, refusing=refusing)
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})


def policy_project(f, name, policy, seed_extra=''):
    """Project NAME with `restart: POLICY` (None: no key), its seed running
    SEED_EXTRA first; brought up; returns its project file."""
    f.io(name).mkdir(parents=True, exist_ok=True)
    src = f.source(name, seed_extra=seed_extra)
    file, _ = f.yml(name)
    if policy:
        file.write_text(file.read_text() + f'restart: {policy}\n')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    return file


def generation_back(f, name):
    return f.p.cli('generation', '-project', name).returncode == 0


class HungPlugin:
    """The plugin socket replaced by a server that sends the HTTP/2 preface
    (empty SETTINGS) and then nothing: every snapshot RPC hangs. The real
    socket is put back on exit."""

    def __init__(self, f):
        self.path = f.p.socket
        self.real = f.p.socket.with_name('plugin.sock.real')
        self.held = []

    def __enter__(self):
        import threading
        os.rename(self.path, self.real)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(str(self.path))
        self.sock.listen(128)
        threading.Thread(target=self.serve, daemon=True).start()
        return self

    def serve(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            self.held.append(conn)
            conn.sendall(bytes([0, 0, 0, 4, 0, 0, 0, 0, 0]))

    def __exit__(self, *exc):
        self.sock.close()
        for conn in self.held:
            conn.close()
        os.unlink(self.path)
        os.rename(self.real, self.path)


@scenario
@via_identical
def review_readonly_plugin_hang(tmp):
    """Finding 8 follow-up: with a plugin that accepts and never answers, status, list and ps (through the daemon) end within readonly_plugin_timeout_seconds (here 3) naming the operation and the bound; logs and config answer at once."""
    f = project_fixture(tmp, maintenance_every=1000, max_clients=8, readonly_plugin_timeout=3)
    with HungPlugin(f):
        t0 = time.monotonic()
        procs = {argv: f.d.client(*argv, background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
                 for argv in (('status',), ('list',), ('ps',))}
        for argv in (('logs', 'p'), ('config', 'p')):
            good(f.d.client(*argv, timeout=5))
        for argv, c in procs.items():
            try:
                err = c.communicate(timeout=max(1, 20 - (time.monotonic() - t0)))[1]
            except subprocess.TimeoutExpired:
                for c2 in procs.values():
                    if c2.poll() is None:
                        c2.kill()
                        c2.wait()
                raise AssertionError(f'{argv} blocked on a hung plugin beyond 20 s')
            assert c.returncode != 0 and 'plugin unresponsive: Stat timed out after 3 s' in err, (argv, c.returncode, err[-300:])
        took = time.monotonic() - t0
        # readonly_plugin_timeout=3 is the bound; the window is relative to
        # it, not absolute (host load can stretch any wall-clock number).
        assert 3 <= took < 3 * 3, took
    good(f.d.client('status', timeout=10))
    print(f'PASS: status, list and ps end in {took:.1f} s naming the hung plugin Stat; logs and config answer', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_r7_recovery_kill_points(tmp):
    """R7: the daemon killed at every step of the store recovery (record, reset, quota, id) finds the loss again at its next start and finishes: a project with restart: unless-stopped is restored."""
    f = project_fixture(tmp, maintenance_every=1000)
    policy_project(f, 'u', 'unless-stopped')
    for step in kill_points('store-recovery'):
        lose_store(f, [f.warm, f.tmp / 'warm-u'])
        proc = subprocess.run(delegated_scope([f.bs, 'daemon', '-config', f.p.config]), env=dict(os.environ, BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT=step),
                              capture_output=True, text=True, timeout=60)
        assert proc.returncode == -9, (step, proc.returncode, proc.stderr[-300:])
        restart_daemon(f)
        wait_for(lambda: generation_back(f, 'u'), f'{step}: no restore after the restart', 120)
        assert (f.p.state / 'store-id').read_text() == (f.p.backend / '.store-id').read_text()
        print(f'PASS: killed at {step}: the next start recovered and restored', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_r4_daemon_kill_points(tmp):
    """R4: the daemon's own kill points (journal-points) cover the store id write and down -purge; a SIGKILL at each ends, after a restart of the daemon alone (no manual command), in one terminal state: the store id recorded with no store loss taken; the project fully purged and up-able again; writeAtomic temporaries swept."""
    # The exported daemon-purge family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-purge')) == {'atomic-temp', 'storeid-pending', 'purge-removing', 'storeid-store', 'purge-journaled'}, ('daemon-purge', set(kill_points('daemon-purge')) ^ {'atomic-temp', 'storeid-pending', 'purge-removing', 'storeid-store', 'purge-journaled'})
    f = project_fixture(tmp, maintenance_every=1000)
    points = good(f.p.cli('journal-points', config=False)).split('\n')
    named = {l.split('\t')[1] for l in points if l}
    assert {'storeid-pending', 'storeid-store', 'purge-journaled', 'purge-removing', 'atomic-temp'} <= named, named
    projects = Path(json.loads(Path(f.p.config).read_text())['projects'])
    for point in ('storeid-pending', 'storeid-store'):
        f.d.stop()
        (f.p.state / 'admissions').write_text('7\n')  # a store loss would remove it
        (f.p.state / 'store-id').unlink()
        (f.p.backend / '.store-id').unlink()
        losses = f.p.state / 'store-losses.jsonl'  # the append-only loss journal (R7, 4cf2218; it replaced store-lost-at)
        losses_before = losses.read_text() if losses.exists() else ''
        proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, BUILD_SNAPSHOTTER_TEST_KILL_AT=point),
                              capture_output=True, text=True, timeout=60)
        assert proc.returncode == -9, (point, proc.returncode, proc.stderr[-300:])
        restart_daemon(f)
        assert (losses.read_text() if losses.exists() else '') == losses_before, (f'{point}: a killed store id write was taken for a store loss', losses.read_text())
        assert (f.p.state / 'admissions').read_text() == '7\n', f'{point}: state reset as for a store loss'
        assert (f.p.state / 'store-id').read_text() == (f.p.backend / '.store-id').read_text() != '', point
        assert not (f.p.state / 'store-id.pending').exists(), point
        print(f'PASS: store id write killed at {point}: the next start finished it, no store loss taken', flush=True)
    for point in ('purge-journaled', 'purge-removing'):
        good(f.d.client('down', 'p'))
        r = subprocess.run([f.bs, 'down', '-config', f.p.config, '-project', 'p', '-purge'], env=dict(f.p.env, BUILD_SNAPSHOTTER_TEST_KILL_AT=point),
                           capture_output=True, text=True)
        assert r.returncode == -9, (point, r.returncode, r.stderr[-300:])
        assert (f.p.state / 'purges' / 'p.json').exists(), point
        f.d.stop()
        restart_daemon(f)
        left = [x for x in (projects / 'p.git', projects / 'p.json', projects / 'p.claim', projects / 'p.modules', f.p.state / 'purges' / 'p.json') if x.exists()]
        assert not left, (point, left)
        good(f.d.client('up', '-f', str(f.tmp / 'p.yml'), '--source', str(f.tmp / 'src-p')))
        print(f'PASS: down -purge killed at {point}: the daemon start rolled it forward, up works again', flush=True)
    f.d.stop()
    proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, BUILD_SNAPSHOTTER_TEST_KILL_AT='atomic-temp'),
                          capture_output=True, text=True, timeout=60)
    assert proc.returncode == -9, (proc.returncode, proc.stderr[-300:])
    temps = [x for d in (f.p.state, projects) for x in d.rglob('.*-*') if x.is_file() and re.fullmatch(r'\..+-\d+', x.name)]
    assert temps, 'the kill at atomic-temp left no temporary'
    for x in temps:
        os.utime(x, (time.time() - 120, time.time() - 120))
    restart_daemon(f)
    assert not [x for x in temps if x.exists()], [x for x in temps if x.exists()]
    print(f'PASS: writeAtomic killed before its rename: {len(temps)} temporaries swept at the next start', flush=True)
    f.d.stop()


KILL_AT, KILL_ONCE = 'BUILD_SNAPSHOTTER_TEST_KILL_AT', 'BUILD_SNAPSHOTTER_TEST_KILL_ONCE'


def r4_once(f, point):
    """A fresh KILL_ONCE directory for POINT; returns (env, reached)."""
    d = f.tmp / ('kill-' + re.sub(r'[^A-Za-z0-9.-]', '_', point) + f'-{time.monotonic_ns()}')
    d.mkdir()
    return {KILL_AT: point, KILL_ONCE: str(d)}, (lambda: any(d.iterdir()))


def r4_restart(f):
    """The automatic passes only: a plain daemon start (its recovery pass) and its reap ticks."""
    if f.d.proc.poll() is None:
        f.d.stop()
    restart_daemon(f)


def r4_cli(f, point, *args):
    """Operator command ARGS killed at POINT (asserted)."""
    env, reached = r4_once(f, point)
    r = subprocess.run([f.bs, args[0], '-config', f.p.config, *args[1:]], env=dict(f.p.env, **env), capture_output=True, text=True)
    assert r.returncode == -9 and reached(), (point, r.returncode, r.stderr[-400:])


@scenario
@via_identical
def review_r4_maintenance_round(tmp):
    """R4: with the daemon running (no restart), a killed down -purge is finished by its maintenance round; a round that
    finds the up lock held by an up leaves the purge to that up; an up during the round's purge ends with 75 naming it."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    projects = f.projects
    gone = lambda: not [x for x in (projects / 'p.git', projects / 'p.json', projects / 'p.claim', f.p.state / 'purges' / 'p.json') if x.exists()]
    up_p = lambda: f.d.client('up', '-f', str(f.tmp / 'p.yml'), '--source', str(f.tmp / 'src-p'))
    good(f.d.client('down', 'p'))
    r4_cli(f, 'purge-removing', 'down', '-project', 'p', '-purge')
    pid = f.d.proc.pid
    wait_for(gone, 'the maintenance round did not finish the killed purge', 10)
    assert f.d.proc.pid == pid and f.d.proc.poll() is None
    good(up_p())
    print('PASS: a down -purge killed midway is finished by a maintenance round of the running daemon', flush=True)

    # The round holds the up lock while it purges: an up meanwhile ends at once (75), naming it.
    pause = f.tmp / 'pause-purge'
    pause.mkdir()
    f.d.stop()
    restart_daemon(f, pause_env(pause, 'purge-finishing'))
    good(f.d.client('down', 'p'))
    r4_cli(f, 'purge-journaled', 'down', '-project', 'p', '-purge')
    wait_for(lambda: reached(pause, 'purge-finishing'), 'the round did not reach the purge', 10)
    r = up_p()
    assert r.returncode == 75 and 'finishing a purge' in r.stderr, (r.returncode, r.stderr[-300:])
    assert (f.p.state / 'purges' / 'p.json').exists()
    release(pause, 'purge-finishing')
    wait_for(gone, 'the round did not finish the purge after its pause', 10)
    good(up_p())
    print('PASS: an up during the round\'s purge ends with 75 "finishing a purge"; the purge then completes and up works', flush=True)

    # An up holding the lock first: rounds leave the journal to it, and the up finishes the purge itself.
    pause2 = f.tmp / 'pause-up'
    pause2.mkdir()
    f.d.stop()
    restart_daemon(f, pause_env(pause2, 'up-purging'))
    good(f.d.client('down', 'p'))
    up = f.d.client('up', '-f', str(f.tmp / 'p.yml'), '--source', str(f.tmp / 'src-p'), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    servers.append(up)
    wait_for(lambda: reached(pause2, 'up-purging'), 'the up did not reach its purge', 20)
    # A killed purge's journal appears while the up holds the lock (written as down -purge writes it: the rounds of a
    # running daemon would otherwise finish a killed purge before the up can take the lock).
    journal = f.p.state / 'purges' / 'p.json'
    journal.parent.mkdir(exist_ok=True)
    journal.write_text(json.dumps({'project': 'p', 'paths': [str(projects / x) for x in ('p.git', 'p.json', 'p.modules', 'p.live', 'p.claim')]}) + '\n')
    time.sleep(2.5)  # two reap rounds while the up holds the lock
    assert journal.exists() and (projects / 'p.git').exists(), 'a round purged under an up that holds the lock'
    release(pause2, 'up-purging')
    out, err = up.communicate(timeout=120)
    assert up.returncode == 0, err[-400:]
    assert not journal.exists() and (projects / 'p.json').exists()
    print('PASS: rounds during an up that holds the lock leave the purge to it; the up finishes the purge and comes up', flush=True)
    f.d.stop()


@scenario
@via_identical
def broken_stored_project_isolated(tmp):
    """A stored project file that no longer parses (the retired landing: and worktree: sections) breaks only its own
    project: the daemon's maintenance rounds keep succeeding and name it at most once per round, config and folder
    create serve the healthy neighbour, ps and status name the broken one with the parse error, a request for the
    broken project still fails with that error, and an up with a fixed file brings it back without a restart."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1, maintenance_interval=1)
    qfile = policy_project(f, 'q', None)
    generation_q = lambda: {l.split('\t')[0]: l.split('\t') for l in good(f.d.client('ps')).splitlines()[1:]}['q'][4]
    kept = generation_q()
    assert kept.startswith('q.'), kept
    record = f.projects / 'q.json'
    state = json.loads(record.read_text())
    state['file'] += 'landing:\n  verify: tools/pipeline-verify.sh\nworktree:\n  root: /srv/wt\n'
    mark = len(f.d.err.read_text())
    record.write_text(json.dumps(state) + '\n')
    parse_error = 'field landing not found'
    rounds = lambda: f.d.err.read_text().count('msg="background maintenance"')
    start = rounds()
    wait_for(lambda: rounds() >= start + 3, 'the daemon ran no three maintenance rounds', 20)
    err = f.d.err.read_text()[mark:]
    failed_rounds = err.count('automatic maintenance failed')
    named = err.count('stored project skipped')
    config_all, config_p, config_q = f.d.client('config'), f.d.client('config', 'p'), f.d.client('config', 'q')
    create = f.d.raw(['folder', '-op', 'create', '-project', 'p'])
    ps, status = f.d.client('ps'), f.d.client('status', '-json')
    print(f'OBS rounds={rounds() - start} failed_rounds={failed_rounds} named_skipped={named}', flush=True)
    for line in err.splitlines():
        if 'maintenance failed' in line or 'skipped' in line:
            print('OBS daemon:', line, flush=True)
            break
    for what, r in (('config', config_all), ('config p', config_p), ('config q', config_q), ('ps', ps)):
        print(f'OBS {what}: exit={r.returncode} stdout={r.stdout[-300:]!r} stderr={r.stderr[-300:]!r}', flush=True)
    print(f'OBS folder create p: {create}', flush=True)
    print(f'OBS status: exit={status.returncode} broken={json.loads(status.stdout).get("broken_projects") if status.returncode == 0 else status.stderr[-300:]}', flush=True)

    assert failed_rounds == 0, 'a maintenance round failed for the whole service on one broken project'
    assert 1 <= named <= rounds() - start + 1, ('the broken project is not named once per round', named, rounds() - start)
    assert config_all.returncode == 0 and 'project: p' in config_all.stdout and 'q' in config_all.stderr and parse_error in config_all.stderr, config_all
    good(config_p)
    assert config_q.returncode != 0 and parse_error in config_q.stderr, config_q
    # The fixture has no service folders directory (/run/<unit>-folders), so the create of p ends in its prepare
    # job; what matters is that nothing of it refers to q's parse error.
    audit = [line for line in f.p.log.read_text().splitlines() if create['request'] in line]
    assert audit and not [line for line in audit if 'landing not found' in line], audit
    lines = {line.split('\t')[0]: line for line in good(ps).splitlines()[1:]}
    assert lines['p'].split('\t')[1] == 'up' and 'broken' in lines['q'] and parse_error in lines['q'], lines
    broken = json.loads(good(status))['broken_projects']
    assert list(broken) == ['q'] and parse_error in broken['q'], broken
    print('PASS: a stored file that no longer parses breaks only its project: rounds, config, folder create of the neighbour work; ps and status name it', flush=True)

    good(f.d.client('up', '-f', str(qfile)))
    start = rounds()
    wait_for(lambda: rounds() >= start + 1, 'the daemon ran no maintenance round after the fix', 20)
    named = f.d.err.read_text().count('stored project skipped')  # a round in flight during the up may still name it
    start = rounds()
    wait_for(lambda: rounds() >= start + 2, 'the daemon ran no two maintenance rounds after the fix', 20)
    assert 'broken' not in good(f.d.client('ps')) and json.loads(good(f.d.client('status', '-json'))).get('broken_projects') in (None, {})
    good(f.d.client('config', 'q'))
    # The rounds while q was broken protected all its snapshots (projectGenerations): its generation is the same one.
    assert generation_q() == kept, (generation_q(), kept)
    assert 'stored project loads again' in f.d.err.read_text()[mark:] and 'project=q' in f.d.err.read_text()[mark:]
    assert f.d.err.read_text().count('stored project skipped') == named, 'the fixed project is still skipped'
    print('PASS: up with the fixed file brings the project back without a daemon restart', flush=True)
    f.d.stop()


@scenario
@via_identical
def r4_archive_kill_points(tmp):
    """R4 (slice r4-none): `archive` killed at each exported point (after tar wrote <output>.partial-<id>, before the link) ends, after a daemon restart alone, with no partial and no journal left, no output, and a rerun of the archive that succeeds."""
    assert set(kill_points('daemon-archive')) == {'archive-partial'}, kill_points('daemon-archive')
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    good(f.p.build('mkdir -p d && echo x > d/f', '-commit', 'x'))
    out = Path(tmp) / 'archive-out'
    out.mkdir()
    target = out / 'a.tar'
    journals = lambda: sorted((f.p.state / 'archives').glob('*.json')) if (f.p.state / 'archives').is_dir() else []
    for point in kill_points('daemon-archive'):
        r4_cli(f, point, 'archive', '-o', str(target), 'x')
        assert list(out.glob('a.tar.partial-*')) and journals() and not target.exists(), (point, list(out.iterdir()), journals())
        r4_restart(f)
        wait_for(lambda: not list(out.glob('a.tar.partial-*')) and not journals(),
                 f'{point}: left {list(out.iterdir())} {journals()}', 10)
        assert not target.exists(), point
        good(f.p.cli('archive', '-o', target, 'x'))
        assert target.exists() and not list(out.glob('a.tar.partial-*')) and not journals()
        target.unlink()
        print(f'PASS: archive killed at {point}: the restart removed its partial and journal; no output; the archive reruns', flush=True)
    f.d.stop()


@scenario
@via_identical
def folder_rechain_kill_points(tmp):
    """R4 for agent folders: a rechain SIGKILLed at each exported point of family folder-rechain ends, after the next
    daemon start, rolled back (before the job's plan) or rolled forward (from it), with the agent's commit, staged and
    unstaged change in the same shape, one view and the mount up. Runs tests/folder_acceptance.py --only kill, which
    needs sudo for the disposable users overlayfs-pipeline-exp (lingering) and overlayfs-pipeline-exp-agent, the fork's
    binary ($FOLDER_FUSE) and the bubblewrap Python module ($FOLDER_BWRAP: bwrap.so and libbwrap.so.0). The users are
    $FOLDER_SVC's pair, the harness's root $FOLDER_ROOT."""
    points = kill_points('folder-rechain')
    fuse, bwrap = os.environ.get('FOLDER_FUSE', ''), os.environ.get('FOLDER_BWRAP', '')
    assert fuse and bwrap, 'folder_rechain_kill_points needs $FOLDER_FUSE (the fork binary) and $FOLDER_BWRAP (bwrap.so, libbwrap.so.0)'
    tree = release_dir(tmp).parent
    if not (tree / 'bs').exists():
        # Absolute: the release tree holds workspaced and workspace, not bs, so a target of
        # binary.name dangles (measured: `env: .../bin/bs: No such file or directory`).
        (tree / 'bs').symlink_to(binary)
    r = subprocess.run([sys.executable, str(HERE / 'tests/folder_acceptance.py'), '--tree', str(tree), '--fuse', fuse,
                        '--bwrap', bwrap, '--only', 'kill', '--root', os.environ.get('FOLDER_ROOT', '/dev/shm/slice-folder/acc-it-%d' % os.getpid())], capture_output=True, text=True)
    passed = {l.split()[1].rstrip(':') for l in r.stdout.splitlines() if l.startswith('PASS ')}
    missing = [p for p in points if 'kill_' + p not in passed]
    assert r.returncode == 0 and not missing, (r.returncode, missing, r.stdout[-2000:], r.stderr[-1000:])
    print(f'PASS: folder rechain killed at {len(points)} points, each rolled back or forward by the next daemon start', flush=True)


@scenario
@via_identical
def folder_create_kill_points(tmp):
    """R4 for a folder's create (slice S3): a create SIGKILLed at each exported point of family folder-create leaves,
    after the next daemon start, no record, store, repository (or its .tmp), view, unit or socket, and a create works
    after it. Runs tests/folder_s3_acceptance.py --only kill (sudo for the disposable users of $FOLDER_SVC, default
    overlayfs-pipeline-exp; $FOLDER_FUSE and $FOLDER_BWRAP as folder_rechain_kill_points)."""
    points = kill_points('folder-create')
    fuse, bwrap = os.environ.get('FOLDER_FUSE', ''), os.environ.get('FOLDER_BWRAP', '')
    assert fuse and bwrap, 'folder_create_kill_points needs $FOLDER_FUSE (the fork binary) and $FOLDER_BWRAP (bwrap.so, libbwrap.so.0)'
    tree = release_dir(tmp).parent
    if not (tree / 'bs').exists():
        # Absolute: the release tree holds workspaced and workspace, not bs, so a target of
        # binary.name dangles (measured: `env: .../bin/bs: No such file or directory`).
        (tree / 'bs').symlink_to(binary)
    r = subprocess.run([sys.executable, str(HERE / 'tests/folder_s3_acceptance.py'), '--tree', str(tree), '--fuse', fuse,
                        '--bwrap', bwrap, '--only', 'kill', '--root', os.environ.get('FOLDER_ROOT', '/dev/shm/slice-folder/acc-it-create-%d' % os.getpid())], capture_output=True, text=True)
    passed = {l.split()[1].rstrip(':') for l in r.stdout.splitlines() if l.startswith('PASS ')}
    missing = [p for p in points if 'kill_create_' + p not in passed]
    assert r.returncode == 0 and not missing, (r.returncode, missing, r.stdout[-2000:], r.stderr[-1000:])
    print(f'PASS: folder create killed at {len(points)} points, each undone by the create or the next daemon start', flush=True)


def folder_kill_driver(tmp, family, points, script, only, prefix, root):
    """Runs tests/SCRIPT --only ONLY ($FOLDER_FUSE, $FOLDER_BWRAP and the disposable users of $FOLDER_SVC as
    folder_create_kill_points) and asserts it passed a check PREFIX<point> for every point of POINTS (FAMILY's)."""
    fuse, bwrap = os.environ.get('FOLDER_FUSE', ''), os.environ.get('FOLDER_BWRAP', '')
    assert fuse and bwrap, f'{family} kill points need $FOLDER_FUSE (the fork binary) and $FOLDER_BWRAP (bwrap.so, libbwrap.so.0)'
    tree = release_dir(tmp).parent
    if not (tree / 'bs').exists():
        # Absolute: the release tree holds workspaced and workspace, not bs, so a target of
        # binary.name dangles (measured: `env: .../bin/bs: No such file or directory`).
        (tree / 'bs').symlink_to(binary)
    # This run's unit names, distinct from a parallel lane's over the same users ($FOLDER_UNIT_TAG, folder_acceptance).
    env = dict(os.environ, FOLDER_UNIT_TAG=f'{os.getpid()}-{time.monotonic_ns()}')
    r = subprocess.run([sys.executable, str(HERE / 'tests' / script), '--tree', str(tree), '--fuse', fuse,
                        '--bwrap', bwrap, '--only', only, '--root', os.environ.get('FOLDER_ROOT', root)],
                       capture_output=True, text=True, env=env)
    passed = {l.split()[1].rstrip(':') for l in r.stdout.splitlines() if l.startswith('PASS ')}
    missing = [p for p in points if prefix + p not in passed]
    assert r.returncode == 0 and not missing, (r.returncode, missing, r.stdout[-2000:], r.stderr[-1000:])
    return points


@scenario
@via_identical
def folder_remove_kill_points(tmp):
    """R4 for a folder's removal (release): a release SIGKILLed at each exported point of family folder-remove ends,
    after the next daemon start, with no record, journal, store, repository, shadow repository, view, unit or socket,
    and a create of the same name works. Runs tests/folder_s3_acceptance.py --only removekill."""
    points = folder_kill_driver(tmp, 'folder-remove', kill_points('folder-remove'), 'folder_s3_acceptance.py', 'removekill', 'kill_remove_',
                                '/dev/shm/slice-folder/acc-it-remove-%d' % os.getpid())
    print(f'PASS: folder release killed at {len(points)} points, each finished by the next daemon start', flush=True)


@scenario
@via_identical
def folder_restore_kill_points(tmp):
    """R4 for a folder's restore after a store loss (S5): a restore SIGKILLed at each exported point of family
    folder-restore ends, after the next daemon start, restored (mounted, the agent's committed and uncommitted work
    as the shadow holds it, no journal, one view). Runs tests/folder_acceptance.py --only restorekill."""
    points = folder_kill_driver(tmp, 'folder-restore', kill_points('folder-restore'), 'folder_acceptance.py', 'restorekill', 'kill_restore_',
                                '/dev/shm/slice-folder/acc-it-restore-%d' % os.getpid())
    print(f'PASS: folder restore killed at {len(points)} points, each finished by the next daemon start', flush=True)


@scenario
@via_identical
def overlay_folder_kill_points(tmp):
    """R4 for an overlay folder (O4): its restore after a store loss SIGKILLed at each exported point of family
    folder-restore ends restored from its snapshot and says what was lost, its release at each point of family
    folder-remove leaves nothing, its snapshot included. Runs tests/folder_acceptance.py --only overlaydur, the rest
    of the overlay folders' durability acceptance with it."""
    restore, remove = kill_points('folder-restore'), kill_points('folder-remove')
    folder_kill_driver(tmp, 'folder-restore and folder-remove', ['restore_' + p for p in restore] + ['remove_' + p for p in remove],
                       'folder_acceptance.py', 'overlaydur', 'overlaydur_', '/dev/shm/slice-folder/acc-it-overlaydur-%d' % os.getpid())
    print(f'PASS: overlay folder restore killed at {len(restore)} points and release at {len(remove)}, each finished by the next pass', flush=True)


@scenario
@via_identical
def overlay_up_kill_points(tmp):
    """R4 for an overlay base's up (O3): an up SIGKILLed at each exported point of family overlay-up fails, and its
    rerun succeeds with the base exactly one version richer. Runs tests/folder_acceptance.py --only overlay, whose
    checks overlay_kill_<point without overlay-> are the kills (it runs the rest of the overlay acceptance too)."""
    points = kill_points('overlay-up')
    assert all(p.startswith('overlay-') for p in points), points
    folder_kill_driver(tmp, 'overlay-up', [p[len('overlay-'):] for p in points], 'folder_acceptance.py', 'overlay',
                       'overlay_kill_', '/dev/shm/slice-folder/acc-it-overlay-%d' % os.getpid())
    print(f'PASS: overlay up killed at {len(points)} points, each rerun records one version', flush=True)


@scenario
@via_identical
def review_r4_stale_git_locks(tmp):
    """R4: a git lock left by a git killed outright (older than an hour) blocks update-ref until the daemon's round removes
    it, audited by path; a fresh lock (a live git) is left alone."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    repo = f.projects / 'p.git'
    tip = f.git(repo, 'rev-parse', 'refs/heads/published')
    f.d.stop()  # its round (every second here) could remove the stale lock before update-ref below meets it
    (repo / 'refs' / 'r4test').mkdir()
    stale, fresh = repo / 'refs' / 'r4test' / 'x.lock', repo / 'refs' / 'r4test' / 'y.lock'
    stale.write_text('')
    fresh.write_text('')
    old = time.time() - 2 * 3600
    os.utime(stale, (old, old))
    r = subprocess.run(['git', '-C', str(repo), 'update-ref', 'refs/r4test/x', tip], capture_output=True, text=True)
    assert r.returncode != 0 and 'lock' in r.stderr, (r.returncode, r.stderr)
    r4_restart(f)
    wait_for(lambda: not stale.exists(), 'the round left the stale lock', 10)
    good(subprocess.run(['git', '-C', str(repo), 'update-ref', 'refs/r4test/x', tip], capture_output=True, text=True))
    time.sleep(1.5)  # one more round
    assert fresh.exists(), 'a fresh lock was removed'
    assert any('stale git lock removed' in l and str(stale) in l for l in f.p.log.read_text().splitlines())
    print('PASS: a stale git lock is removed by the round (audited by path) and update-ref works; a fresh lock is left', flush=True)
    fresh.unlink()
    f.d.stop()


def loss_records(f):
    path = f.p.state / 'store-losses.jsonl'
    return [json.loads(l) for l in path.read_text().splitlines()] if path.exists() else []


def killed_daemon(f, step, env=None):
    """The daemon run with the kill point STEP: asserts it died by SIGKILL there."""
    proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config],
                          env=dict(os.environ, BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT=step, **(env or {})),
                          capture_output=True, text=True, timeout=60)
    assert proc.returncode == -9, (step, proc.returncode, proc.stderr[-300:])


@scenario
@via_identical
def review_r7_loss_journal(tmp):
    """R7 loss record: every store loss appends its own record (time, projects) to state/store-losses.jsonl and never rewrites an earlier one: two losses leave two records with their own times; a daemon killed at record, reset, quota or id writes no second record for the same loss; an adopted store (no id on either side) whose projects lack their generation gets a record too, killed at adopt-marked and adopt-recorded."""
    f = project_fixture(tmp, maintenance_every=1000)
    policy_project(f, 'u', 'unless-stopped')
    warms = [f.warm, f.tmp / 'warm-u']
    assert loss_records(f) == []
    lose_store(f, warms)
    restart_daemon(f)
    wait_for(lambda: generation_back(f, 'u'), 'no restore after the first loss', 120)
    first = loss_records(f)
    assert len(first) == 1 and first[0]['cause'] == 'store id mismatch' and 'u' in first[0]['projects'] and first[0]['time'], first
    time.sleep(1.1)  # the second loss's time differs (seconds)
    lose_store(f, warms)
    restart_daemon(f)
    wait_for(lambda: generation_back(f, 'u'), 'no restore after the second loss', 120)
    two = loss_records(f)
    assert len(two) == 2 and two[0] == first[0] and two[1]['time'] > two[0]['time'] \
        and two[1]['recorded_id'] != two[0]['recorded_id'], two
    print(f'PASS: two losses, two records: {two[0]["time"]} kept, {two[1]["time"]} appended', flush=True)
    for step in kill_points('store-recovery'):
        n = len(loss_records(f))
        lose_store(f, warms)
        killed_daemon(f, step)
        restart_daemon(f)
        wait_for(lambda: generation_back(f, 'u'), f'{step}: no restore after the restart', 120)
        assert len(loss_records(f)) == n + 1, (step, loss_records(f)[n:])
        assert (f.p.state / 'store-id').read_text() == (f.p.backend / '.store-id').read_text()
        print(f'PASS: killed at {step}: one record for the loss, recovered', flush=True)
    for step in [p for p in kill_points('store-adoption') if p != 'adopted-id'] + [None]:  # adopted-id: below
        n = len(loss_records(f))
        lose_store(f, warms)
        (f.p.state / 'store-id').unlink()
        if step:
            killed_daemon(f, step)
        restart_daemon(f)
        wait_for(lambda: len(loss_records(f)) == n + 1, f'{step}: no record for the adopted store', 60)
        rec = loss_records(f)[-1]
        assert rec['cause'].startswith('store adopted without an id') and set(rec['projects']) == {'p', 'u'} and rec['time'], rec
        wait_for(lambda: generation_back(f, 'u'), f'{step}: no restore after the adoption', 120)
        assert not (f.p.state / 'store-adopt-pending').exists() and len(loss_records(f)) == n + 1, loss_records(f)[n:]
        print(f'PASS: adopted store (killed at {step}): one record with its time, projects {rec["projects"]}', flush=True)
    # glm LR-1: an adoption killed after its id was written leaves its mark;
    # the next real loss gets one record (no stale adopted one), in time order.
    n = len(loss_records(f))
    lose_store(f, warms)
    (f.p.state / 'store-id').unlink()
    killed_daemon(f, 'adopted-id')
    assert (f.p.state / 'store-adopt-pending').exists()
    time.sleep(1.1)
    (f.p.backend / '.store-id').unlink()  # the real loss: the store's id is gone, the state's stays
    restart_daemon(f)
    wait_for(lambda: generation_back(f, 'u'), 'no restore after the loss over a stale adoption mark', 120)
    new = loss_records(f)[n:]
    times = [r['time'] for r in loss_records(f)]
    assert [r['cause'] for r in new] == ['store id mismatch'] and times == sorted(times) \
        and not (f.p.state / 'store-adopt-pending').exists(), new
    assert 'discarding the mark of an earlier adoption' in f.d.err.read_text()
    print('PASS: a stale adoption mark is discarded at the next loss: one record, journal in time order', flush=True)
    f.d.stop()


@scenario
@via_identical
def review_r7_up_exclusive(tmp):
    """Red team (2): a second up of a project being brought up ends with 75 at once naming the holder's pid and start, before its upload is copied; ps shows "bringing up, pid, since"; down during the up ends with 75; a lease nobody holds whose snapshot no longer exists is dropped by the next maintenance round and audited."""
    release(tmp, 'up-seeded')  # the fixture's own up passes
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1, daemon_env=pause_env(tmp, 'up-seeded'))
    (f.tmp / 'up-seeded.release').unlink()
    (f.tmp / 'up-seeded.reached').unlink(missing_ok=True)
    src = f.source('s')
    file, _ = f.yml('s')
    first = f.d.client('up', '-f', str(file), '--source', str(src), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    wait_for(lambda: (f.p.state / 'runtime' / 's.up.json').exists(), 'the first up did not start', 30)
    for argv in (('up', '-f', str(file), '--source', str(src)), ('down', 's')):
        proc = f.d.client(*argv, background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            out, err = proc.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError(f'{argv[0]} waited for the first up')
        assert proc.returncode == 75 and 'bringing up since' in err and 'pid' in err, (argv[0], proc.returncode, err[-300:])
    assert 'bringing up, pid' in good(f.d.client('ps'))
    release(tmp, 'up-seeded')
    out, err = first.communicate(timeout=120)
    assert first.returncode == 0, err[-300:]
    print('PASS: a second up and a down during an up end with 75 at once naming pid and start; ps shows "bringing up, pid, since"', flush=True)
    ghost = f.p.state / 'leases' / 'ghost-0123.lease'
    ghost.write_text('')
    os.utime(ghost, (time.time() - 120, time.time() - 120))
    wait_for(lambda: not ghost.exists(), 'the stale lease was not dropped', 30)
    # The daemon appends its audit records through the bounded helper, after the removal (slice-auditbound).
    wait_for(lambda: any('stale lease dropped' in l and 'ghost-0123' in l for l in f.p.log.read_text().splitlines()),
             'the stale lease drop is not in the audit log', 10)
    print('PASS: a lease nobody holds whose snapshot is gone is dropped by maintenance and audited', flush=True)
    f.d.stop()


# ---------------------------------------------------------------- fixture guard
# A fixture survives its test process: the guard a scenario starts is left
# with a pipe whose write end only this process holds, so when this process
# ends, by SIGKILL too, the pipe reaches EOF and the guard unmounts and
# removes the fixture; sweep reclaims the fixtures of runs that died before
# their guard did.
import glob  # noqa: E402
import signal  # noqa: E402


def fixture_mounts_under(d):
    d = os.path.realpath(d)
    with open('/proc/self/mountinfo') as f:
        points = [line.split()[4] for line in f]
    return sorted((p for p in points if p == d or p.startswith(d + '/')), key=len, reverse=True)


def fixture_cleanup(d):
    """Unmount everything under D, make it writable, remove it. Returns the number of mounts that had to be unmounted."""
    found = fixture_mounts_under(d)
    for p in found:
        subprocess.run(['fusermount3', '-u', '-z', p], capture_output=True)
        if p in fixture_mounts_under(d):
            subprocess.run(['umount', '-l', p], capture_output=True)
    for dirpath, dirnames, _ in os.walk(d):
        for n in dirnames:
            full = os.path.join(dirpath, n)
            try:
                st = os.lstat(full)
                if stat.S_ISDIR(st.st_mode):
                    os.chmod(full, stat.S_IMODE(st.st_mode) | 0o700)
            except OSError:
                pass
    shutil.rmtree(d, ignore_errors=True)
    return len(found)


def fixture_start_time(pid):
    try:
        with open(f'/proc/{pid}/stat') as f:
            return f.read().rsplit(')', 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def fixture_owner_alive(d):
    """Whether fixture D still has a live owner: its .owner file names a process that exists with the same start time; without an owner file (a fixture of an older harness), whether any process refers to D (its command line, working directory or root), or D changed in the last hour."""
    try:
        with open(os.path.join(d, '.owner')) as f:
            owner = json.load(f)
        return fixture_start_time(owner['pid']) == owner['start']
    except FileNotFoundError:
        pass
    except (OSError, ValueError, KeyError):
        return True  # unreadable: assume alive
    try:
        if time.time() - os.lstat(d).st_mtime < 3600:
            return True
    except OSError:
        return False
    real = os.path.realpath(d)
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            if real.encode() in open(f'/proc/{pid}/cmdline', 'rb').read():
                return True
            for link in ('cwd', 'root'):
                t = os.readlink(f'/proc/{pid}/{link}')
                if t == real or t.startswith(real + '/'):
                    return True
        except OSError:
            continue
    return False


def fixture_sweep(pattern):
    """Remove fixture directories matching PATTERN whose owner is gone. Returns (directories removed, mounts unmounted)."""
    dirs = mounts = 0
    for d in glob.glob(pattern):
        try:
            young = time.time() - os.lstat(d).st_mtime < 60  # .owner may not be written yet
        except OSError:
            continue
        if young or not os.path.isdir(d) or fixture_owner_alive(d):
            continue
        mounts += fixture_cleanup(d)
        dirs += 1
    return dirs, mounts


def fixture_guard_main(d):
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    sys.stdin.buffer.read()  # EOF: the test process ended
    if os.path.isdir(d):
        fixture_cleanup(d)


# The guard process a scenario starts (`python3 integration_test.py -guard DIR`, its stdin a
# pipe only that scenario holds): it ends when the pipe reaches EOF, the scenario having ended.
if is_guard:
    fixture_guard_main(sys.argv[2])
    sys.exit(0)


def _probe_mount(d):
    for x in ('low', 'up', 'work', 'm'):
        (d / x).mkdir(parents=True, exist_ok=True)
    subprocess.run([WT_FUSE, '-o', f'lowerdir={d}/low,upperdir={d}/up,workdir={d}/work', d / 'm'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


@scenario
@via_identical
def harness_probe_mount(tmp):
    """A fixture with a FUSE mount; HARNESS_PROBE=kill ends the test process with SIGKILL while mounted, =leak returns with it mounted (used by harness_fixture_guard); unset: unmounts it."""
    d = Path(tmp) / 'probe'
    _probe_mount(d)
    mode = os.environ.get('HARNESS_PROBE')
    if mode == 'kill':
        print(f'PROBE {tmp}', flush=True)
        os.kill(os.getpid(), 9)
    if mode == 'leak':
        print(f'PROBE {tmp}', flush=True)
        return
    subprocess.run(['fusermount3', '-u', d / 'm'], check=True)
    print('PASS: the probe mounted and unmounted', flush=True)


@scenario
@via_identical
def harness_fixture_guard(tmp):
    """B6: a fixture whose test process is killed outright is unmounted and removed by its guard; a scenario that leaves a mount is counted (leaked_mounts=1) and fails the run; a fixture with a dead owner is swept by the next run."""
    me = [sys.executable, Path(__file__).resolve(), binary]
    # The probe runs inside this process's H/harness (it inherits
    # BS_TEST_HARNESS_SCOPE, so it does not re-exec into a scope of its own):
    # it must not build a second cgroup tree there (EBUSY, H/harness holds
    # this process), as a0_incident_rm_rf's inner run (31a82db).
    nested = dict(os.environ, BS_TEST_HARNESS_NESTED='1')

    def probe(mode):
        r = subprocess.run(me + ['-k', 'harness_probe_mount'], env=dict(nested, HARNESS_PROBE=mode),
                           capture_output=True, text=True)
        return r, Path(r.stdout.split('PROBE ', 1)[1].split()[0]) if 'PROBE ' in r.stdout else None
    r, d = probe('kill')
    assert r.returncode == -9 and d, (r.returncode, r.stdout[-300:])
    wait_for(lambda: not d.exists(), f'the guard did not remove {d} after SIGKILL', 30)
    assert not fixture_mounts_under(d)
    print('PASS: after SIGKILL of the test process its guard unmounted and removed the fixture', flush=True)
    r, d = probe('leak')
    assert r.returncode == 1 and 'leaked_mounts=1' in r.stdout and 'fail1=leaked_mounts' in r.stdout, r.stdout[-300:]
    assert not d.exists() and not fixture_mounts_under(d)
    print('PASS: a scenario that leaves a mount is counted (leaked_mounts=1) and fails the run; the mount is then removed', flush=True)
    stale = Path(tempfile.mkdtemp(prefix='bs-', dir=TEST_ROOT))
    _probe_mount(stale / 'x')
    dead = subprocess.Popen(['true'])
    dead.wait()
    (stale / '.owner').write_text(json.dumps({'pid': dead.pid, 'start': 'gone'}))
    os.utime(stale, (time.time() - 120, time.time() - 120))
    r = subprocess.run(me + ['-k', 'harness_probe_mount'], env=nested, capture_output=True, text=True)
    # Swept by this run or by a concurrent suite's start (MiniMax a): only
    # that it is gone, with its mount, is the property.
    assert r.returncode == 0 and not stale.exists(), (r.stdout[-300:], stale.exists())
    print('PASS: a fixture whose owner is gone (with a mount) is swept at the start of the next run', flush=True)


# ------------------------------------------------- hygiene: test hooks, identity, loud prerequisites


@scenario
@via_identical
def hygiene_identity(tmp):
    """`-version` names commit and build date; status reports release, daemon pid, uptime and state
    format version; a state with a future format version is refused, not misread."""
    r = subprocess.run([binary, '-version'], capture_output=True, text=True)
    assert r.returncode == 0, (r.returncode, r.stderr)
    fields = dict(kv.split('=', 1) for kv in r.stdout.split()[1:])
    assert re.fullmatch(r'[0-9a-f]{12}(\+dirty)?|unknown', fields.get('commit', '')) and fields.get('built'), r.stdout
    assert fields.get('state_format') == '1', r.stdout
    print(f'PASS: -version prints {r.stdout.strip()}', flush=True)
    p = Pipeline(tmp)
    assert (p.state / 'format_version').read_text().strip() == '1', 'init did not record the state format'
    d = Daemon(p, binary)
    s = json.loads(good(d.client('status', '-json')))
    assert s.get('daemon_pid') == d.proc.pid, (s.get('daemon_pid'), d.proc.pid)
    assert isinstance(s.get('daemon_uptime_seconds'), int) and s['daemon_uptime_seconds'] >= 0, s
    assert s.get('release') == fields['commit'] and s.get('daemon_release') == fields['commit'], s
    assert s.get('state_format_version') == 1, s
    print(f'PASS: status reports release={s["release"]} daemon_pid={s["daemon_pid"]} uptime={s["daemon_uptime_seconds"]}s state_format_version=1', flush=True)
    d.stop()
    journal = p.state / 'format_migrations.log'
    assert not journal.exists(), 'a state already in this format was migrated'
    (p.state / 'format_version').write_text('2\n')
    r = subprocess.run([binary, 'status', '-config', p.config], capture_output=True, text=True, env=p.env)
    assert r.returncode == 75 and 'state format 2 is not supported by this release' in r.stderr, (r.returncode, r.stderr[-400:])
    assert 'state_format_version=2' in r.stdout and 'state_format_supported=1' in r.stdout and 'release=' in r.stdout, r.stdout
    print('PASS: operator status on a state of format 2 exits 75, printing release and both formats', flush=True)
    def tree(root):
        return {str(q.relative_to(root)): (q.stat().st_mtime_ns, q.stat().st_size) for q in root.rglob('*')}
    before = tree(p.state)
    d = Daemon(p, binary, refusing=True)  # it must come up and listen (refusing), not exit
    for args in (['status'], ['ps']):
        r = d.client(*args)
        assert r.returncode == 75 and 'state format 2 is not supported by this release' in r.stderr, (args, r.returncode, r.stderr[-400:])
    # A flood of idle clients (more than max_clients) does not keep a new
    # client from the refusal.
    idle = []
    for _ in range(300):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(d.control))
        idle.append(s)
    # The refusal is due at once: a client still waiting after 3 s is
    # queued behind the idle ones (the failure), and is ended by this test.
    started = time.monotonic()
    proc = d.client('status', background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        out, err = proc.communicate(timeout=3)
    except subprocess.TimeoutExpired:
        # Its stdout and stderr travel with its queued request (the daemon
        # holds them), so they reach EOF only when the daemon reads it.
        proc.kill()
        proc.wait()
        proc.stdout.close()
        proc.stderr.close()
        err = '(no answer within 3 s)'
    took = time.monotonic() - started
    for s in idle:
        s.close()
    # The refusal is due at once; the bound is the 3 s the test itself waits
    # before declaring the client queued behind the idle ones (the failure).
    assert proc.returncode == 75 and 'state format 2 is not supported by this release' in err and took < 3, \
        (proc.returncode, round(took, 2), err[-300:])
    assert d.proc.poll() is None, 'daemon exited on a state of format 2'
    d.stop()
    after = tree(p.state)
    assert before == after, ('the daemon wrote into a state it cannot read',
                             {k for k in before.keys() | after.keys() if before.get(k) != after.get(k)})
    print(f'PASS: with 300 idle clients connected, a new client gets the 75 refusal in {took:.2f}s', flush=True)
    print('PASS: the daemon on a state of format 2 stays up and answers every request with 75 naming the format; the state is untouched', flush=True)


@scenario
@via_identical
def hygiene_unit_verifies_release(tmp):
    """The unit's ExecStartPre checks the release against SHA256SUMS: it passes on an intact
    release and fails on a modified one."""
    unit = (Path(__file__).resolve().parent / 'deploy/overlayfs-pipeline.service').read_text()
    prefix = Path(tmp) / 'prefix'
    pre = [l.split('=', 1)[1] for l in unit.splitlines() if l.startswith('ExecStartPre=') and 'SHA256SUMS' in l]
    assert len(pre) == 1, f'no ExecStartPre verifying SHA256SUMS in the unit: {pre}'
    argv = shlex.split(pre[0].lstrip('+-!@:').replace('@PREFIX@', str(prefix)).replace('@NAME@', 'svc'))
    assert '$' not in pre[0] and '%' not in pre[0], 'systemd would expand $ or % in the command line'
    release = prefix / 'releases' / 'r1'
    release.mkdir(parents=True)
    # The release's two programs (R3); the unit's ExecStart names workspaced.
    (release / 'workspaced').write_bytes(b'binary\n')
    (release / 'workspace').write_bytes(b'binary\n')
    subprocess.run(['sh', '-c', 'sha256sum workspaced workspace > SHA256SUMS'], cwd=release, check=True)
    (prefix / 'current').symlink_to('releases/r1')
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode == 0, ('intact release refused', r.stdout, r.stderr)
    (release / 'workspaced').write_bytes(b'modified\n')
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode != 0 and 'refusing to start' in r.stderr and 'does not match its SHA256SUMS' in r.stderr \
        and 'workspaced: FAILED' in r.stdout + r.stderr, ('a modified release passed the unit check, or silently', r.stdout, r.stderr)
    # bin/fuse-overlayfs against bin/SHA256SUMS.
    (release / 'workspaced').write_bytes(b'binary\n')
    (release / 'bin').mkdir()
    (release / 'bin' / 'fuse-overlayfs').write_bytes(b'fuse\n')
    subprocess.run(['sh', '-c', 'sha256sum fuse-overlayfs > SHA256SUMS'], cwd=release / 'bin', check=True)
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode == 0, ('intact release with bin/ refused', r.stdout, r.stderr)
    (release / 'bin' / 'fuse-overlayfs').write_bytes(b'modified fuse\n')
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode != 0 and 'refusing to start' in r.stderr and 'fuse-overlayfs: FAILED' in r.stdout + r.stderr, \
        ('a modified bin/fuse-overlayfs passed the unit check', r.stdout, r.stderr)
    print('PASS: the unit starts an intact release and refuses a modified one, bin/fuse-overlayfs included', flush=True)


# ------------------------------------------------- self-balancing (B1-B4, B8)
class SmallFS:
    """A disposable tmpfs of fixed size at <tmp>/overlayfs-pipeline-selftest-fs, mounted with sudo,
    owned by the test's uid: the engine's thresholds derive from its size (LOW = 10 %, HIGH = 2 LOW, E = LOW / 2)."""

    def __init__(self, tmp, size):
        self.path = Path(tmp) / 'overlayfs-pipeline-selftest-fs'
        self.path.mkdir()
        opts = f'size={size},uid={os.getuid()},gid={os.getgid()},mode=0755'
        subprocess.run(['sudo', '-n', 'mount', '-t', 'tmpfs', '-o', opts, 'none', self.path], check=True)
        st = os.statvfs(self.path)
        self.size = st.f_blocks * st.f_frsize
        self.low = self.size // 10
        self.high, self.e = 2 * self.low, self.low // 2

    def free(self):
        st = os.statvfs(self.path)
        return st.f_bavail * st.f_frsize

    def fill_to(self, target, name='filler'):
        """The test's own outside writer: writes until free == target (+ less than one chunk), then stops."""
        with open(self.path / name, 'ab') as f:
            chunk = b'\0' * (1 << 20)
            while self.free() - target >= len(chunk):
                f.write(chunk)
                f.flush()
            rest = self.free() - target
            if rest > 0:
                f.write(b'\0' * rest)
        return self.free()

    def umount(self):
        subprocess.run(['sudo', '-n', 'umount', '-l', self.path], check=True)


def audit_lines(f, msg):
    return [r for r in map(json.loads, f.p.log.read_text().splitlines()) if r.get('msg') == msg]


@scenario
def spaceloop_reclaim_idle(tmp):
    """B1/B4: with garbage in the store and the filesystem below LOW, the daemon reclaims to HIGH with no build arriving,
    with its one step, garbage."""
    fs = SmallFS(tmp, '400m')
    try:
        f = project_fixture(fs.path, maintenance_every=1000)
        good(f.p.build('head -c 150M /dev/zero > junk', '-commit', 'junk1'))
        assert 'junk1' in f.p.names()
        free = fs.fill_to(fs.e + (2 << 20))
        assert free < fs.low, (free, fs.low)
        t0 = time.monotonic()
        wait_for(lambda: fs.free() >= fs.high, f'free stayed {fs.free()} < HIGH {fs.high} with no build arriving', 30)
        print(f'PASS: free {free} < LOW {fs.low} rose to {fs.free()} >= HIGH {fs.high} in {time.monotonic() - t0:.1f} s, no build arrived', flush=True)
        assert 'junk1' not in f.p.names()
        # The audit log is written asynchronously: wait for the step records.
        wait_for(lambda: audit_lines(f, 'reclaim finished'), 'no reclaim finished record', 15)
        steps = [r['step'] for r in audit_lines(f, 'reclaim step')]
        assert steps and set(steps) == {'garbage'}, steps
        print(f'PASS: reclaim ran {steps} and stopped at HIGH', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
@via_identical
def spaceloop_job_oom_killable(tmp):
    """B3 (a): a request's processes are killable by the OOM killer even when the daemon is OOM-protected: the request
    supervisor raises an inherited negative oom_score_adj to 0 (inherited -1000 made the kernel skip a job at its
    memory.max, which then livelocked: 3275db4). A negative value needs privilege, so the supervisor runs in a
    disposable overlayfs-pipeline-selftest-* system unit with OOMScoreAdjust=-1000, as this uid. Needs sudo."""
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for an OOM-protected unit')
    unit = f'overlayfs-pipeline-selftest-oom-{os.getpid()}-{time.monotonic_ns()}'
    script = r'echo outer=$(cat /proc/self/oom_score_adj); exec "$0" request-supervisor 1 0 sh -c "echo job=\$(cat /proc/self/oom_score_adj)"'
    r = subprocess.run(['sudo', '-n', 'systemd-run', f'--unit={unit}', '-q', '--pipe', '--wait', '-p', 'OOMScoreAdjust=-1000',
                        '-p', f'User={os.getuid()}', '-p', 'MemoryMax=1G', '-p', 'MemorySwapMax=0', 'sh', '-c', script, binary],
                       text=True, capture_output=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr[-800:])
    # The precondition: the supervisor's parent is OOM-protected; otherwise the check below proves nothing.
    assert 'outer=-1000' in r.stdout.split(), (r.stdout, r.stderr[-800:])
    assert 'job=0' in r.stdout.split(), ('the request inherited an OOM-protected score', r.stdout, r.stderr[-800:])
    print(f'PASS: under an OOM-protected parent (oom_score_adj -1000) the request ran with 0: {r.stdout.split()}', flush=True)


@scenario
@via_identical
def daemon_oom_protected_parent(tmp):
    """Incident 2026-12-09: a daemon started from an OOM-protected session (oom_score_adj -1000 inherited) raises its own
    score to 0 (daemon.go killableByOOM), so its memory.max can kill it. memory_runaway_capped checks the daemon's score
    from the harness's session, which is not protected outside the gate (measured 200 in signed-lists6), so it cannot
    tell. Here the daemon runs in a disposable overlayfs-pipeline-selftest-* system unit with OOMScoreAdjust=-1000, as
    this uid, like spaceloop_job_oom_killable. Needs sudo."""
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for an OOM-protected unit')
    f = project_fixture(tmp)
    f.d.stop()
    unit = f'overlayfs-pipeline-selftest-doom-{os.getpid()}-{time.monotonic_ns()}'
    err = Path(tmp) / 'oom-daemon.err'
    err.write_text('')
    env = [f'--setenv={k}={v}' for k, v in f.p.env.items()]
    r = subprocess.run(['sudo', '-n', 'systemd-run', f'--unit={unit}', '-q', '-p', 'OOMScoreAdjust=-1000', '-p', f'User={os.getuid()}',
                        '-p', 'MemoryMax=1G', '-p', 'MemorySwapMax=0', '-p', f'StandardError=append:{err}', *env,
                        str(f.bs), 'daemon', '-config', str(f.p.config)], text=True, capture_output=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr[-800:])
    try:
        wait_for(lambda: LISTENING in err.read_text(), f'the daemon of {unit} did not listen: {err.read_text()[-800:]}', 10)
        pid = subprocess.run(['systemctl', 'show', '-P', 'MainPID', unit], text=True, capture_output=True).stdout.strip()
        assert pid and pid != '0', (unit, pid)
        adj = int(open(f'/proc/{pid}/oom_score_adj').read())
        assert adj >= 0, f'daemon of {unit} (OOMScoreAdjust=-1000) kept oom_score_adj {adj}: its memory.max could not kill it'
    finally:
        subprocess.run(['sudo', '-n', 'systemctl', 'stop', unit], capture_output=True)
        subprocess.run(['sudo', '-n', 'systemctl', 'reset-failed', unit], capture_output=True)
    print(f'PASS: a daemon started with OOMScoreAdjust=-1000 runs with oom_score_adj {adj}', flush=True)


@scenario
@via_identical
@memory_max('512M')
def memory_runaway_capped(tmp):
    """Incident 2026-12-09: a daemon that allocates in a loop dies at the harness's MemoryMax; the harness names the
    scenario and the limit as a setup error; its RSS and the host's MemAvailable never move by more than the limit."""
    f = project_fixture(tmp, maintenance_every=1000)
    f.d.stop()
    limit = 512 << 20
    available = lambda: int(next(l for l in open('/proc/meminfo') if l.startswith('MemAvailable:')).split()[1]) << 10
    before, lowest, peak = available(), available(), 0
    f.d = Daemon(f.p, f.bs, env={'BUILD_SNAPSHOTTER_TEST_ALLOCATE': str(4 << 30)})
    # Started from an OOM-protected session (oom_score_adj -1000, the gate's) the daemon must still be killable.
    inherited = int(open('/proc/self/oom_score_adj').read())
    adj = int(open(f'/proc/{f.d.proc.pid}/oom_score_adj').read())
    assert adj >= 0, f'daemon oom_score_adj {adj} (harness {inherited}): its memory.max could not kill it'
    # The capped cgroup is the daemon's d-<n> (the daemon itself sits in d-<n>/daemon). Its memory.peak is what the
    # limit bounds; VmRSS also counts file pages charged to other cgroups (measured: 539992064 > 536870912).
    capped_cg = Path('/sys/fs/cgroup' + open(f'/proc/{f.d.proc.pid}/cgroup').read().strip().split('::')[-1])
    if capped_cg.name == 'daemon':
        capped_cg = capped_cg.parent
    deadline = time.monotonic() + 60
    while f.d.proc.poll() is None and time.monotonic() < deadline:
        lowest = min(lowest, available())
        try:
            peak = max(peak, int(next(l for l in open(f'/proc/{f.d.proc.pid}/status') if l.startswith('VmRSS:')).split()[1]) << 10)
        except (OSError, StopIteration):
            pass
        if 'test allocation done' in f.d.err.read_text():
            break
        time.sleep(0.05)
    code = f.d.proc.poll()
    charged = int((capped_cg / 'memory.peak').read_text())  # before memory_setup_error removes the cgroup
    error = memory_setup_error('memory_runaway_capped')
    assert code == -9, f'the daemon allocating 4 GiB was not killed at MemoryMax={MEMORY_MAX}: exit {code}, peak RSS {peak}'
    assert error and 'memory_runaway_capped' in error and '(MemoryMax=512M)' in error, error
    # memory.peak may record the one page whose charge failed and invoked the OOM killer (measured: limit + 4096).
    assert charged <= limit + os.sysconf('SC_PAGE_SIZE'), f'{capped_cg} memory.peak {charged} above the limit {limit} + one page'
    # Other processes on the host move MemAvailable too: allowed 1 GiB of noise beside the limit (4 GiB uncapped).
    assert before - lowest <= limit + (1 << 30), f'MemAvailable fell by {before - lowest} (limit {limit})'
    print(f'PASS: a daemon allocating 4 GiB (oom_score_adj {adj}, harness {inherited}) died by SIGKILL at MemoryMax=512M (cgroup memory.peak {charged}, peak RSS {peak}, MemAvailable fell by '
          f'{max(0, before - lowest)}); the harness reports: {error}', flush=True)


@scenario
@via_identical
def review_b9_mirror_fsync(tmp):
    """Durability: the submodule mirrors up creates have core.fsync=reference,loose-object,pack when created (not only after a
    maintenance period: reap_interval stays at its default)."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    mirrors = sorted((f.projects / 'sm.modules').rglob('*.git'))
    assert len(mirrors) == 2, mirrors
    for mirror in mirrors:
        assert f.git(mirror, 'config', '--get', 'core.fsync', check=False) == 'reference,loose-object,pack', mirror
    assert f.git(f.projects / 'sm.git', 'config', '--get', 'core.fsync') == 'reference,loose-object,pack'
    print('PASS: the canonical repository and both submodule mirrors up creates have core.fsync', flush=True)
    f.d.stop()


# ---------------------------------------------- refusal wording (I2, slice messages)
# Every refusal names the component that refused, the operation and the confirmed cause; it never
# guesses intent and never blames the caller. These four scenarios pin the wording, not what is
# accepted or refused.

def audit_refusals(f):
    """The daemon's refusal records (its audit log), oldest first."""
    return [r for r in f.p.records() if 'refused' in r.get('msg', '')]


def wait_refusal(f, count, what):
    wait_for(lambda: len(audit_refusals(f)) >= count, what, 15)
    return audit_refusals(f)


@scenario
@via_identical
def messages_request_line(tmp):
    """I2: a request line closed before it was complete and one longer than the limit are refused differently, with the bytes received."""
    import socket
    f = project_fixture(tmp)
    with open(os.devnull, 'r+b') as null:
        closed = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        closed.connect(str(f.d.control))
        socket.send_fds(closed, [b'{"argv": ["stat'], [null.fileno()] * 3)
        closed.shutdown(socket.SHUT_WR)
        reply_closed = closed.makefile().readline()
        closed.close()
        over = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        over.connect(str(f.d.control))
        socket.send_fds(over, [b' ' * ((64 << 10) + 1000)], [null.fileno()] * 3)
        reply_over = over.makefile().readline()
        over.close()
    closed_line = b'{"argv": ["stat'
    over_len = (64 << 10) + 1000
    closed_reply, over_reply = json.loads(reply_closed), json.loads(reply_over)
    assert closed_reply['exit'] == 2 and over_reply['exit'] == 2, (closed_reply, over_reply)
    assert f'closed after {len(closed_line)} bytes' in closed_reply['error'] and 'limit' in closed_reply['error'] and 'too long' not in closed_reply['error'], closed_reply
    assert 'too long' in over_reply['error'] and f'{over_len} bytes' in over_reply['error'] and 'closed' not in over_reply['error'], over_reply
    refused = wait_refusal(f, 2, 'the daemon did not log the refused request lines')
    logged = ' '.join(str(r.get('error', '')) for r in refused)
    assert f'closed after {len(closed_line)} bytes' in logged and f'{over_len} bytes' in logged, refused[-2:]
    print('PASS: a request line closed early and one over the limit are refused as different causes, each logging the bytes received', flush=True)
    f.d.stop()


@scenario
@via_identical
def auditbound_dstate_selftest(tmp):
    """H1/H2/H3/H9 and slice-auditbound: every read-only command answers within about one bound while its
    filesystem is really hung -- the state lives on a suspended dm device, where an open for writing sleeps
    in mnt_want_write, a wait SIGKILL does not end (the FS_READ_WRITE_PROBE hook picks that path, fsread.go,
    main.go and auditbound.go). Needs sudo for the devices only; every device and mount is named
    overlayfs-pipeline-selftest-*."""
    work = Path(tmp) / 'dstate'
    work.mkdir()
    bound, limit_ms = 2, 3500  # bound + 0.2 s two polls of the stuck check + slack
    dev, ldev = (f'overlayfs-pipeline-selftest-{n}-{os.getpid()}' for n in ('hy3r', 'ab'))
    mnt, lmnt, fmt = work / f'{dev}-mnt', work / f'{ldev}-mnt', work / 'fmt'
    loops, servers, checks = [], [], []
    base_env = {k: v for k, v in os.environ.items()
                if k not in ('BUILD_SNAPSHOTTER_CONTROL', 'BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE')}

    def sudo(*cmd, **kw):
        return subprocess.run(['sudo', '-n', *map(str, cmd)], capture_output=True, text=True, **kw)

    def check(name, ok, detail):
        checks.append((name, ok))
        print(f'{"PASS" if ok else "FAIL"}: {name}: {detail}', flush=True)

    def device(img, name, mountpoint):
        """A 64 MiB ext4 on a dm device over IMG, mounted at MOUNTPOINT and owned by this uid."""
        mountpoint.mkdir(exist_ok=True)
        subprocess.run(['truncate', '-s', '64M', str(img)], check=True)
        loop = sudo('losetup', '-f', '--show', img).stdout.strip()
        loops.append(loop)
        sectors = sudo('blockdev', '--getsz', loop).stdout.strip()
        assert sudo('dmsetup', 'create', name, input=f'0 {sectors} linear {loop} 0\n').returncode == 0, name
        assert sudo('mkfs.ext4', '-q', f'/dev/mapper/{name}').returncode == 0, name
        assert sudo('mount', f'/dev/mapper/{name}', mountpoint).returncode == 0, name
        assert sudo('chown', f'{os.getuid()}:{os.getgid()}', mountpoint).returncode == 0, name

    def resume(name):
        return lambda: sudo('dmsetup', 'resume', name)

    def bounded(out, err, unblock, *cmd, env=None):
        """CMD with its output in OUT/ERR, given 10 s: if it still runs, UNBLOCK it (a regression: the
        command hangs with the filesystem) so this never hangs; (rc, ms), rc 124 when found hanging."""
        start = time.monotonic()
        with open(out, 'wb') as o, open(err, 'wb') as e:
            proc = subprocess.Popen([str(c) for c in cmd], stdout=o, stderr=e, env=env or base_env)
        for _ in range(100):
            if proc.poll() is not None:
                break
            time.sleep(0.1)
        ms = int((time.monotonic() - start) * 1000)
        if proc.poll() is None:
            unblock()
            proc.wait()
            return 124, ms
        return proc.returncode, ms

    def uncache(root):
        """Drop every file's page cache (fadvise DONTNEED), so its next read goes to the suspended device."""
        for dirpath, _, filenames in os.walk(root):
            for name in filenames:
                try:
                    fd = os.open(os.path.join(dirpath, name), os.O_RDONLY)
                except OSError:
                    continue
                try:
                    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                finally:
                    os.close(fd)

    def helpers_in_d():
        """fs-read helpers of this uid with a thread in D state. A helper killed while a thread is stuck is a
        zombie leader whose environ, exe and cmdline are gone -- each read is separate, and the state file
        is what still answers (measured: threads Z and D, /proc/PID/environ raising ESRCH). Only the binary
        under test's processes count: another run of the suite may use a binary of the same name."""
        found = 0
        for pid in subprocess.run(['pgrep', '-u', str(os.getuid()), '-x', binary.name[:15]],
                                  capture_output=True, text=True).stdout.split():
            def read(path, encoding=None):
                try:
                    return Path(path).read_text(encoding=encoding) if encoding else Path(path).read_bytes()
                except OSError:
                    return None
            environ = read(f'/proc/{pid}/environ')
            status = read(f'/proc/{pid}/status', 'utf-8')
            try:
                exe = os.readlink(f'/proc/{pid}/exe')
            except OSError:
                exe = None  # a zombie: its exe link is gone, and its env and cmdline with it
            zombie = status is not None and any(l.startswith('State:') and l.split()[1] == 'Z'
                                                for l in status.splitlines())
            if exe is not None and not zombie and os.path.realpath(exe) != os.path.realpath(binary):
                continue
            if not zombie and (environ is None or b'BUILD_SNAPSHOTTER_FS_READ_HELPER=1' not in environ.split(b'\0')):
                continue
            try:
                tasks = os.listdir(f'/proc/{pid}/task')
            except OSError:
                continue
            for task in tasks:
                try:
                    state = open(f'/proc/{pid}/task/{task}/status').read().splitlines()
                    wchan = open(f'/proc/{pid}/task/{task}/wchan').read().strip()
                except OSError:
                    continue
                if any(l.startswith('State:') and l.split()[1] == 'D' for l in state):
                    with open(work / 'helpers.txt', 'a') as f:
                        f.write(f'pid {pid} task {task} D wchan={wchan}\n')
                    found += 1
                    break
        return found

    # The service's program: its commands (init, serve, daemon) are workspaced's (R3 split, 1a20cef),
    # and the client commands below answer "run workspace X" from a workspaced without a config. The
    # placeholders %(binary)s/%(program)s in this scenario's templates are filled with these two.
    engine = service_binary()
    # The client side of a request answers on the binary under test: workspaced names the other binary for
    # the commands that are now `workspace`'s without a config (R3 split, 1a20cef), so a request through
    # the control socket is issued by the user's program, as a human would run it.
    user = workspace_binary()

    def client_argv(name, *args):
        # ps, down and logs are still the container words of `workspace` (R3 milestone, unsplitClientCommands
        # in main.go): the service's forms of them are the binary under test's, through the socket.
        return [user, name, *args] if name not in ('ps', 'down', 'logs') else [binary, name, *args]

    def start_server(*args, err, env=None):
        with open(err, 'wb') as e:
            proc = subprocess.Popen([str(a) for a in (engine, *args)], stderr=e, env=env or base_env)
        servers.append(proc)
        return proc

    def wait_for_socket(path, seconds=10):
        for _ in range(int(seconds / 0.1)):
            if Path(path).exists():
                return True
            time.sleep(0.1)
        return False

    def cleanup():
        sudo('dmsetup', 'resume', dev)
        sudo('dmsetup', 'resume', ldev)
        for proc in servers:
            if proc.poll() is None:
                proc.terminate()
        for proc in servers:
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        for mountpoint in (mnt, lmnt):
            sudo('umount', mountpoint)
        for name in (dev, ldev):
            if sudo('dmsetup', 'remove', '--retry', name).returncode:
                # A process of another mount namespace that copied the mount keeps the device open.
                for info in Path('/proc').glob('[0-9]*/mountinfo'):
                    try:
                        text = info.read_text()
                    except OSError:
                        continue
                    if name in text:
                        print(f'cleanup: {name} still mounted in the namespace of pid {info.parent.name}', flush=True)
        for loop in loops:
            sudo('losetup', '-d', loop)

    def keep_fixture(reason):
        """Copy what a failure has to be read from -- the serve's and the daemon's logs, every command's
        stdout and stderr, the configs, the helpers' D-state trail and the audit daemon's log on its own
        device -- to <scratch>/dstate-fail/<timestamp>-<pid>/ (the scratch root is
        $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch, tests/scratch_paths.py; $BS_DISK_TMP when
        set), before the harness's guard removes the fixture. The devices are resumed first so the files on
        them can be read; the 64 MiB images stay behind (truncate makes them again). A FIFO
        (format_version) is not readable and is skipped."""
        sudo('dmsetup', 'resume', dev)
        sudo('dmsetup', 'resume', ldev)
        keep = scratch_paths.disk_tmp() / 'dstate-fail' / f'{time.strftime("%Y%m%dT%H%M%S")}-{os.getpid()}'
        keep.mkdir(parents=True, exist_ok=True)
        for found in sorted(work.rglob('*')):
            if not found.is_file() or found.suffix == '.img':
                continue
            target = keep / found.relative_to(work)
            target.parent.mkdir(parents=True, exist_ok=True)
            try:
                shutil.copy(found, target)
            except OSError as e:
                print(f'keep: {found} not copied: {e}', flush=True)
        (keep / 'reason.txt').write_text(f'{reason}\n')
        return keep

    def head_field(path):
        return next((l for l in Path(path).read_text().splitlines() if l.startswith('head=')), '')

    try:
        # --- direct, with a serve for the plugin socket
        device(work / f'{dev}.img', dev, mnt)
        c = work / 'c.json'
        good(subprocess.run([engine, 'init', '-config', c, '-root', work / 'root', '-socket', work / 'sock' / 's.sock',
                             '-state', mnt / 'state', '-view', work / 'view', '-request-timeout', str(bound),
                             '-readonly-plugin-timeout', '1', '-projects', mnt / 'projects', '-user-quota', 'off',
                             '-control', work / 'ctl.sock', '-read-only-clients', '1', '-max-clients-per-uid', '64'],
                            capture_output=True, text=True, env=base_env))
        (mnt / 'state' / 'head').write_text('seed\n')
        (mnt / 'projects').mkdir(parents=True, exist_ok=True)  # init made it
        (mnt / 'projects' / 'q.json').write_text('{}')  # a record the gate's load reads
        start_server('serve', '-config', c, err=work / 'serve.log')
        assert wait_for_socket(work / 'sock' / 's.sock', 5), 'serve did not bind'
        r = subprocess.run([engine, 'status', '-config', c], capture_output=True, text=True, env=base_env)
        check('warm', r.returncode == 0, f'status before the suspend exit={r.returncode}')
        subprocess.run(['sync', '-f', str(mnt)], check=True)
        uncache(mnt / 'state')
        (mnt / 'state' / 'format_version').read_text()  # cached: the hang is in status's own groups
        sudo('dmsetup', 'suspend', dev)
        # H3: without the write hook, status takes no write access anywhere: every helper it kills sleeps
        # killably and is gone 1 s later (an open for writing would sleep in mnt_want_write and stay).
        rc, ms = bounded(work / 'ro.out', work / 'ro.err', resume(dev), engine, 'status', '-config', c)
        time.sleep(1)
        left = helpers_in_d()
        check('readonly', rc == 0 and left == 0 and 'head=unknown' in (work / 'ro.out').read_text(),
              f'status exited {rc} after {ms} ms; helpers left in D: {left}')
        with_probe = dict(base_env, BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE='state')
        rc, ms = bounded(work / 'direct.out', work / 'direct.err', resume(dev), engine, 'status', '-config', c, env=with_probe)
        check('direct-exit', ms < limit_ms and rc == 0, f'status exited {rc} after {ms} ms with the device suspended (limit {limit_ms})')
        field = head_field(work / 'direct.out')
        check('direct-field', re.search(r'^head=unknown \(.*filesystem unresponsive: fs-read state', field) is not None, field[:150])
        time.sleep(1)
        hung = helpers_in_d()
        check('direct-real-hang', hung >= 1, f'fs-read helpers still in D state 1 s after their SIGKILL: {hung}')
        rc, ms = bounded(work / 'direct2.out', work / 'direct2.err', resume(dev), engine, 'status', '-config', c, env=with_probe)
        field = head_field(work / 'direct2.out')
        check('direct-one-in-flight', 'earlier command has not returned' in field and ms < limit_ms,
              f'second status exited {rc} after {ms} ms: {field[:140]}')
        sudo('dmsetup', 'resume', dev)
        time.sleep(0.5)
        gone = helpers_in_d()
        check('direct-helpers-gone', gone == 0, 'no fs-read helper left after the resume')
        servers[-1].terminate()
        servers[-1].wait()

        # --- through the daemon: every read-only command's helper opens a file for writing first (stuck
        # where SIGKILL does not reach once the filesystem is frozen).
        with_probe = dict(base_env, BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE='state,cmd-head,cmd-list,cmd-ps,'
                                                            'cmd-logs,cmd-config,cmd-explain')
        start_server('daemon', '-config', c, err=work / 'daemon.log', env=with_probe)
        through = dict(with_probe, BUILD_SNAPSHOTTER_CONTROL=str(work / 'ctl.sock'))
        # The daemon opens its control socket before its start has succeeded: until then every request
        # answers 75 "starting since ..."; wait for an answer, not only for the sockets.
        for _ in range(100):
            if (work / 'ctl.sock').exists() and (work / 'sock' / 's.sock').exists() and \
                    subprocess.run([user, 'status'], capture_output=True, env=through).returncode == 0:
                break
            time.sleep(0.1)
        r = subprocess.run([user, 'status'], capture_output=True, text=True, env=through)
        check('daemon-warm', r.returncode == 0, f'status through the daemon before the suspend (rc={r.returncode})')
        subprocess.run(['sync', '-f', str(mnt)], check=True)
        uncache(mnt / 'state')
        uncache(mnt / 'projects')
        (mnt / 'state' / 'format_version').read_text()  # cached: the hang is in status's own groups
        sudo('dmsetup', 'suspend', dev)
        for n in (1, 2, 3):
            rc, ms = bounded(work / f'daemon{n}.out', work / f'daemon{n}.err', resume(dev), user, 'status', env=through)
            check(f'daemon-exit-{n}', ms < limit_ms,
                  f'status {n} through the daemon exited {rc} after {ms} ms (one read-only slot; limit {limit_ms})')
        field = head_field(work / 'daemon3.out')
        check('daemon-one-in-flight', 'earlier command has not returned' in field, field[:160])
        in_d = helpers_in_d()
        check('daemon-helpers', in_d == 1, f'fs-read helpers in D state after 3 requests: {in_d} (one: the state group\'s, in flight)')
        # The other read-only commands, each through the daemon: refused with 75 naming the command within
        # its bound (list and ps: + the plugin deadline).
        for argv in (('head',), ('list',), ('ps',), ('logs',), ('config',), ('explain', '0123456789ab')):
            name = argv[0]
            limit = limit_ms + 1000 if name in ('list', 'ps') else limit_ms
            rc, ms = bounded(work / f'cmd-{name}.out', work / f'cmd-{name}.err', resume(dev), *client_argv(*argv), env=through)
            err = (work / f'cmd-{name}.err').read_text()
            unresponsive = f'filesystem unresponsive: {name} ('
            check(f'cmd-{name}', ms < limit and rc == 75 and unresponsive in err,
                  f'{" ".join(argv)} through the daemon exited {rc} after {ms} ms (limit {limit}): '
                  + next((l for l in err.splitlines() if unresponsive in l), '')[-110:])
        rc, ms = bounded(work / 'cmd-head2.out', work / 'cmd-head2.err', resume(dev), user, 'head', env=through)
        err = (work / 'cmd-head2.err').read_text()
        check('cmd-head-one-in-flight', ms < 1000 and rc == 75 and 'earlier command has not returned' in err,
              f'second head exited {rc} after {ms} ms')
        # The runtime gate (H6): a folder create of project q, whose record the gate cannot read.
        rc, ms = bounded(work / 'gate.out', work / 'gate.err', resume(dev), user, 'folder', 'create', '--project', 'q', env=through)
        err = (work / 'gate.err').read_text()
        check('gate', ms < limit_ms and rc == 75 and 'runtime gate of project q' in err,
              f'folder create --project q exited {rc} after {ms} ms: '
              + next((l for l in err.splitlines() if 'runtime gate' in l), '')[-140:])
        sudo('dmsetup', 'resume', dev)
        servers[-1].terminate()
        servers[-1].wait()

        # --- audit (slice-auditbound): the LOG filesystem frozen, the state healthy. The daemon logs to
        # LMNT/log/audit.jsonl on its own suspended dm device; its audit-append helper opens a file for
        # writing there first, which on the frozen filesystem sleeps where SIGKILL does not reach. A client
        # request through this daemon must still answer within about one bound, and status must show the
        # drop counter.
        a = work / 'audit'
        a.mkdir()
        lmnt.mkdir()
        device(work / f'{ldev}.img', ldev, lmnt)
        ac = a / 'c.json'
        good(subprocess.run([engine, 'init', '-config', ac, '-root', a / 'root', '-socket', a / 'sock' / 's.sock',
                             '-state', a / 'state', '-view', a / 'view', '-request-timeout', str(bound),
                             '-user-quota', 'off', '-control', a / 'ctl.sock', '-log-file', lmnt / 'log' / 'audit.jsonl'],
                            capture_output=True, text=True, env=base_env))
        (a / 'state' / 'head').write_text('seed\n')
        audit_env = dict(base_env, BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE='audit-append')
        start_server('daemon', '-config', ac, err=a / 'daemon.log', env=audit_env)
        through_audit = dict(audit_env, BUILD_SNAPSHOTTER_CONTROL=str(a / 'ctl.sock'))
        for _ in range(100):
            if (a / 'ctl.sock').exists() and 'daemon listening' in (a / 'daemon.log').read_text():
                break
            time.sleep(0.1)
        r = subprocess.run([user, 'status'], capture_output=True, text=True, env=through_audit)
        check('audit-warm', r.returncode == 0, f'status through the audit daemon before the suspend exit={r.returncode}')
        check('audit-counter-zero', 'audit_records_dropped=0' in r.stdout,
              'status shows audit_records_dropped=0 before the suspend: ' + next((l for l in r.stdout.splitlines() if l.startswith('audit_records_dropped')), ''))
        subprocess.run(['sync', '-f', str(lmnt)], check=True)
        uncache(lmnt)
        uncache(a)
        sudo('dmsetup', 'suspend', ldev)
        rc, ms = bounded(a / 'req.out', a / 'req.err', resume(ldev), user, 'head', env=through_audit)
        check('audit-request', ms < limit_ms and rc == 0 and (a / 'req.out').read_text().startswith('seed'),
              f'head through the daemon with the log frozen exited {rc} after {ms} ms (limit {limit_ms}): '
              + (a / 'req.err').read_text()[:120])
        # The first status can race the first bounded helper (still within its bound, its drop not yet
        # counted); poll until the counter is non-zero (every run bounded).
        drops = None
        for _ in range(30):
            rc, ms = bounded(a / 'st.out', a / 'st.err', resume(ldev), user, 'status', env=through_audit)
            drops = next((l.split('=', 1)[1] for l in (a / 'st.out').read_text().splitlines()
                          if l.startswith('audit_records_dropped=')), None)
            if drops is not None and drops.isdigit() and int(drops) >= 1:
                break
            time.sleep(0.2)
        check('audit-drop-counted', drops is not None and drops.isdigit() and int(drops) >= 1,
              f'status with the log frozen: audit_records_dropped={drops or "none"} (want >= 1), last exited {rc} after {ms} ms')
        sudo('dmsetup', 'resume', ldev)
        servers[-1].terminate()
        servers[-1].wait()

        # --- format_version a FIFO (no device)
        good(subprocess.run([engine, 'init', '-config', fmt / 'c.json', '-root', fmt / 'root', '-socket', fmt / 'sock' / 's.sock',
                             '-state', fmt / 'state', '-view', fmt / 'view', '-request-timeout', str(bound),
                             '-user-quota', 'off'], capture_output=True, text=True, env=base_env))
        (fmt / 'state' / 'format_version').unlink(missing_ok=True)
        os.mkfifo(fmt / 'state' / 'format_version')
        rc, ms = bounded(fmt / 'out', fmt / 'err', lambda: open(fmt / 'state' / 'format_version', 'w').close(),
                         engine, 'status', '-config', fmt / 'c.json')
        check('format-exit', ms < limit_ms and rc == 75,
              f'status exited {rc} after {ms} ms with format_version a FIFO: '
              + next((l for l in (fmt / 'out').read_text().splitlines() if 'state_format_error=' in l), '')[:120])
    finally:
        # A failure has to stay readable after the harness's guard has removed the fixture: one run on
        # 2026-12-11 failed 8 daemon-phase checks with empty output files and left nothing to read.
        try:
            bad = [name for name, ok in checks if not ok]
            if bad or sys.exc_info()[0] is not None:
                print(f'KEPT: {keep_fixture("failed checks: " + (", ".join(bad) or repr(sys.exc_info()[1])))}',
                      flush=True)
        finally:
            cleanup()
    passed = sum(1 for _, ok in checks if ok)
    print(f'auditbound_dstate_selftest: total={len(checks)} passed={passed} failed={len(checks) - passed}'
          + ''.join(f' fail{i + 1}={n}' for i, (n, ok) in enumerate(checks) if not ok), flush=True)
    assert len(checks) == 26, [n for n, _ in checks]
    assert passed == len(checks), [n for n, ok in checks if not ok]


# Fixtures are directories this harness creates and must reclaim (engine goal
# B6): fixtures whose owner is gone (a run killed outright) are swept first.
swept_dirs, swept_mounts = fixture_sweep(f'{TEST_ROOT}/bs-*')
if swept_dirs:
    print(f'swept_fixtures={swept_dirs} swept_mounts={swept_mounts}', flush=True)
failed = []
leaked_total = 0
selected = [fn for fn in scenarios if not only or fn.__name__ == only]
skipped = []
if via_daemon:
    skipped = [fn.__name__ for fn in selected if getattr(fn, 'via_identical', False)]
    for name in skipped:
        print(f'SKIP: {name}: --via-daemon changes nothing in it (@via_identical); its direct run covers it', flush=True)
    selected = [fn for fn in selected if not getattr(fn, 'via_identical', False)]
for fn in selected:
    tmp = tempfile.mkdtemp(prefix='bs-', dir=TEST_ROOT)
    with open(os.path.join(tmp, '.owner'), 'w') as fh:
        json.dump({'pid': os.getpid(), 'start': fixture_start_time(os.getpid()),
                   'suite': os.environ.get('BS_SUITE_ID', '')}, fh)
    # The guard cleans the fixture when this process ends, even by SIGKILL.
    guard = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), '-guard', tmp],
                             stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             start_new_session=True)
    if True:
        started = time.monotonic()
        os.umask(HARNESS_UMASK)
        MEMORY_MAX = getattr(fn, 'memory_max', None) or os.environ.get('BS_TEST_MEMORY_MAX', '8G')
        if HARNESS_TREE is not None:
            limit_cgroup(HARNESS_TREE / 'harness')
        try:
            via_before = (len(routed), len(daemon_starts))
            fn(tmp)
            if via_daemon and (len(routed), len(daemon_starts)) == via_before:
                raise AssertionError(f'--via-daemon: {fn.__name__} routed no client call and started no Pipeline server '
                                     'as `daemon`, so this pass ran it exactly as the direct pass; route its client '
                                     'calls through Pipeline.cli or mark it @via_identical')
        except Exception:
            traceback.print_exc()
            failed.append(fn.__name__)
            # INTEGRATION_KEEP=DIR keeps a failed scenario's audit log and server output for diagnosis.
            if os.environ.get('INTEGRATION_KEEP'):
                keep = Path(os.environ['INTEGRATION_KEEP']) / f'{fn.__name__}-{os.getpid()}'
                keep.mkdir(parents=True, exist_ok=True)
                for found in list(Path(tmp).glob('log/audit.jsonl*')) + list(Path(tmp).glob('*.err')):
                    shutil.copy(found, keep / found.name)
        finally:
            for server in servers:
                if server.poll() is None:
                    server.terminate()
                    server.wait()
            servers.clear()
            oom = memory_setup_error(fn.__name__)
            if oom:
                print(oom, flush=True)
                if fn.__name__ not in failed:
                    failed.append(fn.__name__)
            # What the scenario's own teardown left mounted: a leak (B6).
            leaked = fixture_mounts_under(tmp)
            if leaked:
                print(f'LEAK: {fn.__name__} left {len(leaked)} mounts, e.g. {leaked[:3]}', flush=True)
                leaked_total += len(leaked)
            fixture_cleanup(tmp)
            guard.stdin.close()
            guard.wait()
        print(f'-- {fn.__name__}: {"FAIL" if fn.__name__ in failed else "ok"} {time.monotonic() - started:.1f}s', flush=True)
if via_daemon:
    print(f'via-daemon: {len(routed)} CLI calls went through the control socket, {len(daemon_starts)} Pipeline '
          f'servers ran as daemon, skipped={len(skipped)}', flush=True)
print(f'leaked_mounts={leaked_total}', flush=True)
if leaked_total:
    failed.append('leaked_mounts')
print(f'total={len(selected)} passed={len(selected) - len(failed)} failed={len(failed)}'
      + (f' skipped={len(skipped)}' if skipped else '')
      + ''.join(f' fail{i + 1}={name}' for i, name in enumerate(failed)))
sys.exit(1 if failed else 0)
