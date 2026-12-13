"""Default locations of the harness's host material, derived from the checkout.

The scratch root is $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch
(ignored by git): no default names a path of one host. Under it:
  fuse-build/   deploy/build-fuse-overlayfs.sh's PREFIX (fuse-overlayfs-<commit>)
  worktree/     fuse-upstream-<commit>, the upstream build the self-test refuses
                (and the cross-uid selftest's fuse log)
  service/      deploy/selftest-isolation.sh's working directory
and it is the default BS_DISK_TMP (a directory on a filesystem without quota
accounting, beside the checkout).

The shell script deploy/selftest-isolation.sh runs this file (scratch_root=,
its first line) instead of a copy of this rule.

python3 tests/scratch_paths.py prints the defaults for this checkout.
"""
import os
import subprocess
from pathlib import Path

CHECKOUT = Path(__file__).resolve().parent.parent


def scratch_root(checkout=CHECKOUT):
    return Path((os.environ.get('OVERLAYFS_PIPELINE_SCRATCH') or str(Path(checkout) / '.scratch')).removesuffix('/'))


def fork_binary(checkout=CHECKOUT):
    """The fuse-overlayfs of the commit this tree records for its submodule
    (built by deploy/build-fuse-overlayfs.sh). The unversioned
    fuse-build/fuse-overlayfs link is not a substitute: it follows whichever
    build last ran on the host."""
    recorded = subprocess.run(['git', '-C', str(checkout), 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'],
                              capture_output=True, text=True)
    fields = recorded.stdout.split()
    if recorded.returncode != 0 or len(fields) < 3 or len(fields[2]) < 12:
        raise RuntimeError(
            f'scratch_paths: git ls-tree HEAD third_party/fuse-overlayfs in {checkout} '
            f'exited {recorded.returncode} with {fields!r} ({recorded.stderr.strip()}); '
            f'it does not name a commit, so fuse-overlayfs-<12hex> cannot be named. '
            f'The unversioned fuse-overlayfs link is not accepted')
    return str(scratch_root(checkout) / 'fuse-build' / f'fuse-overlayfs-{fields[2][:12]}')


def upstream_fuse(checkout=CHECKOUT):
    return str(scratch_root(checkout) / 'worktree' / 'fuse-upstream-9afb0e41dae1')


def xuid_fuse_log(checkout=CHECKOUT):
    return str(scratch_root(checkout) / 'worktree' / 'xuid-fuse.log')


def selftest_work(checkout=CHECKOUT):
    return str(scratch_root(checkout) / 'service' / 'selftest')


def disk_tmp(checkout=CHECKOUT):
    return Path(os.environ.get('BS_DISK_TMP') or scratch_root(checkout))


if __name__ == '__main__':
    print(f'scratch_root={scratch_root()}\nfork_binary={fork_binary()}\nupstream_fuse={upstream_fuse()}\n'
          f'xuid_fuse_log={xuid_fuse_log()}\nselftest_work={selftest_work()}\ndisk_tmp={disk_tmp()}')
