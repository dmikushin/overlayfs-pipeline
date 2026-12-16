#!/bin/sh
# Verification-folder minimal-root layout rows, run as /bin/sh -c SCRIPT sh VIEW.
view=$1
printf 'view-type\t%s\n' "$(stat -f -c %T "$view")"
printf 'view-files\t%s\n' "$(LC_ALL=C ls -1a "$view" | LC_ALL=C sort | tr '\n' ' ')"
printf 'view-hello\t%s\n' "$(cat "$view/hello")"
printf 'new\n' > "$view/added"
printf 'view-added\t%s\n' "$(cat "$view/added")"
printf 'dev-fuse\t%s\t%s\n' "$(stat -c %F /dev/fuse)" "$(stat -c %a /dev/fuse)"
printf 'fork-bin\t%s\t%s\n' "$(stat -c %F /.overlayfs-pipeline/fuse-overlayfs)" "$(stat -c %a /.overlayfs-pipeline/fuse-overlayfs)"
printf 'layers-dir\t%s\t%s\n' "$(stat -c %F /.overlayfs-pipeline/layers)" "$(stat -c %a /.overlayfs-pipeline/layers)"
printf 'layer0\t%s\t%s\n' "$(stat -c %F /.overlayfs-pipeline/layers/0)" "$(stat -c %a /.overlayfs-pipeline/layers/0)"
if cmp -s /proc/1/mountinfo /proc/self/mountinfo 2>/dev/null; then
    printf 'mount-ns\tsame\n'
else
    printf 'mount-ns\tdifferent\n'
fi
