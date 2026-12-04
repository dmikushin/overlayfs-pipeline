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
  remove NAME [--discard]      unmount, unregister, delete the upper layer
  ls                           every worktree of the caller with state and size
  status [NAME]                health: mount, lowers, registration, lock
  recover [NAME]               remount worktrees whose FUSE daemon died
  verify                       verify the service's layers and every worktree
  import PATH|--all [--dry-run] [--jobs N] [--wt-config CFG] [--base REV]
                               take over worktrees made by overlay-worktree's wt
                               at the same path, with their work in progress

Client options: --project P (or $OVERLAYFS_PIPELINE_PROJECT), --repo DIR (the
user's repository; default: the one around the current directory), --uppers
DIR (default <root>/.overlayfs-pipeline-wt-<uid>/<project>), --fuse BINARY
(default: fuse-overlayfs from PATH; it must pass the rename/unlink self-test).
"""
import argparse
import concurrent.futures
import datetime
import errno
import fcntl
import hashlib
import json
import os
import re
import select
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile

NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$')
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


class WtError(Exception):
    """A refusal or failure with a message that names the cause."""


class Refusal(WtError):
    """Refused for now (exit 75): quota, a held worktree."""


def run_git(repo, *args, check=True, input=None, env=None):
    p = subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True, input=input, env=env)
    if check and p.returncode:
        raise WtError(f'git -C {repo} {" ".join(args)} failed ({p.returncode}): {p.stderr.strip()}')
    return p.stdout


def write_json(path, obj):
    """Replace PATH atomically."""
    tmp = f'{path}.tmp-{os.getpid()}'
    with open(tmp, 'w') as f:
        json.dump(obj, f, sort_keys=True)
        f.write('\n')
        f.flush()
        os.fsync(f.fileno())
    os.rename(tmp, path)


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
                elif seen[n][0] == 'd' and kind == 'd' and not seen[n][3]:
                    seen[n][2].append(full)
                    seen[n][3] = opaque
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
      registry.json         "<uid>/<name>" -> {uid, name, base, chain}
      .lock                 every change happens under it
    """

    def __init__(self, env=os.environ):
        self.project = env['WTP_PROJECT']
        self.repo = env['WTP_REPO']
        self.ref = env['WTP_REF']
        self.root = env['WTP_LAYERS']
        self.mount_root = env['WTP_ROOT']
        self.name_pattern = env['WTP_NAME']
        self.quota = int(env.get('WTP_QUOTA') or 0)
        self.uid = int(env['WTP_PEER_UID'])
        self.fault = env.get('WTP_TEST_FAULT', '')
        os.umask(0o022)
        os.makedirs(self.root, mode=0o750, exist_ok=True)
        for d in (self.layer_dir(''), os.path.join(self.root, 'chains')):
            os.makedirs(d, mode=0o755, exist_ok=True)

    # -- infrastructure
    def layer_dir(self, lname):
        return os.path.join(self.root, 'layers', lname) if lname else os.path.join(self.root, 'layers')

    def lock(self):
        fd = os.open(os.path.join(self.root, '.lock'), os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX)
        return fd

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
        p = os.path.join(self.root, 'registry.json')
        if not os.path.exists(p):
            return {}
        with open(p) as f:
            return json.load(f)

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
        in a temporary directory; returns (dir, stats, paths written)."""
        tmp = self.layer_dir(f'.{lname}.tmp')
        if os.path.exists(tmp):
            shutil.rmtree(tmp)
        os.makedirs(tmp, mode=0o755)
        a, adirs = tree_index(self.repo, src) if src else ({}, set())
        b, bdirs = tree_index(self.repo, dst)

        def kind(entries, dirs, p):
            if p in dirs:
                return 'd'
            if p in entries:
                return 'g' if entries[p][0] == '160000' else 'b'
            return None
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
            os.makedirs(os.path.join(tmp, parent), mode=0o755, exist_ok=True)
            open(os.path.join(tmp, parent, '.wh.' + p.rsplit('/', 1)[-1]), 'w').close()
            whiteouts += 1
        # A directory (or gitlink) replacing something that is not a plain
        # directory, or a gitlink replacing a directory: opaque, so nothing of
        # the old entry shows through.
        for p in sorted(bdirs | {q for q, (m, _) in b.items() if m == '160000'}):
            ka, kb = kind(a, adirs, p), kind(b, bdirs, p)
            if ka is None or ka == kb or (kb == 'd' and ka == 'g'):
                if kb == 'g' and ka is None:
                    os.makedirs(os.path.join(tmp, p), mode=0o755, exist_ok=True)
                continue
            os.makedirs(os.path.join(tmp, p), mode=0o755, exist_ok=True)
            open(os.path.join(tmp, p, OPAQUE), 'w').close()
            opaque.add(p)

        def under_opaque(p):
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts)))
        # Changed and added blobs; under an opaque directory every blob is new.
        todo = [(p, m, o) for p, (m, o) in sorted(b.items())
                if m != '160000' and (a.get(p) != (m, o) or under_opaque(p))]
        if todo:
            cat = subprocess.Popen(['git', '-C', self.repo, 'cat-file', '--batch'],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            # Feed from a thread-free order: write all requests first (git reads
            # them as it answers; the pipe buffers are drained below).
            import threading
            feeder = threading.Thread(target=lambda: (cat.stdin.write(''.join(o + '\n' for _, _, o in todo).encode()),
                                                      cat.stdin.close()))
            feeder.start()
            for p, m, o in todo:
                header = cat.stdout.readline().split()
                if len(header) != 3 or header[1] != b'blob':
                    raise WtError(f'git cat-file {o} ({p}) gave {header!r}')
                data = cat.stdout.read(int(header[2]))
                cat.stdout.read(1)
                full = os.path.join(tmp, p)
                os.makedirs(os.path.dirname(full), mode=0o755, exist_ok=True)
                if m == '120000':
                    os.symlink(data.decode(), full)
                else:
                    with open(full, 'wb') as f:
                        f.write(data)
                    os.chmod(full, 0o755 if m == '100755' else 0o644)
                written.append(p)
            feeder.join()
            if cat.wait():
                raise WtError(f'git cat-file --batch failed ({cat.returncode})')
        return tmp, {'written': len(written), 'whiteouts': whiteouts, 'opaque': len(opaque)}, written

    def verify_view(self, layers, oid, content_paths=None):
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
        if problems:
            raise WtError(f'layers do not equal tree {oid[:12]}: {len(problems)} differences, '
                          f'e.g. {problems[:4]}')
        return len(want)

    def add_layer(self, below, lname, src, dst):
        """Build, verify (as the top of BELOW + it) and complete one layer."""
        rec = self.layer_record(lname)
        if rec is not None:
            return rec
        tmp, stats, written = self.build_layer(lname, src, dst)
        files = self.verify_view([tmp] + [self.layer_dir(l) for l in reversed(below)], dst,
                                 None if src is None else written)
        final = self.layer_dir(lname)
        if os.path.exists(final):
            shutil.rmtree(final)  # a build that died between rename and record
        os.rename(tmp, final)
        rec = {'name': lname, 'from': src, 'to': dst, 'files': files, 'bytes': dir_bytes(final), **stats}
        write_json(final + '.json', rec)
        return rec

    def save_chain(self, oid, layers):
        cid = hashlib.sha1(json.dumps(layers).encode()).hexdigest()[:16]
        p = os.path.join(self.root, 'chains', cid + '.json')
        if not os.path.exists(p):
            write_json(p, {'id': cid, 'oid': oid, 'layers': layers,
                           'created': datetime.datetime.now().isoformat(timespec='microseconds')})
        return cid

    def chain_for(self, oid):
        """Newest chain of OID whose layers are all complete, as (id, record), or None."""
        best = None
        for cid, c in self.chains().items():
            if c['oid'] == oid and all(self.layer_record(l) for l in c['layers']):
                if best is None or c['created'] >= best[1]['created']:
                    best = (cid, c)
        return best

    def needs_flat(self, layers):
        if len(layers) >= MAX_DEPTH:
            return True
        base = self.layer_record(layers[0])
        deltas = sum(self.layer_record(l)['bytes'] for l in layers[1:])
        return base['bytes'] > 0 and deltas > MAX_DELTA_FRACTION * base['bytes']

    def check_quota(self):
        used = self.layers_bytes()
        if self.quota and used > self.quota:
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
            self.verify_view(self.lowers(found[1]), oid, content_paths=[])
            return found
        self.check_quota()
        chained = {c['oid'] for c in self.chains().values()}
        for anc in self.git('rev-list', '--first-parent', '--max-count=256', oid).split()[1:]:
            if anc not in chained:
                continue
            got = self.chain_for(anc)
            if got is None:
                continue
            if self.needs_flat(got[1]['layers']):
                break
            below = got[1]['layers']
            lname = f'delta-{anc}-{oid}'
            self.add_layer(below, lname, anc, oid)
            cid = self.save_chain(oid, below + [lname])
            return cid, self.chains()[cid]
        lname = f'base-{oid}'
        self.add_layer([], lname, None, oid)
        cid = self.save_chain(oid, [lname])
        return cid, self.chains()[cid]

    # -- operations
    def op_info(self, args):
        return [{'project': self.project, 'repo': self.repo, 'ref': self.ref, 'published': self.published(),
                 'root': self.mount_root, 'name': self.name_pattern, 'layers': self.root}]

    def op_ensure(self, args):
        oid = self.resolve(args.base or self.ref)
        fd = self.lock()
        try:
            cid, c = self.ensure(oid)
        finally:
            os.close(fd)
        return [{'chain': cid, 'oid': oid, 'layers': c['layers'], 'lowers': self.lowers(c)}]

    def op_register(self, args):
        if not (args.name and args.base and args.chain):
            raise WtError('register requires -name, -base and -chain')
        fd = self.lock()
        try:
            c = self.chains().get(args.chain)
            if c is None or c['oid'] != args.base or not all(self.layer_record(l) for l in c['layers']):
                raise WtError(f'chain {args.chain} is not a complete chain of {args.base[:12]}')
            reg = self.registry()
            key = f'{self.uid}/{args.name}'
            if key in reg and reg[key]['chain'] != args.chain:
                raise WtError(f'worktree {args.name} of uid {self.uid} is registered on chain '
                              f'{reg[key]["chain"]}; unregister it first')
            reg[key] = {'uid': self.uid, 'name': args.name, 'base': args.base, 'chain': args.chain,
                        'registered': datetime.datetime.now().isoformat(timespec='seconds')}
            write_json(os.path.join(self.root, 'registry.json'), reg)
        finally:
            os.close(fd)
        return [reg[key]]

    def op_unregister(self, args):
        fd = self.lock()
        try:
            reg = self.registry()
            gone = reg.pop(f'{self.uid}/{args.name}', None)
            write_json(os.path.join(self.root, 'registry.json'), reg)
        finally:
            os.close(fd)
        return [{'unregistered': args.name, 'was': gone}]

    def op_list(self, args):
        chains = self.chains()
        return [{**e, 'depth': len(chains.get(e['chain'], {}).get('layers', []))} for e in self.registry().values()]

    def op_extend(self, args):
        """One delta layer per published commit since the newest chained one."""
        tip = self.published()
        if not tip:
            return []
        fd = self.lock()
        try:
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
        """Remove chains no registered worktree uses (except the published
        tip's newest), then layers no remaining chain uses."""
        fd = self.lock()
        try:
            reg = self.registry()
            chains = self.chains()
            keep = {e['chain'] for e in reg.values()}
            tip = self.published()
            tipchain = self.chain_for(tip) if tip else None
            if tipchain:
                keep.add(tipchain[0])
            drop_chains = sorted(set(chains) - keep)
            used = {l for cid in keep if cid in chains for l in chains[cid]['layers']}
            drop_layers = sorted(e for e in os.listdir(self.layer_dir(''))
                                 if not e.endswith('.json') and not e.startswith('.') and e not in used)
            if args.apply:
                for cid in drop_chains:
                    os.remove(os.path.join(self.root, 'chains', cid + '.json'))
                for l in drop_layers:
                    rec = self.layer_dir(l) + '.json'
                    if os.path.exists(rec):
                        os.remove(rec)  # the record first: never a record without its layer
                    shutil.rmtree(self.layer_dir(l))
            verb = 'removed' if args.apply else 'would remove'
            return ([{'chain': c, 'action': verb} for c in drop_chains]
                    + [{'layer': l, 'action': verb} for l in drop_layers])
        finally:
            os.close(fd)

    def op_verify(self, args):
        out = []
        for cid, c in self.chains().items():
            n = self.verify_view(self.lowers(c), c['oid'])
            out.append({'chain': cid, 'oid': c['oid'], 'depth': len(c['layers']), 'files': n, 'verify': 'ok'})
        return out


def service_main(argv):
    ap = argparse.ArgumentParser(prog='worktree.py service')
    ap.add_argument('op')
    ap.add_argument('--base')
    ap.add_argument('--name')
    ap.add_argument('--chain')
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
        return name if NAME_RE.match(name) else None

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


class Client:
    def __init__(self, args):
        self.project = args.project or os.environ.get('OVERLAYFS_PIPELINE_PROJECT')
        self.bs = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
        self.fault = os.environ.get('WT_TEST_FAULT', '')
        self._info = None
        self.standalone = getattr(args, 'published', None) is not None
        if not self.standalone:
            if not self.project:
                raise WtError('no project: pass --project P or set $OVERLAYFS_PIPELINE_PROJECT')
            common = run_git(args.repo or os.getcwd(), 'rev-parse', '--path-format=absolute',
                             '--git-common-dir').strip()
            self.repo = os.path.dirname(common) if os.path.basename(common) == '.git' else common
        self.fuse = args.fuse or os.environ.get('OVERLAYFS_PIPELINE_FUSE', 'fuse-overlayfs')
        self._uppers = args.uppers or os.environ.get('OVERLAYFS_PIPELINE_WT_UPPERS')

    # -- infrastructure
    def svc(self, op, **kw):
        cmd = [self.bs, 'wtchain', '-project', self.project, '-op', op]
        for k, v in kw.items():
            if v:
                cmd += [f'-{k}', v]
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode:
            raise (Refusal if p.returncode == 75 else WtError)(
                f'service {op} failed ({p.returncode}): {p.stderr.strip()}')
        return [json.loads(l) for l in p.stdout.splitlines() if l.startswith('{')]

    @property
    def info(self):
        if self._info is None:
            self._info = self.svc('info')[0]
        return self._info

    @property
    def uppers(self):
        if self._uppers is None:
            self._uppers = os.path.join(self.info['root'], f'.overlayfs-pipeline-wt-{os.getuid()}', self.project)
        return self._uppers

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
        if not os.path.isdir(self.uppers):
            return []
        return sorted(n for n in os.listdir(self.uppers)
                      if os.path.exists(os.path.join(self.uppers, n, 'meta.json')))

    def fetch_published(self):
        """The published line's objects into the user's repository (FETCH_HEAD, as `land` does)."""
        self.git('-c', f'safe.directory={self.info["repo"]}', 'fetch', '-q', '--no-tags',
                 self.info['repo'], self.info['ref'])
        return self.git('rev-parse', '--verify', 'FETCH_HEAD^{commit}').strip()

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
        key = hashlib.sha1(f'{exe}:{st.st_size}:{st.st_mtime_ns}'.encode()).hexdigest()[:16]
        os.makedirs(self.uppers, mode=0o700, exist_ok=True)
        marker = os.path.join(self.uppers, f'.fuse-selftest-{key}')
        if os.path.exists(marker):
            return exe
        root = tempfile.mkdtemp(prefix='.fuse-selftest.', dir=self.uppers)
        resurrected = []
        try:
            for d in ('low/d', 'up', 'work', 'm'):
                os.makedirs(os.path.join(root, d))
            for f in ('low/d/f', 'low/f'):
                with open(os.path.join(root, f), 'w') as fh:
                    fh.write('lower\n')
            run_fuse(exe, [f'{root}/low'], f'{root}/up', f'{root}/work', f'{root}/m', f'{root}/fuse.log')
            try:
                for d in (os.path.join(root, 'm/d'), os.path.join(root, 'm')):
                    with open(os.path.join(d, 't'), 'w') as f:
                        f.write('new\n')
                    os.rename(os.path.join(d, 't'), os.path.join(d, 'f'))
                    os.unlink(os.path.join(d, 'f'))
                    if os.path.lexists(os.path.join(d, 'f')):
                        resurrected.append(os.path.relpath(d, root))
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
        run_fuse(self.fuse_selftest(), lowers, f'{upper_dir}/upper', f'{upper_dir}/work', mountpoint,
                 f'{upper_dir}/fuse.log', squash=True)

    @staticmethod
    def holders(wt):
        """Processes of THIS mount namespace whose cwd, root or fds lie inside WT.

        A process in another mount namespace holds a separate copy of the mount;
        the lazy detach in remove() does not affect it, so it is not a holder."""
        found = []
        prefix = wt + '/'
        own_ns = os.readlink('/proc/self/ns/mnt')
        for pid in filter(str.isdigit, os.listdir('/proc')):
            base = f'/proc/{pid}'
            try:
                if os.readlink(f'{base}/ns/mnt') != own_ns:
                    continue
                links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
                links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
                comm = open(f'{base}/comm').read().strip()
            except OSError:
                continue
            if any(l == wt or l.startswith(prefix) for l in links):
                found.append(f'{pid}:{comm}')
        return found

    @staticmethod
    def holders_any_ns(path):
        """Processes in ANY mount namespace whose cwd, root or fds lie under PATH."""
        found, prefix = [], path + '/'
        for pid in filter(str.isdigit, os.listdir('/proc')):
            base = f'/proc/{pid}'
            try:
                links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
                links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
                comm = open(f'{base}/comm').read().strip()
            except OSError:
                continue
            if any(l == path or l.startswith(prefix) for l in links):
                found.append(f'{pid}:{comm}')
        return found

    @staticmethod
    def copies_elsewhere(wt):
        """Pids (one per foreign mount namespace) whose namespace mounts WT."""
        own = os.readlink('/proc/self/ns/mnt')
        seen, found = set(), []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                ns = os.readlink(f'/proc/{pid}/ns/mnt')
                if ns == own or ns in seen:
                    continue
                seen.add(ns)
                with open(f'/proc/{pid}/mountinfo') as f:
                    if any(l.split()[4] == wt for l in f):
                        found.append(int(pid))
            except OSError:
                continue
        return found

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

    def detach_and_wait(self, wt):
        """Lazy detach, then wait on the daemon's pidfd: a fuse daemon unmounts
        its mountpoint BY PATH when it exits, so a new mount made at the same
        path before the old daemon is gone is torn down by it (measured
        2026-12-03 23:34).  The detach propagates to peer copies in other
        namespaces; only a busy copy keeps the daemon alive."""
        pid = self.daemon_of(wt)
        pidfd = os.pidfd_open(pid) if pid else None
        p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)
        if p.returncode:
            if pidfd is not None:
                os.close(pidfd)
            raise WtError(f'unmount of {wt} failed: {p.stderr.strip()}')
        if pidfd is not None:
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            exited = poller.poll(30_000)
            os.close(pidfd)
            if not exited:
                raise WtError(f'daemon {pid} of {wt} did not exit after the detach (copies still mounted '
                              f'in namespaces of pids {self.copies_elsewhere(wt)})')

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

    def lock_worktree(self, wt):
        self.git('worktree', 'lock', '--reason', LOCK_REASON, wt)

    def write_meta(self, name, meta):
        write_json(os.path.join(self.upper_dir(name), 'meta.json'), meta)

    # -- commands
    def create(self, name, base_rev=None):
        if not NAME_RE.match(name):
            raise WtError(f'bad name {name!r}: use [A-Za-z0-9._-], at most 64 characters')
        wt, upper = self.wt_path(name), self.upper_dir(name)
        if os.path.lexists(wt) or os.path.exists(upper):
            raise WtError(f'{wt} or {upper} exists; remove it first: worktree remove {name}')
        tip = self.fetch_published()
        base = self.git('rev-parse', '--verify', f'{base_rev or tip}^{{commit}}').strip()
        chain = self.svc('ensure', base=base)[0]
        self.svc('register', name=name, base=base, chain=chain['chain'])
        os.makedirs(os.path.join(upper, 'upper'))
        os.makedirs(os.path.join(upper, 'work'))
        registered = mounted = False
        try:
            # git refuses a non-empty target, so register the worktree on the
            # still-empty directory, keep its .git pointer in the upper layer,
            # then mount the overlay over it.  No checkout: the lowers already
            # hold BASE's tree, only the index is built.
            self.git('worktree', 'add', '--no-checkout', '--detach', wt, base)
            registered = True
            os.rename(os.path.join(wt, '.git'), os.path.join(upper, 'upper', '.git'))
            self.mount(wt, chain['lowers'], upper)
            mounted = True
            self.git('reset', '-q', cwd=wt)
            self.lock_worktree(wt)
            dirty = self.git('status', '--porcelain', '--untracked-files=no', cwd=wt)
            if dirty:
                raise WtError(f'fresh worktree is not clean: {dirty.splitlines()[:3]}')
            self.write_meta(name, {'name': name, 'project': self.project, 'base': base, 'chain': chain['chain'],
                                   'lowers': chain['lowers'], 'worktree': wt, 'repo': self.repo,
                                   'created': datetime.datetime.now().isoformat(timespec='seconds')})
        except Exception:
            if mounted:
                subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
            if registered:
                self.git('worktree', 'unlock', wt, check=False)
                self.git('worktree', 'remove', '--force', wt, check=False)
                self.git('worktree', 'prune', check=False)
            shutil.rmtree(upper, ignore_errors=True)
            if os.path.isdir(wt) and not os.listdir(wt):
                os.rmdir(wt)
            self.svc('unregister', name=name)
            raise
        return wt, base, chain

    def remove(self, name, discard=False):
        wt, upper = self.wt_path(name), self.upper_dir(name)
        meta = self.meta(name)
        if meta is None and not os.path.lexists(wt):
            raise WtError(f'no worktree {name}')
        state = self.mount_state(wt)
        if state == 'mounted' and not discard:
            dirty = self.git('status', '--porcelain', cwd=wt)
            if dirty:
                raise WtError(f'{wt} has uncommitted changes ({len(dirty.splitlines())} paths); '
                              'commit them or pass --discard')
            head = self.git('rev-parse', 'HEAD', cwd=wt).strip()
            reach = self.git('branch', '-a', '--contains', head, check=False)
            tags = self.git('tag', '--contains', head, check=False)
            if not reach.strip() and not tags.strip():
                raise WtError(f'{wt} HEAD {head[:12]} is on no branch or tag; push or branch it '
                              'first, or pass --discard')
        if state == 'mounted':
            held = self.holders(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; leave it first')
        # Unlock while the registration still resolves: once unmounted, the
        # path holds no .git file, `git worktree remove` cannot validate it, and
        # `git worktree prune` skips locked entries -- the registration would
        # survive the removal (measured 22:58).
        self.git('worktree', 'unlock', wt, check=False)
        if state in ('mounted', 'stale'):
            # Lazy detach: a copy of this mount inside another mount namespace
            # (an OverlayFS build layer created while it existed) is a peer of
            # this shared mount, and a busy peer makes a plain unmount fail
            # with EBUSY although no process of this namespace holds it.
            p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)
            if p.returncode:
                raise WtError(f'unmount of {wt} failed ({p.returncode}): {p.stderr.strip()}')
        self.git('worktree', 'remove', '--force', wt, check=False)
        self.git('worktree', 'prune')
        shutil.rmtree(upper, ignore_errors=True)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', name=name)

    def status(self, name):
        m = self.meta(name) or {}
        wt = self.wt_path(name)
        rec = {'name': name, 'base': m.get('base'), 'chain': m.get('chain'), 'worktree': wt,
               'mount': self.mount_state(wt)}
        lowers = m.get('lowers') or []
        rec['lowers'] = 'complete' if lowers and all(os.path.exists(l + '.json') for l in lowers) else 'missing'
        rec['depth'] = len(lowers)
        admin, locked = self.registration(wt)
        rec['registered'] = admin is not None
        rec['locked'] = locked
        if admin is None and rec['mount'] != 'absent':
            # The registration was deleted behind our back (git worktree
            # remove/prune); nothing can be recovered, only discarded.
            rec['upper_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'upper'))
            rec['health'] = f'orphaned: git registration gone; run `worktree remove --discard {name}`'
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
        healthy = rec['mount'] == 'mounted' and rec['lowers'] == 'complete' and admin is not None
        rec['health'] = 'ok' if healthy else 'needs-recover'
        return rec

    def recover(self, name):
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        state = self.mount_state(wt)
        admin, locked = self.registration(wt)
        if admin is None:
            raise WtError(f'{wt} has no git registration (git worktree remove/prune ran on it); '
                          f'nothing to recover: worktree remove --discard {name}')
        if not locked:
            # Worktrees made before the lock existed.
            self.lock_worktree(wt)
        if state == 'mounted':
            return 'already-mounted' + ('' if locked else ', locked')
        if not all(os.path.exists(l + '.json') for l in m['lowers']):
            # The chain is gone (never while registered; an operator may have
            # removed it): another chain of the same commit gives the same view.
            chain = self.svc('ensure', base=m['base'])[0]
            self.svc('unregister', name=name)
            self.svc('register', name=name, base=m['base'], chain=chain['chain'])
            m.update(chain=chain['chain'], lowers=chain['lowers'])
            self.write_meta(name, m)
        if state == 'stale':
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        os.makedirs(wt, exist_ok=True)
        if os.listdir(wt):
            raise WtError(f'{wt} is not empty and not mounted; inspect it before recovering')
        self.mount(wt, m['lowers'], self.upper_dir(name))
        return f'remounted (was {state})'

    # -- import of overlay-worktree's worktrees ---------------------------
    def plan(self, heads, tip, env, forced_base=None):
        """Choose a published base per worktree that minimises its new upper:
        candidates are the merge-base of its HEAD with the published line and
        the published commits around it (wt's planner; a lower costs a delta
        now, not a full export, so each worktree is chosen on its own)."""
        self._sizes, self._costs = {}, {}
        line = self.git('rev-list', '--first-parent', tip, env=env).split()
        pos = {o: i for i, o in enumerate(line)}
        out = {}
        for d, head in heads.items():
            if forced_base:
                cands = {forced_base}
            else:
                mb = self.git('merge-base', head, tip, check=False, env=env).strip()
                cands = {tip}
                if mb:
                    cands.add(mb)
                    i = pos.get(mb)
                    if i is not None:
                        cands.update(line[max(0, i - 8):i + 9])
            best = min(cands, key=lambda b: (self.upper_cost(head, b, env), pos.get(b, len(line))))
            out[d] = {'base': best, 'head': head, 'est_committed_bytes': self.upper_cost(head, best, env)}
        return out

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
    def manifest(root, content=True):
        """path -> (type, mode, size, link target, sha1 of content); '.git' file included."""
        out = {}
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                p = n if rel == '.' else f'{rel}/{n}'
                st = os.lstat(full)
                if stat.S_ISLNK(st.st_mode):
                    out[p] = ('l', 0, 0, os.readlink(full), '')
                elif stat.S_ISDIR(st.st_mode):
                    out[p] = ('d', st.st_mode & 0o7777, 0, '', '')
                else:
                    h = ''
                    if content:
                        sha = hashlib.sha1()
                        with open(full, 'rb') as f:
                            for chunk in iter(lambda: f.read(1 << 20), b''):
                                sha.update(chunk)
                        h = sha.hexdigest()
                    out[p] = ('f', st.st_mode & 0o7777, st.st_size, '', h)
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

    def stage(self, wt, old_upper, old_index, new_index):
        """The upper layer that turns the new base's chain into the view of WT:
        ops ('dir'|'file'|'tree'|'wh', path) and their file bytes, without
        writing anything.  A path the old upper does not touch is the old base's
        blob (wt verified its lower against `git ls-tree`), so only touched
        paths are read and hashed."""
        old_entries, _ = old_index
        new_entries, new_dirs = new_index
        new_gitlinks = {p for p, (m, _) in new_entries.items() if m == '160000'}
        touched, opaque = self.touched_paths(old_upper) if old_upper else (None, set())

        def is_touched(p):
            if touched is None or p in touched:
                return True
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts) + 1))

        # The view of WT: kind, mode, blob id (hashed for touched files), size.
        view, to_hash = {}, []
        for dirpath, dirnames, filenames in os.walk(wt):
            rel = os.path.relpath(dirpath, wt)
            for n in dirnames + filenames:
                p = n if rel == '.' else f'{rel}/{n}'
                if n.startswith('.wh.'):
                    raise WtError(f'{wt}/{p} is named like a whiteout, which overlay would hide; refusing')
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                if stat.S_ISDIR(st.st_mode):
                    view[p] = ['d', st.st_mode & 0o7777, None, 0]
                    continue
                kind = 'l' if stat.S_ISLNK(st.st_mode) else 'f'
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
                view[p] = [kind, st.st_mode & 0o7777, ident, 0 if kind == 'l' else st.st_size]
        for p, h in zip(to_hash, hash_paths([os.path.join(wt, p) for p in to_hash], self.repo)):
            view[p][2] = h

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
                        if v[1] != lower_mode(p):
                            ops.append(('dir', p))
                        walk(p)
                    else:
                        ops.append(('tree', p))
                        nbytes += sum(x[3] for q, x in view.items() if q.startswith(p + '/'))
                    continue
                if not (lk == v[0] and new_entries[p][1] == v[2] and (v[0] == 'l' or v[1] == lower_mode(p))):
                    ops.append(('file', p))
                    nbytes += v[3]
        walk('')
        return [o for o in ops if o[0] != 'skipped'], nbytes

    def write_layer(self, wt, ops, path):
        """The layer file: a tar of the new upper (every ancestor directory
        with WT's mode, `.wh.<name>` files for whiteouts)."""
        dirs = set()
        for _, p in ops:
            parts = p.split('/')
            dirs.update('/'.join(parts[:i]) for i in range(1, len(parts)))
        with tarfile.open(path + '.tmp', 'w', format=tarfile.PAX_FORMAT) as tar:
            for d in sorted(dirs):
                tar.add(os.path.join(wt, d), arcname=d, recursive=False)
            for op, p in ops:
                if op == 'wh':
                    info = tarfile.TarInfo(os.path.join(os.path.dirname(p), '.wh.' + os.path.basename(p)))
                    info.mode = 0o644
                    tar.addfile(info)
                elif op == 'dir':
                    tar.add(os.path.join(wt, p), arcname=p, recursive=False)
                else:
                    tar.add(os.path.join(wt, p), arcname=p, recursive=(op == 'tree'))
        with open(path + '.tmp', 'rb') as f:
            os.fsync(f.fileno())
        os.rename(path + '.tmp', path)

    def import_one(self, legacy, wt, base, env, dry_run):
        """Take over the overlay-worktree worktree WT at the same path: its view
        becomes BASE's chain + a new upper, written first as a layer file (the
        rollback point) and verified, then swapped in.  Any failure leaves (or
        puts back) the old mount; the old upper is never written."""
        t0 = datetime.datetime.now()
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
        held = self.holders_any_ns(wt)
        if held:
            raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
        ops, nbytes = self.stage(wt, old_upper, tree_index(legacy.repo, old['base']),
                                 tree_index(self.repo, base, env=env))
        rec.update(upper_entries=len(ops), est_layer_bytes=nbytes, old_base=old['base'],
                   whiteouts=sum(1 for o in ops if o[0] == 'wh'))
        if dry_run:
            return rec
        if self.wt_path(name) != wt:
            raise WtError(f'{wt}: the project names this worktree {self.wt_path(name)}; '
                          'worktree.root and worktree.name must give the same path')
        upper_dir = self.upper_dir(name)
        staging = upper_dir + '.import'
        if os.path.exists(upper_dir):
            raise WtError(f'{upper_dir} exists; a previous import or worktree owns it')
        os.makedirs(staging, exist_ok=True)
        layer_file = os.path.join(staging, 'layer.tar')
        before = self.snapshot(wt, self.git)
        before_manifest = self.manifest(wt)
        self.write_layer(wt, ops, layer_file)
        write_json(os.path.join(staging, 'manifest.json'), {p: list(v) for p, v in before_manifest.items()})
        write_json(os.path.join(staging, 'git.json'), before)
        write_json(os.path.join(staging, 'source.json'), {'worktree': wt, 'old_meta': old, 'base': base})
        rec['layer_file'] = layer_file
        rec['layer_file_bytes'] = os.path.getsize(layer_file)
        chain = self.svc('ensure', base=base)[0]
        self.svc('register', name=name, base=base, chain=chain['chain'])
        tmp_mnt = upper_dir + '.verify'
        mounted_tmp = detached = mounted_final = False
        try:
            os.makedirs(os.path.join(upper_dir, 'work'))
            os.makedirs(os.path.join(upper_dir, 'upper'))
            with tarfile.open(layer_file) as tar:
                tar.extractall(os.path.join(upper_dir, 'upper'), filter='fully_trusted')
            os.chmod(os.path.join(upper_dir, 'upper'), os.lstat(wt).st_mode & 0o7777)
            os.makedirs(tmp_mnt)
            self.mount(tmp_mnt, chain['lowers'], upper_dir)
            mounted_tmp = True
            view = self.manifest(tmp_mnt)
            if view != before_manifest:
                diff = sorted(set(view.items()) ^ set(before_manifest.items()))[:3]
                raise WtError(f'new view differs from {wt}: {diff}')
            self.detach_and_wait(tmp_mnt)
            mounted_tmp = False
            os.rmdir(tmp_mnt)
            # The swap: nobody may hold the old view.
            held = self.holders_any_ns(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
            # A locked registration survives the moment without a .git file.
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            self.detach_and_wait(wt)
            detached = True
            if self.fault == 'fail-after-detach':
                raise WtError('injected fault after the old mount was detached')
            self.mount(wt, chain['lowers'], upper_dir)
            mounted_final = True
            after = self.snapshot(wt, self.git)
            bad = [k for k in before if before[k] != after[k]]
            if bad:
                raise WtError(f'git state changed by import: {bad}')
            if self.manifest(wt, content=False) != {p: (*v[:4], '') for p, v in before_manifest.items()}:
                raise WtError(f'{wt}: view after the swap differs from before')
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            self.write_meta(name, {'name': name, 'project': self.project, 'base': base, 'chain': chain['chain'],
                                   'lowers': chain['lowers'], 'worktree': wt, 'repo': self.repo,
                                   'created': old.get('created'), 'imported': t0.isoformat(timespec='seconds'),
                                   'imported_from': legacy.upper_dir(name), 'layer_file': layer_file})
        except Exception as e:
            if mounted_tmp:
                subprocess.run(['fusermount3', '-u', '-z', tmp_mnt], capture_output=True)
            if mounted_final:
                try:
                    self.detach_and_wait(wt)
                except WtError:
                    pass
            if detached:
                # The old stack, untouched: its lower, its upper, its work dir.
                run_fuse(shutil.which(legacy.fuse_overlayfs) or legacy.fuse_overlayfs, [old['lower']],
                         old_upper, os.path.join(legacy.upper_dir(name), 'work'), wt,
                         os.path.join(legacy.upper_dir(name), 'fuse.log'))
                restored = self.snapshot(wt, self.git)
                if restored != before:
                    raise WtError(f'import of {wt} failed ({e}) and the restored old mount differs in '
                                  f'{[k for k in before if before[k] != restored[k]]}; layer file kept at '
                                  f'{layer_file}') from None
            if os.path.isdir(tmp_mnt) and not os.listdir(tmp_mnt):
                os.rmdir(tmp_mnt)
            shutil.rmtree(upper_dir, ignore_errors=True)
            self.svc('unregister', name=name)
            raise (Refusal if isinstance(e, Refusal) else WtError)(
                f'import of {wt} rolled back, old mount in place: {e}') from None
        # The old wt no longer manages it: its gc keeps the old lower only
        # while another of its worktrees uses it.
        os.rename(os.path.join(legacy.upper_dir(name), 'meta.json'),
                  os.path.join(legacy.upper_dir(name), 'meta.imported.json'))
        rec['upper_bytes'] = dir_bytes(os.path.join(upper_dir, 'upper'))
        rec['chain'] = chain['chain']
        rec['verify'] = 'ok'
        rec['seconds'] = round((datetime.datetime.now() - t0).total_seconds(), 1)
        return rec

    def import_(self, path, all_, legacy_cfg, forced_base, dry_run, jobs, published):
        legacy = Legacy(legacy_cfg)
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
        plan = self.plan(heads, tip, env, base)
        print(json.dumps({'worktrees': len(wts), 'published': tip, 'dry_run': dry_run}), flush=True)

        def one(w):
            try:
                return {**plan[w], **self.import_one(legacy, w, plan[w]['base'], env, dry_run),
                        **({'verify': 'planned'} if dry_run else {})}
            except WtError as e:
                return {'worktree': w, 'base': plan[w]['base'], 'verify': 'failed', 'error': str(e)}
        with concurrent.futures.ThreadPoolExecutor(max(1, jobs)) as pool:
            results = list(pool.map(one, list(heads))) + results
        for rec in results:
            print(json.dumps(rec, sort_keys=True), flush=True)
        bases = sorted({r['base'] for r in results if r.get('base')})
        print(json.dumps({'total': len(results), 'failed': sum(r['verify'] == 'failed' for r in results),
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


def run_fuse(exe, lowers, upper, work, mountpoint, log_path, squash=False):
    """Start a fuse-overlayfs daemon whose stdout/stderr go to LOG_PATH.

    Never pipes: the daemon outlives this call, and a pipe whose reader is gone
    makes its next diagnostic raise SIGPIPE and kill it -- the mount turns into
    a dead endpoint (measured 23:30 with fuse-overlayfs 1.18 started under
    capture_output).  LOWERS top first.  SQUASH shows every owner as the
    caller: the service owns the lowers, and over a service-owned 0644 lower
    every write fails with EACCES otherwise (measured 2026-12-04 22:22)."""
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    opts = f'lowerdir={":".join(lowers)},upperdir={upper},workdir={work}'
    if squash:
        opts += f',squash_to_uid={os.getuid()},squash_to_gid={os.getgid()}'
    with open(log_path, 'ab') as log:
        start = log.tell()
        p = subprocess.run([exe, '-o', opts, mountpoint], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
    if p.returncode:
        with open(log_path, 'rb') as log:
            log.seek(start)
            tail = log.read().decode(errors='replace').strip()
        raise WtError(f'{exe} on {mountpoint} failed ({p.returncode}): {tail}')


def dir_bytes(path):
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            try:
                total += os.lstat(os.path.join(dirpath, fn)).st_blocks * 512
            except OSError:
                pass
    return total


def client_main(argv):
    ap = argparse.ArgumentParser(prog='build-snapshotter worktree', description=__doc__.split('\n')[0])
    ap.add_argument('--project')
    ap.add_argument('--repo')
    ap.add_argument('--uppers')
    ap.add_argument('--fuse')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('create'); p.add_argument('name'); p.add_argument('--base')
    p = sub.add_parser('remove'); p.add_argument('name'); p.add_argument('--discard', action='store_true')
    sub.add_parser('ls')
    p = sub.add_parser('status'); p.add_argument('name', nargs='?')
    p = sub.add_parser('recover'); p.add_argument('name', nargs='?')
    sub.add_parser('verify')
    p = sub.add_parser('import')
    p.add_argument('path', nargs='?')
    p.add_argument('--all', action='store_true')
    p.add_argument('--base')
    p.add_argument('--dry-run', action='store_true')
    p.add_argument('--jobs', type=int, default=8)
    p.add_argument('--wt-config', default=os.environ.get(
        'WT_CONFIG', os.path.expanduser('~/.config/overlay-worktree/config.json')))
    p.add_argument('--published', help='dry run without a project: plan against this ref of the wt repository')
    args = ap.parse_args(argv)
    if args.cmd != 'import':
        args.published = None
    try:
        if args.cmd == 'import' and args.published is not None and not args.dry_run:
            raise WtError('--published is for --dry-run only (a real import needs the project)')
        c = Client(args)
        if args.cmd == 'create':
            wt, base, chain = c.create(args.name, args.base)
            print(f'worktree={wt} base={base} chain={chain["chain"]} depth={len(chain["layers"])}')
        elif args.cmd == 'remove':
            c.remove(args.name, args.discard)
            print(f'removed {args.name}')
        elif args.cmd in ('ls', 'status'):
            names = [args.name] if getattr(args, 'name', None) else c.names()
            bad = 0
            for n in names:
                rec = c.status(n)
                bad += rec['health'] != 'ok'
                print(json.dumps(rec, sort_keys=True))
            return 1 if bad and args.cmd == 'status' else 0
        elif args.cmd == 'recover':
            for n in ([args.name] if args.name else c.names()):
                print(f'{n}: {c.recover(n)}')
        elif args.cmd == 'verify':
            return 1 if c.verify() else 0
        elif args.cmd == 'import':
            if bool(args.all) == bool(args.path):
                raise WtError('import takes either PATH or --all')
            failed = c.import_(args.path, args.all, args.wt_config, args.base, args.dry_run, args.jobs,
                               args.published)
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
