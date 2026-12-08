"""Who is USING a worktree, in any mount namespace (redteam-concurrency finding 3).

A process uses a worktree when its cwd, its root, one of its open file
descriptors or one of its memory-mapped files resolves under a mountpoint of
the worktree's file system AS SEEN IN THAT PROCESS'S OWN MOUNT NAMESPACE, or
under the worktree's upper directory. A namespace that merely holds an idle
copy of the mount (every namespace created while the mount existed, e.g. any
`unshare -m` or a PrivateTmp service) is not a user: once the FUSE daemon is
gone, such a copy cannot reach the upper.

Limits: a process of another uid is not inspectable (its cwd, fds and maps
are unreadable) and is not reported; paths are compared as the kernel prints
them, relative to the process's root.
"""
import os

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


def holders(wt, upper_dir, dev=None, exclude=()):
    """'pid:comm' of every process, in any mount namespace, using the worktree
    mounted at WT (file system st_dev DEV, 'major:minor', if known: then a
    copy at another path counts too) or holding anything under UPPER_DIR.
    Pids in EXCLUDE (the worktree's FUSE daemon) and this process are skipped."""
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
    return found
