"""Default locations of the harness's host material, derived from the checkout.

The scratch root is $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch
(ignored by git): no default names a path of one host. Under it:
  fuse-build/   deploy/build-fuse-overlayfs.sh's PREFIX (fuse-overlayfs-<commit>)
  worktree/     fuse-upstream-<commit>, the upstream build the self-test refuses
and it is the default BS_DISK_TMP (a directory on a filesystem without quota
accounting, beside the checkout).

python3 tests/scratch_paths.py prints the defaults for this checkout.
"""
import os
import subprocess
from pathlib import Path

CHECKOUT = Path(__file__).resolve().parent.parent


def scratch_root(checkout=CHECKOUT):
    return Path(os.environ.get('OVERLAYFS_PIPELINE_SCRATCH') or Path(checkout) / '.scratch')


def fork_binary(checkout=CHECKOUT):
    """The fuse-overlayfs of the commit this tree records for its submodule
    (built by deploy/build-fuse-overlayfs.sh), never an older build."""
    recorded = subprocess.run(['git', '-C', str(checkout), 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'],
                              capture_output=True, text=True).stdout.split()
    build = scratch_root(checkout) / 'fuse-build'
    if len(recorded) < 3:
        return str(build / 'fuse-overlayfs')
    return str(build / f'fuse-overlayfs-{recorded[2][:12]}')


def upstream_fuse(checkout=CHECKOUT):
    return str(scratch_root(checkout) / 'worktree' / 'fuse-upstream-9afb0e41dae1')


def disk_tmp(checkout=CHECKOUT):
    return Path(os.environ.get('BS_DISK_TMP') or scratch_root(checkout))


if __name__ == '__main__':
    print(f'scratch_root={scratch_root()}\nfork_binary={fork_binary()}\nupstream_fuse={upstream_fuse()}\ndisk_tmp={disk_tmp()}')
