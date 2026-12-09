#!/usr/bin/env python3
"""worktree.py -- worktree mode of overlayfs-pipeline (taken over from overlay-worktree's `wt`).

Each worktree is a fuse-overlayfs mount that the CLIENT makes as itself.  Its
lower is a chain of source layers the SERVICE owns: a flat base (export of a
commit of the project's canonical repository) plus delta layers (changed files,
`.wh.<name>` whiteouts, `.wh..wh..opq` for replaced directories), each verified
against `git ls-tree` before it is marked complete.  The upper layer is the
caller's own; the mount squashes every owner to the caller
(squash_to_uid/gid), because a service-owned 0644 lower refuses writes with
EACCES otherwise (measured 2026-12-04 22:22).

Two sides, one file (installed next to build-snapshotter):

  worktree.py service OP ...  run by `build-snapshotter wtchain` as the service,
                              settings in WTP_* (worktree.go)
  worktree.py client CMD ...  run by `build-snapshotter worktree` as the caller

Client commands (`build-snapshotter worktree ...`):
  create NAME [--base REV]     new worktree at REV (default: the published tip)
  remove NAME [--discard]      unmount, unregister, delete the upper layer (--discard: park it
                               under <uppers>/.discarded for worktree.discard_hours)
  undelete NAME [PATH...] [--orphan O]   restore removed files from the trash (or orphan O)
  undelete NAME --discarded [TIMESTAMP]  re-create a discarded worktree (ls prints the timestamps;
                               default the newest)
  ls                           every worktree of the caller with state and size
  status [NAME]                health: mount, lowers, registration, lock
  recover [NAME]               remount worktrees whose FUSE daemon died
  trash NAME --empty           delete NAME's trash (audited, refused while held): the
                               way out when a removal is refused because the trash is
                               full (trash_max; nothing is evicted automatically)
  verify                       verify the service's layers and every worktree
  adopt NAME [--folder ID] [--branch REF]...
                               convert worktree NAME into an agent folder (`folder adopt`): its
                               upper, HEAD, branch, index, stash and submodule HEADs go to the
                               service; the old worktree retires (upper parked under
                               <uppers>/.adopted)
  import PATH|--all [--dry-run] [--jobs N] [--wt-config CFG] [--base REV]
                               take over worktrees made by overlay-worktree's wt
                               at the same path, with their work in progress

Client options: --project P (or $OVERLAYFS_PIPELINE_PROJECT), --repo DIR (the
user's repository; default: the one around the current directory), --uppers
DIR (default <root>/.overlayfs-pipeline-wt-<uid>/<project>), --fuse BINARY
(default: fuse-overlayfs from PATH; it must pass the rename/unlink self-test).
"""
import argparse
import base64
import collections
import concurrent.futures
import datetime
import errno
import fcntl
import glob
import hashlib
import json
import os
import re
import select
import signal
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import time

import worktree_holders  # installed next to this script

NAME_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}')  # always fullmatch: '$' matches before a final newline
# `git worktree lock` makes `git worktree remove --force` (single force) and
# `git worktree prune` refuse the worktree.  Without it an agent's
# `git worktree remove --force` deletes every file of the merged view through
# the mount (whiteouts in the upper), deletes the registration, then fails on
# the busy mountpoint -- the 2026-12-03 22:38 w5-ut-3 / w5-ut-3b orphans.
LOCK_REASON = 'overlay worktree managed by overlayfs-pipeline: remove it with `build-snapshotter worktree remove <name>`'
# Compaction (measured basis: ~/scratch/overlayfs-pipeline/deltaexp, no cost
# up to depth 32): a new flat base once a chain is this deep, or once its
# deltas exceed this fraction of the base.
MAX_DEPTH = 32
MAX_DELTA_FRACTION = 0.05
OPAQUE = '.wh..wh..opq'
# R8: a worktree's shadow (its non-ignored changes and index as git objects in
# the project's service-private repository, Chain.private_repo()) and the per-uid
# directory where the client stages it.
SHADOW_REF = 'refs/overlayfs-pipeline/shadow/'
SHADOW_TRIES = 5
SHADOW_GIT_ENV = dict(os.environ, GIT_AUTHOR_NAME='overlayfs-pipeline', GIT_AUTHOR_EMAIL='overlayfs-pipeline@localhost',
                      GIT_COMMITTER_NAME='overlayfs-pipeline', GIT_COMMITTER_EMAIL='overlayfs-pipeline@localhost')
SHADOW_NOT_COVERED = 'ignored files (e.g. .env) are not in the shadow; build outputs are rebuildable and not kept'


def shadow_root(root, uid, project):
    return os.path.join(root, f'.overlayfs-pipeline-shadow-{uid}', project)


def openat2_beneath(dirfd, path, flags):
    """openat2(2) of PATH relative to DIRFD (None: PATH is absolute, resolved
    from /) with RESOLVE_NO_SYMLINKS, and RESOLVE_BENEATH for a relative
    PATH: no symlink component, no '..' out of DIRFD, no absolute path."""
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)

    class OpenHow(ctypes.Structure):
        _fields_ = [('flags', ctypes.c_uint64), ('mode', ctypes.c_uint64), ('resolve', ctypes.c_uint64)]
    resolve = 0x04 | (0 if dirfd is None else 0x08)  # RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH
    how = OpenHow(flags, 0, resolve)
    fd = libc.syscall(437, -100 if dirfd is None else dirfd, os.fsencode(path), ctypes.byref(how),
                      ctypes.sizeof(how))  # SYS_openat2, AT_FDCWD
    if fd < 0:
        e = ctypes.get_errno()
        raise OSError(e, f'openat2 {path}: {os.strerror(e)} (no symlink component, nothing outside its directory)')
    return fd


def shadow_ref(uid, name):
    """One namespace per uid: two users' worktrees of one name never share a ref."""
    return f'{SHADOW_REF}{uid}/{name}'


# Every file and directory of a layer carries the committer time of the
# layer's own commit (as `git archive` does for an export): an import may then
# serve a file from the chain only if that time is not older than the file's
# mtime in the old view; otherwise the file stays in the upper with its mtime.
# Extended attributes that are a layer implementation's own bookkeeping.
XATTR_PRIVATE = ('user.fuseoverlayfs.', 'trusted.overlay.', 'user.overlay.', 'security.')
# FUSE worker threads per worktree mount (fuse-overlayfs defaults to one per
# CPU: 91 threads and 96 descriptors per mount on an 88-CPU host).
# B6 caps: the caller's audit log (one rotation kept) and each mount's
# fuse.log (its last half kept in fuse.log.1).
AUDIT_MAX_BYTES = int(os.environ.get('OVERLAYFS_PIPELINE_AUDIT_MAX_BYTES') or 8 << 20)
FUSE_LOG_MAX_BYTES = int(os.environ.get('OVERLAYFS_PIPELINE_FUSE_LOG_MAX_BYTES') or 4 << 20)
FUSE_THREADS = int(os.environ.get('OVERLAYFS_PIPELINE_FUSE_THREADS', '4'))
# The default FUSE binary is the fork install.sh builds (the submodule's
# recorded commit); a distro fuse-overlayfs lacks lockfile= and fails the
# self-test (rehearsal B5). Run from a release (PREFIX/releases/<commit>/
# worktree.py): PREFIX/fuse-overlayfs-<fork12> of the fork commit the release
# records (bin/FORK_COMMIT), a path that outlives activations and rollbacks,
# also to a release without bin/. Run from elsewhere (a checkout): USER_FUSE,
# which `install.sh --user-fuse` installs.
USER_FUSE = os.path.join(os.environ.get('XDG_DATA_HOME') or os.path.expanduser('~/.local/share'),
                         'overlayfs-pipeline', 'bin', 'fuse-overlayfs')


def default_fuse(script=__file__):
    release = os.path.dirname(os.path.realpath(script))
    if os.path.basename(os.path.dirname(release)) != 'releases':
        return USER_FUSE
    commit = fuse_commit(os.path.join(release, 'bin', 'fuse-overlayfs'))
    if not commit:
        # A release without the commit record: its own copy.
        return os.path.join(release, 'bin', 'fuse-overlayfs')
    return os.path.join(os.path.dirname(os.path.dirname(release)), f'fuse-overlayfs-{commit[:12]}')


def fuse_commit(exe):
    """The fork commit a FUSE binary was built from (FORK_COMMIT beside it,
    written by install.sh), None for a binary without one."""
    try:
        with open(os.path.join(os.path.dirname(os.path.realpath(exe)), 'FORK_COMMIT')) as f:
            return f.read().strip() or None
    except OSError:
        return None


def same_fuse(pid, exe):
    """Whether the FUSE daemon PID runs the build EXE: the content behind
    /proc/PID/exe against EXE's. A daemon whose binary was replaced or removed
    (/proc/PID/exe ends in " (deleted)") runs another build, even when a file
    of the same path or the same recorded commit exists now."""
    try:
        if os.readlink(f'/proc/{pid}/exe').endswith(' (deleted)'):
            return False
        digests = []
        for path in (f'/proc/{pid}/exe', exe):
            with open(path, 'rb') as f:
                digests.append(hashlib.file_digest(f, 'sha256').digest())
        return digests[0] == digests[1]
    except OSError:
        return False


def read_loss_times(path):
    """R7: the times of the service's store-loss journal (state/store-losses.jsonl,
    one JSON record per line, oldest first); [] when there is none. A torn
    line is skipped."""
    if not path:
        return []
    try:
        lines = open(path).read().splitlines()
    except FileNotFoundError:
        return []
    out = []
    for line in lines:
        try:
            out.append(json.loads(line)['time'])
        except (ValueError, KeyError, TypeError):
            continue
    return out

class WtError(Exception):
    """A refusal or failure with a message that names the cause."""


class Refusal(WtError):
    """Refused for now (exit 75): quota, a held worktree."""


# Parts of entry names the client makes next to a worktree's upper
# (<name>.orphan-*, <name>.reaping-PID, <name>.reaping.json, .<name>.lock,
# <name>.reaping-PID.view) and the service's <name>.rechain registration: a worktree
# name containing one is mistaken for that entry (red-team finding 7).
RESERVED_NAME_PARTS = ('.orphan-', '.reaping', '.rechain')
RESERVED_NAME_SUFFIXES = ('.json',)  # .lock, '..' and a trailing '.': git check-ref-format


def name_problem(name, _seen={}):
    """Why NAME cannot name a worktree, or None. Every path and ref built from
    a name (wt path, upper, lock, lost/ refs, the branch and refs/worktree/
    of the worktree) relies on this check."""
    if not isinstance(name, str):
        return 'not a string'
    if name in _seen:
        return _seen[name]
    why = None
    if not NAME_RE.fullmatch(name):
        why = 'use [A-Za-z0-9._-], at most 64 characters, starting with a letter or digit'
    elif any(p in name for p in RESERVED_NAME_PARTS):
        why = f'it contains {next(p for p in RESERVED_NAME_PARTS if p in name)!r}, reserved for the reaper\'s own entries'
    elif name.endswith(RESERVED_NAME_SUFFIXES):
        why = f'it ends with {"." + name.rsplit(".", 1)[1]!r}, reserved for journal files'
    else:
        for ref in (f'refs/heads/{name}', f'refs/worktree/{name}'):
            if subprocess.run(['git', 'check-ref-format', ref], capture_output=True).returncode != 0:
                why = f'`git check-ref-format {ref}` rejects it'
                break
    _seen[name] = why
    return why


def lost_ref_dir(name):
    """refs/overlayfs-pipeline/lost/<component>: the name itself when it is
    valid; for a legacy name the rules refuse (removed with --legacy-name),
    the first 12 hex of its sha256, which check-ref-format always accepts, so
    the update-ref that keeps its commits cannot fail after the unlock."""
    part = name if name_problem(name) is None else hashlib.sha256(name.encode()).hexdigest()[:12]
    return f'refs/overlayfs-pipeline/lost/{part}'


def check_name(name):
    why = name_problem(name)
    if why:
        raise WtError(f'invalid worktree name {name!r}: {why}')
    engine_ref_base(name)  # its git state gets engine refs (gitstate): refuse a name they cannot carry
    return name


# How long the client waits for one build-snapshotter child (H9/H10 of the
# slice-hygiene3 review): the daemon answers within its own bounds, so a child
# that has not ended by then is stuck (a hung filesystem, a stuck daemon).
BS_WAIT_S = float(os.environ.get('OVERLAYFS_PIPELINE_BS_WAIT_S') or 600)


def run_bs(cmd, input=b'', text=False):
    """Run one build-snapshotter child CMD and wait for it at most BS_WAIT_S.
    Past the bound the child is killed and not waited for (a process stuck in
    the kernel dies only when its I/O returns): what it wrote so far is
    returned with exit 75 and the reason appended to its stderr."""
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        out, err = p.communicate(input, timeout=BS_WAIT_S)
        code = p.returncode
    except subprocess.TimeoutExpired as e:
        p.kill()
        out, err, code = e.stdout or b'', e.stderr or b'', 75
        err += (f'\nworktree: {cmd[0]} {" ".join(cmd[1:3])} did not end within {BS_WAIT_S:g} s '
                f'(OVERLAYFS_PIPELINE_BS_WAIT_S); killed pid {p.pid} and stopped waiting for it\n').encode()
        for f in (p.stdin, p.stdout, p.stderr):
            try:
                f.close()
            except OSError:
                pass
        p.returncode = code  # not reaped: Popen must not wait for it later
    if text:
        out, err = out.decode(errors='replace'), err.decode(errors='replace')
    return subprocess.CompletedProcess(cmd, code, out, err)


def dir_name_alias(name, name_format):
    """`worktree remove|recover|ls` accept the directory name (the project's
    worktree name format, e.g. w-NAME-src) as an alias of the worktree NAME:
    the NAME it names, or None when NAME is not such a directory name."""
    if '{name}' not in name_format:
        return None
    pre, post = name_format.split('{name}', 1)
    if len(name) > len(pre) + len(post) and name.startswith(pre) and name.endswith(post):
        return name[len(pre):len(name) - len(post)]
    return None


def run_git(repo, *args, check=True, input=None, env=None):
    p = subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True, input=input, env=env)
    if check and p.returncode:
        raise WtError(f'git -C {repo} {" ".join(args)} failed ({p.returncode}): {p.stderr.strip()}')
    return p.stdout


# Engine-owned git state of a worktree (red team #8): the registration's HEAD,
# its branch, refs/worktree/* and its HEAD reflog live in
# <repo>/.git/worktrees/<id>, which any agent can delete. The service keeps
# them, append-only, in its private repository (WTP_PRIVATE_REPO, never the
# canonical one): every changed state is a new commit
#   refs/overlayfs-pipeline/worktrees/<name>/states/<seq, 12 digits>
# whose parents are the recorded commits (so they stay reachable) and whose
# message is the state as JSON. A client can add states, never delete or move
# one; only the service's size cap drops the oldest (audited). A name
# component may never be one of ENGINE_LEAVES nor start with '.', so the refs
# of `a` and of `a/b` never overlap.
ENGINE_REFS = 'refs/overlayfs-pipeline/worktrees'
ENGINE_LEAVES = ('HEAD', 'branch', 'refs', 'states')
# Entries of the HEAD reflog kept per state (newest).
ENGINE_REFLOG_MAX = 200
# `worktree ls` health of a worktree whose registration `worktree restore` rebuilt.
RESTORED = 'restored-from-engine-refs'
# Directories next to an upper that carry a worktree's name plus a marker
# (reaper, import, rechain, lock files): a name containing one is reserved.
RESERVED_INFIXES = ('.reaping-', '.orphan-', '.unimported-')
RESERVED_SUFFIXES = ('.reaping.json', '.rechain', '.view', '.verify', '.frozen', '.final', '.lock', '.damaged')
OID_RE = re.compile(r'^(?:[0-9a-f]{40}|[0-9a-f]{64})$')


def engine_ref_base(name):
    """refs/overlayfs-pipeline/worktrees/<name>, or WtError when NAME could be
    confused with another worktree's refs or with the engine's own entries."""
    why = None
    if not isinstance(name, str) or not name:
        why = 'empty'
    elif any(not c or c.startswith('.') or c in ENGINE_LEAVES for c in name.split('/')):
        why = f'a component is empty, starts with "." or is one of {"/".join(ENGINE_LEAVES)}'
    elif any(m in name for m in RESERVED_INFIXES) or name.endswith(RESERVED_SUFFIXES):
        why = f'it carries a reserved marker ({", ".join(RESERVED_INFIXES + RESERVED_SUFFIXES)})'
    elif subprocess.run(['git', 'check-ref-format', f'{ENGINE_REFS}/{name}/HEAD'], capture_output=True).returncode:
        why = 'it is not a valid git ref name component (git check-ref-format)'
    if why:
        raise WtError(f'worktree name {name!r} refused for engine refs: {why}')
    return f'{ENGINE_REFS}/{name}'


def engine_states(gitdir, name, limit=0):
    """NAME's states in GITDIR, newest first: dicts with seq, ref, commit and
    the JSON of the commit message (refs, reflog, admin, uid, time). An entry
    whose message does not parse or carries no valid HEAD is skipped (the
    newest VALID state wins)."""
    base = engine_ref_base(name)
    out = subprocess.run(['git', '-c', f'safe.directory={gitdir}', '--git-dir', gitdir, 'for-each-ref', '--sort=-refname',
                          '--format=%(refname) %(objectname)', f'{base}/states/'], capture_output=True, text=True)
    if out.returncode:
        raise WtError(f'reading the engine states of {name} in {gitdir} failed: {out.stderr.strip()}')
    states = []
    for line in out.stdout.splitlines():
        ref, commit = line.split()
        seq = ref.rsplit('/', 1)[1]
        if ref != f'{base}/states/{seq}' or not seq.isdigit():
            continue
        msg = subprocess.run(['git', '-c', f'safe.directory={gitdir}', '--git-dir', gitdir, 'log', '-1', '--format=%B', commit],
                             capture_output=True, text=True).stdout
        try:
            st = json.loads(msg)
            refs = st['refs']
            ok = isinstance(refs, dict) and OID_RE.match(refs.get('HEAD', '')) and \
                all(engine_leaf_ok(k) and OID_RE.match(v) for k, v in refs.items())
        except (ValueError, KeyError, TypeError, AttributeError):
            ok = False
        if not ok:
            continue
        st.update(seq=int(seq), ref=ref, commit=commit)
        states.append(st)
        if limit and len(states) >= limit:
            break
    return states


def read_engine_refs(gitdir, name):
    """{leaf: oid} of NAME's newest valid state in GITDIR (leaf: HEAD,
    branch/refs/heads/..., refs/worktree/...); {} without one."""
    st = engine_states(gitdir, name, limit=1)
    return dict(st[0]['refs']) if st else {}


def engine_leaf_ok(leaf):
    return leaf == 'HEAD' or (leaf.startswith('branch/refs/heads/') and len(leaf) > 18) or \
        (leaf.startswith('refs/worktree/') and len(leaf) > 14)


def service_lock_base(layers, uid, name):
    """The lockfile base PATH of worktree NAME of UID's own mount (fork
    option lockfile=: the daemon holds PATH.alive for its life and PATH.busy
    while any handle is open): the one service-owned location,
    <layers>/locks/<uid>-<name>.lock, made by the service at registration
    (Chain.lockfile, slice holders); gitstate's lock checks read it here."""
    return os.path.join(layers, 'locks', f'{uid}-{name}.lock')

def open_lockfile(path, create=False, mode=0o644):
    """An fd of the regular file PATH, never blocking (O_NONBLOCK: a FIFO in
    its place returns at once) and never following a symlink; None when it
    does not exist; WtError when it is anything but a regular file."""
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
    if create:
        flags = os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
    try:
        fd = os.open(path, flags, mode)
    except FileNotFoundError:
        return None
    except OSError as e:
        raise WtError(f'lockfile {path}: {e.strerror}')
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise WtError(f'lockfile {path} is not a regular file')
    return fd


def mounted_anywhere(mountpoint):
    """Pids whose mount table (any namespace this process can read) lists
    MOUNTPOINT; 0 stands for this process's own table."""
    seen, found = set(), []
    for pid in ['self'] + list(filter(str.isdigit, os.listdir('/proc'))):
        try:
            with open(f'/proc/{pid}/mountinfo') as f:
                text = f.read()
        except OSError:
            continue
        key = hashlib.sha1(text.encode()).hexdigest()
        if key in seen:
            continue
        seen.add(key)
        if any(l.split()[4] == mountpoint for l in text.splitlines()):
            found.append(0 if pid == 'self' else int(pid))
    return found


def mount_lock_held(base, mountpoint):
    """Whether a FUSE daemon may still serve MOUNTPOINT: BASE.alive is held
    (the daemon holds it until it exits, a crash included; across uids and
    mount namespaces), or, when that lockfile is missing or not a regular
    file, whenever any mount table this process can read lists the
    mountpoint. Never blocks."""
    try:
        fd = open_lockfile(base + '.alive')
    except WtError:
        fd = None
    if fd is None:
        return bool(mounted_anywhere(mountpoint))
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        return False
    except BlockingIOError:
        return True
    finally:
        os.close(fd)


def fuse_mounts_of(paths):
    """pids of fuse-overlayfs daemons whose command line names any of PATHS
    (or a path below one) and whose mountpoint is still in their own mount
    table: a lazily detached mount is gone from it at once."""
    found = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = [a.decode(errors='replace') for a in open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0') if a]
            if len(cmd) < 2 or not os.path.basename(cmd[0]).startswith('fuse-overlayfs'):
                continue
            words = re.split(r'[,:=]', ' '.join(cmd[1:])) + cmd[1:]
            if not any(w == p or w.startswith(p + '/') for w in words for p in paths):
                continue
            with open(f'/proc/{pid}/mountinfo') as f:
                if any(l.split()[4] == cmd[-1] for l in f):
                    found.append(int(pid))
        except (OSError, IndexError):
            continue
    return found


# The points where a store operation (layer build, dedup, gc) can be killed
# with WTP_TEST_KILL_AT=<point>[:<n>] (SIGKILL at the n-th pass, default 1).
# None of these operations is journaled: each is idempotent on rerun (R4 in
# REPORT.md), and the test review_store_kill_points kills at every exported
# point and checks the rerun ends complete with nothing left over.

# R4 for the client lifecycle: the points where a worktree operation can be
# killed with WT_TEST_KILL_AT=<point>.  Each operation writes its record
# (uppers/<name>.<op>.json, or the import journal) before its first
# destructive step, and Client.settle -- run first by every mount-watcher and
# reaper pass, and by create/remove of the same name -- finishes or undoes
# it.  Exported by `build-snapshotter journal-points` (family client-*); the
# scenario review_r4_client_kill_points kills at every one of them.
CLIENT_KILL_POINTS = {
    'create': ('create-journaled', 'create-ensured', 'create-registered', 'create-mounted', 'create-meta'),
    'remove': ('remove-journaled', 'remove-unmounted', 'remove-pruned', 'remove-upper-gone', 'remove-unregistered'),
    'rechain': ('rechain-journaled', 'rechain-reserved', 'rechain-remounted', 'rechain-switched'),
    'rollback': ('rollback-legacy-mounted', 'rollback-upper-gone'),
    'commit': ('commit-lower-kept', 'commit-meta-moved'),
    'unimport': ('unimport-kept',),
    'reclaim': ('reclaim-marked', 'reclaim-partial'),
    'reap': ('reaping-view',),
    'undelete': ('undelete-journaled', 'undelete-partial', 'undelete-written'),
    'trash': ('trash-expiring',),
    # Inside settle itself (a pass killed while it recovers); settle's
    # completion of a remove passes the remove-* points of finish_remove.
    'settle': ('create-undo-pruned', 'create-undo-unregistered', 'rechain-settle-switched', 'rechain-settle-released'),
    'orphan-discard': ('orphan-discard-marked', 'orphan-discard-deleted'),
    'fuse-selftest': ('fuse-selftest-mounted',),
    'stray': ('stray-moved',),
    'recover': ('recover-unregistered', 'recover-ensured'),
    'restore': ('restore-journaled', 'restore-created', 'restore-partial'),
    'engine-restore': ('engine-restore-journaled', 'engine-restore-aside', 'engine-restore-written'),
    # folder adopt (Client.adopt_locked, adopt_finish); settle_adopt ends it from the service's answer.
    'adopt': ('adopt-journaled', 'adopt-detached', 'adopt-sent', 'adopt-unregistered', 'adopt-parked'),
}


def kill_at(point):
    """Test hook: SIGKILL this process at POINT (CLIENT_KILL_POINTS)."""
    if os.environ.get('WT_TEST_KILL_AT') == point:
        os.kill(os.getpid(), 9)


def proc_start(pid):
    """Start time of process PID (clock ticks since boot), or None if gone."""
    try:
        with open(f'/proc/{pid}/stat') as f:
            return int(f.read().rsplit(')', 1)[1].split()[19])
    except (OSError, IndexError, ValueError):
        return None


def proc_cmdline(pid):
    """Command line of process PID as a list, or None if gone."""
    try:
        with open(f'/proc/{pid}/cmdline', 'rb') as f:
            return [a.decode(errors='replace') for a in f.read().split(b'\0') if a]
    except OSError:
        return None


def fsync_dir(path):
    d = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(d)
    finally:
        os.close(d)


class Reserve:
    """The engine's budget E on one filesystem (ENGINE-GOALS B4, B7): a
    directory of SPARES files, each preallocated to SPARE_BYTES (fallocate)
    while space exists. A journal or state file the engine needs for cleanup
    is written by taking a spare (rename, no new inode), writing into its
    already allocated pages (no new block) and truncating it to its length, so
    it is written even at 0 bytes and 0 inodes free. The pool is refilled
    after each use, best effort (a full filesystem leaves it short until the
    cleanup frees space). The audit-drop counter lives here as well, in a
    preallocated file rewritten in place. Not exclusive capacity: an outside
    writer can take the blocks a refill would have used."""
    SPARES = 4
    SPARE_BYTES = 64 << 10
    COUNTER = 'audit-dropped'

    def __init__(self, directory):
        self.dir = directory

    def spares(self):
        try:
            return sorted(n for n in os.listdir(self.dir) if n.startswith('spare-'))
        except FileNotFoundError:
            return []

    def wanted(self):
        return [(f'spare-{i}', self.SPARE_BYTES) for i in range(self.SPARES)] + [(self.COUNTER, 4096)]

    def state(self):
        """The pool as it is: spares present with their allocated bytes,
        what is missing or short, the bytes available to journals, and
        whether the drop counter exists. ok is False when anything is
        missing or short."""
        present, missing, short, free = {}, [], [], 0
        for name, size in self.wanted():
            try:
                got = os.lstat(os.path.join(self.dir, name)).st_blocks * 512
            except OSError:
                missing.append(name)
                continue
            present[name] = got
            if got < size:
                short.append(f'{name}:{got}/{size}')
            if name != self.COUNTER:
                free += got
        spares = sum(1 for n, size in self.wanted() if n != self.COUNTER and present.get(n, 0) >= size)  # full ones only
        return {'dir': self.dir, 'spares': f'{spares}/{self.SPARES}', 'free_bytes': free,
                'missing': missing, 'short': short, 'counter': self.COUNTER in present,
                'ok': not missing and not short}

    def describe(self):
        st = self.state()
        return (f'reserve {st["dir"]}: spares {st["spares"]}, {st["free_bytes"]} bytes'
                + (f', missing {",".join(st["missing"])}' if st['missing'] else '')
                + (f', short {",".join(st["short"])}' if st['short'] else ''))

    def fill(self):
        """Create or regrow the spares and the counter; never raises on a
        full filesystem (that is when the pool is used, not refilled).
        Returns what is still missing or short afterwards (Reserve.state)."""
        try:
            os.makedirs(self.dir, mode=0o700, exist_ok=True)
        except OSError:
            return self.state()
        want = [(f'spare-{i}', self.SPARE_BYTES) for i in range(self.SPARES)] + [(self.COUNTER, 4096)]
        for name, size in want:
            path = os.path.join(self.dir, name)
            try:
                st = os.lstat(path)
                if st.st_blocks * 512 >= size:
                    continue
            except FileNotFoundError:
                pass
            except OSError:
                continue
            try:
                fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_CLOEXEC, 0o600)
            except OSError:
                continue
            try:
                os.posix_fallocate(fd, 0, size)
            except OSError:
                pass
            finally:
                os.close(fd)
        return self.state()

    def write(self, path, data):
        """Replace PATH with DATA through a spare; False when no spare fits
        (the caller then writes the ordinary way)."""
        for name in self.spares():
            spare = os.path.join(self.dir, name)
            tmp = f'{path}.tmp-{os.getpid()}'
            try:
                if os.lstat(spare).st_blocks * 512 < len(data):
                    continue
                os.rename(spare, tmp)
            except OSError:
                continue  # taken meanwhile, or another filesystem (EXDEV)
            fd = os.open(tmp, os.O_WRONLY | os.O_CLOEXEC)
            try:
                os.pwrite(fd, data, 0)
                os.ftruncate(fd, len(data))
                os.fsync(fd)
            finally:
                os.close(fd)
            return tmp
        return None

    def count_drop(self):
        """One audit record lost: add it to the in-place counter."""
        return self._counter(lambda n: n + 1)

    def take_drops(self):
        """The drops counted so far, reset to 0 (reported by the caller)."""
        got = []
        self._counter(lambda n: got.append(n) or 0)
        return got[0] if got else 0

    def dropped(self):
        """The drops not yet reported, or None when the counter is missing
        (then drops cannot be counted: status says unknown)."""
        got = []
        self._counter(lambda n: got.append(n) or n)
        return got[0] if got else None

    def _counter(self, update):
        try:
            fd = os.open(os.path.join(self.dir, self.COUNTER), os.O_RDWR | os.O_CLOEXEC)
        except OSError:
            return None
        try:
            if os.fstat(fd).st_blocks * 512 < 4096:
                return None  # recreated without its block (full filesystem): it cannot count
            fcntl.flock(fd, fcntl.LOCK_EX)
            raw = os.pread(fd, 32, 0).split(b'\n', 1)[0].strip(b'\0 ')
            n = int(raw) if raw.isdigit() else 0
            new = update(n)
            if new != n:
                os.pwrite(fd, f'{new:<31}\n'.encode(), 0)  # fixed width: rewritten in place
            return new
        except OSError:
            return None
        finally:
            os.close(fd)


def idle_enough(idle, hours):
    """Whether an upper unchanged for IDLE hours is idle under
    worktree.idle_reap_hours HOURS (the only idle test: status and the
    reaper pass both use it)."""
    return idle >= hours


CLIENT_RECORD = '.client.json'


def write_json(path, obj, after_temp=None, reserve=None):
    """Replace PATH atomically. AFTER_TEMP (test hook, a kill point): called
    once the temporary is written; a kill there leaves <path>.tmp-PID (or a
    reserve spare), which Chain.op_gc removes under the chain lock. With RESERVE (a Reserve on PATH's filesystem) the
    temporary is a preallocated spare, so a full filesystem does not stop the
    write, and the pool is refilled afterwards."""
    data = (json.dumps(obj, sort_keys=True) + '\n').encode()
    tmp = reserve.write(path, data) if reserve else None
    if tmp is None:
        tmp = f'{path}.tmp-{os.getpid()}'
        try:
            with open(tmp, 'wb') as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
        except OSError as e:
            try:
                os.remove(tmp)
            except OSError:
                pass
            if reserve is None:
                raise
            raise OSError(e.errno, f'{e.strerror}: writing {path} without the reserve, which has no usable spare '
                                   f'({reserve.describe()})') from e
    if after_temp:
        after_temp()
    os.rename(tmp, path)
    # The rename itself is durable only once the directory is synced.
    d = os.open(os.path.dirname(os.path.abspath(path)), os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(d)
    finally:
        os.close(d)
    if reserve:
        reserve.fill()


def tree_index(repo, oid, env=None):
    """(path -> (mode, oid) of every blob and gitlink of OID, set of its
    directories); gitlinks are empty directories in an export."""
    out = run_git(repo, 'ls-tree', '-r', '-z', '--full-tree', oid, env=env)
    entries, dirs = {}, set()
    for rec in out.split('\0'):
        if not rec:
            continue
        info, path = rec.split('\t', 1)
        mode, _, obj = info.split()
        entries[path] = (mode, obj)
        parts = path.split('/')
        for i in range(1, len(parts)):
            dirs.add('/'.join(parts[:i]))
    return entries, dirs


def hash_paths(paths, repo):
    """Blob ids of the given absolute file paths (read-only: no -w)."""
    if not paths:
        return []
    p = subprocess.run(['git', '-C', repo, 'hash-object', '--no-filters', '--stdin-paths'],
                       input='\n'.join(paths) + '\n', capture_output=True, text=True)
    if p.returncode:
        raise WtError(f'git hash-object failed: {p.stderr.strip()}')
    return p.stdout.split()


def hash_link(target, repo):
    p = subprocess.run(['git', '-C', repo, 'hash-object', '--stdin'], input=target.encode(), capture_output=True)
    if p.returncode:
        raise WtError(f'git hash-object of a link target failed: {p.stderr.decode().strip()}')
    return p.stdout.decode().strip()


# ===================================================================== layers
def lock_holders(path):
    """pids holding a flock on PATH (from /proc/locks), best effort."""
    try:
        ino = os.stat(path).st_ino
        out = []
        for line in open('/proc/locks'):
            f = line.split()
            if 'FLOCK' in f and f[-3].endswith(f':{ino}'):
                out.append(f[-4] if f[-4].isdigit() else f[4])
        return out
    except OSError:
        return []


def check_tree_path(p):
    """Refuse a tree path that could leave a layer or be read as overlay
    metadata: every component must be a plain name."""
    for c in p.split('/'):
        if c in ('', '.', '..') or c.lower() == '.git' or c.startswith('.wh.') or '\0' in c:
            raise WtError(f'tree path {p!r}: component {c!r} is not allowed in a layer')


def beneath(root_fd, rel):
    """A descriptor of directory REL below ROOT_FD, created (0755) where
    missing; every component opened with O_NOFOLLOW, so a symlink can never
    lead out of the layer (RESOLVE_BENEATH, component by component)."""
    fd = os.dup(root_fd)
    for c in [x for x in rel.split('/') if x]:
        try:
            os.mkdir(c, 0o755, dir_fd=fd)
        except FileExistsError:
            pass
        try:
            nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
        finally:
            os.close(fd)
        fd = nfd
    return fd


def strip_content(manifest):
    """A manifest without the content hashes (as manifest(content=False))."""
    return {p: v[:4] + ('',) + v[5:] for p, v in manifest.items()}


def link_tree(src, dst):
    """DST as a copy of SRC made of hard links (directories new, with SRC's
    modes; files and symlinks linked, so no data is copied)."""
    os.makedirs(dst)
    for dirpath, dirnames, filenames in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        out = dst if rel == '.' else os.path.join(dst, rel)
        for d in dirnames:
            full = os.path.join(dirpath, d)
            if os.path.islink(full):
                os.link(full, os.path.join(out, d), follow_symlinks=False)
            else:
                os.mkdir(os.path.join(out, d))
        for f in filenames:
            os.link(os.path.join(dirpath, f), os.path.join(out, f), follow_symlinks=False)
    for dirpath, dirnames, _ in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        os.chmod(dst if rel == '.' else os.path.join(dst, rel), os.lstat(dirpath).st_mode & 0o7777)


def merged_view(layers):
    """The overlay view of LAYERS (directories, TOP FIRST), as overlayfs reads
    them: `.wh.<n>` hides n in the layers below, a directory holding
    `.wh..wh..opq` hides everything below it, a non-directory hides any
    directory below.  Returns path -> (kind, full path of the visible entry),
    kind 'f' (regular file), 'l' (symlink) or 'd' (directory)."""
    out = {}

    def visit(rel, dirs):
        seen, hidden = {}, set()
        for d in dirs:
            try:
                names = os.listdir(d)
            except FileNotFoundError:
                continue
            for n in names:
                if n.startswith('.wh.') or n in hidden:
                    continue
                full = os.path.join(d, n)
                st = os.lstat(full)
                kind = 'd' if stat.S_ISDIR(st.st_mode) else 'l' if stat.S_ISLNK(st.st_mode) else 'f'
                opaque = kind == 'd' and os.path.lexists(os.path.join(full, OPAQUE))
                if n not in seen:
                    seen[n] = [kind, full, [full] if kind == 'd' else [], opaque]
                elif seen[n][0] == 'd' and not seen[n][3]:
                    if kind == 'd':
                        seen[n][2].append(full)
                        seen[n][3] = opaque
                    else:
                        seen[n][3] = True  # a non-directory below ends the merge
            hidden |= {n[4:] for n in names if n.startswith('.wh.') and n != OPAQUE}
            if OPAQUE in names:
                break
        for n, (kind, full, subdirs, _) in seen.items():
            p = n if not rel else f'{rel}/{n}'
            out[p] = (kind, full)
            if kind == 'd':
                visit(p, subdirs)

    visit('', list(layers))
    return out


class Chain:
    """Service side: the project's source chains, layers and registry.

    Layout under WTP_LAYERS:
      layers/<lname>/       one layer: base-<oid> or delta-<from>-<to>
      layers/<lname>.json   its completion record (written after verification)
      chains/<id>.json      {"oid", "layers": [bottom .. top]}: a complete chain
      registry.json         "<uid>/<name>" -> {uid, name, base, chain}: a cache for
                            clients (list, rechain); never a gc root
      chains.inuse          {"entries": "<uid>/<name>" -> {uid, name, base, chain,
                            mountpoint, state, seen[, gone_since, discovered]}}: the
                            service's own record of the chains worktrees use (R5),
                            the only source of gc roots besides the tip
      .lock                 every change happens under it
    """

    def __init__(self, env=os.environ):
        self.project = env['WTP_PROJECT']
        self.repo = env['WTP_REPO']
        self.private = env.get('WTP_PRIVATE_REPO', '')
        self.shadow_max_bytes = int(env.get('WTP_SHADOW_MAX_BYTES') or 0) or (8 << 30)
        self.shadow_worktree_max_bytes = int(env.get('WTP_SHADOW_WORKTREE_MAX_BYTES') or 0) or (256 << 20)
        self.ref = env['WTP_REF']
        self.root = env['WTP_LAYERS']
        # E for the store's own state files (registry, store-op mark).
        self.reserve = Reserve(os.path.join(self.root, '.reserve'))
        self.mount_root = env['WTP_ROOT']
        self.name_pattern = env['WTP_NAME']
        self.quota = int(env.get('WTP_QUOTA') or 0)
        self.uid = int(env['WTP_PEER_UID'])
        self.fault = env.get('WTP_TEST_FAULT', '')
        at = env.get('WTP_TEST_KILL_AT', '')
        self._kill_at, self._kill_n, self._kill_seen = at.split(':')[0], int((at.split(':') + ['1'])[1]), 0
        self.min_free = int(env.get('WTP_MIN_FREE') or 0)
        # Set only by a test build of build-snapshotter (a release sends it empty).
        self.test_free_bytes = env.get('WTP_TEST_FREE_BYTES', '')
        self.lock_timeout = int(env.get('WTP_LOCK_TIMEOUT') or 600)
        # Unset: 24 h (the daemon passes the project's value; 0 turns it off).
        self.idle_reap_hours = float(env.get('WTP_IDLE_REAP_HOURS') or 24)
        self.durable_refs = json.loads(env.get('WTP_DURABLE_REFS') or '[]')
        self.trash_hours = float(env.get('WTP_TRASH_HOURS') or 0) or 24.0
        self.discard_hours = float(env['WTP_DISCARD_HOURS']) if env.get('WTP_DISCARD_HOURS') else 24.0
        self.last_sweep = float(env.get('WTP_LAST_SWEEP') or 0)
        self.trash_max_bytes = int(env.get('WTP_TRASH_MAX_BYTES') or 0) or (1 << 30)
        self.store_losses = read_loss_times(env.get('WTP_STORE_LOSSES_FILE') or '')
        self.worktrees_lost_file = env.get('WTP_WORKTREES_LOST_FILE') or ''
        self.reap_interval = int(env.get('WTP_REAP_INTERVAL') or 60)
        self.peer_pid = int(env.get('WTP_PEER_PID') or 0) or None
        # worktree.max_upper_bytes as given ('' : absent, the client's default).
        self.max_upper_bytes = env.get('WTP_MAX_UPPER_BYTES', '')
        try:
            self.project_state = json.loads(env.get('WTP_PROJECT_STATE') or '{}')
        except ValueError:
            self.project_state = {}
        self._path_times = {}
        os.umask(0o022)
        # worktree_layers is setgid (init, provision.sh -L, the unit's
        # ExecStartPre), so this and every directory below it stay in the
        # clients' group. A parent without setgid (recreated by hand after a
        # reboot) would give the project's layers the service's primary
        # group, and clients' mounts would fail with EACCES: refuse.
        if not os.path.isdir(self.root):
            parent = os.path.dirname(self.root)
            if not os.stat(parent).st_mode & stat.S_ISGID:
                raise WtError(f'worktree_layers {parent} is not setgid (mode {oct(os.stat(parent).st_mode & 0o7777)}); '
                              'recreate it as provision.sh -L does (install -d -m 2750 -o SERVICE -g GROUP)')
            os.makedirs(self.root, mode=0o750)
        for d in (self.layer_dir(''), os.path.join(self.root, 'chains')):
            os.makedirs(d, mode=0o755, exist_ok=True)

    # -- infrastructure
    def kill_point(self, name):
        """Test hook: SIGKILL at the n-th pass of point NAME (`journal-points`, family store)."""
        if name == self._kill_at:
            self._kill_seen += 1
            if self._kill_seen == self._kill_n:
                os.kill(os.getpid(), 9)

    def layer_dir(self, lname):
        return os.path.join(self.root, 'layers', lname) if lname else os.path.join(self.root, 'layers')

    def lock(self):
        """The chain lock, waited for at most lock_timeout_seconds (exit 75
        after that, naming the holders), so one stuck operation cannot stall
        the daemon's maintenance or a client forever."""
        path = os.path.join(self.root, '.lock')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        self.reserve.fill()
        deadline = time.monotonic() + self.lock_timeout
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    raise Refusal(f'project {self.project}: the chain lock {path} is held by pids {lock_holders(path)} '
                                  f'for more than {self.lock_timeout} s; refused for now')
                time.sleep(0.1)

    def git(self, *args, **kw):
        return run_git(self.repo, *args, **kw)

    def published(self):
        p = subprocess.run(['git', '-C', self.repo, 'rev-parse', '--verify', '--quiet', self.ref + '^{commit}'],
                           capture_output=True, text=True)
        return p.stdout.strip() if p.returncode == 0 else ''

    def chains(self):
        """id -> chain record."""
        out = {}
        d = os.path.join(self.root, 'chains')
        for e in sorted(os.listdir(d)):
            if e.endswith('.json'):
                with open(os.path.join(d, e)) as f:
                    out[e[:-5]] = json.load(f)
        return out

    def registry(self):
        """The clients' cache of registrations; when it is missing or not a
        valid object it is derived from the in-use record (R5: an edit of the
        cache never breaks an operation, nor decides a gc root)."""
        reg = self.registry_cache()
        if reg is not None:
            return reg
        entries = self.inuse()
        return {k: {'uid': e['uid'], 'name': e['name'], 'base': e['base'], 'chain': e['chain']}
                for k, e in (entries or {}).items() if e.get('chain')}

    def registry_cache(self):
        """registry.json when it is a valid object of entries, else None."""
        try:
            with open(os.path.join(self.root, 'registry.json')) as f:
                reg = json.load(f)
        except (FileNotFoundError, ValueError):
            return None
        if isinstance(reg, dict) and all(isinstance(e, dict) and isinstance(e.get('chain'), str) for e in reg.values()):
            return reg
        return None

    # -- the in-use record (R5): written only by this class, under the chain lock
    def inuse_path(self):
        return os.path.join(self.root, 'chains.inuse')

    def inuse(self):
        """The record's entries, or None when it is missing or unreadable:
        then gc removes no chain until recover (or the next registration)
        rebuilds it."""
        try:
            with open(self.inuse_path()) as f:
                rec = json.load(f)
        except (FileNotFoundError, ValueError):
            return None
        if not (isinstance(rec, dict) and isinstance(rec.get('entries'), dict)):
            return None
        return rec['entries']

    def save_inuse(self, entries):
        write_json(self.inuse_path(), {'entries': entries})

    def inuse_or_rebuilt(self):
        entries = self.inuse()
        return self.rebuild_inuse() if entries is None else entries

    def rebuild_inuse(self):
        """A lost or unreadable record from what remains: the registrations
        cached in registry.json whose chain still exists (each kept until its
        owner unregisters it), then every mount (discover). Saved; reported on stderr."""
        chains = self.chains()
        now = time.time()
        entries = {}
        for key, e in (self.registry_cache() or {}).items():
            try:
                uid, name = int(e['uid']), e['name']
            except (KeyError, TypeError, ValueError):
                continue
            if key == f'{uid}/{name}' and NAME_RE.match(name.removesuffix('.rechain')) and e['chain'] in chains:
                entries[key] = {'uid': uid, 'name': name, 'base': e.get('base'), 'chain': e['chain'],
                                'mountpoint': self.mountpoint_of(name), 'state': 'rebuilt', 'seen': now}
        self.discover(entries, self.mount_scan()[1], now)
        self.save_inuse(entries)
        print(f'worktree service: inuse-rebuilt entries={len(entries)} '
              f'unresolved={sum(e["chain"] is None for e in entries.values())}', file=sys.stderr)
        return entries

    def inuse_set(self, name, base, chain):
        """The caller's own entry (uid, name); no other uid's entry is touched."""
        entries = self.inuse_or_rebuilt()
        entries[f'{self.uid}/{name}'] = {'uid': self.uid, 'name': name, 'base': base, 'chain': chain,
                                         'mountpoint': self.mountpoint_of(name), 'state': 'registered',
                                         'seen': time.time()}
        self.save_inuse(entries)

    def inuse_drop(self, name):
        entries = self.inuse_or_rebuilt()
        if entries.pop(f'{self.uid}/{name}', None) is not None:
            self.save_inuse(entries)

    def mountpoint_of(self, name):
        """Where worktree NAME is mounted; NAME.rechain (a chain held during
        a rechain) is live while NAME's mount is."""
        return os.path.join(self.mount_root, self.name_pattern.format(name=name.removesuffix('.rechain')))

    def name_at(self, mountpoint):
        pre, post = self.name_pattern.split('{name}')
        rel = os.path.relpath(mountpoint, self.mount_root)
        if rel.startswith('..') or not (rel.startswith(pre) and rel.endswith(post)):
            return None
        name = rel[len(pre):len(rel) - len(post)]
        return name if NAME_RE.match(name) else None

    def mount_scan(self):
        """(complete, [{mountpoint, uid, lowers}]): the FUSE mounts under the
        worktree root in every mount namespace, as build-snapshotter scanned
        them before this process started (WTP_MOUNT_SCAN; the request
        supervisor's /proc shows only its own PID namespace). Without a scan
        only this namespace's mountinfo is read, and the result is
        incomplete: gc then removes nothing."""
        path = os.environ.get('WTP_MOUNT_SCAN')
        if path:
            with open(path) as f:
                got = json.load(f)
            return bool(got.get('complete')), got.get('mounts') or []
        out = []
        root = os.path.normpath(self.mount_root)
        with open('/proc/self/mountinfo') as f:
            for line in f:
                fields = line.split()
                sep = fields.index('-')
                if not fields[sep + 1].startswith('fuse') or fields[sep + 1] == 'fusectl':
                    continue
                mp = re.sub(r'\\([0-7]{3})', lambda m: chr(int(m.group(1), 8)), fields[4])
                if mp != root and not mp.startswith(root + '/'):
                    continue
                uid = next((int(o[len('user_id='):]) for o in fields[sep + 3].split(',') if o.startswith('user_id=')), -1)
                out.append({'mountpoint': mp, 'uid': uid, 'lowers': None})
        return False, out

    def chain_of_lowers(self, lowers):
        """The chain id whose lowerdir is exactly LOWERS (top first), or None."""
        if not lowers:
            return None
        for cid, c in self.chains().items():
            if self.lowers(c) == list(lowers):
                return cid
        return None

    def discover(self, entries, mounts, now):
        """Account for every worktree mount under the root: an entry is added
        for a mount whose owner has none for that name, and an entry without
        a chain gets one, from the lowerdir of the fuse-overlayfs serving the
        mount (or the registry cache naming an existing chain for that uid and
        name). What stays without a chain is an unattributed mount: gc then
        removes nothing until its owner runs `worktree recover`."""
        cache, chains = self.registry_cache() or {}, self.chains()
        for m in mounts:
            name = self.name_at(m['mountpoint'])
            if name is None or self.foreign(m):
                continue
            key = f'{m["uid"]}/{name}'
            e = entries.get(key)
            if e is not None and e.get('chain'):
                continue
            chain = self.chain_of_lowers(m.get('lowers'))
            hint = cache.get(key) or {}
            if chain is None and hint.get('chain') in chains and hint.get('name') == name:
                chain = hint['chain']
            entries[key] = {'uid': m['uid'], 'name': name, 'base': chains[chain]['oid'] if chain else None,
                            'chain': chain, 'mountpoint': m['mountpoint'], 'state': 'mounted', 'seen': now,
                            'discovered': True}

    def foreign(self, m):
        """A mount whose lowerdir is known and reads nothing of this store
        (an overlay-worktree mount before its import): not this store's
        concern."""
        return bool(m.get('lowers')) and not any(l.startswith(self.layer_dir('') + '/') for l in m['lowers'])

    def unattributed(self, entries, mounts):
        """Mounts under the root (any namespace) the record does not account
        for: a worktree-named mount with no entry of its owner's uid and name
        on a chain, or any other FUSE mount whose lowerdir is in this store
        and is no entry's chain."""
        chains = self.chains()
        lowers_in_use = [self.lowers(chains[e['chain']]) for e in entries.values() if e.get('chain') in chains]
        out = []
        for m in mounts:
            name = self.name_at(m['mountpoint'])
            if self.foreign(m):
                continue
            if name is not None:
                e = entries.get(f'{m["uid"]}/{name}')
                ok = e is not None and e.get('chain') in chains
                if ok and m.get('lowers'):
                    # On the chain its entry names, or on the one held for its rechain.
                    held = entries.get(f'{m["uid"]}/{name}.rechain') or {}
                    ok = any(m['lowers'] == self.lowers(chains[c]) for c in (e['chain'], held.get('chain')) if c in chains)
            else:
                ours = [l for l in (m.get('lowers') or []) if l.startswith(self.layer_dir('') + '/')]
                ok = not ours or m['lowers'] in lowers_in_use
            if not ok:
                out.append(m['mountpoint'])
        return sorted(set(out))

    def reconcile(self):
        """Recover's pass over the record (R5), under the chain lock: rebuilt
        when lost, every mount accounted for (discover), the state of every
        entry refreshed. No entry is removed here: only its owner's
        unregister (remove, or the owner's reaper when it finds the upper
        gone, which only the owner can see) removes one."""
        entries = self.inuse_or_rebuilt()
        _, mounts = self.mount_scan()
        now = time.time()
        self.discover(entries, mounts, now)
        mounted = {(m['mountpoint'], m['uid']) for m in mounts}
        for key, e in list(entries.items()):
            mp = e.get('mountpoint') or self.mountpoint_of(e['name'])
            if (mp, e['uid']) in mounted:
                e.update(seen=now, state='mounted')
            elif e.get('discovered'):
                # Only observed, never registered by its owner: it was the
                # mount, which is gone. (The owner's reaper registers every
                # mounted worktree of its own, so a real one is not left so.)
                del entries[key]
            else:
                e['state'] = 'unmounted'
            e.pop('gone_since', None)
        self.save_inuse(entries)
        return []

    def layer_record(self, lname):
        p = self.layer_dir(lname) + '.json'
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def lowers(self, chain):
        """lowerdir entries, TOP FIRST."""
        return [self.layer_dir(l) for l in reversed(chain['layers'])]

    def layers_bytes(self):
        total = 0
        for e in os.listdir(self.layer_dir('')):
            if e.endswith('.json'):
                with open(os.path.join(self.layer_dir(''), e)) as f:
                    total += json.load(f).get('bytes', 0)
        return total

    def resolve(self, rev):
        p = subprocess.run(['git', '-C', self.repo, 'rev-parse', '--verify', '--quiet', rev + '^{commit}'],
                           capture_output=True, text=True)
        if p.returncode:
            raise WtError(f'{rev} is not a commit of the canonical repository {self.repo}')
        return p.stdout.strip()

    # -- building and verifying layers
    def build_layer(self, lname, src, dst):
        """The layer turning tree SRC (None: empty, a flat base) into tree DST,
        in a temporary directory; returns (dir, stats, paths written).

        Tree paths come from repositories clients send: every component is
        checked (no empty, ".", "..", ".git" or ".wh." name) and every write
        goes through directory descriptors opened with O_NOFOLLOW below the
        layer, so nothing can land outside it."""
        tmp = self.layer_dir(f'.{lname}.tmp')
        if os.path.exists(tmp):
            shutil.rmtree(tmp)  # a killed build's (builds run under the chain lock)
        os.makedirs(tmp, mode=0o755)
        self.kill_point('build-tmp')  # leaves an empty .tmp: op_gc dead_tmp; extend rebuilds
        a, adirs = tree_index(self.repo, src) if src else ({}, set())
        b, bdirs = tree_index(self.repo, dst)
        for p in list(b) + list(a):
            check_tree_path(p)
        stamp = int(self.git('show', '-s', '--format=%ct', dst).strip()) * 10**9
        ta = self.path_times(src) if src else {}
        tb = self.path_times(dst)
        root = os.open(tmp, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            return self.write_layer_tree(lname, tmp, root, a, adirs, b, bdirs, stamp, ta, tb)
        finally:
            os.close(root)

    def write_layer_tree(self, lname, tmp, root, a, adirs, b, bdirs, stamp, ta, tb):
        def kind(entries, dirs, p):
            if p in dirs:
                return 'd'
            if p in entries:
                return 'g' if entries[p][0] == '160000' else 'b'
            return None

        def touch(dirpath, name):
            d = beneath(root, dirpath)
            try:
                fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644, dir_fd=d)
                os.close(fd)
                os.utime(name, ns=(stamp, stamp), dir_fd=d, follow_symlinks=False)
            finally:
                os.close(d)
        written, whiteouts, opaque = [], 0, set()
        # Removed paths: one whiteout at the topmost removed one.
        for p in sorted(set(a) | adirs):
            if kind(b, bdirs, p) is not None:
                continue
            parent = p.rsplit('/', 1)[0] if '/' in p else ''
            if parent and kind(b, bdirs, parent) != 'd':
                continue  # an ancestor is removed or replaced by a non-directory
            if self.fault == 'skip-whiteout' and whiteouts == 0:
                whiteouts += 1
                continue
            touch(parent, '.wh.' + p.rsplit('/', 1)[-1])
            whiteouts += 1
        # A directory (or gitlink) replacing something that is not a plain
        # directory, or a gitlink replacing a directory: opaque, so nothing of
        # the old entry shows through.
        for p in sorted(bdirs | {q for q, (m, _) in b.items() if m == '160000'}):
            ka, kb = kind(a, adirs, p), kind(b, bdirs, p)
            if ka is None or ka == kb or (kb == 'd' and ka == 'g'):
                if kb == 'g' and ka is None:
                    os.close(beneath(root, p))
                continue
            touch(p, OPAQUE)
            opaque.add(p)

        def under_opaque(p):
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts)))
        # Changed and added entries; under an opaque directory every one is
        # new. An entry is its mode, blob and defined mtime (path_times): a
        # path whose blob is unchanged but whose last change differs (changed
        # and changed back between the two commits) is written too, so the
        # view of every commit shows exactly its own times.
        todo = [(p, m, o, tb.get(p, stamp)) for p, (m, o) in sorted(b.items())
                if m != '160000' and (a.get(p) != (m, o) or ta.get(p) != tb.get(p) or under_opaque(p))]
        # Regular files are hard links to the project's blob store
        # (objects/<mode>/<blob id>-<mtime>): a file whose content, mode and
        # mtime are already in any layer costs no space; only missing objects
        # are read from git. Symlinks are written per layer, as before.
        need = [(p, m, o, t) for p, m, o, t in todo if m == '120000' or not os.path.exists(self.object_path(m, o, t))]
        self.admit([(p, m, o) for p, m, o, _ in need])
        data_of = {}
        for (p, m, o, t), data in self.cat_blobs(need):
            if m == '120000':
                data_of[p] = data
            else:
                self.store_object(m, o, data, t)
        for p, m, o, t in todo:
            parent, name = (p.rsplit('/', 1) if '/' in p else ('', p))
            d = beneath(root, parent)
            try:
                if m == '120000':
                    os.symlink(data_of[p].decode(), name, dir_fd=d)
                    os.utime(name, ns=(t, t), dir_fd=d, follow_symlinks=False)
                else:
                    os.link(self.object_path(m, o, t), name, dst_dir_fd=d, follow_symlinks=False)
                    self.kill_point('build-link')
            finally:
                os.close(d)
            written.append(p)
        for dirpath, _, _ in os.walk(tmp):
            # Directories inherit setgid from worktree_layers (the group came
            # with it); a view shows 0755 as the tree's directories are.
            os.chmod(dirpath, 0o755)
            os.utime(dirpath, ns=(stamp, stamp), follow_symlinks=False)
        gitlinks = {p: o for p, (m, o) in b.items() if m == '160000'}
        return tmp, {'written': len(written), 'whiteouts': whiteouts, 'opaque': len(opaque),
                     'gitlinks': gitlinks}, written

    def object_path(self, mode, oid, mtime):
        """The store's object for blob OID with MODE and MTIME (ns). The mtime
        is part of the key: every layer linking an object shows the time the
        engine defines for that path at that layer's commit (path_times), so
        sharing an inode never makes a file look older than its last change."""
        return os.path.join(self.root, 'objects', '755' if mode == '100755' else '644', f'{oid}-{mtime}')

    def cat_blobs(self, items):
        """(item, content) for each item (path, mode, blob id, ...) in order,
        read with one git cat-file --batch."""
        if not items:
            return
        cat = subprocess.Popen(['git', '-C', self.repo, 'cat-file', '--batch'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        # Requests are written by a thread while answers are read here, so
        # neither pipe fills up.
        import threading
        feeder = threading.Thread(target=lambda: (cat.stdin.write(''.join(it[2] + '\n' for it in items).encode()),
                                                  cat.stdin.close()))
        feeder.start()
        try:
            for it in items:
                header = cat.stdout.readline().split()
                if len(header) != 3 or header[1] != b'blob':
                    raise WtError(f'git cat-file {it[2]} ({it[0]}) gave {header!r}')
                data = cat.stdout.read(int(header[2]))
                cat.stdout.read(1)
                yield it, data
        finally:
            feeder.join()
            if cat.wait():
                raise WtError(f'git cat-file --batch failed ({cat.returncode})')

    def store_object(self, mode, oid, data, mtime):
        """Add blob OID with MODE and MTIME to the store (no-op when present),
        always created fresh from the blob's content with the engine's
        metadata only (mode from git, MTIME, no xattrs): written to a
        temporary name in the store, then renamed; never changed after
        (every layer shares its inode)."""
        path = self.object_path(mode, oid, mtime)
        if os.path.exists(path):
            return path
        os.makedirs(os.path.dirname(path), mode=0o755, exist_ok=True)
        tmp = f'{path}.tmp-{os.getpid()}'
        with open(tmp, 'wb') as f:
            f.write(data)
            os.fchmod(f.fileno(), 0o755 if mode == '100755' else 0o644)
            f.flush()
            os.fsync(f.fileno())
        os.utime(tmp, ns=(mtime, mtime))
        self.kill_point('store-object')
        os.rename(tmp, path)
        fsync_dir(os.path.dirname(path))
        return path

    def path_times(self, commit):
        """path -> mtime (ns) the engine defines for each path at COMMIT: the
        committer time of the last commit on COMMIT's first-parent line that
        changed the path (merges compared with their first parent). Along a
        line it never decreases, and it increases when the content changes,
        also when a change is reverted (a time per blob would give a reverted
        file its old time back, older than outputs built from the change)."""
        if commit in self._path_times:
            return self._path_times[commit]
        out = subprocess.run(['git', '-C', self.repo, 'log', '--first-parent', '--reverse', '--diff-merges=first-parent',
                              '--root', '--raw', '-z', '--no-abbrev', '--no-renames', '--format=%x01%ct', commit],
                             capture_output=True, check=True).stdout
        times = {}
        for chunk in out.split(b'\x01')[1:]:
            tokens = chunk.split(b'\0')
            t = int(tokens[0]) * 10**9
            i = 1
            while i < len(tokens) - 1:
                tok = tokens[i].lstrip(b'\n')
                if tok.startswith(b':'):
                    times[tokens[i + 1].decode('utf-8', 'surrogateescape')] = t
                    i += 2
                else:
                    i += 1
        self._path_times[commit] = times
        return times

    def real_bytes(self):
        """Disk bytes of the layers and the blob store, each inode once."""
        seen, total = set(), 0
        for top in (self.layer_dir(''), os.path.join(self.root, 'objects')):
            for dirpath, dirnames, filenames in os.walk(top):
                for n in dirnames + filenames:
                    try:
                        st = os.lstat(os.path.join(dirpath, n))
                    except OSError:
                        continue
                    if (st.st_dev, st.st_ino) not in seen:
                        seen.add((st.st_dev, st.st_ino))
                        total += st.st_blocks * 512
        return total

    def admit(self, todo):
        """Free-space admission before a layer is written: its blobs plus a
        block per file must leave WTP_MIN_FREE bytes free (the config's
        min_free_bytes, as for builds); exit 75 otherwise."""
        need = len(todo) * 4096
        if todo:
            out = self.git('cat-file', '--batch-check=%(objectsize)', input=''.join(o + '\n' for _, _, o in todo))
            need += sum(int(x) for x in out.split() if x.isdigit())
        st = os.statvfs(self.root)
        free = st.f_bavail * st.f_frsize
        if free - need < self.min_free:
            raise Refusal(f'project {self.project}: a layer of {need} bytes would leave {free - need} bytes free on '
                          f'{self.root}, under min_free_bytes {self.min_free}; refused for now')

    def verify_view(self, layers, oid, content_paths=None, recorded=None):
        """Raise unless the overlay view of LAYERS (top first) equals OID's tree:
        path set, kinds, executable bits, gitlinks as empty directories, and the
        blob id of every path in CONTENT_PATHS (None: every file)."""
        want, wdirs = tree_index(self.repo, oid)
        view = merged_view(layers)
        problems = []
        gitlinks = {p for p, (m, _) in want.items() if m == '160000'}
        for p in sorted(set(view) | set(want) | wdirs):
            v = view.get(p)
            if p in wdirs or p in gitlinks:
                if v is None or v[0] != 'd':
                    problems.append(f'{p}: want a directory, view has {v and v[0]}')
                continue
            if p not in want:
                problems.append(f'{p}: extra {v[0]} in the view')
                continue
            m = want[p][0]
            if v is None:
                problems.append(f'{p}: missing from the view')
            elif (m == '120000') != (v[0] == 'l') or v[0] == 'd':
                problems.append(f'{p}: want mode {m}, view has {v[0]}')
            elif v[0] == 'f' and bool(os.lstat(v[1]).st_mode & 0o100) != (m == '100755'):
                problems.append(f'{p}: executable bit differs from {m}')
        for g in gitlinks:
            if any(q.startswith(g + '/') for q in view):
                problems.append(f'{g}: gitlink directory is not empty in the view')
        # The metadata the engine defines for a regular file (D3): exactly
        # the mode git names, no extended attributes, and an mtime not older
        # than the path's last change at OID (path_times).
        times = self.path_times(oid)
        for p, (m, _) in want.items():
            v = view.get(p)
            if m not in ('100644', '100755') or v is None or v[0] != 'f':
                continue
            st = os.lstat(v[1])
            if stat.S_IMODE(st.st_mode) != (0o755 if m == '100755' else 0o644):
                problems.append(f'{p}: mode {oct(stat.S_IMODE(st.st_mode))} differs from {m}')
            xattrs = os.listxattr(v[1], follow_symlinks=False)
            if xattrs:
                problems.append(f'{p}: extended attributes {sorted(xattrs)[:3]}')
            if p in times and st.st_mtime_ns < times[p]:
                problems.append(f'{p}: mtime {st.st_mtime_ns} is older than its last change {times[p]}')
        if not problems:
            paths = [p for p in (want if content_paths is None else content_paths)
                     if p in want and want[p][0] != '160000']
            files = [p for p in paths if want[p][0] != '120000']
            for p, h in zip(files, hash_paths([view[p][1] for p in files], self.repo)):
                if h != want[p][1]:
                    problems.append(f'{p}: content {h[:12]} differs from blob {want[p][1][:12]}')
            for p in paths:
                if want[p][0] == '120000' and hash_link(os.readlink(view[p][1]), self.repo) != want[p][1]:
                    problems.append(f'{p}: link target differs from blob {want[p][1][:12]}')
        if recorded is not None:
            want_links = {p: o for p, (m, o) in want.items() if m == '160000'}
            if recorded != want_links:
                problems.append(f'gitlink ids recorded in the layer {sorted(set(recorded.items()) ^ set(want_links.items()))[:3]} '
                                'differ from the tree')
        if problems:
            # The first 4, plus the first of every other kind (the word after
            # the path), so one kind of problem cannot hide the others.
            shown = problems[:4]
            kinds = {q.split(': ', 1)[-1].split(' ', 1)[0] for q in shown}
            for q in problems[4:]:
                k = q.split(': ', 1)[-1].split(' ', 1)[0]
                if k not in kinds:
                    kinds.add(k)
                    shown.append(q)
            raise WtError(f'layers do not equal tree {oid[:12]}: {len(problems)} differences, '
                          f'e.g. {shown}')
        return len(want)

    def add_layer(self, below, lname, src, dst):
        """Build, verify (as the top of BELOW + it) and complete one layer."""
        rec = self.layer_record(lname)
        if rec is not None:
            return rec
        self.op_started('build')
        try:
            tmp, stats, written = self.build_layer(lname, src, dst)
            files = self.verify_view([tmp] + [self.layer_dir(l) for l in reversed(below)], dst,
                                     None if src is None else written)
            final = self.layer_dir(lname)
            if os.path.exists(final):
                shutil.rmtree(final)  # a build that died between rename and record
            # Durable before the record says complete (a store on disk).
            for dirpath, _, _ in os.walk(tmp):
                fsync_dir(dirpath)
            os.rename(tmp, final)
            self.kill_point('build-renamed')
            rec = {'name': lname, 'from': src, 'to': dst, 'files': files, 'bytes': dir_bytes(final), **stats}
            # A kill after the temporary leaves layers/<l>.json.tmp-PID and a
            # layer without a record: extend rebuilds it, op_gc removes the temporary.
            write_json(final + '.json', rec, after_temp=lambda: self.kill_point('layer-record'), reserve=self.reserve)
            return rec
        finally:
            self.op_finished()

    def save_chain(self, oid, layers):
        cid = hashlib.sha1(json.dumps(layers).encode()).hexdigest()[:16]
        p = os.path.join(self.root, 'chains', cid + '.json')
        if not os.path.exists(p):
            # A kill after the temporary leaves chains/<id>.json.tmp-PID and a
            # complete layer no chain names: extend saves the chain again,
            # op_gc removes the temporary.
            write_json(p, {'id': cid, 'oid': oid, 'layers': layers,
                           'created': datetime.datetime.now().isoformat(timespec='microseconds')},
                       after_temp=lambda: self.kill_point('chain-record'), reserve=self.reserve)
        return cid

    def chain_for(self, oid):
        """Newest chain of OID whose layers are all complete, as (id, record), or None."""
        best = None
        for cid, c in self.chains().items():
            if c['oid'] == oid and all(self.layer_record(l) for l in c['layers']):
                if best is None or c['created'] >= best[1]['created']:
                    best = (cid, c)
        return best

    def top_gitlinks(self, chain):
        """The gitlink ids recorded with the chain's top layer (its commit's)."""
        rec = self.layer_record(chain['layers'][-1]) or {}
        return rec.get('gitlinks', {})

    def needs_flat(self, layers):
        if len(layers) >= MAX_DEPTH:
            return True
        base = self.layer_record(layers[0])
        deltas = sum(self.layer_record(l)['bytes'] for l in layers[1:])
        return base['bytes'] > 0 and deltas > MAX_DELTA_FRACTION * base['bytes']

    def check_quota(self):
        if not self.quota:
            return
        used = self.real_bytes()
        if used > self.quota:
            raise Refusal(f'project {self.project}: worktree layers use {used} bytes, over its worktree.quota '
                          f'{self.quota}; gc releases layers no registered worktree uses')

    def ensure(self, oid):
        """A complete chain of OID: existing, the chain of its nearest
        first-parent ancestor plus one delta, or a new flat base."""
        found = self.chain_for(oid)
        if found:
            # Every hand-out re-checks the path set (not the content): a layer
            # that lost or gained paths would show them as deletions or
            # untracked files (wt, 2026-12-03 21:39: 6445 tracked files appeared
            # deleted); refuse instead of handing out a corrupt view.
            self.verify_view(self.lowers(found[1]), oid, content_paths=[], recorded=self.top_gitlinks(found[1]))
            self.check_quota()
            return found
        self.check_quota()
        chained = {c['oid'] for c in self.chains().values()}
        # Candidates: chained commits on OID's first-parent history
        # (ancestors: a forward delta) and, on the published line, chained
        # commits after it (descendants: a reverse delta). Descendants first:
        # their layers are stamped with newer commit times, which an import
        # may serve without making a file older than its view had it.
        cands = []
        line = self.git('rev-list', '--first-parent', '--max-count=4096', self.ref).split() if self.published() else []
        pos = {o: i for i, o in enumerate(line)}
        if oid in pos:
            cands += sorted((pos[oid] - pos[d], d) for d in chained if d in pos and pos[d] < pos[oid])
        cands += [(i, anc) for i, anc in
                  enumerate(self.git('rev-list', '--first-parent', '--max-count=256', oid).split()[1:], 1)
                  if anc in chained]
        for _, near in cands:
            got = self.chain_for(near)
            if got is None:
                continue
            if self.needs_flat(got[1]['layers']):
                break
            below = got[1]['layers']
            lname = f'delta-{near}-{oid}'
            self.add_layer(below, lname, near, oid)
            cid = self.save_chain(oid, below + [lname])
            return cid, self.chains()[cid]
        lname = f'base-{oid}'
        self.add_layer([], lname, None, oid)
        cid = self.save_chain(oid, [lname])
        return cid, self.chains()[cid]

    # -- operations
    def op_info(self, args):
        return [{'project': self.project, 'repo': self.repo, 'ref': self.ref, 'published': self.published(),
                 'root': self.mount_root, 'name': self.name_pattern, 'layers': self.root, 'min_free': self.min_free,
                 'idle_reap_hours': self.idle_reap_hours, 'durable_refs': self.durable_refs,
                 'trash_hours': self.trash_hours, 'trash_max_bytes': self.trash_max_bytes,
                 'store_losses': self.store_losses, 'project_state': self.project_state,
                 'test_free_bytes': self.test_free_bytes, 'worktrees_lost': self.worktrees_lost(),
                 'private_repo': self.private, 'shadow_max_bytes': self.shadow_max_bytes,
                 'shadow_worktree_max_bytes': self.shadow_worktree_max_bytes,
                 'trash_bytes': self.trash_bytes(), 'discard_hours': self.discard_hours, 'last_sweep': self.last_sweep,
                 'max_upper_bytes': self.max_upper_bytes}]

    def worktrees_lost(self):
        """The caller's entries of this project in the service's list of lost
        worktrees (storeloss.go recordWorktreeLost): [{name, time}]."""
        out = []
        try:
            lines = open(self.worktrees_lost_file).read().splitlines() if self.worktrees_lost_file else []
        except OSError:
            return out
        for line in lines:
            try:
                e = json.loads(line)
            except ValueError:
                continue
            if e.get('project') == self.project and str(e.get('uid')) == str(self.uid):
                out.append({'name': e.get('name'), 'time': e.get('time'), 'uid': self.uid})
        return out

    def op_trashbytes(self, args):
        """The caller's report of its worktree NAME's trash bytes (apparent
        size, the unit of trash_max), the client event trash-bytes (which the
        daemon's space ledger also consumes): recorded in
        <layers>/trash-bytes/<uid>-<name>.json, returned by info and list.
        Never under the chain lock (gitstate GS-D: the owner's mounts pass
        must not wait for it)."""
        try:
            n = int(args.bytes)
        except (TypeError, ValueError):
            raise WtError(f'trash-bytes: -bytes {args.bytes!r} is not a byte count')
        fs = os.statvfs(self.mount_root)
        if not 0 <= n <= fs.f_blocks * fs.f_frsize:
            raise WtError(f'trash-bytes: -bytes {n} is not a byte count of a trash on {self.mount_root} '
                          f'(0 .. {fs.f_blocks * fs.f_frsize}, the filesystem size)')
        key = f'{self.uid}/{args.name}'
        if key not in self.registry():
            raise WtError(f'trash-bytes: worktree {args.name} of uid {self.uid} is not registered')
        d = os.path.join(self.root, 'trash-bytes')
        os.makedirs(d, mode=0o755, exist_ok=True)
        rec = {'trash_bytes': n, 'trash_seen': datetime.datetime.now().isoformat(timespec='seconds')}
        write_json(os.path.join(d, f'{self.uid}-{args.name}.json'), rec, reserve=self.reserve)
        return [{'uid': self.uid, 'name': args.name, **rec}]

    def trash_bytes(self):
        """{uid/name: bytes} the owners reported (op_trashbytes)."""
        out, d = {}, os.path.join(self.root, 'trash-bytes')
        for f in (os.listdir(d) if os.path.isdir(d) else []):
            uid, _, name = f.removesuffix('.json').partition('-')
            try:
                with open(os.path.join(d, f)) as fh:
                    out[f'{uid}/{name}'] = json.load(fh)['trash_bytes']
            except (OSError, ValueError, KeyError):
                continue
        return out

    def drop_trash_bytes(self, name):
        """B6 (slice b6-gaps): remove <layers>/trash-bytes/<uid>-<name>.json:
        the worktree NAME is unregistered, its trash went with its upper."""
        try:
            os.remove(os.path.join(self.root, 'trash-bytes', f'{self.uid}-{name}.json'))
        except FileNotFoundError:
            pass

    def sweep_trash_bytes(self):
        """B6 (slice b6-gaps): the trash-bytes entries of names no longer
        registered (a kill between the report and the unregister left them),
        removed by every gc -apply round under the chain lock; the directory
        goes when it is empty. A registered name's entry is never taken: its
        owner may still report (op_trashbytes refuses an unregistered name,
        so no live writer can recreate one)."""
        d = os.path.join(self.root, 'trash-bytes')
        try:
            entries = os.listdir(d)
        except OSError:
            return []
        reg = self.registry()
        removed = []
        for f in sorted(entries):
            if not f.endswith('.json'):
                continue
            uid, _, name = f.removesuffix('.json').partition('-')
            if f'{uid}/{name}' in reg:
                continue
            try:
                os.remove(os.path.join(d, f))
                removed.append(f)
            except FileNotFoundError:
                pass
        if removed:
            try:
                if not os.listdir(d):
                    os.rmdir(d)
            except OSError:
                pass
        return removed

    def op_ensure(self, args):
        """A chain of BASE; with -name also registered for the caller under
        the same lock, so no gc between the two can remove it, and the
        worktree's lockfile made (before the client mounts it)."""
        oid = self.resolve(args.base or self.ref)
        fd = self.lock()
        try:
            cid, c = self.ensure(oid)
            if args.name:
                self.register(args.name, oid, cid, uppers=args.uppers)
                self.lockfile(args.name)
        finally:
            os.close(fd)
        return [{'chain': cid, 'oid': oid, 'layers': c['layers'], 'lowers': self.lowers(c)}]

    def lockfile(self, name):
        """<layers>/locks/<uid>-<name>.lock{.alive,.busy} for the caller's
        worktree NAME (the fork's lockfile=PATH, see worktree_holders): in the
        service-owned store, not the agent-writable upper, so no client can
        delete, rename or replace them (the directory is the service's, 2710:
        group search only). The files are 0660 in the clients' group (setgid
        store): the client's FUSE daemon must open them read-write to lock
        them. A per-client grant is not possible here: requests run in a user
        namespace mapping only the service's uid, where an ACL entry naming
        the client's uid is refused (EINVAL, measured) and chown is not
        allowed. So another client can open them too; all it can do is hold
        a lock -- a false "in use" or a refused mount, never a false free."""
        d = os.path.join(self.root, 'locks')
        try:
            os.mkdir(d)
        except FileExistsError:
            pass
        os.chmod(d, 0o2710)
        path = os.path.join(d, f'{self.uid}-{name}.lock')
        for suffix in ('.alive', '.busy'):
            fd = os.open(path + suffix, os.O_CREAT | os.O_WRONLY | os.O_NOFOLLOW | os.O_CLOEXEC, 0o660)
            try:
                os.fchmod(fd, 0o660)
            finally:
                os.close(fd)
        return path

    def drop_lockfile(self, name):
        """Remove the caller's lockfile of NAME once no daemon holds it
        (.alive free); kept (and reported) while one still does."""
        path = os.path.join(self.root, 'locks', f'{self.uid}-{name}.lock')
        # Never blocks and never follows (gitstate GS-C): a FIFO or symlink in
        # its place is not a daemon's lock (op_unregister already checked the
        # mount tables through mount_lock_held).
        try:
            fd = open_lockfile(path + '.alive')
        except WtError:
            fd = -1
        if fd is None:
            # No .alive: none, or a run killed after removing it (R4, slice
            # r4-none) left .busy, which this rerun removes (op_unregister
            # already checked the mount tables through mount_lock_held).
            try:
                os.remove(path + '.busy')
            except FileNotFoundError:
                return None
            return 'removed'
        try:
            if fd < 0:
                raise FileNotFoundError
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            return 'kept: a daemon still holds it'
        except FileNotFoundError:
            pass
        finally:
            if fd >= 0:
                os.close(fd)
        for suffix in ('.alive', '.busy'):
            try:
                os.remove(path + suffix)
            except FileNotFoundError:
                pass
        return 'removed'

    def op_rechain(self, args):
        """A chain of BASE on the published tip's newest base (S4): when the
        caller's worktree NAME is registered on a chain over an older base,
        a delta from the tip's chain to BASE is built (verified like any
        layer) and held for the caller as NAME.rechain until `switch` (or
        `unregister` of NAME.rechain). Returns the chain, or the current one
        when it already lies on the newest base."""
        if not (args.name and args.base):
            raise WtError('rechain requires -name and -base')
        oid = self.resolve(args.base)
        fd = self.lock()
        try:
            # The service's record, not the cache: an entry recover found
            # mounted without a known chain is adopted here (switch names it).
            current = self.inuse_or_rebuilt().get(f'{self.uid}/{args.name}')
            tip = self.published()
            tipchain = self.chain_for(tip) if tip else None
            chains = self.chains()
            if current is None or tipchain is None or (current['chain'] is not None and current['chain'] not in chains):
                raise WtError(f'{args.name}: no registered chain or no published chain to rechain onto')
            newest = tipchain[1]['layers'][0]
            if current['chain'] is not None and chains[current['chain']]['layers'][0] == newest:
                c = chains[current['chain']]
                return [{'chain': current['chain'], 'changed': False, 'layers': c['layers'], 'lowers': self.lowers(c)}]
            if oid == tip:
                cid, c = tipchain
            else:
                below = tipchain[1]['layers']
                lname = f'delta-{tip}-{oid}'
                self.add_layer(below, lname, tip, oid)
                cid = self.save_chain(oid, below + [lname])
                c = self.chains()[cid]
            self.register(args.name + '.rechain', oid, cid)
            self.kill_point('rechain-held')  # the client's rechaining record rolls it back (Client.settle_rechain)
            return [{'chain': cid, 'changed': True, 'old_chain': current['chain'], 'layers': c['layers'],
                     'lowers': self.lowers(c)}]
        finally:
            os.close(fd)

    def op_switch(self, args):
        """Move the caller's worktree NAME onto the chain held as NAME.rechain."""
        fd = self.lock()
        try:
            entries = self.inuse_or_rebuilt()
            new = entries.get(f'{self.uid}/{args.name}.rechain')
            if new is None or f'{self.uid}/{args.name}' not in entries:
                raise WtError(f'{args.name}: no rechain held')
            self.inuse_drop(args.name + '.rechain')
            self.inuse_set(args.name, new['base'], new['chain'])
            reg = self.registry()
            reg.pop(f'{self.uid}/{args.name}.rechain', None)
            reg[f'{self.uid}/{args.name}'] = {**new, 'name': args.name}
            write_json(os.path.join(self.root, 'registry.json'), reg, reserve=self.reserve,
                       after_temp=lambda: self.kill_point('switch-record'))
            return [reg[f'{self.uid}/{args.name}']]
        finally:
            os.close(fd)

    def op_register(self, args):
        if not (args.name and args.base and args.chain):
            raise WtError('register requires -name, -base and -chain')
        fd = self.lock()
        try:
            return [self.register(args.name, args.base, args.chain)]
        finally:
            os.close(fd)

    def register(self, name, base, chain, uppers=None):
        """Record the caller's worktree NAME on CHAIN (under the chain lock)."""
        c = self.chains().get(chain)
        if c is None or c['oid'] != base or not all(self.layer_record(l) for l in c['layers']):
            raise WtError(f'chain {chain} is not a complete chain of {base[:12]}')
        key = f'{self.uid}/{name}'
        held = self.inuse_or_rebuilt().get(key)
        if held is not None and held.get('chain') and held['chain'] != chain:
            raise WtError(f'worktree {name} of uid {self.uid} is registered on chain '
                          f'{held["chain"]}; unregister it first')
        reg = self.registry()
        reg[key] = {'uid': self.uid, 'name': name, 'base': base, 'chain': chain,
                    'registered': datetime.datetime.now().isoformat(timespec='seconds')}
        if uppers:
            # Where the owner keeps this worktree's upper: its reaper pass
            # reports the names it found there (op_seen).
            reg[key]['uppers'] = uppers
        self.inuse_set(name, base, chain)
        write_json(os.path.join(self.root, 'registry.json'), reg, reserve=self.reserve)
        return reg[key]

    def op_release(self, args):
        """Drop the caller's held rechain registration of NAME (NAME.rechain,
        made by op_rechain): the suffix is the service's own, never a name the
        client sends (`.rechain` is reserved in client names)."""
        if not args.name:
            raise WtError('release needs --name (the worktree whose held rechain registration is dropped)')
        check_name(args.name)
        fd = self.lock()
        try:
            self.inuse_drop(args.name + '.rechain')
            reg = self.registry()
            gone = reg.pop(f'{self.uid}/{args.name}.rechain', None)
            write_json(os.path.join(self.root, 'registry.json'), reg)
        finally:
            os.close(fd)
        return [{'released': args.name, 'was': gone}]

    def op_unregister(self, args):
        # Red team #10: a client-callable unregister of a mounted worktree
        # made its layers collectable under the mount. Checked before the
        # chain lock (the check never blocks, and nothing a client puts at
        # the lockfile's path can hold the lock): the FUSE daemon holds the
        # mount's PATH.alive until it exits; a missing or replaced lockfile
        # falls back to every readable mount table.
        wt = os.path.join(self.mount_root, self.name_pattern.format(name=args.name))
        base = service_lock_base(self.root, self.uid, args.name)
        if f'{self.uid}/{args.name}' in self.registry() and mount_lock_held(base, wt):
            raise Refusal(f'worktree {args.name} of uid {self.uid} is served by a live FUSE daemon (its lockfile '
                          f'{base}.alive is held, or it is missing and a mount table lists {wt}); unregister refused: '
                          f'`worktree remove {args.name}` unmounts it first')
        fd = self.lock()
        try:
            reg = self.registry()
            gone = reg.pop(f'{self.uid}/{args.name}', None)
            self.inuse_drop(args.name)
            write_json(os.path.join(self.root, 'registry.json'), reg, reserve=self.reserve)
            self.drop_trash_bytes(args.name)  # B6 (slice b6-gaps): the trash accounting goes with the worktree
            lockfile = self.drop_lockfile(args.name)
        finally:
            os.close(fd)
        return [{'unregistered': args.name, 'was': gone, 'lockfile': lockfile}]

    def op_seen(self, args):
        """A reaper pass of the caller over --uppers ended: recorded as
        information only (<layers>/owner-passes.json, "uid:uppers" -> time,
        peer pid, names found, failure), shown as `owner-pass: last at T` by
        `worktree ls` and `status`. Any caller may send it; it changes no
        staleness (stale_registrations uses only the daemon's own watch).
        With --failed the pass did not run to its end."""
        if not args.uppers:
            raise WtError('seen requires -uppers')
        names = sorted(filter(None, (args.names or '').split(',')))
        rec = {'uid': self.uid, 'uppers': args.uppers, 'at': time.time(), 'pid': self.peer_pid,
               'names_found': len(names), 'failed': args.failed or ''}
        fd = self.lock()
        try:
            path = os.path.join(self.root, 'owner-passes.json')
            try:
                with open(path) as f:
                    passes = json.load(f)
            except (OSError, ValueError):
                passes = {}
            passes[f'{self.uid}:{args.uppers}'] = rec
            write_json(path, passes)
        finally:
            os.close(fd)
        return [rec]

    def op_stale(self, args):
        """The caller's stale registrations and owner passes (an operator's
        call: every uid's)."""
        everyone = self.uid == os.getuid()
        out = [e for e in self.stale_registrations() if everyone or e['uid'] == self.uid]
        return out + [p for p in self.owner_passes() if everyone or p['uid'] == self.uid]

    def owner_passes(self):
        try:
            with open(os.path.join(self.root, 'owner-passes.json')) as f:
                passes = json.load(f)
        except (OSError, ValueError):
            return []
        out = []
        for p in sorted(passes.values(), key=lambda p: (p['uid'], p['uppers'])):
            when = datetime.datetime.fromtimestamp(p['at']).isoformat(timespec='seconds')
            out.append({**p, 'name': None, 'health': 'owner-pass',
                        'owner_pass': f'last at {when}' + (f' (failed: {p["failed"]})' if p['failed'] else '')})
        return out

    def stale_registrations(self):
        """Registrations the daemon's registration watch (reaper.go) has
        found missing for more than 2 periods (worktree_reap_interval_seconds):
        the mountpoint directory absent and mounted in no mount namespace.
        Only the daemon's own observation counts, never a client's report.
        Only reported (status, worktree ls); the service removes nothing.
        pinned_bytes: bytes of the chain's layers (shared layers counted in
        full: a hint, not what removal would free)."""
        try:
            with open(os.path.join(self.root, 'missing.json')) as f:
                missing = json.load(f)
        except (OSError, ValueError):
            return []
        out, now = [], time.time()
        chains = self.chains()
        reg = self.registry()
        for key, m in sorted(missing.items()):
            e = reg.get(key)
            age = now - m['missing_since']
            if e is None or age <= 2 * self.reap_interval:
                continue
            layers = chains.get(e['chain'], {}).get('layers', [])
            pinned = sum((self.layer_record(l) or {}).get('bytes', 0) for l in layers)
            out.append({'uid': e['uid'], 'name': e['name'], 'health': 'stale-registration', 'age_seconds': int(age),
                        'chain': e['chain'], 'layers': len(layers), 'pinned_bytes': pinned, 'mountpoint': m['mountpoint'],
                        'hint': f'{m["mountpoint"]} absent and mounted in no mount namespace for {int(age)} s '
                                f'(period {self.reap_interval} s); its owner unregisters it with `worktree remove`'})
        return out

    def private_lock(self, wait=None):
        """The private repository's own lock (never the chain lock: engine
        state syncs and its gc must not stall chain operations, nor wait for
        them). WAIT seconds (WTP_PRIVATE_LOCK_WAIT, default 30), then refused (75)."""
        if wait is None:
            wait = float(os.environ.get('WTP_PRIVATE_LOCK_WAIT') or 30)
        path = f'{self.private}.lock'
        os.makedirs(os.path.dirname(path), exist_ok=True)
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + wait
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    raise Refusal(f'project {self.project}: the engine state lock {path} is held by pids '
                                  f'{lock_holders(path)} for more than {wait} s; refused for now')
                time.sleep(0.05)

    def private_repo(self):
        """The service-private repository of engine states and shadows
        (WTP_PRIVATE_REPO; its root is projects.shadow_root): mode 0700, its
        objects borrowing the canonical ones (alternates), so agents'
        unpublished commits never enter the canonical repository, which every
        reader of the project can read. Created on first use; the caller
        holds private_lock."""
        path = self.private
        if not path:
            raise WtError('no WTP_PRIVATE_REPO: this service has no private repository for engine state')
        if not os.path.isdir(path):
            tmp = f'{path}.tmp-{os.getpid()}'
            shutil.rmtree(tmp, ignore_errors=True)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            run_git(os.path.dirname(path), 'init', '-q', '--bare', tmp)
            with open(os.path.join(tmp, 'objects', 'info', 'alternates'), 'w') as f:
                f.write(os.path.join(os.path.abspath(self.repo), 'objects') + '\n')
            os.chmod(tmp, 0o700)
            os.rename(tmp, path)
        st = os.lstat(path)
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise WtError(f'{path} must be a directory of uid {os.getuid()} with mode 0700; it is '
                          f'{oct(st.st_mode & 0o7777)} of uid {st.st_uid}: engine state is not kept there')
        return path

    def stamp_path(self, name):
        return os.path.join(self.private_repo(), 'overlayfs-pipeline', 'worktrees', f'{name}.json')

    def registered_here(self, name, what):
        """Refuse unless the caller (peer uid) has NAME registered and no
        other uid has: engine state is per name. Reads registry.json without
        the chain lock (it is replaced atomically)."""
        reg = self.registry()
        if f'{self.uid}/{name}' not in reg:
            raise WtError(f'{what}: uid {self.uid} has no registered worktree {name}')
        others = sorted(e['uid'] for e in reg.values() if e['name'] == name and e['uid'] != self.uid)
        if others:
            raise Refusal(f'{what}: the name {name} is registered by uid {others} too; engine state is per name')

    def read_bounded(self, stream, limit, what):
        """All of STREAM, refused (WtError) past LIMIT bytes."""
        chunks, total = [], 0
        while True:
            b = stream.read(1 << 20)
            if not b:
                return b''.join(chunks)
            total += len(b)
            if total > limit:
                raise WtError(f'{what}: more than {limit} bytes (shadow_max_bytes); refused')
            chunks.append(b)

    def op_gitstate(self, args):
        """Add a state of the caller's worktree NAME to its engine states.
        stdin: one JSON line {"refs": {leaf: oid}, "reflog": [oid...],
        "admin": ID} (at most 1 MiB), then a pack of the objects they need
        beyond the published line (at most shadow_max_bytes). The caller's
        registration of NAME is checked before the pack is read. A state
        equal to the newest one only refreshes the time it was last
        checked. Nothing is ever deleted or moved: a new state is a new ref
        (append-only), created with `update-ref` against the all-zero old
        value."""
        base = engine_ref_base(args.name or '')
        line = sys.stdin.buffer.readline(1 << 20)
        try:
            head = json.loads(line)
            refs, admin = head['refs'], head.get('admin') or ''
            reflog = [o for o in head.get('reflog') or [] if isinstance(o, str)][-ENGINE_REFLOG_MAX:]
        except (ValueError, KeyError, TypeError, AttributeError) as e:
            raise WtError(f'gitstate: the request header is not {{"refs": {{...}}, "reflog": [...], "admin": ID}}: {e}')
        if not isinstance(refs, dict):
            raise WtError('gitstate: refs must be a map')
        for leaf, oid in refs.items():
            if not engine_leaf_ok(leaf) or not isinstance(oid, str) or not OID_RE.match(oid) or \
                    subprocess.run(['git', 'check-ref-format', f'{base}/{leaf}'], capture_output=True).returncode:
                raise WtError(f'gitstate: refused entry {leaf!r} -> {oid!r}')
        if 'HEAD' not in refs or not NAME_RE.match(admin) or not all(OID_RE.match(o) for o in reflog):
            # An empty map (the old delete) is refused here too: engine
            # states are never deleted by a client.
            raise WtError('gitstate: a state needs HEAD, valid reflog ids and the admin directory id')
        self.registered_here(args.name, 'gitstate')
        pack = self.read_bounded(sys.stdin.buffer, self.shadow_max_bytes, 'gitstate: the pack')
        fd = self.private_lock()
        try:
            repo = self.private_repo()
            if pack:
                p = subprocess.run(['git', '-C', repo, 'unpack-objects', '-q', '--strict'], input=pack, capture_output=True)
                if p.returncode:
                    raise WtError(f'gitstate: unpack-objects into {repo} failed: {p.stderr.decode(errors="replace").strip()}')
            have = lambda o: subprocess.run(['git', '-C', repo, 'cat-file', '-e', f'{o}^{{commit}}'],
                                            capture_output=True).returncode == 0
            missing = sorted(o for o in set(refs.values()) if not have(o))
            if missing:
                raise WtError(f'gitstate: {repo} lacks commits {[o[:12] for o in missing]}; send them in the pack')
            reflog = [o for o in reflog if have(o)]
            newest = engine_states(repo, args.name, limit=1)
            now = datetime.datetime.now().astimezone().isoformat(timespec='seconds')
            added = None
            if not newest or newest[0]['refs'] != refs or newest[0].get('admin') != admin or \
                    set(newest[0].get('reflog') or []) != set(reflog):
                seq = (newest[0]['seq'] + 1) if newest else 1
                empty = run_git(repo, 'hash-object', '-t', 'tree', '-w', '--stdin', input='').strip()
                parents = []
                for o in list(dict.fromkeys(list(refs.values()) + reflog)):
                    parents += ['-p', o]
                msg = json.dumps({'name': args.name, 'uid': self.uid, 'pid': str(self.peer_pid or ''), 'refs': refs, 'reflog': reflog,
                                  'admin': admin, 'time': now}, sort_keys=True)
                env = dict(os.environ, GIT_AUTHOR_NAME='overlayfs-pipeline', GIT_AUTHOR_EMAIL='overlayfs-pipeline@localhost',
                           GIT_COMMITTER_NAME='overlayfs-pipeline', GIT_COMMITTER_EMAIL='overlayfs-pipeline@localhost')
                commit = run_git(repo, 'commit-tree', empty, *parents, input=msg, env=env).strip()
                added = f'{base}/states/{seq:012d}'
                run_git(repo, 'update-ref', added, commit, '0' * len(commit))
            stamp = self.stamp_path(args.name)
            os.makedirs(os.path.dirname(stamp), exist_ok=True)
            write_json(stamp, {'name': args.name, 'uid': self.uid, 'checked': now, 'checked_ts': time.time()})
        finally:
            os.close(fd)
        return [{'gitstate': args.name, 'added': added, 'checked': now}]

    def engine_summary(self, name):
        """(repo, every valid state newest first, stamp) of NAME; the caller
        holds private_lock."""
        repo = self.private_repo()
        states = engine_states(repo, name)
        try:
            with open(self.stamp_path(name)) as f:
                stamp = json.load(f)
        except (FileNotFoundError, ValueError):
            stamp = {}
        return repo, states, stamp

    @staticmethod
    def entry_of(st):
        return {'seq': st['seq'], 'time': st.get('time'), 'pid': st.get('pid'), 'head': st['refs']['HEAD'],
                'branch': next((k[len('branch/'):] for k in st['refs'] if k.startswith('branch/')), None)}

    def op_gitinfo(self, args):
        """Whether the caller's worktree NAME has an engine state: its
        entries (newest first: seq, time, pid of the appending request,
        HEAD, branch) and when it was last checked (no objects)."""
        engine_ref_base(args.name or '')
        self.registered_here(args.name, 'gitinfo')
        fd = self.private_lock()
        try:
            _, states, stamp = self.engine_summary(args.name)
        finally:
            os.close(fd)
        return [{'name': args.name, 'state': states[0] if states else None, 'states': len(states),
                 'entries': [self.entry_of(st) for st in states], 'checked': stamp.get('checked')}]

    def op_gitread(self, args):
        """The caller's engine state of NAME for restore: one JSON line
        {"state", "history", "stamp"} on stdout, then a pack of the
        recorded commits beyond the published line. "state" is the newest
        valid entry, or with -at SEQ that entry (the owner's way back from a
        bogus append)."""
        engine_ref_base(args.name or '')
        self.registered_here(args.name, 'gitread')
        fd = self.private_lock()
        try:
            repo, states, stamp = self.engine_summary(args.name)
            if args.at:
                picked = [st for st in states if st['seq'] == int(args.at)]
                if not picked:
                    raise WtError(f'gitread: {args.name} has no engine entry {args.at} (entries: '
                                  f'{[st["seq"] for st in states]})')
                states = picked + [st for st in states if st is not picked[0]]
            pack = b''
            if states:
                tip = self.published()
                oids = set(states[0]['refs'].values()) | set(states[0].get('reflog') or [])
                revs = ''.join(f'{o}\n' for o in sorted(oids)) + (f'^{tip}\n' if tip else '')
                p = subprocess.run(['git', '-C', repo, 'pack-objects', '--revs', '--stdout', '-q'], input=revs.encode(),
                                   capture_output=True)
                if p.returncode:
                    raise WtError(f'gitread: pack-objects in {repo} failed: {p.stderr.decode(errors="replace").strip()}')
                pack = p.stdout
        finally:
            os.close(fd)
        hist = [self.entry_of(st) for st in states[:10]]
        sys.stdout.buffer.write(json.dumps({'state': states[0] if states else None, 'history': hist,
                                            'stamp': stamp}).encode() + b'\n' + pack)
        sys.stdout.buffer.flush()
        return []

    def op_shadowgc(self, args):
        """Maintenance of the private repository (the daemon, every round):
        while it is larger than shadow_max_bytes, the oldest engine states
        go first (one audit line each in <repo>/overlayfs-pipeline/audit.jsonl,
        the newest state of a name last); then gc packs and prunes what no
        state reaches."""
        if not self.private or not os.path.isdir(self.private):
            return []
        fd = self.private_lock()
        try:
            repo = self.private_repo()
            audit = os.path.join(repo, 'overlayfs-pipeline', 'audit.jsonl')
            os.makedirs(os.path.dirname(audit), exist_ok=True)
            dropped = []
            run_git(repo, 'gc', '-q', '--prune=now')
            size = dir_bytes(repo)
            while size > self.shadow_max_bytes:
                out = run_git(repo, 'for-each-ref', '--format=%(refname) %(objectname) %(committerdate:unix)',
                              f'{ENGINE_REFS}/')
                states = []
                for l in out.splitlines():
                    ref, commit, when = l.split()
                    name, seq = ref[len(ENGINE_REFS) + 1:].rsplit('/states/', 1)
                    states.append((ref, commit, int(when), name, int(seq)))
                if not states:
                    break
                newest = {}
                for st in states:
                    newest[st[3]] = max(newest.get(st[3], 0), st[4])
                # Oldest first; a name's newest state only after every older one.
                order = sorted(states, key=lambda st: (st[4] == newest[st[3]], st[2], st[4]))
                batch = order[:max(1, len(order) // 4)]
                for ref, commit, when, name, seq in batch:
                    run_git(repo, 'update-ref', '-d', ref, commit)
                    rec = {'ts': datetime.datetime.now().isoformat(timespec='seconds'), 'event': 'engine-state-dropped',
                           'name': name, 'ref': ref, 'commit': commit, 'size_bytes': size,
                           'shadow_max_bytes': self.shadow_max_bytes}
                    with open(audit, 'a') as f:
                        f.write(json.dumps(rec, sort_keys=True) + '\n')
                    print(f'worktree service: engine state {ref} dropped: {repo} holds {size} bytes, over '
                          f'shadow_max_bytes {self.shadow_max_bytes}', file=sys.stderr)
                    dropped.append(ref)
                run_git(repo, 'gc', '-q', '--prune=now')
                size = dir_bytes(repo)
        finally:
            os.close(fd)
        return [{'shadowgc': repo, 'bytes': size, 'dropped': dropped}]

    def op_list(self, args):
        """The registrations, from the service's record; with the trash bytes
        their owners reported (the registry, slice trash)."""
        chains = self.chains()
        reg, tb = self.registry(), self.trash_bytes()
        return [{'uid': e['uid'], 'name': e['name'], 'base': e.get('base'), 'chain': e.get('chain'),
                 'state': e.get('state'), 'discovered': bool(e.get('discovered')), 'seen': e.get('seen'), 'depth': len(chains.get(e.get('chain'), {}).get('layers', [])),
                 **({'uppers': reg[k]['uppers']} if 'uppers' in reg.get(k, {}) else {}),
                 **({'trash_bytes': tb[k]} if k in tb else {})}
                for k, e in sorted((self.inuse() or {}).items()) if not e.get('discovered')]

    def op_extend(self, args):
        """One delta layer per published commit since the newest chained one."""
        tip = self.published()
        if not tip:
            return []
        fd = self.lock()
        try:
            hang = os.environ.get('WTP_TEST_HANG')
            if hang:
                # Test hook: a descendant that never returns while the chain
                # lock is held, as a hung git call would.
                subprocess.run([sys.executable, '-c', 'import time; time.sleep(3600)', hang])
            if self.chain_for(tip):
                return [{'extended': 0, 'tip': tip}]
            history = self.git('rev-list', '--first-parent', '--max-count=256', tip).split()
            start = next((i for i, o in enumerate(history) if self.chain_for(o)), None)
            todo = [tip] if start is None else list(reversed(history[:start]))
            for oid in todo:
                cid, _ = self.ensure(oid)
            return [{'extended': len(todo), 'tip': tip, 'chain': cid}]
        finally:
            os.close(fd)

    def op_compact(self, args):
        """A new flat base for the published tip when its chain is too deep or
        its deltas too large; the old chain stays while worktrees use it."""
        tip = self.published()
        if not tip:
            return []
        fd = self.lock()
        try:
            got = self.chain_for(tip)
            if got is None or not self.needs_flat(got[1]['layers']):
                return [{'compacted': False, 'tip': tip}]
            lname = f'base-{tip}'
            self.add_layer([], lname, None, tip)
            cid = self.save_chain(tip, [lname])
            return [{'compacted': True, 'tip': tip, 'chain': cid, 'old_chain': got[0]}]
        finally:
            os.close(fd)

    def op_gc(self, args):
        """Remove chains no live worktree uses (except the published tip's
        newest), then layers no remaining chain uses. The roots come from the
        service's in-use record (R5), which only registrations and recover
        change; registry.json, which clients' requests shape, is never read
        here. Without a readable record no chain is removed."""
        fd = self.lock()
        try:
            inuse = self.inuse()
            chains = self.chains()
            complete, mounts = self.mount_scan()
            unresolved, refusal = [], None
            if inuse is not None:
                # Every mount is accounted for before anything is removed: one
                # the record lacks (an emptied record, a mount in another
                # namespace) counts with the chain its lowerdir names. gc
                # decides from this; only recover and registrations write it.
                self.discover(inuse, mounts, time.time())
            if inuse is None:
                refusal = (f'the in-use record {self.inuse_path()} is missing or unreadable; '
                           'no chain is removed until recover rebuilds it')
            elif not complete:
                refusal = 'the mounts of other namespaces were not scanned (WTP_MOUNT_SCAN); no chain is removed'
            unresolved = [{'unattributed': mp, 'action': 'gc removes nothing',
                           'message': f'unattributed mount at {mp}: run worktree recover'}
                          for mp in self.unattributed(inuse or {}, mounts)]
            if refusal or unresolved:
                # Fail closed (R5): which chains are in use is not known.
                keep = set(chains)
                for line in ([refusal] if refusal else []) + [u['message'] for u in unresolved]:
                    print(f'worktree service: gc: {line}', file=sys.stderr)
            else:
                keep = {e['chain'] for e in inuse.values() if e.get('chain')}
            tip = self.published()
            tipchain = self.chain_for(tip) if tip else None
            if tipchain:
                keep.add(tipchain[0])
            drop_chains = sorted(set(chains) - keep)
            used = {l for cid in keep if cid in chains for l in chains[cid]['layers']} | self.pinned()
            # Temporaries of write_json (<file>.tmp-PID, a plain file or a
            # reserve spare) under layers/, chains/ and the root: every writer
            # of these runs under this lock, so any one seen here was left by a
            # killed writer (its file is the old version or absent). Never
            # taken for a layer (it made gc fail on every round).
            temps = sorted(os.path.join(d, e) for d in (self.layer_dir(''), os.path.join(self.root, 'chains'), self.root)
                           for e in os.listdir(d) if '.json.tmp-' in e and not e.startswith('.store-op.json.'))
            drop_layers = sorted(e for e in os.listdir(self.layer_dir(''))
                                 if not e.endswith('.json') and not e.startswith('.') and '.json.tmp-' not in e
                                 and e not in used)
            # A layer build's temporary directory (.<lname>.tmp): builds run
            # under this lock, so any one seen here was left by a build that
            # was killed; its files' links would keep their objects forever.
            dead_tmp = sorted(e for e in os.listdir(self.layer_dir(''))
                              if e.startswith('.') and e.endswith('.tmp') and os.path.isdir(self.layer_dir(e)))
            if args.apply:
                self.op_started('gc')
                for t in temps:
                    os.remove(t)
                    self.kill_point('gc-temp')
                # Temporaries of writers that do not hold this lock (trash-bytes,
                # owner passes, git-state stamps) and a killed creation of the
                # private repository: only once unchanged for TEMP_AGE_SECONDS.
                aged = [self.root, os.path.join(self.root, 'trash-bytes')]  # root: chains.inuse, owner-passes.json
                if self.private:
                    aged.append(os.path.join(self.private, 'overlayfs-pipeline', 'worktrees'))
                for t in stale_temps(aged):
                    os.remove(t)
                # B6 (slice b6-gaps): trash-bytes entries of names no longer
                # registered (a kill between the report and the unregister).
                for f in self.sweep_trash_bytes():
                    print(f'worktree service: gc: trash-bytes entry of an unregistered name removed: {f}',
                          file=sys.stderr)
                if self.private and os.path.isdir(os.path.dirname(self.private)):
                    base = os.path.basename(self.private) + '.tmp-'
                    for e in os.listdir(os.path.dirname(self.private)):
                        full = os.path.join(os.path.dirname(self.private), e)
                        if e.startswith(base) and time.time() - os.lstat(full).st_mtime >= TEMP_AGE_SECONDS:
                            shutil.rmtree(full, ignore_errors=True)
                # B6 (slice lists3): store_shadow's TemporaryDirectory
                # (.shadow-*, under private_lock, not this lock) left by a
                # killed service request: only once unchanged for TEMP_AGE_SECONDS.
                for e in os.listdir(self.root):
                    full = os.path.join(self.root, e)
                    if e.startswith('.shadow-') and os.path.isdir(full) and not os.path.islink(full) \
                            and time.time() - os.lstat(full).st_mtime >= TEMP_AGE_SECONDS:
                        shutil.rmtree(full, ignore_errors=True)
                for e in dead_tmp:
                    shutil.rmtree(self.layer_dir(e))
                for cid in drop_chains:
                    os.remove(os.path.join(self.root, 'chains', cid + '.json'))
                    self.kill_point('gc-chain')  # its layers go in the next round
                for l in drop_layers:
                    rec = self.layer_dir(l) + '.json'
                    if os.path.exists(rec):
                        os.remove(rec)  # the record first: never a record without its layer
                    self.kill_point('gc-record')
                    shutil.rmtree(self.layer_dir(l))
                    self.kill_point('gc-layer')
            if args.apply:
                self.sweep_relink()  # a killed dedup's staged link holds an object
        finally:
            self.op_finished()
            os.close(fd)
        # Blob objects no layer links any more (only the store holds them); a
        # temporary a killed store_object left has one link too. The walk of
        # the whole object store runs WITHOUT the chain lock, so creates and
        # ensures never wait for it; only the candidates it found are checked
        # again and removed under the lock (layer builds link objects under
        # it, so a link count read there is exact).
        objects = os.path.join(self.root, 'objects')
        candidates = []
        for dirpath, _, filenames in os.walk(objects):
            for n in filenames:
                full = os.path.join(dirpath, n)
                try:
                    if os.lstat(full).st_nlink == 1:
                        candidates.append(full)
                except OSError:
                    continue
        drop_objects = 0
        if not args.apply:
            drop_objects = len(candidates)
        elif candidates:
            fd = self.lock()
            try:
                self.op_started('gc')
                for full in candidates:
                    try:
                        if os.lstat(full).st_nlink != 1:
                            continue  # linked by a layer since the walk
                    except FileNotFoundError:
                        continue
                    os.remove(full)
                    drop_objects += 1
                    self.kill_point('gc-object')
            finally:
                self.op_finished()
                os.close(fd)
        verb = 'removed' if args.apply else 'would remove'
        return (unresolved + [{'chain': c, 'action': verb} for c in drop_chains]
                + [{'layer': l, 'action': verb} for l in drop_layers]
                + [{'dead_build': e, 'action': verb} for e in dead_tmp]
                + [{'temporary': os.path.relpath(t, self.root), 'action': verb} for t in temps]
                + ([{'objects': drop_objects, 'action': verb}] if drop_objects else []))

    def op_started(self, op):
        """Mark a store operation (build, dedup, gc) as running: a mark left
        behind means it was killed, and recover then verifies every chain."""
        write_json(os.path.join(self.root, '.store-op.json'), {'op': op, 'pid': os.getpid()}, reserve=self.reserve,
                   after_temp=lambda: self.kill_point('store-op-mark'))
        self._marked = True

    def op_finished(self):
        """Clear the mark this process set, on every exit but a kill (gpt P1:
        a build refused by admission left it, and recover then re-verified
        every chain after each refused extend)."""
        if not getattr(self, '_marked', False):
            return
        self._marked = False
        p = os.path.join(self.root, '.store-op.json')
        if os.path.exists(p):
            os.remove(p)

    def op_recover(self, args):
        """The automatic rerun of the store's operations (R4 without a
        journal). The daemon runs it first in every maintenance round and at
        its start; the gc -apply of the same round removes what a killed
        layer build, dedup or gc left (staged links, .tmp layer directories,
        layers without a completion record, objects only the store links),
        and a killed build is redone by extend. This pass adds what gc cannot
        tell: when an operation was killed (its mark, or the temporary of a
        mark being written, is left), every complete chain is verified, and
        the kill is logged. The verify reads pinned layers without the chain
        lock (as verify does). It runs before gc, whose own mark would replace
        the killed one."""
        fd = self.lock()
        try:
            # The in-use record from reality before any gc of this round (the
            # daemon's first round runs at its start): rebuilt when lost, mounts
            # no entry claims added, entries whose worktree is proven gone
            # removed (reconcile).
            self.reconcile()
            mark = os.path.join(self.root, '.store-op.json')
            # A kill inside write_json of the mark itself leaves only its
            # temporary: an operation was starting, so it counts as killed.
            temps = [n for n in os.listdir(self.root) if n.startswith('.store-op.json.tmp-')]
            for n in temps:
                os.remove(os.path.join(self.root, n))
            if not os.path.exists(mark) and not temps:
                return [{'killed_op': None}]
            killed = json.load(open(mark)).get('op') if os.path.exists(mark) else 'starting'
            chains = {cid: c for cid, c in self.chains().items() if all(self.layer_record(l) for l in c['layers'])}
            pin_fd, pin_path = self.pin({l for c in chains.values() for l in c['layers']})
            if os.path.exists(mark):
                os.remove(mark)
        finally:
            os.close(fd)
        try:
            out = {'killed_op': killed, 'verified': len(self.verify_chains(chains))}
        finally:
            os.remove(pin_path)
            os.close(pin_fd)
        print(f'worktree service: recover: killed_op={killed} verified={out["verified"]}', file=sys.stderr)
        return [out]

    def relink_dir(self):
        """Where dedup stages its links: in the store's root, never inside a
        layer, so a name made before a crash is never visible in a view."""
        return os.path.join(self.root, '.relink')

    def sweep_relink(self):
        """Remove links a killed dedup left staged (the startup sweep of dedup
        and gc)."""
        d = self.relink_dir()
        gone = 0
        if os.path.isdir(d):
            for n in os.listdir(d):
                os.remove(os.path.join(d, n))
                gone += 1
        return gone

    def op_dedup(self, args):
        """Re-link existing layers onto the blob store (layers built before it
        hold their own copy of every file, with whatever metadata they got).
        Each regular file of a complete layer whose content hashes to the blob
        its layer's commit names (hashed before anything is changed; a file
        that does not is left alone and reported) becomes a hard link to the
        object (mode, blob, path_times at the layer's commit). A missing object
        is created fresh from git's blob, never by adopting the old inode, so
        no old mode, mtime or xattr reaches the store. The link is made under
        .relink/ in the store root and renamed over the file: a crash leaves
        at most a staged link outside every layer, swept by the next dedup or
        gc. Every chain is verified after. -apply performs it."""
        fd = self.lock()
        try:
            swept = self.sweep_relink() if args.apply else 0
            before = self.real_bytes()
            plan = []  # (file, mode, blob, mtime)
            for e in sorted(os.listdir(self.layer_dir(''))):
                if e.endswith('.json') or e.startswith('.'):
                    continue
                rec = self.layer_record(e)
                if rec is None:
                    continue
                entries, _ = tree_index(self.repo, rec['to'])
                times = self.path_times(rec['to'])
                stamp = int(self.git('show', '-s', '--format=%ct', rec['to']).strip()) * 10**9
                top = self.layer_dir(e)
                for dirpath, _, filenames in os.walk(top):
                    for n in filenames:
                        full = os.path.join(dirpath, n)
                        p = os.path.relpath(full, top)
                        st = os.lstat(full)
                        if not stat.S_ISREG(st.st_mode) or n.startswith('.wh.') or p not in entries:
                            continue
                        m, oid = entries[p]
                        if m not in ('100644', '100755'):
                            continue
                        t = times.get(p, stamp)
                        obj = self.object_path(m, oid, t)
                        if os.path.exists(obj) and os.path.samefile(obj, full):
                            continue
                        plan.append((full, m, oid, t))
            # Hashed first: nothing is relinked onto a blob its file does not hold.
            hashes = hash_paths([x[0] for x in plan], self.repo)
            mismatched = [x[0] for x, h in zip(plan, hashes) if h != x[2]]
            plan = [x for x, h in zip(plan, hashes) if h == x[2]]
            missing = list({(m, oid, t): (full, m, oid, t) for full, m, oid, t in plan
                            if not os.path.exists(self.object_path(m, oid, t))}.values())
            out = [{'relinked': len(plan), 'created': len(missing), 'mismatched': len(mismatched),
                    'mismatched_files': mismatched[:20], 'swept': swept, 'bytes_before': before}]
            if args.apply:
                self.op_started('dedup')
                for (_, m, oid, t), data in self.cat_blobs(missing):
                    self.store_object(m, oid, data, t)
                    self.kill_point('dedup-created')
                os.makedirs(self.relink_dir(), mode=0o700, exist_ok=True)
                staged = os.path.join(self.relink_dir(), f'link-{os.getpid()}')
                touched = set()
                for full, m, oid, t in plan:
                    os.link(self.object_path(m, oid, t), staged)
                    self.kill_point('dedup-link')
                    os.rename(staged, full)
                    touched.add(os.path.dirname(full))
                for d in sorted(touched):
                    fsync_dir(d)
                out[0]['bytes_after'] = self.real_bytes()
        finally:
            self.op_finished()
            os.close(fd)
        if args.apply:
            out += self.op_verify(args)
        return out

    def op_verify(self, args):
        """Verify every complete chain without holding the chain lock for the
        whole read (825 s on the live layers, over lock_timeout): under the
        lock the chains are read and their layers pinned (gc keeps pinned
        layers, so a gc meanwhile cannot remove what this reads), then the
        lock is released for the reading."""
        fd = self.lock()
        try:
            chains = {cid: c for cid, c in self.chains().items() if all(self.layer_record(l) for l in c['layers'])}
            pin_fd, pin_path = self.pin({l for c in chains.values() for l in c['layers']})
        finally:
            os.close(fd)
        hold = os.environ.get('WTP_TEST_VERIFY_HOLD')  # test hook: verify paused after pinning
        while hold and os.path.exists(hold):
            time.sleep(0.05)
        try:
            return self.verify_chains(chains)
        finally:
            os.remove(pin_path)
            os.close(pin_fd)

    def pin(self, layers):
        """Pin LAYERS against gc while this process lives: pins/<pid>-<ns>.json
        held with a shared flock (a pid alone is no identity: each request
        runs in its own PID namespace). Returns the open descriptor; closing
        it ends the pin. Made under the chain lock, as gc reads pins."""
        d = os.path.join(self.root, 'pins')
        os.makedirs(d, mode=0o755, exist_ok=True)
        path = os.path.join(d, f'{os.getpid()}-{time.time_ns()}.json')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o644)
        fcntl.flock(fd, fcntl.LOCK_SH)
        os.write(fd, json.dumps({'layers': sorted(layers)}).encode())
        return fd, path

    def pinned(self):
        """Layers live pins hold; a pin nobody holds (its process ended) is
        removed. Called under the chain lock."""
        d = os.path.join(self.root, 'pins')
        out = set()
        for n in os.listdir(d) if os.path.isdir(d) else []:
            path = os.path.join(d, n)
            try:
                fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
            except FileNotFoundError:
                continue
            try:
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    os.remove(path)  # nobody holds it
                except BlockingIOError:
                    out |= set(json.loads(os.read(fd, 1 << 26) or b'{}').get('layers', []))
            finally:
                os.close(fd)
        return out

    def verify_chains(self, chains=None):
        out = []
        for cid, c in (self.chains() if chains is None else chains).items():
            if not all(self.layer_record(l) for l in c['layers']):
                continue  # incomplete: never handed out (chain_for), rebuilt by ensure
            n = self.verify_view(self.lowers(c), c['oid'], recorded=self.top_gitlinks(c))
            out.append({'chain': cid, 'oid': c['oid'], 'depth': len(c['layers']), 'files': n, 'verify': 'ok'})
        return out


    # -- R8: shadows, in the service-private repository
    def shadow_audit(self, name, event, **fields):
        """The service's own record of shadow refusals (<layers>/shadow-audit.jsonl)."""
        with open(os.path.join(self.root, 'shadow-audit.jsonl'), 'a') as f:
            f.write(json.dumps({'ts': datetime.datetime.now().isoformat(timespec='seconds'), 'uid': self.uid,
                                'project': self.project, 'name': name, 'event': event, **fields},
                               sort_keys=True) + '\n')

    def shadow_refuse(self, name, why):
        self.shadow_audit(name, 'shadow-refused', reason=why)
        raise WtError(f'shadow of {name} refused: {why}')

    @staticmethod
    def shadow_tips(repo):
        """ref -> (commit, Shadow-Bytes) of every shadow in REPO."""
        out = run_git(repo, 'for-each-ref', '--format=%(refname)%00%(objectname)%00%(contents)%00', SHADOW_REF)
        tips = {}
        for rec in out.split('\0\n'):
            parts = rec.split('\0')
            if len(parts) < 3 or not parts[0]:
                continue
            trailers = dict(l.split(': ', 1) for l in parts[2].splitlines() if l.startswith('Shadow-') and ': ' in l)
            tips[parts[0]] = (parts[1], int(trailers.get('Shadow-Bytes', 0) or 0))
        return tips

    def op_shadow(self, args):
        """R8: store the peer's staged snapshot of worktree NAME
        (<root>/.overlayfs-pipeline-shadow-<peer uid>/<project>/<name>.snap,
        written by the client's `worktree shadow`) in the private repository
        as refs/overlayfs-pipeline/shadow/<peer uid>/<name>, and push that ref
        to every remote of the canonical repository when it changed.

        The staging directory belongs to the client, so nothing in it is
        trusted: it must be owned by the peer uid, the manifest must name this
        uid, project and worktree, every staged file is named by a bare
        decimal entry name (one component, no '/', opened O_NOFOLLOW relative
        to the data directory: it cannot resolve outside it) and is copied
        into a service-owned file before hashing; paths are checked as tree
        paths. Anything else is refused whole and audited.

        The commit: tree = the worktree's content (base + changes), parents =
        [base, a commit of the index tree, the previous shadow] -- so a new
        shadow is a fast-forward of the old one and is pushed without force.
        Same content, index and metadata as the previous shadow: no commit,
        no push."""
        name = args.name or ''
        if not NAME_RE.match(name):
            raise WtError(f'shadow: bad name {name!r}')
        lock = self.private_lock()
        try:
            return self.store_shadow(name)
        finally:
            os.close(lock)

    def store_shadow(self, name):
        """op_shadow's work; the caller holds private_lock."""
        snap = os.path.join(shadow_root(self.mount_root, self.uid, self.project), f'{name}.snap')
        repo = self.private_repo()
        ref = shadow_ref(self.uid, name)
        try:
            dfd = openat2_beneath(None, snap, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        except OSError as e:
            raise WtError(f'shadow: no staged snapshot of {name} at {snap}: {e.strerror}')
        try:
            if os.fstat(dfd).st_uid != self.uid:
                self.shadow_refuse(name, f'{snap} is not owned by the requesting uid {self.uid}')
            mfd = openat2_beneath(dfd, 'manifest.json', os.O_RDONLY | os.O_CLOEXEC)
            with os.fdopen(mfd) as fh:
                m = json.load(fh)
            if (m.get('uid'), m.get('project'), m.get('name')) != (self.uid, self.project, name):
                self.shadow_refuse(name, f'the manifest names uid {m.get("uid")} project {m.get("project")} worktree '
                                         f'{m.get("name")}, the request uid {self.uid} project {self.project} worktree {name}')
            files, index = m['files'], m['index']
            staged = list(files.items()) + list(index.items())

            def bad(rel, e, kind):
                """Why entry E of KIND ('files' or 'index') is not well formed, or None."""
                if not isinstance(e, dict):
                    return 'not an object'
                if kind == 'files' and 'link' in e:
                    return None if isinstance(e['link'], str) and set(e) <= {'link'} else 'a link entry holds only a string target'
                if kind == 'index' and e.get('mode') == '0':
                    return None
                if kind == 'index' and e.get('mode') == '160000':
                    return None if re.fullmatch(r'[0-9a-f]{40}', str(e.get('oid'))) else f'gitlink oid {e.get("oid")!r}'
                if kind == 'index' and e.get('mode') not in ('100644', '100755', '120000'):
                    return f'mode {e.get("mode")!r}'
                if kind == 'files' and not isinstance(e.get('mode'), int):
                    return f'mode {e.get("mode")!r} is not an integer'
                d, size = e.get('data'), e.get('size')
                if not (isinstance(d, int) and 0 <= d < 1 << 30):
                    return f'data {d!r} is not an entry of the staging directory (a bare decimal name)'
                if not (isinstance(size, int) and size >= 0):
                    return f'size {size!r}'
                return None

            for kind, group in (('files', files), ('index', index)):
                for rel, e in group.items():
                    check_tree_path(rel)
                    why = bad(rel, e, kind)
                    if why:
                        self.shadow_refuse(name, f'manifest {kind} entry {rel!r}: {why}')
            total = sum(int(e.get('size') or 0) for _, e in staged)
            if total > self.shadow_worktree_max_bytes:
                raise Refusal(f'shadow of {name}: {total} bytes, over shadow_worktree_max_bytes '
                              f'{self.shadow_worktree_max_bytes}; refused whole (never truncated), the previous shadow '
                              f'{ref} stays')
            used = dir_bytes(repo)
            if used + total > self.shadow_max_bytes:
                raise Refusal(f'shadow of {name}: {total} bytes, with the private repository {repo} at {used} bytes over '
                              f'shadow_max_bytes {self.shadow_max_bytes}; refused whole, the previous shadow {ref} stays')
            tips = self.shadow_tips(repo)
            base = self.resolve(m['base'])
            data = openat2_beneath(dfd, 'data', os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
            try:
                with tempfile.TemporaryDirectory(dir=self.root, prefix='.shadow-') as tmp:
                    copies = {}

                    # The caps are charged from what is really stored: the
                    # bytes copied for a staged file, the target's bytes for
                    # a link (a manifest's sizes are the client's word).
                    budget = min(self.shadow_worktree_max_bytes, self.shadow_max_bytes - used)
                    charged = [0]

                    def charge(rel, n):
                        charged[0] += n
                        if charged[0] > budget:
                            self.shadow_refuse(name, f'{rel} brings the stored bytes to {charged[0]}, over the remaining budget '
                                                     f'{budget} (shadow_worktree_max_bytes {self.shadow_worktree_max_bytes}, '
                                                     f'shadow_max_bytes {self.shadow_max_bytes} with the private repository '
                                                     f'at {used} bytes); refused '
                                                     f'whole, the previous shadow {ref} stays')

                    def blob(rel, e):
                        """The oid of staged entry E, written into the private repository."""
                        if 'link' in e:
                            target = e['link'].encode()
                            charge(rel, len(target))
                            p = subprocess.run(['git', '-C', repo, 'hash-object', '-w', '--stdin'],
                                               input=target, capture_output=True)
                            if p.returncode:
                                raise WtError(f'shadow: git hash-object of a link target failed: {p.stderr.decode().strip()}')
                            return p.stdout.decode().strip()
                        copy = os.path.join(tmp, f'f{len(copies)}')
                        try:
                            fd = openat2_beneath(data, str(e['data']), os.O_RDONLY | os.O_CLOEXEC)
                        except OSError as err:
                            self.shadow_refuse(name, f'staged {rel}: {err.strerror}')
                        n = 0
                        with os.fdopen(fd, 'rb') as src, open(copy, 'wb') as dst:
                            if not stat.S_ISREG(os.fstat(src.fileno()).st_mode):
                                self.shadow_refuse(name, f'staged {rel} is not a regular file')
                            while True:
                                buf = src.read(min(1 << 20, max(1, budget - charged[0] - n + 1)))
                                if not buf:
                                    break
                                dst.write(buf)
                                n += len(buf)
                                if charged[0] + n > budget:
                                    break  # charged below: refused without reading the rest
                        charge(rel, n)
                        if n != e['size']:
                            self.shadow_refuse(name, f'staged {rel} has {n} bytes, the manifest {e["size"]}')
                        copies[copy] = rel
                        return run_git(repo, 'hash-object', '-w', '--no-filters', copy).strip()

                    def tree(entries, gone):
                        env = dict(os.environ, GIT_INDEX_FILE=os.path.join(tmp, f'index{len(copies)}-{len(entries)}'))
                        run_git(repo, 'read-tree', base, env=env)
                        drop = []
                        for p in gone:
                            drop += [x for x in run_git(repo, 'ls-files', '-z', '--', f':(literal){p}', env=env).split('\0') if x]
                        # Mode 0 in --index-info removes the entry (a bare
                        # repository refuses --force-remove: it needs a work tree).
                        info = [f'0 {"0" * 40}\t{p}' for p in drop] + entries
                        if info:
                            run_git(repo, 'update-index', '-z', '--add', '--index-info', input='\0'.join(info) + '\0', env=env)
                        return run_git(repo, 'write-tree', env=env).strip()

                    work = []
                    for rel, e in sorted(files.items()):
                        mode = '120000' if 'link' in e else '100755' if int(e['mode']) & 0o111 else '100644'
                        work.append(f'{mode} {blob(rel, e)}\t{rel}')
                    wtree = tree(work, list(m['deleted']) + list(m['opaque']))
                    idx = []
                    for rel, e in sorted(index.items()):
                        mode = str(e['mode'])
                        if mode == '0':
                            idx.append(f'0 {"0" * 40}\t{rel}')
                        elif mode == '160000':
                            if not re.fullmatch(r'[0-9a-f]{40}', str(e.get('oid'))):
                                self.shadow_refuse(name, f'index gitlink {rel!r}: bad oid {e.get("oid")!r}')
                            idx.append(f'160000 {e["oid"]}\t{rel}')
                        elif mode in ('100644', '100755', '120000'):
                            idx.append(f'{mode} {blob(rel, e)}\t{rel}')
                        else:
                            self.shadow_refuse(name, f'index entry {rel!r}: mode {mode!r}')
                    itree = tree(idx, [])
                    total = charged[0]  # what is stored, not what the manifest says
            finally:
                os.close(data)
        finally:
            os.close(dfd)
        modes = {rel: oct(int(e['mode'])) for rel, e in files.items()
                 if 'link' not in e and int(e['mode']) & 0o7777 not in (0o644, 0o755)}
        meta = {'Shadow-Head': m['head'], 'Shadow-Base': base, 'Shadow-Modes': json.dumps(modes, sort_keys=True)}
        prev = tips.get(ref, (None, 0))[0]
        rec = {'name': name, 'ref': ref, 'repo': repo, 'base': base, 'bytes': total, 'files': len(files),
               'deleted': len(m['deleted']), 'ignored': m['ignored'], 'pushed': [], 'push_errors': {}}
        if prev:
            old = run_git(repo, 'log', '-1', '--format=%T%n%P%n%B', prev).splitlines()
            parents = old[1].split()
            old_meta = dict(l.split(': ', 1) for l in old[2:] if l.startswith('Shadow-') and ': ' in l)
            same = old[0] == wtree and len(parents) >= 2 and parents[0] == base and \
                run_git(repo, 'rev-parse', parents[1] + '^{tree}').strip() == itree and \
                all(old_meta.get(k) == v for k, v in meta.items())
            if same:
                rec.update(commit=prev, unchanged=True)
                return [rec]
        icommit = run_git(repo, 'commit-tree', itree, '-p', base, input=f'index of worktree {name}\n', env=SHADOW_GIT_ENV).strip()
        msg = (f'shadow of worktree {name} (uid {self.uid})\n\n' + ''.join(f'{k}: {v}\n' for k, v in meta.items()) +
               f'Shadow-Bytes: {total}\nShadow-Files: {len(files)}\nShadow-Deleted: {len(m["deleted"])}\n'
               f'Shadow-Ignored: {m["ignored"]}\nShadow-Taken: {m["taken"]}\n')
        commit = run_git(repo, 'commit-tree', wtree, '-p', base, '-p', icommit, *(['-p', prev] if prev else []),
                         input=msg, env=SHADOW_GIT_ENV).strip()
        run_git(repo, 'update-ref', ref, commit, prev or '0' * 40)
        rec['commit'] = commit
        for remote in self.git('remote').split():
            url = self.git('remote', 'get-url', remote).strip()
            p = subprocess.run(['git', '-C', repo, 'push', '-q', url, f'{ref}:{ref}'], capture_output=True, text=True)
            if p.returncode:
                rec['push_errors'][remote] = p.stderr.strip()
            else:
                rec['pushed'].append(remote)
        return [rec]

    def shadow_commit(self, name):
        repo = self.private
        if not os.path.isdir(repo):
            return repo, None
        p = subprocess.run(['git', '-C', repo, 'rev-parse', '--verify', '--quiet', shadow_ref(self.uid, name) + '^{commit}'],
                           capture_output=True, text=True)
        return repo, (p.stdout.strip() or None)

    def op_shadowinfo(self, args):
        """The peer's shadow of NAME: commit, age, bytes and trailers (the
        private repository is the service's: clients ask through here)."""
        repo, commit = self.shadow_commit(args.name or '')
        if not commit:
            return [{'name': args.name, 'ref': shadow_ref(self.uid, args.name), 'repo': repo, 'commit': None}]
        lines = run_git(repo, 'log', '-1', '--format=%ct%n%B', commit).splitlines()
        trailers = dict(l.split(': ', 1) for l in lines[1:] if l.startswith('Shadow-') and ': ' in l)
        return [{'name': args.name, 'ref': shadow_ref(self.uid, args.name), 'repo': repo, 'commit': commit,
                 'age_s': max(0, int(time.time()) - int(lines[0])), 'trailers': trailers}]

    def op_shadowget(self, args):
        """The peer's shadow of NAME for `worktree restore`: a header record,
        then one record per path the worktree's content changes against the
        base ('work') and per index entry that differs from the base
        ('index'), blob contents base64-encoded."""
        info = self.op_shadowinfo(args)[0]
        commit = info['commit']
        if not commit:
            return [info]
        repo = info['repo']
        base, icommit = run_git(repo, 'rev-parse', commit + '^1', commit + '^2').split()
        out = [info]
        for kind, top in (('work', commit), ('index', icommit)):
            recs = run_git(repo, 'diff-tree', '-r', '-z', '--no-renames', base, top).split('\0')
            for i in range(0, len(recs) - 1, 2):
                _, mode, _, oid, st = recs[i].lstrip(':').split()
                r = {'kind': kind, 'path': recs[i + 1], 'mode': mode, 'oid': oid, 'status': st}
                if st != 'D' and mode != '160000':
                    r['data'] = base64.b64encode(subprocess.run(['git', '-C', repo, 'cat-file', 'blob', oid],
                                                                capture_output=True, check=True).stdout).decode()
                out.append(r)
        return out


def service_main(argv):
    ap = argparse.ArgumentParser(prog='worktree.py service')
    ap.add_argument('op')
    ap.add_argument('--base')
    ap.add_argument('--name')
    ap.add_argument('--chain')
    ap.add_argument('--uppers')
    ap.add_argument('--names')
    ap.add_argument('--failed')
    ap.add_argument('--at')
    ap.add_argument('--bytes')
    ap.add_argument('--apply', action='store_true')
    args = ap.parse_args(argv)
    try:
        c = Chain()
        for rec in getattr(c, 'op_' + args.op)(args):
            print(json.dumps(rec, sort_keys=True), flush=True)
        return 0
    except Refusal as e:
        print(f'worktree service: {e}', file=sys.stderr)
        return 75
    except WtError as e:
        print(f'worktree service: {e}', file=sys.stderr)
        return 1


# ===================================================================== client
class Legacy:
    """The configuration of overlay-worktree's wt (the import source)."""

    def __init__(self, path):
        if not os.path.exists(path):
            raise WtError(f'wt config {path} does not exist')
        with open(path) as f:
            raw = json.load(f)
        for key in ('repo', 'worktree_root', 'lower_root', 'upper_root'):
            if not raw.get(key):
                raise WtError(f'wt config {path}: "{key}" is required')
        self.repo = os.path.abspath(raw['repo'])
        self.worktree_root = os.path.abspath(raw['worktree_root'])
        self.worktree_name = raw.get('worktree_name', 'w-{name}-src')
        self.lower_root = os.path.abspath(raw['lower_root'])
        self.upper_root = os.path.abspath(raw['upper_root'])
        self.fuse_overlayfs = raw.get('fuse_overlayfs', 'fuse-overlayfs')

    def name_of(self, path):
        pre, post = self.worktree_name.split('{name}')
        base = os.path.basename(path)
        if os.path.dirname(path) != self.worktree_root or not (base.startswith(pre) and base.endswith(post)):
            return None
        name = base[len(pre):len(base) - len(post)]
        return name if NAME_RE.fullmatch(name) else None

    def path(self, name):
        return os.path.join(self.worktree_root, self.worktree_name.format(name=name))

    def upper_dir(self, name):
        return os.path.join(self.upper_root, name)

    def meta(self, name):
        p = os.path.join(self.upper_dir(name), 'meta.json')
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def names(self):
        if not os.path.isdir(self.upper_root):
            return []
        return sorted(n for n in os.listdir(self.upper_root)
                      if os.path.exists(os.path.join(self.upper_root, n, 'meta.json')))


def holding_name_lock(wait):
    """Run a Client method that changes worktree NAME (its first argument)
    under the per-worktree lock, waiting WAIT seconds for it."""
    def wrap(fn):
        def locked(self, name, *args, **kwargs):
            self.name_lock(name, wait)
            try:
                return fn(self, name, *args, **kwargs)
            finally:
                self.name_unlock(name)
        locked.__name__, locked.__doc__ = fn.__name__, fn.__doc__
        return locked
    return wrap


class Client:
    def __init__(self, args):
        if os.geteuid() == 0 and not getattr(args, 'allow_root', False):
            # Uppers, locks and the registry entry belong to the calling uid:
            # run as the worktrees' owner (marcusmae), never through sudo.
            raise WtError('refusing to run as root: worktrees, their uppers and their registration belong to the '
                          'calling user; run as that user (or pass --allow-root if root really owns them)')
        self.project = args.project or os.environ.get('OVERLAYFS_PIPELINE_PROJECT')
        self.bs = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
        self.fault = os.environ.get('WT_TEST_FAULT', '')
        self._info = None
        self.standalone = getattr(args, 'published', None) is not None
        # The reaper timer's pass (`reap` without a project, reap_all): no
        # repository from the cwd; each worktree's own (meta.json `repo`).
        self.owner_pass = bool(getattr(args, 'owner_pass', False))
        self.repo = None
        if not self.standalone and not self.owner_pass:
            if not self.project:
                raise WtError('no project: pass --project P or set $OVERLAYFS_PIPELINE_PROJECT')
            repo = args.repo or os.getcwd()
            common = run_git(repo, 'rev-parse', '--path-format=absolute', '--git-common-dir', check=False)
            if not common.strip():
                # A failed rev-parse prints nothing on stdout: name both
                # missing things instead of surfacing git's own error.
                raise WtError(f'no git repository at {repo}: worktree commands take --repo DIR or run from inside '
                              f'the project repository (git rev-parse --git-common-dir failed there)')
            common = common.strip()
            self.repo = os.path.dirname(common) if os.path.basename(common) == '.git' else common
        self.fuse = args.fuse or os.environ.get('OVERLAYFS_PIPELINE_FUSE') or default_fuse()
        self._uppers = args.uppers or os.environ.get('OVERLAYFS_PIPELINE_WT_UPPERS')
        if self.owner_pass and not args.fuse and self._uppers:
            # The FUSE binary the owner mounts with, recorded by its client.
            try:
                with open(os.path.join(self._uppers, CLIENT_RECORD)) as f:
                    self.fuse = json.load(f).get('fuse') or self.fuse
            except (OSError, ValueError):
                pass
        self._uppers_default = False
        self._held = {}

    # -- infrastructure
    def svc(self, op, flags=(), stdin=None, raw=False, **kw):
        """One service operation; STDIN (bytes) goes to its standard input.
        RAW: its standard output as bytes instead of JSON records."""
        cmd = [self.bs, 'wtchain', '-project', self.project, '-op', op, *flags]
        if op == 'seen':
            pass  # uppers given by reap_all
        elif op == 'ensure' and kw.get('name'):
            kw['uppers'] = os.path.abspath(self.uppers)
            self.record_client()
        for k, v in kw.items():
            if v:
                cmd += [f'-{k}', v]
        p = run_bs(cmd, input=stdin if stdin is not None else b'')
        out, err = p.stdout.decode(errors='replace'), p.stderr.decode(errors='replace')
        if p.returncode:
            raise (Refusal if p.returncode == 75 else WtError)(
                f'service {op} failed ({p.returncode}): {err.strip()}')
        if raw:
            return p.stdout
        return [json.loads(l) for l in out.splitlines() if l.startswith('{')]

    @property
    def info(self):
        if self._info is None:
            self._info = self.svc('info')[0]
        return self._info

    @property
    def uppers(self):
        if self._uppers is None:
            self._uppers_default = True
            self._uppers = os.path.join(self.info['root'], f'.overlayfs-pipeline-wt-{os.getuid()}', self.project)
        return self._uppers

    def record_client(self):
        """<uppers>/.client.json: what the owner's reaper pass (reap_all), running this
        user's reap, needs besides the uppers (the FUSE binary). The
        reaper's journal reserve is created here too."""
        # The configured path (the default survives activations) and the
        # commits that identify the client and the FUSE build.
        exe = shutil.which(self.fuse) or self.fuse
        rec = {'fuse': exe, 'fork': fuse_commit(exe), 'release': os.environ.get('OVERLAYFS_PIPELINE_RELEASE') or None}
        path = os.path.join(self.ensure_uppers(), CLIENT_RECORD)
        try:
            with open(path) as f:
                if json.load(f) == rec:
                    return
        except (OSError, ValueError):
            pass
        try:
            write_json(path, rec)
        except OSError as e:
            print(f'worktree: recording {path}: {e}', file=sys.stderr)

    def ensure_uppers(self):
        """The caller's private area: created 0700 by the caller, or refused
        when it exists owned by someone else, as a symlink, or open to others
        (another user could read or rename the uppers in it)."""
        default_base = os.path.dirname(self.uppers) if self._uppers_default else None
        for d in [x for x in (default_base, self.uppers) if x]:
            os.makedirs(os.path.dirname(d), exist_ok=True)
            try:
                os.mkdir(d, 0o700)
            except FileExistsError:
                pass
            st = os.lstat(d)
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
                raise WtError(f'{d} must be a directory owned by uid {os.getuid()} with mode 0700; it is '
                              f'{"a symlink" if stat.S_ISLNK(st.st_mode) else "not a directory" if not stat.S_ISDIR(st.st_mode) else oct(st.st_mode & 0o7777)} '
                              f'owned by uid {st.st_uid}; refusing to keep worktree uppers there')
        st = self.reserve.fill()
        if not st['ok'] and not getattr(self, '_reserve_reported', False):
            # Recreated when there is space; when there is not, said so once
            # per command (the audit record itself may be a counted drop).
            self._reserve_reported = True
            self.audit('reserve-short', reserve=st['dir'], spares=st['spares'], missing=st['missing'], short=st['short'])
        return self.uppers

    @property
    def reserve(self):
        """E for this caller's journals and audit-drop counter, on the
        uppers' filesystem (Reserve)."""
        return Reserve(os.path.join(self.uppers, '.reserve'))

    def git(self, *args, cwd=None, check=True, input=None, env=None):
        return run_git(cwd or self.repo, *args, check=check, input=input, env=env)

    def canonical_env(self):
        """Read the canonical repository's objects without copying them into
        the user's repository (planning only)."""
        return dict(os.environ, GIT_ALTERNATE_OBJECT_DIRECTORIES=os.path.join(self.info['repo'], 'objects'))

    def wt_path(self, name):
        return os.path.join(self.info['root'], self.info['name'].format(name=name))

    def upper_dir(self, name):
        return os.path.join(self.uppers, name)

    def meta(self, name):
        p = os.path.join(self.upper_dir(name), 'meta.json')
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def names(self):
        """The caller's worktrees: directories whose meta.json names them
        (a frozen <name>.reaping-PID or a parked orphan carries the meta of
        its worktree, not its own name)."""
        if not os.path.isdir(self.uppers):
            return []
        out = []
        for n in os.listdir(self.uppers):
            meta = os.path.join(self.uppers, n, 'meta.json')
            try:
                with open(meta) as f:
                    if json.load(f).get('name') == n:
                        out.append(n)
            except (FileNotFoundError, NotADirectoryError):
                continue
            except (OSError, ValueError):
                # Unreadable or damaged: still the caller's worktree, so the
                # reaper reports it instead of skipping it silently. A frozen
                # or parked copy is told by its name.
                if NAME_RE.fullmatch(n) and '.reaping-' not in n and '.orphan-' not in n:
                    out.append(n)
        return sorted(out)

    def lost(self):
        """R7: worktrees a store loss took: git registrations that carry the
        engine's lock reason, whose path matches this project's worktrees and
        have no upper (nor meta). Each as (name, path, HEAD, time of its loss)."""
        out = []
        pre, post = self.info['name'].split('{name}', 1)
        root = self.info['root']
        listing = self.git('worktree', 'list', '--porcelain', check=False)
        for block in listing.split('\n\n'):
            lines = block.splitlines()
            path = next((l.split(' ', 1)[1] for l in lines if l.startswith('worktree ')), None)
            reason = next((l.split(' ', 1)[1] for l in lines if l.startswith('locked ')), '')
            head = next((l.split(' ', 1)[1] for l in lines if l.startswith('HEAD ')), '')
            if not path or reason != LOCK_REASON or os.path.dirname(path) != root:
                continue
            base = os.path.basename(path)
            if not (base.startswith(pre) and base.endswith(post) and len(base) > len(pre) + len(post)):
                continue
            name = base[len(pre):len(base) - len(post)]
            if os.path.exists(self.upper_dir(name)):
                continue
            out.append((name, path, head, self.loss_time(path)))
        return out

    def loss_time(self, wt):
        """R7: the time of the store loss that took worktree WT: the first
        loss in the service's journal at or after the worktree's last
        activity (the newest mtime of its git admin directory, its HEAD and
        its reflog; nothing writes there once its upper is gone)."""
        admin, _ = self.registration(wt)
        losses = self.info.get('store_losses') or []
        if admin is None or not losses:
            return 'an unknown time'
        touched = 0
        for p in (admin, os.path.join(admin, 'HEAD'), os.path.join(admin, 'logs', 'HEAD')):
            try:
                touched = max(touched, int(os.stat(p).st_mtime))
            except OSError:
                pass
        for when in losses:
            try:
                t = datetime.datetime.fromisoformat(when).timestamp()
            except ValueError:
                continue
            if t >= touched:
                return when
        return 'an unknown time'

    def report_lost_once(self):
        """R7: each worktree a store loss took is reported once to the
        service's log, by the first client call after the loss (the daemon
        cannot read the users' repositories). Reported (name, HEAD) pairs are
        kept in <uppers>/.lost-reported.json."""
        lost = self.lost()
        if not lost:
            return
        path = os.path.join(self.uppers, '.lost-reported.json')
        try:
            done = json.load(open(path))
        except (OSError, ValueError):
            done = {}
        new = [(n, h, w) for n, _, h, w in lost if done.get(n) != h]
        for n, h, w in new:
            self.svc('event', name=n, event='worktree-lost', entry='', bytes='')
            self.audit('worktree-lost', name=n, head=h, store_lost_at=w)
            done[n] = h
        if new:
            self.ensure_uppers()
            write_json(path, done)

    def orphans(self):
        """Uppers parked by the reaper (<name>.orphan-<time>): work no worktree
        shows; copy what is needed out of them, then delete them."""
        if not os.path.isdir(self.uppers):
            return []
        live = set(self.names())  # an older client's worktree named x.orphan-N is not an orphan
        return sorted(n for n in os.listdir(self.uppers)
                      if '.orphan-' in n and n not in live and os.path.isdir(os.path.join(self.uppers, n))
                      and not self.discarding(os.path.join(self.uppers, n)))

    @staticmethod
    def discarding(path):
        try:
            with open(f'{path}.reaping.json') as f:
                return json.load(f).get('phase') == 'discarding'
        except (OSError, ValueError):
            return False

    def fetch_published(self):
        """The published line's objects into the user's repository (FETCH_HEAD, as `land` does)."""
        # Not through FETCH_HEAD: concurrent creates in one repository
        # overwrite each other's (measured in review2_concurrency).
        tip = self.svc('info')[0]['published']
        self.git('-c', f'safe.directory={self.info["repo"]}', 'fetch', '-q', '--no-tags', '--no-write-fetch-head',
                 self.info['repo'], self.info['ref'])
        return self.git('rev-parse', '--verify', f'{tip}^{{commit}}').strip()

    @staticmethod
    def mount_state(path):
        """'mounted', 'stale' (FUSE daemon gone), or 'absent'."""
        try:
            with open('/proc/self/mountinfo') as f:
                listed = any(line.split()[4] == path for line in f)
        except OSError:
            listed = False
        if not listed:
            return 'absent'
        try:
            # stat() of the root may be answered from the kernel's attribute
            # cache after the daemon died; statvfs() always reaches the daemon.
            os.statvfs(path)
        except OSError as e:
            if e.errno == errno.ENOTCONN:
                return 'stale'
            raise
        return 'mounted'

    def fuse_selftest(self):
        """Refuse a fuse-overlayfs that resurrects lower files.

        fuse-overlayfs 1.18 (and upstream 2.0.0 at the mount root): rename a
        new file over a name that also exists in a lower layer, then unlink it
        -- no whiteout is written, the lower file reappears, and the next
        O_CREAT|O_EXCL fails with EEXIST.  Editors and tools that save by
        write-then-rename followed by `git checkout -- f` or `git reset --hard`
        hit exactly that (2026-12-03 23:00, w-main-fix-src).  Checked in a
        subdirectory and at the root (tests/fuse_overlayfs_regress.py).  The
        result is cached per binary (path, size, mtime)."""
        exe = shutil.which(self.fuse) or self.fuse
        try:
            st = os.stat(exe)
        except OSError:
            raise WtError(f'fuse-overlayfs binary {exe} not found')
        key = selftest_key(exe, st)
        self.ensure_uppers()
        marker = os.path.join(self.uppers, f'.fuse-selftest-{key}')
        if os.path.exists(marker):
            return exe
        # Owner in the name: a run killed outright leaves this directory (and
        # maybe its mount); settle sweeps it once its process is gone (R4).
        root = tempfile.mkdtemp(prefix=f'.fuse-selftest.{os.getpid()}-{proc_start(os.getpid())}.', dir=self.uppers)
        resurrected = []
        try:
            for d in ('low/d', 'up', 'work', 'm'):
                os.makedirs(os.path.join(root, d))
            for f in ('low/d/f', 'low/f', 'low/.git'):
                with open(os.path.join(root, f), 'w') as fh:
                    fh.write('lower\n')
            # With the worker option worktree mounts use: a binary without it
            # (upstream) fails here, before any worktree depends on it.
            os.makedirs(f'{root}/trash')
            run_fuse(exe, [f'{root}/low'], f'{root}/up', f'{root}/work', f'{root}/m', f'{root}/fuse.log',
                     threads=FUSE_THREADS, protect=['.git'], trash=f'{root}/trash')
            kill_at('fuse-selftest-mounted')
            try:
                for d in (os.path.join(root, 'm/d'), os.path.join(root, 'm')):
                    with open(os.path.join(d, 't'), 'w') as f:
                        f.write('new\n')
                    os.rename(os.path.join(d, 't'), os.path.join(d, 'f'))
                    os.unlink(os.path.join(d, 'f'))
                    if os.path.lexists(os.path.join(d, 'f')):
                        resurrected.append(os.path.relpath(d, root))
                # The protection worktree mounts rely on (R2): a binary that
                # ignores protect= (an older build) must not pass.
                if not resurrected:
                    try:
                        os.unlink(os.path.join(root, 'm/.git'))
                        unprotected = True
                    except PermissionError:
                        unprotected = False
                    if unprotected:
                        raise WtError(f'{exe} does not protect .git (protect=.git ignored): use the fork built from '
                                      'third_party/fuse-overlayfs (deploy/build-fuse-overlayfs.sh)')
            finally:
                subprocess.run(['fusermount3', '-u', '-z', f'{root}/m'], capture_output=True)
        finally:
            shutil.rmtree(root, ignore_errors=True)
        if resurrected:
            raise WtError(f'{exe} resurrects a lower file after rename-over + unlink in {resurrected} '
                          '(`git checkout -- f` then fails with EEXIST); use the fixed build '
                          '(deploy/build-fuse-overlayfs.sh)')
        open(marker, 'w').close()
        return exe

    def mount(self, mountpoint, lowers, upper_dir):
        # protect=.git (R2): the worktree's root .git, its link to the
        # repository, cannot be removed, renamed, replaced, truncated or
        # changed through the mount (an rm -rf of the worktree whited it out).
        # trash (owner decision B): a file removed from the upper through the
        # mount is kept in <upper_dir>/trash (same filesystem: a hard link)
        # for worktree.trash_hours; `worktree undelete` restores it.
        os.makedirs(f'{upper_dir}/trash', mode=0o700, exist_ok=True)
        run_fuse(self.fuse_selftest(), lowers, f'{upper_dir}/upper', f'{upper_dir}/work', mountpoint,
                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],
                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),
                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),
                 max_upper=self.upper_cap(upper_dir))

    def git_refs(self):
        """The fork's git_refs=: refs whose trees make a trash entry "in git"
        (evictable) -- HEAD, each worktree.durable_refs ref and the published
        ref (refs/heads/published), each only if it exists in the worktree's
        repository (one that does not counts for nothing). Under HEAD alone a
        branch switch keeps the other branch's versions as precious and the
        trash fills (the fork's test-fix-branch-switch)."""
        refs = ['HEAD']
        for ref in list(self.info.get('durable_refs') or []) + [self.info['ref']]:
            if ref not in refs and subprocess.run(['git', '-C', self.repo, 'rev-parse', '--verify', '-q', ref],
                                                  capture_output=True).returncode == 0:
                refs.append(ref)
        return refs

    def upper_cap(self, upper_dir):
        """The fork's max_upper_bytes for the worktree in UPPER_DIR, recorded
        in UPPER_DIR/max_upper_bytes for `worktree ls`/`status` (0: no limit).

        It bounds the upper only (data, inodes, xattrs: quota.rs in the fork;
        upper_charge here); the trash has its own bound, trash_max, so a
        removal gives its charge back at once.  worktree.max_upper_bytes from
        the project file; absent, DEFAULT_MAX_UPPER_BYTES.  The cap bounds one
        runaway worktree; what protects the host is the sum over all
        worktrees (uppers and trashes) and the store on the uppers'
        filesystem, which the operator sizes: 150 x 2 GiB is 300 GiB of this
        host's 512 GiB tmpfs.  Per-worktree usage is booked by the ledger,
        not here."""
        given = str(self.info.get('max_upper_bytes') or '')
        cap = int(given) if given else DEFAULT_MAX_UPPER_BYTES
        with open(f'{upper_dir}/max_upper_bytes', 'w') as f:
            f.write(f'{cap}\n')
        return cap

    def lockfile_for(self, upper_dir):
        """The fork's lockfile=PATH of a mount of UPPER_DIR (the worktree
        named by its basename): <layers>/locks/<uid>-<name>.lock, created by
        the service (Chain.lockfile, at `ensure`) in a directory only it can
        change. The daemon holds PATH.alive while it lives and an OFD
        lock on PATH.busy while a file or directory of the mount is open or
        mapped (worktree_holders). None when the service made none (a
        worktree created before lockfiles existed): decided by the scan."""
        path = os.path.join(self.info['layers'], 'locks', f'{os.getuid()}-{os.path.basename(upper_dir)}.lock')
        return path if os.path.exists(path + '.busy') else None

    def busy_mode(self, daemon):
        """'ofd' when DAEMON runs the current fork binary (OFD busy lock),
        else 'any' (it may be an older fork that flocks .busy)."""
        try:
            return 'ofd' if daemon and same_fuse(daemon, self.fuse_selftest()) else 'any'
        except (OSError, WtError):
            return 'any'

    def upper_busy(self, upper_dir):
        """Users of UPPER_DIR through a daemon still serving it (its
        lockfile), plus processes holding anything under it: required empty
        before the upper is renamed aside or deleted."""
        return worktree_holders.holders(upper_dir, upper_dir, lockfile=self.lockfile_for(upper_dir), mode='any')

    @staticmethod
    def copies_elsewhere(wt):
        """Pids (one per foreign mount namespace) whose namespace mounts WT.
        A namespace of another uid (its ns link is unreadable) is identified
        by its mountinfo, which stays readable."""
        own = os.readlink('/proc/self/ns/mnt')
        seen, found = set(), []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                try:
                    ns = os.readlink(f'/proc/{pid}/ns/mnt')
                except PermissionError:
                    ns = None
                if ns == own or (ns is not None and ns in seen):
                    continue
                with open(f'/proc/{pid}/mountinfo') as f:
                    text = f.read()
                key = ns or hashlib.sha1(text.encode()).hexdigest()
                if key in seen:
                    continue
                seen.add(key)
                if any(l.split()[4] == wt for l in text.splitlines()):
                    owner = os.stat(f'/proc/{pid}').st_uid
                    found.append(int(pid) if owner == os.getuid() else f'{pid} (uid {owner})')
            except OSError:
                continue
        return found

    @staticmethod
    def mount_of(wt):
        """st_dev 'major:minor' of the mount at WT in this mount namespace, or
        None when nothing is mounted there."""
        with open('/proc/self/mountinfo') as f:
            lines = [l.split() for l in f]
        return next((l[2] for l in reversed(lines) if l[4] == wt), None)  # the topmost mount at WT

    def in_use(self, wt, upper_dir=None, dev=None, grace=0.0):
        """What uses the worktree WT (or holds files under UPPER_DIR) in any
        mount namespace, its FUSE daemon excepted: worktree_holders, with the
        daemon's busy lock when the mount has one (mounted with lockfile).
        GRACE seconds: a holder that is gone again by the end of the grace is
        not reported -- the detached `git maintenance run --auto` child of a
        commit inside the mount is such a holder (its cwd is the mount for
        the ~0.5 s it runs a repack); the unmount retry in unmount_retrying
        covers the EBUSY it causes, and the pre-detach check must not refuse
        a removal for it."""
        if dev is None:
            dev = self.mount_of(wt)
        daemon = self.daemon_of(wt)
        held = worktree_holders.holders(wt, upper_dir, dev, exclude=[daemon],
                                       lockfile=self.lockfile_for(upper_dir) if upper_dir else None,
                                       mode=self.busy_mode(daemon))
        if held and grace > 0:
            deadline = time.monotonic() + grace
            while held and time.monotonic() < deadline:
                time.sleep(0.05)
                held = worktree_holders.holders(wt, upper_dir, dev, exclude=[daemon],
                                               lockfile=self.lockfile_for(upper_dir) if upper_dir else None,
                                               mode=self.busy_mode(daemon))
        return held

    def unmount_retrying(self, wt, upper_dir=None, dev=None):
        """Plain (not lazy) unmount of WT, retried on EBUSY for a bounded short
        time: a `git commit` inside the mount starts a detached
        `git maintenance run --auto` whose working directory is in the mount;
        an unmount issued right after the commit fails with EBUSY while that
        process is still exiting (measured 2026-12-08, fork-ebadf round 3:
        6/80 runs with default git, 14/80 with git tracing, 0/80 with
        maintenance off; in every traced failure the maintenance process had
        exited at most 2.8 ms before the failed unmount). With a repack to do
        (loose objects over gc.auto) the child lingers ~0.5 s, so 20 attempts
        50 ms apart (about 1 s) cover both. Every retry keeps the mount in
        place on failure: never lazy (-z), so a user that stays is never cut
        off (holders_cross_ns, mutant wt_no_lazy_detach). Returns
        (returncode, stderr) of the last attempt; on EBUSY after the last
        attempt the holders are named by the caller through unmount_holders."""
        # Test hook (WT_TEST_UNMOUNT_EBUSY_N=<n>): the first n attempts fail
        # EBUSY without calling fusermount3, so the retry is exercised
        # deterministically (scenario unmount_ebusy_retry; the real race with
        # the maintenance child is not reproducible on demand). A release
        # never sees it: the daemon's scrubEnv drops every *_TEST_* variable.
        fake = int(os.environ.get('WT_TEST_UNMOUNT_EBUSY_N') or 0)
        last = None
        for attempt in range(20):
            if attempt < fake:
                p = subprocess.CompletedProcess(['fusermount3', '-u', wt], 1, '',
                                                f'fusermount3: failed to unmount {wt}: Device or resource busy (WT_TEST_UNMOUNT_EBUSY_N)\n')
            else:
                p = subprocess.run(['fusermount3', '-u', wt], capture_output=True, text=True)
            last = p
            if p.returncode == 0:
                if attempt:
                    print(f'worktree: unmount of {wt} succeeded after {attempt} EBUSY retries', file=sys.stderr, flush=True)
                return p
            if 'busy' not in p.stderr.lower():
                return p  # not EBUSY: retrying cannot help
            if attempt < 19:
                time.sleep(0.05)
        print(f'worktree: unmount of {wt} still EBUSY after 20 attempts (19 retries)', file=sys.stderr, flush=True)
        return last

    def unmount_holders(self, wt, upper_dir=None, dev=None):
        """The processes holding the mount WT (st_dev DEV 'major:minor') right
        now, from the mount table and /proc, by pid and command: whoever made
        an unmount fail with EBUSY. The mount table first: a namespace of
        another uid keeps its mountinfo readable even when its /proc is not."""
        if dev is None:
            dev = self.mount_of(wt)
        held = self.in_use(wt, upper_dir, dev)
        named = []
        for entry in held:
            pid = entry.split(':', 1)[0]
            cmd = proc_cmdline(int(pid)) if pid.isdigit() else None
            named.append(f'{entry} {" ".join(cmd) if cmd else ""}'.strip())
        if named:
            return named
        # The scan found nobody (the holder exited between the failed unmount
        # and the scan, e.g. the maintenance child): name it from the mount
        # table and /proc directly, by pid and command.
        own = os.readlink('/proc/self/ns/mnt')
        found = []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            if int(pid) == os.getpid():
                continue
            try:
                ns = os.readlink(f'/proc/{pid}/ns/mnt')
                if ns == own:
                    roots = [wt]
                else:
                    with open(f'/proc/{pid}/mountinfo') as f:
                        roots = [l.split()[4] for l in f
                                 if l.split()[4] == wt or (dev is not None and l.split()[2] == dev)]
                    if not roots:
                        continue
                links = [os.readlink(f'/proc/{pid}/cwd'), os.readlink(f'/proc/{pid}/root')]
                links += [os.readlink(f'/proc/{pid}/fd/{fd}') for fd in os.listdir(f'/proc/{pid}/fd')]
                with open(f'/proc/{pid}/maps') as f:
                    links += [l.split(None, 5)[5].rstrip('\n') for l in f if len(l.split(None, 5)) == 6]
            except (OSError, IndexError):
                continue
            if any(l != '/' and (l == wt or l.startswith(wt + '/') or any(l == r or l.startswith(r + '/') for r in roots))
                   for l in links):
                cmd = proc_cmdline(int(pid))
                found.append(f'{pid}:{" ".join(cmd) if cmd else "?"}')
        return found

    def detach_for_delete(self, wt, upper_dir, dev, settle=2, timeout=30):
        """Detach WT and make sure its FUSE daemon is gone before UPPER_DIR is
        deleted or moved (finding 3). The detach reaches peer and slave copies
        in other namespaces; a private copy keeps the daemon alive. If after
        SETTLE s the daemon still runs, nothing may be using any copy (else
        Refusal, the upper kept): the daemon is then terminated, which makes
        every idle copy unusable (ENOTCONN), so nothing can write the upper."""
        pid = self.daemon_of(wt)
        pidfd = os.pidfd_open(pid) if pid else None
        try:
            if self.mount_state(wt) != 'absent':
                # Not lazy (-z), unlike detach_and_wait: the callers refused every
                # user they found, and an idle copy elsewhere (peer, slave or
                # private, with mounts of its own on top) does not make a plain
                # unmount fail (measured 2026-12-08 10:29). EBUSY therefore means
                # a user that came after that check, or one it cannot see (a
                # cwd-only user of another uid): the mount stays where it is and
                # the upper is kept. A lazy detach would have taken the mount
                # away from that user before the refusal (holders_cross_ns,
                # mutant wt_no_lazy_detach). EBUSY is retried for a bounded short
                # time first (unmount_retrying, 20 x 50 ms): a process that exits
                # within milliseconds to ~0.5 s (the detached git maintenance
                # child of a commit just made, lingering on a repack) releases
                # the mount too late for a single attempt (measured: exit at
                # most 2.8 ms before the failed unmount without tracing, ~0.5 s
                # with a repack to do).
                p = self.unmount_retrying(wt, upper_dir, dev)
                if p.returncode:
                    held = self.unmount_holders(wt, upper_dir, dev)
                    raise Refusal(f'{wt} is in use{" by " + ", ".join(held) if held else ""} (unmount: '
                                  f'{p.stderr.strip()}); it stays mounted and its upper {upper_dir} is kept')
            if pidfd is None:
                return
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            if poller.poll(int(settle * 1000)):
                return
            held = self.in_use(wt, upper_dir, dev)
            if held:
                raise Refusal(f'{wt} is detached here, but its daemon {pid} still serves a copy that is in use by '
                              f'{", ".join(held)}; its upper {upper_dir} is kept; run the command again once they '
                              'are gone')
            try:
                signal.pidfd_send_signal(pidfd, signal.SIGTERM)
            except ProcessLookupError:
                return  # it exited after the settle wait
            if not poller.poll(int(timeout * 1000)):
                raise Refusal(f'the daemon {pid} of {wt} (idle copies only) did not exit within {timeout} s of SIGTERM; '
                              f'its upper {upper_dir} is kept')
        finally:
            if pidfd is not None:
                os.close(pidfd)

    @staticmethod
    def daemon_of(wt):
        """pid of the fuse-overlayfs process serving WT, or None."""
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')
            except OSError:
                continue
            if len(cmd) >= 2 and os.path.basename(cmd[0].decode(errors='replace')).startswith('fuse-overlayfs') \
                    and wt.encode() in cmd:
                return int(pid)
        return None

    def detach_and_wait(self, wt, timeout=30, journaled=None):
        """Unmount, then wait on the daemon's pidfd: a fuse daemon unmounts
        its mountpoint BY PATH when it exits, so a new mount made at the same
        path before the old daemon is gone is torn down by it (measured
        2026-12-03 23:34).  The unmount propagates to peer copies in other
        namespaces; a private copy keeps the daemon alive.
        Not lazy (-z): every caller refused the users it found, and an idle
        copy elsewhere never makes a plain unmount fail (measured 2026-12-08
        10:29), so EBUSY is a user that arrived after that check or one it
        cannot see: refused, the mount stays (holders_cross_ns, remount at
        `remount-checked`; mutant wt_no_lazy_detach). EBUSY is retried for a
        bounded short time first (unmount_retrying, 20 x 50 ms): a `git commit`
        inside the mount leaves a detached `git maintenance run --auto` child
        whose cwd is in the mount, and the unmount right after the commit fails
        EBUSY while that child is still exiting (measured 2026-12-08: exit at
        most 2.8 ms before the failed unmount without tracing, ~0.5 s with a
        repack to do)."""
        pid = self.daemon_of(wt)
        pidfd = os.pidfd_open(pid) if pid else None
        p = self.unmount_retrying(wt)
        if p.returncode:
            if pidfd is not None:
                os.close(pidfd)
            held = self.unmount_holders(wt)
            raise Refusal(f'{wt} is in use{" by " + ", ".join(held) if held else ""} (unmount: {p.stderr.strip()}); '
                          'it stays mounted')
        if pidfd is not None:
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            exited = poller.poll(int(timeout * 1000))
            os.close(pidfd)
            if not exited:
                # Say exactly what is mounted; nothing is put back here: a new
                # mount at this path would be torn down when this daemon exits.
                raise Refusal(f'the daemon {pid} of {wt} did not exit within {timeout} s after the detach: '
                              f'{wt} is {self.state_of(wt)} here, and the daemon still serves copies in the '
                              f'mount namespaces of pids {self.copies_elsewhere(wt)}')

    def registration(self, wt):
        """(admin dir, locked) of the git registration of WT, or (None, False)."""
        out = self.git('worktree', 'list', '--porcelain')
        for block in out.split('\n\n'):
            keys = [l.split(' ', 1)[0] for l in block.splitlines()]
            path = next((l.split(' ', 1)[1] for l in block.splitlines()
                         if l.startswith('worktree ')), None)
            if path == wt:
                common = self.git('rev-parse', '--path-format=absolute', '--git-common-dir').strip()
                admin = None
                for d in os.listdir(os.path.join(common, 'worktrees')):
                    gd = os.path.join(common, 'worktrees', d, 'gitdir')
                    if os.path.exists(gd) and open(gd).read().strip() == os.path.join(wt, '.git'):
                        admin = os.path.join(common, 'worktrees', d)
                return admin, 'locked' in keys
        return None, False

    def lock_reason(self, wt):
        """The lock reason of the registration of WT ('' when unlocked or absent)."""
        for block in self.git('worktree', 'list', '--porcelain').split('\n\n'):
            lines = block.splitlines()
            if f'worktree {wt}' in lines:
                return next((l[len('locked '):] for l in lines if l.startswith('locked ')), '')
        return ''

    def unregister(self, name, wt):
        """Red-team 5, 7: unregister exactly WT. Its lost refs are written
        while the registration is still locked (no `git worktree prune`
        anywhere can take it meanwhile), then only its admin directory goes.
        Never a global prune: it would drop every other unlocked registration
        whose directory is absent at that moment (another remove's, another
        tool's). Returns the lost refs written."""
        admin, _ = self.registration(wt)
        refs = self.keep_unsaved_head(name, admin)
        if admin is not None:
            # R4 (slice r4-none): one rename takes the registration away
            # whole (an rmtree killed midway left a half admin directory git
            # still lists, which no rerun found again); the directory is then
            # deleted outside worktrees/, and what a kill leaves there is
            # removed by sweep_unregistered (every settle).
            aside_root = self.unregistered_root()
            os.makedirs(aside_root, exist_ok=True)
            aside = os.path.join(aside_root, f'{os.path.basename(admin)}-{time.time_ns()}')
            os.rename(admin, aside)
            test_barrier(name, 'unregister-aside')
            shutil.rmtree(aside, ignore_errors=True)
        return refs

    def unregistered_root(self):
        """<common>/overlayfs-pipeline-unregistered: admin directories of
        unregistered worktrees being deleted (outside worktrees/, so git
        never lists them)."""
        common = self.git('rev-parse', '--path-format=absolute', '--git-common-dir').strip()
        return os.path.join(common, 'overlayfs-pipeline-unregistered')

    def sweep_unregistered(self):
        """Delete what a killed unregister left in unregistered_root (its
        registration is already gone; its commits were kept before)."""
        root = self.unregistered_root()
        try:
            entries = os.listdir(root)
        except FileNotFoundError:
            return []
        for e in entries:
            shutil.rmtree(os.path.join(root, e), ignore_errors=True)
        return entries

    def lock_worktree(self, wt):
        self.git('worktree', 'lock', '--reason', LOCK_REASON, wt)

    def engine_state(self, wt):
        """(refs, reflog) of the registration of WT as engine states keep it:
        refs {HEAD, branch/<ref HEAD points to>, refs/worktree/*} and the
        commits of its HEAD reflog (newest ENGINE_REFLOG_MAX), or None when
        there is no readable registration."""
        admin, _ = self.registration(wt)
        if admin is None:
            return None
        gd = ['--git-dir', admin]
        head = run_git(self.repo, *gd, 'rev-parse', '--verify', '-q', 'HEAD^{commit}', check=False).strip()
        if not head:
            return None
        state = {'HEAD': head}
        sym = run_git(self.repo, *gd, 'symbolic-ref', '-q', 'HEAD', check=False).strip()
        if sym.startswith('refs/heads/'):
            state[f'branch/{sym}'] = head
        for line in run_git(self.repo, *gd, 'for-each-ref', '--format=%(refname) %(objectname)', 'refs/worktree/').splitlines():
            ref, oid = line.split()
            state[ref] = oid
        return state, self.reflog_commits(os.path.join(admin, 'logs', 'HEAD'))

    def reflog_commits(self, log):
        """Commits a HEAD reflog file names (newest ENGINE_REFLOG_MAX) that
        this repository has."""
        out = []
        try:
            with open(log, errors='replace') as f:
                for line in f:
                    out += [o for o in line.split()[:2] if OID_RE.match(o) and o.strip('0')]
        except OSError:
            return []
        out = list(dict.fromkeys(reversed(out)))[:ENGINE_REFLOG_MAX]
        if not out:
            return []
        p = subprocess.run(['git', '-C', self.repo, 'cat-file', '--batch-check=%(objectname) %(objecttype)'],
                           input='\n'.join(out) + '\n', capture_output=True, text=True)
        return [l.split()[0] for l in p.stdout.splitlines() if l.endswith(' commit')]

    def sync_engine_refs(self, name, wt=None, strict=False):
        """Add the registration's git state to NAME's engine states in the
        service-private repository, through the service (wtchain -op
        gitstate; the caller cannot read that repository). The caller holds
        NAME's lock and the registration is still locked. Every call
        refreshes the time the service last checked the state ("as of" in
        restore); objects are sent only when the state changed since this
        client's record of its last accepted send (<uppers>/.<name>.gitstate.json);
        a send the service refuses for a missing object is repeated whole.
        No registration: nothing is sent. A name engine_ref_base refuses has
        no engine state: STRICT (create) raises, otherwise it is said on
        stderr."""
        try:
            engine_ref_base(name)
        except WtError as e:
            if strict:
                raise
            print(f'worktree: {e}; its git state has no engine copy', file=sys.stderr)
            return None
        sent = os.path.join(self.uppers, f'.{name}.gitstate.json')
        wt = wt or self.wt_path(name)
        got = self.engine_state(wt)
        if got is None:
            return None
        refs, reflog = got
        admin, _ = self.registration(wt)
        try:
            with open(sent) as f:
                before = json.load(f)
        except (OSError, ValueError):
            before = {}
        header = json.dumps({'refs': refs, 'reflog': reflog, 'admin': os.path.basename(admin)}).encode() + b'\n'
        published = self.info['published']
        oids = sorted(set(refs.values()) | set(reflog))
        prev = [o for o in set((before.get('refs') or {}).values()) | set(before.get('reflog') or [])
                if isinstance(o, str) and OID_RE.match(o)]
        if before.get('refs') == refs and set(before.get('reflog') or []) == set(reflog):
            attempts = [None, [published]]  # unchanged: no objects, unless the service lacks them
        else:
            attempts = [prev + [published], [published]]
        for i, excluded in enumerate(attempts):
            pack = b''
            if excluded is not None:
                revs = ''.join(f'{o}\n' for o in oids) + ''.join(f'^{o}\n' for o in sorted(set(excluded)) if o)
                p = subprocess.run(['git', '-C', self.repo, 'pack-objects', '--revs', '--stdout', '-q'], input=revs.encode(),
                                   capture_output=True)
                if p.returncode:
                    raise WtError(f'packing the git state of {name} failed: {p.stderr.decode(errors="replace").strip()}')
                pack = p.stdout
            try:
                self.svc('gitstate', name=name, stdin=header + pack)
                break
            except Refusal:
                raise
            except WtError as e:
                if i == len(attempts) - 1 or 'lacks commits' not in str(e):
                    if os.path.exists(sent):
                        os.remove(sent)  # pending: the next sync sends everything
                    raise
        write_json(sent, {'refs': refs, 'reflog': reflog})
        return refs

    def try_sync(self, name, wt=None):
        """sync_engine_refs that never fails the caller's operation: a
        failure is said on stderr and stays pending for the next sync."""
        try:
            return self.sync_engine_refs(name, wt)
        except WtError as e:
            print(f'worktree: engine state of {name} not recorded now ({e}); pending', file=sys.stderr)
            return None

    @holding_name_lock(10)
    def gitstate(self, name):
        """`worktree gitstate NAME`: the periodic engine state sync (its own
        timer, default every 5 min; never the mount watcher's)."""
        if self.meta(name) is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            return {'name': name, 'gitstate': None, 'skipped': 'not mounted'}
        refs = self.sync_engine_refs(name, wt)
        return {'name': name, 'gitstate': 'checked' if refs else None,
                'skipped': None if refs else 'no readable registration'}

    def engine_read(self, name, strict=False, at=None):
        """(state, history, stamp) of NAME from the service (gitread): the
        newest valid entry, or entry AT; its commits unpacked into the
        user's repository; (None, [], {}) when there is none or (not STRICT)
        the service cannot say."""
        try:
            data = self.svc('gitread', name=name, raw=True, at=str(at) if at is not None else None)
        except WtError:
            if strict:
                raise
            return None, [], {}
        nl = data.index(b'\n')
        got, pack = json.loads(data[:nl]), data[nl + 1:]
        if got.get('state') and pack:
            self.fetch_published()
            p = subprocess.run(['git', '-C', self.repo, 'unpack-objects', '-q'], input=pack, capture_output=True)
            if p.returncode:
                raise WtError(f'unpacking the engine state of {name} into {self.repo} failed: '
                              f'{p.stderr.decode(errors="replace").strip()}')
        return got.get('state'), got.get('history') or [], got.get('stamp') or {}

    @staticmethod
    def entry_text(st):
        return f'entry {st.get("seq")} appended at {st.get("time")} by pid {st.get("pid") or "?"}'

    def engine_copy(self, info):
        """`engine-copy: N entries, newest appended at T by pid P` and the
        entries themselves, for ls and status."""
        e = info.get('entries') or []
        if not e:
            return None, []
        return (f'{len(e)} entries, newest appended at {e[0].get("time")} by pid {e[0].get("pid") or "?"}',
                [{k: x.get(k) for k in ('seq', 'time', 'pid', 'head', 'branch')} for x in e[:10]])

    def engine_info(self, name):
        """The service's record of NAME's engine state (gitinfo), or None
        when the service has none or cannot say."""
        try:
            got = self.svc('gitinfo', name=name)[0]
        except WtError:
            return None
        return got if got.get('state') else None

    def audit(self, op, **fields):
        """One JSON line per worktree operation in the caller's audit log
        (<uppers>/audit.jsonl), as wt's log_file. A record the filesystem
        refuses (ENOSPC, EDQUOT, ...) is counted in the preallocated counter
        of E (Reserve); the next record written carries the count as
        audit_dropped_before, and `worktree status` shows it."""
        try:
            self.ensure_uppers()
            reserve = self.reserve
            record = {'ts': datetime.datetime.now().isoformat(timespec='seconds'), 'pid': os.getpid(),
                      'uid': os.getuid(), 'project': self.project, 'op': op, **fields}
            dropped = reserve.dropped()
            if dropped:
                record['audit_dropped_before'] = dropped
            line = (json.dumps(record, sort_keys=True, default=str) + '\n').encode()
            path = os.path.join(self.uppers, 'audit.jsonl')
            fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_CLOEXEC, 0o600)
            try:
                # Whole lines only: under the file's lock a refused or short
                # write is cut back to where the record began.
                fcntl.flock(fd, fcntl.LOCK_EX)
                # B6: rotated at AUDIT_MAX_BYTES (one generation, .1).
                while rotate_log(fd, path, AUDIT_MAX_BYTES):
                    os.close(fd)
                    fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_CLOEXEC, 0o600)
                    fcntl.flock(fd, fcntl.LOCK_EX)
                start = os.fstat(fd).st_size
                try:
                    if os.write(fd, line) != len(line):
                        raise OSError(errno.ENOSPC, 'short write to the audit log')
                except OSError:
                    os.ftruncate(fd, start)
                    raise
            finally:
                os.close(fd)
            if dropped:
                reserve._counter(lambda n: n - dropped)  # reported now; drops counted meanwhile stay
        except OSError as e:
            try:
                counted = self.reserve.count_drop()
            except Exception:
                counted = None
            print(f'worktree: audit log: record {op!r} dropped: {e} ('
                  + (f'dropped records not yet reported: {counted})' if counted is not None else 'the drop is not counted: the drop counter of the reserve is missing)'),
                  file=sys.stderr)

    def write_meta(self, name, meta):
        write_json(os.path.join(self.upper_dir(name), 'meta.json'), meta)

    # -- commands
    @holding_name_lock(60)
    def create(self, name, base_rev=None):
        check_name(name)
        wt, upper = self.wt_path(name), self.upper_dir(name)
        self.settle_name(name)  # a create or remove of this name a crash interrupted
        if os.path.lexists(wt) or os.path.exists(upper):
            raise WtError(f'{wt} or {upper} exists; remove it first: worktree remove {name}')
        pending = [e for e in (os.listdir(self.discarded_root) if os.path.isdir(self.discarded_root) else [])
                   if e.endswith('.undeleting.json') and e.startswith(f'{name}-')
                   and json.load(open(os.path.join(self.discarded_root, e))).get('name') == name]
        if pending:
            raise Refusal(f'an interrupted `worktree undelete {name} --discarded` ({pending[0]}) is pending; '
                          'the next reaper pass (`worktree reap --mounts-only --apply`) ends it')
        self.recreated = self.clear_lost_registration(name, wt)
        self.ensure_uppers()
        self.admit_space()
        tip = self.fetch_published()
        base = self.git('rev-parse', '--verify', f'{base_rev or tip}^{{commit}}').strip()
        # R4: recorded before the registration; until the record goes (after
        # meta.json) a crash leaves a create that settle undoes entirely.
        journal = self.op_journal(name, 'creating')
        write_json(journal, {'name': name, 'worktree': wt, 'pid': os.getpid()})
        kill_at('create-journaled')
        try:
            chain = self.svc('ensure', base=base, name=name)[0]
            kill_at('create-ensured')
            os.makedirs(os.path.join(upper, 'upper'))
            os.makedirs(os.path.join(upper, 'work'))
        except Exception:
            self.undo_create(name)
            raise
        try:
            # git refuses a non-empty target, so register the worktree on the
            # still-empty directory, keep its .git pointer in the upper layer,
            # then mount the overlay over it.  No checkout: the lowers already
            # hold BASE's tree, only the index is built.
            # Locked from the start: between the add and the mount the path has
            # no .git, and a concurrent `git worktree prune` (any remove) would
            # drop an unlocked registration (review2_concurrency under load).
            self.git('worktree', 'add', '--no-checkout', '--detach', '--lock', '--reason', LOCK_REASON, wt, base)
            kill_at('create-registered')
            os.rename(os.path.join(wt, '.git'), os.path.join(upper, 'upper', '.git'))
            self.mount(wt, chain['lowers'], upper)
            kill_at('create-mounted')
            self.git('reset', '-q', cwd=wt)
            dirty = self.git('status', '--porcelain', '--untracked-files=no', cwd=wt)
            if dirty:
                raise WtError(f'fresh worktree is not clean: {dirty.splitlines()[:3]}')
            self.write_meta(name, {'name': name, 'project': self.project, 'base': base, 'chain': chain['chain'],
                                   'lowers': chain['lowers'], 'worktree': wt, 'repo': self.repo,
                                   'created': datetime.datetime.now().isoformat(timespec='seconds')})
            kill_at('create-meta')
        except Exception:
            self.undo_create(name)
            raise
        os.remove(journal)
        try:
            self.sync_engine_refs(name, wt)
        except WtError as e:
            # Never fails the create (gpt GS-G): the sync is pending (no
            # record of an accepted send) and the next one sends it whole.
            print(f'worktree: engine state of {name} not recorded yet ({e}); the next `worktree gitstate` sends it',
                  file=sys.stderr)
        self.audit('create', name=name, base=base, chain=chain['chain'], worktree=wt)
        return wt, base, chain

    def op_journal(self, name, op):
        """The record of operation OP ('creating', 'removing', 'rechaining',
        'undeleting') on worktree NAME, beside the uppers."""
        return os.path.join(self.uppers, f'{name}.{op}.json')

    def undo_create(self, name):
        """Undo a create that did not finish (its own failure, or a crash that
        settle finds): nothing of it stays -- mount, git registration, upper,
        mountpoint, service registration, then the record.  Each step is
        idempotent.  The create never returned, so nobody was given the path."""
        wt, upper = self.wt_path(name), self.upper_dir(name)
        if self.mount_state(wt) != 'absent':
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        # Exactly this registration (red-team 5, 7: never a global prune).
        self.unregister(name, wt)
        kill_at('create-undo-pruned')
        shutil.rmtree(upper, ignore_errors=True)
        # Killed between `git worktree add` and moving its .git file into the
        # upper: that gitlink (to the registration just removed) is all the
        # bare mountpoint holds.
        gitlink = os.path.join(wt, '.git')
        if self.mount_state(wt) == 'absent' and os.path.isfile(gitlink) and not os.path.islink(gitlink) \
                and os.listdir(wt) == ['.git']:
            os.remove(gitlink)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', name=name)
        kill_at('create-undo-unregistered')
        journal = self.op_journal(name, 'creating')
        if os.path.exists(journal):
            os.remove(journal)
    def clear_lost_registration(self, name, wt):
        """R7: after a store loss git still registers NAME (its directory,
        upper and mount are gone) and `git worktree add` refuses the path as
        'missing but locked'. Called by create once WT and the upper are known
        absent: if WT is mounted in no namespace, keep every commit only the
        registration records (keep_unsaved_head; a failure raises and nothing
        is removed), then drop the registration and the service registry entry.
        Returns the kept refs, or None when there was nothing stale."""
        admin, _ = self.registration(wt)
        reg = None
        if not self.standalone:
            reg = next((e for e in self.svc('list') if e.get('name') == name and e.get('uid') == os.getuid()), None)
        if admin is None and reg is None:
            return None
        if self.mount_state(wt) != 'absent' or self.copies_elsewhere(wt) or self.daemon_of(wt):
            raise Refusal(f'{wt} is still mounted (here or in another mount namespace) although its directory '
                          f'entry is gone; left untouched: worktree recover {name}')
        kept = []
        if admin is not None:
            # Exactly this registration, its commits kept first (unregister:
            # red-team 5, 7, never a global prune).
            kept = self.unregister(name, wt)
            test_barrier(name, 'lost-registration-cleared')
            if self.registration(wt)[0] is not None:
                raise WtError(f'stale git registration {admin} of {wt} survived its removal')
        if reg is not None:
            self.svc('unregister', name=name)
        self.audit('recreate-cleared', name=name, registration=admin, registry=reg is not None, kept=kept)
        return kept

    def admit_space(self):
        """Refuse a new worktree (exit 75) while the worktree root's file
        system has less free space than the service's min_free_bytes: a full
        root's file system stops every build and worktree on it."""
        st = os.statvfs(self.info['root'])
        free = st.f_bavail * st.f_frsize
        need = int(self.info.get('min_free') or 0)
        # The service decides the test override (a test build's hook file),
        # never this client's environment.
        if self.info.get('test_free_bytes'):
            free = int(self.info['test_free_bytes'])
        if free < need:
            raise Refusal(f'{self.info["root"]} has {free} bytes free, under min_free_bytes {need}: no new worktree '
                          'now; free space with `build-snapshotter worktree reap --apply` or `worktree remove NAME`')

    def registered_only(self):
        """The caller's registrations with the service that no upper of its
        own carries (R5): the upper is gone, so `ls` cannot show them from
        the uppers, and only the owner can end them (its reaper, or
        `worktree remove NAME`). Each pins its chain until then."""
        names, lost = set(self.names()), {n: head for n, _, head, _ in self.lost()}
        out = []
        for e in self.svc('list'):
            name = e['name'].removesuffix('.rechain')
            if e['uid'] != os.getuid() or name in names or e['name'] != name:
                continue
            wt = self.wt_path(name)
            state = self.mount_state(wt)
            seen = e.get('seen')
            out.append({'name': name, 'health': 'unmounted' if state == 'absent' else f'registered ({state}, no upper)',
                        'worktree': wt, 'upper': 'absent', 'chain': e.get('chain'),
                        'unmounted_for_s': int(time.time() - seen) if seen and state == 'absent' else None,
                        **({'head': lost[name]} if name in lost else {}),
                        'hint': f'its upper {self.upper_dir(name)} is gone and the service still holds its chain: '
                                f'`worktree reap --mounts-only --apply` or `worktree remove {name}` unregisters it'})
        return out

    def remove(self, name, discard=False, legacy_name=False):
        """LEGACY_NAME (--legacy-name, the owner's ruling of 2026-12-08): a
        worktree an older client created under a name the rules now refuse
        stays removable, audited with the caller's pid and command line."""
        legacy = bool(legacy_name and name_problem(name))
        self.name_lock(name, 60, legacy=legacy)
        try:
            if legacy:
                self.audit('legacy-name-remove', name=name, why=name_problem(name), discard=discard, pid=os.getpid(),
                           cmdline=sys.argv, ppid=os.getppid(), caller_cmdline=proc_cmdline(os.getppid()))
            return self.remove_locked(name, discard, legacy)
        finally:
            self.name_unlock(name)

    def remove_locked(self, name, discard, legacy):
        wt, upper = self.wt_path(name), self.upper_dir(name)
        settled = self.settle_name(name, legacy)
        meta = self.meta(name)
        if meta is None and not os.path.lexists(wt) and not os.path.lexists(upper):
            # Only a registration is left (its upper is gone): end it.
            held = [e for e in self.svc('list') if e['uid'] == os.getuid() and e['name'] in (name, name + '.rechain')]
            if held:
                for e in held:
                    self.svc('unregister', name=e['name'])
                self.audit('remove', name=name, registration_only=True, chains=[e['chain'] for e in held])
                return
        admin, _ = self.registration(wt)
        if meta is None and admin is None and not os.path.lexists(wt):
            if settled:
                return  # a removal a crash interrupted was what this asked for
            raise WtError(f'no worktree {name}')
        # Red-team 11: act only on the registration this engine made, in the
        # repository it recorded; another clone or a hand-made worktree at
        # the computed path is not ours to unregister or delete.
        recorded = (meta or {}).get('repo')
        if recorded and os.path.realpath(recorded) != os.path.realpath(self.repo):
            raise Refusal(f'{name} was created from the repository {recorded}, not {self.repo}: run `worktree remove '
                          f'{name}` from the recorded repository')
        if meta is None and admin is None and os.path.lexists(os.path.join(wt, '.git')):
            raise Refusal(f'{wt} is a git worktree of a repository other than {self.repo}, which has no registration '
                          f'there: not removed')
        if meta is None and admin is not None and self.lock_reason(wt) != LOCK_REASON:
            raise Refusal(f'{wt} is registered in {self.repo} without the lock of overlayfs-pipeline and has no '
                          f'metadata of it: it was not made by `worktree create`; not removed')
        state = self.mount_state(wt)
        # A worktree a store loss took (registration left, upper gone): once
        # removed, the service's lost-worktree list keeps it listed (R5).
        was_lost = meta is None and admin is not None and not os.path.lexists(upper)
        if state != 'mounted' and not discard and os.path.isdir(os.path.join(upper, 'upper')):
            # R3: the check needs the worktree's view; without the mount an
            # existing upper may hold uncommitted work (release a6acc44
            # deleted it here: the check ran only when mounted).
            raise Refusal(f'{wt} is not mounted ({state}) and its upper {upper}/upper exists: it may hold '
                          f'uncommitted work. Mount it (`worktree recover {name}`) so it can be checked, '
                          f'or pass --discard')
        if state == 'mounted' and not discard:
            dirty = self.git('status', '--porcelain', cwd=wt)
            if dirty:
                raise WtError(f'{wt} has uncommitted changes ({len(dirty.splitlines())} paths); '
                              'commit them or pass --discard')
            work = self.unfinished_work(wt)
            if work:
                raise WtError(f'{wt} holds unsaved work ({work}); save it (commit and land, or push to a durable '
                              'ref) or pass --discard')
        dev = self.mount_of(wt) if state in ('mounted', 'stale') else None
        if state == 'mounted':
            # Red-team 3/4: in use in any mount namespace -- the fork's busy
            # lock (open handles) or the /proc scan (cwd, root, fds), the one
            # check of worktree_holders (slice holders). The pre-detach check
            # gives the detached git maintenance child of a commit just made
            # (cwd in the mount for ~0.5 s on a repack) a grace of 1 s: the
            # unmount retry covers the EBUSY it causes, and it must not refuse
            # the removal (slice unmount).
            held = self.in_use(wt, upper, dev, grace=1.0)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; leave it first (nothing was removed)')
        # R4: the decision is recorded before the first destructive step;
        # settle completes a removal a crash interrupted (after re-checking
        # for work while the mount still stands).
        journal = self.op_journal(name, 'removing')
        write_json(journal, {'name': name, 'worktree': wt, 'discard': discard, 'legacy': legacy, 'pid': os.getpid()})
        kill_at('remove-journaled')
        if state == 'mounted' and not discard:
            # R8: a last shadow at unmount (checked clean above, so it records
            # the final state; a failure never blocks the removal).
            try:
                self.take_shadow(name)
            except (WtError, OSError) as e:
                print(f'worktree: shadow of {name} at unmount failed: {e}', file=sys.stderr)
            test_barrier(name, 'remove-checked')  # test hook: writes after the first check
            # Decided on a frozen copy, as the reaper does: the first check
            # above ran on a live mount (its own record covers its steps).
            try:
                self.remove_frozen(name, 'manual')
            finally:
                os.remove(journal)
            return
        if state in ('mounted', 'stale'):
            # The upper is deleted only once the daemon is gone (finding 3).
            test_barrier(name, 'remove-checked')  # test hook: a user arriving after the check
            try:
                self.detach_for_delete(wt, upper, dev)
            except Refusal:
                os.remove(journal)
                # removesafe: remove never unlocks the registration, so it is
                # normally still locked here (holders re-locked after an unlock).
                if self.mount_state(wt) == 'mounted' and not self.registration(wt)[1]:
                    self.lock_worktree(wt)
                raise
        kill_at('remove-unmounted')
        test_barrier(name, 'remove-unmounted')  # test hook: a watcher pass while unmounted
        self.finish_remove(name, legacy, discard, state)
        if not discard:
            self.audit('remove', name=name, discard=discard, prior_state=state)
        if was_lost:
            self.svc('event', name=name, event='worktree-lost', entry='unregistered', bytes='')

    def finish_remove(self, name, legacy=None, discard=None, state=None):
        """The unmounted part of a removal, each step idempotent, the record
        last: remove and settle both run it. LEGACY, DISCARD None: as the
        record says. A discard parks the upper instead of deleting it (slice
        discard: discard_park journals and finishes the park, unregistering)."""
        wt, upper = self.wt_path(name), self.upper_dir(name)
        try:
            with open(self.op_journal(name, 'removing')) as fh:
                rec = json.load(fh)
        except (OSError, ValueError):
            rec = {}
        legacy = bool(rec.get('legacy')) if legacy is None else legacy
        discard = bool(rec.get('discard')) if discard is None else discard
        if discard and os.path.isdir(upper):
            # R3, R6: a discard parks the upper and its trash instead of
            # deleting them (one uid for every agent: any of them can discard
            # another's worktree); expiry or nothing removes them later.
            self.discard_park(name, wt, upper, self.meta(name), state or 'settled', legacy)
        self.unregister(name, wt)
        kill_at('remove-pruned')
        shutil.rmtree(upper, ignore_errors=True)
        kill_at('remove-upper-gone')
        self.drop_shadow_staging(name)  # B6 (slice lists3): the staged snapshot goes with the worktree
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', flags=['-legacy-name'] if legacy else [], name=name)
        kill_at('remove-unregistered')
        if os.path.exists(self.op_journal(name, 'undeleting')):
            os.remove(self.op_journal(name, 'undeleting'))  # its worktree is gone
        try:
            j = self.journal(name)
        except (OSError, ValueError):
            j = {'phase': 'unreadable'}
        if j is not None and not self.import_needed(j, set()):
            self.drop_import_staging(name)  # B6 (slice b6-import): the imported worktree is gone
        os.remove(self.op_journal(name, 'removing'))

    # -- folder adopt: migration of a worktree into an agent folder (design/one-folder.md A6, C5, F6)
    @property
    def adopted_root(self):
        """<uppers>/.adopted: the uppers of adopted worktrees (parked, not deleted) and one
        <name>.json marker per adopted name, naming its folder."""
        return os.path.join(self.uppers, '.adopted')

    def adopted_marker(self, name):
        p = os.path.join(self.adopted_root, f'{name}.json')
        try:
            with open(p) as f:
                return json.load(f)
        except FileNotFoundError:
            return None

    @staticmethod
    def adopt_folder_id(name):
        """The default folder id of worktree NAME: lower case, every other character a '-'
        (build-snapshotter's folder ids are [a-z0-9][a-z0-9-]{0,47})."""
        fid = re.sub(r'[^a-z0-9-]', '-', name.lower()).strip('-')[:48]
        if not re.fullmatch(r'[a-z0-9][a-z0-9-]{0,47}', fid):
            raise WtError(f'worktree name {name!r} gives no folder id; pass --folder ID')
        return fid

    def folder_cmd(self, *args, check=True):
        p = subprocess.run([self.bs, 'folder', *args], capture_output=True, text=True)
        if check and p.returncode:
            raise (Refusal if p.returncode == 75 else WtError)(
                f'folder {args[0]} failed ({p.returncode}): {p.stderr.strip()[-2000:]}')
        return p

    def adopt_state(self, fid):
        """The service's `folder adopt-state FID`: state absent, pending, adopted or other."""
        out = self.folder_cmd('adopt-state', fid).stdout
        return json.loads(next(l for l in out.splitlines() if l.startswith('{')))

    def adopt_work_dir(self, name):
        return os.path.join(self.uppers, f'.adopt-{name}')

    def adopt(self, name, fid=None, branches=()):
        """`worktree adopt NAME [--folder ID] [--branch REF...]`: convert worktree NAME into an agent
        folder of the service (`folder adopt`). Journaled (<uppers>/NAME.adopting.json): the old
        worktree stays intact (registration, upper, meta) until the service reports the folder
        adopted; a kill at any point is ended by settle_adopt (this command run again, or any
        mount-watcher or reaper pass): either the old worktree back, mounted, or the folder adopted
        and the old worktree retired (upper parked under <uppers>/.adopted, registrations ended)."""
        check_name(name)
        fid = fid or self.adopt_folder_id(name)
        self.name_lock(name, 60)
        try:
            j = self.read_op(name, 'adopting')
            if j is not None:
                self.settle_adopt(name, j)
            mark = self.adopted_marker(name)
            if mark is not None:
                raise Refusal(f'worktree {name} was adopted into folder {mark["folder"]} at {mark["time"]} (its upper is '
                              f'parked at {mark["parked"]}); it is not adopted again')
            if self.read_op(name, 'adopting') is not None:
                raise Refusal(f'the adopt of {name} into folder {j["folder"]} is still pending at the service; '
                              'run `worktree adopt` again after its recovery pass')
            return self.adopt_locked(name, fid, list(branches))
        finally:
            self.name_unlock(name)

    def adopt_locked(self, name, fid, branches):
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt, upper_dir = self.wt_path(name), self.upper_dir(name)
        upper = os.path.join(upper_dir, 'upper')
        if self.mount_state(wt) != 'mounted':
            raise Refusal(f'{wt} is not mounted ({self.mount_state(wt)}): `worktree recover {name}` first, so its state '
                          'can be read')
        admin, _ = self.registration(wt)
        if admin is None:
            raise Refusal(f'{wt} has no git registration in {self.repo}; nothing to adopt from')
        busy = [f for f in ('MERGE_HEAD', 'CHERRY_PICK_HEAD', 'REVERT_HEAD', 'BISECT_LOG', 'rebase-merge', 'rebase-apply')
                if os.path.exists(os.path.join(admin, f))]
        if busy:
            raise Refusal(f'{wt} has an operation in progress ({", ".join(busy)}); finish or abort it before the adopt '
                          '(the folder carries HEAD, branch, index, stash and submodule HEADs, not an operation\'s state)')
        if self.git('ls-files', '-u', cwd=wt):
            raise Refusal(f'{wt} has unmerged paths in its index; resolve them before the adopt')
        st = self.adopt_state(fid)
        if st['state'] != 'absent':
            raise Refusal(f'folder {fid} already exists ({st["state"]}); pass --folder with another id')
        held = self.in_use(wt, upper_dir)
        if held:
            raise Refusal(f'{wt} is in use by {", ".join(held)}; leave it first (nothing was adopted)')
        work = self.adopt_work_dir(name)
        journal = self.op_journal(name, 'adopting')
        write_json(journal, {'name': name, 'folder': fid, 'worktree': wt, 'pid': os.getpid(),
                             'time': datetime.datetime.now().isoformat(timespec='seconds')})
        kill_at('adopt-journaled')
        try:
            shutil.rmtree(work, ignore_errors=True)
            os.mkdir(work, 0o700)
            state = self.adopt_git_state(name, m, wt, admin, branches, work)
            before = self.fingerprint(upper)
            self.detach_and_wait(wt)
            kill_at('adopt-detached')
            if self.fingerprint(upper) != before:
                raise WtError(f'the upper {upper} changed while the git state was read; nothing was adopted')
            self.adopt_upper_tar(upper, os.path.join(work, 'upper.tar'))
            p = self.folder_cmd('adopt', '--project', self.project, '--name', fid, '--state', os.path.join(work, 'state.tar'),
                                '--upper', os.path.join(work, 'upper.tar'), '--json', check=False)
            kill_at('adopt-sent')
            if p.returncode:
                failure = (Refusal if p.returncode == 75 else WtError)(
                    f'folder adopt {fid} failed ({p.returncode}): {p.stderr.strip()[-2000:]}')
                raise failure
            folder = json.loads(next(l for l in p.stdout.splitlines() if l.startswith('{')))
        except BaseException as e:
            out = self.settle_adopt(name, self.read_op(name, 'adopting'))
            if out == 'finished':
                return {'name': name, 'folder': fid, 'result': 'adopted (the service finished it)'}
            raise WtError(f'{e} (adopt of {name}: {out})') if isinstance(e, Exception) else e
        self.adopt_finish(name, fid)
        self.audit('adopt', name=name, folder=fid, head=state['head'], base=state['base'])
        return {'name': name, 'folder': fid, 'mount': folder.get('mount'), 'path_in_container': folder.get('path_in_container'),
                'head': state['head'], 'branch': state['branch'], 'stash': len(state['stash']),
                'submodules': [s['path'] for s in state['submodules']], 'adopt': folder.get('adopt')}

    def adopt_git_state(self, name, m, wt, admin, branches, work):
        """state.tar for the service: state.json and the packs (objects.pack: HEAD, the commits of the
        index I and of the working tree W, the stash entries and the branches, without what the
        published line has; modules/<n>.pack: each initialized submodule's HEAD)."""
        env = dict(SHADOW_GIT_ENV, GIT_INDEX_FILE=os.path.join(work, 'index'))
        idx = self.git('rev-parse', '--path-format=absolute', '--git-path', 'index', cwd=wt).strip()
        if os.path.exists(idx):
            shutil.copyfile(idx, env['GIT_INDEX_FILE'])
        head = self.git('rev-parse', '--verify', 'HEAD^{commit}', cwd=wt).strip()
        branch = self.git('symbolic-ref', '-q', 'HEAD', cwd=wt, check=False).strip()
        if not os.path.exists(idx):
            self.git('read-tree', 'HEAD', cwd=wt, env=env)
        i_tree = self.git('write-tree', cwd=wt, env=env).strip()
        i_commit = self.git('commit-tree', i_tree, '-p', head, '-m', f'worktree adopt {name}: index', cwd=wt, env=env).strip()
        self.git('add', '-A', cwd=wt, env=env)
        w_tree = self.git('write-tree', cwd=wt, env=env).strip()
        w_commit = self.git('commit-tree', w_tree, '-p', head, '-m', f'worktree adopt {name}: working tree', cwd=wt, env=env).strip()
        refs = {}
        for b in branches:
            ref = b if b.startswith('refs/heads/') else f'refs/heads/{b}'
            refs[ref] = self.git('rev-parse', '--verify', f'{ref}^{{commit}}').strip()
        if branch:
            refs[branch] = head
        stash = []
        if self.git('rev-parse', '--verify', '-q', 'refs/stash', check=False).strip():
            for line in reversed(self.git('reflog', 'show', '--format=%H%x00%gs', 'refs/stash', '--').splitlines()):
                oid, msg = line.split('\0', 1)
                stash.append({'oid': oid, 'message': msg})
        tip = self.fetch_published()
        revs = [head, i_commit, w_commit] + [e['oid'] for e in stash] + list(refs.values()) + [f'^{tip}']
        pack = subprocess.run(['git', '-C', self.repo, 'pack-objects', '--stdout', '--revs', '--thin', '-q'],
                              input='\n'.join(revs).encode() + b'\n', capture_output=True)
        if pack.returncode:
            raise WtError(f'pack-objects of the adopt of {name} failed: {pack.stderr.decode(errors="replace").strip()}')
        with open(os.path.join(work, 'objects.pack'), 'wb') as f:
            f.write(pack.stdout)
        subs, members = [], []
        gitlinks = [l.split('\t', 1)[1] for l in self.git('ls-tree', '-r', '-z', w_tree, cwd=wt).split('\0')
                    if l.startswith('160000 ')]
        for i, path in enumerate(gitlinks):
            sub = os.path.join(wt, path)
            if not os.path.lexists(os.path.join(sub, '.git')):
                continue  # not initialized in the worktree: the folder shows the lowers' checkout
            shead = run_git(sub, 'rev-parse', '--verify', '-q', 'HEAD^{commit}', check=False).strip()
            if not shead:
                continue
            at_base = run_git(self.repo, 'ls-tree', m['base'], '--', path, check=False).split()
            # The base's submodule commit is in the snapshots' modules/<path>: not sent again.
            exclude = [f'^{at_base[2]}'] if len(at_base) >= 3 and subprocess.run(
                ['git', '-C', sub, 'cat-file', '-e', at_base[2] + '^{commit}'], capture_output=True).returncode == 0 else []
            sp = subprocess.run(['git', '-C', sub, 'pack-objects', '--stdout', '--revs', '--thin', '-q'],
                                input=('\n'.join([shead] + exclude) + '\n').encode(), capture_output=True)
            if sp.returncode:
                raise WtError(f'pack-objects of submodule {path} failed: {sp.stderr.decode(errors="replace").strip()}')
            member = f'modules/{i}.pack'
            with open(os.path.join(work, f'module-{i}.pack'), 'wb') as f:
                f.write(sp.stdout)
            members.append((member, os.path.join(work, f'module-{i}.pack')))
            subs.append({'path': path, 'head': shead, 'pack': member})
        state = {'version': 1, 'worktree': name, 'base': m['base'], 'head': head, 'branch': branch,
                 'index_tree': i_tree, 'work_tree': w_tree, 'index_commit': i_commit, 'work_commit': w_commit,
                 'branches': refs, 'stash': stash, 'submodules': subs}
        with open(os.path.join(work, 'state.json'), 'w') as f:
            json.dump(state, f, sort_keys=True)
        with tarfile.open(os.path.join(work, 'state.tar'), 'w') as t:
            t.add(os.path.join(work, 'state.json'), arcname='state.json')
            t.add(os.path.join(work, 'objects.pack'), arcname='objects.pack')
            for member, path in members:
                t.add(path, arcname=member)
        return state

    @staticmethod
    def adopt_upper_tar(upper, dst):
        """The raw upper UPPER as a PAX tar at DST: entries as they are (no link followed), whiteouts as
        0/0 character devices, hard links as links, opaque directories with their opaque xattr."""
        with tarfile.open(dst, 'w', format=tarfile.PAX_FORMAT) as t:
            for dirpath, dirnames, filenames in os.walk(upper):
                rel = os.path.relpath(dirpath, upper)
                for n in sorted(dirnames + filenames):
                    full = os.path.join(dirpath, n)
                    arc = n if rel == '.' else f'{rel}/{n}'
                    ti = t.gettarinfo(full, arcname=arc)
                    if ti is None:
                        raise WtError(f'{full} is a socket or another file a tar cannot carry; move it out of the worktree '
                                      'before the adopt')
                    if ti.isdir():
                        for x in os.listxattr(full, follow_symlinks=False):
                            if x.endswith('opaque'):
                                ti.pax_headers['SCHILY.xattr.' + x] = os.getxattr(full, x, follow_symlinks=False).decode(errors='replace')
                    if ti.isreg():
                        with open(full, 'rb') as f:
                            t.addfile(ti, f)
                    else:
                        t.addfile(ti)

    def settle_adopt(self, name, j):
        """An adopt a kill interrupted (or one that failed), from the service's answer: adopted ->
        the old worktree is retired (adopt_finish); absent or another folder -> the old worktree is
        mounted again and the record goes; pending (the service's adopt runs, or its journal waits for
        the recovery pass) -> nothing yet, the record stays. Returns 'finished', 'rolled back' or
        'pending: <why>'."""
        if j is None:
            return 'nothing recorded'
        st = self.adopt_state(j['folder'])
        if st['state'] == 'pending':
            return f'pending: {st.get("why")}'
        if st['state'] == 'adopted' and (st.get('adopted') or {}).get('worktree') == name:
            self.adopt_finish(name, j['folder'])
            return 'finished'
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted' and self.meta(name) is not None:
            self.recover(name)
        shutil.rmtree(self.adopt_work_dir(name), ignore_errors=True)
        os.remove(self.op_journal(name, 'adopting'))
        return 'rolled back'

    def adopt_finish(self, name, fid):
        """The old worktree of an adopted folder retires, each step idempotent, the record last: the
        git registration ends (commits only it records kept as lost refs, as remove does), the
        service's registration ends, the upper is parked under <uppers>/.adopted/<name> (not deleted),
        the marker names the folder."""
        wt, upper_dir = self.wt_path(name), self.upper_dir(name)
        if self.mount_state(wt) == 'stale':
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        elif self.mount_state(wt) == 'mounted':
            # Mounted again after the upper was sent (by hand, `worktree recover`): what the folder
            # adopted is what was sent; the old view goes before its upper is parked.
            self.detach_and_wait(wt)
        self.unregister(name, wt)
        self.svc('unregister', name=name)
        kill_at('adopt-unregistered')
        os.makedirs(self.adopted_root, mode=0o700, exist_ok=True)
        parked = os.path.join(self.adopted_root, name)
        mark = self.adopted_marker(name)
        if mark is not None:
            parked = mark['parked']
        if os.path.isdir(upper_dir):
            if os.path.lexists(parked):
                parked = f'{parked}-{int(time.time())}'
            os.rename(upper_dir, parked)
        if mark is None:
            write_json(os.path.join(self.adopted_root, f'{name}.json'),
                       {'name': name, 'folder': fid, 'parked': parked, 'time': datetime.datetime.now().isoformat(timespec='seconds')})
        kill_at('adopt-parked')
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        shutil.rmtree(self.adopt_work_dir(name), ignore_errors=True)
        if os.path.exists(self.op_journal(name, 'adopting')):
            os.remove(self.op_journal(name, 'adopting'))

    # -- R8: shadow snapshots of a worktree's changes
    def ensure_shadow_dir(self):
        """The caller's staging area, readable by the service's group (0750)."""
        d = shadow_root(self.info['root'], os.getuid(), self.project)
        for x in (os.path.dirname(d), d):
            try:
                os.mkdir(x, 0o750)
            except FileExistsError:
                pass
            st = os.lstat(x)
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o027:
                raise WtError(f'{x} must be a directory owned by uid {os.getuid()} without group or other write; '
                              f'it is mode {oct(st.st_mode & 0o7777)} owned by uid {st.st_uid}; no shadow staged there')
        return d

    def drop_shadow_staging(self, name):
        """B6 (slice lists3): delete NAME's staging in the caller's shadow
        area -- <name>.snap (the last snapshot, already consumed by the
        service: the shadow ref holds it) and the <name>.tmp-XXXXXXXX of a
        killed take_shadow. The caller holds NAME's lock, so no take_shadow of
        NAME is live. Returns the entries removed."""
        d = shadow_root(self.info['root'], os.getuid(), self.project)
        try:
            entries = os.listdir(d)
        except OSError:
            return []
        gone = []
        for e in sorted(entries):
            if e == f'{name}.snap' or (e.startswith(f'{name}.tmp-') and re.fullmatch(r'[a-z0-9_]{8}', e[len(name) + 5:])):
                shutil.rmtree(os.path.join(d, e), ignore_errors=True)
                gone.append(e)
        return gone

    def sweep_shadow_staging(self):
        """B6 (slice lists3): the shadow staging of names without a worktree
        (a remove killed before drop_shadow_staging, an upper lost with the
        store): dropped by every settle, each under the name's lock taken
        without waiting (a busy name is left for the next pass)."""
        d = shadow_root(self.info['root'], os.getuid(), self.project)
        try:
            entries = os.listdir(d)
        except OSError:
            return []
        names = set()
        for e in entries:
            m = re.fullmatch(r'(.+)(?:\.snap|\.tmp-[a-z0-9_]{8})', e)
            if m:
                names.add(m.group(1))
        gone = []
        for name in sorted(names):
            if os.path.lexists(self.upper_dir(name)):
                continue
            try:
                self.name_lock(name, 0, legacy=True)
            except (Refusal, WtError):
                continue
            try:
                if not os.path.lexists(self.upper_dir(name)):  # not created meanwhile
                    gone += self.drop_shadow_staging(name)
            finally:
                self.name_unlock(name)
        return gone

    @staticmethod
    def upper_changes(top):
        """What an upper changes, read from the upper itself: files and
        symlinks it holds, paths it whites out, directories it makes opaque
        (the top-level .git pointer is not a change)."""
        files, deleted, opaque = [], [], []
        for dirpath, dirnames, filenames in os.walk(top):
            rel = os.path.relpath(dirpath, top)
            rel = '' if rel == '.' else rel
            try:
                xattrs = os.listxattr(dirpath, follow_symlinks=False)
            except OSError:
                xattrs = []
            if rel and (OPAQUE in filenames or any(x.endswith('opaque') for x in xattrs)):
                opaque.append(rel)
            for n in dirnames + filenames:
                p = f'{rel}/{n}' if rel else n
                if n == OPAQUE or p == '.git':
                    continue
                if n.startswith('.wh.'):
                    deleted.append(f'{rel}/{n[4:]}' if rel else n[4:])
                    continue
                st = os.lstat(os.path.join(dirpath, n))
                if stat.S_ISCHR(st.st_mode) and st.st_rdev == 0:
                    deleted.append(p)
                elif stat.S_ISREG(st.st_mode) or stat.S_ISLNK(st.st_mode):
                    files.append(p)
        return files, deleted, opaque

    def stage_file(self, name, full, dst):
        """Copy FULL to DST whole: its size, mtime, ctime and inode are read
        before and after the copy, and the copy is repeated until they agree
        (SHADOW_TRIES), so a file written meanwhile is staged either as it was
        or as it became, never torn. {'vanished': True} for a file deleted
        meanwhile; {'link': target} for a symlink."""
        for _ in range(SHADOW_TRIES):
            try:
                st1 = os.lstat(full)
                key = (st1.st_size, st1.st_mtime_ns, st1.st_ctime_ns, st1.st_ino, st1.st_mode)
                if stat.S_ISLNK(st1.st_mode):
                    target = os.readlink(full)
                    st2 = os.lstat(full)
                    if key == (st2.st_size, st2.st_mtime_ns, st2.st_ctime_ns, st2.st_ino, st2.st_mode):
                        return {'link': target}
                    continue
                copied = 0
                with open(os.open(full, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC), 'rb') as src, \
                        open(os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_CLOEXEC, 0o640), 'wb') as out:
                    first = True
                    while True:
                        buf = src.read(1 << 16)
                        if not buf:
                            break
                        out.write(buf)
                        copied += len(buf)
                        if first:
                            first = False
                            test_barrier(name, 'shadow-copying')  # test hook: a write during the copy
                st2 = os.lstat(full)
            except FileNotFoundError:
                return {'vanished': True}
            if key == (st2.st_size, st2.st_mtime_ns, st2.st_ctime_ns, st2.st_ino, st2.st_mode) and copied == st2.st_size:
                return {'size': copied, 'mode': st2.st_mode & 0o7777}
        raise Refusal(f'{full} changed during each of {SHADOW_TRIES} copies; no shadow taken now '
                      '(the previous one stays)')

    @holding_name_lock(60)
    def shadow(self, name):
        return self.take_shadow(name)

    def gitlinks(self, wt):
        """Paths of the worktree's gitlinks (submodules), from its index only."""
        out = set()
        for rec in self.git('ls-files', '-s', '-z', cwd=wt).split('\0'):
            if rec.startswith('160000 '):
                out.add(rec.split('\t', 1)[1])
        return out

    def index_changes(self, wt, base, tmp, staged):
        """The worktree's index where it differs from BASE (`git diff-index
        --cached`: the index against a tree, no walk of the worktree), each
        staged blob copied out of the user's repository into TMP/data."""
        out = {}
        recs = self.git('diff-index', '--cached', '-z', '--no-renames', base, cwd=wt).split('\0')
        for i in range(0, len(recs) - 1, 2):
            _, mode, _, oid, st = recs[i].lstrip(':').split()
            rel = recs[i + 1]
            if st == 'D':
                out[rel] = {'mode': '0'}
            elif mode == '160000':
                out[rel] = {'mode': mode, 'oid': oid}
            else:
                data = subprocess.run(['git', '-C', wt, 'cat-file', 'blob', oid], capture_output=True, check=True).stdout
                n = staged[0]
                staged[0] += 1
                with open(os.path.join(tmp, 'data', str(n)), 'wb') as fh:
                    fh.write(data)
                out[rel] = {'mode': mode, 'size': len(data), 'data': n}
        return out

    def take_shadow(self, name):
        """R8: the worktree's non-ignored changed and untracked files and its
        deletions, taken from its upper (exactly the set of changes), filtered
        by `git check-ignore --stdin` on those paths only, plus its index
        where it differs from the base; staged in a temporary directory, then
        renamed to <name>.snap and stored by the service. A path git cannot
        store is skipped and reported per path (a nested repository's .git,
        a file inside a gitlink); a file deleted meanwhile is skipped and
        reported as vanished."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        if os.path.exists(self.op_journal(name, 'restoring')):
            return {'name': name, 'shadow': None, 'skipped': 'a restore from the shadow is unfinished; settle finishes it first'}
        wt = self.wt_path(name)
        state = self.mount_state(wt)
        if state != 'mounted':
            return {'name': name, 'shadow': None, 'skipped': f'not mounted ({state}): its ignore rules cannot be read'}
        top = os.path.join(self.upper_dir(name), 'upper')
        files, deleted, opaque = self.upper_changes(top)
        links = self.gitlinks(wt)
        skipped = {}

        def why_not(p):
            parts = p.split('/')
            if '.git' in parts:
                return 'nested repository metadata (.git)'
            for i in range(1, len(parts)):
                if '/'.join(parts[:i]) in links:
                    return f'inside gitlink {"/".join(parts[:i])} (its own repository holds it)'
            return None

        for group in (files, deleted, opaque):
            keep = []
            for p in group:
                why = why_not(p)
                if why:
                    skipped[p] = why
                else:
                    keep.append(p)
            group[:] = keep
        ignored = set()
        if files:
            p = subprocess.run(['git', '-C', wt, 'check-ignore', '--stdin', '-z'], input='\0'.join(files) + '\0',
                               capture_output=True, text=True)
            if p.returncode not in (0, 1):
                raise WtError(f'git check-ignore in {wt} failed ({p.returncode}): {p.stderr.strip()}')
            ignored = {x for x in p.stdout.split('\0') if x}
        todo = [x for x in files if x not in ignored]
        size = 0
        for rel in todo:
            try:
                size += os.lstat(os.path.join(top, rel)).st_size
            except FileNotFoundError:
                pass
        cap = int(self.info.get('shadow_worktree_max_bytes') or 0)
        if cap and size > cap:
            raise Refusal(f'shadow of {name}: {size} bytes of changes, over shadow_worktree_max_bytes {cap}; refused whole '
                          '(never truncated), the previous shadow stays')
        head = self.git('rev-parse', 'HEAD', cwd=wt).strip()
        d = self.ensure_shadow_dir()
        # Staging dirs of a take_shadow of NAME killed before its rename (R4,
        # slice r4-none): every caller holds NAME's lock, so none is live.
        # Exactly mkdtemp's names (8 characters after the prefix): a
        # worktree named "<name>.tmp-x..." stages under a longer name.
        for e in os.listdir(d):
            if e.startswith(f'{name}.tmp-') and re.fullmatch(r'[a-z0-9_]{8}', e[len(name) + 5:]):
                shutil.rmtree(os.path.join(d, e), ignore_errors=True)
        tmp = tempfile.mkdtemp(prefix=f'{name}.tmp-', dir=d)
        vanished = []
        try:
            os.chmod(tmp, 0o750)
            os.mkdir(os.path.join(tmp, 'data'), 0o750)
            staged, n = {}, [0]
            for rel in todo:
                e = self.stage_file(name, os.path.join(top, rel), os.path.join(tmp, 'data', str(n[0])))
                if e.get('vanished'):
                    vanished.append(rel)
                    continue
                if 'size' in e:
                    e['data'] = n[0]
                    n[0] += 1
                staged[rel] = e
            index = self.index_changes(wt, m['base'], tmp, n)
            write_json(os.path.join(tmp, 'manifest.json'),
                       {'uid': os.getuid(), 'project': self.project, 'name': name, 'base': m['base'], 'head': head,
                        'files': staged, 'index': index, 'deleted': sorted(deleted), 'opaque': sorted(opaque),
                        'ignored': len(ignored), 'taken': datetime.datetime.now().isoformat(timespec='seconds')})
            os.chmod(os.path.join(tmp, 'manifest.json'), 0o640)
            final = os.path.join(d, f'{name}.snap')
            if os.path.lexists(final):
                shutil.rmtree(final)  # stored already: the service consumed it under this name lock
            os.rename(tmp, final)
            fsync_dir(d)
        except BaseException:
            shutil.rmtree(tmp, ignore_errors=True)
            raise
        self.sync_engine_refs(name, wt)
        rec = self.svc('shadow', name=name)[0]
        rec.update(vanished=vanished, skipped=skipped)
        if not rec.get('unchanged'):
            self.audit('shadow', **rec)
        return rec

    def shadow_info(self, name):
        """The caller's shadow of NAME, from the service: None without one."""
        rec = self.svc('shadowinfo', name=name)[0]
        return rec if rec.get('commit') else None

    @holding_name_lock(60)
    def restore_from_shadow(self, name):
        """R8: recreate worktree NAME, lost with the store, from the canonical
        chain of its base plus its shadow: the shadow's files are written into
        the new view with their exact modes and its deletions applied; HEAD is
        put back to the recorded commit when this repository has it, then the
        index as it was stored. Ignored files and build outputs are not in the
        shadow."""
        recs = self.svc('shadowget', name=name)
        hdr = recs[0]
        if not hdr.get('commit'):
            # The engine refs rebuild a git registration over an existing
            # upper; with the upper gone they hold no files to rebuild from.
            raise WtError(f'no shadow snapshot {hdr["ref"]} in {hdr["repo"]}: worktree {name} cannot be restored '
                          f'(its upper is gone and its changes were never stored; `worktree create {name}` starts it afresh)')
        if self.meta(name) is not None or os.path.exists(self.upper_dir(name)):
            raise WtError(f'worktree {name} exists ({self.upper_dir(name)}); restore only recreates a worktree '
                          'whose upper is gone')
        for n, path, *_ in self.lost():
            if n == name:
                self.git('worktree', 'unlock', path, check=False)
                self.git('worktree', 'remove', '--force', path, check=False)
                self.git('worktree', 'prune')
                if os.path.isdir(path) and not os.path.ismount(path) and not os.listdir(path):
                    os.rmdir(path)  # the bare mountpoint the loss left
        info = hdr['trailers']
        base = info['Shadow-Base']
        # R4 (slice r4-none): journaled before the worktree is created. A
        # kill before create finished ends rolled back (settle undoes the
        # create, then drops this record; the shadow stays in the service); a
        # kill after it ends rolled forward (settle_restore writes the shadow
        # again, every step a re-do). take_shadow refuses while it exists, so
        # a half-restored view never replaces the shadow.
        journal = self.op_journal(name, 'restoring')
        write_json(journal, {'name': name, 'shadow': hdr['commit'], 'pid': os.getpid()})
        kill_at('restore-journaled')
        wt, _, _ = self.create(name, base)
        kill_at('restore-created')
        rec = self.apply_shadow(name, wt, hdr, recs)
        os.unlink(journal)
        return rec

    def apply_shadow(self, name, wt, hdr, recs):
        """Write the shadow HDR, RECS (shadowget) into the fresh view WT of
        NAME, then HEAD and the index; every step a re-do (settle_restore
        reruns it after a kill)."""
        info = hdr['trailers']
        base = info['Shadow-Base']
        modes = json.loads(info.get('Shadow-Modes') or '{}')
        written = removed = 0
        index = []
        for r in recs[1:]:
            path, mode = r['path'], r['mode']
            check_tree_path(path)
            if r['kind'] == 'index':
                if r['status'] == 'D':
                    index.append(f'0 {"0" * 40}\t{path}')
                elif mode == '160000':
                    index.append(f'160000 {r["oid"]}\t{path}')
                else:
                    oid = subprocess.run(['git', '-C', wt, 'hash-object', '-w', '--stdin'], input=base64.b64decode(r['data']),
                                         capture_output=True, check=True).stdout.decode().strip()
                    index.append(f'{mode} {oid}\t{path}')
                continue
            full = os.path.join(wt, path)
            if r['status'] == 'D':
                if os.path.lexists(full):
                    os.unlink(full)
                removed += 1
                continue
            os.makedirs(os.path.dirname(full), exist_ok=True)
            if os.path.lexists(full):
                os.unlink(full)
            blob = base64.b64decode(r['data'])
            if mode == '120000':
                os.symlink(blob.decode(), full)
            else:
                with open(full, 'wb') as fh:
                    fh.write(blob)
                os.chmod(full, int(modes[path], 8) if path in modes else 0o755 if mode == '100755' else 0o644)
            written += 1
            if written == 1:
                kill_at('restore-partial')
        head = info.get('Shadow-Head', '')
        head_restored = bool(head) and \
            subprocess.run(['git', '-C', wt, 'cat-file', '-e', head + '^{commit}'], capture_output=True).returncode == 0
        if head_restored:
            self.git('reset', '-q', '--soft', head, cwd=wt)
        # The index as stored: the base's entries plus the stored differences.
        self.git('read-tree', base, cwd=wt)
        if index:
            self.git('update-index', '-z', '--add', '--index-info', input='\0'.join(index) + '\0', cwd=wt)
        self.git('update-index', '-q', '--refresh', cwd=wt, check=False)
        rec = {'name': name, 'worktree': wt, 'shadow': hdr['commit'], 'base': base, 'written': written, 'deleted': removed,
               'index_entries': len(index), 'head': head if head_restored else base,
               'head_missing': None if head_restored else f'{head} is not in this repository; HEAD stays at the base',
               'build_outputs_lost': int(info.get('Shadow-Ignored', 0)), 'taken': info.get('Shadow-Taken'),
               'not_covered': SHADOW_NOT_COVERED,
               'restored_from': f'shadow {hdr["commit"][:12]}, taken {info.get("Shadow-Taken")}'}
        self.audit('restore', **rec)
        self.sync_engine_refs(name, wt)
        return rec

    def status(self, name):
        m = self.meta(name) or {}
        wt = self.wt_path(name)
        rec = {'name': name, 'base': m.get('base'), 'chain': m.get('chain'), 'worktree': wt,
               'mount': self.mount_state(wt),
               # Recreated here when there is space; what is still missing or short is shown.
               'reserve': self.reserve.fill() if os.path.isdir(self.uppers) else self.reserve.state()}
        dropped = self.reserve.dropped()
        rec['audit_records_dropped'] = 'unknown (counter missing)' if dropped is None else dropped
        lowers = m.get('lowers') or []
        rec['lowers'] = 'complete' if lowers and all(os.path.exists(l + '.json') for l in lowers) else 'missing'
        rec['depth'] = len(lowers)
        admin, locked = self.registration(wt)
        rec['registered'] = admin is not None
        rec['locked'] = locked
        if admin is not None and locked and not os.path.exists(self.upper_dir(name)) and not m:
            # R7: the store loss took its upper (and meta); what worktree ls
            # lists as lost.
            rec['health'] = f'lost (store cleared at {self.loss_time(wt)})'
            return rec
        if admin is None and rec['mount'] != 'absent':
            # The registration was deleted behind our back (git worktree
            # remove/prune, rm of its admin directory). With an engine state
            # it is restorable (gpt GS-A); `remove --discard` would drop the
            # only working registration of its commits.
            rec['upper_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'upper'))
            info = self.engine_info(name)
            if info:
                rec['engine_state'] = {'head': info['state']['refs']['HEAD'], 'checked': info.get('checked')}
                rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)
                rec['health'] = (f'restorable: git registration gone; `worktree restore {name}` (or `worktree recover '
                                 f'{name}`) rebuilds it from the engine state of {info.get("checked")}')
            else:
                rec['health'] = f'orphaned: git registration gone and no engine state; run `worktree remove --discard {name}`'
            return rec
        top = os.path.join(self.upper_dir(name), 'upper')
        if rec['mount'] == 'absent' and admin is not None and os.path.isdir(top) and \
                not os.path.isfile(os.path.join(top, '.git')):
            # Unmounted, and its upper shows the contents were deleted
            # through the mount (the .git file is gone or whited out: a
            # whiteout is a character device of the same name).
            rec['top_level_whiteouts'] = self.top_whiteouts(top)
            rec['upper_bytes'] = dir_bytes(top)
            rec['health'] = (f'broken: {wt} is not mounted and its upper lost .git ({rec["top_level_whiteouts"]} '
                             f'top-level whiteouts: contents deleted through the mount); '
                             f'run `worktree remove --discard {name}`')
            return rec
        if rec['mount'] == 'mounted' and not os.path.lexists(os.path.join(wt, '.git')):
            # Registered, mounted, but the merged view lost its .git file: the
            # contents were deleted through the mount (an agent's `rm -rf` of
            # the worktree after git refused to remove the mountpoint, 22:47 to
            # 23:28 on 2026-12-03).  The upper then holds top-level whiteouts.
            top = os.path.join(self.upper_dir(name), 'upper')
            wh = sum(1 for e in os.scandir(top)
                     if e.name.startswith('.wh.') or
                     stat.S_ISCHR(e.stat(follow_symlinks=False).st_mode)) if os.path.isdir(top) else 0
            rec['top_level_whiteouts'] = wh
            rec['upper_bytes'] = dir_bytes(top)
            rec['health'] = (f'broken: {wt}/.git is missing from the merged view ({wh} top-level '
                             f'whiteouts: contents deleted through the mount); '
                             f'run `worktree remove --discard {name}`')
            return rec
        if rec['mount'] == 'mounted':
            try:
                st = self.git('status', '--porcelain', cwd=wt)
            except WtError as e:
                rec['mount'] = 'broken'
                rec['error'] = str(e)
                rec['health'] = 'needs-recover'
                return rec
            rec['changed'] = sum(1 for l in st.splitlines() if not l.startswith('??'))
            rec['untracked'] = sum(1 for l in st.splitlines() if l.startswith('??'))
            rec['deleted'] = len(self.git('ls-files', '--deleted', cwd=wt).splitlines())
            rec['head'] = self.git('rev-parse', '--short=12', 'HEAD', cwd=wt).strip()
        rec['upper_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'upper'))
        rec['trash_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'trash'))
        try:
            rec['max_upper_bytes'] = int(open(os.path.join(self.upper_dir(name), 'max_upper_bytes')).read())
        except (OSError, ValueError):
            rec['max_upper_bytes'] = None  # mounted before the cap existed: unbounded
        try:
            # The mount's last refused removal (the trash full), with the way out.
            rec['trash_full'] = json.loads(open(os.path.join(self.upper_dir(name), 'trash.refused')).read())
        except (OSError, ValueError):
            pass
        # The fork's measure of the cap: the upper only (data, inodes, xattrs).
        rec['charged_bytes'] = upper_charge(os.path.join(self.upper_dir(name), 'upper'))
        if rec['max_upper_bytes'] and rec['charged_bytes'] > rec['max_upper_bytes']:
            # Kept as it is (nothing is deleted): the mount refuses every
            # growth until files are deleted (a removal frees its charge).
            rec['upper_over_cap'] = (f'upper charges {rec["charged_bytes"]} bytes, above max_upper_bytes '
                                     f'{rec["max_upper_bytes"]}: writes fail with ENOSPC until files are deleted')
        try:
            sh = self.shadow_info(name)
        except WtError as e:
            sh, rec['shadow_error'] = None, str(e)
        rec['shadow_age_s'] = sh['age_s'] if sh else None
        rec['shadow_bytes'] = int(sh['trailers'].get('Shadow-Bytes', 0)) if sh else None
        try:
            snap = os.path.join(shadow_root(self.info['root'], os.getuid(), self.project), f'{name}.snap')
            rec['shadow_checked_s'] = max(0, int(time.time() - os.lstat(snap).st_mtime))
        except OSError:
            rec['shadow_checked_s'] = None
        rec['shadow_not_covered'] = SHADOW_NOT_COVERED
        rec['engine_state_repo'] = self.info.get('private_repo')
        info = self.engine_info(name)
        if info:
            rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)
        healthy = rec['mount'] == 'mounted' and rec['lowers'] == 'complete' and admin is not None
        rec['health'] = (RESTORED if m.get('restored') else 'ok') if healthy else 'needs-recover'
        if m.get('restored'):
            rec['restored'] = m['restored']
        hours = float(self.info.get('idle_reap_hours') or 0)
        if healthy and hours:
            idle = self.idle_hours(name)
            rec['idle_hours'] = round(idle, 4)
            if idle_enough(idle, hours):
                work = self.unfinished_work(wt) or self.trash_work_at(os.path.join(self.upper_dir(name), 'trash'))
                rec['idle'] = f'idle-with-work: {work}' if work else 'idle: reapable'
        return rec

    @staticmethod
    def top_whiteouts(top):
        try:
            return sum(1 for e in os.scandir(top)
                       if e.name.startswith('.wh.') or stat.S_ISCHR(e.stat(follow_symlinks=False).st_mode))
        except OSError:
            return 0  # unreadable: upper_work treats it as holding work

    def idle_hours(self, name):
        """Hours since anything in the worktree's upper changed (mtime or
        ctime of any entry, the upper itself included)."""
        newest = 0
        for dirpath, dirnames, filenames in os.walk(os.path.join(self.upper_dir(name), 'upper')):
            for n in [''] + dirnames + filenames:
                try:
                    st = os.lstat(os.path.join(dirpath, n))
                except OSError:
                    continue
                newest = max(newest, st.st_mtime, st.st_ctime)
        return (time.time() - newest) / 3600

    def trash_entries(self, name):
        """(sequence, path, file) of every file kept in the trash, newest
        first. The mount numbers its entries <ns>-<seq> with a sequence
        that only grows (across remounts too); the wall-clock ns part could
        step backwards, so it does not order versions."""
        top = os.path.join(self.upper_dir(name), 'trash')
        out = []
        if not os.path.isdir(top):
            return out
        for stamp in os.listdir(top):
            tail = stamp.split('-', 1)[1] if '-' in stamp else ''
            ns = int(tail) if tail.isdigit() else -1
            base = os.path.join(top, stamp)
            for dirpath, _, filenames in os.walk(base):
                for n in filenames:
                    full = os.path.join(dirpath, n)
                    out.append((ns, os.path.relpath(full, base), full))
        return sorted(out, reverse=True)

    def orphan_entries(self, orphan):
        """(rank, path, file) of a parked orphan (E2): the files its upper
        holds (whiteouts and the root .git pointer are not files of the
        work), ranked before the versions its trash keeps."""
        if orphan not in self.orphans():
            raise WtError(f'no orphaned upper {orphan!r} (worktree ls lists them)')
        top = os.path.join(self.uppers, orphan, 'upper')
        out = []
        for dirpath, _, filenames in os.walk(top):
            for n in filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                if stat.S_ISCHR(st.st_mode) or n.startswith('.wh.') or (dirpath == top and n == '.git'):
                    continue
                out.append((1 << 64, os.path.relpath(full, top), full))
        return sorted(out, reverse=True) + self.trash_entries(orphan)

    def discard_orphan(self, orphan):
        """Delete a parked orphan and its journal: the owner's explicit
        discard of exactly that orphan (R3a)."""
        if orphan not in self.orphans():
            raise WtError(f'no orphaned upper {orphan!r} (worktree ls lists them)')
        path = os.path.join(self.uppers, orphan)
        # A live worktree an older client created under a name containing
        # '.orphan-' sits here too (red-team finding 7): refuse anything that
        # is a worktree's own upper, is mounted, or whose name lock is held.
        try:
            with open(os.path.join(path, 'meta.json')) as fh:
                own = json.load(fh).get('name') == orphan
        except (OSError, ValueError, AttributeError):
            own = False
        if own or self.mount_state(self.wt_path(orphan)) != 'absent':
            raise WtError(f'{orphan!r} is a live worktree (its own upper or mounted), not a parked orphan; not discarded')
        owner = orphan.split('.orphan-', 1)[0]
        self.name_lock(owner, 0)
        try:
            self.discard_orphan_locked(orphan, path)
        finally:
            self.name_unlock(owner)

    def discard_orphan_locked(self, orphan, path):
        # Never while anything uses it (slice gitstate): a mount over it or a
        # process inside it would lose its files.
        mounts = fuse_mounts_of([path])
        with open('/proc/self/mountinfo') as f:
            mounts += [l.split()[4] for l in f if l.split()[4] == path or l.split()[4].startswith(path + '/')
                       or f'={path}/' in l or f'={path},' in l or f':{path}/' in l]
        held = self.upper_busy(path)
        if mounts or held:
            raise Refusal(f'orphan {orphan} is in use: mounted by {mounts or "nothing"}, held by '
                          f'{held or "nothing"}; orphan-discard refused until they are gone')
        journal = f'{path}.reaping.json'
        # R4: the decision is recorded first (phase discarding); a discard a
        # crash cut short is finished by restore_reaping in the next pass,
        # and the half-deleted orphan is no longer listed meanwhile.
        j = json.load(open(journal)) if os.path.exists(journal) else {'name': orphan.split('.orphan-')[0], 'aside': path}
        write_json(journal, {**j, 'phase': 'discarding', 'orphan': path})
        kill_at('orphan-discard-marked')
        shutil.rmtree(path)
        kill_at('orphan-discard-deleted')
        os.remove(journal)
        self.audit('orphan-discarded', orphan=orphan)

    # -- discarded worktrees (R3, R6): parked under <uppers>/.discarded
    @property
    def discarded_root(self):
        return os.path.join(self.uppers, '.discarded')

    def ensure_discarded(self):
        """<uppers>/.discarded, 0700 and the caller's, as ensure_uppers: a
        parked upper is readable only by its owner and lies outside every
        mountpoint and every layer a mount serves."""
        self.ensure_uppers()
        d = self.discarded_root
        try:
            os.mkdir(d, 0o700)
        except FileExistsError:
            pass
        st = os.lstat(d)
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise WtError(f'{d} must be a directory owned by uid {os.getuid()} with mode 0700 '
                          f'(it is {oct(st.st_mode & 0o7777)} owned by uid {st.st_uid}); refusing to park a discard there')
        return d

    def discard_park(self, name, wt, upper, meta, state, legacy=False):
        """Journal, then finish (discard_finish) the park of NAME's upper."""
        root = self.ensure_discarded()
        now = datetime.datetime.now()
        entry = f'{name}-{now:%Y%m%dT%H%M%S}.{now.microsecond:06d}'
        admin, _ = self.registration(wt)
        j = {'name': name, 'entry': entry, 'worktree': wt, 'upper': upper, 'admin': admin,
             'base': (meta or {}).get('base'), 'created': (meta or {}).get('created'),
             'parked_at': time.time(), 'prior_state': state, 'legacy': legacy}
        # R4: journaled before anything moves; a killed discard is finished
        # by the next automatic pass (restore_discarding).
        write_json(os.path.join(root, f'{entry}.discarding.json'), j)
        if os.environ.get('WT_TEST_KILL_AT') == 'discard-journaled':
            os.kill(os.getpid(), 9)
        self.discard_finish(j)

    def discard_finish(self, j):
        """Idempotent: copy the git admin files (index, HEAD, logs) next to
        the upper, move the upper (with its trash) into <uppers>/.discarded,
        then unregister; the journal goes last."""
        name, wt, upper = j['name'], j['worktree'], j['upper']
        dest = os.path.join(self.discarded_root, j['entry'])
        keep = os.path.join(upper, 'discard')
        if not os.path.exists(dest) and os.path.isdir(upper) and \
                (self.meta(name) or {}).get('created') == j['created']:
            if j['admin'] and os.path.isdir(j['admin']):
                shutil.copytree(j['admin'], os.path.join(keep, 'admin'), symlinks=True, dirs_exist_ok=True)
            os.makedirs(keep, exist_ok=True)
            write_json(os.path.join(keep, 'record.json'),
                       {**{k: j[k] for k in ('name', 'entry', 'worktree', 'base', 'created', 'parked_at', 'prior_state')},
                        'mode': stat.S_IMODE(os.lstat(upper).st_mode)})
            os.rename(upper, dest)
        if os.path.isdir(dest):
            os.chmod(dest, 0o700)  # readable only by its owner while parked
        if os.environ.get('WT_TEST_KILL_AT') == 'discard-moved':
            os.kill(os.getpid(), 9)
        # Exactly this registration, its commits kept (red-team 5, 7: never a
        # global prune).
        self.unregister(name, wt)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', flags=['-legacy-name'] if j.get('legacy') else [], name=name)
        self.drop_shadow_staging(name)  # B6 (slice lists3): the staged snapshot goes with the worktree
        os.remove(os.path.join(self.discarded_root, f'{j["entry"]}.discarding.json'))
        self.audit('remove', name=name, discard=True, parked=dest, prior_state=j.get('prior_state'),
                   bytes=dir_bytes(dest) if os.path.isdir(dest) else 0)
        self.report_discarded(name, 'discard-parked')

    def restore_discarding(self):
        """Finish discards a kill interrupted (their journals)."""
        done = []
        root = self.discarded_root
        if not os.path.isdir(root):
            return done
        for e in sorted(os.listdir(root)):
            if not e.endswith('.discarding.json'):
                continue
            j = json.load(open(os.path.join(root, e)))
            try:
                self.name_lock(j['name'], 0)
            except Refusal:
                done.append({'name': j['name'], 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                self.discard_finish(j)
                done.append({'name': j['name'], 'action': 'restore', 'restored': f'discard completed (parked as {j["entry"]})'})
                self.audit('discard-restored', **done[-1])
            finally:
                self.name_unlock(j['name'])
        return done

    def discarded(self):
        """Parked discards: [{entry, name, parked_at, base, path}], oldest first."""
        root = self.discarded_root
        out = []
        if not os.path.isdir(root):
            return out
        for e in sorted(os.listdir(root)):
            path = os.path.join(root, e)
            if e.endswith('.json') or not os.path.isdir(path):
                continue
            try:
                rec = json.load(open(os.path.join(path, 'discard', 'record.json')))
            except (OSError, ValueError):
                rec = {'name': e.rsplit('-', 1)[0], 'parked_at': os.lstat(path).st_mtime}
            out.append({**rec, 'entry': e, 'path': path})
        return sorted(out, key=lambda r: r['parked_at'])

    def discard_hours(self):
        h = self.info.get('discard_hours')
        return 24.0 if h is None else float(h)

    def report_discarded(self, name, event):
        """The parked bytes of this caller and project, recorded by the
        service (its status counts them)."""
        total = sum(dir_bytes(d['path']) for d in self.discarded())
        try:
            self.svc('event', name=name, event=event, entry='', bytes=str(total) if total else '0')
        except WtError as e:
            print(f'worktree: recording parked bytes in the service failed: {e}', file=sys.stderr)

    def expire_discarded(self):
        """Remove parked discards older than worktree.discard_hours (0: kept
        forever), only once the service's maintenance (engine garbage) has
        run after their expiry. One audit line per expiry."""
        hours = self.discard_hours()
        out = []
        if not hours:
            return out
        last_sweep = float(self.info.get('last_sweep') or 0)
        for d in self.discarded():
            expiry = d['parked_at'] + hours * 3600
            if time.time() < expiry:
                continue
            entry = {'name': d['name'], 'discarded': d['entry'], 'action': None}
            if last_sweep <= expiry:
                entry['kept'] = 'expired, waiting for the service maintenance to collect engine garbage first'
                out.append(entry)
                continue
            try:
                self.name_lock(d['name'], 0)
            except Refusal:
                entry['busy'] = 'an operation on it is running'
                out.append(entry)
                continue
            try:
                size = dir_bytes(d['path'])
                shutil.rmtree(d['path'])
            finally:
                self.name_unlock(d['name'])
            entry.update(action='discard-expired', bytes=size,
                         age_hours=round((time.time() - d['parked_at']) / 3600, 4))
            self.audit('discard-expired', **entry)
            self.report_discarded(d['name'], 'discard-expired')
            out.append(entry)
        return out

    def expire_adopted(self):
        """Remove the parked uppers of adopted worktrees (<uppers>/.adopted/<name>, and
        <name>-<ts> when adopt_finish parked a second time) and then their marker <name>.json,
        older than worktree.discard_hours from the marker's time, under the same rules as
        expire_discarded: 0 keeps them forever, and only once the service's maintenance has run
        after their expiry. The marker goes last, so a kill midway leaves it and the next pass
        finishes. One `adopted-expired` audit line per name."""
        hours = self.discard_hours()
        out = []
        if not hours or not os.path.isdir(self.adopted_root):
            return out
        last_sweep = float(self.info.get('last_sweep') or 0)
        for m in sorted(os.listdir(self.adopted_root)):
            if not m.endswith('.json'):
                continue
            name, mpath = m[:-5], os.path.join(self.adopted_root, m)
            mark = self.adopted_marker(name) or {}
            try:
                parked_at = datetime.datetime.fromisoformat(mark['time']).timestamp()
            except (KeyError, TypeError, ValueError):
                parked_at = os.lstat(mpath).st_mtime
            expiry = parked_at + hours * 3600
            if time.time() < expiry:
                continue
            entry = {'name': name, 'adopted_into': mark.get('folder'), 'action': None}
            if last_sweep <= expiry:
                entry['kept'] = 'expired, waiting for the service maintenance to collect engine garbage first'
                out.append(entry)
                continue
            try:
                self.name_lock(name, 0)
            except Refusal:
                entry['busy'] = 'an operation on it is running'
                out.append(entry)
                continue
            try:
                base = os.path.join(self.adopted_root, name)
                paths = [p for p in {mark.get('parked') or base, base} if os.path.lexists(p)]
                paths += [os.path.join(self.adopted_root, e) for e in os.listdir(self.adopted_root)
                          if re.fullmatch(re.escape(name) + r'-\d{10,}', e)]
                size = sum(dir_bytes(p) for p in paths)
                for p in paths:
                    shutil.rmtree(p)
                os.remove(mpath)
            finally:
                self.name_unlock(name)
            entry.update(action='adopted-expired', bytes=size, removed=sorted(paths),
                         age_hours=round((time.time() - parked_at) / 3600, 4))
            self.audit('adopted-expired', **entry)
            out.append(entry)
        return out

    def discarded_entry(self, name, stamp=None):
        """The parked discard of NAME with timestamp STAMP (as `ls` prints
        it; the full entry name is accepted too), or the newest one."""
        cands = [d for d in self.discarded() if d.get('name') == name and d.get('base')]
        if stamp:
            cands = [d for d in cands if d['entry'] in (stamp, f'{name}-{stamp}')]
        if not cands:
            raise WtError(f'no discarded worktree {name}' + (f' with timestamp {stamp}' if stamp else '') +
                          ' (worktree ls lists them)')
        return cands[-1]

    def undelete_point(self, j, point, phase=None):
        """Advance the undelete journal (PHASE) and pass kill point POINT."""
        if phase:
            j['phase'] = phase
            write_json(os.path.join(self.discarded_root, f'{j["entry"]}.undeleting.json'), j)
        if os.environ.get('WT_TEST_KILL_AT') == point:
            os.kill(os.getpid(), 9)

    @holding_name_lock(60)
    def undelete_discarded(self, name, stamp=None):
        """Re-create NAME from a parked discard (STAMP, default the newest):
        its upper (with the trash) over a chain ensured for its base, its git
        index, HEAD and logs as they were. Journaled (R4): a kill before the
        phase `restored` is rolled back by the next automatic pass (the
        discard stays parked, untouched); from `restored` on it is finished."""
        d = self.discarded_entry(name, stamp)
        wt, upper, src = self.wt_path(name), self.upper_dir(name), d['path']
        if (os.path.lexists(wt) and (not os.path.isdir(wt) or os.listdir(wt))) or os.path.exists(upper):
            raise WtError(f'{wt} or {upper} exists: the name {name} is in use; remove that worktree first')
        base = d['base']
        j = {'name': name, 'entry': d['entry'], 'src': src, 'upper': upper, 'worktree': wt, 'base': base,
             'mode': d.get('mode', 0o755)}
        self.undelete_point(j, 'undelete-discarded-journaled', 'restoring')
        try:
            chain = self.svc('ensure', base=base, name=name)[0]
            if os.path.isdir(wt):
                os.rmdir(wt)
            self.git('worktree', 'add', '--no-checkout', '--detach', '--lock', '--reason', LOCK_REASON, wt, base)
            self.undelete_point(j, 'undelete-registered')
            # The parked .git pointer is kept aside (a rollback puts it back).
            if os.path.lexists(os.path.join(src, 'upper', '.git')):
                os.rename(os.path.join(src, 'upper', '.git'), os.path.join(src, 'discard', 'dotgit'))
            os.rename(src, upper)
            self.undelete_point(j, 'undelete-moved')
            os.chmod(upper, j['mode'])
            os.replace(os.path.join(wt, '.git'), os.path.join(upper, 'upper', '.git'))
            admin, _ = self.registration(wt)
            saved = os.path.join(upper, 'discard', 'admin')
            if admin and os.path.isdir(saved):
                for e in os.listdir(saved):
                    if e in ('gitdir', 'commondir', 'locked'):
                        continue
                    s, t = os.path.join(saved, e), os.path.join(admin, e)
                    if os.path.isdir(s) and not os.path.islink(s):
                        shutil.copytree(s, t, symlinks=True, dirs_exist_ok=True)
                    else:
                        shutil.copy2(s, t, follow_symlinks=False)
            self.undelete_point(j, 'undelete-admin')
            self.mount(wt, chain['lowers'], upper)
            self.undelete_point(j, 'undelete-mounted')
            m = self.meta(name) or {}
            self.write_meta(name, {**m, 'name': name, 'project': self.project, 'base': base, 'chain': chain['chain'],
                                   'lowers': chain['lowers'], 'worktree': wt, 'repo': self.repo,
                                   'created': datetime.datetime.now().isoformat(timespec='seconds'),
                                   'undeleted_from': d['entry']})
            self.undelete_point(j, 'undelete-restored', 'restored')
        except Exception:
            self.undelete_rollback(j)
            raise
        self.undelete_forward(j)
        return wt

    def undelete_forward(self, j):
        """Phase `restored`: drop what only the park needed, then the journal."""
        shutil.rmtree(os.path.join(j['upper'], 'discard'), ignore_errors=True)
        os.remove(os.path.join(self.discarded_root, f'{j["entry"]}.undeleting.json'))
        self.audit('undelete-discarded', name=j['name'], discarded=j['entry'], base=j['base'])
        self.report_discarded(j['name'], 'discard-restored')

    def undelete_rollback(self, j):
        """Before phase `restored`: put the discard back where and as it was
        parked, unregister what the undelete registered, then the journal."""
        name, wt, upper, src = j['name'], j['worktree'], j['upper'], j['src']
        if self.mount_state(wt) != 'absent':
            self.detach_and_wait(wt)
        def ours(d):
            try:
                return json.load(open(os.path.join(d, 'discard', 'record.json'))).get('entry') == j['entry']
            except (OSError, ValueError):
                return False
        if not os.path.exists(src) and os.path.isdir(upper) and ours(upper):
            os.rename(upper, src)
        if os.path.isdir(src) and ours(src):
            aside, top = os.path.join(src, 'discard', 'dotgit'), os.path.join(src, 'upper', '.git')
            if os.path.lexists(aside):
                if os.path.lexists(top):
                    os.remove(top)  # the new worktree's pointer
                os.rename(aside, top)
            os.chmod(src, 0o700)
        self.git('worktree', 'unlock', wt, check=False)
        self.git('worktree', 'remove', '--force', wt, check=False)
        self.git('worktree', 'prune')
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        if not os.path.exists(upper):
            self.svc('unregister', name=name)
        os.remove(os.path.join(self.discarded_root, f'{j["entry"]}.undeleting.json'))
        self.audit('undelete-discarded-rolled-back', name=name, discarded=j['entry'])

    def restore_undeleting(self):
        """End undeletes a kill interrupted: rolled back before `restored`,
        finished from it."""
        done = []
        root = self.discarded_root
        if not os.path.isdir(root):
            return done
        for e in sorted(os.listdir(root)):
            if not e.endswith('.undeleting.json'):
                continue
            j = json.load(open(os.path.join(root, e)))
            try:
                self.name_lock(j['name'], 0)
            except Refusal:
                done.append({'name': j['name'], 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                if j.get('phase') == 'restored':
                    self.undelete_forward(j)
                    what = 'undelete completed'
                else:
                    self.undelete_rollback(j)
                    what = f'undelete rolled back ({j["entry"]} stays parked)'
                done.append({'name': j['name'], 'action': 'restore', 'restored': what})
                self.audit('undelete-restored', **done[-1])
            finally:
                self.name_unlock(j['name'])
        return done

    @holding_name_lock(60)
    def empty_trash(self, name):
        """The owner's explicit emptying of NAME's trash (audited): the escape
        hatch when the trash is full (trash_max): a removal the trash cannot
        hold is refused (ENOSPC), and nothing evicts the owner's precious
        versions automatically.  Refused while a process holds the worktree
        (its removals may still be in the trash it would want back).  Each
        entry is reported to the mount as expiry reports it."""
        if not self.meta(name) and not os.path.isdir(self.upper_dir(name)):
            raise WtError(f'no worktree {name!r}')
        held = self.in_use(self.wt_path(name), self.upper_dir(name))
        if held:
            raise Refusal(f'not emptying the trash of {name}: held by {", ".join(held)}; '
                          'stop them (or leave the worktree) and run it again')
        top = os.path.join(self.upper_dir(name), 'trash')
        entries = self.trash_entries(name)
        freed = file_bytes(top)
        # R4 (slice lists3): the "trash full" record goes first. A kill after
        # it leaves only ordinary trash entries (each drop is whole, journaled
        # at trash-expiring), which expiry removes as they age and the mount
        # keeps accounting; a trash still full is recorded again by the
        # mount's next refusal. No kill point leaves a stale record.
        try:
            os.remove(os.path.join(self.upper_dir(name), 'trash.refused'))
        except FileNotFoundError:
            pass
        for stamp in sorted(os.listdir(top)) if os.path.isdir(top) else []:
            self.drop_trash_entry(top, stamp)
        self.audit('trash-emptied', name=name, count=len(entries), bytes=freed,
                   paths=[e[1] for e in entries[:50]])
        return {'name': name, 'emptied': len(entries), 'freed_bytes': freed}

    @holding_name_lock(60)
    def undelete(self, name, paths, orphan=None, version=1):
        """Restore files removed through the mount from the trash: the newest
        kept version of each PATH (all paths when none given) that is not in
        the worktree now, written through the mount; with VERSION N the N-th
        newest (`: > f; rm f` keeps the content before the truncation as
        version 2). With ORPHAN, from that parked orphan instead (its upper's
        files, then its trash)."""
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; `worktree recover {name}` first')
        if version < 1:
            raise WtError(f'--version {version}: versions count from 1 (the newest)')
        done, seen, refused, older = [], set(), [], {}
        for ns, rel, full in (self.orphan_entries(orphan) if orphan else self.trash_entries(name)):
            if rel in seen or (paths and rel not in paths):
                continue
            older[rel] = older.get(rel, 0) + 1
            if older[rel] < version:
                continue
            seen.add(rel)
            # Every component below the worktree root is opened without
            # following symlinks (T4): a symlinked parent cannot lead the
            # restore outside the worktree.
            parent, base = (rel.rsplit('/', 1) if '/' in rel else ('', rel))
            try:
                root_fd = os.open(wt, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
                try:
                    d = beneath(root_fd, parent)
                finally:
                    os.close(root_fd)
            except (OSError, WtError) as e:
                refused.append(f'{rel} ({e})')
                continue
            try:
                try:
                    os.lstat(base, dir_fd=d)
                    continue  # exists again: never overwritten
                except FileNotFoundError:
                    pass
                if os.path.islink(full):
                    os.symlink(os.readlink(full), base, dir_fd=d)
                else:
                    # R4: recorded before the file is created; a copy a
                    # crash cut short is completed by settle (appended from
                    # its length: no truncation, which the trash would keep).
                    st = os.lstat(full)
                    write_json(self.op_journal(name, 'undeleting'),
                               {'name': name, 'rel': rel, 'src': full, 'size': st.st_size, 'mode': stat.S_IMODE(st.st_mode),
                                'atime_ns': st.st_atime_ns, 'mtime_ns': st.st_mtime_ns})
                    kill_at('undelete-journaled')
                    out = os.open(base, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, stat.S_IMODE(st.st_mode), dir_fd=d)
                    self.copy_rest(full, out, 0)
                    os.utime(base, ns=(st.st_atime_ns, st.st_mtime_ns), dir_fd=d)
                    kill_at('undelete-written')
                    os.remove(self.op_journal(name, 'undeleting'))
            finally:
                os.close(d)
            done.append(rel)
        short = sorted(r for r in older if r not in seen)
        missing = sorted(set(paths) - seen - set(short)) if paths else []
        self.audit('undelete', name=name, restored=done, not_in_trash=missing, refused=refused,
                   **({'orphan': orphan} if orphan else {}))
        if refused:
            raise WtError(f'refused (a symlink or a missing directory in the path): {refused}; restored {len(done)}')
        if missing:
            raise WtError(f'not in the trash of {name}: {missing}; restored {len(done)}')
        if short:
            raise WtError(f'fewer than {version} kept versions in the trash of {name}: '
                          f'{[f"{r} ({older[r]})" for r in short]}; restored {len(done)}')
        return done

    @staticmethod
    def copy_rest(src_path, out, offset):
        """Copy SRC_PATH from OFFSET to the end into the open fd OUT (at
        OFFSET), then close OUT."""
        chunk = 1 << 20
        with open(src_path, 'rb') as src, os.fdopen(out, 'wb') as dst:
            src.seek(offset)
            dst.seek(offset)
            first = True
            while True:
                b = src.read(chunk)
                if not b:
                    break
                dst.write(b)
                if first:
                    dst.flush()
                    kill_at('undelete-partial')
                    first = False

    def settle_undelete(self, name, j):
        """An undelete a crash cut short in one file: the file it created is
        completed from the trash copy when what it holds is a prefix of that
        copy (nobody wrote it since); created fresh when it is missing; left
        alone otherwise.  Needs the worktree mounted (the watcher remounts it
        in the same pass)."""
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            return f'{j["rel"]}: waits for {wt} to be mounted again'
        rel = j['rel']
        parent, base = (rel.rsplit('/', 1) if '/' in rel else ('', rel))
        root_fd = os.open(wt, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            d = beneath(root_fd, parent)
        finally:
            os.close(root_fd)
        try:
            if not os.path.exists(j['src']):
                result = f'{rel}: the trash copy is gone; nothing to complete'
            else:
                try:
                    have = os.lstat(base, dir_fd=d)
                except FileNotFoundError:
                    have = None
                if have is None:
                    out = os.open(base, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, j['mode'], dir_fd=d)
                    offset = 0
                elif stat.S_ISREG(have.st_mode) and have.st_size <= j['size']:
                    out = os.open(base, os.O_RDWR | os.O_NOFOLLOW, dir_fd=d)
                    with open(j['src'], 'rb') as src:
                        same = os.pread(out, have.st_size, 0) == src.read(have.st_size)
                    if not same:
                        os.close(out)
                        out = None
                    offset = have.st_size
                else:
                    out = None
                if out is None:
                    result = f'{rel}: changed since the crash; left as it is'
                else:
                    self.copy_rest(j['src'], out, offset)
                    os.utime(base, ns=(j['atime_ns'], j['mtime_ns']), dir_fd=d)
                    result = f'{rel}: undelete completed from byte {offset}'
        finally:
            os.close(d)
        os.remove(self.op_journal(name, 'undeleting'))
        self.audit('undelete', name=name, restored=[rel], settled=result)
        return result

    def expire_trash(self, name, hours):
        """Remove trash older than HOURS (audited); returns the removed
        entries' paths."""
        top = os.path.join(self.upper_dir(name), 'trash')
        gone = []
        if not os.path.isdir(top):
            return gone
        limit = time.time_ns() - int(hours * 3600 * 10**9)
        for stamp in os.listdir(top):
            head = stamp.split('-', 1)[0]
            if head.isdigit() and int(head) < limit:
                for ns, rel, full in [(0, os.path.relpath(os.path.join(d, n), os.path.join(top, stamp)), None)
                                      for d, _, fs in os.walk(os.path.join(top, stamp)) for n in fs]:
                    gone.append(rel)
                self.drop_trash_entry(top, stamp)
        if gone:
            self.audit('trash-expired', name=name, paths=gone[:50], count=len(gone))
        return gone

    @staticmethod
    def drop_trash_entry(top, stamp):
        """Delete the trash entry STAMP of the trash TOP and report its bytes
        to the mount (expiry, `worktree trash --empty`)."""
        entry = os.path.join(top, stamp)
        before = file_bytes(entry)
        shutil.rmtree(entry, ignore_errors=True)
        kill_at('trash-expiring')
        # The mount owns the trash accounting (trash_max): it consumes
        # the bytes reported here at its next keep, so expired entries
        # stop counting and are not "evicted" again.
        # One report per file, written whole and renamed into
        # place: the mount never reads half a report or loses one.
        reports = f'{top}.expired.d'
        os.makedirs(reports, mode=0o700, exist_ok=True)
        part = os.path.join(reports, f'.{stamp}.part')
        with open(part, 'w') as fh:
            fh.write(json.dumps({'expired': stamp, 'bytes': before - file_bytes(entry)}) + '\n')
        os.rename(part, os.path.join(reports, stamp))

    def upper_work(self, name):
        return (self.upper_work_at(os.path.join(self.upper_dir(name), 'upper'))
                or self.trash_work_at(os.path.join(self.upper_dir(name), 'trash')))

    @staticmethod
    def trash_work_at(trash):
        """Unexpired trash is work (T5): files removed through the mount that
        can still be restored."""
        n = sum(len(fs) for _, _, fs in os.walk(trash)) if os.path.isdir(trash) else 0
        return f'{n} files in the trash (restorable with worktree undelete)' if n else ''

    def upper_work_at(self, top):
        """What of an agent's work the upper TOP holds ('' when nothing): any
        regular file, symlink or directory content other than the root .git
        pointer and whiteouts (character devices or .wh. files)."""
        found, errors = [], []
        for dirpath, dirnames, filenames in os.walk(top, onerror=errors.append):
            for n in filenames:
                full = os.path.join(dirpath, n)
                try:
                    st = os.lstat(full)
                except OSError as e:
                    errors.append(e)
                    continue
                if stat.S_ISCHR(st.st_mode) or n.startswith('.wh.'):
                    continue
                if dirpath == top and n == '.git':
                    continue
                found.append(os.path.relpath(full, top))
        if errors:
            # Never deletable when it cannot be read completely (G3).
            return f'parts of the upper are not readable ({errors[0]}): treated as holding work'
        return f'{len(found)} files, e.g. {found[:3]}' if found else ''

    def unfinished_work(self, wt):
        """'' when the worktree holds nothing that is not saved elsewhere (R3);
        else what is unfinished. Work is any of: a change or an untracked or
        ignored file (git status, submodules included); an edit hidden by
        assume-unchanged or skip-worktree; an operation in progress (merge,
        rebase, cherry-pick, revert, bisect); a note on HEAD; a stash entry
        based on HEAD's history, or based on a commit no durable ref holds
        (its worktree cannot be told); a HEAD not contained in a durable ref
        (the published ref or worktree.durable_refs), checked by OID."""
        env = dict(os.environ, GIT_OPTIONAL_LOCKS='0')
        # Submodules are read one by one (submodule_checkout_work): a
        # recursive status follows their core.worktree, which names the
        # mounted path, not the frozen copy the reaper checks.
        st = self.git('status', '--porcelain', '--untracked-files=all', '--ignored=matching', '--ignore-submodules=all',
                      cwd=wt, env=env)
        if st.strip():
            return f'{len(st.splitlines())} changed, untracked or ignored paths'
        if subprocess.run(['git', '-C', wt, 'diff', '--cached', '--quiet', '--ignore-submodules=none'], env=env).returncode:
            return 'a staged change (a submodule pointer)'
        hidden = []
        stage = {l.split('\t', 1)[1]: l.split()[1] for l in self.git('ls-files', '-s', '-z', cwd=wt, env=env).split('\0') if '\t' in l}
        for entry in self.git('ls-files', '-v', '-z', cwd=wt, env=env).split('\0'):
            if len(entry) > 2 and (entry[0].islower() or entry[0] == 'S'):
                path = entry[2:]
                full = os.path.join(wt, path)
                if os.path.lexists(full) and os.path.isfile(full) and hash_paths([full], self.repo)[0] != stage.get(path):
                    hidden.append(path)
        if hidden:
            return f'{len(hidden)} edits hidden by assume-unchanged or skip-worktree, e.g. {hidden[:3]}'
        gitdir = self.git('rev-parse', '--absolute-git-dir', cwd=wt).strip()
        work = self.submodule_checkout_work(wt, gitdir, env)
        if work:
            return work
        busy = [n for n in ('MERGE_HEAD', 'rebase-merge', 'rebase-apply', 'CHERRY_PICK_HEAD', 'REVERT_HEAD', 'BISECT_LOG')
                if os.path.exists(os.path.join(gitdir, n))]
        if busy:
            return f'an operation in progress ({", ".join(busy)})'
        head = self.git('rev-parse', 'HEAD', cwd=wt).strip()
        if subprocess.run(['git', '-C', wt, 'notes', 'list', head], capture_output=True, env=env).stdout.strip():
            return 'a note on HEAD'
        durable = self.durable_oids()

        def contained(commit):
            return any(subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', commit, oid],
                                      capture_output=True).returncode == 0 for oid in durable)
        for line in self.git('stash', 'list', '--format=%H %P', cwd=wt).splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            base = parts[1]
            mine = subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', base, head],
                                  capture_output=True).returncode == 0
            if mine or not contained(base):
                return 'a stash' + ('' if mine else ' of unknown origin (its base is in no durable ref)')
        if not contained(head):
            return f'HEAD {head[:12]} is not contained in a durable ref (the published ref or worktree.durable_refs)'
        # Per-worktree refs (T6): refs/worktree/* exist only here.
        for line in self.git('for-each-ref', '--format=%(objectname) %(refname)', 'refs/worktree', cwd=wt, env=env).splitlines():
            oid, ref = line.split(' ', 1)
            if not contained(oid):
                return f'{ref} ({oid[:12]}) is in no durable ref'
        # Commits only the worktree's HEAD reflog still reaches (amended,
        # reset away) are work while git keeps the entry (E3): every entry
        # present counts, so one past gc.reflogExpire that no gc has pruned
        # yet still keeps the worktree. One rev-list for all of them: a
        # commit reachable from the reflog and from no durable OID.
        logged = list(dict.fromkeys(self.git('reflog', 'show', '--format=%H', 'HEAD', cwd=wt, env=env, check=False).split()))
        if logged:
            r = subprocess.run(['git', '-C', self.repo, 'rev-list', '--max-count=1', '--stdin'],
                               input='\n'.join(logged + ['^' + o for o in durable]) + '\n', capture_output=True, text=True)
            if r.returncode or r.stdout.strip():
                return f'a commit {(r.stdout.strip() or "?")[:12]} only the reflog of HEAD reaches' + (
                    f' (rev-list failed: {r.stderr.strip()[:200]})' if r.returncode else '')
        # The worktree's own submodule repositories (T6, E3): every commit its
        # refs, HEAD and reflog reach must be in what its remote (by URL, via
        # ls-remote; a local refs/remotes/* is not evidence) has.
        modules = os.path.join(gitdir, 'modules')
        for dirpath, dirnames, filenames in os.walk(modules) if os.path.isdir(modules) else []:
            if 'HEAD' in filenames and 'objects' in dirnames:
                dirnames[:] = [d for d in dirnames if d == 'modules']
                rel = os.path.relpath(dirpath, modules)
                url = run_git(dirpath, 'config', '--get', 'remote.origin.url', check=False).strip()
                # The remote's tips this repository has the objects of (a tip
                # it lacks cannot vouch for anything here).
                remote = []
                if url:
                    r = subprocess.run(['git', '-C', dirpath, 'ls-remote', url], capture_output=True, text=True)
                    tips = {l.split('\t')[0] for l in r.stdout.splitlines()} if r.returncode == 0 else set()
                    remote = [t for t in tips if subprocess.run(['git', '-C', dirpath, 'cat-file', '-e', f'{t}^{{commit}}'],
                                                                capture_output=True).returncode == 0]
                local = run_git(dirpath, 'for-each-ref', '--format=%(objectname)', 'refs/heads', 'refs/tags', check=False).split()
                local += run_git(dirpath, 'reflog', '--format=%H', check=False).split()
                head_oid = run_git(dirpath, 'rev-parse', '--verify', '-q', 'HEAD', check=False).strip()
                local = list(dict.fromkeys(local + ([head_oid] if head_oid else [])))
                if local:
                    r = subprocess.run(['git', '-C', dirpath, 'rev-list', '--max-count=1', '--stdin'],
                                       input='\n'.join(local + ['^' + t for t in remote]) + '\n', capture_output=True, text=True)
                    if r.returncode or r.stdout.strip():
                        return (f'a commit {(r.stdout.strip() or local[0])[:12]} of the submodule repository {rel} '
                                f'is not on its remote ({url or "none"})')
        return ''

    def submodule_checkout_work(self, wt, gitdir, env):
        """Work inside the worktree's checked-out submodules (recursively),
        which the superproject's status (--ignore-submodules=all) does not
        show (review RP-3): a submodule HEAD other than the recorded gitlink,
        a changed, untracked or ignored file, any stash, a note on its HEAD.
        Each submodule is read through GIT_DIR=<gitdir>/modules/<path> and
        GIT_WORK_TREE=<wt>/<path>, never through its .git file or
        core.worktree: those name the mounted path, and the reaper checks a
        frozen copy mounted elsewhere. A checked-out submodule whose
        repository is not there is work (it cannot be checked). Commits its
        refs or reflog reach are checked against its remote by
        unfinished_work (the modules/ walk)."""
        todo = [('', gitdir)]
        while todo:
            top, topdir = todo.pop()
            tenv = dict(env, GIT_DIR=topdir, GIT_WORK_TREE=os.path.join(wt, top) if top else wt)
            for entry in run_git(tenv['GIT_WORK_TREE'], 'ls-files', '-s', '-z', env=tenv).split('\0'):
                if not (entry.startswith('160000 ') and '\t' in entry):
                    continue
                path = entry.split('\t', 1)[1]
                rel = os.path.join(top, path)
                if not os.path.lexists(os.path.join(wt, rel, '.git')):
                    continue  # never checked out: no files of its own
                subdir = os.path.join(topdir, 'modules', path)
                if not os.path.isfile(os.path.join(subdir, 'HEAD')):
                    return f'the submodule {rel} is checked out but its repository {subdir} is not there'
                senv = dict(env, GIT_DIR=subdir, GIT_WORK_TREE=os.path.join(wt, rel))
                head = run_git(senv['GIT_WORK_TREE'], 'rev-parse', '--verify', '-q', 'HEAD', env=senv, check=False).strip()
                if head != entry.split()[1]:
                    return f'the submodule {rel} is at {head[:12] or "no commit"}, not at its recorded {entry.split()[1][:12]}'
                st = run_git(senv['GIT_WORK_TREE'], 'status', '--porcelain', '--untracked-files=all', '--ignored=matching',
                             '--ignore-submodules=all', env=senv, check=False)
                if st.strip():
                    return f'{len(st.splitlines())} changed, untracked or ignored paths in the submodule {rel}'
                if run_git(senv['GIT_WORK_TREE'], 'stash', 'list', '--format=%H', env=senv, check=False).strip():
                    return f'a stash in the submodule {rel}'
                if subprocess.run(['git', 'notes', 'list', head], capture_output=True, env=senv,
                                  cwd=senv['GIT_WORK_TREE']).stdout.strip():
                    return f'a note on HEAD of the submodule {rel}'
                todo.append((rel, subdir))
        return ''

    def durable_oids(self):
        """OIDs of the durable refs (the published ref, worktree.durable_refs),
        read by ls-remote from the canonical repository and fetched here."""
        durable = []
        for ref in [self.info['ref']] + list(self.info.get('durable_refs') or []):
            r = subprocess.run(['git', '-C', self.repo, '-c', f'safe.directory={self.info["repo"]}', 'ls-remote',
                                self.info['repo'], ref], capture_output=True, text=True)
            oid = r.stdout.split('\t', 1)[0].strip() if r.returncode == 0 else ''
            if oid:
                subprocess.run(['git', '-C', self.repo, '-c', f'safe.directory={self.info["repo"]}', 'fetch', '-q', '--no-tags',
                                '--no-write-fetch-head', self.info['repo'], oid], capture_output=True)
                durable.append(oid)
        return durable

    def keep_unsaved_head(self, name, admin):
        """R3: before a registration goes, every commit it alone records stays
        reachable: its HEAD, its per-worktree refs (refs/worktree/*,
        refs/bisect/*, ...) and each commit of any of its reflogs that no
        durable ref contains get refs/overlayfs-pipeline/lost/<name>/<oid12>
        in the user's repository (one ref per commit: a reused name never
        overwrites an earlier loss's ref). After the upper is lost the
        registration ADMIN (its HEAD, refs and logs, on disk) is the only
        record of those commits. Returns the refs written."""
        # Read through git, never the files: in a reftable repository the
        # per-worktree refs and reflogs live in ADMIN/reftable, not in
        # ADMIN/refs and ADMIN/logs (review RS-1).
        def g(*args):
            return subprocess.run(['git', '--git-dir', admin, *args], capture_output=True, text=True).stdout
        own = ('refs/worktree/', 'refs/bisect/', 'refs/rewritten/')
        if admin is None:
            # The registration is gone (its admin directory deleted): the
            # engine state is then the only record of its commits (gitstate
            # GS-A).
            state, _, _ = self.engine_read(name)
            cands = (list(state['refs'].values()) + list(state.get('reflog') or [])) if state else []
        else:
            cands = g('rev-parse', '--verify', '-q', 'HEAD').split()
            cands += g('for-each-ref', '--format=%(objectname)', *[p.rstrip('/') for p in own]).split()
        for log in (g('reflog', 'list').split() if admin is not None else []):
            if log == 'HEAD' or log.startswith(own):
                logged = g('reflog', 'show', '--format=%H', log, '--').split()
                cands += logged
                # The commit the oldest kept entry moved away from (after a
                # reset and an expiry it can be the only record of a commit):
                # <ref>@{<count>} is that entry's old value.
                if logged:
                    cands += g('rev-parse', '--verify', '-q', f'{log}@{{{len(logged)}}}').split()
        cands = [c for c in dict.fromkeys(cands)
                 if subprocess.run(['git', '-C', self.repo, 'cat-file', '-e', f'{c}^{{commit}}'], capture_output=True).returncode == 0]
        if not cands:
            return []
        durable = self.durable_oids()
        refs = []
        for c in cands:
            if any(subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', c, d],
                                  capture_output=True).returncode == 0 for d in durable):
                continue
            ref = f'{lost_ref_dir(name)}/{c[:12]}'
            self.git('update-ref', ref, c)
            refs.append(ref)
        if refs:
            self.audit('head-kept', name=name, refs=refs)
        return refs

    @holding_name_lock(0)
    def reap_remove(self, name, kind):
        """Remove a worktree the reaper planned to remove (KIND: 'idle' or
        'damaged'), deciding on a frozen copy."""
        self.remove_frozen(name, kind)

    def remove_frozen(self, name, kind):
        """Remove the worktree NAME (KIND: 'idle' or 'damaged' from the
        reaper, 'manual' from `worktree remove` without --discard; the
        caller holds the name's lock), deciding on a frozen copy (M1, M2): the mount is detached
        and its daemon gone, so nothing writes through it; the upper is then
        moved aside atomically, so nothing writes into it by its path; only
        the moved copy is checked again, and the worktree is put back (and
        remounted) when it holds any work. Raises WtError when kept."""
        wt, upper_dir = self.wt_path(name), self.upper_dir(name)
        m = self.meta(name) or {}
        test_barrier(name, 'plan')  # test hook: work may appear after the plan
        was_mounted = self.mount_state(wt) != 'absent'
        dev = self.mount_of(wt)
        # The freeze check gives the detached git maintenance child of a
        # commit just made (cwd in the mount for ~0.5 s on a repack) a grace
        # of 1 s, as remove's pre-detach check does (slice unmount).
        held = self.in_use(wt, upper_dir, dev, grace=1.0)
        if held:
            raise WtError(f'not removed: in use by {", ".join(held)}')
        if was_mounted:
            self.detach_for_delete(wt, upper_dir, dev)
        aside = f'{upper_dir}.reaping-{os.getpid()}'
        # Journaled before the move (T7, R4): a reaper killed at any point is
        # finished or undone by the next one (restore_reaping).
        journal = f'{upper_dir}.reaping.json'
        write_json(journal, {'name': name, 'aside': aside, 'phase': 'frozen', 'worktree': wt, 'repo': self.repo},
                   reserve=self.reserve)
        os.rename(upper_dir, aside)
        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-frozen':
            os.kill(os.getpid(), 9)
        test_barrier(name, 'frozen')  # test hook: writes attempted while frozen
        try:
            work = self.trash_work_at(os.path.join(aside, 'trash'))
            if not work and kind in ('idle', 'manual'):
                # Committed files live in the upper too: only git decides.
                work = self.frozen_unfinished_work(name, aside, m['lowers'])
            elif not work:
                work = self.upper_work_at(os.path.join(aside, 'upper'))
            # Anything written by path while the mount was detached landed on
            # the bare mountpoint: work too.
            if not work and os.path.isdir(wt) and os.listdir(wt):
                work = f'{len(os.listdir(wt))} entries written while it was frozen'
        except Exception as e:
            work = f'the check failed: {e}'
        if work:
            os.rename(aside, upper_dir)
            os.remove(journal)
            if was_mounted:
                self.clear_mountpoint({'name': name}, wt, into_upper=os.path.join(upper_dir, 'upper'))
                self.mount(wt, m['lowers'], upper_dir)
            raise WtError(f'not removed: {work}')
        write_json(journal, {'name': name, 'aside': aside, 'phase': 'deleting', 'worktree': wt, 'repo': self.repo},
                   reserve=self.reserve)
        test_barrier(name, 'decided')  # test hook: writes by path after the decision
        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-deleting':
            os.kill(os.getpid(), 9)
        self.unregister(name, wt)
        shutil.rmtree(aside, ignore_errors=True)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', name=name)
        self.drop_shadow_staging(name)  # B6 (slice lists3): the staged snapshot goes with the worktree
        os.remove(journal)
        self.reserve.fill()  # the removal freed space: E is whole again
        if kind == 'manual':
            self.audit('remove', name=name, discard=False, prior_state='mounted')
        else:
            self.audit('remove', name=name, discard=True, reaped=kind)

    def frozen_unfinished_work(self, name, aside, lowers):
        """unfinished_work of the frozen worktree: its moved upper and its
        lowers mounted read-only at a private mountpoint (git reads the
        index and the repository through the .git pointer)."""
        at = f'{aside}.view'
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [os.path.join(aside, 'upper')] + lowers, None, None, at,
                 os.path.join(aside, 'frozen.log'), threads=FUSE_THREADS)
        kill_at('reaping-view')
        try:
            # Only uncommitted-state checks read the worktree; work done.
            return self.unfinished_work(at)
        finally:
            self.detach_and_wait(at)
            os.rmdir(at)

    def restore_reaping(self):
        """Finish or undo reaper removals a crash interrupted (T7): a frozen
        one is put back (the watcher then remounts it); one past its decision
        is completed. Returns what it did."""
        done = []
        if not os.path.isdir(self.uppers):
            return done
        for e in sorted(os.listdir(self.uppers)):
            if not e.endswith('.reaping.json'):
                continue
            # A journal this client did not write (a directory under that
            # name, broken JSON, missing fields, a name no worktree can
            # have) is reported and skipped: it must not stop the pass.
            try:
                with open(os.path.join(self.uppers, e)) as fh:
                    j = json.load(fh)
                if not isinstance(j, dict) or not isinstance(j.get('aside'), str) or j.get('phase') not in (
                        'frozen', 'deleting', 'parked', 'discarding') or (j['phase'] in ('parked', 'discarding') and not isinstance(j.get('orphan'), str)):
                    raise ValueError('not a reaper journal (name, aside, phase)')
                check_name(j.get('name'))
            except (OSError, ValueError, WtError) as err:
                done.append({'journal': e, 'action': None, 'skipped': f'malformed journal: {err}'})
                self.audit('reaping-journal-skipped', **done[-1])
                continue
            name, aside, upper_dir = j['name'], j['aside'], self.upper_dir(j['name'])
            if j.get('repo'):
                self.repo = j['repo']  # the journaled worktree's repository
            try:
                self.name_lock(name, 0)  # the name's lock too (order: reaper lock, then the name's)
            except Refusal:
                done.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                self.restore_one(j, e, name, aside, upper_dir, done)
            finally:
                self.name_unlock(name)
        if done:
            self.reserve.fill()
        return done

    SETTLED_OPS = ('creating', 'removing', 'rechaining', 'undeleting', 'stray-move', 'restoring', 'restoring-refs', 'adopting')

    def unsettled(self):
        """Names with a record of an operation a crash may have interrupted:
        a create, remove, rechain or undelete record, or an import journal
        not in a final phase (or a confirmed import whose reclaim started)."""
        names = set()
        if not os.path.isdir(self.uppers):
            return []
        for e in os.listdir(self.uppers):
            for op in self.SETTLED_OPS:
                if e.endswith(f'.{op}.json') and NAME_RE.match(e[:-len(op) - 6]):
                    names.add(e[:-len(op) - 6])
        for name in self.import_names():
            try:
                j = self.journal(name)
            except (OSError, ValueError):
                continue
            if j and (j['phase'] not in ('committed', 'rolled-back', 'unimported') or
                      (j.get('reclaiming') and not j.get('reclaimed'))):
                names.add(name)
        return sorted(names)

    def settle(self):
        """R4: finish or undo every client operation a crash interrupted.  Run
        first by every mount-watcher and reaper pass (under the reaper lock);
        an operation whose name lock is held is still running and is left for
        the next pass.  Returns what it did."""
        done = self.sweep_selftests()
        try:
            swept = self.sweep_unregistered()
        except (WtError, OSError) as e:  # never stops the pass
            swept = []
            done.append({'name': None, 'action': 'sweep', 'error': f'admin directories of killed unregisters: {e}'})
        if swept:
            done.append({'name': None, 'action': 'sweep', 'swept': swept, 'why': 'admin directories of killed unregisters'})
        try:
            staged = self.sweep_shadow_staging()
        except (WtError, OSError) as e:  # never stops the pass
            staged = []
            done.append({'name': None, 'action': 'sweep', 'error': f'shadow staging of names without a worktree: {e}'})
        if staged:
            done.append({'name': None, 'action': 'sweep', 'swept': staged, 'why': 'shadow staging of names without a worktree'})
        for name in self.unsettled():
            try:
                self.name_lock(name, 0)
            except Refusal:
                done.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                entry = {'name': name, 'action': 'settle', 'settled': self.settle_name(name)}
            except Exception as e:  # one worktree never stops the pass
                entry = {'name': name, 'action': 'settle', 'error': f'{type(e).__name__}: {e}'}
            finally:
                self.name_unlock(name)
            self.audit('settle', **entry)
            done.append(entry)
        return done

    def sweep_uppers(self):
        """B6: bounded leftovers of <uppers>, removed by every mount-watcher
        and reaper pass after settle (under the reaper lock):
          .<name>.lock          of a name with no worktree and no other entry
                                (record, journal, aside, orphan, discarded
                                copy) whose lock is free; name_lock rechecks
                                the inode, so a racing locker is not fooled;
          .fuse-selftest-<key>  markers of a binary other than the configured one;
          <name>/fuse.log       capped at FUSE_LOG_MAX_BYTES (cap_log)."""
        done = []
        if not os.path.isdir(self.uppers):
            return done
        entries = os.listdir(self.uppers)
        discarded = os.listdir(self.discarded_root) if os.path.isdir(self.discarded_root) else []
        live = set(self.names())
        exe = shutil.which(self.fuse) or self.fuse
        try:
            key = selftest_key(exe, os.stat(exe))
        except OSError:
            key = None
        for e in sorted(entries):
            full = os.path.join(self.uppers, e)
            # .<name>.gitstate.json (sync_engine_refs' record of its last send)
            # goes with the lock under the same rule: without it the next sync
            # of a re-created NAME sends everything, which is correct.
            suffix = '.lock' if e.endswith('.lock') else '.gitstate.json' if e.endswith('.gitstate.json') else None
            if e.startswith('.') and suffix and e != '.reaper.lock':
                name = e[1:-len(suffix)]
                if name in live or name in self._held or any(x == name or x.startswith(name + '.') for x in entries) \
                        or any(x == name or x.startswith(name + '.') for x in discarded):
                    continue
                if suffix == '.gitstate.json':
                    try:
                        self.name_lock(name, 0)  # no operation on NAME is running
                    except Refusal:
                        continue
                    try:
                        if not os.path.lexists(os.path.join(self.uppers, name)):
                            os.remove(full)
                            done.append({'name': name, 'action': 'sweep', 'swept': e,
                                         'why': 'gitstate record of a name without a worktree, its lock free'})
                    finally:
                        self.name_unlock(name)
                    continue
                try:
                    fd = os.open(full, os.O_RDWR | os.O_CLOEXEC)
                except FileNotFoundError:
                    continue
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    os.close(fd)
                    continue  # an operation on the name is running
                try:
                    if not os.path.lexists(os.path.join(self.uppers, name)):  # not created meanwhile
                        os.remove(full)
                        done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': 'lock of a name without a worktree, free'})
                finally:
                    os.close(fd)
            elif e.startswith('.fuse-selftest-') and key and e != f'.fuse-selftest-{key}':
                os.remove(full)
                done.append({'name': None, 'action': 'sweep', 'swept': e, 'why': 'self-test marker of a binary no longer configured'})
        done.extend(self.sweep_import_leftovers(entries, live))
        done.extend(self.park_unrecoverable_uppers(os.listdir(self.uppers)))
        entries = os.listdir(self.uppers)
        # write_json temporaries a killed client left beside the uppers, in a
        # worktree's directory, its import directory and the discarded root.
        dirs = [self.uppers, self.discarded_root] + [os.path.join(self.uppers, e) for e in entries
                                                     if os.path.isdir(os.path.join(self.uppers, e)) and not e.startswith('.')]
        for t in stale_temps(dirs):
            os.remove(t)
            done.append({'name': None, 'action': 'sweep', 'swept': os.path.relpath(t, self.uppers),
                         'why': f'write_json temporary of a killed writer (unchanged for {TEMP_AGE_SECONDS} s)'})
        for name in live:
            cap_log(os.path.join(self.upper_dir(name), 'fuse.log'), FUSE_LOG_MAX_BYTES)
        for d in done:
            self.audit('sweep', **d)
        return done

    def sweep_selftests(self):
        """fuse_selftest directories whose process is gone (killed outright:
        its finally never ran), with their mount: removed."""
        done = []
        if not os.path.isdir(self.uppers):
            return done
        for e in os.listdir(self.uppers):
            m = re.match(r'^\.fuse-selftest\.(\d+)-(\d+|None)\.', e)
            if not m or proc_start(int(m.group(1))) == (int(m.group(2)) if m.group(2) != 'None' else None):
                continue
            root = os.path.join(self.uppers, e)
            if self.mount_state(f'{root}/m') != 'absent':
                subprocess.run(['fusermount3', '-u', '-z', f'{root}/m'], capture_output=True)
            shutil.rmtree(root, ignore_errors=True)
            done.append({'name': None, 'action': 'settle', 'settled': f'swept {e} (its fuse self-test process is gone)'})
            self.audit('settle', **done[-1])
        return done

    def settle_name(self, name, legacy=False):
        """Finish or undo what a crash left of operations on NAME, from their
        records (the caller holds NAME's lock, or takes it here).  Returns
        what was done ([] when nothing was recorded).  LEGACY: NAME is an
        older client's name the rules now refuse (remove --legacy-name)."""
        out = []
        self.name_lock(name, 60, legacy=legacy)
        try:
            j = self.read_op(name, 'creating')
            if j is not None:
                self.undo_create(name)
                out.append('create undone')
            j = self.read_op(name, 'removing')
            if j is not None:
                out.append(self.settle_remove(name, j))
            j = self.read_op(name, 'rechaining')
            if j is not None:
                out.append(self.settle_rechain(name, j))
            j = self.read_op(name, 'undeleting')
            if j is not None:
                out.append(self.settle_undelete(name, j))
            j = self.read_op(name, 'stray-move')
            if j is not None:
                out.append(self.settle_stray(name, j))
            j = self.read_op(name, 'restoring-refs')
            if j is not None and j.get('pid') != os.getpid():
                self.restore_from_engine_refs(name, at=j.get('at'))
                out.append('restore from engine refs finished')
            j = self.read_op(name, 'restoring')
            # Not the restore of this process: it creates the worktree with
            # its record written, and create settles the name first.
            if j is not None and j.get('pid') != os.getpid():
                out.append(self.settle_restore(name, j))
            j = self.read_op(name, 'adopting')
            if j is not None:
                out.append('adopt ' + self.settle_adopt(name, j))
            if os.path.exists(self.journal_path(name)):
                j = self.journal(name)
                if j['phase'] not in ('committed', 'rolled-back', 'unimported'):
                    out.append(self.recover_import(name))
                    j = self.journal(name)
                if j['phase'] == 'committed' and j.get('reclaiming') and not j.get('reclaimed'):
                    out.append(self.reclaim(name))
        finally:
            self.name_unlock(name)
        return out

    def settle_restore(self, name, j):
        """A restore from the shadow a crash interrupted (after the create
        record was settled, so the worktree is complete or gone): without
        the worktree it is dropped (rolled back; the shadow is still in the
        service), with it the shadow is written again (rolled forward)."""
        journal = self.op_journal(name, 'restoring')
        if self.meta(name) is None:
            os.unlink(journal)
            return 'restore rolled back (the worktree was not created)'
        recs = self.svc('shadowget', name=name)
        if recs[0].get('commit') != j['shadow']:
            raise WtError(f'{name}: the shadow is now {recs[0].get("commit")}, not the {j["shadow"]} the interrupted '
                          f'restore wrote; {journal} is left for the operator')
        self.apply_shadow(name, self.wt_path(name), recs[0], recs)
        os.unlink(journal)
        return f'restore finished from shadow {j["shadow"][:12]}'

    def read_op(self, name, op):
        p = self.op_journal(name, op)
        try:
            with open(p) as f:
                return json.load(f)
        except FileNotFoundError:
            return None
        except ValueError:
            # write_json renames a complete file into place: never partial.
            raise WtError(f'{p} is not JSON; inspect it')

    def settle_remove(self, name, j):
        """A removal a crash interrupted.  Its checks passed before the record
        was written; while the mount still stands they are run again (work may
        have appeared since), and with work, or a holder, the removal is
        abandoned and the worktree stays usable.  Otherwise it is completed."""
        wt, upper = self.wt_path(name), self.upper_dir(name)
        state = self.mount_state(wt)
        dev = self.mount_of(wt) if state in ('mounted', 'stale') else None
        if state == 'mounted':
            work = self.in_use(wt, upper, dev)
            if not work and not j.get('discard'):
                try:
                    # A status git could not produce is never "clean": the
                    # worktree is kept and the next pass decides again.
                    self.git('rev-parse', '--verify', 'HEAD', cwd=wt)
                    work = self.git('status', '--porcelain', cwd=wt) or self.unfinished_work(wt)
                except Exception as e:
                    raise WtError(f'remove of {name} waits: its worktree could not be checked for work ({e})') from None
            if work:
                admin, locked = self.registration(wt)
                if admin is not None and not locked:
                    self.lock_worktree(wt)
                os.remove(self.op_journal(name, 'removing'))
                return f'remove abandoned (work appeared: {str(work)[:200]})'
            if not j.get('discard'):
                # As remove without --discard: decided again on a frozen copy.
                try:
                    self.remove_frozen(name, 'manual')
                except WtError as e:
                    os.remove(self.op_journal(name, 'removing'))
                    return f'remove abandoned ({e})'
                os.remove(self.op_journal(name, 'removing'))
                return 'remove completed'
        elif not j.get('discard') and os.path.isdir(upper):
            # A remove without --discard deletes only through remove_frozen's
            # decision; killed before it (its frozen copy put back by
            # restore_reaping, RS-3), the worktree stays: the watcher remounts it.
            os.remove(self.op_journal(name, 'removing'))
            return 'remove abandoned (not decided on a frozen copy)'
        if state in ('mounted', 'stale'):
            # As remove: the upper is deleted only once the daemon is gone; a
            # refusal keeps the record for the next pass.
            self.detach_for_delete(wt, upper, dev)
        kill_at('remove-unmounted')
        self.finish_remove(name)
        self.audit('remove', name=name, discard=j.get('discard'), settled=True)
        return 'remove completed'

    def settle_rechain(self, name, j):
        """A rechain a crash interrupted.  It goes forward (the switch, then
        meta on the new chain) from 'switching' on, and when the worktree is
        already served by the new lowers (killed after the remount: the served
        paths were verified identical before it; swapping back would need a
        detach, which a holder blocks).  Otherwise it goes back: the held
        NAME.rechain is released; the old lowers are what meta names, and the
        watcher mounts them when the mount is gone."""
        wt = self.wt_path(name)
        m = self.meta(name)
        mine = {e['name'] for e in self.svc('list') if e['uid'] == os.getuid()}
        served_new = bool(j.get('lowers')) and self.mount_state(wt) == 'mounted' and \
            self.mounted_lowers(wt) == j['lowers']
        if m is not None and (j['phase'] == 'switching' or served_new):
            if f'{name}.rechain' in mine:
                self.svc('switch', name=name)
            kill_at('rechain-settle-switched')
            m.update(chain=j['chain'], lowers=j['lowers'])
            self.write_meta(name, m)
            os.remove(self.op_journal(name, 'rechaining'))
            self.audit('rechain', name=name, old_chain=j['old_chain'], chain=j['chain'], settled=True)
            return f'rechain completed onto {j["chain"]} (was {j["phase"]})'
        if f'{name}.rechain' in mine:
            self.svc('release', name=name)
        kill_at('rechain-settle-released')
        os.remove(self.op_journal(name, 'rechaining'))
        return f'rechain rolled back (was {j["phase"]}); stays on {m and m["chain"]}'

    @staticmethod
    def mounted_lowers(wt):
        """The lowers the daemon serving WT was started with (its lowerdir=
        option), or None."""
        pid = Client.daemon_of(wt)
        try:
            cmd = open(f'/proc/{pid}/cmdline', 'rb').read().decode(errors='replace') if pid else ''
        except OSError:
            return None
        for opt in re.split(r'[\0,]', cmd):
            if opt.startswith('lowerdir='):
                return opt[len('lowerdir='):].split(':')
        return None

    def restore_one(self, j, e, name, aside, upper_dir, done):
        view = f'{aside}.view'
        if self.mount_state(view) != 'absent':
            # A reaper killed while it checked the frozen copy (reaping-view):
            # its private read-only view of the aside still stands.
            self.detach_and_wait(view)
        if os.path.isdir(view) and not os.listdir(view):
            os.rmdir(view)
        if j['phase'] == 'discarding':
            # The owner's discard of a parked orphan, cut short (R4). Only
            # a parked orphan of this uppers directory is deleted.
            if os.path.dirname(j['orphan']) != self.uppers or '.orphan-' not in os.path.basename(j['orphan']):
                done.append({'journal': e, 'action': None, 'skipped': f'discard journal names {j["orphan"]!r}, not an orphan in {self.uppers}'})
                return done
            shutil.rmtree(j['orphan'], ignore_errors=True)
            os.remove(os.path.join(self.uppers, e))
            done.append({'name': name, 'action': 'restore', 'restored': f'discard of {os.path.basename(j["orphan"])} completed'})
            self.audit('orphan-discarded', orphan=os.path.basename(j['orphan']), settled=True)
            return done
        if j['phase'] == 'parked':
            # The journal stays with its orphan until `worktree orphan-discard`.
            # A park a crash interrupted (journal written, upper not moved
            # yet) is finished here.
            if os.path.isdir(aside) and not os.path.exists(j['orphan']):
                os.rename(aside, j['orphan'])
                done.append({'name': name, 'action': 'restore', 'parked': j['orphan'],
                             'restored': f'parked as {os.path.basename(j["orphan"])} (the name is in use again)'})
                self.audit('reaping-parked', **done[-1])
            return done
        if j['phase'] == 'frozen':
            parked = [p for p in self.parked_journals() if p.get('aside') == aside]
            if parked and not os.path.isdir(aside):
                # Parked by an earlier pass that was killed before it removed
                # this journal: the orphan's journal is the record now.
                os.remove(os.path.join(self.uppers, e))
                return done
            if os.path.isdir(aside) and not os.path.exists(upper_dir):
                os.rename(aside, upper_dir)
                # A kill here: the next pass finds no aside and removes the journal.
                if os.environ.get('WT_TEST_KILL_AT') == 'rerun-putback':
                    os.kill(os.getpid(), 9)
                done.append({'name': name, 'action': 'restore', 'restored': 'put back (was frozen)'})
            elif os.path.isdir(aside):
                # The name was used again meanwhile (E2): the frozen upper is
                # not put back over the new worktree and not deleted. It is
                # parked as a named orphan that `worktree ls` lists, `worktree
                # undelete NAME --orphan ORPHAN` restores from and only
                # `worktree orphan-discard ORPHAN` deletes. Order: the
                # orphan's journal, the move, then this journal goes.
                orphan = os.path.join(self.uppers, f'{name}.orphan-{datetime.datetime.now():%Y%m%d-%H%M%S}-{os.getpid()}')
                write_json(f'{orphan}.reaping.json', {**j, 'phase': 'parked', 'orphan': orphan}, reserve=self.reserve)
                if os.environ.get('WT_TEST_KILL_AT') == 'parking':
                    os.kill(os.getpid(), 9)
                os.rename(aside, orphan)
                os.remove(os.path.join(self.uppers, e))
                done.append({'name': name, 'action': 'restore', 'parked': orphan,
                             'restored': f'parked as {os.path.basename(orphan)} (the name is in use again)'})
                self.audit('reaping-parked', **done[-1])
                return done
            else:
                done.append({'name': name, 'action': 'restore', 'restored': 'nothing to put back (the frozen upper is gone)'})
        else:
            wt = j['worktree']
            self.unregister(name, wt)
            shutil.rmtree(aside, ignore_errors=True)
            if os.path.isdir(wt) and not os.listdir(wt):
                os.rmdir(wt)
            # A kill here: every step above is idempotent; the next pass reruns them.
            if os.environ.get('WT_TEST_KILL_AT') == 'rerun-deleting':
                os.kill(os.getpid(), 9)
            self.svc('unregister', name=name)
            done.append({'name': name, 'action': 'restore', 'restored': 'removal completed (was deleting)'})
        os.remove(os.path.join(self.uppers, e))
        self.audit('reaping-restored', **done[-1])
        return done

    def parked_journals(self):
        out = []
        for e in os.listdir(self.uppers):
            if '.orphan-' in e and e.endswith('.reaping.json'):
                try:
                    out.append(json.load(open(os.path.join(self.uppers, e))))
                except (OSError, ValueError):
                    continue
        return out

    def report_trash(self, name):
        """Report NAME's trash bytes to the service when they changed since
        the last report (the service's record is the space ledger's source)."""
        n = file_bytes(os.path.join(self.upper_dir(name), 'trash'))
        mark = os.path.join(self.upper_dir(name), 'trash.reported')
        try:
            if open(mark).read().strip() == str(n):
                return
        except OSError:
            pass
        try:
            self.svc('event', name=name, event='trash-bytes', bytes=str(n))
        except WtError as e:
            print(f'worktree: reporting the trash bytes of {name} to the service failed: {e}', file=sys.stderr)
            return
        with open(mark, 'w') as fh:
            fh.write(f'{n}\n')

    def forward_evictions(self, name):
        """Evictions the mount made to stay within trash_max (its trash.log):
        recorded in the service's log (the record) and the caller's audit log;
        refusals (ENOSPC) only in the audit log; then the log is cleared."""
        log = os.path.join(self.upper_dir(name), 'trash.log')
        if not os.path.exists(log):
            return
        for line in open(log).read().splitlines():
            try:
                ev = json.loads(line)
            except ValueError:
                continue
            if 'evicted' not in ev:
                # A removal the mount refused (ENOSPC, the trash full of
                # precious entries): the caller's record, not an eviction.
                if 'refused' in ev:
                    # Nothing is evicted automatically: the way out is the
                    # owner's.  The last refusal stays for status.
                    ev['hint'] = trash_full_hint(name, ev)
                    write_json(os.path.join(self.upper_dir(name), 'trash.refused'), ev)
                self.audit('trash-refused' if 'refused' in ev else 'trash-log', name=name, **ev)
                continue
            self.audit('trash-evicted', name=name, **ev)
            try:
                self.svc('event', name=name, event='trash-evicted', entry=str(ev.get('evicted', '')),
                         bytes=str(ev.get('bytes', 0)))
            except WtError as e:
                print(f'worktree: recording an eviction in the service log failed: {e}', file=sys.stderr)
        os.remove(log)

    def reap_mounts(self, apply, only=None):
        """The cheap part of the reaper (every 60 s): no git, no walk of an
        upper; only mountinfo and a statvfs probe. A registered worktree whose
        mount is gone or whose FUSE daemon died (ENOTCONN) is remounted. A
        worktree whose lock is held (an operation on it is running) is left
        alone; the state is checked again under the lock."""
        out = []
        reaper = self.reaper_lock() if apply else None
        try:
            if apply:
                out += self.restore_reaping()
                out += self.restore_discarding()
                out += self.restore_undeleting()
                out += self.settle()
                out += self.sweep_uppers()
            for name in self.names():
                if only is not None and name not in only:
                    continue  # another repository's (reap_owner)
                if os.path.exists(self.op_journal(name, 'adopting')):
                    # An adopt the service has not answered yet (settle_adopt: pending): a
                    # remount here would serve the old upper while the folder may adopt it.
                    out.append({'name': name, 'action': None, 'busy': 'an adopt is pending at the service'})
                    continue
                wt = self.wt_path(name)
                if apply and not name_problem(name):
                    self.report_trash(name)  # a legacy name is refused by the service
                if self.mount_state(wt) == 'mounted' and not os.path.exists(os.path.join(self.upper_dir(name), 'trash.log')):
                    continue
                if self.report_invalid_name(name, out):
                    continue
                try:
                    self.name_lock(name, 0)
                except Refusal:
                    out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                    continue
                try:
                    if self.meta(name) is None:
                        continue  # removed meanwhile
                    if apply:
                        self.forward_evictions(name)
                    state = self.mount_state(wt)
                    if state == 'mounted':
                        continue
                    entry = {'name': name, 'mount': state, 'action': 'remount'}
                    if not os.path.isfile(os.path.join(self.upper_dir(name), 'upper', '.git')):
                        # Damaged (R5): its upper lost the .git pointer. Remounting
                        # would show a view without its repository; the full reaper
                        # decides (keep the upper with work, or unregister it empty).
                        entry.update(action=None, damaged='upper lost .git; left to the full reaper')
                        out.append(entry)
                        continue
                    fuse = shutil.which(self.fuse) or self.fuse
                    if not os.path.isfile(fuse):
                        # The recorded FUSE binary is gone (a rollback, a removed
                        # install): reported, not attempted; the next client run
                        # records its binary again.
                        entry.update(action='remount-needed', reason=f'FUSE binary {fuse} is missing; '
                                     'run any worktree command as its owner (it records its binary) or install it')
                        if apply:
                            self.audit('reap-mounts', **entry)
                        out.append(entry)
                        continue
                    if apply:
                        try:
                            entry['result'] = self.recover(name)
                        except Exception as e:  # one worktree never stops the pass
                            entry['error'] = str(e)
                        self.audit('reap-mounts', **entry)
                    out.append(entry)
                finally:
                    self.name_unlock(name)
            out += self.unregister_lost(apply)
        finally:
            if reaper is not None:
                os.close(reaper)
        return out

    def unregister_lost(self, apply):
        """Registrations of the caller whose upper is gone (R5): only the
        owner can see its 0700 uppers, so the owner's reaper is what ends
        them. A registration is lost when no upper carries its worktree's
        meta (names()), no directory is at its upper path and nothing is
        mounted at its worktree path; checked again under the worktree's lock
        (a create registers before it makes the upper, under that lock)."""
        out = []
        listed = self.svc('list')
        mine = {e['name']: e for e in listed if e['uid'] == os.getuid()}
        for name in self.names():
            # A mounted worktree the service does not hold on its chain (its
            # record was lost or rebuilt from the mounts alone): registered
            # again, so no mount stays unattributed past one reaper pass.
            if name_problem(name):
                continue  # a legacy name (names): the service refuses it; reported by report_invalid_name
            m = self.meta(name)
            e = mine.get(name)
            if (m is None or (e is not None and e.get('chain') == m.get('chain'))
                    or self.mount_state(self.wt_path(name)) != 'mounted'
                    or not all(os.path.exists(l + '.json') for l in m['lowers'])):
                continue
            entry = {'name': name, 'action': 'register', 'chain': m['chain']}
            if apply:
                try:
                    self.svc('register', name=name, base=m['base'], chain=m['chain'])
                except WtError as err:
                    entry['error'] = str(err)
                self.audit('reap-register', **entry)
            out.append(entry)
        for e in listed:
            # `list` holds registrations only (a discovered entry is the
            # service's own observation; recover drops it with its mount).
            if e['uid'] != os.getuid():
                continue
            name = e['name'].removesuffix('.rechain')
            lost = lambda: (name not in self.names() and not os.path.lexists(self.upper_dir(name))
                            and self.mount_state(self.wt_path(name)) == 'absent')
            if not lost():
                continue
            try:
                self.name_lock(name, 0)
            except Refusal:
                out.append({'name': e['name'], 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                if not lost():
                    continue
                entry = {'name': e['name'], 'action': 'unregister', 'chain': e['chain'],
                         'reason': f'upper {self.upper_dir(name)} is gone and {self.wt_path(name)} is not mounted'}
                if apply:
                    self.svc('unregister', name=e['name'])
                    self.svc('event', name=name, event='worktree-lost', entry='unregistered', bytes='')
                    self.audit('reap-unregister', **entry)
                out.append(entry)
            finally:
                self.name_unlock(name)
        return out

    def reap(self, apply):
        """The caller's worktree housekeeping (run by its reaper timer):
        broken ones (contents deleted through the mount, registration gone)
        are discarded; ones whose FUSE daemon died, or that are not mounted,
        are remounted; with worktree.idle_reap_hours, idle ones that nobody
        holds and that hold no unfinished work are removed. Every action goes
        to the audit log. Layers they used are collected by the service's own
        maintenance (gc every reap interval). Deletion follows R3: a damaged
        worktree's upper goes only when it holds no work at all; an idle one
        only when clean (no untracked file, no stash) with HEAD an ancestor
        of a durable ref (the published ref or worktree.durable_refs),
        checked by OID right before removal."""
        out = []
        hours = float(self.info.get('trash_hours') if self.info.get('trash_hours') is not None else 24)
        reaper = self.reaper_lock() if apply else None
        try:
            if apply:
                out += self.restore_reaping()
                out += self.restore_discarding()
                out += self.restore_undeleting()
                out += self.settle()
                out += self.sweep_uppers()
            for name in self.names():
                if self.report_invalid_name(name, out):
                    continue
                if os.path.exists(self.op_journal(name, 'adopting')):
                    out.append({'name': name, 'action': None, 'busy': 'an adopt is pending at the service'})
                    continue  # its upper is the folder's to adopt or the worktree's to keep (settle_adopt)
                if apply:
                    # Under the worktree's lock (W1): a worktree something else
                    # is changing is left for the next pass.
                    try:
                        self.name_lock(name, 0)
                    except Refusal:
                        out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                        continue
                try:
                    if apply and self.meta(name) is None:
                        continue  # removed meanwhile
                    entry = self.reap_one(name, hours, apply)
                except Exception as e:  # one worktree never stops the pass (W2)
                    entry = {'name': name, 'action': None, 'error': f'{type(e).__name__}: {e}'}
                    if apply:
                        self.audit('reap', **entry)
                finally:
                    if apply:
                        self.name_unlock(name)
                out.append(entry)
            if apply:
                # Last in the pass (B4): parked discards only after trash
                # expiry here and the service's engine garbage collection.
                out += self.expire_discarded()
                out += self.expire_adopted()
                if os.path.isdir(self.discarded_root):
                    self.report_discarded(self.discarded()[-1]['name'] if self.discarded() else 'none', 'discard-parked')
        finally:
            if reaper is not None:
                os.close(reaper)
        return out

    def report_bytes(self, name, event, nbytes):
        """Tell the service how many bytes the worktree's trash or upper holds
        (the service cannot read the upper): its space ledger books the
        worktree by its upper bytes, counts trash as work and shows both in
        status. A failed report is audited."""
        if nbytes is None:
            return
        try:
            self.svc('event', name=name, event=event, bytes=str(nbytes))
        except (WtError, Refusal) as e:
            self.audit('bytes-report-failed', name=name, event=event, error=str(e))
    def report_invalid_name(self, name, out):
        """A worktree an older client created under a name this client refuses
        (red-team finding 7) is reported and left alone: no lock, path or ref
        is built from it, and it does not stop the pass."""
        why = name_problem(name)
        if why:
            out.append({'name': name, 'action': None,
                        'invalid': f'invalid worktree name: {why}; remove it with `worktree remove {name} --legacy-name`'})
        return bool(why)

    def reap_one(self, name, hours, apply, owner_pass=False):
        if apply:
            self.expire_trash(name, hours)
            self.forward_evictions(name)
        rec = self.status(name)
        if apply:
            self.report_bytes(name, 'trash-bytes', rec.get('trash_bytes'))
            self.report_bytes(name, 'upper-bytes', rec.get('upper_bytes'))
        wt, health = rec['worktree'], rec['health']
        action = None
        if health.startswith('restorable'):
            action = 'restore'
        elif health.startswith('broken') or health.startswith('orphaned'):
            # Damaged (R5): its upper is kept (R3) unless it provably holds
            # no work: no file but the .git pointer and whiteouts.
            work = self.upper_work(name)
            action = 'unregister-empty' if not work else None
            rec['damaged'] = f'damaged, upper kept: {work}' if work else 'damaged, upper empty of work'
        elif rec['mount'] in ('stale', 'absent') and rec['registered']:
            action = 'remount'
        elif rec.get('idle') == 'idle: reapable':
            held = self.in_use(wt, self.upper_dir(name))
            action = 'remove-idle' if not held else None
            if held:
                rec['idle'] = f'idle but held by {", ".join(held)}'
        if action is None and health in ('ok', RESTORED) and not owner_pass and not self.in_use(wt, self.upper_dir(name)):
            action = 'rechain'  # onto the newest base, only if nothing served changes (S4)
        if owner_pass and action not in (None, 'remove-idle'):
            # The timer's pass removes only idle worktrees under R3; mounts
            # are its reap_mounts' (remount, never delete); a damaged upper
            # stays for its owner.
            action = None
        entry = {'name': name, 'health': health, 'idle': rec.get('idle'), 'action': action}
        if rec.get('damaged'):
            entry['damaged'] = rec['damaged']
        if action and apply:
            try:
                if action == 'remount':
                    entry['result'] = self.recover(name)
                elif action == 'restore':
                    entry["result"] = {k: v for k, v in self.restore_from_engine_refs(name).items()
                                       if k in ('as_of', 'head', 'lost', 'refs_changed_after')}
                elif action == 'rechain':
                    entry['result'] = self.remount(name, rechain=True)
                elif action == 'remove-idle':
                    self.reap_remove(name, 'idle')
                    entry['result'] = 'removed'
                else:
                    self.reap_remove(name, 'damaged')
                    entry['result'] = 'removed'
            except WtError as e:
                # A refused rechain is an outcome, not a failure.
                entry['refused' if action == 'rechain' else 'error'] = str(e)
            self.audit('reap', **entry)
        return entry

    def reap_owner(self, apply):
        """One pass of the caller's reaper timer over its worktrees of this
        project in these uppers (`worktree reap --apply` without a project,
        run by <name>-reap@<user>.timer, deploy/provision.sh), as the owner:
        per repository of its worktrees (meta.json `repo`), gone and dead
        mounts are remounted (reap_mounts, never a deletion); then each
        worktree whose upper did not change for worktree.idle_reap_hours goes
        through reap_one: removed only under the R3 proof on a frozen copy
        (reap_remove), otherwise listed as idle-with-work or held. A damaged
        upper is left for its owner. Every action is audited."""
        if apply:
            self.reserve.fill()  # E: room for the pass's journal and audit lines at a full filesystem
        hours = float(self.info.get('idle_reap_hours') or 0)
        trash_hours = float(self.info.get('trash_hours') if self.info.get('trash_hours') is not None else 24)
        groups = {}
        for n in self.names():
            groups.setdefault((self.meta(n) or {}).get('repo'), []).append(n)
        out = []
        for repo, names in sorted(groups.items(), key=lambda kv: kv[0] or ''):
            if not repo or not os.path.isdir(repo):
                out += [{'name': n, 'action': None, 'error': f'its repository {repo!r} is gone'} for n in names]
                continue
            self.repo = repo
            out += self.reap_mounts(apply, only=names)
            if not hours:
                continue
            reaper = self.reaper_lock() if apply else None
            try:
                for name in names:
                    try:
                        if not idle_enough(self.idle_hours(name), hours):
                            continue
                        if apply:
                            self.name_lock(name, 0)
                    except Refusal:
                        out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                        continue
                    try:
                        if self.meta(name) is None:
                            continue
                        out.append(self.reap_one(name, trash_hours, apply, owner_pass=True))
                    except Exception as e:  # one worktree never stops the pass
                        entry = {'name': name, 'action': None, 'error': f'{type(e).__name__}: {e}'}
                        if apply:
                            self.audit('reap', **entry)
                        out.append(entry)
                    finally:
                        if apply:
                            self.name_unlock(name)
            finally:
                if reaper is not None:
                    os.close(reaper)
        return out

    def reaper_units(self, interval, mounts_interval='60s', gitstate_interval='5min'):
        """systemd user units for this project, as the caller: a cheap one
        (`reap --mounts-only --apply`, every MOUNTS_INTERVAL) that remounts
        gone or dead mounts, the engine state sync (`gitstate --all`, every
        GITSTATE_INTERVAL; its own timer so the watcher stays cheap), and the
        full reaper (`reap --apply`, every INTERVAL: idle worktrees, trash
        expiry, rechain)."""
        exe = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
        env = ''.join(f'Environment={k}={os.environ[k]}\n' for k in ('BUILD_SNAPSHOTTER_CONTROL', 'OVERLAYFS_PIPELINE_FUSE',
                                                                      'OVERLAYFS_PIPELINE_WT_UPPERS') if os.environ.get(k))
        units = []
        for suffix, args, every in (('mounts', 'reap --mounts-only --apply', mounts_interval),
                                    ('gitstate', 'gitstate --all', gitstate_interval),
                                    ('shadow', 'shadow --all', mounts_interval), ('', 'reap --apply', interval)):
            unit = f'overlayfs-pipeline-reap-{self.project}' + (f'-{suffix}' if suffix else '')
            what = {'mounts': 'mount watcher', 'gitstate': 'engine git state sync',
                    'shadow': 'worktree shadow snapshots'}.get(suffix, 'worktree reaper')
            service = (f'[Unit]\nDescription=overlayfs-pipeline {what} ({self.project})\n\n[Service]\nType=oneshot\n'
                       f'WorkingDirectory={self.repo}\n{env}'
                       f'TimeoutStartSec={"50s" if suffix else "30min"}\n'
                       f'ExecStart={exe} worktree --project {self.project} {args}\n')
            timer = (f'[Unit]\nDescription=overlayfs-pipeline {what} ({self.project})\n\n[Timer]\n'
                     f'OnBootSec=1min\nOnUnitInactiveSec={every}\nAccuracySec=5s\n\n[Install]\nWantedBy=timers.target\n')
            units.append((unit, service, timer))
        return units

    @holding_name_lock(60)
    def recover(self, name):
        """Remount a worktree whose daemon died, or finish or undo an import a
        crash interrupted (from its journal).  A remount must show the same
        state: the upper is fingerprinted before and after, and git must
        still read the worktree."""
        done = self.recover_import(name)
        if done is not None:
            self.audit('recover', name=name, result=done)
            return done
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        state = self.mount_state(wt)
        admin, locked = self.registration(wt)
        if admin is None:
            if self.engine_info(name):
                # gpt GS-A: the registration is restorable; recover does it.
                rec = self.restore_from_engine_refs(name)
                return f'restored from the engine state as of {rec["as_of"]} (lost: {[c[:12] for c in rec["lost"]]})'
            raise WtError(f'{wt} has no git registration (git worktree remove/prune ran on it) and no engine state; '
                          f'nothing to recover: worktree remove --discard {name}')
        if not locked:
            # Worktrees made before the lock existed.
            self.lock_worktree(wt)
        if state == 'mounted':
            # The service may have lost its record of this worktree (R5): an
            # unattributed mount stops its gc until the owner registers again.
            if all(os.path.exists(l + '.json') for l in m['lowers']):
                self.svc('register', name=name, base=m['base'], chain=m['chain'])
            self.try_sync(name, wt)
            return 'already-mounted' + ('' if locked else ', locked')
        if state == 'stale':
            # Before any unregister: the dead mount is still in the mount
            # table with the device the service recorded for it.
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        if not all(os.path.exists(l + '.json') for l in m['lowers']):
            # The chain is gone (never while registered; an operator may have
            # removed it): another chain of the same commit gives the same view.
            # Idempotent (R4): killed after either step, the next watcher
            # pass finds the lowers still missing from meta and repeats both.
            self.svc('unregister', name=name)
            kill_at('recover-unregistered')
            chain = self.svc('ensure', base=m['base'], name=name)[0]
            kill_at('recover-ensured')
            m.update(chain=chain['chain'], lowers=chain['lowers'])
            self.write_meta(name, m)
        os.makedirs(wt, exist_ok=True)
        if os.listdir(wt):
            raise WtError(f'{wt} is not empty and not mounted; inspect it before recovering')
        upper = os.path.join(self.upper_dir(name), 'upper')
        before = self.fingerprint(upper)
        self.mount(wt, m['lowers'], self.upper_dir(name))
        problems = []
        if self.fingerprint(upper) != before:
            problems.append('the upper changed while it was remounted')
        if not os.path.lexists(os.path.join(wt, '.git')):
            problems.append('.git is missing from the remounted view')
        elif subprocess.run(['git', '-C', wt, 'rev-parse', '--verify', 'HEAD'], capture_output=True,
                            env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).returncode:
            problems.append('git cannot read HEAD in the remounted view')
        self.audit('recover', name=name, prior_state=state, problems=problems)
        if problems:
            raise WtError(f'{wt} remounted (was {state}) but: {"; ".join(problems)}')
        self.try_sync(name, wt)
        return f'remounted (was {state})'

    @holding_name_lock(60)
    def restore(self, name, at=None):
        """`worktree restore NAME`, saying which source it used
        (restored_from): with the upper gone (a store loss), the worktree is
        recreated from its shadow (R8; refused without one); with the upper
        there, its git registration is rebuilt from its engine refs."""
        if os.path.exists(self.op_journal(name, 'restoring')):
            # A restore from the shadow a crash interrupted: finished or
            # dropped first (R4, slice r4-none).
            settled = self.settle_name(name)
            if self.meta(name) is not None:
                return {'name': name, 'worktree': self.wt_path(name), 'settled': settled,
                        'restored_from': 'shadow (an interrupted restore, finished now)'}
        if self.meta(name) is None and not os.path.exists(self.upper_dir(name)):
            return self.restore_from_shadow(name)
        rec = self.restore_from_engine_refs(name, at=at)
        rec['restored_from'] = f'engine refs, as of {rec.get("as_of")}'
        return rec

    @holding_name_lock(60)
    def restore_from_engine_refs(self, name, at=None):
        """Rebuild the git registration of worktree NAME (its admin directory
        <repo>/.git/worktrees/<id>: gitdir, commondir, HEAD, lock,
        refs/worktree/*, a fresh index) from its engine refs when the admin
        directory is missing or damaged. The state is the one of the last
        engine check (as_of); what changed after it is reported, never
        silently dropped: commits no ref reaches that descend from a recorded
        commit or were made after as_of (kept as
        refs/overlayfs-pipeline/lost/<name>/<oid12>), and branches whose
        reflog moved after as_of with the commits the restored HEAD does not
        reach. Only the admin directory the engine recorded is written; the
        .git pointer in the upper (agent-writable) must name it.
        Writes in the user's repository: <common>/worktrees/<recorded id>/,
        <common>/overlayfs-pipeline-damaged/<id>-<ns> (a damaged directory
        moved aside), objects (the published line, the engine refs' commits),
        refs/heads/<branch> when the recorded branch no longer exists, and
        refs/overlayfs-pipeline/lost/<name>/<oid12>."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        admin, _ = self.registration(wt)
        # R4 (slice r4-none): a restore killed midway left its record; this
        # run redoes it whole (rolled forward): the registration it may have
        # completed is moved aside like a damaged one, and the reflogs of
        # every aside of the recorded directory count as survived.
        journal = self.op_journal(name, 'restoring-refs')
        resuming = os.path.exists(journal)
        if resuming:
            at = self.read_op(name, 'restoring-refs').get('at', at)
        if not resuming and admin is not None and \
                run_git(self.repo, '--git-dir', admin, 'rev-parse', '--verify', '-q', 'HEAD^{commit}', check=False).strip():
            raise WtError(f'the git registration of {wt} ({admin}) is intact; nothing to restore')
        state, history, stamp = self.engine_read(name, strict=True, at=at)
        if not state or not NAME_RE.match(state.get('admin') or ''):
            raise WtError(f'{name} has no engine state in the service; its git state cannot be rebuilt')
        engine = state['refs']
        common = self.git('rev-parse', '--path-format=absolute', '--git-common-dir').strip()
        worktrees = os.path.join(common, 'worktrees')
        target = os.path.join(worktrees, state['admin'])
        # The .git pointer lives in the upper, which the agent can write:
        # it must name the recorded directory, never decide it.
        try:
            with open(os.path.join(self.upper_dir(name), 'upper', '.git')) as f:
                line = f.read().strip()
        except OSError as e:
            raise WtError(f'the .git pointer of {name} cannot be read ({e}); restore refused')
        named = os.path.normpath(line.split(':', 1)[1].strip()) if line.startswith('gitdir:') else line
        if named != target:
            raise WtError(f'the .git pointer of {name} names {named}, but the engine recorded {target}; restore refused '
                          '(it never writes an admin directory the pointer chooses)')
        if admin is not None and admin != target:
            raise WtError(f'{wt} is registered in {admin}, not in the recorded {target}; restore refused')
        if os.path.lexists(target):
            try:
                owner = open(os.path.join(target, 'gitdir')).read().strip()
            except OSError:
                owner = None
            if owner not in (None, os.path.join(wt, '.git')):
                raise WtError(f'{target} is the admin directory of {owner}, not of {wt}; restore refused')
        # Every refusal is above: the record is written only for a restore
        # that goes on.
        write_json(journal, {'name': name, 'at': at, 'admin': target, 'pid': os.getpid()})
        kill_at('engine-restore-journaled')
        keep = os.path.join(common, 'overlayfs-pipeline-damaged')
        if os.path.lexists(target):
            # Damaged and ours: kept aside, outside worktrees/ (prune would
            # delete it there); its reflog still tells what HEAD reached.
            os.makedirs(keep, exist_ok=True)
            aside = os.path.join(keep, f'{os.path.basename(target)}-{time.time_ns()}')
            os.rename(target, aside)
            kill_at('engine-restore-aside')
        # Every aside of this directory, a killed run's included.
        survived = []
        prefix = os.path.basename(target) + '-'
        for e in sorted(os.listdir(keep)) if os.path.isdir(keep) else []:
            if e.startswith(prefix) and e[len(prefix):].isdigit():
                survived += self.reflog_commits(os.path.join(keep, e, 'logs', 'HEAD'))
        survived = list(dict.fromkeys(survived))
        head = engine['HEAD']
        branch = next((leaf[len('branch/'):] for leaf in engine if leaf.startswith('branch/')), None)
        os.makedirs(target)
        with open(os.path.join(target, 'gitdir'), 'w') as f:
            f.write(os.path.join(wt, '.git') + '\n')
        with open(os.path.join(target, 'commondir'), 'w') as f:
            f.write('../..\n')
        with open(os.path.join(target, 'HEAD'), 'w') as f:
            f.write(f'ref: {branch}\n' if branch else f'{head}\n')
        kill_at('engine-restore-written')
        branch_note = None
        if branch:
            tip = self.git('rev-parse', '--verify', '-q', f'{branch}^{{commit}}', check=False).strip()
            if not tip:
                self.git('update-ref', branch, head)
                branch_note = f'{branch} recreated at {head[:12]}'
            elif tip != head:
                branch_note = f'{branch} is at {tip[:12]}, not at the engine copy {head[:12]}; HEAD follows the branch'
        gd = ['--git-dir', target]
        for leaf, oid in sorted(engine.items()):
            if leaf.startswith('refs/worktree/'):
                run_git(self.repo, *gd, 'update-ref', leaf, oid)
        self.lock_worktree(wt)
        if self.mount_state(wt) != 'mounted':
            self.recover(name)
        self.git('reset', '-q', cwd=wt)  # a fresh index from HEAD; the files stay as they are
        now = self.git('rev-parse', 'HEAD', cwd=wt).strip()
        since = float(stamp.get('checked_ts') or 0)
        # Lost (gpt GS-B): only commits THIS registration reached, as the
        # engine recorded them (HEAD, refs/worktree/*, its HEAD reflog) or
        # as the surviving reflog of its damaged admin directory shows them,
        # that no ref and no worktree HEAD reaches now. Commits of other
        # worktrees of the shared repository are never candidates; a commit
        # made after the last check and recorded nowhere cannot be seen.
        cands = [c for c in dict.fromkeys(list(engine.values()) + list(state.get('reflog') or []) + survived)
                 if OID_RE.match(c)]
        lost = []
        if cands:
            p = subprocess.run(['git', '-C', self.repo, 'rev-list', '--stdin', '--not', '--all'],
                               input=''.join(f'{c}\n' for c in cands), capture_output=True, text=True)
            unreached = set(p.stdout.split()) if p.returncode == 0 else set()
            lost = [c for c in cands if c in unreached]
        for c in lost:
            self.git('update-ref', f'refs/overlayfs-pipeline/lost/{name}/{c[:12]}', c)
        # Branches moved after the last check: from their reflogs (shared by
        # every worktree of the repository, so another worktree's moves are
        # listed too: these are candidates, not proven work of NAME).
        moved = {}
        logs = os.path.join(common, 'logs', 'refs', 'heads')
        for dirpath, _, files in os.walk(logs):
            for fn in files:
                ref = 'refs/heads/' + os.path.relpath(os.path.join(dirpath, fn), logs)
                after = []
                for l in open(os.path.join(dirpath, fn), errors='replace'):
                    meta_ = l.split('\t', 1)[0].split()
                    if len(meta_) >= 2 and meta_[-2].isdigit() and int(meta_[-2]) >= since - 1:
                        after.append(l.split('\t', 1)[1].strip() if '\t' in l else '')
                tip = self.git('rev-parse', '--verify', '-q', f'{ref}^{{commit}}', check=False).strip()
                if after and tip:
                    moved[ref] = {'tip': tip, 'reflog_after': after[-5:],
                                  'commits_not_in_restored_head': self.git('rev-list', '--max-count=100', tip, f'^{now}').split()}
        when_text = stamp.get('checked') or 'an unknown time'
        rec = {'name': name, 'restored': RESTORED, 'entry': self.entry_text(state), 'admin': target, 'head': now, 'engine_head': head, 'branch': branch,
               'branch_note': branch_note, 'worktree_refs': sorted(l for l in engine if l.startswith('refs/worktree/')),
               'as_of': when_text,
               'state': f'state as of {when_text} (the last engine check); changes after it are lost except as reported '
                        'in lost and refs_changed_after',
               'history': history,
               'lost': lost, 'lost_refs': [f'refs/overlayfs-pipeline/lost/{name}/{c[:12]}' for c in lost],
               'refs_changed_after': moved,
               'unknown_after': f'commits, refs/worktree/* changes, HEAD moves and staged changes after {when_text} '
                                f'are recorded nowhere' + ('' if survived else ' (the admin directory left no reflog)') +
                                ' and cannot be reported',
               'lost_detection': 'commits this registration reached as the engine recorded them (HEAD, refs/worktree/*, '
                                 'HEAD reflog)' + (' and the surviving reflog' if survived else '') +
                                 ' that no ref or worktree HEAD reaches now',
               'index': 'rebuilt from HEAD: what was staged and not committed shows as unstaged'}
        m['restored'] = {k: rec[k] for k in ('engine_head', 'lost', 'branch_note', 'as_of')}
        m['restored']['at'] = datetime.datetime.now().isoformat(timespec='seconds')
        self.write_meta(name, m)
        os.unlink(journal)
        self.try_sync(name, wt)
        self.audit('restore', **rec)
        return rec

    def rechain(self, name, m, wt):
        """Move the worktree onto a chain of the same commit over the newest
        base, so its old base can go (S4). Allowed only when nothing in its
        view changes: every path the chain serves (not in the upper) must be
        the same file, kind, mode and mtime in the new chain (with the blob
        store an unchanged file is the same object, the same inode); else the
        new chain is released and the worktree stays."""
        # R4: recorded before the new chain is held as NAME.rechain; settle
        # rolls back (releases it, the old chain mounted) until the switch,
        # and forward (meta on the new chain) after it.
        journal = self.op_journal(name, 'rechaining')
        rec = {'name': name, 'phase': 'reserving', 'old_chain': m['chain'], 'old_lowers': m['lowers']}
        write_json(journal, rec)
        kill_at('rechain-journaled')
        got = self.svc('rechain', name=name, base=m['base'])[0]
        kill_at('rechain-reserved')
        if not got['changed']:
            os.remove(journal)
            return 'already on the newest base'
        upper = os.path.join(self.upper_dir(name), 'upper')
        served = lambda lowers: {p: v for p, v in merged_view([upper] + lowers).items()
                                 if not v[1].startswith(upper + '/')}
        old, new = served(m['lowers']), served(got['lowers'])

        def ident(full):
            st = os.lstat(full)
            if stat.S_ISLNK(st.st_mode):
                return ('l', os.readlink(full))  # tools follow a link; its own mtime is the layer's
            return (stat.S_IFMT(st.st_mode), stat.S_IMODE(st.st_mode), st.st_size, st.st_mtime_ns, st.st_ino)
        differ = sorted(p for p in set(old) | set(new)
                        if p not in old or p not in new or (old[p][0] != 'd' and ident(old[p][1]) != ident(new[p][1])))
        if differ:
            self.svc('release', name=name)
            os.remove(journal)
            self.audit('rechain-refused', name=name, differences=differ[:20])
            raise WtError(f'{wt}: the chain over the newest base would change {len(differ)} served paths '
                          f'(e.g. {differ[:3]}); it stays on its chain')
        before = self.snapshot(wt, self.git)
        rec.update(phase='remounting', chain=got['chain'], lowers=got['lowers'])
        write_json(journal, rec)
        self.detach_and_wait(wt)
        self.mount(wt, got['lowers'], self.upper_dir(name))
        kill_at('rechain-remounted')
        after = self.snapshot(wt, self.git)
        bad = [k for k in before if before[k] != after[k]]
        if bad:
            self.detach_and_wait(wt)
            self.mount(wt, m['lowers'], self.upper_dir(name))
            self.svc('release', name=name)
            os.remove(journal)
            raise WtError(f'{wt}: git state differs on the new chain: {bad} '
                          f'(e.g. {bad[0]} before {before[bad[0]][:300]!r}, after {after[bad[0]][:300]!r}); '
                          'the old chain is mounted again')
        rec['phase'] = 'switching'
        write_json(journal, rec)
        self.svc('switch', name=name)
        kill_at('rechain-switched')
        m.update(chain=got['chain'], lowers=got['lowers'])
        self.write_meta(name, m)
        os.remove(journal)
        self.audit('rechain', name=name, old_chain=got.get('old_chain'), chain=got['chain'])
        return f'rechained onto {got["chain"]} (was {got.get("old_chain")})'

    @holding_name_lock(60)
    def remount(self, name, rechain=False):
        """Serve a mounted worktree with the configured fuse-overlayfs (wt's
        remount): unmount, wait for the old daemon's exit, mount again over
        the same layers, and prove that git sees the same state."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; use worktree recover {name}')
        if self.registration(wt)[0] is None:
            raise WtError(f'{wt} has no git registration; worktree remove --discard {name}')
        held = self.in_use(wt, self.upper_dir(name))
        if held:
            raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
        if rechain:
            return self.rechain(name, m, wt)
        exe = self.fuse_selftest()
        pid = self.daemon_of(wt)
        old_exe = os.readlink(f'/proc/{pid}/exe') if pid else None
        if old_exe and same_fuse(pid, exe):
            return f'already served by {exe}'
        before = self.snapshot(wt, self.git)
        test_barrier(name, 'remount-checked')  # test hook: a user arriving after the check
        self.detach_and_wait(wt)
        self.mount(wt, m['lowers'], self.upper_dir(name))
        after = self.snapshot(wt, self.git)
        bad = [k for k in before if before[k] != after[k]]
        self.audit('remount', name=name, old_daemon=old_exe, new_daemon=exe, differences=bad)
        if bad:
            raise WtError(f'{wt}: git state differs after remount: {bad} '
                          f'(upper untouched at {self.upper_dir(name)})')
        if not self.registration(wt)[1]:
            self.lock_worktree(wt)
        return f'remounted with {exe} (was {old_exe})'

    # -- import of overlay-worktree's worktrees ---------------------------
    def line_ancestor(self, line, pos, head, env):
        """The newest commit of the published first-parent LINE that is an
        ancestor of HEAD (binary search: along a first-parent line ancestry
        is monotonic), or None."""
        lo, hi = 0, len(line)  # line[0] is the tip
        while lo < hi:
            mid = (lo + hi) // 2
            if subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', line[mid], head],
                              env=env).returncode == 0:
                hi = mid
            else:
                lo = mid + 1
        return line[lo] if lo < len(line) else None

    def tree_bytes(self, oid, env):
        if oid not in self._tree_bytes:
            out = self.git('ls-tree', '-r', '-l', '-z', oid, env=env)
            total = 0
            for rec in out.split('\0'):
                if rec:
                    size = rec.split('\t', 1)[0].split()[3]
                    total += int(size) if size.isdigit() else 0
            self._tree_bytes[oid] = total
        return self._tree_bytes[oid]

    def plan(self, heads, tip, env, forced_base=None, legacy=None):
        """Choose a base per worktree on the published first-parent line (the
        only commits a chain grows along by deltas), minimising its committed
        difference (wt's cost) among the commit where it left the line and the
        8 line commits on each side; then price the lower layers the chosen
        bases need, the way `ensure` builds them, and the free space."""
        self._sizes, self._costs, self._tree_bytes = {}, {}, {}
        line = self.git('rev-list', '--first-parent', tip, env=env).split()
        pos = {o: i for i, o in enumerate(line)}
        if forced_base and forced_base not in pos:
            raise WtError(f'--base {forced_base[:12]} is not on the published first-parent line')
        out = {}
        for d, head in heads.items():
            if forced_base:
                cands = {forced_base}
            else:
                fork = self.line_ancestor(line, pos, head, env)
                cands = {tip}
                if fork:
                    i = pos[fork]
                    cands.update(line[max(0, i - 8):i + 9])
            best = min(cands, key=lambda b: (self.upper_cost(head, b, env), pos[b]))
            out[d] = {'base': best, 'head': head, 'est_committed_bytes': self.upper_cost(head, best, env)}
            # The new upper holds at most the committed difference plus what
            # the old upper holds (uncommitted work, files git rewrote, which
            # may stay for their mtime).
            name = legacy.name_of(d) if legacy else None
            out[d]['old_upper_bytes'] = dir_bytes(os.path.join(legacy.upper_dir(name), 'upper')) if name else 0
        # Lower layers, newest base first, as ensure builds them: the newest
        # needs a flat export unless chained; each older one a reverse delta
        # from the one after it (whose layers carry newer commit times), or a
        # flat export when the chain would pass 32 layers or 5% of its base.
        chained = self.existing_chains()
        bases = sorted({p['base'] for p in out.values()}, key=lambda b: pos[b])
        lower, cur = 0, None  # cur: (oid, depth, base bytes, delta bytes)
        for b in bases:
            if b in chained:
                cur = (b, chained[b][0], chained[b][1], chained[b][2])
                continue
            if cur is not None:
                d = self.upper_cost(b, cur[0], env)
                if cur[1] + 1 < MAX_DEPTH and cur[3] + d <= MAX_DELTA_FRACTION * cur[2]:
                    lower += d
                    cur = (b, cur[1] + 1, cur[2], cur[3] + d)
                    continue
            t = self.tree_bytes(b, env)
            lower += t
            cur = (b, 1, t, 0)
        # Layer file + unpacked upper, each at most committed + old upper.
        uppers = 2 * sum(p['est_committed_bytes'] + p['old_upper_bytes'] for p in out.values())
        free = self.free_bytes()
        need = lower + uppers
        return out, {'bases_in_order': bases, 'lower_bytes': lower, 'upper_bytes': uppers, 'need_bytes': need,
                     'free_bytes': free, 'shortfall_bytes': max(0, need - free)}

    def existing_chains(self):
        """oid -> (depth, base bytes, delta bytes) of the service's chains the
        caller can read (the layers directory is readable to its group)."""
        out = {}
        if self.standalone:
            return out
        root = self.info['layers']
        try:
            names = os.listdir(os.path.join(root, 'chains'))
        except OSError:
            return out
        for n in names:
            try:
                c = json.load(open(os.path.join(root, 'chains', n)))
                recs = [json.load(open(os.path.join(root, 'layers', l + '.json'))) for l in c['layers']]
            except (OSError, ValueError):
                continue
            out[c['oid']] = (len(recs), recs[0]['bytes'], sum(r['bytes'] for r in recs[1:]))
        return out

    def free_bytes(self):
        """Free bytes where new layers and uppers go (the smaller, if they are
        on different filesystems)."""
        test = None if self.standalone else self.info.get('test_free_bytes')
        if test:
            return int(test)
        paths = [self.uppers if not self.standalone else self.legacy_root]
        if not self.standalone:
            paths.append(self.info['layers'])
        free = []
        for p in paths:
            while not os.path.exists(p):
                p = os.path.dirname(p)
            st = os.statvfs(p)
            free.append(st.f_bavail * st.f_frsize)
        return min(free)

    def blob_sizes(self, shas, env):
        missing = [s for s in shas if s not in self._sizes]
        if missing:
            out = self.git('cat-file', '--batch-check=%(objectname) %(objectsize)',
                           input='\n'.join(missing) + '\n', env=env)
            for line in out.splitlines():
                sha, size = line.split()[:2]
                self._sizes[sha] = int(size) if size.isdigit() else 0
        return sum(self._sizes.get(s, 0) for s in shas)

    def upper_cost(self, head, base, env):
        """Bytes of HEAD's blobs that differ from BASE (uncommitted state excluded:
        it is the same for every base)."""
        key = (head, base)
        if key not in self._costs:
            out = self.git('diff-tree', '-r', '--no-renames', '-z', base, head, env=env)
            parts = out.split('\0')
            shas = []
            for i in range(0, len(parts) - 1, 2):
                meta = parts[i].split()
                if len(meta) >= 4 and meta[1] != '160000' and set(meta[3]) != {'0'}:
                    shas.append(meta[3])
            self._costs[key] = self.blob_sizes(shas, env)
        return self._costs[key]

    @staticmethod
    def snapshot(wt, git):
        """Everything import must preserve, as comparable values.  Read-only:
        GIT_OPTIONAL_LOCKS=0 keeps `git status` from refreshing the index."""
        env = dict(os.environ, GIT_OPTIONAL_LOCKS='0')

        def g(*a):
            return git(*a, cwd=wt, check=False, env=env)
        return {
            'head': g('rev-parse', 'HEAD').strip(),
            'symref': g('symbolic-ref', '-q', 'HEAD').strip(),
            'status': g('status', '--porcelain=v1', '-z', '--untracked-files=all', '--ignored=matching'),
            'diff': g('diff', '--binary'),
            'diff_cached': g('diff', '--cached', '--binary'),
            'stash': g('stash', 'list', '--format=%H'),
            'reflog': g('log', '-g', '--format=%H %gs', 'HEAD'),
            # Which registration the worktree's .git points to, and the index
            # itself (stage entries plus the skip-worktree/assume flags).
            'git_dir': g('rev-parse', '--absolute-git-dir').strip(),
            'index': g('ls-files', '--stage', '-v', '-z'),
        }

    @staticmethod
    def xattrs_of(full):
        """Extended attributes of FULL (not followed), hex-encoded, without
        fuse-overlayfs' and overlayfs' own bookkeeping."""
        try:
            names = os.listxattr(full, follow_symlinks=False)
        except OSError:
            return ()
        out = []
        for n in sorted(names):
            if n.startswith(XATTR_PRIVATE):
                continue
            try:
                out.append((n, os.getxattr(full, n, follow_symlinks=False).hex()))
            except OSError:
                continue
        return tuple(out)

    @classmethod
    def manifest(cls, root, content=True):
        """path -> (type, mode, size, link target or device, sha1, xattrs,
        mtime_ns, hard-link group).  Types: f l d p (FIFO) c b s; only regular
        files are ever opened.  mtime_ns is None for directories (overlay
        changes them when it copies up).  The hard-link group is the first path
        (in sorted walk order) of the same inode, for files with nlink > 1."""
        out, inodes = {}, {}
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames.sort()
            rel = os.path.relpath(dirpath, root)
            for n in sorted(dirnames + filenames):
                full = os.path.join(dirpath, n)
                p = n if rel == '.' else f'{rel}/{n}'
                st = os.lstat(full)
                xa = cls.xattrs_of(full)
                m = st.st_mode
                if stat.S_ISLNK(m):
                    out[p] = ('l', 0, 0, os.readlink(full), '', xa, st.st_mtime_ns, '')
                elif stat.S_ISDIR(m):
                    out[p] = ('d', m & 0o7777, 0, '', '', xa, None, '')
                elif stat.S_ISREG(m):
                    h = ''
                    if content:
                        sha = hashlib.sha1()
                        with open(full, 'rb') as f:
                            for chunk in iter(lambda: f.read(1 << 20), b''):
                                sha.update(chunk)
                        h = sha.hexdigest()
                    inodes.setdefault((st.st_dev, st.st_ino), []).append(p)
                    out[p] = ('f', m & 0o7777, st.st_size, '', h, xa, st.st_mtime_ns, (st.st_dev, st.st_ino))
                else:
                    kind = 'p' if stat.S_ISFIFO(m) else 'c' if stat.S_ISCHR(m) else 'b' if stat.S_ISBLK(m) else 's'
                    out[p] = (kind, m & 0o7777, 0, str(st.st_rdev), '', xa, st.st_mtime_ns, '')
        # Hard links by inode number: fuse-overlayfs reports st_nlink
        # inconsistently for the names of one upper inode (measured: 2 and 1).
        for p, v in out.items():
            if v[0] == 'f':
                names = inodes[v[7]]
                out[p] = v[:7] + (min(names) if len(names) > 1 else '',)
        return out

    @staticmethod
    def compare_views(ref, new, upper_served):
        """Differences between two manifests: everything must be equal, except
        that an entry the chain serves (not in UPPER_SERVED) carries its
        layer's mtime, which may only be newer than the reference's: a build
        compares sources with its outputs by age, so a newer source at worst
        rebuilds, an older one would leave stale outputs (nprobe_mtime_make)."""
        bad = []
        for p in sorted(set(ref) | set(new)):
            a, b = ref.get(p), new.get(p)
            if a is None or b is None:
                bad.append((p, a and a[0], b and b[0]))
                continue
            # Hard-link groups matter where the upper holds the file: files
            # the chain serves share inodes whenever their content and mode
            # are equal (the blob store), which is no link of the worktree's.
            # (Needed although mounts hide the store's links: unimport reads
            # the upper directly; without it review2_unimport fails.)
            if a[:6] != b[:6] or (p in upper_served and a[7] != b[7]):
                bad.append((p, a[:6] + (a[7],), b[:6] + (b[7],)))
            elif a[0] != 'd' and (b[6] != a[6] if p in upper_served else b[6] < a[6]):
                bad.append((p, 'mtime', a[6], b[6]))
        return bad

    @staticmethod
    def upper_served(upper):
        """Paths of the non-directory entries an upper layer itself holds."""
        out = set()
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            for n in filenames + [d for d in dirnames if os.path.islink(os.path.join(dirpath, d))]:
                if not n.startswith('.wh.'):
                    out.add(n if rel == '.' else f'{rel}/{n}')
        return out

    @classmethod
    def fingerprint(cls, upper):
        """Every entry of an old upper layer with what any write changes
        (size, mtime, ctime, mode, device, xattrs): equal fingerprints mean the
        upper was not written in between."""
        out = {}
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            for n in ['.'] if rel == '.' else []:
                st = os.lstat(dirpath)
                out['.'] = (st.st_mode, st.st_size, st.st_mtime_ns, st.st_ctime_ns)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                out[n if rel == '.' else f'{rel}/{n}'] = (st.st_mode, st.st_size, st.st_mtime_ns, st.st_ctime_ns,
                                                         st.st_rdev, cls.xattrs_of(full))
        return out

    @staticmethod
    def touched_paths(upper):
        """Paths an old upper layer changes (entries and whiteouts) and the
        directories it makes opaque; everything else in the view is the old
        lower's, unchanged."""
        touched, opaque = set(), set()
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            rel = '' if rel == '.' else rel
            try:
                xattrs = os.listxattr(dirpath, follow_symlinks=False)
            except OSError:
                xattrs = []
            if rel and (OPAQUE in filenames or any(x.endswith('opaque') for x in xattrs)):
                opaque.add(rel)
            for n in dirnames + filenames:
                if n == OPAQUE:
                    continue
                name = n[4:] if n.startswith('.wh.') else n
                touched.add(f'{rel}/{name}' if rel else name)
        return touched, opaque

    def stage(self, wt, old_upper, old_index, new_index, mtimes):
        """The upper layer that turns the new base's chain into the view of WT:
        ops ('dir'|'file'|'tree'|'wh', path) and their file bytes, without
        writing anything.  A path the old upper does not touch is the old base's
        blob (wt verified its lower against `git ls-tree`), so only touched
        regular files are read and hashed; nothing else is ever opened."""
        old_entries, _ = old_index
        new_entries, new_dirs = new_index
        new_gitlinks = {p for p, (m, _) in new_entries.items() if m == '160000'}
        touched, opaque = self.touched_paths(old_upper) if old_upper else (None, set())

        def is_touched(p):
            if touched is None or p in touched:
                return True
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts) + 1))

        # The view of WT: kind, mode, blob id (hashed for touched files), size,
        # whether it must come from the upper whatever its content.
        view, to_hash, inodes = {}, [], {}
        for dirpath, dirnames, filenames in os.walk(wt):
            rel = os.path.relpath(dirpath, wt)
            for n in dirnames + filenames:
                p = n if rel == '.' else f'{rel}/{n}'
                if n.startswith('.wh.'):
                    raise WtError(f'{wt}/{p} is named like a whiteout, which overlay would hide; refusing')
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                # Extended attributes, hard links and pre-layer mtimes exist
                # only in the upper: such an entry is copied whatever its content.
                pinned = bool(self.xattrs_of(full))
                if stat.S_ISDIR(st.st_mode):
                    view[p] = ['d', st.st_mode & 0o7777, None, 0, pinned, None]
                    continue
                if stat.S_ISSOCK(st.st_mode) or stat.S_ISCHR(st.st_mode) or stat.S_ISBLK(st.st_mode):
                    raise WtError(f'{wt}/{p} is a socket or device node, which a layer file cannot carry '
                                  'for an unprivileged user; remove it first')
                if stat.S_ISFIFO(st.st_mode):
                    view[p] = ['p', st.st_mode & 0o7777, None, 0, True, None]
                    continue
                kind = 'l' if stat.S_ISLNK(st.st_mode) else 'f'
                if kind == 'f':
                    inodes.setdefault((st.st_dev, st.st_ino), []).append(p)
                ident = None
                if not is_touched(p) and p in old_entries:
                    m, o = old_entries[p]
                    if (m == '120000') == (kind == 'l') and m != '160000':
                        ident = o
                if ident is None:
                    if kind == 'l':
                        ident = hash_link(os.readlink(full), self.repo)
                    else:
                        to_hash.append(p)
                view[p] = [kind, st.st_mode & 0o7777, ident, 0 if kind == 'l' else st.st_size, pinned, st.st_mtime_ns]
        for p, h in zip(to_hash, hash_paths([os.path.join(wt, p) for p in to_hash], self.repo)):
            view[p][2] = h
        for names in inodes.values():  # hard links exist only in an upper
            if len(names) > 1:
                for p in names:
                    view[p][4] = True

        def lower_kind(p):
            if p in new_dirs or p in new_gitlinks:
                return 'd'
            if p in new_entries:
                return 'l' if new_entries[p][0] == '120000' else 'f'
            return None

        def lower_mode(p):
            if lower_kind(p) == 'd':
                return 0o755
            return 0o755 if new_entries[p][0] == '100755' else 0o644

        children = {}
        for p in list(view) + list(new_entries) + list(new_dirs):
            children.setdefault(p.rsplit('/', 1)[0] if '/' in p else '', set()).add(p)
        ops, nbytes = [], 0
        stats = {'pinned_mtime': 0, 'pinned_mtime_bytes': 0}

        def walk(d):
            nonlocal nbytes
            for p in sorted(children.get(d, ())):
                v, lk = view.get(p), lower_kind(p)
                if v is None:
                    if lk is not None:
                        if self.fault == 'skip-whiteout' and not any(o[0] == 'skipped' for o in ops):
                            ops.append(('skipped', p))
                            continue
                        ops.append(('wh', p))
                    continue
                if self.fault == 'drop-untracked' and p.endswith('untracked_probe.txt'):
                    continue
                if v[0] == 'd':
                    if lk == 'd':
                        if v[1] != lower_mode(p) or v[4]:
                            ops.append(('dir', p))
                        walk(p)
                    else:
                        ops.append(('tree', p))
                        nbytes += sum(x[3] for q, x in view.items() if q.startswith(p + '/'))
                    continue
                same = lk == v[0] and new_entries[p][1] == v[2] and (v[0] == 'l' or v[1] == lower_mode(p))
                if same and not v[4] and mtimes[p] < v[5]:
                    # The chain would serve it older than the view has it: a
                    # build would take its outputs as newer than this source.
                    stats['pinned_mtime'] += 1
                    stats['pinned_mtime_bytes'] += v[3]
                    same = False
                if v[4] or not same:
                    ops.append(('file', p))
                    nbytes += v[3]
        walk('')
        return [o for o in ops if o[0] != 'skipped'], nbytes, stats

    def tar_add(self, tar, full, arcname):
        """One entry, with its xattrs and its exact mtime in PAX records
        (SCHILY.xattr.* as GNU tar writes them, OVP.mtime_ns for nanoseconds);
        regular files are the only ones opened."""
        info = tar.gettarinfo(full, arcname)
        for n, v in self.xattrs_of(full):
            info.pax_headers['SCHILY.xattr.' + n] = bytes.fromhex(v).decode('utf-8', 'surrogateescape')
        info.pax_headers['OVP.mtime_ns'] = str(os.lstat(full).st_mtime_ns)
        if info.isreg():
            with open(full, 'rb') as f:
                tar.addfile(info, f)
        else:
            tar.addfile(info)

    def write_layer(self, wt, ops, path):
        """The layer file: a tar of the new upper (every ancestor directory
        with WT's mode, `.wh.<name>` files for whiteouts, xattrs, mtimes, hard
        links, FIFOs)."""
        dirs = set()
        for _, p in ops:
            parts = p.split('/')
            dirs.update('/'.join(parts[:i]) for i in range(1, len(parts)))
        with tarfile.open(path + '.tmp', 'w', format=tarfile.PAX_FORMAT, encoding='utf-8',
                          errors='surrogateescape') as tar:
            for d in sorted(dirs):
                self.tar_add(tar, os.path.join(wt, d), d)
            for op, p in ops:
                if op == 'wh':
                    info = tarfile.TarInfo(os.path.join(os.path.dirname(p), '.wh.' + os.path.basename(p)))
                    info.mode = 0o644
                    tar.addfile(info)
                    continue
                self.tar_add(tar, os.path.join(wt, p), p)
                if op == 'tree':
                    for dirpath, dirnames, filenames in os.walk(os.path.join(wt, p)):
                        dirnames.sort()
                        for n in sorted(dirnames + filenames):
                            full = os.path.join(dirpath, n)
                            self.tar_add(tar, full, os.path.relpath(full, wt))
        with open(path + '.tmp', 'rb') as f:
            os.fsync(f.fileno())
        test_barrier(os.path.basename(os.path.dirname(path)).removesuffix('.import'), 'layer-tmp-written')
        os.rename(path + '.tmp', path)

    @staticmethod
    def extract_layer(path, dest):
        """Unpack a layer file into an upper, then apply its xattrs and mtimes."""
        with tarfile.open(path, encoding='utf-8', errors='surrogateescape') as tar:
            members = tar.getmembers()
            tar.extractall(dest, filter='fully_trusted')
        for m in members:
            full = os.path.join(dest, m.name)
            for k, v in m.pax_headers.items():
                if k.startswith('SCHILY.xattr.'):
                    os.setxattr(full, k[len('SCHILY.xattr.'):], v.encode('utf-8', 'surrogateescape'),
                                follow_symlinks=False)
        for m in members:
            ns = m.pax_headers.get('OVP.mtime_ns')
            if ns and not m.isdir():
                os.utime(os.path.join(dest, m.name), ns=(int(ns), int(ns)), follow_symlinks=False)

    # -- the import transaction ------------------------------------------
    def name_lock(self, name, wait=0, legacy=False):
        """The per-worktree lock every state transition holds (create, remove,
        recover, remount, reaper removals, the mount watcher, import,
        unimport). Reentrant within this process. WAIT seconds for it, then
        refused (exit 75); the returned value goes to name_unlock. LEGACY
        (remove --legacy-name only): a name an older client created that the
        rules now refuse is accepted if it still matches the pattern (no
        separator, no leading dot), so the lock file stays inside the uppers."""
        if not (legacy and NAME_RE.fullmatch(name)):
            check_name(name)
        if name in self._held:
            self._held[name][1] += 1
            return name
        self.ensure_uppers()
        path = os.path.join(self.uppers, f'.{name}.lock')
        deadline = time.monotonic() + wait
        while True:
            fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                os.close(fd)
                if time.monotonic() >= deadline:
                    raise Refusal(f'another operation on worktree {name} is running (its lock is held)')
                time.sleep(0.1)
                continue
            # sweep_uppers unlinks a free lock file of a name without a
            # worktree: a lock taken on that unlinked inode excludes nobody,
            # so it counts only while the inode is the one at PATH.
            try:
                if os.stat(path).st_ino == os.fstat(fd).st_ino:
                    break
            except FileNotFoundError:
                pass
            os.close(fd)
        self._held[name] = [fd, 1]
        return name

    def name_unlock(self, name):
        held = self._held.get(name)
        if not held:
            return
        held[1] -= 1
        if held[1] == 0:
            del self._held[name]
            os.close(held[0])

    def reaper_lock(self, wait=50):
        """One reaper at a time per user and project: the mount watcher and the
        full reaper never run concurrently. Waited for at most WAIT seconds
        (less than the watcher's period): a pass that cannot have it is
        skipped, naming the holder, instead of queueing behind a hung one."""
        self.ensure_uppers()
        path = os.path.join(self.uppers, '.reaper.lock')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + float(os.environ.get('WT_REAPER_LOCK_WAIT', wait))
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    holders = lock_holders(path)
                    self.audit('reaper-skipped', held_by=holders)
                    raise Refusal(f'another reaper pass holds {path} (pids {holders}); this pass is skipped')
                time.sleep(0.2)

    def journal_path(self, name):
        return os.path.join(self.upper_dir(name) + '.import', 'journal.json')

    def journal(self, name):
        p = self.journal_path(name)
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def phase(self, j, phase):
        """Record the import's phase on disk before acting on it; recovery
        reads it after a crash at any step."""
        j['phase'] = phase
        j.setdefault('history', []).append([phase, datetime.datetime.now().isoformat(timespec='seconds')])
        write_json(self.journal_path(j['name']), j)
        self.audit('import-phase', name=j['name'], phase=phase)
        # A terminal record (rolled back or rolled forward) is not a journal
        # step: a kill after it is a finished operation (`journal-points`).
        if os.environ.get('WT_TEST_KILL_AT') == phase and phase not in ('committed', 'rolled-back', 'unimported'):
            os.kill(os.getpid(), 9)

    def legacy_daemons(self, j):
        """pids of fuse-overlayfs processes still serving the old upper."""
        needle = j['old_upper'].encode()
        out = []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
            except OSError:
                continue
            if cmd.startswith(b'fuse-overlayfs') or b'/fuse-overlayfs' in cmd.split(b'\0')[0]:
                if needle + b',' in cmd or needle + b'\0' in cmd:
                    out.append(int(pid))
        return out

    @staticmethod
    def tree_listing(root):
        """(path, kind, size or link target) of every entry under ROOT."""
        out = set()
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                p = n if rel == '.' else f'{rel}/{n}'
                out.add((p, 'l', os.readlink(full)) if stat.S_ISLNK(st.st_mode) else
                        (p, 'd', 0) if stat.S_ISDIR(st.st_mode) else (p, 'f', st.st_size))
        return out

    def mount_legacy(self, j, at):
        """The old stack: its lower, the old upper and work.  The original
        lower is used only when it is complete: wt's completion marker exists
        and it holds exactly what the hard-linked copy kept at commit holds (an
        interrupted `wt gc` deletes part of it first).  When the old tool's gc
        deleted it, the copy goes back to its place (with the marker); when it
        is incomplete, the copy is mounted directly."""
        lower, kept = j['old_lower'], j.get('old_lower_kept')
        have_kept = bool(kept) and os.path.isdir(kept)
        if not os.path.isdir(lower) and have_kept:
            os.rename(kept, lower)
            have_kept = False
        if kept and not have_kept and os.path.isdir(lower) and not os.path.exists(lower + '.complete'):
            # The copy went back to its place, here or in a run killed before
            # its marker (R4, slice r4-none): the copy is complete, so is it.
            write_json(lower + '.complete', {'oid': os.path.basename(lower), 'restored_by': 'worktree unimport'})
        elif have_kept and (not os.path.exists(lower + '.complete') or
                            self.tree_listing(lower) != self.tree_listing(kept)):
            print(f'worktree: the old lower {lower} is incomplete; mounting the copy kept at {kept}', file=sys.stderr)
            self.audit('legacy-lower-incomplete', name=j['name'], lower=lower, kept=kept)
            lower = kept
        if not os.path.isdir(lower):
            raise WtError(f'the old lower {lower} is gone (and no copy was kept); the legacy stack cannot be mounted')
        # The fork, with .git protected, as every worktree mount (the old tool's
        # binary may ignore protect=; unknown options would fail on the fork).
        run_fuse(self.fuse_selftest(), [lower], j['old_upper'], j['old_work'], at,
                 os.path.join(os.path.dirname(j['old_upper']), 'fuse.log'), protect=['.git'])

    def mount_frozen(self, j, at):
        """The old stack, read-only (no upper): what the worktree held when its
        daemon exited."""
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [j['old_upper'], j['old_lower']], None, None, at,
                 os.path.join(self.upper_dir(j['name']) + '.import', 'frozen.log'), threads=FUSE_THREADS)

    def state_of(self, wt):
        """What is mounted at WT, from mountinfo and the serving daemon."""
        state = self.mount_state(wt)
        pid = self.daemon_of(wt) if state != 'absent' else None
        return f'{state}' + (f' (daemon {pid})' if pid else '')

    def serving(self, wt, upper_dir):
        """True when the daemon mounted at WT serves UPPER_DIR's upper."""
        pid = self.daemon_of(wt) if self.mount_state(wt) != 'absent' else None
        if not pid:
            return False
        try:
            cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
        except OSError:
            return False
        return f'upperdir={upper_dir}/upper,'.encode() in cmd

    def clear_mountpoint(self, j, wt, into_upper=None):
        """Entries written under the bare mountpoint while nothing was mounted
        (by absolute path) would be hidden by the next mount: move them into
        INTO_UPPER where their name is free, else beside the uppers, and say so."""
        os.makedirs(wt, exist_ok=True)
        stray = os.listdir(wt)
        if not stray:
            return []
        keep = os.path.join(self.uppers, f'{j["name"]}.stray-{datetime.datetime.now():%Y%m%d-%H%M%S}')
        moved = []
        for n in stray:
            src = os.path.join(wt, n)
            if into_upper and not os.path.lexists(os.path.join(into_upper, n)):
                self.move_stray(j['name'], src, os.path.join(into_upper, n))
                moved.append(f'{n} -> the worktree')
            else:
                os.makedirs(keep, mode=0o700, exist_ok=True)
                self.move_stray(j['name'], src, os.path.join(keep, n))
                moved.append(f'{n} -> {keep}')
            kill_at('stray-moved')
        print(f'worktree: {wt} held {len(stray)} entries written while it was unmounted: {moved}', file=sys.stderr)
        self.audit('stray-entries', name=j['name'], moved=moved)
        j.setdefault('stray', []).extend(moved)
        return moved

    def move_stray(self, name, src, dst):
        """Move one stray entry: a rename on one filesystem (atomic: a kill
        leaves it moved or not).  Across filesystems it is copied to
        <dst>.stray-part, recorded in uppers/<name>.stray-move.json, renamed
        into place, then the source deleted; settle_stray finishes or drops a
        move a crash cut short (R4)."""
        try:
            os.rename(src, dst)
            return
        except OSError as e:
            if e.errno != errno.EXDEV:
                raise
        part = dst + '.stray-part'
        rec = self.op_journal(name, 'stray-move')
        write_json(rec, {'name': name, 'src': src, 'dst': dst, 'part': part, 'phase': 'copying'})
        if os.path.isdir(src) and not os.path.islink(src):
            shutil.copytree(src, part, symlinks=True)
        else:
            shutil.copy2(src, part, follow_symlinks=False)
        write_json(rec, {'name': name, 'src': src, 'dst': dst, 'part': part, 'phase': 'copied'})
        os.rename(part, dst)
        if os.path.isdir(src) and not os.path.islink(src):
            shutil.rmtree(src)
        else:
            os.remove(src)
        os.remove(rec)

    def settle_stray(self, name, j):
        """A cross-filesystem stray move a crash cut short: before the copy
        was complete the partial copy goes (the source is intact); after it,
        the copy is put in place and the source deleted."""
        if j['phase'] == 'copying':
            if os.path.isdir(j['part']) and not os.path.islink(j['part']):
                shutil.rmtree(j['part'])
            elif os.path.lexists(j['part']):
                os.remove(j['part'])
            result = f'stray move of {j["src"]} dropped (copy incomplete; the source stays)'
        else:
            if os.path.lexists(j['part']) and not os.path.lexists(j['dst']):
                os.rename(j['part'], j['dst'])
            if os.path.isdir(j['src']) and not os.path.islink(j['src']):
                shutil.rmtree(j['src'])
            elif os.path.lexists(j['src']):
                os.remove(j['src'])
            result = f'stray move of {j["src"]} to {j["dst"]} completed'
        os.remove(self.op_journal(name, 'stray-move'))
        self.audit('stray-entries', name=name, settled=result)
        return result

    def rollback(self, j, reason):
        """Undo an import that has not reached 'mounted' (before that the new
        upper was never exposed at the worktree path, so nobody wrote it):
        the old stack back at the path, the new upper deleted, unregistered.
        Refuses (exit 75), changing nothing, while an old daemon still serves
        the old upper somewhere: a dying fuse daemon unmounts its path, so a
        mount made before it is gone would be torn down."""
        wt, name = j['worktree'], j['name']
        if j['phase'] in ('mounted', 'committed'):
            raise WtError(f'{name}: the import reached {j["phase"]}; it is never rolled back from there')
        if j['phase'] not in ('preparing', 'staged'):
            alive = self.legacy_daemons(j)
            if alive and self.mount_state(wt) != 'mounted':
                raise Refusal(f'{wt} is NOT mounted ({self.state_of(wt)}); the old daemon {alive} still serves '
                              f'copies in the mount namespaces of pids {self.copies_elsewhere(wt)}; the old upper '
                              f'{j["old_upper"]} is intact; run `worktree recover {name}` once they are gone')
            if self.mount_state(wt) == 'absent':
                self.clear_mountpoint(j, wt)
                self.mount_legacy(j, wt)
        kill_at('rollback-legacy-mounted')
        for d in ('.verify', '.frozen', '.final'):
            mp = self.upper_dir(name) + d
            dev = self.mount_of(mp)
            # Every daemon that served the new upper (its lockfile) and every
            # process under the upper: nothing may use it when it is deleted.
            held = self.in_use(mp, self.upper_dir(name), dev)
            if held:
                raise Refusal(f'{name}: the new upper {self.upper_dir(name)} is in use by {", ".join(held)}; '
                              f'it is kept; run `worktree recover {name}` once they are gone')
            self.detach_for_delete(mp, self.upper_dir(name), dev)
            if os.path.isdir(mp) and not os.listdir(mp):
                os.rmdir(mp)
        shutil.rmtree(self.upper_dir(name), ignore_errors=True)
        kill_at('rollback-upper-gone')
        self.svc('unregister', name=name)
        j['error'] = str(reason)
        self.phase(j, 'rolled-back')
        self.drop_import_staging(name)  # B6 (slice b6-import): the import ended

    def keep_old_lower(self, j):
        """A hard-linked copy of the old lower beside the import (no data is
        copied): the old tool's gc deletes a lower no meta.json names, and
        unimport needs it until the import is confirmed."""
        dst = os.path.join(self.upper_dir(j['name']) + '.import', 'old-lower')
        if os.path.isdir(dst):
            return dst
        src = j['old_lower']
        tmp = dst + '.tmp'
        shutil.rmtree(tmp, ignore_errors=True)
        try:
            link_tree(src, tmp)
        except OSError as e:
            shutil.rmtree(tmp, ignore_errors=True)
            raise WtError(f'cannot keep a hard-linked copy of the old lower {src} in {tmp} ({e}); '
                          'the uppers must be on the old lowers\' filesystem') from None
        os.rename(tmp, dst)
        return dst

    def commit(self, j):
        """The import's last step, idempotent (recovery repeats it): the old
        lower is kept, the old tool stops managing the worktree, the new meta
        takes over."""
        j['old_lower_kept'] = self.keep_old_lower(j)
        write_json(self.journal_path(j['name']), j)
        kill_at('commit-lower-kept')
        legacy_meta = os.path.join(os.path.dirname(j['old_upper']), 'meta.json')
        if os.path.exists(legacy_meta):
            os.rename(legacy_meta, os.path.join(os.path.dirname(j['old_upper']), 'meta.imported.json'))
        kill_at('commit-meta-moved')
        self.write_meta(j['name'], {'name': j['name'], 'project': self.project, 'base': j['base'],
                                    'chain': j['chain'], 'lowers': j['lowers'], 'worktree': j['worktree'],
                                    'repo': self.repo, 'created': j.get('created'), 'imported': j['started'],
                                    'imported_from': os.path.dirname(j['old_upper']),
                                    'layer_file': j['layer_file']})
        self.phase(j, 'committed')

    def expose(self, j):
        """Mount the verified new stack at the worktree path (phase 'mounted'
        is on disk before this), then commit."""
        wt, upper_dir = j['worktree'], self.upper_dir(j['name'])
        if not self.serving(wt, upper_dir):
            if self.mount_state(wt) != 'absent':
                raise WtError(f'{wt} is mounted by something else ({self.state_of(wt)}); the verified import '
                              f'waits in {upper_dir}: `worktree recover {j["name"]}` once it is gone')
            self.clear_mountpoint(j, wt, into_upper=os.path.join(upper_dir, 'upper'))
            self.mount(wt, j['lowers'], upper_dir)
        self.commit(j)

    def import_one(self, legacy, wt, base, env, dry_run, detach_timeout=300):
        """Take over the overlay-worktree worktree WT at the same path.

        Safe by construction, not by timing: (1) stage the new upper from the
        live view, write it as a layer file, verify it on a separate mount;
        (2) detach the old mount and wait for its daemon's exit -- after that
        nothing can write the old upper; (3) compare the old upper with its
        fingerprint taken before staging, and restage from a read-only mount of
        the frozen old stack if anything changed; (4) verify the new stack on a
        private mountpoint against the frozen one (manifest with xattrs,
        mtimes and hard links; git state); (5) journal 'mounted' and only then
        expose it at the worktree path.  Every phase is journaled first;
        `worktree recover NAME` rolls back before 'mounted' and forward from
        it, so a new upper that may hold an agent's writes is never deleted.
        The old upper is never written; it stays, with a hard-linked copy of the
        old lower, until `worktree import --confirm`."""
        name = legacy.name_of(wt)
        rec = {'worktree': wt, 'name': name, 'base': base}
        if not name:
            raise WtError(f'{wt} is not <worktree_root>/{legacy.worktree_name} of the wt config')
        old = legacy.meta(name)
        if old is None:
            raise WtError(f'{wt}: no wt meta.json under {legacy.upper_dir(name)}')
        old_upper = os.path.join(legacy.upper_dir(name), 'upper')
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; `wt recover {name}` first')
        if dry_run:
            ops, nbytes, pinned = self.stage(wt, old_upper, tree_index(legacy.repo, old['base']),
                                             tree_index(self.repo, base, env=env), self.layer_mtimes(base, env))
            rec.update(upper_entries=len(ops), est_layer_bytes=nbytes, old_base=old['base'],
                       whiteouts=sum(1 for o in ops if o[0] == 'wh'), **pinned)
            return rec
        if self.wt_path(name) != wt:
            raise WtError(f'{wt}: the project names this worktree {self.wt_path(name)}; '
                          'worktree.root and worktree.name must give the same path')
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j and j['phase'] not in ('rolled-back', 'unimported'):
                raise WtError(f'{wt}: an import is recorded in phase {j["phase"]}; '
                              f'`worktree recover {name}` (or `worktree unimport {name}`) first')
            return self.import_txn(legacy, name, wt, old, old_upper, base, env, rec, detach_timeout)
        finally:
            self.name_unlock(lock)

    def layer_mtimes(self, base, env, chain=None):
        """path -> the mtime (ns) the chain serves it with: exact from the
        chain's layers when it exists, else the base commit's committer time
        (every layer of a chain of BASE is stamped with its own commit's time,
        and the planner builds the flat base at the newest base, so none of
        BASE's layers is older)."""
        if chain is not None:
            view = merged_view(chain['lowers'])
            return {p: os.lstat(full).st_mtime_ns for p, (kind, full) in view.items() if kind != 'd'}
        t = int(self.git('show', '-s', '--format=%ct', base, env=env).strip()) * 10**9
        return collections.defaultdict(lambda: t)

    def import_txn(self, legacy, name, wt, old, old_upper, base, env, rec, detach_timeout):
        t0 = datetime.datetime.now()
        upper_dir = self.upper_dir(name)
        staging = upper_dir + '.import'
        if os.path.exists(upper_dir):
            raise WtError(f'{upper_dir} exists; a previous import or worktree owns it')
        shutil.rmtree(staging, ignore_errors=True)
        os.makedirs(staging)
        layer_file = os.path.join(staging, 'layer.tar')
        j = {'name': name, 'worktree': wt, 'base': base, 'started': t0.isoformat(timespec='seconds'),
             'created': old.get('created'), 'old_upper': old_upper, 'old_lower': old['lower'],
             'old_work': os.path.join(legacy.upper_dir(name), 'work'),
             'old_fuse': shutil.which(legacy.fuse_overlayfs) or legacy.fuse_overlayfs,
             'layer_file': layer_file}
        self.phase(j, 'preparing')
        timing = {}

        def lap(what, since=[time.monotonic()]):
            now = time.monotonic()
            timing[what] = round(now - since[0], 2)
            since[0] = now
        try:
            chain = self.svc('ensure', base=base, name=name)[0]
            j.update(chain=chain['chain'], lowers=chain['lowers'])
            new_index = tree_index(self.repo, base, env=env)
            old_index = tree_index(legacy.repo, old['base'])
            mtimes = self.layer_mtimes(base, env, chain)
            lap('ensure')
            # (1) Stage from the live view and verify it on its own mount.
            # Content is hashed only for the decisive comparison (the frozen
            # old stack against the new stack on its private mount); the early
            # checks compare everything else (measured: each full hash of an
            # 26k-file view costs about 10 s).
            fp0 = self.fingerprint(old_upper)
            view0 = self.manifest(wt, content=False)
            lap('manifest_live')
            ops, pinned = self.stage_and_verify(j, wt, old_upper, old_index, new_index, view0, mtimes)
            rec.update(upper_entries=len(ops), old_base=old['base'], whiteouts=sum(1 for o in ops if o[0] == 'wh'),
                       **pinned)
            lap('stage_verify')
            self.phase(j, 'staged')
            # (2) Freeze: no process may hold the worktree (liveness only: a
            # holder the scan cannot see changes nothing below); the
            # registration is locked; detach and wait for the old daemon.
            # The legacy mount has no lockfile: decided by the /proc scan.
            held = self.in_use(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            self.phase(j, 'detaching')
            self.detach_and_wait(wt, timeout=detach_timeout, journaled=j)
            self.phase(j, 'frozen')
            lap('detach')
            if self.fault == 'fail-after-detach':
                raise WtError('injected fault after the old mount was detached')
            # (3) The frozen old stack is the reference; restage if the old
            # upper changed after staging began.
            frozen = upper_dir + '.frozen'
            self.mount_frozen(j, frozen)
            try:
                ref = self.manifest(frozen)
                ref_git = self.snapshot(frozen, self.git)
                restaged = self.fingerprint(old_upper) != fp0 or strip_content(ref) != view0
                if restaged:
                    shutil.rmtree(upper_dir)
                    ops, pinned = self.stage_and_verify(j, frozen, old_upper, old_index, new_index,
                                                        strip_content(ref), mtimes)
            finally:
                self.detach_and_wait(frozen)
                os.rmdir(frozen)
            write_json(os.path.join(staging, 'manifest.json'), {p: list(v) for p, v in ref.items()})
            write_json(os.path.join(staging, 'git.json'), ref_git)
            rec['restaged'] = restaged
            lap('frozen_reference')
            # (4) The new stack on a private mountpoint, compared with the
            # frozen one: nobody can write it there.
            final = upper_dir + '.final'
            os.makedirs(final, exist_ok=True)
            self.mount(final, chain['lowers'], upper_dir)
            try:
                after = self.snapshot(final, self.git)
                bad = [k for k in ref_git if k != 'git_dir' and ref_git[k] != after[k]]
                if bad:
                    raise WtError(f'git state differs on the new stack: {bad}')
                diff = self.compare_views(ref, self.manifest(final),
                                          self.upper_served(os.path.join(upper_dir, 'upper')))
                if diff:
                    raise WtError(f'the new stack differs from the frozen one: {diff[:3]}')
            finally:
                self.detach_and_wait(final)
                os.rmdir(final)
            lap('final_verify')
            # (5) From here the import only goes forward.
            self.phase(j, 'mounted')
        except Exception as e:
            if os.environ.get('WT_TEST_KILL_AT'):
                raise
            try:
                self.rollback(j, e)
            except Refusal as stuck:
                raise Refusal(f'import of {wt} failed ({e}); {stuck}') from None
            raise (Refusal if isinstance(e, Refusal) else WtError)(
                f'import of {wt} rolled back, old mount in place ({self.state_of(wt)}): {e}') from None
        try:
            self.expose(j)
        except Exception as e:
            raise WtError(f'import of {wt} is verified but not exposed: {e}; the new upper is kept in '
                          f'{upper_dir}; `worktree recover {name}` finishes it') from None
        lap('expose_commit')
        rec.update(layer_file=layer_file, layer_file_bytes=os.path.getsize(layer_file),
                   upper_bytes=dir_bytes(os.path.join(upper_dir, 'upper')), chain=j['chain'], verify='ok',
                   stray=j.get('stray', []), timing=timing,
                   seconds=round((datetime.datetime.now() - t0).total_seconds(), 1))
        self.audit('import', **rec)
        return rec

    def stage_and_verify(self, j, view_root, old_upper, old_index, new_index, view_manifest, mtimes):
        """Write the layer file from VIEW_ROOT, unpack it into a fresh upper and
        check the new stack on its own mountpoint against VIEW_MANIFEST."""
        upper_dir = self.upper_dir(j['name'])
        ops, _, pinned = self.stage(view_root, old_upper, old_index, new_index, mtimes)
        self.write_layer(view_root, ops, j['layer_file'])
        os.makedirs(os.path.join(upper_dir, 'work'))
        os.makedirs(os.path.join(upper_dir, 'upper'))
        upper = os.path.join(upper_dir, 'upper')
        self.extract_layer(j['layer_file'], upper)
        os.chmod(upper, os.lstat(view_root).st_mode & 0o7777)
        tmp = upper_dir + '.verify'
        os.makedirs(tmp, exist_ok=True)
        self.mount(tmp, j['lowers'], upper_dir)
        test_barrier(j['name'], 'import-verify-mounted')
        try:
            diff = self.compare_views(view_manifest, self.manifest(tmp, content=False), self.upper_served(upper))
        finally:
            self.detach_and_wait(tmp)
            os.rmdir(tmp)
        if diff:
            raise WtError(f'new view differs from {view_root}: {diff[:3]}')
        return ops, pinned

    def recover_import(self, name):
        """Finish or undo an import or unimport a crash left in the middle,
        from its journal."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] in ('committed', 'rolled-back', 'unimported'):
                return None
            was = j['phase']
            if was == 'mounted':
                self.expose(j)  # verified before it was exposed: forward
                return f'import committed (was mounted); {j["worktree"]}: {self.state_of(j["worktree"])}'
            if was.startswith('unimport'):
                return self.recover_unimport(j)
            self.rollback(j, f'recovered from phase {was}')
            return f'import rolled back (was {was}); {j["worktree"]}: {self.state_of(j["worktree"])}'
        finally:
            self.name_unlock(lock)

    def new_upper_changed(self, j):
        """How the new stack's view differs from the one the import verified,
        read from the new upper on disk through a read-only mount (the new
        mount must be gone, so the upper is frozen)."""
        staging = self.upper_dir(j['name']) + '.import'
        ref = {p: tuple(tuple(map(tuple, x)) if i == 5 else x for i, x in enumerate(v))
               for p, v in json.load(open(os.path.join(staging, 'manifest.json'))).items()}
        upper = os.path.join(self.upper_dir(j['name']), 'upper')
        at = self.upper_dir(j['name']) + '.frozen'
        # A run killed while its read-only mount stood left it (R4, slice
        # r4-none): detached first, so the rerun never stacks a second one.
        if self.mount_state(at) != 'absent':
            self.detach_and_wait(at)
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [upper] + j['lowers'], None, None, at, os.path.join(staging, 'frozen.log'),
                 threads=FUSE_THREADS)
        test_barrier(j['name'], 'unimport-frozen-mounted')
        try:
            return self.compare_views(ref, self.manifest(at), self.upper_served(upper))
        finally:
            self.detach_and_wait(at)
            os.rmdir(at)

    def unimport(self, name, discard_new=False, detach_timeout=300):
        """Put the legacy stack (old lower + untouched old upper) back at the
        worktree path.  Decided on the frozen new upper: the new mount is
        detached and its daemon gone before the new upper is compared with its
        state at the import; a change refuses (the new stack is mounted again)
        unless DISCARD_NEW.  The new upper is kept beside the uppers, never
        deleted.  Journaled; `worktree recover NAME` finishes or abandons it."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed':
                raise WtError(f'{name}: no committed import to undo (phase {j and j["phase"]})')
            if j.get('confirmed'):
                raise WtError(f'{name}: the import was confirmed; the old layers may be gone')
            wt = j['worktree']
            dev = self.mount_of(wt)
            held = self.in_use(wt, self.upper_dir(name), dev)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            j['unimport_discard_new'] = discard_new
            self.phase(j, 'unimporting')
            self.detach_for_delete(wt, self.upper_dir(name), dev, timeout=detach_timeout)
            self.phase(j, 'unimport-frozen')
            return self.unimport_finish(j)
        finally:
            self.name_unlock(lock)

    def unimport_finish(self, j):
        wt, name, upper_dir = j['worktree'], j['name'], self.upper_dir(j['name'])
        if j['phase'] == 'unimport-mounting':
            # Decided before a crash: the new upper may already be moved
            # aside (unimport-kept), so it is not compared again.
            changed = j.get('unimport_changed') or []
        else:
            changed = self.new_upper_changed(j)
        if changed and not j.get('unimport_discard_new'):
            # Keep the agent's work: the new stack goes back.
            self.clear_mountpoint(j, wt, into_upper=os.path.join(upper_dir, 'upper'))
            self.mount(wt, j['lowers'], upper_dir)
            self.phase(j, 'committed')
            raise WtError(f'{wt} changed since the import ({len(changed)} entries of its upper, e.g. {changed[:3]}); '
                          'the new stack is mounted again; commit and push them, or pass --discard-new')
        j['unimport_changed'] = changed
        self.phase(j, 'unimport-mounting')
        if not self.serving(wt, os.path.dirname(j['old_upper'])):
            if self.mount_state(wt) != 'absent':
                self.detach_and_wait(wt)
            self.clear_mountpoint(j, wt)
            self.mount_legacy(j, wt)
        imported = os.path.join(os.path.dirname(j['old_upper']), 'meta.imported.json')
        if os.path.exists(imported):
            os.rename(imported, os.path.join(os.path.dirname(j['old_upper']), 'meta.json'))
        held = self.upper_busy(upper_dir)  # recover reaches here too (finding 3)
        if held:
            raise Refusal(f'{upper_dir} is in use by {", ".join(held)}; it stays in place; run `worktree recover {name}` '
                          'once they are gone')
        if os.path.isdir(upper_dir):
            kept = f'{upper_dir}.unimported-{datetime.datetime.now():%Y%m%d-%H%M%S}'
            j['new_upper_kept'] = kept
            write_json(self.journal_path(name), j)
            os.rename(upper_dir, kept)
        kill_at('unimport-kept')
        self.svc('unregister', name=name)
        self.phase(j, 'unimported')
        self.audit('unimport', name=name, discard_new=j.get('unimport_discard_new'), changed=len(changed),
                   new_upper_kept=j.get('new_upper_kept'))
        self.drop_import_staging(name)  # B6 (slice b6-import): the import ended
        return f'{wt}: legacy stack back ({self.state_of(wt)}); the new upper is kept in {j.get("new_upper_kept")}'

    def recover_unimport(self, j):
        """An unimport interrupted at any step: abandoned while the new stack
        still serves the path, finished once it is frozen."""
        wt, upper_dir = j['worktree'], self.upper_dir(j['name'])
        phase = j['phase']
        if phase == 'unimporting':
            if self.serving(wt, upper_dir):
                self.phase(j, 'committed')
                return f'unimport abandoned (was unimporting); the new stack still serves {wt}'
            alive = [p for p in self.legacy_daemons({'old_upper': os.path.join(upper_dir, 'upper')})]
            if alive:
                raise Refusal(f'{wt} is {self.state_of(wt)}; the new daemon {alive} still serves copies elsewhere; '
                              'run recover again once it is gone')
            self.phase(j, 'unimport-frozen')
        return 'unimport finished: ' + self.unimport_finish(j)

    def verify_import(self, j):
        """Problems of a committed import as it is now (empty: confirmable)."""
        name, wt = j['name'], j['worktree']
        problems = []
        if not self.serving(wt, self.upper_dir(name)):
            problems.append(f'{wt} is not served by the new stack ({self.state_of(wt)})')
        rec = self.status(name)
        if rec['health'] != 'ok':
            problems.append(f'health {rec["health"]}')
        if name not in {e['name'] for e in self.svc('list') if e['uid'] == os.getuid()}:
            problems.append('not registered with the service')
        return problems

    def confirm(self, name):
        """The operator accepts an import after it is verified again: unimport
        is no longer offered, and the old upper may be deleted."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed':
                raise WtError(f'{name}: no committed import to confirm (phase {j and j["phase"]})')
            problems = self.verify_import(j)
            if problems:
                raise WtError(f'{name}: not confirmed: {"; ".join(problems)}')
            j['confirmed'] = datetime.datetime.now().isoformat(timespec='seconds')
            write_json(self.journal_path(name), j)
            self.audit('import-confirm', name=name)
            return (f'{name}: import confirmed; the old upper {os.path.dirname(j["old_upper"])} and the kept old '
                    f'lower {j.get("old_lower_kept")} may be deleted')
        finally:
            self.name_unlock(lock)

    def reclaim(self, name):
        """Delete what a CONFIRMED import keeps for unimport: the old upper and
        the hard-linked copy of the old lower.  Refused for any import not
        confirmed (unimport still needs them)."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed' or not j.get('confirmed'):
                raise WtError(f'{name}: the import is not confirmed (phase {j and j["phase"]}); '
                              '`worktree import PATH --confirm` first')
            gone = []
            if not j.get('reclaiming'):
                # R4: recorded first; settle reruns a reclaim a crash cut short.
                j['reclaiming'] = datetime.datetime.now().isoformat(timespec='seconds')
                write_json(self.journal_path(name), j)
            kill_at('reclaim-marked')
            for d in (os.path.dirname(j['old_upper']), j.get('old_lower_kept')):
                if d and os.path.isdir(d):
                    for dirpath, dirnames, _ in os.walk(d):  # overlay work dirs can be 000
                        for n in dirnames:
                            try:
                                os.chmod(os.path.join(dirpath, n), 0o700)
                            except OSError:
                                pass
                    shutil.rmtree(d)
                    gone.append(d)
                    kill_at('reclaim-partial')
            j['reclaimed'] = datetime.datetime.now().isoformat(timespec='seconds')
            write_json(self.journal_path(name), j)
            self.audit('reclaim', name=name, removed=gone)
            self.drop_import_staging(name)  # B6 (slice b6-import): nothing of the import is needed any more
            return f'{name}: removed {gone}'
        finally:
            self.name_unlock(lock)

    @staticmethod
    def import_needed(j, live):
        """True while the import journal J (None: none written) still needs its
        directory uppers/<name>.import: the import or unimport is unfinished,
        or it is committed, its name has a worktree (LIVE) and it is not yet
        reclaimed (unimport, confirm and reclaim read the journal and the kept
        old lower).  Rolled back, unimported, reclaimed, or committed with its
        worktree removed: nothing reads it again."""
        if j is None:
            return False
        if j['phase'] in ('rolled-back', 'unimported'):
            return False
        if j['phase'] == 'committed':
            if j.get('reclaiming') and not j.get('reclaimed'):
                return True  # settle reruns the reclaim from this record
            return not j.get('reclaimed') and j['name'] in live
        return True

    def fuse_serving(self, path):
        """pids of fuse-overlayfs processes whose command line names PATH."""
        needle = os.fsencode(path)
        out = []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
            except OSError:
                continue
            if b'fuse-overlayfs' in cmd.split(b'\0')[0] and needle in cmd:
                out.append(int(pid))
        return out

    def drop_import_staging(self, name):
        """B6 (slice b6-import): remove uppers/<name>.import once the import
        ended (rolled back, unimported, reclaimed, or its worktree removed).
        Kept while a legacy daemon still serves the kept old lower from it
        (mount_legacy mounts the copy when the original lower is incomplete);
        sweep_uppers retries every pass.  Returns the removed path or None."""
        staging = self.upper_dir(name) + '.import'
        if not os.path.isdir(staging):
            return None
        kept = os.path.join(staging, 'old-lower')
        if os.path.isdir(kept) and self.fuse_serving(kept):
            return None
        for dirpath, dirnames, _ in os.walk(staging):  # a copied lower can hold 000 directories
            for n in dirnames:
                try:
                    os.chmod(os.path.join(dirpath, n), 0o700)
                except OSError:
                    pass
        shutil.rmtree(staging)
        self.audit('import-staging-dropped', name=name)
        return staging

    ASIDE_RE = re.compile(r'^(?P<name>.+)\.(?P<kind>stray|unimported)-(?P<stamp>\d{8}-\d{6})$')

    def sweep_import_leftovers(self, entries, live):
        """B6 (slice b6-import), from sweep_uppers (every reaper and watcher
        pass), each under the name's lock taken without waiting:
          <name>.import          whose import ended (import_needed false), or
                                 with no journal and unchanged for TEMP_AGE_SECONDS
                                 (an import killed before its first phase);
          <name>.stray-<stamp>   entries moved off a bare mountpoint, and
          <name>.unimported-<stamp>  the new upper an unimport set aside:
                                 kept discard_hours (the parked-discard bound;
                                 0 keeps them) from the time in their name."""
        done = []
        hours = self.discard_hours()
        for e in sorted(entries):
            full = os.path.join(self.uppers, e)
            m = self.ASIDE_RE.match(e)
            if e.endswith('.import') and not e.startswith('.'):
                name, why = e[:-len('.import')], None
            elif m:
                name, why = m.group('name'), None
            else:
                continue
            if not os.path.isdir(full):
                continue
            try:
                self.name_lock(name, 0)
            except WtError:
                continue  # an operation on the name is running (Refusal), or a name the rules refuse
            try:
                if m is None:
                    try:
                        j = self.journal(name)
                    except (OSError, ValueError):
                        continue
                    if j is None and time.time() - os.lstat(full).st_mtime < TEMP_AGE_SECONDS:
                        continue
                    if self.import_needed(j, live):
                        continue
                    if self.drop_import_staging(name):
                        why = 'import staging of an import that ended (or never wrote its journal)'
                else:
                    try:
                        stamp = datetime.datetime.strptime(m.group('stamp'), '%Y%m%d-%H%M%S').timestamp()
                    except ValueError:
                        continue
                    if not hours or time.time() < stamp + hours * 3600:
                        continue
                    for dirpath, dirnames, _ in os.walk(full):  # overlay work dirs can be 000
                        for n in dirnames:
                            try:
                                os.chmod(os.path.join(dirpath, n), 0o700)
                            except OSError:
                                pass
                    shutil.rmtree(full)
                    why = f'{m.group("kind")} aside older than discard_hours ({hours})'
            finally:
                self.name_unlock(name)
            if why:
                done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': why})
        return done

    def park_unrecoverable_uppers(self, entries):
        """B6 (slice lists4, review signed-lists3 round 4 finding B), from
        sweep_uppers (every reaper and watcher pass): an upper whose meta.json
        names it but which Client.recover cannot bring back -- no git
        registration of its worktree path, no engine state (gitinfo), no
        operation journal (<name>.<op>.json of SETTLED_OPS) and no import
        directory -- is a leak recover refuses ("no git registration ... and
        no engine state").  Once neither the upper directory nor its
        meta.json changed for discard_hours (0 keeps it) and its worktree path
        is not mounted, it is parked as <name>.orphan-<stamp>-<pid>, so the
        orphan rule applies: listed by `worktree ls`, restorable with
        `undelete --orphan`, deleted only by the owner's orphan-discard.
        A service registration of the name is dropped first; killed between
        the two steps, the next pass finds the same leak and parks it."""
        done = []
        hours = self.discard_hours()
        if not hours:
            return done
        for name in sorted(entries):
            upper = os.path.join(self.uppers, name)
            if name.startswith('.') or not NAME_RE.fullmatch(name) or any(p in name for p in RESERVED_NAME_PARTS) \
                    or not os.path.isdir(upper):
                continue
            try:
                m = self.meta(name)
            except (OSError, ValueError):
                continue
            if not m or m.get('name') != name or m.get('repo', self.repo) != self.repo:
                continue  # another repository's worktree is judged by its own pass
            if os.path.lexists(upper + '.import') or any(
                    os.path.exists(self.op_journal(name, op)) for op in self.SETTLED_OPS):
                continue
            try:
                age = time.time() - max(os.lstat(upper).st_mtime, os.lstat(os.path.join(upper, 'meta.json')).st_mtime)
            except OSError:
                continue
            if age < hours * 3600:
                continue
            try:
                self.name_lock(name, 0)
            except WtError:
                continue
            try:
                if self.meta(name) is None:
                    continue
                wt = self.wt_path(name)
                if self.mount_state(wt) != 'absent' or self.registration(wt)[0] is not None or self.engine_info(name):
                    continue  # recover can handle it
                if any(e.get('name') == name and e.get('uid') == os.getuid() for e in self.svc('list')):
                    self.svc('unregister', name=name)
                orphan = os.path.join(self.uppers, f'{name}.orphan-{datetime.datetime.now():%Y%m%d-%H%M%S}-{os.getpid()}')
                os.rename(upper, orphan)
                done.append({'name': name, 'action': 'sweep', 'parked': orphan,
                             'why': f'upper with meta.json but no git registration, engine state or journal, '
                                    f'unchanged for discard_hours ({hours:g}); recover cannot bring it back'})
                self.audit('unrecoverable-parked', **done[-1])
            finally:
                self.name_unlock(name)
        return done

    def import_names(self):
        if not os.path.isdir(self.uppers):
            return []
        return sorted(e[:-len('.import')] for e in os.listdir(self.uppers) if e.endswith('.import'))

    def import_(self, path, all_, legacy_cfg, forced_base, dry_run, jobs, published, detach_timeout=300):
        legacy = Legacy(legacy_cfg)
        self.legacy_root = legacy.worktree_root
        if self.standalone:
            # Dry run without a service: plan against a ref of the wt repository.
            env = None
            self.repo = legacy.repo
            tip = self.git('rev-parse', '--verify', f'{published}^{{commit}}').strip()
        else:
            if os.path.realpath(self.repo) != os.path.realpath(legacy.repo):
                raise WtError(f'the wt config manages {legacy.repo}, not {self.repo}; run from that repository')
            env = self.canonical_env()
            tip = self.info['published']
        if all_:
            wts = [legacy.path(n) for n in legacy.names()]
        else:
            wts = [os.path.abspath(path)]
        heads, results = {}, []
        for w in wts:
            if self.mount_state(w) != 'mounted':
                results.append({'worktree': w, 'verify': 'failed', 'error': f'{w} is not mounted'})
                continue
            try:
                heads[w] = self.git('rev-parse', 'HEAD', cwd=w).strip()
            except WtError as e:
                results.append({'worktree': w, 'verify': 'failed', 'error': str(e)})
        base = self.git('rev-parse', '--verify', f'{forced_base}^{{commit}}', env=env).strip() if forced_base else None
        plan, capacity = self.plan(heads, tip, env, base, legacy)
        print(json.dumps({'worktrees': len(wts), 'published': tip, 'dry_run': dry_run, **capacity}), flush=True)
        if capacity['shortfall_bytes'] > 0:
            raise Refusal(f'the plan needs {capacity["need_bytes"]} bytes ({capacity["lower_bytes"]} of new lower '
                          f'layers, {capacity["upper_bytes"]} of uppers and layer files) but {capacity["free_bytes"]} '
                          f'are free: short by {capacity["shortfall_bytes"]} bytes')
        if not dry_run:
            # Bases newest first: each older one then gets a reverse delta from
            # the chain after it instead of a new flat export.
            for b in capacity['bases_in_order']:
                self.svc('ensure', base=b)

        def one(w):
            try:
                return {**plan[w], **self.import_one(legacy, w, plan[w]['base'], env, dry_run, detach_timeout),
                        **({'verify': 'planned'} if dry_run else {})}
            except WtError as e:
                return {'worktree': w, 'base': plan[w]['base'], 'verify': 'failed', 'error': str(e)}
        with concurrent.futures.ThreadPoolExecutor(max(1, jobs)) as pool:
            results = list(pool.map(one, list(heads))) + results
        for rec in results:
            print(json.dumps(rec, sort_keys=True), flush=True)
        bases = sorted({r['base'] for r in results if r.get('base')})
        print(json.dumps({'total': len(results), 'failed': sum(r['verify'] == 'failed' for r in results),
                          'restaged': sum(1 for r in results if r.get('restaged')),
                          'stray': sum(len(r.get('stray') or []) for r in results),
                          'bases': len(bases),
                          'est_layer_bytes_total': sum(r.get('est_layer_bytes', 0) for r in results),
                          'layer_file_bytes_total': sum(r.get('layer_file_bytes', 0) for r in results)}),
              flush=True)
        return [r for r in results if r['verify'] == 'failed']

    def verify(self):
        bad = 0
        for rec in self.svc('verify'):
            print(json.dumps(rec, sort_keys=True))
        for n in self.names():
            rec = self.status(n)
            if rec['health'] != 'ok':
                bad += 1
                print(f'{n}: {rec["health"]}')
        return bad


def fuse_leftovers(mountpoint):
    """pids of the processes that can still unmount MOUNTPOINT by path: a
    fuse-overlayfs daemon whose mount is gone but which has not exited, and
    a fusermount it runs (detach_and_wait: a daemon unmounts its mountpoint
    BY PATH when it exits, tearing down a new mount made there meanwhile)."""
    want = os.path.realpath(mountpoint).encode()
    found = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')
        except OSError:
            continue
        name = os.path.basename(cmd[0]).decode(errors='replace')
        if (name.startswith('fuse-overlayfs') or name.startswith('fusermount')) and \
                any(a and os.path.realpath(a) == want for a in cmd[1:] if a.startswith(b'/')):
            found.append(int(pid))
    return found


def wait_fuse_leftovers(mountpoint, timeout=30):
    """Wait on the pidfds of fuse_leftovers(MOUNTPOINT); refuse naming them
    when they outlive TIMEOUT seconds."""
    deadline = time.monotonic() + timeout
    for pid in fuse_leftovers(mountpoint):
        try:
            fd = os.pidfd_open(pid)
        except OSError:
            continue  # gone already
        try:
            if not select.select([fd], [], [], max(0.0, deadline - time.monotonic()))[0]:
                raise WtError(f'mounting {mountpoint}: pid {pid} ({open(f"/proc/{pid}/comm").read().strip()}) '
                              f'of the previous mount there has not exited in {timeout} s; it would unmount the new '
                              'mount by path when it does')
        finally:
            os.close(fd)


def fuse_mounted(mountpoint):
    """Whether MOUNTPOINT is the mount point of a fuse-overlayfs mount in
    this mount namespace (mountinfo: the source after ' - ' fstype)."""
    want = os.path.realpath(mountpoint)
    with open('/proc/self/mountinfo') as f:
        for line in f:
            fields = line.split()
            if re.sub(r'\\([0-7]{3})', lambda m: chr(int(m.group(1), 8)), fields[4]) == want:
                post = line.split(' - ', 1)[1].split()
                if post[0].startswith('fuse') and post[1] == 'fuse-overlayfs':
                    return True
    return False
def selftest_key(exe, st):
    """The key of the self-test marker of binary EXE (its path, size, mtime)."""
    return hashlib.sha1(f'{exe}:{st.st_size}:{st.st_mtime_ns}'.encode()).hexdigest()[:16]


def rotate_log(fd, path, cap):
    """B6: a log every writer opens per record (audit.jsonl) moves to PATH.1
    (one generation) once it reaches CAP. The caller holds FD's flock; the
    rename is done only while FD is still the file at PATH, so two writers
    never rotate twice (the second would replace .1 with a nearly empty
    file). Returns True when it rotated (the caller reopens PATH)."""
    st = os.fstat(fd)
    if st.st_size < cap:
        return False
    try:
        if os.stat(path).st_ino != st.st_ino:
            return True  # rotated by another writer meanwhile: reopen
    except FileNotFoundError:
        return True
    os.replace(path, path + '.1')
    return True


TEMP_AGE_SECONDS = 60
TEMP_RE = re.compile(r'\.tmp-\d+$')


def stale_temps(dirs, age=TEMP_AGE_SECONDS, now=None):
    """Temporaries of write_json/write_json_text (<file>.tmp-<pid>, a plain
    file) in DIRS not modified for AGE seconds: a live writer renames its
    temporary within milliseconds, so one this old was left by a killed writer
    (its file is the old version or absent). Pids are no identity across the
    requests' PID namespaces, hence the age (as journal.go:sweepAtomicTemps)."""
    now = time.time() if now is None else now
    out = []
    for d in dirs:
        try:
            names = os.listdir(d)
        except OSError:
            continue
        for n in names:
            full = os.path.join(d, n)
            if not TEMP_RE.search(n):
                continue
            try:
                st = os.lstat(full)
            except FileNotFoundError:
                continue
            if stat.S_ISREG(st.st_mode) and now - st.st_mtime >= age:
                out.append(full)
    return sorted(out)


def cap_log(path, cap):
    """B6: a log a live process appends to (O_APPEND: fuse.log) kept within
    CAP: past it, its last CAP/2 bytes go to PATH.1 and PATH is truncated;
    the writer goes on at the new end. Lines written between the copy and
    the truncation are lost (one copy's window)."""
    try:
        size = os.stat(path).st_size
    except FileNotFoundError:
        return False
    if size <= cap:
        return False
    with open(path, 'rb') as src:
        src.seek(max(0, size - cap // 2))
        tail = src.read(cap // 2)
    # The temporary is named as write_json's (<file>.tmp-<pid>), so a kill
    # between the write and the rename leaves a file Client.sweep_uppers'
    # stale_temps (TEMP_RE) removes; a `.1.tmp` name matched no sweep.
    tmp = f'{path}.1.tmp-{os.getpid()}'
    with open(tmp, 'wb') as dst:
        dst.write(tail)
    os.replace(tmp, path + '.1')
    os.truncate(path, 0)
    return True


def run_fuse(exe, lowers, upper, work, mountpoint, log_path, squash=False, threads=None, protect=None, trash=None,
             trash_max=None, lockfile=None, git_refs=None, max_upper=None):
    """Start a fuse-overlayfs daemon whose stdout/stderr go to LOG_PATH.

    Never pipes: the daemon outlives this call, and a pipe whose reader is gone
    makes its next diagnostic raise SIGPIPE and kill it -- the mount turns into
    a dead endpoint (measured 23:30 with fuse-overlayfs 1.18 started under
    capture_output).  LOWERS top first.  SQUASH shows every owner as the
    caller: the service owns the lowers, and over a service-owned 0644 lower
    every write fails with EACCES otherwise (measured 2026-12-04 22:22)."""
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    cap_log(log_path, FUSE_LOG_MAX_BYTES)
    opts = f'lowerdir={":".join(lowers)}'
    if upper:
        opts += f',upperdir={upper},workdir={work}'
    if threads:
        opts += f',threads={threads}'
    if protect:
        # Every fork mount (protect marks one): a lower regular file is shown
        # as a file of its own (st_nlink 1, its own st_ino), so the blob
        # store's shared inodes are invisible to cp -a, tar and rsync -H.
        opts += ',protect=' + ':'.join(protect) + ',private_lower_links'
    if trash:
        opts += f',trash={trash}'
    if trash_max:
        opts += f',trash_max={trash_max}'
    if lockfile:
        opts += f',lockfile={lockfile}'
    if git_refs:
        # ':'-separated: a comma ends a mount option.
        bad = [ref for ref in git_refs if not re.fullmatch(r'[A-Za-z0-9._/@{}^~-]+', ref) or ref.startswith('-')]
        if bad:
            raise WtError(f'refs {bad} cannot be passed in git_refs= (a mount option)')
        opts += ',git_refs=' + ':'.join(git_refs)
    if max_upper:
        opts += f',max_upper_bytes={max_upper}'
    if squash:
        opts += f',squash_to_uid={os.getuid()},squash_to_gid={os.getgid()}'
    # A 0 exit is not a mount (review of slice-uppercap, U-4): a remount right
    # after the previous daemon of the same mountpoint was unmounted lost the
    # new mount 27 of 30 times; that daemon (or its fusermount) unmounts the
    # path when it exits.  So: wait until no such process is left, mount,
    # verify the mount in mountinfo, and mount again with backoff if absent.
    if not fuse_mounted(mountpoint):
        wait_fuse_leftovers(mountpoint)
    for attempt in range(6):
        with open(log_path, 'ab') as log:
            start = log.tell()
            p = subprocess.run([exe, '-o', opts, mountpoint], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        if p.returncode or fuse_mounted(mountpoint):
            break
        with open(log_path, 'a') as log:
            log.write(f'run_fuse: {exe} exited 0 but {mountpoint} is not a fuse-overlayfs mount (attempt {attempt + 1}); '
                      'mounting again\n')
        time.sleep(0.05 * 2 ** attempt)
        wait_fuse_leftovers(mountpoint)
    else:
        raise WtError(f'{exe} on {mountpoint} exited 0 six times but no fuse-overlayfs mount appeared there; see {log_path}')
    if p.returncode:
        with open(log_path, 'rb') as log:
            log.seek(start)
            tail = log.read().decode(errors='replace').strip()
        if 'too many FUSE filesystems mounted' in tail:
            # The host's limit (gpt P3), not this worktree: name it and how
            # far it is reached; the caller may retry once mounts are gone.
            limit = 1000
            if os.path.exists('/etc/fuse.conf'):
                for line in open('/etc/fuse.conf'):
                    if line.split('#')[0].strip().startswith('mount_max'):
                        limit = int(line.split('=')[1])
            now = sum(1 for line in open('/proc/mounts') if line.split()[2].startswith('fuse'))
            raise Refusal(f'mounting {mountpoint}: the host allows {limit} FUSE mounts (mount_max in /etc/fuse.conf) '
                          f'and {now} are mounted; remove unused worktrees (worktree reap) or raise mount_max')
        raise WtError(f'{exe} on {mountpoint} failed ({p.returncode}): {tail}')


def test_barrier(name, phase):
    """Test hook (WT_TEST_REAP_BARRIER=DIR): announce DIR/NAME.PHASE.reached
    and wait for DIR/NAME.PHASE.release."""
    barrier = os.environ.get('WT_TEST_REAP_BARRIER')
    if not barrier:
        return
    with open(os.path.join(barrier, f'{name}.{phase}.reached'), 'w') as f:
        f.write(f'{os.getpid()}\n')  # the test may SIGKILL exactly this process
    while not os.path.exists(os.path.join(barrier, f'{name}.{phase}.release')):
        time.sleep(0.05)


def write_json_text(path, text):
    """Replace PATH atomically with TEXT. A writer killed between its write
    and its rename leaves <path>.tmp-<pid>; the next write of PATH (a rerun of
    `worktree reaper install`) removes those of processes that are gone (R4,
    slice r4-none)."""
    drop_dead_temps(path)
    tmp = f'{path}.tmp-{os.getpid()}'
    with open(tmp, 'w') as f:
        f.write(text)
    os.rename(tmp, path)


def drop_dead_temps(path):
    """Remove <path>.tmp-<pid> files whose writer PID no longer runs (a pid
    reused by a live process keeps its file: the safe side)."""
    for tmp in glob.glob(glob.escape(path) + '.tmp-*'):
        pid = tmp[len(path) + len('.tmp-'):]
        if pid.isdigit() and int(pid) != os.getpid() and proc_start(int(pid)) is None:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass


def file_bytes(path):
    """Apparent bytes (st_size) of the files below PATH: the unit of the
    mount's trash accounting."""
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            try:
                total += os.lstat(os.path.join(dirpath, fn)).st_size
            except OSError:
                pass
    return total


# fuse-overlayfs fork, src/quota.rs: INODE_COST, PAGE and the measure below.
INODE_COST = 1024
PAGE = 4096
# worktree.max_upper_bytes when the project file has none (see upper_cap).
DEFAULT_MAX_UPPER_BYTES = 2 << 30


def trash_full_hint(name, ev):
    """What a removal refused because the trash was full (the fork's
    trash.log record EV) says to its owner: the bound, what fills it, and
    the way out (nothing is evicted automatically)."""
    return (f'removing {ev.get("refused")} ({ev.get("bytes")} bytes) was refused (ENOSPC): the trash of {name} is '
            f'{ev.get("short_by")} bytes short of trash_max {ev.get("trash_max")}; it holds precious '
            f'{ev.get("precious")} and unclassified {ev.get("unclassified")} [entries, bytes], never evicted, and in git '
            f'{ev.get("in_git")}; run `worktree trash --empty {name}` (or `worktree undelete {name} PATH` first)')


def upper_charge(upper):
    """What the fork's max_upper_bytes counts below UPPER (quota.rs measure):
    per distinct inode its data charge (a regular file: its size rounded up
    to pages, or its allocation when larger; anything else: its allocation)
    + INODE_COST + its xattr name and value bytes."""
    total, seen = 0, set()
    for dirpath, dirnames, filenames in os.walk(upper):
        for fn in dirnames + filenames:
            p = os.path.join(dirpath, fn)
            try:
                st = os.lstat(p)
                if not stat.S_ISDIR(st.st_mode) and st.st_nlink > 1:
                    if (st.st_dev, st.st_ino) in seen:
                        continue
                    seen.add((st.st_dev, st.st_ino))
                data = st.st_blocks * 512
                if stat.S_ISREG(st.st_mode):
                    data = max(data, -(-st.st_size // PAGE) * PAGE)
                total += data + INODE_COST
                for x in os.listxattr(p, follow_symlinks=False):
                    total += len(x.encode()) + len(os.getxattr(p, x, follow_symlinks=False))
            except OSError:
                pass
    return total


def dir_bytes(path):
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            try:
                total += os.lstat(os.path.join(dirpath, fn)).st_blocks * 512
            except OSError:
                pass
    return total


def harden_git_for_reaper():
    """Every git the reaper pass runs (here and in its children) gets
    core.fsmonitor=false and core.hooksPath=/dev/null at command-line scope
    (GIT_CONFIG_COUNT), over anything the worktree's repository configures:
    no agent-configured fsmonitor or hook runs inside the pass (review
    RP-5)."""
    n = int(os.environ.get('GIT_CONFIG_COUNT') or 0)
    for key, value in (('core.fsmonitor', 'false'), ('core.hooksPath', '/dev/null')):
        os.environ[f'GIT_CONFIG_KEY_{n}'] = key
        os.environ[f'GIT_CONFIG_VALUE_{n}'] = value
        n += 1
    os.environ['GIT_CONFIG_COUNT'] = str(n)


def reap_all(args):
    """`worktree reap [--apply]` without a project: what the reaper timer
    runs (<name>-reap@<user>.timer, deploy/provision.sh), as the owner. For
    every project with a worktree section, every uppers directory the
    caller's registrations name (or the default one) gets reap_owner; then
    the service marks the caller's registrations seen (stale_registrations).
    One JSON line per worktree; exit 1 when any action failed."""
    bs = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
    ps = run_bs([bs, 'ps'], text=True)
    if ps.returncode:
        raise WtError(f'listing projects (`{bs} ps`) failed ({ps.returncode}): {ps.stderr.strip()}')
    projects = [l.split('\t')[0] for l in ps.stdout.splitlines()[1:] if l.strip() and '\tbroken' not in l]
    failed = 0
    for project in projects:
        ns = argparse.Namespace(**{**vars(args), 'project': project, 'repo': None, 'uppers': None, 'owner_pass': True})
        base = Client(ns)
        try:
            base.info
        except WtError:
            continue  # no worktree section (or the project is down): nothing of ours to reap
        mine = [e for e in base.svc('list') if e.get('uid') == os.getuid()]
        for uppers in sorted({e.get('uppers') or base.uppers for e in mine}):
            c = Client(argparse.Namespace(**{**vars(ns), 'uppers': uppers}))
            found, why = [], ''
            try:
                found = c.names() if os.path.isdir(uppers) else []
                entries = c.reap_owner(args.apply)
            except (WtError, OSError) as e:
                why = f'{type(e).__name__}: {e}'
                entries = [{'uppers': uppers, 'action': None, 'error': str(e)}]
            for entry in entries:
                failed += 'error' in entry
                print(json.dumps({'project': project, **entry}, sort_keys=True), flush=True)
            if not args.apply:
                continue
            # Information only (op_seen): what this pass found, or why it
            # did not finish; staleness is the daemon's own watch.
            try:
                if why:
                    base.svc('seen', uppers=uppers, failed=re.sub(r'[^ -~]', '?', why)[:512])
                else:
                    base.svc('seen', uppers=uppers, names=','.join(found))
            except WtError as e:
                failed += 1
                print(json.dumps({'project': project, 'uppers': uppers, 'action': None,
                                  'error': f'reporting the pass failed: {e}'}, sort_keys=True), flush=True)
    return 1 if failed else 0


def client_main(argv):
    ap = argparse.ArgumentParser(prog='build-snapshotter worktree', description=__doc__.split('\n')[0])
    ap.add_argument('--project')
    ap.add_argument('--repo')
    ap.add_argument('--uppers')
    ap.add_argument('--fuse', help="the fuse-overlayfs binary (default $OVERLAYFS_PIPELINE_FUSE, else the release's bin/fuse-overlayfs)")
    ap.add_argument('--allow-root', action='store_true', help='run as uid 0 (refused otherwise)')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('reclaim'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p = sub.add_parser('create'); p.add_argument('name'); p.add_argument('--base')
    p = sub.add_parser('remove'); p.add_argument('name'); p.add_argument('--discard', action='store_true')
    p.add_argument('--legacy-name', action='store_true',
                   help='accept a name an older client created that the name rules now refuse (audited)')
    p = sub.add_parser('ls'); p.add_argument('name', nargs='?')
    p = sub.add_parser('status'); p.add_argument('name', nargs='?')
    p = sub.add_parser('recover'); p.add_argument('name', nargs='?')
    p = sub.add_parser('restore'); p.add_argument('name')
    p.add_argument('--at', type=int, help='rebuild from this engine-copy entry (worktree status lists them) instead of the newest')
    p = sub.add_parser('gitstate', help='record the git state of NAME (or --all) as an engine state (its own timer)')
    p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p = sub.add_parser('remount'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p.add_argument('--rechain', action='store_true', help='move onto a chain over the newest base when the view stays the same')
    p = sub.add_parser('unimport'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p.add_argument('--discard-new', action='store_true')
    sub.add_parser('verify')
    p = sub.add_parser('reap'); p.add_argument('--apply', action='store_true')
    p.add_argument('--mounts-only', action='store_true', help='only remount gone or dead mounts (cheap; every 60 s)')
    p = sub.add_parser('undelete'); p.add_argument('name'); p.add_argument('paths', nargs='*')
    p.add_argument('--orphan', help='restore from this parked orphan (worktree ls) instead of the trash')
    p.add_argument('--version', type=int, default=1, help='restore the N-th newest kept version (default 1: the newest)')
    p.add_argument('--discarded', nargs='?', const='', default=None, metavar='TIMESTAMP',
                   help='re-create NAME from a parked discard: the one with TIMESTAMP (as worktree ls prints it), '
                        'default the newest')
    p = sub.add_parser('orphan-discard'); p.add_argument('orphan')
    p = sub.add_parser('adopt', help='convert worktree NAME into an agent folder of the service (folder adopt)')
    p.add_argument('name'); p.add_argument('--folder', help='folder id (default: NAME in lower case)')
    p.add_argument('--branch', action='append', default=[], help='a further branch the folder\'s repository gets (the '
                   'checked-out one always does); repeatable')
    p = sub.add_parser('shadow', help='store the non-ignored changes and index as refs/overlayfs-pipeline/shadow/UID/NAME')
    p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p = sub.add_parser('trash'); p.add_argument('name')
    p.add_argument('--empty', action='store_true', required=True,
                   help="delete every file kept in NAME's trash (audited; refused while the worktree is held)")
    p = sub.add_parser('reaper'); p.add_argument('what', choices=['install', 'print'])
    p.add_argument('--interval', default='15min')
    p.add_argument('--gitstate-interval', default='5min', help='engine git state sync period (default 5min)')
    p = sub.add_parser('import')
    p.add_argument('path', nargs='?')
    p.add_argument('--all', action='store_true')
    p.add_argument('--base')
    p.add_argument('--dry-run', action='store_true')
    p.add_argument('--jobs', type=int, default=8)
    p.add_argument('--wt-config', default=os.environ.get(
        'WT_CONFIG', os.path.expanduser('~/.config/overlay-worktree/config.json')))
    p.add_argument('--published', help='dry run without a project: plan against this ref of the wt repository')
    p.add_argument('--detach-timeout', type=float, default=300,
                   help='seconds to wait for the old daemon after the detach (default 300)')
    p.add_argument('--confirm', action='store_true',
                   help='accept committed imports (PATH or --all): unimport is no longer offered')
    args = ap.parse_args(argv)
    if args.cmd != 'import':
        args.published = None
    try:
        if args.cmd == 'import' and args.published is not None and not args.dry_run:
            raise WtError('--published is for --dry-run only (a real import needs the project)')
        if args.cmd == 'reap':
            harden_git_for_reaper()
        if args.cmd == 'reap' and not (args.project or os.environ.get('OVERLAYFS_PIPELINE_PROJECT')):
            return reap_all(args)
        c = Client(args)
        if c.project and args.cmd not in ('import',) and not c.owner_pass:
            try:
                c.report_lost_once()
            except (WtError, OSError) as e:
                print(f'worktree: reporting lost worktrees to the service failed: {e}', file=sys.stderr)
        if args.cmd == 'create':
            wt, base, chain = c.create(args.name, args.base)
            if getattr(c, 'recreated', None) is not None:
                print(f'recreated {args.name}; kept {len(c.recreated)} commits from the lost registration under '
                      f'refs/overlayfs-pipeline/lost/{args.name}/')
            print(f'worktree={wt} base={base} chain={chain["chain"]} depth={len(chain["layers"])}')
        elif args.cmd in ('remove', 'recover', 'ls') and getattr(args, 'name', None):
            # The directory name is an alias of NAME; the canonical NAME is
            # what is validated and acted on, and an unknown name's refusal
            # says which form was tried.
            alias = dir_name_alias(args.name, c.info['name'])
            n = check_name(alias) if alias is not None else args.name
            form = f'{args.name!r} as the directory name of worktree {n!r}' if alias is not None \
                else f'{args.name!r} as the worktree name'
            try:
                if args.cmd == 'ls' and n not in c.names():
                    raise WtError(f'no worktree {n}')
                if args.cmd == 'remove':
                    c.remove(n, args.discard, args.legacy_name)
                    print(f'removed {n}')
                elif args.cmd == 'recover':
                    print(f'{n}: {c.recover(n)}')
                else:
                    check_name(n)
                    print(json.dumps(c.status(n), sort_keys=True))
            except WtError as e:
                if str(e) == f'no worktree {n}':
                    raise WtError(f'no worktree {n} (tried {form})') from None
                raise
        elif args.cmd == 'remove':
            c.remove(args.name, args.discard, args.legacy_name)
            print(f'removed {args.name}')
        elif args.cmd in ('ls', 'status'):
            names = [args.name] if getattr(args, 'name', None) else c.names()
            ps = c.info.get('project_state') or {}
            if args.cmd == 'ls' and ps.get('state') not in (None, 'up'):
                # R7: the project's runtime (restoring, restoring-failed with
                # the seed's error, down (runtime missing), state unknown).
                print(json.dumps({'project': c.project, 'health': ps['state'], 'detail': ps.get('detail', ''),
                                  'since': ps.get('time', '')}, sort_keys=True))
            if args.cmd == 'ls':
                only = c.registered_only()
                for rec in only:
                    print(json.dumps(rec, sort_keys=True))
                shown = {r['name'] for r in only}
                unregistered = {e['name']: e['time'] for e in c.info.get('worktrees_lost') or []}
                for n, path, head, when in c.lost():
                    shown.add(n)
                    if any(r['name'] == n for r in only):
                        continue  # shown above, with its registration
                    health = f'lost ({unregistered[n]})' if n in unregistered else f'lost (store cleared at {when})'
                    print(json.dumps({'name': n, 'health': health, 'worktree': path, 'head': head,
                                      **({'registered': False, 'uid': os.getuid()} if n in unregistered else {}),
                                      'hint': f'its uncommitted work is lost; commits stay in the repository; '
                                              f'`worktree remove {n}` unregisters it (every commit only it records is kept as '
                                              f'{lost_ref_dir(n)}/<oid12>)'}, sort_keys=True))
                # Unregistered since (the owner's pass proved its upper gone):
                # listed once more from the service's list of lost worktrees.
                for e in c.info.get('worktrees_lost') or []:
                    if e['name'] not in shown and e['name'] not in names:
                        print(json.dumps({'name': e['name'], 'health': f'lost ({e["time"]})', 'registered': False,
                                          'uid': int(e['uid']) if str(e.get('uid', '')).isdigit() else e.get('uid'),
                                          'hint': 'its upper is gone and its registration ended; commits it alone recorded '
                                                  f'are kept as {lost_ref_dir(e["name"])}/<oid12> in its repository'},
                                         sort_keys=True))
                try:
                    stale = c.svc('stale')
                except WtError as e:
                    stale = []
                    print(f'worktree: listing stale registrations failed: {e}', file=sys.stderr)
                for e in stale:
                    print(json.dumps(e, sort_keys=True))  # stale-registration lines and owner-pass lines
                for o in c.orphans():
                    print(json.dumps({'name': o, 'health': 'orphaned-upper', 'path': os.path.join(c.uppers, o),
                                      'hint': f'work a reaper froze while the name was re-created: worktree undelete NAME --orphan {o} [PATH...] restores it; worktree orphan-discard {o} deletes it'},
                                     sort_keys=True))
                hours = c.discard_hours()
                for d in c.discarded():
                    age = (time.time() - d['parked_at']) / 3600
                    print(json.dumps({'name': d['entry'], 'worktree_name': d.get('name'), 'health': 'discarded',
                                      'timestamp': d['entry'][len(d.get('name') or '') + 1:],
                                      'path': d['path'], 'age_hours': round(age, 4), 'bytes': dir_bytes(d['path']),
                                      'expires_in_hours': round(hours - age, 4) if hours else None,
                                      'hint': f'worktree undelete {d.get("name")} --discarded '
                                              f'{d["entry"][len(d.get("name") or "") + 1:]} re-creates it (with its trash); '
                                              f'removed after worktree.discard_hours={hours:g} (0: kept)'}, sort_keys=True))
            bad = 0
            for n in names:
                rec = c.status(n)
                if ps.get('state') not in (None, 'up'):
                    rec['project_state'] = ps
                bad += rec['health'] not in ('ok', RESTORED)
                print(json.dumps(rec, sort_keys=True))
            return 1 if bad and args.cmd == 'status' else 0
        elif args.cmd == 'restore':
            print(json.dumps(c.restore(args.name, at=args.at), sort_keys=True))
        elif args.cmd == 'gitstate':
            if bool(args.all) == bool(args.name):
                raise WtError('gitstate takes either NAME or --all')
            failed = 0
            for n in (c.names() if args.all else [args.name]):
                try:
                    print(json.dumps(c.gitstate(n), sort_keys=True), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}, sort_keys=True), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'recover':
            for n in ([args.name] if args.name else sorted(set(c.names()) | set(c.import_names()))):
                print(f'{n}: {c.recover(n)}')
        elif args.cmd == 'remount':
            if bool(args.all) == bool(args.name):
                raise WtError('remount takes either NAME or --all')
            failed = 0
            for n in (c.names() if args.all else [args.name]):
                try:
                    print(json.dumps({'name': n, 'result': c.remount(n, args.rechain)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'reclaim':
            if bool(args.all) == bool(args.name):
                raise WtError('reclaim takes either NAME or --all')
            names = c.import_names() if args.all else [args.name]
            failed = 0
            for n in names:
                j = c.journal(n) or {}
                if args.all and (j.get('reclaimed') or j.get('phase') != 'committed' or not j.get('confirmed')):
                    # --all reclaims confirmed imports only: a failed import
                    # (rolled back or stuck in any phase), an unconfirmed or
                    # an unimported one keeps everything.
                    print(json.dumps({'name': n, 'skipped': 'reclaimed' if j.get('reclaimed') else
                                      f'not confirmed (phase {j.get("phase")})'}), flush=True)
                    continue
                try:
                    print(json.dumps({'name': n, 'result': c.reclaim(n)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'unimport':
            if bool(args.all) == bool(args.name):
                raise WtError('unimport takes either NAME or --all')
            names = [n for n in c.import_names() if (c.journal(n) or {}).get('phase') == 'committed'] \
                if args.all else [args.name]
            failed = 0
            for n in names:
                try:
                    print(json.dumps({'name': n, 'result': c.unimport(n, args.discard_new)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'undelete' and args.discarded is not None:
            if args.paths or args.orphan:
                raise WtError('undelete --discarded takes only NAME')
            print(f'worktree={c.undelete_discarded(args.name, args.discarded or None)}')
            return 0
        elif args.cmd == 'undelete':
            for rel in c.undelete(args.name, args.paths, orphan=args.orphan, version=args.version):
                print(rel)
            return 0
        elif args.cmd == 'shadow':
            if bool(args.all) == bool(args.name):
                raise WtError('shadow takes either NAME or --all')
            failed = 0
            for n in (c.names() if args.all else [args.name]):
                try:
                    print(json.dumps(c.shadow(n), sort_keys=True), flush=True)
                except (WtError, OSError) as e:  # one worktree never stops --all
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}, sort_keys=True), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'trash':
            print(json.dumps(c.empty_trash(args.name), sort_keys=True))
        elif args.cmd == 'adopt':
            print(json.dumps(c.adopt(args.name, args.folder, args.branch), sort_keys=True))
            return 0
        elif args.cmd == 'orphan-discard':
            c.discard_orphan(args.orphan)
            print(f'discarded {args.orphan}')
            return 0
        elif args.cmd == 'reap':
            failed = 0
            for entry in (c.reap_mounts(args.apply) if args.mounts_only else c.reap(args.apply)):
                failed += 'error' in entry
                print(json.dumps(entry, sort_keys=True), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'reaper' and args.what == 'install':
            # The reaper timer is a root-owned system unit per client user
            # (deploy/provision.sh); nothing to install. Kept as a no-op.
            print('worktree reaper install: nothing to install; the reaper timer is provisioned for every client user (deploy/provision.sh, <name>-reap@USER.timer)')
            return 0
        elif args.cmd == 'reaper':
            units = c.reaper_units(args.interval, gitstate_interval=args.gitstate_interval)
            if args.what == 'print':
                for unit, service, timer in units:
                    print(f'# {unit}.service\n{service}\n# {unit}.timer\n{timer}')
                return 0
            d = os.path.join(os.environ.get('XDG_CONFIG_HOME') or os.path.expanduser('~/.config'), 'systemd', 'user')
            os.makedirs(d, exist_ok=True)
            for unit, service, timer in units:
                for ext, text in (('service', service), ('timer', timer)):
                    write_json_text(os.path.join(d, f'{unit}.{ext}'), text)
                r = subprocess.run(['systemctl', '--user', 'enable', '--now', f'{unit}.timer'], capture_output=True, text=True)
                if r.returncode:
                    raise WtError(f'systemctl --user enable --now {unit}.timer failed: {r.stderr.strip()}')
                print(f'{unit}.timer enabled ({d})')
            return 0
        elif args.cmd == 'verify':
            return 1 if c.verify() else 0
        elif args.cmd == 'import':
            if bool(args.all) == bool(args.path):
                raise WtError('import takes either PATH or --all')
            if args.confirm:
                # Every name is verified again; any import not committed (or
                # failing verification) is reported and makes the exit 1.
                names = c.import_names() if args.all else [Legacy(args.wt_config).name_of(os.path.abspath(args.path))]
                failed = 0
                for n in names:
                    j = c.journal(n) or {}
                    if args.all and j.get('phase') in ('rolled-back', 'unimported') or j.get('confirmed'):
                        print(json.dumps({'name': n, 'phase': j.get('phase'), 'confirmed': j.get('confirmed')}))
                        continue
                    try:
                        print(json.dumps({'name': n, 'result': c.confirm(n)}), flush=True)
                    except WtError as e:
                        failed += 1
                        print(json.dumps({'name': n, 'phase': j.get('phase'), 'error': str(e)}), flush=True)
                print(json.dumps({'confirm_total': len(names), 'failed': failed}))
                return 1 if failed else 0
            failed = c.import_(args.path, args.all, args.wt_config, args.base, args.dry_run, args.jobs,
                               args.published, args.detach_timeout)
            return 1 if failed else 0
        return 0
    except Refusal as e:
        print(f'worktree: {e}', file=sys.stderr)
        return 75
    except WtError as e:
        print(f'worktree: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'service':
        sys.exit(service_main(sys.argv[2:]))
    if len(sys.argv) > 1 and sys.argv[1] == 'client':
        sys.exit(client_main(sys.argv[2:]))
    print('usage: worktree.py service OP ... | client CMD ...', file=sys.stderr)
    sys.exit(2)
