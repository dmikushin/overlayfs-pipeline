"""Service-side file operations on a folder's tree that never follow a link the client placed
(design/one-folder.md, ruling F1), and the overlay view of the lower chain as the upper sees it
(ruling F2).

Every operation names a ROOT the engine trusts (a folder's upper directory, a lower snapshot, the
folder's repository) and a slash-separated path REL below it. Each component of REL is opened
relative to its parent's descriptor with O_NOFOLLOW, so a symlink anywhere on the path is never
traversed: the operation raises Refused naming the path instead. The final component is acted on
through the parent's descriptor (dir_fd) and is never followed either.

The callers run while the folder's own mount is stopped, so nobody changes the upper between the
check and the act; the descriptor walk is what keeps a link already there from being followed.
"""
import errno
import os
import shutil
import stat

OPAQUE_XATTRS = ("trusted.overlay.opaque", "user.overlay.opaque", "user.fuseoverlayfs.opaque")
OPAQUE_SENTINEL = ".wh..wh..opq"
WH = ".wh."


class Refused(Exception):
    """A path an operation must touch holds a symlink (or another non-directory where a directory
    must be); the operation did nothing at or below it."""

    def __init__(self, root, rel, why):
        self.path = os.path.join(root, rel) if rel else root
        super().__init__("refused %s: %s" % (self.path, why))


def _parts(rel):
    parts = [c for c in rel.split("/") if c not in ("", ".")]
    if ".." in parts:
        raise ValueError("folder_safepath: '..' in %r" % rel)
    return parts


def lstat_at(dfd, name):
    try:
        return os.lstat(name, dir_fd=dfd)
    except FileNotFoundError:
        return None


def open_dir(root, rel, create=None):
    """A descriptor of the directory ROOT/REL, every component opened without following a symlink.
    CREATE(parent_fd, name, prefix) is called for a missing component and must create it (a
    directory); without it a missing component raises FileNotFoundError. Refused for a symlink or a
    non-directory on the path."""
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    done = []
    try:
        for c in _parts(rel):
            done.append(c)
            try:
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            except FileNotFoundError:
                if create is None:
                    raise
                create(fd, c, "/".join(done))
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            except OSError as e:
                if e.errno not in (errno.ELOOP, errno.ENOTDIR):
                    raise
                st = lstat_at(fd, c)
                kind = "a symlink" if st is not None and stat.S_ISLNK(st.st_mode) else "not a directory"
                raise Refused(root, "/".join(done), kind) from None
            os.close(fd)
            fd = nfd
    except BaseException:
        os.close(fd)
        raise
    return fd


def open_parent(root, rel, create=None):
    """(descriptor of ROOT/dirname(REL), basename(REL)) as open_dir."""
    parts = _parts(rel)
    if not parts:
        raise ValueError("folder_safepath: empty path")
    return open_dir(root, "/".join(parts[:-1]), create), parts[-1]


def lstat(root, rel):
    """lstat of ROOT/REL, or None when it (or a directory on the way) is absent. Refused for a
    symlink on the way."""
    try:
        fd, name = open_parent(root, rel)
    except FileNotFoundError:
        return None
    try:
        return lstat_at(fd, name)
    finally:
        os.close(fd)


def open_file(root, rel, flags=os.O_RDONLY, mode=0o644, create=None):
    """A descriptor of the file ROOT/REL opened with O_NOFOLLOW; Refused when it is a symlink."""
    fd, name = open_parent(root, rel, create)
    try:
        return os.open(name, flags | os.O_NOFOLLOW | os.O_CLOEXEC, mode, dir_fd=fd)
    except OSError as e:
        if e.errno == errno.ELOOP:
            raise Refused(root, rel, "a symlink") from None
        raise
    finally:
        os.close(fd)


def read_file(root, rel):
    """The bytes of the regular file ROOT/REL, every component opened without following a symlink;
    None when it is absent or not a regular file (a symlink at REL itself included: git keeps a
    link as its target string). Refused for a symlink on the way."""
    st_ = lstat(root, rel)
    if st_ is None or not stat.S_ISREG(st_.st_mode):
        return None
    fd = open_file(root, rel)
    with os.fdopen(fd, "rb") as f:
        return f.read()


def nosymfollow(mountpoint):
    """The argv prefix that runs a command in a private user and mount namespace in which MOUNTPOINT
    (a private view of a folder: the fork over upper:lowers) is bind-mounted onto itself read-only
    with MS_NOSYMFOLLOW, so the kernel resolves no symlink on it (ELOOP). An engine git run whose
    work tree is a view walks it by path, and the view of a mounted folder is live: a link the client
    places while the walk runs (a directory replaced by `ln -s /elsewhere`) would otherwise be
    followed between git's lstat and its open. Measured in slices/folder-final: `cat view/a/b.txt`
    through `a -> <outside>` printed the outside file, under this prefix it fails with ELOOP; the
    fork's mount needs no allow_other for it."""
    return ["/usr/bin/unshare", "--map-root-user", "--mount", "--", "/bin/sh", "-c",
            'mount --bind -o ro,nosymfollow "$0" "$0" && exec "$@"', mountpoint]


def remove(root, rel):
    """Remove ROOT/REL (a directory with everything below it, or any other entry; a symlink itself
    is removed, never followed). Absent = nothing to do."""
    try:
        fd, name = open_parent(root, rel)
    except FileNotFoundError:
        return
    try:
        st = lstat_at(fd, name)
        if st is None:
            return
        if stat.S_ISDIR(st.st_mode):
            shutil.rmtree(name, dir_fd=fd)  # fd-based: never follows a link below
        else:
            os.unlink(name, dir_fd=fd)
    finally:
        os.close(fd)


def utime(root, rel, times):
    fd, name = open_parent(root, rel)
    try:
        os.utime(name, times, dir_fd=fd, follow_symlinks=False)
    finally:
        os.close(fd)


def files_equal(fa, fb):
    """True when the open descriptors FA and FB have the same bytes."""
    while True:
        x, y = os.read(fa, 1 << 20), os.read(fb, 1 << 20)
        if x != y:
            return False
        if not x:
            return True


# ---- the overlay view (F2) -------------------------------------------------------------------

def is_whiteout_st(st_):
    return st_ is not None and stat.S_ISCHR(st_.st_mode) and st_.st_rdev == 0


def _whiteout_at(dfd, name):
    """NAME is whited out in the directory DFD (either format the fork reads)."""
    return is_whiteout_st(lstat_at(dfd, name)) or lstat_at(dfd, WH + name) is not None


def _opaque_fd(dfd):
    for x in OPAQUE_XATTRS:
        try:
            if os.getxattr(dfd, x)[:1] == b"y":
                return True
        except OSError:
            pass
    return lstat_at(dfd, OPAQUE_SENTINEL) is not None


def _layer_lookup(layer, parts):
    """What one layer says about PARTS: ('file', st) the entry there (not a whiteout);
    ('hidden', None) the layer hides it and every layer below (a whiteout, a non-directory or an
    opaque directory on the way, or a whiteout at the path); ('stop', None) a directory on the way
    is opaque: nothing below this layer shows, and this layer has nothing at the path;
    ('pass', None) the layer has nothing at the path and lets the lower layers show."""
    try:
        fd = os.open(layer, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    except FileNotFoundError:
        return "pass", None
    opaque = False
    try:
        for c in parts[:-1]:
            if _whiteout_at(fd, c):
                return "hidden", None
            st = lstat_at(fd, c)
            if st is None:
                return ("stop" if opaque else "pass"), None
            if not stat.S_ISDIR(st.st_mode):
                return "hidden", None  # a file or symlink here hides the lower directories
            nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            os.close(fd)
            fd = nfd
            opaque = opaque or _opaque_fd(fd)
        name = parts[-1]
        if _whiteout_at(fd, name):
            return "hidden", None
        st = lstat_at(fd, name)
        if st is not None:
            return "file", st
        return ("stop" if opaque else "pass"), None
    finally:
        os.close(fd)


def lower_shown(upper, lowers, rel):
    """The lower layer (a path from LOWERS, top first) whose entry the merged view would show at
    REL if the upper had no entry at REL itself, or None. The upper's directories on the way count:
    an opaque one, a whiteout or a non-directory there hides every lower. The entry itself is never
    followed; a symlink on the way in the upper raises Refused (it is the client's)."""
    parts = _parts(rel)
    try:
        fd = os.open(upper, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    except FileNotFoundError:
        fd = None
    if fd is not None:
        try:
            done = []
            for c in parts[:-1]:
                done.append(c)
                if _whiteout_at(fd, c):
                    return None
                st = lstat_at(fd, c)
                if st is None:
                    break  # the upper has nothing further: the lowers decide
                if stat.S_ISLNK(st.st_mode):
                    raise Refused(upper, "/".join(done), "a symlink")
                if not stat.S_ISDIR(st.st_mode):
                    return None
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
                os.close(fd)
                fd = nfd
                if _opaque_fd(fd):
                    return None
            else:
                if _whiteout_at(fd, parts[-1]):
                    return None
        finally:
            os.close(fd)
    for l in lowers:
        what, _ = _layer_lookup(l, parts)
        if what == "file":
            return l
        if what in ("hidden", "stop"):
            return None
    return None


def same_as_lower(upper, rel, lower):
    """True when UPPER/REL has the same type, content and exec bit as LOWER/REL; neither followed."""
    sa, sb = lstat(upper, rel), lstat(lower, rel)
    if sa is None or sb is None:
        return False
    if stat.S_ISLNK(sa.st_mode) and stat.S_ISLNK(sb.st_mode):
        return _readlink(upper, rel) == _readlink(lower, rel)
    if not (stat.S_ISREG(sa.st_mode) and stat.S_ISREG(sb.st_mode)):
        return False
    if (sa.st_mode & 0o111) != (sb.st_mode & 0o111) or sa.st_size != sb.st_size:
        return False
    fa = open_file(upper, rel)
    try:
        fb = open_file(lower, rel)
        try:
            return files_equal(fa, fb)
        finally:
            os.close(fb)
    finally:
        os.close(fa)


def _readlink(root, rel):
    fd, name = open_parent(root, rel)
    try:
        return os.readlink(name, dir_fd=fd)
    finally:
        os.close(fd)


# ---- writing the merged view into the upper (the fork's semantics, done by hand) -------------

def _make_whiteout(dfd, name):
    try:
        os.mknod(name, stat.S_IFCHR | 0o600, os.makedev(0, 0), dir_fd=dfd)
    except PermissionError:
        os.close(os.open(WH + name, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=dfd))


def _drop_whiteout(dfd, name):
    if is_whiteout_st(lstat_at(dfd, name)):
        os.unlink(name, dir_fd=dfd)
    try:
        os.unlink(WH + name, dir_fd=dfd)
    except FileNotFoundError:
        pass


def _set_opaque(dfd):
    for x in OPAQUE_XATTRS[:2]:
        try:
            os.setxattr(dfd, x, b"y")
            break
        except OSError:
            continue
    os.close(os.open(OPAQUE_SENTINEL, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=dfd))


def _upper_dirs(upper, lowers, rel):
    """open_dir(upper, REL) creating the missing directories as the fork's copy-up would: a
    directory the lowers show gets its mode; one over a whiteout replaces the whiteout and is opaque
    (the deleted lower directory stays deleted)."""
    def create(pfd, name, prefix):
        was_whiteout = _whiteout_at(pfd, name)
        low = None if was_whiteout else lower_shown(upper, lowers, prefix)
        mode = 0o755
        if low is not None:
            st = lstat(low, prefix)
            if st is not None and stat.S_ISDIR(st.st_mode):
                mode = stat.S_IMODE(st.st_mode)
        _drop_whiteout(pfd, name)
        os.mkdir(name, mode, dir_fd=pfd)
        if was_whiteout:
            nfd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=pfd)
            try:
                _set_opaque(nfd)
            finally:
                os.close(nfd)
    parts = _parts(rel)
    fd = os.open(upper, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for i, c in enumerate(parts):
            prefix = "/".join(parts[:i + 1])
            st = lstat_at(fd, c)
            if is_whiteout_st(st) or (st is None and lstat_at(fd, WH + c) is not None):
                create(fd, c, prefix)  # drops the whiteout, the new directory is opaque
            try:
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            except FileNotFoundError:
                create(fd, c, prefix)
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            except OSError as e:
                if e.errno not in (errno.ELOOP, errno.ENOTDIR):
                    raise
                st = lstat_at(fd, c)
                kind = "a symlink" if st is not None and stat.S_ISLNK(st.st_mode) else "not a directory"
                raise Refused(upper, prefix, kind) from None
            os.close(fd)
            fd = nfd
    except BaseException:
        os.close(fd)
        raise
    return fd


def put(upper, lowers, rel, kind, data=b"", mode=0o644, was_link=False):
    """Make the merged view show at REL: kind 'file' (DATA, MODE), 'symlink' (target DATA) or
    'absent' (a whiteout when a lower still shows something there). Written on the upper only. A
    symlink in the upper on the way to REL, or at REL when WAS_LINK is false (the plan expects no
    link there), makes it raise Refused before anything at REL is changed."""
    parts = _parts(rel)
    parent = "/".join(parts[:-1])
    if kind == "absent":
        try:
            fd = open_dir(upper, parent)
        except FileNotFoundError:
            fd = None
    else:
        fd = _upper_dirs(upper, lowers, parent)
    name = parts[-1]
    try:
        if fd is not None:
            st = lstat_at(fd, name)
            if st is not None and stat.S_ISLNK(st.st_mode) and not was_link:
                raise Refused(upper, rel, "a symlink")
            if st is not None and stat.S_ISDIR(st.st_mode):
                shutil.rmtree(name, dir_fd=fd)
            elif st is not None:
                os.unlink(name, dir_fd=fd)
            _drop_whiteout(fd, name)
        if kind == "absent":
            if lower_shown(upper, lowers, rel) is not None:
                if fd is None:
                    fd = _upper_dirs(upper, lowers, parent)
                _make_whiteout(fd, name)
        elif kind == "symlink":
            os.symlink(data.decode(), name, dir_fd=fd)
        else:
            f = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, mode, dir_fd=fd)
            try:
                view = memoryview(data)
                while view:
                    view = view[os.write(f, view):]
                os.fchmod(f, mode)
            finally:
                os.close(f)
    finally:
        if fd is not None:
            os.close(fd)


def chmod_shown(upper, lowers, rel, mode):
    """chmod the file the merged view shows at REL, copying it up from the lower first; a symlink
    (in the upper or the lower) is left alone, as the mount's chmod after lexists/islink did."""
    st = lstat(upper, rel)
    if st is None:
        low = lower_shown(upper, lowers, rel)
        if low is None:
            return
        lst = lstat(low, rel)
        if lst is None or not stat.S_ISREG(lst.st_mode):
            return
        src = open_file(low, rel)
        try:
            chunks = []
            while True:
                b = os.read(src, 1 << 20)
                if not b:
                    break
                chunks.append(b)
        finally:
            os.close(src)
        put(upper, lowers, rel, "file", b"".join(chunks), mode)
        return
    if stat.S_ISLNK(st.st_mode) or is_whiteout_st(st):
        return
    fd = open_file(upper, rel)
    try:
        os.fchmod(fd, mode)
    finally:
        os.close(fd)


def check_puts(upper, entries):
    """Refused for the first of ENTRIES ((rel, was_link) pairs, in the order put will run them) that
    put would refuse: a symlink in the upper on the way to REL that no earlier entry replaces (an
    entry WAS_LINK at that path removes the plan's own link first), or at REL itself when the plan
    expects no link there. Reads only; run before anything is written, so a refusal leaves the
    folder as it was."""
    replaced = {rel for rel, was_link in entries if was_link}
    for rel, was_link in entries:
        parts = _parts(rel)
        fd = os.open(upper, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            for i, c in enumerate(parts):
                prefix = "/".join(parts[:i + 1])
                st = lstat_at(fd, c)
                if st is None or not (stat.S_ISDIR(st.st_mode) or stat.S_ISLNK(st.st_mode)):
                    break
                if stat.S_ISLNK(st.st_mode):
                    last = i == len(parts) - 1
                    if (last and not was_link) or (not last and prefix not in replaced):
                        raise Refused(upper, prefix, "a symlink")
                    break
                if i == len(parts) - 1:
                    break
                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
                os.close(fd)
                fd = nfd
        finally:
            os.close(fd)


def under_build_dir(rel, builds):
    """REL (tree-relative) is a declared build or cache path of BUILDS or lies below one."""
    return any(rel == b or rel.startswith(b.rstrip("/") + "/") for b in builds)


def gitfile_mask(upper, git_dir, scratch, build_dirs=""):
    """The top layer of a read-only view (lowerdir = MASK:upper:lowers) in which every `<sub>/.git`
    the client placed in its UPPER resolves inside the engine's GIT_DIR (the folder's git view,
    service-owned), never where the client points it. Measured (probes/gitfile_add.sh): `git add -A`
    over a tree holding `sub/.git` = `gitdir: <elsewhere>` opens <elsewhere>/config and HEAD, i.e.
    reads configuration a client wrote and records the HEAD it chose. So:
      - `<D>/.git` (a file, a directory, a link: anything) where the view holds the submodule
        repository modules/<D> (with HEAD): the mask has `<D>/.git` = `gitdir: <GIT_DIR>/modules/<D>`;
      - `<D>/.git` below a declared build or cache directory (BUILD_DIRS, the colon list of
        folder.build_dirs and the cache volumes, as the rechain's --build-dirs): hidden, the mask has
        the whiteout `<D>/.wh..git` (ruling F10: build systems leave nested repositories there, e.g.
        a dependency a build fetched as build/_deps/<x>/.git, and the review measured shadow and rechain refusing
        such a folder with rc=2 until the agent deleted its build tree);
      - any other `<D>/.git`: Refused, naming it (a nested repository the folder does not know; the
        engine follows no gitdir the client chose). The caller fails the job; the reaper keeps a
        folder whose shadow fails.
    The root `.git` (the engine's own gitdir file) is not looked at: GIT_DIR names the repository.
    Whiteouts are skipped (they hide a lower's `.git`, which then is not shown). Returns the mask
    directory, or None when the upper holds no `<sub>/.git`."""
    found = []
    for root, dirs, files in os.walk(upper):
        rel = os.path.relpath(root, upper)
        for name in dirs + files:
            if name != ".git" or rel == ".":
                continue
            st_ = os.lstat(os.path.join(root, name))
            if is_whiteout_st(st_):
                continue
            found.append(rel)
        if ".git" in dirs:
            dirs.remove(".git")
    if not found:
        return None
    mask = os.path.join(scratch, "gitmask")
    shutil.rmtree(mask, ignore_errors=True)
    os.makedirs(mask)
    builds = [b for b in build_dirs.split(":") if b]
    for d in sorted(found):
        if under_build_dir(d, builds):
            os.makedirs(os.path.join(mask, d), exist_ok=True)
            with open(os.path.join(mask, d, WH + ".git"), "w"):
                pass
            continue
        module = os.path.join(git_dir, "modules", d)
        if not os.path.isfile(os.path.join(module, "HEAD")):
            raise Refused(upper, os.path.join(d, ".git"),
                          "a .git the client placed where the folder has no submodule; the engine does not follow it")
        os.makedirs(os.path.join(mask, d), exist_ok=True)
        with open(os.path.join(mask, d, ".git"), "w") as f:
            f.write("gitdir: %s\n" % module)
    return mask
