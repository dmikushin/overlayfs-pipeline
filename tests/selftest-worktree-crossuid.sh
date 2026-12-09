#!/bin/bash
# selftest-worktree-crossuid.sh TREE -- worktree layers across real uids.
#
# Adapted from the round-2 reviewer's probe (~/scratch/ovlreview/xtest-layers.sh).
# Disposable users (sudo): a SERVICE overlayfs-pipeline-selftest-svc whose
# primary group is its own, and a CLIENT overlayfs-pipeline-selftest-cli, both
# members of the shared group overlayfs-pipeline-selftest (the control
# socket's group). TREE holds a built `bs` and its worktree.py.
#   1. the service runs `bs init -worktree-layers` and root gives the
#      directory to the shared group, as deploy/provision.sh -L does;
#   2. the service builds a real chain (worktree.py service ensure);
#   3. the client mounts it as `worktree create` does (squash, 4 workers)
#      and reads, creates, edits and deletes;
#   4. the reaper units deploy/provision.sh installs are rendered for the
#      client (deploy/render-reaper-units.sh) into /run/systemd/system as
#      overlayfs-pipeline-selftest-reap@.{service,timer}, a daemon runs as
#      the service, and the client's reap runs once through
#      overlayfs-pipeline-selftest-reap@CLIENT.service (as the client).
# Prints PASS/FAIL lines and total=; exit 0 when all pass. Removes everything.
set -u
TREE=${1:?usage: selftest-worktree-crossuid.sh TREE}
die() { echo "selftest-worktree-crossuid: $*" >&2; exit 2; }
X=/dev/shm/overlayfs-pipeline-selftest-xuid
S=overlayfs-pipeline-selftest-svc
C=overlayfs-pipeline-selftest-cli
G=overlayfs-pipeline-selftest
# Host material under the scratch root of this checkout ($OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch).
CHECKOUT=$(cd "$(dirname "$0")/.." && pwd)
. "$CHECKOUT/tests/scratch_root.sh"
# The fuse log below lives in the scratch root's worktree/, which nothing
# creates: step 3 has the client open it under its own uid and the calling
# user tails it on a failure. The mode is explicit because mkdir -p follows
# the caller's umask, and under 0077 both the writer and the reader are
# locked out of a directory the script itself created.
mkdir -p "$SCRATCH_ROOT/worktree/" && chmod 0777 "$SCRATCH_ROOT/worktree/" || die "cannot create $SCRATCH_ROOT/worktree for the fuse log"
LOG=${XUID_FUSE_LOG:-$SCRATCH_ROOT/worktree/xuid-fuse.log}
# The fork binary of the submodule commit TREE records (as the integration
# harness's _fork_binary does), never the fuse-build/fuse-overlayfs symlink,
# which may name an older fork; the symlink only when TREE records none.
RECORDED=$(git -C "$TREE" ls-tree HEAD third_party/fuse-overlayfs 2>/dev/null | awk '{print substr($3, 1, 12)}')
if [[ -n $RECORDED ]]; then
    FUSE=${WT_TEST_FUSE:-$SCRATCH_ROOT/fuse-build/fuse-overlayfs-$RECORDED}
else
    FUSE=${WT_TEST_FUSE:-$SCRATCH_ROOT/fuse-build/fuse-overlayfs}
fi
# Every prerequisite before anything is created: a missing one is a failure
# of the run, not a FAIL line among others.
for f in "$TREE/bs" "$TREE/worktree.py" "$FUSE"; do
    [[ -x $(readlink -f "$f") ]] || die "missing prerequisite $f (TREE needs a built bs and worktree.py; WT_TEST_FUSE or the default names fuse-overlayfs)"
done
R=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin HOME=/root)
as() { local u=$1; shift; /usr/bin/sudo -n -u "$u" /usr/bin/env -i PATH=/usr/bin:/bin HOME=/tmp "$@"; }
total=0 passed=0
check() { total=$((total + 1)); if [[ $2 == 0 ]]; then passed=$((passed + 1)); echo "PASS $1: $3"; else echo "FAIL $1: $3"; fi; }
RUNIT=/run/systemd/system/overlayfs-pipeline-selftest-reap@
DAEMON_PID=""
cleanup() {
    [[ -n $DAEMON_PID ]] && "${R[@]}" kill "$DAEMON_PID" 2>/dev/null && wait "$DAEMON_PID" 2>/dev/null
    if "${R[@]}" test -e "${RUNIT}.service"; then
        "${R[@]}" rm -f "${RUNIT}.service" "${RUNIT}.timer"
        "${R[@]}" systemctl daemon-reload
    fi
    "${R[@]}" rm -rf /run/overlayfs-pipeline-selftest
    id -u "$C" >/dev/null 2>&1 && as "$C" /usr/bin/fusermount3 -u -z "$X/cli/mnt" 2>/dev/null
    "${R[@]}" rm -rf "$X"
    for u in "$S" "$C"; do id -u "$u" >/dev/null 2>&1 && "${R[@]}" userdel "$u"; done
    getent group "$G" >/dev/null && "${R[@]}" groupdel "$G"
    getent group "$S" >/dev/null && "${R[@]}" groupdel "$S"
    return 0
}
cleanup 2>/dev/null
trap cleanup EXIT
"${R[@]}" groupadd --system "$G" || die "groupadd $G failed"
"${R[@]}" useradd --system --user-group -M -s /usr/bin/nologin -G "$G" "$S" || die "useradd $S failed"
"${R[@]}" useradd --system -M -s /usr/bin/nologin -g "$G" "$C" || die "useradd $C failed"
"${R[@]}" install -d -m 0755 "$X" "$X/bin" || die "install -d $X failed"
"${R[@]}" install -m 0755 "$TREE/bs" "$TREE/worktree.py" "$TREE/worktree_holders.py" "$X/bin/" || die "installing bs, worktree.py and worktree_holders.py into $X/bin failed"
"${R[@]}" install -m 0755 "$(readlink -f "$FUSE")" "$X/bin/fuse-overlayfs" || die "installing $FUSE into $X/bin failed"
"${R[@]}" install -d -m 0755 -o "$S" "$X/svc" || die "install -d $X/svc failed"

# The canonical repository, owned by the service and readable to the group.
as "$S" git init -q --bare "$X/svc/p.git"
as "$S" git init -q "$X/svc/seed"
as "$S" sh -c "cd $X/svc/seed && git config user.email s@x && git config user.name s &&
  mkdir -p d && echo one > a && echo two > d/b && ln -s a link &&
  git add -A && git commit -qm c1 && git push -q $X/svc/p.git HEAD:refs/heads/published"
OID=$(as "$S" git -C "$X/svc/p.git" rev-parse refs/heads/published)

# 1. init as the service, then the shared group, as provision.sh -L.
as "$S" "$X/bin/bs" init -config "$X/svc/config.json" -root "$X/svc/backend" -socket "$X/svc/run/p.sock" \
    -state "$X/svc/state" -view "$X/svc/view" -projects "$X/svc/projects" -worktree-layers "$X/svc/layers" >/dev/null
"${R[@]}" chgrp "$G" "$X/svc/layers"

# 2. the service builds the chain.
as "$S" env WTP_PROJECT=p WTP_REPO="$X/svc/p.git" WTP_REF=refs/heads/published WTP_LAYERS="$X/svc/layers/p" \
    WTP_ROOT="$X" WTP_NAME='w-{name}-src' WTP_QUOTA=0 WTP_PEER_UID=0 WTP_MIN_FREE=0 \
    python3 "$X/bin/worktree.py" service ensure --base "$OID" >/dev/null
check chain_built $? "the service built a chain of $OID"
echo "layer dirs: $("${R[@]}" stat -c '%a %U:%G %n' "$X/svc/layers" "$X/svc/layers/p" "$X/svc/layers/p/layers" | tr '\n' ' ')"

# 3. the client mounts and writes.
LOWERS=$(as "$S" python3 -c "
import json,os
r='$X/svc/layers/p'
c=json.load(open(r+'/chains/'+os.listdir(r+'/chains')[0]))
print(':'.join(os.path.join(r,'layers',l) for l in reversed(c['layers'])))")
"${R[@]}" install -d -m 0700 -o "$C" -g "$G" "$X/cli"
as "$C" mkdir -p "$X/cli/up" "$X/cli/work" "$X/cli/mnt"
as "$C" "$X/bin/fuse-overlayfs" -o "lowerdir=$LOWERS,upperdir=$X/cli/up,workdir=$X/cli/work,squash_to_uid=$(id -u $C),squash_to_gid=$(id -g $C),threads=4" "$X/cli/mnt" >"$LOG" 2>&1
out=$(as "$C" sh -c "cat $X/cli/mnt/d/b && echo new > $X/cli/mnt/newfile && echo edited >> $X/cli/mnt/a && rm $X/cli/mnt/d/b && echo WRITE_OK" 2>&1)
if [[ $out == *WRITE_OK* ]]; then check client_mount_write 0 "the client reads, creates, edits and deletes over the service's layers"
else check client_mount_write 1 "client: $out; fuse: $("${R[@]}" tail -2 "$LOG" 2>/dev/null)"; fi
owner=$("${R[@]}" stat -c '%U' "$X/cli/up/newfile" 2>/dev/null)
[[ $owner == "$C" ]]; check upper_is_clients $? "upper file owner: ${owner:-none}"
lower=$("${R[@]}" stat -c '%U:%G %a' "$X/svc/layers/p/layers/base-$OID/a" 2>&1)
[[ $lower == "$S:$G 644" ]]; check layer_file_service_group $? "layer file: $lower"
denied=$(as "$C" sh -c "echo x > $X/svc/layers/p/layers/base-$OID/a" 2>&1)
[[ $denied == *"Permission denied"* ]]; check layer_read_only $? "client write into a layer: ${denied:-succeeded}"

# 4. the reaper timer's service, rendered as provision.sh renders it, runs
# the client's reap once as the client against a daemon run by the service.
"${R[@]}" install -d -m 0755 "$X/prefix"
"${R[@]}" ln -sfn "$X/bin" "$X/prefix/current"
"${R[@]}" ln -sfn bs "$X/bin/build-snapshotter"
"${R[@]}" install -d -m 2770 -o "$S" -g "$G" /run/overlayfs-pipeline-selftest
as "$S" "$X/bin/bs" init -config "$X/svc/config2.json" -root "$X/svc/backend2" -socket "$X/svc/run2/p.sock" \
    -state "$X/svc/state2" -view "$X/svc/view2" -projects "$X/svc/projects" -worktree-layers "$X/svc/layers" \
    -control /run/overlayfs-pipeline-selftest/control.sock -min-free-bytes 0 >/dev/null
as "$S" sh -c "exec $X/bin/bs daemon -config $X/svc/config2.json 2>$X/svc/daemon.err" &
DAEMON_PID=$!
for _ in $(seq 1 100); do "${R[@]}" test -S /run/overlayfs-pipeline-selftest/control.sock && break; sleep 0.1; done
rendered=$("$TREE/deploy/render-reaper-units.sh" overlayfs-pipeline-selftest "$X/prefix" 60)
# mode 0644: root writes these units, the calling user reads them below, and
# the umask in effect (0077 in the integrator's run) must not take that read
# permission from the caller.
printf '%s\n' "${rendered%%$'\n# ---'*}" | "${R[@]}" tee "${RUNIT}.service" >/dev/null
printf '%s\n' "${rendered#*$'# ---\n'}" | "${R[@]}" tee "${RUNIT}.timer" >/dev/null
"${R[@]}" chmod 0644 "${RUNIT}.service" "${RUNIT}.timer"
"${R[@]}" systemctl daemon-reload
verify=$("${R[@]}" systemd-analyze verify "overlayfs-pipeline-selftest-reap@$C.timer" "overlayfs-pipeline-selftest-reap@$C.service" 2>&1)
check reaper_units_valid $? "systemd-analyze verify: ${verify:-clean}"
unit=overlayfs-pipeline-selftest-reap@$C.service
"${R[@]}" systemctl start "$unit"; rc=$?
result=$("${R[@]}" systemctl show -P Result "$unit") user=$("${R[@]}" systemctl show -P User "$unit")
[[ $rc == 0 && $result == success && $user == "$C" ]]
check reaper_unit_runs_as_client $? "systemctl start $unit: rc=$rc Result=$result User=$user; $("${R[@]}" journalctl -u "$unit" --no-pager -n 3 -o cat 2>&1 | tr '\n' ' ')"
# A check that passes when it cannot read what it inspects proves nothing:
# both unit files must exist, be non-empty and be readable, and grep must
# finish without an error, before "no capability lines" can count as a pass.
# tests/selftest-caps-check-test.sh proves the three outcomes.
units_grant_no_capabilities() {
    local f out err rc
    for f in "$@"; do
        [[ -f $f && -s $f && -r $f ]] || { echo "cannot read unit $f"; return 1; }
    done
    out=$(grep -hE '^(AmbientCapabilities|CapabilityBoundingSet|SecureBits|User=root)' "$@" 2>/dev/null); rc=$?
    err=$(grep -hE '^(AmbientCapabilities|CapabilityBoundingSet|SecureBits|User=root)' "$@" 2>&1 >/dev/null)
    [[ $rc -le 1 && -z $err ]] || { echo "grep failed (rc=$rc): $err"; return 1; }
    [[ -z $out ]] || { echo "$out"; return 1; }
    echo "no capability lines in $*"; return 0
}
caps=$(units_grant_no_capabilities "${RUNIT}.service" "$TREE/deploy/overlayfs-pipeline.service")
check units_grant_no_capabilities $? "$caps"
echo "total=$total passed=$passed failed=$((total - passed))"
(( passed == total ))
