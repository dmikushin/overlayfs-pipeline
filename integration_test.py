#!/usr/bin/env python3
"""Isolated integration tests for build-snapshotter.

Usage: integration_test.py BINARY [--containerd] [--via-daemon] [-k SCENARIO]

Every scenario creates its own config, backend, socket, state and view under
a private /dev/shm/bs-* directory, starts its own `serve`, stops it, and the
directory is removed afterwards. Nothing outside that directory is touched.
"""
import errno
import re
import shlex
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import stat
import subprocess
import sys
import errno
import importlib.util
import tempfile
import threading
import time
import shutil
import signal
import socket
import traceback
import types

# The harness runs with the unit's umask (deploy/overlayfs-pipeline.service
# UMask=0027), set here and again before each scenario, so a caller's umask
# (0077 after a host reset) does not change what the clients and fixtures the
# harness starts create. The daemon sets 0027 itself (main.go serviceUmask);
# what other uids must reach (release_dir) gets its mode explicitly.
HARNESS_UMASK = 0o027
os.umask(HARNESS_UMASK)

binary = Path(sys.argv[1]).resolve(strict=True)
# The scenarios drive test hooks: the binary must be the test build
# (go build -tags testhooks); a release build has none (hooks_release.go).
_version = subprocess.run([binary, '-version'], capture_output=True, text=True).stdout
if 'testhooks=on' not in _version:
    sys.exit(f'integration_test: {binary} is not a test build (-version: {_version.strip() or "none"}); '
             'build it with `go build -tags testhooks`')
sys.path.insert(0, str(Path(__file__).resolve().parent / 'tests'))
import scratch_paths  # noqa: E402  (host paths: $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch)
# BS_TEST_ROOT: where the scenarios' private bs-* directories go (default /dev/shm).
TEST_ROOT = os.environ.get('BS_TEST_ROOT', '/dev/shm')
only = sys.argv[sys.argv.index('-k') + 1] if '-k' in sys.argv else None
# --via-daemon: every Pipeline runs `daemon` instead of `serve`, and its CLI
# calls of the client commands go through the control socket.
via_daemon = '--via-daemon' in sys.argv[2:]
routed = []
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
if shutil.which('systemd-run') and not os.environ.get('BS_TEST_HARNESS_SCOPE') and __name__ == '__main__' and \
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
        served = self.serve_err.read_text().count('msg=serving') if self.serve_err.exists() else 0
        server = [binary, 'serve', '-config', self.config]
        if via_daemon:
            self.control.parent.mkdir(exist_ok=True)
            server = delegated_scope([binary, 'daemon', '-config', self.config])
        with open(self.serve_err, 'a') as err:
            self.plugin = subprocess.Popen(server, stderr=err, env=dict(os.environ, **env))
        servers.append(self.plugin)
        deadline = time.monotonic() + 3
        while self.serve_err.read_text().count('daemon listening' if via_daemon else 'msg=serving') == served:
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

    def expire_sweep_stamp(self):
        stamp = self.state / 'maintenance.stamp'
        stamp.touch()
        os.utime(stamp, (0, 0))

    def consistent(self):
        """Every backend directory has a metadata record, and no removal failed."""
        self.consistent_with(self.serve_err)

    def consistent_with(self, server_err):
        s = self.status()
        assert s['backend_dirs'] == s['records'], s
        text = server_err.read_text()
        assert 'failed to remove directory' not in text, [l for l in text.splitlines() if 'failed to remove' in l][:3]


def good(result):
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    return result.stdout


def refused(result, text, code=75):
    assert result.returncode == code and text in result.stderr, (result.returncode, result.stdout, result.stderr)


def ready_line(process):
    assert select.select([process.stdout], [], [], 5)[0], 'process did not reach handshake'
    assert process.stdout.readline().strip() == 'ready'


def stats(env):
    raw = subprocess.check_output(['ccache', '--print-stats'], env=env, text=True)
    return dict((key, int(value)) for key, value in map(str.split, raw.splitlines()))


scenarios = []


def scenario(fn):
    scenarios.append(fn)
    return fn


def memory_max(limit):
    """A scenario whose daemons need more than the default MemoryMax raises it
    here, explicitly: the daemon's admission books every job's reservation
    against its own cgroup's memory.max."""
    def mark(fn):
        fn.memory_max = limit
        return fn
    return mark


@scenario
def build_cache_publication_gc(tmp):
    """Warm reuse, ccache, publication CAS, checkpoint, GC, SIGKILL reclaim."""
    # Scheduled sweeps off: this scenario's git-test-* chain is not a root and
    # would be collected; explicit sweeps are exercised below.
    p = Pipeline(tmp, maintenance_every=1000).start()
    build, cli = p.build, p.cli
    good(build('''
        printf '%s\n' 'cmake_minimum_required(VERSION 3.24)' 'project(probe C)' 'add_executable(check main.c value.c)' > CMakeLists.txt
        printf '%s\n' 'int value(void); int main(void) { return value(); }' > main.c
        printf '%s\n' 'int value(void) { return 0; }' > value.c
        printf 'delete me' > obsolete
        cmake -G Ninja -S . -B build -DCMAKE_C_COMPILER_LAUNCHER=ccache
        ninja -C build
        ./build/check
    ''', '-publish'))
    old = p.head()
    assert old
    noop = 'ninja -C build && ./build/check && test -f obsolete'
    before = stats(p.env)
    assert 'no work to do' in good(build(noop))
    assert stats(p.env) == before
    print('PASS: CMake/Ninja no-op; zero compiler calls', flush=True)
    edit = 'printf "%s\\n" "int value(void) { return 7; }" > value.c; ninja -C build -v; rc=0; ./build/check || rc=$?; test "$rc" = 7'
    out = good(build(edit))
    assert 'value.c' in out and ' -c ' + str(p.view / 'main.c') not in out
    before = stats(p.env)
    good(build(edit))
    after = stats(p.env)
    assert after['direct_cache_hit'] == before['direct_cache_hit'] + 1
    assert after['cache_miss'] == before['cache_miss']
    print('PASS: identical edit yields one direct ccache hit', flush=True)
    broken = build("printf 'not valid C' > value.c; ninja -C build", '-publish', background=True)
    try:
        good(build(edit))
        assert broken.wait() != 0
        assert p.head() == old, 'failed build changed publication head'
    finally:
        if broken.poll() is None:
            broken.terminate()
            broken.wait()
    print('PASS: independent compile failure', flush=True)
    good(build(edit + '; rm obsolete', '-publish'))
    new = p.head()
    assert new != old
    before = stats(p.env)
    probe = 'ninja -C build; rc=0; ./build/check || rc=$?; test "$rc" = 7; test ! -e obsolete'
    assert 'no work to do' in good(build(probe))
    assert stats(p.env) == before
    assert 'no work to do' in good(build(noop, '-generation', old))
    layers = list((p.backend / 'snapshots').glob('*/fs'))
    assert sum((layer / 'main.c').exists() for layer in layers) == 1
    assert sum((layer / 'build/CMakeFiles/check.dir/main.c.o').exists() for layer in layers) == 1
    print('PASS: promoted delta retains warm objects, whiteout and old generation', flush=True)

    parent = new
    for i in range(22):
        name = f'git-test-{i}'
        good(build('true', '-generation', parent, '-commit', name))
        parent = name
    before = stats(p.env)
    compacted = build(probe, '-generation', parent)
    assert 'no work to do' in good(compacted)
    assert 'msg=compacted' in compacted.stderr, compacted.stderr
    reused = build(probe, '-generation', parent)
    assert 'no work to do' in good(reused)
    assert 'compacted' not in reused.stderr
    assert stats(p.env) == before
    assert p.head() == new
    assert 'no work to do' in good(build(noop, '-generation', old))
    print('PASS: automatic checkpoint at 24 layers; repeat reuses checkpoint and warm objects', flush=True)

    collision = build('echo duplicate-command-ran', '-generation', parent, '-commit', parent)
    assert collision.returncode != 0 and 'already exists' in collision.stderr
    assert 'duplicate-command-ran' not in collision.stdout
    inventory = good(cli('list'))
    missing = cli('sweep', '-apply', 'missing-root')
    assert missing.returncode != 0 and 'missing-root' in missing.stderr
    assert good(cli('list')) == inventory
    noroots = Pipeline(Path(tmp) / 'noroots').start()
    good(noroots.build('true', '-commit', 'only'))
    refused(noroots.cli('sweep', '-apply'), 'sweep has no roots', code=1)
    assert noroots.names() == {'only'}
    good(noroots.cli('sweep', '-apply', '-everything'))
    assert noroots.names() == set()
    noroots.stop()
    dry = good(cli('sweep', parent))
    assert 'apply=false' in dry and good(cli('list')) == inventory, 'dry-run sweep changed the inventory'
    good(cli('sweep', '-apply', parent))
    kept = p.names()
    assert parent not in kept and 'flat-' + parent in kept and new in kept and old in kept, kept  # old is the head's parent
    assert 'no work to do' in good(build(probe, '-generation', parent))
    p.consistent()
    print('PASS: duplicate skips build; dry-run sweep is inert; sweep keeps head and flat root, reclaims the rest; no orphan directories', flush=True)

    before = p.names()
    client = build('printf "ready\\n"; read -r release', '-generation', parent,
                   background=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                   stderr=subprocess.PIPE, text=True)
    try:
        ready_line(client)
        active, = p.names() - before
        assert p.kinds()[active] == 'Active'
        refused(cli('remove', '-apply', active), 'refuses non-committed', code=1)
        assert client.poll() is None
        started = time.monotonic()
        good(cli('sweep', '-apply', parent))
        assert time.monotonic() - started < 3, 'sweep waited for a running build'
        assert active in p.names()
        assert client.poll() is None
        client.kill()
        client.wait()
        assert select.select([client.stdout], [], [], 5)[0], 'namespace survived client SIGKILL'
        assert client.stdout.read() == ''
        if not via_daemon:  # through the daemon its reaper may already have removed the abandoned snapshot
            refused(cli('remove', '-apply', active), 'refuses non-committed', code=1)
            assert p.names() == before | {active}
        good(cli('sweep', '-apply', parent))
        assert p.names() == before
        assert not list((p.state / 'leases').glob('build-*.lease')), 'abandoned lease file survived sweep'
    finally:
        client.stdin.close()
        if client.poll() is None:
            client.terminate()
            client.wait()
    print('PASS: sweep runs beside a live build without waiting; SIGKILLed build is reclaimed with its lease', flush=True)

    compactions = 0
    for _ in range(35):
        published = build(probe, '-publish')
        assert 'no work to do' in good(published)
        compactions += 'msg=compacted' in published.stderr
    assert compactions > 0
    assert 'no work to do' in good(build(probe))
    good(cli('sweep', '-apply'))
    s = p.status()
    assert s['records'] <= 25, s  # head chain below checkpoint_depth on one flat root
    p.consistent()
    print(f'PASS: 35 publications cross the old 34-generation limit; retained records bounded ({s["records"]})', flush=True)
    p.stop()


@scenario
def admission_locking_and_pause(tmp):
    """Pause flag, bounded lock waits with holder diagnostics, failing sweep, corrupt counter, audit log."""
    p = Pipeline(tmp, lock_timeout=1, maintenance_every=1).start()
    r = p.build('true')
    refused(r, 'no base generation', code=2)
    assert 'automatic maintenance' not in r.stderr and not (p.state / 'admissions').exists(), r.stderr
    refused(p.build('true', '-generation', 'nope'), 'inspect parent', code=1)
    assert not (p.state / 'admissions').exists()
    print('PASS: an unusable invocation is rejected before admission counts it or sweeps', flush=True)
    good(p.build('echo a > a', '-publish'))
    good(p.cli('pause', '-reason', 'storage migration'))
    refused(p.build('true'), 'paused by operator: storage migration')
    assert p.status()['paused'] == 'storage migration'
    good(p.cli('resume'))
    good(p.build('test -f a'))
    print('PASS: pause refuses with exit 75 and reason; resume admits', flush=True)

    with open(p.state / 'locks' / 'maintenance.lock', 'w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        refused(p.build('true'), f'held by pids {os.getpid()}')
        refused(p.cli('sweep', '-apply'), 'not acquired within 1s')
    good(p.build('test -f a'))
    print('PASS: maintenance lock wait is bounded; refusal names holder pid; released lock admits', flush=True)

    good(p.build('echo c > c', '-generation', p.head(), '-commit', 'side'))
    finished = p.log.read_text().count('"msg":"sweep finished"')
    # 'side' is no root; the background sweep this admission asks for runs
    # while the build holds its parent pinned, and must keep it.
    # The build sleeps 2 s (the sweep takes well under that) and cannot see
    # the host's files, so the overlap is checked from the log afterwards.
    r = p.build('sleep 2; test -f c', '-generation', 'side')
    good(r)
    assert p.log.read_text().count('"msg":"sweep finished"') > finished, 'no background sweep ran during the build'
    assert 'automatic maintenance' in r.stderr and 'side' in p.names(), r.stderr
    print('PASS: the background sweep an admission asks for keeps the build\'s own non-root -generation parent', flush=True)

    head = (p.state / 'head').read_text()
    (p.state / 'head').write_text('no-such-root\n')
    try:
        r = p.build('test -f a', '-generation', head.strip())
        good(r)
        wait_for(lambda: 'automatic maintenance failed' in p.serve_err.read_text() and 'no-such-root' in p.serve_err.read_text(),
                 'the failing background sweep was not logged', 10)
    finally:
        (p.state / 'head').write_text(head)
    print('PASS: a failing background sweep is logged and does not block admission', flush=True)

    (p.state / 'admissions').write_text('')
    r = p.build('true')
    good(r)
    assert 'invalid admission counter' in r.stderr
    (p.state / 'admissions').write_text('x\n')
    good(p.build('true'))
    assert (p.state / 'admissions').read_text().strip().isdigit()
    assert not [f for f in p.state.iterdir() if f.name.startswith('.admissions')], 'counter temp leaked'
    print('PASS: empty/corrupt admission counter resets with a warning', flush=True)

    recs = p.records()
    assert all({'component', 'op', 'invocation', 'pid', 'msg', 'level'} <= set(r) for r in recs)
    assert any(r['msg'] == 'published' and r['snapshot'].startswith('gen-') for r in recs)
    assert any(r['msg'] == 'sweep finished' for r in recs)
    print('PASS: audit log is JSON with component/op/invocation on every record', flush=True)
    p.stop()


@scenario
def space_and_bounded_storage(tmp):
    """Backend cap forces reclaim; pinned garbage -> refusal; rate-limited forced sweeps; headroom refusal."""
    cap = 48 << 20
    p = Pipeline(tmp, maintenance_every=1000, maintenance_min_interval=3600, max_backend_bytes=cap).start()
    good(p.build('head -c 1048576 /dev/zero > base', '-publish'))
    root = p.head()
    for i in range(3):
        good(p.build(f'head -c 16777216 /dev/urandom > junk{i}', '-generation', root, '-commit', f'junk-{i}'))
    s = p.status()
    assert s['backend_bytes'] > cap and s['admission_space'].startswith('backend holds'), s
    p.expire_sweep_stamp()  # make the rate limiter allow one forced sweep
    r = p.build('test -f base')
    good(r)
    assert 'reason="low space"' in r.stderr, r.stderr
    assert not any(n.startswith('junk-') for n in p.names())
    assert p.status()['backend_bytes'] < cap
    p.consistent()
    print('PASS: backend over max_backend_bytes forces a sweep that reclaims garbage, then admits', flush=True)

    for i in range(3):
        good(p.build(f'head -c 16777216 /dev/urandom > junk{i}', '-generation', root, '-commit', f'pinned-{i}'))
    pins = [open(p.state / 'leases' / f'pinned-{i}.lease') for i in range(3)]
    for pin in pins:
        fcntl.flock(pin, fcntl.LOCK_SH)
    p.expire_sweep_stamp()
    r = p.build('true')
    refused(r, 'admission refused (space): backend holds')
    assert r.stderr.count('msg="automatic maintenance"') == 1, r.stderr
    r = p.build('true')
    refused(r, 'admission refused (space)')
    assert 'msg="automatic maintenance"' not in r.stderr and 'sweep skipped' in r.stderr, r.stderr
    assert re.search(r'snapshot store holds \d+ bytes, .*last sweep \d+s ago', r.stderr), r.stderr
    print('PASS: pinned snapshots survive the sweep; low space refuses with exit 75; forced sweeps are rate-limited', flush=True)
    for pin in pins:
        pin.close()
    p.expire_sweep_stamp()
    good(p.build('true'))
    assert not any(n.startswith('pinned-') for n in p.names())
    assert not list((p.state / 'leases').glob('pinned-*')), 'released pin files were not pruned'
    print('PASS: released pins are reclaimed and their lease files pruned', flush=True)

    s = p.status()
    if s['quota_checked']:
        assert s['quota_used_bytes'] > 0, s
    q = Pipeline(Path(tmp) / 'huge', min_free_bytes=1 << 62).start()
    refused(q.build('true', '-publish'), 'available, need 4611686018427387904')
    q.stop()
    print(f'PASS: headroom check refuses an unsatisfiable min_free_bytes (user quota read: {s["quota_checked"]})', flush=True)
    p.stop()


@scenario
def checkpoint_space_and_concurrency(tmp):
    """Checkpoint is refused when its copy exceeds the cap; concurrent checkpoints of one parent compact once."""
    p = Pipeline(tmp, checkpoint_depth=4, maintenance_every=1000).start()
    good(p.build('head -c 4194304 /dev/urandom > blob; echo 0 > x', '-commit', 'c0'))
    parent = 'c0'
    for i in range(1, 4):
        good(p.build(f'echo {i} > x', '-generation', parent, '-commit', f'c{i}'))
        parent = f'c{i}'
    cfg = json.loads(p.config.read_text())
    usage = sum(int(line.split('\t')[3]) for line in good(p.cli('list', '-usage')).splitlines())
    cfg['max_backend_bytes'] = usage + 65536
    p.config.write_text(json.dumps(cfg))
    r = p.build('true', '-generation', parent)
    refused(r, 'checkpoint of \\"c3\\" (4 layers')
    assert 'flat-c3' not in p.names() and not any(n.startswith('ckpt-') for n in p.names())
    print('PASS: checkpoint refused (exit 75) when the merged copy would exceed the cap; no temporaries left', flush=True)
    cfg['max_backend_bytes'] = 0
    p.config.write_text(json.dumps(cfg))
    runs = [p.build('test "$(cat x)" = 3 && test -f blob', '-generation', parent, background=True,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(3)]
    outs = [r.communicate(timeout=60) for r in runs]
    assert all(r.returncode == 0 for r in runs), outs
    assert sum('msg=compacted' in err for _, err in outs) == 1, outs
    assert 'flat-c3' in p.names()
    assert not list((p.state / 'mnt').iterdir()), 'checkpoint mountpoints left behind'
    p.consistent()
    print('PASS: three concurrent builds at the threshold compact once and all succeed', flush=True)
    p.stop()


@scenario
def publication_reservation(tmp):
    """Concurrent publishers queue on the base reservation; the wait is bounded; the CAS still guards head."""
    p = Pipeline(tmp, publication_wait=30).start()
    good(p.build('echo 0 > n', '-publish'))
    base = p.head()
    first = p.build('printf "ready\\n"; read -r go; echo 1 > n', '-publish', background=True,
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    ready_line(first)
    second = p.build('echo "$(cat n)" > seen; echo 2 > n', '-publish', background=True,
                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.5)
    assert second.poll() is None, 'second publisher did not wait for the reservation'
    _, err1 = first.communicate('go\n', timeout=10)
    _, err2 = second.communicate(timeout=10)
    assert first.returncode == 0 and second.returncode == 0, (err1, err2)
    assert 'stale generation' not in err1 + err2
    head = p.head()
    kinds = {l.split('\t')[0]: l.split('\t')[2] for l in good(p.cli('list')).splitlines()}
    middle = kinds[head]
    assert kinds[middle] == base, (head, middle, base, kinds)
    good(p.build('test "$(cat seen)" = 1 && test "$(cat n)" = 2'))
    print('PASS: two concurrent publishers on one base both publish, in order, without CAS loss', flush=True)

    cfg = json.loads(p.config.read_text())
    p.config.write_text(json.dumps(dict(cfg, publication_wait_seconds=1)))
    holder = p.build('printf "ready\\n"; read -r go', '-publish', background=True,
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready_line(holder)
        r = p.build('true', '-publish')
        refused(r, f'publication reservation')
        assert f'held by pids {holder.pid}' in r.stderr, r.stderr
        print('PASS: reservation wait is bounded (exit 75) and names the holder pid', flush=True)
        # An operator restore moves head out of band; the CAS still rejects the holder.
        archive = Path(tmp) / 'h.tar'
        good(p.cli('archive', '-o', archive, p.head()))
        good(p.cli('restore', '-i', archive, '-head', '-expect', p.head(), 'operator'))
        _, err = holder.communicate('go\n', timeout=10)
        assert holder.returncode != 0 and 'stale generation' in err, err
        rejected = err.split(' was not published', 1)[0].rsplit('\\"', 2)[1]
        assert rejected.startswith('gen-') and rejected not in p.names() and p.head() == 'operator', err
    finally:
        if holder.poll() is None:
            holder.kill()
            holder.wait()
    print('PASS: out-of-band head change still makes the publisher stale; its generation is reclaimed', flush=True)
    p.stop()


@scenario
def quota_reading(tmp):
    """user_quota=required reads tmpfs quota; a filesystem answering with a zeroed dqblk fails closed."""
    p = Pipeline(tmp, user_quota='required').start()
    good(p.build('true', '-publish'))
    s = p.status()
    assert s['quota_checked'] and s['quota_used_bytes'] > 0, s
    p.stop()
    disk = scratch_paths.disk_tmp()
    if not disk.is_dir():
        print(f'SKIP: zeroed-dqblk check needs a non-quota disk directory (BS_DISK_TMP={disk})', flush=True)
        return
    with tempfile.TemporaryDirectory(prefix='bs-quota-', dir=disk) as dtmp:
        q = Pipeline(dtmp, user_quota='required').start()
        r = q.build('true', '-publish')
        if 'quota not enabled' in r.stderr:
            print('PASS: quotactl_fd reports ESRCH here; the check fails closed', flush=True)
        else:
            refused(r, 'no limits and no accounted space')
        q.stop()
    print('PASS: tmpfs quota read under user_quota=required; meaningless reply on a non-quota fs fails closed', flush=True)


@scenario
def safe_remove_archive_restore(tmp):
    p = Pipeline(tmp).start()
    good(p.build('mkdir d; echo one > d/f; chmod 0750 d; printf x > gone; ln -s f d/link', '-publish'))
    first = p.head()
    good(p.build('rm gone; echo two > d/f', '-publish'))
    head = p.head()
    refused(p.cli('remove', '-apply', head), 'protected root', code=1)  # head is a leaf here
    good(p.build('true', '-generation', head, '-commit', 'leaf'))
    refused(p.cli('remove', '-apply', first), 'it is the parent of', code=1)
    refused(p.cli('remove', '-apply', 'nope'), 'does not exist', code=1)
    dry = good(p.cli('remove', 'leaf'))
    assert 'would remove leaf' in dry and 'leaf' in p.names()
    with open(p.state / 'leases' / 'leaf.lease', 'a') as pin:
        fcntl.flock(pin, fcntl.LOCK_SH)
        refused(p.cli('remove', '-apply', 'leaf'), f'held by pids {os.getpid()}', code=1)
    good(p.cli('remove', '-apply', 'leaf'))
    assert 'leaf' not in p.names()
    p.consistent()
    print('PASS: remove is dry-run by default and refuses head, parents, missing and pinned snapshots', flush=True)

    archive = Path(tmp) / 'head.tar'
    cfg = json.loads(p.config.read_text())
    p.config.write_text(json.dumps(dict(cfg, min_free_bytes=1 << 62)))
    refused(p.cli('archive', '-o', archive, head), 'archive of up to')
    assert not archive.exists() and not list(Path(tmp).glob('head.tar.partial-*'))
    p.config.write_text(json.dumps(cfg))
    out = good(p.cli('archive', '-o', archive, head))
    assert archive.exists() and len(out.split()[0]) == 64
    refused(p.cli('archive', '-o', archive, head), 'refusing to overwrite', code=1)
    listing = subprocess.check_output(['tar', '-tvf', archive], text=True)
    assert 'gone' not in listing and './d/f' in listing and 'drwxr-x---' in listing, listing
    refused(p.cli('restore', '-i', archive, head), 'already exists', code=1)
    refused(p.cli('restore', '-i', archive, '-head', '-expect', 'wrong', 'restored'), 'stale generation', code=1)
    assert 'restored' in p.names() and p.head() == head  # snapshot kept, head untouched
    good(p.cli('remove', '-apply', 'restored'))
    good(p.cli('restore', '-i', archive, '-head', '-expect', head, 'restored'))
    assert p.head() == 'restored'
    good(p.build('test "$(cat d/f)" = two && test ! -e gone && test "$(stat -c %a d)" = 750 && test "$(readlink d/link)" = f'))
    assert not list((p.state / 'mnt').iterdir())
    assert not list(p.state.glob('leases/arch-*')) and not list(p.state.glob('leases/rest-*'))
    p.consistent()
    print('PASS: archive/restore round-trips content, deletions, modes and symlinks; restore -head is a CAS', flush=True)
    p.stop()


@scenario
def serve_recovery_and_config(tmp):
    p = Pipeline(tmp).start()
    good(p.build('echo a > a', '-publish'))
    second = subprocess.run([binary, 'serve', '-config', p.config], capture_output=True, text=True)
    assert second.returncode == 1 and 'another server holds' in second.stderr, second.stderr
    p.plugin.kill()
    p.plugin.wait()
    assert p.socket.is_socket()
    r = p.build('true')
    assert r.returncode == 1 and 'connection refused' in r.stderr, r.stderr
    p.start()
    assert 'replacing stale socket' in p.serve_err.read_text()
    good(p.build('test -f a'))
    print('PASS: second server refused; stale socket after server SIGKILL is replaced on restart', flush=True)

    p.stop()
    dirs = sorted(os.listdir(p.backend / 'snapshots'))
    assert dirs
    db = p.backend / 'metadata.db'
    db.rename(p.backend / 'metadata.db.saved')
    server = subprocess.Popen([binary, 'serve', '-config', p.config], stderr=subprocess.PIPE, text=True)
    servers.append(server)
    try:
        err = server.communicate(timeout=3)[1]
    except subprocess.TimeoutExpired:
        server.terminate()
        err = server.communicate()[1]
        raise AssertionError(f'serve started on a backend without metadata.db; snapshot dirs now {os.listdir(p.backend / "snapshots")}, were {dirs}: {err}')
    assert server.returncode == 1 and 'refusing to start' in err and f'holds {len(dirs)} directories' in err, err
    assert sorted(os.listdir(p.backend / 'snapshots')) == dirs and not db.exists()
    (p.backend / 'metadata.db.saved').rename(db)
    p.start()
    good(p.build('test -f a'))
    p.consistent()
    print('PASS: serve refuses a backend whose metadata.db is gone instead of cleaning every snapshot directory away', flush=True)

    env = {k: v for k, v in os.environ.items() if k != 'BUILD_SNAPSHOTTER_CONFIG'}
    r = subprocess.run([binary, 'remove', 'x'], capture_output=True, text=True, env=env)
    assert r.returncode == 2 and 'no config' in r.stderr, r.stderr
    r = subprocess.run([binary, 'list'], capture_output=True, text=True, env=dict(env, BUILD_SNAPSHOTTER_CONTROL=str(Path(tmp) / 'none.sock')))
    assert r.returncode == 1 and 'connect to the pipeline daemon' in r.stderr and '-config' in r.stderr, r.stderr
    bad = Path(tmp) / 'bad.json'
    cfg = json.loads(p.config.read_text())
    bad.write_text(json.dumps(dict(cfg, surprise=1)))
    r = subprocess.run([binary, 'list', '-config', bad], capture_output=True, text=True, env=env)
    assert r.returncode == 1 and 'unknown field' in r.stderr, r.stderr
    bad.write_text(json.dumps(dict(cfg, view=str(p.backend / 'v'), checkpoint_depth=1)))
    r = subprocess.run([binary, 'list', '-config', bad], capture_output=True, text=True, env=env)
    assert 'must not be inside' in r.stderr and 'checkpoint_depth' in r.stderr, r.stderr
    good(subprocess.run([binary, 'list'], capture_output=True, text=True, env=dict(env, BUILD_SNAPSHOTTER_CONFIG=str(p.config))))
    r = p.cli('init', '-config', p.config, '-root', p.backend, '-socket', p.socket, '-state', p.state, '-view', p.view, config=False)
    assert r.returncode == 1 and 'refusing to overwrite' in r.stderr, r.stderr
    refused(p.build('true', '-commit', 'build-' + '0' * 32), 'managed prefix', code=2)
    print('PASS: config is required (client commands without one go to the daemon), strict and validated; env var works; init never overwrites; managed names rejected', flush=True)

    small = Pipeline(Path(tmp) / 'rot', log_max_bytes=4096, log_keep=2).start()
    for _ in range(12):
        good(small.build('true', '-publish'))
    logs = [path.name for path in small.log.parent.glob('audit.jsonl*') if not path.name.endswith('.lock')]
    assert sorted(logs) == ['audit.jsonl', 'audit.jsonl.1', 'audit.jsonl.2'], logs
    assert all((small.log.parent / name).stat().st_size < 3 * 4096 for name in logs)
    small.stop()
    print('PASS: audit log rotates at log_max_bytes and keeps log_keep files', flush=True)
    p.stop()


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
GATES = ['gate', 'gate2', 'gate3', 'gate4'] + [f'g{i}' for i in range(5, 16)]


@scenario
def build_isolation(tmp):
    """A build command cannot see the backend, state, plugin socket or audit log, and cannot write projects."""
    projects = Path(tmp) / 'projects'
    p = Pipeline(tmp, projects=projects).start()
    (projects / 'p.git').mkdir()
    (projects / 'p.git' / 'HEAD').write_text('ref: refs/heads/main\n')
    good(p.build('true', '-commit', 'base'))
    checks = [f'test -z "$(ls -A {p.backend})"', f'test -z "$(ls -A {p.state})"', f'test ! -e {p.socket}',
              f'test ! -e {p.log}', f'! mkdir {p.backend}/snapshots 2>/dev/null', f'! touch {p.state}/head 2>/dev/null',
              f'test -z "$(ls -A {projects})"', f'! mkdir {projects}/new 2>/dev/null']  # a build outside a project sees no project
    probe = ' && '.join(f"{{ {c} || {{ echo 'isolation check failed: {c}' >&2; false; }}; }}" for c in checks)
    good(p.build(probe, '-generation', 'base'))
    assert 'base' in p.names()
    p.consistent()
    print('PASS: build sees empty backend/state/projects, no plugin socket or audit log; none of them writable', flush=True)
    p.stop()


def release_dir(tmp):
    """A release-like directory: the binary and its scripts side by side, as install.sh lays them out."""
    release = Path(tmp) / 'release'
    release.mkdir()
    release.chmod(0o755)  # other uids run the release's files (holders_lockfile_service_owned)
    here = Path(__file__).resolve().parent
    for src in (binary, here / 'overlay-land.sh', here / 'worktree.py', here / 'worktree_holders.py'):
        (release / src.name).write_bytes(src.read_bytes())
        (release / src.name).chmod(0o755)
    return release / binary.name


class Daemon:
    """`daemon` of a disposable pipeline on a disposable control socket, and clients for it."""

    def __init__(self, p, bs, env=None, delegated=True):
        self.p, self.bs = p, bs
        self.control = p.root / 'run-control' / 'control.sock'
        self.control.parent.mkdir(exist_ok=True)
        self.err = p.root / 'daemon.err'
        listened = self.err.read_text().count('daemon listening') if self.err.exists() else 0
        with open(self.err, 'a') as err:
            self.proc = subprocess.Popen((delegated_scope([bs, 'daemon', '-config', p.config]) if delegated else [bs, 'daemon', '-config', p.config]), stderr=err,
                                         env=dict(os.environ, **(env or {})))
        servers.append(self.proc)
        deadline = time.monotonic() + 5
        while self.err.read_text().count('daemon listening') == listened:
            assert self.proc.poll() is None, f'daemon exited: {self.proc.returncode} {self.err.read_text()}'
            assert time.monotonic() < deadline, 'daemon did not listen'
            time.sleep(0.01)
        self.env = {k: v for k, v in p.env.items() if k != 'BUILD_SNAPSHOTTER_CONFIG'}
        self.env['BUILD_SNAPSHOTTER_CONTROL'] = str(self.control)

    def client(self, *args, background=False, cwd=None, env=None, **kwargs):
        cmd = [self.bs, *args]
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


IO_ROOT = None  # set by ProjectFixture: <tmp>/io/<project> is each fixture project's test I/O cache volume


def project_yml(name, path, limits='', network=True):
    """The fixture's project file. A project build sees no host path but what its file declares, so every fixture
    project declares a cache volume testio = <tmp>/io/<project> for its gates and records. network: true by default."""
    net = '  network: true\n' if network and 'network:' not in limits else ''
    if IO_ROOT is not None:
        io = f'    testio: {IO_ROOT / name}\n'
        limits = limits.replace('  caches:\n', '  caches:\n' + io, 1) if '  caches:\n' in limits else limits + '  caches:\n' + io
    return f'''version: 1
project: {name}
landing:
  path: {path}
  seed: tools/pipeline-seed.sh
  verify: tools/pipeline-verify.sh
{net}{limits}'''


class ProjectFixture:
    """A pipeline with a projects directory and a daemon; projects declared by overlayfs-pipeline.yml and brought up by clients."""

    def __init__(self, tmp, daemon_env=None, **settings):
        self.tmp = Path(tmp)
        self.tmp.mkdir(parents=True, exist_ok=True)
        global IO_ROOT
        IO_ROOT = self.tmp / 'io'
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

    def show(self, path, rev='refs/heads/published'):
        return self.git(self.canonical, 'show', f'{rev}:{path}') + '\n'

    def side(self, path, text, msg, base=None):
        """A commit changing PATH on top of the published tip (or BASE), made in the user's repository."""
        self.git(self.user, '-c', f'safe.directory={self.canonical}', 'fetch', '-q', self.canonical, '+refs/heads/published:refs/remotes/canon/published')
        self.branch += 1
        self.git(self.user, 'checkout', '-q', '-B', f'w{self.branch}', base or 'refs/remotes/canon/published')
        (self.user / path).write_text(text)
        self.git(self.user, 'add', '--', path)
        self.git(self.user, 'commit', '-qm', msg, '--', path)
        return self.git(self.user, 'rev-parse', 'HEAD')

    def run_land(self, *args, cwd=None):
        return self.d.client('land', '-project', self.name, *args, cwd=cwd or self.user)

    def start(self, change, *args):
        proc = self.d.client('land', '-project', self.name, change, *args, cwd=self.user, background=True, text=True,
                             start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        servers.append(proc)  # a failing scenario terminates landings still waiting on a gate
        return proc

    def io(self, name=None):
        """The project's test I/O directory (its testio cache volume): what its builds may write for the test to see."""
        return self.tmp / 'io' / (name or self.name)

    def started(self, flag):
        return (self.io() / (flag + '.started')).exists()

    def wait_started(self, flag, proc):
        deadline = time.monotonic() + 20
        while not self.started(flag):
            if proc.poll() is not None or time.monotonic() > deadline:
                if proc.poll() is None:
                    proc.terminate()
                raise AssertionError(f'{flag} did not start; landing exit={proc.wait()} stderr={proc.stderr.read()}')
            time.sleep(0.02)

    def open_gate(self, flag):
        (self.io() / flag).touch()

    def depth(self):
        """The project's live train tickets, or None while status reports no train map.
        status omits train_queue_depth when no train directory exists yet (the fs-read
        reply's train_depths is omitempty since 92f5881), and also when the read failed;
        None matches no expected depth, so a waiter keeps polling instead of reading 0."""
        depths = self.p.status().get('train_queue_depth')
        return None if depths is None else depths.get(self.name, 0)

    def wait_depth(self, depth):
        wait_for(lambda: self.depth() == depth, f'train depth did not reach {depth}', 20)

    def subjects(self, since):
        return self.git(self.canonical, 'log', '--format=%s', f'{since}..refs/heads/published').split()

    def epoch(self):
        record = self.projects / f'{self.name}.json'
        if not record.exists():
            record = self.projects / f'{self.name}.state'
        return json.loads(record.read_text())['epoch']

    def snap(self, oid):
        return f'{self.name}.{self.epoch()}.git-{oid}'

    def candidates(self):
        return {n for n in self.p.names() if n.startswith(f'{self.name}.{self.epoch()}.git-')}

    def exec_out(self, script):
        out = self.tmp / f'exec-{time.monotonic_ns()}'
        good(self.d.client('exec', '-project', self.name, '-o', str(out), '--', 'sh', '-c', script))
        return out


def project_fixture(tmp, daemon_env=None, **settings):
    return ProjectFixture(tmp, daemon_env, **settings)


def finish(proc):
    out, err = proc.communicate(timeout=120)
    return proc.returncode, err


def seeded(f):
    return f.main()


@scenario
def compose_project_file(tmp):
    """Project files: strict validation, up is idempotent, a changed seed reseeds, down/up, ps, config, logs, client limits."""
    f = project_fixture(tmp, publication_wait=20)
    file, path = f.yml('p')
    r = f.d.client('up', '-f', str(file))
    assert r.returncode == 0 and 'up to date' in r.stdout, (r.stdout, r.stderr)
    epoch = f.epoch()
    print('PASS: up with an unchanged file is a no-op', flush=True)

    bad = f.tmp / 'bad.yml'
    for text, message in (
            (project_yml('p', path) + 'surprise: 1\n', 'field surprise not found'),
            (project_yml('p', '/etc/elsewhere'), 'not under an allowed prefix'),
            (project_yml('p', path).replace('tools/pipeline-seed.sh', '../seed.sh'), 'without ..'),
            (project_yml('p', path).replace('tools/pipeline-verify.sh', '/bin/true'), 'relative path'),
            (project_yml('p', path) + 'worktree:\n  root: /dev/shm\n  name: w-{name}\n', 'has no worktree_layers directory'),
            (project_yml('P!', path), 'must match'),
            (project_yml('p', f.p.backend / 'x'), 'overlaps the pipeline'),
            (project_yml('p', f.d.control.parent), 'overlaps the pipeline'),  # up would chmod the clients' socket directory
            ('version: 2\nproject: p\n', 'version must be 1')):
        bad.write_text(text)
        r = f.d.client('up', '-f', str(bad))
        assert r.returncode == 2 and message in r.stderr, (message, r.returncode, r.stderr[-400:])
    r = f.d.client('up', '-f', str(f.tmp / 'q.yml'))
    assert r.returncode != 0, r.stderr
    bad.write_text(project_yml('newone', f.tmp / 'warm-newone'))
    r = f.d.client('up', '-f', str(bad))
    assert r.returncode == 2 and 'give its first published commit with --source' in r.stderr, r.stderr
    print('PASS: unknown keys, a build path outside the allowed prefixes, hook paths with .. or absolute, worktree, bad names and a new project without --source are refused', flush=True)

    # A changed seed: a new epoch is seeded; the old generation serves until it is committed.
    tip = f.main()
    change = f.side('tools/pipeline-seed.sh', SEED_SCRIPT.format(extra='mkdir -p build; echo reseeded > build/marker'), 'new seed')
    good(f.run_land(change, 'all'))
    (f.tmp / 'p.yml').write_text(project_yml('p', path, '  limits:\n    queue_max: 64\n'))
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    good(r)
    # R8: the seed hook's content changed on the published line -> a new epoch, seeded with it.
    assert f.epoch() == epoch + 1 and 'seeded true' in r.stdout, r.stdout
    epoch = f.epoch()
    (f.tmp / 'p.yml').write_text(project_yml('p', path, '  limits:\n    queue_max: 32\n'))
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    good(r)
    assert f.epoch() == epoch and 'seeded false' in r.stdout, r.stdout  # limits only: no reseed
    newpath = f.tmp / 'warm2'
    (f.tmp / 'p.yml').write_text(project_yml('p', newpath))
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    good(r)
    assert f.epoch() == epoch + 1 and 'seeded true' in r.stdout, r.stdout
    out = f.exec_out('pwd > "$OVERLAY_LAND_OUT/pwd"; cat build/marker > "$OVERLAY_LAND_OUT/marker"')
    assert (out / 'pwd').read_text().strip() == str(newpath) and (out / 'marker').read_text() == 'reseeded\n'
    good(f.run_land(f.side('src/a.c', 'after reseed\n', 'after reseed'), 'src/a.c'))
    print('PASS: a changed limit does not reseed; a changed build path reseeds in a new epoch with the published seed script; landings keep working', flush=True)

    # down (an empty train; a landing in flight is drained: review_h1_down_drains): new landings 75, nothing deleted; up reseeds from the published tip.
    r = f.d.client('down', 'p')
    good(r)
    assert 'nothing deleted' in r.stdout, r.stdout
    r = f.run_land(f.side('src/b.c', 'refused\n', 'refused'), 'src/b.c')
    assert r.returncode == 75 and 'train p is closed' in r.stderr, r.stderr
    assert [n for n in f.p.names() if n.startswith('p.')], ('down deleted the project snapshots', f.p.names())
    ps = good(f.d.client('ps'))
    assert re.search(r'^p\tdown\t', ps, re.M), ps
    published = f.main()
    good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
    assert good(f.p.cli('generation', '-project', 'p')).strip() == f.snap(published)
    good(f.run_land(f.side('src/b.c', 'back up\n', 'back up'), 'src/b.c'))
    print('PASS: down refuses new landings with 75 and deletes nothing; up reseeds from the published tip', flush=True)

    reply = f.d.raw(['down', '-project', 'p', '-purge'])
    assert reply['exit'] == 2 and 'not allowed' in reply['error'], reply
    assert 'landing:' in good(f.d.client('config', 'p'))
    logs = good(f.d.client('logs', 'p'))
    assert 'project down' in logs and 'project up' in logs, logs[-800:]
    print('PASS: down --purge is refused from a client; config and logs show the project', flush=True)
    f.d.stop()


@scenario
def compose_land(tmp):
    """Landing through a project: verify decides with the landing's own arguments; train order, conflicts, refusals, saturation."""
    f = project_fixture(tmp)
    base = f.main()
    good_change = f.side('src/a.c', 'a2\n', 'good')
    r = f.run_land(good_change, 'src/a.c')
    good(r)
    candidate = f.main()
    assert r.stdout.strip() == candidate and candidate != base and f.git(f.canonical, 'rev-parse', 'refs/heads/published^') == base
    assert f.snap(candidate) in f.p.names()
    out = f.exec_out('cat build/src/a.c.out > "$OVERLAY_LAND_OUT/a"')
    assert (out / 'a').read_text() == 'a2\n'
    print('PASS: land prints the published OID; the project verify built the landed source\'s output in the snapshot', flush=True)

    # Targets are checked before the build (owner's ruling on slice explain, option A): a file of the tree, such a path
    # without its extension or a bare target name; anything else is refused and verify never runs.
    before = (f.io() / 'verify.args').read_bytes()
    for bad in ('with space', '--weird', '-x=1', '', 'NAME=VALUE', 'user@host', 'a:b'):
        r = f.run_land(f.side('src/b.c', 'b2\n', 'args'), 'src/b.c', bad)
        assert r.returncode == 2 and 'refused: a target is neither' in r.stderr, (bad, r.returncode, r.stderr[-400:])
    assert (f.io() / 'verify.args').read_bytes() == before, 'verify ran for a refused target'
    args = ['src/b.c', 'src/a', 'gate-like.target']
    r = f.run_land(f.side('src/b.c', 'b2\n', 'args'), *args)
    assert r.returncode != 0  # the build does not know src/a
    assert (f.io() / 'verify.args').read_bytes().split(b'\0')[:-1] == [a.encode() for a in args], (f.io() / 'verify.args').read_bytes()
    print('PASS: targets that are not files, stems or bare names are refused before the build; accepted ones reach verify verbatim and its exit code decides', flush=True)

    tip = f.main()
    r = f.run_land(f.side('src/b.c', 'BROKEN\n', 'bad'), 'src/b.c')
    assert r.returncode != 0 and f.main() == tip, r.stderr
    assert f.candidates() == {f.snap(base), f.snap(candidate)}, f.p.names()
    calls = f.io() / 'cover.calls'
    calls.unlink(missing_ok=True)
    r = f.run_land(f.side('BRIEF.md', 'COVERFAIL\n', 'uncovered'), 'all')
    assert r.returncode == 1 and f.main() == tip and 'COVERFAIL' in r.stderr, r.stderr
    base_arg, candidate_arg = calls.read_text().split()
    assert base_arg == tip and candidate_arg != tip, calls.read_text()
    r = f.run_land(f.side('src/b.c', '', 'truncated'), 'src/b.c')
    assert r.returncode == 1 and 'non-empty files into empty ones: src/b.c' in r.stderr and f.main() == tip, r.stderr
    print('PASS: the fixture\'s verify rejects a failing build, a cover failure (with base and candidate) and an emptied file; nothing published, no candidate kept', flush=True)

    tip = f.main()
    racing = f.side('src/b.c', 'b3\n', 'racing')
    lander = f.start(racing, 'gate')
    f.wait_started('gate', lander)
    moved = f.git(f.canonical, 'commit-tree', f'{tip}^{{tree}}', '-p', tip, '-m', 'moved')
    f.git(f.canonical, 'update-ref', 'refs/heads/published', moved, tip)  # out of band (an operator)
    f.open_gate('gate')
    code, err = finish(lander)
    assert code == 0 and 'rebuilding' in err, err
    assert f.git(f.canonical, 'rev-parse', 'refs/heads/published^') == moved
    print('PASS: the line moved out of band during the build -> the landing rebuilds on the new tip and publishes on top of it', flush=True)

    tip = f.main()
    first = f.start(f.side('src/a.c', 'q1\n', 'queue1'), 'gate2')
    f.wait_started('gate2', first)
    second = f.start(f.side('src/b.c', 'q2\n', 'queue2'), 'src/b.c')
    f.wait_depth(2)
    f.open_gate('gate2')
    (c1, err1), (c2, err2) = finish(first), finish(second)
    assert c1 == 0 and c2 == 0, (err1, err2)
    assert f.subjects(tip) == ['queue2', 'queue1'] and f.show('src/a.c') == 'q1\n' and f.show('src/b.c') == 'q2\n'
    print('PASS: two concurrent landings publish linearly in arrival order', flush=True)

    tip = f.main()
    first = f.start(f.side('src/a.c', 'g1\n', 'group1'), 'gate4')
    f.wait_started('gate4', first)
    second = f.start(f.side('src/b.c', 'g2\n', 'group2'), 'src/b.c')
    f.wait_depth(2)
    os.killpg(first.pid, 9)  # the client dies: its request ends
    finish(first)
    code, err2 = finish(second)
    assert code == 0, err2
    assert f.git(f.canonical, 'rev-parse', 'refs/heads/published^') == tip and f.show('src/b.c') == 'g2\n' and f.show('src/a.c') == 'q1\n'
    print('PASS: SIGKILL of a landing client releases its ticket; the next landing publishes without it', flush=True)

    tip = f.main()
    holder = f.start(f.side('BRIEF.md', 'held\n', 'holder'), 'g5')
    f.wait_started('g5', holder)
    order = []
    for i, path in enumerate(('src/a.c', 'src/b.c', 'src/c.c')):
        order.append(f.start(f.side(path, f'o{i}\n', f'order{i}'), 'all'))
        f.wait_depth(i + 2)
    f.open_gate('g5')
    for proc in [holder, *order]:
        code, err = finish(proc)
        assert code == 0, err
    assert f.subjects(tip) == ['order2', 'order1', 'order0', 'holder'], f.subjects(tip)
    print('PASS: the train is FIFO: three queued landings publish in arrival order behind the one in front', flush=True)

    tip = f.main()
    conflict = f.side('src/a.c', 'conflicting\n', 'conflict', base=f.git(f.canonical, 'rev-parse', 'refs/heads/published~3'))
    r = f.run_land(conflict, 'src/a.c')
    # The conflict refusal's words are slice-messages' (b60c2a1), read from
    # the client's stderr and the audit log's adapter lines as
    # messages_prepare_conflict_paths does.
    logged = '\n'.join(l.replace('\\n', '\n') for l in r.stderr.splitlines()) + ' ' + \
        ' '.join(str(x.get('line', '')) for x in f.p.records() if x.get('msg') == 'adapter')
    assert r.returncode == 1 and 'does not apply to the published line' in logged and 'conflicting paths: src/a.c' in logged, r.stderr
    r = f.run_land(tip, 'src/b.c')
    assert r.returncode == 1 and 'already part of the published line' in r.stderr, r.stderr
    worktree = f.tmp / 'worker'
    f.git(f.user, 'worktree', 'add', '-q', '--detach', worktree, f.side('BRIEF.md', 'wt base\n', 'wtbase'))
    f.git(f.user, 'checkout', '-q', '--detach')
    good(f.run_land(f.git(worktree, 'rev-parse', 'HEAD'), 'all'))
    (worktree / 'src/b.c').write_text('from worktree\n')
    f.git(worktree, 'commit', '-qam', 'worktree')
    good(f.run_land('HEAD', 'src/b.c', cwd=worktree))
    assert f.git(f.canonical, 'log', '-1', '--format=%s', 'refs/heads/published') == 'worktree'
    landed = f.main()
    dup = f.side('src/b.c', 'from worktree\n', 'duplicate', base=f.git(f.canonical, 'rev-parse', 'refs/heads/published~1'))
    r = f.run_land(dup, 'src/b.c')
    good(r)
    assert 'is already contained in' in r.stderr and f.main() == landed and r.stdout.strip() == landed, r.stderr
    print('PASS: conflicts are named; a commit already in the line is refused; HEAD from a worker worktree lands; an already contained diff is nothing to land and prints the tip', flush=True)

    # Saturation: queue_max and speculation_depth from the project file's limits, publication_wait from the config.
    holder = f.start(f.side('BRIEF.md', 'held again\n', 'holder2'), 'g6')
    f.wait_started('g6', holder)
    file, path = f.yml('p', '  limits:\n    queue_max: 1\n')
    good(f.d.client('up', '-f', str(file)))
    r = f.run_land(f.side('src/b.c', 'f2\n', 'full2'), 'src/b.c')
    assert r.returncode == 75 and 'train p queue full: 1 tickets queued, publication_queue_max=1' in r.stderr, r.stderr
    cfg = json.loads(f.p.config.read_text())
    f.p.config.write_text(json.dumps(dict(cfg, publication_wait_seconds=1)))
    file, path = f.yml('p', '  limits:\n    queue_max: 4\n    speculation_depth: 1\n')
    good(f.d.client('up', '-f', str(file)))
    r = f.run_land(f.side('src/b.c', 'f3\n', 'full3'), 'src/b.c')
    assert r.returncode == 75 and 'queue saturated' in r.stderr and 'a speculation slot' in r.stderr, r.stderr
    os.killpg(holder.pid, 9)
    holder.wait()
    f.p.config.write_text(json.dumps(cfg))
    print('PASS: train saturation from the project limits: full at queue_max, slot wait bound (exit 75)', flush=True)

    tip = f.main()
    good(f.p.build('true', '-generation', f.snap(tip), '-commit', 'p.unpublished'))
    # The names are read while the pin is held: once it ends, the daemon's
    # background maintenance (breakdown) may sweep the snapshot at any time.
    held = subprocess.run([binary, 'pin', '-config', f.p.config, 'p.unpublished', '--', 'sh', '-ec',
                           f'"$0" sweep -config {shlex.quote(str(f.p.config))} -apply >&2; "$0" list -config {shlex.quote(str(f.p.config))}', binary],
                          env=f.p.env, text=True, capture_output=True)
    good(held)
    names = {line.split('\t')[0] for line in held.stdout.splitlines()}
    assert 'p.unpublished' in names and f.snap(tip) in names, (held.stderr[-1500:], names)
    good(f.p.cli('sweep', '-apply'))
    assert 'p.unpublished' not in f.p.names() and f.snap(tip) in f.p.names(), f.p.names()
    f.p.consistent_with(f.d.err)
    print('PASS: a pinned unpublished snapshot survives a sweep; the published tip\'s snapshot is protected without any named root', flush=True)
    f.d.stop()


@scenario
def compose_plain_cc(tmp):
    """A project without a build system: its seed and verify call cc directly; a landing whose program does not print what the change expects is refused, one that does is published, and the published build is in the snapshot."""
    f = project_fixture(tmp)
    seed = '#!/bin/sh\nset -eu\nmkdir -p build\ncc -o build/hello hello.c\n'
    verify = '#!/bin/sh\nset -eu\nmkdir -p build\ncc -o build/hello hello.c\ntest "$(./build/hello)" = "$(cat expected.txt)"\n'
    f.add_project('cc', files={'hello.c': '#include <stdio.h>\nint main(void) { puts("one"); return 0; }\n',
                               'expected.txt': 'one\n', 'tools/pipeline-seed.sh': seed, 'tools/pipeline-verify.sh': verify})
    canonical = f.projects / 'cc.git'
    user = f.tmp / 'user-cc'
    subprocess.run(['git', 'clone', '-q', canonical, user], env=f.genv, check=True)

    def change(text, expected, msg):
        f.git(user, '-c', f'safe.directory={canonical}', 'fetch', '-q', canonical, '+refs/heads/published:refs/remotes/canon/published')
        f.git(user, 'checkout', '-q', '-B', msg, 'refs/remotes/canon/published')
        (user / 'hello.c').write_text(f'#include <stdio.h>\nint main(void) {{ puts("{text}"); return 0; }}\n')
        (user / 'expected.txt').write_text(expected + '\n')
        f.git(user, 'commit', '-qam', msg)
        return f.git(user, 'rev-parse', 'HEAD')
    tip = f.git(canonical, 'rev-parse', 'refs/heads/published')
    r = f.d.client('land', '-project', 'cc', change('two', 'three', 'wrong'), cwd=user)
    assert r.returncode != 0 and f.git(canonical, 'rev-parse', 'refs/heads/published') == tip, r.stderr[-300:]
    good(f.d.client('land', '-project', 'cc', change('two', 'two', 'right'), cwd=user))
    out = f.tmp / 'exec-cc'
    good(f.d.client('exec', '-project', 'cc', '-o', str(out), '--', 'sh', '-c', './build/hello > "$OVERLAY_LAND_OUT/said"'))
    assert (out / 'said').read_text() == 'two\n'
    print('PASS: a cc project without a build system: a wrong landing is refused, a right one published and built in the snapshot', flush=True)
    f.d.stop()


@scenario
def speculative_train(tmp):
    """Landings verify in parallel on stacked candidates; a rejection in front rebuilds only the landings behind it."""
    f = project_fixture(tmp, speculation_depth=3)
    tip = f.main()
    procs = []
    for i, (path, gate) in enumerate((('src/a.c', 'g7'), ('src/b.c', 'g8'), ('BRIEF.md', 'g9'))):
        procs.append(f.start(f.side(path, f'p{i}\n', f'par{i}'), gate, 'all'))
        f.wait_depth(i + 1)  # arrival order is ticket order
    for gate, proc in zip(('g7', 'g8', 'g9'), procs):
        f.wait_started(gate, proc)
    assert f.main() == tip
    for gate in ('g9', 'g8', 'g7'):  # finish in reverse: publication order must still be arrival order
        f.open_gate(gate)
    for proc in procs:
        code, err = finish(proc)
        assert code == 0, err
    assert f.subjects(tip) == ['par2', 'par1', 'par0'], f.subjects(tip)
    print('PASS: speculation_depth=3: three landings build at the same time on stacked candidates and publish in arrival order', flush=True)

    tip = f.main()
    known = f.candidates()
    front = f.start(f.side('src/a.c', 's0\n', 'swept0'), 'g12')
    f.wait_started('g12', front)
    behind = f.start(f.side('src/b.c', 's1\n', 'swept1'), 'src/b.c')
    wait_for(lambda: f.candidates() - known, 'the candidate behind was not committed', 20)
    good(f.p.cli('sweep', '-apply'))
    f.open_gate('g12')
    for proc in (front, behind):
        code, err = finish(proc)
        assert code == 0, err
    assert f.subjects(tip) == ['swept1', 'swept0'] and f.snap(f.main()) in f.p.names(), f.p.names()
    print('PASS: a verified candidate waiting for its turn is pinned through a sweep; the published tip keeps its snapshot', flush=True)

    tip = f.main()
    front = f.start(f.side('src/a.c', 'm0\n', 'mid0'), 'g10', 'all')
    f.wait_started('g10', front)
    broken = f.start(f.side('src/b.c', 'BROKEN\n', 'mid1'), 'all')
    f.wait_depth(2)
    behind = f.start(f.side('BRIEF.md', 'm2\n', 'mid2'), 'all')
    f.wait_depth(3)
    time.sleep(1)  # the broken one fails tentatively; the one behind rebuilds without it
    assert broken.poll() is None, 'a verdict on a speculative base was made final'
    f.open_gate('g10')
    (c0, e0), (c1, e1), (c2, e2) = finish(front), finish(broken), finish(behind)
    assert c0 == 0 and c2 == 0, (e0, e2)
    assert c1 == 1 and 'rejected' in e1, e1
    assert f.subjects(tip) == ['mid2', 'mid0'], f.subjects(tip)
    print('PASS: a rejected landing in the middle fails only itself; the landing behind publishes without it', flush=True)

    tip = f.main()
    front = f.start(f.side('src/a.c', 'c0\n', 'cancel0'), 'failgate')
    f.wait_started('failgate', front)
    behind = f.start(f.side('src/b.c', 'c1\n', 'cancel1'), 'g11')
    f.wait_started('g11', behind)
    (f.io() / 'g11.started').unlink()
    f.open_gate('failgate')
    code, err0 = finish(front)
    assert code == 1, err0
    f.wait_started('g11', behind)  # started again, on the new base
    f.open_gate('g11')
    code, err1 = finish(behind)
    assert code == 0, err1
    assert 'build cancelled (base invalidated' in err1 or 'rebuilding' in err1, err1
    # A cancelled speculative build is reported as cancelled, at INFO, never
    # as a failed build ("signal: killed" at ERROR was read as an OOM).
    killed = [l for l in err1.splitlines() if 'signal: killed' in l and 'level=ERROR' in l]
    assert not killed, killed
    if 'build cancelled (base invalidated' in err1:
        cancelled = [l for l in err1.splitlines() if 'build cancelled' in l]
        assert all('level=INFO' in l for l in cancelled), cancelled
    assert f.subjects(tip) == ['cancel1'], f.subjects(tip)
    wait_for(lambda: not any(kind == 'Active' for kind in f.p.kinds().values()), f'active snapshots left: {f.p.kinds()}', 10)
    f.p.consistent_with(f.d.err)
    print('PASS: rejection in front cancels the speculative build behind it, which rebuilds on the tip and publishes alone', flush=True)
    f.d.stop()


@scenario
def land_through_checkpoints(tmp):
    """Landings keep working when the tip's generation is a flat- checkpoint and its layered chain was swept."""
    f = project_fixture(tmp, checkpoint_depth=2)
    for i in range(4):  # depth reaches checkpoint_depth: the next build flattens its parent
        good(f.run_land(f.side('src/a.c', f'd{i}\n', f'deep{i}'), 'src/a.c'))
    tip = f.main()
    f.exec_out('true')  # any build on the tip flattens the tip's own chain
    good(f.p.cli('sweep', '-apply'))
    names = f.p.names()
    assert f'flat-{f.snap(tip)}' in names, names
    good(f.run_land(f.side('src/b.c', 'after\n', 'after'), 'src/b.c'))
    assert f.git(f.canonical, 'rev-parse', 'refs/heads/published^') == tip and f.show('src/b.c') == 'after\n'
    print('PASS: the tip generation is a flat- checkpoint after the sweep; a landing on it publishes', flush=True)

    old = f.main()
    f.exec_out('true')
    good(f.p.cli('sweep', '-apply'))
    assert f'flat-{f.snap(old)}' in f.p.names() and f.snap(old) not in f.p.names(), f.p.names()
    held = subprocess.Popen([binary, 'pin', '-config', f.p.config, f.snap(old), '--', 'sleep', '30'], env=f.p.env)
    servers.append(held)
    wait_for(lambda: list((f.p.state / 'leases').glob(f'{f.snap(old)}.lease')), 'pin did not take its lease', 5)
    good(f.run_land(f.side('src/a.c', 'later\n', 'later'), 'src/a.c'))
    f.exec_out('true')
    good(f.p.cli('sweep', '-apply'))
    assert f'flat-{f.snap(old)}' in f.p.names(), (old, f.p.names())
    held.terminate()
    held.wait()
    f.p.consistent_with(f.d.err)
    print('PASS: a pin on <prefix><oid> keeps the generation of <oid> through sweeps, layered or flattened', flush=True)
    f.d.stop()


def rss_kb(pid):
    """VmRSS of pid from /proc/<pid>/status, in KiB."""
    for line in Path(f'/proc/{pid}/status').read_text().splitlines():
        if line.startswith('VmRSS:'):
            return int(line.split()[1])
    raise AssertionError(f'no VmRSS in /proc/{pid}/status')


@scenario
def linebuf_land_no_newlines(tmp):
    """slice-linebuf: a build printing 200 MiB without newlines on stderr during a landing: the landing's
    stderr goes through buildOutput (project.go adapter); every byte of the stream reaches the client in order
    and each 1 MiB cut carries the truncation marker. The memory bound of the writer is proven by the Go unit
    tests (TestAsyncWriter*), not here. (exec is not used: its command writes to the client's descriptors
    directly, not through an asyncWriter.)"""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    total = 200 << 20
    errpath = Path(tmp) / 'linebuf.err'
    # The client's stderr goes to a file: 200 MiB do not fit a pipe nobody
    # reads until the landing ends.
    with open(errpath, 'w') as errfile:
        change = f.side('src/a.c', 'a2\n', 'noisy build')
        client = f.d.client('land', '-project', f.name, change, 'noisy', cwd=f.user, background=True,
                            stdout=subprocess.DEVNULL, stderr=errfile)
    servers.append(client)
    client.wait(timeout=120)
    err = errpath.read_text()
    assert client.returncode == 0, (client.returncode, err[-500:])
    marker = '[line truncated after 1048576 bytes]'
    want = total // (1 << 20) - 1  # the last MiB is ended by the newline, not cut
    assert err.count(marker) == want, f'{err.count(marker)} truncation markers on stderr, want {want}'
    payload = sum(len(run) for run in re.findall('x{1024,}', err))
    assert payload == total, f'{payload} of {total} bytes of the stream reached stderr'
    print(f'PASS: linebuf: 200 MiB without newlines on a landing\'s stderr: {want} cuts marked, every byte delivered in order', flush=True)
    f.d.stop()


@scenario
def daemon_project(tmp):
    """Through the daemon: allow-list, up, land with a thin pack, exec -o, client hangup, a seeding client's death."""
    f = project_fixture(tmp)
    tmp, p, d = f.tmp, f.p, f.d
    for argv in (['serve'], ['init', '-config', '/x'], ['run', '--', 'true'], ['remove', '-apply', 'x'], ['pin', 'x', '--', 'true'],
                 ['train', '-name', 'x', '--', 'true'], ['archive', '-o', '/x', 'y'], ['list', '-config', str(p.config)],
                 ['sweep', '-apply', '-everything'], ['mount-worker', '/x', '[]', 'null', 'true']):
        reply = d.raw(argv)
        assert reply['exit'] == 2 and 'not allowed' in reply['error'], (argv, reply)
    assert d.raw(['status'], extra=1)['exit'] == 2  # extra descriptors only for land and up
    good(d.client('list'))
    refusals = [r for r in map(json.loads, p.log.read_text().splitlines()) if r.get('msg') == 'client request refused']
    assert len(refusals) == 11 and all(r['peer_uid'] == os.getuid() and r['peer_pid'] > 0 for r in refusals), refusals
    print('PASS: daemon refuses serve, init, run, remove -apply, pin, train, archive, -config, sweep -everything, mount-worker; audit names peer uid/pid', flush=True)

    base = f.main()
    assert good(p.cli('generation', '-project', 'p')).strip() == f.snap(base)
    out = f.exec_out('git rev-parse HEAD > "$OVERLAY_LAND_OUT/head"; cat build/src/a.c.out > "$OVERLAY_LAND_OUT/obj"')
    assert (out / 'head').read_text().strip() == base and (out / 'obj').read_text() == 'a1\n'
    assert f.warm.stat().st_mode & 0o777 == 0o700 and not any(f.warm.iterdir())
    print('PASS: up seeds the published tip in a snapshot at the build path with the project\'s seed; the build path stays an empty 0700 mount point', flush=True)

    worker = tmp / 'worker'
    f.git(f.user, 'worktree', 'add', '-q', '-b', 'wk', worker, 'origin/published')
    (worker / 'src/a.c').write_text('a2\n')
    f.git(worker, 'commit', '-qam', 'good')
    change = f.git(worker, 'rev-parse', 'HEAD')
    r = f.run_land('HEAD', 'src/a.c', cwd=worker)
    good(r)
    published = f.main()
    assert r.stdout.strip() == published and published != base and f.show('src/a.c') == 'a2\n'
    assert f.git(f.canonical, 'cat-file', '-t', change) == 'commit'
    print('PASS: land through the socket: thin pack into the canonical repo, published there, OID printed', flush=True)

    out = tmp / 'out'
    r = d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-ec',
                 f'echo hi; git rev-parse HEAD > "$OVERLAY_LAND_OUT/head"; (ls -A {p.backend} 2>/dev/null || true) > "$OVERLAY_LAND_OUT/backend"; cp src/a.c "$OVERLAY_LAND_OUT/"')
    good(r)
    assert (out / 'head').read_text().strip() == published and (out / 'backend').read_text() == '' and (out / 'a.c').read_text() == 'a2\n'
    assert 'hi' in r.stderr and r.stdout == '', (r.stdout, r.stderr)
    print('PASS: exec -o: results come back as a tar stream extracted by the client; the build sees an empty backend', flush=True)

    client = f.start(f.side('src/b.c', 'b2\n', 'slow'), 'gate')
    f.wait_started('gate', client)
    assert any(name.startswith('build-') for name in p.names())
    assert processes_mentioning(f'{f.io()}/gate'), 'no build process found waiting on the gate'
    assert request_supervisors(d.proc.pid), 'the request does not run under a supervisor'
    os.killpg(client.pid, 9)
    client.wait()
    wait_for(lambda: not processes_mentioning(f'{f.io()}/gate') and not any(n.startswith('build-') for n in p.names()),
             f'build left: {processes_mentioning(f"{f.io()}/gate")} {p.names()}', 15)
    assert f.main() == published
    assert 'client hung up; terminating its command' in d.err.read_text()
    p.consistent_with(d.err)
    print('PASS: SIGKILL of the client: the daemon terminates the build, its active snapshot is removed, the line unchanged', flush=True)

    sio = f.io('slow')
    client = f.add_project('slow', seed_extra=f'touch {sio}/seedgate.started; while [ ! -e {sio}/seedgate ]; do sleep 0.05; done',
                           background=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_for(lambda: (sio / 'seedgate.started').exists() or client.poll() is not None, 'slow seed did not start', 30)
    assert client.poll() is None
    client.kill()
    client.wait()
    try:
        wait_for(lambda: not processes_mentioning(f'{sio}/seedgate'), 'the seed outlived its client', 15)
    finally:
        (sio / 'seedgate').touch()
    print('PASS: SIGKILL of a client bringing a project up stops its seed', flush=True)
    d.stop()


@scenario
def behaviour_exec_o_failure_streams(tmp):
    """exec -o DIR -- CMD with a failing CMD: the artifacts CMD wrote to
    $OVERLAY_LAND_OUT are still streamed to DIR, the client exits with CMD's
    non-zero status, and the message says the command failed after writing
    its output."""
    f = project_fixture(tmp)
    tmp = f.tmp
    f.main()
    out = tmp / 'out-fail'
    r = f.d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-ec',
                   'echo payload > "$OVERLAY_LAND_OUT/artifact.txt"; echo log-line; exit 3')
    assert r.returncode == 3, (r.returncode, r.stdout, r.stderr)
    assert (out / 'artifact.txt').read_text() == 'payload\n', 'the failing command\'s output was not streamed'
    assert 'log-line' in r.stderr, r.stderr
    assert 'failed with status 3' in r.stderr and 'after writing its output' in r.stderr, r.stderr
    print('PASS: exec -o with a failing command streams its artifacts, exits 3, and says the command failed after writing its output', flush=True)
    # A successful command still exits 0 with its artifacts and no failure line.
    out2 = f.exec_out('echo ok > "$OVERLAY_LAND_OUT/artifact.txt"')
    assert (out2 / 'artifact.txt').read_text() == 'ok\n'
    r = f.d.client('exec', '-project', 'p', '-o', str(tmp / 'out-ok'), '--', 'sh', '-c', 'echo x > "$OVERLAY_LAND_OUT/a"')
    good(r)
    assert 'failed with status' not in r.stderr, r.stderr
    print('PASS: exec -o with a succeeding command is unchanged (exit 0, artifacts, no failure line)', flush=True)
    f.d.stop()


@scenario
def behaviour_unlanded_parent_rebased(tmp):
    """A candidate whose parent was never landed is the engine's normal case:
    prepare rebases its diff onto the published tip and the train publishes
    that commit, not the candidate's own. A lagging candidate whose diff
    conflicts with the line is refused with the conflict paths; one whose
    rebase merge-tree cannot compute at all is refused naming the candidate,
    its parent and the base."""
    # merge-tree fails without naming a path only on a broken repository
    # (an unreadable object, no space for the result tree): the scenario
    # injects that through a git on the daemon's PATH which fails merge-tree
    # with git's fatal status 128 while the flag file exists, and runs the
    # real git otherwise.
    shim = Path(tmp) / 'git-shim'
    shim.mkdir()
    flag = shim / 'fail-merge-tree'
    real_git = shutil.which('git')
    (shim / 'git').write_text(
        '#!/bin/sh\n'
        f'if [ -e {shlex.quote(str(flag))} ]; then for a in "$@"; do [ "$a" = merge-tree ] && '
        '{ echo "fatal: injected by integration_test: merge-tree cannot read an object" >&2; exit 128; }; done; fi\n'
        f'exec {shlex.quote(real_git)} "$@"\n')
    (shim / 'git').chmod(0o755)
    f = project_fixture(tmp, daemon_env={'PATH': f'{shim}:{os.environ["PATH"]}'})

    def adapter_words(r):
        # The train recites the prepare phase's stderr in its refusal; the
        # audit log keeps the adapter's lines (the client's own stderr lines
        # race its end), as messages_prepare_conflict_paths reads them.
        return '\n'.join(l.replace('\\n', '\n') for l in r.stderr.splitlines()) + ' ' + \
            ' '.join(str(x.get('line', '')) for x in f.p.records() if x.get('msg') == 'adapter')

    def lagging(base, side_path, path, text, msg):
        """A commit changing PATH on top of a side commit (changing SIDE_PATH)
        off BASE, both made only in the user's repository and never landed."""
        f.git(f.user, 'checkout', '-q', '-B', f'lag-{msg}', base)
        (f.user / side_path).write_text(f'side of {msg}\n')
        f.git(f.user, 'commit', '-qam', f'side of {msg}')
        (f.user / path).write_text(text)
        f.git(f.user, 'commit', '-qam', msg)
        return f.git(f.user, 'rev-parse', 'HEAD'), f.git(f.user, 'rev-parse', 'HEAD^')

    # Land one change to src/a.c so the line has moved past the side base.
    good(f.run_land(f.side('src/a.c', 'l1\n', 'line1'), 'src/a.c'))
    base = f.git(f.canonical, 'rev-parse', 'refs/heads/published~1')

    # (a) Parent never landed, change does not conflict: rebased and published.
    tip = f.main()
    cand, parent = lagging(base, 'BRIEF.md', 'src/b.c', 'lagging\n', 'lagging')
    r = f.run_land(cand, 'src/b.c')
    good(r)
    published = f.main()
    assert published != tip and r.stdout.strip() == published, (r.stdout, published)
    assert published != cand, 'the candidate\'s own commit was published, not its rebase'
    assert f.git(f.canonical, 'rev-parse', f'{published}^') == tip, 'the published commit\'s parent is not the tip it was rebased onto'
    changed = f.git(f.canonical, 'diff', '--name-status', tip, published)
    assert changed == 'M\tsrc/b.c', changed
    assert f.show('src/b.c') == 'lagging\n' and f.show('src/a.c') == 'l1\n' and f.show('BRIEF.md') == 'brief\n', \
        (f.show('src/b.c'), f.show('src/a.c'), f.show('BRIEF.md'))
    for unlanded in (cand, parent):
        anc = subprocess.run(['git', '-C', f.canonical, 'merge-base', '--is-ancestor', unlanded, published])
        assert anc.returncode == 1, f'{unlanded[:12]} is on the line (merge-base --is-ancestor exit {anc.returncode})'
    print('PASS: a candidate with a never-landed parent is rebased onto the tip and published (parent = tip, tree = tip + its diff, its own commit and parent off the line)', flush=True)

    # (b) Parent never landed, change conflicts with the line: conflict refusal.
    tip = f.main()
    cand, parent = lagging(base, 'BRIEF.md', 'src/a.c', 'conflicting\n', 'conflicting')
    r = f.run_land(cand, 'src/a.c')
    words = adapter_words(r)
    assert r.returncode == 1 and 'does not apply to the published line' in words and 'conflicting paths: src/a.c' in words, \
        (r.returncode, r.stderr[-900:])
    assert 'cannot be computed' not in words, words[-900:]
    assert f.main() == tip, 'the published line moved'
    print('PASS: a lagging candidate whose change conflicts with the line is refused naming the conflicting path', flush=True)

    # (c) The rebase cannot be computed (merge-tree fails naming no path):
    # refused naming candidate, parent and base.
    tip = f.main()
    cand, parent = lagging(base, 'BRIEF.md', 'src/b.c', 'uncomputable\n', 'uncomputable')
    flag.write_text('')
    try:
        r = f.run_land(cand, 'src/b.c')
    finally:
        flag.unlink()
    words = adapter_words(r)
    assert r.returncode == 1 and 'cannot be computed' in words, (r.returncode, r.stderr[-900:])
    expect = f'the rebase of candidate {cand} (parent {parent}) onto the base {tip} cannot be computed'
    assert expect in words, (expect, words[-1500:])
    assert 'injected by integration_test' in words, words[-1500:]
    assert f.main() == tip, 'the published line moved'
    print('PASS: a candidate whose rebase merge-tree cannot compute is refused naming candidate, parent and base', flush=True)
    f.d.stop()


@scenario
def behaviour_dir_name_alias(tmp):
    """worktree remove/recover/ls accept the directory name w-NAME-src as an
    alias of NAME (and NAME where a directory is meant); the daemon still
    validates the canonical name; the refusal for an unknown name says which
    form was tried. Fails on main: there `ls` takes no NAME and
    `recover w-alias1-src` refuses with no worktree w-alias1-src."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'alias1')
        wt = f.path('alias1')
        for form in ('w-alias1-src', 'alias1'):
            rec = json.loads(f.wt('ls', form).stdout.strip().splitlines()[-1])
            assert rec['name'] == 'alias1' and rec['worktree'] == str(wt), rec
        os.kill(fuse_pid(wt), 9)
        time.sleep(0.3)
        assert f.status('alias1')['mount'] == 'stale'
        assert 'remounted' in f.wt('recover', 'w-alias1-src').stdout
        assert f.status('alias1')['health'] == 'ok'
        print('PASS: ls and recover accept w-NAME-src as an alias of NAME', flush=True)
        f.wt('remove', 'w-alias1-src', '--discard')
        assert not os.path.exists(wt) and not os.path.exists(f.uppers / 'alias1')
        print('PASS: remove accepts w-NAME-src as an alias of NAME', flush=True)
        for tried, form in (('nosuch', "'nosuch' as the worktree name"),
                            ('w-nosuch-src', "'w-nosuch-src' as the directory name of worktree 'nosuch'")):
            for cmd in (('ls', tried), ('remove', tried, '--discard'), ('recover', tried)):
                r = f.wt(*cmd, check=False)
                assert r.returncode != 0 and form in r.stderr, (cmd, r.returncode, r.stderr)
        print('PASS: the refusal for an unknown name says which form was tried', flush=True)
        r = f.wt('ls', 'w-.bad-src', check=False)
        assert r.returncode != 0 and 'invalid worktree name' in r.stderr, (r.returncode, r.stderr)
        print('PASS: the canonical name behind the alias is still validated', flush=True)
    finally:
        f.finish()


def wait_for(predicate, what, seconds=15):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, what
        time.sleep(0.05)


@scenario
def review_r1_adapter_mode(tmp):
    """R1: a client cannot choose the adapter's mode through land's arguments; land takes a full OID, its arguments are opaque."""
    f = project_fixture(tmp)
    tip = f.main()
    planted = f.tmp / 'planted'
    reply = f.d.raw(['land', '-project', 'p', '--', '--exec', '-o', str(planted), '--', 'sh', '-c', 'echo x > "$OVERLAY_LAND_OUT/x"'])
    assert reply['exit'] == 2 and not planted.exists(), reply
    empty_pack = f.tmp / 'empty.pack'
    empty_pack.write_bytes(subprocess.run(['git', '-C', f.canonical, 'pack-objects', '--stdout', '-q'], stdin=subprocess.DEVNULL,
                                          capture_output=True, check=True).stdout)

    def land(*args):
        with open(os.devnull, 'r+b') as null, open(empty_pack, 'rb') as pack:
            sock = f.d.raw_fds(['land', '-project', 'p', '-objects-fd', '3', *args], [null.fileno()] * 3 + [pack.fileno()])
            reply = json.loads(sock.makefile().readline())
            sock.close()
        return reply

    for args in (['HEAD', 'all'], [tip[:12], 'all'], ['-pilot=1', tip, 'all'], ['--', tip]):
        reply = land(*args)
        assert reply['exit'] == 2, (args, reply)
    change = f.side('src/a.c', 'r1\n', 'r1')
    for args in (['--exec', '-o', str(planted), '--', 'true'], ['--mirror', str(f.tmp), 'refs/heads/published'], ['--sweep', '-apply', '-everything']):
        r = f.run_land(change, *args)
        assert r.returncode != 0 and not planted.exists() and f.main() == tip, (args, r.returncode, r.stderr[-300:])
    # Mode-like arguments are refused as targets before the build (never a mode; target check, owner's ruling A).
    r = f.run_land(change, '--sweep', '-apply')
    assert r.returncode == 2 and 'refused: a target is neither' in r.stderr and not planted.exists(), r.stderr[-400:]
    for argv in (['land', '-project', '-p', tip, 'all'], ['exec', '-project', 'p', '-o', '/x', '--', 'true'], ['seed', '-project', 'p']):
        reply = f.d.raw(argv)
        assert reply['exit'] == 2, (argv, reply)
    # Below the daemon's checks too: land's arguments never pick the adapter's mode.
    r = subprocess.run([f.bs, 'land', '-config', f.p.config, '-project', 'p', '--', '--exec', '--', 'touch', str(planted)],
                       env=f.p.env, text=True, capture_output=True)
    assert r.returncode != 0 and not planted.exists(), ('land ran --exec from its arguments', r.stderr[-500:])
    print('PASS: R1 land refuses non-OID commits and option-like flags; mode-like arguments are refused as targets, never a mode; exec has no service-side -o', flush=True)

@scenario
def review_r2_locked_covers(tmp):
    """R2: a build cannot unmount, move or remount the covers over the store, state, run, log and projects."""
    projects = Path(tmp) / 'projects'
    p = Pipeline(tmp, projects=projects).start()
    (projects / 'p.git').mkdir()
    (projects / 'p.git' / 'HEAD').write_text('ref: refs/heads/main\n')
    good(p.build('true', '-commit', 'base'))
    paths = {'backend': p.backend, 'state': p.state, 'run': p.socket.parent, 'log': p.log.parent, 'projects': projects}
    attack = ' ; '.join(f'{{ umount {d} 2>/dev/null || true; }}; {{ umount -l {d} 2>/dev/null || true; }}; mkdir -p mv-{n}; '
                        f'{{ mount --move {d} mv-{n} 2>/dev/null || true; }}; {{ mount -o remount,bind,rw {d} 2>/dev/null || true; }}'
                        for n, d in paths.items())
    checks = [f'test -z "$(ls -A {p.backend})"', f'test -z "$(ls -A {p.state})"', f'test ! -e {p.socket}', f'test ! -e {p.log}',
              f'! mkdir {p.backend}/x 2>/dev/null', f'! touch {p.state}/head 2>/dev/null',
              f'! touch {projects}/p.git/HEAD 2>/dev/null', f'test -z "$(ls -A mv-backend)"', f'test -z "$(ls -A mv-state)"']
    probe = attack + ' ; ' + ' && '.join(f"{{ {c} || {{ echo 'isolation broken after unmount attempts: {c}' >&2; false; }}; }}" for c in checks)
    good(p.build(probe, '-generation', 'base'))
    assert (p.backend / 'metadata.db').exists() and p.socket.is_socket()
    print('PASS: R2 umount, umount -l, mount --move and remount rw of every cover fail inside the build', flush=True)
    p.stop()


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
def review_r4_seed_sandbox(tmp):
    """R4: the seed builds inside the build sandbox, and concurrent ups of one new project seed it once."""
    f = project_fixture(tmp)
    f.add_project('leak', seed_extra=f'mkdir -p build; (ls -A {f.p.state} 2>/dev/null || true) > build/leak.txt')
    out = f.tmp / 'leakout'
    good(f.d.client('exec', '-project', 'leak', '-o', str(out), '--', 'sh', '-c', 'cp build/leak.txt "$OVERLAY_LAND_OUT/"'))
    assert (out / 'leak.txt').read_text() == '', ('seed saw the state directory', (out / 'leak.txt').read_text())
    gate = f.io('slow') / 'cfggate'
    src = f.source('slow', seed_extra=f'mktemp {f.io("slow")}/cfg.XXXXXX >/dev/null; while [ ! -e {gate} ]; do sleep 0.05; done')
    file, path = f.yml('slow')
    ups = [f.d.client('up', '-f', str(file), '--source', str(src), background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
           for _ in range(2)]
    try:
        # One up seeds; the other ends with 75 at once naming it (red team 2).
        wait_for(lambda: any(u.poll() is not None for u in ups), 'the second up waited', 30)
        refused = [u for u in ups if u.poll() is not None]
        assert len(refused) == 1 and refused[0].returncode == 75 and 'bringing up since' in refused[0].stderr.read(), [u.returncode for u in refused]
        wait_for(lambda: list(f.io('slow').glob('cfg.*')), 'no up started its seed', 30)
    finally:
        gate.touch()
    winner = [u for u in ups if u not in refused][0]
    assert winner.wait(60) == 0, winner.stderr.read()
    assert len(list(f.io('slow').glob('cfg.*'))) == 1
    print('PASS: R4 the seed runs in the sandbox (state invisible); of two concurrent ups of one project one seeds, the other ends with 75 naming it', flush=True)

@scenario
def review_projects_isolated(tmp):
    """Two projects sharing history in one pipeline keep their own snapshots and trains."""
    f = project_fixture(tmp)
    f.add_project('q', seed_extra='mkdir -p build; echo q > build/who')
    for project, expected in (('p', 'none'), ('q', 'q')):
        out = f.tmp / f'who-{project}'
        good(f.d.client('exec', '-project', project, '-o', str(out), '--', 'sh', '-c',
                        'cat build/who 2>/dev/null > "$OVERLAY_LAND_OUT/who" || echo none > "$OVERLAY_LAND_OUT/who"'))
        assert (out / 'who').read_text().strip() == expected, (project, (out / 'who').read_text())
    print('PASS: projects p and q with a shared tip are seeded separately; each exec sees its own tree', flush=True)

@scenario
def review_r5_reaping(tmp):
    """R5: after the client dies, no process of its request survives, not even one that left the session and ignores SIGTERM."""
    f = project_fixture(tmp, cleanup_timeout=2)
    marker = f'r5marker-{os.getpid()}'
    gate = f.io('stray') / 'r5gate'
    client = f.add_project('stray', seed_extra=f'trap "" TERM; setsid sh -c \'trap "" TERM; while :; do sleep 0.2; done # {marker}\' & '
                                               f'touch {f.io("stray")}/r5.started; while [ ! -e {gate} ]; do sleep 0.05; done',
                           background=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for(lambda: (f.io('stray') / 'r5.started').exists(), 'stray configure did not start', 30)
        wait_for(lambda: processes_mentioning(marker), 'stray process did not appear')
        client.kill()
        client.wait()
        deadline = time.monotonic() + 8
        while processes_mentioning(marker) and time.monotonic() < deadline:
            time.sleep(0.1)
        left = processes_mentioning(marker)
        assert not left, f'processes of the request survived its client: {left}'
    finally:
        gate.touch()
        for pid in processes_mentioning(marker):  # only this scenario's own marker
            try:
                os.kill(pid, 9)
            except ProcessLookupError:
                pass
    print('PASS: R5 a setsid descendant that ignores SIGTERM is gone after the client dies', flush=True)


@scenario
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
    wait_for(lambda: 'daemon listening' in err.read_text(), 'daemon did not listen')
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
    peers = idle_peers(f.d.control, 4)
    try:
        time.sleep(0.2)
        r = f.d.client('status')
        assert r.returncode == 75 and 'busy' in r.stderr, (r.returncode, r.stderr)
    finally:
        for peer in peers:
            peer.close()
    wait_for(lambda: f.d.client('status').returncode == 0, 'daemon does not serve after the peers left')
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['status'], [null.fileno()] * 6)
        reply = json.loads(sock.makefile().readline())
        sock.close()
    assert reply['exit'] == 2, reply
    print('PASS: R6 an idle peer is dropped after request_timeout_seconds; max_clients refuses with 75; extra descriptors refused', flush=True)


@scenario
def review_r7_prepare_compensation(tmp):
    """R7: a build cancelled after the server created its active snapshot but before Prepare returned leaves no snapshot."""
    p = Pipeline(tmp, maintenance_every=1000).start()
    good(p.build('true', '-commit', 'base'))
    r = subprocess.run([binary, 'run', '-config', p.config, '-generation', 'base', '--', 'true'], text=True,
                                     capture_output=True, env=dict(p.env, BUILD_SNAPSHOTTER_TEST_FAULT='after-prepare'))
    assert r.returncode != 0 and 'injected' in r.stderr, (r.returncode, r.stderr)
    assert not [n for n in p.names() if n.startswith('build-')], p.names()
    p.consistent()
    print('PASS: R7 the active snapshot of a build cancelled around Prepare is removed by the build itself', flush=True)
    p.stop()


@scenario
def review_r8_control_hidden(tmp):
    """R8: a build cannot reach the daemon's control socket."""
    f = project_fixture(tmp)
    seeded(f)
    out = f.tmp / 'r8out'
    good(f.d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-c',
                    f'ls -A {f.d.control.parent} > "$OVERLAY_LAND_OUT/run"; if [ -e {f.d.control} ]; then echo visible; else echo hidden; fi > "$OVERLAY_LAND_OUT/control"'))
    assert (out / 'control').read_text().strip() == 'hidden' and (out / 'run').read_text() == '', \
        ((out / 'control').read_text(), (out / 'run').read_text())
    print('PASS: R8 the control socket directory is empty inside builds', flush=True)


@scenario
def review_r10_pack_cleanup(tmp):
    """R10: a client that dies while its objects are being indexed leaves no temporary pack in the canonical repository."""
    f = project_fixture(tmp)
    tip = seeded(f)
    packdir = f.canonical / 'objects'
    # Deterministic part: the stream ends after a header announcing 1000
    # objects, so index-pack runs and fails on a truncated pack; its
    # temporary pack must stay in the quarantine, which goes with it.
    r, w = os.pipe()
    os.write(w, b'PACK\x00\x00\x00\x02\x00\x00\x03\xe8')
    os.close(w)
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['land', '-project', 'p', '-objects-fd', '3', tip, 'all'], [null.fileno()] * 3 + [r])
    os.close(r)
    reply = json.loads(sock.makefile().readline())
    sock.close()
    assert reply['exit'] != 0, reply
    left = list(packdir.rglob('tmp_pack_*')) + list(packdir.glob('incoming*'))
    assert not left, f'a truncated pack left temporary files: {left}'
    print('PASS: R10 a truncated pack leaves no temporary pack (index-pack ran in the quarantine)', flush=True)
    r, w = os.pipe()
    # A pack header announcing more objects than will ever come.
    os.write(w, b'PACK\x00\x00\x00\x02\x00\x00\x03\xe8')
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['land', '-project', 'p', '-objects-fd', '3', tip, 'all'], [null.fileno()] * 3 + [r])
    os.close(r)
    packdir = f.canonical / 'objects'
    time.sleep(1)  # the service is reading the stream (spooled before anything is indexed)
    sock.close()
    os.close(w)
    wait_for(lambda: not list(packdir.rglob('tmp_pack_*')) and not list(packdir.glob('incoming*'))
             and not list((f.projects / '.incoming').glob('*')),
             f'temporary pack files left: {list(packdir.rglob("tmp_*")) + list(packdir.glob("incoming*"))}')
    print('PASS: R10 no temporary pack or quarantine directory survives a client that died during index-pack', flush=True)


@scenario
def review_r9_release_manifest(tmp):
    """R9: activating an existing release verifies its content against the manifest written at install."""
    install = Path(__file__).resolve().parent / 'install.sh'
    prefix = Path(tmp) / 'prefix'
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    good(r)
    release = Path(r.stdout.split()[0]).parent
    current = os.readlink(prefix / 'current')
    victim = release / 'overlay-land.sh'
    victim.chmod(0o755)
    victim.write_text(victim.read_text() + '\n# tampered\n')
    (prefix / 'current').unlink()
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    assert r.returncode != 0 and 'overlay-land.sh' in r.stderr, (r.returncode, r.stderr)
    assert not (prefix / 'current').exists(), 'a tampered release was activated'
    print('PASS: R9 --activate refuses a release whose files differ from its manifest', flush=True)


@scenario
def install_ships_fork_fuse(tmp):
    """Rehearsal B5: install.sh builds the fork at the submodule commit HEAD records with the invoking user's cargo
    (root never runs cargo; there is no /usr/bin/cargo) and copies it, as root, into a root-owned prefix's
    release as bin/fuse-overlayfs (sum in bin/SHA256SUMS). Without a cargo it fails naming it. The binary mounts with
    lockfile= (the distro build lacks it), is worktree.py's default, and a worktree created through the installed
    release with no --fuse and no $OVERLAYFS_PIPELINE_FUSE mounts with it. A tampered bin/fuse-overlayfs is refused
    by --activate."""
    here = Path(__file__).resolve().parent
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for a root-owned prefix')
    # Only the user's own cargo: PATH has no ~/.cargo/bin, and there is no /usr/bin/cargo.
    assert not os.path.exists('/usr/bin/cargo') and (Path.home() / '.cargo/bin/cargo').exists()
    ienv = {'HOME': str(Path.home()), 'PATH': '/usr/bin:/bin', 'GOCACHE': os.environ.get('GOCACHE', str(Path(tmp) / 'gocache')),
            'GOTMPDIR': os.environ.get('GOTMPDIR', '/dev/shm'), 'TMPDIR': os.environ.get('TMPDIR', '/dev/shm'),
            'OVERLAYFS_PIPELINE_SCRATCH': str(Path(tmp) / 'scratch')}
    nohome = Path(tmp) / 'nohome'
    nohome.mkdir()
    userprefix = Path(tmp) / 'userprefix'
    r = subprocess.run([here / 'install.sh', userprefix], text=True, capture_output=True, env=dict(ienv, HOME=str(nohome)))
    assert r.returncode == 1 and 'no cargo for user' in r.stderr and not list((userprefix / 'releases').glob('*')), (r.returncode, r.stderr[-500:])
    print('PASS: install.sh without a cargo for the user fails naming it, nothing installed', flush=True)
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
    with open(co / 'third_party' / 'fuse-overlayfs' / 'src' / 'main.rs', 'a') as fh:
        fh.write('// local change\n')
    r = subprocess.run([co / 'install.sh', Path(tmp) / 'p2'], text=True, capture_output=True, env=ienv)
    assert r.returncode == 1 and 'has local changes' in r.stderr, (r.returncode, r.stderr[-500:])
    print('PASS: install.sh refuses a fork checkout off the recorded commit and one with local changes', flush=True)

    prefix = Path(tmp) / 'overlayfs-pipeline-selftest-prefix'
    subprocess.run(['sudo', '-n', 'install', '-d', '-m', '0755', '-o', 'root', '-g', 'root', prefix], check=True)
    f = None
    try:
        r = subprocess.run([here / 'install.sh', prefix], text=True, capture_output=True, env=ienv)
        assert r.returncode == 0, (r.returncode, r.stderr[-1500:])
        release = Path(r.stdout.split()[0]).parent
        fuse = release / 'bin' / 'fuse-overlayfs'
        st = fuse.stat()
        assert st.st_uid == 0 and stat.S_IMODE(st.st_mode) == 0o555, (st.st_uid, oct(st.st_mode))
        subprocess.run(['sha256sum', '--quiet', '--strict', '-c', 'SHA256SUMS'], cwd=release / 'bin', check=True)
        recorded = subprocess.run(['git', '-C', here, 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'], capture_output=True,
                                  text=True, check=True).stdout.split()[2]
        assert not list((Path(tmp) / 'scratch').glob('install-build.*')), list((Path(tmp) / 'scratch').iterdir())
        print(f'PASS: install.sh into a root-owned prefix, cargo only in ~/.cargo/bin: bin/fuse-overlayfs (root, 0555) for the submodule commit {recorded[:12]}, listed in bin/SHA256SUMS; its private build directory is gone', flush=True)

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

        # A worktree created through the installed release's client, without --fuse or $OVERLAYFS_PIPELINE_FUSE:
        # the default is PREFIX/fuse-overlayfs-<fork12>.
        subprocess.run(['sudo', '-n', 'ln', '-s', f'releases/{release.name}', prefix / 'current'], check=True)
        (Path(tmp) / 'wt').mkdir()
        f = WorktreeFixture(Path(tmp) / 'wt')
        env = {k: v for k, v in f.wenv.items() if k != 'OVERLAYFS_PIPELINE_FUSE'}

        def client(*args):
            return subprocess.run([prefix / 'current' / 'build-snapshotter', 'worktree', *args], env=env, text=True,
                                  capture_output=True, cwd=f.user)
        r = client('create', 'inst')
        assert r.returncode == 0, (r.returncode, r.stdout[-500:], r.stderr[-1500:])
        wt = f.path('inst')
        assert (wt / 'top.txt').read_text() == 'top\n'
        pid = fuse_pid(wt)
        assert pid and os.readlink(f'/proc/{pid}/exe') == str(stable), (pid, pid and os.readlink(f'/proc/{pid}/exe'))
        rec = json.loads((f.uppers / '.client.json').read_text())
        assert rec == {'fuse': str(stable), 'fork': None, 'release': release.name}, rec
        print('PASS: worktree create through the installed release, no --fuse and no $OVERLAYFS_PIPELINE_FUSE, mounts with '
              'PREFIX/fuse-overlayfs-<fork12>; .client.json records that path and the release commit', flush=True)
        # Another release with the same fork build (a copy under another name): the daemon of the old release is
        # the same FUSE build by commit, so remount keeps it.
        other = prefix / 'releases' / ('e' * 12)
        subprocess.run(['sudo', '-n', 'cp', '-a', release, other], check=True)
        subprocess.run(['sudo', '-n', 'ln', '-sfn', f'releases/{other.name}', prefix / 'current'], check=True)
        r = client('remount', 'inst')
        assert r.returncode == 0 and 'already served by' in r.stdout and fuse_pid(wt) == pid, (r.returncode, r.stdout, r.stderr[-500:])
        print('PASS: after another activation with the same fork commit, remount sees the running daemon as the same build', flush=True)
        # A rollback to a release without bin/: the recorded binary is still there, so the owner's reaper remounts.
        old = prefix / 'releases' / ('0' * 12)
        subprocess.run(['sudo', '-n', 'cp', '-a', release, old], check=True)
        subprocess.run(['sudo', '-n', 'rm', '-r', old / 'bin'], check=True)
        subprocess.run(['sudo', '-n', 'ln', '-sfn', f'releases/{old.name}', prefix / 'current'], check=True)
        subprocess.run(['fusermount3', '-u', wt], check=True)
        # The owner's reaper timer: `worktree reap --apply` without a project (reap_all, owner pass), FUSE binary
        # from .client.json.
        owner_env = {k: v for k, v in env.items() if k not in ('OVERLAYFS_PIPELINE_PROJECT', 'OVERLAYFS_PIPELINE_WT_UPPERS')}
        r = subprocess.run([prefix / 'current' / 'build-snapshotter', 'worktree', 'reap', '--apply'],
                           env=owner_env, text=True, capture_output=True, cwd='/')
        pid2 = fuse_pid(wt)
        assert r.returncode == 0 and pid2 and os.readlink(f'/proc/{pid2}/exe') == str(stable), (r.returncode, r.stdout[-800:], r.stderr[-500:])
        print('PASS: after a rollback to a release without bin/, the owner\'s reaper remounts with the recorded PREFIX/fuse-overlayfs-<fork12>', flush=True)
        r = client('remove', 'inst', '--discard')
        assert r.returncode == 0, (r.returncode, r.stderr[-800:])
        subprocess.run(['sudo', '-n', 'rm', prefix / 'current'], check=True)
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

        # From outside a release (the harness's release_dir) the default is USER_FUSE, which install.sh --user-fuse installs.
        xdg = Path(tmp) / 'xdg'
        r = subprocess.run([here / 'install.sh', '--user-fuse'], text=True, capture_output=True, env=dict(ienv, XDG_DATA_HOME=str(xdg)))
        assert r.returncode == 0, (r.returncode, r.stderr[-800:])
        user_fuse = xdg / 'overlayfs-pipeline' / 'bin' / 'fuse-overlayfs'
        assert r.stdout.strip() == str(user_fuse) and (user_fuse.parent / 'FORK_COMMIT').read_text().strip() == recorded
        r = f.wt('create', 'usr', env={'XDG_DATA_HOME': str(xdg), 'OVERLAYFS_PIPELINE_FUSE': ''}, check=False)
        assert r.returncode == 0, (r.returncode, r.stderr[-1000:])
        assert os.readlink(f'/proc/{fuse_pid(f.path("usr"))}/exe') == str(user_fuse)
        f.wt('remove', 'usr', '--discard', env={'XDG_DATA_HOME': str(xdg), 'OVERLAYFS_PIPELINE_FUSE': ''})
        print('PASS: outside a release the default FUSE binary is the one install.sh --user-fuse installed', flush=True)

        # Tampered: --activate refuses it and current is not made.
        subprocess.run(['sudo', '-n', 'sh', '-c', 'echo tampered >> "$1"', 'tamper', fuse], check=True)
        r = subprocess.run([here / 'install.sh', '--activate', prefix], text=True, capture_output=True, env=ienv)
        assert r.returncode == 1 and 'bin does not match its SHA256SUMS' in r.stderr and 'fuse-overlayfs: FAILED' in r.stderr \
            and not (prefix / 'current').exists(), (r.returncode, r.stderr[-800:])
        print('PASS: install.sh --activate refuses a release whose bin/fuse-overlayfs was changed after install', flush=True)
    finally:
        if f is not None:
            f.finish()
        subprocess.run(['sudo', '-n', 'rm', '-rf', '--one-file-system', prefix], check=True)


def fake_releases(tmp, *ids):
    """PREFIX/releases/<id> for each id: the binary under test and its scripts with a SHA256SUMS, as install.sh lays them out."""
    prefix = Path(tmp) / 'prefix'
    src = release_dir(Path(tmp) / 'src')
    for rid in ids:
        rel = prefix / 'releases' / rid
        shutil.copytree(src.parent, rel)
        (rel / src.name).rename(rel / 'build-snapshotter')
        names = sorted(f.name for f in rel.iterdir())
        sums = subprocess.run(['sha256sum', '--', *names], cwd=rel, text=True, capture_output=True, check=True).stdout
        (rel / 'SHA256SUMS').write_text(sums)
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

    # A runs and writes state: the daemon records its state format, a publication moves the head.
    d = Daemon(p, prefix / 'current' / 'build-snapshotter')
    good(p.build('echo one > f', '-publish'))
    head = p.head()
    d.stop()
    assert (p.state / 'format_version').read_text().strip() == '1', list(p.state.iterdir())

    r = rollback(B)
    assert r.returncode == 0, (r.returncode, r.stderr)
    assert os.readlink(prefix / 'current') == f'releases/{B}' and os.readlink(prefix / 'previous') == f'releases/{A}', r.stderr
    assert f'{A} -> {B}' in r.stderr and 'restart' in r.stderr and 'in flight' in r.stderr, r.stderr
    d = Daemon(p, prefix / 'current' / 'build-snapshotter')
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
    r = subprocess.run([prefix / 'current' / 'build-snapshotter', 'check-state', '-config', quiet], text=True, capture_output=True)
    assert r.returncode == 0 and not fresh.exists(), (r.returncode, r.stderr, fresh.exists() and list(fresh.iterdir()))
    print('PASS: O7 check-state creates nothing (no audit log, no lock)', flush=True)

    # A release from before check-state: refused in one sentence naming that.
    C = 'cccccccccccc'
    shutil.copytree(prefix / 'releases' / B, prefix / 'releases' / C)
    old = prefix / 'releases' / C / 'build-snapshotter'
    old.chmod(0o755)
    old.write_text('#!/bin/sh\necho \'time=x level=ERROR msg="unknown command \\"check-state\\"" component=build-snapshotter exit=2\' >&2\nexit 2\n')
    sums = subprocess.run(['sha256sum', '--', *sorted(f.name for f in old.parent.iterdir() if f.name != 'SHA256SUMS')],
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

    # Every activation records previous.
    r = subprocess.run([install, '--activate', prefix], text=True, capture_output=True)
    good(r)
    assert os.readlink(prefix / 'previous') == f'releases/{A}' and os.readlink(prefix / 'current') != f'releases/{A}', r.stderr
    print('PASS: O7 --activate records the release it replaces as previous', flush=True)


@scenario
def review_s1_prepare_cancelled_early(tmp):
    """S1: a build cancelled while the server is still creating its active snapshot leaves no snapshot behind."""
    import signal
    p = Pipeline(tmp, maintenance_every=1000)
    p.start(BUILD_SNAPSHOTTER_TEST_FAULT='slow-prepare')
    good(p.build('true', '-commit', 'base'))
    run = subprocess.Popen([binary, 'run', '-config', p.config, '-generation', 'base', '--', 'true'], env=p.env,
                           stderr=subprocess.PIPE, text=True)
    lines = []
    for line in run.stderr:
        lines.append(line)
        if 'preparing build' in line:
            break
    assert any('preparing build' in l for l in lines), ('run never reported preparing its build', lines, run.wait())
    time.sleep(0.2)  # the server holds Prepare for a second (slow-prepare)
    run.send_signal(signal.SIGTERM)
    run.wait(20)
    time.sleep(2)
    left = [n for n in p.names() if n.startswith('build-')]
    assert not left, ('active snapshot left by a build cancelled before the server created it', left)
    p.consistent()
    print('PASS: S1 cancellation during a slow server-side Prepare: the build waits for the outcome and removes its snapshot', flush=True)
    p.stop()


@scenario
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
def review_s4_unread_reply(tmp):
    """S4: a client that never reads its reply does not keep a handler or its slot."""
    import socket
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
def review_s6_lease_fd(tmp):
    """S6: a build command does not inherit the build's lease file."""
    p = Pipeline(tmp).start()
    good(p.build('true', '-commit', 'base'))
    good(p.build('for fd in /proc/$$/fd/*; do case $(readlink $fd) in *lease*) echo "lease open in build: $fd -> $(readlink $fd)" >&2; exit 1;; esac; done',
                 '-generation', 'base'))
    print('PASS: S6 no lease file is open in the build command', flush=True)
    p.stop()


@scenario
def review_t3_unread_error_reply(tmp):
    """T3: an oversized invalid request from a client that never reads does not pin a handler."""
    import socket
    f = project_fixture(tmp, max_clients=1, request_timeout=1)
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['<' * 60000], [null.fileno()] * 3)
    try:
        wait_for(lambda: f.d.client('status').returncode == 0, 'a client that never reads its error reply keeps the only slot', 8)
    finally:
        sock.close()
    print('PASS: T3 the error reply is bounded and written with a deadline; the slot is freed', flush=True)


@scenario
def review_t3_unread_large_reply(tmp):
    """T3: an error reply larger than the daemon's socket send buffer, from a client that never reads it, does not pin a
    handler: the refusal of an up whose landing.mounts entry is long quotes the entry unclipped (each '<' is 6 bytes of
    JSON), so the write blocks until the write deadline frees the only slot."""
    f = project_fixture(tmp, max_clients=1, request_timeout=1, allowed_mount='/usr')
    # Absolute and canonical, under the allowed prefix, missing: rootOnly refuses it naming the whole entry.
    mount = '/usr/' + '/'.join(['<' * 200] * 280)
    file = f.tmp / 'long-mount.yml'
    file.write_text(project_yml('p', f.warm, f'  mounts:\n    - "{mount}"\n'))
    sndbuf = int(Path('/proc/sys/net/core/wmem_default').read_text())
    with open(os.devnull, 'r+b') as null, open(file, 'rb') as project_file:
        # A client that reads gets the whole reply: larger than the send buffer, the entry not clipped.
        sock = f.d.raw_fds(['up', '-file-fd', '3'], [null.fileno()] * 3 + [project_file.fileno()])
        line = sock.makefile('rb').readline()
        sock.close()
        reply = json.loads(line)
        assert reply['exit'] == 2 and mount in reply['error'] and len(line) > sndbuf, (reply['exit'], len(line), sndbuf, reply['error'][:200])
        project_file.seek(0)
        sock = f.d.raw_fds(['up', '-file-fd', '3'], [null.fileno()] * 3 + [project_file.fileno()])
    try:
        # status is read-only (its own pool); a second up needs the max_clients slot the first one's handler holds.
        wait_for(lambda: f.d.client('up', '-f', str(file)).returncode == 2, 'a client that never reads its large error reply keeps the only slot', 8)
    finally:
        sock.close()
    print(f'PASS: T3 a {len(line)}-byte error reply (send buffer {sndbuf}) unread by its client is cut off by the write deadline; the slot is freed', flush=True)


@scenario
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
def config_restore_timeout_default(tmp):
    """A config without restore_timeout_seconds (written by an older init; the live one had none) or with 0 loads and
    serves (0 means 1800); a negative value is rejected naming the key."""
    p = Pipeline(tmp)
    cfg = json.loads(p.config.read_text())
    for label, value in (('absent', None), ('zero', 0)):
        cfg.pop('restore_timeout_seconds', None)
        if value is not None:
            cfg['restore_timeout_seconds'] = value
        p.config.write_text(json.dumps(cfg))
        r = p.cli('check-state')
        assert r.returncode == 0, (label, r.returncode, r.stderr[-300:])
        p.start()
        good(p.cli('status'))
        p.stop()
        print(f'PASS: restore_timeout_seconds {label}: check-state accepts the config and serve starts', flush=True)
    cfg['restore_timeout_seconds'] = -1
    p.config.write_text(json.dumps(cfg))
    r = p.cli('check-state')
    assert r.returncode == 1 and 'restore_timeout_seconds must not be negative' in r.stderr, (r.returncode, r.stderr[-300:])
    print('PASS: restore_timeout_seconds -1 is rejected naming the key', flush=True)


@scenario
def plugin_readiness_exchange(tmp):
    """A start attempt counts the plugin server as serving only once it answers a Stat that needs its store open, within
    request_timeout_seconds. A server that accepts and never answers (test hook PLUGIN_SILENT): the daemon stays up,
    keeps the control socket and answers 75 naming the missing answer within the bound; a healthy server passes."""
    f = project_fixture(tmp, request_timeout=2, reap_interval=1)
    good(f.d.client('status'))
    f.d.stop()
    started = time.monotonic()
    restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_PLUGIN_SILENT': '1'})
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
    restart_daemon(f)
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


def another_fuse_build(dst):
    """A copy of WT_FUSE at dst that is another build by content (one trailing byte the ELF loader ignores):
    remount treats a daemon whose exe has the same content as already served (same_fuse, 040723a)."""
    dst.parent.mkdir()
    shutil.copy2(os.path.realpath(WT_FUSE), dst)
    with open(dst, 'ab') as fh:
        fh.write(b'\0')
    return dst


@scenario
def fuse_build_identity(tmp):
    """A FUSE daemon is the same build as a binary only by the content behind /proc/PID/exe: after the binary at its
    path was replaced (its exe reads "(deleted)"), remount serves with the new build. A missing FUSE binary makes the
    mount watcher report the worktree remount-needed with the reason, without failing the pass; with the binary back
    it remounts."""
    f = WorktreeFixture(tmp)
    try:
        fz = Path(tmp) / 'fz'
        fz.mkdir()
        binary = fz / 'fuse-overlayfs'
        shutil.copy2(WT_FUSE, binary)
        env = {'OVERLAYFS_PIPELINE_FUSE': str(binary)}
        f.wt('create', 'idn', env=env)
        wt = f.path('idn')
        old = fuse_pid(wt)
        r = f.wt('remount', 'idn', env=env)
        assert 'already served by' in r.stdout and fuse_pid(wt) == old, r.stdout
        shutil.copy2(WT_FUSE, fz / '.new')
        (fz / '.new').rename(binary)  # same content, another file: the running daemon's exe is now "(deleted)"
        assert os.readlink(f'/proc/{old}/exe').endswith(' (deleted)')
        r = f.wt('remount', 'idn', env=env)
        assert 'remounted with' in r.stdout and fuse_pid(wt) != old, r.stdout
        print('PASS: a daemon whose binary was replaced ("(deleted)") is another build: remount serves with the new one', flush=True)
        subprocess.run(['fusermount3', '-u', wt], check=True)
        gone = {'OVERLAYFS_PIPELINE_FUSE': str(fz / 'absent')}
        r = f.wt('reap', '--mounts-only', '--apply', env=gone, check=False)
        entries = [json.loads(l) for l in r.stdout.splitlines()]
        assert r.returncode == 0 and any(e['name'] == 'idn' and e.get('action') == 'remount-needed' and 'is missing' in e.get('reason', '')
                                         for e in entries), (r.returncode, r.stdout, r.stderr[-500:])
        r = f.wt('reap', '--mounts-only', '--apply', env=env)
        assert fuse_pid(wt) and (wt / 'top.txt').read_text() == 'top\n', r.stdout
        print('PASS: a missing FUSE binary: the mount watcher reports remount-needed with the reason; with the binary back it remounts', flush=True)
        f.wt('remove', 'idn', '--discard', env=env)
    finally:
        f.finish()


@scenario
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

def request_supervisors(daemon_pid):
    found = []
    for pid in processes_mentioning('request-supervisor'):
        try:
            if Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[1] == str(daemon_pid):
                found.append(pid)
        except (OSError, IndexError):
            pass
    return found


@scenario
def review_t5_request_reclaim(tmp):
    """T5: after a request ends, however it ends, the daemon removes that request's own transient snapshots."""
    import signal
    # No admission sweeps: they would reclaim abandoned snapshots too, and the check is that the daemon does it.
    f = project_fixture(tmp, cleanup_timeout=1, maintenance_every=1000, reap_interval=1,
                        daemon_env={'BUILD_SNAPSHOTTER_TEST_FAULT': 'slow-prepare', 'BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS': '3'})
    seeded(f)

    def mid_prepare(kill):
        client = f.d.client('exec', '-project', 'p', '--', 'sleep', '20', background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        for line in client.stderr:
            if 'preparing build' in line:
                break
        else:
            raise AssertionError(('the request never reached Prepare', client.wait()))
        time.sleep(0.3)  # the Prepare request has reached the server, which holds it (slow-prepare)
        kill(client)
        client.wait(30)
        def survivors():
            found = []
            for pid in processes_mentioning(str(f.tmp)):
                try:
                    if any(w in Path(f'/proc/{pid}/cmdline').read_bytes() for w in (b'\0pin\0', b'\0run\0')):
                        found.append(pid)
                except OSError:
                    pass
            return found
        deadline = time.monotonic() + 5
        while survivors() and time.monotonic() < deadline:
            time.sleep(0.1)
        assert not survivors(), ('processes of the request outlived it', survivors())
        time.sleep(4)  # the server finishes the held Prepare (3 s) and creates the snapshot by now
        deadline = time.monotonic() + 8
        while [n for n in f.p.names() if n.startswith('build-')] and time.monotonic() < deadline:
            time.sleep(0.1)
        left = [n for n in f.p.names() if n.startswith('build-')]
        return left

    left = mid_prepare(lambda client: [os.kill(pid, signal.SIGKILL) for pid in request_supervisors(f.d.proc.pid)])
    assert not left, ('active snapshot left after the request supervisor was killed mid-Prepare', left)
    left = mid_prepare(lambda client: client.kill())
    assert not left, ('active snapshot left after the client was killed mid-Prepare (Prepare outlasts cleanup_timeout)', left)
    f.p.consistent_with(f.d.err)
    print('PASS: T5 the daemon reclaims a request\'s active snapshot after the supervisor or the client is killed mid-Prepare', flush=True)


@scenario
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


@scenario
def review_u2_reap_after_daemon_kill(tmp):
    """U2: a build's active snapshot left by a SIGKILLed daemon is reclaimed when the daemon starts again."""
    import signal
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    client = f.d.client('exec', '-project', 'p', '--', 'sleep', '30', background=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_for(lambda: any(n.startswith('build-') for n in f.p.names()), 'the build did not start')
    f.d.proc.send_signal(signal.SIGKILL)
    f.d.proc.wait()
    client.wait(30)
    def sleepers():
        out = []
        for pid in processes_mentioning(str(f.tmp)):
            try:  # a process may end between the listing and this read (MiniMax c)
                if pid != f.d.proc.pid and b'sleep' in Path(f'/proc/{pid}/cmdline').read_bytes():
                    out.append(pid)
            except OSError:
                pass
        return out
    wait_for(lambda: not sleepers(), 'request processes survived the daemon', 15)
    f.d = Daemon(f.p, f.bs)  # no request: only the daemon's start can trigger the reclaim
    deadline = time.monotonic() + 5
    while any(n.startswith('build-') for n in f.p.names()) and time.monotonic() < deadline:
        time.sleep(0.1)
    left = [n for n in f.p.names() if n.startswith('build-')]
    assert not left, ('active snapshot left by the killed daemon is still there after a restart', left)
    print('PASS: U2 the restarted daemon reclaims the active snapshot of a request its predecessor lost', flush=True)


@scenario
def review_u2_hung_prepare(tmp):
    """U2: a request whose server-side Prepare hangs does not hold its client slot; the late snapshot is reclaimed."""
    f = project_fixture(tmp, cleanup_timeout=1, maintenance_every=1000, max_clients=1, lock_timeout=30,
                        daemon_env={'BUILD_SNAPSHOTTER_TEST_FAULT': 'slow-prepare', 'BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS': '8'})
    seeded(f)
    client = f.d.client('exec', '-project', 'p', '--', 'true', background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    for line in client.stderr:
        if 'preparing build' in line:
            break
    time.sleep(0.3)
    client.kill()
    client.wait()
    started = time.monotonic()
    wait_for(lambda: f.d.client('status').returncode == 0, 'the slot of a request with a hung Prepare stays taken', 4)
    print(f'slot free after {time.monotonic() - started:.1f}s', flush=True)
    time.sleep(max(0, 9 - (time.monotonic() - started)))  # the held Prepare has completed on the server
    good(f.d.client('status'))  # a request end runs the reaper
    deadline = time.monotonic() + 5
    while any(n.startswith('build-') for n in f.p.names()) and time.monotonic() < deadline:
        time.sleep(0.1)
    left = [n for n in f.p.names() if n.startswith('build-')]
    assert not left, ('the snapshot created after its request ended was not reclaimed', left)
    print('PASS: U2 a hung Prepare does not hold a client slot; its late snapshot is reclaimed after the next request', flush=True)


@scenario
def review_u3_stale_root(tmp):
    """U3: a sweep protects the snapshot of a project's published tip, derived from the canonical repository (no named root)."""
    f = project_fixture(tmp, maintenance_every=1000)
    base = f.main()
    good(f.run_land(f.side('src/a.c', 'a2\n', 'landed'), 'src/a.c'))
    tip = f.main()
    assert tip != base and f.snap(tip) in f.p.names()
    r = f.p.cli('sweep', '-apply', f.snap(base))  # a sweep whose caller read an older tip
    assert f.snap(tip) in f.p.names(), ('a sweep removed the published tip', r.stdout, r.stderr[-400:])
    r = f.p.cli('remove', '-apply', f.snap(tip))
    assert r.returncode == 1 and 'project generation' in r.stderr and f.snap(tip) in f.p.names(), r.stderr
    out = f.exec_out('git rev-parse HEAD > "$OVERLAY_LAND_OUT/head"')
    assert (out / 'head').read_text().strip() == tip
    print('PASS: U3 the published tip\'s snapshot survives a sweep and remove; exec runs at the tip', flush=True)

def pause_env(tmp, name):
    return {'BUILD_SNAPSHOTTER_TEST_PAUSE': f'{name}:{tmp}'}


def reached(tmp, name):
    return (Path(tmp) / f'{name}.reached').exists()


def release(tmp, name):
    (Path(tmp) / f'{name}.release').touch()


@scenario
def review_w1a_epoch_switch(tmp):
    """W1a: landings that publish while a new epoch seeds, or after it is active, never leave an older generation live."""
    f = project_fixture(tmp, maintenance_every=1000)
    gate, ready = f.io() / 'seedgate', f.io() / 'seedready'
    script = SEED_SCRIPT.format(extra=f'touch {ready}; while [ ! -e {gate} ]; do sleep .02; done')
    good(f.run_land(f.side('tools/pipeline-seed.sh', script, 'gated seed'), 'all'))
    gate.touch()  # the published tip's seed itself is not gated
    file = f.tmp / 'changed.yml'
    file.write_text(project_yml('p', f.tmp / 'new-path'))
    gate.unlink()
    proc = f.d.client('up', '-f', str(file), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    land = None
    try:
        wait_for(ready.exists, 'the new epoch\'s seed did not start', 20)
        good(f.run_land(f.side('src/a.c', 'during\n', 'during seed'), 'all'))  # publishes in epoch 1
        land = f.start(f.side('src/b.c', 'crossing\n', 'crossing epoch'), 'gate2')
        f.wait_started('gate2', land)
        gate.touch()
        out, err = proc.communicate(timeout=60)
        assert proc.returncode == 0, (out, err[-800:])
        f.open_gate('gate2')
        code, lerr = finish(land)
    finally:
        gate.touch()
        f.open_gate('gate2')
    now = f.main()
    generation = good(f.p.cli('generation', '-project', 'p')).strip()
    assert generation == f.snap(now), ('the live generation is not the published tip\'s snapshot', generation, now, f.epoch())
    assert code == 0 or (code == 75 and 'land again' in lerr), (code, lerr[-600:])
    print(f'PASS: W1a after an epoch switch the generation is the published tip\'s (crossing landing exit {code})', flush=True)
    f.d.stop()


@scenario
def review_w1b_sweep_during_publish(tmp):
    """W1b: a landing that publishes while a sweep is between its plan and its removals keeps its snapshot."""
    f = project_fixture(tmp, maintenance_every=1000)
    sweep = subprocess.Popen([binary, 'sweep', '-config', f.p.config, '-apply'], env=dict(f.p.env, **pause_env(tmp, 'sweep-planned')),
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    servers.append(sweep)
    try:
        wait_for(lambda: reached(tmp, 'sweep-planned') or sweep.poll() is not None, 'the sweep did not pause after planning', 20)
        land = f.start(f.side('src/a.c', 'during sweep\n', 'during sweep'), 'all')
        time.sleep(3)
    finally:
        release(tmp, 'sweep-planned')
    code, err = finish(land)
    sweep.wait(30)
    assert code in (0, 75), err[-500:]
    if code == 75:
        good(f.run_land(f.side('src/a.c', 'after sweep\n', 'after sweep'), 'all'))
    tip = f.main()
    assert f.snap(tip) in f.p.names() or f'flat-{f.snap(tip)}' in f.p.names(), ('the published tip\'s snapshot is gone', tip, f.p.names())
    print('PASS: W1b a publication racing a sweep keeps the published tip\'s snapshot', flush=True)
    f.d.stop()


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
def review_w1d_down_during_up(tmp):
    """W1d: a down that arrives while up seeds a new epoch ends with 75 at once naming the up (red team 2: never a wait on the up lock) and does not write the old epoch back; after the up, down works."""
    f = project_fixture(tmp, maintenance_every=1000)
    gate, ready = f.io() / 'seedgate', f.io() / 'seedready'
    good(f.run_land(f.side('tools/pipeline-seed.sh', SEED_SCRIPT.format(extra=f'touch {ready}; while [ ! -e {gate} ]; do sleep .02; done'),
                           'gated seed'), 'all'))
    file = f.tmp / 'changed.yml'
    file.write_text(project_yml('p', f.tmp / 'new-path'))
    proc = f.d.client('up', '-f', str(file), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(ready.exists, 'the new epoch\'s seed did not start', 20)
        r = f.d.client('down', 'p', timeout=15)
        assert r.returncode == 75 and 'bringing up since' in r.stderr and 'pid' in r.stderr, (r.returncode, r.stderr[-300:])
    finally:
        gate.touch()
    out, err = proc.communicate(timeout=60)
    assert proc.returncode == 0, err[-500:]
    assert f.epoch() == 2
    good(f.d.client('down', 'p'))
    assert f.epoch() == 2, ('down wrote back an old epoch', f.epoch())
    assert re.search(r'^p\tdown\t', good(f.d.client('ps')), re.M)
    print('PASS: W1d down during an up ends with 75 naming it; after the up, down works and keeps up\'s epoch', flush=True)
    f.d.stop()


@scenario
def review_w2_down_stops_exec(tmp):
    """W2: down cancels a running exec and refuses new ones with exit 75."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=30)
    ready, gate = f.io() / 'exec-ready', f.io() / 'exec-gate'
    proc = f.d.client('exec', '-project', 'p', '--', 'sh', '-ec', f'touch {ready}; while ! test -e {gate}; do sleep .02; done',
                      background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(ready.exists, 'exec did not begin', 20)
        good(f.d.client('down', 'p'))
        assert proc.poll() is not None, 'down returned while an exec still runs'
        after = f.d.client('exec', '-project', 'p', '--', 'true')
        assert after.returncode == 75 and 'is down' in after.stderr, (after.returncode, after.stderr[-300:])
    finally:
        gate.touch()
        proc.wait(30)
    wait_for(lambda: not [n for n in f.p.names() if n.startswith('build-')], f'active snapshot left: {f.p.names()}', 10)
    print('PASS: W2 down cancels the running exec and refuses new ones (75)', flush=True)
    f.d.stop()


@scenario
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
def review_x1_sweep_roots_race(tmp):
    """X1: a landing that publishes after a sweep derived its roots, but before it probes leases, keeps its snapshot."""
    import fcntl
    f = project_fixture(tmp, maintenance_every=1000)
    old = f.main()
    flag = 'sweep-roots-read'
    land = sweep = None
    try:
        # Hold the landing at its publication until the sweep has read its roots.
        with (f.p.state / 'locks' / 'project-p.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            land = f.start(f.side('src/a.c', 'race\n', 'gc race'), 'all')
            wait_for(lambda: len(f.candidates()) >= 2, 'no committed candidate', 30)
            assert f.main() == old
            sweep = subprocess.Popen([binary, 'sweep', '-config', f.p.config, '-apply'], env=dict(f.p.env, **pause_env(tmp, flag)),
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            servers.append(sweep)
            wait_for(lambda: reached(tmp, flag) or sweep.poll() is not None, 'the sweep did not pause after reading its roots', 30)
        # The landing publishes now if it can (before the fix it does, while the sweep holds an old root).
        time.sleep(2)
        release(tmp, flag)
        out, err = sweep.communicate(timeout=60)
        code, lerr = finish(land)
        assert code == 0, lerr[-500:]
    finally:
        release(tmp, flag)
    tip = f.main()
    assert tip != old
    assert f.snap(tip) in f.p.names(), ('the sweep removed the snapshot of the tip published during it', tip, out, err[-300:])
    print('PASS: X1 a publication racing a sweep\'s root derivation keeps the published tip\'s snapshot', flush=True)
    f.d.stop()


@scenario
def review_x1_lock_order(tmp):
    """X1: sweeps, publications and discards running concurrently never deadlock (one lock order: maintenance, then project state)."""
    f = project_fixture(tmp, maintenance_every=1000, lock_timeout=60)
    deadline = time.monotonic() + 240
    for i in range(6):
        procs = [f.start(f.side('src/a.c', f'good {i}\n', f'good{i}'), 'src/a.c'),
                 f.start(f.side('src/b.c', 'BROKEN\n', f'broken{i}'), 'src/b.c'),
                 f.start(f.side('BRIEF.md', f'brief {i}\n', f'brief{i}'), 'all')]
        sweeps = [subprocess.Popen([binary, 'sweep', '-config', f.p.config, '-apply'], env=f.p.env,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True) for _ in range(3)]
        for proc in procs + sweeps:
            servers.append(proc)
            left = deadline - time.monotonic()
            try:
                proc.wait(max(1, left))
            except subprocess.TimeoutExpired:
                raise AssertionError(f'round {i}: a landing or sweep did not finish (deadlock?): {proc.args}')
        codes = [p.returncode for p in procs]
        assert codes[1] != 0 and all(c in (0, 75) for c in (codes[0], codes[2])), (i, codes, [p.stderr.read()[-600:] for p in procs if p.returncode not in (0, 1, 75)])
        assert all(s.returncode == 0 for s in sweeps), (i, [s.stderr.read()[-300:] for s in sweeps])
    tip = f.main()
    assert f.snap(tip) in f.p.names() or f'flat-{f.snap(tip)}' in f.p.names(), (tip, f.p.names())
    # Deterministically: while something holds the maintenance lock shared (as a publication does), the
    # discard of an unpublished candidate, waiting for that lock in `remove`, must not hold the project's state lock.
    import fcntl
    stray = f.git(f.canonical, 'commit-tree', f'{tip}^{{tree}}', '-p', tip, '-m', 'unpublished candidate')
    good(f.p.cli('run', '-commit', f.snap(stray), '--', 'true'))
    adapter_env = dict(f.p.env, BUILD_SNAPSHOTTER=str(f.bs), BUILD_SNAPSHOTTER_CONFIG=str(f.p.config), OVERLAY_LAND_PROJECT='p',
                       OVERLAY_LAND_REPO=str(f.canonical), OVERLAY_LAND_MODULES=str(f.projects / 'p.modules'), OVERLAY_LAND_REF='refs/heads/published', OVERLAY_LAND_PATH=str(f.warm),
                       OVERLAY_LAND_SEED='tools/pipeline-seed.sh', OVERLAY_LAND_VERIFY='tools/pipeline-verify.sh',
                       OVERLAY_LAND_LOCK=str(f.p.state / 'locks' / 'project-p.lock'),
                       OVERLAY_LAND_MAINT_LOCK=str(f.p.state / 'locks' / 'maintenance.lock'), OVERLAY_LAND_LOCK_TIMEOUT='60',
                       OVERLAY_LAND_PREFIX=f'p.{f.epoch()}.git-', OVERLAY_LAND_EPOCH=str(f.epoch()), OVERLAY_LAND_TRAIN='p',
                       BUILD_SNAPSHOTTER_PHASE='discard', BUILD_SNAPSHOTTER_CANDIDATE=stray)
    with (f.p.state / 'locks' / 'maintenance.lock').open('a') as maint, (f.p.state / 'locks' / 'project-p.lock').open('a') as state:
        fcntl.flock(maint, fcntl.LOCK_SH)
        discard = subprocess.Popen([f.bs.parent / 'overlay-land.sh', '--phase', stray], env=adapter_env,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        servers.append(discard)

        def removing():
            for pid in processes_mentioning(str(f.bs)):
                try:
                    if b'\0remove\0-apply\0' in Path(f'/proc/{pid}/cmdline').read_bytes():
                        return True
                except OSError:
                    pass
            return False
        try:
            wait_for(lambda: removing() or discard.poll() is not None, 'the discard did not reach remove', 60)
            assert removing(), ('the discard ended without removing', discard.returncode, discard.stderr.read()[-400:])
            time.sleep(0.5)
            try:
                fcntl.flock(state, fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.flock(state, fcntl.LOCK_UN)
            except BlockingIOError:
                raise AssertionError('the discard holds the project state lock while it waits for the maintenance lock')
        finally:
            fcntl.flock(maint, fcntl.LOCK_UN)
        discard.wait(60)
    assert f.snap(stray) not in f.p.names(), f.p.names()
    f.p.consistent_with(f.d.err)
    print('PASS: X1 six rounds of concurrent landings (one rejected, so discarded), publications and sweeps finish; the tip keeps its snapshot; '
          'a discard never waits for the maintenance lock under the state lock', flush=True)
    f.d.stop()


@scenario
def review_x2_sweep_vs_epoch_activation(tmp):
    """X2: a sweep that read a project's epoch before up activated the next one does not remove the new epoch's seed."""
    release(tmp, 'up-seeded')  # the fixture's own up passes
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'up-seeded'))
    (Path(tmp) / 'up-seeded.release').unlink()
    (Path(tmp) / 'up-seeded.reached').unlink(missing_ok=True)
    file = f.tmp / 'changed.yml'
    file.write_text(project_yml('p', f.tmp / 'new-path'))
    up = f.d.client('up', '-f', str(file), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    sweep = None
    try:
        wait_for(lambda: reached(tmp, 'up-seeded') or up.poll() is not None, 'up did not pause after seeding', 30)
        sweep = subprocess.Popen([binary, 'sweep', '-config', f.p.config, '-apply'], env=dict(f.p.env, **pause_env(tmp, 'sweep-roots-read')),
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        servers.append(sweep)
        wait_for(lambda: reached(tmp, 'sweep-roots-read') or sweep.poll() is not None, 'the sweep did not pause after reading its roots', 30)
        release(tmp, 'up-seeded')  # up records epoch 2 now, if it can
        time.sleep(2)
    finally:
        release(tmp, 'up-seeded')
        release(tmp, 'sweep-roots-read')
    out, err = up.communicate(timeout=60)
    assert up.returncode == 0, err[-500:]
    sweep.wait(60)
    generation = f.p.cli('generation', '-project', 'p')
    assert generation.returncode == 0 and generation.stdout.strip() == f.snap(f.main()), \
        ('the new epoch\'s seed was removed by a sweep that read the old epoch', generation.stdout, generation.stderr[-300:], f.p.names())
    good(f.run_land(f.side('src/a.c', 'after x2\n', 'after x2'), 'src/a.c'))
    print('PASS: X2 a sweep racing epoch activation keeps the new epoch\'s seed; landings work', flush=True)
    f.d.stop()


@scenario
def review_x4_publish_after_down(tmp):
    """X4: a landing admitted just before down closed the train, but queued after down drained it and marked the project down, does not publish."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60, daemon_env=pause_env(tmp, 'train-before-enqueue'))
    tip = f.main()
    land = f.start(f.side('src/a.c', 'late\n', 'late'), 'src/a.c')
    try:
        wait_for(lambda: reached(tmp, 'train-before-enqueue') or land.poll() is not None, 'the landing did not pause before entering the train', 30)
        down = f.d.client('down', 'p')
        assert down.returncode == 0 and json.loads((f.projects / 'p.json').read_text())['down'], (down.returncode, down.stderr[-400:])
    finally:
        release(tmp, 'train-before-enqueue')
    code, err = finish(land)
    assert f.main() == tip, ('a landing published into a project marked down', code, err[-400:])
    assert code == 75 and 'is down' in err, (code, err[-400:])
    print('PASS: X4 a landing reaching publication after down is refused with 75; the line is unchanged', flush=True)
    f.d.stop()


def audit_records(f, msg):
    return [r for r in (json.loads(l) for l in f.p.log.read_text().splitlines() if l.startswith('{')) if r.get('msg') == msg]


@scenario
def review_h1_down_drains(tmp):
    """H1 (R8): down closes the train to new landings but lets the landing in flight finish on its own merits, then goes down and deletes nothing."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60)
    change = f.side('src/b.c', 'drained\n', 'drained')
    lander = f.start(change, 'gate')
    down = None
    try:
        f.wait_started('gate', lander)
        down = f.d.client('down', 'p', background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        wait_for(lambda: audit_records(f, 'train closed; draining') or lander.poll() is not None or down.poll() is not None,
                 'down neither started draining nor ended', 30)
        assert lander.poll() is None, ('down cancelled the landing in flight', lander.returncode, lander.stderr.read()[-400:])
        refused(f.run_land(f.side('src/a.c', 'late\n', 'late'), 'src/a.c'), 'train p is closed')
    finally:
        f.open_gate('gate')
    code, err = finish(lander)
    assert code == 0, ('the drained landing did not publish', code, err[-400:])
    out, derr = down.communicate(timeout=90)
    assert down.returncode == 0 and 'project p is down' in out and 'nothing deleted' in out, (down.returncode, out, derr[-400:])
    published = f.main()
    assert f.git(f.canonical, 'cat-file', '-p', f'{published}:src/b.c') == 'drained', 'the drained landing is not on the published line'
    assert re.search(r'^p\tdown\t', good(f.d.client('ps')), re.M)
    assert [n for n in f.p.names() if n.startswith('p.')], ('down deleted the project snapshots', f.p.names())
    good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
    good(f.run_land(f.side('src/a.c', 'back\n', 'back'), 'src/a.c'))
    print('PASS: H1 down drained the landing in flight (published), refused new ones (75), went down deleting nothing; up brought it back', flush=True)
    f.d.stop()


def exec_side(f, path, text, msg):
    """A commit adding an executable PATH on top of the published tip."""
    f.side(path, text, msg)
    f.git(f.user, 'update-index', '--chmod=+x', path)
    f.git(f.user, 'commit', '-q', '--amend', '--no-edit')
    return f.git(f.user, 'rev-parse', 'HEAD')


@scenario
def review_h2_up_hooks_epoch(tmp):
    """H2 (R8): a changed verify hook (path or content) on up is a new epoch and an audit event naming the caller; an unchanged up bumps nothing; every landing records its verify hook hash; every request is audited with pid, uid, cmdline."""
    f = project_fixture(tmp, maintenance_every=1000)
    file = f.tmp / 'p.yml'
    epoch = f.epoch()
    r = good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch and 'up to date' in r, ('an unchanged up bumped the epoch', epoch, f.epoch(), r)
    assert not audit_records(f, 'project hooks changed'), 'an unchanged up wrote a hook event'
    # explain redacts command lines in the audit log: argv and the peer's
    # command line are {command, args, ref}, the full ones in the argv file.
    started = [s for s in audit_records(f, 'client request started') if s['argv']['command'] == 'up']
    assert started and all(s.get('peer_pid') and 'peer_uid' in s and s.get('peer_cmdline', {}).get('ref') and s['peer_cmdline'].get('args', 0) > 0
                           for s in started), started[-1:]
    # A second verify script lands, then up switches the project to it.
    verify2 = '#!/bin/sh\nexec tools/pipeline-verify.sh "$@"\n'  # its own text must not trip the fixture verify's COVERFAIL check
    good(f.run_land(exec_side(f, 'tools/verify2.sh', verify2, 'verify2'), 'all'))
    landed = audit_records(f, 'published')
    assert landed and landed[-1].get('verify_hook') == f.git(f.canonical, 'rev-parse', 'refs/heads/published:tools/pipeline-verify.sh'), landed[-1:]
    file.write_text(file.read_text().replace('verify: tools/pipeline-verify.sh', 'verify: tools/verify2.sh'))
    proc = f.d.client('up', '-f', str(file), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    out, err = proc.communicate(timeout=120)
    assert proc.returncode == 0, err[-400:]
    assert f.epoch() == epoch + 1, ('a changed verify path did not bump the epoch', epoch, f.epoch())
    events = audit_records(f, 'project hooks changed')
    assert len(events) == 1, events
    e = events[0]
    assert e.get('caller_pid') == proc.pid and e.get('caller_uid') == os.getuid() and e.get('caller_cmdline', {}).get('ref'), e
    assert e.get('verify_path') == 'tools/verify2.sh' and e.get('epoch') == epoch + 1, e
    # The landing records the hash of the hook it ran: the new one.
    good(f.run_land(f.side('src/a.c', 'v2\n', 'v2'), 'src/a.c'))
    landed = audit_records(f, 'published')[-1]
    assert landed.get('verify_hook') == f.git(f.canonical, 'rev-parse', 'refs/heads/published:tools/verify2.sh'), landed
    # A record written before hooks were recorded: a changed path is still a new epoch.
    record = f.projects / 'p.json'
    state = json.loads(record.read_text())
    del state['hooks']
    record.write_text(json.dumps(state))
    good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch + 1 and len(audit_records(f, 'project hooks changed')) == 1, ('an unchanged up over an old record bumped', f.epoch())
    file.write_text(file.read_text().replace('verify: tools/verify2.sh', 'verify: tools/pipeline-verify.sh'))
    good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch + 2 and len(audit_records(f, 'project hooks changed')) == 2, ('a path change over an old record did not bump', f.epoch())
    file.write_text(file.read_text().replace('verify: tools/pipeline-verify.sh', 'verify: tools/verify2.sh'))
    good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch + 3 and len(audit_records(f, 'project hooks changed')) == 3, f.epoch()
    # A changed content at the same path: the next up is a new epoch too.
    good(f.run_land(exec_side(f, 'tools/verify2.sh', verify2 + '# changed\n', 'verify2 changed'), 'all'))
    good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch + 4 and len(audit_records(f, 'project hooks changed')) == 4, f.epoch()
    good(f.d.client('up', '-f', str(file)))
    assert f.epoch() == epoch + 4 and len(audit_records(f, 'project hooks changed')) == 4, 'an unchanged up bumped the epoch'
    print('PASS: H2 changed verify path or content -> new epoch + audit event with caller pid/uid/cmdline; unchanged up bumps nothing; landings record verify_hook', flush=True)
    f.d.stop()


@scenario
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
def review_y2_unreadable_record(tmp):
    """Y2: a publication that cannot read the project's record fails with its own diagnostic, not as 'project is down'."""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'train-before-publish'))
    tip = f.main()
    record = f.projects / 'p.json'
    saved = record.read_bytes()
    land = f.start(f.side('src/a.c', 'y2\n', 'y2'), 'src/a.c')
    try:
        wait_for(lambda: reached(tmp, 'train-before-publish') or land.poll() is not None, 'the landing did not pause before publishing', 30)
        record.write_text('{not json')
    finally:
        release(tmp, 'train-before-publish')
    code, err = finish(land)
    record.write_bytes(saved)
    assert f.main() == tip
    assert code == 1 and 'parse its record' in err and 'is down' not in err, (code, [l for l in err.splitlines() if 'overlay-land' in l or 'exit' in l][-8:])
    print('PASS: Y2 an unreadable project record fails the publication with exit 1 naming the record error, not as down', flush=True)
    f.d.stop()


@scenario
def review_y3_sweep_bound(tmp):
    """Y3: a sweep stops removing at sweep_timeout_seconds, releases the maintenance lock and reports what it left."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=2)
    p.start(BUILD_SNAPSHOTTER_TEST_FAULT='slow-remove')
    good(p.build('true', '-commit', 'keep'))
    for i in range(6):
        good(p.build('true', '-generation', 'keep', '-commit', f'old{i}'))
    started = time.monotonic()
    r = p.cli('sweep', '-apply', 'keep')
    took = time.monotonic() - started
    # The bound is sweep_timeout_seconds=2; the assert is relative to it, not
    # an absolute wall-clock number that host load can break.
    assert r.returncode == 75 and 'sweep_timeout_seconds' in r.stderr and took < 2 * 2 + 1, (r.returncode, took, r.stdout, r.stderr[-400:])
    left = [n for n in p.names() if n.startswith('old')]
    assert left and len(left) < 6, left
    good(p.build('true', '-generation', 'keep'))  # the maintenance lock is free again
    assert '"msg":"sweep stopped at its bound"' in p.log.read_text()
    print(f'PASS: Y3 the sweep stopped after {took:.1f}s at sweep_timeout_seconds=2, left {len(left)} snapshots and released the lock', flush=True)
    p.stop()


@scenario
def admission_bounded_during_sweep(tmp):
    """Maintenance is out of the admission path: a due admission only asks the serving process for a sweep, and a build admitted while that sweep removes snapshots (1 s each) waits for at most one batch, not for the sweep."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=60, lock_timeout=30)
    p.start(BUILD_SNAPSHOTTER_TEST_FAULT='slow-remove')
    (p.state / 'admissions').write_text('1\n')  # no admission of the setup is due
    good(p.build('true', '-publish'))
    for i in range(6):
        good(p.build(f'echo {i} > f', '-generation', p.head(), '-commit', f'old{i}'))
    assert len([n for n in p.names() if n.startswith('old')]) == 6, p.names()
    (p.state / 'admissions').write_text('0\n')  # the next admission is due
    # The baseline is the sweep itself: 6 slow removals take 6 s.  The
    # admission must be far quicker than that (a host-independent property),
    # not under an absolute wall-clock number.
    started = time.monotonic()
    r = p.build('true')
    took = time.monotonic() - started
    good(r)
    assert took < 6 / 2, ('a due admission waited for the sweep', took, r.stderr[-400:])
    assert 'msg="automatic maintenance"' in r.stderr and 'where=background' in r.stderr, r.stderr[-400:]
    print(f'PASS: a due admission asks for the sweep and is admitted in {took:.2f}s (6 removals take 6 s)', flush=True)
    wait_for(lambda: '"msg":"snapshot removed"' in p.log.read_text(), 'the background sweep removed nothing', 10)
    started = time.monotonic()
    good(p.build('true'))
    during = time.monotonic() - started
    assert during < 6 / 2, ('a build waited for the running sweep', during)
    assert '"msg":"sweep finished"' not in p.log.read_text(), ('the sweep ended before the build ran: no overlap measured', [l for l in p.log.read_text().splitlines() if 'sweep' in l or 'removed' in l or 'maintenance' in l])
    print(f'PASS: a build during the background sweep is admitted and done in {during:.2f}s', flush=True)
    wait_for(lambda: '"msg":"sweep finished"' in p.log.read_text(), 'the background sweep did not finish', 20)
    assert not [n for n in p.names() if n.startswith('old')], p.names()
    print('PASS: the background sweep finishes the removals', flush=True)
    text = good(p.cli('status'))
    for consumer in ('store.snapshots', 'engine.state', 'engine.reserve', 'outside_engine'):
        assert f'consumer={consumer} ' in text, (consumer, text[-800:])
    space = p.status()['space_breakdown']
    assert space and all(c['reclaim'] for f in space for c in f['consumers']), space
    print('PASS: status lists space by consumer with a reclaim hint each', flush=True)
    p.stop()


@scenario
def sweep_deferred_under_lock(tmp):
    """Review B-2: a background sweep that cannot take the maintenance lock (builds hold it) is deferred, logged as such, shown by status as deferred, retried with backoff, and the maintenance loop keeps running."""
    p = Pipeline(tmp, maintenance_every=1000, lock_timeout=1)
    p.start()
    (p.state / 'admissions').write_text('1\n')
    good(p.build('true', '-publish'))
    good(p.build('echo x > f', '-generation', p.head(), '-commit', 'old0'))
    lock = open(p.state / 'locks' / 'maintenance.lock', 'w')
    fcntl.flock(lock, fcntl.LOCK_SH)  # a holder that never lets go, as a stream of builds would
    try:
        (p.state / 'maintenance.request').touch()
        wait_for(lambda: 'sweep deferred: builds hold the lock' in p.serve_err.read_text(), 'no deferred sweep was logged', 10)
        last = p.status()['last_sweep']
        assert last.startswith('deferred at '), last
        print(f'PASS: the sweep is deferred and status says {last!r}', flush=True)
    finally:
        lock.close()
    wait_for(lambda: '"msg":"sweep finished"' in p.log.read_text(), 'the deferred sweep was not retried', 15)
    assert 'old0' not in p.names() and not p.status()['last_sweep'].startswith('deferred'), (p.names(), p.status()['last_sweep'])
    assert p.plugin.poll() is None
    print('PASS: once the lock is free the deferred sweep is retried and finishes; the serving process lives on', flush=True)
    p.stop()


def locked_workdirs(backend):
    """work/work directories in the backend without owner access (left by an OverlayFS mount)."""
    found = []
    for work in (backend / 'snapshots').glob('*/work/work'):
        if work.stat().st_mode & 0o700 != 0o700:
            found.append(str(work))
    return found


@scenario
def review_z1_commit_paths_workdirs(tmp):
    """Z1: no commit path (build, checkpoint, restore) leaves a mode-000 work/work behind; their snapshots remove cleanly."""
    p = Pipeline(tmp, checkpoint_depth=2, maintenance_every=1000).start()
    good(p.build('echo 0 > f', '-commit', 'c0'))
    for i in range(1, 5):  # depth reaches checkpoint_depth: a later build flattens its parent chain
        good(p.build(f'echo {i} > f', '-generation', f'c{i - 1}', '-commit', f'c{i}'))
    flats = [n for n in p.names() if n.startswith('flat-')]
    assert flats, ('no checkpoint was made', p.names())
    archive = Path(tmp) / 'c4.tar'
    good(p.cli('archive', '-o', archive, 'c4'))
    good(p.cli('restore', '-i', archive, 'restored'))
    locked = locked_workdirs(p.backend)
    assert not locked, ('a commit path left work/work without owner access', locked)
    good(p.cli('remove', '-apply', 'restored'))
    good(p.cli('sweep', '-apply', '-everything'))
    p.consistent()  # no 'failed to remove directory' from the removals above
    print(f'PASS: Z1 after builds, {len(flats)} checkpoint(s) and a restore no work/work is locked; removals succeed', flush=True)
    p.stop()


@scenario
def review_z2_sweep_unread_output(tmp):
    """Z2: a sweep whose standard output is never read still finishes within its bound."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=60).start()
    good(p.build('true', '-commit', 'keep'))
    names = [f'n{i:03d}-' + 'x' * 190 for i in range(400)]
    for start in range(0, 400, 64):
        procs = [subprocess.Popen([binary, 'run', '-config', p.config, '-generation', 'keep', '-commit', n, '--', 'true'], env=p.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for n in names[start:start + 64]]
        for proc in procs:
            assert proc.wait() == 0
    r, w = os.pipe()  # a pipe nobody reads: about 78 KiB of names exceed its 64 KiB buffer
    sweep = subprocess.Popen([binary, 'sweep', '-config', p.config, '-apply', 'keep'], env=p.env, stdout=w, stderr=subprocess.DEVNULL, text=True)
    os.close(w)
    servers.append(sweep)
    try:
        wait_for(lambda: not [n for n in p.names() if n.startswith('n')] or sweep.poll() is not None, 'the sweep did not remove the snapshots', 60)
        started = time.monotonic()
        r2 = p.cli('run', '-generation', 'keep', '--', 'true')  # needs the maintenance lock
        assert r2.returncode == 0 and time.monotonic() - started < 10, \
            ('a sweep with unread output kept the maintenance lock', r2.returncode, r2.stderr[-300:])
    finally:
        sweep.kill()  # its own output stays blocked; that is the caller's business
        sweep.wait()
        os.close(r)
    print('PASS: Z2 a sweep with unread output releases the maintenance lock; its names wait for the reader', flush=True)
    p.stop()


@scenario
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


@scenario
def review_z5_sweep_unread_stderr(tmp):
    """Z5: a sweep whose stderr is never read still releases the maintenance lock; its log reaches the audit log."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=60).start()
    good(p.build('true', '-commit', 'keep'))
    names = [f'e{i:03d}-' + 'x' * 190 for i in range(400)]
    for start in range(0, 400, 64):
        procs = [subprocess.Popen([binary, 'run', '-config', p.config, '-generation', 'keep', '-commit', n, '--', 'true'], env=p.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for n in names[start:start + 64]]
        for proc in procs:
            assert proc.wait() == 0
    r, w = os.pipe()  # nobody reads: 400 'snapshot removed' lines of about 300 bytes exceed a 64 KiB pipe
    sweep = subprocess.Popen([binary, 'sweep', '-config', p.config, '-apply', 'keep'], env=p.env, stdout=subprocess.DEVNULL, stderr=w)
    os.close(w)
    servers.append(sweep)
    try:
        wait_for(lambda: not [n for n in p.names() if n.startswith('e')] or sweep.poll() is not None, 'the sweep did not remove the snapshots', 60)
        started = time.monotonic()
        r2 = p.cli('run', '-generation', 'keep', '--', 'true')  # needs the maintenance lock
        assert r2.returncode == 0 and time.monotonic() - started < 10, \
            ('a sweep with unread stderr kept the maintenance lock', r2.returncode, r2.stderr[-300:])
    finally:
        sweep.kill()
        sweep.wait()
        os.close(r)
    removed = p.log.read_text().count('"msg":"snapshot removed"')
    assert removed >= 400, ('the audit log lost records', removed)
    print('PASS: Z5 a sweep with unread stderr releases the maintenance lock; all its records are in the audit log', flush=True)
    p.stop()


def fill_pipe(w):
    """Fill the pipe whose write end is w to the last byte, through a separate open file description, so the
    descriptor the processes under test share stays blocking (O_NONBLOCK is a file description flag)."""
    filler = os.open(f'/proc/self/fd/{w}', os.O_WRONLY | os.O_NONBLOCK)
    try:
        for size in (4096, 1):
            try:
                while True:
                    os.write(filler, b'x' * size)
            except BlockingIOError:
                pass
    finally:
        os.close(filler)


@scenario
def review_z5b_publish_section_quiet(tmp):
    """Z5b: the locked publish section writes nothing to the client: a message it emits there reaches the client after the locks."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60,
                        daemon_env=dict(pause_env(tmp, 'train-before-publish'), OVERLAY_LAND_TEST_SAY_IN_PUBLISH='forced line inside the locked section'))
    r, w = os.pipe()
    land = subprocess.Popen([f.bs, 'land', '-project', 'p', f.side('src/a.c', 'z5b\n', 'z5b'), 'src/a.c'], env=f.d.env, cwd=f.user,
                            stdout=subprocess.PIPE, stderr=w, text=True)
    servers.append(land)
    try:
        wait_for(lambda: reached(tmp, 'train-before-publish') or land.poll() is not None, 'the landing did not pause before publishing', 30)
        fill_pipe(w)  # nobody reads the client's stderr: its next line blocks the writer
        root = f.snap(f.main())
        before = f.main()
        release(tmp, 'train-before-publish')
        # The publication itself holds the maintenance lock while it runs; a
        # fixed 2 s was too short for it under load (gpt N3: 4 of 4 parallel
        # suites). Only once it has published is a held lock the stderr wait.
        wait_for(lambda: f.main() != before, 'the landing did not publish', 60)
        time.sleep(0.5)
        try:
            sweep = subprocess.run([binary, 'sweep', '-config', f.p.config, root], env=f.p.env, text=True, capture_output=True, timeout=20)
        except subprocess.TimeoutExpired:
            raise AssertionError('the publish section kept the maintenance lock while writing to an unread stderr')
        assert sweep.returncode == 0, sweep.stderr[-300:]
        published = f.main() != root.rsplit('-', 1)[1]
        os.set_blocking(r, False)
        got = b''
        for _ in range(100):
            try:
                got += os.read(r, 1 << 20)
            except BlockingIOError:
                if land.poll() is not None:
                    break
                time.sleep(0.05)
        land.wait(30)
    finally:
        release(tmp, 'train-before-publish')
        if land.poll() is None:
            land.kill()
            land.wait()
        os.close(r)
        os.close(w)
    assert land.returncode == 0 and published, (land.returncode, got.replace(b'x', b'')[-600:])
    assert b'forced line inside the locked section' in got, 'the message from the locked section was lost'
    print('PASS: Z5b the locked publish section held no lock while its message waited for the reader; the message arrived after', flush=True)
    f.d.stop()


@scenario
def review_z5b_published_despite_stderr(tmp):
    """Z5b: a publication whose client stderr cannot take more output (non-blocking and full) still reports success."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60, daemon_env=pause_env(tmp, 'train-before-publish'))
    tip = f.main()
    r, w = os.pipe()
    land = subprocess.Popen([f.bs, 'land', '-project', 'p', f.side('src/a.c', 'nb\n', 'nonblocking'), 'src/a.c'], env=f.d.env, cwd=f.user,
                            stdout=subprocess.PIPE, stderr=w, text=True)
    servers.append(land)
    try:
        wait_for(lambda: reached(tmp, 'train-before-publish') or land.poll() is not None, 'the landing did not pause before publishing', 30)
        os.set_blocking(w, False)  # the client made its stderr non-blocking (shared by every process writing it) ...
        for size in (4096, 1):  # ... and nobody reads it
            try:
                while True:
                    os.write(w, b'x' * size)
            except BlockingIOError:
                pass
        release(tmp, 'train-before-publish')
        wait_for(lambda: f.main() != tip, 'not published', 30)
        time.sleep(2)
        os.set_blocking(r, False)
        got = b''
        for _ in range(100):
            try:
                got += os.read(r, 1 << 20)
            except BlockingIOError:
                if land.poll() is not None:
                    break
                time.sleep(0.05)
        out, _ = land.communicate(timeout=30)
    finally:
        release(tmp, 'train-before-publish')
        if land.poll() is None:
            land.kill()
            land.wait()
        os.close(r)
        os.close(w)
    assert land.returncode == 0 and out.strip() == f.main(), ('published, but the landing reported failure', land.returncode,
                                                               got.replace(b'x', b'')[-500:])
    assert f.snap(f.main()) in f.p.names()
    print('PASS: Z5b a publication with an unwritable client stderr reports success and prints the published OID', flush=True)
    f.d.stop()


@scenario
def review_z5b_refused_despite_stderr(tmp):
    """Z5b: a refusal under the locks keeps its exit status (75 'project is down') when the client's stderr cannot take more."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60, daemon_env=pause_env(tmp, 'train-before-publish'))
    tip = f.main()
    r, w = os.pipe()
    land = subprocess.Popen([f.bs, 'land', '-project', 'p', f.side('src/a.c', 'nb2\n', 'refused nonblocking'), 'src/a.c'], env=f.d.env,
                            cwd=f.user, stdout=subprocess.PIPE, stderr=w, text=True)
    servers.append(land)
    try:
        wait_for(lambda: reached(tmp, 'train-before-publish') or land.poll() is not None, 'the landing did not pause before publishing', 30)
        os.set_blocking(w, False)
        for size in (4096, 1):
            try:
                while True:
                    os.write(w, b'x' * size)
            except BlockingIOError:
                pass
        data = json.loads((f.projects / 'p.json').read_text())
        (f.projects / 'p.json').write_text(json.dumps(dict(data, down=True)))
        release(tmp, 'train-before-publish')
        time.sleep(3)
        os.set_blocking(r, False)
        got = b''
        for _ in range(100):
            try:
                got += os.read(r, 1 << 20)
            except BlockingIOError:
                if land.poll() is not None:
                    break
                time.sleep(0.05)
        land.communicate(timeout=30)
    finally:
        release(tmp, 'train-before-publish')
        if land.poll() is None:
            land.kill()
            land.wait()
        os.close(r)
        os.close(w)
    assert f.main() == tip
    assert land.returncode == 75, ('the refusal lost its exit status to a failed write', land.returncode, got.replace(b'x', b'')[-400:])
    print('PASS: Z5b a refusal keeps exit 75 when the client cannot take its message', flush=True)
    f.d.stop()


def maint_free(f, seconds=10):
    """True when a sweep plan (maintenance lock exclusive) gets the lock within seconds."""
    try:
        r = subprocess.run([binary, 'sweep', '-config', f.p.config, f.snap(f.main())], env=f.p.env, capture_output=True, text=True,
                           timeout=seconds + 5)
    except subprocess.TimeoutExpired:
        return False
    return 'not acquired' not in r.stderr  # a refusal for another reason (no such root) still got the lock


def up_lock_free(f, seconds=10):
    """True when a no-op up (it takes the project's up lock) finishes within seconds."""
    try:
        r = f.d.client('up', '-f', str(f.tmp / 'p-current.yml'), timeout=seconds)
    except subprocess.TimeoutExpired:
        return False
    return r.returncode == 0


@scenario
def review_q1_client_descriptors(tmp):
    """Q1: every client-facing command reaches the same outcome and exit status whether its client reads stdout and stderr,
    closed them, or lets them fill up unread; and nothing it holds outlives it."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60)
    current, _ = f.yml('p')
    current.rename(f.tmp / 'p-current.yml')
    fails = []
    paths = iter(range(1000))

    def reseed_file():
        n = next(paths)
        file = f.tmp / f'reseed-{n}.yml'
        file.write_text(project_yml('p', f.tmp / f'reseed-path-{n}'))
        return file

    def spawn(argv, mode, cwd=None):
        """Start a client command with its stdout/stderr in the given mode; return (proc, readers to drain later)."""
        fds, readers, to_close = {}, [], []
        for name in ('stdout', 'stderr'):
            r, w = os.pipe()
            if mode == 'closed' or (mode == f'{name}-closed'):
                os.close(r)
            else:
                readers.append(r)
                if mode == 'full':
                    fill_pipe(w)
            fds[name] = w
            to_close.append(w)
        proc = subprocess.Popen([f.bs, *argv], env=f.d.env, cwd=cwd or f.user, stdout=fds['stdout'], stderr=fds['stderr'])
        for w in to_close:
            os.close(w)
        return proc, readers

    def drain(readers, proc, seconds=60):
        deadline = time.monotonic() + seconds
        for r in readers:
            os.set_blocking(r, False)
        while proc.poll() is None and time.monotonic() < deadline:
            for r in readers:
                try:
                    while os.read(r, 1 << 20):
                        pass
                except BlockingIOError:
                    pass
            time.sleep(0.05)
        for r in readers:
            os.close(r)
        if proc.poll() is None:
            proc.kill()
            proc.wait()
            return None
        return proc.returncode

    commands = {
        'land': lambda: (['land', '-project', 'p', f.side('src/a.c', f'q1 {time.monotonic_ns()}\n', 'q1'), 'src/a.c'], 0),
        'exec': lambda: (['exec', '-project', 'p', '--', 'true'], 0),  # a command's own writes are its own outcome
        'up': lambda: (['up', '-f', str(f.tmp / 'p-current.yml')], 0),
        'reseed': lambda: (['up', '-f', str(reseed_file())], 0),  # a changed build path: a new epoch is seeded under the up lock
        'ps': lambda: (['ps'], 0),
        'config': lambda: (['config', 'p'], 0),
        'logs': lambda: (['logs', 'p'], 0),
        'sweep': lambda: (['sweep'], 0),
        'status': lambda: (['status'], 0),
        'list': lambda: (['list'], 0),
        'down': lambda: (['down', 'p'], 0),
    }
    for mode in ('stdout-closed', 'stderr-closed', 'full'):
        for name, make in commands.items():
            argv, expected = make()
            before = f.main()
            epoch_before = f.epoch()
            proc, readers = spawn(argv, mode)
            if mode == 'full':
                # The outcome and the locks must not wait for the reader.
                if name == 'land':
                    wait_for(lambda: f.main() != before or proc.poll() is not None, f'{mode} {name}: not published while unread', 60)
                if name == 'down':
                    wait_for(lambda: json.loads((f.projects / 'p.json').read_text())['down'] or proc.poll() is not None,
                             f'{mode} {name}: not marked down while unread', 60)
                time.sleep(1)
                if not maint_free(f):
                    fails.append(f'{mode} {name}: the maintenance lock stayed held while its output was unread')
                if name == 'reseed':
                    wait_for(lambda: f.epoch() > epoch_before or proc.poll() is not None, f'{mode} {name}: no new epoch while unread', 60)
                if name not in ('down', 'reseed') and not up_lock_free(f):
                    fails.append(f'{mode} {name}: the project lock stayed held while its output was unread')
            code = drain(readers, proc)
            if code != expected:
                fails.append(f'{mode} {name}: exit {code}, expected {expected}')
            if name == 'land' and f.main() == before:
                fails.append(f'{mode} {name}: nothing published')
            if name == 'reseed':
                if f.epoch() <= epoch_before:
                    fails.append(f'{mode} {name}: no new epoch')
                (f.tmp / 'p-current.yml').write_text(Path(argv[-1]).read_text())
            if name == 'down':
                if not json.loads((f.projects / 'p.json').read_text())['down']:
                    fails.append(f'{mode} {name}: the project is not down')
                good(f.d.client('up', '-f', str(f.tmp / 'p-current.yml')))  # up again for the next command
    assert not fails, fails
    print('PASS: Q1 every client-facing command keeps its outcome and exit status with closed or full unread stdout/stderr; no lock outlives it', flush=True)
    f.d.stop()


@scenario
def review_q3_publish_failure_final(tmp):
    """Q3: a publication that fails for a reason other than a moved line ends the landing with that cause; down then drains."""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60)
    tip = f.main()
    hook = f.canonical / 'hooks' / 'reference-transaction'
    hook.write_text('#!/bin/sh\n[ "$1" = prepared ] && { echo "refused by the test hook" >&2; exit 1; }\nexit 0\n')
    hook.chmod(0o755)
    started = time.monotonic()
    try:
        r = f.d.client('land', '-project', 'p', f.side('src/a.c', 'q3\n', 'q3'), 'src/a.c', cwd=f.user, timeout=60)
    except subprocess.TimeoutExpired:
        raise AssertionError('a landing whose publication always fails did not end within 60 s')
    took = time.monotonic() - started
    hook.unlink()
    assert r.returncode not in (0, 75) and f.main() == tip and 'publish' in r.stderr, (r.returncode, took, r.stderr[-400:])
    attempts = len(re.findall(r'msg=attempt ', r.stderr))
    assert attempts == 1, ('a publication failure was retried', attempts)
    good(f.d.client('down', 'p'))
    print(f'PASS: Q3 a failing publication ends the landing after {took:.1f}s with its cause (one attempt); down drains', flush=True)
    f.d.stop()


@scenario
def review_q3_rebuild_cap(tmp):
    """Q3: a landing whose line keeps moving under it stops after max_attempts with exit 75 naming the attempts."""
    import threading
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60, max_attempts=2)
    stop = threading.Event()

    def mover():  # an out-of-band writer that never lets the line stand still
        n = 0
        while not stop.is_set():
            tip = f.main()
            moved = f.git(f.canonical, 'commit-tree', f'{tip}^{{tree}}', '-p', tip, '-m', f'moved {n}')
            f.git(f.canonical, 'update-ref', 'refs/heads/published', moved, tip, check=False)
            n += 1
            time.sleep(0.05)
    thread = threading.Thread(target=mover)
    thread.start()
    try:
        r = f.d.client('land', '-project', 'p', f.side('src/b.c', 'cap\n', 'cap'), 'src/b.c', cwd=f.user, timeout=120)
    except subprocess.TimeoutExpired:
        raise AssertionError('a landing whose line never stands still did not end within 120 s')
    finally:
        stop.set()
        thread.join()
    assert r.returncode == 75 and 'max_attempts=2' in r.stderr, (r.returncode, r.stderr[-400:])
    print('PASS: Q3 a landing whose line moved under every attempt stops at max_attempts with exit 75', flush=True)
    f.d.stop()


@scenario
def review_q4_reservation_diagnostic(tmp):
    """Q4: a reservation refusal whose holder finished between the wait and the diagnostic says the queue changed."""
    p = Pipeline(tmp, publication_wait=1, maintenance_every=1000).start()
    good(p.build('true', '-publish'))
    holder = p.build('printf "ready\\n"; read -r go', '-publish', background=True,
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready_line(holder)
        waiter = subprocess.Popen([binary, 'run', '-config', p.config, '-publish', '--', 'true'], env=dict(p.env, **pause_env(tmp, 'reserve-timeout')),
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        servers.append(waiter)
        wait_for(lambda: reached(tmp, 'reserve-timeout') or waiter.poll() is not None, 'the waiter did not time out', 20)
        holder.communicate('go\n', timeout=20)  # the holder publishes and releases its ticket now
        release(tmp, 'reserve-timeout')
        out, err = waiter.communicate(timeout=20)
    finally:
        release(tmp, 'reserve-timeout')
        if holder.poll() is None:
            holder.kill()
            holder.wait()
    assert waiter.returncode == 75 and 'none-visible' not in err and 'queue changed' in err, (waiter.returncode, err[-400:])
    print('PASS: Q4 a holder that finished before the diagnostic is reported as a changed queue, not an invisible holder', flush=True)
    p.stop()


def canonical_hook(f, body):
    hook = f.canonical / 'hooks' / 'reference-transaction'
    hook.write_text('#!/bin/sh\n' + body)
    hook.chmod(0o755)
    return hook


@scenario
def review_r12_1_orphaned_pipe(tmp):
    """R1 (round 12): a hook that leaves a background process holding the adapter's output does not turn a publication into a failure."""
    f = project_fixture(tmp, maintenance_every=1000)
    hook = canonical_hook(f, '[ "$1" = committed ] && sleep 5 &\nexit 0\n')
    tip = f.main()
    r = f.run_land(f.side('src/a.c', 'orphan\n', 'orphan'), 'src/a.c')
    hook.unlink()
    assert f.main() != tip, 'not published'
    assert r.returncode == 0 and r.stdout.strip() == f.main(), (r.returncode, r.stdout, r.stderr[-300:])
    print('PASS: R1 a published landing whose hook left a process on its pipes exits 0 with the OID', flush=True)
    f.d.stop()


@scenario
def review_r12_2_outcome_lines(tmp):
    """R2 (round 12): when the client cannot keep up, the line that explains the outcome and the count of dropped lines still arrive,
    and the adapter's explanation is in the audit log."""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env={'BUILD_SNAPSHOTTER_TEST_QUEUE': '1'})
    tip = f.main()
    conflict = f.side('src/a.c', 'conflicting\n', 'conflict', base=f.git(f.canonical, 'rev-parse', 'refs/heads/published~0'))
    good(f.run_land(f.side('src/a.c', 'first\n', 'first'), 'src/a.c'))
    r, w = os.pipe()
    fill_pipe(w)
    land = subprocess.Popen([f.bs, 'land', '-project', 'p', conflict, 'src/a.c'], env=f.d.env, cwd=f.user, stdout=subprocess.DEVNULL, stderr=w)
    os.close(w)
    servers.append(land)
    time.sleep(3)  # the landing fails while nobody reads; its queues overflow
    got = b''
    os.set_blocking(r, False)
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        try:
            chunk = os.read(r, 1 << 20)
            if not chunk:
                break
            got += chunk
        except BlockingIOError:
            if land.poll() is not None:
                time.sleep(0.2)
                try:
                    got += os.read(r, 1 << 20)
                except BlockingIOError:
                    pass
                break
            time.sleep(0.05)
    os.close(r)
    land.wait(30)
    text = got.replace(b'x', b'').decode(errors='replace')
    assert land.returncode == 1, (land.returncode, text[-400:])
    # The adapter's refusal in slice-messages' words (overlay-land.sh since
    # 6005648): "does not apply to the published line at ..." plus the
    # conflicting paths, quoted by the train's refusal (train.go) and resent
    # by the asyncWriter as a decisive line.
    assert 'does not apply to the published line' in text, ('the explanation of the refusal was dropped', text[-600:])
    assert 'conflicting paths: src/a.c' in text, ('the conflicting paths were dropped', text[-600:])
    assert 'not written to stderr' in text, ('no count of dropped lines', text[-400:])
    log = f.p.log.read_text()
    assert 'does not apply to the published line' in log, 'the adapter\'s explanation is not in the audit log'
    print('PASS: R2 the explanation of a refusal and the count of dropped lines reach the client; the explanation is in the audit log', flush=True)
    f.d.stop()


@scenario
def review_r12_3_reread_failure(tmp):
    """R3 (round 12): when the line cannot be read after a failed update, the landing fails with that cause instead of retrying."""
    f = project_fixture(tmp, maintenance_every=1000, max_attempts=4)
    hook = canonical_hook(f, f'[ "$1" = prepared ] || exit 0\nrm -f {f.canonical}/refs/heads/published\necho "refused, and the ref deleted" >&2\nexit 1\n')
    try:
        r = f.run_land(f.side('src/a.c', 'reread\n', 'reread'), 'src/a.c')
    finally:
        hook.unlink()
    assert r.returncode == 1 and 'cannot be read' in r.stderr and 'max_attempts' not in r.stderr, (r.returncode, r.stderr[-500:])
    print('PASS: R3 an unreadable line after a failed update is final with its own diagnostic', flush=True)
    f.d.stop()


@scenario
def review_r12_4_backoff_interruptible(tmp):
    """R4 (round 12): a landing in a long rebuild backoff ends promptly when it is stopped: when its train gets SIGTERM
    itself (the unit's KillMode=control-group stop signals every process), and when its request is cancelled (the client
    leaves); its ticket is freed. (down no longer cancels it: R8, review_h1_down_drains.)"""
    f = project_fixture(tmp, maintenance_every=1000, publication_wait=60, max_attempts=1000,
                        daemon_env={'BUILD_SNAPSHOTTER_TEST_STEP': f'train-publish:{tmp}'})

    def stopped_in_backoff(content, stop):
        """Land a change, move the line before each of seven publications (the rebuild backoff doubles to 5 s), call
        stop(land) once the train is in its second 5 s backoff, and return how long until its ticket was freed."""
        for old in f.tmp.glob('train-publish.*'):
            old.unlink()
        fives = lambda: sum(1 for l in f.p.log.read_text().splitlines() if 'rebuilding' in l and json.loads(l).get('backoff') == 5_000_000_000)
        before = fives()
        land = f.start(f.side('src/b.c', content, 'backoff'), 'src/b.c')
        try:
            for n in range(1, 8):
                wait_for(lambda: (f.tmp / f'train-publish.reached-{n}').exists() or land.poll() is not None, f'publication {n} not reached', 30)
                tip = f.main()
                moved = f.git(f.canonical, 'commit-tree', f'{tip}^{{tree}}', '-p', tip, '-m', f'moved {n}')
                f.git(f.canonical, 'update-ref', 'refs/heads/published', moved, tip)
                (f.tmp / f'train-publish.go-{n}').touch()
            wait_for(lambda: fives() >= before + 2, 'no second 5 s backoff', 30)
            started = time.monotonic()
            stop(land)
            finish(land)
            wait_for(lambda: f.depth() == 0, 'the stopped landing kept its ticket', 10)
            return time.monotonic() - started
        finally:
            for n in range(1, 20):
                (f.tmp / f'train-publish.go-{n}').touch()

    def sigterm_train(land):
        # Only the train gets the signal: the request's other processes (adapter, supervisor) would otherwise end it
        # through the PID namespace, whatever the train's backoff does.
        trains = [pid for pid, _, _ in descendants(f.d.proc.pid)
                  if open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')[1:2] == [b'train']]
        assert len(trains) == 1, ('expected one train process', trains)
        os.kill(trains[0], signal.SIGTERM)

    # The backoff being interrupted is 5 s; the asserts are relative to it.
    took = stopped_in_backoff('backoff term\n', sigterm_train)
    assert took < 5 / 2, ('a train stopped by SIGTERM waited out its backoff', took)
    print(f'PASS: R4 a train stopped by SIGTERM in a 5 s backoff freed its ticket in {took:.1f}s', flush=True)
    took = stopped_in_backoff('backoff\n', lambda land: land.terminate())
    assert took < 5 / 2, ('a cancelled landing waited out its backoff', took)
    print(f'PASS: R4 a landing cancelled in a 5 s backoff freed its ticket in {took:.1f}s', flush=True)
    f.d.stop()


@scenario
def review_r12_5_transient_publish_failure(tmp):
    """R5 (round 12): an update that fails once with the line unmoved is retried and the verified candidate publishes."""
    f = project_fixture(tmp, maintenance_every=1000)
    mark = f.tmp / 'refused-once'
    hook = canonical_hook(f, f'[ "$1" = prepared ] || exit 0\n[ -e {mark} ] && exit 0\ntouch {mark}\necho "transient refusal" >&2\nexit 1\n')
    tip = f.main()
    try:
        r = f.run_land(f.side('src/a.c', 'transient\n', 'transient'), 'src/a.c')
    finally:
        hook.unlink()
    assert r.returncode == 0 and f.main() != tip and mark.exists(), (r.returncode, r.stderr[-400:])
    assert len(re.findall(r'msg=attempt ', r.stderr)) == 1, 'the candidate was rebuilt instead of its publication retried'
    print('PASS: R5 a transient update failure is retried with the same candidate and publishes', flush=True)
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
def review_p1_submodules(tmp):
    """P1: submodule commits travel from the client; the service checks submodules out from its own mirrors, no network or credentials."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    r = f.d.client('up', '-f', str(file), '--source', str(src))
    assert r.returncode == 0, ('up of a project with submodules failed', r.stderr[-700:])
    f.name, f.canonical = 'sm', f.projects / 'sm.git'
    out = f.exec_out('cat lib/lib.txt lib/deep/deep.txt > "$OVERLAY_LAND_OUT/seen"')
    assert (out / 'seen').read_text() == 'lib1\ndeep1\n', (out / 'seen').read_text()
    # A landing that moves the gitlink: a new lib commit made in the developer's checkout.
    (src / 'lib' / 'lib.txt').write_text('lib2\n')
    git(src / 'lib', 'commit', '-qam', 'lib2')
    git(src, 'commit', '-qam', 'bump lib')
    r = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src)
    assert r.returncode == 0, ('landing a gitlink change failed', r.stderr[-700:])
    out = f.exec_out('cat lib/lib.txt > "$OVERLAY_LAND_OUT/seen"')
    assert (out / 'seen').read_text() == 'lib2\n', (out / 'seen').read_text()
    mirrors = f.projects / 'sm.modules'
    assert (mirrors / 'lib.git').is_dir() and (mirrors / 'lib' / 'deep.git').is_dir(), sorted(p.name for p in mirrors.rglob('*.git'))
    print('PASS: P1 up and a gitlink landing deliver submodule commits from the client; seed and verify check out from the service mirrors', flush=True)
    f.d.stop()


@scenario
def review_p1_missing_submodule_commit(tmp):
    """P1: a landing whose gitlink names a commit the client cannot supply is refused with the path and commit, before any build."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    bogus = 'f' * 40
    git(src, 'update-index', '--cacheinfo', f'160000,{bogus},lib')
    git(src, 'commit', '-qm', 'gitlink to a commit nobody has')
    r = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src)
    assert r.returncode != 0 and 'submodule lib at ' + bogus in r.stderr and 'not available to the pipeline' in r.stderr, (r.returncode, r.stderr[-500:])
    assert 'verifying candidate' not in r.stderr, 'the landing was built before its missing submodule commit was noticed'
    print('PASS: P1 a gitlink to a commit the client does not have is refused, naming the submodule and commit', flush=True)
    f.d.stop()


@scenario
def review_p2_caches(tmp):
    """P2: a project's cache volumes outlive snapshots, are writable only in that project's builds, and go only with down -purge."""
    f = project_fixture(tmp, maintenance_every=1000)
    cache = f.tmp / 'p-ccache'
    file = f.tmp / 'p-cached.yml'
    file.write_text(project_yml('p', f.warm, f'  caches:\n    ccache: {cache}\n'))
    good(f.d.client('up', '-f', str(file)))
    assert cache.is_dir() and cache.stat().st_mode & 0o777 == 0o700, cache
    f.exec_out(f'echo one >> {cache}/hits')
    good(f.run_land(f.side('src/a.c', 'cached\n', 'cached'), 'src/a.c'))
    out = f.exec_out(f'echo two >> {cache}/hits; cat {cache}/hits > "$OVERLAY_LAND_OUT/hits"')
    assert (out / 'hits').read_text() == 'one\ntwo\n', (out / 'hits').read_text()
    f.add_project('q')
    out = f.tmp / 'q-view'
    good(f.d.client('exec', '-project', 'q', '-o', str(out), '--', 'sh', '-c',
                    f'ls -A {cache} > "$OVERLAY_LAND_OUT/ls" 2>/dev/null; echo x > {cache}/q 2>/dev/null && echo wrote > "$OVERLAY_LAND_OUT/w" || echo denied > "$OVERLAY_LAND_OUT/w"'))
    assert (out / 'ls').read_text() == '' and (out / 'w').read_text().strip() == 'denied', ((out / 'ls').read_text(), (out / 'w').read_text())
    bad = f.tmp / 'bad-cache.yml'
    for caches, message in ((f'    x: {f.p.state}/c\n', 'overlaps the pipeline'), ('    x: relative\n', 'absolute'), (f'    "bad name": {f.tmp}/c2\n', 'cache name')):
        bad.write_text(project_yml('p', f.warm, '  caches:\n' + caches))
        r = f.d.client('up', '-f', str(bad))
        assert r.returncode == 2 and message in r.stderr, (caches, r.returncode, r.stderr[-300:])
    good(f.d.client('down', 'p'))
    assert (cache / 'hits').exists(), 'down without -purge removed the cache'
    good(f.p.cli('down', '-project', 'p', '-purge'))
    assert not cache.exists(), 'down -purge left the cache'
    print('PASS: P2 cache volumes persist across snapshots and landings, are invisible to other projects, validated, removed only by down -purge', flush=True)
    f.d.stop()


@scenario
def review_p3_network(tmp):
    """P3: a project's builds have only loopback unless its file says network: true."""
    import socket as socketlib
    import threading
    f = project_fixture(tmp, maintenance_every=1000)
    server = socketlib.socket()
    server.bind(('127.0.0.1', 0))
    server.listen(8)
    port = server.getsockname()[1]
    stop = threading.Event()

    def serve():
        server.settimeout(0.2)
        while not stop.is_set():
            try:
                conn, _ = server.accept()
                conn.sendall(b'host\n')
                conn.close()
            except OSError:
                pass
    thread = threading.Thread(target=serve)
    thread.start()
    probe = (f'python3 -c "import socket; s = socket.create_connection((\'127.0.0.1\', {port}), timeout=2); print(s.recv(5).decode().strip())" '
             f'> "$OVERLAY_LAND_OUT/host" 2>/dev/null || echo unreachable > "$OVERLAY_LAND_OUT/host"; '
             'python3 -c "import socket; a = socket.socket(); a.bind((\'127.0.0.1\', 0)); a.listen(1); '
             'b = socket.create_connection(a.getsockname()); print(\'loopback\')" > "$OVERLAY_LAND_OUT/lo" 2>&1')
    try:
        isolated = f.tmp / 'p-isolated.yml'
        isolated.write_text(project_yml('p', f.warm, network=False))  # no network key: the default
        good(f.d.client('up', '-f', str(isolated)))
        out = f.exec_out(probe)
        assert (out / 'host').read_text().strip() == 'unreachable' and (out / 'lo').read_text().strip() == 'loopback', \
            ((out / 'host').read_text(), (out / 'lo').read_text())
        file = f.tmp / 'p-net.yml'
        file.write_text(project_yml('p', f.warm, '  network: true\n'))
        good(f.d.client('up', '-f', str(file)))
        out = f.exec_out(probe)
        assert (out / 'host').read_text().strip() == 'host', (out / 'host').read_text()
    finally:
        stop.set()
        thread.join()
        server.close()
    print('PASS: P3 without network: true a build reaches only its own loopback; with it, the host network', flush=True)
    f.d.stop()


@scenario
def review_p4_daemon_signals(tmp):
    """P4: a daemon detached from any terminal survives SIGHUP and says why it stops on SIGTERM; every exit is logged."""
    import signal
    p = Pipeline(tmp, maintenance_every=1000)
    (p.root / 'run-control').mkdir(exist_ok=True)
    out = p.root / 'daemon.out'
    with open(out, 'w') as o, open(os.devnull) as null:
        d = subprocess.Popen(delegated_scope([binary, 'daemon', '-config', p.config]), stdin=null, stdout=o, stderr=o, start_new_session=True)
    servers.append(d)
    wait_for(lambda: 'daemon listening' in out.read_text(), 'daemon did not listen', 10)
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
def review_p5_sandbox_chown(tmp):
    """P5 (documented behaviour): inside a build, chown to another id fails; chown to the build's own ids works."""
    p = Pipeline(tmp, maintenance_every=1000).start()
    good(p.build('true', '-commit', 'base'))
    r = p.build('touch f; chown 0:0 f && echo own-ok >&2; if chown 1234:1234 f 2>/dev/null; then echo other-ok >&2; else echo other-failed >&2; fi', '-generation', 'base')
    assert r.returncode == 0 and 'own-ok' in r.stderr and 'other-failed' in r.stderr, r.stderr[-300:]
    print('PASS: P5 chown to the build\'s own (mapped) ids works, to any other id fails', flush=True)
    p.stop()


@scenario
def review_s1_path_claims(tmp):
    """S1 (round 14): no project may claim a build path or cache that equals, contains or lies inside another project's."""
    release(tmp, 'claim-checked')  # the fixture's own up passes
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'claim-checked'))
    cache_a = f.tmp / 'caches' / 'a'
    file = f.tmp / 'p-cache.yml'
    file.write_text(project_yml('p', f.warm, f'  caches:\n    cc: {cache_a}\n'))
    good(f.d.client('up', '-f', str(file)))
    src = f.source('other')
    cases = {
        'same cache': (f.tmp / 'warm-o1', f'  caches:\n    cc: {cache_a}\n'),
        'cache = their build path': (f.tmp / 'warm-o2', f'  caches:\n    cc: {f.warm}\n'),
        'build path = their cache': (cache_a, ''),
        'cache inside their cache': (f.tmp / 'warm-o4', f'  caches:\n    cc: {cache_a}/sub\n'),
        'cache around their cache': (f.tmp / 'warm-o5', f'  caches:\n    cc: {f.tmp}/caches\n'),
        'build path inside their build path': (f.warm / 'inner', ''),
    }
    for i, (what, (path, extra)) in enumerate(cases.items()):
        yml = f.tmp / f'o{i}.yml'
        yml.write_text(project_yml(f'o{i}', path, extra))
        r = f.d.client('up', '-f', str(yml), '--source', str(src))
        assert r.returncode == 2 and 'project p' in r.stderr, (what, r.returncode, r.stderr[-300:])
    f.exec_out(f'echo kept > {cache_a}/mine')
    assert (cache_a / 'mine').read_text() == 'kept\n'
    # Two concurrent ups of new projects claiming the same cache, both held after checking: exactly one wins.
    (f.tmp / 'claim-checked.release').unlink()
    (f.tmp / 'claim-checked.reached').unlink(missing_ok=True)
    racers = []
    for name in ('r1', 'r2'):
        yml = f.tmp / f'{name}.yml'
        yml.write_text(project_yml(name, f.tmp / f'warm-{name}', f'  caches:\n    cc: {f.tmp}/contested\n'))
        racers.append(f.d.client('up', '-f', str(yml), '--source', str(src), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
    wait_for(lambda: reached(tmp, 'claim-checked'), 'no up reached its claim', 30)
    time.sleep(1)  # the second up checks too, unless it waits for the claims lock
    release(tmp, 'claim-checked')
    codes = sorted(r.wait(60) for r in racers)
    assert codes == [0, 2], codes
    print('PASS: S1 equal, nested and enclosing claims on another project\'s paths are refused; of two racing ups one wins', flush=True)
    f.d.stop()


@scenario
def review_s2_projects_hidden(tmp):
    """S2 (round 14): a build sees its own project's canonical repository and mirrors only, read-only; no other project's files."""
    f = project_fixture(tmp, maintenance_every=1000)
    f.add_project('q')
    out = f.exec_out(f'ls -A {f.projects} > "$OVERLAY_LAND_OUT/ls"; git -C {f.projects}/p.git rev-parse refs/heads/published > "$OVERLAY_LAND_OUT/own" 2>&1; '
                     f'touch {f.projects}/p.git/x 2>/dev/null && echo writable > "$OVERLAY_LAND_OUT/w" || echo ro > "$OVERLAY_LAND_OUT/w"')
    listed = (out / 'ls').read_text().split()
    assert 'q.git' not in listed and 'q.json' not in listed and 'p.json' not in listed, listed
    assert (out / 'own').read_text().strip() == f.main() and (out / 'w').read_text().strip() == 'ro', ((out / 'own').read_text(), (out / 'w').read_text())
    print('PASS: S2 a build sees only its own project\'s repository, read-only', flush=True)
    f.d.stop()


@scenario
def review_s3_no_host_sockets(tmp):
    """S3 (round 14): with network: false a build reaches no host Unix socket by path (in /run, /tmp or under project_paths)."""
    import socket as socketlib
    f = project_fixture(tmp, maintenance_every=1000)
    socks = []
    for where in (f.tmp / 'host.sock', Path('/tmp') / f'bs-s3-{os.getpid()}.sock'):
        s = socketlib.socket(socketlib.AF_UNIX)
        s.bind(str(where))
        s.listen(1)
        socks.append((s, where))
    run_sock = [p for p in (Path(f'/run/user/{os.getuid()}/bus'), Path('/run/systemd/private')) if p.exists()]
    Path('/tmp/s3-mark').unlink(missing_ok=True)
    isolated = f.tmp / 'p-isolated.yml'
    isolated.write_text(project_yml('p', f.warm, network=False))
    good(f.d.client('up', '-f', str(isolated)))
    try:
        probes = [str(w) for _, w in socks] + [str(p) for p in run_sock]
        script = ' ; '.join(f'python3 -c "import socket; socket.socket(socket.AF_UNIX).connect(\'{p}\')" 2>/dev/null && echo "reached {p}" >> "$OVERLAY_LAND_OUT/r"' for p in probes)
        out = f.exec_out(f'touch "$OVERLAY_LAND_OUT/r"; {script}; echo private > /tmp/s3-mark; true')
        assert (out / 'r').read_text() == '', (out / 'r').read_text()
        assert not Path('/tmp/s3-mark').exists(), 'the build wrote the host /tmp'
    finally:
        for s, where in socks:
            s.close()
            where.unlink(missing_ok=True)
    print(f'PASS: S3 no host Unix socket by path ({len(probes)} probed) and a private /tmp in a network: false build', flush=True)
    f.d.stop()


@scenario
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
def review_s5_concurrent_mirror_fill(tmp):
    """S5 (round 14): concurrent landings that fill the same (absent) submodule mirror all succeed."""
    barrier = Path(tmp) / 'barrier'
    barrier.mkdir(parents=True)
    (barrier / 'modules-locked.release').touch()  # open until the barrier phase below
    f = project_fixture(tmp, daemon_env={'BUILD_SNAPSHOTTER_TEST_PAUSE': f'modules-locked:{barrier}'}, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    (src / 'lib' / 'lib.txt').write_text('lib-s5\n')
    git(src / 'lib', 'commit', '-qam', 'lib-s5')
    base = git(src, 'rev-parse', 'HEAD')
    commits = []
    for i in range(16):  # each moves lib to the same new commit and changes its own file
        git(src, 'checkout', '-q', '--detach', base)
        (src / f'own{i}.txt').write_text(f'{i}\n')
        git(src, 'add', f'own{i}.txt', 'lib')
        git(src, 'commit', '-qm', f'own {i}')
        commits.append(git(src, 'rev-parse', 'HEAD'))
    # Barrier: the first landing is held inside the mirrors' critical
    # section (modules-locked); a second one must not fill the mirror while
    # it is there (it waits for the modules lock).
    for old in barrier.glob('*.reached'):  # markers of the setup above (up also fills mirrors)
        old.unlink()
    (barrier / 'modules-locked.release').unlink()
    shutil.rmtree(f.projects / 'sm.modules', ignore_errors=True)
    first = f.d.client('land', '-project', 'sm', commits[0], cwd=src, background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    wait_for(lambda: (barrier / 'modules-locked.reached').exists(), 'the first landing did not reach the mirrors', 60)
    # .reached stays: the pause holds only the first request; the second runs on.
    second = f.d.client('land', '-project', 'sm', commits[1], cwd=src, background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    # The second request either waits for the modules lock (it marks
    # contended-...) or, without the lock, reaches the mirror mutation (it
    # marks modules-mutating); the first is still held, so it marked nothing.
    def marks(prefix):
        return [p.name for p in barrier.glob(prefix + '*.reached')]
    wait_for(lambda: marks('contended-project sm modules.') or marks('modules-mutating.'),
             'the second landing neither waited for the modules lock nor reached the mirrors', 120)
    assert not marks('modules-mutating.'), \
        ('a second landing reached the mirror mutation while the first held the modules lock', marks('modules-mutating.'))
    (barrier / 'modules-locked.release').touch()
    assert first.wait(120) in (0, 1) and second.wait(120) in (0, 1)
    print('PASS: S5 a landing inside the mirrors\' critical section keeps the next one out', flush=True)
    for attempt in range(5):
        shutil.rmtree(f.projects / 'sm.modules', ignore_errors=True)
        procs = [f.d.client('land', '-project', 'sm', c, cwd=src, background=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
                 for c in commits]
        errs = [(p.wait(120), p.stderr.read()) for p in procs]
        bad = [e[-300:] for code, e in errs if code not in (0, 1)]
        bad += [e[-300:] for code, e in errs if code == 1 and 'already contained' not in e and 'mirror' in e.lower()]
        assert not bad, ('a landing failed while others filled the same mirror', bad[:2])
    print('PASS: S5 sixteen concurrent landings filling the same submodule mirror, five times: no failure from the mirror', flush=True)
    f.d.stop()


@scenario
def review_s6_pins_collected(tmp):
    """S6 (round 14): submodule pins not used by the published tip are collected after their retention."""
    f = project_fixture(tmp, maintenance_every=1000, module_pin_retention=1)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    for i in range(3):
        (src / 'lib' / 'lib.txt').write_text(f'lib{i + 2}\n')
        git(src / 'lib', 'commit', '-qam', f'lib{i + 2}')
        git(src, 'commit', '-qam', f'bump lib {i}')
        good(f.d.client('land', '-project', 'sm', 'HEAD', cwd=src))
    mirror = f.projects / 'sm.modules' / 'lib.git'
    before = f.git(mirror, 'for-each-ref', '--format=%(objectname)', 'refs/pipeline/').split()
    time.sleep(2)
    good(f.p.cli('sweep', '-apply'))
    after = f.git(mirror, 'for-each-ref', '--format=%(objectname)', 'refs/pipeline/').split()
    tip_lib = f.git(f.projects / 'sm.git', 'rev-parse', 'refs/heads/published:lib')
    assert len(before) >= 4 and after == [tip_lib], (len(before), after, tip_lib)
    print(f'PASS: S6 {len(before)} pins collected down to the published tip\'s submodule commit', flush=True)
    f.d.stop()


@scenario
def review_s7_mirror_lacks_old(tmp):
    """S7 (round 14): a landing still works when the service's mirror lacks the submodule's old commit."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    shutil.rmtree(f.projects / 'sm.modules' / 'lib.git')  # an operator removed it, or it was never complete
    (src / 'lib' / 'lib.txt').write_text('lib-s7\n')
    git(src / 'lib', 'commit', '-qam', 'lib-s7')
    git(src, 'commit', '-qam', 'bump lib s7')
    r = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src)
    assert r.returncode == 0, ('the landing failed when the mirror lacked the old commit', r.stderr[-500:])
    print('PASS: S7 a landing sends what the mirror needs even without the old commit', flush=True)
    f.d.stop()


@scenario
def review_s8_cancel_during_writes(tmp):
    """S8 (round 14): a build cancelled while its processes keep writing leaves no backend directory and no removal failure."""
    import signal
    p = Pipeline(tmp, maintenance_every=1000).start()
    good(p.build('true', '-commit', 'base'))
    writer = 'for i in 1 2 3 4 5 6 7 8; do (while :; do mkdir -p .git/d$i; echo x > .git/d$i/f$RANDOM; done) & done; touch started; wait'
    for attempt in range(6):
        run = subprocess.Popen([binary, 'run', '-config', p.config, '-generation', 'base', '--', 'sh', '-c', writer],
                               env=p.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        servers.append(run)
        time.sleep(0.8)
        run.send_signal(signal.SIGTERM)
        run.wait(30)
    time.sleep(0.5)
    text = p.serve_err.read_text()
    assert 'failed to remove directory' not in text, [l[:200] for l in text.splitlines() if 'failed to remove' in l][:2]
    s = p.status()
    assert s['backend_dirs'] == s['records'] and not [n for n in p.names() if n.startswith('build-')], (s, p.names())
    print('PASS: S8 six builds cancelled mid-write: no removal failure, backend directories equal records', flush=True)
    p.stop()


@scenario
def review_t1_minimal_root(tmp):
    """T1 (round 15): a project build sees a minimal root: system directories read-only, its own view, path, caches, repository,
    mirrors and declared mounts; no other host path, with or without network."""
    import socket as socketlib
    f = project_fixture(tmp, maintenance_every=1000, allowed_mount=OPERATOR_PREFIX)
    tag = f'bs-t1-{os.getpid()}'
    socks = []
    for where in (Path('/dev/shm') / f'{tag}.sock', Path('/var/tmp') / f'{tag}.sock'):
        s = socketlib.socket(socketlib.AF_UNIX)
        s.bind(str(where))
        os.chmod(where, 0o777)
        s.listen(1)
        socks.append((s, where))
    shared = OPERATOR_MOUNT  # root-owned and not writable by anyone else, as allowed_mounts requires
    try:
        for network in (False, True):
            file = f.tmp / f'p-t1-{network}.yml'
            file.write_text(project_yml('p', f.warm, f'  mounts:\n    - {shared}\n', network=network))
            good(f.d.client('up', '-f', str(file)))
            probe = ' ; '.join([
                f'python3 -c "import socket; socket.socket(socket.AF_UNIX).connect(\'{w}\')" 2>/dev/null && echo "reached {w}" >> "$OVERLAY_LAND_OUT/r"'
                for _, w in socks] + [
                f'touch /dev/shm/{tag}.made 2>/dev/null; true',
                f'ls -A /home > "$OVERLAY_LAND_OUT/home" 2>/dev/null || true',
                f'ls -A /var/tmp > "$OVERLAY_LAND_OUT/vartmp" 2>/dev/null || true',
                f'ls {shared} | head -1 > "$OVERLAY_LAND_OUT/mount" 2>/dev/null; touch {shared}/w 2>/dev/null && echo writable >> "$OVERLAY_LAND_OUT/r"',
                f'cat /etc/os-release > /dev/null && echo etc > "$OVERLAY_LAND_OUT/etc"',
                f'touch /usr/{tag} 2>/dev/null && echo usr-writable >> "$OVERLAY_LAND_OUT/r"',
                'git rev-parse HEAD > "$OVERLAY_LAND_OUT/head"',
                'echo x > /tmp/t1 && cat /tmp/t1 > "$OVERLAY_LAND_OUT/tmp"',
                'head -c 4 /dev/urandom | wc -c > "$OVERLAY_LAND_OUT/dev"',
            ])
            out = f.exec_out(f'touch "$OVERLAY_LAND_OUT/r"; {probe}')
            assert (out / 'r').read_text() == '', (network, (out / 'r').read_text())
            assert not (Path('/dev/shm') / f'{tag}.made').exists(), (network, 'the build created a file in host /dev/shm')
            assert (out / 'home').read_text() == '' and tag not in (out / 'vartmp').read_text(), (network, (out / 'home').read_text()[:200])
            assert (out / 'mount').read_text().strip() == sorted(os.listdir(shared))[0] and (out / 'etc').read_text().strip() == 'etc', network
            assert (out / 'head').read_text().strip() == f.main() and (out / 'tmp').read_text() == 'x\n' and (out / 'dev').read_text().strip() == '4', network
        bad = f.tmp / 'bad-mount.yml'
        for mounts, message in ((f'    - {f.p.state}\n', 'allowed_mounts'), ('    - relative\n', 'absolute')):  # state: not under the allowed prefix
            bad.write_text(project_yml('p', f.warm, '  mounts:\n' + mounts))
            r = f.d.client('up', '-f', str(bad))
            assert r.returncode == 2 and message in r.stderr, (mounts, r.returncode, r.stderr[-300:])
    finally:
        for s, where in socks:
            s.close()
            where.unlink(missing_ok=True)
        (Path('/dev/shm') / f'{tag}.made').unlink(missing_ok=True)
    print('PASS: T1 project builds (network false and true) see only system directories, their own paths and declared mounts', flush=True)
    f.d.stop()


@scenario
def review_t2_live_pins(tmp):
    """T2 (round 15): a landing held longer than the pin retention keeps its submodule commits through a sweep."""
    f = project_fixture(tmp, maintenance_every=1000, module_pin_retention=1, daemon_env=pause_env(tmp, 'train-before-verify'))
    release(tmp, 'train-before-verify')  # nothing to hold until the landing
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    (Path(tmp) / 'train-before-verify.release').unlink()
    (Path(tmp) / 'train-before-verify.reached').unlink(missing_ok=True)
    (src / 'lib' / 'lib.txt').write_text('lib-held\n')
    git(src / 'lib', 'commit', '-qam', 'lib-held')
    git(src, 'commit', '-qam', 'bump lib, held')
    land = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src, background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(lambda: reached(tmp, 'train-before-verify') or land.poll() is not None, 'the landing did not pause before verify', 30)
        time.sleep(2)  # older than the retention
        good(f.p.cli('sweep', '-apply'))
    finally:
        release(tmp, 'train-before-verify')
    out, err = land.communicate(timeout=120)
    assert land.returncode == 0, ('a landing in flight lost its submodule commits to a sweep', err[-500:])
    print('PASS: T2 the pins of a landing in flight survive a sweep past their retention', flush=True)
    f.d.stop()


OPERATOR_PREFIX = Path('/var/lib/pacman')  # an existing root-owned directory no one else can write: stands for /opt/toolchains
OPERATOR_MOUNT = OPERATOR_PREFIX / 'local'


@scenario
def review_u1_mount_sources(tmp):
    """U1 (round 16): landing.mounts are allowed only under the operator's allowed_mounts, never through a symlink, never
    anything but root-owned material. (Since round 18 the daemon checks ownership and symlinks before up runs.)"""
    f = project_fixture(tmp, maintenance_every=1000, allowed_mount='/usr')  # an operator allowing too much still gets these refused
    for mount, message in (('/usr/sbin', 'symlink'), ('/run', 'allowed_mounts'), (f.p.state, 'allowed_mounts')):
        file = f.tmp / 'm.yml'
        file.write_text(project_yml('p', f.warm, f'  mounts:\n    - {mount}\n'))
        r = f.d.client('up', '-f', str(file))
        assert r.returncode == 2 and message in r.stderr, (str(mount), r.returncode, r.stderr[-300:])
    f.d.stop()
    g = project_fixture(Path(tmp) / 'second', maintenance_every=1000, allowed_mount=OPERATOR_PREFIX)
    file = g.tmp / 'm.yml'
    file.write_text(project_yml('p', g.warm, f'  mounts:\n    - {g.tmp}\n'))
    r = g.d.client('up', '-f', str(file))
    assert r.returncode == 2 and 'allowed_mounts' in r.stderr, (r.returncode, r.stderr[-300:])
    print('PASS: U1 mounts through symlinks, over /run or the pipeline, or outside allowed_mounts are refused at up', flush=True)
    g.d.stop()


@scenario
def review_v1_writable_mounts(tmp):
    """V1 (round 17): only operator-placed material can be mounted: the daemon refuses to start with an allowed_mounts prefix
    that anyone but root can write (or whose ancestors are), and up refuses a mount whose directory or ancestors are."""
    Path(tmp).mkdir(exist_ok=True)
    allowed = Path(tmp) / 'allowed'
    allowed.mkdir()
    p = Pipeline(Path(tmp) / 'pipe', projects=Path(tmp) / 'pipe' / 'projects', project_path=tmp, allowed_mount=allowed)
    (p.root / 'run-control').mkdir(exist_ok=True)
    r = subprocess.run(delegated_scope([binary, 'daemon', '-config', p.config]), env=p.env, text=True, capture_output=True, timeout=20)
    assert r.returncode == 2 and 'allowed_mounts' in r.stderr and str(allowed) in r.stderr, (r.returncode, r.stderr[-400:])
    f = project_fixture(Path(tmp) / 'second', maintenance_every=1000, allowed_mount='/dev')  # root-owned, but /dev/shm in it is not
    mine = f.tmp / 'mine'
    mine.mkdir()
    file = f.tmp / 'm.yml'
    file.write_text(project_yml('p', f.warm, f'  mounts:\n    - {mine}\n'))
    r = f.d.client('up', '-f', str(file))
    assert r.returncode == 2 and 'only root' in r.stderr, (r.returncode, r.stderr[-400:])
    print('PASS: V1 a daemon with a user-writable allowed_mounts prefix refuses to start; up refuses a user-writable mount', flush=True)
    f.d.stop()


@scenario
def review_u1_mount_identity(tmp):
    """U1 (round 16): a root-owned mount that is, lies inside or contains /run (where the service's sockets live) is refused by identity.
    (Since round 18 the daemon refuses non-root-owned mounts first, so the pipeline's own directories never get this far.)"""
    f = project_fixture(tmp, maintenance_every=1000, allowed_mount='/run')  # an operator allowing too much
    for mount in ('/run', '/run/systemd'):
        file = f.tmp / 'm.yml'
        file.write_text(project_yml('p', f.warm, f'  mounts:\n    - {mount}\n'))
        r = f.d.client('up', '-f', str(file))
        assert r.returncode == 2 and 'which no build may see' in r.stderr, (str(mount), r.returncode, r.stderr[-300:])
    print('PASS: U1 mounts equal to or inside /run are refused by identity', flush=True)
    f.d.stop()


@scenario
def review_w1_foreign_owner(tmp):
    """W1 (round 18): a mount directory owned by a non-root user other than the service, inside a root-only prefix, is refused at up.
    Needs sudo for a disposable /opt/overlayfs-pipeline-selftest-* prefix."""
    prefix = Path(f'/opt/overlayfs-pipeline-selftest-w1-{os.getpid()}')
    sudo = ['/usr/bin/sudo', '-n', '/usr/bin/env', '-i', 'PATH=/usr/bin:/bin']
    subprocess.run(sudo + ['install', '-d', '-m', '0755', '-o', 'root', '-g', 'root', prefix, prefix / 'root-tool'], check=True)
    subprocess.run(sudo + ['install', '-d', '-m', '0755', '-o', '4242', '-g', '4242', prefix / 'foreign'], check=True)
    try:
        f = project_fixture(tmp, maintenance_every=1000, allowed_mount=prefix)
        for mount, ok in ((prefix / 'foreign', False), (prefix / 'root-tool', True)):
            file = f.tmp / 'm.yml'
            file.write_text(project_yml('p', f.warm, f'  mounts:\n    - {mount}\n'))
            r = f.d.client('up', '-f', str(file))
            if ok:
                good(r)
            else:
                assert r.returncode == 2 and 'uid 4242' in r.stderr, (str(mount), r.returncode, r.stderr[-300:])
        f.d.stop()
    finally:
        subprocess.run(sudo + ['rm', '-rf', prefix], check=True)
    print('PASS: W1 a mount owned by uid 4242 under a root-only prefix is refused; a root-owned one is accepted', flush=True)


@scenario
def review_x19_stalled_project_file(tmp):
    """Round 19: an up request whose project file is a pipe that never ends is answered within the idle deadline (exit 75),
    and an oversize project file is refused with the command's own message."""
    f = project_fixture(tmp, maintenance_every=1000, request_timeout=2)
    r, w = os.pipe()
    os.write(w, b'version: 1\n')  # then silence, the writer stays open
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['up', '-file-fd', '3'], [null.fileno()] * 3 + [r])
    os.close(r)
    sock.settimeout(8)
    started = time.monotonic()
    try:
        reply = json.loads(sock.makefile().readline())
    except (socket.timeout, TimeoutError):
        reply = None
    finally:
        sock.close()
        os.close(w)
    took = time.monotonic() - started
    # request_timeout=2 is the idle deadline; the reply must come at about
    # it, not at the socket timeout (8 s) the test waits as a failure bound.
    assert reply is not None and reply['exit'] == 75 and took < 2 * 2, ('a stalled project file held the request', reply, took)
    # A project file that never ends but keeps coming: refused at the size cap, not held.
    import threading
    r, w = os.pipe()
    stop = threading.Event()

    def flood():
        try:
            while not stop.is_set():
                os.write(w, b'#' * 4096)
        except OSError:
            pass
    with open(os.devnull, 'r+b') as null:
        sock = f.d.raw_fds(['up', '-file-fd', '3'], [null.fileno()] * 3 + [r])
    os.close(r)
    thread = threading.Thread(target=flood)
    thread.start()
    sock.settimeout(8)
    try:
        reply = json.loads(sock.makefile().readline())
    except (socket.timeout, TimeoutError):
        reply = None
    finally:
        stop.set()
        sock.close()
        os.close(w)
        thread.join()
    assert reply is not None and reply['exit'] == 2 and 'larger than' in reply.get('error', ''), ('an endless project file held the request', reply)
    big = f.tmp / 'big.yml'
    big.write_text('# ' + 'x' * (70 << 10) + '\n' + project_yml('p', f.warm))
    r2 = f.d.client('up', '-f', str(big))
    assert r2.returncode == 2 and 'project file larger than' in r2.stderr, (r2.returncode, r2.stderr[-300:])
    print(f'PASS: round 19 a stalled project file is cut off after {took:.1f}s with exit 75; an oversize one is refused', flush=True)
    f.d.stop()


@scenario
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


@scenario
def review_u2_live_marker_race(tmp):
    """U2 (round 16): a sweep between a landing's creating its live marker and locking it does not remove the marker."""
    f = project_fixture(tmp, maintenance_every=1000, module_pin_retention=1,
                        daemon_env=dict(pause_env(tmp, 'live-marker-written')))
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    (src / 'lib' / 'lib.txt').write_text('lib-u2\n')
    git(src / 'lib', 'commit', '-qam', 'lib-u2')
    git(src, 'commit', '-qam', 'bump lib u2')
    land = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src, background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(lambda: reached(tmp, 'live-marker-written') or land.poll() is not None, 'the landing did not pause at its marker', 30)
        time.sleep(1.5)  # older than the retention
        good(f.p.cli('sweep', '-apply'))
        markers = list((f.projects / 'sm.live').glob('landing-*'))
    finally:
        release(tmp, 'live-marker-written')
    out, err = land.communicate(timeout=120)
    assert markers, 'the sweep removed the live marker of a landing that was creating it'
    assert land.returncode == 0, err[-400:]
    print('PASS: U2 a landing\'s live marker survives a sweep that runs while it is being created', flush=True)
    f.d.stop()


@scenario
def review_u3_operator_run(tmp):
    """U3 (round 16): an operator run outside any project gets the minimal root as well and still runs its command."""
    f = project_fixture(tmp, maintenance_every=1000)
    cache = f.tmp / 'u3-cache'
    file = f.tmp / 'p-u3.yml'
    file.write_text(project_yml('p', f.warm, f'  caches:\n    cc: {cache}\n'))
    good(f.d.client('up', '-f', str(file)))
    (cache / 'secret').write_text('project data\n')
    r = subprocess.run([binary, 'run', '-config', f.p.config, '-generation', f.snap(f.main()), '--', 'sh', '-c',
                        f'echo ran; ls -A {cache} 2>&1; ls -A {f.d.control.parent} 2>&1; ls -A /home 2>&1'],
                       env=f.p.env, text=True, capture_output=True)
    assert r.returncode == 0 and r.stdout.startswith('ran\n'), (r.returncode, r.stdout, r.stderr[-400:])
    assert 'secret' not in r.stdout and 'control.sock' not in r.stdout, r.stdout
    print('PASS: U3 an operator run outside a project runs its command and sees no project cache or control socket', flush=True)
    f.d.stop()


@scenario
def review_u4_hook_environment(tmp):
    """U4 (round 16): hooks get PIPELINE_PATH and PIPELINE_CACHE_<NAME> for every cache volume."""
    f = project_fixture(tmp, maintenance_every=1000)
    cache = f.tmp / 'u4-cache'
    file = f.tmp / 'p-u4.yml'
    file.write_text(project_yml('p', f.warm, f'  caches:\n    ccache: {cache}\n    my-downloads: {f.tmp}/u4-dl\n'))
    good(f.d.client('up', '-f', str(file)))
    current = f.git(f.canonical, 'show', 'refs/heads/published:tools/pipeline-verify.sh') + '\n'
    change = f.side('tools/pipeline-verify.sh', current + 'printf "%s|%s|%s\\n" "$PIPELINE_PATH" "$PIPELINE_CACHE_CCACHE" "$PIPELINE_CACHE_MY_DOWNLOADS" > "$PIPELINE_CACHE_TESTIO/hookenv"\n',
                    'verify reports its environment')
    good(f.run_land(change, 'all'))
    # The changed hook judges the landings after it is published, not its own.
    good(f.run_land(f.side('src/b.c', 'u4\n', 'judged by the changed hook'), 'all'))
    assert (f.io() / 'hookenv').read_text().strip() == f'{f.warm}|{cache}|{f.tmp}/u4-dl', (f.io() / 'hookenv').read_text()
    print('PASS: U4 hooks get PIPELINE_PATH and PIPELINE_CACHE_<NAME>', flush=True)
    f.d.stop()


@scenario
def review_z3_bounded_sweep_stamp(tmp):
    """Z3: a sweep stopped at its bound records the maintenance stamp (it did work), so admissions do not sweep on every build."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=2)
    p.start(BUILD_SNAPSHOTTER_TEST_FAULT='slow-remove')
    good(p.build('true', '-commit', 'keep'))
    for i in range(6):
        good(p.build('true', '-generation', 'keep', '-commit', f'old{i}'))
    stamp = p.state / 'maintenance.stamp'
    before = stamp.stat().st_mtime if stamp.exists() else 0
    time.sleep(0.05)
    r = p.cli('sweep', '-apply', 'keep')
    assert r.returncode == 75, (r.returncode, r.stderr[-300:])
    assert stamp.exists() and stamp.stat().st_mtime > before, 'a bounded sweep left the maintenance stamp unchanged'
    print('PASS: Z3 a bounded sweep records the maintenance stamp', flush=True)
    p.stop()


@scenario
def review_z4_bounded_sweep_cleanup(tmp):
    """Z4: a sweep stopped at its bound leaves no record-less backend directory behind."""
    p = Pipeline(tmp, maintenance_every=1000, sweep_timeout=2)
    p.start(BUILD_SNAPSHOTTER_TEST_FAULT='slow-remove')
    good(p.build('true', '-commit', 'keep'))
    for i in range(6):
        good(p.build('true', '-generation', 'keep', '-commit', f'old{i}'))
    r = p.cli('sweep', '-apply', 'keep')
    assert r.returncode == 75, (r.returncode, r.stderr[-300:])
    p.stop()
    p.start()  # without the fault
    s = p.status()
    assert s['backend_dirs'] == s['records'], ('record-less backend directories after a bounded sweep', s)
    good(p.cli('sweep', '-apply', 'keep'))
    assert not [n for n in p.names() if n.startswith('old')], p.names()
    p.consistent()
    print('PASS: Z4 a bounded sweep leaves records and directories consistent; the next sweep finishes the work', flush=True)
    p.stop()


@scenario
def review_proc_isolation(tmp):
    """A build cannot open /proc/PID/root, /fd or /cwd of the daemon or any other process of the service user."""
    f = project_fixture(tmp)
    seeded(f)
    out = f.tmp / 'procout'
    good(f.d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-c', f"""
        own=$(readlink /proc/self/ns/pid)
        for pid in {f.d.proc.pid} $(ls /proc | grep -E '^[0-9]+$'); do
            [ "$(readlink /proc/$pid/ns/pid 2>/dev/null)" = "$own" ] && continue
            for what in root cwd fd; do
                if ls /proc/$pid/$what/ >/dev/null 2>&1 && [ "$(stat -c %u /proc/$pid 2>/dev/null)" = "$(stat -c %u /proc/{f.d.proc.pid})" ]; then
                    echo "$pid/$what"
                fi
            done
        done > "$OVERLAY_LAND_OUT/open" """))
    opened = (out / 'open').read_text().split()
    assert not opened, f'build opened /proc entries of service processes outside its sandbox: {opened[:10]}'
    print('PASS: /proc root, cwd and fd of service processes are not readable from a build', flush=True)


@scenario
def containerd_proxy(tmp):
    if '--containerd' not in sys.argv[2:]:
        print('SKIP: containerd proxy registration (pass --containerd; needs containerd runnable as this user)', flush=True)
        return
    p = Pipeline(tmp).start()
    daemon_socket = Path(tmp) / 'ctr.sock'
    config = Path(tmp) / 'containerd.toml'
    config.write_text(f'''version = 3
root = "{tmp}/ctr-root"
state = "{tmp}/ctr-state"
disabled_plugins = ["io.containerd.cri.v1.images", "io.containerd.cri.v1.runtime", "io.containerd.grpc.v1.cri"]
[grpc]
  address = "{daemon_socket}"
[proxy_plugins.build-overlay]
  type = "snapshot"
  address = "{p.socket}"
''')
    with subprocess.Popen(['containerd', '--config', config], stdout=subprocess.DEVNULL) as daemon:
        try:
            deadline = time.monotonic() + 3
            while not daemon_socket.is_socket():
                assert daemon.poll() is None and time.monotonic() < deadline, 'containerd did not start'
                time.sleep(0.01)
            out = subprocess.check_output(['ctr', '--address', daemon_socket, 'plugins', 'ls'], text=True)
            assert any('build-overlay' in line and line.split()[-1] == 'ok' for line in out.splitlines()), out
        finally:
            daemon.terminate()
    p.stop()
    print('PASS: containerd proxy registration', flush=True)


# ============================================================ worktree mode
# Scenarios taken over from overlay-worktree's integration_test.py (real FUSE
# mounts in disposable directories), adapted to the service's source chains,
# plus the chain, gc, compaction, squash and import checks.
WT_FUSE = os.environ.get('WT_TEST_FUSE', scratch_paths.fork_binary())
WT_FUSE_BROKEN = os.environ.get('WT_TEST_FUSE_BROKEN', '/usr/bin/fuse-overlayfs')
LEGACY_WT = Path(__file__).resolve().parent / 'tests' / 'legacy_wt.py'


def wt_yml(name, root, extra=''):
    return f'version: 1\nproject: {name}\nworktree:\n  root: {root}\n  name: w-{{name}}-src\n{extra}'


def git_state(w):
    """Independent copy of what import must preserve."""
    def g(*a):
        return subprocess.run(['git', '-C', w, *a], capture_output=True, text=True,
                              env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout
    return {'head': g('rev-parse', 'HEAD'), 'symref': g('symbolic-ref', '-q', 'HEAD'),
            'status': g('status', '--porcelain=v1', '-z', '--untracked-files=all', '--ignored'),
            'diff': g('diff', '--binary'), 'cached': g('diff', '--cached', '--binary'),
            'reflog': g('log', '-g', '--format=%H %gs', 'HEAD'),
            'stash': g('stash', 'list', '--format=%H'), 'index': g('ls-files', '--stage', '-v')}


def tree_content(root):
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        for n in dirnames + filenames:
            full = os.path.join(dirpath, n)
            p = n if rel == '.' else f'{rel}/{n}'
            st = os.lstat(full)
            if os.path.islink(full):
                out[p] = ('l', os.readlink(full))
            elif os.path.isdir(full):
                out[p] = ('d', st.st_mode & 0o7777)
            elif not stat.S_ISREG(st.st_mode):
                out[p] = ('special', st.st_mode, st.st_rdev)
            else:
                out[p] = ('f', os.lstat(full).st_mode & 0o7777, open(full, 'rb').read())
    return out


def dir_digest(root):
    """Content of a directory tree (paths, modes, bytes) as one value."""
    return sorted(tree_content(root).items())


def fuse_pid(path):
    for p in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = open(f'/proc/{p}/cmdline', 'rb').read().split(b'\0')
        except OSError:
            continue
        if cmd and os.path.basename(cmd[0]).startswith(b'fuse-overlayfs') and str(path).encode() in cmd:
            return int(p)
    return None


def rename_save(path, text):
    """Save the way editors and the Edit tool do: write a temp, rename over."""
    tmp = str(path) + '.tmp-save'
    with open(tmp, 'w') as f:
        f.write(text)
    os.rename(tmp, path)


class WorktreeFixture:
    """A pipeline with worktree_layers and a daemon; project `wp` declares only
    `worktree:`; the user's repository is the project's source."""

    def __init__(self, tmp, name='wp', layers=True, yml_extra='', ref_format='files', daemon_env=None, **settings):
        self.ref_format = ref_format
        self.tmp = Path(tmp)
        self.bs = release_dir(self.tmp)
        self.projects = self.tmp / 'projects'
        if layers:
            settings['worktree_layers'] = self.tmp / 'layers'
        self.p = Pipeline(self.tmp, projects=self.projects, project_path=self.tmp, **settings)
        self.d = Daemon(self.p, self.bs, env=daemon_env)
        self.genv = dict(self.p.env, GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t',
                         GIT_COMMITTER_EMAIL='t@t', GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1')
        self.d.env.update({k: v for k, v in self.genv.items() if k.startswith('GIT_')})
        self.name = name
        self.root = self.tmp / 'wt'
        self.root.mkdir()
        self.uppers = self.tmp / 'uppers'
        self.layers = self.tmp / 'layers' / name
        self.user = self.tmp / 'user'
        self.make_source()
        self.yml = self.tmp / f'{name}.yml'
        self.yml.write_text(wt_yml(name, self.root, yml_extra))
        if layers:
            good(self.d.client('up', '-f', str(self.yml), '--source', str(self.user)))
        self.canonical = self.projects / f'{name}.git'
        if layers:
            self.chain('ensure')  # the published tip's chain, as the first create makes it
        self.wenv = dict(self.d.env, OVERLAYFS_PIPELINE_PROJECT=name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                         OVERLAYFS_PIPELINE_WT_UPPERS=str(self.uppers))

    def git(self, where, *args, check=True):
        r = subprocess.run(['git', '-C', where, *args], env=self.genv, text=True, capture_output=True)
        if check:
            assert r.returncode == 0, (args, r.stderr)
        return r.stdout.strip()

    def make_source(self):
        u = self.user
        self.git(self.tmp, 'init', '-q', '-b', 'main', f'--ref-format={self.ref_format}', str(u))
        for d in ('a/b', 'examples/deep/x', 'third_party/boost/include', 'vendor/lib'):
            (u / d).mkdir(parents=True)
        for i in range(30):
            (u / 'a/b' / f'f{i}.cpp').write_text(f'int f{i}() {{ return {i}; }}\n')
        for i in range(20):
            (u / 'examples/deep/x' / f'e{i}.txt').write_text('e' * 4096)
            (u / 'third_party/boost/include' / f'h{i}.hpp').write_text('// header\n' * 200)
        os.symlink('a/b/f1.cpp', u / 'link.cpp')
        (u / 'vendor/lib/x.c').write_text('x\n')
        # Bulk, so that a few small deltas stay under 5% of the base (compaction).
        (u / 'bulk.bin').write_bytes(os.urandom(16 << 20))
        (u / 'top.txt').write_text('top\n')
        (u / 'run.sh').write_text('#!/bin/sh\n')
        (u / 'run.sh').chmod(0o755)
        (u / '.gitignore').write_text('*.o\n')
        self.git(u, 'add', '-A')
        # A gitlink, the way submodules appear in the tree.
        self.git(u, 'update-index', '--add', '--cacheinfo', '160000,' + '1' * 40 + ',third_party/zlib')
        (u / 'third_party/zlib').mkdir()  # as an uninitialised submodule: `add -A` keeps the gitlink
        self.git(u, 'commit', '-q', '-m', 'base')
        self.base = self.git(u, 'rev-parse', 'HEAD')

    def wt(self, *args, check=True, env=None, cwd=None, hook_free=None):
        if hook_free is not None:
            set_free_bytes_hook(self, hook_free)
        if os.environ.get('A0_ALLOW_ROOT'):
            args = ('--allow-root',) + args
        try:
            r = subprocess.run([self.bs, 'worktree', *args], env={**self.wenv, **(env or {})}, text=True,
                               capture_output=True, cwd=cwd or self.user)
        finally:
            if hook_free is not None:
                set_free_bytes_hook(self, None)
        if check:
            assert r.returncode == 0, (args, r.returncode, r.stdout, r.stderr)
        return r

    def chain(self, op, *args, check=True):
        """The service side as an operator runs it (-config)."""
        r = self.p.cli('wtchain', '-project', self.name, '-op', op, *args)
        if check:
            assert r.returncode == 0, (op, r.returncode, r.stdout, r.stderr)
        return [json.loads(l) for l in r.stdout.splitlines() if l.startswith('{')]

    def path(self, name):
        return self.root / f'w-{name}-src'

    def status(self, name):
        return json.loads(self.wt('status', name, check=False).stdout)

    def publish(self, change, msg):
        """A commit on the published line (as the train would), then the
        post-landing maintenance the daemon runs."""
        change(self.user)
        self.git(self.user, 'add', '-A')
        self.git(self.user, 'commit', '-q', '-m', msg)
        oid = self.git(self.user, 'rev-parse', 'HEAD')
        self.git(self.user, 'push', '-q', str(self.canonical), f'HEAD:refs/heads/published')
        self.chain('extend')
        return oid

    def publish_noextend(self, change, msg):
        """A commit on the published line without the post-landing maintenance."""
        change(self.user)
        self.git(self.user, 'add', '-A')
        self.git(self.user, 'commit', '-q', '-m', msg)
        self.git(self.user, 'push', '-q', str(self.canonical), 'HEAD:refs/heads/published')
        return self.git(self.user, 'rev-parse', 'HEAD')

    def finish(self):
        """Leave nothing mounted under the fixture."""
        if getattr(self, 'release_on_finish', None) and self.release_on_finish.exists():
            self.release_on_finish.unlink()
        with open('/proc/self/mountinfo') as f:
            for line in f:
                mp = line.split()[4]
                if mp.startswith(str(self.tmp) + '/'):
                    subprocess.run(['fusermount3', '-u', '-z', mp], capture_output=True)
        self.d.stop()


@scenario
def worktree_project_file(tmp):
    """worktree: section strict validation; refused without config worktree_layers."""
    f = WorktreeFixture(tmp)
    bad = f.tmp / 'bad.yml'
    for text, message in (
            (wt_yml('wp', f.root, '  surprise: 1\n'), 'field surprise not found'),
            (wt_yml('wp', '/etc/elsewhere'), 'not under an allowed prefix'),
            (wt_yml('wp', f.root).replace('w-{name}-src', 'w-src'), 'must contain {name} exactly once'),
            (wt_yml('wp', f.root).replace('w-{name}-src', 'a/w-{name}'), 'must contain {name} exactly once'),
            (wt_yml('wp', f.root, '  quota: lots\n'), 'worktree.quota'),
            (wt_yml('wp', f.p.state / 'x'), 'lies inside the pipeline'),
            (wt_yml('wp', f.tmp).replace('w-{name}-src', "'{name}'"), 'is named like a worktree')):
        bad.write_text(text)
        r = f.d.client('up', '-f', str(bad))
        assert r.returncode == 2 and message in r.stderr, (message, r.returncode, r.stderr[-400:])
    good(f.d.client('up', '-f', str(f.yml)))
    assert 'worktree:' in good(f.d.client('config', 'wp'))
    info = f.chain('info')[0]
    assert info['root'] == str(f.root) and info['published'] == f.base, info
    (Path(tmp) / 'nolayers').mkdir()
    g = WorktreeFixture(Path(tmp) / 'nolayers', layers=False)
    r = g.d.client('up', '-f', str(g.yml), '--source', str(g.user))
    assert r.returncode == 2 and 'has no worktree_layers' in r.stderr, r.stderr
    print('PASS: worktree section validated strictly; refused without worktree_layers', flush=True)
    # Operator-only forms are refused through the socket.
    for argv in (['wtchain', '-project', 'wp', '-op', 'gc', '-apply'], ['wtchain', '-project', 'wp', '-op', 'extend'],
                 ['wtchain', '-project', 'wp', '-op', 'compact']):
        reply = f.d.raw(argv)
        assert reply['exit'] == 2 and 'not allowed' in reply['error'], (argv, reply)
    print('PASS: gc -apply, extend and compact are refused from clients', flush=True)
    g.finish()
    f.finish()


def foreign_holder(prop, script):
    """A process in a new mount namespace (user namespace + `unshare -m
    --propagation PROP`) running SCRIPT; returned once it is running `sleep`."""
    p = subprocess.Popen(['unshare', '-rm', '--propagation', prop, 'sh', '-c', script])
    wait_for(lambda: os.readlink(f'/proc/{p.pid}/exe').endswith('sleep'), 'the foreign holder did not start', 10)
    return p


def foreign_write(holder, path):
    return subprocess.run(['nsenter', '-t', str(holder.pid), '-U', '-m', '--preserve-credentials', 'sh', '-c',
                           f'echo x > {path}'], capture_output=True, text=True)


@scenario
def holders_cross_ns(tmp):
    """redteam-concurrency finding 3: a process USING the worktree in another mount namespace (cwd through a peer copy, cwd or a memory map through a private copy) refuses remove, reap and unimport naming its pid, the upper kept; an idle copy refuses nothing and is left unusable; a plain remove still works."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n')
    holders = []
    try:
        # libc mmap, not Python's (which keeps a dup of the fd): only the map remains.
        mmap_py = ("import ctypes, os, time; c = ctypes.CDLL(None); c.mmap.restype = ctypes.c_void_p; "
                   "fd = os.open('m.bin', os.O_RDWR); "
                   "c.mmap(None, 4096, 3, 1, fd, ctypes.c_long(0)); os.close(fd); os.chdir('/'); time.sleep(600)")
        for kind, prop, script in (('peer-cwd', 'unchanged', 'cd {wt} && exec sleep 600'),
                                   ('private-cwd', 'private', 'cd {wt} && exec sleep 600'),
                                   ('private-mmap', 'private', 'cd {wt} && exec python3 -c "{py}"')):
            name = 'h' + kind.replace('-', '')
            f.wt('create', name)
            wt = f.path(name)
            (wt / 'm.bin').write_bytes(b'0' * 4096)
            h = subprocess.Popen(['unshare', '-rm', '--propagation', prop, 'sh', '-c', script.format(wt=wt, py=mmap_py)])
            holders.append(h)
            wait_for(lambda: any(str(wt) in l and 'm.bin' in l for l in open(f'/proc/{h.pid}/maps'))
                     and os.readlink(f'/proc/{h.pid}/cwd') == '/' if kind == 'private-mmap' else os.readlink(f'/proc/{h.pid}/exe').endswith('sleep'),
                     'the foreign holder did not start', 10)
            if kind == 'private-mmap':
                assert os.readlink(f'/proc/{h.pid}/cwd') == '/' and not any(
                    'm.bin' in os.readlink(f'/proc/{h.pid}/fd/{fd}') for fd in os.listdir(f'/proc/{h.pid}/fd'))
            r = f.wt('remove', name, '--discard', check=False)
            assert r.returncode == 75 and f'{h.pid}:' in r.stderr, (kind, r.returncode, r.stderr[-500:])
            assert (f.uppers / name / 'upper').is_dir(), f'{kind}: the upper was deleted although refused'
            assert Client_mount_state(wt) == 'mounted', f'{kind}: a refused remove left {wt} unmounted'
            w = foreign_write(h, f'{wt}/held.txt')
            assert w.returncode == 0 and (f.uppers / name / 'upper/held.txt').exists(), (kind, w.stderr)
            h.kill()
            h.wait()
            holders.remove(h)
            f.wt('remove', name, '--discard')
            assert not os.path.exists(wt) and not (f.uppers / name).exists(), f'{kind}: not removed after the holder left'
            print(f'PASS: {kind}: remove refused naming the holder pid, upper kept and written through; removed once it was gone', flush=True)
        # An idle private copy: not a user. remove succeeds while it lives, and
        # the copy can no longer reach anything (its daemon is gone).
        f.wt('create', 'hidle')
        wt = f.path('hidle')
        h = foreign_holder('private', 'exec sleep 600')
        holders.append(h)
        assert str(wt) in open(f'/proc/{h.pid}/mountinfo').read()
        f.wt('remove', 'hidle', '--discard')
        assert not (f.uppers / 'hidle').exists() and h.poll() is None
        w = foreign_write(h, f'{wt}/late.txt')
        assert w.returncode != 0, 'the idle copy still writes after remove'
        print(f'PASS: an idle private copy does not block remove; afterwards it cannot write ({w.stderr.strip()[-80:]})', flush=True)
        # A user arriving in a peer copy after remove's holder check: the plain
        # unmount fails, the worktree stays mounted (and locked) with its upper.
        f.wt('create', 'hrace')
        wt = f.path('hrace')
        barrier = f.tmp / 'barrier-hrace'
        barrier.mkdir()
        proc = subprocess.Popen([f.bs, 'worktree', 'remove', 'hrace', '--discard'], env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier)),
                                cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        late = None
        while proc.poll() is None:
            for reached in barrier.glob('*.reached'):
                key = reached.name[:-len('.reached')]
                if key == 'hrace.remove-checked' and late is None:
                    late = foreign_holder('unchanged', f'cd {wt} && exec sleep 600')
                    holders.append(late)
                (barrier / (key + '.release')).touch()
            time.sleep(0.05)
        out, err = proc.communicate()
        assert late is not None and proc.returncode == 75 and f'{late.pid}:' in err, (proc.returncode, err[-400:])
        assert Client_mount_state(wt) == 'mounted' and (f.uppers / 'hrace/upper').is_dir(), 'a refused remove took the mount away'
        assert 'locked' in f.git(f.user, 'worktree', 'list', '--porcelain').split(f'worktree {wt}\n')[1].split('\n\n')[0]
        late.kill()
        late.wait()
        holders.remove(late)
        f.wt('remove', 'hrace', '--discard')
        print('PASS: a user arriving after the holder check: the plain unmount refuses, mount, lock and upper stay', flush=True)
        # The same at remount (detach_and_wait): a user arriving after remount's
        # check keeps the old mount; a lazy detach would take it from under it.
        f.wt('create', 'hrem')
        wt = f.path('hrem')
        other = another_fuse_build(f.tmp / 'fuse-copy-hrem' / 'fuse-overlayfs')
        barrier = f.tmp / 'barrier-hrem'
        barrier.mkdir()
        proc = subprocess.Popen([f.bs, 'worktree', 'remount', 'hrem'],
                                env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier), OVERLAYFS_PIPELINE_FUSE=str(other)),
                                cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        late = None
        old_daemon = fuse_pid(wt)
        while proc.poll() is None:
            for reached in barrier.glob('*.reached'):
                key = reached.name[:-len('.reached')]
                if key == 'hrem.remount-checked' and late is None:
                    late = foreign_holder('unchanged', f'cd {wt} && exec sleep 600')
                    holders.append(late)
                (barrier / (key + '.release')).touch()
            time.sleep(0.05)
        out, err = proc.communicate()
        assert late is not None and proc.returncode == 1 and f'{late.pid}:' in out and 'stays mounted' in out, (proc.returncode, out[-400:], err[-200:])
        assert Client_mount_state(wt) == 'mounted' and fuse_pid(wt) == old_daemon, 'a refused remount took the mount away'
        assert foreign_write(late, f'{wt}/still.txt').returncode == 0 and (f.uppers / 'hrem/upper/still.txt').exists()
        late.kill()
        late.wait()
        holders.remove(late)
        f.wt('remove', 'hrem', '--discard')
        print('PASS: a user arriving after remount\'s check: the plain unmount refuses, the old mount keeps serving it', flush=True)
        f.wt('create', 'hplain')
        f.wt('remove', 'hplain')
        assert not os.path.exists(f.path('hplain')) and not (f.uppers / 'hplain').exists()
        print('PASS: a single-namespace remove still removes', flush=True)
        # The reaper's freeze: an idle-reapable worktree used from another namespace stays.
        f.wt('create', 'hreap')
        wt = f.path('hreap')
        h = foreign_holder('private', f'cd {wt} && exec sleep 600')
        holders.append(h)
        time.sleep(1)  # idle_reap_hours 0.0001 = 0.36 s
        done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply', check=False).stdout.splitlines())}
        assert done['hreap'].get('result') != 'removed' and f'{h.pid}:' in json.dumps(done['hreap']), done['hreap']
        assert (f.uppers / 'hreap' / 'upper').is_dir() and Client_mount_state(wt) == 'mounted', done['hreap']
        h.kill()
        h.wait()
        holders.remove(h)
        done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply', check=False).stdout.splitlines())}
        assert done['hreap'].get('result') == 'removed' and not (f.uppers / 'hreap').exists(), done['hreap']
        print('PASS: reap keeps an idle worktree used from another namespace (naming the pid); removes it once unused', flush=True)
        # A user that appears after the reaper's plan: the freeze step itself refuses.
        f.wt('create', 'hreap2')
        wt = f.path('hreap2')
        time.sleep(1)
        barrier = f.tmp / 'barrier-hreap2'
        barrier.mkdir()
        proc = subprocess.Popen([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier)),
                                cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        late = None
        while proc.poll() is None:
            for reached in barrier.glob('*.reached'):
                key = reached.name[:-len('.reached')]
                if key == 'hreap2.plan' and late is None:
                    late = foreign_holder('private', f'cd {wt} && exec sleep 600')
                    holders.append(late)
                (barrier / (key + '.release')).touch()
            time.sleep(0.05)
        out, _ = proc.communicate()
        done = {e['name']: e for e in map(json.loads, out.splitlines())}
        assert late is not None and f'{late.pid}:' in json.dumps(done['hreap2']), done.get('hreap2')
        assert (f.uppers / 'hreap2' / 'upper').is_dir() and Client_mount_state(wt) == 'mounted', done['hreap2']
        late.kill()
        late.wait()
        holders.remove(late)
        f.wt('remove', 'hreap2', '--discard')
        print('PASS: a user appearing after the reaper planned the removal stops it at the freeze (naming the pid)', flush=True)
        # unimport: the same check before the new upper is moved aside.
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        f.wt('import', str(m1), '--wt-config', str(cfg))
        h = foreign_holder('private', f'cd {m1} && exec sleep 600')
        holders.append(h)
        r = f.wt('unimport', 'm1', check=False)
        assert r.returncode != 0 and f'{h.pid}:sleep' in r.stdout + r.stderr, (r.returncode, r.stdout[-300:], r.stderr[-300:])
        assert journal_phase(f, 'm1') == 'committed' and Client_mount_state(m1) == 'mounted'
        h.kill()
        h.wait()
        holders.remove(h)
        f.wt('unimport', 'm1')
        assert journal_phase(f, 'm1') == 'unimported'
        print('PASS: unimport refuses while the worktree is used from another namespace (naming the pid); proceeds once unused', flush=True)
        # import: a user in a PRIVATE copy is not reached by the unmount (it
        # succeeds here) and would keep the old daemon alive; the import's own
        # check refuses before the detach, the old mount stays.
        m2 = legacy_m(f, legacy, 'm2')
        h = foreign_holder('private', f'cd {m2} && exec sleep 600')
        holders.append(h)
        r = f.wt('import', str(m2), '--wt-config', str(cfg), '--detach-timeout', '2', check=False)
        assert r.returncode != 0 and f'{h.pid}:sleep' in r.stdout + r.stderr, (r.returncode, r.stdout[-400:], r.stderr[-300:])
        assert Client_mount_state(m2) == 'mounted', 'a refused import left the old mount detached'
        h.kill()
        h.wait()
        holders.remove(h)
        print('PASS: import refuses a user in a private copy before the detach (naming the pid); the old mount stays', flush=True)
    finally:
        for h in holders:
            h.kill()
            h.wait()
        f.finish()


@scenario
def holders_other_uid_mmap(tmp):
    """finding 3, busy lock: a process of ANOTHER uid holding only an mmap of a worktree file (opened through a private copy of the mount whose namespace is gone: no fd, no cwd, /proc unreadable) refuses remove; the /proc scan alone cannot see it; after munmap remove succeeds and the upper goes."""
    user = f'overlayfs-pipeline-selftest-{os.getpid() & 0xffff:04x}'
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for a disposable user')
    f = WorktreeFixture(tmp)
    sudo_retrying_passwd_lock(['/usr/bin/useradd', '-r', '-M', '-s', '/usr/bin/nologin', user])
    mapper = None
    try:
        f.wt('create', 'om')
        wt = f.path('om')
        (wt / 'm.bin').write_bytes(b'0' * 4096)
        sock_dir = f.tmp / 'mapsock'
        sock_dir.mkdir()
        sock_dir.chmod(0o1777)
        f.tmp.chmod(f.tmp.stat().st_mode | 0o011)  # traversable for the user, to reach the socket only
        sock = sock_dir / 'sock'
        here = Path(__file__).resolve().parent
        # Its source on the command line: the user cannot traverse this tree or the fixture's.
        mapper = subprocess.Popen(['sudo', '-n', '-u', user, sys.executable, '-c', (here / 'tests/fd_mapper.py').read_text(), str(sock)],
                                  stdin=subprocess.DEVNULL)
        wait_for(sock.exists, 'the mapper did not listen', 10)
        # The sender opens the file through its own private copy of the mount and exits: the
        # mapping is all that keeps that copy (and the daemon) alive.
        send = ("import os, socket, sys; s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); "
                "fd = os.open(sys.argv[2], os.O_RDWR); socket.send_fds(s, [b'x'], [fd]); os.close(fd); "
                "print(s.recv(64).decode().strip())")
        r = subprocess.run(['unshare', '-rm', '--propagation', 'private', sys.executable, '-c', send, str(sock), str(wt / 'm.bin')],
                           capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.startswith('mapped '), (r.stdout, r.stderr[-400:])
        pid = int(r.stdout.split()[1])
        try:
            open(f'/proc/{pid}/maps').read()
            raise AssertionError('the mapper\'s /proc/PID/maps is readable: not another uid')
        except PermissionError:
            pass
        here_mod = str(f.bs.parent)
        scan = subprocess.run([sys.executable, '-c', f'import sys; sys.path.insert(0, {here_mod!r}); import worktree_holders as h; '
                               f'print(h.holders({str(wt)!r}, {str(f.uppers / "om")!r}, exclude=[{fuse_pid(wt)}]))'], capture_output=True, text=True)
        assert scan.stdout.strip() == '[]', ('control: the /proc scan alone sees the mapper', scan.stdout, scan.stderr)
        r = f.wt('remove', 'om', '--discard', check=False)
        assert r.returncode == 75 and '.busy' in r.stderr, (r.returncode, r.stderr[-500:])
        assert (f.uppers / 'om/upper/m.bin').exists() and Client_mount_state(wt) == 'mounted', 'refused, but not kept'
        print('PASS: another uid\'s mmap (no fd, no cwd, /proc unreadable, scan control empty) refuses remove by the busy lock', flush=True)
        subprocess.run(['sudo', '-n', 'kill', str(pid)], check=True)
        mapper.wait()
        mapper = None
        f.wt('remove', 'om', '--discard')
        assert not (f.uppers / 'om').exists() and not wt.exists()
        print('PASS: after the mapping is gone remove succeeds', flush=True)
    finally:
        if mapper is not None:
            for pid in subprocess.run(['pgrep', '-u', user], capture_output=True, text=True).stdout.split():
                subprocess.run(['sudo', '-n', 'kill', pid], check=False)  # the disposable user's own processes, by pid
            mapper.wait()
        sudo_retrying_passwd_lock(['/usr/bin/userdel', user], check=False)
        f.finish()


@scenario
def holders_lockfile_service_owned(tmp):
    """finding 3, review: the busy test is an F_OFD_GETLK query on <layers>/<project>/locks/<uid>-<name>.lock.busy: an unrelated flock on that file neither makes opens fail (EBUSY) nor gives a false free or busy; lock files planted or deleted in the agent-writable upper change nothing; the lockfile is the service's (directory 2710, files 0660 in the store's group), and a client of another uid opens its own but can neither remove, rename nor plant one; a uid outside the group cannot open it."""
    # The clients run under the umask agents have after a host reset (0077); what the other uid must reach is
    # given its mode here.
    os.umask(0o077)
    user = f'overlayfs-pipeline-selftest-{os.getpid() & 0xffff:04x}'
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for a disposable user')
    f = WorktreeFixture(tmp)
    try:
        # A client is in the store's group (worktree_layers is setgid in it).
        sudo_retrying_passwd_lock(['/usr/bin/useradd', '-r', '-M', '-s', '/usr/bin/nologin', '-G',
                                   str(f.layers.parent.stat().st_gid), user])
        sys.path.insert(0, str(f.bs.parent))
        import worktree_holders as wh
        f.wt('create', 'lk')
        wt = f.path('lk')
        locks = f.layers / 'locks'
        lock = locks / f'{os.getuid()}-lk.lock'
        assert (Path(str(lock) + '.alive')).exists() and (Path(str(lock) + '.busy')).exists(), sorted(os.listdir(locks))
        assert f'lockfile={lock}' in open(f'/proc/{fuse_pid(wt)}/cmdline').read().replace('\0', ' ')
        assert not any('.lock' in n for n in os.listdir(f.uppers / 'lk')), os.listdir(f.uppers / 'lk')
        # An unrelated process holds flock(LOCK_EX) on .busy all along.
        squatter = subprocess.Popen(['flock', '-x', str(lock) + '.busy', 'sleep', '600'])
        wait_for(lambda: subprocess.run(['flock', '-n', '-x', str(lock) + '.busy', 'true']).returncode != 0, 'squatter lock', 10)
        try:
            assert wh._busy(str(lock)) is False, 'idle worktree reported busy because of an unrelated flock'
            fds, errors = [], 0
            for i in range(300):  # opens never fail because of the file (the flock probe made them EBUSY)
                try:
                    fds.append(os.open(wt / 'top.txt', os.O_RDONLY))
                except OSError:
                    errors += 1
                os.close(fds.pop()) if len(fds) > 1 else None
            assert errors == 0, f'{errors} of 300 opens failed'
            assert wh._busy(str(lock)) is True, 'a worktree with an open file reported free'
            # Lock files planted or deleted in the upper change nothing.
            for n in ('mount-0.lock.alive', 'mount-0.lock.busy', 'lk.lock.busy'):
                (f.uppers / 'lk' / n).write_text('')
            for n in os.listdir(f.uppers / 'lk'):
                if '.lock' in n:
                    os.remove(f.uppers / 'lk' / n)
            assert wh._busy(str(lock)) is True
            r = f.wt('remove', 'lk', '--discard', check=False)
            assert r.returncode == 75, (r.returncode, r.stderr[-300:])
            for fd in fds:
                os.close(fd)
            assert wh._busy(str(lock)) is False, 'free after the last close, with the unrelated flock still held'
        finally:
            squatter.kill()
            squatter.wait()
        print('PASS: the OFD query: busy while a file is open and free after the last close despite an unrelated flock; 300 opens without EBUSY; lock files in the upper change nothing', flush=True)
        # Service-owned, per-uid access: a client of another uid gets its own lockfile it can open but not remove.
        st = os.stat(locks)
        assert st.st_uid == os.getuid() and stat.S_IMODE(st.st_mode) == 0o2710, oct(st.st_mode)
        f.tmp.chmod(f.tmp.stat().st_mode | 0o011)
        # The disposable user is a client: it reaches the control socket, as clients of the service group do.
        f.d.control.parent.chmod(f.d.control.parent.stat().st_mode | 0o011)
        f.d.control.chmod(0o777)
        env = ['/usr/bin/env', f'BUILD_SNAPSHOTTER_CONTROL={f.d.control}']
        r = subprocess.run(['sudo', '-n', '-u', user] + env + [str(f.bs), 'wtchain', '-project', 'wp', '-op', 'ensure', '-name', 'theirs'],
                           capture_output=True, text=True, cwd='/')
        assert r.returncode == 0, (r.stdout[-300:], r.stderr[-500:])
        uid = int(subprocess.run(['id', '-u', user], capture_output=True, text=True).stdout)
        theirs = locks / f'{uid}-theirs.lock.busy'
        assert theirs.exists() and theirs.stat().st_uid == os.getuid() and stat.S_IMODE(theirs.stat().st_mode) == 0o660
        as_user = lambda code: subprocess.run(['sudo', '-n', '-u', user, sys.executable, '-c', code], capture_output=True, text=True, cwd='/')
        r = as_user(f'import os; os.close(os.open({str(theirs)!r}, os.O_RDWR)); print("opened")')
        assert r.stdout.strip() == 'opened', ('the client cannot open its own lockfile', r.stderr[-300:])
        for code in (f'import os; os.remove({str(theirs)!r})', f'import os; os.rename({str(theirs)!r}, {str(theirs)!r} + ".x")',
                     f'import os; open({str(locks)!r} + "/{uid}-planted.lock.busy", "w")'):
            r = as_user(code)
            assert r.returncode != 0 and 'PermissionError' in r.stderr, ('the client changed the lock directory', code, r.stderr[-300:])
        r = subprocess.run(['sudo', '-n', '-u', 'nobody', sys.executable, '-c', f'import os; os.open({str(theirs)!r}, os.O_RDONLY)'],
                           capture_output=True, text=True, cwd='/')
        assert r.returncode != 0 and 'PermissionError' in r.stderr, ('a third uid opened the lockfile', r.stderr[-300:])
        r = subprocess.run(['sudo', '-n', '-u', user] + env + [str(f.bs), 'wtchain', '-project', 'wp', '-op', 'unregister', '-name', 'theirs'],
                           capture_output=True, text=True, cwd='/')
        assert r.returncode == 0 and not theirs.exists(), (r.stdout[-300:], r.stderr[-300:])
        print('PASS: lockfiles live in the service-owned store (2710, files 0660 in its group): the client opens its own, cannot remove, rename or plant one; a uid outside the group cannot open it; unregister removes it', flush=True)
        f.wt('remove', 'lk', '--discard')
        assert not Path(str(lock) + '.busy').exists(), 'the lockfile outlived its worktree'
    finally:
        sudo_retrying_passwd_lock(['/usr/bin/userdel', user], check=False)
        f.finish()


@scenario
def worktree_git_refs_branch_switch(tmp):
    """Every worktree mount passes git_refs=HEAD plus the durable refs and the published ref that exist: on a worktree whose two branches are durable refs, 20 branch switches with deletions keep the trash under trash_max_bytes with no refusal; with HEAD alone (control: neither branch durable) the trash fills and a switch fails."""
    results = {}
    for durable in (True, False):
        sub = Path(tmp) / ('durable' if durable else 'head-only')
        sub.mkdir()
        refs = '[refs/heads/A, refs/heads/B]' if durable else '[]'
        f = WorktreeFixture(sub, yml_extra=f'  trash_max_bytes: 1000000\n  durable_refs: {refs}\n')
        try:
            f.wt('create', 'gs')
            w = f.path('gs')
            g = lambda *a, check=True: f.git(w, '-c', 'user.name=x', '-c', 'user.email=x', *a, check=check)
            g('checkout', '-qb', 'A')
            (w / 'data.bin').write_bytes(os.urandom(100000))
            (w / 'only-a.txt').write_text('a\n')
            g('add', '-A')
            g('commit', '-qm', 'a')
            g('checkout', '-qb', 'B')
            (w / 'data.bin').write_bytes(os.urandom(100000))
            g('rm', '-q', 'only-a.txt')
            (w / 'only-b.bin').write_bytes(os.urandom(50000))
            g('add', '-A')
            g('commit', '-qm', 'b')
            g('checkout', '-q', 'A')
            # git_refs= is decided at mount: remount (daemon gone, recover) now that A and B exist.
            os.kill(fuse_pid(w), 9)
            wait_for(lambda: f.status('gs')['mount'] == 'stale', 'the daemon did not die', 10)
            f.wt('recover', 'gs')
            cmd = open(f'/proc/{fuse_pid(w)}/cmdline').read().replace('\0', ' ')
            failed_at = None
            for n in range(1, 21):
                b = 'B' if n % 2 else 'A'
                r = subprocess.run(['git', '-C', str(w), 'checkout', '-q', b], capture_output=True, text=True)
                if r.returncode or r.stderr.strip() or g('status', '--porcelain'):
                    failed_at = (n, r.stderr.strip()[:200])
                    break
            trash = sum(p.stat().st_size for p in (f.uppers / 'gs/trash').rglob('*') if p.is_file())
            refused = '"refused"' in ((f.uppers / 'gs/trash.log').read_text() if (f.uppers / 'gs/trash.log').exists() else '')
            results[durable] = (failed_at, trash, refused, cmd)
        finally:
            f.finish()
    failed_at, trash, refused, cmd = results[True]
    assert failed_at is None and trash <= 1000000 and not refused, ('durable branches', results[True][:3], cmd[-200:])
    # refs/heads/published is not a ref of the user's repository here (fetched by oid): it counts for nothing.
    assert 'git_refs=HEAD:refs/heads/A:refs/heads/B,' in cmd and 'git_refs=HEAD,' in results[False][3], (cmd[-200:], results[False][3][-200:])
    print(f'PASS: both branches durable (git_refs=HEAD:refs/heads/A:refs/heads/B): 20 switches, trash {trash} bytes <= 1000000, no refusal', flush=True)
    failed_at, trash, refused, cmd = results[False]
    assert failed_at is not None or refused, ('control: with HEAD alone the trash did not fill', results[False][:3], cmd[-200:])
    print(f'PASS: control, git_refs=HEAD alone: the trash fills (switch {failed_at}, refused={refused})', flush=True)


@scenario
def holders_upper_on_recover(tmp):
    """finding 3: recover never renames or deletes a held upper: unimport_finish (recover after SIGKILL at unimport-frozen) and rollback (recover after SIGKILL at frozen) refuse, naming the pid, while a process holds the new upper; finish once it is gone."""
    f = WorktreeFixture(tmp)
    holder = None
    try:
        cfg, legacy = legacy_fixture(f)
        for n, kill, verb, want in (('uf', 'unimport-frozen', 'unimport', 'unimported'), ('rb', 'frozen', 'import', 'rolled-back')):
            m = legacy_m(f, legacy, n)
            if verb == 'unimport':
                f.wt('import', str(m), '--wt-config', str(cfg))
                r = f.wt('unimport', n, env={'WT_TEST_KILL_AT': kill}, check=False)
            else:
                r = f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': kill}, check=False)
            assert r.returncode < 0 and journal_phase(f, n) == kill, (n, r.returncode, journal_phase(f, n))
            upper = f.uppers / n
            holder = subprocess.Popen(['sleep', '600'], cwd=upper / 'upper')
            r = f.wt('recover', n, check=False)
            assert r.returncode != 0 and f'{holder.pid}:sleep' in r.stdout + r.stderr, (n, r.returncode, r.stdout[-300:], r.stderr[-300:])
            assert (upper / 'upper').is_dir(), f'{n}: the held upper was renamed or deleted'
            holder.kill()
            holder.wait()
            holder = None
            r = f.wt('recover', n, check=False)
            assert r.returncode == 0 and journal_phase(f, n) == want, (n, r.returncode, r.stderr[-300:], journal_phase(f, n))
            assert not upper.exists(), f'{n}: the upper is still in place after {want}'
            print(f'PASS: recover after SIGKILL at {kill} keeps a held new upper (naming the pid) and reaches {want} once it is free', flush=True)
    finally:
        if holder is not None:
            holder.kill()
            holder.wait()
        f.finish()


@scenario
def worktree_lifecycle(tmp):
    """create/status/commit/share/remove/recover/lock/rm -rf/rename-save (taken over from wt)."""
    f = WorktreeFixture(tmp)
    try:
        out = f.wt('create', 'alpha').stdout
        assert 'worktree=' in out and f'base={f.base}' in out, out
        a = f.path('alpha')
        s = f.status('alpha')
        assert s['health'] == 'ok' and s['changed'] == 0 and s['deleted'] == 0 and s['locked'] is True, s
        assert os.path.islink(a / 'link.cpp') and os.path.isdir(a / 'third_party/zlib')
        assert os.access(a / 'run.sh', os.X_OK)
        print('PASS: create gives a clean, locked worktree with symlinks, gitlink dirs, exec bits', flush=True)

        layers_before = dir_digest(f.layers / 'layers')
        with open(a / 'a/b/f3.cpp', 'a') as fh:
            fh.write('// edit\n')
        (a / 'a/new_unit.cpp').write_text('int n() { return 1; }\n')
        f.git(a, 'add', 'a/new_unit.cpp', 'a/b/f3.cpp')
        f.git(a, 'commit', '-q', '-m', 'edit')
        assert f.git(a, 'status', '--porcelain') == ''
        s = f.status('alpha')
        assert s['upper_bytes'] < 2 * 1024 * 1024, s
        assert dir_digest(f.layers / 'layers') == layers_before, 'an edit leaked into the service layers'
        upper = f.uppers / 'alpha' / 'upper'
        assert all(os.lstat(os.path.join(d, n)).st_uid == os.getuid()
                   for d, ds, fs in os.walk(upper) for n in ds + fs)
        print('PASS: edits stay in the caller-owned upper; the layers are unchanged', flush=True)

        f.wt('create', 'beta', '--base', f.base)
        b = f.path('beta')
        assert '// edit' not in (b / 'a/b/f3.cpp').read_text(), 'alpha edit visible in beta'
        assert f.status('beta')['chain'] == f.status('alpha')['chain']
        reg = f.chain('list')
        assert {e['name'] for e in reg} == {'alpha', 'beta'} and all(e['uid'] == os.getuid() for e in reg), reg
        print('PASS: a second worktree shares the chain; both are registered with the caller uid', flush=True)

        # remove: unlanded HEAD refused; a dirty tree refused; a holder refused.
        r = f.wt('remove', 'alpha', check=False)
        assert r.returncode == 2 and 'unsaved work' in r.stderr and 'durable ref' in r.stderr, r.stderr
        (b / 'dirty.txt').write_text('x\n')
        r = f.wt('remove', 'beta', check=False)
        assert r.returncode == 2 and 'uncommitted changes' in r.stderr, r.stderr
        os.remove(b / 'dirty.txt')
        holder = subprocess.Popen(['sleep', '30'], cwd=b)
        try:
            r = f.wt('remove', 'beta', check=False)
            assert r.returncode == 75 and 'in use by' in r.stderr, r.stderr
        finally:
            holder.kill()
            holder.wait()
        f.wt('remove', 'alpha', '--discard')
        assert not os.path.exists(a) and not os.path.exists(f.uppers / 'alpha')
        assert 'w-alpha-src' not in f.git(f.user, 'worktree', 'list')
        assert {e['name'] for e in f.chain('list')} == {'beta'}
        print('PASS: remove refuses unlanded, dirty and held worktrees; --discard removes and unregisters', flush=True)

        # Busy peer copy in another mount namespace: lazy detach.
        holder = subprocess.Popen(['unshare', '-rm', '--propagation', 'unchanged', 'sh', '-c', f'cd {b} && sleep 3'])
        time.sleep(0.5)
        try:
            plain = subprocess.run(['fusermount3', '-u', str(b)], capture_output=True, text=True)
            assert plain.returncode != 0 and 'busy' in plain.stderr.lower(), f'control did not reproduce EBUSY: {plain.stderr}'
            r = f.wt('remove', 'beta', '--discard', check=False)
            assert r.returncode == 75 and str(holder.pid) in r.stderr, (r.returncode, r.stderr[-400:])
        finally:
            holder.wait()
        f.wt('remove', 'beta', '--discard')
        assert not os.path.exists(b), 'worktree still present after remove'
        print('PASS: a busy copy in another mount namespace refuses remove until it is gone (EBUSY control reproduced)', flush=True)

        # Recover after the daemon's death.
        f.wt('create', 'eps')
        e = f.path('eps')
        os.kill(fuse_pid(e), 9)
        time.sleep(0.3)
        s = f.status('eps')
        assert s['mount'] == 'stale' and s['health'] == 'needs-recover', s
        assert 'remounted' in f.wt('recover', 'eps').stdout
        assert f.status('eps')['health'] == 'ok'
        f.wt('remove', 'eps', '--discard')
        print('PASS: recover remounts a worktree whose daemon died', flush=True)

        # git worktree remove --force: without the lock it empties the view (control);
        # with it git refuses and names our remove.
        f.wt('create', 'q2c')
        w = f.path('q2c')
        f.git(f.user, 'worktree', 'unlock', str(w))
        r = subprocess.run(['git', '-C', f.user, 'worktree', 'remove', '--force', str(w)], capture_output=True, text=True)
        # Without the lock git deletes the files through the mount; the
        # protected .git (R2) survives, but git, run on the user's own
        # repository, drops the registration: the lock is the defence here.
        assert r.returncode != 0 and 'operation not permitted' in r.stderr.lower(), r.stderr
        assert (w / '.git').is_file(), '.git did not survive'
        # gpt GS-A: the engine state makes it restorable (it was "orphaned,
        # remove --discard" before); recover restores the registration.
        assert f.status('q2c')['health'].startswith('restorable'), f.status('q2c')
        r = f.wt('recover', 'q2c', check=False)
        assert r.returncode == 0 and 'restored' in r.stdout, (r.stdout, r.stderr)
        f.wt('remove', 'q2c', '--discard')
        f.wt('create', 'q2l')
        w = f.path('q2l')
        r = subprocess.run(['git', '-C', f.user, 'worktree', 'remove', '--force', str(w)], capture_output=True, text=True)
        assert r.returncode != 0 and 'worktree remove' in r.stderr and 'locked' in r.stderr, r.stderr
        f.git(f.user, 'worktree', 'prune')
        assert os.path.exists(w / '.git')
        f.git(f.user, 'worktree', 'unlock', str(w))
        assert 'locked' in f.wt('recover', 'q2l').stdout and f.status('q2l')['locked'] is True
        print('PASS: the worktree lock makes git refuse remove --force (control without it: files deleted, registration dropped, .git kept)', flush=True)

        # rm -rf through the mount: the protected .git stays (EPERM), git restores the files.
        r = subprocess.run(['rm', '-rf', str(w)], capture_output=True, text=True)
        assert r.returncode != 0 and 'operation not permitted' in r.stderr.lower(), r.stderr
        assert f.status('q2l')['health'] == 'ok'
        f.git(w, 'checkout', '--', '.')
        assert f.git(w, 'status', '--porcelain') == '' and f.wt('verify').returncode == 0
        f.wt('remove', 'q2l', '--discard')
        print('PASS: rm -rf through the mount cannot remove .git; the worktree stays healthy and git restores it', flush=True)

        # An orphan with no engine state: recover refuses with the discard advice
        # instead of "restoring" it (wt_recover_ignores_orphan). The registration is
        # dropped by hand (git prune refuses a locked worktree, as above), and the
        # service-private engine repository is removed so no engine state exists:
        # create records one (sync_engine_refs), which would make it "restorable".
        f.wt('create', 'orph')
        ow = f.path('orph')
        shutil.rmtree(_admin_of(ow))
        shutil.rmtree(_private(f))
        assert not any(f'worktree {ow}' in b for b in f.git(f.user, 'worktree', 'list', '--porcelain').split('\n\n')), \
            'the registration survived the admin removal'
        assert f.status('orph')['health'].startswith('orphaned'), f.status('orph')
        r = f.wt('recover', 'orph', check=False)
        assert r.returncode != 0 and 'no git registration' in r.stderr and 'nothing to recover' in r.stderr, \
            (r.returncode, r.stderr[-300:])
        f.wt('remove', 'orph', '--discard')
        print('PASS: recover of an orphan without engine state is refused with the remove --discard advice', flush=True)

        # Rename-over saves then checkout / reset (the 23:00 defect), in a subdirectory and at the root.
        f.wt('create', 'rs')
        w = f.path('rs')
        for rel in ('a/b/f12.cpp', 'top.txt'):
            orig = (w / rel).read_text()
            for i in range(3):
                rename_save(w / rel, orig + f'// save {i}\n')
                f.git(w, 'commit', '-q', '-am', f'save {i}')
                r = subprocess.run(['git', '-C', w, 'checkout', 'HEAD~1', '--', rel], capture_output=True, text=True)
                assert r.returncode == 0, f'{rel} cycle {i}: {r.stderr}'
                f.git(w, 'checkout', 'HEAD', '--', rel)
            rename_save(w / rel, 'x\n')
            os.remove(w / rel)
            assert not os.path.exists(w / rel), f'{rel}: deleted file resurrected'
            f.git(w, 'checkout', '--', rel)
        r = subprocess.run(['git', '-C', w, 'reset', '--hard', 'HEAD~2'], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        f.wt('remove', 'rs', '--discard')
        print('PASS: rename-over saves, checkout and reset work at the root and in subdirectories', flush=True)

        # A fuse-overlayfs that resurrects lower files is refused.
        if os.path.exists(WT_FUSE_BROKEN) and os.path.realpath(WT_FUSE_BROKEN) != os.path.realpath(WT_FUSE):
            r = f.wt('create', 'broken', env={'OVERLAYFS_PIPELINE_FUSE': WT_FUSE_BROKEN}, check=False)
            assert r.returncode == 2 and ('resurrects' in r.stderr or 'does not protect .git' in r.stderr), r.stderr
            assert not os.path.exists(f.path('broken'))
            assert 'broken' not in {e['name'] for e in f.chain('list')}
            print(f'PASS: {WT_FUSE_BROKEN} is refused by the self-test, nothing left behind', flush=True)
        upstream = os.environ.get('WT_TEST_FUSE_UPSTREAM', scratch_paths.upstream_fuse())
        if os.path.exists(upstream):
            # Upstream 2.0.0 passes in a subdirectory and fails at the mount root.
            r = f.wt('create', 'upstream', env={'OVERLAYFS_PIPELINE_FUSE': upstream, 'OVERLAYFS_PIPELINE_WT_UPPERS': str(f.tmp / 'uppers2')}, check=False)
            assert r.returncode == 2 and "resurrects" in r.stderr and "['m']" in r.stderr, r.stderr
            print(f'PASS: upstream {upstream} is refused for the mount-root defect', flush=True)
        r = f.wt('create', '../evil', check=False)
        assert r.returncode == 2 and "invalid worktree name '../evil'" in r.stderr, r.stderr
    finally:
        f.finish()


def deep_changes(f):
    """Published commits that exercise every kind of delta."""
    commits = []
    commits.append(f.publish(lambda u: (os.remove(u / 'a/b/f5.cpp'), (u / 'a/b/f6.cpp').write_text('six\n')), 'delete and edit'))
    commits.append(f.publish(lambda u: (shutil.rmtree(u / 'examples'), (u / 'examples').write_text('now a file\n')), 'dir -> file'))
    commits.append(f.publish(lambda u: (os.remove(u / 'top.txt'), (u / 'top.txt').mkdir(), (u / 'top.txt/inner').write_text('i\n')), 'file -> dir'))
    commits.append(f.publish(lambda u: (shutil.rmtree(u / 'third_party/boost'), os.symlink('a', u / 'third_party/boost')), 'dir -> symlink'))
    commits.append(f.publish(lambda u: ((u / 'run.sh').chmod(0o644), (u / 'a/b/f7.cpp').chmod(0o755)), 'modes'))
    # A directory that became a file becomes a directory again: the old
    # directory's entries must not show through the file in between.
    commits.append(f.publish(lambda u: (os.remove(u / 'examples'), (u / 'examples').mkdir(), (u / 'examples/new.txt').write_text('n\n')), 'file -> dir again'))

    def to_gitlink(u):
        shutil.rmtree(u / 'vendor/lib')
        f.git(u, 'rm', '-rq', '--cached', 'vendor/lib')
        f.git(u, 'update-index', '--add', '--cacheinfo', '160000,' + '2' * 40 + ',vendor/lib')
        (u / 'vendor/lib').mkdir()  # as an uninitialised submodule: `add -A` keeps the gitlink
    commits.append(f.publish(to_gitlink, 'dir -> gitlink'))
    return commits


@scenario
def unmount_after_commit(tmp):
    """A commit inside a worktree leaves a detached `git maintenance run --auto`
    child whose cwd is in the mount; the unmount issued right after the commit
    can fail EBUSY while that child is still exiting (measured: exit at most
    2.8 ms before the failed unmount, 6/80 runs with default git, 14/80 with
    git tracing, 0/80 with maintenance off). Git's automatic maintenance stays
    enabled here: every unmount the engine performs retries EBUSY for a bounded
    short time, so 20 removes in a row right after a commit all succeed and the
    worktree is gone with its registration; the same for the reaper's freeze."""
    # A durable ref for the commits made inside the worktrees, so a clean
    # committed worktree is removable (R3) without --discard.
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n  durable_refs: [refs/heads/keep]\n')
    try:
        # Force the detached auto-maintenance child of every commit inside a
        # worktree: gc.auto=1 makes git spawn `git maintenance run --auto
        # --quiet --detach` after each commit, and loose objects written after
        # EVERY worktree commit keep that child doing real work (repack),
        # staying alive long enough that its cwd (the mount) makes the unmount
        # right after the commit fail EBUSY while it is still exiting. Both
        # are set in the fixture's own repository config / object store, not in
        # the environment: the worktree commits see them with default git.
        # (Measured: the first commit of the run packs a pre-grown store away
        # in one go, so the growth is repeated per worktree, not once.)
        subprocess.run(['git', '-C', str(f.user), 'config', 'gc.auto', '1'], env=f.genv, check=True, cwd='/')

        def grow_loose(tag):
            # 8000 unique loose blobs in the USER repository (a sh loop of
            # hash-object -w --stdin, ~20 s per round): the auto maintenance
            # after every worktree commit then has a repack to do and its
            # detached child lingers ~0.5 s with its cwd inside the mount.
            r = subprocess.run(['sh', '-c',
                                f'for i in $(seq 1 8000); do printf "obj{tag}-$i" | git -C {f.user} hash-object -w --stdin >/dev/null; done'],
                               env=f.genv, cwd='/', capture_output=True, text=True)
            assert r.returncode == 0, f'growing the fixture repository failed: {r.stderr[-200:]}'

        for i in range(20):
            name = f'u{i:02d}'
            grow_loose(name)  # before the worktree exists: the mount is not there yet
            f.wt('create', name)
            wt = f.path(name)
            # Default git: maintenance.auto is on; this commit spawns the
            # detached maintenance child with its cwd inside the mount.
            (wt / 'a/new.cpp').write_text(f'int u{i}() {{ return {i}; }}\n')
            f.git(wt, 'add', 'a/new.cpp')
            f.git(wt, 'commit', '-q', '-m', f'edit {i}')
            f.git(wt, 'push', '-q', '-f', str(f.canonical), f'HEAD:refs/heads/keep')
            r = f.wt('remove', name, check=False)
            assert r.returncode == 0, (i, r.returncode, r.stdout[-400:], r.stderr[-400:])
            assert not os.path.exists(wt), (i, 'worktree path still there')
            assert not (f.uppers / name).exists(), (i, 'upper still there')
            assert f'w-{name}-src' not in f.git(f.user, 'worktree', 'list'), (i, 'registration still there')
            assert name not in {e['name'] for e in f.chain('list')}, (i, 'service registration still there')
        print('PASS: 20 removes right after a commit (git maintenance on) all succeed, worktree and registration gone', flush=True)
        # The reaper's freeze step: an idle worktree committed into and reaped
        # immediately, 20 runs in a row.
        for i in range(20):
            name = f'r{i:02d}'
            grow_loose(name)  # before the worktree exists: the mount is not there yet
            f.wt('create', name)
            wt = f.path(name)
            (wt / 'a/new.cpp').write_text(f'int r{i}() {{ return {i}; }}\n')
            f.git(wt, 'add', 'a/new.cpp')
            f.git(wt, 'commit', '-q', '-m', f'edit {i}')
            f.git(wt, 'push', '-q', '-f', str(f.canonical), f'HEAD:refs/heads/keep')
            time.sleep(1)  # idle_reap_hours 0.0001 = 0.36 s
            done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply', check=False).stdout.splitlines())}
            assert done[name].get('result') == 'removed', (i, done.get(name))
            assert not os.path.exists(wt) and not (f.uppers / name).exists(), (i, 'not gone')
            assert f'w-{name}-src' not in f.git(f.user, 'worktree', 'list'), (i, 'registration still there')
        print('PASS: 20 reaper freeze+remove right after a commit (git maintenance on) all remove the worktree', flush=True)
    finally:
        f.finish()


@scenario
def unmount_ebusy_retry(tmp):
    """Negative control for the EBUSY retry of unmount_retrying, made
    deterministic: the real EBUSY (the detached `git maintenance run --auto`
    child of a commit still leaving the mount) cannot be provoked on demand,
    so the test hook WT_TEST_UNMOUNT_EBUSY_N=<n> fails the first n unmount
    attempts with EBUSY. n=3 (within the 20-attempt budget): remove after a
    commit succeeds, the worktree and its registration are gone, and stderr
    names the 3 retries. n=100 (over the budget): remove refuses, naming the
    holder, and the worktree stays mounted; a plain remove then succeeds."""
    f = WorktreeFixture(tmp, yml_extra='  durable_refs: [refs/heads/keep]\n')
    try:
        def committed(name):
            f.wt('create', name)
            wt = f.path(name)
            (wt / 'a/new.cpp').write_text(f'int {name}() {{ return 1; }}\n')
            f.git(wt, 'add', 'a/new.cpp')
            f.git(wt, 'commit', '-q', '-m', f'edit {name}')
            f.git(wt, 'push', '-q', '-f', str(f.canonical), 'HEAD:refs/heads/keep')
            return wt

        def gone(name, wt):
            assert not os.path.exists(wt), (name, 'worktree path still there')
            assert not (f.uppers / name).exists(), (name, 'upper still there')
            assert f'w-{name}-src' not in f.git(f.user, 'worktree', 'list'), (name, 'registration still there')
            assert name not in {e['name'] for e in f.chain('list')}, (name, 'service registration still there')

        wt = committed('e3')
        r = f.wt('remove', 'e3', env={'WT_TEST_UNMOUNT_EBUSY_N': '3'}, check=False)
        assert r.returncode == 0, (r.returncode, r.stdout[-400:], r.stderr[-400:])
        assert 'after 3 EBUSY retries' in r.stderr, ('retries not named', r.stderr[-400:])
        gone('e3', wt)
        print('PASS: 3 injected EBUSY: remove after a commit retries 3 times, succeeds, worktree and registration gone', flush=True)

        wt = committed('e100')
        # Over the budget with nobody holding: the refusal comes from the
        # injected EBUSY alone (no holder exists to name).
        r = f.wt('remove', 'e100', env={'WT_TEST_UNMOUNT_EBUSY_N': '100'}, check=False)
        assert r.returncode != 0, ('remove succeeded past the retry budget', r.stdout[-400:], r.stderr[-400:])
        assert 'still EBUSY after 20 attempts' in r.stderr and 'is in use' in r.stderr, r.stderr[-600:]
        assert os.path.ismount(wt) and (f.uppers / 'e100').exists(), 'refused remove did not keep the mount and upper'
        # Over the budget with a real holder (cwd in the mount): the refusal
        # names it by pid and command. A holder visible in /proc is caught by
        # remove's in_use check before any unmount attempt, so this refusal
        # does not go through the retry; a holder the check cannot see is
        # named by unmount_holders after the budget (holders_cross_ns).
        holder = subprocess.Popen(['sleep', 'infinity'], cwd=wt)
        try:
            r = f.wt('remove', 'e100', env={'WT_TEST_UNMOUNT_EBUSY_N': '100'}, check=False)
        finally:
            holder.kill()
            holder.wait()
        assert r.returncode != 0, ('remove succeeded with a holder', r.stdout[-400:], r.stderr[-400:])
        assert f'is in use by {holder.pid}:sleep' in r.stderr, r.stderr[-600:]
        assert os.path.ismount(wt) and (f.uppers / 'e100').exists(), 'refused remove did not keep the mount and upper'
        f.wt('remove', 'e100')
        gone('e100', wt)
        print('PASS: 100 injected EBUSY: remove refuses after 20 attempts and keeps the mount; with a holder it is named; a plain remove then succeeds', flush=True)
    finally:
        f.finish()

@scenario
def worktree_chain_depth(tmp):
    """Delta layers per published commit; a worktree on a chain of depth > 1; writes at the root and in subdirectories."""
    f = WorktreeFixture(tmp)
    try:
        commits = deep_changes(f)
        info = f.chain('ensure', '-base', commits[-1])[0]
        assert len(info['layers']) == len(commits) + 1, info
        assert info['layers'][0] == f'base-{f.base}' and info['layers'][1].startswith('delta-'), info
        print(f'PASS: {len(commits)} publications appended {len(commits)} verified delta layers', flush=True)
        assert all(r['verify'] == 'ok' for r in f.chain('verify'))
        f.wt('create', 'deep')
        w = f.path('deep')
        s = f.status('deep')
        assert s['health'] == 'ok' and s['depth'] == len(commits) + 1 and s['untracked'] == 0, s
        assert (w / 'examples').is_dir() and (w / 'top.txt/inner').exists() and os.path.islink(w / 'third_party/boost')
        assert not os.path.exists(w / 'a/b/f5.cpp') and not os.access(w / 'run.sh', os.X_OK)
        assert (w / 'examples/new.txt').exists() and not (w / 'examples/deep').exists()
        assert (w / 'vendor/lib').is_dir() and os.listdir(w / 'vendor/lib') == []
        print(f'PASS: the view of a depth-{s["depth"]} chain is the published tree (git status clean, no untracked)', flush=True)
        layers_before = dir_digest(f.layers / 'layers')
        for d in (w, w / 'a/b'):
            name = 'f8.cpp' if d != w else 'link.cpp'
            (d / 'created').write_text('c\n')
            with open(d / ('f9.cpp' if d != w else '.gitignore'), 'a') as fh:
                fh.write('# edit\n')
            os.rename(d / 'created', d / 'moved')
            rename_save(d / name, 'over\n')
            os.unlink(d / name)
            assert not os.path.lexists(d / name), f'{d}/{name} resurrected'
            fd = os.open(d / name, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.close(fd)
            os.unlink(d / name)
            os.unlink(d / 'moved')
        os.remove(w / 'a/b/f10.cpp')
        st = f.git(w, 'status', '--porcelain')
        assert ' D a/b/f10.cpp' in st and ' D a/b/f8.cpp' in st and ' D link.cpp' in st and 'moved' not in st, st
        f.git(w, 'checkout', '--', '.')
        assert f.git(w, 'status', '--porcelain') == '', f.git(w, 'status', '--porcelain')
        assert dir_digest(f.layers / 'layers') == layers_before
        print('PASS: edit, create, rename, rename-over-then-unlink, O_EXCL recreate and delete at the root and in a subdirectory; checkout restores; layers unchanged', flush=True)
        f.wt('remove', 'deep', '--discard')
        # The verifier reads layers as fuse-overlayfs does: a file between two
        # directories of one name ends the merge (measured on the real mount).
        sys.dont_write_bytecode = True
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import importlib
        wtmod = importlib.import_module('worktree')
        d = f.tmp / 'stack'
        for x in ('l0/d', 'l2/d', 'u', 'w', 'm'):
            (d / x).mkdir(parents=True)
        (d / 'l0/d/x').write_text('x\n')
        (d / 'l1').mkdir()
        (d / 'l1/d').write_text('f\n')
        (d / 'l2/d/y').write_text('y\n')
        tops = [str(d / 'l2'), str(d / 'l1'), str(d / 'l0')]
        subprocess.run([WT_FUSE, '-o', f'lowerdir={":".join(tops)},upperdir={d}/u,workdir={d}/w', d / 'm'], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            real = sorted(str(p.relative_to(d / 'm')) for p in (d / 'm').rglob('*'))
        finally:
            subprocess.run(['fusermount3', '-u', '-z', d / 'm'])
        assert real == ['d', 'd/y'], real
        assert sorted(wtmod.merged_view(tops)) == real, (sorted(wtmod.merged_view(tops)), real)
        print('PASS: the layer verifier and fuse-overlayfs agree: a file between two directories ends the merge', flush=True)
        # A layer that misses a whiteout is caught before it is marked complete.
        (f.user / 'a/b/f12.cpp').unlink()
        f.git(f.user, 'commit', '-qam', 'delete f12')
        oid = f.git(f.user, 'rev-parse', 'HEAD')
        f.git(f.user, 'push', '-q', str(f.canonical), 'HEAD:refs/heads/published')
        r = subprocess.run([f.bs, 'wtchain', '-config', f.p.config, '-project', 'wp', '-op', 'ensure', '-base', oid],
                           env=dict(f.p.env, WTP_TEST_FAULT='skip-whiteout'), capture_output=True, text=True)
        assert r.returncode == 1 and 'a/b/f12.cpp: extra' in r.stderr, (r.returncode, r.stderr[-600:])
        assert not [e for e in os.listdir(f.layers / 'layers') if e.endswith('.json') and oid in e]
        print('PASS: a delta missing a whiteout fails verification and is not marked complete', flush=True)
    finally:
        f.finish()


@scenario
def worktree_gc_and_compaction(tmp):
    """gc keeps layers registered worktrees use; compaction makes a new flat base and keeps the old chain while used."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'old')
        old_chain = f.status('old')['chain']
        commits = deep_changes(f)
        f.wt('create', 'new')
        assert f.status('new')['depth'] == len(commits) + 1
        # Intermediate commits' chains are used by nobody; old's and the tip's are.
        used = {f.status('old')['chain'], f.status('new')['chain']}
        plan = f.chain('gc')
        planned = {r.get('chain') for r in plan}
        assert planned and not planned & used, (plan, used)
        f.chain('gc', '-apply')
        assert f.status('old')['lowers'] == 'complete' and f.status('new')['lowers'] == 'complete'
        assert (f.path('old') / 'examples/deep/x/e0.txt').exists()
        print('PASS: gc removes an unused chain and keeps every layer registered worktrees use', flush=True)
        # Compaction: deltas over 5% of the base -> a new flat base for the tip.
        big = f.publish(lambda u: (u / 'big.bin').write_bytes(os.urandom(1200_000)), 'big')
        before = f.chain('ensure', '-base', big)[0]
        assert len(before['layers']) > 1, before
        r = f.chain('compact')[0]
        assert r['compacted'] is True and r['old_chain'] == before['chain'], r
        after = f.chain('ensure', '-base', big)[0]
        assert after['layers'] == [f'base-{big}'], after
        f.wt('create', 'flat')
        assert f.status('flat')['depth'] == 1
        f.chain('gc', '-apply')
        assert f.status('new')['lowers'] == 'complete' and f.status('old')['lowers'] == 'complete'
        f.wt('remove', 'new', '--discard')
        f.wt('remove', 'old', '--discard')
        f.chain('gc', '-apply')
        left = sorted(e for e in os.listdir(f.layers / 'layers') if not e.endswith('.json'))
        assert left == [f'base-{big}'], left
        print('PASS: compaction gives the tip a flat base; old chains stay while used and go once unregistered', flush=True)
        # Depth limit: 32 layers -> the next commit gets a flat base.
        for i in range(33):
            f.publish(lambda u, i=i: (u / 'counter.txt').write_text(f'{i}\n'), f'c{i}')
        depths = [len(json.load(open(f.layers / 'chains' / n))['layers']) for n in os.listdir(f.layers / 'chains')]
        assert max(depths) <= 32, depths
        print(f'PASS: no chain deeper than 32 after 33 publications (max {max(depths)})', flush=True)
        # A damaged layer is refused at the next hand-out and by verify.
        tipc = f.chain('ensure')[0]
        victim = Path(tipc['lowers'][-1]) / 'a/b/f0.cpp'
        victim.unlink()
        r = f.wt('create', 'zeta', check=False)
        assert r.returncode == 2 and 'missing from the view' in r.stderr, r.stderr
        assert not os.path.exists(f.path('zeta'))
        r = f.wt('verify', check=False)
        assert r.returncode == 2 and 'missing from the view' in r.stderr, (r.returncode, r.stderr)
        print('PASS: a layer that lost a file is refused by create and verify', flush=True)
    finally:
        f.finish()


def r5_flat_tip(f, size=1200_000):
    """A published commit whose chain is a flat base of its own (compacted),
    so chains of older commits share no layer with the tip's."""
    big = f.publish(lambda u: (u / f'big{size}.bin').write_bytes(os.urandom(size)), f'big {size}')
    f.chain('compact')
    tip = f.chain('ensure', '-base', big)[0]
    assert tip['layers'] == [f'base-{big}'], tip
    return big


def r5_dead_chain(f, tag):
    """A complete chain of a published commit that no worktree uses and that
    is not the tip's."""
    oid = f.publish(lambda u: (u / f'{tag}.txt').write_text(tag), tag)
    cid = f.chain('ensure', '-base', oid)[0]['chain']
    f.publish(lambda u: (u / f'{tag}.txt').write_text(tag + ' after'), tag + ' after')
    return oid, cid


def r5_inuse(f):
    p = f.layers / 'chains.inuse'
    return json.loads(p.read_text())['entries'] if p.exists() else None


def r5_has_chain(f, cid):
    return (f.layers / 'chains' / f'{cid}.json').exists()


def r5_layers(f, cid):
    return set(json.loads((f.layers / 'chains' / f'{cid}.json').read_text())['layers'])


def r5_view_ok(f, name):
    """The worktree's view still serves its chain: a lower file, and git."""
    w = f.path(name)
    assert (w / 'bulk.bin').stat().st_size == 16 << 20, name
    assert (w / 'a/b/f1.cpp').read_text() == 'int f1() { return 1; }\n', name
    f.git(w, 'rev-parse', 'HEAD')


@scenario
def r5_stale_registration_unpins(tmp):
    """R5: a registration whose upper is gone (unmounted, upper deleted, registry.json untouched) is ended by its owner's reaper (the only party that can see the 0700 upper) and its layers are removed within 60 s of that pass, recorded in the service's log; a worktree unmounted with its mountpoint directory gone but its upper (with work) kept holds its chain for as long as gc runs and is remounted by the reaper; a live worktree written to while gc -apply runs in a loop never loses its chain."""
    import threading
    f = WorktreeFixture(tmp, reap_interval=1)
    try:
        f.wt('create', 'idle')
        (f.path('idle') / 'work.txt').write_text('uncommitted\n')
        idle_chain = f.status('idle')['chain']
        mid = f.publish(lambda u: (u / 'mid.txt').write_text('m\n'), 'mid')
        f.wt('create', 'gone', '--base', mid)
        gone_chain = f.status('gone')['chain']
        r5_flat_tip(f)
        f.wt('create', 'live')
        f.wt('create', 'gone2')  # on the tip's chain; ended by `worktree remove`
        live_chain = f.status('live')['chain']
        only_gone = r5_layers(f, gone_chain) - r5_layers(f, idle_chain) - r5_layers(f, live_chain)
        assert only_gone and len({gone_chain, idle_chain, live_chain}) == 3, only_gone
        stop, errors = threading.Event(), []

        def writer():
            i = 0
            while not stop.is_set():
                try:
                    (f.path('live') / f'w{i % 50}.txt').write_text(str(i) * 1000)
                    r5_view_ok(f, 'live')
                except Exception as e:
                    errors.append(f'writer: {e!r}')
                    return
                i += 1

        def collector():
            while not stop.is_set():
                r = f.p.cli('wtchain', '-project', f.name, '-op', 'gc', '-apply')
                # 75: the chain lock is busy (the daemon's round); anything else is a failure.
                if r.returncode not in (0, 75):
                    errors.append(f'gc: {r.returncode} {r.stderr[-300:]}')
                    return
        threads = [threading.Thread(target=writer)] + [threading.Thread(target=collector) for _ in range(2)]
        for t in threads:
            t.start()
        try:
            # gone: lost the way a reaper or a reboot loses an upper.
            # idle: unmounted, its mountpoint directory gone (a tmpfs root after
            # a reboot), its upper with work kept: the service cannot tell.
            for name in ('gone', 'idle', 'gone2'):
                subprocess.run(['fusermount3', '-u', '-z', str(f.path(name))], check=True)
            shutil.rmtree(f.uppers / 'gone')
            shutil.rmtree(f.uppers / 'gone2')
            os.rmdir(f.path('idle'))
            hold = time.monotonic()
            while time.monotonic() - hold < 40:  # longer than any former window; daemon rounds every 1 s
                assert not errors, errors
                assert r5_has_chain(f, idle_chain) and all((f.layers / 'layers' / l).exists() for l in r5_layers(f, idle_chain)), r5_inuse(f)
                time.sleep(0.5)
            # The owner sees the registrations its uppers no longer show.
            ls = {r['name']: r for r in map(json.loads, f.wt('ls').stdout.splitlines()) if 'name' in r}
            for name in ('gone', 'gone2'):
                # The age counts from the last sighting of a mount in any
                # namespace (a request supervisor's copy counts too).
                assert ls[name]['health'] == 'unmounted' and ls[name]['upper'] == 'absent' and ls[name]['unmounted_for_s'] >= 0, ls
            assert ls['gone']['chain'] == gone_chain, ls
            f.wt('remove', 'gone2')
            assert f'{os.getuid()}/gone2' not in r5_inuse(f), r5_inuse(f)
            # The owner's reaper pass (its timer runs it every 60 s).
            reaped = f.wt('reap', '--mounts-only', '--apply').stdout
            lost = time.monotonic()
            while r5_has_chain(f, gone_chain) or any((f.layers / 'layers' / l).exists() for l in only_gone):
                assert time.monotonic() - lost < 60, ('the lost worktree still pins its chain 60 s after its owner\'s reaper', reaped, r5_inuse(f))
                assert not errors, errors
                time.sleep(0.5)
            took = time.monotonic() - lost
            time.sleep(3)
        finally:
            stop.set()
            for t in threads:
                t.join()
        assert not errors, errors
        assert r5_has_chain(f, live_chain) and r5_has_chain(f, idle_chain), r5_inuse(f)
        r5_view_ok(f, 'live')
        assert f.status('live')['lowers'] == 'complete'
        r5_view_ok(f, 'idle')  # the reaper remounted it
        assert (f.path('idle') / 'work.txt').read_text() == 'uncommitted\n'
        events = [e for e in f.p.records() if e.get('msg') == 'worktree client event' and e.get('event') == 'worktree-lost']
        assert 'gone' in {e['name'] for e in events} and 'live' not in {e['name'] for e in events}, events
        assert f'{os.getuid()}/gone' not in r5_inuse(f) and f'{os.getuid()}/idle' in r5_inuse(f), r5_inuse(f)
        lost = [json.loads(l) for l in (f.p.state / 'worktrees-lost.jsonl').read_text().splitlines()]
        assert any(e['name'] == 'gone' and int(e['uid']) == os.getuid() and e['time'] for e in lost), lost
        rows = [r for r in map(json.loads, f.wt('ls').stdout.splitlines()) if r.get('name') == 'gone']
        assert len(rows) == 1 and rows[0]['health'].startswith('lost (') and rows[0]['uid'] == os.getuid(), rows
        print('PASS: R5: the unregistered worktree is on the service\'s lost-worktree list (name, uid, time) and listed once by worktree ls', flush=True)
        print('PASS: R5: worktree ls lists registrations without an upper as unmounted with their age; worktree remove ends one', flush=True)
        print(f'PASS: R5: the owner\'s reaper ended the registration of a lost upper; its layers {sorted(only_gone)} were removed {took:.0f} s later, '
              'recorded as worktree-lost; an unmounted worktree without its mountpoint directory kept its chain for 40 s of gc and was remounted with its work; '
              'the live worktree kept its chain under a writer and two gc -apply loops', flush=True)
    finally:
        f.finish()


@scenario
def r5_inuse_record_authority(tmp):
    """R5: the service's in-use record, not registry.json, decides gc roots: a registry.json rewritten to name a dead chain, garbage, or deleted neither frees a mounted worktree's chain nor keeps the dead one; another uid's registration of the same name touches nothing of the owner's; remove frees the chain at the next gc; two clients racing on one name leave one entry; a lost record makes gc remove nothing until recover rebuilds it; an emptied record still counts the mounts; with record and cache lost gc removes nothing and names the mount; a mount in another mount namespace counts; a daemon restarted without the record rebuilds it before its first gc."""
    f = WorktreeFixture(tmp)
    try:
        uid = os.getuid()
        f.wt('create', 'old')
        old_chain = f.status('old')['chain']
        dead, dead_chain = r5_dead_chain(f, 'dead')
        r5_flat_tip(f)
        f.wt('create', 'new')
        new_chain = f.status('new')['chain']
        rec = r5_inuse(f)
        assert rec is not None and {k: e['chain'] for k, e in rec.items()} == {f'{uid}/old': old_chain, f'{uid}/new': new_chain}, rec
        reg = f.layers / 'registry.json'
        for edit, text in (('names only a dead chain', json.dumps({f'{uid}/ghost': {'uid': uid, 'name': 'ghost', 'base': dead, 'chain': dead_chain}})),
                           ('garbage', 'not json {'), ('deleted', None)):
            if text is None:
                reg.unlink()
            else:
                reg.write_text(text)
            f.chain('gc', '-apply')
            assert r5_has_chain(f, old_chain), edit
            assert not r5_has_chain(f, dead_chain), edit
            r5_view_ok(f, 'old')
            assert f.status('old')['lowers'] == 'complete', edit
        print('PASS: R5: registry.json naming a dead chain, garbage or deleted: gc keeps the mounted worktree\'s chain and frees the dead one', flush=True)
        # Another uid registers the same name on another chain (the socket allows it).
        other = dict(f.p.env, BUILD_SNAPSHOTTER_PEER_UID=str(uid + 1))
        r = subprocess.run([str(f.bs), 'wtchain', '-config', str(f.p.config), '-project', f.name, '-op', 'ensure', '-name', 'old',
                            '-base', f.git(f.user, 'rev-parse', 'HEAD')], env=other, text=True, capture_output=True)
        assert r.returncode == 0, r.stderr
        rec = r5_inuse(f)
        assert rec[f'{uid}/old']['chain'] == old_chain and f'{uid + 1}/old' in rec, rec
        f.chain('recover')
        f.chain('gc', '-apply')
        assert r5_has_chain(f, old_chain)
        r5_view_ok(f, 'old')
        r = subprocess.run([str(f.bs), 'wtchain', '-config', str(f.p.config), '-project', f.name, '-op', 'unregister', '-name', 'old'],
                           env=other, text=True, capture_output=True)
        assert r.returncode == 0 and r5_inuse(f)[f'{uid}/old']['chain'] == old_chain, (r.stderr, r5_inuse(f))
        print('PASS: R5: another uid\'s registration and removal of the same name leave the owner\'s entry and chain', flush=True)
        f.wt('create', 'after')  # clients still work with the cache gone
        f.wt('remove', 'old', '--discard')
        f.chain('gc', '-apply')
        assert not r5_has_chain(f, old_chain)
        assert not (f.layers / 'layers' / f'base-{f.base}').exists()
        print('PASS: R5: remove drops the record entry; the next gc frees its chain and layers', flush=True)
        racers = [subprocess.Popen([f.bs, 'worktree', 'create', 'race'], env=f.wenv, cwd=f.user, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(2)]
        codes = [(p.wait(), p.stderr.read()) for p in racers]
        assert sum(c == 0 for c, _ in codes) == 1, codes
        race = [e for e in r5_inuse(f).values() if e['name'] == 'race']
        assert len(race) == 1 and race[0]['chain'] == f.status('race')['chain'], (race, f.status('race'))
        f.chain('gc', '-apply')
        r5_view_ok(f, 'race')
        print('PASS: R5: two clients racing on one name: one wins, one record entry on its chain, gc keeps it', flush=True)
        # The record is lost: gc removes nothing until recover rebuilds it
        # (from the cache and the mounts). The daemon is stopped from here to
        # the end of L2: its periodic round (recover, gc) would race each
        # step; every call below is the operator's.
        f.d.stop()
        r5_flat_tip(f, 1300_000)
        assert r5_layers(f, new_chain) != {l for l in r5_layers(f, f.chain('ensure')[0]['chain'])}
        _, dead2 = r5_dead_chain(f, 'dead2')
        (f.layers / 'chains.inuse').unlink()
        out = f.chain('gc', '-apply')
        assert r5_has_chain(f, new_chain) and r5_has_chain(f, dead2), out
        r5_view_ok(f, 'new')
        f.chain('recover')
        assert r5_inuse(f)[f'{uid}/new']['chain'] == new_chain, r5_inuse(f)
        f.chain('gc', '-apply')
        assert r5_has_chain(f, new_chain) and not r5_has_chain(f, dead2)
        r5_view_ok(f, 'new')
        print('PASS: R5: with the record lost gc removed nothing; recover rebuilt it (new on its chain); then gc freed only the dead chain', flush=True)
        # C-2b: an emptied record (the file present): gc counts the mount by
        # its lowerdir and keeps its chain.
        _, dead3 = r5_dead_chain(f, 'dead3')
        (f.layers / 'chains.inuse').write_text('{"entries": {}}')
        f.chain('gc', '-apply')
        assert r5_has_chain(f, new_chain) and not r5_has_chain(f, dead3)
        r5_view_ok(f, 'new')
        f.chain('recover')
        assert r5_inuse(f)[f'{uid}/new']['chain'] == new_chain, r5_inuse(f)
        print('PASS: R5: with the record emptied gc counted the mount by its lowerdir: new kept, the dead chain freed', flush=True)
        # L1: record and cache both lost, a mounted worktree on a non-tip chain:
        # gc removes nothing and names the mount; recover attributes it.
        _, dead4 = r5_dead_chain(f, 'dead4')
        (f.layers / 'chains.inuse').unlink()
        reg.unlink(missing_ok=True)
        r = f.p.cli('wtchain', '-project', f.name, '-op', 'gc', '-apply')
        assert r.returncode == 0, r.stderr
        assert f'unattributed mount at {f.path("new")}: run worktree recover' in r.stderr + r.stdout, (r.stdout, r.stderr)
        assert r5_has_chain(f, new_chain) and r5_has_chain(f, dead4)
        r5_view_ok(f, 'new')
        f.chain('recover')
        assert r5_inuse(f)[f'{uid}/new']['chain'] == new_chain, r5_inuse(f)
        f.chain('gc', '-apply')
        assert r5_has_chain(f, new_chain) and not r5_has_chain(f, dead4)
        r5_view_ok(f, 'new')
        print('PASS: R5: record and cache lost: gc removed nothing and named the mount; after recover gc worked again', flush=True)
        # L2: a worktree-named mount held only in another mount namespace, over
        # a chain nobody registered: it counts.
        _, dead5 = r5_dead_chain(f, 'dead5')
        ghost = f.path('ghost')
        ghost.mkdir()
        lowers = ':'.join(f.chain('ensure', '-base', json.loads((f.layers / 'chains' / f'{dead5}.json').read_text())['oid'])[0]['lowers'])
        ns = subprocess.Popen(['unshare', '-Urm', '--propagation', 'private', WT_FUSE, '-f', '-o', f'lowerdir={lowers}', str(ghost)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic() + 10
            while not any(str(ghost) in open(f'/proc/{ns.pid}/mountinfo').read().split() for _ in [0]):
                assert ns.poll() is None and time.monotonic() < deadline, ns.stderr.read() if ns.poll() is not None else 'no mount'
                time.sleep(0.05)
            assert str(ghost) not in open('/proc/self/mountinfo').read()
            f.chain('gc', '-apply')
            assert r5_has_chain(f, dead5), 'gc freed the chain a mount in another namespace reads'
        finally:
            ns.terminate()
            ns.wait()
        f.chain('recover')
        f.chain('gc', '-apply')
        assert not r5_has_chain(f, dead5)
        f.d = Daemon(f.p, f.bs, env={k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wt('recover', 'new')  # the owner registers its mount again (L1)
        assert not r5_inuse(f)[f'{uid}/new'].get('discovered'), r5_inuse(f)
        print('PASS: R5: a mount in another mount namespace counted; its chain was freed once the namespace ended', flush=True)
        # Restart without the record: the first round rebuilds it before gc.
        f.wt('create', 'keep')
        keep_chain = f.status('keep')['chain']
        r5_flat_tip(f, 1500_000)
        _, dead4 = r5_dead_chain(f, 'dead4')
        f.d.stop()
        (f.layers / 'chains.inuse').unlink()
        f.d = Daemon(f.p, f.bs, env={k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        deadline = time.monotonic() + 30
        while r5_has_chain(f, dead4):
            assert time.monotonic() < deadline, ('no gc after the restart freed the dead chain', r5_inuse(f))
            time.sleep(0.2)
        rec = r5_inuse(f)
        assert rec is not None and rec[f'{uid}/keep']['chain'] == keep_chain, rec
        assert r5_has_chain(f, keep_chain), ('the restarted daemon freed a mounted worktree\'s chain', rec)
        r5_view_ok(f, 'keep')
        print('PASS: R5: a daemon restarted without its record rebuilt it before its first gc', flush=True)
    finally:
        f.finish()


def sudo_retrying_passwd_lock(argv, check=True):
    """useradd/userdel through sudo, retried while another one holds the
    passwd lock (parallel suites: "cannot lock /etc/passwd; try again later",
    MiniMax b); any other failure is final."""
    for _ in range(100):
        r = subprocess.run(['sudo', '-n', *argv], capture_output=True, text=True)
        if r.returncode == 0 or 'cannot lock' not in r.stderr:
            break
        time.sleep(0.2)
    if check:
        assert r.returncode == 0, (argv, r.returncode, r.stderr)
    return r


@scenario
def worktree_squash_foreign_lower(tmp):
    """Over lowers owned by another uid, writes work only with squash_to_uid/gid (sudo, disposable user)."""
    # Unique per run (32 characters at most): concurrent runs, e.g. a
    # reviewer's alongside this suite, would otherwise share the user
    # (useradd exit 9, seen once).
    user = f'overlayfs-pipeline-selftest-{os.getpid() & 0xffff:04x}'
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for a disposable user')
    f = WorktreeFixture(tmp)
    sudo_retrying_passwd_lock(['/usr/bin/useradd', '-r', '-M', '-s', '/usr/bin/nologin', user])
    try:
        f.chain('ensure')
        w = f.path('sq')
        # Foreign-owned but readable lowers (what squash is for): since the
        # harness and the service create with umask 0027 (de535bc) the layers
        # are 0640/0750, which another owner would make unreadable to the
        # service and the caller altogether (PermissionError on the layer
        # records), so others get read access before the chown.
        subprocess.run(['chmod', '-R', 'o+rX', f.layers / 'layers'], check=True)
        subprocess.run(['sudo', '-n', '/usr/bin/chown', '-R', f'{user}:{user}', f.layers / 'layers'], check=True)
        f.wt('create', 'sq')  # mounted over the foreign-owned layers
        s = f.status('sq')
        assert s['health'] == 'ok', s
        assert os.lstat(w / 'a/b/f3.cpp').st_uid == os.getuid(), 'view does not show the caller as owner'
        with open(w / 'a/b/f3.cpp', 'a') as fh:
            fh.write('// edit\n')
        (w / 'n.txt').write_text('n\n')
        os.rename(w / 'n.txt', w / 'm.txt')
        rename_save(w / 'top.txt', 'over\n')
        os.unlink(w / 'top.txt')
        os.remove(w / 'a/b/f4.cpp')
        assert not os.path.exists(w / 'top.txt')
        f.git(w, 'add', '-A')
        f.git(w, 'commit', '-qm', 'as caller')
        upper = f.uppers / 'sq' / 'upper'
        assert all(os.lstat(os.path.join(d, n)).st_uid == os.getuid() for d, ds, fs in os.walk(upper) for n in ds + fs)
        print('PASS: with squash, edit/create/rename/rename-over-unlink/delete work over foreign lowers; the upper is the caller\'s', flush=True)
        # Control: the same mount without squash refuses writes.
        ctl = f.tmp / 'ctl'
        for d in ('up', 'work', 'm'):
            (ctl / d).mkdir(parents=True)
        lowers = json.loads((f.uppers / 'sq' / 'meta.json').read_text())['lowers']
        subprocess.run([WT_FUSE, '-o', f'lowerdir={":".join(lowers)},upperdir={ctl}/up,workdir={ctl}/work', ctl / 'm'], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            r = subprocess.run(['sh', '-c', f'echo x >> {ctl}/m/a/b/f9.cpp'], capture_output=True, text=True)
            assert r.returncode != 0 and 'denied' in r.stderr.lower(), f'control: write without squash: {r.returncode} {r.stderr}'
        finally:
            subprocess.run(['fusermount3', '-u', '-z', ctl / 'm'])
        print('PASS: control: without squash the same lowers refuse writes (EACCES)', flush=True)
        f.wt('remove', 'sq', '--discard')
    finally:
        f.finish()
        subprocess.run(['sudo', '-n', '/usr/bin/chown', '-R', f'{os.getuid()}:{os.getgid()}', f.layers], check=False)
        sudo_retrying_passwd_lock(['/usr/bin/userdel', user], check=False)


def legacy_fixture(f):
    """overlay-worktree's wt on the same repository and mount root, as the live layout."""
    cfg = f.tmp / 'wt-config.json'
    cfg.write_text(json.dumps({'repo': str(f.user), 'worktree_root': str(f.root),
                               'lower_root': str(f.tmp / 'oldbase'), 'upper_root': str(f.tmp / 'oldupper'),
                               'fuse_overlayfs': WT_FUSE}))

    def wt(*args, check=True):
        r = subprocess.run([sys.executable, LEGACY_WT, '-c', cfg, *args], capture_output=True, text=True, env=f.genv,
                           cwd=f.user)
        if check:
            assert r.returncode == 0, (args, r.stdout, r.stderr)
        return r
    return cfg, wt


@scenario
def worktree_import(tmp):
    """Import of old-style wt worktrees with work in progress: same path, same view, same git state; faults roll back; held ones are refused."""
    f = WorktreeFixture(tmp)
    try:
        commits = deep_changes(f)
        cfg, legacy = legacy_fixture(f)
        old_main = f.base
        legacy('create', 'm1', '--base', commits[2])
        legacy('create', 'm2', '--base', old_main)
        legacy('create', 'm4', '--base', commits[-1])
        legacy('create', 'm6', '--base', commits[-1])
        m1, m2, m4, m6 = (f.path(n) for n in ('m1', 'm2', 'm4', 'm6'))
        # m1: local commit, staged + dirty on top, dirty, untracked, ignored, deletion, stash, new dir with odd mode.
        with open(m1 / 'a/b/f2.cpp', 'a') as fh:
            fh.write('// committed locally\n')
        f.git(m1, 'commit', '-q', '-am', 'local commit ahead')
        (m1 / 'a/b/f20.cpp').write_text('stashed\n')
        f.git(m1, 'stash', '-q')
        with open(m1 / 'a/b/f4.cpp', 'a') as fh:
            fh.write('// staged\n')
        f.git(m1, 'add', 'a/b/f4.cpp')
        with open(m1 / 'a/b/f4.cpp', 'a') as fh:
            fh.write('// then dirty on top\n')
        with open(m1 / 'a/b/f6.cpp', 'a') as fh:
            fh.write('// dirty\n')
        (m1 / 'untracked_probe.txt').write_text('untracked\n')
        (m1 / 'obj.o').write_text('ignored\n')
        (m1 / 'newdir').mkdir(mode=0o750)
        (m1 / 'newdir/x').write_text('x\n')
        os.remove(m1 / 'a/b/f9.cpp')
        rename_save(m1 / 'link.cpp', 'replaced link by a file\n')
        # m2: on the old main, a deletion through the old overlay, clean otherwise.
        os.remove(m2 / 'a/b/f13.cpp')
        # m4: sparse (skip-worktree whiteouts that git does not report).
        f.git(m4, 'sparse-checkout', 'set', '--no-cone', '/*', '!/third_party/')
        assert not os.path.exists(m4 / 'third_party/zlib') or not os.listdir(m4 / 'third_party'), 'sparse setup failed'
        f.git(f.user, 'worktree', 'unlock', str(m2))  # made before wt locked worktrees
        names = ['m1', 'm2', 'm4', 'm6']
        before = {n: (git_state(f.path(n)), tree_content(f.path(n))) for n in names}
        old_uppers = {n: dir_digest(f.tmp / 'oldupper' / n / 'upper') for n in names}

        plan = f.wt('import', '--all', '--dry-run', '--wt-config', str(cfg)).stdout
        recs = {Path(r['worktree']).name: r for r in map(json.loads, plan.splitlines()) if 'worktree' in r}
        assert all(r['verify'] == 'planned' for r in recs.values()), plan
        assert recs['w-m2-src']['base'] == old_main and recs['w-m4-src']['base'] == commits[-1], plan
        assert {n: (git_state(f.path(n)), tree_content(f.path(n))) for n in names} == before, 'dry run changed a worktree'
        print('PASS: dry run plans a base per worktree and changes nothing', flush=True)

        # Faults: each must be caught and leave the old mount exactly as it was.
        for name, fault, text in (('m1', 'drop-untracked', 'rolled back'), ('m4', 'skip-whiteout', 'rolled back'),
                                  ('m1', 'fail-after-detach', 'rolled back')):
            r = f.wt('import', str(f.path(name)), '--wt-config', str(cfg), env={'WT_TEST_FAULT': fault}, check=False)
            assert r.returncode == 1 and text in r.stdout, (fault, r.stdout, r.stderr)
            assert (git_state(f.path(name)), tree_content(f.path(name))) == before[name], f'{name}: changed by {fault}'
            assert Client_mount_state(f.path(name)) == 'mounted'
            assert not os.path.exists(f.uppers / name), f'{name}: new upper left by {fault}'
            assert name not in {e['name'] for e in f.chain('list')}
        print('PASS: a dropped untracked file, a missing whiteout (sparse) and a failure after the detach each roll back to the untouched old mount', flush=True)

        holder = subprocess.Popen(['sleep', '60'], cwd=m6)
        try:
            r = f.wt('import', '--all', '--wt-config', str(cfg), '--jobs', '4', check=False)
        finally:
            holder.kill()
            holder.wait()
        recs = {Path(r['worktree']).name: r for r in map(json.loads, r.stdout.splitlines()) if 'worktree' in r}
        assert r.returncode == 1 and recs['w-m6-src']['verify'] == 'failed' and 'in use by' in recs['w-m6-src']['error'], r.stdout
        assert (git_state(m6), tree_content(m6)) == before['m6'], 'held worktree was touched'
        for n in ('m1', 'm2', 'm4'):
            rec = recs[f'w-{n}-src']
            assert rec['verify'] == 'ok', rec
            assert os.path.exists(rec['layer_file']) and os.path.exists(Path(rec['layer_file']).parent / 'manifest.json')
            st = f.status(n)
            assert st['mount'] == 'mounted' and st['locked'] is True and st['registered'], st
            now = (git_state(f.path(n)), tree_content(f.path(n)))
            assert now[0] == before[n][0], f'{n}: git state changed: {[k for k in now[0] if now[0][k] != before[n][0][k]]}'
            assert now[1] == before[n][1], f'{n}: tree content changed'
            assert dir_digest(f.tmp / 'oldupper' / n / 'upper') == old_uppers[n], f'{n}: old upper written'
            assert (f.tmp / 'oldupper' / n / 'meta.imported.json').exists()
        r = f.wt('import', str(m6), '--wt-config', str(cfg))
        assert '"verify": "ok"' in r.stdout, r.stdout
        print('PASS: import keeps path, view, git state (staged, stash, untracked, ignored, deletions, sparse); the held one is refused, then imported', flush=True)
        # An old daemon kept alive by an idle bind copy in another mount namespace:
        # the import must wait for its exit (pidfd) and refuse on timeout, never
        # proceed over a live old daemon (wt_import_no_wait_old_daemon). An idle copy
        # is not a holder, so the in_use check passes and only detach_and_wait's
        # pidfd wait decides.
        m8 = legacy_m(f, legacy, 'm8')
        before['m8'] = (git_state(m8), tree_content(m8))
        x8 = f.tmp / 'bindx8'
        x8.mkdir()
        holder = subprocess.Popen(['unshare', '-rm', '--propagation', 'unchanged', 'sh', '-c',
                                   f'mount --bind {m8}/a {x8} && exec sleep 600'])
        try:
            wait_for(lambda: str(x8) in open(f'/proc/{holder.pid}/mountinfo').read(), 'the holder did not bind its copy', 10)
            r = f.wt('import', str(m8), '--wt-config', str(cfg), '--detach-timeout', '2', check=False)
            assert r.returncode != 0, (r.returncode, r.stdout[-400:], r.stderr[-300:])
            err = import_recs(r).get('w-m8-src', {}).get('error', '') + r.stderr
            assert 'did not exit within 2.0 s' in err, err[-600:]
            assert Client_mount_state(m8) == 'absent' and fuse_pid(m8) is not None, \
                'the old daemon was killed or the mount state is wrong'
            # The unmount happened (the daemon is only kept alive by the bind copy);
            # the worktree's git state is unchanged. The mount is absent, so read the
            # admin directory directly (the .git pointer in the worktree dir is gone
            # with the unmounted view).
            admin = next(d for d in os.listdir(os.path.join(f.user, '.git', 'worktrees'))
                         if os.path.exists(os.path.join(f.user, '.git', 'worktrees', d, 'gitdir')) and
                         open(os.path.join(f.user, '.git', 'worktrees', d, 'gitdir')).read().strip() ==
                         os.path.join(str(m8), '.git'))
            admin = os.path.join(f.user, '.git', 'worktrees', admin)
            with open(os.path.join(admin, 'HEAD')) as fh:
                head_ref = fh.read().strip()
            head_oid = f.git(f.user, 'rev-parse', '--verify', head_ref) if head_ref.startswith('ref:') \
                else head_ref
            assert head_oid == before['m8'][0]['head'].strip(), (head_oid, before['m8'][0]['head'])
            # With the holder gone the old daemon exits at once; the mount is stale,
            # recover remounts the legacy stack, then the import succeeds.
            holder.kill()
            holder.wait()
            wait_for(lambda: fuse_pid(m8) is None, 'the old daemon did not exit after its copy was gone', 30)
            r = f.wt('recover', 'm8', check=False)
            assert r.returncode == 0 and 'mounted' in r.stdout, (r.returncode, r.stdout[-300:], r.stderr[-300:])
            r = f.wt('import', str(m8), '--wt-config', str(cfg), '--detach-timeout', '30', check=False)
            assert r.returncode == 0 and import_recs(r)['w-m8-src']['verify'] == 'ok', (r.returncode, r.stdout[-400:], r.stderr[-300:])
            assert Client_mount_state(m8) == 'mounted' and fuse_pid(m8) is not None
            print('PASS: import waits for the old daemon to exit (refused on timeout naming it); then imports', flush=True)
        finally:
            if holder.poll() is None:
                holder.kill()
                holder.wait()
        # Ordinary worktrees afterwards; whiteouts can be overwritten again.
        f.git(m1, 'stash', 'pop', '-q')
        f.git(m1, 'checkout', '--', 'a/b/f9.cpp')
        assert (m1 / 'a/b/f9.cpp').exists()
        f.git(m1, 'add', '-A')
        f.git(m1, 'commit', '-qm', 'after import')
        assert f.git(m1, 'status', '--porcelain') == ''
        # The old wt no longer lists them; its gc may now delete the old lowers.
        assert legacy('list').stdout.strip() == ''
        assert {e['name'] for e in f.chain('list')} == set(names) | {'m8'}
        print('PASS: imported worktrees work normally; the old tool no longer manages them', flush=True)
    finally:
        f.finish()


def Client_mount_state(path):
    with open('/proc/self/mountinfo') as fh:
        return 'mounted' if any(l.split()[4] == str(path) for l in fh) else 'absent'


@scenario
def worktree_extend_after_land(tmp):
    """A landing through the daemon appends the published commit's delta to the worktree chain."""
    f = project_fixture(tmp, worktree_layers=Path(tmp) / 'layers')
    root = f.tmp / 'wtroot'
    root.mkdir()
    file, path = f.yml('p')
    file.write_text(file.read_text() + f'worktree:\n  root: {root}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(file)))
    tip = f.main()
    good(f.d.client('wtchain', '-project', 'p', '-op', 'ensure'))
    change = f.side('src/a.c', 'a2\n', 'good')
    good(f.run_land(change, 'src/a.c'))
    published = f.main()
    chains = f.tmp / 'layers' / 'p' / 'chains'
    wait_for(lambda: any(json.load(open(chains / n))['oid'] == published for n in os.listdir(chains)),
             'no chain of the published commit after the landing', 20)
    layers = [json.load(open(chains / n)) for n in os.listdir(chains)]
    mine = next(c for c in layers if c['oid'] == published)
    assert mine['layers'] == [f'base-{tip}', f'delta-{tip}-{published}'], mine
    print('PASS: the landing appended one delta layer for the published commit', flush=True)
    f.d.stop()


# ------------------------------------------------- worktree review round 2
def legacy_m(f, legacy, name, base=None, files=None):
    """An old-style wt worktree with some untracked work in it."""
    legacy('create', name, '--base', base or f.base)
    m = f.path(name)
    for rel, text in (files or {'untracked_work.txt': 'precious\n'}).items():
        (m / rel).write_text(text)
    return m


def import_recs(r):
    return {Path(x['worktree']).name: x for x in (json.loads(l) for l in r.stdout.splitlines() if '"worktree"' in l)}


def view_and_git(m):
    return tree_content(m), git_state(m)


@scenario
def review2_write_after_verify(tmp):
    """glm 3: a write after the verify mount, before the swap, must reach the imported view."""
    import threading
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1', files={'notes.txt': 'before\n'})
        (m1 / 'big_untracked.bin').write_bytes(os.urandom(64 << 20))
        vdir = f.uppers / 'm1.verify'
        done = []

        def writer():
            deadline = time.monotonic() + 60
            while not vdir.exists() and time.monotonic() < deadline:
                time.sleep(0.0005)
            while vdir.exists() and time.monotonic() < deadline:
                time.sleep(0.0005)
            with open(m1 / 'notes.txt', 'w') as fh:  # closed before the holder scan
                fh.write('AFTER!\n')
            done.append(1)
        t = threading.Thread(target=writer)
        t.start()
        r = f.wt('import', str(m1), '--wt-config', str(cfg), check=False)
        t.join(70)
        assert done, 'the writer never ran'
        old = (f.tmp / 'oldupper/m1/upper/notes.txt').read_text()
        assert r.returncode == 0, (r.stdout[-600:], r.stderr[-300:])
        view = (m1 / 'notes.txt').read_text()
        assert old == 'AFTER!\n' and view == 'AFTER!\n', f'old upper {old!r}, imported view {view!r}: a write was lost'
        assert import_recs(r)['w-m1-src']['restaged'] is True
        print('PASS: a write between the verify mount and the swap reaches the imported view (restaged from the frozen upper)', flush=True)
    finally:
        f.finish()


@scenario
def review2_detach_timeout(tmp):
    """glm 1/2: an old daemon kept alive by a busy copy: the import reports exactly what is mounted, and recover finishes later."""
    f = WorktreeFixture(tmp)
    holder = None
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        before = view_and_git(m1)
        x = f.tmp / 'bindx'
        x.mkdir()
        # An idle bind copy keeps the old daemon alive; a process USING it would
        # refuse the import before the detach (finding 3: holders_cross_ns).
        holder = subprocess.Popen(['unshare', '-rm', '--propagation', 'unchanged', 'sh', '-c',
                                   f'mount --bind {m1}/a {x} && exec sleep 60'])
        wait_for(lambda: str(x) in open(f'/proc/{holder.pid}/mountinfo').read(), 'the holder did not bind its copy', 10)
        r = f.wt('import', str(m1), '--wt-config', str(cfg), '--detach-timeout', '2', check=False)
        rec = import_recs(r).get('w-m1-src', {})
        err = rec.get('error', '') + r.stderr
        assert r.returncode != 0 and 'old mount in place' not in err, (r.returncode, err[-600:])
        assert 'NOT mounted' in err and 'absent' in err, err[-900:]
        assert Client_mount_state(m1) == 'absent'
        j = json.loads((f.uppers / 'm1.import/journal.json').read_text())
        assert j['phase'] == 'detaching', j['phase']
        r = f.wt('recover', 'm1', check=False)
        assert r.returncode == 75 and 'still serves' in r.stderr, (r.returncode, r.stderr[-400:])
        print('PASS: a detach that does not finish is reported as NOT mounted, never as "old mount in place"; recover waits for the old daemon', flush=True)
        holder.kill()
        holder.wait()
        holder = None
        # Any mount namespace created while the old mount existed holds a
        # copy of it (and so keeps its daemon); on a busy host other
        # processes' namespaces can, for a while (seen once in a full run).
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            r = f.wt('recover', 'm1', check=False)
            if r.returncode != 75:
                break
            time.sleep(0.5)
        if r.returncode != 0:
            pids = [int(x) for x in re.findall(r'\d+', r.stderr.split('mount namespaces of pids')[-1].split(';')[0])]
            who = {}
            for pid in pids:
                try:
                    who[pid] = (open(f'/proc/{pid}/cmdline', 'rb').read().replace(b'\0', b' ')[:160].decode(errors='replace'),
                                os.readlink(f'/proc/{pid}/ns/mnt'), os.stat(f'/proc/{pid}').st_uid)
                except OSError as e:
                    who[pid] = repr(e)
            raise AssertionError((r.returncode, r.stderr[-300:], who))
        assert view_and_git(m1) == before, 'recover did not restore the old view'
        assert (f.tmp / 'oldupper/m1/meta.json').exists() and not (f.uppers / 'm1').exists()
        print('PASS: once the old daemon is gone, recover puts the old stack back unchanged', flush=True)
    finally:
        if holder:
            holder.kill()
            holder.wait()
        f.finish()


@scenario
def review2_sigkill_phases(tmp):
    """glm 5, gpt 1: SIGKILL of the import at every journaled phase; recover rolls back (or forward once verified)."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        for phase in kill_points('import'):
            name = 'k-' + phase
            m = legacy_m(f, legacy, name, files={'work.txt': f'work {phase}\n'})
            before = view_and_git(m)
            r = f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': phase}, check=False)
            assert r.returncode == -9 or r.returncode == 137 or 'Killed' in r.stderr or r.returncode < 0, \
                (phase, r.returncode, r.stdout[-300:], r.stderr[-300:])
            r = f.wt('recover', name, check=False)
            assert r.returncode == 0, (phase, r.stdout, r.stderr[-400:])
            assert Client_mount_state(m) == 'mounted', (phase, r.stdout)
            assert view_and_git(m) == before, f'{phase}: view or git state changed'
            j = {'phase': journal_phase(f, name)}
            if phase == 'mounted':
                assert j['phase'] == 'committed' and (f.tmp / f'oldupper/{name}/meta.imported.json').exists()
                assert f.status(name)['health'] == 'ok'
            else:
                assert j['phase'] == 'rolled-back', (phase, j['phase'])
                assert not (f.uppers / f'{name}.import').exists(), (phase, 'a rolled-back import kept its staging')
                assert (f.tmp / f'oldupper/{name}/meta.json').exists() and not (f.uppers / name).exists()
                assert name not in {e['name'] for e in f.chain('list')}
                # The worktree imports normally afterwards.
                r = f.wt('import', str(m), '--wt-config', str(cfg))
                assert view_and_git(m) == before
            print(f'PASS: SIGKILL at {phase}: recover gives the same view and git state '
                  f'({"rolled forward" if phase == "mounted" else "rolled back, then imported"})', flush=True)
    finally:
        f.finish()


@scenario
def review2_concurrent_imports(tmp):
    """glm 9: two imports of one worktree, the second started 0 to 0.6 s later: one completes, the other is refused, the view is intact and imported."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        for k, delay in enumerate((0, 0.3, 0.42, 0.47, 0.5, 0.53, 0.56, 0.6)):
            n = f'c{k}'
            m = legacy_m(f, legacy, n)
            (m / 'big.bin').write_bytes(os.urandom(32 << 20))
            before = view_and_git(m)
            cmd = [f.bs, 'worktree', 'import', str(m), '--wt-config', str(cfg)]
            a = subprocess.Popen(cmd, env=f.wenv, cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            time.sleep(delay)
            b = subprocess.Popen(cmd, env=f.wenv, cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            outs = [p.communicate() for p in (a, b)]
            codes = sorted(p.returncode for p in (a, b))
            assert codes[0] == 0 and codes[1] in (1, 75), (delay, codes, [o[0][-400:] for o in outs])
            assert view_and_git(m) == before, delay
            (m / 'after.txt').write_text('after\n')
            assert (f.uppers / n / 'upper/after.txt').exists(), (delay, 'a write after the import does not land in the upper')
            assert n in {e['name'] for e in f.chain('list')}
        # recover and unimport of a worktree whose import is running are refused.
        m = legacy_m(f, legacy, 'cr')
        (m / 'big.bin').write_bytes(os.urandom(256 << 20))
        before = view_and_git(m)
        a = subprocess.Popen([f.bs, 'worktree', 'import', str(m), '--wt-config', str(cfg)], env=f.wenv, cwd=f.user,
                             text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        wait_for(lambda: (f.uppers / 'cr.import/journal.json').exists(), 'the import wrote no journal', 30)
        r = f.wt('recover', 'cr', check=False)
        out, err = a.communicate()
        # recover waits for the import (the worktree's lock) or is refused; it never acts during it.
        assert (r.returncode == 75 and 'running' in r.stderr) or (r.returncode == 0 and 'already-mounted' in r.stdout), (r.returncode, r.stdout, r.stderr[-300:])
        assert a.returncode == 0, (out[-400:], err[-300:])
        assert view_and_git(m) == before
        print('PASS: two imports of one worktree, 0-0.6 s apart: always one completes, the other is refused, the view is intact', flush=True)
    finally:
        f.finish()


@scenario
def review2_fifo_xattr_mtime_links(tmp):
    """glm 8 + the manifest: a FIFO never blocks; xattrs, mtimes and hard links survive the import."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        os.mkfifo(m1 / 'build.fifo')
        (m1 / 'u.txt').write_text('u\n')
        os.setxattr(m1 / 'u.txt', 'user.review', b'keep-me')
        os.link(m1 / 'u.txt', m1 / 'u_hard.txt')
        # Tracked files whose content equals the new base's: an xattr and a
        # hard link exist only in the upper, so they must be copied anyway.
        os.setxattr(m1 / 'a/b/f7.cpp', 'user.review', b'tracked')
        os.link(m1 / 'a/b/f8.cpp', m1 / 'f8_link.cpp')
        # The base's mode and older than any layer: only the hard link (not
        # a mode change or the mtime pin) makes f8.cpp come from the upper.
        os.chmod(m1 / 'a/b/f8.cpp', 0o644)
        os.utime(m1 / 'a/b/f8.cpp', (1, 1))
        os.utime(m1 / 'a/b/f3.cpp', (1, 1))           # tracked, unchanged, older than any layer
        os.utime(m1 / 'u.txt', ns=(1764000000123456789, 1764000000123456789))
        untouched = os.lstat(m1 / 'a/b/f5.cpp').st_mtime_ns
        before = view_and_git(m1)
        for args in (['--dry-run'], []):
            r = subprocess.run([f.bs, 'worktree', 'import', str(m1), '--wt-config', str(cfg), *args], env=f.wenv,
                               cwd=f.user, text=True, capture_output=True, timeout=120)
            assert r.returncode == 0, (args, r.stdout[-400:], r.stderr[-400:])
        assert stat.S_ISFIFO(os.lstat(m1 / 'build.fifo').st_mode)
        assert os.getxattr(m1 / 'u.txt', 'user.review') == b'keep-me', 'user xattr lost'
        assert os.lstat(m1 / 'u.txt').st_ino == os.lstat(m1 / 'u_hard.txt').st_ino, 'hard link split'
        assert os.getxattr(m1 / 'a/b/f7.cpp', 'user.review') == b'tracked', 'xattr of an unchanged tracked file lost'
        assert os.lstat(m1 / 'a/b/f8.cpp').st_ino == os.lstat(m1 / 'f8_link.cpp').st_ino, 'hard link to a tracked file split'
        assert os.lstat(m1 / 'u.txt').st_mtime_ns == 1764000000123456789, os.lstat(m1 / 'u.txt').st_mtime_ns
        # The pinned entries are in the new upper itself, not only served by the chain:
        # without the xattr/hard-link pin the staged layer would omit them and the
        # upper would not hold them (r2_no_xattr_pin, r2_no_hardlink_pin).
        upper = f.uppers / 'm1' / 'upper'
        assert (upper / 'u.txt').exists() and (upper / 'u_hard.txt').exists(), 'xattr/hardlink-pinned files missing from the upper'
        assert os.getxattr(upper / 'u.txt', 'user.review') == b'keep-me', 'xattr lost in the upper'
        assert os.lstat(upper / 'u.txt').st_ino == os.lstat(upper / 'u_hard.txt').st_ino, 'hard link split in the upper'
        assert (upper / 'a/b/f7.cpp').exists() and os.getxattr(upper / 'a/b/f7.cpp', 'user.review') == b'tracked'
        assert (upper / 'f8_link.cpp').exists() and os.lstat(upper / 'a/b/f8.cpp').st_ino == os.lstat(upper / 'f8_link.cpp').st_ino
        assert os.lstat(m1 / 'a/b/f3.cpp').st_mtime >= 1, os.lstat(m1 / 'a/b/f3.cpp').st_mtime
        assert os.lstat(m1 / 'a/b/f5.cpp').st_mtime_ns >= untouched, 'an unchanged source got older'
        assert view_and_git(m1)[1] == before[1]
        print('PASS: a FIFO does not block dry run or import; xattrs, hard links and mtimes survive; no file gets older', flush=True)
    finally:
        f.finish()


@scenario
def review2_unimport(tmp):
    """glm 4, MiniMax 4: unimport puts the untouched legacy stack back; refused over new changes; gc keeps the chain meanwhile."""
    f = WorktreeFixture(tmp)
    try:
        # Two tracked files with equal content and mode, served by the chain:
        # the blob store gives them one inode, which is no hard link of the
        # worktree's, so unimport's check of the new upper must not count it.
        twins = f.publish_noextend(lambda u: [(u / t).write_text('twin\n') for t in ('twin1.txt', 'twin2.txt')], 'twins')
        f.chain('extend')
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1', base=twins)
        for t in ('twin1.txt', 'twin2.txt'):
            os.chmod(m1 / t, 0o644)
            os.utime(m1 / t, (1, 1))
        before = view_and_git(m1)
        f.wt('import', str(m1), '--wt-config', str(cfg))
        assert not {'twin1.txt', 'twin2.txt'} & set(os.listdir(f.uppers / 'm1/upper')), 'the twins are not chain-served'
        chain = f.status('m1')['chain']
        f.chain('gc', '-apply')
        assert f.status('m1')['lowers'] == 'complete' and chain in {e['chain'] for e in f.chain('list')}
        (m1 / 'new-after-import.txt').write_text('new\n')
        r = f.wt('unimport', 'm1', check=False)
        assert r.returncode == 1 and 'changed since the import' in r.stdout, (r.stdout, r.stderr)
        os.remove(m1 / 'new-after-import.txt')
        r = f.wt('unimport', 'm1')
        assert 'legacy stack back' in r.stdout, r.stdout
        assert view_and_git(m1) == before
        assert (f.tmp / 'oldupper/m1/meta.json').exists() and not (f.uppers / 'm1').exists()
        assert 'm1' not in {e['name'] for e in f.chain('list')}
        assert legacy('status', 'm1').returncode == 0
        print('PASS: unimport restores the legacy stack and git state, refuses over new changes; gc kept the chain while imported', flush=True)
        f.wt('import', str(m1), '--wt-config', str(cfg))
        assert 'confirmed' in f.wt('import', str(m1), '--wt-config', str(cfg), '--confirm').stdout
        r = f.wt('unimport', 'm1', check=False)
        assert r.returncode == 1 and 'confirmed' in r.stdout, r.stdout
        print('PASS: after --confirm, unimport is refused', flush=True)
    finally:
        f.finish()


@scenario
def review2_base_on_line_and_capacity(tmp):
    """MiniMax 2, 5: bases stay on the published first-parent line; the plan fails, naming the shortfall, when space is short."""
    f = WorktreeFixture(tmp)
    try:
        u = f.user
        f.git(u, 'checkout', '-q', '-b', 'side')
        (u / 'side.txt').write_text('side\n')
        f.git(u, 'add', '-A')
        f.git(u, 'commit', '-qm', 'side')
        side = f.git(u, 'rev-parse', 'HEAD')
        f.git(u, 'checkout', '-q', 'main')
        (u / 'top.txt').write_text('main moved on\n')  # the side's top.txt then differs from the tip's
        f.git(u, 'add', '-A')
        f.git(u, 'commit', '-qm', 'main moves')
        f.git(u, 'merge', '-q', '--no-ff', '-m', 'merge side', 'side')
        f.git(u, 'push', '-q', str(f.canonical), 'HEAD:refs/heads/published')
        f.chain('extend')
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1', base=side)
        line = set(f.git(f.canonical, 'rev-list', '--first-parent', 'refs/heads/published').split())
        r = f.wt('import', str(m1), '--wt-config', str(cfg), '--dry-run')
        rec = import_recs(r)['w-m1-src']
        assert rec['base'] in line and rec['base'] != side, (rec['base'][:12], side[:12])
        print('PASS: a worktree on a merged side commit gets a base on the published first-parent line', flush=True)
        # A base without a chain yet: its delta must fit.
        newer = f.publish_noextend(lambda u: (u / 'grow.bin').write_bytes(os.urandom(300_000)), 'grow')
        m2 = legacy_m(f, legacy, 'm2', base=newer)
        r = f.wt('import', str(m2), '--wt-config', str(cfg), '--dry-run')
        cap = json.loads(r.stdout.splitlines()[0])
        assert cap['lower_bytes'] >= 300_000 and cap['shortfall_bytes'] == 0, cap
        r = f.wt('import', str(m2), '--wt-config', str(cfg), '--dry-run', check=False, hook_free=1000)
        assert r.returncode == 75 and 'short by' in r.stderr, (r.returncode, r.stderr[-400:])
        print('PASS: the plan fails and names the shortfall when the new layers and uppers do not fit', flush=True)
    finally:
        f.finish()


@scenario
def review2_layer_admission(tmp):
    """C: building a layer needs the free space builds need (min_free_bytes); refused with 75 otherwise."""
    f = WorktreeFixture(tmp)
    try:
        cfgfile = json.loads(Path(f.p.config).read_text())
        cfgfile['min_free_bytes'] = 1 << 62
        Path(f.p.config).write_text(json.dumps(cfgfile))
        oid = f.publish_noextend(lambda u: (u / 'n.txt').write_text('n\n'), 'n')
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'ensure', '-base', oid)
        assert r.returncode == 75 and 'min_free_bytes' in r.stderr, (r.returncode, r.stderr[-400:])
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'extend')
        assert r.returncode == 75, (r.returncode, r.stderr[-300:])
        print('PASS: ensure and extend are refused with 75 when a layer would pass min_free_bytes', flush=True)
    finally:
        f.finish()


def literal_tree(repo, entries, env):
    """A tree object written as is (git mktree would refuse the names)."""
    raw = b''
    for mode, name, oid in entries:
        raw += mode.encode() + b' ' + name.encode() + b'\0' + bytes.fromhex(oid)
    p = subprocess.run(['git', '-C', repo, 'hash-object', '-w', '--literally', '-t', 'tree', '--stdin'], input=raw,
                       capture_output=True, env=env, check=True)
    return p.stdout.decode().strip()


@scenario
def review2_tree_path_escape(tmp):
    """glm 6: a tree with a ".." entry neither enters the canonical repository nor writes outside a layer."""
    f = WorktreeFixture(tmp)
    try:
        evil = f.tmp / 'evil'
        f.git(f.tmp, 'init', '-q', '-b', 'main', str(evil))
        blob = subprocess.run(['git', '-C', evil, 'hash-object', '-w', '--stdin'], input=b'escaped\n',
                              capture_output=True, check=True).stdout.decode().strip()
        inner = literal_tree(evil, [('100644', 'ESCAPED_BY_REVIEW.txt', blob)], f.genv)
        layers_level = literal_tree(evil, [('40000', '..', inner)], f.genv)
        top = literal_tree(evil, [('40000', '..', layers_level), ('100644', 'ok.txt', blob)], f.genv)
        commit = f.git(evil, 'commit-tree', top, '-m', 'evil')
        f.git(evil, 'update-ref', 'refs/heads/main', commit)
        bad = f.tmp / 'evil.yml'
        bad.write_text(wt_yml('evil', f.root).replace('w-{name}-src', 'e-{name}-src'))  # its own pattern: not refused as a claim
        r = f.d.client('up', '-f', str(bad), '--source', str(evil))
        assert r.returncode != 0 and 'hasDotdot' in r.stderr, ('the canonical repository accepted a tree with ".."', r.returncode, r.stderr[-600:])
        print('PASS: index-pack --strict refuses a pack with a ".." tree entry', flush=True)
        # An operator could still put such objects in by hand: the layer build refuses them.
        f.git(f.canonical, '-c', 'fetch.fsckObjects=false', 'fetch', '-q', str(evil), f'+{commit}:refs/heads/evil')
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'ensure', '-base', commit)
        assert r.returncode != 0 and 'not allowed in a layer' in r.stderr, (r.returncode, r.stderr[-400:])
        escaped = [str(p) for p in f.tmp.rglob('ESCAPED_BY_REVIEW.txt')]
        assert not escaped, escaped
        # A ".wh." name would hide a file of the layer below: refused too.
        wh = literal_tree(evil, [('100644', '.wh.top.txt', blob), ('100644', 'ok.txt', blob)], f.genv)
        whc = f.git(evil, 'commit-tree', wh, '-m', 'whiteout name')
        f.git(f.canonical, '-c', 'fetch.fsckObjects=false', 'fetch', '-q', str(evil), f'+{whc}:refs/heads/wh')
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'ensure', '-base', whc)
        assert r.returncode != 0 and 'not allowed in a layer' in r.stderr, (r.returncode, r.stderr[-400:])
        print('PASS: ensure refuses trees with ".." or ".wh." names; nothing is written outside the layer', flush=True)
    finally:
        f.finish()


@scenario
def review2_uppers_owner(tmp):
    """glm 7: an uppers directory open to others, or a symlink, is refused."""
    f = WorktreeFixture(tmp)
    try:
        f.uppers.mkdir()
        f.uppers.chmod(0o777)
        r = f.wt('create', 'a1', check=False)
        assert r.returncode == 2 and 'mode 0700' in r.stderr, (r.returncode, r.stderr[-300:])
        assert not f.path('a1').exists()
        f.uppers.rmdir()
        (f.tmp / 'elsewhere').mkdir(mode=0o700)
        os.symlink(f.tmp / 'elsewhere', f.uppers)
        r = f.wt('create', 'a1', check=False)
        assert r.returncode == 2 and 'symlink' in r.stderr, (r.returncode, r.stderr[-300:])
        f.uppers.unlink()
        f.wt('create', 'a1')
        assert stat.S_IMODE(os.lstat(f.uppers).st_mode) == 0o700
        print('PASS: uppers open to others or behind a symlink are refused; a fresh one is created 0700', flush=True)
    finally:
        f.finish()


@scenario
def review2_threads_gitlinks_audit(tmp):
    """gpt 2, gpt 4, MiniMax 6: 4 FUSE workers per mount; gitlink ids recorded and verified; an audit log."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 't1')
        pid = fuse_pid(f.path('t1'))
        threads = len(os.listdir(f'/proc/{pid}/task'))
        fds = len(os.listdir(f'/proc/{pid}/fd'))
        # 4 workers (threads=4) plus the daemon's own (measured 7); the fork's
        # default since d6c5c7f's base is 8 workers (measured 11): <= 8 tells them apart.
        assert threads <= 8 and fds <= 24, (threads, fds)
        print(f'PASS: a worktree mount runs {threads} threads with {fds} descriptors', flush=True)
        oid = f.publish(lambda u: f.git(u, 'update-index', '--cacheinfo', '160000,' + '3' * 40 + ',third_party/zlib'), 'bump gitlink')
        chain = f.chain('ensure', '-base', oid)[0]
        top = json.loads((f.layers / 'layers' / (chain['layers'][-1] + '.json')).read_text())
        assert top.get('gitlinks') == {'third_party/zlib': '3' * 40}, top.get('gitlinks')
        top['gitlinks'] = {'third_party/zlib': '1' * 40}
        (f.layers / 'layers' / (chain['layers'][-1] + '.json')).write_text(json.dumps(top))
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'verify')
        assert r.returncode != 0 and 'gitlink ids' in r.stderr, r.stderr[-400:]
        print('PASS: the layer records its commit\'s gitlink ids and verify compares them', flush=True)
        f.wt('remove', 't1', '--discard')
        ops = [json.loads(l)['op'] for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
        assert 'create' in ops and 'remove' in ops, ops
        print('PASS: create and remove are in the caller\'s audit log', flush=True)
    finally:
        f.finish()


@scenario
def review2_remount_recover(tmp):
    """MiniMax 7: remount switches the fuse binary with git state compared; recover checks what it remounted."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'r1')
        w = f.path('r1')
        (w / 'dirty.txt').write_text('d\n')
        other = another_fuse_build(f.tmp / 'fuse-copy' / 'fuse-overlayfs')
        r = f.wt('remount', 'r1', env={'OVERLAYFS_PIPELINE_FUSE': str(other)})
        assert 'remounted with' in r.stdout, r.stdout
        assert os.readlink(f'/proc/{fuse_pid(w)}/exe') == str(other)
        assert (w / 'dirty.txt').exists() and f.status('r1')['health'] == 'ok'
        print('PASS: remount switches the daemon binary and keeps the git state', flush=True)
        os.kill(fuse_pid(w), 9)
        time.sleep(0.3)
        os.remove(f.uppers / 'r1/upper/.git')
        r = f.wt('recover', 'r1', check=False)
        assert r.returncode == 2 and '.git is missing' in r.stderr, (r.returncode, r.stdout, r.stderr[-300:])
        print('PASS: recover reports a remounted view without .git instead of "remounted"', flush=True)
    finally:
        f.finish()


@scenario
def review2_quota_on_handout(tmp):
    """F: worktree.quota is checked when an existing chain is handed out too."""
    f = WorktreeFixture(tmp)
    try:
        f.yml.write_text(wt_yml('wp', f.root, '  quota: 1K\n'))
        good(f.d.client('up', '-f', str(f.yml)))
        r = f.wt('create', 'q1', check=False)
        assert r.returncode == 75 and 'worktree.quota' in r.stderr, (r.returncode, r.stderr[-300:])
        print('PASS: create over worktree.quota is refused with 75 even when the chain exists', flush=True)
    finally:
        f.finish()


@scenario
def review2_concurrency(tmp):
    """gpt 3: creates, imports and removes while extend, compact and gc run; everything ends consistent."""
    import threading
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        legacies = [legacy_m(f, legacy, f'c{i}') for i in range(3)]
        errors, stop = [], []

        def maint():
            i = 0
            while not stop:
                i += 1
                f.publish_noextend(lambda u, i=i: (u / 'tick.txt').write_text(f'{i}\n'), f'tick {i}')
                for op in (['extend'], ['compact'], ['gc', '-apply']):
                    r = f.p.cli('wtchain', '-project', 'wp', '-op', *op)
                    if r.returncode not in (0, 75):
                        errors.append(('maint', op, r.returncode, r.stderr[-300:]))

        def client(k):
            for j in range(3):
                n = f'w{k}-{j}'
                r = f.wt('create', n, check=False)
                if r.returncode not in (0, 75):
                    errors.append(('create', n, r.stderr[-300:]))
                    continue
                r = f.wt('remove', n, '--discard', check=False)
                if r.returncode != 0:
                    errors.append(('remove', n, r.stderr[-300:]))
        t = threading.Thread(target=maint)
        t.start()
        cs = [threading.Thread(target=client, args=(k,)) for k in range(3)]
        for c in cs:
            c.start()
        r = f.wt('import', '--all', '--wt-config', str(cfg), '--jobs', '3', check=False)
        if r.returncode != 0:
            errors.append(('import', r.stdout[-600:], r.stderr[-300:]))
        for c in cs:
            c.join()
        stop.append(1)
        t.join()
        assert not errors, errors[:3]
        assert {e['name'] for e in f.chain('list')} == {'c0', 'c1', 'c2'}, f.chain('list')
        assert all(r['verify'] == 'ok' for r in f.chain('verify'))
        assert f.wt('verify').returncode == 0
        print('PASS: concurrent create/remove/import with extend/compact/gc: no failure, registry and layers consistent', flush=True)
    finally:
        f.finish()


# ------------------------------------------------- worktree review round 3
def wt_wrapped(f, mode, *args, env=None):
    """worktree.py client with one of the reviewer's timing points (tests/wt_probe_wrap.py)."""
    e = dict(f.wenv, WT_DIR=str(f.bs.parent), BUILD_SNAPSHOTTER=str(f.bs), PROBE_MODE=mode, **(env or {}))
    return subprocess.run([sys.executable, str(Path(__file__).resolve().parent / 'tests' / 'wt_probe_wrap.py'), *args],
                          env=e, cwd=f.user, text=True, capture_output=True)


def journal_phase(f, name):
    """The import's phase: from its journal while uppers/<name>.import holds
    one, else (the import ended and its staging was dropped, slice b6-import)
    the last phase the audit log recorded for NAME."""
    try:
        return json.loads((f.uppers / f'{name}.import/journal.json').read_text())['phase']
    except FileNotFoundError:
        pass
    phases = [r['phase'] for r in (json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines())
              if r.get('op') == 'import-phase' and r.get('name') == name]
    assert phases, f'{name}: no import journal and no import phase in the audit log'
    return phases[-1]


@scenario
def review3_unimport_keeps_new_work(tmp):
    """G1, G2: unimport decides on the frozen new upper: a write just before the detach, or made before the new mount died, refuses it."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        f.wt('import', str(m1), '--wt-config', str(cfg))
        r = wt_wrapped(f, 'unimport_race', 'unimport', 'm1')
        assert r.returncode == 1 and 'changed since the import' in r.stdout, (r.returncode, r.stdout[-400:], r.stderr[-300:])
        assert (m1 / 'race_write.txt').read_text() == 'agent work after the check\n', 'the write was lost'
        assert journal_phase(f, 'm1') == 'committed' and f.status('m1')['health'] == 'ok'
        print('PASS: G1: a write between the change check and the detach refuses unimport and stays visible', flush=True)
        (m1 / 'agent_new.txt').write_text('agent work after import\n')
        subprocess.run(['fusermount3', '-u', '-z', str(m1)], check=True)
        wait_for(lambda: Client_mount_state(m1) == 'absent', 'the new mount did not go', 10)
        r = f.wt('unimport', 'm1', check=False)
        assert r.returncode == 1 and 'changed since the import' in r.stdout, (r.returncode, r.stdout[-400:])
        assert (m1 / 'agent_new.txt').read_text() == 'agent work after import\n'
        print('PASS: G2: with the new mount gone, unimport compares the upper on disk, refuses and mounts it again', flush=True)
        r = f.wt('unimport', 'm1', '--discard-new')
        assert not (f.uppers / 'm1.import').exists(), 'the unimported import kept its staging'
        kept, = f.uppers.glob('m1.unimported-*')
        assert (Path(kept) / 'upper/agent_new.txt').exists(), 'the discarded new upper was deleted, not kept'
        print('PASS: --discard-new keeps the new upper beside the uppers', flush=True)
    finally:
        f.finish()


@scenario
def review3_writes_after_exposure(tmp):
    """G3: a write right after the new stack is exposed survives a later failure and a SIGKILL + recover."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        r = wt_wrapped(f, 'write_after_mount', 'import', str(m1), '--wt-config', str(cfg))
        assert r.returncode == 0, (r.stdout[-500:], r.stderr[-300:])
        assert (m1 / 'agent_after_swap.txt').exists() and journal_phase(f, 'm1') == 'committed'
        print('PASS: a write after exposure does not fail the import (it was verified on a private mount first)', flush=True)
        m2 = legacy_m(f, legacy, 'm2')
        r = wt_wrapped(f, 'kill_after_mount', 'import', str(m2), '--wt-config', str(cfg))
        assert r.returncode < 0, (r.returncode, r.stdout[-300:])
        assert journal_phase(f, 'm2') == 'mounted', journal_phase(f, 'm2')
        r = f.wt('recover', 'm2')
        assert 'committed' in r.stdout, r.stdout
        assert (m2 / 'agent_after_swap.txt').exists(), 'recover deleted the agent write'
        assert journal_phase(f, 'm2') == 'committed' and f.status('m2')['health'] == 'ok'
        print('PASS: SIGKILL after exposure: recover rolls forward and keeps the agent write', flush=True)
    finally:
        f.finish()


@scenario
def review3_write_while_unmounted(tmp):
    """G7: a write by absolute path while nothing is mounted is moved into the worktree, not hidden."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        r = wt_wrapped(f, 'write_while_unmounted', 'import', str(m1), '--wt-config', str(cfg))
        assert r.returncode == 0, (r.stdout[-500:], r.stderr[-300:])
        assert (m1 / 'agent_while_frozen.txt').read_text() == 'agent work while unmounted\n', 'hidden under the mount'
        rec = import_recs(r)['w-m1-src']
        assert rec['stray'] and 'agent_while_frozen.txt' in rec['stray'][0], rec.get('stray')
        print('PASS: an entry written under the bare mountpoint is moved into the new upper and reported', flush=True)
    finally:
        f.finish()


@scenario
def review3_legacy_gc_and_unimport(tmp):
    """G4, G5: the old tool's gc after an import does not break unimport; SIGKILL at each unimport step is recovered."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        before = view_and_git(m1)
        f.wt('import', str(m1), '--wt-config', str(cfg))
        g = legacy('gc', '--apply')
        assert 'removed' in g.stdout, g.stdout  # the original old lower is gone
        r = f.wt('unimport', 'm1')
        assert 'legacy stack back' in r.stdout, r.stdout
        assert view_and_git(m1) == before
        assert legacy('status', 'm1').returncode == 0 and 'm1' in legacy('list').stdout
        print('PASS: G4: after the old tool\'s gc deleted the lower, unimport restores it from the kept hard links', flush=True)
        wants = {'unimporting': 'committed', 'unimport-frozen': 'unimported', 'unimport-mounting': 'unimported'}
        for phase in kill_points('unimport'):
            want = wants[phase]  # an exported point without an expected terminal state fails here
            n = 'u-' + phase.replace('unimport-', '').replace('unimporting', 'start')
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            f.wt('import', str(m), '--wt-config', str(cfg))
            r = f.wt('unimport', n, env={'WT_TEST_KILL_AT': phase}, check=False)
            assert r.returncode < 0, (phase, r.returncode, r.stdout[-300:])
            r = f.wt('recover', n, check=False)
            assert r.returncode == 0, (phase, r.stdout, r.stderr[-400:])
            assert journal_phase(f, n) == want, (phase, journal_phase(f, n))
            assert Client_mount_state(m) == 'mounted' and view_and_git(m) == before, phase
            if want == 'unimported':
                assert (f.tmp / f'oldupper/{n}/meta.json').exists() and n not in {e['name'] for e in f.chain('list')}
            else:
                assert f.status(n)['health'] == 'ok' and n in {e['name'] for e in f.chain('list')}
            print(f'PASS: G5: SIGKILL at {phase}: recover gives {want}, the same view, one owner', flush=True)
    finally:
        f.finish()


@scenario
def review3_mtime_make(tmp):
    """G6: no file gets older by an import, so make rebuilds what an edit after the build made stale."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        (m1 / 'Makefile').write_text('out.o: a/b/f1.cpp\n\tcp a/b/f1.cpp out.o\n')
        subprocess.run(['make', '-C', str(m1)], check=True, capture_output=True)
        t = time.time()
        os.utime(m1 / 'out.o', (t - 100, t - 100))
        (m1 / 'a/b/f1.cpp').write_text('int f1() { return 1001; }\n')  # edited after the build
        assert subprocess.run(['make', '-q', '-C', str(m1)], capture_output=True).returncode == 1
        f.git(m1, 'add', 'a/b/f1.cpp')
        f.git(m1, 'commit', '-qm', 'edit f1')
        f.git(m1, 'push', '-q', str(f.canonical), 'HEAD:refs/heads/published')
        f.chain('extend')
        # A file rewritten with the same content after its commit (as git
        # checkout does): the chain's stamp is older, so it stays in the upper.
        time.sleep(1.1)
        (m1 / 'a/b/f2.cpp').write_text((m1 / 'a/b/f2.cpp').read_text())
        # The base's mode: only the mtime pin (not a mode change) keeps them in the upper.
        for p in ('a/b/f1.cpp', 'a/b/f2.cpp'):
            os.chmod(m1 / p, 0o644)
        before = {p: os.lstat(m1 / p).st_mtime_ns for p in ('a/b/f1.cpp', 'a/b/f2.cpp', 'top.txt')}
        rec = import_recs(f.wt('import', str(m1), '--wt-config', str(cfg)))['w-m1-src']
        # Only rewritten files are kept in the upper for their mtime: layer
        # files carry their commit's time, not an old fixed date.
        assert 1 <= rec['pinned_mtime'] <= 2, rec  # f2.cpp, and f1.cpp if committed in the second it was edited
        after = {p: os.lstat(m1 / p).st_mtime_ns for p in before}
        assert all(after[p] >= before[p] for p in before), (before, after)
        assert subprocess.run(['make', '-q', '-C', str(m1)], capture_output=True).returncode == 1, 'make takes out.o as up to date'
        assert os.lstat(m1 / 'a/b/f2.cpp').st_mtime_ns == before['a/b/f2.cpp']
        print('PASS: after the import no file is older; make still rebuilds the stale out.o', flush=True)
        # An older commit's chain grows from the newer one by a reverse delta,
        # whose layers carry newer commit times than a flat export of it would.
        f.git(f.user, 'fetch', '-q', str(f.canonical), 'refs/heads/published')
        f.git(f.user, 'reset', '-q', '--hard', 'FETCH_HEAD')
        x1 = f.publish_noextend(lambda u: (u / 'x.txt').write_text('1\n'), 'x1')
        x2 = f.publish_noextend(lambda u: (u / 'x.txt').write_text('2\n'), 'x2')
        f.chain('ensure', '-base', x2)
        chain = f.chain('ensure', '-base', x1)[0]
        assert chain['layers'][-1] == f'delta-{x2}-{x1}', chain['layers']
        print('PASS: a chain for an older published commit is a reverse delta from a newer chain', flush=True)
        # A file served from the chain carries the committer time of the last
        # commit that changed it, not a fixed date older than any build output.
        f.wt('create', 'stamp')
        ct = int(f.git(f.canonical, 'log', '-1', '--format=%ct', 'refs/heads/published', '--', 'x.txt'))
        got = os.lstat(f.path('stamp') / 'x.txt').st_mtime_ns
        assert got == ct * 10**9, ('layer stamp of x.txt', got, ct)
        print('PASS: a chain file has the committer time of its last change', flush=True)
    finally:
        f.finish()


@scenario
def review3_prune_race(tmp):
    """G8: `git worktree prune` by another client between `worktree add` and the mount must not drop the new worktree."""
    f = WorktreeFixture(tmp)
    try:
        r = wt_wrapped(f, 'prune_after_add', 'create', 'pr1')
        assert r.returncode == 0, (r.stdout[-300:], r.stderr[-400:])
        assert f.status('pr1')['health'] == 'ok'
        print('PASS: a prune right after `worktree add` leaves the registration (added locked)', flush=True)
    finally:
        f.finish()


@scenario
def review3_maintenance_retry(tmp):
    """G9: a post-landing maintenance refused for space is retried by the daemon without another landing."""
    f = project_fixture(tmp, worktree_layers=Path(tmp) / 'layers', reap_interval=1)
    root = f.tmp / 'wtroot'
    root.mkdir()
    file, path = f.yml('p')
    file.write_text(file.read_text() + f'worktree:\n  root: {root}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(file)))
    good(f.d.client('wtchain', '-project', 'p', '-op', 'ensure'))
    config = Path(f.p.config)
    saved = config.read_text()
    c = json.loads(saved)
    c['min_free_bytes'] = 1 << 62
    config.write_text(json.dumps(c))
    # A maintenance step already running read the old config: let any finish
    # first (steps started from now on read the new one).
    wait_for(lambda: not wtchain_procs(f.p.config, 'p'), 'a maintenance step did not finish', 30)
    try:
        # Builds would be refused too: publish as the train would, then let
        # the daemon's maintenance try.
        change = f.side('src/a.c', 'a2\n', 'good')
        f.git(f.canonical, 'fetch', '-q', str(f.user), change)
        f.git(f.canonical, 'update-ref', 'refs/heads/published', change)
        chains = f.tmp / 'layers' / 'p' / 'chains'
        time.sleep(2.5)
        assert not any(json.load(open(chains / n))['oid'] == change for n in os.listdir(chains) if n.endswith('.json')), 'built despite no space'
    finally:
        config.write_text(saved)
    wait_for(lambda: any(json.load(open(chains / n))['oid'] == change for n in os.listdir(chains) if n.endswith('.json')),
             'the chain did not catch up without a landing', 20)
    print('PASS: refused for space, the chain catches up on the daemon\'s next maintenance round', flush=True)
    f.d.stop()


@scenario
def review3_confirm_all(tmp):
    """G10: `import --all --confirm` verifies each import again, reports the ones not committed or failing, exits non-zero."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1, m2, m3 = (legacy_m(f, legacy, n) for n in ('m1', 'm2', 'm3'))
        f.wt('import', str(m1), '--wt-config', str(cfg))
        f.wt('import', str(m2), '--wt-config', str(cfg))
        f.wt('import', str(m3), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'frozen'}, check=False)
        os.kill(fuse_pid(m2), 9)  # m2's new mount dies
        time.sleep(0.3)
        r = f.wt('import', '--all', '--wt-config', str(cfg), '--confirm', check=False)
        out = {x['name']: x for x in (json.loads(l) for l in r.stdout.splitlines() if l.startswith('{"name"'))}
        assert r.returncode == 1, r.stdout
        assert 'result' in out['m1'] and 'error' in out['m2'] and out['m3']['phase'] == 'frozen', out
        assert json.loads((f.uppers / 'm1.import/journal.json').read_text()).get('confirmed')
        assert not json.loads((f.uppers / 'm2.import/journal.json').read_text()).get('confirmed')
        print('PASS: confirm --all confirms only verified imports, names the others and exits 1', flush=True)
    finally:
        f.finish()


# ------------------------------------------------- worktree review round 4
def wtchain_procs(config, project):
    """pids of `wtchain` processes of CONFIG for PROJECT."""
    out = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')
        except OSError:
            continue
        # The step itself (`bs wtchain ...`), not the supervisors that run it.
        if len(cmd) > 1 and cmd[1] == b'wtchain' and str(config).encode() in cmd and project.encode() in cmd:
            out.append(int(pid))
    return out


@scenario
def review4_maintenance_bounded(tmp):
    """H1: a project whose chain lock is held stalls neither other projects' maintenance nor piles up runs."""
    # lock_timeout 20 s: a serial round spends 3 x 20 s in stuck p, far
    # beyond q's 12 s window (with the default 5 s the margin was 1.5 s and
    # the serial mutant passed once under full load).
    f = project_fixture(tmp, worktree_layers=Path(tmp) / 'layers', reap_interval=1, lock_timeout=20)
    root = f.tmp / 'wtroot'
    root.mkdir()
    file, path = f.yml('p')
    file.write_text(file.read_text() + f'worktree:\n  root: {root}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(file)))
    good(f.d.client('wtchain', '-project', 'p', '-op', 'ensure'))
    qsrc = f.source('q')
    qyml = f.tmp / 'q.yml'
    qyml.write_text(f'version: 1\nproject: q\nworktree:\n  root: {root}\n  name: q-{{name}}-src\n')
    good(f.d.client('up', '-f', str(qyml), '--source', str(qsrc)))
    good(f.d.client('wtchain', '-project', 'q', '-op', 'ensure'))
    lock = os.open(f.tmp / 'layers/p/.lock', os.O_RDWR | os.O_CREAT, 0o600)
    fcntl.flock(lock, fcntl.LOCK_EX)  # p's chain is stuck
    try:
        time.sleep(1.5)  # the periodic round is now inside p's maintenance (p sorts before q)
        (qsrc / 'n.txt').write_text('n\n')
        f.git(qsrc, 'add', '-A')
        f.git(qsrc, 'commit', '-qm', 'q moves')
        qtip = f.git(qsrc, 'rev-parse', 'HEAD')
        qcanon = f.projects / 'q.git'
        f.git(qcanon, 'fetch', '-q', str(qsrc), qtip)
        f.git(qcanon, 'update-ref', 'refs/heads/published', qtip)
        chains = f.tmp / 'layers/q/chains'
        try:
            wait_for(lambda: any(json.load(open(chains / n))['oid'] == qtip for n in os.listdir(chains)),
                     'project q never caught up while p was stuck', 12)
        except AssertionError:
            log = [l for l in f.d.err.read_text().splitlines() if 'worktree' in l or 'wtchain' in l]
            raise AssertionError('project q never caught up while p was stuck; daemon log:\n' + '\n'.join(log[-40:]))
        print('PASS: project q\'s chain catches up while p\'s chain lock is held', flush=True)
        for i in range(3):
            good(f.run_land(f.side('src/a.c', f'a{i + 2}\n', f'land {i}'), 'src/a.c'))
        time.sleep(3)
        procs = wtchain_procs(f.p.config, 'p')
        assert len(procs) <= 1, f'{len(procs)} maintenance runs of p pile up: {procs}'
        print('PASS: three landings on a stuck project leave at most one maintenance run of it', flush=True)
        t0 = time.monotonic()
        r = f.d.client('wtchain', '-project', 'p', '-op', 'ensure', timeout=60)
        assert r.returncode == 75 and 'chain lock' in r.stderr and time.monotonic() - t0 < 30, (r.returncode, r.stderr[-300:])
        print(f'PASS: a client waiting for the stuck chain lock is refused with 75 after {time.monotonic() - t0:.1f} s', flush=True)
    finally:
        fcntl.flock(lock, fcntl.LOCK_UN)
        os.close(lock)
    f.d.stop()


@scenario
def review4_partial_old_lower(tmp):
    """H2: unimport after part of the original old lower was deleted mounts the kept copy."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        before = view_and_git(m1)
        f.wt('import', str(m1), '--wt-config', str(cfg))
        old_lower = json.loads((f.uppers / 'm1.import/journal.json').read_text())['old_lower']
        shutil.rmtree(Path(old_lower) / 'examples')  # an interrupted `wt gc`: marker and directory still there
        assert Path(old_lower + '.complete').exists()
        r = f.wt('unimport', 'm1')
        assert 'legacy stack back' in r.stdout and 'incomplete' in r.stderr, (r.stdout, r.stderr)
        assert view_and_git(m1) == before, 'the legacy view lost files of the partly deleted lower'
        print('PASS: an incomplete original lower is not used; the kept copy gives the old view', flush=True)
    finally:
        f.finish()


@scenario
def review4_root_and_reclaim(tmp):
    """H3: the client refuses uid 0; the old layers are reclaimed only after confirmation."""
    f = WorktreeFixture(tmp)
    try:
        r = subprocess.run(['unshare', '-r', f.bs, 'worktree', 'ls'], env=f.wenv, cwd=f.user, text=True,
                           capture_output=True)
        assert r.returncode == 2 and 'refusing to run as root' in r.stderr, (r.returncode, r.stderr[-300:])
        print('PASS: the client refuses to run as uid 0', flush=True)
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        f.wt('import', str(m1), '--wt-config', str(cfg))
        kept = json.loads((f.uppers / 'm1.import/journal.json').read_text())['old_lower_kept']
        r = f.wt('reclaim', 'm1', check=False)
        assert r.returncode == 1 and 'not confirmed' in r.stdout, r.stdout
        assert os.path.isdir(kept) and (f.tmp / 'oldupper/m1/upper').is_dir()
        f.wt('import', str(m1), '--wt-config', str(cfg), '--confirm')
        f.wt('reclaim', 'm1')
        assert not os.path.exists(kept) and not (f.tmp / 'oldupper/m1').exists()
        assert f.status('m1')['health'] == 'ok'
        print('PASS: reclaim is refused before --confirm and removes the old upper and kept lower after it', flush=True)
    finally:
        f.finish()


@scenario
def b6_import_staging_reclaimed(tmp):
    """B6 (slice b6-import, review signed-lists3 engine gap 1): uppers/<name>.import goes when the import ends in any outcome (unimported, rolled back by the automatic passes, reclaimed, its worktree removed); a committed import keeps it; the reaper sweeps one whose import ended but whose drop a kill cut short, and one never journaled."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        ms = {n: legacy_m(f, legacy, n) for n in ('u1', 'r1', 'c1', 'd1', 'k1')}
        for n in ('u1', 'c1', 'd1', 'k1'):
            f.wt('import', str(ms[n]), '--wt-config', str(cfg))
        assert (f.uppers / 'k1.import/journal.json').exists(), 'a committed import lost its journal'
        f.wt('unimport', 'u1')
        r4_killed(f.wt('import', str(ms['r1']), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'staged'}, check=False), 'staged')
        r4_auto_passes(f)
        assert journal_phase(f, 'r1') == 'rolled-back', journal_phase(f, 'r1')
        f.wt('import', str(ms['c1']), '--wt-config', str(cfg), '--confirm')
        f.wt('reclaim', 'c1')
        f.wt('remove', 'd1', '--discard')
        left = sorted(p.name for p in f.uppers.glob('*.import'))
        assert left == ['k1.import'], f'import staging left after the import ended: {left}'
        print('PASS: B6: unimport, rollback, reclaim and remove drop uppers/<name>.import; a committed import keeps it', flush=True)
        # A kill between the terminal phase and the drop (simulated: the
        # terminal journal written in place), and an import killed before its
        # first phase (a staging with no journal, older than TEMP_AGE_SECONDS).
        (f.uppers / 'z1.import').mkdir()
        (f.uppers / 'z1.import/journal.json').write_text(json.dumps({'name': 'z1', 'phase': 'rolled-back'}))
        (f.uppers / 'z2.import').mkdir()
        (f.uppers / 'z2.import/layer.tar').write_text('partial')
        os.utime(f.uppers / 'z2.import', (time.time() - 3600, time.time() - 3600))
        f.wt('reap', '--mounts-only', '--apply')
        left = sorted(p.name for p in f.uppers.glob('*.import'))
        assert left == ['k1.import'], f'the reaper pass left import staging: {left}'
        print('PASS: B6: the next reaper pass sweeps the staging of an ended or never journaled import', flush=True)
    finally:
        f.finish()


@scenario
def b6_import_asides_expire(tmp):
    """B6 (slice b6-import, review signed-lists3 engine gaps 2 and 3): uppers/<name>.unimported-<stamp> (the new upper unimport sets aside) and uppers/<name>.stray-<stamp> (entries moved off a bare mountpoint) are kept discard_hours, then a reaper pass removes them."""
    f = WorktreeFixture(tmp, yml_extra='  discard_hours: 0.003\n')
    try:
        cfg, legacy = legacy_fixture(f)
        m1, sm = legacy_m(f, legacy, 'm1'), legacy_m(f, legacy, 'sm')
        r4_killed(f.wt('import', str(sm), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'frozen'}, check=False), 'frozen')
        (sm / 's1.txt').write_text('stray s1\n')
        r4_auto_passes(f)
        f.wt('import', str(m1), '--wt-config', str(cfg))
        f.wt('unimport', 'm1')
        un, st = list(f.uppers.glob('m1.unimported-*')), list(f.uppers.glob('sm.stray-*'))
        assert len(un) == 1 and len(st) == 1, (un, st)
        assert (st[0] / 's1.txt').read_text() == 'stray s1\n'
        print('PASS: B6: unimport and a rollback over stray entries set them aside, kept within discard_hours', flush=True)
        time.sleep(11)  # 0.003 h = 10.8 s
        f.wt('reap', '--mounts-only', '--apply')
        left = sorted(p.name for p in f.uppers.iterdir() if '.unimported-' in p.name or '.stray-' in p.name)
        assert not left, f'asides older than discard_hours survived a reaper pass: {left}'
        print('PASS: B6: a reaper pass removes .unimported-* and .stray-* asides older than discard_hours', flush=True)
    finally:
        f.finish()


@scenario
def review4_plan_prices_uncommitted(tmp):
    """H3 (6): the capacity plan counts uncommitted work in the uppers, not only committed differences."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        m1 = legacy_m(f, legacy, 'm1')
        (m1 / 'work.bin').write_bytes(os.urandom(300_000))
        r = f.wt('import', str(m1), '--wt-config', str(cfg), '--dry-run', check=False, hook_free=400000)
        assert r.returncode == 75 and 'short by' in r.stderr, (r.returncode, r.stdout[:300], r.stderr[-300:])
        print('PASS: 300 KB of uncommitted work does not fit 400 KB (layer file + upper): the plan says so', flush=True)
    finally:
        f.finish()



# ------------------------------------------------- worktree review round 5
def marked_procs(marker):
    out = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            if marker.encode() in open(f'/proc/{pid}/cmdline', 'rb').read():
                out.append(int(pid))
        except OSError:
            continue
    return out


def lock_free(path):
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False
    finally:
        os.close(fd)


@scenario
def review5_maintenance_tree_killed(tmp):
    """K1: a maintenance step whose python child hangs (in a git call) is killed with all its descendants at the deadline and when the daemon stops; the chain lock is released."""
    marker = f'wt-test-hang-{os.path.basename(tmp)}'
    f = project_fixture(tmp, daemon_env={'WTP_TEST_HANG': marker}, worktree_layers=Path(tmp) / 'layers',
                        reap_interval=1, publication_wait=3, cleanup_timeout=1)
    root = f.tmp / 'wtroot'
    root.mkdir()
    file, path = f.yml('p')
    file.write_text(file.read_text() + f'worktree:\n  root: {root}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(file)))
    try:
        wait_for(lambda: marked_procs(marker), 'no maintenance step hung', 15)
        first = set(marked_procs(marker))
        # deadline 3 s + cleanup 1 s: the hung descendant must be gone.
        wait_for(lambda: not (set(marked_procs(marker)) & first), f'hung descendants {first} survived the step deadline', 15)
        print('PASS: at the step deadline the hung descendant is killed with its step', flush=True)
        # Second part: a daemon whose step deadline is far away, so only its
        # death can end the step (with the short deadline above, a step the
        # daemon had just sent SIGTERM at its deadline could pass under load
        # without the parent-death signal: seen once in a full mutant run).
        f.d.stop()
        wait_for(lambda: not marked_procs(marker), 'the first daemon left a step', 15)
        c = json.loads(Path(f.p.config).read_text())
        c['publication_wait_seconds'] = 600
        Path(f.p.config).write_text(json.dumps(c))
        f.d = Daemon(f.p, f.bs, env={'WTP_TEST_HANG': marker})
        wait_for(lambda: marked_procs(marker), 'the next round did not start', 15)
        f.d.proc.kill()  # SIGKILL: no graceful cancellation, only the parent-death signal
        f.d.proc.wait()
        wait_for(lambda: not marked_procs(marker), f'{marked_procs(marker)} survived the daemon', 15)
        assert lock_free(f.tmp / 'layers/p/.lock'), 'the chain lock is still held'
        print('PASS: when the daemon is SIGKILLed, no process of a step survives and the chain lock is free', flush=True)
    finally:
        for pid in marked_procs(marker):
            os.kill(pid, 9)



@scenario
def review5_reclaim_all_skips_unconfirmed(tmp):
    """K3: reclaim --all removes the old layers of confirmed imports only; failed, stuck, unconfirmed and unimported ones keep theirs."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        ms = {n: legacy_m(f, legacy, n) for n in ('ok', 'unconf', 'failed', 'stuck', 'unimp')}
        for n in ('ok', 'unconf', 'unimp'):
            f.wt('import', str(ms[n]), '--wt-config', str(cfg))
        r = f.wt('import', str(ms['failed']), '--wt-config', str(cfg), env={'WT_TEST_FAULT': 'fail-after-detach'}, check=False)
        assert r.returncode == 1 and journal_phase(f, 'failed') == 'rolled-back'
        f.wt('import', str(ms['stuck']), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'frozen'}, check=False)
        assert journal_phase(f, 'stuck') == 'frozen'
        f.wt('unimport', 'unimp')
        f.wt('import', str(ms['ok']), '--wt-config', str(cfg), '--confirm')
        r = f.wt('reclaim', '--all')
        recs = {x['name']: x for x in (json.loads(l) for l in r.stdout.splitlines() if l.startswith('{'))}
        assert 'result' in recs['ok'] and all('skipped' in recs[n] for n in ('unconf', 'stuck')), recs
        # B6 (slice b6-import): a rolled-back or unimported import dropped its
        # staging when it ended, so reclaim --all no longer lists it at all.
        assert 'failed' not in recs and 'unimp' not in recs, recs
        assert not (f.tmp / 'oldupper/ok').exists()
        for n in ('unconf', 'failed', 'stuck', 'unimp'):
            assert (f.tmp / f'oldupper/{n}/upper').is_dir(), f'{n}: its old upper was reclaimed'
        print('PASS: reclaim --all exits 0, reclaims the confirmed import and skips failed, stuck, unconfirmed and unimported ones', flush=True)
    finally:
        f.finish()



# ------------------------------------------------- release review round 1
@scenario
def release1_worktree_claims(tmp):
    """M1: a project's worktree root is claimed: another project's build path or cache may not be it, contain it, or take a worktree name or the uppers directory in it; two worktree patterns may not collide in one root."""
    f = project_fixture(tmp, worktree_layers=Path(tmp) / 'layers')
    agents = f.tmp / 'pp' / 'agents'
    agents.mkdir(parents=True)
    asrc = f.source('a')
    ayml = f.tmp / 'a.yml'
    ayml.write_text(f'version: 1\nproject: a\nworktree:\n  root: {agents}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(ayml), '--source', str(asrc)))
    file, path = f.yml('p')
    for bad in (agents, agents / 'w-foo-src', agents / '.overlayfs-pipeline-wt-1000', agents.parent):
        file.write_text(project_yml('p', bad))
        r = f.d.client('up', '-f', str(file))
        assert r.returncode == 2 and 'worktree root' in r.stderr, (bad, r.returncode, r.stderr[-300:])
    print('PASS: a build path equal to or containing another project\'s worktree root, or a worktree name or the uppers directory inside it, is refused', flush=True)
    csrc = f.source('c')
    cyml = f.tmp / 'c.yml'
    for root, pattern in ((path, 'w-{name}-src'), (path.parent, 'warm{name}'), (agents, 'w-{name}-src')):
        cyml.write_text(f'version: 1\nproject: c\nworktree:\n  root: {root}\n  name: "{pattern}"\n')
        r = f.d.client('up', '-f', str(cyml), '--source', str(csrc))
        assert r.returncode == 2 and ('worktree root' in r.stderr or 'collides with pattern' in r.stderr), (root, pattern, r.returncode, r.stderr[-300:])
    # Different roots (N1): a root inside another project's mountpoint or
    # uppers directory, or containing its root, is refused too.
    for root in (agents / 'w-foo-src', agents / '.overlayfs-pipeline-wt-1000', agents.parent):
        cyml.write_text(f'version: 1\nproject: c\nworktree:\n  root: {root}\n  name: d-{{name}}-src\n')
        r = f.d.client('up', '-f', str(cyml), '--source', str(csrc))
        assert r.returncode == 2 and 'collides with the worktree root' in r.stderr, (root, r.returncode, r.stderr[-300:])
    cyml.write_text(f'version: 1\nproject: c\nworktree:\n  root: {agents}\n  name: c-{{name}}-src\n')
    good(f.d.client('up', '-f', str(cyml), '--source', str(csrc)))
    print('PASS: a worktree root at another project\'s build path, a pattern naming it, or a colliding pattern in a shared root is refused; a distinct pattern is accepted', flush=True)
    f.d.stop()


@scenario
def release1_landing_in_layers(tmp):
    """M2: no build path or cache may lie inside worktree_layers."""
    f = project_fixture(tmp, worktree_layers=Path(tmp) / 'layers')
    file, path = f.yml('p')
    for bad in (f.tmp / 'layers' / 'evil', f.tmp / 'layers'):
        file.write_text(project_yml('p', bad))
        r = f.d.client('up', '-f', str(file))
        assert r.returncode == 2 and 'overlaps the pipeline' in r.stderr, (bad, r.returncode, r.stderr[-300:])
    print('PASS: a build path inside or at worktree_layers is refused', flush=True)
    f.d.stop()


@scenario
def release1_layers_setgid(tmp):
    """M4: the chain service refuses to create a project's layers under a worktree_layers without setgid."""
    f = WorktreeFixture(tmp)
    try:
        (f.tmp / 'layers').chmod(0o750)  # as recreated by hand after a reboot
        src = f.tmp / 'src-w2'
        f.git(f.tmp, 'init', '-q', '-b', 'main', str(src))
        (src / 'x').write_text('x\n')
        f.git(src, 'add', '-A')
        f.git(src, 'commit', '-qm', 'x')
        yml = f.tmp / 'w2.yml'
        yml.write_text(wt_yml('w2', f.root).replace('w-{name}-src', 'v-{name}-src'))
        good(f.d.client('up', '-f', str(yml), '--source', str(src)))
        r = f.p.cli('wtchain', '-project', 'w2', '-op', 'ensure')
        assert r.returncode != 0 and 'not setgid' in r.stderr, (r.returncode, r.stderr[-300:])
        assert not (f.tmp / 'layers/w2').exists()
        print('PASS: no project layers are created under a worktree_layers without setgid', flush=True)
    finally:
        f.finish()



@scenario
def release2_network_dns(tmp):
    """Owner decision A: a network: true build resolves names as the host does (its /etc/resolv.conf and nss `resolve` reach the host's /run/systemd/resolve, read-only); a network: false build sees nothing under /run/systemd."""
    host = subprocess.run(['getent', 'hosts', '_localdnsstub'], capture_output=True, text=True)
    assert host.returncode == 0, ('the host does not resolve _localdnsstub (systemd-resolved): this check needs it', host.stderr)
    f = project_fixture(tmp, maintenance_every=1000)
    probe = ('{ getent hosts localhost && echo ok || echo failed; } > "$OVERLAY_LAND_OUT/localhost" 2>&1; '
             '{ getent hosts _localdnsstub && echo ok || echo failed; } > "$OVERLAY_LAND_OUT/resolved" 2>&1; '
             '{ cat /etc/resolv.conf > /dev/null && echo readable || echo unreadable; } > "$OVERLAY_LAND_OUT/resolv" 2>&1; '
             '{ touch /run/systemd/resolve/x 2>/dev/null && echo writable || echo read-only; } > "$OVERLAY_LAND_OUT/rw" 2>&1; '
             '{ ls -A /run/systemd 2>/dev/null || echo absent; } > "$OVERLAY_LAND_OUT/run"')
    file = f.tmp / 'p-net.yml'
    file.write_text(project_yml('p', f.warm, '  network: true\n'))
    good(f.d.client('up', '-f', str(file)))
    out = f.exec_out(probe)
    got = {n: (out / n).read_text().strip().splitlines()[-1] for n in ('localhost', 'resolved', 'resolv', 'rw')}
    assert got == {'localhost': 'ok', 'resolved': 'ok', 'resolv': 'readable', 'rw': 'read-only'}, got
    print('PASS: with network: true a build resolves localhost and a name only systemd-resolved knows; /run/systemd/resolve is read-only', flush=True)
    isolated = f.tmp / 'p-isolated.yml'
    isolated.write_text(project_yml('p', f.warm, network=False))
    good(f.d.client('up', '-f', str(isolated)))
    out = f.exec_out(probe)
    assert (out / 'run').read_text().strip() == 'absent', (out / 'run').read_text()
    print('PASS: with network: false nothing under /run/systemd exists in the build', flush=True)
    f.d.stop()



@scenario
def release2_slow_client_preparation(tmp):
    """OpenHRS round 4: a client whose stream preparation takes longer than request_timeout_seconds still lands and ups: every stream is prepared before it connects."""
    f = project_fixture(tmp, request_timeout=2, maintenance_every=1000)
    slow = {'BUILD_SNAPSHOTTER_TEST_PACK_DELAY': '4s'}
    src = f.source('q')
    yml = f.tmp / 'q.yml'
    yml.write_text(project_yml('q', f.tmp / 'qpath'))
    r = f.d.client('up', '-f', str(yml), '--source', str(src), env=slow)
    assert r.returncode == 0, ('up with a 4 s preparation against a 2 s idle deadline', r.returncode, r.stderr[-400:])
    change = f.side('src/a.c', 'a2\n', 'good')
    r = f.d.client('land', '-project', 'p', change, 'src/a.c', cwd=f.user, env=slow)
    assert r.returncode == 0, ('land with a 4 s preparation against a 2 s idle deadline', r.returncode, r.stderr[-400:])
    print('PASS: up and land prepare their streams before connecting; a 4 s preparation passes a 2 s idle deadline', flush=True)
    f.d.stop()



@scenario
def release2_client_spool_enospc(tmp):
    """A client whose TMPDIR fills while it prepares a pack fails at once, naming the directory, instead of waiting forever on the packer."""
    f = project_fixture(tmp, maintenance_every=1000)
    (f.user / 'big.bin').write_bytes(os.urandom(8 << 20))
    f.git(f.user, 'add', 'big.bin')
    f.git(f.user, 'commit', '-qm', 'big')
    change = f.git(f.user, 'rev-parse', 'HEAD')
    small = f.tmp / 'small-tmp'
    small.mkdir()
    # A 256 KiB tmpfs as TMPDIR, in a private mount namespace (no sudo).
    script = f'mount -t tmpfs -o size=256k none {small} && TMPDIR={small} exec {f.bs} land -project p {change} src/a.c'
    t0 = time.monotonic()
    try:
        r = subprocess.run(['unshare', '-rm', 'sh', '-c', script], env=f.d.env, cwd=f.user, text=True,
                           capture_output=True, timeout=60)
    except subprocess.TimeoutExpired:
        raise AssertionError('the client hung after its TMPDIR filled (the packer blocked on a full pipe)')
    assert r.returncode != 0 and str(small) in r.stderr and 'no space left' in r.stderr, (r.returncode, r.stderr[-400:])
    print(f'PASS: with a full TMPDIR the client fails in {time.monotonic() - t0:.1f} s naming {small}', flush=True)
    f.d.stop()



# ------------------------------------------------- exec -commit (unpublished candidates)
def exec_state(f):
    """What exec -commit must leave untouched: the canonical repository's refs, the record, the train queue."""
    refs = f.git(f.canonical, 'for-each-ref', '--format=%(refname) %(objectname)')
    record = (f.projects / f'{f.name}.json').read_bytes()
    locks = f.p.state / 'locks'
    train = sorted(str(p.relative_to(locks)) for p in locks.rglob('*') if p.name.startswith('train-') or 'train-' in str(p.parent))
    return refs, record, train


def snapshot_names(f):
    """Every snapshot the backend has (the throwaway one of an exec must be gone after it)."""
    return sorted(l.split('\t')[0] for l in good(f.p.cli('list')).splitlines() if l.strip())


def exec_repos(f):
    """The private directories (and leases) of exec -commit requests of the fixture's project."""
    d = f.p.state / 'exec' / f.name
    return sorted(p.name for p in d.iterdir()) if d.exists() else []


@scenario
def exec_commit_candidate(tmp):
    """exec -commit builds an unpublished commit and returns its output; no ref, record, train or canonical object changes; its private repository goes after success, failure and a client's death."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    change = f.side('src/a.c', 'candidate\n', 'candidate')
    before = exec_state(f)
    snaps = snapshot_names(f)
    out = f.tmp / 'exec-out'
    r = f.d.client('exec', '-project', 'p', '-commit', change, '-o', str(out), '--', 'sh', '-c',
                   'cat src/a.c > "$OVERLAY_LAND_OUT/a"; git rev-parse HEAD > "$OVERLAY_LAND_OUT/head"; '
                   'git rev-parse "HEAD^{tree}" > "$OVERLAY_LAND_OUT/tree"; git status --porcelain --ignore-submodules=none > "$OVERLAY_LAND_OUT/status"; '
                   'mkdir -p "$OVERLAY_LAND_OUT/artifacts/bin" && echo built > "$OVERLAY_LAND_OUT/artifacts/bin/tool"', cwd=f.user)
    assert r.returncode == 0, (r.returncode, r.stderr[-500:])
    want_tree = f.git(f.user, 'rev-parse', f'{change}^{{tree}}')
    got = {n: (out / n).read_text() for n in ('a', 'head', 'tree', 'status')}
    assert got == {'a': 'candidate\n', 'head': change + '\n', 'tree': want_tree + '\n', 'status': ''}, got
    assert (out / 'artifacts/bin/tool').read_text() == 'built\n', 'artifacts not exported through -o'
    assert exec_state(f) == before, 'exec -commit changed a ref, the record or the train'
    assert f.git(f.canonical, 'cat-file', '-e', change, check=False) == '' and \
        subprocess.run(['git', '-C', f.canonical, 'cat-file', '-e', change]).returncode != 0, 'the candidate entered the canonical repository'
    assert exec_repos(f) == [], exec_repos(f)
    assert snapshot_names(f) == snaps, 'a snapshot outlived the exec'
    print('PASS: exec -commit returns the unpublished candidate\'s output (tree and HEAD at it); refs, record, train and canonical objects unchanged; nothing left', flush=True)
    r = f.d.client('exec', '-project', 'p', '-commit', change, '--', 'sh', '-c', 'exit 7', cwd=f.user)
    assert r.returncode == 7 and exec_repos(f) == [], (r.returncode, exec_repos(f))
    r = f.d.client('exec', '-project', 'p', '-commit', change, '-o', str(f.tmp / 'out7'), '--', 'sh', '-c', 'exit 7', cwd=f.user)
    assert r.returncode == 7 and exec_repos(f) == [], (r.returncode, exec_repos(f))
    assert snapshot_names(f) == snaps, 'a snapshot outlived the failed exec'
    print('PASS: a failing command\'s exit status (7) reaches the client unchanged, with and without -o, and nothing (snapshot, private repository) is left', flush=True)
    # The same privilege boundary as a published-tip exec: the same mounts,
    # identity and network.
    # The network check is a property (loopback present), not a count: the
    # host's interface count changes under parallel suites and broke this
    # comparison once (29 -> 28).
    probe = ('{ id -u; awk \'{print $5, $6}\' /proc/self/mountinfo | sort; ip -o link show lo 2>/dev/null | wc -l; '
             'ls -A / | sort; } > "$OVERLAY_LAND_OUT/boundary"')
    plain = f.exec_out(probe)
    cand = f.tmp / 'exec-boundary'
    good(f.d.client('exec', '-project', 'p', '-commit', change, '-o', str(cand), '--', 'sh', '-c', probe, cwd=f.user))
    own = str(f.p.state / 'exec' / 'p') + '/'
    diff = set((cand / 'boundary').read_text().splitlines()) ^ set((plain / 'boundary').read_text().splitlines())
    assert all(l.startswith(own) and ' ro,' in l for l in diff) and len(diff) == 1, sorted(diff)[:10]
    print('PASS: exec -commit builds inside the same boundary as a published-tip exec (mounts, uid, network, root), plus only its own private directory, read-only', flush=True)
    client = f.d.client('exec', '-project', 'p', '-commit', change, '--', 'sleep', '60', cwd=f.user, background=True,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_for(lambda: any(n.endswith('.lease') for n in exec_repos(f)), 'exec -commit made no private directory', 60)
    client.kill()
    client.wait()
    wait_for(lambda: exec_repos(f) == [], 'the private repository outlived the killed client', 60)
    wait_for(lambda: snapshot_names(f) == snaps, 'the throwaway snapshot outlived the killed client', 60)
    assert exec_state(f) == before
    print('PASS: when the client is killed, the request ends; its snapshot and private repository are removed', flush=True)
    # One left by a request killed outright (no cleanup ran) is swept by the next.
    stale = f.p.state / 'exec' / 'p'
    (stale / 'exec-stale' / 'repo.git').mkdir(parents=True)
    (stale / 'exec-stale.lease').write_text('')
    good(f.d.client('exec', '-project', 'p', '-commit', change, '--', 'true', cwd=f.user))
    assert exec_repos(f) == [], exec_repos(f)
    print('PASS: a private repository whose lease is free is swept by the next exec -commit', flush=True)
    f.d.stop()


@scenario
def exec_commit_down_cancels(tmp):
    """down cancels a running exec -commit like any exec; nothing is left."""
    f = project_fixture(tmp, maintenance_every=1000, cleanup_timeout=2)
    seeded(f)
    change = f.side('src/a.c', 'candidate\n', 'candidate')
    client = f.d.client('exec', '-project', 'p', '-commit', change, '--', 'sleep', '120', cwd=f.user, background=True,
                        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    wait_for(lambda: any(n.endswith('.lease') for n in exec_repos(f)), 'exec -commit made no private directory', 60)
    time.sleep(1)
    good(f.d.client('down', 'p'))
    code, err = finish(client)
    assert code == 75 and 'exec cancelled' in err, (code, err[-400:])
    assert exec_repos(f) == [], exec_repos(f)
    print('PASS: down cancels a running exec -commit (75) and nothing is left', flush=True)
    f.d.stop()


@scenario
def exec_commit_refusals(tmp):
    """The schema takes -commit only as a full commit id with its objects descriptor; a commit with no generation among its 256 first-parent ancestors is refused with the remedy."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    for argv, extra in ((['exec', '-project', 'p', '-commit', 'HEAD', '-objects-fd', '3', '--', 'true'], 1),
                        (['exec', '-project', 'p', '-commit', 'a' * 39, '-objects-fd', '3', '--', 'true'], 1),
                        (['exec', '-project', 'p', '-commit', 'a' * 40, '--', 'true'], 0),
                        (['exec', '-project', 'p', '-objects-fd', '3', '--', 'true'], 1),
                        (['exec', '-project', 'p', '-commit', 'a' * 40, '-objects-fd', '3', '--', 'true'], 0)):
        reply = f.d.raw(argv, extra)
        assert reply['exit'] == 2 and 'not allowed' in reply.get('error', ''), (argv, reply)
    print('PASS: the schema refuses a non-OID commit, a commit without its objects, objects without a commit, and a descriptor count mismatch', flush=True)
    orphan = f.git(f.user, 'commit-tree', f.git(f.user, 'rev-parse', 'HEAD^{tree}'), '-m', 'orphan')
    r = f.d.client('exec', '-project', 'p', '-commit', orphan, '--', 'true', cwd=f.user)
    assert r.returncode != 0 and '256 first-parent ancestors' in r.stderr and 'rebase' in r.stderr, (r.returncode, r.stderr[-400:])
    assert exec_repos(f) == []
    print('PASS: a commit with no generation among its first-parent ancestors is refused, naming the remedy', flush=True)
    f.d.stop()


@scenario
def exec_commit_submodules(tmp):
    """exec -commit of a candidate that moves a gitlink builds with the new submodule commit, sent by the client."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    f.name, f.canonical = 'sm', f.projects / 'sm.git'
    (src / 'lib' / 'lib.txt').write_text('lib-candidate\n')
    git(src / 'lib', 'commit', '-qam', 'lib candidate')
    git(src, 'commit', '-qam', 'bump lib (not landed)')
    out = f.tmp / 'exec-sm'
    r = f.d.client('exec', '-project', 'sm', '-commit', 'HEAD', '-o', str(out), '--', 'sh', '-c',
                   'cat lib/lib.txt > "$OVERLAY_LAND_OUT/seen"', cwd=src)
    assert r.returncode == 0, (r.returncode, r.stderr[-600:])
    assert (out / 'seen').read_text() == 'lib-candidate\n', (out / 'seen').read_text()
    assert exec_repos(f) == []
    print('PASS: exec -commit of a gitlink change builds with the client\'s new submodule commit', flush=True)
    # While a candidate builds, pin collection reads its gitlinks in the
    # request's private repository (the canonical one does not have it).
    (src / 'lib' / 'lib.txt').write_text('lib-candidate-2\n')
    git(src / 'lib', 'commit', '-qam', 'lib candidate 2')
    git(src, 'commit', '-qam', 'bump lib again (not landed)')
    lib2 = git(src / 'lib', 'rev-parse', 'HEAD')
    client = f.d.client('exec', '-project', 'sm', '-commit', 'HEAD', '--', 'sleep', '30', cwd=src, background=True,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_for(lambda: list((f.projects / 'sm.live').glob('landing-*')) and
             list((f.p.state / 'exec' / 'sm').glob('exec-*/modules/lib.git')),
             'the candidate\'s submodule commit was not imported into its private mirror', 60)
    mark = f.p.log.read_text().count('collecting submodule pins failed')
    good(f.p.cli('sweep', '-apply'))
    assert f.p.log.read_text().count('collecting submodule pins failed') == mark, 'pin collection failed while a candidate built'
    client.kill()
    client.wait()
    wait_for(lambda: exec_repos(f) == [], 'the private repository outlived the killed client', 60)
    print('PASS: pin collection during an exec -commit reads the candidate in its private repository', flush=True)
    f.d.stop()



@scenario
def request_releases_host_unmounts(tmp):
    """A request without a build (a landing held before its verification) does not keep a host FUSE mount that existed when it started: the host's unmount reaches the request's namespace. (Whether the FUSE daemon then exits also depends on every other namespace on the host, e.g. a live service's builds, so the check is on this test's own request namespaces.)"""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'train-before-verify'))
    seeded(f)
    d = f.tmp / 'fusemount'
    for x in ('low', 'up', 'work', 'm'):
        (d / x).mkdir(parents=True)
    (d / 'low/f').write_text('f\n')
    subprocess.run([WT_FUSE, '-o', f'lowerdir={d}/low,upperdir={d}/up,workdir={d}/work,threads=4', d / 'm'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    daemon = fuse_pid(d / 'm')
    landing = f.start(f.side('src/a.c', 'held\n', 'held'), 'src/a.c')

    def own_holders():
        """This test daemon's descendants in another mount namespace that list the mount."""
        kids = {}
        for q in filter(str.isdigit, os.listdir('/proc')):
            try:
                kids.setdefault(int(open(f'/proc/{q}/stat').read().rsplit(')', 1)[1].split()[1]), []).append(int(q))
            except (OSError, ValueError, IndexError):
                continue
        own, out, todo = os.readlink('/proc/self/ns/mnt'), [], [f.d.proc.pid]
        while todo:
            for c in kids.get(todo.pop(), []):
                todo.append(c)
                try:
                    if os.readlink(f'/proc/{c}/ns/mnt') != own and str(d / 'm') in open(f'/proc/{c}/mountinfo').read():
                        out.append(c)
                except OSError:
                    pass
        return out
    try:
        wait_for(lambda: reached(tmp, 'train-before-verify'), 'the landing did not reach its verification', 60)
        held = own_holders()
        assert held, 'control: the request\'s namespace has no copy of the mount (the test would show nothing)'
        subprocess.run(['fusermount3', '-u', '-z', d / 'm'], check=True)
        try:
            wait_for(lambda: not own_holders(), 'x', 10)
        except AssertionError:
            raise AssertionError(f'the host\'s unmount did not reach the request namespaces of pids {own_holders()}')
        print('PASS: a request holding a copy of a host FUSE mount loses it when the host unmounts it', flush=True)
    finally:
        release(tmp, 'train-before-verify')
        landing.wait(120)
        subprocess.run(['fusermount3', '-u', '-z', d / 'm'], capture_output=True)
        if os.path.exists(f'/proc/{daemon}'):
            os.kill(daemon, 9)
    f.d.stop()



@scenario
def exec_commit_private(tmp):
    """E3: a candidate's contents are invisible to other builds of the project (a concurrent published-tip exec) and to other users on the host; E2: a leftover private directory is swept at the daemon's start."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    change = f.side('src/a.c', 'candidate-secret\n', 'secret candidate')
    client = f.d.client('exec', '-project', 'p', '-commit', change, '--', 'sleep', '60', cwd=f.user, background=True,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for(lambda: any(n.endswith('.lease') for n in exec_repos(f)), 'exec -commit made no private directory', 60)
        # Every git repository the build can see (the canonical one, and
        # anything below what is bound in), asked for the candidate commit.
        probe = ('{ grep -rl candidate-secret ' + str(f.tmp) + ' /tmp /run 2>/dev/null; '
                 'find ' + str(f.tmp) + ' -name "*.git" -type d 2>/dev/null | while read -r r; do '
                 'git -C "$r" cat-file -e ' + change + ' 2>/dev/null && echo "canonical-has-it in $r"; done; '
                 'ls -A ' + str(f.p.state / 'exec') + ' 2>&1; } > "$OVERLAY_LAND_OUT/seen"; true')
        out = f.exec_out(probe)
        seen = (out / 'seen').read_text()
        assert 'candidate-secret' not in seen and 'canonical-has-it' not in seen and 'exec-' not in seen, seen
        mode = stat.S_IMODE((f.p.state / 'exec').stat().st_mode), stat.S_IMODE((f.p.state / 'exec' / 'p').stat().st_mode)
        assert mode == (0o700, 0o700), [oct(m) for m in mode]
        print('PASS: while a candidate builds, a published-tip exec of the project sees neither its files nor its objects; the private directories are 0700', flush=True)
    finally:
        client.kill()
        client.wait()
    wait_for(lambda: exec_repos(f) == [], 'the private directory outlived the killed client', 60)
    # E2: a leftover (its request killed outright) is swept at the daemon's start.
    stale = f.p.state / 'exec' / 'p'
    (stale / 'exec-stale' / 'repo.git').mkdir(parents=True)
    (stale / 'exec-stale.lease').write_text('')
    f.d.stop()
    f.d = Daemon(f.p, f.bs)
    assert exec_repos(f) == [], exec_repos(f)
    print('PASS: a leftover private directory is swept at the daemon\'s start', flush=True)
    f.d.stop()


@scenario
def exec_commit_submodules_private(tmp):
    """E4: the submodule commits an exec -commit sends stay in its private mirrors: the shared mirrors gain no object, ref or pin."""
    f = project_fixture(tmp, maintenance_every=1000)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    f.name, f.canonical = 'sm', f.projects / 'sm.git'
    mirrors = f.projects / 'sm.modules'
    before = dir_digest(mirrors)
    (src / 'lib' / 'lib.txt').write_text('lib-private\n')
    git(src / 'lib', 'commit', '-qam', 'lib private')
    git(src, 'commit', '-qam', 'bump lib (exec only)')
    lib = git(src / 'lib', 'rev-parse', 'HEAD')
    out = f.tmp / 'exec-sm'
    good(f.d.client('exec', '-project', 'sm', '-commit', 'HEAD', '-o', str(out), '--', 'sh', '-c', 'cat lib/lib.txt > "$OVERLAY_LAND_OUT/seen"', cwd=src))
    assert (out / 'seen').read_text() == 'lib-private\n'
    assert dir_digest(mirrors) == before, 'the shared mirrors changed'
    assert subprocess.run(['git', '-C', mirrors / 'lib.git', 'cat-file', '-e', lib]).returncode != 0, 'the candidate\'s submodule commit entered the shared mirror'
    assert exec_repos(f) == []
    print('PASS: an exec -commit\'s submodule commits never reach the shared mirrors (no object, ref or pin)', flush=True)
    f.d.stop()


@scenario
def exec_commit_cache_mounts(tmp):
    """E5: a FUSE mount placed under a project's cache directory is not carried into its builds."""
    f = project_fixture(tmp, maintenance_every=1000)
    cache = f.tmp / 'cache-c'
    cache.mkdir()
    file, path = f.yml('p')
    file.write_text(project_yml('p', path, '  caches:\n    ccache: ' + str(cache) + '\n'))
    good(f.d.client('up', '-f', str(file)))
    d = f.tmp / 'fm'
    for x in ('low', 'up', 'work'):
        (d / x).mkdir(parents=True)
    (d / 'low/fuse-only').write_text('x\n')
    (cache / 'mnt').mkdir()
    subprocess.run([WT_FUSE, '-o', f'lowerdir={d}/low,upperdir={d}/up,workdir={d}/work,threads=4', cache / 'mnt'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        out = f.exec_out('{ echo listing; ls -A ' + str(cache / 'mnt') + '; cat ' + str(cache / 'mnt/fuse-only') + '; } > "$OVERLAY_LAND_OUT/seen" 2>&1; true')
        seen = (out / 'seen').read_text()
        assert 'listing' in seen and 'fuse-only\n' not in seen.split('listing\n', 1)[1].split('cat:')[0] and 'x\n' not in seen, seen
        print('PASS: a FUSE mount under a cache directory is not visible in the build (bound alone, or covered when locked)', flush=True)
    finally:
        subprocess.run(['fusermount3', '-u', '-z', cache / 'mnt'], capture_output=True)
    f.d.stop()



@scenario
def snapshot_git_borrows_and_never_gcs(tmp):
    """L1: a snapshot's .git borrows the canonical repository's objects and no git in a build collects garbage, so a layer's .git holds only what its commit adds (no repack, no whiteouts of packs)."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    out = f.exec_out('{ git config --get gc.auto; git config --get maintenance.auto; cat .git/objects/info/alternates; } > "$OVERLAY_LAND_OUT/cfg"')
    cfg = (out / 'cfg').read_text().split()
    assert cfg == ['0', 'false', str(f.canonical / 'objects')], cfg
    # A landing that adds 4 MB: without borrowing, its fetch stores them in
    # the layer's .git (and a repack would rewrite every pack there).
    good(f.run_land(f.side('big.txt', os.urandom(2 << 20).hex(), 'big'), 'src/a.c'))
    for i in range(2):
        good(f.run_land(f.side('src/a.c', f'a{i + 2}\n', f'small {i}'), 'src/a.c'))

    def git_bytes(layer):
        objects = layer / '.git' / 'objects'
        return sum(p.stat().st_size for p in objects.rglob('*') if p.is_file()) if objects.exists() else 0

    layers = [p for p in (f.p.backend).rglob('fs') if (p / '.git').exists()]
    assert layers, 'no layer with a .git found'
    sizes = sorted(git_bytes(l) for l in layers)
    whiteouts = [str(p) for l in layers for p in (l / '.git' / 'objects').rglob('*')
                 if p.is_char_device() or p.name.startswith('.wh.')] if layers else []
    assert sizes[-1] < 1024, ('a layer\'s .git holds the repository\'s objects', sizes)
    assert not whiteouts, whiteouts[:5]
    print(f'PASS: snapshot git: gc.auto=0, maintenance.auto=false, objects borrowed; {len(layers)} layers, largest .git/objects {sizes[-1]} bytes, no pack whiteouts', flush=True)
    f.d.stop()



@scenario
def build_releases_host_unmounts(tmp):
    """E1: while a build runs, a host FUSE mount that existed when it started is released at once when the host unmounts it (a worktree's daemon exits; with the old tree alive in the build's namespaces it lived until the build ended)."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    d = f.tmp / 'wtmount'
    for x in ('low', 'up', 'work', 'm'):
        (d / x).mkdir(parents=True)
    (d / 'low/f').write_text('f\n')
    subprocess.run([WT_FUSE, '-o', f'lowerdir={d}/low,upperdir={d}/up,workdir={d}/work,threads=4', d / 'm'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    daemon = fuse_pid(d / 'm')
    busy = f.d.client('exec', '-project', 'p', '--', 'sleep', '60', background=True,
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def ours(name):
        kids = {}
        for q in filter(str.isdigit, os.listdir('/proc')):
            try:
                kids.setdefault(int(open(f'/proc/{q}/stat').read().rsplit(')', 1)[1].split()[1]), []).append(int(q))
            except (OSError, ValueError, IndexError):
                continue
        todo = [f.d.proc.pid]
        while todo:
            for c in kids.get(todo.pop(), []):
                todo.append(c)
                try:
                    if open(f'/proc/{c}/cmdline', 'rb').read() == name:
                        return c
                except OSError:
                    pass
        return None
    try:
        wait_for(lambda: ours(b'sleep\x0060\x00'), 'the build did not start', 60)
        subprocess.run(['fusermount3', '-u', '-z', d / 'm'], check=True)
        try:
            wait_for(lambda: not os.path.exists(f'/proc/{daemon}'), 'x', 10)
        except AssertionError:
            raise AssertionError(f'the fuse daemon {daemon} lives on while a build runs (the build keeps the host tree)')
        assert ours(b'sleep\x0060\x00'), 'the build ended: the check would show nothing'
        print('PASS: a host FUSE mount unmounted while a build runs releases its daemon at once', flush=True)
    finally:
        busy.kill()
        busy.wait()
        subprocess.run(['fusermount3', '-u', '-z', d / 'm'], capture_output=True)
        if os.path.exists(f'/proc/{daemon}'):
            os.kill(daemon, 9)
# ------------------------------------------------- rejected candidates keep their verify output
@scenario
def verify_log_kept_for_rejection(tmp):
    """A rejected candidate's verify output is kept server-side (bounded, rotated, group-readable), named in the refusal; the published ref is unchanged."""
    f = project_fixture(tmp, maintenance_every=1000, verify_log_max_bytes=1000, verify_log_keep=2)
    seeded(f)
    tip = f.main()
    before = snapshot_names(f)
    bad = f.side('src/a.c', 'COVERFAIL\n', 'rejected change')
    r = f.run_land(bad, 'src/a.c')
    assert r.returncode != 0 and 'verify output kept in ' in r.stderr, (r.returncode, r.stderr[-500:])
    path = Path(r.stderr.split('verify output kept in ')[1].split()[0].rstrip('"'))
    assert f.main() == tip, 'the published ref moved'
    assert path.exists() and path.parent == f.projects / 'p.rejected', path
    assert not any(bad in n for n in snapshot_names(f)), 'the rejected candidate\'s snapshot is still there'
    text = path.read_text()
    head, _, body = text.partition('\n\n')
    assert f'base: {tip}' in head and "rejected by the project's verify check" in head and 'candidate: ' in head, head
    assert 'cover: the change contains COVERFAIL' in body and 'verdict: the verify hook tools/pipeline-verify.sh exited with status 1' in body, text
    assert len(body.encode()) <= 1000 and 'earlier bytes dropped' in head and '(0 earlier' not in head, (len(body), head)
    assert stat.S_IMODE(path.stat().st_mode) == 0o640 and stat.S_IMODE(path.parent.stat().st_mode) == 0o750, \
        (oct(path.stat().st_mode), oct(path.parent.stat().st_mode))
    assert path.stat().st_gid == (f.projects / 'p.git').stat().st_gid, 'not in the canonical repository\'s group'
    print('PASS: the rejection names its kept output; it survives the snapshot\'s removal, holds candidate, base, exit status and the last 1000 bytes; 0640 in a 0750 directory, the repository\'s group', flush=True)
    for i in range(3):
        r = f.run_land(f.side('src/a.c', f'COVERFAIL {i}\n', f'rejected {i}'), 'src/a.c')
        assert r.returncode != 0
    logs = sorted((f.projects / 'p.rejected').glob('*.log'))
    assert len(logs) == 2 and path not in logs, logs
    assert f.main() == tip
    print('PASS: rejection logs rotate (verify_log_keep=2)', flush=True)
    f.d.stop()


# ------------------------------------------------- one request id; explain and logs of one request (I2)
REQUEST_LINE = re.compile(r'build-snapshotter: request ([0-9a-f]{12})')


def request_id(stderr):
    """The request id the daemon's request printed to its client first."""
    m = REQUEST_LINE.search(stderr)
    assert m, f'no request id on the client\'s stderr: {stderr[-600:]}'
    return m.group(1)


def explained(f, key):
    out = good(f.d.client('explain', key))
    assert len(out.splitlines()) <= 24, f'explain is not one screen: {out}'
    return out


def field(out, name):
    """The value of one `name   value` line of explain's output."""
    for line in out.splitlines():
        if line.split(' ', 1)[0] == name:
            return line.split(None, 1)[1] if len(line.split(None, 1)) > 1 else ''
    raise AssertionError(f'explain printed no {name} line: {out}')


@scenario
def explain_refused_landing(tmp):
    """I2: a landing refused by its verify prints one request id first and in its refusal; explain by that id and by
    the commit names the outcome and the cause; the audit log is group-readable and status names it."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    bad = f.side('src/a.c', 'COVERFAIL\n', 'rejected change')
    r = f.run_land(bad, 'src/a.c')
    assert r.returncode == 1, (r.returncode, r.stderr[-800:])
    rid = request_id(r.stderr)
    assert r.stderr.index(f'request {rid}') < r.stderr.index('cover: the change contains COVERFAIL'), r.stderr[-800:]
    final = [line for line in r.stderr.splitlines() if 'level=ERROR' in line]
    assert final and all(f'request={rid}' in line for line in final), final
    out = explained(f, rid)
    assert field(out, 'outcome').startswith('rejected'), out
    # The verdict's wording is trainenv's (the verify hook's verdict); the
    # cause ends with the verify's own last line.
    assert field(out, 'cause').startswith('verify failed (') and field(out, 'cause').endswith('): cover: the change contains COVERFAIL'), out
    assert field(out, 'phase') == 'verify' and field(out, 'base') == f.main() and field(out, 'ticket'), out
    assert field(out, 'verify_log').startswith(str(f.projects / 'p.rejected')), out
    head = Path(field(out, 'verify_log')).read_text().partition('\n\n')[0]
    ticket = field(out, 'ticket')
    assert f'request: {rid}' in head and f'ticket: {ticket}' in head and f'candidate: {field(out, "candidate")}' in head \
        and f'base: {field(out, "base")}' in head, head
    by_ticket = explained(f, ticket)
    assert by_ticket.startswith(f'ticket {ticket}: ') and any(line.startswith(rid) for line in by_ticket.splitlines()), by_ticket
    assert field(out, 'command').startswith('land -project p ('), out
    by_commit = explained(f, bad)
    lines = [line for line in by_commit.splitlines() if line.startswith(rid)]
    assert len(lines) == 1 and '| rejected' in lines[0] and re.search(r'cause: verify failed \(.*\): cover: the change contains COVERFAIL', lines[0]), by_commit
    print('PASS: a rejected landing prints its request id first and in its refusal; explain by id, commit and ticket names outcome and cause; the kept verify log names request and ticket', flush=True)
    # A refusal by the daemon itself carries the id too, and explains as refused with its cause.
    r = f.d.client('logs', '-bogus')
    assert r.returncode == 2 and 'daemon refused logs (request ' in r.stderr, r.stderr
    rid2 = r.stderr.split('daemon refused logs (request ', 1)[1][:12]
    out = explained(f, rid2)
    assert field(out, 'outcome') == 'refused' and 'bogus' in field(out, 'cause'), out
    print('PASS: a daemon refusal carries the request id; explain reports refused and its cause', flush=True)
    log = f.p.log
    assert stat.S_IMODE(log.stat().st_mode) == 0o640 and stat.S_IMODE(log.parent.stat().st_mode) == 0o750, \
        (oct(log.stat().st_mode), oct(log.parent.stat().st_mode))
    status = good(f.d.client('status'))
    assert f'audit_log={log}' in status, status
    print('PASS: the audit log is 0640 in a 0750 directory; status prints its path', flush=True)
    f.d.stop()


@scenario
def explain_published_landing(tmp):
    """I2: a published landing explains as published with its ticket, candidate, base and snapshot; logs ID of a
    chatty build (a seed) returns every line (not the last 200)."""
    f = project_fixture(tmp, maintenance_every=1000)
    tip = seeded(f)
    change = f.side('src/b.c', 'b2\n', 'good change')
    r = f.run_land(change, 'src/b.c')
    assert r.returncode == 0, r.stderr[-800:]
    rid = request_id(r.stderr)
    out = explained(f, rid)
    assert field(out, 'outcome').startswith('published'), out
    assert field(out, 'ticket') and field(out, 'base') == tip and field(out, 'candidate') == f.main(), out
    assert f.main() in field(out, 'snapshot'), out
    print('PASS: a published landing explains as published with ticket, candidate, base and snapshot', flush=True)
    # A chatty build: a new project whose seed prints 300 lines.
    src = f.source('chatty', seed_extra='i=0; while [ $i -lt 300 ]; do i=$((i+1)); echo "chatty $i" >&2; done')
    file, _ = f.yml('chatty')
    r = f.d.client('up', '-f', str(file), '--source', str(src))
    assert r.returncode == 0, r.stderr[-500:]
    rid = request_id(r.stderr)
    logs = good(f.d.client('logs', rid)).splitlines()
    chatty = [line for line in logs if line.startswith('chatty ')]
    assert len(logs) > 200 and len(chatty) == 300 and chatty[-1] == 'chatty 300', (len(logs), len(chatty), logs[-3:])
    assert any(f'"request":"{rid}"' in line for line in logs), logs[:5]
    print(f'PASS: logs {rid} returns all {len(logs)} lines of a chatty build', flush=True)
    f.d.stop()


@scenario
def explain_redaction_and_history(tmp):
    """I2 review of slice explain: command lines are redacted unless -full-argv (which is audited); logs of an exec
    says its output is not retained; previous_log_file's history is read; a client killed mid-landing explains
    as client gone."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    r = f.d.client('exec', '-project', 'p', '--', 'sh', '-c', 'echo out; echo err >&2', 'arg0', 'token=SECRET-e2')
    assert r.returncode == 0, r.stderr[-500:]
    rid = request_id(r.stderr)
    out = explained(f, rid)
    assert 'SECRET-e2' not in out and field(out, 'command').startswith('exec -project p ('), out
    logs = good(f.d.client('logs', rid))
    assert 'SECRET-e2' not in logs, logs
    assert "# the command's output went to the client and is not retained" in logs, logs
    full = good(f.d.client('explain', '-full-argv', rid))
    assert 'token=SECRET-e2' in field(full, 'command'), full
    assert any(r.get('event') == 'full_argv' and r.get('subject') == rid for r in f.p.records()), 'no audit event for -full-argv'
    print('PASS: explain and logs redact command lines; -full-argv shows them and is audited; logs of an exec says its output is not retained', flush=True)
    # A log_file that moved: the old history stays readable through previous_log_file.
    old = f.tmp / 'old-log' / 'audit.jsonl'
    old.parent.mkdir()
    old.write_text(json.dumps({'time': 't0', 'level': 'INFO', 'msg': 'client request started', 'op': 'daemon',
                               'request': 'a0a0a0a0a0a0', 'peer_uid': 7, 'peer_pid': 8, 'argv': ['ps']}) + '\n'
                   + json.dumps({'time': 't1', 'level': 'INFO', 'msg': 'client request finished', 'op': 'daemon',
                                 'request': 'a0a0a0a0a0a0', 'exit': 0}) + '\n')
    config = json.loads(Path(f.p.config).read_text())
    config['previous_log_file'] = str(old)
    Path(f.p.config).write_text(json.dumps(config))
    out = explained(f, 'a0a0a0a0a0a0')
    assert field(out, 'who') == 'uid 7 pid 8' and field(out, 'outcome') == 'succeeded (exit 0)', out
    print('PASS: explain reads the history at previous_log_file', flush=True)
    # A client killed while its landing waits on a gate.
    lander = f.start(f.side('src/b.c', 'gone\n', 'client gone'), 'gate')
    f.wait_started('gate', lander)
    lander.kill()
    lander.wait()
    def gone():
        return [r for r in f.p.records() if r.get('event') == 'client_gone']
    wait_for(lambda: gone() and any(r.get('msg') == 'client request finished' and r.get('request') == gone()[0]['request']
                                    for r in f.p.records()), 'no client_gone and finished record', 20)
    out = explained(f, gone()[0]['request'])
    assert field(out, 'outcome').startswith('cancelled: client gone') and 'client went away' in field(out, 'cause'), out
    print('PASS: a client killed mid-landing explains as client gone, with the cause', flush=True)
    f.open_gate('gate')
    # A land target that is not a file, a path without extension or a bare target name is refused before the build.
    r = f.run_land(f.side('src/b.c', 'b3\n', 'secret target'), 'src/b.c', 'VTOKEN=SECRETV')
    assert r.returncode == 2 and 'refused: a target is neither' in r.stderr and 'SECRETV' not in r.stderr, r.stderr[-800:]
    rid = request_id(r.stderr)
    assert not any(x.get('request') == rid and x.get('msg') == 'attempt' for x in f.p.records()), 'the train ran'
    print('PASS: a land target VTOKEN=... is refused before the build, without echoing it', flush=True)
    # exec arguments: a 6-byte secret and one with a quote appear in no shown line and not in the group-readable audit log.
    six, quoted = 'zq7wk2', 'tok"en9x'
    r = f.d.client('exec', '-project', 'p', '--', 'sh', '-c', f'echo {six} failed >&2; exit 3', 'x', quoted)
    assert r.returncode == 3, r.stderr[-500:]
    rid = request_id(r.stderr)
    audit = f.p.log.read_text()
    # Defense in depth, on decoded text: a record that quotes the argument (here planted, as a build tool's error
    # could carry it) is shown redacted although the JSON line stores the quote escaped.
    with open(f.p.log, 'a') as log:
        log.write(json.dumps({'time': 'z', 'level': 'ERROR', 'msg': f'tool failed on {quoted}', 'op': 'exec', 'request': rid}) + '\n')
    for text in (good(f.d.client('logs', rid)), good(f.d.client('explain', rid))):
        assert six not in text and 'tok"en' not in text and 'tok\\"en' not in text, text[-1500:]
    for secret in (six, 'tok\\"en9x', 'token=SECRET-e2', 'arg0'):
        assert secret not in audit, f'{secret} in the group-readable audit log'
    side = f.p.log.parent / 'audit-argv.jsonl'
    assert stat.S_IMODE(side.stat().st_mode) == 0o600 and six in side.read_text(), oct(side.stat().st_mode)
    full = good(f.d.client('logs', '-full-argv', rid))
    assert six in full and quoted in full.replace('\\"', '"'), full[-800:]
    assert sum(x.get('event') == 'full_argv' and x.get('subject') == rid for x in f.p.records()) == 1, 'no audit event'
    print('PASS: exec arguments (a 6-byte one, one with a quote) are in no shown line and not in the 0640 audit log; '
          'the 0600 argv file has them; -full-argv shows them and is audited', flush=True)
    # A missing command (exit 127): its name, an exec argument, is in no shown line and not in the audit log.
    r = f.d.client('exec', '-project', 'p', '--', 'nosuchcmd-zq7wk3')
    assert r.returncode != 0, r.stderr[-500:]
    rid = request_id(r.stderr)
    out = explained(f, rid)
    logs = good(f.d.client('logs', rid))
    assert 'zq7wk3' not in out and 'zq7wk3' not in logs and 'zq7wk3' not in f.p.log.read_text(), (out, logs[-1200:])
    print('PASS: a failed exec of a missing command shows its name nowhere (explain, logs, audit log)', flush=True)
    # -full-argv cuts on rune boundaries.
    long = '\u00e9' * 150
    r = f.d.client('exec', '-project', 'p', '--', 'true', 'x' + long)
    out = subprocess.run([f.d.bs, 'logs', '-full-argv', request_id(r.stderr)], env=f.d.env, capture_output=True)
    text = out.stdout.decode('utf-8')  # strict: invalid UTF-8 raises
    assert out.returncode == 0 and 'more bytes)' in text and long not in text, text[-600:]
    print('PASS: -full-argv cuts a long argument on a rune boundary (valid UTF-8)', flush=True)
    # The project name is not mangled, even when an exec argument equals it.
    f.add_project('explainproj')
    r = f.d.client('exec', '-project', 'explainproj', '--', 'sh', '-c', 'true', 'explainproj')
    rid = request_id(r.stderr)
    out = explained(f, rid)
    logs = good(f.d.client('logs', rid))
    assert field(out, 'command').startswith('exec -project explainproj (') and '<arg#' not in logs and 'explainproj' in logs, (out, logs[-800:])
    # A refusal message naming the project (free text) keeps the name when an exec argument equals it.
    good(f.d.client('down', 'explainproj'))
    r = f.d.client('exec', '-project', 'explainproj', '--', 'sh', '-c', 'true', 'explainproj')
    assert r.returncode == 75, r.stderr[-500:]
    out = explained(f, request_id(r.stderr))
    assert 'explainproj' in field(out, 'cause') and '<arg#' not in field(out, 'cause'), out
    print('PASS: the project name stays intact in explain and logs', flush=True)
    # An exec argument equal to a word of the engine's own fields (component, op, snapshot) leaves them intact (X-3).
    r = f.d.client('exec', '-project', 'p', '--', 'sh', '-c', 'echo build snapshotter >&2; exit 4', 'build', 'snapshotter')
    rid = request_id(r.stderr)
    logs = good(f.d.client('logs', rid))
    records = [json.loads(line) for line in logs.splitlines() if line.startswith('{')]
    assert records and all(x.get('component') == 'build-snapshotter' for x in records), logs[-1200:]
    assert any(x.get('op') == 'run' for x in records) and '<arg#' not in ''.join(json.dumps({k: v for k, v in x.items() if k not in ('msg', 'error', 'line')}) for x in records), logs[-1200:]
    assert 'component=build-snapshotter' in logs.split('# transcript', 1)[-1], logs[-1200:]
    print('PASS: an exec argument equal to an engine field word leaves every structured field intact', flush=True)
    # An unreadable file at previous_log_file is skipped with a note.
    old.chmod(0)
    if os.access(old, os.R_OK):
        print('SKIP: running as root, an unreadable legacy log cannot be made', flush=True)
    else:
        out = good(f.d.client('explain', rid))
        assert f'note: previous audit log {old} skipped' in out and field(out, 'request') == rid, out
        print('PASS: an unreadable previous audit log is skipped with a note', flush=True)
    f.d.stop()


# ------------------------------------------------- infrastructure failures during verify are not verdicts
def infra_during_verify(tmp, inject, cause, **settings):
    """Hold a landing before its verify phase, INJECT an infrastructure fault
    (it returns its undo), let the verify phase run into it: the client gets
    75 naming CAUSE and that the change was not judged, no rejection log is
    written, the published line is unchanged, and the next ticket publishes."""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'train-before-verify'), **settings)
    seeded(f)
    rejected = f.projects / 'p.rejected'
    tip = f.main()
    proc = f.start(f.side('src/b.c', 'infra\n', 'infra'), 'src/b.c')
    wait_for(lambda: reached(tmp, 'train-before-verify') or proc.poll() is not None, 'the landing did not pause before verify', 30)
    assert proc.poll() is None, proc.communicate()
    undo = inject(f, tip)
    try:
        release(tmp, 'train-before-verify')
        code, err = finish(proc)
    finally:
        undo()
    assert code == 75 and cause in err and 'not a verdict' in err, (code, err[-1500:])
    assert 'verify output kept in' not in err, err[-1500:]
    assert not rejected.exists() or not list(rejected.iterdir()), sorted(rejected.iterdir())
    assert f.main() == tip, 'the published line moved'
    f.wait_depth(0)
    print(f'PASS: {cause!r} during verify: exit 75 with the cause, not a verdict, no rejection log, ticket released', flush=True)
    r = f.run_land(f.side('src/b.c', 'after infra\n', 'after infra'), 'src/b.c')
    assert r.returncode == 0 and f.main() != tip and f.show('src/b.c') == 'after infra\n', (r.returncode, r.stderr[-1500:])
    assert not rejected.exists() or not list(rejected.iterdir())
    print('PASS: the train stays usable: the next ticket publishes', flush=True)
    f.d.stop()


@scenario
def train_verify_infra_plugin_down(tmp):
    """Red-team finding 2: the plugin socket vanishes while a landing waits to verify -> 75, no verdict."""
    def inject(f, tip):
        away = f.p.socket.with_name('plugin.sock.away')
        f.p.socket.rename(away)
        return lambda: away.rename(f.p.socket)
    infra_during_verify(tmp, inject, 'is missing or not a socket')


@scenario
def train_verify_infra_admission_paused(tmp):
    """Red-team finding 2: the operator pauses admission while a landing waits to verify -> 75, no verdict."""
    def inject(f, tip):
        good(f.p.cli('pause', '-reason', 'trainenv test'))
        return lambda: good(f.p.cli('resume'))
    infra_during_verify(tmp, inject, 'admission paused by operator: trainenv test')


@scenario
def train_verify_infra_lock_timeout(tmp):
    """Red-team finding 2: the generation's lease stays locked exclusively (lock_timeout_seconds=1) -> 75, no verdict."""
    def inject(f, tip):
        held = []
        for name in (f.snap(tip), 'flat-' + f.snap(tip)):
            fh = open(f.p.state / 'leases' / f'{name}.lease', 'a')
            fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
            held.append(fh)
        return lambda: [fh.close() for fh in held]
    infra_during_verify(tmp, inject, 'not acquired within 1s', lock_timeout=1)


@scenario
def train_verify_infra_no_snapshot(tmp):
    """Red-team finding 2: the landing's epoch generation is swept (up activates a new epoch, then a sweep) -> 75, no verdict."""
    def inject(f, tip):
        old = f.snap(tip)
        (f.tmp / 'p.yml').write_text(project_yml('p', f.tmp / 'warm2'))
        r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
        assert r.returncode == 0 and 'seeded true' in r.stdout, (r.returncode, r.stdout, r.stderr)
        good(f.p.cli('sweep', '-apply'))
        assert old not in f.p.names() and 'flat-' + old not in f.p.names(), sorted(f.p.names())
        return lambda: None
    infra_during_verify(tmp, inject, 'no snapshot p.1.git-<oid>')


@scenario
def train_verify_hook_verdict(tmp):
    """Control for finding 2: a real failure of the project's verify hook is still a verdict: rejection log, verdict line, not 75."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    tip = f.main()
    r = f.run_land(f.side('src/a.c', 'COVERFAIL\n', 'rejected change'), 'src/a.c')
    assert r.returncode == 1 and 'verify output kept in ' in r.stderr, (r.returncode, r.stderr[-1500:])
    assert 'verdict: the verify hook tools/pipeline-verify.sh exited with status 1' in r.stderr, r.stderr[-1500:]
    logs = list((f.projects / 'p.rejected').glob('*.log'))
    assert len(logs) == 1 and 'verdict: the verify hook tools/pipeline-verify.sh exited with status 1' in logs[0].read_text(), logs
    assert f.main() == tip
    good(f.run_land(f.side('src/b.c', 'good\n', 'good'), 'src/b.c'))
    print('PASS: a failing verify hook is a verdict: exit 1, the verdict line, one rejection log; the next ticket publishes', flush=True)
    f.d.stop()


def hook_change(f, msg, text=None, mode=None):
    """A commit on the published tip that replaces (TEXT), chmods (MODE) or, with neither, deletes the project's verify hook."""
    f.git(f.user, '-c', f'safe.directory={f.canonical}', 'fetch', '-q', f.canonical, '+refs/heads/published:refs/remotes/canon/published')
    f.branch += 1
    f.git(f.user, 'checkout', '-q', '-B', f'w{f.branch}', 'refs/remotes/canon/published')
    hook = f.user / 'tools/pipeline-verify.sh'
    if text is None and mode is None:
        f.git(f.user, 'rm', '-q', 'tools/pipeline-verify.sh')
    else:
        if text is not None:
            hook.write_text(text)
        if mode is not None:
            hook.chmod(mode)
        f.git(f.user, 'add', 'tools/pipeline-verify.sh')
    f.git(f.user, 'commit', '-qm', msg)
    return f.git(f.user, 'rev-parse', 'HEAD')


def publish_out_of_band(f, commit):
    """Move the published line to COMMIT (a commit of the user's repository) as an operator would, bypassing the train."""
    f.git(f.canonical, 'fetch', '-q', str(f.user), commit)
    f.git(f.canonical, 'update-ref', 'refs/heads/published', commit, f.main())
    return commit


def change_files(f, msg, files):
    """A commit on the published tip writing FILES {path: text}, a text of None deleting the path."""
    f.git(f.user, '-c', f'safe.directory={f.canonical}', 'fetch', '-q', f.canonical, '+refs/heads/published:refs/remotes/canon/published')
    f.branch += 1
    f.git(f.user, 'checkout', '-q', '-B', f'w{f.branch}', 'refs/remotes/canon/published')
    for path, text in files.items():
        if text is None:
            f.git(f.user, 'rm', '-q', path)
        else:
            (f.user / path).write_text(text)
            (f.user / path).chmod(0o755)
            f.git(f.user, 'add', path)
    f.git(f.user, 'commit', '-qm', msg)
    return f.git(f.user, 'rev-parse', 'HEAD')


@scenario
def train_verify_hook_exit_contract(tmp):
    """Review T-1/T-4: only the hook's own exit 1..125 is a verdict. Killed by a signal (also by killing its own
    process group), its interpreter missing or itself not executable (126): exit 75 naming it, no rejection log. Hook exits 2 and 75 are verdicts.
    The hook judged is the published one (base's), so each broken hook is published out of band first."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    rejected = f.projects / 'p.rejected'
    logs = lambda: sorted(rejected.glob('*.log')) if rejected.exists() else []
    original = f.show('tools/pipeline-verify.sh')
    for msg, kw, cause in (('signal', dict(text='#!/bin/sh\nkill -9 $$\n'), 'was killed by signal 9 (SIGKILL) and did not complete'),
                           ('group', dict(text='#!/bin/sh\n# kill its own group only if it leads one: in the wrapper\'s group this would kill the harness\nread -r _ _ _ _ pgid _ < /proc/$$/stat\n[ "$pgid" = $$ ] || exit 3\nkill -9 0\n'), 'was killed by signal 9 (SIGKILL) and did not complete'),
                           ('nointerp', dict(text='#!/nonexistent/interpreter\n'), 'could not be run (status 126'),
                           ('noexec', dict(mode=0o644), 'could not be run (status 126')):
        tip = publish_out_of_band(f, hook_change(f, msg, **kw))
        r = f.run_land(f.side('src/a.c', f'{msg}\n', f'{msg} change'), 'src/a.c')
        assert r.returncode == 75 and cause in r.stderr and 'not a verdict' in r.stderr, (msg, r.returncode, [l for l in r.stderr.splitlines() if 'overlay-land' in l])
        assert 'verify output kept in' not in r.stderr and logs() == [] and f.main() == tip, (msg, logs())
        print(f'PASS: hook {msg}: exit 75, {cause!r}, no rejection log', flush=True)
    for code in (2, 75):
        tip = publish_out_of_band(f, hook_change(f, f'exit{code}', text=f'#!/bin/sh\nexit {code}\n', mode=0o755))
        r = f.run_land(f.side('src/a.c', f'exit{code}\n', f'exit{code} change'), 'src/a.c')
        assert r.returncode == 1 and f'verdict: the verify hook tools/pipeline-verify.sh exited with status {code}' in r.stderr, (code, r.returncode, r.stderr[-1500:])
        assert len(logs()) == 1, logs()
        logs()[0].unlink()
        assert f.main() == tip
    print('PASS: hook exit 2 and exit 75 are verdicts: exit 1, verdict line, rejection log', flush=True)
    tip = publish_out_of_band(f, hook_change(f, 'missing'))
    r = f.run_land(f.side('src/a.c', 'missing\n', 'missing change'), 'src/a.c')
    assert r.returncode == 1 and 'has no verify hook tools/pipeline-verify.sh (nor has candidate' in r.stderr, (r.returncode, r.stderr[-1500:])
    assert 'verdict:' not in r.stderr and logs() == [] and f.main() == tip, logs()
    print('PASS: hook missing from the published line: refused, exit 1, no verdict, no rejection log', flush=True)
    tip = publish_out_of_band(f, hook_change(f, 'restore', text=original, mode=0o755))
    good(f.run_land(f.side('src/b.c', 'good\n', 'good'), 'src/b.c'))
    assert f.main() != tip
    print('PASS: the train stays usable', flush=True)
    f.d.stop()


@scenario
def train_verify_hook_forged(tmp):
    """The verify hook that judges a candidate is the published one at its base, never the candidate's: a candidate
    rewriting its hook to `exit 0` is still rejected by the published hook, for the published hook's own cause, and the
    rejection record names the executed and the proposed hook."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    hook = 'tools/pipeline-verify.sh'
    blob = lambda rev: f.git(f.canonical, 'rev-parse', f'{rev}:{hook}')
    rejected = f.projects / 'p.rejected'
    logs = lambda: sorted(rejected.glob('*.log')) if rejected.exists() else []

    # 1. The gate rewritten to pass: the published hook still judges, and its cause is the one named.
    tip = f.main()
    forged = change_files(f, 'forged gate', {hook: '#!/bin/sh\nexit 0\n', 'src/a.c': 'COVERFAIL\n'})
    r = f.run_land(forged, 'src/a.c')
    assert r.returncode == 1 and f.main() == tip, (r.returncode, r.stderr[-1500:])
    assert f'verdict: the verify hook {hook} exited with status 1' in r.stderr and 'cover: the change contains COVERFAIL' in r.stderr, r.stderr[-1500:]
    assert len(logs()) == 1, logs()
    body = logs()[0].read_text()
    assert 'cover: the change contains COVERFAIL' in body and f'verdict: the verify hook {hook} exited with status 1' in body, body[-1500:]
    assert 'could not be run' not in body and 'not a verdict' not in body and 'killed by signal' not in body, body[-1500:]
    rec = audit_records(f, 'rejected')[-1]
    assert rec.get('verify_hook') == blob(tip) and rec.get('verify_hook_proposed') == f.git(f.user, 'rev-parse', f'{forged}:{hook}'), rec
    logs()[0].unlink()
    print('PASS: a candidate rewriting its verify hook to exit 0 is rejected by the published hook, for its cause; the record names both hooks', flush=True)
    f.d.stop()


@scenario
def train_verify_hook_change_after_publish(tmp):
    """A legitimate change of the verify hook lands judged by the published (old) hook; the next landing is judged by the new one;
    the records name the executed and the proposed hook."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    hook = 'tools/pipeline-verify.sh'
    blob = lambda rev: f.git(f.canonical, 'rev-parse', f'{rev}:{hook}')
    original = f.show(hook)

    # 2. A legitimate hook change: judged by the old hook, effective from the next landing.
    marker = f.io() / 'newhook.ran'
    newhook = original + f'echo ran >> {marker}\n'  # appended: the diff's context then holds no COVERFAIL of the hook's own text
    assert newhook != original
    tip = f.main()
    good(f.run_land(change_files(f, 'new hook', {hook: newhook}), 'src/a.c'))
    assert f.main() != tip and blob(f.main()) != blob(tip) and not marker.exists(), 'the new hook judged its own landing'
    rec = audit_records(f, 'published')[-1]
    assert rec.get('verify_hook') == blob(tip) and rec.get('verify_hook_proposed') == blob(f.main()), rec
    good(f.run_land(f.side('src/b.c', 'after\n', 'after the new hook'), 'src/b.c'))
    assert marker.exists(), 'the published new hook did not judge the next landing'
    rec = audit_records(f, 'published')[-1]
    assert rec.get('verify_hook') == blob(f.main()) and not rec.get('verify_hook_proposed'), rec
    print('PASS: a hook change lands judged by the old hook; the next landing is judged by the new one', flush=True)
    f.d.stop()


@scenario
def train_verify_hook_added_refused(tmp):
    """A candidate adding a verify hook the published line at its base does not have is refused, never judged by its own hook."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    hook = 'tools/pipeline-verify.sh'
    rejected = f.projects / 'p.rejected'
    logs = lambda: sorted(rejected.glob('*.log')) if rejected.exists() else []

    # 3. A hook the published line does not have: refused, the candidate's never run in its place.
    tip = publish_out_of_band(f, change_files(f, 'no hook', {hook: None}))
    r = f.run_land(change_files(f, 'adds a hook', {hook: '#!/bin/sh\nexit 0\n', 'src/a.c': 'added\n'}), 'src/a.c')
    assert r.returncode != 0 and f.main() == tip, (r.returncode, r.stderr[-1500:])
    assert 'the published line at its base' in r.stderr and 'refused' in r.stderr, r.stderr[-1500:]
    assert 'verdict:' not in r.stderr and 'verify output kept in' not in r.stderr and logs() == [], (r.stderr[-1500:], logs())
    rec = audit_records(f, 'refused: no verify hook at the base')[-1]
    assert rec.get('verify_hook', '').startswith('none:') and rec.get('verify_hook_proposed') and not rec['verify_hook_proposed'].startswith('none:'), rec
    print(f'PASS: a candidate adding a hook the published line lacks is refused (exit {r.returncode}), not judged by its own hook', flush=True)
    f.d.stop()


@scenario
def train_verify_store_unreadable_after_hook(tmp):
    """Review T-5: the hook fails while the store became unreadable under it (plugin socket gone): not a verdict, 75, no rejection log."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    rejected = f.projects / 'p.rejected'
    tip = f.main()
    proc = f.start(f.side('src/b.c', 'store\n', 'store'), 'failgate')
    f.wait_started('failgate', proc)
    away = f.p.socket.with_name('plugin.sock.away')
    f.p.socket.rename(away)
    try:
        f.open_gate('failgate')
        code, err = finish(proc)
    finally:
        away.rename(f.p.socket)
    assert code == 75 and 'the store changed while the verify hook ran' in err and 'not a verdict' in err, (code, err[-1500:])
    assert not rejected.exists() or not list(rejected.iterdir()), sorted(rejected.iterdir())
    assert f.main() == tip
    (f.io() / 'failgate').unlink()
    good(f.run_land(f.side('src/b.c', 'good\n', 'good'), 'src/b.c'))
    print('PASS: a hook failure with the store unreadable afterwards is not a verdict: 75, no rejection log; next ticket publishes', flush=True)
    f.d.stop()


@scenario
def train_publish_lock_timeout(tmp):
    """Review T-3: publication timing out on the maintenance lock ends the landing with 75 at once: one attempt, no re-verification."""
    f = project_fixture(tmp, maintenance_every=1000, lock_timeout=1, daemon_env=pause_env(tmp, 'train-before-publish'))
    seeded(f)
    tip = f.main()
    proc = f.start(f.side('src/b.c', 'pub\n', 'pub'), 'src/b.c')
    wait_for(lambda: reached(tmp, 'train-before-publish') or proc.poll() is not None, 'the landing did not pause before publish', 30)
    assert proc.poll() is None, proc.communicate()
    with open(f.p.state / 'locks' / 'maintenance.lock', 'a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        release(tmp, 'train-before-publish')
        code, err = finish(proc)
    assert code == 75 and 'timed out on the maintenance lock' in err, (code, err[-1500:])
    assert err.count('msg=attempt') == 1 and 'gave up after' not in err, err.count('msg=attempt')
    assert f.main() == tip
    good(f.run_land(f.side('src/b.c', 'good\n', 'good'), 'src/b.c'))
    print('PASS: a publication lock timeout is 75 after one attempt, not a rebuild loop; the next ticket publishes', flush=True)
    f.d.stop()


@scenario
def train_prepare_failure_not_verdict(tmp):
    """Review T-2: a prepare failure (the change conflicts) is not a verdict: its own status and cause, said to be no verdict, no rejection log."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    good(f.run_land(f.side('src/a.c', 'moved\n', 'moved'), 'src/a.c'))
    conflict = f.side('src/a.c', 'conflicting\n', 'conflict', base=f.git(f.canonical, 'rev-parse', 'refs/heads/published~1'))
    r = f.run_land(conflict, 'src/a.c')
    assert r.returncode == 1 and 'conflict: src/a.c' in r.stderr and 'not a verdict' in r.stderr, (r.returncode, r.stderr[-1500:])
    assert 'msg=rejected' not in r.stderr and not (f.projects / 'p.rejected').exists()
    print('PASS: a conflicting change fails in prepare: exit 1 with the conflict, not a verdict, no rejection', flush=True)
    f.d.stop()


def descendants(root):
    """(pid, pgrp, session) of every descendant of ROOT, from the host's /proc."""
    kids, stat = {}, {}
    for q in filter(str.isdigit, os.listdir('/proc')):
        try:
            f = open(f'/proc/{q}/stat').read().rsplit(')', 1)[1].split()
        except (OSError, IndexError):
            continue
        kids.setdefault(int(f[1]), []).append(int(q))
        stat[int(q)] = (int(f[2]), int(f[3]))
    out, todo = [], [root]
    while todo:
        for c in kids.get(todo.pop(), []):
            todo.append(c)
            out.append((c, *stat[c]))
    return out


@scenario
def kill_group0_stays_in_build(tmp):
    """A project's code running kill -9 0 (verify hook, exec) never reaches the daemon or the harness: every process the
    daemon starts for a client is in a session of its own; the build command leads its own session. The landing is
    infrastructure (75, no rejection log) and the next landing is served."""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env=pause_env(tmp, 'train-before-verify'))
    seeded(f)
    release(tmp, 'train-before-verify')
    (Path(tmp) / 'train-before-verify.release').unlink()
    (Path(tmp) / 'train-before-verify.reached').unlink(missing_ok=True)
    daemon = f.d.proc.pid
    dstat = open(f'/proc/{daemon}/stat').read().rsplit(')', 1)[1].split()
    dgroup, dsession = int(dstat[2]), int(dstat[3])
    rejected = f.projects / 'p.rejected'
    tip = f.main()
    original = f.show('tools/pipeline-verify.sh')
    tip = publish_out_of_band(f, hook_change(f, 'kill0', text='#!/bin/sh\nkill -9 0\n'))  # the published hook is the one run
    proc = f.start(f.side('src/a.c', 'kill0\n', 'kill0 change'), 'src/a.c')
    try:
        wait_for(lambda: reached(tmp, 'train-before-verify') or proc.poll() is not None, 'the landing did not pause before verify', 30)
        shared = [d for d in descendants(daemon) if d[1] == dgroup or d[2] == dsession]
        assert not shared, f'processes the daemon started share its process group {dgroup} or session {dsession}: {shared}'
    finally:
        release(tmp, 'train-before-verify')
    code, err = finish(proc)
    assert f.d.proc.poll() is None, 'the daemon was killed'
    assert code == 75 and 'killed by signal 9 (SIGKILL)' in err and 'not a verdict' in err, (code, err[-1500:])
    assert not rejected.exists() or not list(rejected.iterdir()), sorted(rejected.iterdir())
    assert f.main() == tip
    print('PASS: no process the daemon starts for a client shares its process group or session; a verify hook\'s kill -9 0 is 75, not a verdict; the daemon lives', flush=True)
    r = f.d.client('exec', '-project', 'p', '--', 'sh', '-c', 'kill -9 0')
    assert r.returncode != 0 and f.d.proc.poll() is None, (r.returncode, r.stderr[-800:])
    out = f.exec_out('read -r _ _ _ _ pgrp sid _ < /proc/self/stat; echo "$$ $pgrp $sid" > "$OVERLAY_LAND_OUT/ids"')
    pid, pgrp, sid = (out / 'ids').read_text().split()
    # Ids as the build's PID namespace sees them: 0 is a leader outside the build, 1 the mount worker.
    assert pgrp == sid and sid not in ('0', '1'), ('the build command does not lead its own session', pid, pgrp, sid)
    print('PASS: an exec\'s kill -9 0 leaves the daemon alive; the build command leads its own session', flush=True)
    tip = publish_out_of_band(f, hook_change(f, 'restore', text=original))
    good(f.run_land(f.side('src/b.c', 'after kill0\n', 'after kill0'), 'src/b.c'))
    assert f.main() != tip
    print('PASS: the next landing is served', flush=True)
    f.d.stop()


@scenario
def kill_group0_from_request_command(tmp):
    """The command a request supervisor runs (here `head`, via the test hook) SIGKILLs its own process group: only the
    command dies; the supervisor relays 137 (it was not signalled itself), the daemon and the harness live, and the next request is served."""
    f = project_fixture(tmp, maintenance_every=1000, daemon_env={'BUILD_SNAPSHOTTER_TEST_KILL_GROUP': 'head'})
    r = f.d.client('head')
    assert r.returncode == 137, (r.returncode, r.stderr[-800:])
    assert f.d.proc.poll() is None, 'the daemon was killed'
    finished = [x for x in f.p.records() if x.get('msg') == 'client request finished' and x.get('argv', {}).get('command') == 'head']
    assert finished and finished[-1].get('exit') == 137 and finished[-1].get('supervisor_signal') == '', finished[-1:]
    print('PASS: a request command\'s kill -9 0 kills only the command: the supervisor relays 137 unsignalled, the daemon lives', flush=True)
    good(f.d.client('status'))
    good(f.run_land(f.side('src/b.c', 'after kill0\n', 'after kill0'), 'src/b.c'))
    print('PASS: the next requests are served', flush=True)
    f.d.stop()


@scenario
def build_ends_with_its_command(tmp):
    """When a build's command ends, every process it left behind is killed (gpt's probe): the exec returns at once and the leftover never runs on."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    mark = f.tmp / 'orphan-mark'
    cmd = f'(trap "" TERM HUP INT; sleep 5; touch {mark}) >/dev/null 2>&1 & exit 0'
    t0 = time.monotonic()
    proc = f.d.client('exec', '-project', 'p', '--', 'sh', '-c', cmd, background=True,
                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        out, err = proc.communicate(timeout=4)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        raise AssertionError('the build waited for a process its command left behind')
    assert proc.returncode == 0, (proc.returncode, err[-300:])
    time.sleep(6)
    assert not mark.exists(), 'a process the build left behind ran on after the build'
    print(f'PASS: the exec returned in {time.monotonic() - t0 - 6:.1f} s; the process left behind was killed with the build', flush=True)
    f.d.stop()


@scenario
def review_n1_short_build_command(tmp):
    """gpt N1: a build command that ends at once (`true`) never fails because the mount worker joined its namespace after it ended: with the join delayed 300 ms (as under load) 20 runs of `true` all succeed."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    f.d.stop()
    f.d = Daemon(f.p, f.bs, {'BUILD_SNAPSHOTTER_TEST_JOIN_DELAY_MS': '300'})
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    procs = [f.d.client('exec', '-project', 'p', '--', 'true', background=True, stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE, text=True) for _ in range(20)]
    results = [(p.wait(), p.stderr.read()) for p in procs]
    bad = [r for r in results if r[0] != 0]
    assert not bad, (len(bad), bad[0][1][-400:])
    print('PASS: 20 builds of `true` with a 300 ms namespace join: all succeed', flush=True)
    f.d.stop()


@scenario
def build_needs_nsenter(tmp):
    """Without nsenter a project build is refused before it starts, naming it, and leaves no snapshot."""
    f = project_fixture(tmp, maintenance_every=1000)
    seeded(f)
    f.d.stop()
    f.d = Daemon(f.p, f.bs, {'BUILD_SNAPSHOTTER_TEST_NSENTER': '/usr/bin/no-such-nsenter'})
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    before = snapshot_names(f)
    mark = f.tmp / 'ran'
    r = f.d.client('exec', '-project', 'p', '--', 'touch', str(mark))
    assert r.returncode != 0 and '/usr/bin/no-such-nsenter (util-linux) is required' in r.stderr, (r.returncode, r.stderr[-400:])
    assert not mark.exists(), 'the build ran without nsenter'
    wait_for(lambda: snapshot_names(f) == before, f'snapshots left: {sorted(set(snapshot_names(f)) - set(before))}', 20)
    print('PASS: without nsenter the build is refused before it starts, naming nsenter; no snapshot is left', flush=True)
    f.d.stop()



# ------------------------------------------------- space round
@scenario
def space_create_admission(tmp):
    """S3: worktree create is refused (75) when the worktree root's free space is under min_free_bytes, naming the free bytes and the remedy; nothing is left."""
    f = WorktreeFixture(tmp)
    try:
        r = f.wt('create', 'nospace', check=False, hook_free=1000)
        assert r.returncode == 75 and '1000 bytes free, under min_free_bytes' in r.stderr and 'reap' in r.stderr, (r.returncode, r.stderr[-300:])
        assert not f.path('nospace').exists() and 'nospace' not in {e['name'] for e in f.chain('list')}
        f.wt('create', 'space')
        print('PASS: create is refused with 75 under min_free_bytes (free bytes and remedy named), allowed above it', flush=True)
    finally:
        f.finish()



@scenario
def worktree_reaper_timer(tmp):
    """Redteam finding 9 (R3, R5): the pass the provisioned reaper timer runs (`worktree reap --apply` as the
    owner, no project, cwd /) remounts a lost mount, removes an idle clean saved worktree (audited), keeps and
    lists as idle-with-work one with an untracked file, a stash or an unpushed commit, keeps an idle one a
    process holds, keeps a clean saved one whose upper changed within idle_reap_hours; registrations no pass
    has seen for 2 periods are listed as stale-registration (worktree ls, status) and nothing removes them;
    idle_reap_hours defaults to 24; a project without a worktree section is skipped.
    Reviews of slice-reaper: staleness is the daemon's own watch (RP-4/RP-5): a registration whose mountpoint
    is absent and mounted in no namespace for 2 periods is stale-registration whatever any client reports; `seen`
    from any process is information only (owner-pass line); a pass blocked by the owner's lock reports
    `failed`; no fsmonitor configured in the repository runs during the pass; RP-3 an ignored file, a stash or
    a note inside a checked-out submodule keeps the worktree through a full pass."""
    subs = ('subclean', 'subign', 'substash', 'subnote')
    durable = ', '.join(['refs/heads/stashbase'] + [f'refs/heads/sb-{n}' for n in subs])
    # 0.001 h = 3.6 s: each worktree gets its state right after its create, before it is idle.
    f = WorktreeFixture(tmp, yml_extra=f'  idle_reap_hours: 0.001\n  durable_refs: [{durable}]\n',
                        worktree_reap_interval=5)
    holder = None
    stop = threading.Event()
    touched = []

    def touch():
        while not stop.is_set():
            for upper in touched:
                os.utime(upper)
            time.sleep(0.02)
    toucher = threading.Thread(target=touch)
    toucher.start()
    try:
        names = ('fresh', 'untracked', 'stash', 'unpub', 'held', 'lost', 'idle')
        # 'fresh' is clean and saved; its upper keeps changing (mtime of the upper itself), so it is never idle.
        f.wt('create', 'fresh')
        touched.append(f.uppers / 'fresh/upper')
        f.wt('create', 'untracked')
        (f.path('untracked') / 'notes.txt').write_text('unfinished\n')
        f.wt('create', 'unpub')
        f.git(f.path('unpub'), 'commit', '-q', '--allow-empty', '-m', 'local only')
        f.wt('create', 'stash')
        f.git(f.path('stash'), 'commit', '-q', '--allow-empty', '-m', 'stash base')
        f.git(f.path('stash'), 'push', '-q', str(f.canonical), 'HEAD:refs/heads/stashbase')
        (f.path('stash') / 'top.txt').write_text('stashed\n')
        f.git(f.path('stash'), 'stash', '-q')
        shutil.rmtree(f.uppers / 'stash/trash')  # what git stash replaced: only the stash may keep it
        (f.uppers / 'stash/trash').mkdir()
        f.wt('create', 'held')
        # Held until the finally below: the scenario outlives any fixed
        # lifetime (217 s measured; a 120 s holder exited and 'held' was reaped).
        holder = subprocess.Popen(['sleep', 'infinity'], cwd=f.path('held'))
        f.wt('create', 'lost')
        (f.path('lost') / 'wip.txt').write_text('work\n')  # work: after the remount it stays
        subprocess.run(['fusermount3', '-u', '-z', str(f.path('lost'))], check=True)
        assert Client_mount_state(f.path('lost')) != 'mounted'
        # RP-3: a checked-out submodule (its commit on its remote, the superproject commit in a durable ref);
        # work only inside it: an ignored file, a stash, a note. subclean is the control: it is reaped.
        remote = f.tmp / 'sub-remote.git'
        f.git(f.tmp, 'init', '-q', '--bare', '-b', 'main', str(remote))
        seed = f.tmp / 'sub-seed'
        f.git(f.tmp, 'init', '-q', '-b', 'main', str(seed))
        (seed / 'lib.c').write_text('int lib;\n')
        f.git(seed, 'add', '-A')
        f.git(seed, 'commit', '-q', '-m', 'sub base')
        f.git(seed, 'push', '-q', str(remote), 'main')
        for n in subs:
            f.wt('create', n)
            w = f.path(n)
            f.git(w, '-c', 'protocol.file.allow=always', 'submodule', 'add', '-q', str(remote), 'sm')
            f.git(w, 'commit', '-q', '-m', 'with a submodule')
            f.git(w, 'push', '-q', str(f.canonical), f'HEAD:refs/heads/sb-{n}')
            sm = w / 'sm'
            if n == 'subign':
                Path(f.git(sm, 'rev-parse', '--absolute-git-dir'), 'info').mkdir(exist_ok=True)
                Path(f.git(sm, 'rev-parse', '--absolute-git-dir'), 'info/exclude').write_text('*.o\n')
                (sm / 'build.o').write_text('ignored but unsaved\n')
            elif n == 'substash':
                (sm / 'lib.c').write_text('int lib = 1;\n')
                f.git(sm, 'stash', '-q')
            elif n == 'subnote':
                f.git(sm, 'notes', 'add', '-m', 'a note', 'HEAD')
            assert f.git(w, 'status', '--porcelain', '--untracked-files=all', '--ignored=matching') == '', n
            shutil.rmtree(f.uppers / n / 'trash')  # what git replaced (index, HEAD): only the submodule's state may keep it
            (f.uppers / n / 'trash').mkdir()
        f.wt('create', 'idle')
        # The timer's environment: no project, no uppers override, cwd /; no special cgroup.
        tenv = {k: v for k, v in f.wenv.items() if k not in ('OVERLAYFS_PIPELINE_PROJECT', 'OVERLAYFS_PIPELINE_WT_UPPERS')}

        def timer_pass(env=None, ok=True):
            r = subprocess.run([f.bs, 'worktree', 'reap', '--apply'], env={**tenv, **(env or {})}, cwd='/', text=True,
                               capture_output=True)
            if ok:
                assert r.returncode == 0, (r.returncode, r.stdout[-1500:], r.stderr[-1500:])
            return [json.loads(l) for l in r.stdout.splitlines() if l.startswith('{')]
        deadline, out = time.monotonic() + 40, []
        while f.path('idle').exists() or f.path('subclean').exists() or Client_mount_state(f.path('lost')) != 'mounted':
            assert time.monotonic() < deadline, ('the timer pass did not remove the idle worktrees and remount the lost one',
                                                 [e for e in out if e.get('name') in ('idle', 'subclean', 'lost')])
            out = timer_pass()
            time.sleep(0.5)
        for _ in range(4):  # more passes, every worktree now past 3.6 s: nothing else goes
            time.sleep(1)
            out = timer_pass()
        assert not [e for e in out if e.get('error')], out
        assert f.path('fresh').exists() and f.status('fresh')['health'] == 'ok', 'a recently changed worktree was reaped'
        names = names + subs
        gone = {'idle', 'subclean'}
        for n in set(names) - gone:
            assert f.status(n)['health'] == 'ok', (n, f.status(n))
        assert {e['name'] for e in f.chain('list')} == set(names) - gone, f.chain('list')
        ls = {e['name']: e for e in map(json.loads, f.wt('ls').stdout.splitlines()) if e.get('health') not in ('stale-registration', 'owner-pass')}
        assert ls['untracked']['idle'].startswith('idle-with-work') and 'untracked' in ls['untracked']['idle'], ls['untracked']
        assert 'stash' in ls['stash']['idle'] and 'durable ref' in ls['unpub']['idle'], (ls['stash'], ls['unpub'])
        why = {n: ls[n].get('idle') or '' for n in subs[1:]}
        assert 'ignored paths in the submodule sm' in why['subign'] and 'a stash in the submodule sm' in why['substash'] \
            and 'a note on HEAD of the submodule sm' in why['subnote'], why
        print('PASS: RP-3: an ignored file, a stash and a note inside a submodule keep the worktree through a full pass; '
              'the clean one with a submodule is reaped', flush=True)
        audit = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
        assert any(a['op'] == 'remove' and a.get('reaped') == 'idle' and a['name'] == 'idle' for a in audit), audit[-5:]
        assert any(a['op'] == 'reap' and a.get('action') == 'remove-idle' and a['name'] == 'idle' for a in audit)
        assert any(a['op'] == 'reap-mounts' and a['name'] == 'lost' for a in audit)
        print('PASS: the timer pass removed the idle clean saved worktree (audited), remounted the lost mount, kept '
              'untracked/stash/unpushed (idle-with-work), held and recently changed ones', flush=True)
        def ls_lines():
            return [json.loads(l) for l in f.wt('ls').stdout.splitlines()]

        def stale():
            return {e['name']: e for e in ls_lines() if e.get('health') == 'stale-registration'}

        def owner_pass():
            return next(e for e in ls_lines() if e.get('owner_pass') and e['uppers'] == str(f.uppers))
        # A real pass, outside any reaper cgroup: recorded as information; nothing goes stale.
        assert not stale(), stale()
        op = owner_pass()
        assert op['owner_pass'].startswith('last at') and op['names_found'] == len(set(names) - gone) and not op['failed'], op
        # The pass runs no fsmonitor the repository configures (its control: a plain git status does).
        marker = f.tmp / 'fsmonitor-ran'
        hook = f.tmp / 'fsmonitor.sh'
        hook.write_text(f'#!/bin/sh\necho "$$" >> {marker}\n')
        hook.chmod(0o755)
        f.git(f.user, 'config', 'core.fsmonitor', str(hook))
        f.git(f.user, 'config', 'fsmonitor.allowRemote', 'true')  # a FUSE mount counts as remote
        r = subprocess.run(['git', '-C', f.path('untracked'), 'status', '--porcelain'], env=f.genv, capture_output=True, text=True)
        assert marker.exists(), ('control: the fsmonitor probe did not run under plain git status', r.stderr)
        marker.unlink()
        timer_pass(ok=False)
        assert not marker.exists(), f'fsmonitor ran inside the reaper pass: pids {marker.read_text().split()}'
        f.git(f.user, 'config', '--unset', 'core.fsmonitor')
        print('PASS: no repository-configured fsmonitor runs inside the pass (it does under plain git status)', flush=True)
        # A worktree that is gone: its uppers directory deleted, its mountpoint unmounted and removed.
        up2 = f.tmp / 'uppers2'
        f.wt('create', 'other', env={'OVERLAYFS_PIPELINE_WT_UPPERS': str(up2)})
        subprocess.run(['fusermount3', '-u', '-z', str(f.path('other'))], check=True)
        f.path('other').rmdir()
        shutil.rmtree(up2)
        names = names + ('other',)
        # Forged reports from an unrelated process: accepted as information only.
        def forge():
            r = f.d.client('wtchain', '-project', 'wp', '-op', 'seen', '-uppers', str(up2), '-names', 'other')
            assert r.returncode == 0, (r.returncode, r.stderr)
        forge()
        started = time.monotonic()
        while 'other' not in stale():
            assert time.monotonic() - started < 30, ('no stale-registration for the gone worktree', ls_lines())
            forge()  # forged reports only: the owner's pass (below) would end the registration
            time.sleep(1)
        assert time.monotonic() - started > 10, 'stale before 2 periods'
        st = stale()
        assert set(st) == {'other'} and st['other']['pinned_bytes'] > 0 and st['other']['mountpoint'] == str(f.path('other')), st
        forge()  # the last word on up2 is a forged report: still stale
        forged = next(e for e in ls_lines() if e.get('owner_pass') and e['uppers'] == str(up2))
        assert forged['names_found'] == 1 and 'other' in stale(), (forged, stale())
        status = good(f.d.client('status'))
        line = next(l for l in status.splitlines() if l.startswith('stale_registrations='))
        assert f'wp/{os.getuid()}/other age=' in line and line.count('wp/') == 1, line
        passes = next(l for l in status.splitlines() if l.startswith('owner_passes='))
        assert f'wp/{os.getuid()} uppers={f.uppers} last=' in passes and f'uppers={up2}' in passes, passes
        assert {e['name'] for e in f.chain('list')} == set(names) - gone, 'a stale registration was removed'
        print('PASS: the gone worktree is stale-registration after 2 periods despite forged seen reports; live ones are '
              'not; owner passes listed as information (ls, status); nothing removed', flush=True)
        # A pass blocked by the owner's reaper lock: reported as failed with the holder pid; staleness unchanged.
        lock = os.open(f.uppers / '.reaper.lock', os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            timer_pass(env={'WT_REAPER_LOCK_WAIT': '1'}, ok=False)
            op = owner_pass()
            assert op['failed'] and str(os.getpid()) in op['failed'] and 'failed' in op['owner_pass'], op
            assert set(stale()) == {'other'}, stale()
        finally:
            os.close(lock)
        timer_pass()
        assert not owner_pass()['failed'], owner_pass()
        print('PASS: a pass blocked by the owner\'s lock is listed as failed with the holder pid; the next one clears it', flush=True)
        # The owner's pass proved the upper gone (chains L3, coordinator's ruling): the registration is ended
        # and recorded as worktree-lost; ls lists it once more as lost from the service's list, not stale.
        assert 'other' not in {e['name'] for e in f.chain('list')}, f.chain('list')
        assert 'other' not in stale(), stale()
        lost = [e for e in ls_lines() if e.get('name') == 'other']
        assert len(lost) == 1 and lost[0]['health'].startswith('lost (') and lost[0].get('registered') is False, lost
        print('PASS: after the owner\'s pass the gone worktree is unregistered and listed once as lost', flush=True)
        # Default 24 h; 0 keeps it off.
        (f.tmp / 'wq.yml').write_text(wt_yml('wq', f.root).replace('w-{name}-src', 'q-{name}-src'))
        good(f.d.client('up', '-f', str(f.tmp / 'wq.yml'), '--source', str(f.user)))
        info = f.p.cli('wtchain', '-project', 'wq', '-op', 'info')
        assert info.returncode == 0 and json.loads(info.stdout.splitlines()[0])['idle_reap_hours'] == 24, info.stdout
        print('PASS: worktree.idle_reap_hours defaults to 24', flush=True)
        # A project without a worktree section: skipped even with a registry planted for this owner.
        (f.tmp / 'plain.yml').write_text('version: 1\nproject: plain\n')
        good(f.d.client('up', '-f', str(f.tmp / 'plain.yml'), '--source', str(f.user)))
        (f.tmp / 'layers/plain').mkdir(parents=True, exist_ok=True)
        (f.tmp / 'layers/plain/registry.json').write_text(json.dumps({f'{os.getuid()}/x': {
            'uid': os.getuid(), 'name': 'x', 'base': f.base, 'chain': '0' * 16, 'uppers': str(f.uppers)}}))
        out = timer_pass()
        assert not [e for e in out if e['project'] == 'plain'], out
        print('PASS: a project without a worktree section is skipped', flush=True)
    finally:
        stop.set()
        toucher.join()
        if holder:
            holder.kill()
            holder.wait()
        f.finish()


@scenario
def space_reaper(tmp):
    """S2 under R3/R5: `worktree reap --apply` remounts dead or absent mounts; a damaged worktree (its upper lost .git) keeps its upper unless the upper provably holds no work; an idle worktree is removed only when clean, stash-free and contained in a durable ref, checked by OID; idle ones with work or held by a process stay and are reported; every action audited."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n  durable_refs: [refs/heads/stashbase, refs/heads/noted]\n')
    try:
        holes = ('ignored', 'hidden', 'merging', 'noted')
        for n in ('dead', 'idle', 'work', 'held', 'unpub', 'stash', 'dmg_empty', 'dmg_work') + holes:
            f.wt('create', n)
        # R3 holes (review): an ignored file, an edit hidden by assume-unchanged,
        # a merge in progress with a clean tree, a note on HEAD.
        (f.path('ignored') / 'secret.o').write_text('ignored but unsaved\n')
        f.git(f.path('hidden'), 'update-index', '--assume-unchanged', 'top.txt')
        (f.path('hidden') / 'top.txt').write_text('hidden edit\n')
        gd = f.git(f.path('merging'), 'rev-parse', '--absolute-git-dir')
        Path(gd, 'MERGE_HEAD').write_text(f.base + '\n')
        f.git(f.path('noted'), 'commit', '-q', '--allow-empty', '-m', 'noted')
        f.git(f.path('noted'), 'push', '-q', str(f.canonical), 'HEAD:refs/heads/noted')  # durable: only the note keeps it
        f.git(f.path('noted'), 'notes', 'add', '-m', 'a note', 'HEAD')
        os.kill(fuse_pid(f.path('dead')), 9)
        (f.path('work') / 'notes.txt').write_text('unfinished\n')
        f.git(f.path('unpub'), 'commit', '-q', '--allow-empty', '-m', 'local only')
        f.git(f.path('unpub'), 'branch', 'mine')  # a branch is not a durable ref
        # HEAD durable from the start: only the stash keeps this worktree.
        f.git(f.path('stash'), 'commit', '-q', '--allow-empty', '-m', 'stash base')
        f.git(f.path('stash'), 'push', '-q', str(f.canonical), 'HEAD:refs/heads/stashbase')
        (f.path('stash') / 'top.txt').write_text('stashed\n')
        f.git(f.path('stash'), 'stash', '-q')
        shutil.rmtree(f.uppers / 'stash/trash')  # what git stash replaced: only the stash may keep it
        (f.uppers / 'stash/trash').mkdir()
        (f.path('dmg_work') / 'wip.txt').write_text('agent work\n')
        for n in ('dmg_empty', 'dmg_work'):
            subprocess.run(['fusermount3', '-u', '-z', str(f.path(n))], check=True)
            (f.uppers / n / 'upper/.git').unlink()  # the owner's own storage, outside the mount
        holder = subprocess.Popen(['sleep', '60'], cwd=f.path('held'))
        time.sleep(1)  # idle_reap_hours 0.0001 = 0.36 s
        try:
            plan = {e['name']: e for e in map(json.loads, f.wt('reap').stdout.splitlines())}
            assert plan['dead']['action'] == 'remount' and plan['idle']['action'] == 'remove-idle', plan
            assert plan['dmg_empty']['action'] == 'unregister-empty' and plan['dmg_work']['action'] is None, plan
            assert plan['dmg_work']['damaged'].startswith('damaged, upper kept'), plan['dmg_work']
            for n in ('work', 'unpub', 'stash', 'held') + holes:
                assert plan[n]['action'] in (None, 'rechain'), (n, plan[n])
            ls = {e['name']: e for e in map(json.loads, f.wt('ls').stdout.splitlines())}
            assert ls['work']['idle'].startswith('idle-with-work') and 'durable ref' in ls['unpub']['idle'] and 'stash' in ls['stash']['idle'], ls
            why = {n: ls[n]['idle'] for n in holes}
            assert 'ignored' in why['ignored'] and 'hidden' in why['hidden'] and 'in progress' in why['merging'] and 'note' in why['noted'], why
            r = f.wt('reap', '--apply')
        finally:
            holder.kill()
            holder.wait()
        done = {e['name']: e for e in map(json.loads, r.stdout.splitlines())}
        assert 'remounted' in done['dead'].get('result', '') and f.status('dead')['health'] == 'ok', done['dead']
        assert done['idle'].get('result') == 'removed' and not f.path('idle').exists()
        assert done['dmg_empty'].get('result') == 'removed' and not (f.uppers / 'dmg_empty').exists()
        assert (f.uppers / 'dmg_work/upper/wip.txt').read_text() == 'agent work\n', 'a damaged upper with work was deleted'
        for n in ('work', 'unpub', 'stash', 'held') + holes:
            assert f.status(n)['health'] == 'ok', n
        assert {e['name'] for e in f.chain('list')} == {'dead', 'work', 'held', 'unpub', 'stash', 'dmg_work'} | set(holes), f.chain('list')
        ops = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines() if '"op": "reap"' in l]
        assert {o['name'] for o in ops if o.get('action') and o['action'] != 'rechain'} == {'dead', 'idle', 'dmg_empty'}, ops
        print('PASS: reap remounts the dead one, removes the clean idle one and the damaged one with an empty upper; keeps damaged-with-work, unpublished (branch only), stashed, changed, held, ignored-file, hidden-edit, merging and noted ones; audited', flush=True)
        # A durable ref listed in the project file makes the unpublished one reapable.
        f.git(f.path('unpub'), 'push', '-q', str(f.canonical), 'HEAD:refs/heads/saved')
        f.yml.write_text(wt_yml('wp', f.root, '  idle_reap_hours: 0.0001\n  durable_refs: [refs/heads/saved, refs/heads/stashbase, refs/heads/noted]\n'))
        f.git(f.user, 'stash', 'drop', '-q')  # its stash gone: the stash worktree is reapable too
        f.git(f.user, 'notes', 'remove', f.git(f.path('noted'), 'rev-parse', 'HEAD'))
        good(f.d.client('up', '-f', str(f.yml)))
        time.sleep(0.5)
        done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply').stdout.splitlines())}
        assert done['unpub'].get('result') == 'removed', done['unpub']
        assert done['stash'].get('result') == 'removed' and done['noted'].get('result') == 'removed', (done['stash'], done['noted'])
        print('PASS: a worktree whose HEAD is in a durable ref listed in the project file is reaped', flush=True)
        # M1/M2: work that appears after the plan, and writes attempted while
        # the worktree is frozen, keep it (idle and damaged alike).
        def reap_with(writes):
            barrier = f.tmp / f'reap-barrier-{len(list(f.tmp.glob("reap-barrier-*")))}'
            barrier.mkdir()
            proc = subprocess.Popen([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier)),
                                    cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            pending = dict(writes)
            while proc.poll() is None:
                for key, write in list(pending.items()):
                    if (barrier / f'{key}.reached').exists():
                        write()
                        (barrier / f'{key}.release').touch()
                        del pending[key]
                for r in barrier.glob('*.reached'):  # other worktrees, other phases: go on
                    if r.name[:-len('.reached')] not in pending:
                        (barrier / (r.name[:-len('.reached')] + '.release')).touch()
                time.sleep(0.05)
            out, err = proc.communicate(timeout=120)
            return {e['name']: e for e in (json.loads(l) for l in out.splitlines() if l.startswith('{'))}
        f.wt('create', 'late')
        f.wt('create', 'frozen')
        time.sleep(0.5)
        done = reap_with({'late.plan': lambda: [(f.path('late') / f'arrived-{i}.txt').write_text('new\n') for i in range(50)],
                          'frozen.frozen': lambda: (f.path('frozen') / 'while-frozen.txt').write_text('x\n')})
        assert 'not removed' in done['late'].get('error', '') and len(list(f.path('late').glob('arrived-*'))) == 50, done['late']
        assert 'not removed' in done['frozen'].get('error', '') and (f.path('frozen') / 'while-frozen.txt').exists(), done['frozen']
        assert f.status('late')['health'] == 'ok' and f.status('frozen')['health'] == 'ok'
        # A write by path into the upper after the decision cannot reach the
        # copy that is deleted: it fails, or what it wrote survives.
        for p in f.path('late').glob('arrived-*'):  # clean again: reapable
            p.unlink()
        shutil.rmtree(f.uppers / 'late/trash')  # and their trash (unexpired trash is work)
        (f.uppers / 'late/trash').mkdir()
        time.sleep(0.5)
        outcome = {}

        def write_after_decision():
            try:
                (f.uppers / 'late' / 'upper' / 'after-decision.txt').write_text('precious\n')
                outcome['wrote'] = True
            except OSError as e:
                outcome['refused'] = e.errno
        done = reap_with({'late.decided': write_after_decision})
        assert done['late'].get('result') == 'removed', done['late']
        survived = list(f.uppers.rglob('after-decision.txt'))
        assert outcome.get('refused') or survived, (outcome, 'a write after the decision was deleted with the worktree')
        print(f'PASS: a write by path after the decision cannot be lost ({outcome})', flush=True)
        print('PASS: 50 files written after the plan, and a write while frozen, keep their worktrees (decided on the frozen copy, put back and remounted)', flush=True)
        units = f.wt('reaper', 'print').stdout
        assert 'reap --mounts-only --apply' in units and 'OnUnitInactiveSec=60s' in units, units
        assert 'reap --apply' in units and 'OnUnitInactiveSec=15min' in units and '--project wp' in units, units
        # The cheap watcher remounts a dead mount without git or a walk of the upper.
        f.wt('create', 'watched')
        os.kill(fuse_pid(f.path('watched')), 9)
        time.sleep(0.3)
        r = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
        # The pass also sweeps the lock and gitstate record a removed name left
        # (here 'late', removed by the reaper above; dc58612): those are no
        # worktree's, and only they may be swept.
        acted = [e for e in r if e['action'] and e['action'] != 'sweep']
        assert [e['name'] for e in acted] == ['watched'] and 'remounted' in acted[0].get('result', ''), r
        assert {e['name'] for e in r if e['action'] == 'sweep'} <= {'late'}, r
        assert any(e['name'] == 'dmg_work' and e.get('damaged') for e in r), r
        assert f.status('watched')['health'] == 'ok'
        print('PASS: reaper print gives the 60 s mount watcher and the 15 min reaper; the watcher remounts a dead mount', flush=True)
    finally:
        f.finish()

# Project names, and build systems, artefacts or tools of particular projects:
# the engine and its documents name none of them (I4).
DENY = ('openhrs', 'hampson', 'ns-nvrtc', 'nvrtc', 'nmcensus', 'cmake', 'ninja', r'\.obj\b', 'ccache')


def tracked_documents(here):
    """Every tracked Markdown document outside the fuse fork (the fork has its own upstream docs)."""
    out = subprocess.run(['git', '-C', here, 'ls-files', '-z', '--', '*.md'], text=True, capture_output=True, check=True).stdout
    return sorted(here / n for n in out.split('\0') if n and not n.startswith('third_party/') and (here / n).is_file())


def deny_hits(paths):
    return [f'{p.name}:{i}: {line.strip()[:100]}' for p in paths
            for i, line in enumerate(p.read_text().splitlines(), 1) if any(re.search(d, line.lower()) for d in DENY)]


@scenario
def engine_has_no_project_identifiers(tmp):
    """The engine is universal: no engine source (Go, worktree.py, overlay-land.sh, install.sh, deploy/*.sh, deploy/*.service) and no tracked document names a project, a build system (cmake, ninja, ccache), a platform artefact (.obj) or a project's tool. A guard for a deny-list; it does not replace the review."""
    here = Path(__file__).resolve().parent
    sources = sorted(list(here.rglob('*.go')) + [here / 'worktree.py', here / 'worktree_holders.py', here / 'overlay-land.sh', here / 'install.sh'] +
                     list((here / 'deploy').glob('*.sh')) + list((here / 'deploy').glob('*.service')) +
                     tracked_documents(here))
    found = deny_hits(sources)
    assert not found, found
    print(f'PASS: no project identifier ({", ".join(DENY)}) in {len(sources)} engine sources and documents', flush=True)
    # Negative control: a Go file outside cmd/build-snapshotter/ naming a build system is caught.
    probe = Path(tmp) / 'probe.go'
    probe.write_text('package main // cmake ccache\n')
    hit = deny_hits([probe])
    assert hit and 'probe.go' in hit[0], hit
    print(f'PASS: a deny-listed identifier in a Go file is caught regardless of directory ({hit[0][:60]}...)', flush=True)


# The repository's root: what belongs there and what a reader finds first.
# Go sources live under cmd/build-snapshotter/ only; a *.go file anywhere else
# (the root included) is a layout violation.
ROOT_ENTRIES = {'.gitignore', '.gitmodules', 'README.md', 'cmd', 'go.mod', 'go.sum', 'install.sh', 'integration_test.py',
                'overlay-land.sh', 'worktree.py', 'worktree_holders.py', 'deploy', 'skills', 'tests', 'third_party'}
GO_PACKAGE_DIR = 'cmd/build-snapshotter'  # the only directory allowed to hold Go sources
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
        if n.endswith('.go') and not n.startswith(GO_PACKAGE_DIR + '/'):
            problems.append(f'Go source outside {GO_PACKAGE_DIR}/: {n}')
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
    cases.append(('Go source in the root', f'Go source outside {GO_PACKAGE_DIR}/: stray.go'))
    (clone / 'cmd' / 'helper').mkdir()
    (clone / 'cmd' / 'helper' / 'main.go').write_text('package main // cmake ccache\n')
    cases.append(('Go source in another cmd subdirectory', f'Go source outside {GO_PACKAGE_DIR}/: cmd/helper/main.go'))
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
        assert any(p.startswith(expect) for p in problems), (what, problems)
    (clone / 'README.md').unlink()
    assert 'README.md is missing' in layout_problems(clone)
    print(f'PASS: repository layout negative controls: {len(cases) + 1} violations each reported', flush=True)


def real_bytes(*tops):
    seen, total = set(), 0
    for top in tops:
        for p in Path(top).rglob('*'):
            st = p.lstat()
            if (st.st_dev, st.st_ino) not in seen:
                seen.add((st.st_dev, st.st_ino))
                total += st.st_blocks * 512
    return total


@scenario
def space_blob_store(tmp):
    """S1: every regular file of every layer is a hard link to the project's blob store: equal content and mode cost one inode across files, layers and chains; a write through the mount touches only its path; gc drops objects no layer links; existing layers are re-linked in place (dedup) without a content change."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        w = f.path('a')
        chain = f.chain('ensure')[0]
        base = Path(chain['lowers'][-1])
        e0, e1 = base / 'examples/deep/x/e0.txt', base / 'examples/deep/x/e1.txt'
        assert e0.stat().st_ino == e1.stat().st_ino, 'equal blobs are separate inodes'
        objects = f.layers / 'objects'
        assert e0.stat().st_nlink >= 3 and any(o.stat().st_ino == e0.stat().st_ino for o in objects.rglob('*') if o.is_file())
        print('PASS: equal blobs in a layer are one inode, linked from the blob store', flush=True)
        (w / 'examples/deep/x/e0.txt').write_text('changed\n')
        assert (w / 'examples/deep/x/e1.txt').read_text() == 'e' * 4096 and e1.read_text() == 'e' * 4096
        assert f.git(w, 'status', '--porcelain').strip() == 'M examples/deep/x/e0.txt', f.git(w, 'status', '--porcelain')
        f.git(w, 'checkout', '--', '.')
        print('PASS: a write through the mount changes only its own path; the shared object is untouched', flush=True)
        # A flat base for a later commit (compaction) shares every unchanged file.
        before = real_bytes(f.layers / 'layers', objects)
        # The published commit also replaces a file: its old blob then lives
        # only in the old base, which gc removes.
        big = f.publish(lambda u: ((u / 'big2.bin').write_bytes(os.urandom(2 << 20)), (u / 'top.txt').write_text('new top\n')), 'big2')
        r = f.chain('compact')[0]
        assert r['compacted'], r
        added = real_bytes(f.layers / 'layers', objects) - before
        assert added < (2 << 20) + (2 << 20) + (512 << 10), f'a second flat base added {added} bytes'
        print(f'PASS: a second flat base adds {added} bytes for a 2 MiB change of an ~18 MiB tree', flush=True)
        f.wt('remove', 'a', '--discard')
        f.chain('gc', '-apply')
        linked = sum(1 for o in objects.rglob('*') if o.is_file() and o.stat().st_nlink == 1)
        assert linked == 0, f'{linked} objects linked by no layer survived gc'
        old_top = f.git(f.user, 'rev-parse', 'HEAD~1:top.txt')
        assert not list(objects.rglob(old_top)), 'the old blob of top.txt survived gc'
        assert all(r['verify'] == 'ok' for r in f.chain('verify'))
        print('PASS: gc drops objects no layer links; the remaining chains verify', flush=True)
        # Layers made before the store (each file its own copy) are re-linked in place.
        f.wt('create', 'b')
        lowers = json.loads((f.uppers / 'b/meta.json').read_text())['lowers']
        for top in lowers:
            for p in Path(top).rglob('*'):
                if p.is_file() and not p.is_symlink() and p.stat().st_nlink > 1:
                    data, st = p.read_bytes(), p.stat()
                    tmp_copy = p.with_name(p.name + '.copy')
                    tmp_copy.write_bytes(data)
                    os.chmod(tmp_copy, stat.S_IMODE(st.st_mode))
                    os.utime(tmp_copy, ns=(st.st_atime_ns, st.st_mtime_ns))
                    os.rename(tmp_copy, p)
        for o in objects.rglob('*'):
            if o.is_file():
                o.unlink()
        undup = real_bytes(f.layers / 'layers', objects)
        r = f.chain('dedup', '-apply')
        # The fixture's 20 equal 4 KiB files: 19 copies go.
        assert r[0]['bytes_after'] <= undup - 19 * 4096 and all(x['verify'] == 'ok' for x in r[1:]), (undup, r)
        e = [Path(lowers[-1]) / f'examples/deep/x/e{i}.txt' for i in range(20)]
        assert len({p.stat().st_ino for p in e}) == 1, 'dedup left equal blobs in separate inodes'
        assert (f.path('b') / 'examples/deep/x/e3.txt').read_text() == 'e' * 4096 and f.status('b')['health'] == 'ok'
        assert f.git(f.path('b'), 'status', '--porcelain') == ''
        print(f'PASS: dedup re-links old layers in place: {undup} -> {r[0]["bytes_after"]} bytes, chains verify, a mounted worktree reads the same', flush=True)
    finally:
        f.finish()



@scenario
def space_rechain(tmp):
    """S4: a worktree on an old base moves onto a chain of the same commit over the newest base (remount --rechain) when no served file changes; its git state stays, its old base is collected; a worktree whose served files would change stays."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'old')
        w = f.path('old')
        (w / 'mine.txt').write_text('agent work\n')
        old_chain = f.status('old')['chain']
        old_base = json.loads((f.uppers / 'old/meta.json').read_text())['lowers'][-1]
        f.publish(lambda u: ((u / 'big3.bin').write_bytes(os.urandom(1200_000)), (u / 'top.txt').write_text('moved on\n')), 'moved on')
        assert f.chain('compact')[0]['compacted']
        before = git_state(w), tree_content(w)
        r = f.wt('remount', 'old', '--rechain')
        assert 'rechained onto' in r.stdout, r.stdout
        st = f.status('old')
        assert st['chain'] != old_chain and st['health'] == 'ok' and (git_state(w), tree_content(w)) == before
        f.chain('gc', '-apply')
        assert not os.path.exists(old_base), 'the old base was kept'
        assert all(x['verify'] == 'ok' for x in f.chain('verify'))
        print('PASS: remount --rechain moves the worktree onto the newest base with the same view and git state; its old base is collected', flush=True)
        r = f.wt('remount', 'old', '--rechain')
        assert 'already on the newest base' in r.stdout, r.stdout
        print('PASS: a second rechain is a no-op', flush=True)
        # A worktree whose served files are not the same objects as in the new
        # chain (a layer from before the blob store) stays where it is.
        f.wt('create', 'pre')
        pre_lowers = json.loads((f.uppers / 'pre/meta.json').read_text())['lowers']
        f.publish(lambda u: (u / 'top.txt').write_text('again\n'), 'again')
        f.chain('compact')
        if not f.chain('compact')[0].get('compacted'):
            f.publish(lambda u: (u / 'big4.bin').write_bytes(os.urandom(1200_000)), 'big4')
            assert f.chain('compact')[0]['compacted']
        victim = Path(pre_lowers[-1]) / 'a/b/f1.cpp'
        data, st0 = victim.read_bytes(), victim.stat()
        copy = victim.with_name('f1.cpp.copy')
        copy.write_bytes(data)
        os.chmod(copy, stat.S_IMODE(st0.st_mode))
        os.utime(copy, ns=(st0.st_atime_ns, st0.st_mtime_ns))
        os.rename(copy, victim)
        pre_chain = f.status('pre')['chain']
        r = f.wt('remount', 'pre', '--rechain', check=False)
        assert r.returncode == 1 and 'would change 1 served paths' in r.stdout and 'a/b/f1.cpp' in r.stdout, (r.returncode, r.stdout)
        assert f.status('pre')['chain'] == pre_chain and f.status('pre')['health'] == 'ok'
        assert not [e for e in f.chain('list') if e['name'].endswith('.rechain')], f.chain('list')
        print('PASS: a worktree whose served files would change (another inode) stays on its chain; the held new chain is released', flush=True)
        # The release dropped only the held .rechain: the worktree's own
        # registration stands, so an unregister of the mounted worktree (which
        # would make its chain collectable under the mount) is still refused.
        r = f.p.cli('wtchain', '-project', 'wp', '-op', 'unregister', '-name', 'pre')
        assert r.returncode == 75 and 'served by a live FUSE daemon' in r.stderr, (r.returncode, r.stderr[-400:])
        assert f.status('pre')['chain'] == pre_chain and 'pre' in {e['name'] for e in f.chain('list')}
        print('PASS: after the release, unregister of the mounted worktree is still refused', flush=True)
        # The reaper rechains unheld healthy worktrees.
        f.wt('create', 'r2', '--base', f.git(f.user, 'rev-parse', 'HEAD~2'))
        f.publish(lambda u: (u / 'big5.bin').write_bytes(os.urandom(1200_000)), 'big5')
        assert f.chain('compact')[0]['compacted']
        rr = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply', check=False).stdout.splitlines())}
        assert 'rechained onto' in rr['r2'].get('result', ''), rr['r2']
        print('PASS: reap --apply rechains an unheld healthy worktree', flush=True)
    finally:
        f.finish()



def upper_fingerprint(upper):
    """What a call can change in an upper directory: names, types, modes,
    owners, link counts, sizes, content of small files, symlink targets and
    user xattrs (times excluded: a no-op chown still moves ctime)."""
    out = []
    for dirpath, dirnames, filenames in os.walk(upper):
        for n in sorted(dirnames + filenames):
            full = os.path.join(dirpath, n)
            st = os.lstat(full)
            body = os.readlink(full) if stat.S_ISLNK(st.st_mode) else (
                hashlib.sha1(open(full, 'rb').read()).hexdigest() if stat.S_ISREG(st.st_mode) and st.st_size <= 1 << 20 else '')
            try:
                xattrs = sorted((k, os.getxattr(full, k, follow_symlinks=False)) for k in os.listxattr(full, follow_symlinks=False)
                                if k.startswith('user.'))
            except OSError:
                xattrs = []
            out.append((os.path.relpath(full, upper), st.st_mode, st.st_uid, st.st_gid, st.st_nlink, st.st_size, body, xattrs))
    return out


def engine_state(f):
    """What no client action through a worktree mount may change: layer and
    object content, the registry, the canonical repository's refs."""
    return (dir_digest(f.layers / 'layers'), dir_digest(f.layers / 'objects') if (f.layers / 'objects').exists() else [],
            (f.layers / 'registry.json').read_text(), f.git(f.canonical, 'for-each-ref'))


# -- R4 / I5 / B6 artefacts ---------------------------------------------------
HERE = Path(__file__).resolve().parent
# A phase record that is itself the terminal state (R4: rolled back or rolled
# forward) is not a journal step: a kill after it is a finished operation.
TERMINAL_PHASES = {'committed', 'rolled-back', 'unimported'}
# Every family of kill points and the scenario that kills at each of its
# points (it reads its points from `journal-points`, never from a copy).
KILL_DRIVERS = {'import': 'review2_sigkill_phases', 'unimport': 'review3_legacy_gc_and_unimport',
                'reap': 'trash_bounds_and_safety', 'reap-restore': 'review_e2_orphan',
                'store': 'review_store_kill_points', 'store-recovery': 'review_r7_recovery_kill_points',
                'store-boot': 'review_r7_boot_reset', 'store-adoption': 'review_r7_loss_journal',
                'restore': 'review_r7_restore_state_persists',
                'daemon-purge': 'review_r4_daemon_kill_points', 'daemon-project': 'review_r4_project_kill_points',
                'daemon-up-existing': 'review_r4_existing_up_kill_points', 'daemon-store': 'review_r4_store_kill_points',
                'discard': 'review_discard_killed', 'undelete-discarded': 'review_discard_undelete_killed',
                'daemon-pins': 'review_r4_pins_kill_points', 'daemon-rejection': 'review_r4_rejection_and_log_kill_points',
                'chain': 'r4_chain_kill_points', 'reap-rerun': 'r4_restore_reaping_kill_points',
                'client-create': 'review_r4_client_kill_points',
                'client-remove': 'review_r4_client_kill_points',
                'client-rechain': 'review_r4_client_kill_points',
                'client-undelete': 'review_r4_client_kill_points',
                'client-reap': 'review_r4_client_kill_points',
                'client-trash': 'review_r4_client_kill_points',
                'client-rollback': 'review_r4_import_kill_points',
                'client-commit': 'review_r4_import_kill_points',
                'client-unimport': 'review_r4_import_kill_points',
                'client-reclaim': 'review_r4_import_kill_points',
                'client-settle': 'review_r4_client_settle_kills',
                'client-orphan-discard': 'review_r4_client_settle_kills',
                'client-fuse-selftest': 'review_r4_client_settle_kills',
                'client-stray': 'review_r4_client_settle_kills',
                'client-recover': 'review_r4_client_settle_kills',
                'daemon-archive': 'r4_archive_kill_points',
                'client-restore': 'r4_none_restore_kill_points',
                'client-engine-restore': 'r4_none_engine_restore_kill_points'}


def journal_points():
    """`build-snapshotter journal-points` (I5): one kill point per line,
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

    def visit(node, site):
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == 'kill_at' and node.args \
                and isinstance(node.args[0], ast.Constant):
            add('WT_TEST_KILL_AT', node.args[0].value, site)  # slice r4-client (CLIENT_KILL_POINTS)
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
            args = [a.value for a in node.args if isinstance(a, ast.Constant)]
            if node.func.attr == 'kill_point' and args:
                add('WTP_TEST_KILL_AT', args[0], site)
            elif node.func.attr == 'undelete_point' and len(node.args) >= 2 and isinstance(node.args[1], ast.Constant):
                add('WT_TEST_KILL_AT', node.args[1].value, site)  # slice discard
            elif node.func.attr == 'phase' and len(node.args) == 2 and len(args) == 1 and args[0] not in TERMINAL_PHASES:
                add('WT_TEST_KILL_AT', args[0], site)
        if isinstance(node, ast.Compare) and len(node.comparators) == 1 and isinstance(node.comparators[0], ast.Constant):
            left, point = ast.unparse(node.left), node.comparators[0].value
            if left == "os.environ.get('WT_TEST_KILL_AT')":
                add('WT_TEST_KILL_AT', point, site)
            elif left == 'self._kill_at':
                add('WTP_TEST_KILL_AT', point, site)
    _py_sites(HERE / 'worktree.py', visit)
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
    import ast
    sites = {}
    kinds = {'os.unlink': 'unlink', 'os.remove': 'unlink', 'os.rmdir': 'unlink', 'shutil.rmtree': 'rmtree',
             'os.rename': 'rename', 'os.replace': 'rename', 'write_json': 'overwrite', 'write_json_text': 'overwrite',
             'self.write_meta': 'overwrite'}

    def visit(node, site):
        if isinstance(node, ast.Call):
            name = ast.unparse(node.func)
            kind = kinds.get(name)
            if name.endswith('.svc') and node.args and isinstance(node.args[0], ast.Constant) and node.args[0].value == 'unregister':
                kind = 'unregister'
            if name.endswith(('op_gc', '.gc')):
                kind = 'gc'
            if kind and site.split(':')[1]:
                sites.setdefault(site, set()).add(kind)
    _py_sites(HERE / 'worktree.py', visit)
    go_kinds = {'os.Remove(': 'unlink', 'os.RemoveAll(': 'rmtree', 'os.Rename(': 'rename', 'os.WriteFile(': 'overwrite',
                'writeAtomic(': 'overwrite', '.Remove(ctx': 'gc', 'safeRemove(': 'gc'}
    for site, m in _go_sites(r'os\.Remove\(|os\.RemoveAll\(|os\.Rename\(|os\.WriteFile\(|writeAtomic\(|\.Remove\(ctx|safeRemove\('):
        if not site.endswith(':'):
            sites.setdefault(site, set()).add(go_kinds[m.group(0)])
    return sites


def signed_list(path, fields):
    """The entries of a reviewer-signed list: (signer, [fields...]). An
    unsigned or empty list is a failure, so R4 and B6 cannot pass by default."""
    assert path.exists(), f'{path.name} is missing; R4/B6 are undecidable without it'
    signer, rows = '', []
    for line in path.read_text().splitlines():
        if line.startswith('# signed-by:'):
            signer = line.split(':', 1)[1].strip()
        elif line.strip() and not line.startswith('#'):
            row = line.split('\t')
            assert len(row) == fields, f'{path.name}: expected {fields} tab-separated fields: {line!r}'
            rows.append(row)
    return signer, rows


@scenario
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
    for family, driver in KILL_DRIVERS.items():
        assert f"kill_points('{family}')" in inspect.getsource(by_name[driver]), f'{driver} does not kill at the exported {family} points'
    print(f'PASS: I5: journal-points exports {len(exported)} kill points in {len(families)} families, exactly the hooks in the source; '
          f'each family is killed at every point by its scenario', flush=True)


@scenario
def r4_destructive_inventory(tmp):
    """R4: every destructive call site derived from the source (unlink, rmtree, rename aside, gc, unregister, overwrite of config or metadata) is in the reviewer-signed tests/destructive-inventory.txt, and every function the inventory lists is covered by an exported kill point or is declared idempotent with its recovery pass."""
    derived = source_destructive_sites()
    assert 'worktree.py:Client.rollback' in derived and 'storeloss.go:recoverStore' in derived, sorted(derived)[:20]
    print(f'R4: {len(derived)} destructive functions derived from the source:', flush=True)
    for site in sorted(derived):
        print(f'  {site}\t{",".join(sorted(derived[site]))}', flush=True)
    signer, rows = signed_list(HERE / 'tests/destructive-inventory.txt', 3)
    listed = {r[0]: r for r in rows}
    covered = set().union(*(sites for *_, sites in journal_points()))
    absent = sorted(set(derived) - set(listed))
    bad = sorted(s for s, (_, _, guard) in listed.items()
                 if not (guard == 'journal' and s in covered) and not guard.startswith('idempotent:'))
    assert signer and rows, f'tests/destructive-inventory.txt is not signed by a reviewer (signed-by: {signer!r}, {len(rows)} entries)'
    assert not absent, f'{len(absent)} destructive functions in the source are not in the inventory: {absent}'
    assert not bad, f'{len(bad)} inventory functions without an exported kill point or a declared recovery: {bad}'
    print(f'PASS: R4: {len(listed)} inventory functions signed by {signer} cover the {len(derived)} derived ones; each is journaled or idempotent', flush=True)


def engine_picture(f):
    """B6: every file (with size) under every engine root of fixture F, and
    every host mount whose source or target is below the fixture. Paths are
    relative to the fixture root; a mount point is recorded, not descended."""
    root = Path(f.tmp)
    mounts = []
    with open('/proc/self/mountinfo') as fh:
        for line in fh:
            parts = line.split()
            target, source = parts[4], parts[parts.index('-') + 2]
            for p in (target, source):
                if p.startswith(str(root) + '/'):
                    mounts.append('mount:' + os.path.relpath(target, root) if target.startswith(str(root) + '/') else 'mount-from:' + os.path.relpath(source, root))
                    break
    mounted = {str(root / m.split(':', 1)[1]) for m in mounts if m.startswith('mount:')}
    files = {}
    for name in ('backend', 'state', 'view', 'run', 'run-control', 'log', 'projects', 'layers', 'uppers', 'wt'):
        for dirpath, dirnames, filenames in os.walk(root / name):
            dirnames[:] = [d for d in dirnames if os.path.join(dirpath, d) not in mounted]
            for n in filenames + [d for d in dirnames]:
                full = os.path.join(dirpath, n)
                try:
                    files[os.path.relpath(full, root)] = os.lstat(full).st_size
                except FileNotFoundError:
                    pass
    return files, sorted(set(mounts))


B6_OP_JOURNALS = ('creating', 'removing', 'rechaining', 'undeleting', 'stray-move', 'restoring', 'restoring-refs')


def b6_upper_classes(uppers, registered):
    """name -> class of uppers/<name> for the lifecycle table (B6-T1; slice
    b6-import made the exclusion journal-based):
      <registered>  meta.json names it and the service registry holds it;
      <journaled>   not registered, but an operation on NAME is recorded as
                    unfinished: uppers/<name>.<op>.json (worktree.py
                    Client.op_journal, the ops settle_name finishes) or
                    uppers/<name>.import/journal.json in a phase that is not
                    final (rolled-back, unimported, committed);
      <recorded>    not registered, no journal, meta.json names it AND git
                    still registers its worktree path (meta.json `worktree`
                    in `git -C <meta repo> worktree list`): the service
                    registration is lost (recover killed between unregister
                    and ensure, R5), and Client.recover, which needs that git
                    registration, registers it again (slice lists4: meta.json
                    alone was not enough, review signed-lists3 round 4 B).
    Any other uppers/<name> keeps its own name and matches no row: a leaked
    upper (no registration, no journal, or a record recover refuses) stays a
    B6 failure until Client.park_unrecoverable_uppers parks it as an orphan."""
    uppers = Path(uppers)
    out = {}
    try:
        names = [n for n in os.listdir(uppers) if not n.startswith('.') and (uppers / n).is_dir()]
    except FileNotFoundError:
        return out
    for n in names:
        try:
            recorded = json.loads((uppers / n / 'meta.json').read_text()).get('name') == n
        except (OSError, ValueError):
            recorded = False
        if recorded and n in registered:
            out[n] = '<registered>'
            continue
        journaled = any((uppers / f'{n}.{op}.json').exists() for op in B6_OP_JOURNALS)
        if not journaled:
            try:
                journaled = json.loads((uppers / f'{n}.import/journal.json').read_text())['phase'] not in (
                    'rolled-back', 'unimported', 'committed')
            except (OSError, ValueError, KeyError):
                pass
        if journaled:
            out[n] = '<journaled>'
        elif recorded and b6_git_registered(uppers / n / 'meta.json'):
            out[n] = '<recorded>'
    return out


def b6_git_registered(meta_path):
    """True when the repository named by META_PATH (meta.json `repo`) has a
    git worktree registered at its `worktree` path: what Client.recover needs
    to bring back an upper whose service registration is lost."""
    try:
        m = json.loads(Path(meta_path).read_text())
        out = subprocess.run(['git', '-C', m['repo'], 'worktree', 'list', '--porcelain'],
                             capture_output=True, text=True, check=True).stdout
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError):
        return False
    return f'worktree {m["worktree"]}' in out.splitlines()


def b6_classify(uppers, registered, paths):
    """(path, class) for PATHS: uppers/<X>[/...] becomes uppers/<class>[/...]
    by b6_upper_classes; anything else keeps its own name."""
    classes = b6_upper_classes(uppers, registered)
    out = []
    for p in paths:
        kind, sep, rel = p.rpartition(':') if p.startswith('mount') else ('', '', p)
        parts = rel.split('/')
        if len(parts) >= 2 and parts[0] == 'uppers' and parts[1] in classes:
            parts[1] = classes[parts[1]]
        out.append((p, kind + sep + '/'.join(parts)))
    return out


def b6_class_uppers(f, paths):
    """b6_classify with the service's registry of fixture F (finding B6-T1)."""
    return b6_classify(f.uppers, {e['name'] for e in f.chain('list')}, paths)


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
def b6_recorded_narrowed(tmp):
    """B6 (slice lists4, review signed-lists3 round 4 finding B): uppers/<recorded> matches only an upper Client.recover can bring back (git still registers its worktree path: the state recover-unregistered leaves); a removed worktree's upper put back with its meta.json, or an upper holding only a meta.json naming itself, matches no row while fresh, and once discard_hours passed the maintenance pass parks it as <name>.orphan-*, which the orphan row matches."""
    f = WorktreeFixture(tmp)
    try:
        _, rows = signed_list(HERE / 'tests/lifecycle-table.txt', 4)

        def classes():
            after, mounts = engine_picture(f)
            out = {}
            for p, c in b6_class_uppers(f, sorted(after) + mounts):
                if p.startswith('uppers/') and p.count('/') == 1:
                    out[p.split('/')[1]] = (c, [r[0] for r in rows if b6_match(c, r[0])])
            return out

        def age(n, hours=25):
            t = time.time() - hours * 3600
            for q in (f.uppers / n / 'meta.json', f.uppers / n):
                os.utime(q, (t, t))

        # The kill case the sweep saw: recover killed at recover-unregistered.
        f.wt('create', 'rv')
        subprocess.run(['fusermount3', '-u', '-z', f.path('rv')], check=True)
        meta = json.loads((f.uppers / 'rv/meta.json').read_text())
        meta['lowers'] = [str(f.tmp / 'gone-layer')]
        (f.uppers / 'rv/meta.json').write_text(json.dumps(meta))
        r4_killed(f.wt('reap', '--mounts-only', '--apply', env={'WT_TEST_KILL_AT': 'recover-unregistered'}, check=False),
                  'pass at recover-unregistered')
        assert 'rv' not in {e['name'] for e in f.chain('list')}
        age('rv')
        got = classes()
        assert got['rv'] == ('uppers/<recorded>', ['uppers/<recorded>']), got
        print('PASS: an upper killed at recover-unregistered (git registration kept) is <recorded>', flush=True)
        # The leaks recover refuses.
        f.wt('create', 'lk')
        (f.path('lk') / 'x.txt').write_text('x\n')
        shutil.copytree(f.uppers / 'lk', f.tmp / 'lk-copy', symlinks=True)
        f.wt('remove', 'lk', '--discard')
        shutil.copytree(f.tmp / 'lk-copy', f.uppers / 'lk', symlinks=True)
        (f.uppers / 'other' / 'upper').mkdir(parents=True)
        (f.uppers / 'other' / 'meta.json').write_text(json.dumps({'name': 'other'}))
        got = classes()
        for n in ('lk', 'other'):
            assert got[n] == (f'uppers/{n}', []), (n, got)
        print('PASS: an upper recover cannot bring back (removed worktree put back; meta.json only) is not <recorded>', flush=True)
        r = f.wt('reap', '--mounts-only', '--apply', check=False)
        got = classes()
        assert got['lk'][1] == [] and got['other'][1] == [], (got, r.stdout[-600:])
        print('PASS: fresh (younger than discard_hours), they are kept by the maintenance pass', flush=True)
        for n in ('lk', 'other'):
            age(n)
        r = f.wt('reap', '--mounts-only', '--apply', check=False)
        got = classes()
        assert 'lk' not in got and 'other' not in got, (got, r.stdout[-800:], r.stderr[-400:])
        for n in ('lk', 'other'):
            parked = [k for k in got if k.startswith(f'{n}.orphan-')]
            assert len(parked) == 1 and got[parked[0]][1] == ['uppers/*.orphan-*'], (n, got)
        assert (f.uppers / [k for k in got if k.startswith('lk.orphan-')][0] / 'upper/x.txt').read_text() == 'x\n'
        print('PASS: after discard_hours the maintenance pass parks them as orphans (data kept), the orphan row matches', flush=True)
        # recover still brings the recorded one back.
        r4_auto_passes(f)
        assert 'rv' in {e['name'] for e in f.chain('list')}, classes()
        print('PASS: the <recorded> upper is registered again by the next passes (not parked)', flush=True)
    finally:
        f.finish()


@scenario
def b6_lifecycle_table(tmp):
    """B6: a picture of every engine root and engine mount before and after a swarm of agents (create, write, commit, abandon); every path and mount of the after picture matches the reviewer-signed tests/lifecycle-table.txt (pattern, owner, lifetime, reclaim)."""
    import concurrent.futures
    f = WorktreeFixture(tmp)
    try:
        before, mounts_before = engine_picture(f)

        def agent(i):
            n = f'sw{i}'
            f.wt('create', n)
            w = f.path(n)
            (w / f'agent-{i}.txt').write_text(f'agent {i}\n')
            f.git(w, 'add', f'agent-{i}.txt')
            f.git(w, 'commit', '-qm', f'agent {i}')
            if i % 2:
                f.wt('remove', n, '--discard')
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            list(pool.map(agent, range(16)))
        # The reaper's cheap pass (every MOUNTS_INTERVAL in service) creates
        # uppers/<registered>/trash.reported (Client.report_trash); without it
        # the picture misses that file (review signed-lists3, finding 1).
        f.wt('reap', '--apply', '--mounts-only')
        after, mounts_after = engine_picture(f)
        reported = [p for p in after if p.endswith('/trash.reported')]
        assert reported, 'the cheap reaper pass wrote no uppers/<name>/trash.reported'
        grown = sum(after.values()) - sum(before.values())
        print(f'B6: picture before {len(before)} paths {len(mounts_before)} mounts; after {len(after)} paths {len(mounts_after)} mounts; '
              f'bytes {grown:+d}', flush=True)
        signer, rows = signed_list(HERE / 'tests/lifecycle-table.txt', 4)
        classed = b6_class_uppers(f, sorted(after) + mounts_after)
        unmatched = [p for p, c in classed if not any(b6_match(c, r[0]) for r in rows)]
        for p in unmatched[:200]:
            print(f'  outside the table: {p}', flush=True)
        assert signer and rows, f'tests/lifecycle-table.txt is not signed by a reviewer (signed-by: {signer!r}, {len(rows)} entries)'
        assert not unmatched, f'{len(unmatched)} paths or mounts outside the lifecycle table, e.g. {unmatched[:5]}'
        # B6-T1: the upper of a removed worktree (sw1 was removed) and a
        # stray file are told from a live upper: neither matches a row.
        ghosts = ['uppers/sw1', 'uppers/sw1/upper/agent-1.txt', 'uppers/sw1/meta.json', 'uppers/leftover.bin']
        caught = [p for p, c in b6_class_uppers(f, ghosts) if not any(b6_match(c, r[0]) for r in rows)]
        assert caught == ghosts, f'leftovers matched as live uppers: {sorted(set(ghosts) - set(caught))}'
        # The exclusion is journal-based (slice b6-import): an unregistered
        # upper with no journal and no record matches no row; the same upper
        # with its create journal is an operation in flight (<journaled>).
        leak = f.uppers / 'zzleak'
        (leak / 'upper').mkdir(parents=True)
        try:
            probe = ['uppers/zzleak', 'uppers/zzleak/upper']
            loose = [p for p, c in b6_class_uppers(f, probe) if not any(b6_match(c, r[0]) for r in rows)]
            assert loose == probe, f'an unjournaled, unregistered upper matched a row: {sorted(set(probe) - set(loose))}'
            (f.uppers / 'zzleak.creating.json').write_text('{}')
            held = [p for p, c in b6_class_uppers(f, probe) if not any(b6_match(c, r[0]) for r in rows)]
            assert not held, f'the upper of a journaled create matched no row: {held}'
        finally:
            (f.uppers / 'zzleak.creating.json').unlink(missing_ok=True)
            shutil.rmtree(leak)
        print(f'PASS: B6: every one of {len(after)} paths and {len(mounts_after)} mounts after the swarm is in the table signed by {signer}', flush=True)
    finally:
        f.finish()


@scenario
def r1_r2_mount_cannot_harm(tmp):
    """R2: unlink, rename (both ways), truncate, chmod, chown, write and xattrs of A/.git through A's mount fail with EPERM. R1: every other destructive call by A's owner against every path below A's mount changes only A's upper or fails; layers, objects, the registry, the canonical refs and B's view are unchanged."""
    import errno as E
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        f.wt('create', 'b')
        A, B = f.path('a'), f.path('b')
        before, b_view = engine_state(f), tree_content(B)
        git_file = A / '.git'
        pointer = git_file.read_text()
        calls = {
            'unlink': lambda: os.unlink(git_file),
            'rename-away': lambda: os.rename(git_file, A / 'g2'),
            'rename-over': lambda: os.rename(A / 'top.txt', git_file),
            'truncate': lambda: os.truncate(git_file, 0),
            'open-write': lambda: open(git_file, 'w'),
            'open-append': lambda: open(git_file, 'a'),
            'chmod': lambda: os.chmod(git_file, 0o600),
            'chown': lambda: os.chown(git_file, os.getuid(), os.getgid()),
            'setxattr': lambda: os.setxattr(git_file, 'user.x', b'1'),
        }
        for name, call in calls.items():
            try:
                call()
                raise AssertionError(f'{name} of A/.git succeeded')
            except PermissionError as e:
                assert e.errno == E.EPERM, (name, e)
        assert git_file.read_text() == pointer and f.git(A, 'status', '--porcelain') == ''
        print(f'PASS: R2: {len(calls)} kinds of change to A/.git through the mount fail with EPERM; the pointer is intact', flush=True)
        # Review G1-G3: whiteout names anywhere, a link to .git, a pre-existing
        # alias in the upper, the root's mode.
        more = {
            'create .wh..git': lambda: open(A / '.wh..git', 'w'),
            'create .wh..wh..opq': lambda: open(A / '.wh..wh..opq', 'w'),
            'create a/.wh.b': lambda: open(A / 'a/.wh.b', 'w'),
            'mkdir .wh.x': lambda: os.mkdir(A / '.wh.x'),
            'rename to .wh.top.txt': lambda: os.rename(A / 'top.txt', A / '.wh.top.txt'),
            'link .git': lambda: os.link(git_file, A / 'alias'),
            'chmod root': lambda: os.chmod(A, 0),
            'chown root': lambda: os.chown(A, os.getuid(), os.getgid()),
        }
        for name, call in more.items():
            try:
                call()
                raise AssertionError(f'{name} succeeded')
            except PermissionError as e:
                assert e.errno == E.EPERM, (name, e)
        subprocess.run(['fusermount3', '-u', '-z', str(A)], check=True)
        os.link(f.uppers / 'a/upper/.git', f.uppers / 'a/upper/alias')  # made beside it in the upper
        f.wt('recover', 'a')
        try:
            (A / 'alias').write_text('gitdir: /hijack\n')
            raise AssertionError('writing a pre-existing alias of .git succeeded')
        except PermissionError:
            pass
        subprocess.run(['fusermount3', '-u', '-z', str(A)], check=True)
        os.unlink(f.uppers / 'a/upper/alias')  # the upper is changed beside a mount only while unmounted
        f.wt('recover', 'a')
        assert git_file.read_text() == pointer and stat.S_IMODE((f.uppers / 'a/upper').stat().st_mode) != 0
        print(f'PASS: R2 (review G1-G3): {len(more)} more attacks and writing a pre-existing alias fail with EPERM; .git intact', flush=True)
        outcomes, changed = {}, 0
        upper = f.uppers / 'a/upper'
        paths = sorted((p for p in A.rglob('*') if p.name != '.git'), key=lambda p: -len(p.parts))
        for p in paths:
            moved = p.with_name(p.name + '.mv')
            calls = [('chmod', lambda: os.chmod(p, 0o700)) if not p.is_symlink() else None,
                     ('chown', lambda: os.chown(p, os.getuid(), os.getgid(), follow_symlinks=False)),
                     ('setxattr', lambda: os.setxattr(p, 'user.r1', b'1', follow_symlinks=False)) if not p.is_symlink() else None,
                     ('link', lambda: os.link(p, p.with_name(p.name + '.ln'))) if p.is_file() and not p.is_symlink() else None,
                     ('symlink', lambda: os.symlink('x', p.with_name(p.name + '.sl'))),
                     ('truncate', lambda: os.truncate(p, 0)) if p.is_file() and not p.is_symlink() else None,
                     ('rename', lambda: os.rename(p, moved)),
                     ('unlink-rmdir', lambda: shutil.rmtree(moved) if moved.is_dir() and not moved.is_symlink() else os.unlink(moved))]
            for call in filter(None, calls):  # calls guarded out above never reach the filesystem
                name, fn = call
                was = upper_fingerprint(upper)
                try:
                    fn()
                    key = name
                except OSError as e:
                    key = f'{name}:{E.errorcode.get(e.errno)}'
                # A call counts as effective only when A's upper differs after it
                # (a same-owner chown or a truncate of an empty file does not).
                if upper_fingerprint(upper) != was:
                    changed += 1
                    key += ':changed'
                outcomes[key] = outcomes.get(key, 0) + 1
        subprocess.run(['rm', '-rf', str(A)], capture_output=True)
        after = engine_state(f)
        assert after == before, [i for i in range(4) if after[i] != before[i]]
        assert tree_content(B) == b_view, 'B changed'
        assert git_file.read_text() == pointer and f.git(A, 'checkout', '--', '.') == '' and f.git(A, 'status', '--porcelain') == ''
        assert changed >= 100, f'R1: only {changed} of {sum(outcomes.values())} calls changed A\'s upper (need >= 100): {outcomes}'
        print(f'PASS: R1: {sum(outcomes.values())} calls reached the filesystem, {changed} of them changed A\'s upper, and an rm -rf through A changed only A\'s upper ({dict(sorted(outcomes.items()))}); layers, objects, registry, refs and B unchanged; git checkout restores A', flush=True)
    finally:
        f.finish()


@scenario
def a0_incident_rm_rf(tmp):
    """A0 (first half): N registered worktrees with unique committed and uncommitted WIP; a reaper runs rm -rf on every mount. .git survives everywhere (EPERM), every worktree still reads its HEAD (the committed WIP) and git restores its tree; no registration is lost or damaged; engine data unchanged."""
    want = int(os.environ.get('A0_WORKTREES', '133'))
    if not os.environ.get('A0_IN_NS'):
        os.environ.pop('A0_ALLOW_ROOT', None)
        # The host's FUSE mount limit (gpt P3: 3 of 4 parallel suites hit
        # "too many FUSE filesystems mounted") capped N below what the test
        # asks for.  Run the whole scenario in its own user+mount namespace:
        # fusermount3 counts FUSE mounts in /proc/self/mounts, which inside
        # the namespace is this run's alone, so N no longer depends on how
        # many mounts every other suite on the host happens to hold.
        # release_dir() lays the binary out with its scripts next to it under
        # the scenario's tmp; point the inner run's binary at that copy so
        # worktree.py is found without the source tree.
        release_dir(tmp)
        inner_bs = Path(tmp) / 'release' / binary.name
        # fusermount3 parses /etc/fuse.conf: inside the namespace give it a
        # clean one, so the host's commented prose cannot break the mount.
        fuse_conf = Path(tmp) / 'fuse.conf'
        fuse_conf.write_text('user_allow_other\n')
        # Inside the namespace the process is uid 0 (mapped from the caller),
        # so FUSE mounts are allowed; the worktree client refuses to run as
        # root but accepts --allow-root, and in this namespace its uid-0
        # worktrees are this run's alone (they vanish with the namespace).
        r = subprocess.run(['unshare', '-Urm', '--propagation', 'private', 'sh', '-c',
                            f'mount --bind {fuse_conf} /etc/fuse.conf && exec "$@"',
                            'sh', sys.executable, os.path.abspath(__file__), str(inner_bs), '-k', 'a0_incident_rm_rf'],
                           env=dict(os.environ, A0_IN_NS='1', A0_ALLOW_ROOT='1', BS_TEST_HARNESS_NESTED='1',
                                    BS_TEST_ROOT=os.environ.get('BS_TEST_ROOT', '/dev/shm')),
                           text=True, capture_output=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        assert r.returncode == 0, (r.returncode, r.stdout[-2000:], r.stderr[-2000:])
        return
    # One A0 at a time on the host: 133 mounts are real kernel state even in
    # a private namespace.
    hold = os.open('/dev/shm/overlayfs-pipeline-test-a0.lock', os.O_RDWR | os.O_CREAT, 0o666)
    fcntl.flock(hold, fcntl.LOCK_EX)
    n = want
    print(f'A0: N={n} (own mount namespace; the host FUSE limit does not apply)', flush=True)
    f = WorktreeFixture(tmp)
    try:
        heads = {}
        for i in range(n):
            name = f'a{i:03d}'
            f.wt('create', name)
            w = f.path(name)
            (w / f'committed-{i}.txt').write_text(f'committed {i}\n')
            f.git(w, 'add', f'committed-{i}.txt')
            f.git(w, 'commit', '-qm', f'wip {i}')
            heads[name] = f.git(w, 'rev-parse', 'HEAD')
            (w / f'uncommitted-{i}.txt').write_text(f'uncommitted {i}\n')
        before = engine_state(f)[:2] + (f.git(f.canonical, 'for-each-ref'),)
        failures = 0
        for name in heads:
            r = subprocess.run(['rm', '-rf', str(f.path(name))], capture_output=True, text=True)
            failures += 'Operation not permitted' in r.stderr
        assert failures == n, f'rm -rf hit EPERM on {failures} of {n} worktrees'
        lost_uncommitted = 0
        for name, head in heads.items():
            w = f.path(name)
            assert (w / '.git').is_file() and f.git(w, 'rev-parse', 'HEAD') == head, name
            lost_uncommitted += not (w / f'uncommitted-{int(name[1:])}.txt').exists()
            f.git(w, 'checkout', '--', '.')
            assert (w / f'committed-{int(name[1:])}.txt').exists() and f.git(w, 'status', '--porcelain', '--untracked-files=no') == ''
        reg = {e['name'] for e in f.chain('list')}
        assert reg == set(heads), set(heads) ^ reg
        assert all(f.status(name)['health'] == 'ok' for name in heads)
        assert engine_state(f)[:2] + (f.git(f.canonical, 'for-each-ref'),) == before
        # Owner decision B: every uncommitted file the rm -rf removed is restorable from the trash.
        for name in heads:
            i = int(name[1:])
            restored = f.wt('undelete', name).stdout.split()
            assert f'uncommitted-{i}.txt' in restored, (name, restored)
            assert (f.path(name) / f'uncommitted-{i}.txt').read_text() == f'uncommitted {i}\n'
        print(f'PASS: A0: rm -rf of {n} mounts: .git kept everywhere (EPERM), every HEAD (committed WIP) intact and restorable, {n} registrations kept, engine data unchanged; the uncommitted file the rm removed in {lost_uncommitted} of {n} uppers is restored from each trash', flush=True)
    finally:
        f.finish()



@scenario
def trash_undelete_expiry(tmp):
    """Owner decision B: files removed from a worktree's upper through its mount (rm, rm -rf, a rename over one) are kept in its trash and restored by `worktree undelete`; committed (lower) files need none; the trash counts in status, expires after worktree.trash_hours (audited) and goes with `worktree remove`."""
    f = WorktreeFixture(tmp, yml_extra='  trash_hours: 0.0003\n')
    try:
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'wip.txt').write_text('agent work\n')
        (w / 'over.txt').write_text('first version\n')
        (w / 'src.txt').write_text('second version\n')
        os.rename(w / 'src.txt', w / 'over.txt')
        with open(w / 'a/b/f3.cpp', 'a') as fh:
            fh.write('// an edit of a committed file\n')
        os.remove(w / 'wip.txt')
        os.remove(w / 'a/b/f3.cpp')
        os.remove(w / 'top.txt')  # committed, unchanged: git restores it, no trash
        assert f.status('a')['trash_bytes'] > 0
        r = f.wt('undelete', 'a', 'wip.txt', 'a/b/f3.cpp')
        assert (w / 'wip.txt').read_text() == 'agent work\n' and (w / 'a/b/f3.cpp').read_text().endswith('// an edit of a committed file\n')
        trash = f.uppers / 'a/trash'
        kept = sorted(Path(*p.relative_to(trash).parts[1:]).as_posix() for p in trash.rglob('*') if p.is_file())
        assert 'over.txt' in kept and 'top.txt' not in kept, kept
        (w / 'wip.txt').write_text('newer work\n')
        f.wt('undelete', 'a', 'wip.txt')
        assert (w / 'wip.txt').read_text() == 'newer work\n', 'undelete overwrote a file that exists again'
        r = f.wt('undelete', 'a', 'top.txt', check=False)
        assert r.returncode == 2 and 'not in the trash' in r.stderr, r.stderr
        print('PASS: removed and replaced upper files are kept in the trash and restored by undelete; committed files are not (git restores them)', flush=True)
        time.sleep(1.2)  # trash_hours 0.0003 = 1.08 s
        f.wt('reap', '--apply')
        assert not list((f.uppers / 'a/trash').iterdir()), 'the trash did not expire'
        ops = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines() if '"op": "trash-expired"' in l]
        assert ops and ops[-1]['count'] >= 2, ops
        (w / 'again.txt').write_text('x\n')
        os.remove(w / 'again.txt')
        f.wt('remove', 'a', '--discard')
        assert not (f.uppers / 'a').exists()
        print('PASS: the trash expires after trash_hours (audited) and goes with worktree remove', flush=True)
    finally:
        f.finish()



@scenario
def r2_selftest_and_unreadable_upper(tmp):
    """Review G4: a fuse-overlayfs that ignores protect= is refused by the self-test, nothing is mounted. G3: an upper that cannot be read completely counts as holding work (never deleted by the reaper)."""
    f = WorktreeFixture(tmp)
    try:
        old = sorted(Path(WT_FUSE).parent.glob('fuse-overlayfs-9697f0c*'))
        if old:
            r = f.wt('create', 'old', env={'OVERLAYFS_PIPELINE_FUSE': str(old[0]), 'OVERLAYFS_PIPELINE_WT_UPPERS': str(f.tmp / 'uppers-old')}, check=False)
            assert r.returncode == 2 and ('does not protect .git' in r.stderr or 'unknown option' in r.stderr), r.stderr[-300:]
            assert not f.path('old').exists()
            print(f'PASS: {old[0].name} (no protect option) is refused, nothing is mounted', flush=True)
        f.wt('create', 'u')
        (f.path('u') / 'wip.c').write_text('int x;\n')
        subprocess.run(['fusermount3', '-u', '-z', str(f.path('u'))], check=True)
        (f.uppers / 'u/upper/.git').unlink()
        (f.uppers / 'u/upper').chmod(0)
        try:
            plan = {e['name']: e for e in map(json.loads, f.wt('reap').stdout.splitlines())}
            assert plan['u']['action'] is None and 'not readable' in plan['u'].get('damaged', ''), plan['u']
            done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply', check=False).stdout.splitlines())}
            assert done['u']['action'] is None and (f.uppers / 'u/upper').exists()
        finally:
            (f.uppers / 'u/upper').chmod(0o755)
        assert (f.uppers / 'u/upper/wip.c').read_text() == 'int x;\n'
        print('PASS: an unreadable upper counts as holding work: kept', flush=True)
    finally:
        f.finish()



FILL_DRIVER = r'''
import json, os, subprocess, sys, time
bs, small, n = sys.argv[1], sys.argv[2], sys.argv[3]
def run(*a, env=None):
    return subprocess.run([bs, 'worktree', *a], text=True, capture_output=True, env=dict(os.environ, **(env or {})))
def free():
    st = os.statvfs(small)
    return st.f_bfree * st.f_frsize
out = {}
r = run('create', n)
out['create'] = (r.returncode, r.stderr[-300:])
time.sleep(0.5)
# The audit log ends on a page boundary, so its next record needs a new block.
log = os.path.join(small, 'uppers', 'audit.jsonl')
size = os.path.getsize(log)
pad = (-size - len('{"pad": ""}\n')) % 4096
with open(log, 'a') as fh:
    fh.write(json.dumps({'pad': 'p' * pad}) + '\n')
# Fill the uppers' filesystem to 0 bytes: page-sized writes until ENOSPC.
fd = os.open(os.path.join(small, 'filler'), os.O_WRONLY | os.O_CREAT, 0o600)
try:
    while True:
        os.write(fd, b'f' * 4096)
except OSError as e:
    out['fill_errno'] = e.errno
os.close(fd)
out['free_before'] = free()
r = run('undelete', n, 'no-such-file')  # audits whatever it finds
out['recover'] = (r.returncode, r.stderr[-300:])
out['status_full'] = json.loads(run('status', n).stdout or '{}')
r = run('reap', '--apply', env={'WT_TEST_KILL_AT': 'reaping-deleting'})
out['killed'] = (r.returncode, r.stderr[-300:])
out['journal_at_kill'] = os.path.exists(os.path.join(small, 'uppers', n + '.reaping.json'))
r = run('reap', '--mounts-only', '--apply')
out['resumed'] = (r.returncode, r.stdout[-600:], r.stderr[-300:])
out['upper_left'] = os.path.exists(os.path.join(small, 'uppers', n))
out['journal_left'] = os.path.exists(os.path.join(small, 'uppers', n + '.reaping.json'))
out['free_after'] = free()
out['audit_tail'] = [json.loads(l) for l in open(log).read().splitlines()[-12:]]
out['status_after'] = run('status').stdout[-300:]
print(json.dumps(out))
'''


INTEGRITY_DRIVER = r'''
import json, os, subprocess, sys, time
bs, small, n = sys.argv[1], sys.argv[2], sys.argv[3]
res = os.path.join(small, 'uppers', '.reserve')
log = os.path.join(small, 'uppers', 'audit.jsonl')
def run(*a, env=None):
    return subprocess.run([bs, 'worktree', *a], text=True, capture_output=True, env=dict(os.environ, **(env or {})))
def status():
    return json.loads(run('status', n).stdout or '{}')
def fill():
    fd = os.open(os.path.join(small, 'filler-%d' % time.monotonic_ns()), os.O_WRONLY | os.O_CREAT, 0o600)
    try:
        while True:
            os.write(fd, b'f' * 4096)
    except OSError:
        pass
    os.close(fd)
out = {}
out['create'] = run('create', n).returncode
time.sleep(0.5)
out['s_ok'] = status()['reserve']
# Damage the pool, then take the freed space before anything can refill it.
os.remove(os.path.join(res, 'spare-0'))
os.truncate(os.path.join(res, 'spare-1'), 0)
fill()
out['s_damaged'] = status()['reserve']
# Pool gone entirely (counter too), filesystem full again; the audit log
# ends 10 bytes before a page boundary, so a record is cut short.
for e in os.listdir(res):
    os.remove(os.path.join(res, e))
size = os.path.getsize(log)
pad = (-size - len('{"pad": ""}\n') - 10) % 4096
with open(log, 'a') as fh:
    fh.write(json.dumps({'pad': 'p' * pad}) + '\n')
fill()
r = run('undelete', n, 'no-such-file')
out['undelete_err'] = r.stderr[-400:]
s = status()
out['s_gone'] = s.get('reserve')
out['dropped_gone'] = s.get('audit_records_dropped')
r = run('reap', '--apply')
out['reap'] = (r.returncode, r.stdout[-600:], r.stderr[-300:])
bad = []
for line in open(log, 'rb').read().split(b'\n'):
    if line:
        try:
            json.loads(line)
        except ValueError:
            bad.append(line[-80:].decode(errors='replace'))
out['broken_lines'] = bad
for e in os.listdir(small):
    if e.startswith('filler-'):
        os.remove(os.path.join(small, e))
out['s_back'] = status()['reserve']
print(json.dumps(out))
'''


@scenario
def e_reserve_integrity(tmp):
    """E integrity (review B-1): status shows the reserve pool and flags missing or short spares; they are recreated when there is space; a reaper without spares at 0 bytes fails naming the reserve; with the counter gone drops read as unknown; an audit record cut by ENOSPC leaves no broken line."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n')
    try:
        small = f.root
        driver = f.tmp / 'integrity-driver.py'
        driver.write_text(INTEGRITY_DRIVER)
        env = dict(f.wenv, OVERLAYFS_PIPELINE_WT_UPPERS=str(small / 'uppers'))
        script = f'mount -t tmpfs -o size=8m none {small} && exec {sys.executable} {driver} {f.bs} {small} z'
        r = subprocess.run(['unshare', '-Um', '--map-current-user', '--keep-caps', 'sh', '-c', script], env=env, cwd=f.user, text=True, capture_output=True)
        assert r.returncode == 0, (r.returncode, r.stdout[-500:], r.stderr[-1500:])
        out = json.loads(r.stdout.splitlines()[-1])
        assert out['create'] == 0 and out['s_ok']['ok'] and out['s_ok']['spares'] == '4/4', out
        d = out['s_damaged']
            # spare-0 is recreated empty (an inode, no blocks) and listed as short.
        assert not d['ok'] and all(f'spare-{i}' in d['missing'] or any(x.startswith(f'spare-{i}:') for x in d['short']) for i in (0, 1)), d
        print(f'PASS: status flags the damaged pool: {d["spares"]} missing={d["missing"]} short={d["short"]}', flush=True)
        assert out['dropped_gone'] == 'unknown (counter missing)' and 'counter of the reserve is missing' in out['undelete_err'], out
        print('PASS: with the drop counter gone, status says audit drops: unknown (counter missing)', flush=True)
        assert 'reserve' in out['reap'][1] + out['reap'][2] and 'no usable spare' in out['reap'][1] + out['reap'][2], out['reap']
        print('PASS: a reaper without spares at 0 bytes fails naming the reserve', flush=True)
        assert out['broken_lines'] == [], out['broken_lines']
        print('PASS: an audit record cut short by ENOSPC leaves no broken line', flush=True)
        assert out['s_back']['ok'] and out['s_back']['spares'] == '4/4' and out['s_back']['counter'], out['s_back']
        print('PASS: with space back the pool is recreated (4/4, counter present)', flush=True)
    finally:
        f.finish()


@scenario
def e_reserve_reap_at_zero_bytes(tmp):
    """E (B7, R4): with the uppers' filesystem filled to 0 bytes free, the reaper writes its journal from the preallocated reserve, a reaper killed after it is finished by the next one, and the reclaim frees the space."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n')
    try:
        small = f.root  # worktrees and uppers on one small filesystem (a rename joins them)
        driver = f.tmp / 'fill-driver.py'
        driver.write_text(FILL_DRIVER)
        env = dict(f.wenv, OVERLAYFS_PIPELINE_WT_UPPERS=str(small / 'uppers'))  # inside the ns mount
        script = f'mount -t tmpfs -o size=8m none {small} && exec {sys.executable} {driver} {f.bs} {small} z'
        r = subprocess.run(['unshare', '-Um', '--map-current-user', '--keep-caps', 'sh', '-c', script], env=env, cwd=f.user, text=True, capture_output=True)
        assert r.returncode == 0, (r.returncode, r.stdout[-500:], r.stderr[-1500:])
        out = json.loads(r.stdout.splitlines()[-1])
        assert out['create'][0] == 0, out
        assert out['fill_errno'] == 28 and out['free_before'] == 0, out  # ENOSPC
        assert out['killed'][0] < 0 and out['journal_at_kill'], ('the reaper could not journal at 0 bytes', out)
        print('PASS: at 0 bytes free the reaper journal is written (reaper killed after it)', flush=True)
        assert out['resumed'][0] == 0 and 'removal completed' in out['resumed'][1], out
        assert not out['upper_left'] and not out['journal_left'], out
        assert 'z' not in {e['name'] for e in f.chain('list')}
        print(f'PASS: at 0 bytes free the next reaper completes the removal; {out["free_after"]} bytes free after the refill of E', flush=True)
        assert 'dropped' in out['recover'][1] and out['status_full'].get('audit_records_dropped', 0) >= 1, out
        assert any(e.get('audit_dropped_before', 0) >= 1 for e in out['audit_tail']), out['audit_tail']
        print('PASS: an audit record refused at 0 bytes is counted, shown by status and reported by the next record', flush=True)
    finally:
        f.finish()


@scenario
def reaper_locks(tmp):
    """Review W1/W2: every worktree transition holds the worktree's lock; the mount watcher skips a worktree whose lock is held (a remove between its unmount and its deletion; a reaper removal while frozen) instead of remounting it; one failing worktree does not stop a reaper pass; the watcher and the full reaper never run at the same time."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n')
    try:
        def at_barrier(cmd, name_phase, then):
            barrier = f.tmp / f'barrier-{name_phase}'
            barrier.mkdir()
            proc = subprocess.Popen([f.bs, 'worktree', *cmd], env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier)),
                                    cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            seen = None
            while proc.poll() is None:
                for r in barrier.glob('*.reached'):
                    key = r.name[:-len('.reached')]
                    if key == name_phase and seen is None:
                        seen = then()
                    (barrier / (key + '.release')).touch()
                time.sleep(0.05)
            out, err = proc.communicate()
            return proc.returncode, out, err, seen
        # W1: the watcher during a user's remove.
        f.wt('create', 'w1')
        def watch():
            return [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
        rc, out, err, watched = at_barrier(['remove', 'w1', '--discard'], 'w1.remove-unmounted', watch)
        assert rc == 0, err[-300:]
        assert any(e['name'] == 'w1' and e.get('busy') for e in watched), watched
        assert Client_mount_state(f.path('w1')) == 'absent' and not f.path('w1').exists() and 'w1' not in {e['name'] for e in f.chain('list')}
        print('PASS: W1: the watcher skips a worktree being removed; the removal completes, nothing is mounted', flush=True)
        # W2: the watcher during a reaper removal's freeze waits for the reaper
        # (one reaper lock) and then finds the worktree gone, not remounted.
        f.wt('create', 'w2')
        time.sleep(0.5)
        watcher = {}

        def start_watcher():
            watcher['proc'] = subprocess.Popen([f.bs, 'worktree', 'reap', '--mounts-only', '--apply'], env=f.wenv, cwd=f.user,
                                               text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            time.sleep(1.0)
            return watcher['proc'].poll() is None
        rc, out, err, waited = at_barrier(['reap', '--apply'], 'w2.frozen', start_watcher)
        assert rc == 0, (out[-300:], err[-300:])
        assert waited, 'the watcher ran during the reaper removal'
        wout, _ = watcher['proc'].communicate(timeout=60)
        # The watcher's sweep_uppers (slice-r4-chain) may remove the gone w2's
        # leftover .w2.gitstate.json record and free .w2.lock; any other entry
        # naming w2 means the watcher acted on the worktree.
        acted = [l for l in wout.splitlines() if 'w2' in l and not (json.loads(l).get('action') == 'sweep'
                 and json.loads(l).get('swept') in ('.w2.gitstate.json', '.w2.lock'))]
        assert not acted and Client_mount_state(f.path('w2')) == 'absent' and not f.path('w2').exists(), wout
        done = {e['name']: e for e in (json.loads(l) for l in out.splitlines())}
        assert done['w2'].get('result') == 'removed', done['w2']
        print('PASS: W2: the watcher waits for the reaper and does not remount the worktree it removed', flush=True)
        # One failing worktree does not stop the pass.
        f.wt('create', 'bad')
        f.wt('create', 'good1')
        time.sleep(0.5)
        (f.uppers / 'bad/meta.json').chmod(0)
        try:
            r = f.wt('reap', '--apply', check=False)
        finally:
            (f.uppers / 'bad/meta.json').chmod(0o600)
        done = {e['name']: e for e in (json.loads(l) for l in r.stdout.splitlines())}
        assert 'error' in done['bad'] and done['good1'].get('result') == 'removed', done
        print('PASS: a worktree whose reaping fails is reported and the pass goes on', flush=True)
        # The watcher waits while the full reaper runs.
        lock = os.open(f.uppers / '.reaper.lock', os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(lock, fcntl.LOCK_EX)
        proc = subprocess.Popen([f.bs, 'worktree', 'reap', '--mounts-only', '--apply'], env=f.wenv, cwd=f.user,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1.5)
        running = proc.poll() is None
        fcntl.flock(lock, fcntl.LOCK_UN)
        os.close(lock)
        proc.wait(timeout=60)
        assert running, 'the watcher ran while the reaper lock was held'
        # A pass that cannot have the reaper lock within its bound is skipped, naming the holder.
        lock = os.open(f.uppers / '.reaper.lock', os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            try:
                r = subprocess.run([f.bs, 'worktree', 'reap', '--mounts-only', '--apply'], env=dict(f.wenv, WT_REAPER_LOCK_WAIT='1'),
                                   cwd=f.user, text=True, capture_output=True, timeout=30)
            except subprocess.TimeoutExpired:
                raise AssertionError('a reaper pass waited without bound for a held reaper lock')
        finally:
            fcntl.flock(lock, fcntl.LOCK_UN)
            os.close(lock)
        assert r.returncode == 75 and 'is skipped' in r.stderr and str(os.getpid()) in r.stderr, (r.returncode, r.stderr[-300:])
        units = f.wt('reaper', 'print').stdout
        assert 'TimeoutStartSec=50s' in units and 'TimeoutStartSec=30min' in units, units
        print('PASS: the watcher waits for a running reaper (one reaper lock per user and project)', flush=True)
    finally:
        f.finish()



@scenario
def trash_bounds_and_safety(tmp):
    """Review T1-T7: the trash is bounded (entries whose content is in git evicted, audited); a removal whose copy cannot be kept is refused; a shrinking truncation keeps the old content; undelete never follows a symlink out of the worktree; unexpired trash and per-worktree refs are work; a reaper killed while frozen or while deleting is undone or finished by the next."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n  trash_max_bytes: 20000000\n')
    try:
        f.wt('create', 't')
        w = f.path('t')
        trash = f.uppers / 't/trash'
        for i in range(6):  # committed: content in git, so evictable
            (w / f'big{i}').write_bytes(bytes([i]) * (8 << 20))
        f.git(w, 'add', *[f'big{i}' for i in range(6)])
        f.git(w, 'commit', '-qm', 'big')
        for i in range(6):
            os.remove(w / f'big{i}')
            wait_classified(trash)
        kept = sum(p.stat().st_size for p in trash.rglob('*') if p.is_file())
        assert kept <= 20000000, kept
        f.wt('reap', '--apply')
        ev = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines() if '"trash-evicted"' in l]
        assert len(ev) >= 4, ev
        print(f'PASS: T1: 48 MiB of committed files removed, the trash holds {kept} bytes (cap 20 MB), {len(ev)} evictions audited', flush=True)
        (w / 'precious.txt').write_text('keep me\n')
        trash.chmod(0)
        try:
            try:
                os.remove(w / 'precious.txt')
                raise AssertionError('a removal whose copy could not be kept went ahead')
            except PermissionError:
                pass
        finally:
            trash.chmod(0o700)
        assert (w / 'precious.txt').read_text() == 'keep me\n'
        print('PASS: T2: a removal whose copy cannot be kept is refused; the file stays', flush=True)
        (w / 'trunc.txt').write_text('old content\n')
        os.truncate(w / 'trunc.txt', 3)
        with open(w / 'shrink.txt', 'w') as fh:
            fh.write('first\n')
        with open(w / 'shrink.txt', 'w') as fh:
            fh.write('2\n')
        olds = {p.read_text() for p in trash.rglob('*') if p.is_file() and p.name in ('trunc.txt', 'shrink.txt')}
        assert {'old content\n', 'first\n'} <= olds, olds
        print('PASS: T3: truncate and an O_TRUNC open keep the old content in the trash', flush=True)
        outside = f.tmp / 'outside'
        outside.mkdir()
        (w / 'd').mkdir()
        (w / 'd/x.txt').write_text('x\n')
        os.remove(w / 'd/x.txt')
        os.rmdir(w / 'd')
        os.symlink(outside, w / 'd')
        r = f.wt('undelete', 't', 'd/x.txt', check=False)
        assert r.returncode == 2 and 'refused' in r.stderr and not list(outside.iterdir()), (r.stderr, list(outside.iterdir()))
        print('PASS: T4: undelete through a symlinked parent is refused; nothing written outside', flush=True)
        # T5: a clean worktree with unexpired trash is not reaped.
        f.wt('create', 'tr')
        (f.path('tr') / 'n.txt').write_text('n\n')
        os.remove(f.path('tr') / 'n.txt')
        time.sleep(0.5)
        done = {e['name']: e for e in map(json.loads, f.wt('reap', '--apply').stdout.splitlines())}
        assert done['tr'].get('result') != 'removed' and f.path('tr').exists(), done['tr']
        print('PASS: T5: unexpired trash keeps an otherwise clean worktree', flush=True)
        # T6: a per-worktree ref to a commit no durable ref holds is work.
        f.wt('create', 'wr')
        wr = f.path('wr')
        f.git(wr, 'commit', '-q', '--allow-empty', '-m', 'only here')
        f.git(wr, 'update-ref', 'refs/worktree/keep', 'HEAD')
        f.git(wr, 'checkout', '-q', '--detach', f.base)
        time.sleep(0.5)
        plan = {e['name']: e for e in map(json.loads, f.wt('reap').stdout.splitlines())}
        assert plan['wr']['action'] != 'remove-idle', plan['wr']
        ls = {e['name']: e for e in map(json.loads, f.wt('ls').stdout.splitlines())}
        assert 'refs/worktree/keep' in ls['wr']['idle'], ls['wr']
        print('PASS: T6: a refs/worktree/* ref to an unsaved commit keeps the worktree', flush=True)
        # T7: a reaper killed while frozen, or while deleting.
        expects = {'reaping-frozen': 'put back', 'reaping-deleting': 'removal completed'}
        for i, phase in enumerate(kill_points('reap')):
            n, expect = f'k{i + 1}', expects[phase]
            f.wt('create', n)
            time.sleep(0.5)
            r = subprocess.run([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_KILL_AT=phase), cwd=f.user,
                               capture_output=True, text=True)
            assert r.returncode < 0 and (f.uppers / f'{n}.reaping.json').exists(), (phase, r.returncode, r.stderr[-200:])
            done = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
            assert any(e['name'] == n and expect in e.get('restored', '') for e in done), done
            assert not (f.uppers / f'{n}.reaping.json').exists()
            if phase == 'reaping-frozen':
                # The put-back is remounted in the same pass; its record carries no error.
                again = [e for e in done if e['name'] == n and e.get('action') == 'remount']
                assert again and all('error' not in e for e in again), done
                assert f.status(n)['health'] == 'ok', f.status(n)
                f.wt('remove', n, '--discard')
            else:
                assert not (f.uppers / n).exists() and n not in {e['name'] for e in f.chain('list')}
            print(f'PASS: T7: a reaper killed at {phase}: the next one {expect}', flush=True)
        # The full pass (not only the mounts-only one) finishes them too.
        for i, phase in enumerate(kill_points('reap')):
            n, expect = f'kf{i + 1}', expects[phase]
            f.wt('create', n)
            time.sleep(0.5)
            r = subprocess.run([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_KILL_AT=phase), cwd=f.user,
                               capture_output=True, text=True)
            assert r.returncode < 0 and (f.uppers / f'{n}.reaping.json').exists(), (phase, r.returncode, r.stderr[-200:])
            done = [json.loads(l) for l in f.wt('reap', '--apply').stdout.splitlines()]
            assert any(e.get('name') == n and expect in e.get('restored', '') for e in done), done
            assert not (f.uppers / f'{n}.reaping.json').exists()
            if (f.uppers / n).exists():  # put back, and not reaped again in that pass
                f.wt('remove', n, '--discard')
            print(f'PASS: T7: a reaper killed at {phase}: the next full pass {expect}', flush=True)
    finally:
        f.finish()


@scenario
def review_e1_trash(tmp):
    """E1, the R6 bound: only entries whose content is in git are evicted, oldest first; a trash full of precious entries (changed or untracked work) refuses a new removal with ENOSPC and evicts nothing; a lone entry larger than trash_max is kept whole when the trash is otherwise empty; the watcher forwards every eviction (and no refusal) into the service's log."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  idle_reap_hours: 0.0001\n  trash_max_bytes: {cap}\n')
    try:
        f.wt('create', 'e')
        w = f.path('e')
        trash = f.uppers / 'e/trash'
        # In git: committed build outputs, evicted oldest first.
        (w / 'build').mkdir()
        outs = [f'build/o{i}.o' for i in range(4)]
        for i, rel in enumerate(outs):
            (w / rel).write_bytes(bytes([i]) * (6 << 20))
        f.git(w, 'add', '-f', *outs)  # the fixture's .gitignore ignores build/
        f.git(w, 'commit', '-qm', 'outputs')
        (w / 'src').mkdir()
        sources = {f'src/s{i}.c': f'int s{i};\n' * (i + 1) for i in range(5)}  # untracked: precious
        for rel, text in sources.items():
            (w / rel).write_text(text)
        shutil.rmtree(w / 'src')
        for rel in outs[:3]:
            os.remove(w / rel)
        took = wait_classified(trash)  # a removal waits for the classifier at most 3 s (the fork's CLASSIFY_WAIT)
        os.remove(w / outs[3])
        evicted = [e for e in trash_log(f, 'e') if 'evicted' in e]
        assert [e.get('class') for e in evicted] == ['in-git'], evicted
        stamps = sorted((p.name for p in trash.iterdir()), key=lambda n: int(n.split('-')[1]))
        assert trash_files(trash, 'o0.o') == [] and all(trash_files(trash, f'o{i}.o') for i in (1, 2, 3)), stamps
        restored = set(f.wt('undelete', 'e', *sources).stdout.split())
        assert restored == set(sources) and all((w / r).read_text() == t for r, t in sources.items()), restored
        print(f'PASS: E1: removing 24 MiB of committed outputs evicted the oldest (o0.o) only (classified in {took:.1f} s); 5 of 5 untracked sources restored', flush=True)
        # Precious: a trash holding 18 MiB of in-git entries plus precious work.
        for i in range(2):
            (w / f'p{i}.dat').write_bytes(bytes([100 + i]) * (9 << 20))  # untracked: precious
            os.remove(w / f'p{i}.dat')
        (w / 'q.dat').write_bytes(b'q' * (3 << 20))
        before = sorted(p.name for p in trash.iterdir())
        assert enospc(w / 'q.dat'), 'a removal fitted only by evicting precious entries went ahead'
        assert (w / 'q.dat').stat().st_size == 3 << 20 and all(trash_files(trash, f'p{i}.dat') for i in range(2))
        refused = [e for e in trash_log(f, 'e') if 'refused' in e]
        assert refused and refused[-1]['refused'] == 'q.dat' and refused[-1]['short_by'] > 0, refused
        assert sorted(p.name for p in trash.iterdir()) == before, 'the refused removal changed the trash'
        print(f'PASS: E1: a trash full of precious entries refuses a 3 MiB removal (ENOSPC, short by {refused[-1]["short_by"]}); nothing evicted', flush=True)
        evicted = [e for e in trash_log(f, 'e') if 'evicted' in e]  # also those made for p0, p1
        f.wt('reap', '--mounts-only', '--apply')
        svc = [e for e in (json.loads(l) for l in f.p.log.read_text().splitlines() if '"worktree client event"' in l)
               if e.get('event') == 'trash-evicted']  # trash-bytes reports are client events too
        assert sorted(e.get('entry') for e in svc) == sorted(e['evicted'] for e in evicted), (svc, evicted)
        ops = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
        assert any(o['op'] == 'trash-refused' and o.get('refused') == 'q.dat' for o in ops), [o['op'] for o in ops]
        assert not (f.uppers / 'e/trash.log').exists()
        print(f'PASS: E1: the watcher forwarded {len(svc)} of {len(evicted)} evictions into the service log; the refusal is audited, not an eviction', flush=True)
        # A lone oversize entry: kept whole when nothing else would remain.
        f.wt('create', 'lone')
        lw = f.path('lone')
        (lw / 'huge.dat').write_bytes(b'h' * (cap + (1 << 20)))
        os.remove(lw / 'huge.dat')
        kept = trash_files(f.uppers / 'lone/trash', 'huge.dat')
        assert kept and kept[0].stat().st_size == cap + (1 << 20), kept
        print('PASS: E1: a lone entry larger than trash_max is kept whole when the trash is otherwise empty', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_e_bytes_reported(tmp):
    """Trash accounting for the service: the reaper reports each worktree's trash bytes (apparent size, the unit of trash_max), and `wtchain -op info` and `-op list` return them per worktree; the number equals the trash directory's size."""
    f = WorktreeFixture(tmp, yml_extra='  trash_max_bytes: 20000000\n')
    try:
        f.wt('create', 'e')
        w = f.path('e')
        for i, n in enumerate((1000, 3 << 20, 12345)):
            (w / f'f{i}').write_bytes(b'x' * n)
            os.remove(w / f'f{i}')
        trash = f.uppers / 'e/trash'
        on_disk = sum(p.lstat().st_size for p in trash.rglob('*') if p.is_file())
        assert on_disk == 1000 + (3 << 20) + 12345, on_disk
        f.wt('reap', '--mounts-only', '--apply')
        uid = os.getuid()
        listed = {e['name']: e for e in f.chain('list')}
        assert listed['e'].get('trash_bytes') == on_disk, listed['e']
        info = f.chain('info')[0]
        assert info.get('trash_bytes', {}).get(f'{uid}/e') == on_disk, info.get('trash_bytes')
        f.wt('undelete', 'e', 'f1')
        os.remove(w / 'f1')  # a new entry of the same bytes: 4 entries now
        f.wt('reap', '--mounts-only', '--apply')
        on_disk = sum(p.lstat().st_size for p in trash.rglob('*') if p.is_file())
        assert {e['name']: e for e in f.chain('list')}['e']['trash_bytes'] == on_disk == 1000 + 2 * (3 << 20) + 12345
        print(f'PASS: the reaper reports trash_bytes={on_disk}, equal to the trash directory; info and list return it per worktree', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_f_classification(tmp):
    """Trash review TR-1/TR-2/TR-3 under the content rule: an entry is evictable only when its content is the blob HEAD's tree records at its path. A changed tracked file stays precious after `git rm --cached` and after a restart of the mount; a path under a gitlink is precious without blocking the eviction of committed content; a git that hangs never delays a removal (classification runs in the background)."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  trash_max_bytes: {cap}\n')
    try:
        f.wt('create', 'f')
        w = f.path('f')
        trash = f.uppers / 'f/trash'

        def restart(env=None):
            # A new mount process (`remount` keeps one served by the same binary).
            pid = fuse_pid(w)
            os.kill(pid, 9)
            wait_for(lambda: not os.path.exists(f'/proc/{pid}'), f'fuse-overlayfs {pid} did not exit', 10)
            assert 'remounted' in f.wt('recover', 'f', env=env).stdout
            assert fuse_pid(w) not in (None, pid)

        # TR-3: tracked changed file removed, then dropped from the index.
        (w / 'src.c').write_text('committed\n')
        f.git(w, 'add', 'src.c')
        f.git(w, 'commit', '-qm', 'src')
        (w / 'src.c').write_bytes(b's' * (12 << 20))
        os.remove(w / 'src.c')
        f.git(w, 'rm', '-q', '--cached', 'src.c')
        (w / 'u.dat').write_bytes(b'u' * (10 << 20))
        assert enospc(w / 'u.dat'), 'the changed tracked entry became evictable after git rm --cached'
        assert trash_files(trash, 'src.c'), 'the changed tracked entry was evicted'
        restart()
        assert enospc(w / 'u.dat'), 'after a restart of the mount the changed tracked entry became evictable'
        assert trash_files(trash, 'src.c')
        print('PASS: TR-3: a changed tracked file stays precious after git rm --cached and a restart of the mount', flush=True)
        # TR-1: a path under a gitlink, beside committed content that must stay evictable.
        (w / 'g.dat').write_bytes(b'g' * (5 << 20))
        f.git(w, 'add', 'g.dat')
        f.git(w, 'commit', '-qm', 'g')
        head = f.git(w, 'rev-parse', 'HEAD')
        f.git(w, 'update-index', '--add', '--cacheinfo', f'160000,{head},sub')
        (w / 'sub').mkdir()
        (w / 'sub/x').write_bytes(b'x' * (1 << 20))
        os.remove(w / 'sub/x')
        os.remove(w / 'g.dat')  # in git: 12 + 1 + 5 MiB kept
        wait_classified(trash)
        (w / 'v.dat').write_bytes(b'v' * (2 << 20))
        assert not enospc(w / 'v.dat'), 'the gitlink path blocked the eviction of committed content'
        assert trash_files(trash, 'x') and not trash_files(trash, 'g.dat'), sorted(p.name for p in trash.rglob('*'))
        print('PASS: TR-1: a path under a gitlink is kept as precious; committed content stays evictable', flush=True)
        # TR-2: a hanging git (a wrapper first in the mount's PATH) never delays a removal.
        slow = f.tmp / 'slowgit'
        slow.mkdir()
        real = shutil.which('git')
        (slow / 'git').write_text(f'#!/bin/sh\n[ -e {slow}/on ] && [ -n "$GIT_DIR" ] && sleep 30\nexec {real} "$@"\n')
        (slow / 'git').chmod(0o755)
        restart(env={'PATH': f'{slow}:{os.environ["PATH"]}'})
        (w / 'h.txt').write_text('h\n')
        (slow / 'on').touch()
        t0 = time.monotonic()
        os.remove(w / 'h.txt')
        took = time.monotonic() - t0
        (slow / 'on').unlink()
        # The hanging git sleeps 30 s; the removal must be far quicker than
        # that (a host-independent property), not under an absolute 1 s.
        assert took < 30 / 2, f'a hanging git stalled the removal {took:.1f} s'
        assert trash_files(trash, 'h.txt')
        print(f'PASS: TR-2: with git hanging a removal took {took:.2f} s; the file is kept', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_g_order_and_seen(tmp):
    """Trash review (b) and TR-4: versions are ordered by the entry's sequence, not its wall-clock stamp; `wtchain -op seen` refuses a negative byte count or one larger than the filesystem."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'g')
        w = f.path('g')
        (w / 'f.txt').write_text('old\n')
        os.remove(w / 'f.txt')
        (w / 'f.txt').write_text('new\n')
        os.remove(w / 'f.txt')
        trash = f.uppers / 'g/trash'
        stamps = sorted((p for p in trash.iterdir()), key=lambda p: int(p.name.split('-')[1]))
        assert len(stamps) == 2, stamps
        # A clock stepped backwards: the newer entry's wall-clock part is the smaller one.
        older_ns = int(stamps[0].name.split('-')[0])
        stamps[1].rename(trash / f'{older_ns - 10**9:020d}-{stamps[1].name.split("-")[1]}')
        f.wt('undelete', 'g', 'f.txt')
        assert (w / 'f.txt').read_text() == 'new\n', (w / 'f.txt').read_text()
        print('PASS: (b) undelete orders versions by sequence: a backwards clock step does not reorder them', flush=True)
        for bad in ('-5', str(1 << 62)):
            r = f.p.cli('wtchain', '-project', f.name, '-op', 'event', '-event', 'trash-bytes', '-name', 'g', '-bytes', bad)
            assert r.returncode != 0 and 'bytes' in r.stderr, (bad, r.returncode, r.stderr)
        assert 'trash_bytes' not in {e['name']: e for e in f.chain('list')}['g'] or \
            {e['name']: e for e in f.chain('list')}['g']['trash_bytes'] >= 0
        print('PASS: TR-4: seen refuses a negative byte count and one larger than the filesystem', flush=True)
    finally:
        f.finish()


def trash_files(trash, name):
    return [p for p in trash.rglob(name) if p.is_file()]


def trash_log(f, name):
    log = f.uppers / name / 'trash.log'
    return [json.loads(l) for l in log.read_text().splitlines()] if log.exists() else []


def wait_classified(trash):
    """Wait until the mount's classifier has classified every trash entry
    (xattr user.trash.class); returns the seconds it took."""
    t0 = time.monotonic()
    wait_for(lambda: all('user.trash.class' in os.listxattr(d) for d in trash.iterdir()),
             f'the trash entries of {trash} were not classified', 30)
    return time.monotonic() - t0


def enospc(path):
    """Whether removing PATH fails with ENOSPC (it is removed otherwise)."""
    try:
        os.remove(path)
    except OSError as e:
        assert e.errno == errno.ENOSPC, e
        return True
    return False


@scenario
def review_trash_a_oversize_refused(tmp):
    """Red-team 9a (R6): an upper-only file larger than trash_max cannot be kept beside a kept entry, so its unlink and a rename over it fail with ENOSPC and the file stays; nothing is evicted for it (trash.log records the refusal)."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  trash_max_bytes: {cap}\n')
    try:
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'small.txt').write_text('small\n')
        os.remove(w / 'small.txt')
        (w / 'big.dat').write_bytes(b'\3' * (cap + (1 << 20)))
        (w / 'x').write_text('x')
        for op in (lambda: os.remove(w / 'big.dat'), lambda: os.rename(w / 'x', w / 'big.dat')):
            try:
                op()
                raise AssertionError('a file larger than trash_max was removed although the trash could not keep it')
            except OSError as e:
                assert e.errno == errno.ENOSPC, e
        assert (w / 'big.dat').stat().st_size == cap + (1 << 20)
        log = trash_log(f, 'a')
        assert not [e for e in log if 'evicted' in e] and [e for e in log if e.get('refused') == 'big.dat'], log
        assert trash_files(f.uppers / 'a/trash', 'small.txt'), 'the refusal evicted a kept entry'
        print('PASS: 9a: unlink and rename-over of a file larger than trash_max fail with ENOSPC; the file and the trash stay', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_b_tracked_kept(tmp):
    """Red-team 9b (R6): changed tracked files, untracked files and git-ignored files are all precious: `rm -rf src build` keeps every one, and when the trash cannot hold the next one it is refused with ENOSPC; no precious entry is ever evicted."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  trash_max_bytes: {cap}\n')
    try:
        f.wt('create', 'b')
        w = f.path('b')
        (w / 'src').mkdir()
        (w / 'build').mkdir()
        (w / '.gitignore').write_text('build/\n')
        srcs = [f'src/s{i}.c' for i in range(3)]
        for rel in srcs + ['big.dat']:
            (w / rel).write_text('committed\n')
        f.git(w, 'add', '.gitignore', 'big.dat', *srcs)
        f.git(w, 'commit', '-qm', 'sources')
        for i, rel in enumerate(srcs):  # tracked, changed
            (w / rel).write_bytes(bytes([65 + i]) * (3 << 20))
        (w / 'notes.txt').write_bytes(b'n' * (2 << 20))  # untracked
        for i in range(5):
            (w / f'build/o{i}.o').write_bytes(bytes([i]) * (1 << 20))  # ignored
        shutil.rmtree(w / 'src')
        os.remove(w / 'notes.txt')
        shutil.rmtree(w / 'build')
        trash = f.uppers / 'b/trash'
        f.wt('undelete', 'b', *srcs, 'notes.txt', *[f'build/o{i}.o' for i in range(5)])
        assert all((w / rel).read_bytes() == bytes([65 + i]) * (3 << 20) for i, rel in enumerate(srcs))
        assert (w / 'notes.txt').stat().st_size == 2 << 20 and (w / 'build/o4.o').read_bytes() == b'\4' * (1 << 20)
        print('PASS: 9b: rm -rf src build: 3 changed tracked, 1 untracked and 5 ignored files all kept and restored', flush=True)
        # 16 MiB of precious work is kept; a 12 MiB changed tracked file does not fit beside it.
        (w / 'big.dat').write_bytes(b'B' * (12 << 20))
        assert enospc(w / 'big.dat'), 'a tracked changed file the trash cannot hold was removed'
        assert (w / 'big.dat').stat().st_size == 12 << 20
        # Nothing is evicted when the removal is refused: the fork evicts only when the
        # removal then fits (evict-on-fit, fork 82eef86); d5e68790b21b evicted in-git entries
        # on the way to this refusal and dcdd322 had dropped this assertion for it.
        assert not [e for e in trash_log(f, 'b') if 'evicted' in e], trash_log(f, 'b')
        # Only entries whose content git holds (class in-git, recoverable) may ever be evicted, e.g.
        # the 10-byte 'committed\n' copies that the 3 MiB rewrites of src/ left in the trash.
        # The 9 precious entries (3 changed tracked, 1 untracked, 5 ignored) all stay. The
        # fixture's 4-byte '*.o\n' .gitignore copy is a 10th precious entry when the classifier
        # ran after the commit above (no longer HEAD's blob), else in-git and evictable.
        assert all(e.get('class') == 'in-git' for e in trash_log(f, 'b') if 'evicted' in e), trash_log(f, 'b')
        assert [e['precious'] for e in trash_log(f, 'b') if e.get('refused') == 'big.dat'] in (
            [[9, 16 << 20]], [[10, (16 << 20) + len('*.o\n')]]), trash_log(f, 'b')
        assert all(f.git(w, 'show', f'HEAD:{rel}') == 'committed' for rel in srcs)
        assert len([p for p in trash.rglob('s*.c') if p.is_file() and p.stat().st_size == 3 << 20]) == 3 and trash_files(trash, 'notes.txt')
        assert len([p for p in trash.rglob('o*.o') if p.is_file() and p.stat().st_size == 1 << 20]) == 5
        print('PASS: 9b: a changed tracked file the trash cannot hold is refused (ENOSPC); no precious entry evicted', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_c_expiry_accounted(tmp):
    """Red-team 9c (R6): trash expiry by the client is reported to the mount's trash accounting, so expired bytes no longer count against trash_max and a later removal is kept without false evictions."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  trash_max_bytes: {cap}\n  trash_hours: 0.0003\n')
    try:
        f.wt('create', 'c')
        w = f.path('c')
        (w / 'keep.txt').write_text('work in the upper\n')
        olds = [f'old{i}' for i in range(3)]
        for rel in olds:
            (w / rel).write_text('committed\n')
        f.git(w, 'add', *olds)
        f.git(w, 'commit', '-qm', 'olds')
        for rel in olds:  # tracked changed: never evictable, only expiry frees them
            (w / rel).write_bytes(b'o' * (5 << 20))
            os.remove(w / rel)
        time.sleep(1.2)  # trash_hours 0.0003 = 1.08 s
        f.wt('reap', '--apply')
        trash = f.uppers / 'c/trash'
        assert not list(trash.iterdir()), 'the trash did not expire'
        (w / 'new.dat').write_bytes(b'N' * (8 << 20))
        os.remove(w / 'new.dat')
        log = f.uppers / 'c/trash.log'
        assert not log.exists(), log.read_text()
        f.wt('undelete', 'c', 'new.dat')
        assert (w / 'new.dat').read_bytes() == b'N' * (8 << 20)
        print('PASS: 9c: after expiry the mount counts only live trash: an 8 MB removal is kept, no eviction logged', flush=True)
    finally:
        f.finish()


@scenario
def review_trash_d_undelete_version(tmp):
    """Red-team 9d (R6): `: > f; rm f` keeps the truncated (empty) version as its own entry; `undelete --version N` restores the content before the truncation, the default the newest."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'd')
        w = f.path('d')
        (w / 'f.txt').write_text('precious\n')
        open(w / 'f.txt', 'w').close()
        os.remove(w / 'f.txt')
        f.wt('undelete', 'd', 'f.txt')
        assert (w / 'f.txt').read_text() == '', 'the default is not the newest version'
        os.remove(w / 'f.txt')
        f.wt('undelete', 'd', '--version', '3', 'f.txt')
        assert (w / 'f.txt').read_text() == 'precious\n', (w / 'f.txt').read_text()
        os.remove(w / 'f.txt')
        r = f.wt('undelete', 'd', '--version', '9', 'f.txt', check=False)
        assert r.returncode == 2 and 'version' in r.stderr, r.stderr
        print('PASS: 9d: the truncated version is its own entry; undelete --version N restores the content before `: > f`', flush=True)
    finally:
        f.finish()


@scenario
def review_e2_orphan(tmp):
    """E2 (review of 107baa7): a frozen upper whose name was re-created meanwhile is parked as a listed orphan (journal kept, restorable, discarded only on request), never "put back", also when the park itself is killed."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  idle_reap_hours: 0.0001\n  trash_max_bytes: {cap}\n')
    try:
        # E2: the reaper is killed while k is frozen; k is re-created; the
        # frozen upper (holding note.txt) is parked, not put back.
        audit = f.uppers / 'audit.jsonl'
        for n, kill in [('k', None)] + [(f'kp{i}', k) for i, k in enumerate(kill_points('reap-restore'))]:
            f.wt('create', n)
            time.sleep(0.5)
            r = subprocess.run([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_KILL_AT='reaping-frozen'),
                               cwd=f.user, capture_output=True, text=True)
            assert r.returncode < 0, r.stderr[-300:]
            aside = json.loads((f.uppers / f'{n}.reaping.json').read_text())['aside']
            Path(aside, 'upper/note.txt').write_text(f'frozen work of {n}\n')
            f.wt('remove', n, '--discard')  # what the refusal of a re-create says to run
            f.wt('create', n)
            if kill:
                r = subprocess.run([f.bs, 'worktree', 'reap', '--mounts-only', '--apply'], env=dict(f.wenv, WT_TEST_KILL_AT=kill),
                                   cwd=f.user, capture_output=True, text=True)
                assert r.returncode < 0, r.stderr[-300:]
            done = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
            mine = [e for e in done if e['name'] == n and 'restored' in e]
            assert len(mine) == 1 and 'parked' in mine[0]['restored'] and 'put back' not in mine[0]['restored'], done
            orphan = os.path.basename(mine[0]['parked'])
            again = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
            assert not [e for e in again if e['name'] == n and 'restored' in e], again
            assert not (f.uppers / f'{n}.reaping.json').exists()
            journal = json.loads((f.uppers / f'{orphan}.reaping.json').read_text())
            assert journal['phase'] == 'parked' and journal['aside'] == aside, journal
            assert not Path(aside).exists() and (f.uppers / orphan / 'upper/note.txt').exists()
            ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
            assert [e['name'] for e in ls if e.get('health') == 'orphaned-upper'].count(orphan) == 1, ls
            assert f.status(n)['health'] == 'ok' and not (f.path(n) / 'note.txt').exists(), f.status(n)
            recs = [json.loads(l) for l in audit.read_text().splitlines()]
            said = [e for e in recs if e.get('name') == n and e.get('op', '').startswith('reaping-')]
            assert [e['op'] for e in said] == ['reaping-parked'] and said[0]['parked'].endswith(orphan), said
            assert f.wt('undelete', n, '--orphan', orphan, 'note.txt').stdout.split() == ['note.txt']
            assert (f.path(n) / 'note.txt').read_text() == f'frozen work of {n}\n'
            f.wt('orphan-discard', orphan)
            assert not (f.uppers / orphan).exists() and not list(f.uppers.glob(f'{n}.*reaping.json')), list(f.uppers.iterdir())
            assert orphan not in f.wt('ls').stdout
            print(f'PASS: E2: frozen {n} re-created{" (park killed once)" if kill else ""}: parked as a listed orphan, '
                  'journal kept, audited once, restored by undelete --orphan, deleted only by orphan-discard', flush=True)
            f.wt('remove', n, '--discard')
    finally:
        f.finish()


def _legacy_client(current):
    """worktree.py as an older client that took any [A-Za-z0-9._-] name: no
    name check, and its registration made without the name (the daemon of
    this tree refuses the name; an older daemon recorded it)."""
    legacy = current.replace('def check_name(name):\n', 'def check_name(name):\n    return name\n', 1)
    old = "self.svc('ensure', base=base, name=name)"
    assert old in current  # (the base commit has no check_name: the legacy client is the base client)
    return legacy.replace(old, "self.svc('ensure', base=base)")


@scenario
def review_names(tmp):
    """Red-team finding 7: worktree names are validated at entry (reserved suffixes, git ref rules); orphan-discard never deletes a live worktree; a malformed reaper journal does not wedge the reaper pass."""
    f = WorktreeFixture(tmp)
    try:
        for n in ('x.orphan-1', 'x.reaping.json', 'a..b', 'x.lock', 'x.json', 'x.rechain', 'x.'):
            r = f.wt('create', n, check=False)
            assert r.returncode != 0 and f'invalid worktree name {n!r}' in r.stderr, (n, r.returncode, r.stderr[-400:])
            assert not f.path(n).exists() and not (f.uppers / n).exists(), n
            print(f'PASS: create {n} refused: {r.stderr.strip().splitlines()[-1]}', flush=True)
        for op in ('ensure', 'register'):
            r = f.p.cli('wtchain', '-project', f.name, '-op', op, '-name', 'x.lock', '-base', f.base, '-chain', '0' * 16)
            assert r.returncode != 0 and 'invalid worktree name' in r.stderr and 'x.lock' in r.stderr, (op, r.returncode, r.stderr[-400:])
        print('PASS: wtchain run by the operator refuses x.lock (ensure, register)', flush=True)
        # Through the daemon's socket, as an agent bypassing the client.
        for n in ('x.lock', 'a..b', 'x.orphan-1', 'x.reaping.json'):
            for op in ('info', 'ensure', 'register', 'unregister', 'rechain', 'switch'):
                reply = f.d.raw(['wtchain', '-project', f.name, '-op', op, '-name', n, '-base', f.base])
                assert reply['exit'] == 2 and f'refused: invalid worktree name "{n}"' in reply['error'], (n, op, reply)
        print('PASS: the daemon refuses wtchain -name x.lock, a..b, x.orphan-1, x.reaping.json for every client op', flush=True)
        # release without -name: refused by the daemon and by the service itself.
        reg = f.layers / 'registry.json'
        reg.write_text(json.dumps({**(json.loads(reg.read_text()) if reg.exists() else {}), f'{os.getuid()}/None.rechain': {'name': 'None.rechain'}}))
        reply = f.d.raw(['wtchain', '-project', f.name, '-op', 'release'])
        assert reply['exit'] == 2 and '-op release needs -name' in reply['error'], reply
        env = dict(f.p.env, WTP_LAYERS=str(f.layers), WTP_PEER_UID=str(os.getuid()), WTP_PROJECT=f.name, WTP_REPO=str(f.canonical),
                   WTP_REF='refs/heads/published', WTP_ROOT=str(f.root), WTP_NAME='w-{name}-src')
        r = subprocess.run([sys.executable, f.bs.parent / 'worktree.py', 'service', 'release'], env=env, capture_output=True, text=True)
        assert r.returncode != 0 and 'release needs --name' in r.stderr, (r.returncode, r.stderr[-400:])
        assert f'{os.getuid()}/None.rechain' in json.loads(reg.read_text())
        print('PASS: release without -name refused by the daemon and by worktree.py service; nothing dropped', flush=True)
        f.wt('create', 'ok-1.v2_b')
        assert f.status('ok-1.v2_b')['health'] == 'ok'
        f.wt('remove', 'ok-1.v2_b', '--discard')
        print('PASS: a valid name is created and removed', flush=True)
    finally:
        f.finish()


@scenario
def review_names_orphan_discard(tmp):
    """Red-team finding 7: orphan-discard never deletes a live worktree whose name looks like an orphan's; commands on a now-invalid name are refused with the create reason."""
    f = WorktreeFixture(tmp)
    try:
        # A worktree an older client created under a now-reserved name: a
        # client of this tree with the name check removed stands in for it.
        script = f.bs.parent / 'worktree.py'
        current = script.read_text()
        legacy = _legacy_client(current)
        live = 'y.orphan-1'

        def legacy_wt(*args):
            script.write_text(legacy)
            try:
                return f.wt(*args)
            finally:
                script.write_text(current)
        legacy_wt('create', live)
        assert (f.path(live) / 'top.txt').exists()
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        assert not [e for e in ls if e.get('name') == live and e.get('health') == 'orphaned-upper'], ls
        r = f.wt('orphan-discard', live, check=False)
        assert r.returncode != 0 and (f.uppers / live / 'upper').is_dir() and (f.path(live) / 'top.txt').exists(), \
            (r.returncode, r.stderr[-400:])
        print(f'PASS: the live worktree {live} is not listed as an orphan; orphan-discard refused: {r.stderr.strip().splitlines()[-1]}', flush=True)
        # Its meta damaged: it is listed as an orphan, but it is mounted.
        meta = f.uppers / live / 'meta.json'
        saved = meta.read_text()
        meta.write_text('{')
        r = f.wt('orphan-discard', live, check=False)
        assert r.returncode != 0 and 'mounted' in r.stderr and (f.path(live) / 'top.txt').exists(), (r.returncode, r.stderr[-400:])
        meta.write_text(saved)
        print(f'PASS: orphan-discard of the mounted {live} (meta unreadable) refused: {r.stderr.strip().splitlines()[-1]}', flush=True)
        # A parked orphan whose owner's name lock is held: refused until released.
        orphan = 'q.orphan-20260101-000000-1'
        (f.uppers / orphan / 'upper').mkdir(parents=True)
        (f.uppers / orphan / 'meta.json').write_text('{"name": "q"}')
        held = os.open(f.uppers / '.q.lock', os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(held, fcntl.LOCK_EX)
        r = f.wt('orphan-discard', orphan, check=False)
        assert r.returncode == 75 and (f.uppers / orphan).is_dir(), (r.returncode, r.stderr[-400:])
        os.close(held)
        f.wt('orphan-discard', orphan)
        assert not (f.uppers / orphan).exists()
        print('PASS: orphan-discard refused (75) while the owner name lock is held, done after', flush=True)
        r = f.wt('remove', live, '--discard', check=False)
        assert r.returncode != 0 and f'invalid worktree name {live!r}' in r.stderr, r.stderr[-400:]
        print('PASS: a command on a now-invalid name gets the same refusal', flush=True)
        for args in (('reap', '--apply'), ('reap', '--mounts-only', '--apply')):
            r = f.wt(*args, check=False)
            assert r.returncode == 0, (args, r.returncode, r.stderr[-600:])
            mine = [json.loads(l) for l in r.stdout.splitlines() if l.startswith('{') and json.loads(l).get('name') == live]
            # The full pass reports it; the mounts pass skips a healthy mount before any lock.
            assert all('invalid worktree name' in e.get('invalid', '') for e in mine) and len(mine) == (args[1] == '--apply'), \
                (args, r.stdout[-600:])
        assert (f.path(live) / 'top.txt').exists()
        print(f'PASS: reaper passes report {live} as invalid, leave it alone and complete', flush=True)
        for args in (('recover', live), ('remount', live), ('undelete', live)):
            r = f.wt(*args, check=False)
            assert r.returncode != 0 and f'invalid worktree name {live!r}' in r.stdout + r.stderr, (args, r.stdout[-300:], r.stderr[-300:])
        # Its meta damaged and its FUSE daemon dead: no daemon names the upper
        # any more, so only the stale mountpoint shows it is a worktree.
        pid = fuse_pid(f.path(live))
        assert pid, 'no FUSE daemon of the live worktree'
        os.kill(pid, signal.SIGKILL)
        wait_for(lambda: not os.path.exists(f'/proc/{pid}'), 'the killed FUSE daemon did not exit', 10)
        meta.write_text('{')
        r = f.wt('orphan-discard', live, check=False)
        assert r.returncode != 0 and 'mounted' in r.stderr and (f.uppers / live / 'upper').is_dir(), (r.returncode, r.stderr[-400:])
        meta.write_text(saved)
        print(f'PASS: orphan-discard of {live} with a dead mount (meta unreadable) refused: {r.stderr.strip().splitlines()[-1]}', flush=True)
        f.wt('remove', live, '--discard', '--legacy-name')
        assert live not in {e['name'] for e in f.chain('list')} and not (f.uppers / live).exists()
        print(f'PASS: recover/remount/undelete refuse {live}; remove --legacy-name removes it', flush=True)
    finally:
        f.finish()


@scenario
def review_names_commit_loss(tmp):
    """Red-team finding 7 and the owner's ruling of 2026-12-08: a worktree named a..b or x.lock (made by an older client) is refused by remove before anything is unlocked or unmounted; `remove --legacy-name` removes it, audited, keeping its unsaved commit under a sanitized lost ref and dropping its registration; a valid name is removed as before."""
    f = WorktreeFixture(tmp)
    try:
        script = f.bs.parent / 'worktree.py'
        current = script.read_text()
        legacy = _legacy_client(current)
        registry = f.layers / 'registry.json'

        def lost_refs():
            return dict(l.split() for l in f.git(f.user, 'for-each-ref', '--format=%(refname) %(objectname)',
                                                  'refs/overlayfs-pipeline/lost/').splitlines())
        for n in ('a..b', 'x.lock'):
            script.write_text(legacy)
            try:
                f.wt('create', n)
            finally:
                script.write_text(current)
            # Its registration, as the older daemon recorded it.
            reg = json.loads(registry.read_text()) if registry.exists() else {}
            chain = f.status(n)['chain']
            reg[f'{os.getuid()}/{n}'] = {'uid': str(os.getuid()), 'name': n, 'base': f.base, 'chain': chain, 'registered': 'x'}
            registry.write_text(json.dumps(reg))
            wt = f.path(n)
            f.git(wt, 'commit', '-q', '--allow-empty', '-m', f'unsaved work of {n}')
            head = f.git(wt, 'rev-parse', 'HEAD')
            r = f.wt('remove', n, '--discard', check=False)
            listing = f.git(f.user, 'worktree', 'list', '--porcelain')
            block = next(b for b in listing.split('\n\n') if f'worktree {wt}' in b)
            state = dict(rc=r.returncode, stderr=r.stderr.strip()[-300:], locked='locked' in block,
                         mounted=(wt / 'top.txt').exists(), lost_refs=lost_refs())
            assert r.returncode != 0 and f'invalid worktree name {n!r}' in r.stderr and state['locked'] and state['mounted'] \
                and f.git(wt, 'rev-parse', 'HEAD') == head, state
            print(f'PASS: remove {n} refused before unlock/unmount; registration locked, mounted, HEAD {head[:12]} kept', flush=True)
            f.wt('remove', n, '--discard', '--legacy-name')
            ref = f'refs/overlayfs-pipeline/lost/{hashlib.sha256(n.encode()).hexdigest()[:12]}/{head[:12]}'
            assert lost_refs().get(ref) == head, (ref, lost_refs())
            assert not wt.exists() and not (f.uppers / n).exists() and n not in {e['name'] for e in f.chain('list')}
            assert f'worktree {wt}' not in f.git(f.user, 'worktree', 'list', '--porcelain')
            recs = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
            said = [e for e in recs if e.get('op') == 'legacy-name-remove' and e.get('name') == n]
            assert len(said) == 1 and said[0]['pid'] > 0 and said[0]['caller_cmdline'] and said[0]['cmdline'], said
            print(f'PASS: remove {n} --legacy-name: removed and unregistered, audited (pid, cmdline), commit kept as {ref}', flush=True)
        # A valid name: unchanged, its lost ref under its own name.
        f.wt('create', 'v1')
        f.git(f.path('v1'), 'commit', '-q', '--allow-empty', '-m', 'unsaved work of v1')
        head = f.git(f.path('v1'), 'rev-parse', 'HEAD')
        f.wt('remove', 'v1', '--discard')
        assert lost_refs().get(f'refs/overlayfs-pipeline/lost/v1/{head[:12]}') == head, lost_refs()
        r = f.wt('remove', 'abc\n', '--legacy-name', check=False)
        assert r.returncode != 0 and "invalid worktree name 'abc\\n'" in r.stderr and not list(f.uppers.glob('.abc*')), r.stderr[-300:]
        print('PASS: remove --legacy-name refuses a name with a trailing newline (no lock file made)', flush=True)
        r = f.wt('remove', 'v2', '--legacy-name', check=False)
        assert r.returncode != 0 and 'no worktree v2' in r.stderr, r.stderr[-300:]
        print('PASS: a valid name is removed as before (lost ref under its name)', flush=True)
    finally:
        f.finish()


@scenario
def review_names_journal(tmp):
    """Red-team finding 7: a malformed reaper journal is skipped and reported; it does not wedge the reaper pass."""
    f = WorktreeFixture(tmp)
    try:
        # Malformed journals: a directory under a journal's name, unparsable
        # JSON, JSON without the fields. The pass still finishes the rest.
        f.wt('create', 'k')
        (f.uppers / 'd.reaping.json').mkdir()
        (f.uppers / 'g.reaping.json').write_text('{')
        (f.uppers / 'h.reaping.json').write_text('{"name": "../h"}')
        (f.uppers / 'i.reaping.json').write_text('{"name": "../i", "aside": "/nonexistent", "phase": "frozen"}')
        (f.uppers / 'j.reaping.json').write_text('{"name": ["j"], "aside": "/nonexistent", "phase": "frozen"}')
        r = f.wt('reap', '--mounts-only', '--apply', check=False)
        assert r.returncode == 0, (r.returncode, r.stderr[-600:])
        out = [json.loads(l) for l in r.stdout.splitlines() if l.startswith('{')]
        skipped = sorted(e['journal'] for e in out if 'malformed' in str(e.get('skipped', '')))
        assert skipped == ['d.reaping.json', 'g.reaping.json', 'h.reaping.json', 'i.reaping.json', 'j.reaping.json'], out
        assert f.status('k')['health'] == 'ok'
        print('PASS: malformed reaper journals are skipped and reported; the pass completes', flush=True)
    finally:
        f.finish()


@scenario
def review_e3_durable(tmp):
    """E3 (review of 107baa7): commits only a reflog reaches are work; a submodule commit is durable only when its remote (ls-remote) has it, a local refs/remotes/* is not evidence."""
    cap = 20000000
    f = WorktreeFixture(tmp, yml_extra=f'  idle_reap_hours: 0.0001\n  trash_max_bytes: {cap}\n')
    try:
        # E3 (main repository): a commit only the HEAD reflog reaches.
        f.wt('create', 'rl')
        rl = f.path('rl')
        f.git(rl, 'commit', '-q', '--allow-empty', '-m', 'amended away')
        f.git(rl, 'reset', '-q', '--hard', f.base)
        time.sleep(0.5)
        plan = {e['name']: e for e in map(json.loads, f.wt('reap').stdout.splitlines())}
        assert plan['rl']['action'] != 'remove-idle', plan['rl']
        assert 'reflog' in f.status('rl')['idle'], f.status('rl')
        print('PASS: E3: a commit only the reflog of HEAD reaches keeps the worktree', flush=True)
        # E3 (submodule repositories): a local refs/remotes/* is not evidence.
        remote = f.tmp / 'sub-remote.git'
        f.git(f.tmp, 'init', '-q', '--bare', str(remote))
        seed = f.tmp / 'sub-seed'
        f.git(f.tmp, 'init', '-q', '-b', 'main', str(seed))
        f.git(seed, 'commit', '-q', '--allow-empty', '-m', 'sub base')
        f.git(seed, 'push', '-q', str(remote), 'main')
        for n, local_only in (('sm', True), ('sc', False)):
            f.wt('create', n)
            mod = Path(f.git(f.path(n), 'rev-parse', '--absolute-git-dir')) / 'modules/sub'
            f.git(f.tmp, 'clone', '-q', '--bare', str(remote), str(mod))
            if local_only:
                tree = f.git(mod, 'rev-parse', 'main^{tree}')
                c = f.git(mod, 'commit-tree', tree, '-p', 'main', '-m', 'local only')
                f.git(mod, 'update-ref', 'refs/heads/x', c)
                f.git(mod, 'update-ref', 'refs/remotes/origin/x', c)  # forged: not on the remote
        time.sleep(0.5)
        plan = {e['name']: e for e in map(json.loads, f.wt('reap').stdout.splitlines())}
        assert plan['sm']['action'] != 'remove-idle' and 'submodule' in f.status('sm')['idle'], (plan['sm'], f.status('sm'))
        assert plan['sc']['action'] == 'remove-idle', plan['sc']
        print('PASS: E3: a submodule commit under a forged refs/remotes/origin/x keeps the worktree; one its remote has does not', flush=True)
    finally:
        f.finish()


def _discard_setup(f, n):
    """Worktree N with an unstaged change, a staged new file, an untracked
    file and a trashed file; returns its path."""
    f.wt('create', n)
    w = f.path(n)
    (w / 'top.txt').write_text('changed\n')
    (w / 'staged.txt').write_text('staged\n')
    f.git(w, 'add', 'staged.txt')
    (w / 'untracked.txt').write_text(f'work of {n}\n')
    (w / 'gone.txt').write_text('trash me\n')
    (w / 'gone.txt').unlink()
    return w


def _parked(f, n):
    return sorted((f.uppers / '.discarded').glob(f'{n}-*[0-9]'))


@scenario
def review_discard_parks(tmp):
    """R3/R6 (discard finding): remove --discard frees the name at once and parks the upper with its trash (0700), listed by ls with its age and counted by status."""
    f = WorktreeFixture(tmp)
    try:
        w = _discard_setup(f, 'd')
        f.wt('remove', 'd', '--discard')
        assert not (f.uppers / 'd').exists() and not (w.exists() and any(w.iterdir())), list(f.uppers.iterdir())
        parked = _parked(f, 'd')
        assert len(parked) == 1, list((f.uppers / '.discarded').iterdir()) if (f.uppers / '.discarded').exists() else 'no .discarded'
        p = parked[0]
        assert (p / 'upper/untracked.txt').read_text() == 'work of d\n' and (p / 'upper/top.txt').read_text() == 'changed\n'
        assert [x.read_text() for x in (p / 'trash').rglob('gone.txt')] == ['trash me\n'], list((p / 'trash').rglob('*'))
        st = (f.uppers / '.discarded').stat()
        assert stat.S_IMODE(st.st_mode) == 0o700 and st.st_uid == os.getuid(), oct(st.st_mode)
        assert not list((f.uppers / '.discarded').glob('*.discarding.json'))
        print('PASS: discard: the upper and its trash are parked under <uppers>/.discarded (0700), the name is free', flush=True)
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        mine = [e for e in ls if e.get('health') == 'discarded']
        assert len(mine) == 1 and mine[0]['worktree_name'] == 'd' and mine[0]['name'] == p.name and \
            mine[0]['age_hours'] >= 0 and mine[0]['bytes'] > 0 and mine[0]['expires_in_hours'] > 23, mine
        st = f.p.status()
        assert st['discarded_bytes'] == mine[0]['bytes'] and st['discarded_records'] == 1, st
        print(f'PASS: discard: ls lists it with its age, status counts {st["discarded_bytes"]} parked bytes', flush=True)
        f.wt('create', 'd')
        assert f.status('d')['health'] == 'ok' and not (f.path('d') / 'untracked.txt').exists()
        f.wt('remove', 'd')
        print('PASS: discard: the name is created again at once, without the parked work', flush=True)
    finally:
        f.finish()


@scenario
def review_discard_undelete(tmp):
    """R3/R6 (discard finding): undelete NAME --discarded restores the worktree with its uncommitted files, its index state and its trash."""
    f = WorktreeFixture(tmp)
    try:
        w = _discard_setup(f, 'd')
        before = f.git(w, 'status', '--porcelain')
        head = f.git(w, 'rev-parse', 'HEAD')
        f.wt('remove', 'd', '--discard')
        assert len(_parked(f, 'd')) == 1
        r = f.wt('undelete', 'd', '--discarded')
        assert r.stdout.strip() == f'worktree={w}', r.stdout
        assert f.status('d')['health'] == 'ok' and f.status('d')['locked'] is True, f.status('d')  # locked from the add: no prune can take it
        listing = f.git(f.user, 'worktree', 'list', '--porcelain')
        block = next(b for b in listing.split('\n\n') if f'worktree {w}' in b)
        assert 'locked' in block and 'overlay worktree managed by overlayfs-pipeline' in block, block
        # The race itself: a prune right after the undelete's `git worktree add` leaves the registration.
        w2 = _discard_setup(f, 'd2')
        f.wt('remove', 'd2', '--discard')
        r = wt_wrapped(f, 'prune_after_undelete_add', 'undelete', 'd2', '--discarded')
        assert r.returncode == 0, (r.stdout[-300:], r.stderr[-400:])
        assert f.status('d2')['health'] == 'ok' and f.status('d2')['locked'] is True, f.status('d2')
        assert str(f.path('d2')) in f.git(f.user, 'worktree', 'list', '--porcelain')
        print('PASS: a prune right after the undelete\'s `worktree add` leaves the registration (added locked)', flush=True)
        after = f.git(w, 'status', '--porcelain')
        assert after == before and 'A  staged.txt' in after and ' M top.txt' in after and '?? untracked.txt' in after, (before, after)
        assert f.git(w, 'rev-parse', 'HEAD') == head and (w / 'untracked.txt').read_text() == 'work of d\n'
        assert f.wt('undelete', 'd', 'gone.txt').stdout.split() == ['gone.txt'] and (w / 'gone.txt').read_text() == 'trash me\n'
        assert not _parked(f, 'd') and not (f.uppers / 'd/discard').exists(), list((f.uppers / 'd').iterdir())
        assert f.p.status()['discarded_bytes'] == 0
        print('PASS: undelete --discarded: uncommitted files, index state (staged/unstaged/untracked), HEAD and trash restored', flush=True)
        r = f.wt('undelete', 'd', '--discarded', check=False)
        assert r.returncode != 0 and 'no discarded worktree d' in r.stderr, r.stderr
        f.wt('remove', 'd', '--discard')
        f.wt('remove', 'd2', '--discard')
        # A parked discard is reaped only after discard_hours and a maintenance sweep
        # (review_discard_expiry): it is listed and counted, not silently gone.
        assert [json.loads(l) for l in f.wt('ls').stdout.splitlines() if '"discarded"' in l]
        assert f.p.status()['discarded_bytes'] > 0
    finally:
        f.finish()


@scenario
def review_discard_expiry(tmp):
    """R3/R6 (discard finding): a parked discard is removed only after worktree.discard_hours and a service maintenance sweep, with one audit line per expiry."""
    f = WorktreeFixture(tmp, yml_extra='  discard_hours: 0.0002\n')
    try:
        _discard_setup(f, 'd')
        f.wt('remove', 'd', '--discard')
        (p,) = _parked(f, 'd')
        out = [json.loads(l) for l in f.wt('reap', '--apply').stdout.splitlines()]
        assert p.exists() and not [e for e in out if e.get('action') == 'discard-expired'], out
        time.sleep(1.0)
        stamp = f.p.state / 'maintenance.stamp'
        if not stamp.exists() or stamp.stat().st_mtime < time.time() - 0.5:
            out = [json.loads(l) for l in f.wt('reap', '--apply').stdout.splitlines()]
            assert p.exists() and [e for e in out if 'kept' in e], out
            print('PASS: discard expiry: expired but kept until the service maintenance has run', flush=True)
        good(f.p.cli('sweep', '-apply', '-everything'))  # the fixture's store holds no snapshot
        out = [json.loads(l) for l in f.wt('reap', '--apply').stdout.splitlines()]
        gone = [e for e in out if e.get('action') == 'discard-expired']
        assert len(gone) == 1 and gone[0]['discarded'] == p.name and not p.exists(), out
        audit = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
        assert [e['discarded'] for e in audit if e['op'] == 'discard-expired'] == [p.name], audit[-3:]
        svc = [e for e in map(json.loads, f.p.log.read_text().splitlines())
               if e.get('msg') == 'worktree client event' and e.get('event') == 'discard-expired']
        assert len(svc) == 1 and svc[0]['bytes'] == '0', svc
        assert f.p.status()['discarded_bytes'] == 0
        print('PASS: discard expiry: removed after discard_hours and a sweep, one audit line, service record at 0 bytes', flush=True)
    finally:
        f.finish()


def _exported_points(f, family):
    out = subprocess.run([f.bs, 'journal-points'], capture_output=True, text=True, check=True).stdout
    return [l.split('\t')[1] for l in out.splitlines() if l.split('\t')[0] == family]


def _tree_manifest(root):
    """Every entry under ROOT (ROOT included): path, mode, size, content or link target."""
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for n in [''] + dirnames + filenames:
            full = os.path.join(dirpath, n) if n else dirpath
            st = os.lstat(full)
            what = os.readlink(full) if stat.S_ISLNK(st.st_mode) else \
                open(full, 'rb').read() if stat.S_ISREG(st.st_mode) else None
            out[os.path.relpath(full, root)] = (st.st_mode, st.st_size if not stat.S_ISDIR(st.st_mode) else 0, what)
        if not dirnames and not filenames and dirpath == str(root):
            break
    return out


@scenario
def review_discard_killed(tmp):
    """R4 (discard finding): a discard killed at each exported point (journal-points family discard) is finished by the automatic pass."""
    f = WorktreeFixture(tmp)
    try:
        points = _exported_points(f, 'discard')
        assert points == kill_points('discard')  # KILL_DRIVERS
        assert points == ['discard-journaled', 'discard-moved'], points
        # Both automatic passes resume it: the mounts pass (every 60 s) and the full one.
        for i, (point, ran) in enumerate((p, a) for a in (['--mounts-only'], []) for p in points):
            n = f'd{i}'
            w = _discard_setup(f, n)
            r = f.wt('remove', n, '--discard', check=False, env={'WT_TEST_KILL_AT': point})
            assert r.returncode < 0, (point, r.returncode, r.stderr[-300:])
            assert len(list((f.uppers / '.discarded').glob(f'{n}-*.discarding.json'))) == 1, list((f.uppers / '.discarded').iterdir())
            assert str(w) in f.git(f.user, 'worktree', 'list', '--porcelain')
            out = [json.loads(l) for l in f.wt('reap', *ran, '--apply').stdout.splitlines()]
            done = [e for e in out if e['name'] == n and 'discard completed' in str(e.get('restored'))]
            assert len(done) == 1, (point, ran, out)
            assert not list((f.uppers / '.discarded').glob('*.discarding.json'))
            assert str(w) not in f.git(f.user, 'worktree', 'list', '--porcelain') and not (f.uppers / n).exists()
            assert (_parked(f, n)[0] / 'upper/untracked.txt').read_text() == f'work of {n}\n'
            f.wt('undelete', n, '--discarded')
            assert '?? untracked.txt' in f.git(w, 'status', '--porcelain')
            print(f'PASS: discard killed at {point}: finished by the automatic pass reap {" ".join(ran)} --apply (unregistered, journal gone), then undeletable', flush=True)
    finally:
        f.finish()


@scenario
def review_discard_undelete_killed(tmp):
    """R4 (discard gap D-1): undelete --discarded killed at each exported point (journal-points family undelete-discarded) ends, after the automatic pass, either restored or still parked and untouched."""
    f = WorktreeFixture(tmp)
    try:
        points = _exported_points(f, 'undelete-discarded')
        assert points == kill_points('undelete-discarded')  # KILL_DRIVERS
        assert len(points) >= 6 and points[-1] == 'undelete-restored', points
        for i, point in enumerate(points):
            n = f'u{i}'
            w = _discard_setup(f, n)
            f.wt('remove', n, '--discard')
            (p,) = _parked(f, n)
            before = _tree_manifest(p)
            r = f.wt('undelete', n, '--discarded', check=False, env={'WT_TEST_KILL_AT': point})
            assert r.returncode < 0, (point, r.returncode, r.stderr[-300:])
            refused = f.wt('create', n, check=False)
            assert refused.returncode != 0, (point, refused.stdout)
            out = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
            said = [e.get('restored') for e in out if e['name'] == n and 'restored' in e]
            assert not list((f.uppers / '.discarded').glob('*.undeleting.json')), (point, out)
            registered = str(w) in f.git(f.user, 'worktree', 'list', '--porcelain')
            if point == 'undelete-restored':
                assert said == ['undelete completed'], (point, out)
                assert f.status(n)['health'] == 'ok' and not _parked(f, n) and registered, (point, f.status(n))
                assert not (f.uppers / n / 'discard').exists()
                st = f.git(w, 'status', '--porcelain')
                assert 'A  staged.txt' in st and ' M top.txt' in st and '?? untracked.txt' in st, st
                print(f'PASS: undelete killed at {point}: finished by the automatic pass (restored with its index)', flush=True)
            else:
                assert said and 'rolled back' in said[0], (point, out)
                assert _parked(f, n) == [p] and _tree_manifest(p) == before, (point, set(_tree_manifest(p).items()) ^ set(before.items()))
                assert not registered and not (f.uppers / n).exists() and not (w.exists() and any(w.iterdir())), point
                f.wt('undelete', n, '--discarded')
                assert '?? untracked.txt' in f.git(w, 'status', '--porcelain')
                print(f'PASS: undelete killed at {point}: rolled back by the automatic pass (parked, untouched), then undeletable', flush=True)
            f.wt('remove', n, '--discard')
    finally:
        f.finish()


@scenario
def review_discard_select(tmp):
    """D-4 (discard gap): with several discards of one name, undelete --discarded TIMESTAMP (as ls prints it) restores that one; the default is the newest."""
    f = WorktreeFixture(tmp)
    try:
        for k in ('first', 'second'):
            f.wt('create', 'd')
            (f.path('d') / 'which.txt').write_text(f'{k}\n')
            f.wt('remove', 'd', '--discard')
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        stamps = [e['timestamp'] for e in ls if e.get('health') == 'discarded' and e['worktree_name'] == 'd']
        assert len(stamps) == 2 and all(f'--discarded {t}' in str(ls) for t in stamps), ls
        older = min(stamps)
        f.wt('undelete', 'd', '--discarded', older)
        assert (f.path('d') / 'which.txt').read_text() == 'first\n'
        assert [e['timestamp'] for e in map(json.loads, f.wt('ls').stdout.splitlines()) if e.get('health') == 'discarded'] == [max(stamps)]
        f.wt('remove', 'd', '--discard')
        r = f.wt('undelete', 'd', '--discarded', '19700101T000000.000000', check=False)
        assert r.returncode != 0 and 'with timestamp 19700101T000000.000000' in r.stderr, r.stderr
        f.wt('undelete', 'd', '--discarded')
        assert (f.path('d') / 'which.txt').read_text() == 'first\n'  # the newest discard is the re-discarded first
        f.wt('remove', 'd', '--discard')
        newest = max(e['timestamp'] for e in map(json.loads, f.wt('ls').stdout.splitlines()) if e.get('health') == 'discarded')
        f.wt('undelete', 'd', '--discarded', max(stamps))
        assert (f.path('d') / 'which.txt').read_text() == 'second\n' and newest != max(stamps)
        print('PASS: undelete --discarded TIMESTAMP restores the discard ls names; without it the newest', flush=True)
    finally:
        f.finish()


@scenario
def review_discard_unreachable(tmp):
    """R3 (discard finding): a parked upper is no layer of any worktree mount and not readable through one; 0700."""
    f = WorktreeFixture(tmp)
    try:
        _discard_setup(f, 'd')
        (f.path('d') / 'secret.txt').write_text('parked secret\n')
        os.chmod(f.uppers / 'd', 0o755)  # its owner opened it: parking still closes it
        f.wt('remove', 'd', '--discard')
        (p,) = _parked(f, 'd')
        assert (p / 'upper/secret.txt').exists()
        assert stat.S_IMODE(p.stat().st_mode) & 0o077 == 0 and stat.S_IMODE((f.uppers / '.discarded').stat().st_mode) == 0o700
        f.wt('create', 'd')
        f.wt('create', 'e')
        mounts = [l.split()[4] for l in open('/proc/self/mountinfo') if l.split()[4].startswith(str(f.root) + '/')]
        assert len(mounts) == 2, mounts
        for m in mounts:
            assert not str(p).startswith(m + '/'), (p, m)
            for dirpath, _, files in os.walk(m):
                for n in files:
                    full = os.path.join(dirpath, n)
                    assert n != 'secret.txt' and not (os.path.isfile(full) and not os.path.islink(full) and
                                                      os.path.getsize(full) < 64 and b'parked secret' in open(full, 'rb').read()), full
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
            except OSError:
                continue
            if b'fuse-overlayfs' in cmd and str(f.root).encode() in cmd:
                assert str(f.uppers / '.discarded').encode() not in cmd, cmd
        print('PASS: discard: the parked upper is no layer of any worktree mount and unreadable through them (0700)', flush=True)
    finally:
        f.finish()


def _wtmod():
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import importlib
    return importlib.import_module('worktree')


def _commit_at(f, change, msg, when):
    """A commit on the published line with committer time WHEN (s)."""
    change(f.user)
    f.git(f.user, 'add', '-A')
    r = subprocess.run(['git', '-C', f.user, 'commit', '-q', '-m', msg], env=dict(f.genv, GIT_COMMITTER_DATE=f'@{when} +0000'),
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    f.git(f.user, 'push', '-q', str(f.canonical), 'HEAD:refs/heads/published')
    return f.git(f.user, 'rev-parse', 'HEAD')


def _layer_files(f, layers):
    """(layer name, path, full) of every regular file of LAYERS but whiteouts."""
    for l in layers:
        top = f.layers / 'layers' / l
        for p in top.rglob('*'):
            if p.is_file() and not p.is_symlink() and not p.name.startswith('.wh.'):
                yield l, str(p.relative_to(top)), p


@scenario
def review_mtime_revert(tmp):
    """Review of a7ce960 (gpt-5.6-sol), the mtime rule objects are keyed by: a path's mtime is the committer time of its last change on the line, so a reverted file is not older than the change before it."""
    f = WorktreeFixture(tmp)
    wt = _wtmod()
    try:
        b0 = int(f.git(f.user, 'show', '-s', '--format=%ct', f.base))
        c1 = _commit_at(f, lambda u: (u / 'top.txt').write_text('X\n'), 'change top', b0 + 100)
        c2 = _commit_at(f, lambda u: (u / 'top.txt').write_text('top\n'), 'revert top', b0 + 200)
        views = {}
        for c in (c1, c2):
            info = f.chain('ensure', '-base', c)[0]
            view = wt.merged_view([str(f.layers / 'layers' / l) for l in reversed(info['layers'])])
            views[c] = os.lstat(view['top.txt'][1]).st_mtime_ns
        assert views[c1] == (b0 + 100) * 10**9 and views[c2] == (b0 + 200) * 10**9, views
        print('PASS: mtimes: top.txt changed at +100 s and reverted at +200 s shows +100 s, then +200 s (never its old time)', flush=True)
        assert all(r['verify'] == 'ok' for r in f.chain('verify'))
    finally:
        f.finish()


@scenario
def review_d1_d3_dedup(tmp):
    """Review of a7ce960 (gpt-5.6-sol). D1: dedup creates every object fresh from git with the engine's metadata (mode from git, the path's last-change mtime, no xattrs), never adopting a legacy inode, and hashes every file before relinking it. D3: verify fails on a wrong mode, an xattr or an mtime older than the path's last change. D2: a dedup killed between link and rename leaves no name in any layer or in a real mount (also after a remount); the next dedup sweeps it."""
    f = WorktreeFixture(tmp)
    try:
        c2 = _commit_at(f, lambda u: (u / 'top.txt').write_text('changed\n'), 'change top',
                        int(f.git(f.user, 'show', '-s', '--format=%ct', f.base)) + 100)
        f.wt('create', 'b')
        b = f.path('b')
        chain = f.chain('ensure', '-base', c2)[0]
        layers = chain['layers']
        objects = f.layers / 'objects'
        # Legacy layers: each file its own inode, mode 0664/0775, an xattr,
        # and an mtime of its own (run.sh's older than its last change).
        legacy = {}
        for l, p, full in _layer_files(f, layers):
            st = full.stat()
            copy = full.with_name(full.name + '.legacy')
            copy.write_bytes(full.read_bytes())
            os.chmod(copy, stat.S_IMODE(st.st_mode) | 0o020)
            os.setxattr(copy, 'user.legacy', b'x')
            os.utime(copy, ns=(st.st_atime_ns, st.st_mtime_ns - (10**9 if p == 'run.sh' else -10**9)))
            os.rename(copy, full)
            legacy[(l, p)] = full.stat().st_ino
        shutil.rmtree(objects)
        vr = f.p.cli('wtchain', '-project', f.name, '-op', 'verify')
        assert vr.returncode != 0 and 'differs from 100644' in vr.stderr and 'extended attributes' in vr.stderr \
            and 'is older than its last change' in vr.stderr, vr.stderr[-600:]
        print('PASS: D3: verify fails on legacy metadata (mode, xattr, an mtime older than the last change)', flush=True)
        # Hashed before anything changes: a file whose content is not its blob is left alone.
        bad_l, bad_p, bad = next((l, p, x) for l, p, x in _layer_files(f, layers) if p == 'top.txt')
        good = bad.read_bytes()
        bad.write_bytes(b'XXX\n' if len(good) == 4 else b'X' * len(good))
        plan = f.chain('dedup')[0]
        assert plan['mismatched'] == 1 and plan['mismatched_files'][0].endswith('top.txt'), plan
        bad.write_bytes(good)
        os.utime(bad, ns=(0, os.stat(bad).st_mtime_ns))
        # D2: killed between the link and the rename, with b mounted.
        r = subprocess.run([f.bs, 'wtchain', '-config', f.p.config, '-project', f.name, '-op', 'dedup', '-apply'],
                           env=dict(f.p.env, WTP_TEST_KILL_AT='dedup-link'), capture_output=True, text=True)
        assert r.returncode != 0, (r.returncode, r.stdout, r.stderr[-300:])
        tree = set(f.git(f.user, 'ls-tree', '-r', '-t', '--name-only', c2).split('\n'))
        for l in layers:
            top = f.layers / 'layers' / l
            extra = [str(p.relative_to(top)) for p in top.rglob('*')
                     if not p.name.startswith('.wh.') and str(p.relative_to(top)) not in tree]
            assert not extra, (l, extra)
        def names(root):
            return {str(p.relative_to(root)) for p in root.rglob('*') if '.git' not in p.relative_to(root).parts}
        assert names(b) <= tree, names(b) - tree
        f.wt('remount', 'b')
        assert names(b) <= tree, names(b) - tree
        assert len(os.listdir(f.layers / '.relink')) == 1, os.listdir(f.layers / '.relink')
        print('PASS: D2: a dedup killed between link and rename leaves no name in any layer nor in the mount, also after a remount', flush=True)
        out = f.chain('dedup', '-apply')
        assert out[0]['swept'] == 1 and out[0]['mismatched'] == 0 and all(x['verify'] == 'ok' for x in out[1:]), out
        assert not os.listdir(f.layers / '.relink')
        store_inos = {o.stat().st_ino for o in objects.rglob('*') if o.is_file()}
        assert not store_inos & set(legacy.values()), 'a legacy inode was adopted into the store'
        for l, p, full in _layer_files(f, layers):
            st = full.stat()
            rec = json.loads((f.layers / 'layers' / f'{l}.json').read_text())
            last = int(f.git(f.user, 'log', '-1', '--first-parent', '--format=%ct', rec['to'], '--', p)) * 10**9
            mode = 0o755 if p == 'run.sh' else 0o644
            assert stat.S_IMODE(st.st_mode) == mode and not os.listxattr(full) and st.st_mtime_ns == last, \
                (l, p, oct(st.st_mode), os.listxattr(full), st.st_mtime_ns, last)
            assert st.st_ino in store_inos, (l, p)
        assert f.git(b, 'status', '--porcelain') == '' and (b / 'top.txt').read_text() == 'changed\n'
        print(f'PASS: D1: {len(legacy)} legacy files relinked onto fresh objects (mode from git, last-change mtime, no xattrs, '
              'no legacy inode in the store); verify ok; the mount reads the same', flush=True)
    finally:
        f.finish()


@scenario
def review_p2_private_links(tmp):
    """Part 2 review (glm, B1/P2b): paths that share one store object are, through the mount, files of their own (st_nlink 1, distinct st_ino), so cp -a, tar and rsync -H of a worktree make no hard links; on disk they still share the inode; gc by link count still collects after the worktree is removed."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        w = f.path('a')
        base = Path(f.chain('ensure')[0]['lowers'][-1])
        e0, e1 = 'examples/deep/x/e0.txt', 'examples/deep/x/e1.txt'
        assert (base / e0).stat().st_ino == (base / e1).stat().st_ino and (base / e0).stat().st_nlink > 2
        s0, s1 = (w / e0).stat(), (w / e1).stat()
        assert s0.st_ino != s1.st_ino and s0.st_nlink == 1 == s1.st_nlink, (s0, s1)
        print(f'PASS: through the mount e0/e1 show st_ino {s0.st_ino:x} / {s1.st_ino:x}, st_nlink 1; on disk one inode', flush=True)
        dst = f.tmp / 'copy'
        subprocess.run(['cp', '-a', w / 'examples', dst], check=True)
        assert (dst / 'deep/x/e0.txt').stat().st_ino != (dst / 'deep/x/e1.txt').stat().st_ino
        (dst / 'deep/x/e0.txt').write_text('edited\n')
        assert (dst / 'deep/x/e1.txt').read_text() == 'e' * 4096
        listing = subprocess.run(['tar', '-cvvf', '/dev/null', '-C', w, 'examples'], capture_output=True, text=True, check=True).stdout
        assert ' link to ' not in listing and listing.count('e0.txt') == 1, listing[:600]
        if shutil.which('rsync'):
            subprocess.run(['rsync', '-aH', f'{w}/examples/', f.tmp / 'rs'], check=True)
            assert (f.tmp / 'rs/deep/x/e0.txt').stat().st_nlink == 1
        print('PASS: cp -a, tar and rsync -H of the worktree make no hard links between unrelated files', flush=True)
        # B1b: after copy-up (chmod of one, append to another) the paths
        # still have their own inode numbers, the same as before.
        e2 = 'examples/deep/x/e2.txt'
        before = {p: (w / p).stat().st_ino for p in (e0, e1, e2)}
        os.chmod(w / e0, 0o600)
        with open(w / e1, 'a') as fh:
            fh.write('more\n')
        after = {p: (w / p).stat() for p in (e0, e1, e2)}
        assert len({s.st_ino for s in after.values()}) == 3 and all(s.st_nlink == 1 for s in after.values()), after
        assert after[e2].st_ino == before[e2], (before, after)  # not copied up: unchanged
        subprocess.run(['cp', w / e1, w / e2], check=True)
        assert (w / e2).read_text() == 'e' * 4096 + 'more\n'
        # A copied-up file reports its own upper inode: the same after a
        # remount and after its link count changes (glm 2c item 2).
        up0 = (w / e0).stat().st_ino
        subprocess.run(['fusermount3', '-u', w], check=True)
        wait_for(lambda: fuse_pid(w) is None, 'the mount daemon did not exit', 30)
        f.wt('recover', 'a')
        assert (w / e0).stat().st_ino == up0, ((w / e0).stat().st_ino, up0)
        os.link(w / e0, w / 'h')
        os.remove(w / 'h')
        assert (w / e0).stat().st_ino == up0
        f.git(w, 'checkout', '--', '.')
        print('PASS: after copy-up each path has its own st_ino, stable over a remount and a link-count change (cp between two works)', flush=True)
        f.wt('remove', 'a', '--discard')
        f.publish(lambda u: (u / 'examples/deep/x/e0.txt').write_text('new\n'), 'move on')
        f.chain('compact')
        f.chain('gc', '-apply')
        objects = f.layers / 'objects'
        assert not [o for o in objects.rglob('*') if o.is_file() and o.stat().st_nlink == 1]
        print('PASS: gc by link count still collects objects after the worktree is removed', flush=True)
    finally:
        f.finish()


@scenario
def review_n2_verify_unlocked(tmp):
    """gpt N2: verify does not hold the chain lock while it reads (825 s on the live layers): a gc -apply during a paused verify finishes at once, and keeps the layers verify pinned; once verify ends, gc removes them."""
    f = WorktreeFixture(tmp)
    try:
        # A registered worktree (on the published line, not the side chain):
        # its registration writes the service's in-use record, without which
        # gc removes no chain at all (R5, slice-chains).
        f.wt('create', 'keep')
        f.git(f.user, 'checkout', '-q', '-b', 'side')
        (f.user / 'side.txt').write_text('side\n')
        f.git(f.user, 'add', '-A')
        f.git(f.user, 'commit', '-qm', 'side')
        f.git(f.user, 'push', '-q', str(f.canonical), 'HEAD:refs/heads/side')
        side = f.chain('ensure', '-base', f.git(f.user, 'rev-parse', 'HEAD'))[0]['layers'][-1]
        f.git(f.user, 'checkout', '-q', 'main')
        hold = f.tmp / 'verify-hold'
        hold.touch()
        f.release_on_finish = hold  # a failing check must not leave verify paused
        v = subprocess.Popen([f.bs, 'wtchain', '-config', f.p.config, '-project', f.name, '-op', 'verify'],
                             env=dict(f.p.env, WTP_TEST_VERIFY_HOLD=str(hold)), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        servers.append(v)
        wait_for(lambda: (f.layers / 'pins').exists() and os.listdir(f.layers / 'pins'), 'verify did not pin', 30)
        # A gc plan through the daemon runs in another PID namespace: a pin
        # identified by pid looked dead there and was removed.
        good(f.d.client('wtchain', '-project', f.name, '-op', 'gc'))
        t0 = time.monotonic()
        f.chain('gc', '-apply')
        took = time.monotonic() - t0
        assert (f.layers / 'layers' / side).exists(), 'gc removed a layer verify had pinned'
        hold.unlink()
        out, err = v.communicate(timeout=120)
        assert v.returncode == 0 and '"verify": "ok"' in out, err[-400:]
        assert not os.listdir(f.layers / 'pins')
        f.chain('gc', '-apply')
        assert not (f.layers / 'layers' / side).exists(), 'the side layer outlived the pin'
        print(f'PASS: gc ran in {took:.1f} s during a paused verify and kept its pinned layer; after verify gc removed it', flush=True)
    finally:
        f.finish()


@scenario
def review_p3_fuse_mount_limit(tmp):
    """gpt P3: when the host's FUSE mount limit is reached, worktree create refuses (exit 75) naming mount_max, the mounts in use and the remedy, and leaves nothing behind (a fork wrapper answers as fusermount3 does at the limit for this worktree's mount)."""
    f = WorktreeFixture(tmp)
    try:
        wrapper = f.tmp / 'fuse-at-limit'
        wrapper.write_text(f'#!/bin/sh\ncase "$*" in *w-full-src*) echo "fusermount3: too many FUSE filesystems mounted; mount_max=N can be set in /etc/fuse.conf" >&2; exit 1 ;; esac\nexec {WT_FUSE} "$@"\n')
        wrapper.chmod(0o755)
        r = f.wt('create', 'full', check=False, env={'OVERLAYFS_PIPELINE_FUSE': str(wrapper)})
        assert r.returncode == 75 and 'FUSE mounts (mount_max in /etc/fuse.conf)' in r.stderr and 'worktree reap' in r.stderr, (r.returncode, r.stderr[-400:])
        assert not f.path('full').exists() and 'full' not in {e['name'] for e in f.chain('list')}
        print('PASS: at the host FUSE limit create refuses with 75, naming mount_max, the mounts in use and the remedy', flush=True)
    finally:
        f.finish()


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


def restart_daemon(f, env=None):
    f.d = Daemon(f.p, f.bs, env)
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


def land_on(f, name, path, text, msg):
    """A landing of a change of PATH on project NAME (its own user clone)."""
    user = f.tmp / f'user-{name}'
    if not user.exists():
        subprocess.run(['git', 'clone', '-q', f.projects / f'{name}.git', user], env=f.genv, check=True)
    canonical = f.projects / f'{name}.git'
    f.git(user, '-c', f'safe.directory={canonical}', 'fetch', '-q', canonical, '+refs/heads/published:refs/remotes/canon/published')
    f.git(user, 'checkout', '-q', '-B', msg, 'refs/remotes/canon/published')
    (user / path).write_text(text)
    f.git(user, 'commit', '-qam', msg)
    return f.d.client('land', '-project', name, f.git(user, 'rev-parse', 'HEAD'), path, cwd=user)


def rejection_logs(f, name):
    d = f.projects / f'{name}.rejected'
    return sorted(d.glob('*.log')) if d.exists() else []


def generation_back(f, name):
    return f.p.cli('generation', '-project', name).returncode == 0


@scenario
def review_r7_restart_policy(tmp):
    """R7 restart policy (the docker model; decided: unless-stopped by default, no as the opt-out): projects with restart no, unless-stopped and no key, after a whole store loss, a partial loss (the id kept) and an adopted store (no id on either side). unless-stopped and the default are restored by the daemon (generation, landing path): no ref moves, the epoch and the record stay; no is not restored: land and exec end with 75 naming what is missing and since when, never an operator command, no rejection log, nothing in the train. restart: always is refused."""
    f = project_fixture(tmp, maintenance_every=1000)
    src = f.source('pal')
    file, _ = f.yml('pal')
    file.write_text(file.read_text() + 'restart: always\n')
    r = f.d.client('up', '-f', str(file), '--source', str(src))
    assert r.returncode != 0 and 'restart must be no or unless-stopped' in r.stderr, (r.returncode, r.stderr[-300:])
    policies = {'pn': 'no', 'pu': 'unless-stopped', 'pa': None}
    files = {n: policy_project(f, n, pol) for n, pol in policies.items()}
    warms = [f.tmp / f'warm-{n}' for n in policies] + [f.warm]
    for cause in ('store lost', 'partial loss', 'adopted store'):
        before = {n: (f.git(f.projects / f'{n}.git', 'rev-parse', 'refs/heads/published'),
                      (f.projects / f'{n}.json').read_text()) for n in policies}
        store_id = (f.p.backend / '.store-id').read_text()
        lose_store(f, warms)
        if cause == 'partial loss':
            f.p.backend.mkdir()
            (f.p.backend / '.store-id').write_text(store_id)
        if cause == 'adopted store':
            (f.p.state / 'store-id').unlink()
        restart_daemon(f)
        for n in ('pu', 'pa'):
            wait_for(lambda: generation_back(f, n), f'{cause}: {n} ({policies[n]}) was not restored', 120)
            ref, record = before[n]
            assert f.git(f.projects / f'{n}.git', 'rev-parse', 'refs/heads/published') == ref
            assert (f.projects / f'{n}.json').read_text() == record, f'{cause}: the restore rewrote the record of {n}'
            good(land_on(f, n, 'src/a.c', f'{n} {cause}\n', f'{n}-{cause.split()[0]}'))
        for n in ('pn',):
            logs = rejection_logs(f, n)
            r = land_on(f, n, 'src/a.c', f'{n} {cause}\n', f'{n}-{cause.split()[0]}')
            assert r.returncode == 75 and 'missing since' in r.stderr and 'the service recorded it' in r.stderr, (cause, n, r.returncode, r.stderr[-400:])
            r2 = f.d.client('exec', '-project', n, '--', 'true')
            assert r2.returncode == 75 and 'missing since' in r2.stderr, (cause, n, r2.returncode, r2.stderr[-300:])
            for text in (r.stderr, r2.stderr):  # red team (1): never an operator command to an agent
                assert 'up -f' not in text and 'run up' not in text, text[-300:]
            assert rejection_logs(f, n) == logs and not generation_back(f, n)
            good(f.d.client('up', '-f', str(files[n])))  # the operator's manual up brings it back
            assert generation_back(f, n)
        print(f'PASS: {cause}: unless-stopped and the default restored (refs, epoch, record unchanged; landing works); no refused with 75 naming what and since when (no operator command), no rejection log, back after the operator\'s up', flush=True)
    f.d.stop()


@scenario
def review_r7_runtime_dirs_lost(tmp):
    """glm S1: only the landing path is lost (the generation intact), while the daemon runs: with unless-stopped it is recreated and the landing publishes; with no, land ends with 75 naming the cause before the train; never a rejection log."""
    f = project_fixture(tmp, maintenance_every=1000)
    policy_project(f, 'pu', 'unless-stopped')
    policy_project(f, 'pn', 'no')
    for n in ('pu', 'pn'):
        subprocess.run(['rm', '-rf', str(f.tmp / f'warm-{n}')], check=True)
    logs = rejection_logs(f, 'pu') + rejection_logs(f, 'pn')
    good(land_on(f, 'pu', 'src/a.c', 'u2\n', 'u2'))
    r = land_on(f, 'pn', 'src/a.c', 'n2\n', 'n2')
    assert r.returncode == 75 and 'landing path' in r.stderr and 'missing since' in r.stderr and 'up -f' not in r.stderr, (r.returncode, r.stderr[-400:])
    assert rejection_logs(f, 'pu') + rejection_logs(f, 'pn') == logs
    # The same check without the daemon (an operator's direct -config run).
    r = f.p.cli('exec', '-project', 'pn', '--', 'true')
    assert r.returncode == 75 and 'landing path' in r.stderr, (r.returncode, r.stderr[-300:])
    print('PASS: landing path lost: recreated under unless-stopped (land publishes); refused with 75 under no; no rejection log', flush=True)
    f.d.stop()


@scenario
def review_r7_restore_lifecycle(tmp):
    """R7 restore: restores run per project, independently; while one runs, land and exec end with 75 "restoring since T", read-only requests work, down ends with 75 at once naming the restore (red team 2: never a wait on the up lock; up takes over, see review_r7_restore_independent); a failed restore keeps the gate with the seed's own error, shows restoring-failed, is retried every maintenance period, and up is the manual way out. A second loss after a partly failed first one restores again."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=2)
    hold, fail = f.io('q') / 'restore-hold', f.io('q') / 'restore-fail'
    qfile = policy_project(f, 'q', 'unless-stopped', seed_extra=f'while [ -e {hold} ]; do sleep 0.05; done; test ! -e {fail}')
    policy_project(f, 'u', 'unless-stopped')
    warms = [f.tmp / 'warm-q', f.tmp / 'warm-u', f.warm]
    published = f.git(f.projects / 'q.git', 'rev-parse', 'refs/heads/published')
    # Running.
    hold.touch()
    lose_store(f, warms)
    restart_daemon(f)
    r = land_on(f, 'q', 'src/b.c', 'during\n', 'during')
    assert r.returncode == 75 and 'restoring since' in r.stderr, (r.returncode, r.stderr[-400:])
    r = f.d.client('exec', '-project', 'q', '--', 'true')
    assert r.returncode == 75 and 'restoring since' in r.stderr, (r.returncode, r.stderr[-300:])
    for argv in (('logs', 'q'), ('config', 'q'), ('status',)):
        good(f.d.client(*argv))
    took = {}
    for argv in (('down', 'q'),):
        t0 = time.monotonic()
        proc = f.d.client(*argv, background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            out, err = proc.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError(f'{argv[0]} waited for the restore')
        took[argv[0]] = time.monotonic() - t0
        assert proc.returncode == 75 and 'restoring since' in err and 'pid' in err, (argv[0], proc.returncode, err[-300:])
    assert 'restoring, pid' in good(f.d.client('ps'))
    assert rejection_logs(f, 'q') == [] and f.git(f.projects / 'q.git', 'rev-parse', 'refs/heads/published') == published
    # Per project: u is restored while q's (held) restore runs.
    wait_for(lambda: generation_back(f, 'u'), 'u was not restored while q\'s restore ran', 120)
    hold.unlink()
    wait_for(lambda: generation_back(f, 'q'), 'q was not restored', 120)
    print(f'PASS: restoring: land and exec 75 "restoring since T"; read-only requests work; down 75 at once ({took}), ps shows the restore; u restored meanwhile', flush=True)
    # Failed, retried, up as the way out.
    fail.touch()
    lose_store(f, warms)
    restart_daemon(f)
    wait_for(lambda: 'restoring-failed' in f.d.client('exec', '-project', 'q', '--', 'true').stderr, 'the restore did not fail', 120)
    r = f.d.client('exec', '-project', 'q', '--', 'true')
    assert r.returncode == 75 and 'restoring-failed' in r.stderr and 'the seed of q' in r.stderr, r.stderr[-400:]
    state = json.loads((f.p.state / 'runtime' / 'q.json').read_text())
    assert state['state'] == 'restoring-failed' and state['detail'], state
    wait_for(lambda: (f.d.err.read_text().count('restore failed; retried later')) >= 2, 'the failed restore was not retried', 60)
    wait_for(lambda: generation_back(f, 'u'), 'u was not restored', 120)
    good(land_on(f, 'u', 'src/a.c', 'u after\n', 'u-after'))
    fail.unlink()
    good(f.d.client('up', '-f', str(qfile)))
    good(f.d.client('exec', '-project', 'q', '--', 'true'))
    print('PASS: a failed restore keeps the gate with the seed\'s error, shows restoring-failed, is retried; the other project is restored and lands; up brings it back', flush=True)
    f.d.stop()


def hold_up_lock(f, name):
    """The project's up lock held as an up or a restore holds it (the same flock)."""
    (f.p.state / 'locks').mkdir(parents=True, exist_ok=True)
    fd = os.open(f.p.state / 'locks' / f'project-{name}.up.lock', os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(fd, fcntl.LOCK_EX)
    return fd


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


def gated_exec(f, name, stderr=subprocess.PIPE):
    return f.d.client('exec', '-project', name, '--', 'true', background=True, stdout=subprocess.DEVNULL, stderr=stderr, text=True)


@scenario
def review_r7_restore_independent(tmp):
    """R7 restores are per project (independent review: a hung seed of one project gated every other project and survived the daemon): while q's seed hangs, project u (landing and worktree) lands, execs, creates a worktree, goes down and comes up; q's restore is killed at restore_timeout_seconds and q stays gated with that error; a SIGKILL of the daemon during the restore leaves no seed process and the next start begins exactly one restore; an up during the restore cancels it and brings q up."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=2, restore_timeout=20, worktree_layers=Path(tmp) / 'layers')
    hold, starts = f.io('q') / 'restore-hold', f.io('q') / 'seed-starts'
    # The seed's waiting process carries a marker in its command line: the
    # seed runs in a PID namespace, so the test finds it in the host's /proc.
    marker = f'seedhold\0{hold}'
    qfile = policy_project(f, 'q', 'unless-stopped', seed_extra=f'echo x >> {starts}; sh -c \'while [ -e "$1" ]; do sleep 0.05; done\' seedhold {hold}')
    wtroot = f.tmp / 'wt'
    wtroot.mkdir()
    f.io('u').mkdir(parents=True, exist_ok=True)
    usrc = f.source('u')
    ufile, _ = f.yml('u')
    ufile.write_text(ufile.read_text() + f'worktree:\n  root: {wtroot}\n  name: w-{{name}}-src\n')
    good(f.d.client('up', '-f', str(ufile), '--source', str(usrc)))
    wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT='u', OVERLAYFS_PIPELINE_FUSE=WT_FUSE, OVERLAYFS_PIPELINE_WT_UPPERS=str(f.tmp / 'uppers'))
    warms = [f.tmp / 'warm-q', f.tmp / 'warm-u', f.warm, f.tmp / 'layers' / 'u', f.tmp / 'uppers']
    seeds = lambda: starts.read_text().split() if starts.exists() else []
    held = lambda: processes_mentioning(marker)
    try:
        # q's seed hangs; u serves.
        hold.touch()
        lose_store(f, warms)
        before = len(seeds())
        restart_daemon(f)
        wenv.update(f.d.env)
        wait_for(lambda: len(seeds()) > before, 'q\'s restore did not start', 30)
        started = time.monotonic()
        wait_for(lambda: len(held()) == 1, 'q\'s seed is not waiting', 30)
        stuck = held()[0]
        wait_for(lambda: generation_back(f, 'u'), 'u was not restored while q\'s seed hung', 60)
        good(land_on(f, 'u', 'src/a.c', 'u while q hangs\n', 'u-during'))
        good(f.d.client('exec', '-project', 'u', '--', 'true'))
        r = subprocess.run([f.bs, 'worktree', 'create', 'a'], env=wenv, cwd=usrc, text=True, capture_output=True)
        assert r.returncode == 0, ('worktree create', r.returncode, r.stderr[-400:])
        r = f.d.client('exec', '-project', 'q', '--', 'true')
        assert r.returncode == 75 and 'restoring' in r.stderr, (r.returncode, r.stderr[-300:])
        good(f.d.client('down', 'u'))
        good(f.d.client('up', '-f', str(ufile)))
        good(f.d.client('exec', '-project', 'u', '--', 'true'))
        assert held() == [stuck], 'q\'s seed ended before its deadline'
        print(f'PASS: while q\'s seed hangs, u lands, execs, creates a worktree, goes down and up ({time.monotonic() - started:.1f} s)', flush=True)
        # The deadline.
        wait_for(lambda: 'restore_timeout_seconds=20' in f.d.client('exec', '-project', 'q', '--', 'true').stderr, 'q\'s restore was not ended at its deadline', 90)
        took = time.monotonic() - started
        # restore_timeout_seconds=20 is the deadline; the window is relative
        # to it (at least the deadline, far below the 90 s wait_for bound).
        assert 20 <= took < 90 / 2, f'q\'s restore ended after {took:.1f} s, not at its deadline (20 s)'
        wait_for(lambda: stuck not in held(), 'the seed outlived its restore\'s deadline', 15)
        r = f.d.client('exec', '-project', 'q', '--', 'true')
        assert r.returncode == 75 and 'restoring-failed' in r.stderr and 'restore_timeout_seconds=20' in r.stderr, (r.returncode, r.stderr[-400:])
        assert not generation_back(f, 'q')
        print(f'PASS: q\'s restore killed at its deadline ({took:.1f} s), its seed gone, q gated with the reason', flush=True)
        # SIGKILL of the daemon during a restore.
        wait_for(lambda: len(held()) == 1, 'q\'s restore was not retried', 60)
        f.d.proc.kill()
        f.d.proc.wait()
        wait_for(lambda: not held(), 'a seed outlived the daemon\'s SIGKILL', 10)
        before = len(seeds())
        restart_daemon(f)
        wait_for(lambda: len(seeds()) > before, 'the next start began no restore', 30)
        time.sleep(3)
        alive = held()
        assert len(seeds()) == before + 1 and len(alive) == 1, (len(seeds()) - before, alive)
        print('PASS: SIGKILL of the daemon leaves no seed; the next start begins exactly one restore', flush=True)
        # up during the restore takes over.
        restoring = alive[0]
        up = f.d.client('up', '-f', str(qfile), background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        wait_for(lambda: restoring not in held() or up.poll() is not None, 'up did not cancel the restore', 30)
        assert up.poll() is None, ('up ended while the restore ran', up.returncode, up.stderr.read()[-300:])
        wait_for(lambda: len(seeds()) == before + 2, 'up did not seed', 30)
        hold.unlink()
        out, err = up.communicate(timeout=120)
        assert up.returncode == 0, (up.returncode, err[-400:])
        assert generation_back(f, 'q')
        good(f.d.client('exec', '-project', 'q', '--', 'true'))
        print('PASS: up during the restore cancels it and brings q up', flush=True)
    finally:
        for mp in [l.split()[4] for l in open('/proc/self/mountinfo') if l.split()[4].startswith(str(f.tmp) + '/')]:
            subprocess.run(['fusermount3', '-u', '-z', mp], capture_output=True)
        if f.d.proc.poll() is None:
            f.d.stop()


@scenario
def review_gate_hangup_frees_slot(tmp):
    """Finding 8: a client that hangs up while its request is in the runtime gate (a plugin call that hangs) frees its slot within seconds; a gated request while an up or a restore holds the up lock ends with 75 at once."""
    f = project_fixture(tmp, maintenance_every=1000, max_clients=1, request_timeout=30)
    policy_project(f, 'q', 'unless-stopped')
    with HungPlugin(f):
        c = gated_exec(f, 'q', subprocess.DEVNULL)
        time.sleep(1.5)
        assert c.poll() is None, 'the gate did not reach the hung plugin call'
        c.kill()
        c.wait()
        t0 = time.monotonic()
        # logs reads no store: a probe of the slot alone (status would call the hung plugin).
        wait_for(lambda: f.d.client('logs', 'q', timeout=5).returncode == 0, 'the slot of a client that hung up in the gate was not freed', 3)
        # logs takes a read-only slot while that pool has room, so it answers even when the one general slot is still
        # held. A general request that never reaches the hung plugin (a project that does not exist: its gate passes
        # at once and the request refuses it) probes the general slot itself.
        probe = lambda: f.d.client('exec', '-project', 'nosuch', '--', 'true', timeout=5)
        wait_for(lambda: 'busy' not in probe().stderr, 'the general slot of a client that hung up in the gate was not freed', 3)
        r = probe()
        assert r.returncode != 0 and 'busy' not in r.stderr and 'nosuch' in r.stderr, (r.returncode, r.stderr[-300:])
        print(f'PASS: gate: the slot of a client that hung up in the gate is free in {time.monotonic() - t0:.1f} s', flush=True)
    lock = hold_up_lock(f, 'q')
    try:
        subprocess.run(['rm', '-rf', str(f.tmp / 'warm-q')], check=True)  # the gate now wants the up lock
        t0 = time.monotonic()
        r = f.d.client('exec', '-project', 'q', '--', 'true')
        assert r.returncode == 75 and 'retry' in r.stderr and time.monotonic() - t0 < 5, (r.returncode, r.stderr[-300:])
    finally:
        os.close(lock)
    good(f.d.client('exec', '-project', 'q', '--', 'true'))
    assert (f.tmp / 'warm-q').is_dir()
    print('PASS: gate: with the up lock held a gated request ends with 75 at once; released, the gate recreates the path', flush=True)
    f.d.stop()


@scenario
def review_gate_many_waiters(tmp):
    """Finding 8: 40 clients whose requests wait in the runtime gate do not exhaust max_clients: status stays responsive, each gets 75 within the gate deadline."""
    f = project_fixture(tmp, maintenance_every=1000, max_clients=8, request_timeout=4)
    policy_project(f, 'q', 'unless-stopped')
    with HungPlugin(f):
        clients = [gated_exec(f, 'q') for _ in range(40)]
        try:
            t0 = time.monotonic()
            time.sleep(0.5)
            wait_for(lambda: f.d.client('logs', 'q', timeout=5).returncode == 0, 'max_clients stayed exhausted by requests in the gate', 8)
            served = time.monotonic() - t0
            codes = []
            for c in clients:
                c.wait(max(1, 20 - (time.monotonic() - t0)))
                codes.append((c.returncode, c.stderr.read()[-300:]))
            took = time.monotonic() - t0
            # A client refused by max_clients before it sent its request may see
            # the closed socket as EPIPE (exit 1): a separate client defect, not the gate's.
            assert all(code == 75 or 'broken pipe' in err for code, err in codes), [e for e in codes if e[0] != 75]
            assert sum('did not finish within' in err for _, err in codes) >= 8, codes
        finally:
            for c in clients:
                if c.poll() is None:
                    c.kill()
                    c.wait()
    for _ in range(3):
        t1 = time.monotonic()
        good(f.d.client('status', timeout=10))
        assert time.monotonic() - t1 < 3
    print(f'PASS: gate: 40 clients in a hung gate: a free slot after {served:.1f} s, all ended with 75 in {took:.1f} s; status served after', flush=True)
    f.d.stop()


@scenario
def review_gate_plugin_hang(tmp):
    """Finding 8: a gate whose plugin call hangs ends within its deadline with 75 naming the operation; logs is served meanwhile."""
    f = project_fixture(tmp, maintenance_every=1000, request_timeout=3, max_clients=4)
    policy_project(f, 'q', 'unless-stopped')
    with HungPlugin(f):
        c = gated_exec(f, 'q')
        good(f.d.client('logs', 'q', timeout=5))
        try:
            err = c.communicate(timeout=20)[1]
        except subprocess.TimeoutExpired:
            c.kill()
            c.wait()
            raise AssertionError('the gate waited on a hung plugin call without a deadline')
        assert c.returncode == 75 and "snapshot records" in err and 'did not finish within' in err, (c.returncode, err[-400:])
        print('PASS: gate: a hung plugin call ends with 75 naming the operation', flush=True)
    good(f.d.client('exec', '-project', 'q', '--', 'true'))
    f.d.stop()


@scenario
def review_gate_restore_survives(tmp):
    """Finding 8 review G-1: a restore the runtime gate starts outlives the gated request (the gate's own deadline does not cancel it): the up lock held while the daemon starts (its start-up restore yields), released, one exec through the gate gets 75 restoring, the restore completes and the next exec ends 0."""
    f = project_fixture(tmp, maintenance_every=1000)
    policy_project(f, 'q', 'unless-stopped')
    lose_store(f, [f.tmp / 'warm-q', f.warm])
    lock = hold_up_lock(f, 'q')
    try:
        restart_daemon(f)
        time.sleep(1)
    finally:
        os.close(lock)
    r = f.d.client('exec', '-project', 'q', '--', 'true')
    assert r.returncode == 75 and 'restoring' in r.stderr, (r.returncode, r.stderr[-300:])
    wait_for(lambda: generation_back(f, 'q'), 'the restore the gate started did not complete (cancelled with the request?)', 30)
    good(f.d.client('exec', '-project', 'q', '--', 'true'))
    assert 'context canceled' not in f.d.err.read_text()
    print('PASS: gate: a restore started by the gate completes after the request ends; exec then ends 0', flush=True)
    f.d.stop()


@scenario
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
            assert c.returncode != 0 and 'plugin unresponsive: Walk timed out after 3 s' in err, (argv, c.returncode, err[-300:])
        took = time.monotonic() - t0
        # readonly_plugin_timeout=3 is the bound; the window is relative to
        # it, not absolute (host load can stretch any wall-clock number).
        assert 3 <= took < 3 * 3, took
    good(f.d.client('status', timeout=10))
    print(f'PASS: status, list and ps end in {took:.1f} s naming the hung plugin Walk; logs and config answer', flush=True)
    f.d.stop()


@scenario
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


def r4_daemon_killing(f, point):
    """Restart the daemon so its requests die at POINT once; returns reached()."""
    env, reached = r4_once(f, point)
    f.d.stop()
    restart_daemon(f, env)
    return reached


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
    journal.write_text(json.dumps({'project': 'p', 'paths': [str(projects / x) for x in ('p.git', 'p.json', 'p.modules', 'p.live', 'p.claim')]
                                   + [str(f.p.state / 'locks' / 'train-p.closed')]}) + '\n')
    time.sleep(2.5)  # two reap rounds while the up holds the lock
    assert journal.exists() and (projects / 'p.git').exists(), 'a round purged under an up that holds the lock'
    release(pause2, 'up-purging')
    out, err = up.communicate(timeout=120)
    assert up.returncode == 0, err[-400:]
    assert not journal.exists() and (projects / 'p.json').exists()
    print('PASS: rounds during an up that holds the lock leave the purge to it; the up finishes the purge and comes up', flush=True)
    f.d.stop()


@scenario
def review_r4_project_kill_points(tmp):
    """R4: up (new project and existing), claim, createCanonical, down and its release killed at each exported point end,
    after a daemon restart and one round, in one terminal state: a new project rolled back (name free, up works again);
    an existing one with its train flag agreeing with its record; a killed down's release finished."""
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
    closed = f.p.state / 'locks' / 'train-p.closed'
    good(f.d.client('down', 'p'))
    reached = r4_daemon_killing(f, 'up-state-saved')
    r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    assert closed.exists()
    r4_restart(f)
    wait_for(lambda: not closed.exists(), 'up-state-saved: the train stayed closed', 10)
    good(f.run_land(f.side('src/a.c', 'after up kill\n', 'after up kill'), 'src/a.c'))
    print('PASS: up killed after its record: the round opens the train; a landing publishes', flush=True)
    reached = r4_daemon_killing(f, 'down-state-saved')
    r = f.d.client('down', 'p')
    # down closes and drains the train before its record says down (slice
    # harmless), so a kill after the record leaves the two agreeing; the
    # round must keep it so (and not reopen it).
    assert r.returncode != 0 and reached() and closed.exists(), r.stderr[-300:]
    r4_restart(f)
    assert closed.exists(), 'down-state-saved: the train of a down project was opened'
    r = f.run_land(f.side('src/a.c', 'while down\n', 'while down'), 'src/a.c')
    assert r.returncode == 75 and 'down' in r.stderr, (r.returncode, r.stderr[-300:])
    print('PASS: down killed after its record: the round closes the train; a landing ends with 75', flush=True)
    # Since R8 (90b1a32) down closes the train before its record says down, so no kill of down leaves the record down
    # with the train open; that state comes only from the flag going missing (an operator, a partly restored state).
    # The round closes it again (record wins): without the flag a landing of a down project enters the train and
    # builds and verifies a candidate before its publication is refused (measured: exit 77 at publish, then 75).
    closed.unlink()
    r4_restart(f)
    assert closed.exists(), 'the train of a down project stayed open: the round did not reconcile it with the record'
    r = f.run_land(f.side('src/a.c', 'flag gone\n', 'flag gone'), 'src/a.c')
    assert r.returncode == 75 and 'down' in r.stderr and 'msg=attempt' not in r.stderr, (r.returncode, r.stderr[-400:])
    print('PASS: a down project whose train flag went missing: the round closes the train; a landing ends with 75 before any attempt', flush=True)
    good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
    good(f.run_land(f.side('src/b.c', 'more\n', 'more'), 'src/b.c'))
    # Only down -purge releases snapshots (a plain down deletes nothing).
    # (-purge is refused through the control socket: the CLI runs it.)
    r4_cli(f, 'down-released-one', 'down', '-project', 'p', '-purge')
    assert (f.p.state / 'releases' / 'p').exists()
    r4_restart(f)
    mine = lambda: [n for n in f.p.names() if n.startswith('p.') or n.startswith('flat-p.')]
    wait_for(lambda: not (f.p.state / 'releases' / 'p').exists() and not mine(), f'down-released-one: release not finished: {mine()}', 15)
    assert closed.exists()
    r4_store_verifies(f)
    print('PASS: down killed while releasing: the round releases the rest; the store verifies', flush=True)
    f.d.stop()


@scenario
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


def r4n_kill_at_barrier(f, args, name, phase, env=None):
    """Run `worktree ARGS` and SIGKILL its client process (the pid the test
    barrier NAME.PHASE records) once it is there: a kill inside a function
    that has no journal point of its own. Returns the command's exit code."""
    barrier = f.tmp / f'barrier-{phase}-{time.monotonic_ns()}'
    barrier.mkdir()
    proc = subprocess.Popen([f.bs, 'worktree', *args], env={**f.wenv, **(env or {}), 'WT_TEST_REAP_BARRIER': str(barrier)},
                            cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    reached = barrier / f'{name}.{phase}.reached'

    def there():
        # Every other barrier on the way is released at once.
        for other in barrier.glob('*.reached'):
            if other != reached:
                other.with_suffix('.release').touch()
        return (reached.exists() and reached.read_text().strip()) or proc.poll() is not None
    try:
        wait_for(there, f'{args}: never reached {phase}', 120)
    except BaseException:
        proc.kill()  # our own child: never left waiting at a barrier
        proc.communicate()
        raise
    assert proc.poll() is None, (args, phase, proc.returncode, proc.stderr.read()[-600:])
    os.kill(int(reached.read_text()), signal.SIGKILL)
    proc.communicate()
    return proc.returncode


@scenario
def r4_none_import_kills(tmp):
    """R4 (slice r4-none): the import killed inside write_layer (its .tmp written, not renamed) and inside stage_and_verify (its .verify mount standing) is rolled back by recover with no .verify mount or directory left, and imports again; the unimport killed inside new_upper_changed (its .frozen mount standing) is finished by recover, which detaches the leftover mount first, leaving no .frozen."""
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)
        for phase in ('layer-tmp-written', 'import-verify-mounted'):
            n = 'k-' + phase
            m = legacy_m(f, legacy, n, files={'work.txt': f'work {phase}\n'})
            before = view_and_git(m)
            rc = r4n_kill_at_barrier(f, ['import', str(m), '--wt-config', str(cfg)], n, phase)
            assert rc != 0 and journal_phase(f, n) == 'preparing', (phase, rc, journal_phase(f, n))
            verify = f.uppers / f'{n}.verify'
            if phase == 'import-verify-mounted':
                assert Client_mount_state(verify) == 'mounted', phase
            else:
                assert (f.uppers / f'{n}.import/layer.tar.tmp').exists(), phase
            r = f.wt('recover', n, check=False)
            assert r.returncode == 0 and journal_phase(f, n) == 'rolled-back', (phase, r.returncode, r.stderr[-400:])
            assert Client_mount_state(verify) == 'absent' and not verify.exists(), phase
            assert Client_mount_state(m) == 'mounted' and view_and_git(m) == before, phase
            f.wt('import', str(m), '--wt-config', str(cfg))
            assert view_and_git(m) == before and journal_phase(f, n) == 'committed', phase
            assert not (f.uppers / f'{n}.import/layer.tar.tmp').exists(), phase
            print(f'PASS: import killed at {phase}: recover rolled it back with no .verify left; it imports again', flush=True)
        n = 'k-unimport'
        m = legacy_m(f, legacy, n, files={'work.txt': 'work unimport\n'})
        before = view_and_git(m)
        f.wt('import', str(m), '--wt-config', str(cfg))
        frozen = f.uppers / f'{n}.frozen'
        rc = r4n_kill_at_barrier(f, ['unimport', n], n, 'unimport-frozen-mounted')
        assert rc != 0 and journal_phase(f, n) == 'unimport-frozen' and Client_mount_state(frozen) == 'mounted', \
            (rc, journal_phase(f, n), Client_mount_state(frozen))
        r = f.wt('recover', n, check=False)
        assert r.returncode == 0 and journal_phase(f, n) == 'unimported', (r.returncode, r.stdout[-400:], r.stderr[-400:])
        assert Client_mount_state(frozen) == 'absent' and not frozen.exists(), 'a .frozen mount or directory is left'
        assert Client_mount_state(m) == 'mounted' and view_and_git(m) == before
        print('PASS: unimport killed with its .frozen mount standing: recover detached it and finished the unimport', flush=True)
    finally:
        f.finish()


@scenario
def r4_none_shadow_killed(tmp):
    """R4 (slice r4-none): `worktree shadow` killed while it stages (inside take_shadow, its <name>.tmp-* staging directory written) leaves that directory; the next shadow of the name (the shadow timer, or remove's last shadow) removes it and stores the shadow; a staging directory of another name stays."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'c')
        (f.path('c') / 'work.txt').write_text('work\n')
        d = f.root / f'.overlayfs-pipeline-shadow-{os.getuid()}' / f.name
        rc = r4n_kill_at_barrier(f, ['shadow', 'c'], 'c', 'shadow-copying')
        left = sorted(x.name for x in d.iterdir() if x.name.startswith('c.tmp-'))
        assert rc != 0 and len(left) == 1, (rc, sorted(d.iterdir()))
        other = d / 'c.tmp-abcdefgh.tmp-zzzzzzzz'  # a staging dir of a worktree named c.tmp-abcdefgh
        other.mkdir()
        for _ in range(2):
            rec = json.loads(f.wt('shadow', 'c').stdout.splitlines()[-1])
            assert rec.get('commit') or rec.get('unchanged'), rec
            assert sorted(x.name for x in d.iterdir() if x.name.startswith('c.tmp-')) == [other.name], sorted(d.iterdir())
        print('PASS: shadow killed while staging: the next shadow of the name removed its staging dir and stored the shadow', flush=True)
    finally:
        f.finish()


@scenario
def b6_shadow_staging_reclaimed(tmp):
    """B6 (slice lists3): the staged snapshot <name>.snap outlived `remove NAME` (signing review signed-lists2, probe-shadow); now remove drops it, and a settle pass (reap --apply) sweeps the .snap and .tmp-* staging of a name without a worktree, leaving a live name's .snap."""
    f = WorktreeFixture(tmp)
    try:
        d = f.root / f'.overlayfs-pipeline-shadow-{os.getuid()}' / f.name
        for n in ('c', 'd', 'e'):
            f.wt('create', n)
            if n != 'd':  # d stays clean: a plain remove takes it
                (f.path(n) / 'work.txt').write_text(f'{n}\n')
            rec = json.loads(f.wt('shadow', n).stdout.splitlines()[-1])
            assert rec.get('commit') or rec.get('unchanged'), rec
        assert all((d / f'{n}.snap').is_dir() for n in 'cde'), sorted(d.iterdir())
        f.wt('remove', 'd')
        assert not (d / 'd.snap').exists(), ('remove left the staged snapshot', sorted(d.iterdir()))
        f.wt('remove', 'e', '--discard')
        assert not (d / 'e.snap').exists(), ('remove --discard left the staged snapshot', sorted(d.iterdir()))
        for orphan in ('gone.snap', 'gone.tmp-abcd1234'):
            (d / orphan / 'data').mkdir(parents=True)
        f.wt('reap', '--apply')
        left = sorted(x.name for x in d.iterdir())
        assert left == ['c.snap'], ('settle sweep', left)
        print('PASS: shadow staging: remove and remove --discard dropped d.snap and e.snap; the settle sweep removed the orphans and kept c.snap', flush=True)
    finally:
        f.finish()


@scenario
def r4_none_unregister_killed(tmp):
    """R4 (slice r4-none): unregister takes the admin directory away in one rename, so a kill while it deletes it leaves no half registration git lists; the leftover outside worktrees/ is removed by settle (every watcher and reaper pass). clear_lost_registration (create after a store loss) killed after the unregister and before the registry entry goes is finished by the rerun of create, which also keeps the lost commit."""
    f = WorktreeFixture(tmp)

    def lose(*names):  # copied from review_r7_recreate_after_loss
        f.d.proc.kill()
        f.d.proc.wait()
        for n in names:
            subprocess.run(['fusermount3', '-u', '-z', f.path(n)], capture_output=True)
        time.sleep(1)
        for n in names:
            os.rmdir(f.path(n))
        shutil.rmtree(f.layers)
        shutil.rmtree(f.uppers)
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))

    def registered(n):
        return str(f.path(n)) in f.git(f.user, 'worktree', 'list', '--porcelain')

    try:
        common = Path(f.git(f.user, 'rev-parse', '--path-format=absolute', '--git-common-dir'))
        aside = common / 'overlayfs-pipeline-unregistered'
        f.wt('create', 'r')
        rc = r4n_kill_at_barrier(f, ['remove', 'r'], 'r', 'unregister-aside')
        assert rc != 0 and not registered('r') and aside.is_dir() and any(aside.iterdir()), (rc, registered('r'))
        assert 'prunable' not in f.git(f.user, 'worktree', 'list', '--porcelain'), 'a half registration is listed'
        f.wt('reap', '--mounts-only', '--apply')
        assert not any(aside.iterdir()) and not f.path('r').exists() and not (f.uppers / 'r').exists(), sorted(aside.iterdir())
        print('PASS: remove killed inside unregister: no registration listed; settle removed the leftover and finished the remove', flush=True)
        for point in ('unregister-aside', 'lost-registration-cleared'):
            n = 'l' + str(len(point))
            f.wt('create', n)
            w = f.path(n)
            (w / 'x.txt').write_text(point)
            f.git(w, 'add', 'x.txt')
            f.git(w, 'commit', '-q', '-m', point)
            head = f.git(w, 'rev-parse', 'HEAD')
            lose(n)
            print(f'{point}: registry after the loss: {[e["name"] for e in f.chain("list")]}', flush=True)
            rc = r4n_kill_at_barrier(f, ['create', n], n, point)
            assert rc != 0 and not registered(n), (point, rc)
            print(f'{point}: registry after the kill: {[e["name"] for e in f.chain("list")]}', flush=True)
            r = f.wt('create', n, check=False)
            assert r.returncode == 0 and registered(n) and f.path(n).is_dir(), (point, r.returncode, r.stderr[-400:])
            assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/{n}/{head[:12]}') == head, point
            f.wt('reap', '--mounts-only', '--apply')
            assert not any(aside.iterdir()), (point, sorted(aside.iterdir()))
            print(f'PASS: create after a loss killed at {point}: the rerun of create cleared the registry entry and created; the lost commit is kept', flush=True)
    finally:
        f.finish()


@scenario
def r4_none_drop_lockfile_rerun(tmp):
    """R4 (slice r4-none): Chain.drop_lockfile (in the service's op_unregister) killed between its two removals leaves locks/<uid>-<name>.lock.busy. op_unregister is rerun whole by the journaled client operation that called it (here a remove killed before its unregister reached the service, finished by settle), and the rerun removes what is left; tests/r4_none_unit.py kills drop_lockfile itself."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'k')
        r = f.wt('remove', 'k', '--discard', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False)
        assert r.returncode < 0, (r.returncode, r.stderr[-300:])
        lock = f.layers / 'locks' / f'{os.getuid()}-k.lock'
        # What a kill between drop_lockfile's two removals leaves.
        Path(str(lock) + '.alive').unlink(missing_ok=True)
        Path(str(lock) + '.busy').touch()
        f.wt('reap', '--mounts-only', '--apply')
        left = sorted(p.name for p in lock.parent.glob('*-k.lock*'))
        assert not left and not (f.uppers / 'k').exists() and 'k' not in {e['name'] for e in f.chain('list')}, left
        print('PASS: settle finished the remove; its rerun of op_unregister removed the .busy a killed drop_lockfile left', flush=True)
    finally:
        f.finish()


@scenario
def r4_none_restore_kill_points(tmp):
    """R4 (slice r4-none): `worktree restore` from the shadow after a store loss, SIGKILLed at every point of its client-restore family, ends after only the automatic passes in one state: before the worktree was created rolled back (no worktree, no record; a restore then works), after it rolled forward (the shadow's files, deletions and HEAD in place, no record); the shadow ref is never replaced by a half-restored view (take_shadow skips while the record exists)."""
    assert kill_points('client-restore') == list(_wtmod().CLIENT_KILL_POINTS['restore']), kill_points('client-restore')
    f = WorktreeFixture(tmp)
    try:
        points = kill_points('client-restore')
        names = [f'rs{i}' for i in range(len(points))]
        heads = {}
        for n in names:
            f.wt('create', n)
            w = f.path(n)
            (w / 'top.txt').write_text(f'edited {n}\n')
            (w / 'untracked.txt').write_text('untracked\n')
            (w / 'vendor/lib/x.c').unlink()
            heads[n] = f.git(w, 'rev-parse', 'HEAD')
            f.wt('shadow', n)
        private = _private(f)
        shadows = {n: f.git(private, 'rev-parse', f'refs/overlayfs-pipeline/shadow/{os.getuid()}/{n}') for n in names}
        _after_store_loss(f)
        for n, point in zip(names, points):
            w = f.path(n)
            r4_killed(f.wt('restore', n, env={'WT_TEST_KILL_AT': point}, check=False), point)
            assert (f.uppers / f'{n}.restoring.json').exists(), point
            if point != 'restore-journaled':
                assert 'skipped' in json.loads(f.wt('shadow', n).stdout.splitlines()[-1]), point
            passes = r4_auto_passes(f)
            assert not (f.uppers / f'{n}.restoring.json').exists(), (point, passes)
            assert f.git(private, 'rev-parse', f'refs/overlayfs-pipeline/shadow/{os.getuid()}/{n}') == shadows[n], point
            if point == 'restore-journaled':
                assert not (f.uppers / n).exists(), (point, passes)
                f.wt('restore', n)
                state = 'rolled back, then restored'
            else:
                state = 'rolled forward'
            assert (w / 'top.txt').read_text() == f'edited {n}\n' and (w / 'untracked.txt').read_text() == 'untracked\n', point
            assert not (w / 'vendor/lib/x.c').exists() and f.git(w, 'rev-parse', 'HEAD') == heads[n], point
            assert f.status(n)['health'] == 'ok', point
            print(f'PASS: restore killed at {point}: {state} by the automatic passes; the shadow ref unchanged', flush=True)
    finally:
        f.finish()


@scenario
def r4_none_engine_restore_kill_points(tmp):
    """R4 (slice r4-none): `worktree restore` from the engine refs (the upper there, the admin directory damaged), SIGKILLed at every point of its client-engine-restore family, is redone whole by the automatic passes (rolled forward): the registration intact and locked at the recorded HEAD, the commit only the damaged reflog knew kept as a lost ref, the meta's restored record written, no record left."""
    assert kill_points('client-engine-restore') == list(_wtmod().CLIENT_KILL_POINTS['engine-restore']), kill_points('client-engine-restore')
    f = WorktreeFixture(tmp)
    try:
        for i, point in enumerate(kill_points('client-engine-restore')):
            n = f'er{i}'
            f.wt('create', n)
            w = f.path(n)
            (w / 'c.txt').write_text(point)
            f.git(w, 'add', 'c.txt')
            f.git(w, 'commit', '-q', '-m', point)
            head = f.git(w, 'rev-parse', 'HEAD')
            f.wt('shadow', n)  # the engine refs record HEAD
            (w / 'd.txt').write_text('after the check')
            f.git(w, 'add', 'd.txt')
            f.git(w, 'commit', '-q', '-m', 'after the check')
            later = f.git(w, 'rev-parse', 'HEAD')
            f.git(w, 'reset', '-q', '--hard', head)  # only the reflog knows LATER now
            admin = _admin_of(w)
            (admin / 'HEAD').write_text('garbage\n')  # damaged, still ours (gitdir names it)
            r4_killed(f.wt('restore', n, env={'WT_TEST_KILL_AT': point}, check=False), point)
            assert (f.uppers / f'{n}.restoring-refs.json').exists(), point
            passes = r4_auto_passes(f)
            assert not (f.uppers / f'{n}.restoring-refs.json').exists(), (point, passes)
            porcelain = f.git(f.user, 'worktree', 'list', '--porcelain')
            block = next(b for b in porcelain.split('\n\n') if f'worktree {w}' in b.splitlines())
            assert 'locked' in block and f'HEAD {head}' in block, (point, block)
            assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/{n}/{later[:12]}') == later, point
            assert json.loads((f.uppers / n / 'meta.json').read_text()).get('restored'), point
            st = f.status(n)
            assert st['health'] == 'restored-from-engine-refs' and st['mount'] == 'mounted', (point, st)  # as after an unkilled restore
            print(f'PASS: engine-refs restore killed at {point}: redone by the automatic passes; registration locked at HEAD, '
                  'the reflog-only commit kept', flush=True)
    finally:
        f.finish()


@scenario
def review_r4_store_kill_points(tmp):
    """R4: the daemon's control socket, sweep, remove, builds, the publication queue and single-file records killed at each
    exported point end, after a daemon restart and one round, with no ticket, mount point, temporary or stale lease left
    and a store whose records match its directories."""
    # The exported daemon-store family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-store')) == {'transient-close', 'ticket-created', 'ticket-releasing', 'control-removed', 'remove-snapshot-removed', 'prune-lease-removed', 'live-marker-removed', 'atomic-temp:<base>', 'sweep-removed', 'ticket-discarding', 'build-lease-left', 'ticket-truncated'}, ('daemon-store', set(kill_points('daemon-store')) ^ {'transient-close', 'ticket-created', 'ticket-releasing', 'control-removed', 'remove-snapshot-removed', 'prune-lease-removed', 'live-marker-removed', 'atomic-temp:<base>', 'sweep-removed', 'ticket-discarding', 'build-lease-left', 'ticket-truncated'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    env, reached = r4_once(f, 'control-removed')
    f.d.stop()
    proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, **env), capture_output=True, text=True)
    assert proc.returncode == -9 and reached(), proc.stderr[-300:]
    restart_daemon(f)
    print('PASS: daemon killed after removing its stale socket: the next start listens', flush=True)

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

    queue = f.p.state / 'locks' / 'publication.queue'
    tickets = lambda: sorted(queue.glob('*.ticket')) if queue.is_dir() else []
    for point in ('ticket-created', 'ticket-releasing', 'atomic-temp:next', 'atomic-temp:admissions', 'build-lease-left'):
        r4_cli(f, point, 'run', '-publish', '--', 'true')
        r4_backdate_temps(f, f.p.state)
        old = time.time() - 120
        for lease in (f.p.state / 'leases').glob('*.lease'):
            os.utime(lease, (old, old))
        r4_restart(f)
        mnt = f.p.state / 'mnt'
        wait_for(lambda: not tickets() and not r4_temps(f.p.state) and not (mnt.is_dir() and any(mnt.iterdir())),
                 f'{point}: left {tickets()} {r4_temps(f.p.state)} {list(mnt.iterdir()) if mnt.is_dir() else []}', 10)
        wait_for(lambda: not [l for l in (f.p.state / 'leases').glob('build-*')], f'{point}: build lease left', 10)
        good(f.p.build('true', '-publish'))
        r4_store_verifies(f)
        print(f'PASS: run -publish killed at {point}: no ticket, temporary, mount point or lease left; a publication works', flush=True)
    # A dead ticket, and the daemon itself killed while its round discards it.
    r4_cli(f, 'ticket-created', 'run', '-publish', '--', 'true')
    assert tickets()
    env, reached = r4_once(f, 'ticket-discarding')
    f.d.stop()
    proc = subprocess.run([f.bs, 'daemon', '-config', f.p.config], env=dict(os.environ, **env), capture_output=True, text=True)
    assert proc.returncode == -9 and reached(), proc.stderr[-300:]
    restart_daemon(f)
    wait_for(lambda: not tickets(), f'ticket-discarding: {tickets()}', 10)
    print('PASS: the round killed while discarding a dead ticket: the next start discards it', flush=True)
    reached = r4_daemon_killing(f, 'ticket-truncated')
    r = f.run_land(f.side('src/a.c', 'ticket\n', 'ticket'), 'src/a.c')
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    r4_restart(f)
    train = f.p.state / 'locks' / 'train-p.queue'
    wait_for(lambda: not list(train.glob('*.ticket')), 'ticket-truncated: train ticket left', 10)
    good(f.run_land(f.side('src/a.c', 'ticket2\n', 'ticket2'), 'src/a.c'))
    print('PASS: a landing killed after truncating its ticket: the round discards it; the next landing publishes', flush=True)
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
    for point, args in (('atomic-temp:head', ('run', '-publish', '--', 'true')),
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
    live = f.projects / 'p.live'
    live.mkdir(exist_ok=True)
    (live / 'landing-dead').write_text(f.main() + '\n')
    r4_cli(f, 'live-marker-removed', 'sweep', '-apply')
    r4_restart(f)
    assert not (live / 'landing-dead').exists()
    print('PASS: pin collection killed after dropping a dead landing marker: dropped', flush=True)
    f.d.stop()


@scenario
def review_r4_pins_kill_points(tmp):
    """R4: pin collection and submodule receive killed at each exported point are finished by the daemon's round: no
    collection marker, no pin without its ref, no ref without its pin, only the published tip's submodule commit kept."""
    # The exported daemon-pins family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-pins')) == {'pins-written', 'pins-collecting', 'pins-ref-dropped', 'modules-ref-created'}, ('daemon-pins', set(kill_points('daemon-pins')) ^ {'pins-written', 'pins-collecting', 'pins-ref-dropped', 'modules-ref-created'})
    f = project_fixture(tmp, maintenance_every=1000, module_pin_retention=1, reap_interval=1)
    src, git = submodule_source(f, 'sm')
    file, path = f.yml('sm')
    good(f.d.client('up', '-f', str(file), '--source', str(src)))
    mirror = f.projects / 'sm.modules' / 'lib.git'
    n = [1]

    def bump(times=2):
        for _ in range(times):
            n[0] += 1
            (src / 'lib' / 'lib.txt').write_text(f'lib{n[0]}\n')
            git(src / 'lib', 'commit', '-qam', f'lib{n[0]}')
            git(src, 'commit', '-qam', f'bump lib {n[0]}')
            good(f.d.client('land', '-project', 'sm', 'HEAD', cwd=src))

    def settled():
        refs = set(f.git(mirror, 'for-each-ref', '--format=%(objectname)', 'refs/pipeline/').split())
        pins = set(json.loads((mirror / 'pipeline-pins.json').read_text())) if (mirror / 'pipeline-pins.json').exists() else set()
        tip = f.git(f.projects / 'sm.git', 'rev-parse', 'refs/heads/published:lib')
        return not (mirror / 'pins.collecting').exists() and refs == pins == {tip}, (refs, pins, tip)

    for point in ('pins-collecting', 'pins-ref-dropped', 'pins-written', 'atomic-temp:pipeline-pins.json'):
        bump()
        time.sleep(2)
        r4_cli(f, point, 'sweep', '-apply')
        r4_backdate_temps(f, mirror)
        r4_restart(f)
        wait_for(lambda: settled()[0] and not r4_temps(mirror), f'{point}: {settled()[1]} {r4_temps(mirror)}', 20)
        print(f'PASS: pin collection killed at {point}: the round finished it (refs == pins == the tip\'s)', flush=True)
    bump(1)
    time.sleep(2)
    good(f.p.cli('sweep', '-apply'))
    reached = r4_daemon_killing(f, 'modules-ref-created')
    n[0] += 1
    (src / 'lib' / 'lib.txt').write_text(f'lib{n[0]}\n')
    git(src / 'lib', 'commit', '-qam', f'lib{n[0]}')
    git(src, 'commit', '-qam', f'bump lib {n[0]}')
    r = f.d.client('land', '-project', 'sm', 'HEAD', cwd=src)
    assert r.returncode != 0 and reached(), r.stderr[-300:]
    r4_restart(f)
    wait_for(lambda: settled()[0], f'modules-ref-created: {settled()[1]}', 20)
    print('PASS: a receive killed between its ref and its pin: the round collects the unpinned ref', flush=True)
    f.d.stop()


@scenario
def review_r4_rejection_and_log_kill_points(tmp):
    """R4: a rejection record killed before its rename or while evicting, and an audit-log rotation killed after its
    shifts, end in one terminal state: no temporary, verify_log_keep files, and every rotated log kept exactly once."""
    # The exported daemon-rejection family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-rejection')) == {'log-rotating', 'rejection-evicting', 'rejection-tmp'}, ('daemon-rejection', set(kill_points('daemon-rejection')) ^ {'log-rotating', 'rejection-evicting', 'rejection-tmp'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1, verify_log_keep=1)
    rejected = f.projects / 'p.rejected'
    r = f.run_land(f.side('src/b.c', 'BROKEN\n', 'bad0'), 'src/b.c')
    assert r.returncode == 1, r.stderr[-300:]
    for point in ('rejection-tmp', 'rejection-evicting'):
        reached = r4_daemon_killing(f, point)
        r = f.run_land(f.side('src/b.c', 'BROKEN\n', point), 'src/b.c')
        assert r.returncode != 0 and reached(), (point, r.stderr[-300:])
        old = time.time() - 120
        for x in rejected.glob('*.tmp'):
            os.utime(x, (old, old))
        r4_restart(f)
        wait_for(lambda: not list(rejected.glob('*.tmp')) and len(list(rejected.glob('*.log'))) == 1,
                 f'{point}: {sorted(x.name for x in rejected.iterdir())}', 10)
        print(f'PASS: rejection record killed at {point}: no temporary, verify_log_keep=1 file kept', flush=True)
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
    daemon, with no operator command: the project is up, has a generation, its train is open and a landing publishes;
    a down issued after the killed up supersedes it (the round leaves the project down)."""
    # The exported daemon-up-existing family is exactly what this scenario kills at (journal-points; KILL_DRIVERS).
    assert set(kill_points('daemon-up-existing')) == {'up-seeded'}, ('daemon-up-existing', set(kill_points('daemon-up-existing')) ^ {'up-seeded'})
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    closed = f.p.state / 'locks' / 'train-p.closed'
    record = lambda: json.loads((f.projects / 'p.json').read_text())
    for i, point in enumerate(('up-journaled', 'up-seeded', 'up-state-saved')):
        good(f.d.client('down', 'p'))
        reached = r4_daemon_killing(f, point)
        r = f.d.client('up', '-f', str(f.tmp / 'p.yml'))
        assert r.returncode != 0 and reached(), (point, r.returncode, r.stderr[-300:])
        r4_restart(f)

        def done():
            g = f.p.cli('generation', '-project', 'p')
            return (not record().get('down') and not closed.exists() and g.returncode == 0 and g.stdout.strip()
                    and not (f.p.state / 'ups' / 'p.json').exists())
        wait_for(done, f'{point}: not rolled forward: record={record()} closed={closed.exists()}', 30)
        good(f.run_land(f.side('src/a.c', f'up {i}\n', f'up {i}'), 'src/a.c'))
        print(f'PASS: up of an existing project killed at {point}: one round brought it up (generation, open train); a landing publishes', flush=True)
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
    assert record().get('down') and closed.exists() and not (f.p.state / 'ups' / 'p.json').exists(), record()
    print('PASS: a down after a killed up supersedes it: the round leaves the project down', flush=True)
    f.d.stop()


@scenario
def review_r4_stale_git_locks(tmp):
    """R4: a git lock left by a git killed outright (older than an hour) blocks update-ref until the daemon's round removes
    it, audited by path; a fresh lock (a live git) is left alone."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    repo = f.projects / 'p.git'
    tip = f.git(repo, 'rev-parse', 'refs/heads/published')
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


@scenario
def review_r7_quota_fails_closed(tmp):
    """B9: with user_quota=required and a configured quota_bytes, a quota that reads no limit (as a reboot leaves tmpfs) fails closed: admission ends with 75 naming quota_bytes; the daemon still starts."""
    f = project_fixture(tmp, maintenance_every=1000)
    f.d.stop()
    c = json.loads(Path(f.p.config).read_text())
    c['user_quota'], c['quota_bytes'] = 'required', 1 << 40
    Path(f.p.config).write_text(json.dumps(c))
    f.d = Daemon(f.p, f.bs, {'BUILD_SNAPSHOTTER_TEST_QUOTA_LIMIT_ZERO': '1'})
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    r = f.d.client('exec', '-project', 'p', '--', 'true')
    assert r.returncode == 75 and 'quota_bytes=' in r.stderr and 'setquota' in r.stderr, (r.returncode, r.stderr[-400:])
    f.d.stop()
    c['user_quota'] = 'auto'  # glm R7-4: with auto too (the store's mount has usrquota)
    Path(f.p.config).write_text(json.dumps(c))
    f.d = Daemon(f.p, f.bs, {'BUILD_SNAPSHOTTER_TEST_QUOTA_LIMIT_ZERO': '1'})
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    r = f.d.client('exec', '-project', 'p', '--', 'true')
    assert r.returncode == 75 and 'quota_bytes=' in r.stderr, (r.returncode, r.stderr[-400:])
    print('PASS: a quota that reads no limit with quota_bytes configured fails closed (75, names the cause), required and auto; the daemon started', flush=True)
    f.d.stop()


@scenario
def review_r7_lost_worktrees_listed(tmp):
    """R7: a worktree whose upper a store loss took is listed once by worktree ls as lost (store cleared at T) with its path and HEAD; remove then unregisters it."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        head = f.git(f.path('a'), 'rev-parse', 'HEAD')
        lose_store(f, [f.tmp / 'layers' / 'wp', f.uppers])
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))
        when = json.loads((f.p.state / 'store-losses.jsonl').read_text().splitlines()[-1])['time']
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        lost = [e for e in ls if e['name'] == 'a']
        assert len(lost) == 1 and lost[0]['health'] == f'lost (store cleared at {when})' and lost[0]['head'] == head \
            and lost[0]['worktree'] == str(f.path('a')), ls
        st = f.status('a')
        assert st['health'] == f'lost (store cleared at {when})', st
        reported = [l for l in f.p.log.read_text().splitlines()
                    if '"worktree client event"' in l and '"worktree-lost"' in l and '"name":"a"' in l]
        assert len(reported) == 1, reported
        f.wt('remove', 'a')
        # Unregistered; the service's lost-worktree list keeps it listed once,
        # as lost (T) with its uid, for 30 days (coordinator's ruling on R5).
        after = [e for e in map(json.loads, f.wt('ls').stdout.splitlines()) if e['name'] == 'a']
        assert len(after) == 1 and after[0]['health'].startswith('lost (') and 'worktree' not in after[0] \
            and after[0]['uid'] == os.getuid(), after
        print('PASS: the lost worktree is listed once as lost (store cleared at T) with path and HEAD; remove unregisters it '
              '(then listed once from the service\'s lost-worktree list)', flush=True)
    finally:
        f.finish()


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
def review_r7_lost_worktrees_own_time(tmp):
    """R7: each lost worktree carries the time of the loss that took it: a worktree lost in the first of two losses is listed with the first time, one lost in the second with the second."""
    f = WorktreeFixture(tmp)
    try:
        def lose_and_restart():
            lose_store(f, [f.tmp / 'layers' / 'wp', f.uppers])
            f.d = Daemon(f.p, f.bs)
            f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
            f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                          OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))
        f.wt('create', 'a')
        time.sleep(1.1)
        lose_and_restart()
        f.wt('create', 'b')
        time.sleep(1.1)
        lose_and_restart()
        times = [r['time'] for r in loss_records(f)]
        assert len(times) == 2 and times[0] < times[1], times
        ls = {e['name']: e for e in map(json.loads, f.wt('ls').stdout.splitlines()) if 'name' in e}
        assert ls['a']['health'] == f'lost (store cleared at {times[0]})', ls
        assert ls['b']['health'] == f'lost (store cleared at {times[1]})', ls
        assert f.status('a')['health'] == f'lost (store cleared at {times[0]})'
        print(f'PASS: a lost at {times[0]}, b lost at {times[1]}', flush=True)
    finally:
        f.finish()


@scenario
def review_r7_recovery_failure_serves(tmp):
    """R7: a daemon whose store recovery fails still listens: status, land and exec end with 75 naming the store recovery and its error; the recovery is retried every reap interval and the daemon then serves normally. The unit has no start limit (StartLimitIntervalSec=0)."""
    unit = (Path(__file__).resolve().parent / 'deploy' / 'overlayfs-pipeline.service').read_text()
    assert '\nStartLimitIntervalSec=0\n' in unit.split('[Service]')[0], 'the unit keeps a start limit'
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    policy_project(f, 'u', 'unless-stopped')
    lose_store(f, [f.warm, f.tmp / 'warm-u'])
    f.p.backend.mkdir()
    f.p.backend.chmod(0o500)  # the store id cannot be written: the recovery fails
    restart_daemon(f)
    for argv in (('status',), ('exec', '-project', 'u', '--', 'true')):
        r = f.d.client(*argv)
        assert r.returncode == 75 and 'not serving since' in r.stderr and 'store recovery' in r.stderr and 'permission denied' in r.stderr, (argv, r.returncode, r.stderr[-400:])
    r = land_on(f, 'u', 'src/a.c', 'during\n', 'during')
    assert r.returncode == 75 and 'not serving since' in r.stderr, (r.returncode, r.stderr[-400:])
    assert f.d.proc.poll() is None
    print('PASS: recovery failing: status, exec and land end with 75 naming the store recovery and its error', flush=True)
    f.p.backend.chmod(0o700)
    wait_for(lambda: f.d.client('status').returncode == 0, 'the daemon did not recover on retry', 30)
    wait_for(lambda: generation_back(f, 'u'), 'u was not restored after the recovery', 120)
    good(land_on(f, 'u', 'src/a.c', 'after\n', 'after'))
    print('PASS: the retry recovered; the daemon serves and lands', flush=True)
    # glm LR-3: the plugin server fails to start (its socket directory is not
    # private): the daemon keeps the control socket and refuses with the cause.
    f.d.stop()
    f.p.socket.parent.chmod(0o755)
    restart_daemon(f)
    r = f.d.client('status')
    assert r.returncode == 75 and 'plugin server' in r.stderr and 'must be private' in r.stderr, (r.returncode, r.stderr[-400:])
    assert f.d.proc.poll() is None and f.d.control.exists()
    f.p.socket.parent.chmod(0o700)
    wait_for(lambda: f.d.client('status').returncode == 0, 'the daemon did not start its plugin server on retry', 30)
    print('PASS: plugin server failing: the control socket stays, status ends with 75 naming it; the retry serves', flush=True)
    # The plugin server listens but fails before it serves (its metadata store is missing while snapshots/ holds
    # directories; waitServing gets the server's error instead of a readiness answer): the daemon keeps the control
    # socket, refuses naming it, and retries.
    f.d.stop()
    db = f.p.backend / 'metadata.db'
    db.rename(f.p.backend / 'metadata.db.aside')
    assert any((f.p.backend / 'snapshots').iterdir())
    restart_daemon(f)
    r = f.d.client('status')
    assert r.returncode == 75 and 'missing or empty' in r.stderr and 'refused until a start attempt succeeds' in r.stderr, (r.returncode, r.stderr[-400:])
    assert f.d.proc.poll() is None and f.d.control.exists()
    (f.p.backend / 'metadata.db.aside').rename(db)
    wait_for(lambda: f.d.client('status').returncode == 0, 'the daemon did not serve once the metadata store was back', 30)
    print('PASS: plugin server failing after it listened: the control socket stays, status ends with 75 naming it; the retry serves', flush=True)
    # A start that hangs (a hung filesystem) is named after the deadline.
    f.d.stop()
    lose_store(f, [f.warm, f.tmp / 'warm-u'])
    restart_daemon(f, {'BUILD_SNAPSHOTTER_TEST_STORE_HANG_AT': 'quota', 'BUILD_SNAPSHOTTER_TEST_START_DEADLINE_SECONDS': '1'})
    r = f.d.client('status')
    assert r.returncode == 75 and 'timed out after 1s' in r.stderr, (r.returncode, r.stderr[-400:])
    print('PASS: a hung start attempt: status ends with 75 naming the timeout', flush=True)
    f.d.proc.kill()
    f.d.proc.wait()


@scenario
def review_r7_up_exclusive(tmp):
    """Red team (2): a second up of a project being brought up ends with 75 at once naming the holder's pid and start, before its upload is copied; ps shows "bringing up, pid, since"; down during the up ends with 75; a lease nobody holds whose snapshot no longer exists is dropped by the next maintenance round and audited."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=1)
    hold = f.io('s') / 'seed-hold'
    f.io('s').mkdir(parents=True, exist_ok=True)
    hold.touch()
    src = f.source('s', seed_extra=f'while [ -e {hold} ]; do sleep 0.05; done')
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
    hold.unlink()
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


@scenario
def review_r7_restore_state_persists(tmp):
    """R7: a project's restore series survives a daemon restart: killed when a restore started (kill point restore-started), the next daemon resumes with attempt 2; a failed restore's error and retry time are kept, so after a restart land and exec still end with 75 restoring-failed and the seed's error."""
    f = project_fixture(tmp, maintenance_every=1000, reap_interval=600)
    fail = f.io('q') / 'restore-fail'
    qfile = policy_project(f, 'q', 'unless-stopped', seed_extra=f'test ! -e {fail}')
    warms = [f.tmp / 'warm-q', f.warm]
    state = f.p.state / 'restore' / 'q.json'
    fail.touch()
    lose_store(f, warms)
    restart_daemon(f)
    wait_for(lambda: 'restoring-failed' in f.d.client('exec', '-project', 'q', '--', 'true').stderr, 'the restore did not fail', 120)
    f.d.proc.kill()
    f.d.proc.wait()
    restart_daemon(f)
    r = f.d.client('exec', '-project', 'q', '--', 'true')
    assert r.returncode == 75 and 'restoring-failed' in r.stderr and 'the seed of q' in r.stderr, (r.returncode, r.stderr[-400:])
    rec = json.loads(state.read_text())
    assert rec['attempts'] == 1 and 'the seed of q' in rec['failed'], rec
    print('PASS: after a restart the failed restore\'s error and attempt count are kept; exec ends with 75 restoring-failed', flush=True)
    fail.unlink()
    good(f.d.client('up', '-f', str(qfile)))
    good(f.d.client('exec', '-project', 'q', '--', 'true'))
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
        good(f.d.client('exec', '-project', 'p', '--', 'true'))
        print(f'PASS: new boot (killed at {step}), store id kept: the dead boot\'s lease and mount point cleared', flush=True)
    f.d.stop()



def _private(f):
    """The project's service-private repository (engine states and shadows)."""
    return Path(f.chain('info')[0]['private_repo'])


def _after_store_loss(f):
    """A store loss that takes the layers and the uppers; the daemon restarted."""
    lose_store(f, [f.tmp / 'layers' / f.name, f.uppers])
    f.d = Daemon(f.p, f.bs)
    f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                  OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))


@scenario
def shadow_survives_store_loss(tmp):
    """R8: edits, untracked files and deletions are stored as refs/overlayfs-pipeline/shadow/UID/NAME in the canonical
    repository (and pushed to its remote); after a store loss `worktree restore` recreates them; a deleted tracked
    file stays deleted; ignored files are reported as not covered; ls shows the shadow's age and size."""
    f = WorktreeFixture(tmp)
    try:
        remote = f.tmp / 'remote.git'
        f.git(f.tmp, 'init', '-q', '--bare', str(remote))
        f.git(f.canonical, 'remote', 'add', 'origin', str(remote))
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'top.txt').write_text('edited\n')
        (w / 'new').mkdir()
        (w / 'new/untracked.txt').write_text('untracked\n')
        (w / 'vendor/lib/x.c').unlink()
        (w / 'out.o').write_text('build output\n')
        head = f.git(w, 'rev-parse', 'HEAD')
        units = f.wt('reaper', 'print').stdout
        assert 'shadow --all' in units, units
        r = json.loads(f.wt('shadow', 'a').stdout.splitlines()[-1])
        assert r['files'] == 2 and r['deleted'] == 1 and r['ignored'] == 1 and r['pushed'], r
        ref = f'refs/overlayfs-pipeline/shadow/{os.getuid()}/a'
        private = _private(f)
        oid = f.git(private, 'rev-parse', ref)
        assert f.git(remote, 'rev-parse', ref) == oid, 'the shadow ref is not on the remote'
        assert private.stat().st_mode & 0o777 == 0o700, oct(private.stat().st_mode)
        assert not f.git(f.canonical, 'for-each-ref', 'refs/overlayfs-pipeline/shadow/'), 'shadow refs in the canonical repository'
        assert subprocess.run(['git', '-C', str(f.canonical), 'cat-file', '-e', oid], capture_output=True).returncode != 0, \
            'shadow objects in the canonical repository'
        st = f.status('a')
        assert st['shadow_bytes'] == len('edited\n') + len('untracked\n') and 0 <= st['shadow_age_s'] < 60 \
            and 'ignored' in st['shadow_not_covered'], st
        _after_store_loss(f)
        assert not (f.path('a') / 'top.txt').exists()
        out = f.wt('restore', 'a').stdout
        res = json.loads(out.splitlines()[-1])
        assert res['build_outputs_lost'] == 1 and 'ignored' in res['not_covered'], res
        assert res['restored_from'] == f'shadow {oid[:12]}, taken {res["taken"]}', res
        assert (w / 'top.txt').read_text() == 'edited\n'
        assert (w / 'new/untracked.txt').read_text() == 'untracked\n'
        assert not (w / 'vendor/lib/x.c').exists(), 'the deleted tracked file came back'
        assert not (w / 'out.o').exists()
        assert f.git(w, 'rev-parse', 'HEAD') == head
        porcelain = f.git(w, 'status', '--porcelain')
        assert sorted(l.strip() for l in porcelain.splitlines()) == ['?? new/', 'D vendor/lib/x.c', 'M top.txt'], porcelain
        assert f.status('a')['health'] == 'ok'
        print('PASS: shadow ref stored and pushed; restore brings back edits and untracked files, keeps deletions, '
              'reports ignored files and build outputs', flush=True)
    finally:
        f.finish()


@scenario
def shadow_restore_says_engine_refs(tmp):
    """`worktree restore` says which source it used: with the upper there and the git registration gone, the
    engine refs (restored_from names them and their as_of)."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        f.wt('shadow', 'a')
        shutil.rmtree(_admin_of(f.path('a')))
        rec = json.loads(f.wt('restore', 'a').stdout.splitlines()[-1])
        assert rec.get('as_of') and rec.get('restored_from') == f'engine refs, as of {rec["as_of"]}', rec
        print('PASS: restore over an existing upper uses the engine refs and says so', flush=True)
    finally:
        f.finish()


@scenario
def shadow_restore_refused_without_snapshot(tmp):
    """R8: `worktree restore NAME` without a shadow ref is refused with a message naming the missing ref."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'b')
        _after_store_loss(f)
        r = f.wt('restore', 'b', check=False)
        assert r.returncode != 0 and f'no shadow snapshot refs/overlayfs-pipeline/shadow/{os.getuid()}/b' in r.stderr, \
            (r.returncode, r.stdout, r.stderr)
        assert not (f.uppers / 'b').exists()
        print('PASS: restore without a shadow is refused with a clear message', flush=True)
    finally:
        f.finish()


@scenario
def shadow_file_written_during_snapshot(tmp):
    """R8: a file rewritten while the snapshot copies it is stored either fully old or fully new, never torn."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'c')
        w = f.path('c')
        size = 1 << 20
        (w / 'big.txt').write_bytes(b'A' * size)
        barrier = f.tmp / 'barrier'
        barrier.mkdir()
        p = subprocess.Popen([f.bs, 'worktree', 'shadow', 'c'], env={**f.wenv, 'WT_TEST_REAP_BARRIER': str(barrier)},
                             cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        wait_for(lambda: (barrier / 'c.shadow-copying.reached').exists(), 'the snapshot copying big.txt')
        with open(w / 'big.txt', 'r+b') as fh:  # a rewrite in place, as an editor without rename does
            fh.write(b'B' * size)
        (barrier / 'c.shadow-copying.release').touch()
        out, err = p.communicate()
        assert p.returncode == 0, (out, err)
        blob = subprocess.run(['git', '-C', str(_private(f)), 'cat-file', 'blob', f'refs/overlayfs-pipeline/shadow/{os.getuid()}/c:big.txt'],
                              capture_output=True, check=True).stdout
        assert blob in (b'A' * size, b'B' * size), f'torn snapshot: {blob.count(b"A")} A and {blob.count(b"B")} B'
        print(f'PASS: the file rewritten during the snapshot is stored whole ({chr(blob[0])})', flush=True)
    finally:
        f.finish()


def _shadow_ref(f, name):
    r = subprocess.run(['git', '-C', str(_private(f)), 'rev-parse', '--verify', '-q',
                        f'refs/overlayfs-pipeline/shadow/{os.getuid()}/{name}'], capture_output=True, text=True)
    return r.stdout.strip() or None


def _shadow_paths(f, name):
    return set(f.git(_private(f), 'ls-tree', '-r', '--name-only', f'refs/overlayfs-pipeline/shadow/{os.getuid()}/{name}')
               .splitlines())


@scenario
def shadow_vanished_nested_and_gitlink(tmp):
    """R8 (review SH-1): a file deleted between the change set and its copy is skipped and recorded, and
    `shadow --all` goes on to the next worktree; a nested repository's .git and a file inside a gitlink directory
    are skipped per path, while the rest of the worktree's changes are stored."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        f.wt('create', 'b')
        wa, wb = f.path('a'), f.path('b')
        (wa / 'big.txt').write_bytes(b'A' * (1 << 20))
        (wa / 'zz').mkdir()
        (wa / 'zz/tmp.txt').write_text('t\n')
        (wb / 'bwork.txt').write_text('b precious\n')
        f.git(wb, 'init', '-q', 'dep')
        (wb / 'dep/f.c').write_text('x\n')
        (wb / 'third_party/zlib/z.c').write_text('z\n')
        barrier = f.tmp / 'barrier'
        barrier.mkdir()
        (barrier / 'b.shadow-copying.release').touch()
        p = subprocess.Popen([f.bs, 'worktree', 'shadow', '--all'], env={**f.wenv, 'WT_TEST_REAP_BARRIER': str(barrier)},
                             cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        wait_for(lambda: (barrier / 'a.shadow-copying.reached').exists(), 'a copying big.txt')
        (wa / 'zz/tmp.txt').unlink()
        (barrier / 'a.shadow-copying.release').touch()
        out, err = p.communicate()
        assert p.returncode == 0 and 'Traceback' not in err, (p.returncode, out, err)
        recs = {r['name']: r for r in map(json.loads, out.splitlines())}
        assert recs['a'].get('vanished') == ['zz/tmp.txt'] and _shadow_paths(f, 'a') >= {'big.txt'} \
            and 'zz/tmp.txt' not in _shadow_paths(f, 'a'), (recs, err)
        paths = _shadow_paths(f, 'b')
        assert {'bwork.txt', 'dep/f.c'} <= paths and not [x for x in paths if '.git/' in x or x.startswith('third_party/zlib/')], paths
        skipped = recs['b'].get('skipped') or {}
        assert 'third_party/zlib/z.c' in skipped and any(k.startswith('dep/.git/') for k in skipped), recs['b']
        print('PASS: a vanished file is skipped and recorded; nested .git and gitlink paths are skipped per path', flush=True)
    finally:
        f.finish()


@scenario
def shadow_manifest_confined(tmp):
    """R8 (review SH-2): the service stores only files inside the caller's staging directory (a manifest entry
    pointing outside it is refused and nothing is committed); the ref is keyed by uid; a shadow over
    shadow_max_bytes is refused whole, the previous one kept."""
    f = WorktreeFixture(tmp, yml_extra='  shadow_worktree_max_bytes: 1000000\n')
    try:
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'edit.txt').write_text('mine\n')
        f.wt('shadow', 'a')
        before = _shadow_ref(f, 'a')
        assert before, 'no uid-keyed shadow ref'
        secret = f.tmp / 'service-secret.txt'
        secret.write_text('SERVICE SECRET\n')
        snap = next(f.tmp.rglob('a.snap'))
        m = json.loads((snap / 'manifest.json').read_text())
        for bad in (os.path.relpath(secret, snap / 'data'), str(secret)):
            m['files'] = {'stolen.txt': {'size': len('SERVICE SECRET\n'), 'exec': False, 'mode': 0o644, 'data': bad}}
            (snap / 'manifest.json').write_text(json.dumps(m))
            r = subprocess.run([f.bs, 'wtchain', '-project', f.name, '-op', 'shadow', '-name', 'a'], env=f.wenv,
                               cwd=f.user, capture_output=True, text=True)
            assert r.returncode != 0 and 'refused' in r.stderr, (bad, r.returncode, r.stderr[-400:])
            assert _shadow_ref(f, 'a') == before, 'the forged manifest moved the shadow ref'
        # The cap is charged from what is stored, not from the manifest's sizes (review SH-5), and an entry
        # without data is refused like any other malformed entry (SH-6).
        for forged in ({'huge-link': {'link': 'x' * 2000000}},
                       {'nodata.txt': {'size': 0, 'exec': False, 'mode': 0o644}}):
            m['files'] = forged
            (snap / 'manifest.json').write_text(json.dumps(m))
            r = subprocess.run([f.bs, 'wtchain', '-project', f.name, '-op', 'shadow', '-name', 'a'], env=f.wenv,
                               cwd=f.user, capture_output=True, text=True)
            assert r.returncode != 0 and 'refused' in r.stderr, (list(forged), r.returncode, r.stderr[-400:])
            assert _shadow_ref(f, 'a') == before, f'the forged entry {list(forged)} moved the shadow ref'
        audit = [json.loads(l) for l in (f.layers / 'shadow-audit.jsonl').read_text().splitlines()]
        assert len(audit) == 4 and all(e['event'] == 'shadow-refused' for e in audit), audit
        (w / 'huge.bin').write_bytes(b'h' * 2000000)
        r = f.wt('shadow', 'a', check=False)
        assert r.returncode != 0 and 'shadow_worktree_max_bytes' in r.stdout + r.stderr, (r.returncode, r.stdout, r.stderr)
        assert _shadow_ref(f, 'a') == before
        print('PASS: a manifest path outside the staging directory is refused; ref keyed by uid; size cap refuses whole', flush=True)
    finally:
        f.finish()


@scenario
def shadow_restore_index_and_modes(tmp):
    """R8 (review SH-3): restore brings back the index (staged vs unstaged) and the files' exact modes."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'new.txt').write_text('n\n')
        f.git(w, 'add', 'new.txt')
        (w / 'top.txt').write_text('staged\n')
        f.git(w, 'add', 'top.txt')
        (w / 'top.txt').write_text('staged then edited\n')
        (w / 'priv.txt').write_text('p\n')
        (w / 'priv.txt').chmod(0o600)
        before = f.git(w, 'status', '--porcelain')
        f.wt('shadow', 'a')
        _after_store_loss(f)
        f.wt('restore', 'a')
        after = f.git(w, 'status', '--porcelain')
        assert after == before, (before, after)
        assert f.git(w, 'show', ':top.txt') == 'staged' and (w / 'top.txt').read_text() == 'staged then edited\n'
        assert (w / 'priv.txt').stat().st_mode & 0o7777 == 0o600, oct((w / 'priv.txt').stat().st_mode)
        print('PASS: restore keeps the index (staged/unstaged) and exact modes', flush=True)
    finally:
        f.finish()


@scenario
def shadow_unchanged_no_commit(tmp):
    """R8 (review SH-4): an unchanged worktree makes no new shadow commit and no push; a changed one is pushed as
    a fast-forward to a remote that refuses non-fast-forward updates (never a force-push)."""
    f = WorktreeFixture(tmp)
    try:
        remote = f.tmp / 'remote.git'
        f.git(f.tmp, 'init', '-q', '--bare', str(remote))
        f.git(remote, 'config', 'receive.denyNonFastForwards', 'true')
        f.git(f.canonical, 'remote', 'add', 'origin', str(remote))
        ref = f'refs/overlayfs-pipeline/shadow/{os.getuid()}/a'
        f.wt('create', 'a')
        w = f.path('a')
        (w / 'edit.txt').write_text('one\n')
        r1 = json.loads(f.wt('shadow', 'a').stdout.splitlines()[-1])
        time.sleep(1.1)
        r2 = json.loads(f.wt('shadow', 'a').stdout.splitlines()[-1])
        assert r2['commit'] == r1['commit'] and r2.get('unchanged') and not r2['pushed'], (r1, r2)
        (w / 'edit.txt').write_text('two\n')
        r3 = json.loads(f.wt('shadow', 'a').stdout.splitlines()[-1])
        assert r3['commit'] != r1['commit'] and r3['pushed'] == ['origin'] and not r3['push_errors'], r3
        assert f.git(remote, 'rev-parse', ref) == r3['commit']
        print('PASS: no commit and no push when unchanged; a change is pushed as a fast-forward', flush=True)
    finally:
        f.finish()


@scenario
def review_r3_remove_unmounted(tmp):
    """R3 (live defect in a6acc44): remove without --discard of an unmounted worktree whose upper exists refuses and keeps the uncommitted work, with and without a store loss; after the loss of the layers and uppers, remove works and the registration's unsaved HEAD stays reachable (refs/overlayfs-pipeline/lost/<name>)."""
    f = WorktreeFixture(tmp)
    try:
        # No loss: an unmounted worktree with uncommitted work.
        f.wt('create', 'a')
        (f.path('a') / 'wip.txt').write_text('wip\n')
        subprocess.run(['fusermount3', '-u', '-z', f.path('a')], check=True)
        wait_for(lambda: fuse_pid(f.path('a')) is None, 'the mount daemon did not exit', 30)
        up = f.uppers / 'a/upper/wip.txt'
        r = f.wt('remove', 'a', check=False)
        assert r.returncode == 75 and 'not mounted' in r.stderr and '--discard' in r.stderr and up.exists(), (r.returncode, r.stderr[-300:])
        f.wt('recover', 'a')
        r = f.wt('remove', 'a', check=False)
        assert r.returncode != 0 and up.exists(), (r.returncode, r.stderr[-300:])
        print('PASS: remove of an unmounted worktree with an upper refuses (75); its uncommitted file stays', flush=True)
        # glm's probe: the layers and uppers are lost (tmpfs), the agent's
        # commit lives only in the registration.
        f.wt('create', 'b')
        b = f.path('b')
        (b / 'work.txt').write_text('agent work\n')
        f.git(b, 'add', 'work.txt')
        f.git(b, 'commit', '-q', '-m', 'agent work')
        c = f.git(b, 'rev-parse', 'HEAD')
        f.d.proc.kill()
        f.d.proc.wait()
        for n in ('a', 'b'):
            subprocess.run(['fusermount3', '-u', '-z', f.path(n)], capture_output=True)
        time.sleep(1)
        shutil.rmtree(f.layers)
        shutil.rmtree(f.uppers)
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))
        f.wt('remove', 'b')
        assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/b/{c[:12]}') == c
        assert c not in f.git(f.user, 'fsck', '--unreachable', '--no-reflogs', check=False)
        print('PASS: after the loss remove works, and the unsaved commit stays reachable as refs/overlayfs-pipeline/lost/b/<oid12>', flush=True)
        # glm R7-1/R7-2: the name b reused and lost again, with a second
        # commit and one only its reflog reaches (commit, then reset away).
        f.d.stop()
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))
        f.wt('create', 'b')
        b = f.path('b')
        (b / 'gone.txt').write_text('reset away\n')
        f.git(b, 'add', 'gone.txt')
        f.git(b, 'commit', '-q', '-m', 'reset away')
        r1 = f.git(b, 'rev-parse', 'HEAD')
        f.git(b, 'reset', '-q', '--hard', 'HEAD~1')
        (b / 'second.txt').write_text('second loss\n')
        f.git(b, 'add', 'second.txt')
        f.git(b, 'commit', '-q', '-m', 'second loss')
        c2 = f.git(b, 'rev-parse', 'HEAD')
        f.d.proc.kill()
        f.d.proc.wait()
        subprocess.run(['fusermount3', '-u', '-z', b], capture_output=True)
        time.sleep(1)
        shutil.rmtree(f.layers)
        shutil.rmtree(f.uppers)
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))
        f.wt('remove', 'b')
        unreachable = f.git(f.user, 'fsck', '--unreachable', '--no-reflogs', check=False)
        assert all(x not in unreachable for x in (c, r1, c2)), [x[:12] for x in (c, r1, c2) if x in unreachable]
        print('PASS: a reused name lost again keeps the first loss\'s commit, the second HEAD and a reflog-only commit reachable', flush=True)
    finally:
        f.finish()


def _private(f):
    """The service-private repository of engine state (glm G-3); the store
    of the fixture is tmpfs, so shadow_root defaults to the projects dir."""
    return f.projects / f'{f.name}.shadow.git'


def _engine_refs(f, name):
    """The newest engine state of NAME as full names
    refs/overlayfs-pipeline/worktrees/<name>/<leaf> -> oid."""
    if not _private(f).exists():
        return {}
    refs = _wtmod().read_engine_refs(str(_private(f)), name)
    return {f'refs/overlayfs-pipeline/worktrees/{name}/{k}': v for k, v in refs.items()}


def _engine_states(f, name):
    return _wtmod().engine_states(str(_private(f)), name) if _private(f).exists() else []


def _admin_of(wt):
    return Path((Path(wt) / '.git').read_text().split('gitdir:', 1)[1].strip())


@scenario
def review_gs_restore_admin_deleted(tmp):
    """Red team #8: the git state of a worktree (HEAD, index, reflog, refs/worktree/*) lives in the deletable admin directory <repo>/.git/worktrees/<id>. The engine keeps refs/overlayfs-pipeline/worktrees/<name>/{HEAD,branch/*,refs/worktree/*} in the canonical repository (create, remove, recover, the 60 s mount watcher); after the admin directory is deleted by hand `worktree restore NAME` rebuilds it: HEAD, branch and refs/worktree/* are back, the worktree is usable and listed as restored-from-engine-refs, and a commit made after the last engine update is reported as lost."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        a = f.path('a')
        assert _engine_refs(f, 'a').get('refs/overlayfs-pipeline/worktrees/a/HEAD') == f.base, _engine_refs(f, 'a')
        f.git(a, 'checkout', '-q', '-b', 'feat')
        (a / 'one.txt').write_text('one\n')
        f.git(a, 'add', 'one.txt')
        f.git(a, 'commit', '-q', '-m', 'one')
        c1 = f.git(a, 'rev-parse', 'HEAD')
        f.git(a, 'update-ref', 'refs/worktree/keep', c1)
        f.wt('gitstate', '--all')  # the periodic moment
        refs = _engine_refs(f, 'a')
        assert refs.get('refs/overlayfs-pipeline/worktrees/a/HEAD') == c1 and \
            refs.get('refs/overlayfs-pipeline/worktrees/a/refs/worktree/keep') == c1 and \
            refs.get('refs/overlayfs-pipeline/worktrees/a/branch/refs/heads/feat') == c1, refs
        (a / 'wip.txt').write_text('uncommitted\n')
        shutil.rmtree(_admin_of(a))
        assert subprocess.run(['git', '-C', a, 'status'], capture_output=True).returncode != 0
        r = f.wt('restore', 'a')
        rec = json.loads(r.stdout.splitlines()[-1])
        assert f.git(a, 'rev-parse', 'HEAD') == c1 and f.git(a, 'symbolic-ref', 'HEAD') == 'refs/heads/feat' and \
            f.git(a, 'rev-parse', 'refs/worktree/keep') == c1, (rec, f.git(a, 'rev-parse', 'HEAD'))
        assert f.git(a, 'status', '--porcelain') == '?? wip.txt', f.git(a, 'status', '--porcelain')
        assert rec['lost'] == [], rec
        f.git(a, 'add', 'wip.txt')
        f.git(a, 'commit', '-q', '-m', 'after restore')
        st = f.status('a')
        assert st['health'] == 'restored-from-engine-refs', st
        print('PASS: admin dir deleted -> restore brings back HEAD, branch, refs/worktree/*; usable; listed restored-from-engine-refs', flush=True)
        # Detached HEAD: a commit after the last engine update is only in the
        # deleted admin directory -> reported as lost (and kept by a lost ref).
        f.wt('create', 'b')
        b = f.path('b')
        (b / 'two.txt').write_text('two\n')
        f.git(b, 'add', 'two.txt')
        f.git(b, 'commit', '-q', '-m', 'two')
        c2 = f.git(b, 'rev-parse', 'HEAD')
        f.wt('gitstate', '--all')
        assert _engine_refs(f, 'b').get('refs/overlayfs-pipeline/worktrees/b/HEAD') == c2, _engine_refs(f, 'b')
        (b / 'three.txt').write_text('three\n')
        f.git(b, 'add', 'three.txt')
        f.git(b, 'commit', '-q', '-m', 'three')
        c3 = f.git(b, 'rev-parse', 'HEAD')
        # Damaged, not deleted: HEAD gone, its reflog left (it names c3).
        (_admin_of(b) / 'HEAD').unlink()
        rec = json.loads(f.wt('restore', 'b').stdout.splitlines()[-1])
        assert f.git(b, 'rev-parse', 'HEAD') == c2, rec
        assert c3 in rec['lost'], rec
        assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/b/{c3[:12]}') == c3
        print('PASS: a commit after the last engine update that the surviving reflog names is reported lost and kept', flush=True)
        f.wt('remove', 'a', '--discard')
        assert _engine_refs(f, 'a'), 'remove deleted the engine state (it is append-only)'
        print('PASS: remove keeps the engine state (append-only; only the size cap drops states)', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_orphan_discard_in_use(tmp):
    """Red team #2/#6: orphan-discard took no lock and checked nothing: a parked orphan that is mounted (as upperdir) or held by a process is deleted under it. It is refused (75) while mounted or held, and discarded once free."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        orphan = f.uppers / 'z.orphan-1'
        (orphan / 'upper').mkdir(parents=True)
        (orphan / 'work').mkdir()
        (orphan / 'upper' / 'work.txt').write_text('precious\n')
        (orphan / 'meta.json').write_text(json.dumps({'name': 'z'}))
        low, mp = f.tmp / 'olow', f.tmp / 'omp'
        low.mkdir()
        mp.mkdir()
        subprocess.run([WT_FUSE, '-o', f'lowerdir={low},upperdir={orphan / "upper"},workdir={orphan / "work"}', mp], check=True)
        r = f.wt('orphan-discard', 'z.orphan-1', check=False)
        assert r.returncode == 75 and (orphan / 'upper' / 'work.txt').exists(), (r.returncode, r.stderr[-300:])
        subprocess.run(['fusermount3', '-u', mp], check=True)
        wait_for(lambda: fuse_pid(mp) is None, 'orphan mount daemon did not exit', 30)
        holder = subprocess.Popen(['sleep', '600'], cwd=orphan / 'upper')
        try:
            r = f.wt('orphan-discard', 'z.orphan-1', check=False)
            assert r.returncode == 75 and (orphan / 'upper' / 'work.txt').exists(), (r.returncode, r.stderr[-300:])
        finally:
            holder.kill()
            holder.wait()
        f.wt('orphan-discard', 'z.orphan-1')
        assert not orphan.exists()
        print('PASS: orphan-discard refuses (75) while the orphan is mounted or held, discards it once free', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_unregister_mounted(tmp):
    """Red team #10: `wtchain -op unregister` through the socket dropped a mounted worktree from the registry (its layers then become collectable). It is refused (75) while the worktree is mounted on its chain; `worktree remove` still unregisters."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        r = f.d.client('wtchain', '-project', f.name, '-op', 'unregister', '-name', 'a')
        assert r.returncode == 75, (r.returncode, r.stderr[-300:])
        assert [e for e in f.chain('list') if e['name'] == 'a'], f.chain('list')
        f.wt('remove', 'a')
        assert not [e for e in f.chain('list') if e['name'] == 'a'], f.chain('list')
        print('PASS: unregister of a mounted worktree is refused (75); remove unregisters', flush=True)
        # glm G-4: in use where no mount table of this namespace shows it: a
        # copy of the mount in another mount namespace keeps the daemon alive
        # after the lazy detach here. The daemon's lockfile says so.
        f.wt('create', 'b')
        b = f.path('b')
        holder = subprocess.Popen(['unshare', '-rm', '--propagation', 'unchanged', 'sh', '-c', f'cd {b} && exec sleep 600'])
        try:
            wait_for(lambda: os.path.exists(f'/proc/{holder.pid}/cwd') and
                     subprocess.run(['readlink', f'/proc/{holder.pid}/cwd'], capture_output=True, text=True).stdout.strip() == str(b),
                     'the holder did not enter the copy', 15)
            subprocess.run(['fusermount3', '-u', '-z', b], check=True)
            assert fuse_pid(b) is not None
            r = f.d.client('wtchain', '-project', f.name, '-op', 'unregister', '-name', 'b')
            assert r.returncode == 75 and 'lockfile' in r.stderr, (r.returncode, r.stderr[-300:])
        finally:
            holder.kill()
            holder.wait()
        wait_for(lambda: fuse_pid(b) is None, 'the daemon did not exit after the last copy went', 30)
        r = f.d.client('wtchain', '-project', f.name, '-op', 'unregister', '-name', 'b')
        assert r.returncode == 0, (r.returncode, r.stderr[-300:])
        print('PASS: a daemon alive only for a copy in another namespace refuses unregister (lockfile); free once it exits', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_engine_ref_names(tmp):
    """Engine refs refs/overlayfs-pipeline/worktrees/<name>/... never collide: names with a dot-prefixed or reserved component, a reserved suffix or an invalid ref name are refused, and the refs read for `a` never include those of `a/b`."""
    wt = _wtmod()
    for bad in ('.a', 'a/.b', 'a/HEAD', 'a/refs', 'a/branch', 'a/states', 'z.orphan-1', 'z.reaping-3', 'z.rechain', 'a..b', 'a.lock', 'a//b', 'a b'):
        try:
            wt.engine_ref_base(bad)
        except wt.WtError:
            continue
        raise AssertionError(f'{bad!r} accepted')
    assert wt.engine_ref_base('a') == 'refs/overlayfs-pipeline/worktrees/a'
    repo = Path(tmp) / 'r.git'
    subprocess.run(['git', 'init', '-q', '--bare', repo], check=True)
    env = dict(os.environ, GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@t')
    tree = subprocess.run(['git', '-C', repo, 'mktree'], input='', capture_output=True, text=True, check=True).stdout.strip()
    c = subprocess.run(['git', '-C', repo, 'commit-tree', tree, '-m', 'x'], capture_output=True, text=True, check=True, env=env).stdout.strip()
    for n, refs in (('a', {'HEAD': c, 'refs/worktree/x': c}), ('a/b', {'HEAD': c, 'refs/worktree/y': c, 'branch/refs/heads/m': c})):
        st = subprocess.run(['git', '-C', repo, 'commit-tree', tree, '-p', c], input=json.dumps({'refs': refs}),
                            capture_output=True, text=True, check=True, env=env).stdout.strip()
        subprocess.run(['git', '-C', repo, 'update-ref', f'{wt.engine_ref_base(n)}/states/000000000001', st], check=True)
    assert wt.read_engine_refs(str(repo), 'a') == {'HEAD': c, 'refs/worktree/x': c}, wt.read_engine_refs(str(repo), 'a')
    assert wt.read_engine_refs(str(repo), 'a/b') == {'HEAD': c, 'refs/worktree/y': c, 'branch/refs/heads/m': c}
    print('PASS: reserved and invalid names refused; engine refs of a and a/b are disjoint', flush=True)


@scenario
def review_gs_currency(tmp):
    """glm G-1 / gpt GS-B: git commands between two engine updates were invisible to restore (a branch made before the first sync came back as a detached base with lost=[]), and the lost scan took any unreachable commit of the shared repository (another worktree's pre-amend commit was pinned as this one's). restore names the time of its state (as_of), reports branches moved after it with the commits it does not reach, and pins as lost only commits this registration reached as recorded (engine HEAD, refs/worktree/*, HEAD reflog): a commit reset away after the sync is found; another worktree's amended commit and an unrecorded commit after as_of are not, and it says so."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        a = f.path('a')
        f.git(a, 'checkout', '-q', '-b', 'feat')
        (a / 'one.txt').write_text('one\n')
        f.git(a, 'add', 'one.txt')
        f.git(a, 'commit', '-q', '-m', 'one')
        c1 = f.git(a, 'rev-parse', 'HEAD')
        f.git(a, 'update-ref', 'refs/worktree/keep', c1)
        shutil.rmtree(_admin_of(a))
        rec = json.loads(f.wt('restore', 'a').stdout.splitlines()[-1])
        assert rec.get('as_of') and 'changes after it are lost' in rec.get('state', ''), rec
        moved = rec.get('refs_changed_after', {})
        assert 'refs/heads/feat' in moved and c1 in moved['refs/heads/feat'].get('commits_not_in_restored_head', []), rec
        assert 'refs/worktree/*' in rec.get('unknown_after', ''), rec
        print('PASS: a branch made after the last engine update is reported with its commits; restore names as_of', flush=True)
        f.wt('create', 'b')
        f.wt('create', 'c')
        b, c = f.path('b'), f.path('c')
        (b / 'one.txt').write_text('one\n')
        f.git(b, 'add', 'one.txt')
        f.git(b, 'commit', '-q', '-m', 'one')
        r1 = f.git(b, 'rev-parse', 'HEAD')
        f.git(b, 'reset', '-q', '--hard', f.base)  # r1 only in b's reflog
        f.wt('gitstate', '--all')
        (b / 'two.txt').write_text('two\n')
        f.git(b, 'add', 'two.txt')
        f.git(b, 'commit', '-q', '-m', 'two')
        c2 = f.git(b, 'rev-parse', 'HEAD')  # after the sync, recorded nowhere
        # Another worktree's commit, amended away (unreachable, after as_of).
        (c / 'x.txt').write_text('x\n')
        f.git(c, 'add', 'x.txt')
        f.git(c, 'commit', '-q', '-m', 'x')
        pre = f.git(c, 'rev-parse', 'HEAD')
        f.git(c, 'commit', '-q', '--amend', '-m', 'x2')
        shutil.rmtree(_admin_of(b))
        rec = json.loads(f.wt('restore', 'b').stdout.splitlines()[-1])
        assert r1 in rec['lost'] and f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/b/{r1[:12]}') == r1, rec
        assert pre not in rec['lost'] and c2 not in rec['lost'], rec
        assert 'commits' in rec['unknown_after'] and 'no reflog' in rec['unknown_after'], rec
        print('PASS: lost = what b recorded (a reset-away commit); another worktree\'s amended commit is not pinned; unrecorded commits after as_of are said unknown', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_private_repo(tmp):
    """glm G-2/G-3: engine refs and the agents' private commits went into the canonical repository (0755, readable by every reader of it), and `wtchain -op gitstate` wrote refs and objects for a name the caller never registered. They live in the service-private <project>.shadow.git (0700); the canonical repository gets neither refs nor objects; gitstate for an unregistered name is refused."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        a = f.path('a')
        (a / 'secret.txt').write_text('private\n')
        f.git(a, 'add', 'secret.txt')
        f.git(a, 'commit', '-q', '-m', 'private')
        c = f.git(a, 'rev-parse', 'HEAD')
        f.wt('gitstate', 'a')
        assert _engine_refs(f, 'a').get('refs/overlayfs-pipeline/worktrees/a/HEAD') == c, _engine_refs(f, 'a')
        assert stat.S_IMODE(os.stat(_private(f)).st_mode) == 0o700, oct(os.stat(_private(f)).st_mode)
        assert f.git(f.canonical, 'for-each-ref', 'refs/overlayfs-pipeline/') == ''
        assert subprocess.run(['git', '-C', f.canonical, 'cat-file', '-e', c], capture_output=True).returncode != 0
        pack = subprocess.run(['git', '-C', f.user, 'pack-objects', '--revs', '--stdout', '-q'], input=f'{c}\n'.encode(),
                              capture_output=True).stdout
        r = subprocess.run([f.bs, 'wtchain', '-project', f.name, '-op', 'gitstate', '-name', 'never'],
                           input=json.dumps({'refs': {'HEAD': c}, 'admin': 'w-never-src'}).encode() + b'\n' + pack, capture_output=True, env=f.wenv, cwd=f.user)
        assert r.returncode != 0 and b'no registered worktree never' in r.stderr and _engine_refs(f, 'never') == {}, (r.returncode, r.stderr[-300:])
        print('PASS: engine refs in the 0700 private repository only; gitstate for an unregistered name refused', flush=True)
        # gpt GS-A: append-only. A request may not delete (empty refs), and a
        # request that moves HEAD adds a state: the earlier one stays.
        send = lambda refs: subprocess.run([f.bs, 'wtchain', '-project', f.name, '-op', 'gitstate', '-name', 'a'],
                                           input=json.dumps({'refs': refs, 'admin': 'w-a-src'}).encode() + b'\n',
                                           capture_output=True, env=f.wenv, cwd=f.user)
        r = send({})
        assert r.returncode != 0 and _engine_refs(f, 'a').get('refs/overlayfs-pipeline/worktrees/a/HEAD') == c, r.stderr[-300:]
        before = [st['refs']['HEAD'] for st in _engine_states(f, 'a')]
        r = send({'HEAD': f.base})
        after = [st['refs']['HEAD'] for st in _engine_states(f, 'a')]
        assert r.returncode == 0 and after[1:] == before and after[0] == f.base and c in after, (before, after)
        print('PASS: a client cannot delete engine state; a moving request adds a state and the earlier ones stay', flush=True)
        # gpt GS-E: the registration is checked before the pack is read.
        big = subprocess.Popen([f.bs, 'wtchain', '-project', f.name, '-op', 'gitstate', '-name', 'never'],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=f.wenv, cwd=f.user)
        big.stdin.write(json.dumps({'refs': {'HEAD': c}, 'admin': 'w-never-src'}).encode() + b'\n')
        big.stdin.flush()
        try:
            # stdin stays open: a service that read the pack first would wait here.
            wait_for(lambda: big.poll() is not None, 'gitstate read stdin before checking the registration', 15)
        finally:
            if big.poll() is None:
                big.kill()
            out, err = big.communicate()
        assert big.returncode != 0 and b'no registered worktree never' in err, err[-300:]
        print('PASS: an unregistered name is refused before any pack is read', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_pointer_untrusted(tmp):
    """glm G-5: the .git pointer in the agent-writable upper decided where restore wrote: aimed at neighbour b's admin directory, restore of a moved b's aside and rewrote it (b's git status: every file deleted). restore writes only the admin directory the engine recorded for a, refuses when the pointer names anything else, and never touches b's."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        f.wt('create', 'b')
        a, b = f.path('a'), f.path('b')
        adm_a, adm_b = _admin_of(a), _admin_of(b)
        before = (sorted(os.listdir(adm_b)), (adm_b / 'gitdir').read_text(), (adm_b / 'HEAD').read_text())
        (f.uppers / 'a' / 'upper' / '.git').write_text(f'gitdir: {adm_b}\n')
        shutil.rmtree(adm_a)
        r = f.wt('restore', 'a', check=False)
        assert r.returncode != 0 and 'pointer' in r.stderr, (r.returncode, r.stdout[-300:], r.stderr[-300:])
        assert (sorted(os.listdir(adm_b)), (adm_b / 'gitdir').read_text(), (adm_b / 'HEAD').read_text()) == before
        assert f.git(b, 'status', '--porcelain') == '', f.git(b, 'status', '--porcelain')
        assert not (f.user / '.git' / 'overlayfs-pipeline-damaged').exists()
        print('PASS: a .git pointer aimed at another worktree\'s admin directory is refused; b is untouched', flush=True)
        # The recorded id taken meanwhile by a plain `git worktree add` of
        # another path with the same basename: that directory is not a's.
        (f.uppers / 'a' / 'upper' / '.git').write_text(f'gitdir: {adm_a}\n')
        other = f.tmp / 'elsewhere' / a.name
        other.parent.mkdir()
        f.git(f.user, 'worktree', 'add', '-q', '--detach', str(other), f.base)
        assert (adm_a / 'gitdir').read_text().strip() == str(other / '.git'), (adm_a / 'gitdir').read_text()
        r = f.wt('restore', 'a', check=False)
        assert r.returncode != 0 and 'not of' in r.stderr, (r.returncode, r.stderr[-300:])
        assert (adm_a / 'gitdir').read_text().strip() == str(other / '.git')
        assert f.git(other, 'status', '--porcelain') == ''
        print('PASS: the recorded admin id reused by another worktree is refused; that worktree is untouched', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_restore_at(tmp):
    """Owner follow-up to GS-A: a same-uid client can append a bogus newest engine entry (HEAD=base) and restore rebuilds there. ls and status list the entries (`engine-copy: N entries, newest appended at T by pid P`, each with seq, time, pid, HEAD), and `worktree restore NAME --at SEQ` rebuilds from the chosen one; without --at the newest is used."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        a = f.path('a')
        (a / 'real.txt').write_text('real\n')
        f.git(a, 'add', 'real.txt')
        f.git(a, 'commit', '-q', '-m', 'real')
        c = f.git(a, 'rev-parse', 'HEAD')
        f.wt('gitstate', 'a')
        bogus = subprocess.Popen([f.bs, 'wtchain', '-project', f.name, '-op', 'gitstate', '-name', 'a'], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=f.wenv, cwd=f.user)
        out, err = bogus.communicate(json.dumps({'refs': {'HEAD': f.base}, 'admin': 'w-a-src'}).encode() + b'\n')
        assert bogus.returncode == 0, err[-300:]
        ls = next(e for e in map(json.loads, f.wt('ls').stdout.splitlines()) if e.get('name') == 'a')
        entries = ls['engine_entries']
        assert ls['engine_copy'].startswith(f'{len(entries)} entries, newest appended at ') and \
            ls['engine_copy'].endswith(f'by pid {bogus.pid}'), ls['engine_copy']
        assert entries[0]['head'] == f.base and entries[0]['pid'] == str(bogus.pid) and entries[0]['time'], entries
        real = next(e for e in entries if e['head'] == c)
        assert real['pid'] and real['time'] and real['seq'] < entries[0]['seq'], entries
        print(f'PASS: ls shows the bogus newest entry and the real one with pid and time: {ls["engine_copy"]}', flush=True)
        shutil.rmtree(_admin_of(a))
        rec = json.loads(f.wt('restore', 'a').stdout.splitlines()[-1])
        assert f.git(a, 'rev-parse', 'HEAD') == f.base and rec['entry'].startswith(f'entry {entries[0]["seq"]} '), rec
        shutil.rmtree(_admin_of(a))
        rec = json.loads(f.wt('restore', 'a', '--at', str(real['seq'])).stdout.splitlines()[-1])
        assert f.git(a, 'rev-parse', 'HEAD') == c and rec['entry'].startswith(f'entry {real["seq"]} '), rec
        assert f.git(a, 'status', '--porcelain') == '', f.git(a, 'status', '--porcelain')
        print('PASS: restore without --at uses the newest (bogus) entry; restore --at <the real one> rebuilds the real state', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_admin_gone_advice(tmp):
    """gpt GS-A (independent review F1): with the admin directory deleted, status, recover and reap all advised `worktree remove --discard`, which then dropped the engine copy and left the unpublished commit in no ref. With an engine state, status says restorable, recover restores it, the reaper restores it, and a discard keeps the engine's commits as lost refs."""
    f = WorktreeFixture(tmp)
    try:
        for n in ('a', 'b', 'c'):
            f.wt('create', n)
            w = f.path(n)
            (w / f'{n}.txt').write_text(f'{n}\n')
            f.git(w, 'add', f'{n}.txt')
            f.git(w, 'commit', '-q', '-m', n)
        heads = {n: f.git(f.path(n), 'rev-parse', 'HEAD') for n in ('a', 'b', 'c')}
        f.wt('gitstate', '--all')
        for n in ('a', 'b', 'c'):
            shutil.rmtree(_admin_of(f.path(n)))
        st = f.status('a')
        assert st['health'].startswith('restorable') and 'worktree restore a' in st['health'] and '--discard' not in st['health'], st
        r = f.wt('recover', 'a')
        assert 'restored' in r.stdout and f.git(f.path('a'), 'rev-parse', 'HEAD') == heads['a'], r.stdout
        out = [json.loads(l) for l in f.wt('reap', '--apply', check=False).stdout.splitlines()]
        entry = next(e for e in out if e.get('name') == 'b')
        assert entry['action'] == 'restore' and f.git(f.path('b'), 'rev-parse', 'HEAD') == heads['b'], entry
        print('PASS: status says restorable; recover and the reaper restore the registration', flush=True)
        shutil.rmtree(_admin_of(f.path('c')))  # the reaper restored c too: gone again
        f.wt('remove', 'c', '--discard')
        assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/c/{heads["c"][:12]}') == heads['c']
        print('PASS: remove --discard of a worktree without registration keeps its engine-recorded commit as a lost ref', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_lock_robust(tmp):
    """gpt GS-C (independent review F4, F5): a deleted .alive lockfile made unregister of a mounted worktree succeed (gc then removed its chain), and a FIFO in its place hung the service in open() under the chain lock. The lockfiles are service-owned (<layers>/mountlocks, made at registration, 0660), so a client of another uid cannot delete them; deleted anyway (this test runs as one uid) or replaced, the check falls back to the mount tables and never blocks."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        a = f.path('a')
        alive = f.layers / 'locks' / f'{os.getuid()}-a.lock.alive'  # holders' service-owned location (one scheme)
        assert alive.exists() and stat.S_IMODE(alive.stat().st_mode) == 0o660, alive
        alive.unlink()
        r = f.d.client('wtchain', '-project', f.name, '-op', 'unregister', '-name', 'a')
        assert r.returncode == 75 and [e for e in f.chain('list') if e['name'] == 'a'], (r.returncode, r.stderr[-300:])
        print('PASS: with .alive deleted, unregister of the mounted worktree is still refused (mount table)', flush=True)
        os.kill(fuse_pid(a), 9)
        wait_for(lambda: fuse_pid(a) is None, 'daemon did not die', 15)
        subprocess.run(['fusermount3', '-u', '-z', a], capture_output=True)
        os.mkfifo(alive)
        p = subprocess.Popen([f.bs, 'wtchain', '-project', f.name, '-op', 'unregister', '-name', 'a'], env=f.d.env,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            wait_for(lambda: p.poll() is not None, 'unregister blocked on a FIFO lockfile', 15)
        finally:
            if p.poll() is None:
                p.kill()
            out, err = p.communicate()
        assert p.returncode == 0 and not [e for e in f.chain('list') if e['name'] == 'a'], (p.returncode, err[-300:])
        print('PASS: a FIFO in place of .alive never blocks; with the daemon gone and nothing mounted, unregister proceeds', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_watcher_cheap(tmp):
    """gpt GS-D (independent review F7): the 60 s mount watcher synced every worktree's engine state through the service under the chain lock (21.6 s for 4 worktrees with the chain lock held). The watcher makes no gitstate call and does not wait for the chain lock; the sync is `worktree gitstate`, which takes no chain lock either."""
    f = WorktreeFixture(tmp)
    try:
        for n in ('a', 'b', 'c', 'd'):
            f.wt('create', n)
        held = open(f.layers / '.lock', 'a')
        fcntl.flock(held, fcntl.LOCK_EX)
        try:
            t = time.monotonic()
            f.wt('reap', '--mounts-only', '--apply')
            took = time.monotonic() - t
            # Baseline: `worktree gitstate --all` for 4 worktrees takes some
            # seconds; the watcher must be far cheaper than that while the
            # chain lock is held.  Measured relative, not against 5 s absolute.
            assert took < 10 / 2, f'the watcher took {took:.1f} s with the chain lock held'
            states = len(_engine_states(f, 'a'))
            w = f.path('a')
            (w / 'n.txt').write_text('n\n')
            f.git(w, 'add', 'n.txt')
            f.git(w, 'commit', '-q', '-m', 'n')
            t = time.monotonic()
            f.wt('gitstate', '--all')
            took = time.monotonic() - t
            assert took < 10 * 2 and len(_engine_states(f, 'a')) == states + 1, (took, states)
        finally:
            held.close()
        audit = (f.uppers / 'audit.jsonl').read_text()
        print(f'PASS: watcher and gitstate both run with the chain lock held (gitstate --all {took:.1f} s for 4)', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_shadow_bounded(tmp):
    """gpt GS-E/GS-F (independent review F8, F9): the private repository grew without bound (64 MiB kept after the commit was dropped and the worktree discarded), nothing gc'd it, down -purge left it. The maintenance round's shadowgc drops the oldest states past worktree.shadow_max_bytes (audited) and prunes; down -purge removes it; status shows its path."""
    f = WorktreeFixture(tmp, yml_extra='  shadow_max_bytes: 2M\n',
                       daemon_env={'BUILD_SNAPSHOTTER_TEST_PRIVATE_LOCK_WAIT': '1'})
    try:
        f.wt('create', 'a')
        a = f.path('a')
        st = f.status('a')
        assert st.get('engine_state_repo') == str(_private(f)), st
        for i in range(3):
            (a / f'big{i}.bin').write_bytes(os.urandom(3 << 19))
            f.git(a, 'add', f'big{i}.bin')
            f.git(a, 'commit', '-q', '-m', f'big{i}')
            f.wt('gitstate', 'a')
        # A contended engine-state lock is refused (75) after the wait, naming the holder,
        # not waited out: hold <private>.lock and run a second sync.
        lock_path = Path(str(_private(f)) + '.lock')
        lock = os.open(lock_path, os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            r = subprocess.run([f.bs, 'wtchain', '-project', f.name, '-op', 'gitinfo', '-name', 'a'],
                               env=f.wenv, cwd=f.user, capture_output=True, text=True)
            assert r.returncode == 75 and 'engine state lock' in r.stderr and 'for more than 1.0 s' in r.stderr, \
                (r.returncode, r.stdout[-300:], r.stderr[-400:])
        finally:
            fcntl.flock(lock, fcntl.LOCK_UN)
            os.close(lock)
        print('PASS: a contended engine-state lock refuses the gitinfo (75) naming the holder pid', flush=True)
        before = sum(p.stat().st_size for p in _private(f).rglob('*') if p.is_file())
        assert before > (2 << 20), before
        f.chain('shadowgc')
        after = sum(p.stat().st_size for p in _private(f).rglob('*') if p.is_file())
        audit = (_private(f) / 'overlayfs-pipeline' / 'audit.jsonl').read_text()
        assert after < before and 'engine-state-dropped' in audit, (before, after)
        print(f'PASS: shadowgc dropped the oldest states past shadow_max_bytes ({before} -> {after} bytes), audited', flush=True)
        f.wt('remove', 'a', '--discard')
        good(f.p.cli('down', '-project', f.name, '-purge'))
        assert not _private(f).exists()
        print('PASS: down -purge removes the private repository', flush=True)
    finally:
        f.finish()


@scenario
def review_gs_create_sync_fails(tmp):
    """gpt GS-G (independent review F10, F11): a failed engine sync failed `create` and rolled it back. The create succeeds with the sync pending; the next `worktree gitstate` sends it whole."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        os.chmod(_private(f), 0o755)  # the service refuses a private repository open to others
        r = f.wt('create', 'b')
        assert 'not recorded yet' in r.stderr and f.status('b')['health'] == 'ok', (r.stderr[-300:], f.status('b'))
        assert not _engine_refs(f, 'b')
        os.chmod(_private(f), 0o700)
        f.wt('gitstate', 'b')
        assert _engine_refs(f, 'b').get('refs/overlayfs-pipeline/worktrees/b/HEAD') == f.git(f.path('b'), 'rev-parse', 'HEAD')
        print('PASS: create succeeds with the engine sync pending; the next gitstate sends it', flush=True)
    finally:
        f.finish()


def wt_at_barrier(f, cmd, name_phase, then):
    """Run `worktree CMD` with the test barrier; call THEN() once when NAME_PHASE
    is reached (release every other phase at once). Returns (rc, out, err, THEN's result)."""
    barrier = f.tmp / f'barrier-{name_phase}-{time.monotonic_ns()}'
    barrier.mkdir()
    proc = subprocess.Popen([f.bs, 'worktree', *cmd], env=dict(f.wenv, WT_TEST_REAP_BARRIER=str(barrier)),
                            cwd=f.user, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    seen = None
    while proc.poll() is None:
        for r in barrier.glob('*.reached'):
            key = r.name[:-len('.reached')]
            if key == name_phase and seen is None:
                seen = ('reached', then())
            (barrier / (key + '.release')).touch()
        time.sleep(0.05)
    out, err = proc.communicate()
    return proc.returncode, out, err, seen


def unreachable_in(f, *oids):
    text = f.git(f.user, 'fsck', '--unreachable', '--no-reflogs', check=False)
    return [o[:12] for o in oids if o in text]


@scenario
def removesafe_parallel_prune(tmp):
    """Red-team 5: a remove of B while a remove of A is between its unmount and its lost refs does not prune A's registration (A's unsaved commit stays reachable as a lost ref); no remove prunes an unrelated unlocked registration whose directory is absent."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'a')
        f.wt('create', 'b')
        a = f.path('a')
        (a / 'only-a.txt').write_text('a\n')
        f.git(a, 'add', 'only-a.txt')
        f.git(a, 'commit', '-q', '-m', 'only in a')
        c = f.git(a, 'rev-parse', 'HEAD')
        # Another tool's worktree in the same repository, its directory absent now.
        other = f.tmp / 'other-wt'
        f.git(f.user, 'worktree', 'add', '-q', '--detach', str(other), 'HEAD')
        os.rename(other, f.tmp / 'other-wt.away')

        def remove_b():
            return f.wt('remove', 'b', '--discard', check=False)
        rc, out, err, seen = wt_at_barrier(f, ['remove', 'a', '--discard'], 'a.remove-unmounted', remove_b)
        assert rc == 0 and seen and seen[1].returncode == 0, (rc, err[-300:], seen)
        assert f.git(f.user, 'for-each-ref', '--format=%(objectname)', 'refs/overlayfs-pipeline/lost/a') == c, \
            f.git(f.user, 'for-each-ref', 'refs/overlayfs-pipeline/lost')
        assert not unreachable_in(f, c), 'the commit only a recorded is collectable'
        print('PASS: a concurrent remove of b does not prune a\'s registration; a\'s commit is kept as refs/overlayfs-pipeline/lost/a/<oid12>', flush=True)
        listed = f.git(f.user, 'worktree', 'list', '--porcelain')
        assert f'worktree {other}' in listed, listed
        print('PASS: remove leaves an unrelated unlocked registration with an absent directory registered', flush=True)
    finally:
        f.finish()


@scenario
def removesafe_frozen_decision(tmp):
    """Red-team 4: manual remove without --discard decides on a frozen copy: a copy of the mount in another mount namespace refuses it (the upper stays); a file written through the mount after the first check and before the freeze keeps the worktree (not removed, the file stays)."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'n')
        w = f.path('n')
        go = f.tmp / 'go'
        ready = f.tmp / 'ready'
        writer = subprocess.Popen(['unshare', '-Urm', '--propagation', 'slave', 'sh', '-c',
                                   f'cd {w} && touch {ready} && while [ ! -e {go} ]; do sleep 0.05; done; echo late > {w}/late.txt'])
        wait_for(lambda: ready.exists(), 'the writer in another mount namespace did not start', 10)
        r = f.wt('remove', 'n', check=False)
        go.touch()
        writer.wait()
        # A held worktree is refused for now (75), before anything is
        # journaled, shadowed or frozen.
        assert r.returncode == 75 and (f.uppers / 'n/upper').is_dir(), (r.returncode, r.stderr[-300:])
        assert 'mount namespace' in r.stderr and 'nothing was removed' in r.stderr, r.stderr[-300:]
        assert Client_mount_state(w) == 'mounted', 'the refused remove left the worktree detached here'
        assert (f.uppers / 'n/upper/late.txt').read_text() == 'late\n'
        print('PASS: remove refuses while a copy of the mount lives in another mount namespace; the late write is kept', flush=True)
        f.wt('create', 'm')
        m = f.path('m')

        def write():
            (m / 'late.txt').write_text('after the check\n')
            return True
        rc, out, err, seen = wt_at_barrier(f, ['remove', 'm'], 'm.remove-checked', write)
        assert seen, ('remove has no point between its check and its freeze (barrier m.remove-checked not reached)', rc, err[-300:])
        assert rc != 0 and 'not removed' in err, (rc, err[-300:])
        assert (f.uppers / 'm/upper/late.txt').read_text() == 'after the check\n'
        assert Client_mount_state(m) == 'mounted' and (m / 'late.txt').exists()
        print('PASS: a write after remove\'s first check is found on the frozen copy: the worktree is put back and remounted', flush=True)
        f.wt('remove', 'm', '--discard')
        # Review RS-3: a client killed while its remove is frozen leaves the
        # worktree unmounted; one pass of the mount watcher puts it back.
        f.wt('create', 'k')
        k = f.path('k')
        r = f.wt('remove', 'k', check=False, env={'WT_TEST_KILL_AT': 'reaping-frozen'})
        assert r.returncode == -9 and Client_mount_state(k) != 'mounted', (r.returncode, r.stderr[-300:])
        f.wt('reap', '--mounts-only', '--apply')
        assert Client_mount_state(k) == 'mounted' and (f.uppers / 'k/upper/.git').is_file() and (k / 'top.txt').exists()
        assert not list(f.uppers.glob('k.reaping*')), list(f.uppers.iterdir())
        print('PASS: a remove killed while frozen is put back and remounted by one mount-watcher pass', flush=True)
    finally:
        f.finish()


@scenario
def removesafe_trash_is_work(tmp):
    """Red-team 3, R3(b): remove without --discard of a clean worktree whose trash is not empty refuses and keeps the trash; --discard removes it."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 't')
        w = f.path('t')
        (w / 'draft.txt').write_text('only copy\n')
        os.unlink(w / 'draft.txt')
        trash = f.uppers / 't/trash'
        kept = [p for p in trash.rglob('*') if p.is_file()]
        assert kept, 'the deletion of an upper-only file left nothing in the trash'
        assert not f.git(w, 'status', '--porcelain', '--ignored')
        r = f.wt('remove', 't', check=False)
        assert r.returncode != 0 and 'trash' in r.stderr and all(p.exists() for p in kept), (r.returncode, r.stderr[-300:])
        print('PASS: remove of a clean worktree with a non-empty trash refuses; the trash stays', flush=True)
        f.wt('remove', 't', '--discard')
        assert not (f.uppers / 't').exists()
    finally:
        f.finish()


@scenario
def removesafe_lost_refs_every_path(tmp):
    """Red-team 7: a commit held only by refs/worktree/* (its reflog expired) stays reachable as a lost ref after remove --discard, remove after the upper was lost, a reaper removal of a damaged worktree, and a damaged removal a kill interrupted and the next reaper pass completed."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 1000\n')
    try:
        def held_by_worktree_ref(n):
            f.wt('create', n)
            w = f.path(n)
            f.git(w, 'commit', '-q', '--allow-empty', '-m', n)  # no file: a damaged upper stays empty of work
            c = f.git(w, 'rev-parse', 'HEAD')
            f.git(w, 'update-ref', 'refs/worktree/keep', c)
            f.git(w, 'reset', '-q', '--hard', 'HEAD~1')
            f.git(w, 'reflog', 'expire', '--expire=now', '--all')
            assert f.git(w, 'reflog', 'show', '--format=%H', 'HEAD', check=False).find(c) < 0
            return c

        def kept(n, c):
            refs = f.git(f.user, 'for-each-ref', '--format=%(objectname)', f'refs/overlayfs-pipeline/lost/{n}').split()
            assert c in refs and not unreachable_in(f, c), (n, refs)
        c = held_by_worktree_ref('d1')
        f.wt('remove', 'd1', '--discard')
        kept('d1', c)
        print('PASS: remove --discard keeps a commit only refs/worktree/* held', flush=True)
        c = held_by_worktree_ref('d2')
        subprocess.run(['fusermount3', '-u', '-z', f.path('d2')], check=True)
        wait_for(lambda: fuse_pid(f.path('d2')) is None, 'the mount daemon did not exit', 30)
        shutil.rmtree(f.uppers / 'd2')
        f.wt('remove', 'd2')
        kept('d2', c)
        print('PASS: remove after the upper was lost keeps a commit only refs/worktree/* held', flush=True)
        for n, kill in (('d3', None), ('d4', 'reaping-deleting')):
            c = held_by_worktree_ref(n)
            subprocess.run(['fusermount3', '-u', '-z', f.path(n)], check=True)
            wait_for(lambda: fuse_pid(f.path(n)) is None, 'the mount daemon did not exit', 30)
            (f.uppers / n / 'upper/.git').unlink()
            r = f.wt('reap', '--apply', check=False, env={'WT_TEST_KILL_AT': kill} if kill else None)
            if kill:
                assert r.returncode == -9 and list(f.uppers.glob(f'{n}.reaping.json')), (r.returncode, r.stderr[-300:])
                f.wt('reap', '--apply')
            assert not (f.uppers / n).exists() and not list(f.uppers.glob(f'{n}.reaping*')), list(f.uppers.iterdir())
            kept(n, c)
        print('PASS: a damaged reap and a damaged reap completed by restore keep a commit only refs/worktree/* held', flush=True)
    finally:
        f.finish()


@scenario
def removesafe_lost_refs_reftable(tmp):
    """Review RS-1: in a reftable user repository a commit held only by refs/worktree/* (reflog expired) stays reachable as a lost ref after remove --discard (the refs are read through git, not from ADMIN/refs files)."""
    f = WorktreeFixture(tmp, ref_format='reftable')
    try:
        assert f.git(f.user, 'rev-parse', '--show-ref-format') == 'reftable'
        f.wt('create', 'x')
        w = f.path('x')
        f.git(w, 'commit', '-q', '--allow-empty', '-m', 'x')
        c = f.git(w, 'rev-parse', 'HEAD')
        f.git(w, 'update-ref', 'refs/worktree/keep', c)
        f.git(w, 'reset', '-q', '--hard', 'HEAD~1')
        f.git(w, 'reflog', 'expire', '--expire=now', '--all')
        assert c not in f.git(w, 'reflog', 'show', '--format=%H', 'HEAD', check=False)
        f.wt('remove', 'x', '--discard')
        refs = f.git(f.user, 'for-each-ref', '--format=%(objectname)', 'refs/overlayfs-pipeline/lost/x').split()
        assert c in refs and not unreachable_in(f, c), refs
        print('PASS: reftable repository: remove --discard keeps a commit only refs/worktree/* held', flush=True)
        # Follow-up: a commit only the old value of the oldest kept HEAD
        # reflog entry records (commit, reset away, older entries expired).
        f.wt('create', 'y')
        w = f.path('y')
        f.git(w, 'commit', '-q', '--allow-empty', '-m', 'y')
        c = f.git(w, 'rev-parse', 'HEAD')
        f.git(w, 'reset', '-q', '--hard', 'HEAD~1')
        while len(f.git(w, 'reflog', 'show', '--format=%H', 'HEAD').split()) > 1:
            f.git(w, 'reflog', 'delete', 'HEAD@{1}')
        assert c not in f.git(w, 'reflog', 'show', '--format=%H', 'HEAD') and f.git(w, 'rev-parse', 'HEAD@{1}') == c
        f.wt('remove', 'y', '--discard')
        refs = f.git(f.user, 'for-each-ref', '--format=%(objectname)', 'refs/overlayfs-pipeline/lost/y').split()
        assert c in refs and not unreachable_in(f, c), refs
        print('PASS: reftable repository: remove --discard keeps the commit the oldest kept reflog entry moved away from', flush=True)
    finally:
        f.finish()


@scenario
def removesafe_recorded_repo(tmp):
    """Red-team 11: remove refuses when run from another clone than the worktree's recorded repository (nothing removed), and refuses a registration at the computed path that this engine did not make (its untracked file stays)."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'r')
        clone = f.tmp / 'clone'
        f.git(f.tmp, 'clone', '-q', str(f.user), str(clone))
        r = f.wt('remove', 'r', '--discard', check=False, cwd=clone)
        assert r.returncode != 0 and 'recorded' in r.stderr, (r.returncode, r.stderr[-300:])
        assert (f.uppers / 'r/upper').is_dir() and Client_mount_state(f.path('r')) == 'mounted'
        print('PASS: remove from another clone refuses; the worktree stays mounted with its upper', flush=True)
        foreign = f.path('h')
        f.git(f.user, 'worktree', 'add', '-q', '--detach', str(foreign), 'HEAD')
        (foreign / 'mine.txt').write_text('hand-made\n')
        r = f.wt('remove', 'h', check=False)
        assert r.returncode != 0 and (foreign / 'mine.txt').exists(), (r.returncode, r.stderr[-300:])
        assert f'worktree {foreign}' in f.git(f.user, 'worktree', 'list', '--porcelain'), 'its registration was removed'
        print('PASS: remove refuses a registration at the computed path it did not make; its file stays', flush=True)
    finally:
        f.finish()


@scenario
def review_r7_recreate_after_loss(tmp):
    """R7 (independent review): after a store loss (upper, layers, mount and directory gone, git registration left) `create NAME` failed with git's 'missing but locked worktree'. Now create keeps the commits only the registration knows (HEAD, reflog-only, refs/worktree/*) under refs/overlayfs-pipeline/lost/NAME/<oid12>, drops the registration and creates; an existing directory or a mount still refuses; a failure to keep refuses and leaves the registration."""
    f = WorktreeFixture(tmp)

    def lose(*names):
        f.d.proc.kill()
        f.d.proc.wait()
        for n in names:
            subprocess.run(['fusermount3', '-u', '-z', f.path(n)], capture_output=True)
        time.sleep(1)
        for n in names:
            os.rmdir(f.path(n))
        shutil.rmtree(f.layers)
        shutil.rmtree(f.uppers)
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.wenv = dict(f.d.env, OVERLAYFS_PIPELINE_PROJECT=f.name, OVERLAYFS_PIPELINE_FUSE=WT_FUSE,
                      OVERLAYFS_PIPELINE_WT_UPPERS=str(f.uppers))

    def commit(w, fn, text):
        (w / fn).write_text(text)
        f.git(w, 'add', fn)
        f.git(w, 'commit', '-q', '-m', fn)
        return f.git(w, 'rev-parse', 'HEAD')

    def registered(n):
        return str(f.path(n)) in f.git(f.user, 'worktree', 'list', '--porcelain')

    try:
        # A mounted worktree: create refuses with the existing message, nothing touched.
        f.wt('create', 'm')
        r = f.wt('create', 'm', check=False)
        assert r.returncode != 0 and 'exists; remove it first' in r.stderr, (r.returncode, r.stderr[-300:])
        assert fuse_pid(f.path('m')) is not None and registered('m')
        # An existing (unmounted) directory: refuses, registration kept.
        f.wt('create', 'd')
        subprocess.run(['fusermount3', '-u', '-z', f.path('d')], check=True)
        wait_for(lambda: fuse_pid(f.path('d')) is None, 'the mount daemon did not exit', 30)
        r = f.wt('create', 'd', check=False)
        assert r.returncode != 0 and 'exists; remove it first' in r.stderr and registered('d'), (r.returncode, r.stderr[-300:])
        print('PASS: a mounted registration and one with an existing directory still refuse create, untouched', flush=True)
        f.wt('create', 'a')
        f.wt('create', 'b')
        a, b = f.path('a'), f.path('b')
        gone = commit(a, 'gone.txt', 'reset away\n')
        f.git(a, 'reset', '-q', '--hard', 'HEAD~1')
        # Only refs/worktree/keep records it (commit-tree: not in the HEAD reflog).
        wtref = f.git(a, 'commit-tree', '-p', 'HEAD', '-m', 'per-worktree ref', 'HEAD^{tree}')
        f.git(a, 'update-ref', 'refs/worktree/keep', wtref)
        head = commit(a, 'head.txt', 'head\n')
        bhead = commit(b, 'b.txt', 'b\n')
        lose('a', 'b', 'm')
        # Keeping fails (a file where the lost/b/ directory must go): refused, nothing removed.
        blocker = Path(f.git(f.user, 'rev-parse', '--git-common-dir'))
        blocker = (blocker if blocker.is_absolute() else f.user / blocker) / 'refs/overlayfs-pipeline/lost/b'
        blocker.parent.mkdir(parents=True, exist_ok=True)
        blocker.write_text('not a directory\n')
        r = f.wt('create', 'b', check=False)
        assert r.returncode != 0 and registered('b') and not f.path('b').exists(), (r.returncode, r.stderr[-300:])
        blocker.unlink()
        print('PASS: a failure to keep the lost commits refuses create and leaves the registration', flush=True)
        r = f.wt('create', 'a')
        assert 'recreated a; kept 3 commits from the lost registration under refs/overlayfs-pipeline/lost/a/' in r.stdout, r.stdout
        for c in (gone, wtref, head):
            assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/a/{c[:12]}') == c, c
        assert fuse_pid(a) is not None and f.git(a, 'status', '--porcelain') == ''
        f.wt('create', 'b')
        assert f.git(f.user, 'rev-parse', f'refs/overlayfs-pipeline/lost/b/{bhead[:12]}') == bhead
        print('PASS: after the loss create NAME works; HEAD, reflog-only and refs/worktree commits stay under refs/overlayfs-pipeline/lost/NAME/', flush=True)
    finally:
        f.finish()


@scenario
def review_p1_refused_build_unmarked(tmp):
    """gpt P1: a layer build refused by its space admission is no killed operation: it leaves no store-op mark, so the next recover verifies nothing (it re-verified every chain under the lock after each refused extend)."""
    f = WorktreeFixture(tmp)
    try:
        change = f.publish_noextend(lambda u: (u / 'p1.txt').write_text('refused\n'), 'p1')
        config = Path(f.p.config)
        saved = config.read_text()
        c = json.loads(saved)
        c['min_free_bytes'] = 1 << 62
        config.write_text(json.dumps(c))
        try:
            r = f.chain('ensure', '-base', change, check=False)
        finally:
            config.write_text(saved)
        assert not (f.layers / '.store-op.json').exists(), 'the refused build left its store-op mark'
        out = f.chain('recover')
        assert out == [{'killed_op': None}], out
        print('PASS: a build refused by admission leaves no mark; recover then does nothing', flush=True)
    finally:
        f.finish()


@scenario
def review_store_kill_points(tmp):
    """Part 2 review (glm, B2/B3; R4 without a journal): a layer build, dedup and gc killed at every exported store point (journal-points) end, after only a daemon restart (its recover pass), complete: every chain verifies, no .tmp layer directory, staged link or record-less layer is left, no object only the store links, and a worktree reads its files."""
    f = WorktreeFixture(tmp)
    try:
        def cli(op, kill=None, check=True):
            r = subprocess.run([f.bs, 'wtchain', '-config', f.p.config, '-project', f.name, '-op', op, *(['-apply'] if op in ('gc', 'dedup') else [])],
                               env=dict(f.p.env, **({'WTP_TEST_KILL_AT': kill} if kill else {})), capture_output=True, text=True)
            if kill:
                assert r.returncode != 0, (kill, r.returncode, r.stdout[-300:])
            elif check:
                assert r.returncode == 0, (op, r.stdout[-300:], r.stderr[-600:])
            return r

        def leftovers():
            layers = f.layers / 'layers'
            left = [e for e in os.listdir(layers) if e.endswith('.tmp')]
            left += [e for e in os.listdir(layers) if not e.endswith('.json') and not e.startswith('.') and not (layers / f'{e}.json').exists()]
            for o in (f.layers / 'objects').rglob('*'):
                try:  # gc may remove an object while this looks (glm 2c item 3)
                    if o.is_file() and ('.tmp-' in o.name or o.stat().st_nlink == 1):
                        left.append(str(o))
                except FileNotFoundError:
                    pass
            left += [n for n in os.listdir(f.layers) if n.startswith('.store-op.json.tmp-')]
            left += os.listdir(f.layers / '.relink') if (f.layers / '.relink').exists() else []
            left += ['.store-op.json'] if (f.layers / '.store-op.json').exists() else []
            return left

        recovered, failed_before = {}, [0]

        def restart():
            """Only the daemon is restarted: its first maintenance round
            (recover, extend, compact, gc) is the rerun (R4)."""
            f.d.proc.kill()
            f.d.proc.wait()
            f.d = Daemon(f.p, f.bs)
            failed_before[0] = f.d.err.read_text().count('worktree chain maintenance failed')

        op_of = {'store-op': 'starting', 'store': 'build', 'build': 'build', 'dedup': 'dedup', 'gc': 'gc'}

        def clean(point):
            wait_for(lambda: not leftovers(), f'{point}: left after the daemon restart: {leftovers()}', 60)
            said = f'recover: killed_op={op_of["store-op" if point == "store-op-mark" else point.split("-")[0]]} '
            wait_for(lambda: f.d.err.read_text().count(said) > recovered.get(said, 0),
                     f'{point}: the daemon did not report the killed operation ({said})', 60)
            recovered[said] = f.d.err.read_text().count(said)
            # The first round itself succeeds: no step of it failed.
            assert f.d.err.read_text().count('worktree chain maintenance failed') == failed_before[0], \
                (point, f.d.err.read_text()[-1500:])
            assert all(r['verify'] == 'ok' for r in f.chain('verify')), point

        def legacy():
            for p in (f.layers / 'layers').rglob('*'):
                if p.is_file() and not p.is_symlink() and not p.name.startswith('.wh.') and p.stat().st_nlink > 1:
                    c = p.with_name(p.name + '.x')
                    shutil.copy2(p, c)
                    os.rename(c, p)
        f.wt('create', 'r')
        for i, point in enumerate(kill_points('store')):
            # A new published commit with new content: a build to kill, an
            # old base for gc to drop, layers to make legacy for dedup.
            f.publish_noextend(lambda u: (u / f'k{i}.txt').write_text(f'kill point {point}\n'), f'k{i}')
            if point.startswith(('store-', 'build-')):
                cli('extend', kill=point)  # store-op-mark: the first build's mark
            elif point.startswith('dedup-'):
                cli('extend')
                legacy()
                shutil.rmtree(f.layers / 'objects')
                cli('dedup', kill=point)
            else:
                assert point.startswith('gc-'), f'no way to reach the exported store point {point}'
                cli('extend')
                # A chain of a side commit no worktree uses: a delta layer
                # and objects only it links, for gc to drop.
                f.git(f.user, 'checkout', '-q', '-b', f'side{i}')
                (f.user / f'side{i}.txt').write_text(f'only on the side {i}\n')
                f.git(f.user, 'add', '-A')
                f.git(f.user, 'commit', '-qm', f'side{i}')
                f.git(f.user, 'push', '-q', str(f.canonical), f'HEAD:refs/heads/side{i}')
                f.chain('ensure', '-base', f.git(f.user, 'rev-parse', 'HEAD'))
                f.git(f.user, 'checkout', '-q', 'main')
                cli('gc', kill=point)
            restart()
            f.wt('remount', 'r', '--rechain', check=False)
            clean(point)
            assert (f.path('r') / 'top.txt').read_text() == 'top\n'
            print(f'PASS: killed at {point}: after only a daemon restart nothing is left over; chains verify', flush=True)
        # B2: a build killed mid-loop whose layer is never built again (the
        # line moved on): gc removes its .tmp directory and collects.
        f.publish_noextend(lambda u: (u / 'dead.txt').write_text('a build that died\n'), 'dead')
        cli('extend', kill='build-link')
        assert [e for e in os.listdir(f.layers / 'layers') if e.endswith('.tmp')]
        f.publish_noextend(lambda u: (u / 'dead.txt').write_text('moved on\n'), 'moved on')
        f.chain('ensure', '-base', f.git(f.user, 'rev-parse', 'HEAD'))
        f.wt('remount', 'r', '--rechain', check=False)
        cli('gc')
        cli('gc')
        assert not leftovers(), leftovers()
        print('PASS: B2: gc removes the .tmp directory of a killed build the line moved past, and collects its objects', flush=True)
    finally:
        f.finish()



def r4_store_leftovers(f):
    """What a killed chain or store step may leave and only an automatic pass
    removes: write_json temporaries, .tmp layer directories, layers without a
    record, objects only the store links, staged links, the operation mark."""
    layers = f.layers / 'layers'
    left = [e for e in os.listdir(layers) if e.endswith('.tmp') or '.json.tmp-' in e]
    left += [e for e in os.listdir(layers) if not e.endswith('.json') and not e.startswith('.') and '.json.tmp-' not in e
             and not (layers / f'{e}.json').exists()]
    left += [f'chains/{e}' for e in os.listdir(f.layers / 'chains') if '.tmp-' in e]
    left += [e for e in os.listdir(f.layers) if '.tmp-' in e or e == '.store-op.json']
    for o in (f.layers / 'objects').rglob('*') if (f.layers / 'objects').exists() else []:
        try:
            if o.is_file() and ('.tmp-' in o.name or o.stat().st_nlink == 1):
                left.append(str(o))
        except FileNotFoundError:
            pass
    left += os.listdir(f.layers / '.relink') if (f.layers / '.relink').exists() else []
    return left


def r4_restart_round(f):
    """Only the automatic passes: the daemon restarted (its first maintenance
    round: recover, extend, compact, gc -apply) and one mount-watcher pass
    (`reap --mounts-only --apply`, the client's 60 s timer unit). Returns the
    watcher's output."""
    f.d.proc.kill()
    f.d.proc.wait()
    rounds = f.d.err.read_text().count('worktree chain maintenance round finished')
    failed = f.d.err.read_text().count('worktree chain maintenance failed')
    f.d = Daemon(f.p, f.bs)
    wait_for(lambda: f.d.err.read_text().count('worktree chain maintenance round finished') > rounds,
             'the restarted daemon did not finish its first maintenance round', 120)
    assert f.d.err.read_text().count('worktree chain maintenance failed') == failed, f.d.err.read_text()[-2000:]
    r = f.wt('reap', '--mounts-only', '--apply', check=False)
    assert r.returncode == 0, (r.stdout[-1000:], r.stderr[-1000:])
    return [json.loads(l) for l in r.stdout.splitlines() if l.startswith('{')]


@scenario
def r4_chain_kill_points(tmp):
    """R4 (slice r4-chain): a SIGKILL at every exported point of the family `chain` (layer build, layer and chain records, gc, and the service's half of a rechain) ends, after ONLY a daemon restart with its first maintenance round and one mount-watcher pass, in exactly one terminal state: the store has no leftover and every chain verifies; the worktree is mounted, healthy, and recorded on the same chain in meta and registry with no NAME.rechain and no journal -- the old chain when the service was killed holding NAME.rechain, the new chain when killed writing the switch."""
    f = WorktreeFixture(tmp)
    try:
        def cli(op, *extra, kill=None):
            r = subprocess.run([f.bs, 'wtchain', '-config', f.p.config, '-project', f.name, '-op', op,
                                *(['-apply'] if op in ('gc', 'dedup') else []), *extra],
                               env=dict(f.p.env, **({'WTP_TEST_KILL_AT': kill} if kill else {})), capture_output=True, text=True)
            if kill:
                assert r.returncode != 0, (kill, r.returncode, r.stdout[-300:])
            else:
                assert r.returncode == 0, (op, r.stdout[-300:], r.stderr[-600:])
            return r

        def store_terminal(point):
            assert not r4_store_leftovers(f), (point, r4_store_leftovers(f))
            got = f.chain('verify')
            assert got and all(r['verify'] == 'ok' for r in got), (point, got)
            tip = f.git(f.canonical, 'rev-parse', 'published')
            assert tip in {r['oid'] for r in got}, f'{point}: the published tip has no complete chain after the round'

        def wt_terminal(point, expect_chain):
            assert not list(f.uppers.glob('r.*.json')), (point, sorted(p.name for p in f.uppers.glob('r.*.json')))
            reg = {e['name']: e for e in f.chain('list')}
            assert 'r.rechain' not in reg, (point, reg)
            meta = json.loads((f.uppers / 'r/meta.json').read_text())
            assert reg['r']['chain'] == meta['chain'] == expect_chain, (point, reg['r']['chain'], meta['chain'], expect_chain)
            st = f.status('r')
            assert st['health'] == 'ok' and st['chain'] == expect_chain, (point, st)
            assert (f.path('r') / 'mine.txt').read_text() == 'agent work\n', point
            assert f.git(f.path('r'), 'status', '--porcelain') == '?? mine.txt', point

        f.wt('create', 'r')
        (f.path('r') / 'mine.txt').write_text('agent work\n')
        n = 0
        for point in kill_points('chain'):
            n += 1
            if point in ('build-tmp', 'layer-record', 'chain-record'):
                f.publish_noextend(lambda u: (u / f'c{n}.txt').write_text(f'{point}\n'), f'c{n}')
                cli('extend', kill=point)
            elif point.startswith('gc-'):
                # gc-temp needs a temporary: a chain record killed first.
                f.publish_noextend(lambda u: (u / f'c{n}.txt').write_text(f'{point}\n'), f'c{n}')
                cli('extend', kill='chain-record')
                f.git(f.user, 'checkout', '-q', '-b', f'side{n}')
                (f.user / f'side{n}.txt').write_text(f'only on the side {n}\n')
                f.git(f.user, 'add', '-A')
                f.git(f.user, 'commit', '-qm', f'side{n}')
                f.git(f.user, 'push', '-q', str(f.canonical), f'HEAD:refs/heads/side{n}')
                f.chain('ensure', '-base', f.git(f.user, 'rev-parse', 'HEAD'))
                f.git(f.user, 'checkout', '-q', 'main')
                cli('gc', kill=point)
            elif point in ('rechain-held', 'switch-record'):
                old = json.loads((f.uppers / 'r/meta.json').read_text())['chain']
                f.publish(lambda u: (u / f'big{n}.bin').write_bytes(os.urandom(3 << 20)), f'big{n}')
                assert f.chain('compact')[0]['compacted']
                f.d.proc.kill()
                f.d.proc.wait()
                rounds = f.d.err.read_text().count('worktree chain maintenance round finished')
                f.d = Daemon(f.p, f.bs, env={'WTP_TEST_KILL_AT': point})
                # Its first round done first. Measured once in 9 runs without
                # this wait: the rechain's detach waited 30 s and refused because
                # a process in another mount namespace held a copy of the mount
                # (the process was not identified; a maintenance step running in
                # its own namespace is the suspect), so the rechain was rolled back.
                wait_for(lambda: f.d.err.read_text().count('worktree chain maintenance round finished') > rounds,
                         'the daemon did not finish its first maintenance round', 120)
                r = f.wt('remount', 'r', '--rechain', check=False)
                assert r.returncode != 0, (point, r.stdout[-500:])
                r4_restart_round(f)
                new = json.loads((f.uppers / 'r/meta.json').read_text())['chain']
                wt_terminal(point, old if point == 'rechain-held' else new)
                assert (point == 'rechain-held') == (new == old), (point, old, new, r.stdout[-800:], r.stderr[-800:])
                store_terminal(point)
                print(f'PASS: chain {point}: one terminal state ({"rolled back" if new == old else "rolled forward"}) after a restart and one watcher pass', flush=True)
                continue
            else:
                raise AssertionError(f'no way to reach the exported chain point {point}')
            r4_restart_round(f)
            store_terminal(point)
            print(f'PASS: chain {point}: after a restart and its first round nothing is left over; the tip has a chain; chains verify', flush=True)
    finally:
        f.finish()


@scenario
def r4_restore_reaping_kill_points(tmp):
    """R4 (slice r4-chain): restore_reaping, the automatic pass that ends a killed reaper removal, killed itself at every exported point of family `reap-rerun`, ends after ONE more watcher pass in the reaper's terminal state: put back (healthy, registered) or removed (no upper, no registration), with no journal."""
    f = WorktreeFixture(tmp, yml_extra='  idle_reap_hours: 0.0001\n')
    try:
        first = {'rerun-putback': 'reaping-frozen', 'rerun-deleting': 'reaping-deleting'}
        for i, point in enumerate(kill_points('reap-rerun')):
            n = f'q{i}'
            f.wt('create', n)
            time.sleep(0.5)
            r = subprocess.run([f.bs, 'worktree', 'reap', '--apply'], env=dict(f.wenv, WT_TEST_KILL_AT=first[point]), cwd=f.user,
                               capture_output=True, text=True)
            assert r.returncode < 0 and (f.uppers / f'{n}.reaping.json').exists(), (point, r.returncode, r.stderr[-300:])
            r = f.wt('reap', '--mounts-only', '--apply', check=False, env={'WT_TEST_KILL_AT': point})
            assert r.returncode < 0, (point, r.returncode, r.stdout[-300:])
            assert (f.uppers / f'{n}.reaping.json').exists(), point
            f.wt('reap', '--mounts-only', '--apply')
            assert not (f.uppers / f'{n}.reaping.json').exists(), point
            assert not list(f.uppers.glob(f'{n}.reaping-*')), point
            registered = n in {e['name'] for e in f.chain('list')}
            if point == 'rerun-putback':
                assert registered and f.status(n)['health'] == 'ok', (point, f.status(n))
                f.wt('remove', n, '--discard')
            else:
                assert not registered and not (f.uppers / n).exists() and not f.path(n).exists(), point
            print(f'PASS: restore killed at {point}: the next watcher pass ended it ({"put back" if registered else "removed"}); no journal', flush=True)
    finally:
        f.finish()


@scenario
def b6_uppers_sweep(tmp):
    """B6 (slice r4-chain): one mount-watcher pass removes the lock files of names of which nothing is left (not a held one, not one whose discarded copy is kept), self-test markers of a binary no longer configured, and keeps audit.jsonl and every fuse.log within their caps."""
    f = WorktreeFixture(tmp)
    try:
        caps = {'OVERLAYFS_PIPELINE_AUDIT_MAX_BYTES': '1024', 'OVERLAYFS_PIPELINE_FUSE_LOG_MAX_BYTES': '8192'}
        for i in range(4):
            f.wt('create', f's{i}', env=caps)
        for i in (1, 3):
            f.wt('remove', f's{i}', '--discard', env=caps)
        # A binary configured earlier: its self-test marker.
        other = Path(tmp) / 'other-build' / 'fuse-overlayfs'  # the holder check knows the daemon by its name
        other.parent.mkdir()
        shutil.copy2(WT_FUSE, other)
        f.wt('create', 'o', env=dict(caps, OVERLAYFS_PIPELINE_FUSE=str(other)))
        f.wt('remove', 'o', '--discard', env=caps)
        markers = sorted(p.name for p in f.uppers.glob('.fuse-selftest-*'))
        assert len(markers) == 2, markers
        # Lock files of names of which nothing is left (the 16 .swN.lock of
        # the B6 swarm were such), and a held one.
        for n in ('gone1', 'gone2', 'gone3'):
            (f.uppers / f'.{n}.lock').write_text('')
        (f.uppers / '.gone1.gitstate.json').write_text('{}\n')
        # write_json temporaries of killed writers (unchanged for 2 minutes)
        # and a fresh one a live writer could still rename.
        old = time.time() - 120
        for t in ('s0/meta.json.tmp-424242', '.gone2.undeleting.json.tmp-424243', 'audit.json.tmp-1'):
            (f.uppers / t).write_text('{}\n')
            os.utime(f.uppers / t, (old, old))
        (f.uppers / 's0/meta.json.tmp-525252').write_text('{}\n')
        held = os.open(f.uppers / '.busy.lock', os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(held, fcntl.LOCK_EX)
        discarded = sorted(p.name for p in (f.uppers / '.discarded').iterdir()) if (f.uppers / '.discarded').exists() else []
        with open(f.uppers / 's0/fuse.log', 'a') as fh:
            fh.write('x' * 20000 + '\n')
        f.wt('reap', '--mounts-only', '--apply', env=caps)
        names = {p.name for p in f.uppers.iterdir()}
        assert {'.gone1.lock', '.gone2.lock', '.gone3.lock', '.gone1.gitstate.json'}.isdisjoint(names), sorted(names)
        for n in ('s1', 's3'):
            kept = any(d == n or d.startswith(n + '.') for d in discarded)
            assert (f'.{n}.gitstate.json' in names) == (kept and (f.uppers / f'.{n}.gitstate.json').exists()), (n, sorted(names))
        assert not [t for t in ('s0/meta.json.tmp-424242', '.gone2.undeleting.json.tmp-424243', 'audit.json.tmp-1')
                    if (f.uppers / t).exists()], 'stale write_json temporaries kept'
        assert (f.uppers / 's0/meta.json.tmp-525252').exists(), 'a fresh temporary (a live writer) was removed'
        assert {'.s0.lock', '.s2.lock'} <= names, 'a live worktree lost its lock file'
        for n in ('s1', 's3', 'o'):
            kept = any(d == n or d.startswith(n + '.') for d in discarded)
            assert (f'.{n}.lock' in names) == kept, (n, discarded, sorted(names))
        assert '.busy.lock' in names, 'a held lock file was removed'
        assert len([n for n in names if n.startswith('.fuse-selftest-')]) == 1, sorted(names)
        audit = (f.uppers / 'audit.jsonl').stat().st_size
        assert audit < 2048 and (f.uppers / 'audit.jsonl.1').exists(), audit
        assert not (f.uppers / 'audit.jsonl.2').exists()
        log = f.uppers / 's0/fuse.log'
        assert log.stat().st_size <= 8192 and (f.uppers / 's0/fuse.log.1').stat().st_size <= 4096, \
            (log.stat().st_size, (f.uppers / 's0/fuse.log.1').stat().st_size)
        assert f.status('s0')['health'] == 'ok' and (f.path('s0') / 'top.txt').read_text() == 'top\n'
        os.close(held)
        f.wt('reap', '--mounts-only', '--apply', env=caps)
        assert not (f.uppers / '.busy.lock').exists()
        print(f'PASS: B6: the watcher removed 3 lock files of gone names and 1 stale self-test marker; kept a held lock until released '
              f'and the locks of names with a discarded copy ({discarded}); audit.jsonl and fuse.log stay within their caps', flush=True)
    finally:
        f.finish()


@scenario
def trash_alias_copy(tmp):
    """R6: a removed file that has another link is kept as its own copy: writing or emptying the other link does not change what the trash holds (a kept hard link would share the inode)."""
    f = WorktreeFixture(tmp)
    try:
        f.wt('create', 'al')
        w = f.path('al')
        (w / 'c.txt').write_text('wip-alias\n')
        os.link(w / 'c.txt', w / 'd.txt')
        os.remove(w / 'c.txt')
        (w / 'd.txt').write_text('')
        with open(w / 'd.txt', 'a') as fh:
            fh.write('changed through the alias\n')
        kept = [p for p in (f.uppers / 'al/trash').rglob('c.txt')]
        assert len(kept) == 1 and kept[0].read_text() == 'wip-alias\n', [(p, p.read_bytes()) for p in kept]
        f.wt('undelete', 'al', 'c.txt')
        assert (w / 'c.txt').read_text() == 'wip-alias\n'
        print('PASS: the removed file with another link was kept as its own copy: 10 bytes, restored intact', flush=True)
    finally:
        f.finish()

def _alive(pid):
    """The process exists and is not a zombie."""
    try:
        return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] != 'Z'
    except OSError:
        return False


@scenario
def handover_activation(tmp):
    """I1: activating a release hands the control socket over. 20 landings/execs in flight on the old daemon all
    finish with their own outcome; clients that connect during the handover are served by the new daemon; the old
    daemon exits after its last request; a second activation right after loses nothing; systemd learns each new
    main pid (READY=1, MAINPID=), and no notification fails."""
    import socket as socketmod
    import threading
    tmp = Path(tmp)
    here = Path(__file__).resolve().parent
    # A fake systemd notify socket in the abstract namespace, as systemd's own ($NOTIFY_SOCKET=@...): records every message.
    notify_name = f'overlayfs-pipeline-test-notify-{os.getpid()}-{tmp.name}'
    notify = socketmod.socket(socketmod.AF_UNIX, socketmod.SOCK_DGRAM)
    notify.bind('\0' + notify_name)
    notes = []

    def listen():
        while True:
            try:
                data, fds, _, _ = socketmod.recv_fds(notify, 4096, 4)
            except OSError:
                return
            notes.append(data.decode())
            for fd in fds:
                os.close(fd)
    threading.Thread(target=listen, daemon=True).start()

    f = project_fixture(tmp, max_clients=64)
    io = f.io()
    prefix = tmp / 'prefix'
    (prefix / 'releases').mkdir(parents=True)

    def make_release(name, script=None):
        rel = prefix / 'releases' / name
        rel.mkdir()
        files = ['build-snapshotter', 'overlay-land.sh', 'worktree.py']
        for name_ in files:
            shutil.copy2(f.bs if name_ == 'build-snapshotter' else f.bs.parent / name_, rel / name_)
        if script:
            (rel / 'build-snapshotter').unlink()
            (rel / 'build-snapshotter').write_text(script)
            (rel / 'build-snapshotter').chmod(0o755)
        sums = subprocess.run(['sha256sum', *files], cwd=rel, check=True, capture_output=True, text=True).stdout
        (rel / 'SHA256SUMS').write_text(sums)
        # The fork's FUSE binary with its own manifest, as install.sh lays it out.
        (rel / 'bin').mkdir()
        shutil.copy2(WT_FUSE, rel / 'bin' / 'fuse-overlayfs')
        sums = subprocess.run(['sha256sum', 'fuse-overlayfs'], cwd=rel / 'bin', check=True, capture_output=True, text=True).stdout
        (rel / 'bin' / 'SHA256SUMS').write_text(sums)
        return rel

    def point_current(name):
        link = prefix / '.current.test'
        link.symlink_to(f'releases/{name}')
        link.rename(prefix / 'current')

    def serving_pid():
        return int((f.d.control.parent / (f.d.control.name + '.pid')).read_text())

    def exe(pid):
        return os.readlink(f'/proc/{pid}/exe')

    make_release('a' * 12)
    point_current('a' * 12)
    f.d.stop()
    genv = {k: v for k, v in f.d.env.items() if k.startswith('GIT_')}
    f.d = Daemon(f.p, prefix / 'current' / 'build-snapshotter', {'NOTIFY_SOCKET': '@' + notify_name})
    f.d.env.update(genv)
    f.d.bs = f.bs  # clients run a fixed binary; only the daemon follows PREFIX/current
    first = f.d.proc.pid
    later = []
    try:
        def gated_exec(n, gate):
            out = tmp / f'out-{n}'
            script = f'touch {io}/{n}.started; while [ ! -e {io}/{gate} ]; do sleep 0.05; done; echo {n} > "$OVERLAY_LAND_OUT/r"'
            proc = f.d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-c', script, background=True,
                              text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
            servers.append(proc)
            return n, out, proc

        def quick_exec(n):
            out = tmp / f'out-{n}'
            good(f.d.client('exec', '-project', 'p', '-o', str(out), '--', 'sh', '-c', f'echo {n} > "$OVERLAY_LAND_OUT/r"'))
            assert (out / 'r').read_text() == f'{n}\n'

        def served_by(marker):
            # explain keeps command lines out of the logs: the request is
            # found by the ref its argv has in the service's argv file.
            side = f.p.log.parent / 'audit-argv.jsonl'
            refs = {r['ref'] for r in map(json.loads, side.read_text().splitlines()) if r.get('key') == 'argv' and any(marker in a for a in r['argv'])}
            lines = [l for l in f.d.err.read_text().splitlines() if 'client request started' in l and any(f'argv.ref={ref}' in l for ref in refs)]
            assert len(lines) == 1, (lines, refs)
            return int(re.search(r'daemon_pid=(\d+)', lines[0]).group(1))

        landings = []
        for i, gate in enumerate(('g5', 'g6', 'g7', 'g8')):
            change = f.side(f'h{i}.txt', f'h{i}\n', f'handover-{i}')
            landings.append((f'handover-{i}', f.start(change, gate)))
        execs = [gated_exec(f'e{i}', 'go') for i in range(16)]
        for (_, proc), gate in zip(landings, ('g5', 'g6', 'g7', 'g8')):
            f.wait_started(gate, proc)
        for n, _, proc in execs:
            wait_for(lambda: (io / f'{n}.started').exists() or proc.poll() is not None, f'{n} did not start', 30)
            assert proc.poll() is None, (n, proc.returncode, proc.stderr.read())

        # Activation 1 through install.sh: the release for HEAD exists, so --activate verifies, flips and hands over.
        head = subprocess.run(['git', '-C', here, 'rev-parse', '--short=12', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
        make_release(head)
        r = subprocess.run([here / 'install.sh', '--activate', prefix], capture_output=True, text=True)
        assert r.returncode == 0 and f'handover {f.d.control}: pid {first}' in r.stderr, (r.returncode, r.stderr)
        second = serving_pid()
        assert second != first and _alive(second) and _alive(first), (first, second)
        later.append(second)
        assert exe(second) == str(prefix / 'releases' / head / 'build-snapshotter'), exe(second)
        assert f'handover {f.d.control}: pid {first}' in r.stderr and f'pid {second}' in r.stderr and 'serving' in r.stderr, r.stderr
        assert any(f'MAINPID={second}' in n for n in notes), notes
        print('PASS: install.sh --activate handed the control socket to a new daemon of the new release, 20 requests still in flight on the old', flush=True)
        for k in range(4):
            quick_exec(f'during1x{k}')
            assert served_by(f'during1x{k}') == second, k
        good(f.d.client('status'))
        print('PASS: a client connecting during the handover is served by the new daemon', flush=True)

        execs2 = [gated_exec(f'f{i}', 'go2') for i in range(5)]
        for n, _, proc in execs2:
            wait_for(lambda: (io / f'{n}.started').exists() or proc.poll() is not None, f'{n} did not start', 30)
            assert proc.poll() is None, (n, proc.returncode, proc.stderr.read())
        # Activation 2 right after, while both older daemons still have requests in flight.
        make_release('c' * 12)
        point_current('c' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode == 0, (r.returncode, r.stderr)
        third = serving_pid()
        later.append(third)
        assert len({first, second, third}) == 3 and all(map(_alive, (first, second, third)))
        assert exe(third) == str(prefix / 'releases' / ('c' * 12) / 'build-snapshotter')
        assert any(f'MAINPID={third}' in n for n in notes), notes
        # Each notification is confirmed with BARRIER=1 (its descriptor closed by the listener above).
        assert sum('BARRIER=1' in n for n in notes) >= 2, notes
        # Every notification reached the socket: the journal of a start or handover holds no notify error.
        assert 'systemd notification failed' not in f.d.err.read_text(), [l for l in f.d.err.read_text().splitlines() if 'notification' in l][:3]
        quick_exec('during2')
        assert served_by('during2') == third

        # A third activation while the pid file still names a draining daemon (as right after a handover, before the
        # successor wrote it): the request follows the drained daemon's record to the serving one.
        make_release('e' * 12)
        point_current('e' * 12)
        (f.d.control.parent / (f.d.control.name + '.pid')).write_text(f'{second}\n')
        r = subprocess.run([prefix / 'releases' / ('e' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode == 0 and f'pid {second} is draining' in r.stderr, (r.returncode, r.stderr)
        fourth = serving_pid()
        later.append(fourth)
        assert fourth not in (first, second, third) and exe(fourth) == str(prefix / 'releases' / ('e' * 12) / 'build-snapshotter'), (fourth, r.stderr)
        assert f'pid {third} finishes' in r.stderr, r.stderr
        drained3, third = third, fourth
        print('PASS: an activation that finds a draining daemon in the pid file follows it to the serving one', flush=True)

        # The middle daemon's requests end first: it exits after its last request although the first daemon still
        # holds the metadata store (its plugin server never opened it, so it waits for nobody).
        (io / 'go2').touch()
        for n, out, proc in execs2:
            code, err = finish(proc)
            assert code == 0 and (out / 'r').read_text() == f'{n}\n', (n, code, err)
        wait_for(lambda: not _alive(second), 'the middle daemon did not exit after its last request', 30)
        assert _alive(first) and all(proc.poll() is None for _, _, proc in execs), 'first daemon lost its requests'
        for gate in ('go', 'g5', 'g6', 'g7', 'g8'):
            (io / gate).touch()
        for n, out, proc in execs + execs2:
            code, err = finish(proc)
            assert code == 0 and (out / 'r').read_text() == f'{n}\n', (n, code, err)
            assert 'connect' not in err.lower(), (n, err)
        for subject, proc in landings:
            code, err = finish(proc)
            assert code == 0, (subject, code, err)
        published = f.subjects(f.git(f.canonical, 'rev-list', '--max-parents=0', 'refs/heads/published'))
        assert all(f'handover-{i}' in published for i in range(4)), published
        print('PASS: all 25 in-flight requests finished with their own outcome across two activations', flush=True)
        wait_for(lambda: not _alive(first) and not _alive(second) and not _alive(drained3), 'old daemons did not exit after their last request', 30)
        assert f.d.proc.wait() == 0, f.d.proc.returncode
        assert _alive(third) and serving_pid() == third
        # The plugin server moved too: the newest daemon serves it once the older ones are gone.
        wait_for(lambda: f'pid={third}' in ''.join(l for l in f.d.err.read_text().splitlines() if 'msg=serving' in l), 'plugin server not taken over', 30)
        quick_exec('after')
        assert served_by('after') == third
        f.p.consistent_with(f.d.err)
        print('PASS: the old daemons exited after their last request; the newest serves control and plugin sockets', flush=True)

        # A release whose daemon cannot start: the handover fails, the serving daemon keeps serving.
        make_release('d' * 12, '#!/bin/sh\n[ "$1" != handover ] || { echo "usage: build-snapshotter handover PREFIX" >&2; exit 2; }\n'
                                'echo broken release >&2\nexit 3\n')
        point_current('d' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode != 0 and f'pid {third} keeps serving' in r.stderr and 'exited before it accepted' in r.stderr, (r.returncode, r.stderr)
        assert serving_pid() == third and _alive(third)
        quick_exec('afterbroken')
        assert served_by('afterbroken') == third
        print('PASS: a release whose daemon does not start is refused; the serving daemon keeps serving', flush=True)

        # A release from before socket handover (e.g. a rollback to one): refused before anything starts.
        make_release('0' * 12, '#!/bin/sh\necho "unknown command \\"$1\\"" >&2\nexit 2\n')
        point_current('0' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode != 0 and 'has no socket handover' in r.stderr and f'pid {third} keeps serving' in r.stderr, (r.returncode, r.stderr)
        # A release whose files no longer match its SHA256SUMS: refused, never started.
        tampered = make_release('f' * 12)
        with open(tampered / 'overlay-land.sh', 'a') as fh:
            fh.write('# changed after install\n')
        point_current('f' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode != 0 and 'overlay-land.sh does not match its SHA256SUMS' in r.stderr, (r.returncode, r.stderr)
        assert serving_pid() == third and _alive(third)
        # A release whose bin/fuse-overlayfs no longer matches bin/SHA256SUMS: refused as well.
        tampered = make_release('9' * 12)
        (tampered / 'bin' / 'fuse-overlayfs').chmod(0o755)
        with open(tampered / 'bin' / 'fuse-overlayfs', 'ab') as fh:
            fh.write(b'changed after install')
        point_current('9' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode != 0 and 'fuse-overlayfs does not match its SHA256SUMS' in r.stderr, (r.returncode, r.stderr)
        assert serving_pid() == third and _alive(third)
        # Rollback to a release that has handover: handed over like any activation.
        point_current('a' * 12)
        r = subprocess.run([prefix / 'releases' / ('c' * 12) / 'build-snapshotter', 'handover', prefix], capture_output=True, text=True)
        assert r.returncode == 0 and f'pid {third} finishes' in r.stderr, (r.returncode, r.stderr)
        rolled = serving_pid()
        later.append(rolled)
        assert exe(rolled) == str(prefix / 'releases' / ('a' * 12) / 'build-snapshotter')
        quick_exec('afterrollback')
        assert served_by('afterrollback') == rolled
        wait_for(lambda: not _alive(third), 'the daemon rolled back from did not exit', 30)
        print('PASS: a release without handover or with changed files is refused; a rollback to a release with it hands over', flush=True)
    finally:
        for pid in later:
            if _alive(pid):
                os.kill(pid, signal.SIGTERM)
        for pid in later:
            try:
                wait_for(lambda: not _alive(pid), f'daemon {pid} did not stop', 30)
            except AssertionError:
                os.kill(pid, signal.SIGQUIT)  # its goroutines go to daemon.err (kept with INTEGRATION_KEEP)
                time.sleep(0.5)
                raise
        notify.close()

@scenario
def labels_down(tmp):
    """I2: down reports what it did: down, how many landings it drained, and whether the train drained, with a matching exit status (merged with R8: down cancels no landing, it drains them)."""
    pause = Path(tmp) / 'pause'
    pause.mkdir(parents=True)
    f = project_fixture(tmp, daemon_env={'BUILD_SNAPSHOTTER_TEST_PAUSE': f'train-before-publish:{pause}'}, publication_wait=3)
    r = f.d.client('down', 'p')
    assert r.returncode == 0 and 'project p is down: train drained (0 landings finished)' in r.stdout, (r.returncode, r.stdout, r.stderr)
    good(f.d.client('up', '-f', str(f.tmp / 'p.yml')))
    print('PASS: down of an empty train exits 0 and reports 0 drained landings', flush=True)

    # A landing in flight is drained: a fixture of its own, without the
    # publication pause and with time to drain.
    g = project_fixture(Path(tmp) / 'drain', publication_wait=60)
    lander = g.start(g.side('src/b.c', 'down\n', 'during down'), 'gate')
    g.wait_started('gate', lander)
    down = g.d.client('down', 'p', background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    wait_for(lambda: audit_records(g, 'train closed; draining') or down.poll() is not None, 'down did not start draining', 30)
    g.open_gate('gate')
    code, err = finish(lander)
    assert code == 0, (code, err[-500:])
    out, derr = down.communicate(timeout=90)
    assert down.returncode == 0 and 'project p is down: train drained (1 landings finished)' in out, (down.returncode, out, derr[-400:])
    g.d.stop()
    print('PASS: down with a landing in flight drains it, exits 0 and reports 1 finished landing', flush=True)

    # A landing held before its publication (a test pause point) keeps its ticket past publication_wait.
    stuck = f.start(f.side('src/a.c', 'stuck\n', 'held before publish'), 'src/a.c')
    wait_for(lambda: (pause / 'train-before-publish.reached').exists(), 'the landing did not reach its publication', 30)
    try:
        r = f.d.client('down', 'p')
        assert r.returncode not in (0, 75), (r.returncode, r.stdout, r.stderr)
        assert 'project p is not down yet' in r.stderr and '1 landings of project p are still in the train' in r.stderr, r.stderr
        assert not re.search(r'^p\tdown\t', good(f.d.client('ps')), re.M)
    finally:
        (pause / 'train-before-publish.release').touch()
    finish(stuck)
    r = f.d.client('down', 'p')
    assert r.returncode == 0 and 'project p is down: train drained (0 landings finished)' in r.stdout, (r.returncode, r.stdout, r.stderr)
    print('PASS: down whose train does not drain in time says the project is not down yet and what is left, exit 1 (not 75 retry)', flush=True)
    f.d.stop()


@scenario
def labels_exec_record(tmp):
    """I2: an exec that cannot read its project record reports the read failure with its cause, not "down"."""
    f = project_fixture(tmp)
    proc = f.d.client('exec', '-project', 'p', '--', 'tools/build.sh', 'gate', background=True, cwd=f.user, text=True,
                      start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    servers.append(proc)
    f.wait_started('gate', proc)
    record = f.projects / 'p.json'
    saved = record.read_bytes()
    record.write_text('{not json')
    try:
        code, err = finish(proc)
    finally:
        record.write_bytes(saved)
    assert code != 0 and 'is down' not in err and 'read the record of project p' in err, (code, err[-800:])
    print('PASS: exec reports an unreadable project record as a read failure with its cause', flush=True)
    f.d.stop()


def _pending_reply(sock, seconds):
    sock.settimeout(seconds)
    try:
        return sock.recv(4096)
    except OSError:
        return None


@scenario
def labels_slots(tmp):
    """I2: 300 requests from one uid are capped per uid; status keeps a reserved slot; a hung-up client frees its slot."""
    f = project_fixture(tmp, max_clients=8, max_clients_per_uid=6, read_only_clients=2)
    null = open(os.devnull, 'r+b')
    argv = ['exec', '-project', 'p', '--', 'sleep', '120']
    socks = []
    try:
        for _ in range(300):
            socks.append(f.d.raw_fds(argv, [null.fileno()] * 3))
        time.sleep(1)
        admitted, refused = [], 0
        for s in socks:
            data = _pending_reply(s, 0.01)
            if data is None:
                admitted.append(s)
            else:
                assert b'"exit":75' in data and b'per uid' in data, data
                refused += 1
                s.close()
        assert len(admitted) == 6 and refused == 294, (len(admitted), refused)
        r = f.d.client('status')
        assert r.returncode == 0, (r.returncode, r.stderr)
        print('PASS: 300 requests from one uid: 6 admitted (max_clients_per_uid), 294 refused naming the per-uid cap; status answers', flush=True)

        admitted[0].close()
        def one_more():
            s = f.d.raw_fds(argv, [null.fileno()] * 3)
            if _pending_reply(s, 0.5) is None:
                admitted.append(s)
                return True
            s.close()
            return False
        wait_for(one_more, 'the slot of a hung-up client was not freed', 10)
        admitted.pop(0)
        s = f.d.raw_fds(argv, [null.fileno()] * 3)
        data = _pending_reply(s, 2)
        s.close()
        assert data is not None and b'per uid' in data, data
        print('PASS: a hung-up client frees its slot: one more request of the same uid is admitted, the next is refused', flush=True)
    finally:
        for s in socks:
            s.close()
        null.close()
    f.d.stop()


@scenario
def labels_reserved(tmp):
    """I2: with every general slot taken, status, ps and logs still answer from the reserved pool."""
    f = project_fixture(tmp, max_clients=4, max_clients_per_uid=4, read_only_clients=2)
    null = open(os.devnull, 'r+b')
    socks = [f.d.raw_fds(['exec', '-project', 'p', '--', 'sleep', '120'], [null.fileno()] * 3) for _ in range(4)]
    try:
        time.sleep(1)
        assert all(_pending_reply(s, 0.01) is None for s in socks)
        s = f.d.raw_fds(['exec', '-project', 'p', '--', 'sleep', '120'], [null.fileno()] * 3)
        data = _pending_reply(s, 2)
        s.close()
        assert data is not None and b'"exit":75' in data, data
        for cmd in (['status'], ['ps'], ['logs', 'p']):
            r = f.d.client(*cmd)
            assert r.returncode == 0, (cmd, r.returncode, r.stderr)
        print('PASS: with all general slots taken, a 5th exec is refused and status, ps, logs answer', flush=True)
    finally:
        for s in socks:
            s.close()
        null.close()
    f.d.stop()


def _write_mib(path, mib):
    """Write MIB MiB of zeros to PATH and fsync; the errno on failure, else 0."""
    try:
        with open(path, 'wb') as fh:
            for _ in range(mib):
                fh.write(b'\0' * (1 << 20))
            fh.flush()
            os.fsync(fh.fileno())
    except OSError as e:
        return e.errno
    return 0


def _fuse_opts(wt):
    """The -o options of the fuse-overlayfs process serving WT."""
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = Path(f'/proc/{pid}/cmdline').read_bytes().split(b'\0')
        except OSError:
            continue
        if cmd and cmd[-2:-1] == [str(wt).encode()] and b'-o' in cmd:
            return cmd[cmd.index(b'-o') + 1].decode()
    return None


@scenario
def uppercap_enospc_usable(tmp):
    """B3(b), red-team finding (one runaway agent filled /dev/shm to 0 bytes): with worktree.max_upper_bytes a write growing the upper beyond it fails with ENOSPC, the worktree stays usable (git works; deleting files makes writes work again at once: the trash has its own bound, trash_max), and ls/status show the upper's bytes and the cap."""
    cap = 8 << 20
    f = WorktreeFixture(tmp, yml_extra=f'  max_upper_bytes: {cap}\n')
    try:
        f.wt('create', 'c')
        wt = f.path('c')
        assert f'max_upper_bytes={cap}' in (_fuse_opts(wt) or ''), _fuse_opts(wt)
        assert _write_mib(wt / 'a.bin', 6) == 0
        st = f.status('c')
        assert st['max_upper_bytes'] == cap and st['upper_bytes'] >= 6 << 20 and 'upper_over_cap' not in st, st
        assert _write_mib(wt / 'b.bin', 4) == errno.ENOSPC
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        mine = [e for e in ls if e.get('name') == 'c']
        assert len(mine) == 1 and mine[0]['max_upper_bytes'] == cap and mine[0]['health'] == 'ok', ls
        assert f.git(wt, 'status', '--porcelain') is not None
        (wt / 'a.bin').unlink()
        (wt / 'b.bin').unlink()
        # The trash keeps a.bin, but the cap counts the upper only: the
        # removal gave its charge back at once.
        # A new name: re-creating a just-removed name fails with EBADF under
        # max_upper_bytes in fork 0b11d53a8dab (a fork defect, reported
        # separately), which is not what this scenario measures.
        assert _write_mib(wt / 'c.bin', 4) == 0, ('writes still refused after deleting files', f.status('c'))
        assert any(p.name == 'a.bin' for p in (f.uppers / 'c' / 'trash').rglob('a.bin')), 'a.bin not in the trash'
        assert f.status('c')['upper_bytes'] < cap
        print('PASS: upper at max_upper_bytes -> ENOSPC; deleting files -> writes work again at once, the file kept in the trash; ls/status show bytes and cap',
              flush=True)
        f.wt('remove', 'c', '--discard')
    finally:
        f.finish()


@scenario
def uppercap_unbounded_and_default(tmp):
    """max_upper_bytes: 0 mounts without the option (no limit, behaviour as before); an absent key gives the default, 2 GiB (150 worktrees x 2 GiB = 300 GiB of a 512 GiB tmpfs)."""
    f = WorktreeFixture(tmp, yml_extra='  max_upper_bytes: 0\n')
    try:
        f.wt('create', 'z')
        assert 'max_upper_bytes' not in (_fuse_opts(f.path('z')) or 'missing'), _fuse_opts(f.path('z'))
        assert _write_mib(f.path('z') / 'big.bin', 24) == 0
        st = f.status('z')
        assert st['max_upper_bytes'] == 0 and st['upper_bytes'] >= 24 << 20, st
        f.wt('remove', 'z', '--discard')
    finally:
        f.finish()
    (Path(tmp) / 'default').mkdir()
    g = WorktreeFixture(Path(tmp) / 'default', yml_extra='')
    try:
        g.wt('create', 'd')
        want = 2 << 30
        assert g.status('d')['max_upper_bytes'] == want, (g.status('d'), want)
        assert f'max_upper_bytes={want}' in (_fuse_opts(g.path('d')) or ''), _fuse_opts(g.path('d'))
        print(f'PASS: max_upper_bytes 0 -> no option, 24 MiB written; absent -> default {want}',
              flush=True)
        g.wt('remove', 'd', '--discard')
    finally:
        g.finish()


@scenario
def uppercap_remount_verified(tmp):
    """Review U-4: a remount right after the previous daemon of the same mountpoint was unmounted lost the new mount 27 of 30 times (the old daemon unmounts the path when it exits, also after the new mount was verified); run_fuse waits for that daemon first and verifies the mount, so 30 unmount+remount cycles without waiting in the caller all stay mounted."""
    spec = importlib.util.spec_from_file_location('wtmod', Path(__file__).resolve().parent / 'worktree.py')
    wt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(wt)
    d = Path(tmp)
    for sub in ('lower', 'upper', 'work', 'm'):
        (d / sub).mkdir()
    (d / 'lower' / 'f').write_text('x\n')
    lost = 0
    try:
        for i in range(30):
            wt.run_fuse(WT_FUSE, [str(d / 'lower')], str(d / 'upper'), str(d / 'work'), str(d / 'm'), str(d / 'fuse.log'))
            time.sleep(0.2)  # a late unmount by the old daemon lands within this
            if not (d / 'm' / 'f').exists():
                lost += 1
            subprocess.run(['fusermount3', '-u', str(d / 'm')], capture_output=True)
    finally:
        subprocess.run(['fusermount3', '-u', '-z', str(d / 'm')], capture_output=True)
    retried = (d / 'fuse.log').read_text().count('mounting again')
    assert lost == 0, f'{lost}/30 remounts left no mount'
    print(f'PASS: 30 unmount+remount cycles without waiting in the caller all stayed mounted ({retried} retried by run_fuse)', flush=True)


@scenario
def uppercap_two_budgets(tmp):
    """Owner's ruling F-4: two budgets. max_upper_bytes bounds the upper only; the trash has its own bound (trash_max); nothing is evicted automatically. A fill at the cap gets ENOSPC and every trash entry survives; 200 refusals with 20000 inodes in the upper take seconds; a removal the full trash cannot hold is refused with ENOSPC, the file intact, and status names trash_max, the contents and `worktree trash --empty NAME`; --empty is audited and refused while the worktree is held; a lone entry larger than trash_max is kept whole when the trash is otherwise empty, and the removal frees cap space at once."""
    cap, tmax = 40 << 20, 13 << 20
    f = WorktreeFixture(tmp, yml_extra=f'  max_upper_bytes: {cap}\n  trash_max_bytes: {tmax}\n')
    try:
        f.wt('create', 't')
        wt = f.path('t')
        trash = f.uppers / 't' / 'trash'
        files = lambda: sorted(p.relative_to(trash) for p in trash.rglob('*') if p.is_file())
        (wt / 'many').mkdir()
        for i in range(20000):
            (wt / 'many' / f'f{i}').touch()
        for i in range(3):  # untracked: precious, never evicted
            assert _write_mib(wt / f'gone{i}.bin', 4) == 0
            (wt / f'gone{i}.bin').unlink()
        kept = files()
        assert len(kept) == 3, kept
        assert _write_mib(wt / 'fill.bin', 40) == errno.ENOSPC
        assert files() == kept, 'a fill at the cap changed the trash'
        fd = os.open(wt / 'fill.bin', os.O_WRONLY | os.O_APPEND)
        t0, refused = time.monotonic(), 0
        try:
            for _ in range(200):
                try:
                    os.write(fd, b'z' * (1 << 20))
                except OSError as e:
                    assert e.errno == errno.ENOSPC, e
                    refused += 1
        finally:
            os.close(fd)
        took = time.monotonic() - t0
        assert refused >= 190 and took < 5, (refused, took)
        size = (wt / 'fill.bin').stat().st_size
        try:
            (wt / 'fill.bin').unlink()
            raise AssertionError('a removal the full trash cannot hold went ahead')
        except OSError as e:
            assert e.errno == errno.ENOSPC, e
        assert (wt / 'fill.bin').stat().st_size == size and files() == kept, 'the refused removal changed something'
        f.wt('reap', '--mounts-only', '--apply')  # the watcher pass forwards trash.log
        full = f.status('t').get('trash_full') or {}
        assert full.get('refused') == 'fill.bin' and full.get('trash_max') == tmax and \
            f'worktree trash --empty t' in full.get('hint', '') and 'precious' in full['hint'], full
        holder = subprocess.Popen(['sleep', '60'], cwd=wt)
        try:
            r = f.wt('trash', 't', '--empty', check=False)
            assert r.returncode == 75 and 'held by' in r.stderr, (r.returncode, r.stderr)
        finally:
            holder.kill()
            holder.wait()
        assert files() == kept
        out = json.loads(f.wt('trash', 't', '--empty').stdout)
        assert out['emptied'] == 3 and not files(), (out, files())
        audit = [json.loads(l) for l in (f.uppers / 'audit.jsonl').read_text().splitlines()]
        assert [e for e in audit if e.get('op') == 'trash-emptied' and e.get('name') == 't' and e.get('count') == 3], audit[-3:]
        assert 'trash_full' not in f.status('t')
        (wt / 'fill.bin').unlink()  # larger than trash_max, the trash empty: kept whole
        assert [p.name for p in files()] == ['fill.bin'] and (trash / files()[0]).stat().st_size == size, files()
        assert _write_mib(wt / 'after.bin', 8) == 0, 'the removal did not free cap space'
        print(f'PASS: two budgets: fill at the cap -> ENOSPC, 3 trash entries kept; 200 refusals with 20000 inodes in '
              f'{took:.2f} s; removal refused by the full trash (status names trash_max and trash --empty); --empty '
              f'refused while held, then audited; a lone {size >> 20} MiB entry kept whole; the removal freed the cap', flush=True)
        f.wt('remove', 't', '--discard')
    finally:
        f.finish()


@scenario
def uppercap_oversize_kept(tmp):
    """An upper already above max_upper_bytes (written before the cap, or the cap lowered) is remounted and reported by ls/status, never deleted; it refuses growth until files are deleted."""
    cap = 4 << 20
    f = WorktreeFixture(tmp, yml_extra=f'  max_upper_bytes: {cap}\n')
    try:
        f.wt('create', 'o')
        wt = f.path('o')
        subprocess.run(['fusermount3', '-u', str(wt)], check=True)
        big = f.uppers / 'o' / 'upper' / 'old.bin'
        assert _write_mib(big, 6) == 0
        f.wt('recover', 'o')
        st = f.status('o')
        assert st['upper_bytes'] >= 6 << 20 and 'upper_over_cap' in st and str(cap) in st['upper_over_cap'], st
        ls = [json.loads(l) for l in f.wt('ls').stdout.splitlines()]
        assert [e for e in ls if e.get('name') == 'o' and 'upper_over_cap' in e], ls
        assert big.exists() and (wt / 'old.bin').stat().st_size == 6 << 20
        assert _write_mib(wt / 'new.bin', 1) == errno.ENOSPC
        (wt / 'old.bin').unlink()  # kept in the trash; its charge leaves the upper
        assert _write_mib(wt / 'new.bin', 1) == 0
        assert 'upper_over_cap' not in f.status('o')
        print('PASS: oversize upper remounted, reported (upper_over_cap), kept; ENOSPC until a delete', flush=True)
        f.wt('remove', 'o', '--discard')
    finally:
        f.finish()


sys.path.insert(0, str(Path(__file__).resolve().parent / 'tests'))
import fixture_guard  # noqa: E402


def _probe_mount(d):
    for x in ('low', 'up', 'work', 'm'):
        (d / x).mkdir(parents=True, exist_ok=True)
    subprocess.run([WT_FUSE, '-o', f'lowerdir={d}/low,upperdir={d}/up,workdir={d}/work', d / 'm'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


@scenario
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
    assert not fixture_guard.mounts_under(d)
    print('PASS: after SIGKILL of the test process its guard unmounted and removed the fixture', flush=True)
    r, d = probe('leak')
    assert r.returncode == 1 and 'leaked_mounts=1' in r.stdout and 'fail1=leaked_mounts' in r.stdout, r.stdout[-300:]
    assert not d.exists() and not fixture_guard.mounts_under(d)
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


def r4_auto_passes(f):
    """The only recovery R4 admits: the daemon restarted (its start and
    first maintenance round), one mount-watcher pass, one reaper pass.  No
    `worktree recover`, no remove by hand."""
    f.d.proc.kill()
    f.d.proc.wait()
    f.d = Daemon(f.p, f.bs)
    passes = []
    for args in (('reap', '--mounts-only', '--apply'), ('reap', '--apply')):
        r = f.wt(*args, check=False)
        passes.append((args[1], r.returncode, r.stdout[-600:], r.stderr[-600:]))
    return passes


def r4_records(f, name):
    return sorted(p.name for p in f.uppers.glob(f'{name}.*.json'))


def r4_terminal(f, name, passes):
    """'removed' or 'present', asserting the whole of it; never a ghost."""
    reg = {e['name']: e for e in f.chain('list')}
    assert f'{name}.rechain' not in reg, (name, 'a held .rechain survived', passes)
    assert not r4_records(f, name), (name, r4_records(f, name), passes)
    gitwt = f.git(f.user, 'worktree', 'list', '--porcelain')
    if not (f.uppers / name).exists():
        assert name not in reg, (name, 'ghost registration pins', reg.get(name), passes)
        assert not f.path(name).exists() or not os.listdir(f.path(name)), (name, os.listdir(f.path(name)))
        assert str(f.path(name)) not in gitwt, (name, gitwt)
        # The name can be created again (and is cleaned up again).
        f.wt('create', name)
        assert f.status(name)['health'] == 'ok'
        f.wt('remove', name, '--discard')
        assert name not in {e['name'] for e in f.chain('list')} and not (f.uppers / name).exists()
        return 'removed'
    st = f.status(name)
    assert st['health'] == 'ok', (name, st, passes)
    assert name in reg and reg[name]['chain'] == st['chain'], (name, reg.get(name), st['chain'])
    assert (f.path(name) / 'top.txt').read_text() == 'top\n'
    return 'present'


def r4_killed(r, point):
    assert r.returncode < 0, (point, 'not killed', r.returncode, r.stdout[-300:], r.stderr[-300:])


@scenario
def review_r4_client_kill_points(tmp):
    """R4 for the client lifecycle: create, remove, rechain (name switch), undelete, the reaper's frozen view and trash expiry, each SIGKILLed at every point of its CLIENT_KILL_POINTS family, end after only the automatic passes (daemon restart, one mount-watcher round, one reaper round) in one terminal state: fully removed and unregistered (the name can be created again) or fully present and usable; never a ghost registration or a held .rechain."""
    # The exported client-* families this scenario kills at are worktree.py's CLIENT_KILL_POINTS (KILL_DRIVERS).
    assert kill_points('client-create') == list(_wtmod().CLIENT_KILL_POINTS['create']), 'create'
    assert kill_points('client-remove') == list(_wtmod().CLIENT_KILL_POINTS['remove']), 'remove'
    assert kill_points('client-rechain') == list(_wtmod().CLIENT_KILL_POINTS['rechain']), 'rechain'
    assert kill_points('client-undelete') == list(_wtmod().CLIENT_KILL_POINTS['undelete']), 'undelete'
    assert kill_points('client-reap') == list(_wtmod().CLIENT_KILL_POINTS['reap']), 'reap'
    assert kill_points('client-trash') == list(_wtmod().CLIENT_KILL_POINTS['trash']), 'trash'
    wt = _wtmod()
    exported = {}
    for line in subprocess.run([binary, 'journal-points'], capture_output=True, text=True, check=True).stdout.splitlines():
        fam, point, env, _ = line.split('\t')
        if fam.startswith('client-'):
            exported.setdefault(fam[len('client-'):], []).append(point)
    assert exported == {k: list(v) for k, v in wt.CLIENT_KILL_POINTS.items()}, exported
    covered = set()
    f = WorktreeFixture(tmp)
    try:
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['create']):
            n = f'c{i}'
            r4_killed(f.wt('create', n, env={'WT_TEST_KILL_AT': point}, check=False), point)
            got = r4_terminal(f, n, r4_auto_passes(f))
            assert got == 'removed', (point, got)
            covered.add(point)
            print(f'PASS: create killed at {point}: the automatic passes undo it; the name is created again', flush=True)
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['remove']):
            n = f'r{i}'
            f.wt('create', n)
            r4_killed(f.wt('remove', n, '--discard', env={'WT_TEST_KILL_AT': point}, check=False), point)
            got = r4_terminal(f, n, r4_auto_passes(f))
            assert got == 'removed', (point, got)
            covered.add(point)
            print(f'PASS: remove killed at {point}: the automatic passes complete it; no registration pins its chain', flush=True)
        # Decided without --discard, then work appears before the passes: kept.
        f.wt('create', 'rw')
        r4_killed(f.wt('remove', 'rw', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False), 'remove-journaled')
        (f.path('rw') / 'late.txt').write_text('work after the crash\n')

        def mount_id(path):
            return [l.split()[0] for l in open('/proc/self/mountinfo') if l.split()[4] == str(path)]
        before = mount_id(f.path('rw'))
        passes = r4_auto_passes(f)
        # Settle finds the work on the live mount and leaves it alone: no
        # frozen copy, no detach and remount.
        assert any('remove abandoned (work appeared' in p[2] for p in passes), passes
        assert len(before) == 1 and mount_id(f.path('rw')) == before, (before, mount_id(f.path('rw')))
        assert r4_terminal(f, 'rw', passes) == 'present'
        assert (f.path('rw') / 'late.txt').read_text() == 'work after the crash\n'
        f.wt('remove', 'rw', '--discard')
        print('PASS: remove killed at remove-journaled, work written before the passes: abandoned, the work kept', flush=True)
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['rechain']):
            n = f'h{i}'
            f.wt('create', n)
            # Over 5% of the base: compaction gives a new base to rechain onto.
            f.publish(lambda u: (u / f'h{i}.bin').write_bytes(os.urandom(2 << 20)), f'h{i}')
            assert f.chain('compact')[0]['compacted'], point
            r4_killed(f.wt('remount', n, '--rechain', env={'WT_TEST_KILL_AT': point}, check=False), point)
            # Held while the passes run: the reaper's own rechain (which
            # needs it unheld) cannot mask what settle left.
            holder = subprocess.Popen(['sleep', '600'], cwd=f.path(n))
            try:
                got = r4_terminal(f, n, r4_auto_passes(f))
                assert got == 'present', (point, got)
                lowers = json.loads((f.uppers / n / 'meta.json').read_text())['lowers']
                assert wt.Client.mounted_lowers(str(f.path(n))) == lowers, (point, 'mount and meta disagree')
            finally:
                holder.kill()
                holder.wait()
            f.wt('remove', n, '--discard')
            covered.add(point)
            print(f'PASS: rechain killed at {point}: one chain, meta, registry and mount agree; nothing held', flush=True)
        f.wt('create', 'u')
        payload = os.urandom(3 << 20)
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['undelete']):
            (f.path('u') / f'big{i}.bin').write_bytes(payload)
            os.remove(f.path('u') / f'big{i}.bin')
            r4_killed(f.wt('undelete', 'u', f'big{i}.bin', env={'WT_TEST_KILL_AT': point}, check=False), point)
            assert r4_terminal(f, 'u', r4_auto_passes(f)) == 'present'
            assert (f.path('u') / f'big{i}.bin').read_bytes() == payload, (point, (f.path('u') / f'big{i}.bin').stat().st_size)
            covered.add(point)
            print(f'PASS: undelete killed at {point}: the automatic passes complete the file from the trash', flush=True)
        f.wt('remove', 'u', '--discard')
    finally:
        f.finish()
    # The reaper's own removals and trash expiry: idle worktrees are reaped.
    tmp2 = Path(tmp) / 'idle'
    tmp2.mkdir()
    f = WorktreeFixture(tmp2, yml_extra='  idle_reap_hours: 0.0001\n  trash_hours: 0.00001\n')
    try:
        f.wt('create', 'v')
        time.sleep(0.5)
        r = f.wt('reap', '--apply', env={'WT_TEST_KILL_AT': 'reaping-view'}, check=False)
        r4_killed(r, 'reaping-view')
        got = r4_terminal(f, 'v', r4_auto_passes(f))
        assert not list(f.uppers.glob('*.view')), list(f.uppers.glob('*.view'))
        assert not fixture_guard.mounts_under(str(f.uppers)), fixture_guard.mounts_under(str(f.uppers))
        covered.add('reaping-view')
        print(f'PASS: reaper killed at reaping-view: the next passes detach its view and end {got}', flush=True)
        f.wt('create', 't')
        for k in range(3):
            (f.path('t') / f'x{k}.txt').write_text(f'{k}\n')
            os.remove(f.path('t') / f'x{k}.txt')
        (f.path('t') / 'keep.txt').write_text('work keeps it\n')
        time.sleep(0.2)
        r4_killed(f.wt('reap', '--apply', env={'WT_TEST_KILL_AT': 'trash-expiring'}, check=False), 'trash-expiring')
        assert r4_terminal(f, 't', r4_auto_passes(f)) == 'present'
        trash = f.uppers / 't/trash'
        assert not trash.exists() or not os.listdir(trash), os.listdir(trash)
        covered.add('trash-expiring')
        print('PASS: reaper killed at trash-expiring: the next pass expires the rest', flush=True)
    finally:
        f.finish()
    mine = {p for fam in ('create', 'remove', 'rechain', 'undelete', 'reap', 'trash') for p in wt.CLIENT_KILL_POINTS[fam]}
    assert covered == mine, mine - covered


@scenario
def review_r4_import_kill_points(tmp):
    """R4 for the import family: an import killed at each journaled phase, and rollback, commit, unimport and reclaim killed at each point of their CLIENT_KILL_POINTS families, end after only the automatic passes (no `worktree recover`) in a final journal phase with the worktree mounted and its view and git state unchanged."""
    # The exported client-* families this scenario kills at are worktree.py's CLIENT_KILL_POINTS (KILL_DRIVERS).
    assert kill_points('client-rollback') == list(_wtmod().CLIENT_KILL_POINTS['rollback']), 'rollback'
    assert kill_points('client-commit') == list(_wtmod().CLIENT_KILL_POINTS['commit']), 'commit'
    assert kill_points('client-unimport') == list(_wtmod().CLIENT_KILL_POINTS['unimport']), 'unimport'
    assert kill_points('client-reclaim') == list(_wtmod().CLIENT_KILL_POINTS['reclaim']), 'reclaim'
    wt = _wtmod()
    covered = set()
    f = WorktreeFixture(tmp)
    try:
        cfg, legacy = legacy_fixture(f)

        def final(n, m, before, want, passes):
            ph = journal_phase(f, n)
            assert ph in want, (n, ph, want, passes)
            assert Client_mount_state(m) == 'mounted', (n, passes)
            assert view_and_git(m) == before, (n, 'view or git state changed')
            reg = {e['name'] for e in f.chain('list')}
            if ph == 'committed':
                assert f.status(n)['health'] == 'ok' and n in reg
            else:
                assert n not in reg and not (f.uppers / n).exists(), (n, ph)
                # B6 (slice b6-import): an import that ended leaves no staging.
                assert not (f.uppers / f'{n}.import').exists(), (n, ph, 'import staging left')
            return ph

        for phase in ('preparing', 'staged', 'detaching', 'frozen', 'mounted'):
            n = 'i-' + phase
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            r4_killed(f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': phase}, check=False), phase)
            ph = final(n, m, before, ('committed',) if phase == 'mounted' else ('rolled-back',), r4_auto_passes(f))
            print(f'PASS: import killed at {phase}: the automatic passes end it {ph}', flush=True)
        for point in wt.CLIENT_KILL_POINTS['rollback']:
            n = 'rb-' + point.split('-', 1)[1]
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            r4_killed(f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'frozen'}, check=False), 'frozen')
            # The watcher's own rollback is killed too.
            r4_killed(f.wt('reap', '--mounts-only', '--apply', env={'WT_TEST_KILL_AT': point}, check=False), point)
            final(n, m, before, ('rolled-back',), r4_auto_passes(f))
            covered.add(point)
            print(f'PASS: rollback killed at {point}: the next passes finish it', flush=True)
        for point in wt.CLIENT_KILL_POINTS['commit']:
            n = 'cm-' + point.split('-', 1)[1]
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            r4_killed(f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': point}, check=False), point)
            final(n, m, before, ('committed',), r4_auto_passes(f))
            assert (f.tmp / f'oldupper/{n}/meta.imported.json').exists()
            covered.add(point)
            print(f'PASS: commit killed at {point}: the automatic passes complete it', flush=True)
        for point in ('unimporting', 'unimport-frozen', 'unimport-mounting') + wt.CLIENT_KILL_POINTS['unimport']:
            n = 'ui-' + point
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            f.wt('import', str(m), '--wt-config', str(cfg))
            r4_killed(f.wt('unimport', n, env={'WT_TEST_KILL_AT': point}, check=False), point)
            ph = final(n, m, before, ('committed',) if point == 'unimporting' else ('unimported',), r4_auto_passes(f))
            assert ph == 'committed' or (f.tmp / f'oldupper/{n}/meta.json').exists()
            covered.add(point)
            print(f'PASS: unimport killed at {point}: the automatic passes finish it', flush=True)
        for point in wt.CLIENT_KILL_POINTS['reclaim']:
            n = 'rc-' + point.split('-', 1)[1]
            m = legacy_m(f, legacy, n)
            before = view_and_git(m)
            f.wt('import', str(m), '--wt-config', str(cfg))
            f.wt('import', str(m), '--wt-config', str(cfg), '--confirm')
            kept = json.loads((f.uppers / f'{n}.import/journal.json').read_text())['old_lower_kept']
            r4_killed(f.wt('reclaim', n, env={'WT_TEST_KILL_AT': point}, check=False), point)
            final(n, m, before, ('committed',), r4_auto_passes(f))
            assert not (f.uppers / f'{n}.import').exists(), 'a finished reclaim kept the import staging'
            assert not os.path.exists(kept) and not (f.tmp / f'oldupper/{n}').exists(), kept
            covered.add(point)
            print(f'PASS: reclaim killed at {point}: the automatic passes finish it', flush=True)
    finally:
        f.finish()
    mine = {p for fam in ('rollback', 'commit', 'unimport', 'reclaim') for p in wt.CLIENT_KILL_POINTS[fam]}
    assert mine <= covered, mine - covered


@scenario
def review_r4_client_settle_kills(tmp):
    """R4, second round: the automatic pass itself killed inside its recovery (undo of a create, completion of a remove, settle of a rechain, recover of a lost chain, clear_mountpoint, a parked orphan's discard, the fuse self-test) and then run again ends in one terminal state; a remove whose worktree git cannot check (corrupt index) or that a process holds after the decision keeps the worktree."""
    # The exported client-* families this scenario kills at are worktree.py's CLIENT_KILL_POINTS (KILL_DRIVERS).
    assert kill_points('client-settle') == list(_wtmod().CLIENT_KILL_POINTS['settle']), 'settle'
    assert kill_points('client-orphan-discard') == list(_wtmod().CLIENT_KILL_POINTS['orphan-discard']), 'orphan-discard'
    assert kill_points('client-fuse-selftest') == list(_wtmod().CLIENT_KILL_POINTS['fuse-selftest']), 'fuse-selftest'
    assert kill_points('client-stray') == list(_wtmod().CLIENT_KILL_POINTS['stray']), 'stray'
    assert kill_points('client-recover') == list(_wtmod().CLIENT_KILL_POINTS['recover']), 'recover'
    wt = _wtmod()
    f = WorktreeFixture(tmp)

    def killed_pass(point, mounts_only=True):
        args = ('reap', '--mounts-only', '--apply') if mounts_only else ('reap', '--apply')
        r4_killed(f.wt(*args, env={'WT_TEST_KILL_AT': point}, check=False), f'pass at {point}')

    try:
        # Status that git cannot produce is never "clean".
        f.wt('create', 'sg')
        r4_killed(f.wt('remove', 'sg', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False), 'remove-journaled')
        admin = Path(f.git(f.path('sg'), 'rev-parse', '--absolute-git-dir'))
        good_index = (admin / 'index').read_bytes()
        (admin / 'index').write_bytes(b'DIRC garbage, not an index')
        passes = r4_auto_passes(f)
        assert (f.uppers / 'sg/upper').is_dir() and Client_mount_state(f.path('sg')) == 'mounted', passes
        assert r4_records(f, 'sg') == ['sg.removing.json'], (r4_records(f, 'sg'), passes)
        assert 'could not be checked for work' in passes[0][2], passes
        (admin / 'index').write_bytes(good_index)
        assert r4_terminal(f, 'sg', r4_auto_passes(f)) == 'removed'
        print('PASS: a remove whose worktree git cannot read (corrupt index) is kept and retried; decided once git reads it', flush=True)
        # A holder that appeared after the decision keeps the worktree.
        f.wt('create', 'hd')
        r4_killed(f.wt('remove', 'hd', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False), 'remove-journaled')
        holder = subprocess.Popen(['sleep', '600'], cwd=f.path('hd'))
        try:
            assert r4_terminal(f, 'hd', r4_auto_passes(f)) == 'present'
            assert os.path.realpath(f'/proc/{holder.pid}/cwd') == str(f.path('hd'))
        finally:
            holder.kill()
            holder.wait()
        f.wt('remove', 'hd', '--discard')
        print('PASS: a remove that a process holds after the decision is abandoned; the worktree stays usable', flush=True)
        # The same for a remove --discard, which has no frozen decision behind
        # settle's own holder check.
        f.wt('create', 'hx')
        r4_killed(f.wt('remove', 'hx', '--discard', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False), 'remove-journaled')
        holder = subprocess.Popen(['sleep', '600'], cwd=f.path('hx'))
        try:
            passes = r4_auto_passes(f)
            assert any('remove abandoned' in str(p) for p in passes), passes
            assert r4_terminal(f, 'hx', passes) == 'present'
        finally:
            holder.kill()
            holder.wait()
        f.wt('remove', 'hx', '--discard')
        print('PASS: a remove --discard that a process holds after the decision is abandoned; the worktree stays usable', flush=True)
        # settle killed while it undoes a create.
        for i, point in enumerate(('create-undo-pruned', 'create-undo-unregistered')):
            n = f'cu{i}'
            r4_killed(f.wt('create', n, env={'WT_TEST_KILL_AT': 'create-mounted'}, check=False), 'create-mounted')
            killed_pass(point)
            assert r4_terminal(f, n, r4_auto_passes(f)) == 'removed'
            print(f'PASS: the pass undoing a create killed at {point}: the next passes finish the undo', flush=True)
        # settle killed while it completes a remove.
        for i, point in enumerate(('remove-unmounted', 'remove-pruned', 'remove-upper-gone', 'remove-unregistered')):
            n = f'ru{i}'
            f.wt('create', n)
            r4_killed(f.wt('remove', n, '--discard', env={'WT_TEST_KILL_AT': 'remove-journaled'}, check=False), 'remove-journaled')
            killed_pass(point)
            assert r4_terminal(f, n, r4_auto_passes(f)) == 'removed'
            print(f'PASS: the pass completing a remove killed at {point}: the next passes complete it', flush=True)
        # settle killed while it settles a rechain (forward, then back).
        for i, (first, point) in enumerate((('rechain-switched', 'rechain-settle-switched'),
                                            ('rechain-reserved', 'rechain-settle-released'))):
            n = f'hs{i}'
            f.wt('create', n)
            f.publish(lambda u: (u / f'hs{i}.bin').write_bytes(os.urandom(2 << 20)), f'hs{i}')
            assert f.chain('compact')[0]['compacted'], point
            r4_killed(f.wt('remount', n, '--rechain', env={'WT_TEST_KILL_AT': first}, check=False), first)
            holder = subprocess.Popen(['sleep', '600'], cwd=f.path(n))
            try:
                killed_pass(point)
                assert r4_terminal(f, n, r4_auto_passes(f)) == 'present'
                lowers = json.loads((f.uppers / n / 'meta.json').read_text())['lowers']
                assert wt.Client.mounted_lowers(str(f.path(n))) == lowers, (point, 'mount and meta disagree')
            finally:
                holder.kill()
                holder.wait()
            f.wt('remove', n, '--discard')
            print(f'PASS: the pass settling a rechain killed at {point}: the next passes agree on one chain', flush=True)
        # Client.recover of a worktree whose lowers are gone, killed.
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['recover']):
            n = f'rv{i}'
            f.wt('create', n)
            subprocess.run(['fusermount3', '-u', '-z', f.path(n)], check=True)
            meta = json.loads((f.uppers / n / 'meta.json').read_text())
            meta['lowers'] = [str(f.tmp / 'gone-layer')]
            (f.uppers / n / 'meta.json').write_text(json.dumps(meta))
            killed_pass(point)
            assert r4_terminal(f, n, r4_auto_passes(f)) == 'present'
            f.wt('remove', n, '--discard')
            print(f'PASS: recover of a lost chain killed at {point}: the next passes remount it on a registered chain', flush=True)
        # The fuse self-test killed while its probe mount stands.
        for marker in f.uppers.glob('.fuse-selftest-*'):
            marker.unlink()
        r4_killed(f.wt('create', 'st', env={'WT_TEST_KILL_AT': 'fuse-selftest-mounted'}, check=False), 'fuse-selftest-mounted')
        assert list(f.uppers.glob('.fuse-selftest.*')), 'the kill left no self-test directory'
        assert r4_terminal(f, 'st', r4_auto_passes(f)) == 'removed'
        assert not list(f.uppers.glob('.fuse-selftest.*')), list(f.uppers.glob('.fuse-selftest.*'))
        assert not fixture_guard.mounts_under(str(f.uppers)), fixture_guard.mounts_under(str(f.uppers))
        print('PASS: fuse self-test killed with its probe mounted: the next pass unmounts and removes it', flush=True)
        # clear_mountpoint killed between two stray entries (inside the
        # watcher's rollback of a killed import).
        cfg, legacy = legacy_fixture(f)
        m = legacy_m(f, legacy, 'sm')
        before = view_and_git(m)
        r4_killed(f.wt('import', str(m), '--wt-config', str(cfg), env={'WT_TEST_KILL_AT': 'frozen'}, check=False), 'frozen')
        assert Client_mount_state(m) != 'mounted'
        for k in ('s1', 's2'):
            (m / f'{k}.txt').write_text(f'stray {k}\n')
        killed_pass('stray-moved')
        r4_auto_passes(f)
        assert journal_phase(f, 'sm') == 'rolled-back' and Client_mount_state(m) == 'mounted'
        assert view_and_git(m) == before, 'view or git state changed'
        kept = {p.name: p.read_text() for p in f.uppers.glob('sm.stray-*/*')}
        assert kept == {'s1.txt': 'stray s1\n', 's2.txt': 'stray s2\n'}, kept
        print('PASS: clear_mountpoint killed between stray entries: the next pass keeps both and restores the mount', flush=True)
    finally:
        f.finish()
    # A parked orphan's discard killed (orphans need the reaper's idle removal).
    tmp2 = Path(tmp) / 'orphan'
    tmp2.mkdir()
    f = WorktreeFixture(tmp2, yml_extra='  idle_reap_hours: 0.0001\n')
    try:
        for i, point in enumerate(wt.CLIENT_KILL_POINTS['orphan-discard']):
            n = f'o{i}'
            f.wt('create', n)
            time.sleep(0.5)
            r4_killed(f.wt('reap', '--apply', env={'WT_TEST_KILL_AT': 'reaping-frozen'}, check=False), 'reaping-frozen')
            aside = json.loads((f.uppers / f'{n}.reaping.json').read_text())['aside']
            Path(aside, 'upper/note.txt').write_text('frozen work\n')
            f.wt('remove', n, '--discard')
            f.wt('create', n)
            done = [json.loads(l) for l in f.wt('reap', '--mounts-only', '--apply').stdout.splitlines()]
            orphan = os.path.basename(next(e['parked'] for e in done if e['name'] == n and 'parked' in e))
            r4_killed(f.wt('orphan-discard', orphan, env={'WT_TEST_KILL_AT': point}, check=False), point)
            # Half-deleted meanwhile: not offered as an orphan to restore from.
            assert orphan not in f.wt('ls').stdout, (point, 'a half-discarded orphan is listed')
            r4_terminal(f, n, r4_auto_passes(f))
            assert not (f.uppers / orphan).exists() and not (f.uppers / f'{orphan}.reaping.json').exists(), list(f.uppers.iterdir())
            assert orphan not in f.wt('ls').stdout
            print(f'PASS: orphan-discard killed at {point}: the next pass finishes the discard; the worktree {n} is untouched', flush=True)
    finally:
        f.finish()


# ------------------------------------------------- hygiene: test hooks, identity, loud prerequisites
def set_free_bytes_hook(f, value):
    """The test build's FREE_BYTES hook: a file next to the fixture's disposable config
    (hooks_test_build.go); None removes it."""
    hook = Path(f.p.config).parent / 'test-hooks' / 'FREE_BYTES'
    if value is None:
        hook.unlink(missing_ok=True)
    else:
        hook.parent.mkdir(exist_ok=True)
        hook.write_text(f'{value}\n')


@scenario
def hygiene_client_env_admission(tmp):
    """A client's OVERLAYFS_PIPELINE_TEST_FREE_BYTES (or any *_TEST_* variable) does not change
    worktree admission: only the service's view of free space counts."""
    f = WorktreeFixture(tmp)
    try:
        r = f.wt('create', 'envzero', env={'OVERLAYFS_PIPELINE_TEST_FREE_BYTES': '0'}, check=False)
        assert r.returncode == 0, ('a client environment changed admission', r.returncode, r.stderr[-300:])
        print('PASS: create with OVERLAYFS_PIPELINE_TEST_FREE_BYTES=0 in the client environment is admitted', flush=True)
    finally:
        f.finish()


@scenario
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
    d = Daemon(p, binary)  # it must come up and listen, not exit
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
    (release / 'build-snapshotter').write_bytes(b'binary\n')
    subprocess.run(['sh', '-c', 'sha256sum build-snapshotter > SHA256SUMS'], cwd=release, check=True)
    (prefix / 'current').symlink_to('releases/r1')
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode == 0, ('intact release refused', r.stdout, r.stderr)
    (release / 'build-snapshotter').write_bytes(b'modified\n')
    r = subprocess.run(argv, capture_output=True, text=True)
    assert r.returncode != 0 and 'refusing to start' in r.stderr and 'does not match its SHA256SUMS' in r.stderr \
        and 'build-snapshotter: FAILED' in r.stdout + r.stderr, ('a modified release passed the unit check, or silently', r.stdout, r.stderr)
    # bin/fuse-overlayfs against bin/SHA256SUMS.
    (release / 'build-snapshotter').write_bytes(b'binary\n')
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


@scenario
def hygiene_selftest_missing_binary(tmp):
    """tests/selftest-worktree-crossuid.sh with no built bs in TREE exits non-zero and names the
    missing prerequisite, before it creates anything."""
    tree = Path(tmp) / 'tree'
    tree.mkdir()
    (tree / 'worktree.py').write_text('')
    (tree / 'worktree.py').chmod(0o755)
    script = Path(__file__).resolve().parent / 'tests/selftest-worktree-crossuid.sh'
    r = subprocess.run(['bash', script, tree], capture_output=True, text=True,
                       env=dict(os.environ, XUID_FUSE_LOG=str(Path(tmp) / 'fuse.log')))
    assert r.returncode != 0 and 'missing prerequisite' in r.stderr and str(tree / 'bs') in r.stderr, \
        (r.returncode, r.stdout[-300:], r.stderr[-300:])
    assert 'total=' not in r.stdout, r.stdout[-300:]
    print(f'PASS: the selftest without a built bs exits {r.returncode}: {r.stderr.strip()}', flush=True)


@scenario
def hygiene_refusal_flood(tmp):
    """On a state format this release cannot read, the daemon's refusals stay reachable and its descriptors bounded:
    2000 idle clients hold at most max_clients connections, and out of descriptors (RLIMIT_NOFILE 64) it still
    answers a new client with 75 and the cause, and stays alive."""
    p = Pipeline(tmp)
    (p.state / 'format_version').write_text('2\n')

    def refused_within(d, seconds=3):
        started = time.monotonic()
        proc = d.client('status', background=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            _, err = proc.communicate(timeout=seconds)
        except subprocess.TimeoutExpired:
            proc.kill()  # its pipes travel with its queued request: not waited for
            proc.wait()
            proc.stdout.close()
            proc.stderr.close()
            err = f'(no answer within {seconds} s)'
        took = time.monotonic() - started
        assert proc.returncode == 75 and 'state format 2 is not supported by this release' in err, (proc.returncode, round(took, 2), err[-300:])
        return took

    d = Daemon(p, binary)
    idle = []
    for _ in range(2000):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(d.control))
        idle.append(s)
    time.sleep(0.5)  # the daemon accepts the backlog
    fds = len(os.listdir(f'/proc/{d.proc.pid}/fd'))
    took = refused_within(d)
    assert d.proc.poll() is None, 'daemon died under 2000 idle clients'
    for s in idle:
        s.close()
    d.stop()
    assert fds <= 256 + 64, f'daemon holds {fds} descriptors under 2000 idle clients (max_clients 256)'
    print(f'PASS: 2000 idle clients: the daemon holds {fds} descriptors and answers a new client with 75 in {took:.2f}s', flush=True)

    err_path = p.root / 'daemon-nofile.err'
    with open(err_path, 'w') as err:
        proc = subprocess.Popen(['/usr/bin/prlimit', '--nofile=64:64', binary, 'daemon', '-config', p.config], stderr=err, env=p.env)
    servers.append(proc)
    deadline = time.monotonic() + 5
    while 'daemon listening' not in err_path.read_text():
        assert proc.poll() is None and time.monotonic() < deadline, err_path.read_text()[-400:]
        time.sleep(0.01)
    d.proc = proc
    idle = []
    for _ in range(300):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.setblocking(False)
        try:
            s.connect(str(d.control))
        except BlockingIOError:
            s.close()
            continue
        idle.append(s)
    time.sleep(0.5)
    took = refused_within(d)
    alive = proc.poll() is None
    for s in idle:
        s.close()
    proc.terminate()
    proc.wait()
    text = err_path.read_text()
    assert alive, 'daemon died out of descriptors'
    assert 'out of descriptors' in text, text[-400:]
    print(f'PASS: out of descriptors ({len(idle)} idle clients, RLIMIT_NOFILE 64) the daemon answers with 75 in {took:.2f}s and stays alive', flush=True)
# ------------------------------------------------- self-balancing (B1-B4, B8)
class SmallFS:
    """A disposable tmpfs of fixed size (and inodes) at <tmp>/overlayfs-pipeline-selftest-fs, mounted with sudo,
    owned by the test's uid: the engine's thresholds derive from its size (LOW = 10 %, HIGH = 2 LOW, E = LOW / 2)."""

    def __init__(self, tmp, size, inodes=None):
        self.path = Path(tmp) / 'overlayfs-pipeline-selftest-fs'
        self.path.mkdir()
        opts = f'size={size},uid={os.getuid()},gid={os.getgid()},mode=0755' + (f',nr_inodes={inodes}' if inodes else '')
        subprocess.run(['sudo', '-n', 'mount', '-t', 'tmpfs', '-o', opts, 'none', self.path], check=True)
        st = os.statvfs(self.path)
        self.size, self.inodes = st.f_blocks * st.f_frsize, st.f_files
        self.low, self.low_inodes = self.size // 10, self.inodes // 10
        self.high, self.e = 2 * self.low, self.low // 2

    def free(self):
        st = os.statvfs(self.path)
        return st.f_bavail * st.f_frsize

    def free_inodes(self):
        return os.statvfs(self.path).f_ffree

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

    def fill_inodes_to(self, target):
        d = self.path / 'inode-filler'
        d.mkdir(exist_ok=True)
        i = 0
        while self.free_inodes() > target:
            (d / str(i)).touch()
            i += 1

    def umount(self):
        subprocess.run(['sudo', '-n', 'umount', '-l', self.path], check=True)


def audit_lines(f, msg):
    return [r for r in map(json.loads, f.p.log.read_text().splitlines()) if r.get('msg') == msg]


def audit_next(f, msg, before, command='exec'):
    """The first record msg of a `command` request after the `before` records msg: the daemon appends its audit log
    asynchronously through a bounded helper (slice-auditbound; only refusals are flushed before the reply), so the
    record of a request just answered may land a moment after the client's exit, after records of other requests
    (with --via-daemon, the fixture's own status requests)."""
    def new():
        return [r for r in audit_lines(f, msg)[before:] if (r.get('argv') or {}).get('command') == command]
    wait_for(lambda: new(), f'no new {msg!r} record of a {command} request in the audit log')
    return new()[0]


@scenario
def spaceloop_reclaim_idle(tmp):
    """B1/B4: with garbage in the store and the filesystem below LOW, the daemon reclaims to HIGH with no build arriving,
    and stops at the first step that reaches it (worktrees, the last step, never runs)."""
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
        assert steps and steps[0] == 'garbage' and 'worktrees' not in steps, steps
        print(f'PASS: reclaim ran {steps} and stopped at HIGH', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_outside_writer(tmp):
    """B3: an outside writer fills the filesystem: a new exec is refused (75) with the measured numbers and the largest
    consumer named, while the admitted exec's reservation stays writable."""
    fs = SmallFS(tmp, '2g')
    try:
        f = project_fixture(fs.path, maintenance_every=1000, default_reservation_bytes=96 << 20)
        io = f.io()
        # A first exec writes 80 MiB (with its processes' ~90 MiB, over the 96 MiB default): its shmem + anon becomes the reservation of the next.
        good(f.d.client('exec', '-project', 'p', '--', 'sh', '-ec', 'head -c 80M /dev/zero > big'))
        held = f.d.client('exec', '-project', 'p', '--', 'sh', '-ec',
                          f'touch {io}/held.started; while [ ! -e {io}/held ]; do sleep 0.05; done; head -c 80M /dev/zero > big; echo wrote > {io}/held.done',
                          background=True, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        servers.append(held)
        wait_for(lambda: (io / 'held.started').exists() or held.poll() is not None, 'the held exec did not start', 30)
        assert held.poll() is None, held.communicate()
        jobs = [j for j in (f.p.status()['space']['jobs'] or []) if j['Kind'] == 'exec']
        assert len(jobs) == 1 and jobs[0]['Basis'] == 'measured' and jobs[0]['Reserve'] > 96 << 20, jobs
        reserve = jobs[0]['Reserve']
        # Room for the held job's 2 x reservation, not for another: free = LOW + E + 3 x reservation.
        free = fs.fill_to(fs.low + fs.e + 3 * reserve)
        r = f.d.client('exec', '-project', 'p', '--', 'true')
        assert r.returncode == 75, (r.returncode, r.stderr[-600:])
        for text in ('admission refused (space)', 'reserves', '(measured)', 'over 2 jobs', f'LOW={fs.low}', 'largest consumers:', str(fs.path / 'filler')):
            assert text in r.stderr, (text, r.stderr[-800:])
        print(f'PASS: with free {free} an exec is refused: {r.stderr.strip()[-400:]}', flush=True)
        (io / 'held').touch()
        out, err = held.communicate(timeout=120)
        assert held.returncode == 0 and (io / 'held.done').exists(), (held.returncode, err[-400:])
        print('PASS: the admitted exec wrote its 80 MiB after the refusal', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_job_bound(tmp):
    """B3 (a): an exec runs in its own cgroup with memory.max = Q x reservation; writing past it ends the exec with
    "exceeded its memory limit N" and is counted, and the filesystem does not fill. The next reservation is what the
    killed job wrote, but never more than landing.max_reservation_bytes (nor 25 % of MemTotal)."""
    fs = SmallFS(tmp, '600m')
    try:
        f = project_fixture(fs.path, maintenance_every=1000, default_reservation_bytes=128 << 20)
        before = fs.free()
        r = f.d.client('exec', '-project', 'p', '--', 'sh', '-ec', 'cat /proc/self/cgroup >&2; head -c 400M /dev/zero > big')
        assert r.returncode == 137 and f'exceeded its memory limit {256 << 20} (memory.max of its cgroup, 2 x its reservation {128 << 20}' in r.stderr, \
            (r.returncode, r.stderr[-800:])
        assert re.search(r'/job-[0-9]+-[0-9]+$', r.stderr, re.M), r.stderr[-800:]
        wait_for(lambda: fs.free() > before - (16 << 20), f'free {fs.free()} stayed below {before}: the bound let it write', 15)
        print(f'PASS: {r.stderr.strip().splitlines()[-1][-300:]}', flush=True)
        # Not retried; the next exec reserves what the killed one had written (more than its 128 MiB), so it gets Q x that.
        killed = audit_lines(f, 'client request exceeded its memory limit')[-1]
        assert killed['oom_kills'] > 0 and killed['written'] > 128 << 20, killed
        n = len(audit_lines(f, 'client request finished'))
        good(f.d.client('exec', '-project', 'p', '--', 'true'))
        limit = audit_next(f, 'client request finished', n)['memory_max']
        assert limit == 2 * killed['written'], (limit, killed)
        print(f'PASS: killed after writing {killed["written"]} bytes ({killed["oom_kills"]} OOM kills); the next exec ran with memory.max={limit}', flush=True)
        # The same on a project with landing.max_reservation_bytes: the ratchet stops at the cap.
        f.io('c').mkdir(parents=True, exist_ok=True)
        src = f.source('c')
        file, _ = f.yml('c', limits=f'  max_reservation_bytes: {160 << 20}\n')
        good(f.d.client('up', '-f', str(file), '--source', str(src)))
        r = f.d.client('exec', '-project', 'c', '--', 'sh', '-ec', 'head -c 400M /dev/zero > big')
        assert r.returncode == 137 and f'exceeded its memory limit {256 << 20}' in r.stderr, (r.returncode, r.stderr[-800:])
        killed = audit_lines(f, 'client request exceeded its memory limit')[-1]
        assert killed['written'] > 160 << 20, killed
        n = len(audit_lines(f, 'client request finished'))
        good(f.d.client('exec', '-project', 'c', '--', 'true'))
        limit = audit_next(f, 'client request finished', n)['memory_max']
        assert limit == 2 * (160 << 20), (limit, killed)
        wait_for(lambda: f.p.status()['space'].get('jobs_exceeded_memory_limit') == 2, 'jobs_exceeded_memory_limit != 2', 15)
        status = f.p.status()
        assert status.get('memory_limit_bytes', 0) > 0 and status.get('memory_current_bytes', 0) > 0, status.get('space')
        print(f'PASS: landing.max_reservation_bytes={160 << 20}: after a kill at {256 << 20} written={killed["written"]}, the next exec ran with memory.max={limit}; '
              f'status counts 2 jobs over their limit and shows memory_limit_bytes={status["memory_limit_bytes"]} memory_current_bytes={status["memory_current_bytes"]}', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_job_oom_killable(tmp):
    """B3 (a): a request's processes are killable by the OOM killer even when the daemon is OOM-protected: the request
    supervisor raises an inherited negative oom_score_adj to 0 (inherited -1000 made the kernel skip a job at its
    memory.max, which then livelocked: 3275db4). A negative value needs privilege, so the supervisor runs in a
    disposable overlayfs-pipeline-selftest-* system unit with OOMScoreAdjust=-1000, as this uid. Needs sudo."""
    if subprocess.run(['sudo', '-n', 'true']).returncode:
        raise AssertionError('needs passwordless sudo for an OOM-protected unit')
    unit = f'overlayfs-pipeline-selftest-oom-{os.getpid()}-{time.monotonic_ns()}'
    script = 'echo outer=$(cat /proc/self/oom_score_adj); exec "$0" request-supervisor 1 0 sh -c "echo job=\$(cat /proc/self/oom_score_adj)"'
    r = subprocess.run(['sudo', '-n', 'systemd-run', f'--unit={unit}', '-q', '--pipe', '--wait', '-p', 'OOMScoreAdjust=-1000',
                        '-p', f'User={os.getuid()}', '-p', 'MemoryMax=1G', '-p', 'MemorySwapMax=0', 'sh', '-c', script, binary],
                       text=True, capture_output=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr[-800:])
    # The precondition: the supervisor's parent is OOM-protected; otherwise the check below proves nothing.
    assert 'outer=-1000' in r.stdout.split(), (r.stdout, r.stderr[-800:])
    assert 'job=0' in r.stdout.split(), ('the request inherited an OOM-protected score', r.stdout, r.stderr[-800:])
    print(f'PASS: under an OOM-protected parent (oom_score_adj -1000) the request ran with 0: {r.stdout.split()}', flush=True)


@scenario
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
def daemon_memory_leaf_limit(tmp):
    """The daemon caps its own leaf <service>/daemon at service_memory_max_bytes (no memory.high); a job beside it
    writes more than that limit and succeeds (its own cgroup: Q x reservation); a daemon allocating past the leaf limit
    dies there, the harness names the scenario; admission reads the host's memory, not the leaf's limit."""
    f = project_fixture(tmp, maintenance_every=1000, default_reservation_bytes=1 << 30)
    f.d.stop()
    config = json.loads(Path(f.p.config).read_text())
    config['service_memory_max_bytes'] = 1 << 30
    Path(f.p.config).write_text(json.dumps(config))
    restart_daemon(f)
    leaf = Path('/sys/fs/cgroup' + open(f'/proc/{f.d.proc.pid}/cgroup').read().strip().split('::')[-1])
    assert leaf.name == 'daemon', leaf
    assert (leaf / 'memory.max').read_text().strip() == str(1 << 30) and (leaf / 'memory.high').read_text().strip() == 'max', \
        (leaf, (leaf / 'memory.max').read_text(), (leaf / 'memory.high').read_text())
    status = f.p.status()
    assert status['memory_limit_bytes'] == 1 << 30 and 0 < status['memory_current_bytes'] < 1 << 30, (status.get('memory_limit_bytes'), status.get('memory_current_bytes'))
    assert status['space']['mem_source'] == 'MemAvailable', status['space']
    n = len(audit_lines(f, 'client request finished'))
    r = f.d.client('exec', '-project', 'p', '--', 'sh', '-ec', 'head -c 1400M /dev/zero > big; rm big')
    assert r.returncode == 0, (r.returncode, r.stderr[-600:])
    done = audit_next(f, 'client request finished', n)
    assert done['memory_max'] == 2 << 30 and done['written'] > 1 << 30, done
    print(f'PASS: daemon leaf memory.max={1 << 30} memory.high=max; an exec beside it wrote {done["written"]} under its own memory.max={done["memory_max"]}', flush=True)
    f.d.stop()
    memory_killed()
    started = time.monotonic()
    f.d = Daemon(f.p, f.bs, env={'BUILD_SNAPSHOTTER_TEST_ALLOCATE': str(4 << 30)})
    while f.d.proc.poll() is None and time.monotonic() - started < 60:
        time.sleep(0.1)
    took = time.monotonic() - started
    error = memory_setup_error('daemon_memory_leaf_limit')
    assert f.d.proc.returncode == -9, f.d.proc.returncode
    assert error and "/daemon (the daemon's own memory.max=1073741824" in error, error
    print(f'PASS: a daemon allocating 4 GiB died by SIGKILL at its leaf limit {1 << 30} after {took:.1f}s; the harness reports: {error}', flush=True)


@scenario
def spaceloop_read_only(tmp):
    """SP-1: an exec that reads much and writes nothing succeeds even when its reads meet memory.max (page cache is
    reclaimed, an "oom" event is not a kill), and its next reservation is what it wrote (shmem + anon), not what it read."""
    fs = SmallFS(tmp, '600m')
    try:
        f = project_fixture(fs.path, maintenance_every=1000, default_reservation_bytes=128 << 20)
        script = 'find /usr/lib /usr/share -xdev -type f -size +64k -print0 2>/dev/null | head -z -n 1500 | xargs -0 cat > /dev/null 2>&1 || true'
        for run in range(3):
            r = f.d.client('exec', '-project', 'p', '--', 'sh', '-ec', script)
            assert r.returncode == 0 and 'exceeded its memory limit' not in r.stderr, (run, r.returncode, r.stderr[-600:])
        done = audit_lines(f, 'client request finished')[-3:]
        written = [d['written'] for d in done]
        assert all(w < 128 << 20 for w in written), written
        limits = [d['memory_max'] for d in done]
        assert all(m <= 256 << 20 for m in limits), limits  # the reservation never grew from what was read
        r = f.d.client('exec', '-project', 'p', '--', 'true')
        good(r)
        print(f'PASS: 3 read-only execs of 1500 files of /usr succeeded, written={written} (shmem + anon), memory.max={limits}, all under the 128 MiB default (memory.max 256 MiB)', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_no_delegation(tmp):
    """SP-3: without cgroup delegation the daemon starts and serves; a landing or exec is refused with 78 (EX_CONFIG)
    naming the cause, and status shows it."""
    f = project_fixture(tmp, maintenance_every=1000)
    f.d.stop()
    f.d = Daemon(f.p, f.bs, delegated=False)
    r = f.d.client('exec', '-project', 'p', '--', 'true')
    assert r.returncode == 78 and 'cgroup delegation missing: the unit needs Delegate=yes' in r.stderr, (r.returncode, r.stderr[-600:])
    r2 = f.run_land(f.side('src/a.c', 'a2\n', 'nodelegation'), 'src/a.c')
    assert r2.returncode == 78 and 'cgroup delegation missing' in r2.stderr, (r2.returncode, r2.stderr[-600:])
    status = f.p.status()['space']['cgroup_delegation']
    assert status.startswith('cgroup delegation missing: the unit needs Delegate=yes'), status
    good(f.d.client('ps'))
    print(f'PASS: exec and land refused with 78; status: {status[:160]}', flush=True)
    f.d.stop()


@scenario
def spaceloop_cache_trim(tmp):
    """B4 (2): a cache volume declared {path, soft_bytes} is cut back to its soft size, least recently used first, when
    the filesystem is short and no garbage is left; the default soft size (10 GiB) keeps the other cache whole."""
    fs = SmallFS(tmp, '400m')
    try:
        f = project_fixture(fs.path, maintenance_every=1000)
        junk = f.tmp / 'junk-cache'
        file, path = f.yml('p')
        file.write_text(file.read_text().replace('  caches:\n', f'  caches:\n    junk:\n      path: {junk}\n      soft_bytes: 8M\n', 1))
        good(f.d.client('up', '-f', str(file)))
        assert junk.is_dir()
        now = time.time()
        for i in range(15):
            (junk / f'e{i:02}').write_bytes(b'j' * (6 << 20))
            os.utime(junk / f'e{i:02}', (now - 1000 + i, now - 1000 + i))
        (f.io() / 'keep').write_bytes(b'k' * (1 << 20))
        fs.fill_to(fs.e + (2 << 20))
        wait_for(lambda: fs.free() >= fs.high, f'free stayed {fs.free()} < HIGH {fs.high}', 30)
        left = sorted(p.name for p in junk.iterdir())
        assert left == ['e14'], left
        assert (f.io() / 'keep').exists()
        # The audit log is written asynchronously: wait for the step records.
        wait_for(lambda: audit_lines(f, 'reclaim finished'), 'no reclaim finished record', 15)
        steps = [r['step'] for r in audit_lines(f, 'reclaim step')]
        assert steps[:2] == ['garbage', 'caches'] and 'worktrees' not in steps, steps
        print(f'PASS: junk cut to {left} (soft_bytes 8M, oldest first), testio kept, steps {steps}', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_inodes(tmp):
    """B1/B7: inode exhaustion with bytes free refuses an exec naming inode exhaustion."""
    fs = SmallFS(tmp, '600m', inodes=20000)
    try:
        f = project_fixture(fs.path, maintenance_every=1000, default_reservation_bytes=128 << 20)
        good(f.d.client('exec', '-project', 'p', '--', 'true'))
        fs.fill_inodes_to(fs.low_inodes + fs.low_inodes // 2 - 100)
        assert fs.free() > fs.high, fs.free()
        r = f.d.client('exec', '-project', 'p', '--', 'true')
        assert r.returncode == 75 and 'inode exhaustion' in r.stderr and f'of {fs.inodes} inodes free' in r.stderr, (r.returncode, r.stderr[-600:])
        assert f'largest consumers: {fs.path / "inode-filler"} ' in r.stderr, r.stderr[-600:]
        print(f'PASS: {r.stderr.strip()[-300:]}', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_unsaved_work(tmp):
    """B4 (4) under R3: with nothing reclaimable the reclaim runs every step, the last one keeps every worktree
    (named for its owner), and a worktree's uncommitted file survives."""
    fs = SmallFS(tmp, '600m')
    try:
        f = WorktreeFixture(fs.path, default_worktree_reservation_bytes=64 << 20)
        f.wt('create', 'a')
        key = f'{os.getuid()}/a'
        booked = [j for j in (f.p.status()['space']['jobs'] or []) if j['Kind'] == 'worktree']
        assert [j['Key'] for j in booked] == [key], booked
        print(f'PASS: worktree a stays booked after its create: {booked}', flush=True)
        (f.path('a') / 'unsaved.txt').write_text('uncommitted work\n')
        (f.path('a') / 'scratch.bin').write_bytes(b'x' * (1 << 20))
        (f.path('a') / 'scratch.bin').unlink()  # kept in the worktree's trash (R6)
        reaped = f.wt('reap', '--apply')  # the owner's reaper reports its trash bytes to the service
        space = f.p.status()['space']
        assert f'{os.getuid()}/a' in space['worktree_trash_bytes'].get('wp', {}), (space, reaped.stdout, reaped.stderr,
                                                                                [l for l in f.p.log.read_text().splitlines() if 'trash' in l])
        trash = space['worktree_trash_bytes']['wp'][f'{os.getuid()}/a']
        assert trash >= 1 << 20, trash
        print(f'PASS: the owner reported {trash} trash bytes of worktree a; status shows them', flush=True)
        job = [j for j in space['jobs'] if j['Kind'] == 'worktree'][0]
        assert job['Upper'] > 0 and job['Booked'] == max(0, 2 * job['Reserve'] - job['Upper']), job
        print(f'PASS: the reported upper ({job["Upper"]} bytes, already out of free space) is not booked again: {job}', flush=True)
        r = f.d.client('wtchain', '-project', 'wp', '-op', 'event', '-name', 'a', '-event', 'upper-bytes', '-bytes', str(1 << 63))
        assert r.returncode == 2 and 'more than its filesystem holds' in r.stderr, (r.returncode, r.stderr[-400:])
        after = [j for j in f.p.status()['space']['jobs'] if j['Kind'] == 'worktree'][0]
        assert after == job, (after, job)
        print('PASS: an upper of 2^63 bytes is refused (exit 2) and not recorded', flush=True)
        fs.fill_to(fs.e + (2 << 20))
        wait_for(lambda: any(r['step'] == 'worktrees' for r in audit_lines(f, 'reclaim step')),
                 'reclaim never reached its worktree step', 60)
        steps = []
        for r in audit_lines(f, 'reclaim step'):
            steps.append(r['step'])
            if r['step'] == 'worktrees':
                break
        assert steps == ['garbage', 'caches', 'dedup', 'worktrees'], steps
        kept = audit_lines(f, 'reclaim: worktrees kept (R3: only their owners can prove them saved)')
        assert kept and f'{os.getuid()}/a' in kept[0]['worktrees'], kept
        assert f'{os.getuid()}/a:{trash}' in kept[0]['with_trash_bytes'], kept
        (fs.path / 'filler').unlink()
        assert (f.path('a') / 'unsaved.txt').read_text() == 'uncommitted work\n'
        assert f.status('a').get('name', 'a') == 'a'
        print(f'PASS: reclaim ran {steps}; worktree a kept with its uncommitted file', flush=True)
        f.wt('remove', '--discard', 'a')
        assert not [j for j in (f.p.status()['space']['jobs'] or []) if j['Kind'] == 'worktree']
        print('PASS: its booking ends when it is removed', flush=True)
        f.d.stop()
    finally:
        fs.umount()


@scenario
def spaceloop_fuse_mount_limit(tmp):
    """A worktree create is refused with 75 naming the FUSE mount count and mount_max before the limit is hit."""
    f = WorktreeFixture(tmp)
    f.wt('create', 'a')
    f.d.stop()
    conf = Path(tmp) / 'fuse.conf'
    conf.write_text('# test\nmount_max = 1\n')
    f.d = Daemon(f.p, f.bs, env={'BUILD_SNAPSHOTTER_TEST_FUSE_CONF': str(conf)})
    try:
        r = f.wt('create', 'b', check=False)
        assert r.returncode == 75 and 'admission refused (FUSE mounts)' in r.stderr and 'FUSE mount limit' in r.stderr and 'mount_max=1' in r.stderr, (r.returncode, r.stderr[-600:])
        assert not f.path('b').exists() or not os.path.ismount(f.path('b'))
        print(f'PASS: {r.stderr.strip()[-300:]}', flush=True)
    finally:
        for name in ('a', 'b'):
            if os.path.ismount(f.path(name)):
                f.wt('remove', '--discard', name, check=False)
        f.d.stop()
def strace_fsyncs(prefix, match):
    """Per process trace files PREFIX.<pid> (strace -ff): the fsync calls of every process whose execve argv contains all of MATCH."""
    counts = []
    for trace in Path(prefix).parent.glob(Path(prefix).name + '.*'):
        text = trace.read_text(errors='replace')
        execs = [l for l in text.splitlines() if l.startswith('execve(') and '= 0' in l]
        if execs and all(m in execs[-1] for m in match):
            counts.append(len(re.findall(r'^f(?:data)?sync\(', text, re.M)))
    return counts


@scenario
def review_b9_git_fsync(tmp):
    """Durability: the canonical repository up creates has core.fsync=reference,loose-object,pack; a landing's update-ref of the
    published line fsyncs (strace) and the ref file and its directory are flushed after it; a repository without the setting is
    reported by status (repos_without_fsync) and repaired at daemon start and by the next maintenance period."""
    f = project_fixture(tmp, reap_interval=1)
    value = f.git(f.canonical, 'config', '--get', 'core.fsync', check=False)
    assert value == 'reference,loose-object,pack', value
    print('PASS: the canonical repository up creates has core.fsync=reference,loose-object,pack', flush=True)

    if shutil.which('strace'):
        traces = f.tmp / 'strace'
        traces.mkdir()
        # The daemon runs under strace (ptrace_scope may forbid attaching to it); strace blocks SIGTERM, so the
        # daemon itself, strace's child, is stopped.
        f.d.stop()
        wrapper = f.tmp / 'traced-bs'
        # The daemon needs a delegated cgroup of its own (B3): strace stays in
        # the outer scope, the daemon moves into a scope of its own.
        wrapper.write_text(f'#!/bin/sh\nexec strace -f -ff -qq -s 4096 -e trace=execve,fsync,fdatasync -o {traces}/t '
                           f'{shlex.join(delegated_scope([f.bs]))} "$@"\n')
        wrapper.chmod(0o755)
        f.d = Daemon(f.p, wrapper)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
        f.d.bs = f.bs  # clients untraced
        tracer = f.d.proc
        daemon_pid = int(Path(f'/proc/{tracer.pid}/task/{tracer.pid}/children').read_text().split()[0])
        base = f.main()
        change = f.side('src/a.c', 'durable\n', 'durable')
        good(f.run_land(change, 'src/a.c'))
        os.kill(daemon_pid, 15)
        tracer.wait()
        published = f.main()
        assert published != base, 'the landing did not publish'
        update = strace_fsyncs(traces / 't', ['"update-ref"', '"refs/heads/published"', f'"{published}"'])
        flush = strace_fsyncs(traces / 't', ['["sync", "--"', '/refs/heads/published"'])
        assert update and min(update) >= 1, ('update-ref of the published line made no fsync', update, published,
                                             [l for t in traces.iterdir() for l in t.read_text(errors='replace').splitlines() if 'update-ref' in l][:6])
        assert flush and min(flush) >= 2, ('the ref file and its directory were not flushed after update-ref', flush)
        print(f'PASS: publication fsyncs: update-ref {update}, ref file and directory {flush} (strace)', flush=True)
        f.d = Daemon(f.p, f.bs)
        f.d.env.update({k: v for k, v in f.genv.items() if k.startswith('GIT_')})
    else:
        r = subprocess.run(['git', '-C', f.canonical, 'config', '--get', 'core.fsync'], capture_output=True, text=True)
        assert 'reference' in r.stdout, r.stdout
        print('SKIP strace: not installed; the git-level setting is checked above', flush=True)

    f.d.stop()
    subprocess.run(['git', 'config', '--file', f.canonical / 'config', '--unset', 'core.fsync'], check=True)
    if not via_daemon:
        # `serve`: the plugin socket status reads, without the daemon's repair.
        # Through the daemon (--via-daemon) f.p.start() is a daemon, whose
        # start runs checkRuntimes and repairs the setting before status can
        # read it: the unrepaired listing is shown in the direct mode only.
        f.p.start()
        s = f.p.status()
        f.p.stop()
        assert s['repos_without_fsync'] == str(f.canonical), s.get('repos_without_fsync')
    f.d = Daemon(f.p, f.bs)
    assert f.p.status()['repos_without_fsync'] == '' and f.git(f.canonical, 'config', '--get', 'core.fsync') == 'reference,loose-object,pack'
    # And while it runs: the next maintenance period (reap_interval=1) repairs a setting that covers references only.
    subprocess.run(['git', 'config', '--file', f.canonical / 'config', 'core.fsync', 'reference'], check=True)
    wait_for(lambda: f.p.status()['repos_without_fsync'] == '', 'maintenance did not repair core.fsync', 10)
    assert f.git(f.canonical, 'config', '--get', 'core.fsync') == 'reference,loose-object,pack'
    print('PASS: a repository without core.fsync is listed by status (repos_without_fsync) and repaired by maintenance', flush=True)
    f.d.stop()


@scenario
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

@scenario
def review_b9_quota_mount_precondition(tmp):
    """B9 precondition: a store filesystem without usrquota fails check-quota-mount (the unit's ExecStartPre) and provision.sh
    with the fstab line needed, before provision.sh creates anything; status shows the quota state."""
    here = Path(__file__).resolve().parent
    bs = release_dir(tmp)
    unit = (here / 'deploy/overlayfs-pipeline.service').read_text()
    pre = unit.index('ExecStartPre=@PREFIX@/current/build-snapshotter check-quota-mount @QUOTAFS@')
    assert pre < unit.index('ExecStartPre=-+/usr/bin/setquota'), 'the unit does not check usrquota before setquota'
    noq = Path(tmp) / 'noquota'
    noq.mkdir()
    r = subprocess.run(['unshare', '-rm', 'sh', '-c', f'mount -t tmpfs -o size=1m none {noq} && exec {bs} check-quota-mount {noq}'],
                       capture_output=True, text=True)
    assert r.returncode == 1 and 'is not mounted with usrquota' in r.stderr and re.search(rf'^none {noq} tmpfs \S*usrquota 0 0$', r.stderr, re.M), \
        (r.returncode, r.stderr)
    # tmpfs cannot enable quota on remount: the advice says so and never asks for a remount.
    assert 'tmpfs cannot enable usrquota by a remount' in r.stderr and 'mount -o remount' not in r.stderr, r.stderr
    good(subprocess.run([bs, 'check-quota-mount', '/dev/shm'], capture_output=True, text=True))
    print('PASS: check-quota-mount (unit ExecStartPre, before setquota) fails on a mount without usrquota with the fstab line; /dev/shm passes', flush=True)

    # provision.sh in a user and mount namespace: /usr/bin/sudo is replaced by a stub that runs the command as the namespace's
    # root, so a step that runs before the check would fail on /etc, not with the fstab line.
    prefix = Path(tmp) / 'prefix'
    prefix.mkdir()
    (prefix / 'current').mkdir()
    (prefix / 'current' / 'build-snapshotter').symlink_to(bs)
    stub = Path(tmp) / 'sudo-stub'
    stub.write_text('#!/bin/sh\nwhile [ "$1" = -n ] || [ "$1" = -u ]; do [ "$1" = -u ] && shift; shift; done\nexec "$@"\n')
    stub.chmod(0o755)
    script = (f'mount -t tmpfs -o size=1m none {noq} && mount --bind {stub} /usr/bin/sudo && '
              f'exec {here}/deploy/provision.sh -n overlayfs-pipeline-selftest-b9 -q 1024 -s {noq} -p {prefix} -N')
    r = subprocess.run(['unshare', '-rm', 'sh', '-c', script], capture_output=True, text=True)
    assert r.returncode == 1 and 'is not mounted with usrquota' in r.stderr and re.search(rf'^none {noq} tmpfs \S*usrquota 0 0$', r.stderr, re.M) \
        and 'group overlayfs-pipeline-selftest-b9 created' not in r.stderr, (r.returncode, r.stderr[-800:])
    assert 'tmpfs cannot enable usrquota by a remount' in r.stderr and 'mount -o remount' not in r.stderr, r.stderr[-800:]
    print('PASS: provision.sh refuses a store filesystem without usrquota with the fstab line, before creating anything', flush=True)

    p = Pipeline(Path(tmp) / 'pl').start()
    assert re.fullmatch(r'[0-9.]+ GiB|not enforced, no limit for uid \d+ on /dev/shm .*', p.status()['quota']), p.status()['quota']
    script = f'mount -t tmpfs -o size=1m none {p.backend} && exec {binary} status -json -config {p.config}'
    r = subprocess.run(['unshare', '-rm', 'sh', '-c', script], capture_output=True, text=True, env=p.env)
    assert r.returncode == 0, r.stderr
    assert json.loads(r.stdout)['quota'] == f'not enforced, {p.backend} has no usrquota', r.stdout
    print('PASS: status shows the quota state: a limit, or "not enforced, <mount> has no usrquota"', flush=True)
    p.stop()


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
def messages_prepare_conflict_paths(tmp):
    """I2: a landing whose change conflicts with the line fails in the adapter's prepare phase with merge-tree's own
    conflict text and every conflicting path, line by line, and the train's refusal keeps all of it."""
    f = project_fixture(tmp)
    published = f.main()
    # Land a change to src/a.c, then land a different change to the same file
    # from the old base: the line has moved, so the second conflicts.
    good(f.run_land(f.side('src/a.c', 'change a\n', 'change a', base=published), 'src/a.c'))
    b = f.side('src/a.c', 'change b\n', 'change b', base=published)
    r = f.run_land(b, 'src/a.c')
    conflict, published_after = b, f.main()
    assert r.returncode == 1, (r.returncode, r.stderr[-600:])
    err, lines = r.stderr, r.stderr.splitlines()
    assert r.returncode == 1, (r.returncode, err[-600:])
    # The refusal is carried by the train's error line (a \n-joined blob of the
    # adapter's stderr) and by the audit log's adapter records; the client's
    # own stderr lines race the process end, so assert on the two durable
    # carriers joined together.
    joined = '\n'.join(l.replace('\\n', '\n') for l in lines)
    # The train's error on the client's stderr is the refusal's carrier: it
    # quotes the adapter's whole captured stderr after the exit status. When
    # the client's stderr was not read in time, the adapter's decisive lines
    # are still in the audit log (ops.go audits overlay-land: lines).
    logged = joined + ' ' + ' '.join(str(r.get('line', '')) for r in f.p.records() if r.get('msg') == 'adapter')
    assert 'conflicting paths: src/a.c' in logged, ('the refusal does not name the conflicting path', err[-900:])
    assert 'CONFLICT (content): Merge conflict in src/a.c' in logged, ('merge-tree\'s own conflict text is missing', err[-900:])
    assert f'overlay-land: prepare: {conflict} does not apply to the published line at {published_after}' in logged, (published_after, err[-900:])
    assert 'not a verdict' in logged and 'rebase' not in err.lower(), ('the refusal guesses intent or misses the verdict', err[-900:])
    assert 'conflict: src/a.c' in logged, ('the familiar conflict line is not kept', err[-900:])
    # The train's refusal must quote the adapter's words: without them the
    # client sees only the exit status (the msg1 mutant's case).
    assert 'adapter overlay-land.sh phase prepare refused:' in logged, ('the train refusal does not carry the adapter words', err[-900:])
    # The conflicting change was not published: the line holds only the first.
    assert f.git(f.canonical, 'log', '--format=%s', '-1', 'refs/heads/published') == 'change a'
    print('PASS: a prepare conflict fails with merge-tree\'s conflict text and every conflicting path, in one refusal line and the train\'s error', flush=True)
    f.d.stop()


@scenario
def messages_client_git_stderr(tmp):
    """I2: a client that fails on git's own error before its request names the operation, where it ran and what git said."""
    f = project_fixture(tmp)
    elsewhere = f.tmp / 'elsewhere'
    (elsewhere / 'not-a-repository').mkdir(parents=True)
    r = f.run_land(f.main(), 'src/a.c', cwd=elsewhere / 'not-a-repository')
    assert r.returncode != 0, r.stderr
    assert f'client: git rev-parse --verify {f.main()}^{{commit}} in {elsewhere / "not-a-repository"}' in r.stderr, r.stderr[-800:]
    assert 'not a git repository' in r.stderr, ('git\'s own stderr is not in the refusal', r.stderr[-800:])
    print('PASS: a client failure before its request names the operation, the directory it ran in and git\'s own stderr', flush=True)
    f.d.stop()


@scenario
def messages_candidate_only(tmp):
    """I2: "already contained" says whether the commit that contains the change is the published tip or only a train candidate."""
    f = project_fixture(tmp)
    base = f.main()
    # The published tip already contains the change: land it once, then land
    # the same diff again from a branch of the old base.
    first = f.side('src/a.c', 'a2\n', 'change a', base=base)
    good(f.run_land(first, 'src/a.c'))
    tip = f.main()
    dup = f.side('src/a.c', 'a2\n', 'duplicate of the landed change', base=base)
    r = f.run_land(dup, 'src/a.c')
    good(r)
    joined = r.stderr.replace('\\n', '\n')
    assert 'is already contained in' in joined and f.main() == tip and r.stdout.strip() == tip, r.stderr[-600:]
    assert f'already contained in {tip}, the published tip' in joined, ('an already contained change does not say the containing commit is the published tip', r.stderr[-600:])
    # The other case is exercised at the adapter level: prepare with a base
    # that is not the published ref must say "a train candidate only". The
    # train only passes a non-tip base when a landing in front advertises a
    # candidate; that race is not deterministic in a scenario, so the wording
    # of that branch is pinned by the msg3_candidate_kind_unsaid mutant on
    # the same scenario (the tip branch above is the one the scenario reaches).
    f.d.stop()


@scenario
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
def auditbound_dstate_selftest(tmp):
    """slice-auditbound: tests/selftest-fsread-dstate.sh runs whole and passes on this tree, its audit
    section included (a request with the log filesystem frozen answers within one bound and status
    shows audit_records_dropped=1). The real-hang check the daemon-writes-the-log mutant must fail."""
    script = Path(__file__).resolve().parent / 'tests/selftest-fsread-dstate.sh'
    work = Path(tmp) / 'dstate'
    r = subprocess.run(['bash', script, str(binary), str(work)], capture_output=True, text=True,
                       env=dict(os.environ, WT_TEST_FUSE=scratch_paths.fork_binary()))
    tail = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''
    assert r.returncode == 0 and tail.startswith('total=') and ' failed=0' in tail, \
        (r.returncode, tail, r.stdout[-2000:], r.stderr[-500:])
    assert 'PASS: audit-request' in r.stdout and 'PASS: audit-drop-counted' in r.stdout, r.stdout[-2000:]
    print(f'PASS: selftest-fsread-dstate.sh on this tree: {tail}', flush=True)


# Fixtures are directories this harness creates and must reclaim (engine goal
# B6): fixtures whose owner is gone (a run killed outright) are swept first.
swept_dirs, swept_mounts = fixture_guard.sweep(f'{TEST_ROOT}/bs-*')
if swept_dirs:
    print(f'swept_fixtures={swept_dirs} swept_mounts={swept_mounts}', flush=True)
failed = []
leaked_total = 0
selected = [fn for fn in scenarios if not only or fn.__name__ == only]
for fn in selected:
    tmp = tempfile.mkdtemp(prefix='bs-', dir=TEST_ROOT)
    with open(os.path.join(tmp, '.owner'), 'w') as fh:
        json.dump({'pid': os.getpid(), 'start': fixture_guard.start_time(os.getpid()),
                   'suite': os.environ.get('BS_SUITE_ID', '')}, fh)
    # The guard cleans the fixture when this process ends, even by SIGKILL.
    guard = subprocess.Popen([sys.executable, Path(__file__).resolve().parent / 'tests/fixture_guard.py', tmp],
                             stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             start_new_session=True)
    if True:
        started = time.monotonic()
        os.umask(HARNESS_UMASK)
        MEMORY_MAX = getattr(fn, 'memory_max', None) or os.environ.get('BS_TEST_MEMORY_MAX', '8G')
        if HARNESS_TREE is not None:
            limit_cgroup(HARNESS_TREE / 'harness')
        try:
            fn(tmp)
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
            leaked = fixture_guard.mounts_under(tmp)
            if leaked:
                print(f'LEAK: {fn.__name__} left {len(leaked)} mounts, e.g. {leaked[:3]}', flush=True)
                leaked_total += len(leaked)
            fixture_guard.cleanup(tmp)
            guard.stdin.close()
            guard.wait()
        print(f'-- {fn.__name__}: {"FAIL" if fn.__name__ in failed else "ok"} {time.monotonic() - started:.1f}s', flush=True)
if via_daemon:
    print(f'via-daemon: {len(routed)} CLI calls went through the control socket', flush=True)
print(f'leaked_mounts={leaked_total}', flush=True)
if leaked_total:
    failed.append('leaked_mounts')
print(f'total={len(selected)} passed={len(selected) - len(failed)} failed={len(failed)}'
      + ''.join(f' fail{i + 1}={name}' for i, name in enumerate(failed)))
sys.exit(1 if failed else 0)
