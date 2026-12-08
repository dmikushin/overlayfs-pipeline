# scratch_root.sh -- the shell scripts' copy of tests/scratch_paths.py's
# scratch_root: $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch (ignored
# by git). Sourced; CHECKOUT must be set first. Not executable on its own.
if [[ -n ${OVERLAYFS_PIPELINE_SCRATCH:-} ]]; then
    SCRATCH_ROOT=${OVERLAYFS_PIPELINE_SCRATCH%/}
else
    SCRATCH_ROOT=$CHECKOUT/.scratch
fi
