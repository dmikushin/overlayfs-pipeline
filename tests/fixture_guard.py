#!/usr/bin/env python3
"""fixture_guard.py DIR -- the cleanup of a test fixture that survives the
death of the test process (SIGKILL included).

integration_test.py starts one per scenario in its own session, with stdin a
pipe whose write end only the test process holds. When that process ends, in
whatever way, the pipe reaches EOF and this guard unmounts everything mounted
under DIR (deepest first, lazily) and removes DIR. After a normal end the
test has already removed DIR and the guard has nothing to do.

Also importable: sweep(root_glob) removes fixture directories whose owner is
gone (see owner_alive), and cleanup(dir) is the removal itself.
"""
import glob
import json
import os
import shutil
import signal
import stat
import subprocess
import sys
import time


def mounts_under(d):
    d = os.path.realpath(d)
    with open('/proc/self/mountinfo') as f:
        points = [line.split()[4] for line in f]
    return sorted((p for p in points if p == d or p.startswith(d + '/')), key=len, reverse=True)


def cleanup(d):
    """Unmount everything under D, make it writable, remove it. Returns the
    number of mounts that had to be unmounted."""
    found = mounts_under(d)
    for p in found:
        subprocess.run(['fusermount3', '-u', '-z', p], capture_output=True)
        if p in mounts_under(d):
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


def start_time(pid):
    try:
        with open(f'/proc/{pid}/stat') as f:
            return f.read().rsplit(')', 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def owner_alive(d):
    """Whether fixture D still has a live owner: its .owner file names a
    process that exists with the same start time; without an owner file
    (a fixture of an older harness), whether any process refers to D (its
    command line, working directory or root), or D changed in the last hour."""
    try:
        with open(os.path.join(d, '.owner')) as f:
            owner = json.load(f)
        return start_time(owner['pid']) == owner['start']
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


def sweep(pattern):
    """Remove fixture directories matching PATTERN whose owner is gone.
    Returns (directories removed, mounts unmounted)."""
    dirs = mounts = 0
    for d in glob.glob(pattern):
        try:
            young = time.time() - os.lstat(d).st_mtime < 60  # .owner may not be written yet
        except OSError:
            continue
        if young or not os.path.isdir(d) or owner_alive(d):
            continue
        mounts += cleanup(d)
        dirs += 1
    return dirs, mounts


def main():
    d = sys.argv[1]
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    sys.stdin.buffer.read()  # EOF: the test process ended
    if os.path.isdir(d):
        cleanup(d)


if __name__ == '__main__':
    main()
