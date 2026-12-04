#!/usr/bin/env python3
"""Regression test: whiteouts for lower files removed via rename-over / unlink,
at the mount root and in a subdirectory, with one or several lower layers.

usage: regress.py /path/to/fuse-overlayfs
Mounts only under /dev/shm/fofix-*; unmounts with fusermount3 -u and removes them.
Exit 0 iff every case passes.
"""
import hashlib, itertools, os, shutil, subprocess, sys, tempfile

BIN = os.path.abspath(sys.argv[1])

# layouts: name -> (number of lowers, list of lower indices (0=top) holding the file)
LAYOUTS = {
    "one-lower": (1, [0]),
    "two-lowers-both": (2, [0, 1]),
    "two-lowers-bottom-only": (2, [1]),
}
WHERES = ["root", "subdir"]


def snapshot(d):
    out = {}
    for root, dirs, files in os.walk(d):
        for n in dirs + files:
            p = os.path.join(root, n)
            st = os.lstat(p)
            data = b""
            if os.path.isfile(p) and not os.path.islink(p):
                with open(p, "rb") as f:
                    data = f.read()
            out[os.path.relpath(p, d)] = (st.st_mode, hashlib.sha1(data).hexdigest())
    return out


def write(path, data, flags=os.O_CREAT | os.O_WRONLY | os.O_TRUNC):
    fd = os.open(path, flags, 0o644)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)


def op_rename_over_unlink(M, f):
    write(M + "/t", b"new")
    os.rename(M + "/t", f)
    os.unlink(f)


def op_rename_over_rename_away(M, f):
    write(M + "/t", b"new")
    os.rename(M + "/t", f)
    os.rename(f, M + "/away")


def op_plain_unlink(M, f):
    os.unlink(f)


def op_unlink_recreate_unlink(M, f):
    os.unlink(f)
    write(f, b"mid", os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.unlink(f)


OPS = {
    "unlink+recreate+unlink": op_unlink_recreate_unlink,
    "rename-over+unlink": op_rename_over_unlink,
    "rename-over+rename-away": op_rename_over_rename_away,
    "plain-unlink": op_plain_unlink,
}


def run_case(layout, where, opname):
    nlow, holders = LAYOUTS[layout]
    base = tempfile.mkdtemp(prefix="fofix-", dir="/dev/shm")
    lows = [os.path.join(base, f"l{i}") for i in range(nlow)]
    U, W, M = (os.path.join(base, x) for x in ("u", "w", "m"))
    for d in lows + [U, W, M]:
        os.makedirs(d)
    rel = "f" if where == "root" else "d/f"
    for i in holders:
        os.makedirs(os.path.dirname(os.path.join(lows[i], rel)), exist_ok=True)
        with open(os.path.join(lows[i], rel), "wb") as fh:
            fh.write(f"lower{i}".encode())
    before = [snapshot(l) for l in lows]
    errs = []
    mounted = False
    try:
        subprocess.run([BIN, "-o", f"lowerdir={':'.join(lows)},upperdir={U},workdir={W}", M],
                       check=True)
        mounted = True
        f = os.path.join(M, rel)
        if where == "subdir":
            os.listdir(M + "/d")
        else:
            os.listdir(M)
        try:
            OPS[opname](M, f)
        except OSError as e:
            errs.append(f"op raised {e!r}")
        if os.path.lexists(f):
            errs.append(f"lexists({rel}) is True after op")
        if os.path.basename(f) in os.listdir(os.path.dirname(f)):
            errs.append(f"{rel} listed in readdir after op")
        if opname == "rename-over+rename-away":
            try:
                with open(M + "/away", "rb") as fh:
                    if fh.read() != b"new":
                        errs.append("away has wrong content")
            except OSError as e:
                errs.append(f"away unreadable: {e!r}")
        try:
            write(f, b"again", os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            with open(f, "rb") as fh:
                if fh.read() != b"again":
                    errs.append("recreated file has wrong content")
        except OSError as e:
            errs.append(f"O_EXCL recreate failed: {e!r}")
    finally:
        if mounted:
            subprocess.run(["fusermount3", "-u", M], check=True)
    after = [snapshot(l) for l in lows]
    if before != after:
        errs.append("lower layer modified")
    shutil.rmtree(base)
    return errs


def main():
    total = passed = 0
    for layout, where, opname in itertools.product(LAYOUTS, WHERES, OPS):
        total += 1
        errs = run_case(layout, where, opname)
        name = f"{layout}/{where}/{opname}"
        if errs:
            print(f"FAIL {name}: " + "; ".join(errs))
        else:
            passed += 1
            print(f"PASS {name}")
    print(f"binary={BIN} total={total} passed={passed} failed={total - passed}")
    return 0 if passed == total else 1


if __name__ == "__main__":
    sys.exit(main())
