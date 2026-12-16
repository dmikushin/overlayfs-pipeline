#!/bin/sh
# Deterministic minimal-root layout rows, run as /bin/sh -c SCRIPT sh PATH...
# Fixed paths first, then the caller's expose/resolver paths.
for p in / /tmp /run /dev /dev/shm /dev/pts /dev/ptmx /dev/fd /dev/stdin /dev/stdout /dev/stderr \
         /dev/null /dev/zero /dev/full /dev/random /dev/urandom /dev/tty \
         /proc /.overlayfs-pipeline /.overlayfs-pipeline/workspaced \
         /bin /sbin /lib /lib64 /lib32 "$@"; do
    if [ -L "$p" ]; then
        printf '%s\tlink\t%s\n' "$p" "$(readlink "$p")"
    elif [ -d "$p" ]; then
        printf '%s\tdir\t%s\t%s\n' "$p" "$(stat -c %a "$p")" "$(stat -f -c %T "$p")"
    elif [ -e "$p" ]; then
        printf '%s\tfile\t%s\t%s\n' "$p" "$(stat -c %a "$p")" "$(stat -c %F "$p")"
    else
        printf '%s\tmissing\n' "$p"
    fi
done
if cmp -s /proc/1/mountinfo /proc/self/mountinfo 2>/dev/null; then
    printf 'mount-ns\tsame\n'
else
    printf 'mount-ns\tdifferent\n'
fi
