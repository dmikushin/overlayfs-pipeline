"""Who is USING a worktree mount, in any mount namespace (redteam-concurrency finding 3).

Primary, exact: the fork's lockfile=PATH (third_party/fuse-overlayfs). The daemon
holds flock(LOCK_EX) on PATH.alive for its whole life and an OFD write lock
(F_OFD_SETLK) on its own open file description of PATH.busy while it has at least
one open file or directory handle (an mmap keeps its handle until munmap). The
query is fcntl(F_OFD_GETLK) on PATH.busy: it never takes the lock, so it never
contends with the daemon (a flock attempt did: opens failed with EBUSY), and a
lock another process holds on the file of another kind (flock) is not seen.
Busy means: in use, by a process of any uid in any mount namespace, whether or
not its /proc is readable. A daemon that is not the current fork (it may be
215f9c2, which flocks PATH.busy) is also probed with a flock attempt (MODE 'any').
PATH lives in the service-owned store (worktree.py Chain.lockfile), not in the
agent-writable upper: an agent can neither delete nor replace it.

Secondary, always run: the /proc scan. It names the pids, and it sees what opens no
FUSE handle: a process whose cwd or root lies under the mount (as seen in that
process's own mount namespace) or that holds anything under the upper directory.
It cannot see another uid's processes (their cwd, fds and maps are unreadable).
A mount made without lockfile (a daemon older than the option, or a mount made
before it) is decided by the scan alone.

A namespace that merely holds an idle copy of the mount is not a user.
"""
import fcntl
import os
import struct
import time

__all__ = ['holders']


def _under(path, roots):
    if path.endswith(' (deleted)'):
        path = path[:-len(' (deleted)')]
    return any(path == r or path.startswith(r + '/') for r in roots)


def _mountpoints(text, wt, dev):
    """Mountpoints, in one namespace's mountinfo TEXT, of the file system
    mounted at WT (identified by st_dev DEV 'major:minor' when known)."""
    out = []
    for line in text.splitlines():
        f = line.split()
        if len(f) > 4 and (f[4] == wt or (dev is not None and f[2] == dev)):
            out.append(f[4])
    return out


def _held(path, op):
    """True when flock(OP|LOCK_NB) on PATH fails, False when it succeeds,
    None when PATH does not exist."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    except FileNotFoundError:
        return None
    try:
        fcntl.flock(fd, op | fcntl.LOCK_NB)
        return False
    except BlockingIOError:
        return True
    finally:
        os.close(fd)


# struct flock on Linux (x86_64 and aarch64): l_type, l_whence, l_start,
# l_len, l_pid (with padding).
_FLOCK = struct.Struct('@hhqqi4x')


def _ofd_locked(path):
    """True when some open file description holds a fcntl/OFD lock that
    conflicts with a write lock on PATH (F_OFD_GETLK: a query, never a lock);
    None when PATH does not exist."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    except FileNotFoundError:
        return None
    try:
        got = fcntl.fcntl(fd, fcntl.F_OFD_GETLK, _FLOCK.pack(fcntl.F_WRLCK, os.SEEK_SET, 0, 0, 0))
        return _FLOCK.unpack(got)[0] != fcntl.F_UNLCK
    finally:
        os.close(fd)


def _busy(lockfile, mode='ofd', settle=1.0):
    """True/False from LOCKFILE.busy while a daemon holds LOCKFILE.alive;
    None when no daemon serving with this lockfile is alive. MODE 'ofd'
    queries with F_OFD_GETLK only; 'any' (the daemon is not the current fork,
    maybe one that flocks PATH.busy) also tries flock: never a false free,
    at worst a false busy. A handle
    closed just now is released asynchronously (FUSE_RELEASE follows close),
    so a held lock is probed again for up to SETTLE seconds before it counts."""
    if not lockfile or not _held(lockfile + '.alive', fcntl.LOCK_SH):
        return None
    deadline = time.monotonic() + settle
    while True:
        busy = _ofd_locked(lockfile + '.busy')
        if mode == 'any' and busy is False:
            busy = _held(lockfile + '.busy', fcntl.LOCK_EX)
        if busy is None:
            return None
        if not busy or time.monotonic() >= deadline:
            return busy
        time.sleep(0.05)


def holders(wt, upper_dir, dev=None, exclude=(), lockfile=None, mode='ofd'):
    """What uses the worktree mounted at WT (file system st_dev DEV,
    'major:minor', if known: then a copy at another path counts too) or holds
    anything under UPPER_DIR: 'pid:comm' strings from the /proc scan, plus,
    when the daemon's busy lock (LOCKFILE.busy) is held and the scan named
    nobody, one entry saying so. Pids in EXCLUDE (the worktree's FUSE daemon)
    and this process are skipped. Empty: nothing uses it."""
    skip = {int(p) for p in exclude if p} | {os.getpid()}
    own = os.readlink('/proc/self/ns/mnt')
    roots_of = {}  # mount namespace -> mountpoints of the worktree's file system there
    found = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        if int(pid) in skip:
            continue
        base = f'/proc/{pid}'
        try:
            ns = os.readlink(f'{base}/ns/mnt')
            if ns not in roots_of:
                with open(f'{base}/mountinfo') as f:
                    roots_of[ns] = _mountpoints(f.read(), wt, dev)
            roots = roots_of[ns] + ([wt] if ns == own else []) + ([upper_dir] if upper_dir else [])
            links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
            links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
            with open(f'{base}/maps') as f:
                links += [l.split(None, 5)[5].rstrip('\n') for l in f if len(l.split(None, 5)) == 6]
            comm = open(f'{base}/comm').read().strip()
        except (OSError, IndexError):
            continue  # gone, a kernel thread, or another uid's process
        # A process's root '/' is not "under" anything unless the root itself is.
        if any(_under(l, roots) for l in links if l != '/'):
            found.append(f'{pid}:{comm}' + ('' if ns == own else ' (another mount namespace)'))
    if not found and _busy(lockfile, mode):
        found.append(f'a process this scan cannot inspect (another uid, or not dumpable): the daemon holds '
                     f'{lockfile}.busy, so a file or directory of the mount is open or mapped')
    return found
